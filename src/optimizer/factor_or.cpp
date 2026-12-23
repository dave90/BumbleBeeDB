//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// factor_or.cpp
//
// Identification: src/optimizer/factor_or.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <memory>
#include <typeinfo>
#include <utility>
#include <vector>

#include "execution/expressions/arithmetic_expression.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/expressions/comparison_expression.h"
#include "execution/expressions/constant_value_expression.h"
#include "execution/expressions/in_expression.h"
#include "execution/expressions/like_expression.h"
#include "execution/expressions/logic_expression.h"
#include "execution/plans/filter_plan.h"
#include "execution/plans/nested_loop_join_plan.h"
#include "optimizer/optimizer.h"

namespace bumblebee {

/** @brief Are the two expressions surely the same? Node types not listed here never are. */
static auto SameExpression(const AbstractExpressionRef &a, const AbstractExpressionRef &b) -> bool {
  const auto &x = *a;
  const auto &y = *b;
  if (typeid(x) != typeid(y) || x.GetChildren().size() != y.GetChildren().size() ||
      !(x.GetReturnType().GetType() == y.GetReturnType().GetType())) {
    return false;
  }
  bool same;
  if (const auto *col = dynamic_cast<const ColumnValueExpression *>(&x); col != nullptr) {
    const auto &other = dynamic_cast<const ColumnValueExpression &>(y);
    same = col->GetTupleIdx() == other.GetTupleIdx() && col->GetColIdx() == other.GetColIdx();
  } else if (const auto *constant = dynamic_cast<const ConstantValueExpression *>(&x); constant != nullptr) {
    const auto &other = dynamic_cast<const ConstantValueExpression &>(y);
    same = !constant->val_.IsNull() && !other.val_.IsNull() && constant->val_ == other.val_;
  } else if (const auto *cmp = dynamic_cast<const ComparisonExpression *>(&x); cmp != nullptr) {
    same = cmp->comp_type_ == dynamic_cast<const ComparisonExpression &>(y).comp_type_;
  } else if (const auto *in = dynamic_cast<const InExpression *>(&x); in != nullptr) {
    same = in->negated_ == dynamic_cast<const InExpression &>(y).negated_;
  } else if (const auto *like = dynamic_cast<const LikeExpression *>(&x); like != nullptr) {
    same = like->negated_ == dynamic_cast<const LikeExpression &>(y).negated_;
  } else if (const auto *logic = dynamic_cast<const LogicExpression *>(&x); logic != nullptr) {
    same = logic->logic_type_ == dynamic_cast<const LogicExpression &>(y).logic_type_;
  } else if (const auto *arith = dynamic_cast<const ArithmeticExpression *>(&x); arith != nullptr) {
    same = arith->compute_type_ == dynamic_cast<const ArithmeticExpression &>(y).compute_type_;
  } else {
    same = false;
  }
  for (size_t i = 0; same && i < x.GetChildren().size(); i++) {
    same = SameExpression(x.GetChildAt(i), y.GetChildAt(i));
  }
  return same;
}

/** @brief Break a tree of `type` nodes (ANDs, or ORs) into its terms. */
static void SplitTerms(const AbstractExpressionRef &expr, LogicType type, std::vector<AbstractExpressionRef> &out) {
  if (const auto *logic = dynamic_cast<const LogicExpression *>(expr.get());
      logic != nullptr && logic->logic_type_ == type) {
    SplitTerms(logic->GetChildAt(0), type, out);
    SplitTerms(logic->GetChildAt(1), type, out);
    return;
  }
  out.push_back(expr);
}

static auto JoinTerms(const std::vector<AbstractExpressionRef> &terms, LogicType type) -> AbstractExpressionRef {
  auto result = terms[0];
  for (size_t i = 1; i < terms.size(); i++) {
    result = std::make_shared<LogicExpression>(result, terms[i], type);
  }
  return result;
}

/**
 * @brief Rewrite an OR whose branches share terms: `(a AND x) OR (a AND y)` is `a AND (x OR y)`.
 *
 * Holds for NULLs too: AND distributes over OR in three-valued logic.
 *
 * @param out Gets the shared terms, then what is left of the OR, if anything.
 * @return False, with `out` untouched, if the branches share nothing.
 */
static auto FactorOr(const AbstractExpressionRef &expr, std::vector<AbstractExpressionRef> &out) -> bool {
  std::vector<AbstractExpressionRef> branches;
  SplitTerms(expr, LogicType::Or, branches);
  if (branches.size() < 2) {
    return false;
  }
  std::vector<std::vector<AbstractExpressionRef>> terms(branches.size());
  for (size_t b = 0; b < branches.size(); b++) {
    SplitTerms(branches[b], LogicType::And, terms[b]);
  }
  const auto same_as = [](const AbstractExpressionRef &term) {
    return [&term](const AbstractExpressionRef &other) { return SameExpression(term, other); };
  };
  std::vector<AbstractExpressionRef> shared;
  for (const auto &term : terms[0]) {
    const bool everywhere = std::all_of(terms.begin() + 1, terms.end(), [&](const auto &branch) {
      return std::any_of(branch.begin(), branch.end(), same_as(term));
    });
    if (everywhere && std::none_of(shared.begin(), shared.end(), same_as(term))) {
      shared.push_back(term);
    }
  }
  if (shared.empty()) {
    return false;
  }
  out.insert(out.end(), shared.begin(), shared.end());
  std::vector<AbstractExpressionRef> rest;
  for (auto &branch : terms) {
    std::erase_if(branch, [&](const auto &term) { return std::any_of(shared.begin(), shared.end(), same_as(term)); });
    if (branch.empty()) {
      return true;  // `a OR (a AND y)` is `a`
    }
    rest.push_back(JoinTerms(branch, LogicType::And));
  }
  out.push_back(JoinTerms(rest, LogicType::Or));
  return true;
}

/** @brief `predicate` with every AND-ed OR factored, or nullptr if there was nothing to do. */
static auto FactorPredicate(const AbstractExpressionRef &predicate) -> AbstractExpressionRef {
  if (predicate == nullptr || !LogicExpression::HasOrPredicate(predicate)) {
    return nullptr;
  }
  std::vector<AbstractExpressionRef> conjuncts;
  SplitTerms(predicate, LogicType::And, conjuncts);
  std::vector<AbstractExpressionRef> factored;
  bool changed = false;
  for (const auto &conjunct : conjuncts) {
    if (FactorOr(conjunct, factored)) {
      changed = true;
    } else {
      factored.push_back(conjunct);
    }
  }
  return changed ? JoinTerms(factored, LogicType::And) : nullptr;
}

/**
 * @brief Pull the conditions shared by every branch of an OR out of it.
 *
 * TPC-H q19 repeats the ship mode, the ship instructions and (in the official text) the join key in
 * each of its three branches. Inside the OR they are tested once per branch on every row, and the key
 * cannot serve a hash join; outside they filter the scan first.
 */
auto Optimizer::OptimizeFactorOr(const AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  std::vector<AbstractPlanNodeRef> children;
  children.reserve(plan->GetChildren().size());
  for (const auto &child : plan->GetChildren()) {
    children.push_back(OptimizeFactorOr(child));
  }
  AbstractPlanNodeRef node = plan->CloneWithChildren(std::move(children));
  if (const auto *filter = dynamic_cast<const FilterPlanNode *>(node.get()); filter != nullptr) {
    if (auto factored = FactorPredicate(filter->GetPredicate()); factored != nullptr) {
      return std::make_shared<FilterPlanNode>(filter->output_schema_, std::move(factored), filter->GetChildPlan());
    }
  } else if (const auto *join = dynamic_cast<const NestedLoopJoinPlanNode *>(node.get()); join != nullptr) {
    if (auto factored = FactorPredicate(join->Predicate()); factored != nullptr) {
      return std::make_shared<NestedLoopJoinPlanNode>(join->output_schema_, join->GetLeftPlan(), join->GetRightPlan(),
                                                      std::move(factored), join->GetJoinType());
    }
  }
  return node;
}

}  // namespace bumblebee
