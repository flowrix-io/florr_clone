#pragma once

#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/petal.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/world.h"

namespace flix::prefab {

// Ring movement sets the position directly. Only a ring anchor needs Motion.
inline Entity petal(World& world, const PetalInstance& instance, Transform at, Faction side,
                    bool loose) {
    Replicated view{net::EntityKind::Petal, 0, instance.configIndex, instance.rarity};
    if (loose) view.spawnFlags = net::SpawnLoosePetal;
    const Entity e = world.createWith(PetalTag{}, instance, at, side, view);
    if (loose) world.add<LoosePetal>(e);
    return e;
}

} // namespace flix::prefab
