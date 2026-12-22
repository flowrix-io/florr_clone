#pragma once

#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/npc.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/world.h"

namespace flix::prefab {

// NPCs wear a mob's artwork but have their own service and movement queries.
inline Entity npc(World& world, Npc npc, Transform at, Body body, Faction side, Health health,
                  Armor armor) {
    return world.createWith(NpcTag{}, npc, at, body, side, health, armor, Afflictions{},
                            Replicated{net::EntityKind::Npc, 0, npc.configIndex, npc.rarity});
}

} // namespace flix::prefab
