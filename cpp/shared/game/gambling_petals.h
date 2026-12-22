#pragma once

#include <cstdint>
#include <string>

namespace flix {

inline constexpr std::uint8_t kNoGamblingRoll = 255;
inline constexpr double kChipEvasion = 0.9;

// Check the petal rolls on reload.
// Time O(1), space O(1).
inline bool petalRollsOnReload(const std::string& id) {
    return id == "domino" || id == "card";
}
// Validate the gambling roll.
// Time O(1), space O(1).
inline bool validGamblingRoll(const std::string& id, std::uint8_t roll) {
    return (id == "domino" && roll < 49) || (id == "card" && roll < 4);
}
// Domino's ends are independent uniform 0..6. A blank end is a real zero
// hit; the mean product is 9. Card orders suits spades/clubs/hearts/diamonds.
// Calculate the gambling damage scale.
// Time O(1), space O(1).
inline double gamblingDamageScale(const std::string& id, std::uint8_t roll) {
    if (!validGamblingRoll(id, roll)) return 1.0;
    if (id == "domino") return (roll / 7) * (roll % 7);
    return roll + 1;
}
// Calculate the gambling health scale.
// Time O(1), space O(1).
inline double gamblingHealthScale(const std::string& id, std::uint8_t roll) {
    return id == "card" && roll < 4 ? (30.0 - 5.0 * roll) / 30.0 : 1.0;
}

} // namespace flix
