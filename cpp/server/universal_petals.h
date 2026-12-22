#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cmath>
#include <vector>
#include "shared/game/config.h"

namespace flix {
inline constexpr std::size_t kUniversalPetalRingCount = 30;
inline constexpr double kUniversalRingSizeScale = 3.0;
inline constexpr double kUniversalRingOrbitSpeed = 4.5;

// A deliberately bounded contact-petal pool. No developer weapons, Spray
// variants, percentage-damage petals or high-damage missiles/stingers.
// Resolve the actual Universal stats too, so a later balance change cannot
// silently turn an allowed entry into an extreme-damage encounter weapon.
// Get the universal petal pool.
// Time O(petals), space O(petals).
inline std::vector<std::uint16_t> universalPetalPool(const ContentRegistry& content) {
    const auto basic = content.petalIndex("basic");
    if (basic == kInvalidIndex) return {};
    const double ceiling = content.petalStats(basic, Rarity::Universal).damage * 5.0;
    std::vector<std::uint16_t> pool;
    for (const char* id : {"basic", "rose", "light", "rock", "clover", "bone", "cactus",
                          "leaf", "wing", "dandelion", "bean", "pearl", "raindrop",
                          "magic_orb", "magic_leaf", "magic_cactus", "magic_basil"}) {
        const auto index = content.petalIndex(id);
        if (index == kInvalidIndex) continue;
        const auto stats = content.petalStats(index, Rarity::Universal);
        if (stats.breakable && std::isfinite(stats.damage) && stats.damage > 0 && stats.damage <= ceiling &&
            std::isfinite(stats.health) && stats.health > 0 && std::isfinite(stats.radius) && stats.radius > 0 &&
            std::isfinite(stats.reloadMillis) && stats.reloadMillis > 0) pool.push_back(index);
    }
    return pool;
}

// Get the universal petal ring spec.
// Time O(1), space O(1).
inline PetalRingSpec universalPetalRingSpec(const std::vector<std::uint16_t>& petals) {
    PetalRingSpec spec;
    spec.present = true;
    spec.combatOrbit = true;
    spec.spins = true;
    spec.orbitSpeed = kUniversalRingOrbitSpeed; // Only petals orbit; the mob does not spin.
    spec.petalIndices = petals;
    if (!petals.empty()) spec.petalIndex = petals.front();
    spec.count = static_cast<int>(petals.size());
    spec.maxCount = spec.count;
    return spec;
}
} // namespace flix
