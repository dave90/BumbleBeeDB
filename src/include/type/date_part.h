//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// date_part.h
//
// Identification: src/include/type/date_part.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "common/config.h"
#include "type/timestamp.h"

namespace bumblebee {

/** A calendar or clock field: the unit of `extract(<part> FROM ts)` and `date_trunc('<part>', ts)`. */
enum class DatePart : uint8_t {
  Millennium,
  Century,
  Decade,
  Year,
  Quarter,
  Month,
  Week,
  Day,
  Hour,
  Minute,
  Second,
  Millisecond,
  Microsecond,
  // The parts below can be extracted but are not units to truncate to.
  DayOfWeek,
  IsoDayOfWeek,
  DayOfYear,
  IsoYear,
  Epoch,
};

/**
 * @brief Parse the SQL spelling of a date part: case-insensitive, singular, plural or abbreviated.
 *
 * @param name The spelling, e.g. `minute`, `MINUTES` or `min`.
 * @return The part, or nullopt when `name` is not one.
 */
auto TryParseDatePart(const std::string &name) -> std::optional<DatePart>;

/** @return The canonical SQL spelling of `part`. */
auto DatePartName(DatePart part) -> const char *;

/** @return True if `date_trunc` accepts `part`. */
auto IsTruncationUnit(DatePart part) -> bool;

/** @return True if `part` lies below the day, so it reads (or keeps) the time of day. */
auto IsTimeOfDayPart(DatePart part) -> bool;

/**
 * @brief The value of a date field.
 *
 * The conventions are DuckDB's: weeks are ISO weeks, `dow` counts from Sunday = 0 and `isodow` from
 * Monday = 1.
 *
 * @param part A part that is neither a time-of-day part nor Epoch.
 * @param date The date, as days since the epoch.
 * @return int64_t The field.
 */
auto ExtractFromDate(DatePart part, date_t date) -> int64_t;

/**
 * @brief The value of a time-of-day field.
 *
 * As in DuckDB, `millisecond` and `microsecond` include the seconds: 12.5 s is 12500 ms.
 *
 * @param part A time-of-day part.
 * @param time The microseconds since midnight.
 * @return int64_t The field.
 */
auto ExtractFromTime(DatePart part, int64_t time) -> int64_t;

/**
 * @brief The first day of the `part` that `date` falls in.
 *
 * A century starts in the year divisible by 100 (1900, 2000), as in DuckDB; same for a millennium.
 *
 * @param part A truncation unit of a day or longer.
 * @param date The date, as days since the epoch.
 * @return date_t The truncated date.
 * @throws ExecutionException If the first day is before the earliest representable date.
 */
auto TruncateDate(DatePart part, date_t date) -> date_t;

/** @return Midnight of `date`. @throws ExecutionException If that is outside the TIMESTAMP range. */
auto CheckedMidnight(date_t date) -> timestamp_t;

/** @return The timestamp `seconds` after the epoch. @throws ExecutionException If out of range. */
auto CheckedFromEpochSeconds(int64_t seconds) -> timestamp_t;

}  // namespace bumblebee
