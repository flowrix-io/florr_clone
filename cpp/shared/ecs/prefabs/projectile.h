#pragma once

#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/world.h"
#include "shared/game/constants.h"

namespace flix::prefab {

// Both petal and mob shots start with a zero-length flight segment. Install
// the hit ledger now so the first contact cannot move the shot mid-query.
inline Entity projectile(World& world, Projectile shot, Transform at, Motion motion, Faction side,
                         double radius, double health, Lifetime lifetime) {
    shot.lastPosition = at.position;
    return world.createWith(
        ProjectileTag{}, shot, at, motion, Body{radius, projectileMass(radius)}, side,
        Health{health, health}, HitCooldowns{}, lifetime,
        Replicated{net::EntityKind::Projectile, 0, shot.petalConfigIndex, shot.rarity});
}

} // namespace flix::prefab
