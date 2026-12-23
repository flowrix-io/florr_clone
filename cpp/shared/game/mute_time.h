#pragma once
// How long a mute lasts, as a moderator types it: "10s", "10m", "1h", "1d", or
// a run of them ("1h30m"). One copy for the `/mod mute` command and for the
// box on a player's profile card, so the two take the same spellings.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>
#include <string>

namespace flix::mute_time {

inline constexpr std::int64_t kSecond = 1000;
inline constexpr std::int64_t kMinute = 60 * kSecond;
inline constexpr std::int64_t kHour = 60 * kMinute;
inline constexpr std::int64_t kDay = 24 * kHour;
/// The longest timed mute. Anything past it is a mute without a time.
inline constexpr std::int64_t kLongest = 365 * kDay;

/// Reads a length of time into `millis`. False, leaving it alone, for anything
/// else: no unit, zero, or longer than kLongest.
/// Time O(bytes), space O(1).
inline bool parse(const std::string& text, std::int64_t& millis) {
    std::int64_t total = 0;
    std::size_t at = 0;
    if (text.empty()) return false;
    while (at < text.size()) {
        std::int64_t number = 0;
        std::size_t digits = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
            if (++digits > 9) return false;
            number = number * 10 + (text[at++] - '0');
        }
        if (digits == 0 || at >= text.size()) return false;
        std::int64_t unit = 0;
        switch (text[at++]) {
            case 's': case 'S': unit = kSecond; break;
            case 'm': case 'M': unit = kMinute; break;
            case 'h': case 'H': unit = kHour; break;
            case 'd': case 'D': unit = kDay; break;
            default: return false;
        }
        total += number * unit;
        if (total > kLongest) return false;
    }
    if (total <= 0) return false;
    millis = total;
    return true;
}

/// "1h 30m", "10s": the two largest units, rounded up to a whole second.
/// Time O(1), space O(1).
inline std::string label(std::int64_t millis) {
    std::int64_t seconds = millis <= 0 ? 0 : (millis + kSecond - 1) / kSecond;
    const std::int64_t parts[] = {seconds / 86400, seconds / 3600 % 24, seconds / 60 % 60, seconds % 60};
    constexpr char kUnits[] = {'d', 'h', 'm', 's'};
    std::string out;
    int shown = 0;
    for (int i = 0; i < 4 && shown < 2; ++i) {
        if (parts[i] == 0) {
            if (shown > 0) break;
            continue;
        }
        out += (out.empty() ? "" : " ") + std::to_string(parts[i]) + kUnits[i];
        ++shown;
    }
    return out.empty() ? "0s" : out;
}

} // namespace flix::mute_time
