//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// literal_insert.h
//
// Identification: src/include/execution/operator/persistent/literal_insert.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <optional>
#include <vector>

#include "catalog/catalog.h"
#include "type/logical_type.h"

namespace bumblebee {

class BoundExpressionListRef;
class InsertStatement;
class Transaction;
class TransactionManager;

/**
 * @brief An `INSERT ... VALUES` whose cells are all literals, written without a query plan.
 *
 * The statement already spells out its rows, so an expression per cell, the optimizer and a pipeline would
 * only copy them around; for a one-row INSERT that cost several times the insert itself. The type rules are
 * those of the planned path: the cells of a column are cast to their common type, and that type strictly to
 * the type of the table's column.
 */
class LiteralInsert {
 public:
  /**
   * @brief Recognize an INSERT of literal rows.
   *
   * @param statement The bound INSERT. It must outlive the result.
   * @return The insert, or nullopt if the rows have to be computed.
   * @throws PlannerException if the values do not fit the table.
   */
  static auto TryCreate(const InsertStatement &statement) -> std::optional<LiteralInsert>;

  /**
   * @brief Insert the rows into the row-format table `table`.
   *
   * @return The number of rows inserted.
   */
  auto Execute(Catalog &catalog, TransactionManager *txn_mgr, Transaction *txn, TableInfo &table) const -> idx_t;

 private:
  LiteralInsert(const BoundExpressionListRef &rows, std::vector<LogicalType> common, std::vector<LogicalType> target);

  const BoundExpressionListRef *rows_;
  /** For each column, the common type of its cells and the type of the table's column. */
  std::vector<LogicalType> common_types_;
  std::vector<LogicalType> target_types_;
};

}  // namespace bumblebee
