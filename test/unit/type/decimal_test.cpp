//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// decimal_test.cpp
//
// Identification: test/unit/type/decimal_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "type/decimal.h"

#include <cstdint>
#include <limits>
#include <string>

#include "gtest/gtest.h"

namespace bumblebee {

/** The smallest integer of each type has no positive counterpart. Printing -32768 once crashed. */
TEST(DecimalTest, RendersTheLimitsOfEachType) {
  using Int16 = std::numeric_limits<int16_t>;
  using Int32 = std::numeric_limits<int32_t>;
  using Int64 = std::numeric_limits<int64_t>;
  EXPECT_EQ(Decimal::ToString(Int16::min(), 0), "-32768");
  EXPECT_EQ(Decimal::ToString(Int16::min(), 2), "-327.68");
  EXPECT_EQ(Decimal::ToString(Int16::min(), 4), "-3.2768");
  EXPECT_EQ(Decimal::ToString(Int16::max(), 2), "327.67");
  EXPECT_EQ(Decimal::ToString(Int32::min(), 2), "-21474836.48");
  EXPECT_EQ(Decimal::ToString(Int32::max(), 9), "2.147483647");
  EXPECT_EQ(Decimal::ToString(Int64::min(), 0), "-9223372036854775808");
  EXPECT_EQ(Decimal::ToString(Int64::min(), 18), "-9.223372036854775808");
  EXPECT_EQ(Decimal::ToString(Int64::max(), 2), "92233720368547758.07");
}

TEST(DecimalTest, RendersSmallNumbers) {
  EXPECT_EQ(Decimal::ToString(int16_t{0}, 2), "0.00");
  EXPECT_EQ(Decimal::ToString(int16_t{-5}, 2), "-0.05");
  EXPECT_EQ(Decimal::ToString(int32_t{-105}, 2), "-1.05");
}

static auto Parses(const std::string &text, int width, int scale, int64_t &result) -> bool {
  return Decimal::TryParse(text.data(), text.size(), width, scale, result, /*error=*/nullptr);
}

/** A 19th digit can overflow an int64 and wrap around to a number that looks small enough. */
TEST(DecimalTest, RefusesOneDigitTooMany) {
  int64_t result = 0;
  for (const std::string text : {"1000000000000000000", "9223372036854775807", "9223372036854775808",
                                 "9999999999999999999", "99999999999999999999999999", "999999999999999999.5"}) {
    for (const std::string sign : {"", "-"}) {
      EXPECT_FALSE(Parses(sign + text, 18, 0, result)) << sign << text;
    }
  }
  EXPECT_FALSE(Parses("99.98", 18, 17, result));
  EXPECT_FALSE(Parses("9999999999999.5", 18, 6, result));
  EXPECT_TRUE(Parses("-999999999999999999.4", 18, 0, result));
  EXPECT_EQ(result, -999999999999999999);
  EXPECT_TRUE(Parses("0.00", 4, 2, result));
  EXPECT_EQ(result, 0);
}

}  // namespace bumblebee
