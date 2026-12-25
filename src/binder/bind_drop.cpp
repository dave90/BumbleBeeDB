//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// bind_drop.cpp
//
// Identification: src/binder/bind_drop.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <memory>
#include <string>
#include <vector>

#include "binder/binder.h"
#include "binder/statement/drop_statement.h"
#include "common/exception.h"
#include "common/util/string_util.h"
#include "fmt/format.h"
#include "nodes/nodes.hpp"
#include "nodes/parsenodes.hpp"

namespace bumblebee {

auto Binder::BindDrop(duckdb_libpgquery::PGDropStmt *stmt) -> std::unique_ptr<DropStatement> {
  // DROP VIEW / SCHEMA / ... are not supported: there are none.
  const bool is_index = stmt->removeType == duckdb_libpgquery::PG_OBJECT_INDEX;
  if (!is_index && stmt->removeType != duckdb_libpgquery::PG_OBJECT_TABLE) {
    throw NotImplementedException("only DROP TABLE and DROP INDEX are supported");
  }

  if (stmt->concurrent) {
    throw NotImplementedException("DROP INDEX CONCURRENTLY is not supported");
  }

  std::vector<std::string> names;
  for (auto *cell = stmt->objects->head; cell != nullptr; cell = cell->next) {
    // Each object is a list of name components (schema, table); `main` is the only schema.
    auto *name_list = reinterpret_cast<duckdb_libpgquery::PGList *>(cell->data.ptr_value);
    for (auto *part = name_list->head; part != name_list->tail; part = part->next) {
      const std::string schema = reinterpret_cast<duckdb_libpgquery::PGValue *>(part->data.ptr_value)->val.str;
      if (StringUtil::Lower(schema) != "main") {
        throw BinderException(fmt::format("unknown schema {}: every table is in main", schema));
      }
    }
    auto *last = reinterpret_cast<duckdb_libpgquery::PGValue *>(name_list->tail->data.ptr_value);
    names.emplace_back(last->val.str);
  }

  return std::make_unique<DropStatement>(std::move(names), stmt->missing_ok, is_index);
}

}  // namespace bumblebee
