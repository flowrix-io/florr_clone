#pragma once

#include <vector>

#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"

namespace flix {

/// A free-roaming ally. Egg pets keep their own owner and lifetime rules.
struct WildDigger {
    static constexpr double lifetimeMillis = 60000.0;
    double drainedMillis = 0.0;
    std::vector<Entity> looters;
};

/// On the dead nest until the loot pass selects its recipients this tick.
struct DiggerSpawn {
    Entity child = NULL_ENTITY;
};

} // namespace flix

FLIX_COMPONENT(flix::WildDigger);
FLIX_COMPONENT(flix::DiggerSpawn);
