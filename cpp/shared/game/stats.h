#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "shared/game/config.h"

namespace flix {

// ContentRegistry builds these once per tier when it loads or edits a design.
// Use the registry's cached petalStats() and mobStats() during play.
// Calculate petal stats for the chosen rarity.
// Time O(rarityCounts + buffs + T), space O(S) (including stat overrides).
PetalStats buildPetalStats(const PetalConfig& petal, Rarity rarity,
                           StatScaling scaling = StatScaling::Normal);
// Calculate mob stats for the chosen rarity.
// Time O(1), space O(1).
MobStats buildMobStats(const MobConfig& mob, Rarity rarity, StatScaling scaling = StatScaling::Normal);

} // namespace flix
