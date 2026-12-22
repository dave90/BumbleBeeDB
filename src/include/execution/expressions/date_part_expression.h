//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// date_part_expression.h
//
// Identification: src/include/execution/expressions/date_part_expression.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <utility>
#include <vector>

#include "common/exception.h"
#include "execution/expressions/abstract_expression.h"
#include "fmt/format.h"
#include "type/date_part.h"

namespace bumblebee {

/**
 * `extract(<part> FROM arg)`, also spelled `date_part('<part>', arg)`.
 *
 * Every part is a BIGINT, except `epoch` which is a DOUBLE: the seconds with their fraction.
 */
class DatePartExpression : public AbstractExpression {
 public:
  /**
   * @brief Construct `date_part(part, arg)`.
   *
   * @param part The field to extract.
   * @param arg The argument. Must be a DATE or a TIMESTAMP.
   */
  DatePartExpression(DatePart part, AbstractExpressionRef arg)
      : AbstractExpression({std::move(arg)},
                           Column::Make("<val>", LogicalType(part == DatePart::Epoch ? LogicalTypeId::DOUBLE
                                                                                     : LogicalTypeId::BIGINT))),
        part_{part} {
    const auto type = GetChildAt(0)->GetReturnType().GetType();
    if (type != LogicalType::Date() && type != LogicalType::Timestamp()) {
      throw NotImplementedException(
          fmt::format("extract / date_part takes a DATE or a TIMESTAMP, got {}", type.ToString()));
    }
  }

  auto ToString() const -> std::string override {
    return fmt::format("date_part('{}', {})", DatePartName(part_), GetChildAt(0));
  }

  BUMBLEBEE_EXPR_CLONE_WITH_CHILDREN(DatePartExpression);

  /** The field to extract. */
  DatePart part_;
};

}  // namespace bumblebee
