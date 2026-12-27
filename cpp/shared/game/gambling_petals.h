#pragma once

#include <cstdint>

namespace flix {

inline constexpr std::uint8_t kNoGamblingRoll = 255;
enum class ReloadRoll : std::uint8_t { None, Domino, Card };

inline int reloadRollCount(ReloadRoll kind) {
    return kind == ReloadRoll::Domino ? 49 : kind == ReloadRoll::Card ? 4 : 0;
}
// Validate the gambling roll.
// Time O(1), space O(1).
inline bool validGamblingRoll(ReloadRoll kind, std::uint8_t roll) {
    return roll < reloadRollCount(kind);
}
// Domino's ends are independent uniform 0..6. A blank end is a real zero
// hit; the mean product is 9. Card orders suits spades/clubs/hearts/diamonds.
// Calculate the gambling damage scale.
// Time O(1), space O(1).
inline double gamblingDamageScale(ReloadRoll kind, std::uint8_t roll) {
    if (!validGamblingRoll(kind, roll)) return 1.0;
    if (kind == ReloadRoll::Domino) return (roll / 7) * (roll % 7);
    return roll + 1;
}
// Calculate the gambling health scale.
// Time O(1), space O(1).
inline double gamblingHealthScale(ReloadRoll kind, std::uint8_t roll) {
    return kind == ReloadRoll::Card && roll < 4 ? (30.0 - 5.0 * roll) / 30.0 : 1.0;
}

} // namespace flix
