//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// bind_insert.cpp
//
// Identification: src/binder/bind_insert.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "binder/binder.h"
#include "binder/bound_expression.h"
#include "binder/expressions/bound_column_ref.h"
#include "binder/expressions/bound_constant.h"
#include "binder/statement/delete_statement.h"
#include "binder/statement/insert_statement.h"
#include "binder/statement/select_statement.h"
#include "binder/statement/update_statement.h"
#include "common/exception.h"
#include "common/util/string_util.h"
#include "fmt/format.h"
#include "nodes/parsenodes.hpp"
#include "type/value.h"

namespace bumblebee {

/** @brief Refuse the clauses all three write statements share and nothing implements. */
template <class STATEMENT>
static void RejectUnsupportedClauses(const STATEMENT &stmt, const char *name) {
  if (stmt.returningList != nullptr) {
    throw NotImplementedException(fmt::format("{} ... RETURNING is not supported", name));
  }
  if (stmt.withClause != nullptr) {
    throw NotImplementedException(fmt::format("a WITH clause on {} is not supported", name));
  }
}

auto Binder::BindInsert(duckdb_libpgquery::PGInsertStmt *pg_stmt) -> std::unique_ptr<InsertStatement> {
  if (pg_stmt->cols != nullptr) {
    throw NotImplementedException("insert only supports all columns, don't specify columns");
  }

  if (pg_stmt->onConflictClause != nullptr) {
    throw NotImplementedException("INSERT ... ON CONFLICT is not supported");
  }
  RejectUnsupportedClauses(*pg_stmt, "INSERT");
  if (pg_stmt->selectStmt == nullptr) {
    throw NotImplementedException("INSERT ... DEFAULT VALUES is not supported");
  }

  CheckTableName(*pg_stmt->relation);
  auto table = BindBaseTableRef(pg_stmt->relation->relname, std::nullopt);

  if (StringUtil::StartsWith(table->table_, "__")) {
    throw BinderException(fmt::format("invalid table for insert: {}", table->table_));
  }

  auto select_statement = BindSelect(reinterpret_cast<duckdb_libpgquery::PGSelectStmt *>(pg_stmt->selectStmt));

  return std::make_unique<InsertStatement>(std::move(table), std::move(select_statement));
}

auto Binder::BindDelete(duckdb_libpgquery::PGDeleteStmt *stmt) -> std::unique_ptr<DeleteStatement> {
  if (stmt->usingClause != nullptr) {
    throw NotImplementedException("DELETE ... USING is not supported");
  }
  RejectUnsupportedClauses(*stmt, "DELETE");
  CheckTableName(*stmt->relation);
  auto table = BindBaseTableRef(stmt->relation->relname, std::nullopt);
  auto ctx_guard = NewContext();
  scope_ = table.get();

  std::unique_ptr<BoundExpression> expr;
  if (stmt->whereClause != nullptr) {
    expr = BindExpression(stmt->whereClause);
  } else {
    expr = std::make_unique<BoundConstant>(Value{true});
  }

  return std::make_unique<DeleteStatement>(std::move(table), std::move(expr));
}

auto Binder::BindUpdate(duckdb_libpgquery::PGUpdateStmt *stmt) -> std::unique_ptr<UpdateStatement> {
  RejectUnsupportedClauses(*stmt, "UPDATE");
  if (stmt->fromClause != nullptr) {
    throw NotImplementedException("update from clause not supported yet");
  }

  CheckTableName(*stmt->relation);
  auto table = BindBaseTableRef(stmt->relation->relname, std::nullopt);
  auto ctx_guard = NewContext();
  scope_ = table.get();

  std::unique_ptr<BoundExpression> filter_expr;
  if (stmt->whereClause != nullptr) {
    filter_expr = BindExpression(stmt->whereClause);
  } else {
    filter_expr = std::make_unique<BoundConstant>(Value{true});
  }

  auto *root = stmt->targetList;
  std::vector<std::pair<std::unique_ptr<BoundColumnRef>, std::unique_ptr<BoundExpression>>> target_expr;

  for (auto cell = root->head; cell != nullptr; cell = cell->next) {
    auto *target = reinterpret_cast<duckdb_libpgquery::PGResTarget *>(cell->data.ptr_value);
    auto column = ResolveColumnRefFromBaseTableRef(*table, std::vector{std::string{target->name}});
    if (column == nullptr) {
      throw BinderException(fmt::format("column {} not found", target->name));
    }
    target_expr.emplace_back(std::move(column), BindExpression(target->val));
  }

  return std::make_unique<UpdateStatement>(std::move(table), std::move(filter_expr), std::move(target_expr));
}

}  // namespace bumblebee
