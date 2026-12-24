//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// drop_statement.h
//
// Identification: src/include/binder/statement/drop_statement.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <vector>

#include "binder/bound_statement.h"

namespace bumblebee {

/**
 * A bound DROP TABLE or DROP INDEX statement. May name several tables (`DROP TABLE a, b`); `if_exists_` is set
 * by `DROP TABLE IF EXISTS`, which turns a missing table into a no-op instead of an error.
 */
class DropStatement : public BoundStatement {
 public:
  /**
   * @brief Construct a bound DROP TABLE or DROP INDEX.
   *
   * @param names The names of the tables or indexes to drop.
   * @param if_exists When true, a missing one is not an error.
   * @param is_index Whether they are indexes.
   */
  DropStatement(std::vector<std::string> names, bool if_exists, bool is_index = false);

  /** The tables or indexes to drop. */
  std::vector<std::string> names_;

  /** When true (`IF EXISTS`), dropping a missing table is a no-op rather than an error. */
  bool if_exists_;

  /** True for DROP INDEX. */
  bool is_index_;

  auto ToString() const -> std::string override;
};

}  // namespace bumblebee
