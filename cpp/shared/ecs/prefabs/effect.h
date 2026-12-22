#pragma once

#include "shared/ecs/components/effect.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/world.h"

namespace flix::prefab {

inline Replicated effectView(GroundEffectKind kind, Rarity rarity) {
    return {net::EntityKind::Effect, 0, static_cast<std::uint16_t>(kind), rarity};
}

inline Entity groundEffect(World& world, GroundEffect effect, Transform at, Lifetime lifetime) {
    return world.createWith(GroundEffectTag{}, effect, at, lifetime,
                            effectView(effect.kind, effect.rarity));
}

// Combat consumes bursts in one pass. They have no timer or visible field.
inline Entity damageBurst(World& world, GroundEffect effect, Transform at) {
    effect.oneShot = true;
    return world.createWith(GroundEffectTag{}, effect, at);
}

// Rituals and tombs use Effect artwork without entering the ground damage pass.
inline Entity sacrifice(World& world, SacrificeRitual ritual, Transform at) {
    return world.createWith(ritual, at, effectView(GroundEffectKind::Sacrifice, ritual.rarity));
}

inline Entity remains(World& world, MobRemains shell, Transform at, Rarity rarity, Lifetime lifetime) {
    return world.createWith(shell, at, lifetime, effectView(GroundEffectKind::OpenTomb, rarity));
}

} // namespace flix::prefab
