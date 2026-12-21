//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// aggregate_update_kernels.h
//
// Identification: src/include/execution/aggregate/aggregate_update_kernels.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include "common/config.h"
#include "execution/plans/aggregation_plan.h"
#include "type/logical_type.h"
#include "type/vector/vector.h"

namespace bumblebee {

/**
 * @brief How one grouped aggregate keeps its state inside the group row.
 *
 * Each aggregate stores only what it needs (DuckDB-style), so a group row stays small: a bare count
 * for COUNT, a running sum for SUM, an extreme in the INPUT's own type for MIN/MAX, sum + count for
 * AVG. "No value yet" (the NULL a SUM/MIN/MAX of only NULLs returns) is the value column's own
 * validity bit in the row's prefix, so no separate flag or count is stored, and the finalize scan
 * reads the NULLs out with the values.
 */
enum class GroupedAggKind : uint8_t {
  COUNT,       ///< COUNT(*) / COUNT(x): BIGINT count, never NULL.
  SUM_INT,     ///< SUM over an integer (not UBIGINT): exact BIGINT sum, overflow-checked.
  SUM_DBL,     ///< SUM over anything else: DOUBLE sum (cast to the output type at finalize).
  MINMAX,      ///< MIN/MAX over a numeric type: the extreme in the input's own physical type.
  MINMAX_DBL,  ///< MIN/MAX over a type the numeric kernels do not cover: a DOUBLE extreme.
  AVG,         ///< AVG: DOUBLE sum + BIGINT count (the count column follows the sum).
  STR_MINMAX,  ///< VARCHAR MIN/MAX: BIGINT 1-based index into the table's off-row extremes (0 = none).
};

/** @brief One aggregate's state slot in a group row: what it is and where it lives. */
struct GroupedAggSlot {
  AggregationType type_;
  GroupedAggKind kind_;
  /** Row type of the value column (the count column of an AVG is always BIGINT). */
  LogicalType val_type_;
  /** Row column of the value; its validity bit means "has a value" (SUM/MIN/MAX). */
  idx_t val_col_{0};
  idx_t val_off_{0};
  /** AVG only: byte offset of the count column. */
  idx_t cnt_off_{0};

  /** @return How many row columns this aggregate's state takes. */
  [[nodiscard]] auto ColumnCount() const -> idx_t { return kind_ == GroupedAggKind::AVG ? 2 : 1; }
};

/**
 * @brief Choose the state representation of one grouped aggregate.
 *
 * @param type     The aggregate.
 * @param arg_type The argument's type (ignored by COUNT(*)).
 * @return The slot with `type_`, `kind_` and `val_type_` set (columns/offsets are the table's job).
 */
auto MakeGroupedAggSlot(AggregationType type, const LogicalType &arg_type) -> GroupedAggSlot;

/**
 * @brief Fold one aggregate's whole argument vector into the row-embedded states (the sink loop).
 *
 * Each of the `count` rows updates the state of ITS group, at `addrs[i]`. Columnar and boxing-free:
 * COUNT(*) never reads the argument, and the typed kernels are instantiated per argument type with
 * the NULL check and the selection hoisted to compile time. Not for STR_MINMAX (the table owns it).
 */
void UpdateGroupedAggregate(const GroupedAggSlot &slot, Vector &arg, data_ptr_t *addrs, idx_t count);

/**
 * @brief Combine `count` source states into target states, row to row (the merge loop).
 *
 * `src[i]` and `dst[i]` are group rows of two tables with the same layout; `dst[i]`'s state is
 * either live or freshly initialized. States are read and written in place — no vector in between.
 * Not for STR_MINMAX (the table owns it).
 */
void CombineGroupedAggregate(const GroupedAggSlot &slot, const data_ptr_t *src, const data_ptr_t *dst, idx_t count);

}  // namespace bumblebee
