#pragma once
// The Bounty Keeper pays for high-tier kills and trades Kill Coins for random petals.

#include <array>
#include <cstdint>
#include <vector>

#include "shared/game/petal_pool.h"

namespace flix {

/// Paid to each player with loot rights on the kill.
inline int killCoinsForKill(Rarity mobRarity) {
    switch (mobRarity) {
        case Rarity::Eternal:
            return 1;
        case Rarity::Apex:
            return 4;
        case Rarity::Universal:
            return 10;
        default:
            return 0;
    }
}

/// What one roll costs.
inline constexpr int kKillCoinRollCost = 5;

/// The chance of each ladder tier on a roll, in percent, common to apex. Each
/// is rarer than the one below it; they sum to 100. The panel prints these.
inline constexpr std::array<double, kLadderRarityCount> kKillCoinRollOdds = {
    28.0, 22.0, 17.0, 12.0, 8.0, // common .. legendary
    6.0,  4.0,  2.0,  0.8,  0.2, // mythic .. apex
};

struct KillCoinRoll {
    std::uint16_t petalIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
};

/// One roll: a tier by kKillCoinRollOdds, then a petal that comes at that
/// tier, uniformly. A tier no petal comes at falls to the next one down.
/// kNoPetal only when no petal may be rolled at all.
/// Roll for the kill coin petal.
/// Time O(items * bytes), space O(items + bytes) (amortized).
inline KillCoinRoll rollKillCoinPetal(Rng& rng) {
    double total = 0.0;
    for (const double odds : kKillCoinRollOdds)
        total += odds;
    double pick = rng.unit() * total;
    int tier = 0;
    for (; tier < kLadderRarityCount - 1; ++tier) {
        pick -= kKillCoinRollOdds[static_cast<std::size_t>(tier)];
        if (pick < 0.0) break;
    }
    std::vector<std::uint16_t> pool;
    for (; tier >= 0; --tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        pool.clear();
        for (const std::uint16_t index : content().petalDisplayOrder()) {
            if (petalSellable(index) && petalComesAt(content().petal(index), rarity)) {
                pool.push_back(index);
            }
        }
        if (pool.empty()) continue;
        return {pool[rng.below(static_cast<std::uint32_t>(pool.size()))], rarity};
    }
    return {};
}

} // namespace flix
