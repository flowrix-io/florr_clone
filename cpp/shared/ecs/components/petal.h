#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

#include "shared/core/types.h"
#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"
#include "shared/game/rarity.h"

namespace flix {

struct PetalTag {};

struct PetalInstance {
    /// Server-only Icosahedron flight state; positions use ordinary petal replication.
    struct Ricochet {
        bool enabled = false;
        bool active = false;
        bool returning = false;
        Entity target = NULL_ENTITY;
        std::array<Entity, 32> visited{};
        std::uint8_t maxHits = 4;
        double arrivedAtMillis = 0;
        double targetDeadlineMillis = 0;
        // Only while travelling to a valid second mob; no distance leash.
        // Ends on the second hit, loss of valid targets, or return.
        bool protectSecondHit = false;
        std::uint8_t hits = 0;
        double deadlineMillis = 0;
        double readyAtMillis = 0;
        // Suppress contact only on the return tick, not throughout the chain
        // cooldown: on the ring this is still a normal damage-dealing petal.
        double returnedAtMillis = -1;

        // Check the visited mob.
        // Time O(hits), space O(1).
        bool visitedMob(Entity mob) const {
            for (std::uint8_t i = 0; i < hits; ++i) {
                if (visited[i] == mob) return true;
            }
            return false;
        }
        // Check the allows hit.
        // Time O(hits), space O(1).
        bool allowsHit(Entity victim, double nowMillis) const {
            return !enabled || (!active && nowMillis > returnedAtMillis) ||
                   (active && !returning && target == victim && !visitedMob(victim));
        }
        // Build the landed.
        // Time O(hits), space O(1).
        void landed(Entity victim, double nowMillis) {
            if (!enabled || returning || nowMillis < readyAtMillis || visitedMob(victim)) return;
            if (!active) {
                active = true;
                hits = 0;
                deadlineMillis = nowMillis + 2000.0;
            }
            if (hits < visited.size()) visited[hits++] = victim;
            if (hits >= 2) protectSecondHit = false;
            target = NULL_ENTITY;
            deadlineMillis = nowMillis + 2000.0;
            arrivedAtMillis = 0;
            targetDeadlineMillis = 0;
            if (hits >= std::clamp<int>(maxHits, 2, static_cast<int>(visited.size()))) {
                returning = true;
                deadlineMillis = nowMillis + 1000.0;
            }
        }
    } ricochet;
    Entity owner = NULL_ENTITY;
    /// The player a mob's ledger enters this petal's damage under, when that is
    /// not `owner`: the wearer of the Champion's Crown that LENT it (see
    /// petalLendsBasic). NULL_ENTITY on every petal a flower equipped itself.
    /// Nothing else follows it -- the petal fights on its owner's side and
    /// orbits its owner's ring.
    Entity creditTo = NULL_ENTITY;
    std::uint16_t configIndex = 0;
    Rarity rarity = Rarity::Common;
    std::uint8_t slot = 0;
    /// Index within a clumped slot, used to fan the cluster out around its
    /// shared ring position.
    std::uint8_t subIndex = 0;
    std::uint8_t subCount = 1;
    /// This petal was just fired as a shot: it leaves the ring by BECOMING the
    /// shot, so it goes without a death -- no Killed cue, so the client does
    /// not fade a copy of it out on the ring while the shot flies off.
    bool launched = false;
    /// The direction this INSTANCE faces, refreshed by the ring step. It is the
    /// slot's bearing for a lone petal, and the outward sub-bearing that places
    /// the grain inside its cluster for a clumped one -- so a clump of four
    /// peas faces four ways. `Transform::angle` stays the slot bearing because
    /// that is what the clump is placed against; anything a grain LAUNCHES goes
    /// down this instead. It is also the angle the petal is REPLICATED at, so
    /// the client can turn a grain in towards its clump's centre.
    double facingAngle = 0;
    /// Projectile firing has its own attack-gated clock. Keeping it separate
    /// means an idle ring does not spend a shot cooldown, and an aura on the
    /// same petal cannot delay its projectile.
    double nextProjectileMillis = 0;
    double spawnedAtMillis = 0;
    /// Domino/Card's roll for this reload. Applied before ordinary talents.
    double gamblingDamageScale = 1.0;
    bool homing = false;
    /// The flower a homing heal is flying to when it is not its own: a rose
    /// whose flower is already full gives its burst to a hurt flower nearby.
    /// NULL_ENTITY: home, the flower that wears it.
    Entity homingTo = NULL_ENTITY;
    /// When the dive home began, so a burst that cannot reach the flower is
    /// still delivered. Zero whenever `homing` is false.
    ///
    /// The petal is spent on contact, and contact is not guaranteed: the glide
    /// home trails a sprinting flower rather than catching it, and a wall the
    /// petal is pushed back out of can hold it off for as long as the flower
    /// stands behind it. Either way the burst would be left undelivered and
    /// the slot would never reload -- the rose simply stops working. The dive
    /// is given a window to land in and pays out regardless once it lapses.
    double homingSinceMillis = 0;
    /// Next time this petal may heal, emit a field, or maintain summons.
    double nextActionMillis = 0;

    /// Ring physics. The petal is carried toward its orbit point by gardn's
    /// step (kPetalFriction) rather than pinned to it, so `Transform::position`
    /// is the integrated position and this is the velocity carrying it there,
    /// in units per second.
    Vec2 ringVelocity;
    /// While this has not passed the petal eases toward its target with a
    /// first-order approach instead of the step: a pearl flying home from the
    /// ground, and the ring changing hands to or from a moon.
    double glideUntilMillis = 0;
    /// The mob this petal is orbiting, or NULL_ENTITY.
    Entity attractedTo = NULL_ENTITY;
    /// Where on that mob's edge it is headed: the bearing from the mob's
    /// centre, turning with the ring.
    double attractedBearing = 0;

