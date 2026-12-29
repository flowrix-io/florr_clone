#pragma once

#include "shared/core/types.h"
#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"
#include "shared/game/realm.h"

namespace flix {

struct Transform {
    Vec2 position;
    double angle = 0; ///< facing, radians
    /// Which coordinate space `position` is in. Copied from whatever an entity
    /// is spawned by -- a petal from its flower, a drop from its mob -- so a
    /// thing never appears in a realm other than the one that made it.
    Realm realm = Realm::Overworld;
};

struct Motion {
    Vec2 velocity; ///< units per second
};

struct Body {
    double radius = 10;
    /// Resistance to being pushed, in collision and knockback: gardn's
    /// `1 + radius / 25` (bodyMassForRadius), linear in the radius rather
    /// than the area, so a boss shrugs off what launches a ladybug -- and
    /// kAnchoredMassScale times that for a mob that never moves.
    double mass = 1;
};

/// What a body weighs in a momentum split -- a knockback, a contact push, a
/// shot's recoil: its own mass, or a flower's 1 when it has no Body or one
/// whose mass was never set. The floor is what keeps every division by it
/// finite.
/// Get the body mass.
/// Time O(1), space O(1).
inline double bodyMass(const Body* body) {
    return body != nullptr && body->mass > 1e-6 ? body->mass : 1.0;
}

/// One pending positional displacement from a knockback-producing hit.
///
/// This intentionally is not momentum. A hit writes the x/y offset here and
/// the next movement pass takes it, leaving ordinary velocity untouched. A
/// later hit replaces the previous value rather than launching a mob with an
/// accumulated volley.
///
/// A MOB does not take it in one step: the movement pass moves it into
/// `carry` and spends that over the next few ticks on gardn's friction decay
/// (see kKnockbackSpendDecay), so the same total shove arrives as a recoil
/// rather than a one-tick jump the client can only replay as a teleport.
/// `carry` accumulates -- it is distance already owed, not a pending hit.
struct Knockback {
    Vec2 impulse;
    Vec2 carry;
};

/// Progress toward a teleporter jump.
///
/// A pad has to be held, not crossed: the flower is sucked in from well beyond
/// the pad, has to stay on it for a full second, and is then locked out of
/// every pad -- suction included -- for five, so it does not bounce straight
/// back through the one it arrived on.
struct TeleporterState {
    /// Index of an authored pad or the live handle of a spawned portal.
    /// A replacement portal must start a new charge even in the same spot.
    int pad = -1;
    Entity portal = NULL_ENTITY;
    double enteredAtMillis = 0;
    double cooldownUntilMillis = 0;
    /// Set by a jump. Paired pads arrive ON their partner, and a flower left
    /// standing there must not be charging it -- idle on the pad it came out
    /// of and it would be thrown back the moment the cooldown ran out. The pad
    /// it lands on stays inert until it has stepped off; landing on no pad at
    /// all clears this on the next tick.
    bool arriving = false;
    /// Charging an open rift (GameServer::stepRiftPortal), which is no element
    /// of any map and so has no `pad` index to hold.
    bool chargingRift = false;

    void clearCharge() {
        pad = -1;
        portal = NULL_ENTITY;
        enteredAtMillis = 0;
    }
    bool charging() const {
        return (!arriving && (pad >= 0 || portal != NULL_ENTITY)) || chargingRift;
    }
};

} // namespace flix

FLIX_COMPONENT(flix::Transform);
FLIX_COMPONENT(flix::Motion);
FLIX_COMPONENT(flix::Body);
FLIX_COMPONENT(flix::Knockback);
FLIX_COMPONENT(flix::TeleporterState);
