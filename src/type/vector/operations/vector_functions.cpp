//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// vector_functions.cpp
//
// Identification: src/type/vector/operations/vector_functions.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <string_view>

#include "common/exception.h"
#include "common/macros.h"
#include "fmt/format.h"
#include "type/date_part.h"
#include "type/null_value.h"
#include "type/regexp_replacer.h"
#include "type/vector/operations/unary_execution.h"
#include "type/vector/operations/vector_operations.h"

namespace bumblebee {

void VectorOperations::StringLength(Vector &input, Vector &result, idx_t count) {
  UnaryExecution::Execute<string_t, int64_t>(input, result, count, [](string_t str) -> int64_t {
    // Every character has exactly one byte that is not a UTF-8 continuation byte (10xxxxxx).
    const auto *data = str.GetDataUnsafe();
    const auto size = str.Size();
    int64_t length = 0;
    for (idx_t i = 0; i < size; i++) {
      length += static_cast<int64_t>((static_cast<uint8_t>(data[i]) & 0xC0) != 0x80);
    }
    return length;
  });
}

void VectorOperations::EpochSecondsToTimestamp(Vector &input, Vector &result, idx_t count) {
  UnaryExecution::Execute<int64_t, timestamp_t>(input, result, count,
                                                [](int64_t seconds) { return CheckedFromEpochSeconds(seconds); });
}

void VectorOperations::ExtractDatePart(DatePart part, Vector &input, Vector &result, idx_t count) {
  const bool from_date = input.GetLogicalTypeId() == LogicalTypeId::DATE;
  BUMBLEBEE_ASSERT(from_date || input.GetLogicalTypeId() == LogicalTypeId::TIMESTAMP, "expected a temporal input");

  if (part == DatePart::Epoch) {
    if (from_date) {
      UnaryExecution::Execute<date_t, double>(input, result, count, [](date_t date) {
        return static_cast<double>(date) * static_cast<double>(Timestamp::SECS_PER_DAY);
      });
    } else {
      UnaryExecution::Execute<timestamp_t, double>(input, result, count, [](timestamp_t ts) {
        return static_cast<double>(ts) / static_cast<double>(Timestamp::MICROS_PER_SEC);
      });
    }
    return;
  }

  const bool time_part = IsTimeOfDayPart(part);
  if (from_date) {
    UnaryExecution::Execute<date_t, int64_t>(input, result, count, [part, time_part](date_t date) -> int64_t {
      return time_part ? 0 : ExtractFromDate(part, date);  // a DATE is midnight
    });
  } else if (time_part) {
    UnaryExecution::Execute<timestamp_t, int64_t>(
        input, result, count, [part](timestamp_t ts) { return ExtractFromTime(part, Timestamp::GetTime(ts)); });
  } else {
    UnaryExecution::Execute<timestamp_t, int64_t>(
        input, result, count, [part](timestamp_t ts) { return ExtractFromDate(part, Timestamp::GetDate(ts)); });
  }
}

/** @brief The length in microseconds of a time-of-day truncation unit. */
static auto MicrosPerUnit(DatePart part) -> int64_t {
  switch (part) {
    case DatePart::Hour:
      return Timestamp::MICROS_PER_HOUR;
    case DatePart::Minute:
      return Timestamp::MICROS_PER_MINUTE;
    case DatePart::Second:
      return Timestamp::MICROS_PER_SEC;
    case DatePart::Millisecond:
      return Timestamp::MICROS_PER_MSEC;
    case DatePart::Microsecond:
      return 1;
    default:
      UNREACHABLE("not a time-of-day unit");
  }
}

void VectorOperations::TruncateToDatePart(DatePart part, Vector &input, Vector &result, idx_t count) {
  BUMBLEBEE_ASSERT(IsTruncationUnit(part), "not a truncation unit");
  const bool time_part = IsTimeOfDayPart(part);

  if (input.GetLogicalTypeId() == LogicalTypeId::DATE) {
    if (time_part) {
      UnaryExecution::Execute<date_t, timestamp_t>(input, result, count,
                                                   [](date_t date) { return CheckedMidnight(date); });
    } else {
      UnaryExecution::Execute<date_t, date_t>(input, result, count,
                                              [part](date_t date) { return TruncateDate(part, date); });
    }
    return;
  }

  BUMBLEBEE_ASSERT(input.GetLogicalTypeId() == LogicalTypeId::TIMESTAMP, "expected a temporal input");
  if (!time_part) {
    UnaryExecution::Execute<timestamp_t, timestamp_t>(input, result, count, [part](timestamp_t ts) {
      return CheckedMidnight(TruncateDate(part, Timestamp::GetDate(ts)));
    });
    return;
  }
  const auto unit = MicrosPerUnit(part);
  UnaryExecution::Execute<timestamp_t, timestamp_t>(input, result, count, [unit](timestamp_t ts) {
    // `%` truncates towards zero: before the epoch the remainder must be made positive to round down.
    auto rest = ts % unit;
    rest += rest < 0 ? unit : 0;
    timestamp_t truncated;
    if (__builtin_sub_overflow(ts, rest, &truncated)) {
      throw ExecutionException("date_trunc is out of the TIMESTAMP range");
    }
    return truncated;
  });
}

void VectorOperations::RegexpReplace(RegexpReplacer &replacer, Vector &input, Vector &pattern, Vector &replacement,
                                     Vector &result, idx_t count) {
  const bool constant = input.GetVectorType() == VectorType::CONSTANT_VECTOR &&
                        pattern.GetVectorType() == VectorType::CONSTANT_VECTOR &&
                        replacement.GetVectorType() == VectorType::CONSTANT_VECTOR;
  VectorData inputs;
  VectorData patterns;
  VectorData replacements;
  input.Orrify(count, inputs);
  pattern.Orrify(count, patterns);
  replacement.Orrify(count, replacements);
  const auto *input_data = reinterpret_cast<const string_t *>(inputs.data_);
  const auto *pattern_data = reinterpret_cast<const string_t *>(patterns.data_);
  const auto *replacement_data = reinterpret_cast<const string_t *>(replacements.data_);
  const auto view = [](const string_t &str) { return std::string_view(str.GetDataUnsafe(), str.Size()); };

  result.SetVectorType(constant ? VectorType::CONSTANT_VECTOR : VectorType::FLAT_VECTOR);
  auto *result_data = reinterpret_cast<string_t *>(result.GetData());
  // The rows of the pattern and replacement in use: a constant one is set up once per call.
  constexpr auto NO_ROW = static_cast<idx_t>(-1);
  idx_t current_pattern = NO_ROW;
  idx_t current_replacement = NO_ROW;
  const idx_t rows = constant ? std::min<idx_t>(count, 1) : count;
  for (idx_t i = 0; i < rows; i++) {
    const auto input_row = inputs.sel_->GetIndex(i);
    const auto pattern_row = patterns.sel_->GetIndex(i);
    const auto replacement_row = replacements.sel_->GetIndex(i);
    if (!inputs.validity_->RowIsValid(input_row) || !patterns.validity_->RowIsValid(pattern_row) ||
        !replacements.validity_->RowIsValid(replacement_row)) {
      result_data[i] = NullValue<string_t>();
      result.SetInvalid(i);
      continue;
    }
    if (pattern_row != current_pattern) {
      replacer.SetPattern(view(pattern_data[pattern_row]));
      current_pattern = pattern_row;
    }
    if (replacement_row != current_replacement) {
      replacer.SetReplacement(view(replacement_data[replacement_row]));
      current_replacement = replacement_row;
    }
    const auto replaced = replacer.Replace(view(input_data[input_row]));
    result_data[i] = StringVector::AddString(result, replaced.data(), replaced.size());
  }
}

}  // namespace bumblebee
