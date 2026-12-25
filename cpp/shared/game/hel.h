#pragma once

#include <array>
#include <cmath>

#include "shared/game/rarity.h"

namespace flix {

inline constexpr double kDarkMarkConfinementMillis = 5.0 * 60.0 * 1000.0;
inline constexpr double kDarkMarkReach = 80.0;
inline constexpr double kCorruptionAuraRange = 250.0;
inline constexpr const char* kHelConfinementKey = "helConfinedUntilMillis";
inline constexpr const char* kHelCorruptionKey = "helCorruptionActive";
inline constexpr const char* kHelCorruptionGraceKey = "helCorruptionGraceUntilMillis";

// Get the dark mark activation time in milliseconds.
// Time O(1), space O(1).
inline double darkMarkActivationMillis(Rarity rarity) {
    constexpr std::array<double, kLadderRarityCount> delays = {960000, 480000, 240000, 120000, 60000,
                                                               30000,  10000,  4000,   2000,   2000};
    return delays[static_cast<std::size_t>(ladderIndex(rarity))];
}

// Check whether the corruption is available.
// Time O(1), space O(1).
inline bool corruptionAvailable(Rarity rarity) {
    return rarityIndex(rarity) >= rarityIndex(Rarity::Eternal) && rarityIndex(rarity) < kRarityCount;
}

// Check the corruption spent on use.
// Time O(1), space O(1).
inline bool corruptionSpentOnUse(Rarity rarity) {
    return rarity == Rarity::Eternal;
}

inline constexpr int kMagicEyeTargets = 7;
// Get the magic eye damage per mana.
// Time O(1), space O(1).
inline double magicEyeDamagePerMana(Rarity rarity) {
    // Mana doubles per tier; this half of the scaling makes a matching
    // orb/eye pair grow on Flowrix's ordinary threefold damage ladder.
    return 2.6 * std::pow(1.5, ladderIndex(rarity));
}

} // namespace flix
