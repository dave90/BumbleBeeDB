//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// date_part.cpp
//
// Identification: src/type/date_part.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "type/date_part.h"

#include <string_view>

#include "common/exception.h"
#include "common/macros.h"
#include "common/util/string_util.h"
#include "fmt/format.h"
#include "type/date.h"

namespace bumblebee {

/** One accepted spelling. The first spelling listed for a part is its canonical name. */
struct DatePartSpelling {
  std::string_view name_;
  DatePart part_;
};

static constexpr DatePartSpelling DATE_PART_SPELLINGS[] = {
    {"millennium", DatePart::Millennium},
    {"millennia", DatePart::Millennium},
    {"century", DatePart::Century},
    {"centuries", DatePart::Century},
    {"decade", DatePart::Decade},
    {"decades", DatePart::Decade},
    {"dec", DatePart::Decade},
    {"year", DatePart::Year},
    {"years", DatePart::Year},
    {"yr", DatePart::Year},
    {"yrs", DatePart::Year},
    {"y", DatePart::Year},
    {"quarter", DatePart::Quarter},
    {"quarters", DatePart::Quarter},
    {"month", DatePart::Month},
    {"months", DatePart::Month},
    {"mon", DatePart::Month},
    {"mons", DatePart::Month},
    {"week", DatePart::Week},
    {"weeks", DatePart::Week},
    {"w", DatePart::Week},
    {"day", DatePart::Day},
    {"days", DatePart::Day},
    {"d", DatePart::Day},
    {"hour", DatePart::Hour},
    {"hours", DatePart::Hour},
    {"hr", DatePart::Hour},
    {"hrs", DatePart::Hour},
    {"h", DatePart::Hour},
    {"minute", DatePart::Minute},
    {"minutes", DatePart::Minute},
    {"min", DatePart::Minute},
    {"mins", DatePart::Minute},
    {"m", DatePart::Minute},
    {"second", DatePart::Second},
    {"seconds", DatePart::Second},
    {"sec", DatePart::Second},
    {"secs", DatePart::Second},
    {"s", DatePart::Second},
    {"millisecond", DatePart::Millisecond},
    {"milliseconds", DatePart::Millisecond},
    {"ms", DatePart::Millisecond},
    {"msec", DatePart::Millisecond},
    {"microsecond", DatePart::Microsecond},
    {"microseconds", DatePart::Microsecond},
    {"us", DatePart::Microsecond},
    {"usec", DatePart::Microsecond},
    {"dow", DatePart::DayOfWeek},
    {"dayofweek", DatePart::DayOfWeek},
    {"weekday", DatePart::DayOfWeek},
    {"isodow", DatePart::IsoDayOfWeek},
    {"doy", DatePart::DayOfYear},
    {"dayofyear", DatePart::DayOfYear},
    {"isoyear", DatePart::IsoYear},
    {"epoch", DatePart::Epoch},
};

auto TryParseDatePart(const std::string &name) -> std::optional<DatePart> {
  const auto lower = StringUtil::Lower(name);
  for (const auto &spelling : DATE_PART_SPELLINGS) {
    if (spelling.name_ == lower) {
      return spelling.part_;
    }
  }
  return std::nullopt;
}

auto DatePartName(DatePart part) -> const char * {
  for (const auto &spelling : DATE_PART_SPELLINGS) {
    if (spelling.part_ == part) {
      return spelling.name_.data();  // a literal, so NUL-terminated
    }
  }
  UNREACHABLE("every DatePart has a spelling");
}

auto IsTruncationUnit(DatePart part) -> bool { return part <= DatePart::Microsecond; }

auto IsTimeOfDayPart(DatePart part) -> bool { return part >= DatePart::Hour && part <= DatePart::Microsecond; }

/** @brief The ISO day of the week, Monday = 1 to Sunday = 7. */
static auto IsoDayOfWeek(date_t date) -> int32_t {
  // Day 0 (1970-01-01) is a Thursday. Reduce before shifting, so no date can overflow.
  return ((date % 7) + 7 + 3) % 7 + 1;
}

/** @brief The day of the year, 1-based. */
static auto DayOfYear(int32_t year, int32_t month, int32_t day) -> int32_t {
  return (Date::IsLeapYear(year) ? Date::CUMULATIVE_LEAP_DAYS : Date::CUMULATIVE_DAYS)[month - 1] + day;
}

/** @brief The ISO year and week of `date`: those of the Thursday in the same Monday-to-Sunday week. */
static void IsoYearWeek(date_t date, int32_t &iso_year, int32_t &iso_week) {
  int32_t month;
  int32_t day;
  // Cannot overflow: the first date_t is a Tuesday (moved forward), the last a Friday (moved back).
  Date::Convert(date + 4 - IsoDayOfWeek(date), iso_year, month, day);
  iso_week = (DayOfYear(iso_year, month, day) - 1) / 7 + 1;
}

auto ExtractFromDate(DatePart part, date_t date) -> int64_t {
  if (part == DatePart::DayOfWeek) {
    return IsoDayOfWeek(date) % 7;
  }
  if (part == DatePart::IsoDayOfWeek) {
    return IsoDayOfWeek(date);
  }
  if (part == DatePart::Week || part == DatePart::IsoYear) {
    int32_t iso_year;
    int32_t iso_week;
    IsoYearWeek(date, iso_year, iso_week);
    return part == DatePart::Week ? iso_week : iso_year;
  }

  int32_t year;
  int32_t month;
  int32_t day;
  Date::Convert(date, year, month, day);
  switch (part) {
    case DatePart::Millennium:
      return year > 0 ? (year - 1) / 1000 + 1 : year / 1000 - 1;
    case DatePart::Century:
      return year > 0 ? (year - 1) / 100 + 1 : year / 100 - 1;
    case DatePart::Decade:
      return year / 10;
    case DatePart::Year:
      return year;
    case DatePart::Quarter:
      return (month - 1) / 3 + 1;
    case DatePart::Month:
      return month;
    case DatePart::Day:
      return day;
    case DatePart::DayOfYear:
      return DayOfYear(year, month, day);
    default:
      UNREACHABLE("not a date field");
  }
}

auto ExtractFromTime(DatePart part, int64_t time) -> int64_t {
  switch (part) {
    case DatePart::Hour:
      return time / Timestamp::MICROS_PER_HOUR;
    case DatePart::Minute:
      return time % Timestamp::MICROS_PER_HOUR / Timestamp::MICROS_PER_MINUTE;
    case DatePart::Second:
      return time % Timestamp::MICROS_PER_MINUTE / Timestamp::MICROS_PER_SEC;
    case DatePart::Millisecond:
      return time % Timestamp::MICROS_PER_MINUTE / Timestamp::MICROS_PER_MSEC;
    case DatePart::Microsecond:
      return time % Timestamp::MICROS_PER_MINUTE;
    default:
      UNREACHABLE("not a time-of-day field");
  }
}

auto TruncateDate(DatePart part, date_t date) -> date_t {
  if (part == DatePart::Day) {
    return date;
  }

  date_t result = 0;
  bool ok;
  if (part == DatePart::Week) {
    ok = !__builtin_sub_overflow(date, IsoDayOfWeek(date) - 1, &result);
  } else {
    int32_t year;
    int32_t month;
    int32_t day;
    Date::Convert(date, year, month, day);
    switch (part) {
      case DatePart::Millennium:
        year = year / 1000 * 1000;
        month = 1;
        break;
      case DatePart::Century:
        year = year / 100 * 100;
        month = 1;
        break;
      case DatePart::Decade:
        year = year / 10 * 10;
        month = 1;
        break;
      case DatePart::Year:
        month = 1;
        break;
      case DatePart::Quarter:
        month = (month - 1) / 3 * 3 + 1;
        break;
      case DatePart::Month:
        break;
      default:
        UNREACHABLE("not a unit of a day or longer");
    }
    ok = Date::TryFromDate(year, month, 1, result);
  }
  if (!ok) {
    throw ExecutionException(fmt::format("date_trunc('{}', ...) is out of the DATE range", DatePartName(part)));
  }
  return result;
}

auto CheckedMidnight(date_t date) -> timestamp_t {
  timestamp_t result;
  if (__builtin_mul_overflow(static_cast<int64_t>(date), Timestamp::MICROS_PER_DAY, &result)) {
    throw ExecutionException("the date is out of the TIMESTAMP range");
  }
  return result;
}

auto CheckedFromEpochSeconds(int64_t seconds) -> timestamp_t {
  timestamp_t result;
  if (__builtin_mul_overflow(seconds, Timestamp::MICROS_PER_SEC, &result)) {
    throw ExecutionException(fmt::format("to_timestamp: {} seconds is out of the TIMESTAMP range", seconds));
  }
  return result;
}

}  // namespace bumblebee
