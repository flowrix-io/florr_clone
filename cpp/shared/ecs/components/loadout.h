#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"
#include "shared/game/constants.h"
#include "shared/game/rarity.h"

namespace flix {

struct LoadoutSlot {
    std::uint16_t configIndex = kNoPetal;
    Rarity rarity = Rarity::Common;

    /// When a broken slot comes back. Held on the slot rather than the petal
    /// entity because the petal entity is destroyed while it is broken.
    double reloadReadyAtMillis = 0;
    bool broken = false;

    /// Terminal keeps its identity in the inventory. Only the live ring
    /// wears this randomly chosen petal, including while it reloads.
    std::uint16_t terminalForm = kNoPetal;

    // Check whether the loadout slot is empty.
    // Time O(1), space O(1).
    bool empty() const { return configIndex == kNoPetal; }
};

struct Loadout {
    std::array<LoadoutSlot, kLoadoutSlots> slots{};
    /// The rarity ladders every petal of this bar is figured on: the Rift's
    /// while the flower is in the Custom mode (scalingIn), set wherever the
    /// account is applied to the body. Read through equippedPetal().
    StatScaling scaling = StatScaling::Normal;
    /// Petal entities currently spawned for each slot. A slot may own several
    /// (clumped petals such as sand spawn as a cluster).
    std::vector<Entity> spawned;

    /// A shockwave suppresses the whole bar without spending its petals or
    /// changing their individual reload deadlines.
    double disabledUntilMillis = 0;
    bool disabled(double nowMillis) const { return nowMillis < disabledUntilMillis; }
};

/// The orbiting ring's live geometry. On the player, not on each petal, so all
/// of a flower's petals necessarily agree about where the ring is.
struct PetalRing {
    double radius = kPlayerBaseRadius + kPetalOrbitRestGap;
    double spin = 0; ///< current ring rotation, radians
    /// Where the clumps' grains point: turned at kPetalClumpSpinShare of the
    /// ring's rate. Its own accumulator, because `spin` is wrapped to a turn
    /// and a fifth of a wrapped angle would jump every time it wrapped.
    double clumpSpin = 0;
    /// How far past the flower's edge the ring sits: one of gardn's three
    /// states (kPetalOrbitRestGap). Set straight from the buttons, as gardn
    /// sets its range: the petals themselves are what travel, on the ring step.
    double gap = kPetalOrbitRestGap;
    double spinRate = kPetalSpinRate; ///< signed rad/s after equipment and talents
};

} // namespace flix

FLIX_COMPONENT(flix::Loadout);
FLIX_COMPONENT(flix::PetalRing);
