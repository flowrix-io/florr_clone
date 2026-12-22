#pragma once

#include <utility>

#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/loadout.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/world.h"

namespace flix::prefab {

// Bots and connected players use the same body. Leave PlayerProgress absent
// until the caller seeds it, since applyAccountToEntity uses it to detect a new life.
inline Entity player(World& world, Transform at, Faction side, PlayerAccount account, double damage) {
    return world.createWith(PlayerTag{}, at, Motion{}, Knockback{}, side, Body{}, Health{},
                            PlayerInput{}, PlayerLocation{}, PlayerModifiers{}, PlayerVisuals{},
                            PlayerSkillTree{}, Loadout{}, PetalRing{}, ContactDamage{damage, 0.0},
                            HitCooldowns{}, Afflictions{}, ShieldState{}, std::move(account),
                            Replicated{net::EntityKind::Player});
}

} // namespace flix::prefab
