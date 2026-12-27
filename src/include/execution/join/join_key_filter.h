//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// join_key_filter.h
//
// Identification: src/include/execution/join/join_key_filter.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

#include "catalog/catalog.h"
#include "common/config.h"
#include "execution/prl_hash_table.h"
#include "storage/table/rid.h"
#include "storage/table/table_heap.h"

namespace bumblebee {

class PhysicalOperator;

/**
 * @brief The keys of a finished hash-join build, handed to a table scan that feeds the probe side.
 *
 * A row whose key is not among them joins with nothing. When they are few, the scan looks its rows up in
 * an index of the table instead of reading all of it (TPC-H q02 needs 3,000 of 800,000 `partsupp` rows).
 *
 * The number of keys is known, not estimated: the join publishes them when its build is done, and the
 * scan's pipeline starts after that. The join still compares every row, so the scan may return rows that
 * do not match, and falls back to reading the whole table whenever that looks cheaper.
 */
class JoinKeyFilter {
 public:
  /** One row in this many is the most an index is used for. Beyond it, a sequential scan is faster. */
  static constexpr idx_t MIN_SELECTIVITY = 16;
  /** The same for the keys to look up. Every one costs a search, on top of the rows it finds. */
  static constexpr idx_t MIN_KEY_SELECTIVITY = 32;
  /** How many rows may be looked up per page of the table. This is the tighter limit when the rows are narrow. */
  static constexpr idx_t MAX_ROWS_PER_PAGE = 4;

  /**
   * @param index The index of the scanned table to look the keys up in.
   * @param join_keys For each of the first columns of the index, which key of the join it is compared with.
   * @param table_rows The size of the scanned table.
   */
  JoinKeyFilter(std::shared_ptr<IndexInfo> index, std::vector<idx_t> join_keys, idx_t table_rows)
      : index_(std::move(index)),
        join_keys_(std::move(join_keys)),
        max_rows_(table_rows / MIN_SELECTIVITY),
        max_keys_(table_rows / MIN_KEY_SELECTIVITY) {}

  /** @brief Take the keys of a complete build side over, unless there are too many. Call once. */
  void Publish(const PRLHashTable &table);

  /**
   * @brief Look up the rows of the scanned table that may join. For the scan, once its pipeline runs.
   *
   * @param limit How many rows are wanted at most. With thousands of keys, up to a quarter more may come.
   * @param rids Gets their RIDs, in no particular order. A row may come twice.
   * @return False if the scan should do without this filter.
   */
  auto FindRows(idx_t limit, std::vector<RID> *rids) const -> bool;

  /**
   * @brief Look up one row for each key, instead of all of them. For the scan, once its pipeline runs.
   *
   * @param pages The number of pages of the scanned table.
   * @return Null if the scan should do without this filter. Otherwise it lives no longer than this filter.
   */
  auto FirstRows(idx_t pages) const -> std::unique_ptr<FirstRowLookup>;

  /** @return How many rows a scan of `pages` pages should look up at most. */
  auto MaxRows(idx_t pages) const -> idx_t { return std::min(max_rows_, pages * MAX_ROWS_PER_PAGE); }

  /** @return How many keys of the join are looked up. */
  auto KeyColumns() const -> idx_t { return join_keys_.size(); }

  auto GetIndex() const -> const IndexInfo & { return *index_; }

  /**
   * Whether the join only asks if a key has a row, all columns of the key are looked up, and no row is dropped between
   * the scan and the join. The scan then uses `FirstRows`.
   */
  bool first_row_only_{false};

  /** The scan that uses it. Its pipeline must wait for the build. */
  const PhysicalOperator *scan_{nullptr};

 private:
  std::shared_ptr<IndexInfo> index_;
  std::vector<idx_t> join_keys_;
  idx_t max_rows_;
  idx_t max_keys_;

  bool published_{false};
  idx_t key_count_{0};
  /** The keys, in the format of the index; the columns after `join_keys_` are zero. */
  std::vector<data_t> keys_;
};

}  // namespace bumblebee
