//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// vector_cast.cpp
//
// Identification: src/type/vector/operations/vector_cast.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>

#include "common/exception.h"
#include "common/macros.h"
#include "common/numeric_utils.h"
#include "type/null_value.h"
#include "type/vector/operations/unary_execution.h"
#include "type/vector/operator/cast_operators.h"
#include "type/date.h"
#include "type/decimal.h"
#include "type/timestamp.h"
#include "type/vector/operations/vector_operations.h"

namespace bumblebee {

/** The state a cast loop threads through: where to put strings, and where to report errors. */
struct VectorTryCastData {
  VectorTryCastData(Vector &result, std::string *error_message) : result_(result), error_message_(error_message) {}

  Vector &result_;
  std::string *error_message_;
  bool all_converted_{true};
};

/** The state a DECIMAL to string loop needs: the source's width and scale. */
struct DecimalCastInput {
  DecimalCastInput(Vector &result, int width, int scale) : result_(result), width_(width), scale_(scale) {}

  Vector &result_;
  int width_;
  int scale_;
};

/** @brief Record a failed conversion and yield the physical NULL fill for the row. */
struct HandleVectorCastError {
  template <class RESULT_TYPE>
  static auto Operation(const std::string &error_message, std::string *error_message_ptr, bool &all_converted)
      -> RESULT_TYPE {
    if (error_message_ptr != nullptr) {
      *error_message_ptr = error_message;
    }
    all_converted = false;
    return NullValue<RESULT_TYPE>();
  }
};

/** @brief Run a checked cast functor, turning a failure into a NULL plus an error. */
template <class OP>
struct VectorTryCastOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static auto Operation(INPUT_TYPE input, idx_t idx, void *dataptr) -> RESULT_TYPE {
    RESULT_TYPE output;
    auto *data = reinterpret_cast<VectorTryCastData *>(dataptr);
    if (OP::template Operation<INPUT_TYPE, RESULT_TYPE>(input, output)) {
      return output;
    }
    // A failed conversion is a NULL, not a silently-wrong value. Clear the row's validity so
    // the result reads as NULL rather than as NullValue<RESULT_TYPE>() — a sentinel that
    // otherwise surfaces as a legitimate-looking 0 / INT_MIN and corrupts downstream reads.
    data->result_.SetInvalid(idx);
    return HandleVectorCastError::Operation<RESULT_TYPE>("error during conversion!", data->error_message_,
                                                         data->all_converted_);
  }
};

/** @brief Run a to-string cast functor, handing it the result Vector so it can use its heap. */
template <class OP>
struct VectorStringCastOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static auto Operation(INPUT_TYPE input, void *dataptr) -> RESULT_TYPE {
    auto *result = reinterpret_cast<VectorTryCastData *>(dataptr);
    return OP::template Operation<INPUT_TYPE>(input, result->result_);
  }
};

/** @brief Render a DECIMAL row as a string. */
struct StringCastFromDecimalOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static auto Operation(INPUT_TYPE input, void *dataptr) -> RESULT_TYPE {
    auto *data = reinterpret_cast<DecimalCastInput *>(dataptr);
    return StringTryCastFromDecimal::Operation<INPUT_TYPE>(input, static_cast<uint8_t>(data->width_),
                                                           static_cast<uint8_t>(data->scale_), data->result_);
  }
};

/** The state a cast INTO a DECIMAL threads through: the range to check, and where to report errors. */
struct ToDecimalInput {
  ToDecimalInput(Vector &result, int source_scale, std::string *error_message)
      : result_(result),
        width_(result.GetLogicalType().GetDecimalData().width_),
        scale_(result.GetLogicalType().GetDecimalData().scale_),
        scales_up_(scale_ >= source_scale),
        factor_(NumericHelper::POWERS_OF_TEN[std::abs(scale_ - source_scale)]),
        limit_(NumericHelper::POWERS_OF_TEN[width_]),
        error_message_(error_message) {}

  /** @brief Turn row `idx` into a NULL and record why. */
  template <class RESULT_TYPE>
  auto Fail(idx_t idx, const char *error) -> RESULT_TYPE {
    result_.SetInvalid(idx);
    return HandleVectorCastError::Operation<RESULT_TYPE>(error, error_message_, all_converted_);
  }

