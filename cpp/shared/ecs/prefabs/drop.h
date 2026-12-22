#pragma once

#include <utility>

#include "shared/ecs/components/drop.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/world.h"

namespace flix::prefab {

// The body lets the pickup query find a stationary item.
inline Entity drop(World& world, DropItem item, Transform at, Body body, Lifetime lifetime) {
    const Replicated view{net::EntityKind::Drop, 0, item.configIndex, item.rarity};
    return world.createWith(DropTag{}, std::move(item), at, body, lifetime, view);
}

} // namespace flix::prefab
