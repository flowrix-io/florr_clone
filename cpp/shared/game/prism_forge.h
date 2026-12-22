#pragma once

#include "shared/game/rarity.h"

namespace flix {

inline constexpr const char* kPrismForgeInputId = "glass";
inline constexpr const char* kPrismForgeOutputId = "prism_mirror";

/// A guaranteed same-tier conversion at Super, Eternal, and Apex.
/// Universal and Admin retain their separate acquisition rules.
/// Check the prism forgeable.
/// Time O(1), space O(1).
inline constexpr bool prismForgeable(Rarity rarity) {
    return rarity == Rarity::Super || rarity == Rarity::Eternal || rarity == Rarity::Apex;
}

} // namespace flix
