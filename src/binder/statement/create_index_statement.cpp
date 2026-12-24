//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// create_index_statement.cpp
//
// Identification: src/binder/statement/create_index_statement.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "binder/statement/create_index_statement.h"

#include <string>
#include <utility>
#include <vector>

#include "fmt/format.h"
#include "fmt/ranges.h"

namespace bumblebee {

CreateIndexStatement::CreateIndexStatement(std::string index, std::string table, std::vector<uint32_t> key_attrs,
                                           bool if_not_exists)
    : BoundStatement(StatementType::CREATE_INDEX_STATEMENT),
      index_(std::move(index)),
      table_(std::move(table)),
      key_attrs_(std::move(key_attrs)),
      if_not_exists_(if_not_exists) {}

auto CreateIndexStatement::ToString() const -> std::string {
  return fmt::format("BoundCreateIndex {{\n  index={}\n  table={}\n  key_attrs={}\n  if_not_exists={}\n}}", index_,
                     table_, key_attrs_, if_not_exists_);
}

}  // namespace bumblebee
