//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// parquet_row_fetch_plan.h
//
// Identification: src/include/execution/plans/parquet_row_fetch_plan.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <utility>
#include <vector>

#include "common/config.h"
#include "execution/plans/abstract_plan.h"
#include "fmt/ranges.h"

namespace bumblebee {

/**
 * Reads the rows of an external parquet table whose row ids its child emits (as the last column).
 *
 * The output keeps the table's full-width schema; columns not in `columns_` are constant NULLs that
 * nothing reads. The row ids must come from a scan of the same table inside this plan: the two are
 * lowered to share one snapshot. Emits the rows in no particular order.
 */
class ParquetRowFetchPlanNode : public AbstractPlanNode {
 public:
  /**
   * @param output The table's scan schema.
   * @param table_oid The external table.
   * @param table_name The table's name, carried for readable plan output.
   * @param columns The columns to read.
   * @param child The producer of the row ids.
   */
  ParquetRowFetchPlanNode(SchemaRef output, table_oid_t table_oid, std::string table_name, std::vector<idx_t> columns,
                          AbstractPlanNodeRef child)
      : AbstractPlanNode(std::move(output), {std::move(child)}),
        table_oid_{table_oid},
        table_name_(std::move(table_name)),
        columns_(std::move(columns)) {}

  auto GetType() const -> PlanType override { return PlanType::ParquetRowFetch; }

  BUMBLEBEE_PLAN_NODE_CLONE_WITH_CHILDREN(ParquetRowFetchPlanNode);

  table_oid_t table_oid_;
  std::string table_name_;
  /** The columns some operator above reads. */
  std::vector<idx_t> columns_;

 protected:
  auto PlanNodeToString() const -> std::string override {
    return fmt::format("ParquetRowFetch {{ table={}, columns=[{}] }}", table_name_, fmt::join(columns_, ", "));
  }
};

}  // namespace bumblebee
