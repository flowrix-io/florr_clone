#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"
#include "shared/game/constants.h"
#include "shared/game/rarity.h"

namespace flix {

/// Live state for one loadout slot's petals.
///
/// LoadoutSlot is the account-facing half -- what is equipped, whether it is
/// reloading -- and it is persisted. This is the simulation half, torn down and
/// rebuilt whenever the slot's petal or rarity changes.
struct PetalSlotState {
    struct Slot {
        /// The slot's shared health pool, used by every slot whose instances
        /// are NOT independent. Each instance mirrors it so combat can hit
        /// whichever is nearest, and the fold at the top of the next tick pulls
        /// the damage they took back into the pool.
        double poolHealth = 0;
        double poolMax = 0;
        /// What was last mirrored onto every instance. Whatever is missing from
        /// an instance now is exactly the damage it has taken since, which is
        /// why no per-instance previous-health array is needed.
        double syncedHealth = 0;

        /// Clumped, `independentHealth` or `perPieceStats`: each instance owns
        /// its health and breaks alone. The pool is then unused and instanceReadyAtMillis
        /// drives reloading, one grain at a time.
        bool independent = false;

        /// False until the slot's instances have been spawned at least once.
        /// Without it the first tick would read "no petals on the field" as
        /// "the whole cluster was just destroyed" and break the slot instantly.
        bool populated = false;

        /// A new Terminal must pay its equip cooldown even when it rolls
        /// the previous occupant. Only a form that came out can reroll.
        bool terminal = false;
        bool terminalDeployed = false;

        /// What the pool was built for. A slot whose petal or rarity no longer
        /// matches is rebuilt, which is also what makes swapping a petal hand
        /// you a fresh one instead of the previous occupant's health bar.
        std::uint16_t configIndex = kNoPetal;
        Rarity rarity = Rarity::Common;
        /// And the tier whose reload it pays, which differs from `rarity` only
        /// for a mimic (see equippedPetal). Swapping the petal a mimic copies
        /// rebuilds the mimic's slot too.
        Rarity reloadRarity = Rarity::Common;
        /// And how many instances it was built for. The petal and tier alone
        /// do not fix that: Duplicator adds copies, and buying or resetting it
        /// changes the count under a slot whose petal never moved. A rebuild is
        /// the only safe answer -- the per-grain timers are sized to the count,
        /// and a shared pool would charge every new copy as one just lost.
        int count = 0;

        /// How much of the slot is still standing, 1.0 for untouched. Derived
        /// each tick from whichever of the two health models the slot uses, so
        /// that the one place that has to tell them apart is the pass that
        /// already does. The loadout bar drains its tile by it.
        double healthFraction = 1.0;

        /// The number the loadout bar prints inside this slot's top border,
        /// or -1 for a petal that has no number to show -- which is nearly all
        /// of them. Sponge's outstanding damage is the only writer today.
        ///
        /// Derived here rather than at the wire, so that a petal which wants a
        /// number publishes it from the system that owns the mechanic and the
        /// snapshot stays a dumb copy. It is re-derived every tick, so a slot
        /// whose petal was swapped for one with nothing to say clears itself.
        double counter = -1;
        /// Domino's two pips (a*7+b), or Card's suit, drawn only on reload.
        std::uint8_t gamblingRoll = 255;

        /// When cluster member i comes back, or 0 when it is already out.
        /// Sized to the petal's count; meaningful only while `independent`.
        std::vector<double> instanceReadyAtMillis;

        /// Mobs this slot has summoned. Handles are generation-checked, so a
        /// pet killed in the field simply stops being alive and is re-summoned.
        std::vector<Entity> pets;
        /// A rolled squad's next roll, kept while the flower cannot pay for
        /// it: waiting for mana must not re-roll a three into a cheaper one.
        int pendingPetRoll = 0;
    };
    std::array<Slot, kLoadoutSlots> slots{};

