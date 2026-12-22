//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// regexp_replace_expression.h
//
// Identification: src/include/execution/expressions/regexp_replace_expression.h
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
#include "type/regexp_replacer.h"

namespace bumblebee {

/** `regexp_replace(str, pattern, replacement [, options])`. Children: the first three arguments. */
class RegexpReplaceExpression : public AbstractExpression {
 public:
  /**
   * @brief Construct `regexp_replace(str, pattern, replacement, option_letters)`.
   *
   * @param str The string to search. The first three arguments must be strings.
   * @param pattern The regular expression.
   * @param replacement What replaces a match.
   * @param option_letters The options, see RegexpReplaceOptions. Empty for the defaults.
   */
  RegexpReplaceExpression(AbstractExpressionRef str, AbstractExpressionRef pattern, AbstractExpressionRef replacement,
                          std::string option_letters)
      : AbstractExpression({std::move(str), std::move(pattern), std::move(replacement)},
                           Column::Make("<val>", LogicalType(LogicalTypeId::STRING))),
        options_{RegexpReplaceOptions::Parse(option_letters)},
        option_letters_{std::move(option_letters)} {
    for (const auto &child : children_) {
      const auto type = child->GetReturnType().GetType();
      if (type != LogicalType(LogicalTypeId::STRING)) {
        throw NotImplementedException(fmt::format("regexp_replace takes strings, got {}", type.ToString()));
      }
    }
  }

  auto ToString() const -> std::string override {
    const auto options = option_letters_.empty() ? "" : fmt::format(", '{}'", option_letters_);
    return fmt::format("regexp_replace({}, {}, {}{})", GetChildAt(0), GetChildAt(1), GetChildAt(2), options);
  }

  BUMBLEBEE_EXPR_CLONE_WITH_CHILDREN(RegexpReplaceExpression);

  /** The parsed options. */
  RegexpReplaceOptions options_;

 private:
  /** The options as written, for ToString(). */
  std::string option_letters_;
};

}  // namespace bumblebee
