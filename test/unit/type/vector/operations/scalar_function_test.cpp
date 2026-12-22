//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// scalar_function_test.cpp
//
// Identification: test/unit/type/vector/operations/scalar_function_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "type/date_part.h"
#include "type/value.h"
#include "type/vector/operations/vector_operations.h"
#include "type/vector/vector.h"

namespace bumblebee {

const LogicalType kBigint(LogicalTypeId::BIGINT);
const LogicalType kString(LogicalTypeId::STRING);

/** @brief A FLAT vector of `type` holding `values`. */
static auto FlatOf(const LogicalType &type, const std::vector<Value> &values) -> Vector {
  Vector vector(type);
  for (idx_t i = 0; i < values.size(); i++) {
    vector.SetValue(i, values[i]);
  }
  return vector;
}

/** @brief A FLAT DATE or TIMESTAMP vector parsed from `texts`; an empty text is a NULL. */
static auto TemporalOf(const LogicalType &type, const std::vector<std::string> &texts) -> Vector {
  std::vector<Value> values;
  for (const auto &text : texts) {
    values.push_back(text.empty() ? Value::Null(kString) : Value(text));
  }
  auto strings = FlatOf(kString, values);
  Vector vector(type);
  EXPECT_TRUE(VectorOperations::TryCast(strings, vector, texts.size(), nullptr));
  return vector;
}

TEST(VectorScalarFunctionTest, LengthCountsCharactersNotBytes) {
  auto input = FlatOf(kString, {Value("hello"), Value(""), Value("h\u00e9llo"), Value("\u65e5\u672c\u8a9e"),
                                Value("\U0001F600 a payload too long to be inlined"), Value::Null(kString)});
  Vector result(kBigint);
  VectorOperations::StringLength(input, result, 6);

  const std::vector<int64_t> expected{5, 0, 5, 3, 34};
  for (idx_t i = 0; i < expected.size(); i++) {
    EXPECT_EQ(result.GetValue(i).GetAs<int64_t>(), expected[i]) << "row " << i;
  }
  EXPECT_TRUE(result.GetValue(5).IsNull());
}

TEST(VectorScalarFunctionTest, ConstantAndDictionaryInputs) {
  Vector constant(Value("abc"));
  Vector from_constant(kBigint);
  VectorOperations::StringLength(constant, from_constant, 3);
  EXPECT_EQ(from_constant.GetValue(2).GetAs<int64_t>(), 3);

  auto flat = FlatOf(kString, {Value("a"), Value::Null(kString), Value("ccc")});
  SelectionVector sel(3);
  sel.SetIndex(0, 2);
  sel.SetIndex(1, 1);
  sel.SetIndex(2, 0);
  Vector dictionary(flat, sel, 3);
  Vector from_dictionary(kBigint);
  VectorOperations::StringLength(dictionary, from_dictionary, 3);
  EXPECT_EQ(from_dictionary.GetValue(0).GetAs<int64_t>(), 3);
  EXPECT_TRUE(from_dictionary.GetValue(1).IsNull());
  EXPECT_EQ(from_dictionary.GetValue(2).GetAs<int64_t>(), 1);
}

TEST(VectorScalarFunctionTest, EpochSecondsToTimestamp) {
  auto input = FlatOf(kBigint, {Value(int64_t{1373796672}), Value(int64_t{-1}), Value::Null(kBigint)});
  Vector result(LogicalType::Timestamp());
  VectorOperations::EpochSecondsToTimestamp(input, result, 3);
  EXPECT_EQ(result.GetValue(0).ToString(), "2013-07-14 10:11:12");
  EXPECT_EQ(result.GetValue(1).ToString(), "1969-12-31 23:59:59");
  EXPECT_TRUE(result.GetValue(2).IsNull());
}

TEST(VectorScalarFunctionTest, ExtractTimeOfDayBeforeTheEpoch) {
  auto input = TemporalOf(LogicalType::Timestamp(), {"1969-12-31 23:58:57.5"});
  auto extract = [&](DatePart part) {
    Vector result(kBigint);
    VectorOperations::ExtractDatePart(part, input, result, 1);
    return result.GetValue(0).GetAs<int64_t>();
  };
  EXPECT_EQ(extract(DatePart::Hour), 23);
  EXPECT_EQ(extract(DatePart::Minute), 58);
  EXPECT_EQ(extract(DatePart::Second), 57);
  EXPECT_EQ(extract(DatePart::Millisecond), 57500);
  EXPECT_EQ(extract(DatePart::Day), 31);
  EXPECT_EQ(extract(DatePart::Year), 1969);

  Vector epoch{LogicalType(LogicalTypeId::DOUBLE)};
  VectorOperations::ExtractDatePart(DatePart::Epoch, input, epoch, 1);
  EXPECT_DOUBLE_EQ(epoch.GetValue(0).GetAs<double>(), -62.5);
}

TEST(VectorScalarFunctionTest, TruncateRoundsDownBeforeTheEpoch) {
  auto input = TemporalOf(LogicalType::Timestamp(), {"1969-12-31 23:58:57.5", "2013-07-14 10:11:12", ""});
  auto truncate = [&](DatePart part, idx_t row) {
    Vector result(LogicalType::Timestamp());
    VectorOperations::TruncateToDatePart(part, input, result, 3);
    EXPECT_TRUE(result.GetValue(2).IsNull());
    return result.GetValue(row).ToString();
  };
  EXPECT_EQ(truncate(DatePart::Minute, 0), "1969-12-31 23:58:00");
  EXPECT_EQ(truncate(DatePart::Day, 0), "1969-12-31 00:00:00");
  EXPECT_EQ(truncate(DatePart::Minute, 1), "2013-07-14 10:11:00");
  EXPECT_EQ(truncate(DatePart::Month, 1), "2013-07-01 00:00:00");
}

TEST(VectorScalarFunctionTest, DateInputs) {
  auto input = TemporalOf(LogicalType::Date(), {"2013-07-14"});
  Vector month(LogicalType::Date());
  VectorOperations::TruncateToDatePart(DatePart::Month, input, month, 1);
  EXPECT_EQ(month.GetValue(0).ToString(), "2013-07-01");

  Vector hour(LogicalType::Timestamp());
  VectorOperations::TruncateToDatePart(DatePart::Hour, input, hour, 1);
  EXPECT_EQ(hour.GetValue(0).ToString(), "2013-07-14 00:00:00");

  Vector minute(kBigint);
  VectorOperations::ExtractDatePart(DatePart::Minute, input, minute, 1);
  EXPECT_EQ(minute.GetValue(0).GetAs<int64_t>(), 0);
}

}  // namespace bumblebee