  Vector &result_;
  int width_;
  int scale_;
  bool scales_up_;  // whether `factor_` multiplies the source value or divides it
  int64_t factor_;
  int64_t limit_;  // 10^width: the backing integer lies strictly between -limit_ and limit_
  std::string *error_message_;
  bool all_converted_{true};
};

/**
 * @brief Rescale a number into a DECIMAL's backing integer.
 *
 * Rounding is to nearest, not truncation: casting 1.999 to DECIMAL(x, 2) gives 2.00. A value of
 * more digits than the target's width fails instead of wrapping around its backing integer.
 * Integers are rescaled in integer arithmetic: a floating-point detour is inexact past 2^53.
 */
struct DecimalCastOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static auto Operation(INPUT_TYPE input, idx_t idx, void *dataptr) -> RESULT_TYPE {
    auto *data = reinterpret_cast<ToDecimalInput *>(dataptr);
    int64_t value = 0;
    bool in_range = false;
    if constexpr (std::is_floating_point_v<INPUT_TYPE>) {
      const auto scaled = std::round(static_cast<long double>(input) * static_cast<long double>(data->factor_));
      in_range = std::abs(scaled) < static_cast<long double>(data->limit_);  // false for a NaN
      value = in_range ? static_cast<int64_t>(scaled) : 0;
    } else if (data->scales_up_) {
      // Exact: a scale never exceeds its width, so factor_ divides limit_.
      const auto bound = data->limit_ / data->factor_;
      if constexpr (std::is_unsigned_v<INPUT_TYPE>) {
        in_range = static_cast<uint64_t>(input) < static_cast<uint64_t>(bound);
      } else {
        in_range = static_cast<int64_t>(input)<bound &&static_cast<int64_t>(input)> - bound;
      }
      value = in_range ? static_cast<int64_t>(input) * data->factor_ : 0;
    } else {
      const auto wide = static_cast<int64_t>(input);
      const auto remainder = wide % data->factor_;
      const auto half = data->factor_ / 2;
      value = wide / data->factor_ + static_cast<int64_t>(remainder >= half) - static_cast<int64_t>(remainder <= -half);
      in_range = value < data->limit_ && value > -data->limit_;
    }
    return in_range ? static_cast<RESULT_TYPE>(value) : data->Fail<RESULT_TYPE>(idx, "the value is out of range");
  }
};

/** @brief Parse a STRING row as a DECIMAL's backing integer. */
struct StringToDecimalOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static auto Operation(INPUT_TYPE input, idx_t idx, void *dataptr) -> RESULT_TYPE {
    auto *data = reinterpret_cast<ToDecimalInput *>(dataptr);
    int64_t value = 0;
    const char *error = nullptr;
    if (!Decimal::TryParse(input.GetDataUnsafe(), input.Size(), data->width_, data->scale_, value, &error)) {
      return data->Fail<RESULT_TYPE>(idx, error);
    }
    return static_cast<RESULT_TYPE>(value);
  }
};

/**
 * @brief Turn a DECIMAL's backing integers back into real numbers by dividing out the scale.
 *
 * The divisor is resolved once per vector rather than per row (the per-row form re-read the scale
 * through a `void *` and could not vectorize), and the division is in `double`: the same formula
 * DuckDB uses (`double(value) / 10^scale`), so results agree with it bit for bit. A DECIMAL's
 * scale is never negative, and scale 0 divides by 1.0, which is exact.
 */
template <class INPUT_TYPE, class RESULT_TYPE>
static auto DecimalToFloatingLoop(Vector &source, Vector &result, idx_t count) -> bool {
  const auto scale = source.GetLogicalType().GetDecimalData().scale_;
  BUMBLEBEE_ASSERT(scale >= 0 && scale < 40, "a DECIMAL scale lies in [0, 40)");
  const double divisor = NumericHelper::DOUBLE_POWERS_OF_TEN[scale];
  UnaryExecution::Execute<INPUT_TYPE, RESULT_TYPE>(source, result, count, [divisor](INPUT_TYPE input) {
    return static_cast<RESULT_TYPE>(static_cast<double>(input) / divisor);
  });
  return true;
}

