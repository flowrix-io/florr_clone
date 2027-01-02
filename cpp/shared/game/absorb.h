#pragma once
// The preview and the payout use the same formula. Add up all the stacks
// first so that the fractions from common and uncommon petals count too.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "shared/game/config.h"
#include "shared/game/constants.h"
#include "shared/game/rarity.h"
#include "shared/game/skills.h"

namespace flix {

inline constexpr const char* kUnabsorbablePetalId = "basic";

inline constexpr double kAbsorbXpGrowth = 13.2;
// A common petal is one unit. A rare petal is one XP.
inline constexpr double kAbsorbUnitsPerXp = kAbsorbXpGrowth * kAbsorbXpGrowth;

inline constexpr int kMaxAbsorbStacks = 4096;

// Get the absorb units.
// Time O(1), space O(1).
inline double absorbUnits(Rarity rarity) {
    return std::pow(kAbsorbXpGrowth, static_cast<double>(rarityIndex(rarity)));
}

// Get the absorb XP per petal.
// Time O(1), space O(1).
inline double absorbXpPerPetal(Rarity rarity) {
    return absorbUnits(rarity) / kAbsorbUnitsPerXp;
}

// Check whether the petal can be absorbed.
// Time O(bytes), space O(1).
inline bool absorbable(const PetalConfig& petal, Rarity rarity) {
    return rarityIndex(rarity) < kLadderRarityCount && petal.id != kUnabsorbablePetalId;
}

// Calculate the absorb XP scale.
// Time O(1), space O(1).
inline double absorbXpScale(const SkillSet& skills) {
    return scaleAt(kAbsorbSkillScale, skills.level(SkillId::Absorbing));
}

// Apply the talent before rounding. The small offset keeps an exact payout
// like 50 rares at 2.52x from losing an XP to floating-point error.
inline double absorbPayout(double baseXp, const SkillSet& skills) {
    return std::floor(baseXp * absorbXpScale(skills) + 1e-7);
}

inline double absorbXpTotal(double units, const SkillSet& skills) {
    return absorbPayout(units / kAbsorbUnitsPerXp, skills);
}

// Both limits price the petals before talents. Keep their fractional value
// until payout, including when the selection is split over several requests.
inline double dailyAbsorbXpLimit(int level) {
    static const double maximum = 50 * absorbXpPerPetal(Rarity::Eternal);
    return std::min(maximum, std::floor(xpForNextLevel(level) * 0.5));
}

// One allowance across the account. A level-up cannot refill it, and moving
// to a lower-level track cannot bring a higher track's allowance along.
struct AbsorbUsage {
    int level = 0;
    double baseXp = 0; // Even a fraction of a point can pay XP with a talent.

    int limitLevel(int currentLevel) const {
        return level > 0 ? std::min(level, currentLevel) : currentLevel;
    }

    double remaining(int currentLevel) const {
        return std::max(0.0, dailyAbsorbXpLimit(limitLevel(currentLevel)) - baseXp);
    }
};

// Keep only the petals needed to reach the remaining base XP. The talent
// applies afterwards and cannot change how many petals fit.
template <class Stack>
double capAbsorbStacks(std::vector<Stack>& stacks, double remaining) {
    if (remaining <= 0) {
        stacks.clear();
        return 0;
    }
    double baseXp = 0;
    for (std::size_t i = 0; i < stacks.size(); ++i) {
        Stack& stack = stacks[i];
        const double perPetal = absorbXpPerPetal(stack.rarity);
        const auto reachesLimit = [&](std::int64_t count) {
            // Summing 49 individual Eternals can leave a little over one
            // Eternal due to rounding. Never take another petal for that drift.
            constexpr double tolerance = 1e-6; // Less than 1/5000 of a Common.
            return baseXp + static_cast<double>(count) * perPetal + tolerance >= remaining;
        };
        if (reachesLimit(stack.count)) {
            std::int64_t low = 1, high = stack.count;
            while (low < high) {
                const auto mid = low + (high - low) / 2;
                if (reachesLimit(mid))
                    high = mid;
                else
                    low = mid + 1;
            }
            stack.count = static_cast<decltype(stack.count)>(low);
            stacks.resize(i + 1);
            return remaining;
        }
        baseXp += static_cast<double>(stack.count) * perPetal;
    }
    return baseXp;
}

} // namespace flix
