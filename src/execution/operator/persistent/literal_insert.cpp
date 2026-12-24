//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// literal_insert.cpp
//
// Identification: src/execution/operator/persistent/literal_insert.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/operator/persistent/literal_insert.h"

#include <algorithm>
#include <string>
#include <utility>

#include "binder/expressions/bound_constant.h"
#include "binder/statement/insert_statement.h"
#include "binder/statement/select_statement.h"
#include "binder/table_ref/bound_expression_list_ref.h"
#include "common/exception.h"
#include "concurrency/transaction.h"
#include "execution/operator/persistent/index_maintenance.h"
#include "fmt/format.h"
#include "planner/planner.h"
#include "type/vector/data_chunk.h"
#include "type/vector/operations/vector_operations.h"

namespace bumblebee {

/** @return The value of a cell that is known to be a literal. */
static auto LiteralOf(const BoundExpression &cell) -> const Value & {
  return static_cast<const BoundConstant &>(cell).val_;
}

LiteralInsert::LiteralInsert(const BoundExpressionListRef &rows, std::vector<LogicalType> common,
                             std::vector<LogicalType> target)
    : rows_(&rows), common_types_(std::move(common)), target_types_(std::move(target)) {}

auto LiteralInsert::TryCreate(const InsertStatement &statement) -> std::optional<LiteralInsert> {
  // The binder makes an expression list of a bare VALUES clause only, so nothing filters or reorders it.
  const auto &source = *statement.select_->table_;
  if (source.type_ != TableReferenceType::EXPRESSION_LIST) {
    return std::nullopt;
  }
  const auto &rows = dynamic_cast<const BoundExpressionListRef &>(source);

  std::vector<LogicalType> common(rows.values_[0].size(), LogicalType(LogicalTypeId::UNKNOWN));
  for (const auto &row : rows.values_) {
    for (idx_t c = 0; c < row.size(); c++) {
      if (row[c]->type_ != ExpressionType::CONSTANT) {
        return std::nullopt;
      }
      const auto &type = LiteralOf(*row[c]).GetType();
      if (type != common[c]) {
        common[c] = LogicalType::CommonType(common[c], type);
      }
    }
  }
  auto target = Planner::InsertTargetTypes(statement, common);
  return LiteralInsert(rows, std::move(common), std::move(target));
}

auto LiteralInsert::Execute(Catalog &catalog, TransactionManager *txn_mgr, Transaction *txn, TableInfo &table) const
    -> idx_t {
  const auto &rows = rows_->values_;
  for (idx_t start = 0; start < rows.size(); start += STANDARD_VECTOR_SIZE) {
    txn->ThrowIfCancellationRequested();
    const idx_t count = std::min<idx_t>(STANDARD_VECTOR_SIZE, rows.size() - start);
    DataChunk chunk;
    chunk.Initialize(target_types_, count);
    for (idx_t c = 0; c < target_types_.size(); c++) {
      const auto &common = common_types_[c];
      // An untyped column holds only NULLs, which fit the target as they are.
      const bool needs_cast = common != target_types_[c] && common.GetTypeId() != LogicalTypeId::UNKNOWN;
      Vector cells(needs_cast ? common : target_types_[c], count);
      for (idx_t r = 0; r < count; r++) {
        const auto &value = LiteralOf(*rows[start + r][c]);
        // SetValue only clears the validity bit for a NULL, whatever its type.
        if (value.IsNull() || value.GetType() == common) {
          cells.SetValue(r, value);
        } else {
          cells.SetValue(r, value.CastAs(common));
        }
      }
      if (!needs_cast) {
        chunk.data_[c].Reference(cells);
        continue;
      }
      std::string error;
      if (!VectorOperations::TryCast(cells, chunk.data_[c], count, &error)) {
        throw ExecutionException(fmt::format("CAST to {} failed: {}", target_types_[c].ToString(),
                                             error.empty() ? "value out of range or malformed" : error));
      }
    }
    chunk.SetCardinality(count);
    InsertTableChunk(catalog, txn_mgr, txn, table, chunk);
  }
  return rows.size();
}

}  // namespace bumblebee
