#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace flix {

/// Encounter-only multipliers, all measured against the same species at Apex.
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
inline constexpr double kUniversalBossSpinRadiansPerSecond = 3.14159265358979323846;

inline constexpr UniversalPhaseStats universalPhaseStats(std::uint8_t phase) {
    switch (phase) {
        case 2:
            return {4.0, 4.0, 2.0, 2.5, 2.0, false};
        case 3:
            return {10.0, 5.0, 2.5, 5.0, 8.0, false};
        case 4:
            return {10.0, 5.0, 5.0, 7.0, 25.0, true};
        default:
            return {2.0, 2.0, 1.0, 1.0, 2.0, false};
    }
}

// Projectile cadence is separate from melee/ring regrowth timing.
inline constexpr double universalProjectileFireRate(std::uint8_t) {
    return 3.0;
}

inline constexpr double universalOrbitRate(std::uint8_t phase) {
    // One revolution in twenty seconds in phase 3, two seconds in phase 4.
    return phase >= 4 ? 3.14159265358979323846 : 0.31415926535897932385;
}

inline constexpr std::uint8_t universalPhaseForHealth(double fraction) {
    return fraction <= 0.5 ? 4 : fraction <= 0.6 ? 3 : fraction <= 0.9 ? 2 : 1;
}

} // namespace flix