template <class SRC, class DST, class OP>
static auto VectorCastLoop(Vector &source, Vector &result, idx_t count, std::string *error_message) -> bool {
  VectorTryCastData input(result, error_message);
  // The index-aware variant so a per-row failure can mark that row NULL in the result.
  UnaryExecution::GenericExecuteWithIndex<SRC, DST, VectorTryCastOperator<OP>>(source, result, count, &input);
  return input.all_converted_;
}

template <class SRC, class DST, class OP>
static auto VectorStringCastLoop(Vector &source, Vector &result, idx_t count, std::string *error_message) -> bool {
  VectorTryCastData input(result, error_message);
  UnaryExecution::GenericExecute<SRC, DST, VectorStringCastOperator<OP>>(source, result, count, &input);
  return input.all_converted_;
}

/** @brief Run a cast into a DECIMAL, dispatching on its backing integer. */
template <class SRC, class OP>
static auto ToDecimalCastSwitch(Vector &source, Vector &result, idx_t count, std::string *error_message) -> bool {
  const int source_scale =
      source.GetLogicalTypeId() == LogicalTypeId::DECIMAL ? source.GetLogicalType().GetDecimalData().scale_ : 0;
  ToDecimalInput input(result, source_scale, error_message);
  switch (result.GetType()) {
    case PhysicalType::SMALLINT:
      UnaryExecution::GenericExecuteWithIndex<SRC, int16_t, OP>(source, result, count, &input);
      break;
    case PhysicalType::INTEGER:
      UnaryExecution::GenericExecuteWithIndex<SRC, int32_t, OP>(source, result, count, &input);
      break;
    case PhysicalType::BIGINT:
      UnaryExecution::GenericExecuteWithIndex<SRC, int64_t, OP>(source, result, count, &input);
      break;
    default:
      throw NotImplementedException(
          fmt::format("cast: unsupported DECIMAL backing type {}", LogicalType::NameOf(result.GetType())));
  }
  return input.all_converted_;
}

/** @brief Turn a number into a BOOLEAN: 0 is false, any other one is true and stored as exactly 1. Never fails. */
template <class SRC>
static auto NumericToBooleanLoop(Vector &source, Vector &result, idx_t count) -> bool {
  UnaryExecution::Execute<SRC, uint8_t>(source, result, count,
                                        [](SRC input) { return static_cast<uint8_t>(input != 0); });
  return true;
}

/** @brief Render a BOOLEAN as `true` or `false`; both fit a string's inline bytes. */
static auto BooleanToStringLoop(Vector &source, Vector &result, idx_t count) -> bool {
  UnaryExecution::Execute<uint8_t, string_t>(
      source, result, count, [](uint8_t input) { return input != 0 ? string_t("true") : string_t("false"); });
  return true;
}

/** @brief Cast a numeric source to whatever `result` is typed as. */
template <class SRC>
static auto NumericCastSwitch(Vector &source, Vector &result, idx_t count, std::string *error_message) -> bool {
  switch (result.GetLogicalTypeId()) {
    case LogicalTypeId::TINYINT:
      return VectorCastLoop<SRC, int8_t, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::SMALLINT:
      return VectorCastLoop<SRC, int16_t, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::INTEGER:
      return VectorCastLoop<SRC, int32_t, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::BOOLEAN:
      return NumericToBooleanLoop<SRC>(source, result, count);
    case LogicalTypeId::UTINYINT:
      return VectorCastLoop<SRC, uint8_t, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::USMALLINT:
      return VectorCastLoop<SRC, uint16_t, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::UINTEGER:
      return VectorCastLoop<SRC, uint32_t, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::HASH:
    case LogicalTypeId::ADDRESS:
    case LogicalTypeId::UBIGINT:
      return VectorCastLoop<SRC, uint64_t, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::BIGINT:
      return VectorCastLoop<SRC, int64_t, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::FLOAT:
      return VectorCastLoop<SRC, float, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::DOUBLE:
      return VectorCastLoop<SRC, double, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::STRING:
      return VectorStringCastLoop<SRC, string_t, StringTryCast>(source, result, count, error_message);
    case LogicalTypeId::DATE:
      // A DATE is physically an int32: the number of days since the epoch. A plain numeric
      // value (a constant folded out of file metadata, say) maps straight onto it.
      return VectorCastLoop<SRC, int32_t, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::TIMESTAMP:
      // A TIMESTAMP is physically an int64: microseconds since the epoch.
      return VectorCastLoop<SRC, int64_t, NumericTryCast>(source, result, count, error_message);
    case LogicalTypeId::DECIMAL:
      return ToDecimalCastSwitch<SRC, DecimalCastOperator>(source, result, count, error_message);
    default:
      throw NotImplementedException(
          fmt::format("cast: unsupported target type {}", LogicalType::NameOf(result.GetLogicalTypeId())));
  }
}

