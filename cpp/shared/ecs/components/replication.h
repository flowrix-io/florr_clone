#pragma once

#include <cstdint>

#include "shared/ecs/component.h"
#include "shared/game/rarity.h"
#include "shared/net/protocol.h"

namespace flix {

/// A stable id for an entity on the wire.
///
/// Distinct from Entity: an Entity handle encodes a slot that gets recycled,
/// and a client that missed a removal would otherwise apply an update meant
/// for a new entity to the corpse of the old one. Net ids are never reused
/// within a session.
struct NetId {
    std::uint32_t value = 0;
};

/// What the client needs in order to draw this entity, and what changed.
struct Replicated {
    net::EntityKind kind = net::EntityKind::Mob;
    std::uint8_t state = 0;      ///< net::EntityState bits, rebuilt each tick
    std::uint16_t typeIndex = 0; ///< index into the mob or petal config table
    Rarity rarity = Rarity::Common;
    std::uint8_t spawnFlags = 0;
};

} // namespace flix

FLIX_COMPONENT(flix::NetId);
FLIX_COMPONENT(flix::Replicated);
