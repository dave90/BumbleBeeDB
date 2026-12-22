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

#include "common/exception.h"
#include "gtest/gtest.h"
#include "type/date_part.h"
#include "type/regexp_replacer.h"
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

/** @brief `regexp_replace` over `count` rows, rendered; a NULL is "NULL". */
static auto RegexpReplaceAll(Vector &input, Vector &pattern, Vector &replacement, idx_t count,
                             const std::string &options = "") -> std::vector<std::string> {
  RegexpReplacer replacer(RegexpReplaceOptions::Parse(options));
  Vector result(kString);
  VectorOperations::RegexpReplace(replacer, input, pattern, replacement, result, count);
  std::vector<std::string> rows;
  for (idx_t i = 0; i < count; i++) {
    const auto value = result.GetValue(i);
    rows.push_back(value.IsNull() ? "NULL" : value.GetString());
  }
  return rows;
}

TEST(VectorScalarFunctionTest, RegexpReplaceConstantPattern) {
  const std::string long_host(50, 'h');
  const std::string huge_path(100000, 'p');  // larger than a string heap chunk
  auto input = FlatOf(
      kString, {Value("http://www.a.com/x"), Value(""), Value::Null(kString),
                Value("https://" + long_host + "/" + huge_path), Value("no match"), Value("no match " + huge_path)});
  Vector pattern(Value("^https?://(?:www\\.)?([^/]+)/.*$"));
  Vector replacement(Value("<\\1>"));
  EXPECT_EQ(
      RegexpReplaceAll(input, pattern, replacement, 6),
      (std::vector<std::string>{"<a.com>", "", "NULL", "<" + long_host + ">", "no match", "no match " + huge_path}));
}

TEST(VectorScalarFunctionTest, RegexpReplaceEveryArgumentVaries) {
  auto input = FlatOf(kString, {Value("abc"), Value("abc"), Value("abc"), Value("abc"), Value("abc")});
  auto pattern = FlatOf(kString, {Value("b"), Value("(b)(c)"), Value::Null(kString), Value("b"), Value("")});
  auto replacement = FlatOf(kString, {Value("X"), Value("\\2\\1"), Value("X"), Value::Null(kString), Value("\u65e5")});
  EXPECT_EQ(RegexpReplaceAll(input, pattern, replacement, 5),
            (std::vector<std::string>{"aXc", "acb", "NULL", "NULL", "\u65e5abc"}));
}

TEST(VectorScalarFunctionTest, RegexpReplaceConstantAndDictionaryInputs) {
  Vector pattern(Value("[ac]"));
  Vector replacement(Value("-"));
  Vector constant(Value("abc"));
  EXPECT_EQ(RegexpReplaceAll(constant, pattern, replacement, 3), (std::vector<std::string>{"-bc", "-bc", "-bc"}));
  Vector null_constant(Value::Null(kString));
  EXPECT_EQ(RegexpReplaceAll(null_constant, pattern, replacement, 2), (std::vector<std::string>{"NULL", "NULL"}));

  auto flat = FlatOf(kString, {Value("a"), Value::Null(kString), Value("ccc")});
  SelectionVector sel(3);
  sel.SetIndex(0, 2);
  sel.SetIndex(1, 1);
  sel.SetIndex(2, 0);
  Vector dictionary(flat, sel, 3);
  EXPECT_EQ(RegexpReplaceAll(dictionary, pattern, replacement, 3), (std::vector<std::string>{"-cc", "NULL", "-"}));
  EXPECT_EQ(RegexpReplaceAll(dictionary, pattern, replacement, 3, "g"), (std::vector<std::string>{"---", "NULL", "-"}));
}

TEST(VectorScalarFunctionTest, RegexpReplaceOptions) {
  auto replace = [](const std::string &str, const std::string &pattern, const std::string &options) {
    Vector input{Value(str)};
    Vector patterns{Value(pattern)};
    Vector replacement{Value("-")};
    return RegexpReplaceAll(input, patterns, replacement, 1, options)[0];
  };
  EXPECT_EQ(replace("a\nb", "a.b", ""), "a\nb");
  EXPECT_EQ(replace("a\nb", "a.b", "s"), "-");
  EXPECT_EQ(replace("a\nb", "a.b", "sm"), "a\nb");
  EXPECT_EQ(replace("ABAB", "b", " g i "), "A-A-");
  EXPECT_EQ(replace("(a|b)", "(a|b)", "l"), "-");
  EXPECT_THROW(replace("a", "a", "x"), ExecutionException);
}

TEST(VectorScalarFunctionTest, RegexpReplaceInvalidPatternThrows) {
  auto input = FlatOf(kString, {Value::Null(kString), Value("abc")});
  Vector pattern(Value("("));
  Vector replacement(Value("-"));
  EXPECT_THROW(RegexpReplaceAll(input, pattern, replacement, 2), ExecutionException);
  // A row with a NULL argument never compiles its pattern.
  EXPECT_EQ(RegexpReplaceAll(input, pattern, replacement, 1), (std::vector<std::string>{"NULL"}));
}

}  // namespace bumblebee