/** @brief Parse a STRING row into a date_t ("YYYY-MM-DD", whole input must parse). */
struct TryStringToDateCast {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static inline auto Operation(INPUT_TYPE &val, RESULT_TYPE &result) -> bool {
    idx_t pos = 0;
    date_t parsed = 0;
    if (!Date::TryConvertDate(val.GetDataUnsafe(), val.Size(), pos, parsed, /*strict=*/true)) {
      return false;
    }
    result = parsed;
    return true;
  }
};

/** @brief Parse a STRING row into a timestamp_t ("YYYY-MM-DD[ HH:MM:SS[.ffffff]]"). */
struct TryStringToTimestampCast {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static inline auto Operation(INPUT_TYPE &val, RESULT_TYPE &result) -> bool {
    timestamp_t parsed = 0;
    if (!Timestamp::TryConvertTimestamp(val.GetDataUnsafe(), val.Size(), parsed)) {
      return false;
    }
    result = parsed;
    return true;
  }
};

/**
 * @brief Parse a STRING row into a BOOLEAN: `true`/`t`/`1` or `false`/`f`/`0`, in any case.
 *
 * Only 1 and 0 are ever written: comparisons read a BOOLEAN's byte, so any other one would equal neither.
 * The parser writes the literals `true` and `false` as casts of 't' and 'f', so they come through here too.
 */
struct TryStringToBooleanCast {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static inline auto Operation(INPUT_TYPE &val, RESULT_TYPE &result) -> bool {
    const std::string_view text(val.GetDataUnsafe(), val.Size());
    if (Matches(text, "true") || Matches(text, "t") || text == "1") {
      result = 1;
      return true;
    }
    if (Matches(text, "false") || Matches(text, "f") || text == "0") {
      result = 0;
      return true;
    }
    return false;
  }

 private:
  /** @return Whether `text` is the lower-case word `word`, ignoring the case of `text`. */
  static auto Matches(std::string_view text, std::string_view word) -> bool {
    return std::equal(text.begin(), text.end(), word.begin(), word.end(), [](char a, char b) {
      return (a >= 'A' && a <= 'Z' ? static_cast<char>(a - 'A' + 'a') : a) == b;
    });
  }
};

/** @brief Parse a STRING source into whatever `result` is typed as. */
static auto StringCastSwitch(Vector &source, Vector &result, idx_t count, std::string *error_message) -> bool {
  // BOOLEAN, DATE, TIMESTAMP and DECIMAL share physical types with plain integers; dispatch on the LOGICAL
  // type first so "2024-01-01" parses as a calendar date instead of failing as an integer literal.
  switch (result.GetLogicalTypeId()) {
    case LogicalTypeId::BOOLEAN:
      return VectorCastLoop<string_t, uint8_t, TryStringToBooleanCast>(source, result, count, error_message);
    case LogicalTypeId::DATE:
      return VectorCastLoop<string_t, int32_t, TryStringToDateCast>(source, result, count, error_message);
    case LogicalTypeId::TIMESTAMP:
      return VectorCastLoop<string_t, int64_t, TryStringToTimestampCast>(source, result, count, error_message);
    case LogicalTypeId::DECIMAL:
      return ToDecimalCastSwitch<string_t, StringToDecimalOperator>(source, result, count, error_message);
    default:
      break;
  }
  switch (result.GetType()) {
    case PhysicalType::TINYINT:
      return VectorCastLoop<string_t, int8_t, TryIntegerCast>(source, result, count, error_message);
    case PhysicalType::SMALLINT:
      return VectorCastLoop<string_t, int16_t, TryIntegerCast>(source, result, count, error_message);
    case PhysicalType::INTEGER:
      return VectorCastLoop<string_t, int32_t, TryIntegerCast>(source, result, count, error_message);
    case PhysicalType::UTINYINT:
      return VectorCastLoop<string_t, uint8_t, TryIntegerCast>(source, result, count, error_message);
    case PhysicalType::USMALLINT:
      return VectorCastLoop<string_t, uint16_t, TryIntegerCast>(source, result, count, error_message);
    case PhysicalType::UINTEGER:
      return VectorCastLoop<string_t, uint32_t, TryIntegerCast>(source, result, count, error_message);
    case PhysicalType::UBIGINT:
      return VectorCastLoop<string_t, uint64_t, TryIntegerCast>(source, result, count, error_message);
    case PhysicalType::BIGINT:
      return VectorCastLoop<string_t, int64_t, TryIntegerCast>(source, result, count, error_message);
    case PhysicalType::FLOAT:
      return VectorCastLoop<string_t, float, TryDoubleCast>(source, result, count, error_message);
    case PhysicalType::DOUBLE:
      return VectorCastLoop<string_t, double, TryDoubleCast>(source, result, count, error_message);
    default:
      throw NotImplementedException(
          fmt::format("cast: cannot cast a STRING to {}", LogicalType::NameOf(result.GetType())));
  }
}

