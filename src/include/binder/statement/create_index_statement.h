//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// create_index_statement.h
//
// Identification: src/include/binder/statement/create_index_statement.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <vector>

#include "binder/bound_statement.h"

namespace bumblebee {

/**
 * A bound CREATE INDEX statement.
 */
class CreateIndexStatement : public BoundStatement {
 public:
  /**
   * @brief Construct a bound CREATE INDEX.
   *
   * @param index The name of the new index.
   * @param table The table to index.
   * @param key_attrs The indexed columns, as positions in the table's schema.
   * @param if_not_exists When true, an existing index of that name is not an error.
   */
  CreateIndexStatement(std::string index, std::string table, std::vector<uint32_t> key_attrs, bool if_not_exists);

  std::string index_;
  std::string table_;
  std::vector<uint32_t> key_attrs_;
  bool if_not_exists_;

  auto ToString() const -> std::string override;
};

}  // namespace bumblebee
