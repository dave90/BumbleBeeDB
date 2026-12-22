//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// expression_factory.cpp
//
// Identification: src/planner/expression_factory.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "binder/expressions/bound_case.h"
#include "binder/expressions/bound_func_call.h"
#include "common/exception.h"
#include "execution/expressions/abstract_expression.h"
#include "execution/expressions/arithmetic_expression.h"
#include "execution/expressions/case_expression.h"
#include "execution/expressions/cast_expression.h"
#include "execution/expressions/comparison_expression.h"
#include "execution/expressions/constant_value_expression.h"
#include "execution/expressions/date_part_expression.h"
#include "execution/expressions/date_trunc_expression.h"
#include "execution/expressions/like_expression.h"
#include "execution/expressions/logic_expression.h"
#include "execution/expressions/regexp_replace_expression.h"
#include "execution/expressions/string_expression.h"
#include "execution/expressions/to_timestamp_expression.h"
#include "execution/plans/aggregation_plan.h"
#include "fmt/format.h"
#include "planner/planner.h"

namespace bumblebee {

auto Planner::GetAggCallFromFactory(const std::string &func_name, std::vector<AbstractExpressionRef> args)
    -> std::tuple<AggregationType, std::vector<AbstractExpressionRef>> {
  if (args.empty() && func_name == "count_star") {
    return {AggregationType::CountStarAggregate, {}};
  }
  if (args.size() == 1) {
    auto expr = std::move(args[0]);
    if (func_name == "min") {
      return {AggregationType::MinAggregate, {std::move(expr)}};
    }
    if (func_name == "max") {
      return {AggregationType::MaxAggregate, {std::move(expr)}};
    }
    if (func_name == "sum") {
      return {AggregationType::SumAggregate, {std::move(expr)}};
    }
    if (func_name == "avg") {
      return {AggregationType::AvgAggregate, {std::move(expr)}};
    }
    if (func_name == "count") {
      return {AggregationType::CountAggregate, {std::move(expr)}};
    }
  }
  throw PlannerException(fmt::format("no aggregate {} taking {} argument(s)", func_name, args.size()));
}

auto Planner::GetBinaryExpressionFromFactory(const std::string &op_name, AbstractExpressionRef left,
                                             AbstractExpressionRef right) -> AbstractExpressionRef {
  if (op_name == "=" || op_name == "==") {
    return std::make_shared<ComparisonExpression>(std::move(left), std::move(right), ComparisonType::Equal);
  }
  if (op_name == "!=" || op_name == "<>") {
    return std::make_shared<ComparisonExpression>(std::move(left), std::move(right), ComparisonType::NotEqual);
  }
  if (op_name == "<") {
    return std::make_shared<ComparisonExpression>(std::move(left), std::move(right), ComparisonType::LessThan);
  }
  if (op_name == "<=") {
    return std::make_shared<ComparisonExpression>(std::move(left), std::move(right),
                                                  ComparisonType::LessThanOrEqual);
  }
  if (op_name == ">") {
    return std::make_shared<ComparisonExpression>(std::move(left), std::move(right), ComparisonType::GreaterThan);
  }
  if (op_name == ">=") {
    return std::make_shared<ComparisonExpression>(std::move(left), std::move(right),
                                                  ComparisonType::GreaterThanOrEqual);
  }
  if (op_name == "+") {
    return std::make_shared<ArithmeticExpression>(std::move(left), std::move(right), ArithmeticType::Plus);
  }
  if (op_name == "-") {
    return std::make_shared<ArithmeticExpression>(std::move(left), std::move(right), ArithmeticType::Minus);
  }
  if (op_name == "*") {
    return std::make_shared<ArithmeticExpression>(std::move(left), std::move(right), ArithmeticType::Multiply);
  }
  if (op_name == "/") {
    return std::make_shared<ArithmeticExpression>(std::move(left), std::move(right), ArithmeticType::Divide);
  }
  if (op_name == "and") {
    return std::make_shared<LogicExpression>(std::move(left), std::move(right), LogicType::And);
  }
  if (op_name == "or") {
    return std::make_shared<LogicExpression>(std::move(left), std::move(right), LogicType::Or);
  }
  // libpg_query names LIKE "~~" and NOT LIKE "!~~".
  if (op_name == "~~") {
    return std::make_shared<LikeExpression>(std::move(left), std::move(right), /*negated=*/false);
  }
  if (op_name == "!~~") {
    return std::make_shared<LikeExpression>(std::move(left), std::move(right), /*negated=*/true);
  }
  throw PlannerException(fmt::format("the binary operator {} cannot be planned", op_name));
}

/** @brief Fail unless the call has exactly `expected` arguments. */
static void CheckArgCount(const std::string &func_name, const std::vector<AbstractExpressionRef> &args,
                          size_t expected) {
  if (args.size() != expected) {
    throw PlannerException(fmt::format("{} takes exactly {} argument{}, got {}", func_name, expected,
                                       expected == 1 ? "" : "s", args.size()));
  }
}

/** @brief Type an untyped NULL argument as `target`; any other argument passes through. */
static auto TypeNullArg(AbstractExpressionRef arg, const LogicalType &target) -> AbstractExpressionRef {
  if (arg->GetReturnType().GetType().GetTypeId() != LogicalTypeId::UNKNOWN) {
    return arg;
  }
  return std::make_shared<ConstantValueExpression>(Value::Null(target));
}

/**
 * @brief Read the unit of `date_trunc` / `date_part`, which must be a string literal: it decides the
 * result type, and resolving it here keeps the per-row work free of string comparisons.
 */
static auto DatePartFromArg(const std::string &func_name, const AbstractExpressionRef &arg) -> DatePart {
  const auto *constant = dynamic_cast<const ConstantValueExpression *>(arg.get());
  if (constant == nullptr || constant->val_.IsNull() ||
      constant->val_.GetType() != LogicalType(LogicalTypeId::STRING)) {
    throw PlannerException(fmt::format("the unit of {} must be a string literal", func_name));
  }
  const auto name = constant->val_.GetString();
  const auto part = TryParseDatePart(name);
  if (!part.has_value()) {
    throw PlannerException(fmt::format("'{}' is not a date part {} knows", name, func_name));
  }
  return *part;
}

/** @brief Widen an integer argument to BIGINT, strictly: a UBIGINT beyond its range is an error. */
static auto IntegerArgAsBigint(const std::string &func_name, AbstractExpressionRef arg) -> AbstractExpressionRef {
  const auto type = arg->GetReturnType().GetType();
  switch (type.GetTypeId()) {
    case LogicalTypeId::BIGINT:
      return arg;
    case LogicalTypeId::TINYINT:
    case LogicalTypeId::SMALLINT:
    case LogicalTypeId::INTEGER:
    case LogicalTypeId::UTINYINT:
    case LogicalTypeId::USMALLINT:
    case LogicalTypeId::UINTEGER:
    case LogicalTypeId::UBIGINT:
      return std::make_shared<CastExpression>(std::move(arg), LogicalType(LogicalTypeId::BIGINT), /*strict=*/true);
    default:
      throw PlannerException(fmt::format("{} takes an integer, got {}", func_name, type.ToString()));
  }
}

/** @return The value of `arg` if it is a constant, else nullptr. */
static auto ConstantArg(const AbstractExpressionRef &arg) -> const Value * {
  const auto *constant = dynamic_cast<const ConstantValueExpression *>(arg.get());
  return constant == nullptr ? nullptr : &constant->val_;
}

/** @brief Plan `regexp_replace(str, pattern, replacement [, options])`. */
static auto MakeRegexpReplace(std::vector<AbstractExpressionRef> args) -> AbstractExpressionRef {
  if (args.size() != 3 && args.size() != 4) {
    throw PlannerException(fmt::format("regexp_replace takes 3 or 4 arguments, got {}", args.size()));
  }
  const LogicalType string_type(LogicalTypeId::STRING);
  bool has_null = false;
  for (auto &arg : args) {
    arg = TypeNullArg(std::move(arg), string_type);
    const auto *value = ConstantArg(arg);
    has_null = has_null || (value != nullptr && value->IsNull());
  }
  std::string options;
  if (args.size() == 4) {
    const auto *value = ConstantArg(args[3]);
    if (value == nullptr || value->GetType() != string_type) {
      throw PlannerException("the options of regexp_replace must be a string literal");
    }
    options = has_null ? "" : value->GetString();
  }
  auto call = std::make_shared<RegexpReplaceExpression>(std::move(args[0]), std::move(args[1]), std::move(args[2]),
                                                        std::move(options));
  // As in DuckDB, a NULL argument decides the result before the pattern and the options are looked at.
  if (has_null) {
    return std::make_shared<ConstantValueExpression>(Value::Null(string_type));
  }
  // Report an invalid literal pattern now, even if no row ever reaches it.
  if (const auto *pattern = ConstantArg(call->GetChildAt(1)); pattern != nullptr) {
    RegexpReplacer(call->options_).SetPattern(pattern->GetString());
  }
  return call;
}

auto Planner::GetFuncCallFromFactory(const std::string &func_name, std::vector<AbstractExpressionRef> args)
    -> AbstractExpressionRef {
  if (func_name == "lower" || func_name == "upper" || func_name == "length") {
    CheckArgCount(func_name, args, 1);
    const auto type = func_name == "lower"   ? StringExpressionType::Lower
                      : func_name == "upper" ? StringExpressionType::Upper
                                             : StringExpressionType::Length;
    return std::make_shared<StringExpression>(TypeNullArg(std::move(args[0]), LogicalType(LogicalTypeId::STRING)),
                                              type);
  }
  // The parser spells `extract(minute FROM ts)` as date_part('minute', ts).
  if (func_name == "date_part") {
    CheckArgCount(func_name, args, 2);
    const auto part = DatePartFromArg(func_name, args[0]);
    return std::make_shared<DatePartExpression>(part, TypeNullArg(std::move(args[1]), LogicalType::Timestamp()));
  }
  if (func_name == "date_trunc") {
    CheckArgCount(func_name, args, 2);
    const auto unit = DatePartFromArg(func_name, args[0]);
    return std::make_shared<DateTruncExpression>(unit, TypeNullArg(std::move(args[1]), LogicalType::Timestamp()));
  }
  if (func_name == "to_timestamp") {
    CheckArgCount(func_name, args, 1);
    auto seconds = TypeNullArg(std::move(args[0]), LogicalType(LogicalTypeId::BIGINT));
    return std::make_shared<ToTimestampExpression>(IntegerArgAsBigint(func_name, std::move(seconds)));
  }
  if (func_name == "regexp_replace") {
    return MakeRegexpReplace(std::move(args));
  }
  throw PlannerException(fmt::format("the function {} cannot be planned", func_name));
}

/** @brief Bring `arg` to `target`: an untyped NULL is typed, anything else of another type is cast. */
static auto CastToType(AbstractExpressionRef arg, const LogicalType &target) -> AbstractExpressionRef {
  arg = TypeNullArg(std::move(arg), target);
  if (arg->GetReturnType().GetType() == target) {
    return arg;
  }
  // Strict, because the implicit cast is a no-op between types of the same width: it would not rescale
  // a DECIMAL, and it would turn a malformed string into a NULL.
  return std::make_shared<CastExpression>(std::move(arg), target, /*strict=*/true);
}

auto Planner::PlanCase(const BoundCase &expr, const std::vector<AbstractPlanNodeRef> &children)
    -> AbstractExpressionRef {
  // In order, conditions and results alike: this is what pairs each aggregate placeholder with its call.
  std::vector<AbstractExpressionRef> planned;
  planned.reserve(expr.children_.size());
  for (const auto &child : expr.children_) {
    planned.push_back(std::get<1>(PlanExpression(*child, children)));
  }
  LogicalType type(LogicalTypeId::UNKNOWN);
  const auto is_condition = [&planned](size_t i) { return i % 2 == 0 && i + 1 < planned.size(); };
  for (size_t i = 0; i < planned.size(); i++) {
    if (!is_condition(i)) {
      type = LogicalType::CommonType(type, planned[i]->GetReturnType().GetType());
    }
  }
  if (type.GetTypeId() == LogicalTypeId::UNKNOWN) {
    type = LogicalType(LogicalTypeId::INTEGER);  // every result is NULL: any type will do
  }
  for (size_t i = 0; i < planned.size(); i++) {
    planned[i] = CastToType(std::move(planned[i]), is_condition(i) ? LogicalType(LogicalTypeId::BOOLEAN) : type);
  }
  return std::make_shared<CaseExpression>(std::move(planned), type);
}

auto Planner::PlanFuncCall(const BoundFuncCall &expr, const std::vector<AbstractPlanNodeRef> &children)
    -> AbstractExpressionRef {
  std::vector<AbstractExpressionRef> args;
  args.reserve(expr.args_.size());
  for (const auto &arg : expr.args_) {
    auto [_, arg_expr] = PlanExpression(*arg, children);
    args.push_back(std::move(arg_expr));
  }
  return GetFuncCallFromFactory(expr.func_name_, std::move(args));
}

}  // namespace bumblebee
