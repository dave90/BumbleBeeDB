//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// to_timestamp_expression.h
//
// Identification: src/include/execution/expressions/to_timestamp_expression.h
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

namespace bumblebee {

/**
 * `to_timestamp(seconds)`: Unix seconds to a TIMESTAMP, in UTC.
 */
class ToTimestampExpression : public AbstractExpression {
 public:
  /**
   * @brief Construct `to_timestamp(seconds)`.
   *
   * @param seconds The seconds since 1970-01-01 00:00:00. Must be a BIGINT.
   */
  explicit ToTimestampExpression(AbstractExpressionRef seconds)
      : AbstractExpression({std::move(seconds)}, Column::Make("<val>", LogicalType::Timestamp())) {
    if (GetChildAt(0)->GetReturnType().GetType() != LogicalType(LogicalTypeId::BIGINT)) {
      throw NotImplementedException("to_timestamp takes a BIGINT");
    }
  }

  auto ToString() const -> std::string override { return fmt::format("to_timestamp({})", GetChildAt(0)); }

  BUMBLEBEE_EXPR_CLONE_WITH_CHILDREN(ToTimestampExpression);
};

}  // namespace bumblebee
