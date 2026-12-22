//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// case_expression.h
//
// Identification: src/include/execution/expressions/case_expression.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <utility>
#include <vector>

#include "common/macros.h"
#include "execution/expressions/abstract_expression.h"
#include "fmt/format.h"

namespace bumblebee {

/**
 * A searched `CASE WHEN c1 THEN r1 [WHEN c2 THEN r2 ...] ELSE e END`.
 *
 * Children, in evaluation order: c1, r1, c2, r2, ..., e. The ELSE is always there: the planner supplies
 * a NULL when the query has none, casts every result to the return type, and lowers the simple form
 * `CASE x WHEN v` to `x = v` conditions.
 *
 * Evaluation is lazy: a condition only sees the rows no earlier one matched, and a result only the rows
 * its own condition matched. That is part of the semantics (`CASE WHEN s <> '' THEN CAST(s AS INT) END`
 * must not cast the empty strings), not only an optimization.
 */
class CaseExpression : public AbstractExpression {
 public:
  /**
   * @brief Construct a CASE.
   *
   * @param children c1, r1, ..., e: an odd number, at least 3. Conditions are BOOLEAN, results `type`.
   * @param type The type of every result, and of the CASE.
   */
  CaseExpression(std::vector<AbstractExpressionRef> children, const LogicalType &type)
      : AbstractExpression(std::move(children), Column::Make("<val>", type)) {
    BUMBLEBEE_ASSERT(children_.size() >= 3 && children_.size() % 2 == 1, "a CASE is WHEN/THEN pairs plus an ELSE");
  }

  /** @return The number of WHEN/THEN pairs. */
  auto WhenCount() const -> size_t { return children_.size() / 2; }

  /** @return The condition of the i-th WHEN. */
  auto When(size_t i) const -> const AbstractExpression & { return *children_[2 * i]; }

  /** @return The result of the i-th WHEN. */
  auto Then(size_t i) const -> const AbstractExpression & { return *children_[2 * i + 1]; }

  /** @return The result of the rows no condition matched. */
  auto Else() const -> const AbstractExpression & { return *children_.back(); }

  auto ToString() const -> std::string override {
    std::string out = "CASE";
    for (size_t i = 0; i < WhenCount(); i++) {
      out += fmt::format(" WHEN {} THEN {}", When(i).ToString(), Then(i).ToString());
    }
    return out + fmt::format(" ELSE {} END", Else().ToString());
  }

  BUMBLEBEE_EXPR_CLONE_WITH_CHILDREN(CaseExpression);
};

}  // namespace bumblebee
