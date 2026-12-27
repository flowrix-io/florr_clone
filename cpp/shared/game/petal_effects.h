#pragma once

// Shared rules for the effect primitives. Per-petal triggers, costs and
// amounts are specified in petals.json (see petal_rules.h).

#include <cstdint>
#include <string>

#include "shared/game/rarity.h"

namespace flix {

/// A strike reaches this far and, when the petal declares no damage of its own,
/// lands this much AT COMMON.
///
/// The fallback is a base, not a figure: it goes up the same 3x-per-tier petal
/// ladder `stats.damage` does (see petalStatScale). A flat one is how an apex
/// battery ended up striking for a common battery's number -- `damage: 0` in
/// petals.json means "this petal does not hit things with its body", not "this
/// petal's shock ignores what tier it is".
inline constexpr double kLightningRadius = 1000.0;
inline constexpr double kLightningFallbackDamage = 25.0;

/// Blast reach per unit of the petal's `size` stat: 120, so a size-2 bomb
/// reaches 240 -- a couple of mobs' widths around where it went off.
///
/// The reference meant `size * 40 * 3` ("convert to pixels, make it 3x
/// larger") but its caller had already multiplied by 40, so it shipped 4800 a
/// unit: a bomb that went off 9600 units out, several screens past anything
/// its owner could see. That doubled conversion is not carried over.
inline constexpr double kExplosionRadiusPerSize = 120.0;

/// A scripted heal is a steeper curve than a burst petal's. `stats.heal`
/// already carries its rarity; a script's literal does not, so the reference
/// multiplies it by sqrt(3) per tier and by a flat 3 on top of the talent.
inline constexpr double kBehaviourHealScale = 3.0;

/// An apex egg does not hatch an apex pet. The reference substitutes three
/// eternal ones, which is the top of the ladder a pet can actually reach. A
/// universal egg hatches the same three, stronger (see summonPets).
inline constexpr int kApexPetCount = 3;

/// An apex EGG is five eggs on the ring, each hatching its own eternal pet
/// and hatching it again on its own when that pet dies -- not one egg holding
/// a squad of three. A universal egg is ten. Other summons keep kApexPetCount.
inline constexpr int kApexEggCount = 5;
inline constexpr int kUniversalEggCount = 10;
// Check for an egg petal ID.
// Time O(1), space O(1).
inline bool isEggPetalId(const std::string& id) {
    return id.size() > 4 && id.compare(id.size() - 4, 4, "_egg") == 0;
}
// Find the apex egg count.
// Time O(1), space O(1).
inline int apexEggCountFor(Rarity rarity) {
    return rarity == Rarity::Universal ? kUniversalEggCount : kApexEggCount;
}
// Find the apex pet count.
// Time O(1), space O(1).
inline int apexPetCountFor(bool egg, Rarity rarity) {
    return egg ? apexEggCountFor(rarity) : kApexPetCount;
}

/// How long a flower its own petal has just corrupted cannot damage another
/// player.
inline constexpr double kCorruptionHarmlessMillis = 5000.0;
/// A web's field: what it slows mobs to, and how long it lies (Admin's
/// reach scale lengthens both the throw and the life).
inline constexpr double kWebSlowFactor = 0.5;
inline constexpr double kAdminWebSlowFactor = 0.05;
inline constexpr double kWebLifetimeSeconds = 10.0;

} // namespace flix
