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
#include <memory>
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

  [[nodiscard]] auto InsertEntries(const IndexKeys &keys, std::span<const idx_t> rows,
                                   std::span<const RID> rids) -> bool override {
    std::vector<std::pair<KeyType, RID>> entries(rows.size());
    for (idx_t i = 0; i < entries.size(); i++) {
      entries[i].first.SetFromKey(keys.At(rows[i]), keys.width_);
      entries[i].second = rids[i];
    }
    SortByKey(entries);
    return tree_->InsertSorted(entries);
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
