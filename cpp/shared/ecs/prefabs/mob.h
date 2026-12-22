#pragma once

#include <optional>

#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/world.h"

namespace flix::prefab {

// Summons share mob physics and AI. Only the population spawner adds a bounty.
inline Entity mob(World& world, MobType type, Transform at, Body body, Faction side, Health health,
                  Armor armor, MobAi ai, std::optional<Pet> pet = std::nullopt) {
    Replicated view{net::EntityKind::Mob, 0, type.configIndex, type.rarity};
    if (pet) view.spawnFlags = net::SpawnIsPet;
    const Entity e = world.createWith(MobTag{}, type, at, Motion{}, body, Knockback{}, side, health,
                                      armor, HitCooldowns{}, Afflictions{}, ai, view);
    if (pet) world.add<Pet>(e, *pet);
    return e;
}

// A seed belongs to the mob's own ring. Only loadout petals have PetalTag.
inline Entity ringPetal(World& world, MobRingPetal seed, Transform at, Body body, Faction side,
                        Health health, ContactDamage damage, std::uint16_t index, Rarity rarity) {
    return world.createWith(seed, at, body, side, health, damage, HitCooldowns{}, Knockback{},
                            Replicated{net::EntityKind::Petal, 0, index, rarity, net::SpawnRingPetal});
}

} // namespace flix::prefab
