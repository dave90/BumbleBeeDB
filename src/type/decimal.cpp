//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// decimal.cpp
//
// Identification: src/type/decimal.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "type/decimal.h"

#include <algorithm>
#include <memory>

#include "common/numeric_utils.h"
#include "common/util/string_util.h"

namespace bumblebee {

/**
 * @brief Render the decimal backed by `value` at the given scale.
 *
 * @tparam SIGNED The backing integer type.
 * @tparam UNSIGNED Its unsigned counterpart, which the formatter works in.
 * @param value The backing integer.
 * @param scale The number of digits after the point.
 * @return std::string The rendering.
 */
template <class SIGNED, class UNSIGNED>
static auto TemplatedDecimalToString(SIGNED value, uint8_t scale) -> std::string {
  auto len = DecimalToString::DecimalLength<SIGNED, UNSIGNED>(value, scale);
  auto data = std::make_unique_for_overwrite<char[]>(len + 1);
  DecimalToString::FormatDecimal<SIGNED, UNSIGNED>(value, scale, data.get(), len);
  return {data.get(), static_cast<std::size_t>(len)};
}

auto Decimal::ToString(int16_t value, uint8_t scale) -> std::string {
  return TemplatedDecimalToString<int16_t, uint16_t>(value, scale);
}

auto Decimal::ToString(int32_t value, uint8_t scale) -> std::string {
  return TemplatedDecimalToString<int32_t, uint32_t>(value, scale);
}

auto Decimal::ToString(int64_t value, uint8_t scale) -> std::string {
  return TemplatedDecimalToString<int64_t, uint64_t>(value, scale);
}

auto Decimal::TryParse(const char *buf, idx_t len, int width, int scale, int64_t &result, const char **error) -> bool {
  const auto fail = [error](const char *message) {
    if (error != nullptr) {
      *error = message;
    }
    return false;
  };
  constexpr const char *NOT_A_NUMBER = "the string is not a valid number";

  while (len > 0 && StringUtil::CharacterIsSpace(*buf)) {
    buf++;
    len--;
  }
  while (len > 0 && StringUtil::CharacterIsSpace(buf[len - 1])) {
    len--;
  }
  idx_t pos = 0;
  const bool negative = len > 0 && buf[0] == '-';
  if (len > 0 && (buf[0] == '-' || buf[0] == '+')) {
    pos++;
  }
  const auto skip_digits = [&]() {
    const auto start = pos;
    while (pos < len && StringUtil::CharacterIsDigit(buf[pos])) {
      pos++;
    }
    return pos - start;
  };
  const char *integer = buf + pos;
  const auto integer_len = static_cast<int64_t>(skip_digits());
  const char *fraction = nullptr;
  int64_t fraction_len = 0;
  if (pos < len && buf[pos] == '.') {
    pos++;
    fraction = buf + pos;
    fraction_len = static_cast<int64_t>(skip_digits());
  }
  if (integer_len + fraction_len == 0) {
    return fail(NOT_A_NUMBER);
  }
  int64_t exponent = 0;
  if (pos < len && (buf[pos] == 'e' || buf[pos] == 'E')) {
    pos++;
    const bool negative_exponent = pos < len && buf[pos] == '-';
    if (pos < len && (buf[pos] == '-' || buf[pos] == '+')) {
      pos++;
    }
    const auto start = pos;
    if (skip_digits() == 0) {
      return fail(NOT_A_NUMBER);
    }
    constexpr int64_t EXPONENT_CAP = 1'000'000'000'000;  // far beyond any string's digits, and no overflow
    for (auto i = start; i < pos; i++) {
      exponent = std::min<int64_t>(exponent * 10 + (buf[i] - '0'), EXPONENT_CAP);
    }
    exponent = negative_exponent ? -exponent : exponent;
  }
  if (pos != len) {
    return fail(NOT_A_NUMBER);
  }

  // The backing integer is the first `keep` digits of integer+fraction (zero-padded), rounded by the next.
  const auto digit_count = integer_len + fraction_len;
  const auto digit = [&](int64_t i) -> int64_t {
    return (i < integer_len ? integer[i] : fraction[i - integer_len]) - '0';
  };
  const auto limit = NumericHelper::POWERS_OF_TEN[width];
  const auto keep = integer_len + exponent + scale;
  int64_t value = 0;
  for (int64_t i = 0; i < keep; i++) {
    if (i >= digit_count && value == 0) {
      break;  // zero, however large the exponent
    }
    if (value >= limit / 10) {  // before the multiplication, which could overflow
      return fail("the value is out of range");
    }
    value = value * 10 + (i < digit_count ? digit(i) : 0);
  }
  if (keep >= 0 && keep < digit_count && digit(keep) >= 5 && ++value >= limit) {
    return fail("the value is out of range");
  }
  result = negative ? -value : value;
  return true;
}

}  // namespace bumblebee
