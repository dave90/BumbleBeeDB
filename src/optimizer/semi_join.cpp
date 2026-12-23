//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// semi_join.cpp
//
// Identification: src/optimizer/semi_join.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <memory>
#include <utility>
#include <vector>

#include "catalog/schema.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/plans/filter_plan.h"
#include "execution/plans/hash_join_plan.h"
#include "execution/plans/nested_loop_join_plan.h"
#include "optimizer/optimizer.h"

namespace bumblebee {

/** @brief Do all columns of `expr` lie in [begin, end)? False if it reads none. */
static auto ReadsOnly(const AbstractExpressionRef &expr, size_t begin, size_t end, bool &any) -> bool {
  if (const auto *col = dynamic_cast<const ColumnValueExpression *>(expr.get()); col != nullptr) {
    any = true;
    return col->GetTupleIdx() == 0 && col->GetColIdx() >= begin && col->GetColIdx() < end;
  }
  for (const auto &child : expr->GetChildren()) {
    if (!ReadsOnly(child, begin, end, any)) {
      return false;
    }
  }
  return true;
}

/** @brief `expr` with every column index lowered by `offset`. */
static auto ShiftColumns(const AbstractExpressionRef &expr, size_t offset) -> AbstractExpressionRef {
  if (const auto *col = dynamic_cast<const ColumnValueExpression *>(expr.get()); col != nullptr) {
    return std::make_shared<ColumnValueExpression>(0, static_cast<uint32_t>(col->GetColIdx() - offset),
                                                   col->GetReturnType());
  }
  std::vector<AbstractExpressionRef> children;
  children.reserve(expr->GetChildren().size());
  for (const auto &child : expr->GetChildren()) {
    children.push_back(ShiftColumns(child, offset));
  }
  return expr->CloneWithChildren(std::move(children));
}

/**
 * @brief Apply the SEMI join `semi` inside `node` instead of above it.
 *
 * @param keys The join's left keys, over `node`'s output.
 * @return The new `node`, or nullptr if there is no join in it to get below.
 */
static auto PushSemiJoinInto(const HashJoinPlanNode &semi, const std::vector<AbstractExpressionRef> &keys,
                             const AbstractPlanNodeRef &node) -> AbstractPlanNodeRef {
  // A filter, and another SEMI/ANTI join, keep or drop whole rows of their (left) input, as this join does.
  const auto *other = dynamic_cast<const HashJoinPlanNode *>(node.get());
  const bool only_filters =
      node->GetType() == PlanType::Filter ||
      (other != nullptr && (other->GetJoinType() == JoinType::SEMI || other->GetJoinType() == JoinType::ANTI));
  if (only_filters) {
    auto children = node->GetChildren();
    children[0] = PushSemiJoinInto(semi, keys, children[0]);
    return children[0] == nullptr ? nullptr : AbstractPlanNodeRef(node->CloneWithChildren(std::move(children)));
  }

  const auto *join = dynamic_cast<const NestedLoopJoinPlanNode *>(node.get());
  if (join == nullptr || (join->GetJoinType() != JoinType::INNER && join->GetJoinType() != JoinType::LEFT)) {
    return nullptr;
  }
  const size_t left_width = join->GetLeftPlan()->OutputSchema().GetColumnCount();
  const size_t width = left_width + join->GetRightPlan()->OutputSchema().GetColumnCount();
  const auto all_in = [&keys](size_t begin, size_t end) {
    for (const auto &key : keys) {
      bool any = false;
      if (!ReadsOnly(key, begin, end, any) || !any) {
        return false;
      }
    }
    return true;
  };
  size_t side;
  size_t offset;
  if (all_in(0, left_width)) {
    side = 0;
    offset = 0;
  } else if (join->GetJoinType() == JoinType::INNER && all_in(left_width, width)) {
    side = 1;  // not for a LEFT join: a dropped right row would come back as a padded one
    offset = left_width;
  } else {
    return nullptr;
  }

  std::vector<AbstractExpressionRef> side_keys;
  side_keys.reserve(keys.size());
  for (const auto &key : keys) {
    side_keys.push_back(ShiftColumns(key, offset));
  }
  auto children = node->GetChildren();
  if (auto deeper = PushSemiJoinInto(semi, side_keys, children[side]); deeper != nullptr) {
    children[side] = std::move(deeper);
  } else {
    auto pushed = std::make_shared<HashJoinPlanNode>(semi);
    pushed->output_schema_ = children[side]->output_schema_;
    pushed->children_[0] = children[side];
    pushed->left_key_expressions_ = std::move(side_keys);
    children[side] = std::move(pushed);
  }
  return node->CloneWithChildren(std::move(children));
}

/**
 * @brief Move a SEMI join below the joins it sits on, onto the table its key comes from.
 *
 * The planner puts `k IN (SELECT ...)` above the whole FROM clause, so every row is joined before the
 * condition drops most of them. TPC-H q18 keeps 301 of 7.5M orders this way, and used to join all of
 * them with 30M lineitems first. Below the joins it is an input like any other to the join ordering.
 *
 * An ANTI join stays where it is: it usually keeps most rows, and the joins below may drop more.
 */
auto Optimizer::OptimizeSemiJoinPushDown(const AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  std::vector<AbstractPlanNodeRef> children;
  children.reserve(plan->GetChildren().size());
  for (const auto &child : plan->GetChildren()) {
    children.push_back(OptimizeSemiJoinPushDown(child));
  }
  AbstractPlanNodeRef node = plan->CloneWithChildren(std::move(children));
  const auto *join = dynamic_cast<const HashJoinPlanNode *>(node.get());
  if (join == nullptr || join->GetJoinType() != JoinType::SEMI) {
    return node;
  }
  auto pushed = PushSemiJoinInto(*join, join->LeftJoinKeyExpressions(), join->GetLeftPlan());
  return pushed != nullptr ? pushed : node;
}

/**
 * @brief Let a SEMI or ANTI join build its table on the left input when that is much the smaller one.
 *
 * It normally builds on the right, so `customer WHERE NOT EXISTS (... orders ...)` puts every order in a
 * hash table to look up a few customers. The sizes are guesses, hence the wide margin.
 *
 * NOT IN is left out: its NULL rules need the whole right side to be known before any row is looked up.
 */
auto Optimizer::OptimizeSemiJoinBuildSide(const AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  constexpr double MARGIN = 4;
  std::vector<AbstractPlanNodeRef> children;
  children.reserve(plan->GetChildren().size());
  for (const auto &child : plan->GetChildren()) {
    children.push_back(OptimizeSemiJoinBuildSide(child));
  }
  AbstractPlanNodeRef node = plan->CloneWithChildren(std::move(children));
  const auto *join = dynamic_cast<const HashJoinPlanNode *>(node.get());
  if (join == nullptr || join->residual_ != nullptr ||
      !(join->GetJoinType() == JoinType::SEMI || (join->GetJoinType() == JoinType::ANTI && !join->null_aware_))) {
    return node;
  }
  if (EstimatePlanSize(*join->GetLeftPlan()).rows_ * MARGIN > EstimatePlanSize(*join->GetRightPlan()).rows_) {
    return node;
  }
  auto flipped = std::make_shared<HashJoinPlanNode>(*join);
  flipped->build_left_ = true;
  return flipped;
}

}  // namespace bumblebee
