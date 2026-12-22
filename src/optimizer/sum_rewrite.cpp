//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// sum_rewrite.cpp
//
// Identification: src/optimizer/sum_rewrite.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "execution/expressions/arithmetic_expression.h"
#include "execution/expressions/cast_expression.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/expressions/constant_value_expression.h"
#include "execution/plans/aggregation_plan.h"
#include "execution/plans/projection_plan.h"
#include "optimizer/optimizer.h"

namespace bumblebee {

/** One `SUM(column + offset)`; a plain `SUM(column)` has offset 0. */
struct ShiftedSum {
  AbstractExpressionRef column_;
  uint32_t col_idx_;
  int64_t offset_;
};

/**
 * @brief True for integers of at most 32 bits.
 *
 * With both the column and the constant this narrow, `offset * COUNT(column)` stays far inside
 * BIGINT, so the rewrite cannot introduce an overflow the original sum did not have.
 */
static auto IsNarrowInteger(const LogicalType &type) -> bool {
  switch (type.GetTypeId()) {
    case LogicalTypeId::TINYINT:
    case LogicalTypeId::SMALLINT:
    case LogicalTypeId::INTEGER:
    case LogicalTypeId::UTINYINT:
    case LogicalTypeId::USMALLINT:
    case LogicalTypeId::UINTEGER:
      return true;
    default:
      return false;
  }
}

/** @return `expr` as a narrow-integer column reference, or nullptr. */
static auto AsNarrowColumn(const AbstractExpressionRef &expr) -> const ColumnValueExpression * {
  const auto *column = dynamic_cast<const ColumnValueExpression *>(expr.get());
  return column != nullptr && IsNarrowInteger(column->GetReturnType().GetType()) ? column : nullptr;
}

/** @return `expr` as a non-NULL narrow-integer literal, or nullopt. */
static auto AsNarrowConstant(const AbstractExpressionRef &expr) -> std::optional<int64_t> {
  const auto *constant = dynamic_cast<const ConstantValueExpression *>(expr.get());
  if (constant == nullptr || constant->val_.IsNull() || !IsNarrowInteger(constant->val_.GetType())) {
    return std::nullopt;
  }
  return constant->val_.CastAs(LogicalType(LogicalTypeId::BIGINT)).GetAs<int64_t>();
}

/** @brief Match the argument of a SUM against `x`, `x + k`, `k + x` and `x - k`. */
static auto MatchShiftedSum(const AbstractExpressionRef &arg) -> std::optional<ShiftedSum> {
  if (const auto *column = AsNarrowColumn(arg); column != nullptr) {
    return ShiftedSum{arg, column->GetColIdx(), 0};
  }
  const auto *arith = dynamic_cast<const ArithmeticExpression *>(arg.get());
  if (arith == nullptr ||
      (arith->compute_type_ != ArithmeticType::Plus && arith->compute_type_ != ArithmeticType::Minus)) {
    return std::nullopt;
  }
  const auto &left = arith->GetChildAt(0);
  const auto &right = arith->GetChildAt(1);
  if (const auto *column = AsNarrowColumn(left); column != nullptr) {
    if (const auto k = AsNarrowConstant(right); k.has_value()) {
      return ShiftedSum{left, column->GetColIdx(), arith->compute_type_ == ArithmeticType::Plus ? *k : -*k};
    }
  }
  if (const auto *column = AsNarrowColumn(right); column != nullptr && arith->compute_type_ == ArithmeticType::Plus) {
    if (const auto k = AsNarrowConstant(left); k.has_value()) {
      return ShiftedSum{right, column->GetColIdx(), *k};
    }
  }
  return std::nullopt;
}

/** @brief Find the non-DISTINCT `(type, column)` among the aggregates kept so far, or append it. @return Its index. */
static auto FindOrAddAggregate(std::vector<AbstractExpressionRef> &aggregates, std::vector<AggregationType> &agg_types,
                               std::vector<bool> &distinct, AggregationType type, const ShiftedSum &sum) -> uint32_t {
  for (uint32_t i = 0; i < aggregates.size(); i++) {
    const auto *column = dynamic_cast<const ColumnValueExpression *>(aggregates[i].get());
    if (!distinct[i] && agg_types[i] == type && column != nullptr && column->GetColIdx() == sum.col_idx_) {
      return i;
    }
  }
  aggregates.push_back(sum.column_);
  agg_types.push_back(type);
  distinct.push_back(false);
  return static_cast<uint32_t>(aggregates.size() - 1);
}

/** @brief The rewrite of one aggregation, or nullptr when it would not reduce the aggregate count. */
static auto RewriteShiftedSums(const AggregationPlanNode &agg) -> AbstractPlanNodeRef {
  const auto &old_aggregates = agg.GetAggregates();
  const auto &old_types = agg.GetAggregateTypes();
  const auto &old_distinct = agg.GetDistinct();

  /** Where one original aggregate's value comes from in the new aggregation. */
  struct Source {
    uint32_t agg_idx_;
    uint32_t count_idx_{0};
    int64_t offset_{0};
  };
  std::vector<AbstractExpressionRef> aggregates;
  std::vector<AggregationType> agg_types;
  std::vector<bool> distinct;
  std::vector<Source> sources;
  sources.reserve(old_aggregates.size());
  for (size_t i = 0; i < old_aggregates.size(); i++) {
    // SUM(DISTINCT x + k) adds k once per distinct value, so COUNT(x) would be the wrong factor.
    const auto sum = old_types[i] == AggregationType::SumAggregate && !old_distinct[i]
                         ? MatchShiftedSum(old_aggregates[i])
                         : std::nullopt;
    if (!sum.has_value()) {
      aggregates.push_back(old_aggregates[i]);
      agg_types.push_back(old_types[i]);
      distinct.push_back(old_distinct[i]);
      sources.push_back({static_cast<uint32_t>(aggregates.size() - 1)});
      continue;
    }
    Source source{FindOrAddAggregate(aggregates, agg_types, distinct, AggregationType::SumAggregate, *sum)};
    if (sum->offset_ != 0) {
      source.count_idx_ = FindOrAddAggregate(aggregates, agg_types, distinct, AggregationType::CountAggregate, *sum);
      source.offset_ = sum->offset_;
    }
    sources.push_back(source);
  }
  if (aggregates.size() >= old_aggregates.size()) {
    return nullptr;
  }

  const auto group_count = static_cast<uint32_t>(agg.GetGroupBys().size());
  auto schema =
      std::make_shared<const Schema>(AggregationPlanNode::InferAggSchema(agg.GetGroupBys(), aggregates, agg_types));
  const auto output = [&](uint32_t idx) -> AbstractExpressionRef {
    return std::make_shared<ColumnValueExpression>(0, idx, schema->GetColumn(idx));
  };
  std::vector<AbstractExpressionRef> exprs;
  exprs.reserve(group_count + sources.size());
  for (uint32_t i = 0; i < group_count; i++) {
    exprs.push_back(output(i));
  }
  const LogicalType bigint(LogicalTypeId::BIGINT);
  for (const auto &source : sources) {
    auto value = output(group_count + source.agg_idx_);
    if (source.offset_ != 0) {
      // COUNT is an INTEGER: widen it first, or the product would wrap at 32 bits.
      auto count = std::make_shared<CastExpression>(output(group_count + source.count_idx_), bigint);
      auto shift = std::make_shared<ArithmeticExpression>(
          std::move(count), std::make_shared<ConstantValueExpression>(Value(source.offset_)), ArithmeticType::Multiply);
      value = std::make_shared<ArithmeticExpression>(std::move(value), std::move(shift), ArithmeticType::Plus);
    }
    exprs.push_back(std::move(value));
  }
  auto new_agg = std::make_shared<AggregationPlanNode>(
      schema, agg.GetChildPlan(), agg.GetGroupBys(), std::move(aggregates), std::move(agg_types), std::move(distinct));
  return std::make_shared<ProjectionPlanNode>(agg.output_schema_, std::move(exprs), std::move(new_agg));
}

/**
 * @brief Compute `SUM(x + k)` as `SUM(x) + k * COUNT(x)` when several sums share a column.
 *
 * `SELECT SUM(x), SUM(x + 1), ..., SUM(x + 89)` otherwise evaluates 89 additions and 90 sums per
 * row; rewritten, it needs one SUM and one COUNT per row, and the rest is arithmetic on the result.
 * COUNT(x) — not COUNT(*) — because `x + k` is NULL, and so skipped by SUM, exactly where x is. An
 * empty or all-NULL input keeps its NULL result: SUM(x) is NULL and NULL + anything is NULL.
 *
 * The one visible difference: `x + k` wraps at the INTEGER range when evaluated per row, while the
 * rewritten form gives the mathematically correct sum.
 */
auto Optimizer::OptimizeSumRewrite(const AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  std::vector<AbstractPlanNodeRef> children;
  children.reserve(plan->GetChildren().size());
  for (const auto &child : plan->GetChildren()) {
    children.emplace_back(OptimizeSumRewrite(child));
  }
  AbstractPlanNodeRef optimized_plan = plan->CloneWithChildren(std::move(children));
  if (optimized_plan->GetType() != PlanType::Aggregation) {
    return optimized_plan;
  }
  auto rewritten = RewriteShiftedSums(dynamic_cast<const AggregationPlanNode &>(*optimized_plan));
  return rewritten != nullptr ? rewritten : optimized_plan;
}

}  // namespace bumblebee
