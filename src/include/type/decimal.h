//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// decimal.h
//
// Identification: src/include/type/decimal.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

#include "common/config.h"

namespace bumblebee {

/**
 * The DECIMAL helpers.
 *
 * A DECIMAL is stored as an integer scaled by 10^scale — the width decides which integer
 * width backs it — so rendering one is a matter of putting the point back in.
 */
class Decimal {
 public:
  /** The widest decimal that fits in each backing integer. */
  static constexpr uint8_t MAX_WIDTH_INT16 = 4;
  static constexpr uint8_t MAX_WIDTH_INT32 = 9;
  static constexpr uint8_t MAX_WIDTH_INT64 = 18;
  static constexpr uint8_t MAX_WIDTH_INT128 = 38;
  static constexpr uint8_t MAX_WIDTH_DECIMAL = MAX_WIDTH_INT64;

  /** @brief Render the decimal backed by `value` with `scale` digits after the point. */
  static auto ToString(int16_t value, uint8_t scale) -> std::string;
  static auto ToString(int32_t value, uint8_t scale) -> std::string;
  static auto ToString(int64_t value, uint8_t scale) -> std::string;

  /**
   * @brief Parse `[+-]digits[.digits][e[+-]digits]`, surrounding spaces allowed, as a DECIMAL.
   *
   * Digits beyond `scale` are rounded to nearest, halves away from zero.
   *
   * @param buf The bytes to parse.
   * @param len The number of bytes.
   * @param width The total digits of the target, at most MAX_WIDTH_DECIMAL.
   * @param scale The digits after the point of the target.
   * @param[out] result The backing integer: the value times 10^scale.
   * @param[out] error What went wrong, when the parse fails (may be nullptr).
   * @return True when the whole input is a number that fits in `width` digits.
   */
  static auto TryParse(const char *buf, idx_t len, int width, int scale, int64_t &result, const char **error) -> bool;
};

}  // namespace bumblebee
