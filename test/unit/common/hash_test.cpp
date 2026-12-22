//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// hash_test.cpp
//
// Identification: test/unit/common/hash_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "common/hash.h"

#include <cmath>
#include <limits>
#include <unordered_set>

#include "gtest/gtest.h"

namespace bumblebee {

// Values that grouping treats as equal must share a hash.
TEST(HashTest, EqualFloatingPointValuesHashEqual) {
  EXPECT_EQ(Hash(0.0), Hash(-0.0));
  EXPECT_EQ(Hash(0.0F), Hash(-0.0F));
  const double nan = std::numeric_limits<double>::quiet_NaN();
  EXPECT_EQ(Hash(nan), Hash(std::copysign(nan, -1.0)));
  EXPECT_NE(Hash(nan), Hash(0.0));
}

// The hash tables take the slot from the low bits and the merge partition from the top ones. Whole
// numbers stored as DOUBLE have all-zero low bits, which once put every key of such a column into one
// slot (quadratic GROUP BY).
TEST(HashTest, WholeDoublesSpreadOverSlotsAndPartitions) {
  std::unordered_set<hash_t> slots;
  std::unordered_set<hash_t> partitions;
  for (int i = 0; i < 4096; i++) {
    slots.insert(Hash(static_cast<double>(i)) & 4095);
    partitions.insert(Hash(static_cast<double>(i)) >> 56);
  }
  EXPECT_GT(slots.size(), 2000U);
  EXPECT_EQ(partitions.size(), 256U);
}

}  // namespace bumblebee
