#pragma once

#include <cstdint>
#include <string>

#include "shared/game/config.h"

namespace flix {

/// Eligibility shared by star offers and random petal rolls. Each applies
/// its own rarity rules after excluding restricted petals and eggs.
inline bool petalSellable(std::uint16_t petalIndex) {
    if (petalIndex >= content().filePetalCount()) return false;
    const PetalConfig& petal = content().petal(petalIndex);
    if (petal.isAdminPetal) return false;
    // Handed out by a rule of their own: the sacrifice, the crown.
    if (petalHasOwnSource(petal)) return false;
    constexpr char kEggSuffix[] = "_egg";
    constexpr std::size_t kEggSuffixLen = sizeof(kEggSuffix) - 1;
    if (petal.id.size() > kEggSuffixLen &&
        petal.id.compare(petal.id.size() - kEggSuffixLen, kEggSuffixLen, kEggSuffix) == 0) {
        const std::uint16_t mob =
            content().mobIndex(petal.id.substr(0, petal.id.size() - kEggSuffixLen));
        if (mob != kInvalidIndex && content().mob(mob).noEggDrop) return false;
    }
    return true;
}

} // namespace flix
