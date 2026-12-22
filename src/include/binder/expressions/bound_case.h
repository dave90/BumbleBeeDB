//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// bound_case.h
//
// Identification: src/include/binder/expressions/bound_case.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "binder/bound_expression.h"

namespace bumblebee {

/**
 * A bound `CASE WHEN c1 THEN r1 ... ELSE e END`. The simple form (`CASE x WHEN v ...`) is bound as the
 * searched one with `x = v` conditions, and a missing ELSE as a NULL.
 */
class BoundCase : public BoundExpression {
 public:
  /**
   * @brief Construct a bound CASE.
   *
   * @param children c1, r1, c2, r2, ..., e.
   */
  explicit BoundCase(std::vector<std::unique_ptr<BoundExpression>> children)
      : BoundExpression(ExpressionType::CASE), children_(std::move(children)) {}

  auto ToString() const -> std::string override {
    std::string out = "CASE";
    for (size_t i = 0; i + 1 < children_.size(); i += 2) {
      out += fmt::format(" WHEN {} THEN {}", children_[i], children_[i + 1]);
    }
    return out + fmt::format(" ELSE {} END", children_.back());
  }

  auto HasAggregation() const -> bool override {
    return std::any_of(children_.begin(), children_.end(), [](const auto &child) { return child->HasAggregation(); });
  }

  /** c1, r1, c2, r2, ..., e: the order every walk must follow (it numbers the aggregate calls). */
  std::vector<std::unique_ptr<BoundExpression>> children_;
};

}  // namespace bumblebee
