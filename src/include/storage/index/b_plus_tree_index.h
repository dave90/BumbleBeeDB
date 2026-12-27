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
#include <cstring>
#include <iterator>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "common/hash.h"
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
    if (count > PREFIX_SAMPLE * 4) {
      if (SeemsToExceed(prefixes, by_prefix, limit)) {
        return false;
      }
      limit += limit / 4;  // the guess is a bit off at times: do not throw a lookup away when it is almost done
    }
    SortUnique(prefixes, by_prefix);
    return tree_->FindPrefixes(prefixes, by_prefix, limit, rids);
  }

  [[nodiscard]] auto ScanFirstOfPrefixes(const IndexKeys &keys, std::span<const idx_t> wanted, uint32_t columns,
                                         idx_t per_key, idx_t limit, std::vector<FoundRow> *found) -> bool override {
    std::vector<std::pair<KeyType, idx_t>> sorted(wanted.size());
    for (idx_t i = 0; i < wanted.size(); i++) {
      sorted[i].first.SetFromKey(keys.At(wanted[i]), keys.width_);
      sorted[i].second = wanted[i];
    }
    const ComparatorType by_prefix(&metadata_->GetKeySchema(), columns);
    std::sort(sorted.begin(), sorted.end(),
              [&](const auto &a, const auto &b) { return by_prefix(a.first, b.first) < 0; });
    sorted.erase(std::unique(sorted.begin(), sorted.end(),
                             [&](const auto &a, const auto &b) { return by_prefix(a.first, b.first) == 0; }),
                 sorted.end());
    std::vector<KeyType> prefixes(sorted.size());
    std::transform(sorted.begin(), sorted.end(), prefixes.begin(), [](const auto &key) { return key.first; });

    std::vector<RID> rids;
    std::vector<idx_t> owners;
    const bool complete = tree_->FindPrefixes(prefixes, by_prefix, limit, &rids, per_key, &owners);
    found->reserve(found->size() + rids.size());
    for (idx_t i = 0; i < rids.size(); i++) {
      found->push_back({rids[i], sorted[owners[i]].second});
    }
    return complete;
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
  /** About how many prefixes `ScanPrefixes` draws to guess how many rows all of them have. */
  static constexpr idx_t PREFIX_SAMPLE = 1024;
  /** How many of those it looks up before the first guess. */
  static constexpr size_t MIN_LOOKUPS = 16;

  static void SortUnique(std::vector<KeyType> &keys, const ComparatorType &comparator) {
    std::sort(keys.begin(), keys.end(), [&](const KeyType &a, const KeyType &b) { return comparator(a, b) < 0; });
    keys.erase(std::unique(keys.begin(), keys.end(),
                           [&](const KeyType &a, const KeyType &b) { return comparator(a, b) == 0; }),
               keys.end());
  }

  /**
   * @brief Guess from a sample whether more than `limit` entries have one of `prefixes`.
   *
   * Without it, a caller with too many rows would learn so only after sorting and reading `limit` of them.
   */
  auto SeemsToExceed(const std::vector<KeyType> &prefixes, const ComparatorType &by_prefix, idx_t limit) -> bool {
    // Sample by hash: a key is drawn with all its repetitions or not at all, so the sample counts the different ones.
    // It also depends on the keys alone, not on the order in which a parallel build left them. A query that runs again
    // looks up the same ones, and finds their pages in the buffer pool.
    const double fraction = static_cast<double>(PREFIX_SAMPLE) / static_cast<double>(prefixes.size());
    const auto max_hash = static_cast<uint64_t>(fraction * 0x1p64);
    std::vector<KeyType> sample;
    std::copy_if(prefixes.begin(), prefixes.end(), std::back_inserter(sample),
                 [&](const KeyType &key) { return HashPrefix(key) < max_hash; });
    SortUnique(sample, by_prefix);
    const auto drawn = static_cast<double>(sample.size());
    if (sample.size() < 2 * MIN_LOOKUPS) {
      return false;  // few different keys: looking them all up is cheap
    }
    // Assume that chance drew too many keys, hence that there are fewer: a needless full scan costs more than a
    // needless lookup.
    const double different = (drawn - 3 * std::sqrt(drawn)) / fraction;

    // Each lookup may read a page from disk, while no other thread of the query has work. So look a few prefixes up
    // first, and more of them only while the guess is close to the limit.
    for (size_t lookups = MIN_LOOKUPS;; lookups *= 4) {
      const size_t step = std::max<size_t>(1, sample.size() / lookups);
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

  /** @brief Hash the bytes of a prefix. Those after it are zero. */
  static auto HashPrefix(const KeyType &key) -> uint64_t {
    uint64_t hash = 0;
    for (size_t offset = 0; offset < KeySize; offset += sizeof(uint64_t)) {
      uint64_t word = 0;
      std::memcpy(&word, key.data_ + offset, std::min(sizeof(word), KeySize - offset));
      hash = MurmurHash64(hash ^ word);
      hash ^= hash >> 32;  // the multiplication mixes upwards only
    }
    return MurmurHash64(hash);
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
