//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// bind_index.cpp
//
// Identification: src/binder/bind_index.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "binder/binder.h"
#include "binder/statement/create_index_statement.h"
#include "catalog/catalog.h"
#include "common/exception.h"
#include "common/util/string_util.h"
#include "fmt/format.h"
#include "nodes/nodes.hpp"
#include "nodes/parsenodes.hpp"
#include "nodes/pg_list.hpp"
#include "pg_definitions.hpp"

namespace bumblebee {

/** @return True if a secondary index can hold values of `type`: fixed-width, and equal only when their bytes are. */
static auto IsIndexableType(const LogicalType &type) -> bool {
  switch (type.GetPhysicalType()) {
    case PhysicalType::TINYINT:
    case PhysicalType::SMALLINT:
    case PhysicalType::INTEGER:
    case PhysicalType::BIGINT:
    case PhysicalType::UTINYINT:
    case PhysicalType::USMALLINT:
    case PhysicalType::UINTEGER:
    case PhysicalType::UBIGINT:
      return true;
    default:
      return false;
  }
}

/** @brief The position in `schema` of the column one item of the index's column list names. */
static auto BindIndexColumn(const duckdb_libpgquery::PGIndexElem &item, const Schema &schema) -> uint32_t {
  if (item.name == nullptr || item.expr != nullptr) {
    throw NotImplementedException("CREATE INDEX on an expression is not supported");
  }
  if (item.collation != nullptr || item.opclass != nullptr ||
      item.nulls_ordering != duckdb_libpgquery::PG_SORTBY_NULLS_DEFAULT ||
      item.ordering == duckdb_libpgquery::PG_SORTBY_DESC) {
    throw NotImplementedException("an index column takes no DESC, NULLS, COLLATE or operator class");
  }
  for (uint32_t i = 0; i < schema.GetColumnCount(); i++) {
    const auto &column = schema.GetColumn(i);
    if (column.GetName() != item.name) {
      continue;
    }
    if (!IsIndexableType(column.GetType())) {
      throw NotImplementedException(
          fmt::format("cannot index column '{}': {} is not supported, only integers, dates, timestamps and DECIMAL",
                      item.name, column.GetType().ToString()));
    }
    return i;
  }
  throw BinderException(fmt::format("index column '{}' does not exist", item.name));
}

auto Binder::BindCreateIndex(duckdb_libpgquery::PGIndexStmt *stmt) -> std::unique_ptr<CreateIndexStatement> {
  CheckTableName(*stmt->relation);
  if (stmt->unique) {
    throw NotImplementedException("CREATE UNIQUE INDEX is not supported");
  }
  if (stmt->concurrent) {
    throw NotImplementedException("CREATE INDEX CONCURRENTLY is not supported");
  }
  if (stmt->whereClause != nullptr) {
    throw NotImplementedException("CREATE INDEX ... WHERE is not supported");
  }
  if (stmt->options != nullptr) {
    throw NotImplementedException("CREATE INDEX ... WITH is not supported");
  }
  // The grammar fills its own default in when there is no USING.
  const std::string method = stmt->accessMethod == nullptr ? DEFAULT_INDEX_TYPE : StringUtil::Lower(stmt->accessMethod);
  if (method != DEFAULT_INDEX_TYPE && method != "btree") {
    throw NotImplementedException(fmt::format("unsupported index type '{}' (supported: btree)", method));
  }
  if (stmt->idxname == nullptr) {
    throw BinderException("an index needs a name: CREATE INDEX name ON table (columns)");
  }
  if (StringUtil::StartsWith(stmt->idxname, "_pk_")) {
    throw BinderException("index names starting with '_pk_' are reserved for primary keys");
  }

  const std::string table_name = stmt->relation->relname;
  const auto table = catalog_.GetTable(table_name);
  if (table == NULL_TABLE_INFO) {
    throw BinderException(fmt::format("table '{}' does not exist", table_name));
  }
  if (table->storage_ != nullptr && table->storage_->GetFormat() != StorageFormat::ROW) {
    throw BinderException("external tables do not support indexes");
  }

  std::vector<uint32_t> key_attrs;
  for (auto *cell = stmt->indexParams->head; cell != nullptr; cell = cell->next) {
    const auto attr =
        BindIndexColumn(*reinterpret_cast<duckdb_libpgquery::PGIndexElem *>(cell->data.ptr_value), table->schema_);
    if (std::find(key_attrs.begin(), key_attrs.end(), attr) != key_attrs.end()) {
      throw BinderException(fmt::format("index column '{}' is listed twice", table->schema_.GetColumn(attr).GetName()));
    }
    key_attrs.push_back(attr);
  }
  return std::make_unique<CreateIndexStatement>(stmt->idxname, table_name, std::move(key_attrs),
                                                stmt->onconflict == duckdb_libpgquery::PG_IGNORE_ON_CONFLICT);
}

}  // namespace bumblebee
