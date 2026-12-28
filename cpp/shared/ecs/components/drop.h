#pragma once

#include <cstdint>
#include <vector>

#include "shared/core/types.h"
#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"
#include "shared/game/rarity.h"
#include "shared/net/protocol.h"

namespace flix {

struct DropTag {};

/// One claim on a drop: a body, and the CONNECTION that owned it.
///
/// Keyed by the owner and not only by the body because a flower is DESTROYED
/// AND REBUILT on every death. A reservation held against the corpse is one
/// its owner can never collect: they respawn as a new entity, walk back to
/// the item their squad just earned, and stand on it. The reference keys its
/// recipients by account for the same reason.
///
/// The connection rather than the account id: it is four bytes instead of a
/// string on every drop in the world, it is stable across a death, and the
/// one thing it does not survive -- a reconnect -- is a new session, which
/// already forfeits everything else the old body was owed. Zero means nobody
/// owns it (a bot, a harness), and then the body is the whole of the claim.
struct LootClaim {
    Entity body = NULL_ENTITY;
    net::ConnectionId owner = 0;

    // Get the loot claim.
    // Time O(1), space O(1).
    LootClaim() = default;
    // Implicit on purpose: every caller that reserved a drop for a list of
    // bodies still reads as one.
    // Initialize the loot claim.
    // Time O(1), space O(1).
    LootClaim(Entity claimant) : body(claimant) {} // NOLINT(google-explicit-constructor)
    // Initialize the loot claim.
    // Time O(1), space O(1).
    LootClaim(Entity claimant, net::ConnectionId connection) : body(claimant), owner(connection) {}

    // Check for a matching loot claim.
    // Time O(1), space O(1).
    bool matches(Entity claimant, net::ConnectionId connection) const {
        if (owner != 0 && connection != 0) return owner == connection;
        return body == claimant;
    }
};

// Check whether the reward has been claimed.
// Time O(claims), space O(1).
inline bool claimed(const std::vector<LootClaim>& claims, Entity body, net::ConnectionId owner) {
    for (const LootClaim& claim : claims) {
        if (claim.matches(body, owner)) return true;
    }
    return false;
}

struct DropItem {
    std::uint16_t configIndex = 0;
    Rarity rarity = Rarity::Common;
    /// Only these players may pick it up. Each eligible player receives one
    /// copy; the world entity remains for the others until all have collected.
    std::vector<LootClaim> eligible;
    std::vector<LootClaim> pickedUpBy;
    /// One copy in all, to whoever reaches it first, rather than one per
    /// eligible player (or one per player, with nobody eligible). Hel's
    /// sacrifice, which is one petal on the ground for the whole server.
    bool singleCopy = false;
    /// Bots walk past it: a petal the whole server is racing for is not a
    /// bot's to take.
    bool humansOnly = false;
    /// Laid by a chat moderator: no moderator may take it, that one included.
    bool notForModerators = false;
    /// Nobody may take it before this, on the loot clock.
    double pickableAtMillis = 0.0;
    /// When a magnet may start pulling it in, on the loot clock: half a
    /// second after it lands (kMagnetPickupDelayMillis), so a kill's loot is seen on
    /// the ground before a magnet takes it. Until then only a flower's own
    /// reach -- walking over it -- picks it up.
    double magnetReadyAtMillis = 0.0;
    /// Rolled off an Eternal or Apex (or a Universal event): the farming
    /// boost does not multiply it.
    bool fromBoss = false;
    /// Where the wall push last left it (LootSystem::maintainDrops), so a
    /// drop that has not moved since -- nearly all of them, nearly always --
    /// is not resolved against the terrain again every tick.
    bool settled = false;
    Vec2 settledAt;
};

/// A sacrifice a command laid: it has legs, and runs from the nearest player
/// until it is caught (server/sacrifice_runner.cpp). Hel's own just lies there.
struct SacrificeRunner {
    /// Where it is running, nearest corner last, each in plain reach of the one
    /// before it. Empty while it stands.
    std::vector<Vec2> route;
    double replanAtMillis = 0.0;
    /// Scared into a run by somebody close, and not yet far enough from
    /// everybody to stop.
    bool running = false;
    /// Just broke into a run, with no fake out: one is to be sent with it.
    bool bolted = false;
    /// The fake it last sent off, if that is still about.
    Entity decoy = NULL_ENTITY;

    /// The rest is a fake's. The one it covers for: set, this is worth nothing
    /// and vanishes when touched.
    Entity decoyOf = NULL_ENTITY;
    /// Which side of the real one it keeps to, 1 or -1, until it turns off.
    double side = 0.0;
    double turnsAtMillis = 0.0;
    bool turned = false;
    double goneAtMillis = 0.0;
    /// The way the real one was going, which it turns away from.
    Vec2 heading;
};

} // namespace flix

FLIX_COMPONENT(flix::SacrificeRunner);
FLIX_COMPONENT(flix::DropTag);
FLIX_COMPONENT(flix::DropItem);
