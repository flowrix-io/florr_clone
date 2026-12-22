#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace flix {

/// Constant encounter multipliers, all measured against the same species at Apex.
/// The legacy phase argument is ignored; health never changes these stats.
/// Universal petals and NPCs retain their independent rarity rules.
struct UniversalPhaseStats {
    double bodyDamageScale;
    double projectileDamageScale;
    double speedScale;
    double sizeScale;
    double fireRateScale;
    bool lethal;
};

inline constexpr double kUniversalBossHealthScale = 10.0;
inline constexpr double kUniversalBossTimeoutMillis = 30.0 * 60.0 * 1000.0;

// Get the universal phase stats.
// Time O(1), space O(1).
inline constexpr UniversalPhaseStats universalPhaseStats(std::uint8_t /*legacyPhase*/) {
    return {5.0, 5.0, 5.0, 5.0, 1.0, false};
}

// Projectile cadence is separate from melee/ring regrowth timing.
// Get the universal projectile fire rate.
// Time O(1), space O(1).
inline constexpr double universalProjectileFireRate(std::uint8_t) {
    return 1.0;
}

} // namespace flix
