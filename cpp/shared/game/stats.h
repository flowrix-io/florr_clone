#pragma once

#include "shared/game/config.h"

namespace flix {

// ContentRegistry builds these once per tier when it loads or edits a design.
// Use the registry's cached petalStats() and mobStats() during play.
PetalStats buildPetalStats(const PetalConfig& petal, Rarity rarity,
                           StatScaling scaling = StatScaling::Normal);
MobStats buildMobStats(const MobConfig& mob, Rarity rarity, StatScaling scaling = StatScaling::Normal);

} // namespace flix
