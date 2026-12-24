#pragma once

#include <charconv>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>

namespace openmedia {

namespace date_time {

struct CivilDate {
  int64_t year;
  unsigned month;
  unsigned day;
};

// Days since 1970-01-01 to a civil date, by the usual era-based algorithm.
// Correct for any date in the proleptic Gregorian calendar.
inline auto civilFromDays(int64_t days) -> CivilDate {
  days += 719'468;
  const int64_t era = (days >= 0 ? days : days - 146'096) / 146'097;
  const int64_t day_of_era = days - era * 146'097;
  const int64_t year_of_era =
      (day_of_era - day_of_era / 1460 + day_of_era / 36'524 - day_of_era / 146'096) / 365;
  const int64_t day_of_year =
      day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
  const int64_t mp = (5 * day_of_year + 2) / 153;

  const auto day = static_cast<unsigned>(day_of_year - (153 * mp + 2) / 5 + 1);
  const auto month = static_cast<unsigned>(mp < 10 ? mp + 3 : mp - 9);
  const int64_t year = year_of_era + era * 400 + (month <= 2 ? 1 : 0);

  return {year, month, day};
}

// Seconds since the Unix epoch as an ISO 8601 UTC timestamp. Negative values
// work: the division floors, so a time before 1970 lands on the right day.
inline auto formatIso8601Utc(int64_t unix_seconds) -> std::string {
  constexpr int64_t SECONDS_PER_DAY = 86'400;

  int64_t days = unix_seconds / SECONDS_PER_DAY;
  int64_t seconds_of_day = unix_seconds % SECONDS_PER_DAY;
  if (seconds_of_day < 0) {
    seconds_of_day += SECONDS_PER_DAY;
    --days;
  }

  const CivilDate date = civilFromDays(days);
  return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", date.year, date.month,
                     date.day, seconds_of_day / 3600, (seconds_of_day / 60) % 60,
                     seconds_of_day % 60);
}

// Days since 1970-01-01 of a civil date, the inverse of civilFromDays().
inline auto daysFromCivil(int64_t year, unsigned month, unsigned day) -> int64_t {
  year -= month <= 2;
  const int64_t era = (year >= 0 ? year : year - 399) / 400;
  const auto year_of_era = static_cast<unsigned>(year - era * 400);
  const unsigned day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
  return era * 146'097 + static_cast<int64_t>(day_of_era) - 719'468;
}

// "YYYY-MM-DD", optionally followed by "THH:MM:SS" (or any leading part of it), as seconds since
// the Unix epoch, taken as UTC; whatever follows, such as a fraction or a zone, is ignored.
inline auto parseIso8601Utc(std::string_view text) -> std::optional<int64_t> {
  constexpr char SEPARATORS[] = {'-', '-', 'T', ':', ':'};
  int field[6] = {};
  const char* at = text.data();
  const char* const end = at + text.size();
  int parsed = 0;
  for (; parsed < 6; ++parsed) {
    if (parsed > 0) {
      if (at == end || *at != SEPARATORS[parsed - 1]) break;
      ++at;
    }
    const auto [next, error] = std::from_chars(at, end, field[parsed]);
    if (error != std::errc {}) break;
    at = next;
  }
  if (parsed < 3 || field[1] < 1 || field[1] > 12 || field[2] < 1 || field[2] > 31) {
    return std::nullopt;
  }
  return daysFromCivil(field[0], static_cast<unsigned>(field[1]), static_cast<unsigned>(field[2])) *
             86'400 +
         int64_t(field[3]) * 3600 + int64_t(field[4]) * 60 + field[5];
}

} // namespace date_time
} // namespace openmedia
