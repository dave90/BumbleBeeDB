//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// b_plus_tree_index.h
//
// Identification: src/include/storage/index/b_plus_tree_index.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <cmath>
#include <iterator>
#include <memory>
#include <random>
#include <span>
#include <utility>
#include <vector>

#include "storage/buffer/buffer_pool_manager.h"
#include "storage/index/b_plus_tree.h"
#include "storage/index/generic_key.h"
#include "storage/index/index.h"
#include "storage/table/rid.h"

namespace bumblebee {

/**
 * @brief A B+ tree index over a fixed-size key.
 *
 * Wraps a `BPlusTree<GenericKey<KeySize>, RID, GenericComparator<KeySize>>`. The comparator reads the
 * key bytes through the metadata's key schema, so `KeySize` must cover the key schema's inlined width.
 */
template <size_t KeySize>
class BPlusTreeIndex : public Index {
  using KeyType = GenericKey<KeySize>;
  using ComparatorType = GenericComparator<KeySize>;
  using TreeType = BPlusTree<KeyType, RID, ComparatorType>;

 public:
  BPlusTreeIndex(std::unique_ptr<IndexMetadata> metadata, BufferPoolManager *bpm)
      : Index(std::move(metadata)),
        comparator_(&metadata_->GetKeySchema()),
        tree_(std::make_unique<TreeType>(metadata_->GetName(), bpm->NewPage(), bpm, comparator_)) {}

  /** @brief Open an EXISTING index over `header_page_id` (recovery): trust the on-disk B+ tree root. */
  BPlusTreeIndex(std::unique_ptr<IndexMetadata> metadata, BufferPoolManager *bpm, page_id_t header_page_id)
      : Index(std::move(metadata)),
        comparator_(&metadata_->GetKeySchema()),
        tree_(std::make_unique<TreeType>(typename TreeType::OpenExisting{}, metadata_->GetName(), header_page_id, bpm,
                                         comparator_)) {}

  auto GetHeaderPageId() const -> page_id_t override { return tree_->GetHeaderPageId(); }
  auto GetKeySize() const -> size_t override { return KeySize; }

  void FreeAllPages() override { tree_->FreeAllPages(); }

  [[nodiscard]] auto InsertEntry(const_data_ptr_t key, uint32_t key_len, RID rid) -> bool override {
    KeyType index_key;
    index_key.SetFromKey(key, key_len);
    return tree_->Insert(index_key, rid);
  }

  [[nodiscard]] auto InsertEntries(const IndexKeys &keys, std::span<const idx_t> rows, std::span<const RID> rids)
      -> bool override {
    return tree_->InsertSorted(SortedEntries(keys, rows, rids));
  }

  void InsertMissingEntries(const IndexKeys &keys, std::span<const idx_t> rows, std::span<const RID> rids) override {
    tree_->InsertSorted(SortedEntries(keys, rows, rids), /*skip_existing=*/true);
  }

  [[nodiscard]] auto ScanPrefixes(const IndexKeys &keys, idx_t count, uint32_t columns, idx_t limit,
                                  std::vector<RID> *rids) -> bool override {
    std::vector<KeyType> prefixes(count);
    for (idx_t i = 0; i < count; i++) {
      prefixes[i].SetFromKey(keys.At(i), keys.width_);
    }
    const ComparatorType by_prefix(&metadata_->GetKeySchema(), columns);
    if (count > PREFIX_SAMPLE * 4 && SeemsToExceed(prefixes, by_prefix, limit)) {
      return false;
    }
    SortUnique(prefixes, by_prefix);
    return tree_->FindPrefixes(prefixes, by_prefix, limit, rids);
  }

  void ScanKeys(const IndexKeys &keys, std::span<RID> rids) override {
    std::vector<std::pair<KeyType, idx_t>> wanted(rids.size());
    for (idx_t i = 0; i < wanted.size(); i++) {
      wanted[i].first.SetFromKey(keys.At(i), keys.width_);
      wanted[i].second = i;
      rids[i] = RID{};
    }
    SortByKey(wanted);
    tree_->FindSorted(wanted, rids);
  }

