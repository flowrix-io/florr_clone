#pragma once
// The preview and the payout use the same formula. Add up all the stacks
// first so that the fractions from common and uncommon petals count too.

#include <cmath>
#include <cstdint>

#include "shared/game/config.h"
#include "shared/game/rarity.h"
#include "shared/game/skills.h"

namespace flix {

inline constexpr const char* kUnabsorbablePetalId = "basic";

inline constexpr double kAbsorbXpGrowth = 13.2;
// A common petal is one unit. A rare petal is one XP.
inline constexpr double kAbsorbUnitsPerXp = kAbsorbXpGrowth * kAbsorbXpGrowth;

inline constexpr int kMaxAbsorbStacks = 4096;

inline double absorbUnits(Rarity rarity) {
    return std::pow(kAbsorbXpGrowth, static_cast<double>(rarityIndex(rarity)));
}

inline double absorbXpPerPetal(Rarity rarity) {
    return absorbUnits(rarity) / kAbsorbUnitsPerXp;
}

inline bool absorbable(const PetalConfig& petal, Rarity rarity) {
    return rarityIndex(rarity) < kLadderRarityCount && petal.id != kUnabsorbablePetalId;
}

inline double absorbXpScale(const SkillSet& skills) {
    return scaleAt(kAbsorbSkillScale, skills.level(SkillId::Absorbing));
}

// Apply the talent before rounding. The small offset keeps an exact payout
// like 50 rares at 2.52x from losing an XP to floating-point error.
inline double absorbXpTotal(double units, const SkillSet& skills) {
    return std::floor(units * absorbXpScale(skills) / kAbsorbUnitsPerXp + 1e-7);
}

} // namespace flix
