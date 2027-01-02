#pragma once

#include <algorithm>
#include <cmath>
#include <string_view>

#include "shared/game/config.h"

namespace flix {

/// A successful row pays a batch on bosses. Universal normal rows pay
/// 50 guaranteed Eternal copies and 10 graded ones.
inline constexpr int kApexDropCopies = 10;
inline constexpr int kUniversalDropCopies = 60;
inline constexpr int kUniversalBonusCopies = 100;
inline constexpr int kUniversalGuaranteedEternalCopies = 50;

/// Normal event batches; bonus rewards and Crown odds remain independent.
inline constexpr int universalNormalDropCopies(std::string_view mobId) {
    return mobId == "queen_ant" ? 90 : kUniversalDropCopies;
}

inline constexpr int universalGuaranteedEternalCopies(std::string_view mobId) {
    return mobId == "queen_ant" ? 70 : kUniversalGuaranteedEternalCopies;
}

/// Count Apex kills across all players and species, separately from the
/// random petal rows on Garbage and Glitch.
inline constexpr int kApexKillsPerDungeonKey = 6;

/// Garbage shows regular petals and can award them by name. Its random
/// rolls additionally require another drop source or an explicit opt-in.
inline bool garbagePetalEligible(const ContentRegistry& content, std::uint16_t index) {
    return petalIsMobLoot(content, index) && content.petal(index).obtainable.value_or(true);
}

/// Filter named rewards before merging the rows or calculating their odds.
/// Sentinels such as `random` have no petal index until the roll.
inline bool mobAllowsDropRow(const ContentRegistry& content, std::string_view mobId,
                             std::uint16_t petalIndex) {
    if (petalIndex == kInvalidIndex) return true;
    if (content.petal(petalIndex).id == kDungeonKeyPetalId) return false;
    return mobId != "garbage" || garbagePetalEligible(content, petalIndex);
}

/// The mob's own egg. Explicit rewards such as an ant hole's soldier ant
/// eggs are separate rows with their own rules.
inline std::uint16_t mobEggPetal(const ContentRegistry& content, const MobConfig& mob) {
    if (mob.noEggDrop || (mob.id.size() >= 4 && mob.id.compare(mob.id.size() - 4, 4, "_pet") == 0))
        return kInvalidIndex;
    const auto egg = content.petalIndex(mob.id + "_egg");
    return mobAllowsDropRow(content, mob.id, egg) ? egg : kInvalidIndex;
}

/// One chance per species, using its most common spawn group (or replacement
/// chance) and the same threefold penalty per minimum tier as mobSourceWeight.
/// Each tenfold decrease in frequency adds 25 percentage points.
inline double mobEggDropChance(const MobConfig& mob) {
    double weight = 0.0;
    if (mob.replacesMobs()) {
        weight = *std::max_element(mob.replaceChance.begin(), mob.replaceChance.end());
    } else {
        for (const auto& group : mob.groups) weight = std::max(weight, group.weight);
        if (weight <= 0.0) weight = mob.spawnWeight;
    }
    const double frequency = weight / std::pow(3.0, ladderIndex(mob.minRarity));
    return 0.25 * (1.0 - std::log10(std::clamp(frequency, 0.001, 1.0)));
}

} // namespace flix
