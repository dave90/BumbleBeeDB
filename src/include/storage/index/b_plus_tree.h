//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// b_plus_tree.h
//
// Identification: src/include/storage/index/b_plus_tree.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <deque>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/config.h"
#include "storage/buffer/buffer_pool_manager.h"
#include "storage/index/index_iterator.h"
#include "storage/page/b_plus_tree_header_page.h"
#include "storage/page/b_plus_tree_internal_page.h"
#include "storage/page/b_plus_tree_leaf_page.h"
#include "storage/page/page_guard.h"

namespace bumblebee {

/**
 * @brief Tracks the guards held during a latch-crabbing insert or delete.
 *
 * `header_page_` is the write guard on the header page (held while the root might change);
 * `write_set_` is the front-to-back chain of guards from the root down to the working node.
 */
class Context {
 public:
  std::optional<WritePageGuard> header_page_{std::nullopt};
  page_id_t root_page_id_{INVALID_PAGE_ID};
  std::deque<WritePageGuard> write_set_;
  std::deque<ReadPageGuard> read_set_;
};

#define BPLUSTREE_TYPE BPlusTree<KeyType, ValueType, KeyComparator>

/**
 * @brief A canonical B+ tree over unique keys, with pessimistic latch-crabbing via a header page.
 *
 * Supports point lookup, insert, remove (with split / redistribute / merge / root collapse), and a
 * forward range iterator.
 */
INDEX_TEMPLATE_ARGUMENTS
class BPlusTree {
  using InternalPage = BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator>;
  using LeafPage = BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>;
  using IndexIteratorType = IndexIterator<KeyType, ValueType, KeyComparator>;

  struct InsertInternalResult {
    std::optional<KeyType> new_key_;
    std::optional<page_id_t> new_page_id_;
    bool inserted_{false};
  };

 public:
  /** Tag to select the "open an existing on-disk tree" constructor (trusts the persisted root). */
  struct OpenExisting {};

  explicit BPlusTree(std::string name, page_id_t header_page_id, BufferPoolManager *buffer_pool_manager,
                     const KeyComparator &comparator, int leaf_max_size = LEAF_PAGE_SLOT_CNT,
                     int internal_max_size = INTERNAL_PAGE_SLOT_CNT);

  /** @brief Open an EXISTING tree over `header_page_id`: do NOT reset the on-disk root. */
  BPlusTree(OpenExisting, std::string name, page_id_t header_page_id, BufferPoolManager *buffer_pool_manager,
            const KeyComparator &comparator, int leaf_max_size = LEAF_PAGE_SLOT_CNT,
            int internal_max_size = INTERNAL_PAGE_SLOT_CNT);

  auto IsEmpty() const -> bool;
  auto Insert(const KeyType &key, const ValueType &value) -> bool;
  /**
   * @brief Insert entries sorted by key, descending once per leaf they fall on instead of once per entry.
   *
   * Holds one leaf's write latch at a time and waits for no other page under it.
   * @param skip_existing Leave out the entries whose key already exists, instead of stopping at them.
   * @return False at the first key that already exists. The entries before it stay inserted.
   */
  auto InsertSorted(std::span<const std::pair<KeyType, ValueType>> entries, bool skip_existing = false) -> bool;
  void Remove(const KeyType &key);
  auto GetValue(const KeyType &key, std::vector<ValueType> *result) -> bool;
  /** @brief Look up keys sorted ascending: `result[wanted[i].second]` is set for each key that exists. */
  void FindSorted(std::span<const std::pair<KeyType, idx_t>> wanted, std::span<ValueType> result);
  /**
   * @brief Append the value of every entry that starts with one of `prefixes`.
   *
   * @param prefixes Keys of which only the columns `by_prefix` compares are set, sorted ascending by it.
   * @param by_prefix Compares the first columns of a key, so it orders the tree's keys as the tree does.
   * @param limit How many values are wanted at most.
   * @param per_prefix Take only the first entries of each prefix, this many (at least one).
   * @param owners If given, gets the position in `prefixes` that each value was found for.
   * @return False if there are more than `limit`; `result` is then incomplete.
   */
  auto FindPrefixes(std::span<const KeyType> prefixes, const KeyComparator &by_prefix, size_t limit,
                    std::vector<ValueType> *result, size_t per_prefix = SIZE_MAX,
                    std::vector<idx_t> *owners = nullptr) -> bool;
  auto GetRootPageId() -> page_id_t;
  auto GetHeaderPageId() const -> page_id_t { return header_page_id_; }

  /**
   * @brief Free every page of the tree — header, root and all descendants — to the free list.
   *
   * A post-order walk from the root deletes each subtree's children before the node itself, then the
   * header page last. The tree must not be used afterwards (DROP TABLE / DROP INDEX).
   */
  void FreeAllPages();

  auto Begin() -> IndexIteratorType;
  auto Begin(const KeyType &key) -> IndexIteratorType;
  auto End() -> IndexIteratorType;

 private:
  /** @brief Post-order delete the subtree rooted at `page_id`, freeing every page in it. */
  void FreeSubtree(page_id_t page_id);

  /**
   * @brief Read-crab to the leaf `key` belongs to and latch it with `LeafGuard` (read or write).
   *
   * `upper` becomes the smallest separator to the right of the path taken: the leaf covers exactly the
   * keys from its own lower bound up to `upper` (no bound on the right edge), for as long as it stays latched.
   * @return nullopt when the tree is empty.
   */
  template <class LeafGuard>
  auto LatchLeaf(const KeyType &key, std::optional<KeyType> &upper) -> std::optional<LeafGuard>;

  auto RecursiveInsert(Context &ctx, const KeyType &key, const ValueType &value) -> InsertInternalResult;
  /** @brief Insert holding every write latch a split could need, from the header page down. */
  auto InsertPessimistic(const KeyType &key, const ValueType &value) -> bool;
  auto InitBPlusTree(const KeyType &key, const ValueType &value) -> page_id_t;
  auto RecursiveInsertLeaf(Context &ctx, const KeyType &key, const ValueType &value) -> InsertInternalResult;
  /** @brief Fast path: read-crab to the leaf, take one write latch; false ⇒ retry pessimistically. */
  [[nodiscard]] auto TryOptimisticInsert(const KeyType &key, const ValueType &value, bool &insert_result) -> bool;

  auto RecursiveDeleteLeaf(Context &ctx, const KeyType &key) -> bool;
  auto GetBestSiblingForMerge(InternalPage &parent_page, int pidx, int &sib_idx) -> WritePageGuard;
  auto RecursiveDelete(Context &ctx, const KeyType &key) -> bool;
  /** @brief Fast path: read-crab to the leaf, take one write latch; false ⇒ retry pessimistically. */
  [[nodiscard]] auto TryOptimisticDelete(const KeyType &key) -> bool;

  BufferPoolManager *bpm_;
  std::string index_name_;
  KeyComparator comparator_;
  int leaf_max_size_;
  int internal_max_size_;
  page_id_t header_page_id_;
};

}  // namespace bumblebee
