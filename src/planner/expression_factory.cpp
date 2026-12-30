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

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <limits>
#include <optional>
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
#include "execution/expressions/column_value_expression.h"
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
#include "execution/plans/projection_plan.h"
#include "fmt/format.h"
#include "planner/planner.h"
#include "type/vector/operations/vector_operations.h"
#include "type/vector/vector.h"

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

/** @brief Type an untyped NULL argument as `target`; any other argument passes through. */
static auto TypeNullArg(AbstractExpressionRef arg, const LogicalType &target) -> AbstractExpressionRef {
  if (arg->GetReturnType().GetType().GetTypeId() != LogicalTypeId::UNKNOWN) {
    return arg;
  }
  return std::make_shared<ConstantValueExpression>(Value::Null(target));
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

/** @return The constant `arg` as a constant of the type `target`, or nullptr if it cannot be cast. */
static auto FoldCast(const ConstantValueExpression &arg, const LogicalType &target) -> AbstractExpressionRef {
  Vector source(arg.val_);
  Vector result(target, 1);
  if (!VectorOperations::TryCast(source, result, 1, nullptr)) {
    return nullptr;
  }
  return std::make_shared<ConstantValueExpression>(result.GetValue(0));
}

/** @brief `CastToType`, but a constant is cast right away if it can be: one that cannot fails when it is evaluated. */
static auto CastAndFold(AbstractExpressionRef arg, const LogicalType &target) -> AbstractExpressionRef {
  auto cast = CastToType(arg, target);
  const auto *constant = dynamic_cast<const ConstantValueExpression *>(arg.get());
  if (cast == arg || constant == nullptr || constant->val_.IsNull()) {
    return cast;
  }
  auto folded = FoldCast(*constant, target);
  return folded == nullptr ? cast : folded;
}

/** @return How many digits after the decimal point the number `text` spells needs, as in 2 for '0.250' and '25e-2'. */
static auto FractionDigits(const std::string &text) -> int64_t {
  constexpr int64_t FAR_BEYOND_ANY_SCALE = 1'000'000;
  const auto exponent_at = std::min(text.find_first_of("eE"), text.size());
  const auto point = text.find('.');
  int64_t digits = 0;
  if (point < exponent_at) {
    // The last digit that is not a zero, or the point itself.
    digits = static_cast<int64_t>(text.find_last_not_of(" 0", exponent_at - 1) - point);
  }
  if (exponent_at < text.size()) {
    const int64_t exponent = std::strtoll(text.c_str() + exponent_at + 1, nullptr, 10);
    digits -= std::clamp(exponent, -FAR_BEYOND_ANY_SCALE, FAR_BEYOND_ANY_SCALE);
  }
  return digits;
}

/**
 * @brief The string constant `text` as the number it spells, to compare it with a number of the type `type`.
 *
 * It gets the type `type` if that holds the number exactly, so that no column has to be cast. If not, a wider
 * type: `i < '9.5'` and `i < '99999999999'` mean what they mean without the quotes.
 *
 * @return A constant, or nullptr if the string is no number.
 */
static auto NumberFromString(const ConstantValueExpression &text, const LogicalType &type) -> AbstractExpressionRef {
  const auto digits = FractionDigits(text.val_.GetString());
  std::vector<LogicalType> exact;
  int64_t scale = 0;
  switch (type.GetTypeId()) {
    case LogicalTypeId::DOUBLE:
      break;
    case LogicalTypeId::FLOAT:
      // A FLOAT is never exact: '0.1' has to become the value that a FLOAT column holds for 0.1.
      scale = std::numeric_limits<int64_t>::max();
      exact = {type};
      break;
    case LogicalTypeId::DECIMAL:
      scale = type.GetDecimalData().scale_;
      exact = {type, LogicalType::Decimal(LogicalType::MAX_DECIMAL_WIDTH_INT64, type.GetDecimalData().scale_)};
      break;
    case LogicalTypeId::UBIGINT:
      exact = {type};
      break;
    default:
      exact = {type, LogicalType(LogicalTypeId::BIGINT)};
      break;
  }
  if (digits <= scale) {
    for (const auto &candidate : exact) {
      if (auto number = FoldCast(text, candidate); number != nullptr) {
        return number;
      }
    }
  }
  if (type.GetTypeId() == LogicalTypeId::DECIMAL && digits <= LogicalType::MAX_DECIMAL_WIDTH_INT64) {
    // Exact as well: the executor compares DECIMALs of all scales by value.
    const LogicalType own =
        LogicalType::Decimal(LogicalType::MAX_DECIMAL_WIDTH_INT64, static_cast<int>(std::max<int64_t>(digits, 0)));
    if (auto number = FoldCast(text, own); number != nullptr) {
      return number;
    }
  }
  return FoldCast(text, LogicalType(LogicalTypeId::DOUBLE));
}

/** @brief If the other operands are DECIMALs, make the literals with a point exact too: they are DOUBLEs so far. */
static void CompareLiteralsAsDecimals(std::vector<AbstractExpressionRef> &operands) {
  const auto digits_of = [](const AbstractExpressionRef &operand) {
    const auto *constant = dynamic_cast<const ConstantValueExpression *>(operand.get());
    return constant == nullptr ? std::string() : constant->digits_;
  };
  LogicalType rest(LogicalTypeId::UNKNOWN);
  for (const auto &operand : operands) {
    if (const auto type = operand->GetReturnType().GetType(); type.IsNumeric() && digits_of(operand).empty()) {
      rest = LogicalType::CommonType(rest, type);
    }
  }
  if (rest.GetTypeId() != LogicalTypeId::DECIMAL) {
    return;
  }
  for (auto &operand : operands) {
    if (const auto digits = digits_of(operand); !digits.empty()) {
      operand = NumberFromString(ConstantValueExpression(Value{digits}), rest);
    }
  }
}

/** @return The type in which strings that are only known at run time are compared with a number of the type `type`. */
static auto StringComparisonType(const LogicalType &type) -> LogicalType {
  constexpr int MAX_EXACT_WIDTH = 15;  // a DOUBLE tells all numbers of that many digits apart
  switch (type.GetTypeId()) {
    case LogicalTypeId::FLOAT:
    case LogicalTypeId::BIGINT:
    case LogicalTypeId::UBIGINT:
      return type;
    case LogicalTypeId::DECIMAL:
      if (type.GetDecimalData().width_ > MAX_EXACT_WIDTH) {
        return LogicalType::Decimal(LogicalType::MAX_DECIMAL_WIDTH_INT64, type.GetDecimalData().scale_);
      }
      break;
    default:
      break;
  }
  return LogicalType(LogicalTypeId::DOUBLE);
}

auto Planner::PlanCondition(AbstractExpressionRef expr) -> AbstractExpressionRef {
  return CastAndFold(std::move(expr), LogicalType(LogicalTypeId::BOOLEAN));
}

/** @return Whether the values of `expr` have the type `id`. */
static auto HasType(const AbstractExpressionRef &expr, LogicalTypeId id) -> bool {
  return expr->GetReturnType().GetType().GetTypeId() == id;
}

/** @brief Cast `arg`, marked as a cast that the query does not have. */
static auto CastForComparison(AbstractExpressionRef arg, const LogicalType &target, bool strict = true)
    -> AbstractExpressionRef {
  auto cast = std::make_shared<CastExpression>(std::move(arg), target, strict);
  cast->for_comparison_ = true;
  return cast;
}

/** @brief Cast the strings among `operands` to numbers. The common type of the other operands is `number`. */
static void CastStringsToNumbers(std::vector<AbstractExpressionRef> &operands, const LogicalType &number) {
  for (auto &operand : operands) {
    if (!HasType(operand, LogicalTypeId::STRING)) {
      continue;
    }
    const auto *constant = dynamic_cast<const ConstantValueExpression *>(operand.get());
    if (constant == nullptr || constant->val_.IsNull()) {
      operand = CastForComparison(std::move(operand), StringComparisonType(number));
      continue;
    }
    auto value = NumberFromString(*constant, number);
    operand = value != nullptr ? std::move(value) : CastForComparison(std::move(operand), number);
  }
}

void Planner::CastComparedStrings(std::vector<AbstractExpressionRef> &operands) {
  CompareLiteralsAsDecimals(operands);
  const auto has = [&](LogicalTypeId id) {
    return std::any_of(operands.begin(), operands.end(), [id](const auto &operand) { return HasType(operand, id); });
  };
  if (!has(LogicalTypeId::STRING)) {
    return;
  }
  LogicalType number(LogicalTypeId::UNKNOWN);
  for (const auto &operand : operands) {
    if (const auto type = operand->GetReturnType().GetType(); type.IsNumeric()) {
      number = LogicalType::CommonType(number, type);
    }
  }
  if (number.GetTypeId() != LogicalTypeId::UNKNOWN) {
    CastStringsToNumbers(operands, number);
    return;
  }
  if (!has(LogicalTypeId::BOOLEAN)) {
    return;
  }
  for (auto &operand : operands) {
    if (!HasType(operand, LogicalTypeId::STRING)) {
      continue;
    }
    const LogicalType boolean(LogicalTypeId::BOOLEAN);
    const bool constant = dynamic_cast<const ConstantValueExpression *>(operand.get()) != nullptr;
    operand = constant ? CastAndFold(std::move(operand), boolean) : CastForComparison(std::move(operand), boolean);
  }
}

/** @brief Is `expr` a constant that a DOUBLE holds exactly? */
static auto IsExactDouble(const AbstractExpressionRef &expr) -> bool {
  constexpr int64_t MAX_EXACT = int64_t{1} << 53;
  const auto *constant = dynamic_cast<const ConstantValueExpression *>(expr.get());
  if (constant == nullptr || constant->val_.IsNull() || !HasType(expr, LogicalTypeId::BIGINT)) {
    return false;
  }
  const auto value = constant->val_.GetAs<int64_t>();
  return value >= -MAX_EXACT && value <= MAX_EXACT;
}

/**
 * @brief Compare a string that is only known at run time with a number of a type whose values a DOUBLE may confuse.
 *
 * As DOUBLEs first, which any number can be: '9.50' is none of the other type. Two numbers that are the same DOUBLE are
 * then compared in the other type, where a string that has no value in it is a NULL.
 *
 * @return The comparison, or nullptr if the operands are others.
 */
static auto CompareExactly(const std::vector<AbstractExpressionRef> &operands, ComparisonType type)
    -> AbstractExpressionRef {
  const LogicalType real(LogicalTypeId::DOUBLE);
  const size_t text = HasType(operands[0], LogicalTypeId::STRING) ? 0 : 1;
  const auto &number = operands[1 - text];
  const auto number_type = number->GetReturnType().GetType();
  if (!HasType(operands[text], LogicalTypeId::STRING) || !number_type.IsNumeric() ||
      dynamic_cast<const ConstantValueExpression *>(operands[text].get()) != nullptr) {
    return nullptr;
  }
  const auto exact = StringComparisonType(number_type);
  if (exact == real || exact.GetTypeId() == LogicalTypeId::FLOAT) {
    return nullptr;
  }
  const auto compare_as = [&](const LogicalType &common, bool strict, ComparisonType comparison) {
    std::vector<AbstractExpressionRef> sides(2);
    sides[text] = CastForComparison(operands[text], common, strict);
    sides[1 - text] = number_type == common ? number : CastForComparison(number, common);
    return std::make_shared<ComparisonExpression>(std::move(sides[0]), std::move(sides[1]), comparison);
  };
  auto as_double = compare_as(real, /*strict=*/true, type);
  if (IsExactDouble(number)) {
    return as_double;
  }
  auto as_exact = compare_as(exact, /*strict=*/false, type);
  if (type == ComparisonType::Equal) {
    return std::make_shared<LogicExpression>(std::move(as_double), std::move(as_exact),
                                             LogicType::And);  // two join keys
  }
  std::vector<AbstractExpressionRef> branches{compare_as(real, /*strict=*/true, ComparisonType::Equal),
                                              std::move(as_exact), std::move(as_double)};
  return std::make_shared<CaseExpression>(std::move(branches), LogicalType(LogicalTypeId::BOOLEAN));
}

/** @brief Make a string cast for a comparison a NULL, not an error, if it fails. */
static auto WithoutError(AbstractExpressionRef key) -> AbstractExpressionRef {
  const auto *cast = dynamic_cast<const CastExpression *>(key.get());
  if (cast == nullptr || !cast->for_comparison_) {
    return key;
  }
  return CastForComparison(cast->GetChildAt(0), cast->GetReturnType().GetType(), /*strict=*/false);
}

void Planner::CastSubqueryKey(AbstractExpressionRef &left_key, AbstractPlanNodeRef &subplan, uint32_t column,
                              bool null_aware) {
  const auto &columns = subplan->OutputSchema().GetColumns();
  std::vector<AbstractExpressionRef> keys{left_key,
                                          std::make_shared<ColumnValueExpression>(0, column, columns[column])};
  CastComparedStrings(keys);
  if (!null_aware) {
    keys = {WithoutError(keys[0]), WithoutError(keys[1])};
  }
  left_key = keys[0];
  if (HasType(keys[1], columns[column].GetType().GetTypeId())) {
    return;
  }
  // Below the join, not in its key: the optimizer moves a join whose keys are plain columns.
  std::vector<AbstractExpressionRef> exprs;
  std::vector<std::string> names;
  for (uint32_t i = 0; i < columns.size(); i++) {
    exprs.push_back(i == column ? keys[1] : std::make_shared<ColumnValueExpression>(0, i, columns[i]));
    names.push_back(columns[i].GetName());
  }
  auto schema = std::make_shared<Schema>(
      ProjectionPlanNode::RenameSchema(ProjectionPlanNode::InferProjectionSchema(exprs), names));
  subplan = std::make_shared<ProjectionPlanNode>(std::move(schema), std::move(exprs), std::move(subplan));
}

/** @return The comparison `op_name` names, if it names one. */
static auto ComparisonFromName(const std::string &op_name) -> std::optional<ComparisonType> {
  if (op_name == "=" || op_name == "==") {
    return ComparisonType::Equal;
  }
  if (op_name == "!=" || op_name == "<>") {
    return ComparisonType::NotEqual;
  }
  if (op_name == "<") {
    return ComparisonType::LessThan;
  }
  if (op_name == "<=") {
    return ComparisonType::LessThanOrEqual;
  }
  if (op_name == ">") {
    return ComparisonType::GreaterThan;
  }
  if (op_name == ">=") {
    return ComparisonType::GreaterThanOrEqual;
  }
  return std::nullopt;
}

auto Planner::GetBinaryExpressionFromFactory(const std::string &op_name, AbstractExpressionRef left,
                                             AbstractExpressionRef right) -> AbstractExpressionRef {
  if (const auto comparison = ComparisonFromName(op_name); comparison.has_value()) {
    std::vector<AbstractExpressionRef> operands{std::move(left), std::move(right)};
    if (auto exact = CompareExactly(operands, *comparison); exact != nullptr) {
      return exact;
    }
    CastComparedStrings(operands);
    return std::make_shared<ComparisonExpression>(std::move(operands[0]), std::move(operands[1]), *comparison);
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
    return std::make_shared<LogicExpression>(PlanCondition(std::move(left)), PlanCondition(std::move(right)),
                                             LogicType::And);
  }
  if (op_name == "or") {
    return std::make_shared<LogicExpression>(PlanCondition(std::move(left)), PlanCondition(std::move(right)),
                                             LogicType::Or);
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

auto Planner::PlanCase(const BoundCase &expr, const std::vector<AbstractPlanNodeRef> &children)
    -> AbstractExpressionRef {
  // In order, conditions and results alike: this is what pairs each aggregate placeholder with its call.
  std::vector<AbstractExpressionRef> planned;
  planned.reserve(expr.children_.size());
  for (const auto &child : expr.children_) {
    planned.push_back(std::get<1>(PlanExpression(*child, children)));
  }
  std::vector<LogicalType> types;
  const auto is_condition = [&planned](size_t i) { return i % 2 == 0 && i + 1 < planned.size(); };
  for (size_t i = 0; i < planned.size(); i++) {
    if (!is_condition(i)) {
      types.push_back(planned[i]->GetReturnType().GetType());
    }
  }
  auto type = LogicalType::CommonType(types);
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
