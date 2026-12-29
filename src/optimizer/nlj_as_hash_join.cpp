//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// nlj_as_hash_join.cpp
//
// Identification: src/optimizer/nlj_as_hash_join.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <memory>
#include <vector>

#include "catalog/schema.h"
#include "common/macros.h"
#include "execution/expressions/cast_expression.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/expressions/comparison_expression.h"
#include "execution/expressions/logic_expression.h"
#include "execution/plans/abstract_plan.h"
#include "execution/plans/hash_join_plan.h"
#include "execution/plans/nested_loop_join_plan.h"
#include "optimizer/optimizer.h"

namespace bumblebee {

auto Optimizer::KeyColumn(const AbstractExpression &expr) -> const ColumnValueExpression * {
  const auto *cast = dynamic_cast<const CastExpression *>(&expr);
  return dynamic_cast<const ColumnValueExpression *>(cast != nullptr ? cast->GetChildAt(0).get() : &expr);
}

/**
 * @brief `side` of an equality as a join key.
 *
 * All rows compute their key, also those that another condition keeps away from the comparison: `a.s <> 'x' AND
 * a.s = b.i`, or a WHERE above a LEFT join. So a string that is no number is no error here. It equals no number,
 * which as a key is a NULL. A CAST that the query has still fails.
 */
static auto MakeKey(const AbstractExpressionRef &side) -> AbstractExpressionRef {
  const auto *cast = dynamic_cast<const CastExpression *>(side.get());
  if (cast == nullptr || !cast->for_comparison_) {
    return side;
  }
  return std::make_shared<CastExpression>(cast->GetChildAt(0), cast->GetReturnType().GetType(), /*strict=*/false);
}

/**
 * @brief Add `conjunct` to the join keys if it is one.
 *
 * A key is a `<column> = <column>` comparison whose two sides come from different inputs. Either column may be cast,
 * as a string compared with a number is.
 *
 * @param left_keys Gets the left-hand key expression.
 * @param right_keys Gets the right-hand key expression, positionally matched.
 * @param conjunct One AND-ed term of the join predicate.
 * @return bool True if `conjunct` was a key.
 */
static auto ExtractKey(std::vector<AbstractExpressionRef> &left_keys, std::vector<AbstractExpressionRef> &right_keys,
                       const AbstractExpressionRef &conjunct) -> bool {
  const auto *cmp = dynamic_cast<const ComparisonExpression *>(conjunct.get());
  if (cmp == nullptr || cmp->comp_type_ != ComparisonType::Equal) {
    return false;
  }
  BUMBLEBEE_ASSERT(cmp->GetChildren().size() == 2, "a comparison must have exactly two children");

  const auto *lhs = Optimizer::KeyColumn(*cmp->GetChildAt(0));
  const auto *rhs = Optimizer::KeyColumn(*cmp->GetChildAt(1));
  // Both sides must be columns, and they must come from *different* inputs — an
  // equality between two columns of the same side is a filter, not a join key.
  if (lhs == nullptr || rhs == nullptr || lhs->GetTupleIdx() == rhs->GetTupleIdx()) {
    return false;
  }

  // The hash table compares bytes. Two numbers are brought to one type first (`CoerceJoinKeys`), a string and a DATE
  // are not.
  const auto is_string = [&](size_t side) {
    return cmp->GetChildAt(side)->GetReturnType().GetType().GetTypeId() == LogicalTypeId::STRING;
  };
  if (is_string(0) != is_string(1)) {
    return false;
  }

  // The predicate may be written either way round; normalize so the left key is
  // always the one addressing input 0.
  if (lhs->GetTupleIdx() == 0) {
    left_keys.push_back(MakeKey(cmp->GetChildAt(0)));
    right_keys.push_back(MakeKey(cmp->GetChildAt(1)));
  } else {
    left_keys.push_back(MakeKey(cmp->GetChildAt(1)));
    right_keys.push_back(MakeKey(cmp->GetChildAt(0)));
  }
  return true;
}

/** @brief Does `conjunct` compare a value that a CAST of the query computes, which may fail? */
static auto HasOwnCast(const AbstractExpressionRef &conjunct) -> bool {
  const auto &sides = conjunct->GetChildren();
  return std::any_of(sides.begin(), sides.end(), [](const auto &side) {
    const auto *cast = dynamic_cast<const CastExpression *>(side.get());
    return cast != nullptr && cast->strict_ && !cast->for_comparison_;
  });
}

/**
 * @brief Split the terms of an AND into the join keys and `residual`, the AND of everything else.
 *
 * A CAST of the query is a key only if it is the whole predicate. Next to another term it stays in the residual, which
 * tests the rows that the other term matched: the CAST may fail on the others.
 *
 * @param residual Null as long as every term so far was a key.
 */
static void SplitPredicate(const AbstractExpressionRef &predicate, std::vector<AbstractExpressionRef> &left_keys,
                           std::vector<AbstractExpressionRef> &right_keys, AbstractExpressionRef &residual,
                           bool whole = true) {
  if (const auto *logic = dynamic_cast<const LogicExpression *>(predicate.get());
      logic != nullptr && logic->logic_type_ == LogicType::And) {
    SplitPredicate(logic->GetChildAt(0), left_keys, right_keys, residual, /*whole=*/false);
    SplitPredicate(logic->GetChildAt(1), left_keys, right_keys, residual, /*whole=*/false);
    return;
  }
  if ((!whole && HasOwnCast(predicate)) || !ExtractKey(left_keys, right_keys, predicate)) {
    residual = residual == nullptr ? predicate : std::make_shared<LogicExpression>(residual, predicate, LogicType::And);
  }
}

/**
 * @brief Turn a NestedLoopJoin with at least one AND-ed key equality into a HashJoin.
 *
 * A nested loop join is quadratic; a hash join is linear in the size of the probe side. The other
 * terms of the predicate become the join's residual, tested on the rows whose keys match. A join
 * without a key stays as it is: `a.x = b.x OR a.y = b.y` cannot be answered from a single hash table.
 */
auto Optimizer::OptimizeNLJAsHashJoin(const AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  std::vector<AbstractPlanNodeRef> children;
  children.reserve(plan->GetChildren().size());
  for (const auto &child : plan->GetChildren()) {
    children.emplace_back(OptimizeNLJAsHashJoin(child));
  }
  auto optimized_plan = plan->CloneWithChildren(std::move(children));

  if (optimized_plan->GetType() != PlanType::NestedLoopJoin) {
    return optimized_plan;
  }

  const auto &nlj_plan = dynamic_cast<const NestedLoopJoinPlanNode &>(*optimized_plan);
  BUMBLEBEE_ENSURE(nlj_plan.children_.size() == 2, "NestedLoopJoin should have exactly two children.");

  const auto join_type = nlj_plan.GetJoinType();
  if (nlj_plan.predicate_ == nullptr) {
    return optimized_plan;
  }

  std::vector<AbstractExpressionRef> left_keys;
  std::vector<AbstractExpressionRef> right_keys;
  AbstractExpressionRef residual;
  SplitPredicate(nlj_plan.predicate_, left_keys, right_keys, residual);
  if (left_keys.empty() || (residual != nullptr && join_type != JoinType::INNER && join_type != JoinType::LEFT)) {
    return optimized_plan;
  }

  auto join =
      std::make_shared<HashJoinPlanNode>(std::make_shared<Schema>(nlj_plan.OutputSchema()), nlj_plan.children_[0],
                                         nlj_plan.children_[1], std::move(left_keys), std::move(right_keys), join_type);
  join->residual_ = std::move(residual);
  return join;
}

}  // namespace bumblebee