  void DeleteEntry(const_data_ptr_t key, uint32_t key_len, RID /*rid*/) override {
    KeyType index_key;
    index_key.SetFromKey(key, key_len);
    tree_->Remove(index_key);
  }

  void ScanKey(const_data_ptr_t key, uint32_t key_len, std::vector<RID> *result) override {
    KeyType index_key;
    index_key.SetFromKey(key, key_len);
    tree_->GetValue(index_key, result);
  }

 private:
  /** How many prefixes `ScanPrefixes` draws to guess how many rows all of them have. */
  static constexpr idx_t PREFIX_SAMPLE = 1024;

  static void SortUnique(std::vector<KeyType> &keys, const ComparatorType &comparator) {
    std::sort(keys.begin(), keys.end(), [&](const KeyType &a, const KeyType &b) { return comparator(a, b) < 0; });
    keys.erase(std::unique(keys.begin(), keys.end(),
                           [&](const KeyType &a, const KeyType &b) { return comparator(a, b) == 0; }),
               keys.end());
  }

  /**
   * @brief Guess from a random sample whether more than `limit` entries have one of `prefixes`.
   *
   * Without it, a caller with too many rows would learn so only after sorting and reading `limit` of them.
   */
  auto SeemsToExceed(const std::vector<KeyType> &prefixes, const ComparatorType &by_prefix, idx_t limit) -> bool {
    std::minstd_rand random;  // NOLINT: the quality of the random numbers does not matter here
    std::vector<KeyType> sample;
    sample.reserve(PREFIX_SAMPLE);
    std::sample(prefixes.begin(), prefixes.end(), std::back_inserter(sample), PREFIX_SAMPLE, random);
    SortUnique(sample, by_prefix);
    const auto repeated = static_cast<double>(PREFIX_SAMPLE - sample.size());
    if (repeated > PREFIX_SAMPLE / 4.0) {
      return false;  // few different keys: looking them all up is cheap
    }
    // How often the sample draws a key twice tells how many different ones there are (the birthday problem).
    // Assume more repetitions than were seen, hence fewer keys: a needless full scan costs more than a needless lookup.
    const double pairs = 0.5 * PREFIX_SAMPLE * PREFIX_SAMPLE;
    const double different =
        1 / (1 / static_cast<double>(prefixes.size()) + (repeated + 3 * std::sqrt(repeated)) / pairs);

    // Each lookup may read a page from disk, while no other thread of the query has work. So look up every 16th prefix
    // first, and more of them only while the guess is close to the limit.
    for (size_t step = 16;; step /= 4) {
      std::vector<KeyType> part;
      for (size_t i = 0; i < sample.size(); i += step) {
        part.push_back(sample[i]);
      }
      std::vector<RID> found;
      if (!tree_->FindPrefixes(part, by_prefix, limit, &found)) {
        return true;
      }
      const double ratio = static_cast<double>(found.size()) * different / static_cast<double>(part.size()) /
                           static_cast<double>(std::max<idx_t>(limit, 1));
      if (step == 1 || ratio > 1.5 || ratio < 1 / 1.5) {
        return ratio > 1;
      }
    }
  }

  auto SortedEntries(const IndexKeys &keys, std::span<const idx_t> rows, std::span<const RID> rids) const
      -> std::vector<std::pair<KeyType, RID>> {
    std::vector<std::pair<KeyType, RID>> entries(rows.size());
    for (idx_t i = 0; i < entries.size(); i++) {
      entries[i].first.SetFromKey(keys.At(rows[i]), keys.width_);
      entries[i].second = rids[i];
    }
    SortByKey(entries);
    return entries;
  }

  /** @brief Order by key. Keys mostly arrive ascending (every generated `_id` does), so check that first. */
  template <class T>
  void SortByKey(std::vector<std::pair<KeyType, T>> &entries) const {
    const auto less = [this](const auto &a, const auto &b) { return comparator_(a.first, b.first) < 0; };
    if (!std::is_sorted(entries.begin(), entries.end(), less)) {
      std::sort(entries.begin(), entries.end(), less);
    }
  }

  ComparatorType comparator_;
  std::unique_ptr<TreeType> tree_;
};

}  // namespace bumblebee
