//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// drop_statement.cpp
//
// Identification: src/binder/statement/drop_statement.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "binder/statement/drop_statement.h"

#include <string>
#include <utility>
#include <vector>

#include "fmt/format.h"
#include "fmt/ranges.h"

namespace bumblebee {

DropStatement::DropStatement(std::vector<std::string> names, bool if_exists, bool is_index)
    : BoundStatement(StatementType::DROP_STATEMENT),
      names_(std::move(names)),
      if_exists_(if_exists),
      is_index_(is_index) {}

auto DropStatement::ToString() const -> std::string {
  return fmt::format("BoundDrop {{\n  {}={}\n  if_exists={}\n}}", is_index_ ? "indexes" : "tables", names_, if_exists_);
}

}  // namespace bumblebee
