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

}  // namespace bumblebee