/** @brief Cast a DECIMAL source to whatever `result` is typed as. */
template <class INPUT_TYPE>
static auto DecimalCastSwitch(Vector &source, Vector &result, idx_t count, std::string *error_message) -> bool {
  BUMBLEBEE_ASSERT(source.GetLogicalTypeId() == LogicalTypeId::DECIMAL, "the source must be a DECIMAL");

  switch (result.GetLogicalTypeId()) {
    case LogicalTypeId::STRING: {
      const auto &decimal_data = source.GetLogicalType().GetDecimalData();
      DecimalCastInput input(result, decimal_data.width_, decimal_data.scale_);
      UnaryExecution::GenericExecute<INPUT_TYPE, string_t, StringCastFromDecimalOperator>(source, result, count,
                                                                                          &input);
      return true;
    }
    case LogicalTypeId::BOOLEAN:
      return NumericToBooleanLoop<INPUT_TYPE>(source, result, count);  // the scale does not matter to a 0
    case LogicalTypeId::DECIMAL:
      return ToDecimalCastSwitch<INPUT_TYPE, DecimalCastOperator>(source, result, count, error_message);
    case LogicalTypeId::FLOAT:
      return DecimalToFloatingLoop<INPUT_TYPE, float>(source, result, count);
    case LogicalTypeId::DOUBLE:
      return DecimalToFloatingLoop<INPUT_TYPE, double>(source, result, count);
    default:
      throw NotImplementedException(
          fmt::format("cast: cannot cast a DECIMAL to {}", LogicalType::NameOf(result.GetLogicalTypeId())));
  }
}

/** @brief Render a DATE row as a string. */
struct StringCastFromDateOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static auto Operation(INPUT_TYPE input, void *dataptr) -> RESULT_TYPE {
    auto *data = reinterpret_cast<VectorTryCastData *>(dataptr);
    return StringCastFromDate::Operation<INPUT_TYPE>(input, data->result_);
  }
};

static auto DateCastSwitch(Vector &source, Vector &result, idx_t count, std::string *error_message) -> bool {
  VectorTryCastData input(result, error_message);
  if (result.GetLogicalTypeId() == LogicalTypeId::STRING) {
    UnaryExecution::GenericExecute<int32_t, string_t, StringCastFromDateOperator>(source, result, count, &input);
    return true;
  }
  throw NotImplementedException(
      fmt::format("cast: cannot cast a DATE to {}", LogicalType::NameOf(result.GetLogicalTypeId())));
}

/** @brief Render a TIMESTAMP row as a string. */
struct StringCastFromTimestampOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static auto Operation(INPUT_TYPE input, void *dataptr) -> RESULT_TYPE {
    auto *data = reinterpret_cast<VectorTryCastData *>(dataptr);
    return StringCastFromTimestamp::Operation<INPUT_TYPE>(input, data->result_);
  }
};

