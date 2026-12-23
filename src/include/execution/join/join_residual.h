//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// join_residual.h
//
// Identification: src/include/execution/join/join_residual.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <functional>
#include <memory>
#include <vector>

#include "catalog/schema.h"
#include "common/config.h"
#include "execution/expression_executor.h"
#include "execution/expressions/abstract_expression.h"
#include "storage/row/row_layout.h"
#include "type/vector/data_chunk.h"

namespace bumblebee {

/**
 * @brief The part of a hash join's condition that is not a key equality, evaluated on key matches.
 *
 * Shared by the in-memory and the out-of-core join. Both keep their build rows in a layout of their own
 * (the keys, then the live columns), so the caller says where each input column is stored. Only the
 * columns the condition reads are materialized to test it.
 *
 * Holds scratch buffers: one instance per task.
 */
class JoinResidual {
 public:
  /** @brief Where an input's column is stored, given its index in that input's schema. */
  using ColumnSlot = std::function<idx_t(idx_t)>;

  /**
   * @param residual The condition, in join form: `#0.k` reads the left input, `#1.k` the right one.
   * @param build_is_left Whether the left input is the build side.
   * @param build_slot Maps a build column to its column in the stored build row.
   * @param probe_slot Maps a probe column to its column in the probe chunk.
   */
  JoinResidual(const AbstractExpression &residual, bool build_is_left, const ColumnSlot &build_slot,
               const ColumnSlot &probe_slot);

  /**
   * @brief Keep only the pairs that satisfy the condition, in their order.
   *
   * @param layout The layout of the build rows.
   * @param probe The probe chunk.
   * @param addrs The build row of each pair; compacted in place.
   * @param rows The probe row of each pair; the same.
   * @param n How many pairs, at most a vector of them.
   * @return How many are left.
   */
  auto FilterPairs(const RowLayout &layout, DataChunk &probe, data_ptr_t *addrs, sel_t *rows, idx_t n) -> idx_t;

  /** @brief The same for build rows that sit in a chunk. */
  auto FilterPairs(DataChunk &build, DataChunk &probe, sel_t *build_rows, sel_t *probe_rows, idx_t n) -> idx_t;

 private:
  /** A column the condition reads: where it is stored, and its type. */
  struct Input {
    idx_t source_col_;
    idx_t slot_;
    LogicalType type_;
  };

  /** @brief Rewrite `expr` to read `chunk_`. */
  auto Bind(const AbstractExpression &expr, bool build_is_left) const -> AbstractExpressionRef;

  /** @brief Collect the columns `expr` reads, once each. */
  void CollectInputs(const AbstractExpression &expr, bool build_is_left, const ColumnSlot &build_slot,
                     const ColumnSlot &probe_slot);

  /** @brief Point the columns of `chunk_` from `first` on at rows `sel` of `from`. */
  void ReferenceColumns(DataChunk &from, const std::vector<Input> &inputs, idx_t first, const SelectionVector &sel,
                        idx_t n);

  std::vector<Input> build_inputs_;
  std::vector<Input> probe_inputs_;
  AbstractExpressionRef bound_;
  std::unique_ptr<ExpressionExecutor> exec_;
  /** The build columns, then the probe columns, of one batch of pairs. */
  DataChunk chunk_;
  SelectionVector passed_{static_cast<idx_t>(STANDARD_VECTOR_SIZE)};
};

}  // namespace bumblebee