    /// A pearl that has left the ring: shot out onto the ground, where it
    /// stays -- leashed to its flower -- for as long as the ring is extended,
    /// and returns to its orbit point when the ring draws back in. Only the
    /// pearl ever sets it.
    bool thrown = false;
    /// How fast a thrown petal is still sliding, in the world frame. Kept apart
    /// from `ringVelocity`, which the spring owns and would otherwise hand a
    /// recalled pearl a slide it never had.
    Vec2 flightVelocity;

    /// Hits aimed at this petal's FLOWER land on this petal first, up to what
    /// it has left, and only the overflow reaches the flower. Cotton's, and set
    /// at spawn so the damage path -- which has no registry to ask -- can find
    /// the flower's cotton by walking its ring.
    bool soaksOwnerDamage = false;
    /// The same, for LIGHTNING aimed at the flower and nothing else. Rubber's.
    bool soaksOwnerLightning = false;
    /// A hit on this petal's FLOWER spends one of `charges` to land at
    /// kNazarHitScale. A nazar's, set at spawn for the reason soaksOwnerDamage
    /// is.
    bool wardsOwnerHits = false;
    /// PetalConfig::ignoresMobs, set at spawn for the same reason: canDamage,
    /// which refuses every pair of this petal and a mob's doing, has no
    /// registry to ask.
    bool ignoresMobs = false;

    /// A compass's quarry: the mob its needle points at, and when it next
    /// looks for a better one. NULL_ENTITY between finds, and on every other
    /// petal.
    Entity compassTarget = NULL_ENTITY;
    double compassScanAtMillis = 0;
    /// A glitch compass with no Square to find points at a place instead:
    /// the centre of the luckiest band in its realm.
    Vec2 compassPoint{};
    bool compassAimsAtPoint = false;
    /// The needle's free spin while there is nothing to point at: its angle,
    /// its rate in rad/s, when the rate is next redrawn, and the last tick it
    /// turned (so a spin picks up from wherever the needle last pointed).
    double compassSpin = 0;
    double compassSpinRate = 0;
    double compassSpinTurnAtMillis = 0;
    double compassSpinLastMillis = 0;
    bool compassSpinning = false;

    /// Set once this petal has run a behaviour that waits for its first mob
    /// contact -- lightning's strike, a bomb's detonation, the flower petal
    /// cracking open. Without it the behaviour fires on every overlapping tick
    /// instead of once per life.
    bool collisionFired = false;

    /// Shots left on a petal that is spent by BEING USED rather than by being
    /// killed: the battery's three discharges, a nazar's three warded hits.
    /// Zero on every other petal, and zero for the one tick a spent one spends
    /// waiting to be reaped.
    ///
    /// Per instance rather than per slot because the charges belong to the
    /// petal that is carrying them: the count comes back full with the petal a
    /// reload hands over, and a second battery in another slot has its own.
    std::uint8_t charges = 0;
    /// Next time a charge may be spent. Not nextActionMillis: that gate is the
    /// action pass's, driven by a timer, and a charge is armed by a collision
    /// the flower walks into -- a battery declares no timed action and never
    /// reaches that gate at all.
    double nextChargeMillis = 0;
    /// The capacitor's contact clock: how long this petal has spent against a
    /// mob since it last discharged. Its shock is one point per millisecond of
    /// this, capped, and is let go when the contact ends. Zero on every other
    /// petal.
    double contactMillis = 0;

    /// Set on a petal a MIMIC fielded: it is the petal to the mimic's left at
    /// the mimic's tier, but it pays the reload of `reloadRarity` -- the left
    /// slot's tier -- wherever a reload is read off the instance (its rate of
    /// fire, a spent shot, a pet's hatch cycle). See resolveEquippedPetal.
    bool mimicked = false;
    Rarity reloadRarity = Rarity::Common;
    /// The ladders its stats are read on: its flower's when it was fielded
    /// (Loadout::scaling), the Rift's in the Custom mode.
    StatScaling scaling = StatScaling::Normal;
};

/// A petal that is a body on the ground rather than a place on the ring --
/// wax. See petalIsLooseBody() in config.h for what that buys.
///
/// A tag on the petal, beside PetalInstance, so that the movement pass can
/// find the solid ones without a registry and the combat pass can let a mob's
/// bite through to them. It is fixed for the entity's life: a petal is loose
/// from the moment it spawns until it is destroyed.
struct LoosePetal {};

/// A grounded Bramble waits for the first successful hit. Keep the contact
/// direction so it stays on the same side even if the mob changes size.
struct BrambleLatch {
    Entity mob = NULL_ENTITY;
    Vec2 direction;
};

/// The loose petal its flower's ring is laid out around -- the moon. See
/// petalAnchorsRing() in config.h.
///
/// A tag rather than a registry lookup for LoosePetal's reason: the ring pass
/// finds its centre among the flower's spawned petals without a config read,
/// and so does the bubble that throws it. A ring anchor also carries a Motion,
/// which no other petal has: a bubble pop is momentum, and the movement pass
/// spends it the way it spends a flower's (MovementSystem::coastRingAnchors).
struct RingAnchor {};

} // namespace flix

FLIX_COMPONENT(flix::PetalTag);
FLIX_COMPONENT(flix::PetalInstance);
FLIX_COMPONENT(flix::LoosePetal);
FLIX_COMPONENT(flix::BrambleLatch);
FLIX_COMPONENT(flix::RingAnchor);
