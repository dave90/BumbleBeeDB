//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// bound_cte_ref.h
//
// Identification: src/include/binder/table_ref/bound_cte_ref.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <utility>

#include "binder/bound_table_ref.h"
#include "binder/table_ref/bound_subquery_ref.h"
#include "fmt/format.h"

namespace bumblebee {

/**
 * A reference to a CTE, e.g. the `x` in `WITH x AS (SELECT 1) SELECT * FROM x`.
 */
class BoundCTERef : public BoundTableRef {
 public:
  /**
   * @brief Construct a reference to a CTE.
   *
   * @param cte The CTE being referenced. Owned by the SELECT that declares it, which outlives this.
   * @param alias The name the reference is known by in the current scope.
   */
  explicit BoundCTERef(const BoundSubqueryRef &cte, std::string alias)
      : BoundTableRef(TableReferenceType::CTE), cte_(cte), alias_(std::move(alias)) {}

  auto ToString() const -> std::string override;

  /** The CTE being referenced. Never looked up again by name: another scope may not hold it, or may
   * hold another CTE of that name. */
  const BoundSubqueryRef &cte_;

  /** The name the reference is known by in the current scope. */
  std::string alias_;
};

}  // namespace bumblebee
