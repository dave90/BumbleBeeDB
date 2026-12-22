//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// distinct_set.h
//
// Identification: src/include/execution/aggregate/distinct_set.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>  // NOLINT
#include <vector>

#include "common/config.h"
#include "execution/aggregate/aggregate_partitioning.h"
#include "execution/expressions/abstract_expression.h"
#include "execution/prl_hash_table.h"
#include "main/query_memory_manager.h"
#include "type/vector/data_chunk.h"

namespace bumblebee {

/** @brief One set of distinct argument values, and the DISTINCT aggregates that read it. */
struct DistinctSetSpec {
  /** The aggregate whose argument fills the set. */
  idx_t arg_idx_;
  /** Every DISTINCT aggregate over that same argument, `arg_idx_` included. */
  std::vector<idx_t> agg_idxs_;
};

/**
 * @brief Decide which sets the DISTINCT aggregates need: one per different argument.
 *
 * Aggregates over the same column share a set, so `COUNT(DISTINCT x), SUM(DISTINCT x)`, or a
 * COUNT(DISTINCT x) repeated in HAVING or ORDER BY, deduplicates once.
 *
 * @param aggregates The aggregates' arguments.
 * @param distinct Which of them are DISTINCT, parallel to `aggregates`.
 */
auto PlanDistinctSets(const std::vector<AbstractExpressionRef> &aggregates, const std::vector<bool> &distinct)
    -> std::vector<DistinctSetSpec>;

/** @brief A hash table over (group keys, argument) whose bytes are reserved against the query budget. */
struct DistinctTable {
  DistinctTable(const std::vector<LogicalType> &key_types, idx_t initial_capacity, QueryMemoryManager &mem);
  ~DistinctTable() { mem_.Release(reserved_); }
  DistinctTable(const DistinctTable &) = delete;
  auto operator=(const DistinctTable &) -> DistinctTable & = delete;

  /** @brief Reserve what the table grew by since the last call. @throws MemoryLimitException over budget. */
  void ReserveGrowth();

  PRLHashTable ht_;
  QueryMemoryManager &mem_;
  idx_t reserved_{0};
};

/** @brief One sink task's share of a distinct set. Lock-free: the task owns it. */
class LocalDistinctSet {
 public:
  /**
   * @param key_types The group key types, then the argument type.
   * @param directory_cap The slot cap of the lookup directory (see PRLHashTable::CapDirectory).
   * @param mem The query budget the rows are reserved against.
   */
  LocalDistinctSet(const std::vector<LogicalType> &key_types, idx_t directory_cap, QueryMemoryManager &mem);

  /**
   * @brief Add every row's (group keys, argument) that the task does not remember having seen.
   *
   * NULL arguments are kept too: every aggregate ignores them, and they make a group whose
   * arguments are all NULL known to an operator that builds its groups from the set alone.
   *
   * @param groups The evaluated group keys, or nullptr without a GROUP BY.
   * @param arg The evaluated argument.
   * @param count The number of rows.
   */
  void Insert(DataChunk *groups, Vector &arg, idx_t count);

 private:
  friend class DistinctSet;
  std::shared_ptr<DistinctTable> table_;
  DataChunk keys_;
};

/**
 * @brief The distinct (group keys, argument) rows of a whole aggregation, deduplicated in parallel.
 *
 * Two phases, like the hash aggregate's own merge. Each sink task pre-deduplicates into a
 * LocalDistinctSet behind a cache-sized directory, its rows already laid out by hash partition, and
 * publishes it in Combine. ForEachDistinct then removes the duplicates left between and within the
 * tasks, partition by partition. The partition comes from the hash of the group keys AND the
 * argument, so one huge group — or no GROUP BY at all — still spreads over every partition.
 */
class DistinctSet {
 public:
  explicit DistinctSet(std::vector<LogicalType> key_types) : key_types_(std::move(key_types)) {}

  /** @brief Hand over a sink task's rows (thread-safe; moves pointers, not rows). */
  void Publish(LocalDistinctSet &local);

  /** @return The rows published so far, duplicates included. Call it after the last Publish. */
  auto RowCount() const -> idx_t;

  /**
   * @brief Deduplicate the partitions no other task has claimed, passing every distinct row to `fold`.
   *
   * Any number of tasks may run it at once after the last Publish; together they see every distinct
   * row exactly once. The rows of a partition are released once it is done.
   *
   * @param context Supplies the memory budget and the transaction to poll for cancellation.
   * @param fold Called with chunks of (group keys, argument), valid only during the call.
   */
  void ForEachDistinct(ClientContext &context, const std::function<void(DataChunk &)> &fold);

 private:
  struct Partition {
    /** One sink table's rows in this partition; the last slice to go frees the table. */
    struct Slice {
      std::shared_ptr<DistinctTable> table_;
      PRLHashTable::PartitionRowSet rows_;
    };
    std::mutex mu_;
    std::vector<Slice> slices_;
  };

  static auto PartitionRowCount(const Partition &partition) -> idx_t;
  void Deduplicate(ClientContext &context, const std::vector<Partition *> &partitions, idx_t row_count,
                   const std::function<void(DataChunk &)> &fold) const;

  std::vector<LogicalType> key_types_;
  std::array<Partition, kMergePartitions> partitions_;
  std::atomic<idx_t> next_partition_{0};
};

/**
 * @brief How many Finalize tasks it is worth splitting the deduplication of `sets` into.
 *
 * @return 1 when there is nothing (or little) to do.
 */
auto DistinctFinalizeTasks(const std::vector<std::unique_ptr<DistinctSet>> &sets) -> idx_t;

}  // namespace bumblebee