    /// Next time the raindrop aura may pulse. The aura is not a petal action:
    /// it belongs to the FLOWER, is maximised across every equipped raindrop
    /// and fires whether or not any one of them is due to act.
    double raindropReadyAtMillis = 0;

    /// Next time a lightning cutter may strike. The reference's limiter is per
    /// PLAYER rather than per petal, so two cutters share one cadence.
    double nextLightningMillis = 0;
    double nextMagicEyeMillis = 0; ///< One shared cadence across all worn eyes.

    /// The flower's position at the END of the previous tick, which is the
    /// centre the ring orbits.
    ///
    /// The reference lays the ring out from the player's last COMMITTED
    /// position while this tick's integrated one is still parked in a staging
    /// pair, and says so at length: orbiting the live centre is what stops
    /// petals trailing a sprinting flower. This system runs after movement, so
    /// the previous centre has to be remembered rather than read.
    ///
    /// With a moon out (RingAnchor) it is the MOON's position instead: the
    /// ring is laid out around the moon, and trails it by the same one tick.
    Vec2 ringCentre;
    /// The flower's own position at the end of the previous tick, whatever
    /// the ring is laid out around. Worn petals ride it, and a petal flying
    /// home to deliver a heal or a shield flies to it. The same as ringCentre
    /// while no moon is out.
    Vec2 wornCentre;
    /// What ringCentre was measured from: the moon it was laid out around, or
    /// NULL_ENTITY for the flower. A change is a ring flying from one centre
    /// to the other, which placePetals carries over on a glide rather than on
    /// the ring step.
    Entity ringAnchor = NULL_ENTITY;
    /// False until a centre has been recorded, and cleared whenever the flower
    /// stops being where it was -- a corpse's ring is torn down and the
    /// respawn must not fly its petals in from where it died.
    bool ringCentreValid = false;

    /// The Basic a Champion's Crown lends this flower (petalLendsBasic), at
    /// the crown's own tier.
    ///
    /// Not a loadout slot: nothing on the bar holds it, so it owns no
    /// LoadoutSlot and is never saved. It takes the ring's last place while a
    /// crown lends to the flower -- its gap held open while it reloads, as a
    /// broken slot's is -- and is gone the tick none does.
    struct Lent {
        /// The crown's wearer lending to this flower THIS tick -- the flower
        /// itself, when it wears one -- or NULL_ENTITY, and the tier of its
        /// crown. Written by gatherCrownLenders ahead of
        /// the ring pass.
        Entity lender = NULL_ENTITY;
        Rarity lenderRarity = Rarity::Common;
        /// A crown reached the flower last tick too. A loan that is new on
        /// this tick serves the petal's reload before it appears, exactly as
        /// equipping a petal does.
        bool active = false;
        /// The tier the loan was made at. A crown of another tier taking it
        /// over -- the wearer swapping theirs, or a nearer one -- is a new
        /// petal, as swapping a slot's tier is, and serves its own reload.
        Rarity rarity = Rarity::Common;
        /// The lent petal on the field, or NULL_ENTITY while it reloads.
        Entity petal = NULL_ENTITY;
        /// When it comes (back) out; 0 while it is out.
        double readyAtMillis = 0;
    };
    Lent lent;

    /// What this flower's summoning shots have brought in where they landed --
    /// the spaceship's glitch flowers -- in the order they were last placed,
    /// oldest first. Each is ALSO filed among its slot's `pets`, which is what
    /// recalls it with the petal; this list only orders them, so that a
    /// landing at the cap knows which one to move.
    std::vector<Entity> shotSummons;

    /// When each of this flower's totem stacks runs out, one per mob it
    /// killed wearing one (PetalSystem::creditKills), oldest first. Each live
    /// stack heals PlayerModifiers::killHealPerSecond, so kills close together
    /// stack their heals (user's rule). The flower's death drops them all.
    std::vector<double> killHealStacks;
};

} // namespace flix

FLIX_COMPONENT(flix::PetalSlotState);
