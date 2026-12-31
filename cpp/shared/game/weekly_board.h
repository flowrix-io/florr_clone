#pragma once
// The weekly leaderboard's week: when it starts, and when it resets.
//
// A week runs from Friday midnight to the next, US Central time (the game's
// home time zone), daylight saving included -- so the reset lands on the
// same wall-clock moment, 12:00 AM Friday, all year. Pure arithmetic on epoch
// milliseconds, no time-zone database, so the server and the client agree on
// it without either asking the operating system.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>

namespace flix {

/// The board's rows per list.
inline constexpr int kWeeklyBoardRows = 10;

namespace weekly_detail {

inline constexpr std::int64_t kDayMillis = 86400000LL;
inline constexpr std::int64_t kHourMillis = 3600000LL;

/// Days from 1970-01-01 to a civil date (Howard Hinnant's days_from_civil).
/// Time O(1), space O(1).
constexpr std::int64_t daysFromCivil(std::int64_t y, int m, int d) {
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const std::int64_t yoe = y - era * 400;
    const std::int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/// 0 for Sunday through 6 for Saturday; 1970-01-01 was a Thursday.
/// Time O(1), space O(1).
constexpr int weekday(std::int64_t days) {
    const std::int64_t w = (days + 4) % 7;
    return static_cast<int>(w < 0 ? w + 7 : w);
}

/// The civil year an epoch day falls in.
/// Time O(1), space O(1).
constexpr std::int64_t yearOfDays(std::int64_t days) {
    const std::int64_t z = days + 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const std::int64_t doe = z - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const int month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    return yoe + era * 400 + (month <= 2 ? 1 : 0);
}

/// The epoch day of the `n`th Sunday (1-based) of a month.
/// Time O(1), space O(1).
constexpr std::int64_t nthSunday(std::int64_t year, int month, int n) {
    const std::int64_t first = daysFromCivil(year, month, 1);
    const int toSunday = (7 - weekday(first)) % 7;
    return first + toSunday + 7 * (n - 1);
}

/// US Central's offset from UTC at an instant: -5h from 2 AM on the second
/// Sunday of March (08:00 UTC) to 2 AM on the first Sunday of November
/// (07:00 UTC), -6h otherwise.
/// Time O(1), space O(1).
constexpr std::int64_t centralOffsetMillis(std::int64_t utcMillis) {
    const std::int64_t days = utcMillis >= 0 ? utcMillis / kDayMillis
                                             : (utcMillis - kDayMillis + 1) / kDayMillis;
    const std::int64_t year = yearOfDays(days);
    const std::int64_t dstStart = nthSunday(year, 3, 2) * kDayMillis + 8 * kHourMillis;
    const std::int64_t dstEnd = nthSunday(year, 11, 1) * kDayMillis + 7 * kHourMillis;
    return utcMillis >= dstStart && utcMillis < dstEnd ? -5 * kHourMillis : -6 * kHourMillis;
}

} // namespace weekly_detail

/// The start of the week `utcMillis` falls in: the latest Friday 12:00 AM US
/// Central at or before it, in epoch milliseconds. Also the week's id.
/// Time O(1), space O(1).
constexpr std::int64_t weeklyBoardWeekStart(std::int64_t utcMillis) {
    using namespace weekly_detail;
    const std::int64_t local = utcMillis + centralOffsetMillis(utcMillis);
    const std::int64_t localDays =
        local >= 0 ? local / kDayMillis : (local - kDayMillis + 1) / kDayMillis;
    constexpr int kFriday = 5;
    const int back = (weekday(localDays) - kFriday + 7) % 7;
    const std::int64_t fridayLocal = (localDays - back) * kDayMillis;
    // Never at a daylight-saving change (those are Sundays): the offset a few
    // hours later is the offset at that midnight.
    return fridayLocal - centralOffsetMillis(fridayLocal + 6 * kHourMillis);
}

/// When the week `utcMillis` falls in resets: the next Friday 12:00 AM.
/// Time O(1), space O(1).
constexpr std::int64_t weeklyBoardNextReset(std::int64_t utcMillis) {
    using namespace weekly_detail;
    // Eight days on from the start is inside the next week whatever the
    // offset does; that week's start is this week's end.
    return weeklyBoardWeekStart(weeklyBoardWeekStart(utcMillis) + 8 * kDayMillis);
}

} // namespace flix
