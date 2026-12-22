#pragma once

#include <cstdint>

#include "shared/core/types.h"
#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"
#include "shared/game/constants.h"
#include "shared/game/rarity.h"

namespace flix {

struct ProjectileTag {};

struct Projectile {
    Entity owner = NULL_ENTITY;
    /// The player credited with any kill, which is not the owner when the
    /// shooter was a pet.
    Entity creditTo = NULL_ENTITY;
    double damage = 0;
    double remainingDistance = 0;
    std::uint16_t petalConfigIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
    /// The loadout slot of the petal that fired it, kLoadoutSlots for a shot
    /// no ring fired. What a summoning shot files its summon under, so taking
    /// the petal off recalls what its shots brought in.
    std::uint8_t slot = kLoadoutSlots;
    /// Homing cone and range, both zero for a dumb projectile.
    double seekRange = 0;
    double seekCone = 0;
    /// A WEAVING shot: it is carried `waveAmplitude` units to either side of
    /// the bearing it was launched on, `waveFrequency` times a second. Zero
    /// amplitude is a straight shot, which is nearly all of them.
    ///
    /// The phase lives here rather than being derived from the shot's age
    /// because the age is not a thing the movement pass has: `remainingDistance`
    /// is a budget that a slowed or blocked shot spends unevenly, and a weave
    /// driven off it would stall whenever the shot did.
    double waveAmplitude = 0;
    double waveFrequency = 0;
    double wavePhase = 0;
    /// Where the shot stood when this tick's movement began -- the tail of the
    /// segment it just flew. Combat tests that SEGMENT against a victim rather
    /// than the endpoint alone, because a fast shot covers more ground in a
    /// tick than its own hit reach is wide: an endpoint
    /// test would let it step over a flower from one side to the other without
    /// ever overlapping it. Seeded to the spawn position so the shot's first
    /// tick tests a degenerate segment rather than a line from the origin.
    Vec2 lastPosition{};
    /// Actual velocity of the last flight step, including a wasp's sideways
    /// weave. Server-only: a complete reflection reverses the arriving path,
    /// not merely the launch axis stored in Motion. Zero before the first step.
    Vec2 lastStepVelocity{};
    /// A wall changed Motion after that step. Contact before the next move
    /// sees the outgoing bounce; a swept hit earlier on the step does not.
    bool lastStepBounced = false;
    /// Fired by a glitch-family mob: touching this shot leaves the flower
    /// glitched. Stamped at spawn from the shooter's config, as the reference
    /// stamps `sourceType`, so a shot still infects after its shooter is gone
    /// and never asks a recycled entity id what it was.
    bool glitchInfecting = false;
    /// The shot is turned back by walls, mirror-fashion, where every other
    /// shot flies over them. A carrot's. The map edge turns it too.
    bool bouncesOffWalls = false;
};

} // namespace flix

FLIX_COMPONENT(flix::ProjectileTag);
FLIX_COMPONENT(flix::Projectile);
