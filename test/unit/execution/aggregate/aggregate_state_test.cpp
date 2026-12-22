//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// aggregate_state_test.cpp
//
// Identification: test/unit/execution/aggregate/aggregate_state_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/aggregate/aggregate_state.h"

#include "gtest/gtest.h"
#include "type/vector/selection_vector.h"

namespace bumblebee {

// COUNT needs only the validity of its argument: a VARCHAR column, which cannot be read as a number,
// is counted in every encoding.
TEST(AggregateStateTest, CountOverStringsReadsOnlyValidity) {
  const LogicalType string_type(LogicalTypeId::STRING);
  const LogicalType int_type(LogicalTypeId::INTEGER);
  Vector flat{string_type, 4};
  flat.SetValue(0, Value("not a number"));
  flat.SetValue(1, Value::Null(string_type));
  flat.SetValue(2, Value(""));
  flat.SetValue(3, Value("a string that is not inlined"));

  AggregateAccumulator count(AggregationType::CountAggregate);
  count.UpdateVector(flat, 4);
  EXPECT_EQ(count.Finalize(int_type).GetAs<int32_t>(), 3);

  SelectionVector sel(3);  // the NULL row twice, one string
  sel.SetIndex(0, 1);
  sel.SetIndex(1, 3);
  sel.SetIndex(2, 1);
  Vector dictionary{flat, sel, 3};
  count.UpdateVector(dictionary, 3);
  EXPECT_EQ(count.Finalize(int_type).GetAs<int32_t>(), 4);

  Vector constant{Value("k")};
  count.UpdateVector(constant, 5);
  Vector null_constant{Value::Null(string_type)};
  count.UpdateVector(null_constant, 5);
  EXPECT_EQ(count.Finalize(int_type).GetAs<int32_t>(), 9);
}

}  // namespace bumblebee
