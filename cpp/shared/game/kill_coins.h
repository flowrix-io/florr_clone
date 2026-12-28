#pragma once
// The Bounty Keeper pays for high-tier kills and trades Kill Coins for random petals.

#include <algorithm>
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

struct KillCoinCandidate {
    std::uint16_t petalIndex;
    double cumulativeWeight;
};

/// Built once from the server's drop tables, with a separate draw for each tier.
using KillCoinPool = std::array<std::vector<KillCoinCandidate>, kLadderRarityCount>;

/// Roll the displayed tier odds first, then pick by drop frequency within
/// that tier. An empty tier falls to the next one down.
inline KillCoinRoll rollKillCoinPetal(Rng& rng, const KillCoinPool& pool) {
    double total = 0.0;
    for (const double odds : kKillCoinRollOdds)
        total += odds;
    double pick = rng.unit() * total;
    int tier = 0;
    for (; tier < kLadderRarityCount - 1; ++tier) {
        pick -= kKillCoinRollOdds[static_cast<std::size_t>(tier)];
        if (pick < 0.0) break;
    }
    for (; tier >= 0; --tier) {
        const auto& candidates = pool[static_cast<std::size_t>(tier)];
        if (candidates.empty()) continue;
        const double draw = rng.unit() * candidates.back().cumulativeWeight;
        const auto it = std::upper_bound(candidates.begin(), candidates.end(), draw,
            [](double value, const KillCoinCandidate& c) { return value < c.cumulativeWeight; });
        const auto& chosen = it == candidates.end() ? candidates.back() : *it;
        return {chosen.petalIndex, static_cast<Rarity>(tier)};
    }
    return {};
}

} // namespace flix