static auto TimestampCastSwitch(Vector &source, Vector &result, idx_t count, std::string *error_message) -> bool {
  VectorTryCastData input(result, error_message);
  if (result.GetLogicalTypeId() == LogicalTypeId::STRING) {
    UnaryExecution::GenericExecute<int64_t, string_t, StringCastFromTimestampOperator>(source, result, count, &input);
    return true;
  }
  throw NotImplementedException(
      fmt::format("cast: cannot cast a TIMESTAMP to {}", LogicalType::NameOf(result.GetLogicalTypeId())));
}

void VectorOperations::Cast(Vector &source, Vector &target, idx_t source_count) {
  if (source.GetLogicalType() != target.GetLogicalType()) {
    (void)TryCast(source, target, source_count, nullptr);  // non-strict: failed rows are already NULLed
  } else {
    // Same type: nothing to convert, just move the bytes.
    Copy(source, target, source_count, 0, 0);
  }
}

auto VectorOperations::TryCast(Vector &source, Vector &target, idx_t source_count, std::string *error_message) -> bool {
  BUMBLEBEE_ASSERT(source.GetLogicalType() != target.GetLogicalType(), "TryCast: the types are already the same");

  // UNKNOWN is the untyped NULL literal: its vectors carry only NULLs, so casting to any type is a
  // constant NULL broadcast of the target (Reference keeps the target's own type for a null value).
  if (source.GetLogicalTypeId() == LogicalTypeId::UNKNOWN) {
    target.Reference(Value::Null(target.GetLogicalType()));
    return true;
  }

  switch (source.GetLogicalTypeId()) {
    case LogicalTypeId::TINYINT:
      return NumericCastSwitch<int8_t>(source, target, source_count, error_message);
    case LogicalTypeId::SMALLINT:
      return NumericCastSwitch<int16_t>(source, target, source_count, error_message);
    case LogicalTypeId::INTEGER:
      return NumericCastSwitch<int32_t>(source, target, source_count, error_message);
    case LogicalTypeId::BOOLEAN:
      if (target.GetLogicalTypeId() == LogicalTypeId::STRING) {
        return BooleanToStringLoop(source, target, source_count);
      }
      return NumericCastSwitch<uint8_t>(source, target, source_count, error_message);
    case LogicalTypeId::UTINYINT:
      return NumericCastSwitch<uint8_t>(source, target, source_count, error_message);
    case LogicalTypeId::USMALLINT:
      return NumericCastSwitch<uint16_t>(source, target, source_count, error_message);
    case LogicalTypeId::UINTEGER:
      return NumericCastSwitch<uint32_t>(source, target, source_count, error_message);
    case LogicalTypeId::HASH:
    case LogicalTypeId::ADDRESS:
    case LogicalTypeId::UBIGINT:
      return NumericCastSwitch<uint64_t>(source, target, source_count, error_message);
    case LogicalTypeId::BIGINT:
      return NumericCastSwitch<int64_t>(source, target, source_count, error_message);
    case LogicalTypeId::FLOAT:
      return NumericCastSwitch<float>(source, target, source_count, error_message);
    case LogicalTypeId::DOUBLE:
      return NumericCastSwitch<double>(source, target, source_count, error_message);
    case LogicalTypeId::STRING:
      return StringCastSwitch(source, target, source_count, error_message);
    case LogicalTypeId::DECIMAL: {
      switch (source.GetType()) {
        case PhysicalType::SMALLINT:
          return DecimalCastSwitch<int16_t>(source, target, source_count, error_message);
        case PhysicalType::INTEGER:
          return DecimalCastSwitch<int32_t>(source, target, source_count, error_message);
        case PhysicalType::BIGINT:
          return DecimalCastSwitch<int64_t>(source, target, source_count, error_message);
        default:
          throw NotImplementedException(
              fmt::format("cast: unsupported DECIMAL backing type {}", LogicalType::NameOf(source.GetType())));
      }
    }
    case LogicalTypeId::DATE:
      return DateCastSwitch(source, target, source_count, error_message);
    case LogicalTypeId::TIMESTAMP:
      return TimestampCastSwitch(source, target, source_count, error_message);
    default:
      throw NotImplementedException(
          fmt::format("cast: unsupported source type {}", LogicalType::NameOf(source.GetLogicalTypeId())));
  }
}

}  // namespace bumblebee
