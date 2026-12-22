//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// date_trunc_expression.h
//
// Identification: src/include/execution/expressions/date_trunc_expression.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <vector>

#include "common/exception.h"
#include "execution/expressions/abstract_expression.h"
#include "fmt/format.h"
#include "type/date_part.h"

namespace bumblebee {

/**
 * `date_trunc('<unit>', arg)`: the start of the `unit` that `arg` falls in.
 *
 * A TIMESTAMP stays a TIMESTAMP. A DATE stays a DATE for a unit of a day or longer, and becomes a
 * TIMESTAMP (midnight) for a shorter one. (DuckDB also turns a TIMESTAMP into a DATE for a unit of a
 * day or longer; here the result keeps the argument's type.)
 */
class DateTruncExpression : public AbstractExpression {
 public:
  /**
   * @brief Construct `date_trunc(unit, arg)`.
   *
   * @param unit The unit to truncate to.
   * @param arg The argument. Must be a DATE or a TIMESTAMP.
   */
  DateTruncExpression(DatePart unit, const AbstractExpressionRef &arg)
      : AbstractExpression({arg}, Column::Make("<val>", ResultType(unit, *arg))), unit_{unit} {
    const auto type = GetChildAt(0)->GetReturnType().GetType();
    if (type != LogicalType::Date() && type != LogicalType::Timestamp()) {
      throw NotImplementedException(fmt::format("date_trunc takes a DATE or a TIMESTAMP, got {}", type.ToString()));
    }
    if (!IsTruncationUnit(unit)) {
      throw NotImplementedException(fmt::format("date_trunc cannot truncate to '{}'", DatePartName(unit)));
    }
  }

  auto ToString() const -> std::string override {
    return fmt::format("date_trunc('{}', {})", DatePartName(unit_), GetChildAt(0));
  }

  BUMBLEBEE_EXPR_CLONE_WITH_CHILDREN(DateTruncExpression);

  /** The unit to truncate to. */
  DatePart unit_;

 private:
  /** @return The type of `date_trunc(unit, arg)`. */
  static auto ResultType(DatePart unit, const AbstractExpression &arg) -> LogicalType {
    const bool keeps_date = arg.GetReturnType().GetType() == LogicalType::Date() && !IsTimeOfDayPart(unit);
    return keeps_date ? LogicalType::Date() : LogicalType::Timestamp();
  }
};

}  // namespace bumblebee
