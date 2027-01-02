#pragma once

#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/world.h"

namespace flix {

/// A mob can fight alongside players without being anyone's pet.
inline bool onPlayerTeam(const World& world, Entity e) {
    const auto* faction = world.tryGet<Faction>(e);
    return faction && faction->team == Team::Players;
}

/// Wild targets for a pet's attacks, including area effects.
inline bool isWildMob(const World& world, Entity e) {
    return world.has<MobTag>(e) && !world.has<Pet>(e) && !onPlayerTeam(world, e);
}

/// Whether `e` is still a standing body: in the world, not yet marked Dead
/// for the reaper, and -- if it has a pool at all -- with health left in it.
inline bool isStanding(const World& world, Entity e) {
    if (!world.isAlive(e) || world.has<Dead>(e)) return false;
    const Health* health = world.tryGet<Health>(e);
    return health == nullptr || health->alive();
}

/// Whether `e` belongs to a Trial Grounds chamber: tagged as one of its
/// mobs, or simply standing in a trial realm. The realm half is what catches
/// what a chamber mob makes of itself -- a pharaoh beetle's summons, a
/// divider's pieces -- which never went through spawnTrialWave. Nothing in a
/// trial pays out loot, XP or kills; only the floor reward does.
inline bool inTrialGrounds(const World& world, Entity e) {
    if (world.has<TrialMob>(e)) return true;
    const Transform* at = world.tryGet<Transform>(e);
    return at != nullptr && isTrialRealm(at->realm);
}

} // namespace flix
