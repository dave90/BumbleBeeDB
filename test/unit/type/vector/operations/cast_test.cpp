//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// cast_test.cpp
//
// Identification: test/unit/type/vector/operations/cast_test.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <memory>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "bumble_base_test.h"
#include "common/limits.h"
#include "common/numeric_utils.h"
#include "gtest/gtest.h"
#include "type/decimal.h"
#include "type/vector/vector.h"
#include "type/vector/operations/vector_operations.h"

namespace bumblebee {

class VectorOperationsCastTest : public BumbleBaseTest {};

TEST_F(VectorOperationsCastTest, BasicCast) {
  std::vector<int> data = {0, 10, 20, 30};
  PhysicalType source_type = PhysicalType::INTEGER;
  PhysicalType result_type = PhysicalType::BIGINT;
  Vector input = GenerateVector(source_type, data);
  EXPECT_EQ(input.GetType(), source_type);
  Vector result(result_type, data.size());

  VectorOperations::Cast(input, result, data.size());
  for (idx_t i = 0; i < data.size(); i++) {
    EXPECT_EQ(result.GetValue(i).GetAs<int64_t>(), static_cast<int64_t>(data[i]));
  }
}

TEST_F(VectorOperationsCastTest, UintToIntCast) {
  std::vector<int> data = {0, 10, 20, 30};
  PhysicalType source_type = PhysicalType::USMALLINT;
  PhysicalType result_type = PhysicalType::SMALLINT;
  Vector input = GenerateVector(source_type, data);
  EXPECT_EQ(input.GetType(), source_type);
  Vector result(result_type, data.size());

  VectorOperations::Cast(input, result, data.size());
  for (idx_t i = 0; i < data.size(); i++) {
    EXPECT_EQ(result.GetValue(i).GetAs<int64_t>(), static_cast<int64_t>(data[i]));
  }
}

TEST_F(VectorOperationsCastTest, IntToFloatCast) {
  std::vector<int> data = {0, 10, 20, 30};
  PhysicalType source_type = PhysicalType::USMALLINT;
  PhysicalType result_type = PhysicalType::FLOAT;
  Vector input = GenerateVector(source_type, data);
  EXPECT_EQ(input.GetType(), source_type);
  Vector result(result_type, data.size());

  VectorOperations::Cast(input, result, data.size());
  for (idx_t i = 0; i < data.size(); i++) {
    EXPECT_EQ(result.GetValue(i).GetAs<double>(), static_cast<double>(data[i]));
  }
}

TEST_F(VectorOperationsCastTest, TryCastBigIntIntoSmall) {
  std::vector<uint64_t> data = {0, 10, 20, 30};
  PhysicalType source_type = PhysicalType::UBIGINT;
  PhysicalType result_type = PhysicalType::USMALLINT;
  Vector input1 = GenerateVector(source_type, data);
  EXPECT_EQ(input1.GetType(), source_type);
  Vector result1(result_type, data.size());
  auto error = std::make_unique<std::string>();
  bool r = VectorOperations::TryCast(input1, result1, data.size(), error.get());
  EXPECT_EQ(r, true);
  EXPECT_EQ(error->size(), 0);
  for (idx_t i = 0; i < data.size(); i++) {
    EXPECT_EQ(result1.GetValue(i).GetAs<uint16_t>(), static_cast<uint16_t>(data[i]));
  }

  // 65536 does not fit in a USMALLINT: the cast must report the failure, not wrap.
  data.push_back(65536);
  Vector input2 = GenerateVector(source_type, data);
  Vector result2(result_type, data.size());
  r = VectorOperations::TryCast(input2, result2, data.size(), error.get());
  EXPECT_EQ(r, false);
  EXPECT_GE(error->size(), 0);
}

TEST_F(VectorOperationsCastTest, TryCastBigIntIntoString) {
  std::vector<uint64_t> data = {0, 10, 20, 30, 100000};
  PhysicalType source_type = PhysicalType::UBIGINT;
  PhysicalType result_type = PhysicalType::STRING;
  Vector input1 = GenerateVector(source_type, data);
  EXPECT_EQ(input1.GetType(), source_type);
  Vector result1(result_type, data.size());
  auto error = std::make_unique<std::string>();
  bool r = VectorOperations::TryCast(input1, result1, data.size(), error.get());
  EXPECT_EQ(r, true);
  EXPECT_EQ(error->size(), 0);
  for (idx_t i = 0; i < data.size(); i++) {
    EXPECT_EQ(result1.GetValue(i).GetString(), std::to_string(data[i]));
  }
}

TEST_F(VectorOperationsCastTest, TryCastStringIntoBigInt) {
  std::vector<std::string> data = {"0", "10", "20", "30", "100002340"};
  PhysicalType source_type = PhysicalType::STRING;
  PhysicalType result_type = PhysicalType::BIGINT;
  Vector input1 = GenerateVector(source_type, data);
  EXPECT_EQ(input1.GetType(), source_type);
  Vector result1(result_type, data.size());
  auto error = std::make_unique<std::string>();
  bool r = VectorOperations::TryCast(input1, result1, data.size(), error.get());
  EXPECT_EQ(r, true);
  EXPECT_EQ(error->size(), 0);
  for (idx_t i = 0; i < data.size(); i++) {
    EXPECT_EQ(result1.GetValue(i).GetAs<int64_t>(), atoi(data[i].c_str()));
  }

  // "12a3" is not a number: the cast must report the failure.
  data.emplace_back("12a3");
  Vector input2 = GenerateVector(source_type, data);
  Vector result2(result_type, data.size());
  error = std::make_unique<std::string>();
  r = VectorOperations::TryCast(input2, result2, data.size(), error.get());
  EXPECT_EQ(r, false);
  EXPECT_GE(error->size(), 0);
}

TEST_F(VectorOperationsCastTest, TryCastDecimalIntoString) {
  std::vector<uint64_t> data = {2, 11, 20, 30, 100000, 1};
  auto scale = 2;
  LogicalType source_type = LogicalType::Decimal(9, scale);
  PhysicalType result_type = PhysicalType::STRING;
  Vector input1 = GenerateRawVector(source_type, data);
  EXPECT_EQ(input1.GetType(), source_type.GetPhysicalType());
  Vector result1(result_type, data.size());
  auto error = std::make_unique<std::string>();
  bool r = VectorOperations::TryCast(input1, result1, data.size(), error.get());
  EXPECT_EQ(r, true);
  EXPECT_EQ(error->size(), 0);
  auto expected = FormatDecimalVector(scale, data);
  for (idx_t i = 0; i < expected.size(); i++) {
    EXPECT_EQ(result1.GetValue(i).GetString(), expected[i]);
  }
}

TEST_F(VectorOperationsCastTest, TryCastIntegerIntoDecimal) {
  std::vector<uint64_t> data = {2, 11, 20, 30, 100000, 1};
  auto scale = 2;
  LogicalType source_type = LogicalTypeId::INTEGER;
  LogicalType result_type = LogicalType::Decimal(LogicalType::MAX_DECIMAL_WIDTH_INT64, scale);
  ASSERT_EQ(result_type.GetPhysicalType(), PhysicalType::BIGINT);
  Vector input1 = GenerateVector(source_type, data);
  EXPECT_EQ(input1.GetType(), source_type.GetPhysicalType());

  Vector result1(result_type, data.size());
  auto error = std::make_unique<std::string>();
  bool r = VectorOperations::TryCast(input1, result1, data.size(), error.get());
  EXPECT_EQ(r, true);
  EXPECT_EQ(error->size(), 0);
  for (idx_t i = 0; i < data.size(); i++) {
    // The integer N becomes the DECIMAL N.00, i.e. the backing integer N * 10^scale.
    auto scaled_data = result1.GetValue(i).GetAs<int64_t>() / NumericHelper::POWERS_OF_TEN[scale];
    EXPECT_EQ(scaled_data, data[i]);
  }
}

TEST_F(VectorOperationsCastTest, TryCastDoubleIntoDecimal) {
  std::vector<double> data = {2, 11.04, 20.009, 30.123, 100000, 1.99999};
  std::vector<std::string> expected_data = {"2.00", "11.04", "20.01", "30.12", "100000.00", "2.00"};
  auto scale = 2;
  LogicalType source_type = LogicalTypeId::DOUBLE;
  LogicalType result_type = LogicalType::Decimal(LogicalType::MAX_DECIMAL_WIDTH_INT64, scale);
  ASSERT_EQ(result_type.GetPhysicalType(), PhysicalType::BIGINT);
  Vector input1 = GenerateVector(source_type, data);
  EXPECT_EQ(input1.GetType(), source_type.GetPhysicalType());

  Vector result1(result_type, data.size());
  auto error = std::make_unique<std::string>();
  bool r = VectorOperations::TryCast(input1, result1, data.size(), error.get());
  EXPECT_EQ(r, true);
  EXPECT_EQ(error->size(), 0);
  Vector result2(LogicalTypeId::STRING, data.size());
  (void)VectorOperations::TryCast(result1, result2, data.size(), error.get());

  for (idx_t i = 0; i < data.size(); i++) {
    EXPECT_EQ(result2.GetValue(i).GetString(), expected_data[i]);
  }
}

TEST_F(VectorOperationsCastTest, TryCastDecimalIntoDecimal1) {
  std::vector<int32_t> data = {2, 11, 111, 100000};
  std::vector<std::string> expected_data = {"0.0200", "0.1100", "1.1100", "1000.0000"};

  auto scale = 2;
  auto result_scale = 4;
  LogicalType source_type = LogicalType::Decimal(LogicalType::MAX_DECIMAL_WIDTH_INT32, scale);
  LogicalType result_type = LogicalType::Decimal(LogicalType::MAX_DECIMAL_WIDTH_INT64, result_scale);
  ASSERT_EQ(result_type.GetPhysicalType(), PhysicalType::BIGINT);
  Vector input1 = GenerateRawVector(source_type, data);
  EXPECT_EQ(input1.GetType(), source_type.GetPhysicalType());

  Vector result1(result_type, data.size());
  auto error = std::make_unique<std::string>();
  bool r = VectorOperations::TryCast(input1, result1, data.size(), error.get());
  EXPECT_EQ(r, true);
  EXPECT_EQ(error->size(), 0);
  Vector result2(LogicalTypeId::STRING, data.size());
  (void)VectorOperations::TryCast(result1, result2, data.size(), error.get());

  for (idx_t i = 0; i < data.size(); i++) {
    EXPECT_EQ(result2.GetValue(i).GetString(), expected_data[i]);
  }
}

TEST_F(VectorOperationsCastTest, TryCastDecimalIntoDecimal2) {
  std::vector<int32_t> data = {2, 11, 111, 100000};
  std::vector<std::string> expected_data = {"0.00", "0.00", "0.01", "10.00"};

  auto scale = 4;
  auto result_scale = 2;
  LogicalType source_type = LogicalType::Decimal(LogicalType::MAX_DECIMAL_WIDTH_INT32, scale);
  LogicalType result_type = LogicalType::Decimal(LogicalType::MAX_DECIMAL_WIDTH_INT64, result_scale);
  ASSERT_EQ(result_type.GetPhysicalType(), PhysicalType::BIGINT);
  Vector input1 = GenerateRawVector(source_type, data);
  EXPECT_EQ(input1.GetType(), source_type.GetPhysicalType());

  Vector result1(result_type, data.size());
  auto error = std::make_unique<std::string>();
  bool r = VectorOperations::TryCast(input1, result1, data.size(), error.get());
  EXPECT_EQ(r, true);
  EXPECT_EQ(error->size(), 0);
  Vector result2(LogicalTypeId::STRING, data.size());
  (void)VectorOperations::TryCast(result1, result2, data.size(), error.get());

  for (idx_t i = 0; i < data.size(); i++) {
    EXPECT_EQ(result2.GetValue(i).GetString(), expected_data[i]);
  }
}

// A failed conversion under Cast() (the non-Try form) must turn the row into a genuine NULL —
// not the NullValue<T>() sentinel, which surfaces as a plausible 0 / INT_MIN and corrupts the
// read. The successful rows are unaffected.
// A string is scaled by the DECIMAL's scale instead of being taken as its backing integer (issue #27).
TEST_F(VectorOperationsCastTest, StringIntoDecimal) {
  struct Case {
    std::string input_;
    int width_;
    int scale_;
    std::string expected_;  // empty: the cast fails
  };
  const std::vector<Case> cases = {
      {"3", 18, 2, "3.00"},
      {"3.5", 4, 2, "3.50"},
      {"-3.5", 9, 2, "-3.50"},
      {" +3.25 ", 9, 2, "3.25"},
      {".5", 4, 2, "0.50"},
      {"5.", 4, 2, "5.00"},
      {"-0.01", 4, 2, "-0.01"},
      {"0.005", 4, 2, "0.01"},
      {"-0.005", 4, 2, "-0.01"},
      {"0.00499999999999999999999999", 4, 2, "0.00"},
      {"1.25e1", 4, 2, "12.50"},
      {"125E-1", 4, 2, "12.50"},
      {"5e-3", 4, 2, "0.01"},
      {"5e-9999999999999999999999", 4, 2, "0.00"},
      {"0e9999999999999999999999", 4, 2, "0.00"},
      {"000000000000000000000000001", 4, 2, "1.00"},
      {"99.99", 4, 2, "99.99"},
      {"9999999.99", 9, 2, "9999999.99"},
      {"-999999999999999999", 18, 0, "-999999999999999999"},
      {"0.999999999999999999", 18, 18, "0.999999999999999999"},
      {"100", 4, 2, ""},
      {"99.995", 4, 2, ""},
      {"10000000", 9, 2, ""},
      {"1e18", 18, 0, ""},
      {"1e9999999999999999999999", 18, 0, ""},
      {"", 4, 2, ""},
      {".", 4, 2, ""},
      {"-", 4, 2, ""},
      {"1.2.3", 4, 2, ""},
      {"1 2", 4, 2, ""},
      {"1e", 4, 2, ""},
      {"abc", 4, 2, ""},
  };
  for (const auto &c : cases) {
    Vector input(LogicalType(LogicalTypeId::STRING), 1);
    input.SetValue(0, Value(c.input_));
    Vector result(LogicalType::Decimal(c.width_, c.scale_), 1);
    std::string error;
    const bool ok = VectorOperations::TryCast(input, result, 1, &error);
    EXPECT_EQ(ok, !c.expected_.empty()) << "'" << c.input_ << "' " << error;
    EXPECT_EQ(result.GetValue(0).IsNull(), !ok) << c.input_;
    if (ok) {
      EXPECT_EQ(result.GetValue(0).ToString(), c.expected_) << c.input_;
    }
  }
}

// A number with more digits than the DECIMAL's width fails instead of wrapping around, and integers
// keep their precision past 2^53.
TEST_F(VectorOperationsCastTest, NumberIntoDecimalIsChecked) {
  const auto cast = [](const Value &value, const LogicalType &type) {
    Vector input(value.GetType(), 1);
    input.SetValue(0, value);
    Vector result(type, 1);
    std::string error;
    return VectorOperations::TryCast(input, result, 1, &error) ? result.GetValue(0).ToString() : "failed";
  };
  EXPECT_EQ(cast(Value(int32_t{99}), LogicalType::Decimal(4, 2)), "99.00");
  EXPECT_EQ(cast(Value(int32_t{100}), LogicalType::Decimal(4, 2)), "failed");
  EXPECT_EQ(cast(Value(int32_t{-100}), LogicalType::Decimal(4, 2)), "failed");
  EXPECT_EQ(cast(Value(NumericLimits<int64_t>::Minimum()), LogicalType::Decimal(18, 0)), "failed");
  EXPECT_EQ(cast(Value(int64_t{12345678901234567}), LogicalType::Decimal(18, 1)), "12345678901234567.0");
  EXPECT_EQ(cast(Value(99.994), LogicalType::Decimal(4, 2)), "99.99");
  EXPECT_EQ(cast(Value(99.996), LogicalType::Decimal(4, 2)), "failed");
  EXPECT_EQ(cast(Value(std::nan("")), LogicalType::Decimal(4, 2)), "failed");
  EXPECT_EQ(cast(Value(1.7), LogicalType::Decimal(4, 0)), "2");

  // DECIMAL to a narrower DECIMAL.
  const auto shrink = [](int64_t raw, const LogicalType &type) {
    Vector input(LogicalType::Decimal(18, 3), 1);
    FlatVector::GetData<int64_t>(input)[0] = raw;
    Vector result(type, 1);
    std::string error;
    return VectorOperations::TryCast(input, result, 1, &error) ? result.GetValue(0).ToString() : "failed";
  };
  EXPECT_EQ(shrink(12345, LogicalType::Decimal(4, 2)), "12.35");
  EXPECT_EQ(shrink(-12345, LogicalType::Decimal(4, 2)), "-12.35");
  EXPECT_EQ(shrink(12344, LogicalType::Decimal(4, 2)), "12.34");
  EXPECT_EQ(shrink(99995, LogicalType::Decimal(4, 2)), "failed");
}

TEST_F(VectorOperationsCastTest, CastOverflowRowBecomesNull) {
  std::vector<uint64_t> data = {1, 65536, 7};  // 65536 does not fit a USMALLINT
  Vector input = GenerateVector(PhysicalType::UBIGINT, data);
  Vector result(PhysicalType::USMALLINT, data.size());

  VectorOperations::Cast(input, result, data.size());

  EXPECT_FALSE(result.GetValue(0).IsNull());
  EXPECT_EQ(result.GetValue(0).GetAs<uint16_t>(), 1);
  EXPECT_TRUE(result.GetValue(1).IsNull()) << "the overflowing row must be NULL, not a sentinel value";
  EXPECT_FALSE(result.GetValue(2).IsNull());
  EXPECT_EQ(result.GetValue(2).GetAs<uint16_t>(), 7);
}

// A string that does not parse becomes NULL, and the parseable rows around it survive.
TEST_F(VectorOperationsCastTest, CastUnparseableStringBecomesNull) {
  std::vector<std::string> data = {"42", "12a3", "7"};
  Vector input = GenerateVector(PhysicalType::STRING, data);
  Vector result(PhysicalType::INTEGER, data.size());

  VectorOperations::Cast(input, result, data.size());

  EXPECT_EQ(result.GetValue(0).GetAs<int32_t>(), 42);
  EXPECT_TRUE(result.GetValue(1).IsNull()) << "the unparseable row must be NULL, not INT_MIN";
  EXPECT_EQ(result.GetValue(2).GetAs<int32_t>(), 7);
}

// A CONSTANT input that overflows must collapse to a single NULL, exercising the constant
// path of the failure handling.
TEST_F(VectorOperationsCastTest, CastConstantOverflowBecomesNull) {
  Vector input(Value(static_cast<int32_t>(70000)));  // does not fit a USMALLINT
  Vector result(PhysicalType::USMALLINT, 4);

  VectorOperations::Cast(input, result, 4);
  for (idx_t i = 0; i < 4; i++) {
    EXPECT_TRUE(result.GetValue(i).IsNull()) << "row " << i;
  }
}

// A CONSTANT input that fits casts to a CONSTANT result — the encoding must survive the cast.
TEST_F(VectorOperationsCastTest, CastConstantInput) {
  Vector input(Value(static_cast<int32_t>(300)));
  Vector result(PhysicalType::BIGINT, 4);

  VectorOperations::Cast(input, result, 4);
  EXPECT_EQ(result.GetVectorType(), VectorType::CONSTANT_VECTOR);
  EXPECT_EQ(result.GetValue(0).GetAs<int64_t>(), 300);
}

// A DICTIONARY input is orrified inside the cast; the values must come out in selection order.
TEST_F(VectorOperationsCastTest, CastDictionaryInput) {
  Vector base(PhysicalType::INTEGER, 6);
  for (idx_t i = 0; i < 6; i++) {
    base.SetValue(i, Value(static_cast<int32_t>((i + 1) * 10)));
  }
  SelectionVector sel(3);
  sel.SetIndex(0, 5);  // 60
  sel.SetIndex(1, 1);  // 20
  sel.SetIndex(2, 3);  // 40
  Vector dict(base, sel, 3);

  Vector result(PhysicalType::BIGINT, 3);
  VectorOperations::Cast(dict, result, 3);
  EXPECT_EQ(result.GetValue(0).GetAs<int64_t>(), 60);
  EXPECT_EQ(result.GetValue(1).GetAs<int64_t>(), 20);
  EXPECT_EQ(result.GetValue(2).GetAs<int64_t>(), 40);
}

// A NULL source row stays NULL through a cast (the source validity is propagated), and a
// failing cast does not report a spurious error for the skipped NULL row.
TEST_F(VectorOperationsCastTest, CastPreservesSourceNull) {
  Vector input(PhysicalType::INTEGER, 3);
  input.SetValue(0, Value(5));
  input.SetValue(1, Value::Null(PhysicalType::INTEGER));
  input.SetValue(2, Value(9));
  Vector result(PhysicalType::BIGINT, 3);

  VectorOperations::Cast(input, result, 3);
  EXPECT_EQ(result.GetValue(0).GetAs<int64_t>(), 5);
  EXPECT_TRUE(result.GetValue(1).IsNull());
  EXPECT_EQ(result.GetValue(2).GetAs<int64_t>(), 9);
}

// TryCast reports failure but still converts the rows that do fit, NULLing only the bad one.
TEST_F(VectorOperationsCastTest, TryCastReportsFailureButConvertsGoodRows) {
  std::vector<uint64_t> data = {1, 2, 70000, 3};
  Vector input = GenerateVector(PhysicalType::UBIGINT, data);
  Vector result(PhysicalType::USMALLINT, data.size());
  auto error = std::make_unique<std::string>();

  bool ok = VectorOperations::TryCast(input, result, data.size(), error.get());
  EXPECT_FALSE(ok);
  EXPECT_FALSE(error->empty());
  EXPECT_EQ(result.GetValue(0).GetAs<uint16_t>(), 1);
  EXPECT_EQ(result.GetValue(1).GetAs<uint16_t>(), 2);
  EXPECT_TRUE(result.GetValue(2).IsNull());
  EXPECT_EQ(result.GetValue(3).GetAs<uint16_t>(), 3);
}

// A string spells a BOOLEAN in a few ways and is stored as exactly 1 or 0: comparisons read the byte.
TEST_F(VectorOperationsCastTest, StringIntoBoolean) {
  const auto cast = [](const std::string &text) -> Value {
    Vector input(LogicalType(LogicalTypeId::STRING), 1);
    input.SetValue(0, Value(text));
    Vector result(LogicalType(LogicalTypeId::BOOLEAN), 1);
    std::string error;
    const bool ok = VectorOperations::TryCast(input, result, 1, &error);
    EXPECT_EQ(ok, !result.GetValue(0).IsNull()) << text;
    EXPECT_EQ(ok, error.empty()) << text;
    return result.GetValue(0);
  };
  for (const auto *text : {"true", "t", "1", "TRUE", "T", "tRuE"}) {
    const auto value = cast(text);
    ASSERT_FALSE(value.IsNull()) << text;
    EXPECT_EQ(value.GetAs<uint8_t>(), 1) << text;
  }
  for (const auto *text : {"false", "f", "0", "FALSE", "F", "fAlSe"}) {
    const auto value = cast(text);
    ASSERT_FALSE(value.IsNull()) << text;
    EXPECT_EQ(value.GetAs<uint8_t>(), 0) << text;
  }
  for (const auto *text : {"", "7", "-1", "01", "1.0", "tru", "truee", "falsey", " true", "true ", "yes"}) {
    EXPECT_TRUE(cast(text).IsNull()) << text;
  }
}

// Any number but 0 is true, stored as exactly 1: 7 used to be kept as it was and equalled no other true.
TEST_F(VectorOperationsCastTest, NumberIntoBoolean) {
  const auto check = [](LogicalTypeId type, const std::vector<Value> &values, const std::vector<uint8_t> &expected) {
    Vector input(LogicalType(type), values.size() + 1);
    for (idx_t i = 0; i < values.size(); i++) {
      input.SetValue(i, values[i]);
    }
    input.SetValue(values.size(), Value::Null(LogicalType(type)));
    Vector result(LogicalType(LogicalTypeId::BOOLEAN), values.size() + 1);
    std::string error;
    EXPECT_TRUE(VectorOperations::TryCast(input, result, values.size() + 1, &error));
    for (idx_t i = 0; i < values.size(); i++) {
      ASSERT_FALSE(result.GetValue(i).IsNull());
      EXPECT_EQ(result.GetValue(i).GetAs<uint8_t>(), expected[i]) << values[i].ToString();
    }
    EXPECT_TRUE(result.GetValue(values.size()).IsNull());
  };
  check(LogicalTypeId::INTEGER, {Value(0), Value(1), Value(7), Value(-1), Value(256)}, {0, 1, 1, 1, 1});
  check(LogicalTypeId::BIGINT, {Value(int64_t{0}), Value(int64_t{1} << 40)}, {0, 1});
  check(LogicalTypeId::DOUBLE, {Value(0.0), Value(-0.0), Value(0.5), Value(1e300)}, {0, 0, 1, 1});
}

// The DOUBLE closest to the number, as the compiler reads the same digits. Adding 69 / 100 to 6 is not 6.69.
TEST_F(VectorOperationsCastTest, StringIntoTheClosestDouble) {
  const std::vector<std::pair<std::string, double>> cases = {{"6.69", 6.69},
                                                             {"-6.69", -6.69},
                                                             {" +10.00 ", 10},
                                                             {"25e-2", 0.25},
                                                             {"1e22", 1e22},
                                                             {"1e23", 1e23},
                                                             {"9007199254740993", 9007199254740992.0},
                                                             {"0.12345678901234567890123", 0.12345678901234567890123},
                                                             {"179769313486231570000e288", 179769313486231570000e288},
                                                             {"5.", 5},
                                                             {".5", 0.5}};
  Vector input(LogicalType(LogicalTypeId::STRING), 1);
  Vector result(LogicalType(LogicalTypeId::DOUBLE), 1);
  for (const auto &[text, expected] : cases) {
    input.SetValue(0, Value(text));
    EXPECT_TRUE(VectorOperations::TryCast(input, result, 1, nullptr)) << text;
    EXPECT_EQ(result.GetValue(0).GetAs<double>(), expected) << text;
  }
  for (const auto *zero : {"-0", "-0.0", "-0e999", "-1e-999"}) {
    input.SetValue(0, Value(std::string(zero)));
    EXPECT_TRUE(VectorOperations::TryCast(input, result, 1, nullptr)) << zero;
    EXPECT_FALSE(std::signbit(result.GetValue(0).GetAs<double>())) << zero;
  }
  for (const auto *bad :
       {"", " ", ".", "-", "1e", "e5", "1.2.3", "1 2", "- 1", "1e2e3", "1e999", "0x10", "inf", "nan"}) {
    input.SetValue(0, Value(std::string(bad)));
    EXPECT_FALSE(VectorOperations::TryCast(input, result, 1, nullptr)) << bad;
  }
}

TEST_F(VectorOperationsCastTest, BooleanIntoString) {
  Vector input(LogicalType(LogicalTypeId::BOOLEAN), 3);
  input.SetValue(0, Value(true));
  input.SetValue(1, Value(false));
  input.SetValue(2, Value::Null(LogicalType(LogicalTypeId::BOOLEAN)));
  Vector result(LogicalType(LogicalTypeId::STRING), 3);
  EXPECT_TRUE(VectorOperations::TryCast(input, result, 3, nullptr));
  EXPECT_EQ(result.GetValue(0).GetString(), "true");
  EXPECT_EQ(result.GetValue(1).GetString(), "false");
  EXPECT_TRUE(result.GetValue(2).IsNull());
}

TEST_F(VectorOperationsCastTest, DecimalIntoBoolean) {
  for (const int width : {4, 9, 18}) {
    const auto type = LogicalType::Decimal(width, 2);
    Vector text(LogicalType(LogicalTypeId::STRING), 4);
    text.SetValue(0, Value(std::string("0.01")));
    text.SetValue(1, Value(std::string("0.00")));
    text.SetValue(2, Value(std::string("-2.56")));
    text.SetValue(3, Value::Null(LogicalType(LogicalTypeId::STRING)));
    Vector input(type, 4);
    ASSERT_TRUE(VectorOperations::TryCast(text, input, 4, nullptr));
    Vector result(LogicalType(LogicalTypeId::BOOLEAN), 4);
    EXPECT_TRUE(VectorOperations::TryCast(input, result, 4, nullptr));
    EXPECT_EQ(result.GetValue(0).GetAs<uint8_t>(), 1);
    EXPECT_EQ(result.GetValue(1).GetAs<uint8_t>(), 0);
    EXPECT_EQ(result.GetValue(2).GetAs<uint8_t>(), 1);
    EXPECT_TRUE(result.GetValue(3).IsNull());
  }
}

}  // namespace bumblebee
