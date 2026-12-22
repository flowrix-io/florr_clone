#pragma once

#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"

namespace flix {

/// Marks an entity as finished. The reaper destroys these at the end of the
/// tick, so a death that happens mid-system is visible to every later system
/// in the same tick instead of vanishing underneath it.
struct Dead {
    Entity killer = NULL_ENTITY;
};

struct Lifetime {
    double remainingSeconds = 0;
};

} // namespace flix

FLIX_COMPONENT(flix::Dead);
FLIX_COMPONENT(flix::Lifetime);
