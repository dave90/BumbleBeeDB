//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// date_part_test.cpp
//
// Identification: test/unit/type/date_part_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "type/date_part.h"

#include <cstdint>
#include <limits>
#include <string>

#include "common/exception.h"
#include "gtest/gtest.h"
#include "type/date.h"

namespace bumblebee {

static auto Day(int32_t year, int32_t month, int32_t day) -> date_t {
  date_t date = 0;
  EXPECT_TRUE(Date::TryFromDate(year, month, day, date));
  return date;
}

TEST(DatePartTest, ParsesSpellings) {
  EXPECT_EQ(TryParseDatePart("minute"), DatePart::Minute);
  EXPECT_EQ(TryParseDatePart("MINUTES"), DatePart::Minute);
  EXPECT_EQ(TryParseDatePart("m"), DatePart::Minute);
  EXPECT_EQ(TryParseDatePart("mon"), DatePart::Month);
  EXPECT_EQ(TryParseDatePart("doy"), DatePart::DayOfYear);
  EXPECT_EQ(TryParseDatePart("weekday"), DatePart::DayOfWeek);
  EXPECT_FALSE(TryParseDatePart("fortnight").has_value());
  EXPECT_FALSE(TryParseDatePart("").has_value());
}

TEST(DatePartTest, IsoWeekBelongsToTheYearOfItsThursday) {
  // 2021-01-01 is a Friday: still week 53 of 2020.
  EXPECT_EQ(ExtractFromDate(DatePart::Week, Day(2021, 1, 1)), 53);
  EXPECT_EQ(ExtractFromDate(DatePart::IsoYear, Day(2021, 1, 1)), 2020);
  // 2024-12-30 is a Monday: already week 1 of 2025.
  EXPECT_EQ(ExtractFromDate(DatePart::Week, Day(2024, 12, 30)), 1);
  EXPECT_EQ(ExtractFromDate(DatePart::IsoYear, Day(2024, 12, 30)), 2025);
}

TEST(DatePartTest, DayOfWeekBeforeAndAfterTheEpoch) {
  EXPECT_EQ(ExtractFromDate(DatePart::DayOfWeek, Day(1970, 1, 1)), 4);    // Thursday
  EXPECT_EQ(ExtractFromDate(DatePart::DayOfWeek, Day(1969, 12, 28)), 0);  // Sunday
  EXPECT_EQ(ExtractFromDate(DatePart::IsoDayOfWeek, Day(1969, 12, 28)), 7);
  EXPECT_EQ(ExtractFromDate(DatePart::IsoDayOfWeek, Day(1969, 12, 29)), 1);  // Monday
}

TEST(DatePartTest, CenturyBoundaries) {
  // Extracting counts centuries from year 1; truncating goes to the year divisible by 100.
  EXPECT_EQ(ExtractFromDate(DatePart::Century, Day(2000, 12, 31)), 20);
  EXPECT_EQ(ExtractFromDate(DatePart::Century, Day(2001, 1, 1)), 21);
  EXPECT_EQ(ExtractFromDate(DatePart::Millennium, Day(2001, 1, 1)), 3);
  EXPECT_EQ(TruncateDate(DatePart::Century, Day(2013, 7, 14)), Day(2000, 1, 1));
}

TEST(DatePartTest, DayOfYearInALeapYear) {
  EXPECT_EQ(ExtractFromDate(DatePart::DayOfYear, Day(2024, 12, 31)), 366);
  EXPECT_EQ(ExtractFromDate(DatePart::DayOfYear, Day(2023, 12, 31)), 365);
}

TEST(DatePartTest, TruncatesDates) {
  const auto date = Day(2013, 8, 15);  // a Thursday
  EXPECT_EQ(TruncateDate(DatePart::Day, date), date);
  EXPECT_EQ(TruncateDate(DatePart::Week, date), Day(2013, 8, 12));
  EXPECT_EQ(TruncateDate(DatePart::Month, date), Day(2013, 8, 1));
  EXPECT_EQ(TruncateDate(DatePart::Quarter, date), Day(2013, 7, 1));
  EXPECT_EQ(TruncateDate(DatePart::Year, date), Day(2013, 1, 1));
  EXPECT_EQ(TruncateDate(DatePart::Decade, date), Day(2010, 1, 1));
}

TEST(DatePartTest, OutOfRangeThrows) {
  EXPECT_THROW(CheckedFromEpochSeconds(std::numeric_limits<int64_t>::max()), ExecutionException);
  EXPECT_THROW(CheckedFromEpochSeconds(std::numeric_limits<int64_t>::min()), ExecutionException);
  EXPECT_THROW(CheckedMidnight(std::numeric_limits<date_t>::max()), ExecutionException);
  EXPECT_THROW(TruncateDate(DatePart::Year, std::numeric_limits<date_t>::min()), ExecutionException);
  EXPECT_THROW(TruncateDate(DatePart::Week, std::numeric_limits<date_t>::min()), ExecutionException);
}

TEST(DatePartTest, TimeOfDayAtTheEndsOfTheRange) {
  constexpr auto min = std::numeric_limits<timestamp_t>::min();
  constexpr auto max = std::numeric_limits<timestamp_t>::max();
  EXPECT_EQ(Timestamp::GetTime(min), 71945224192);  // 19:59:05.224192
  EXPECT_EQ(Timestamp::GetTime(max), 14454775807);  // 04:00:54.775807
  EXPECT_EQ(Timestamp::GetTime(-1), Timestamp::MICROS_PER_DAY - 1);
}

TEST(DatePartTest, WeekdayOfTheExtremeDates) {
  // The ISO week code relies on these to stay clear of overflow.
  EXPECT_EQ(ExtractFromDate(DatePart::IsoDayOfWeek, std::numeric_limits<date_t>::min()), 2);
  EXPECT_EQ(ExtractFromDate(DatePart::IsoDayOfWeek, std::numeric_limits<date_t>::max()), 5);
}

}  // namespace bumblebee
