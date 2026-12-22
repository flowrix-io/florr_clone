#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "shared/core/types.h"
#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"
#include "shared/net/protocol.h"

namespace flix {

/// The one controlled Universal encounter and everything it summons. Only
/// `root == entity` owns an event reward; helpers and body segments never do.
/// These fields are server state, not client-selectable spawn options.
struct UniversalEvent {
    Entity root = NULL_ENTITY;
    /// Geometry already applied to this Universal body, never to its Apex helpers.
    std::uint8_t appliedPhase = 1;
};

/// Persistent state of the encounter's one root. Time is the server clock.
struct UniversalBoss {
    bool petalRingActivated = false;
    std::uint8_t phase = 1;
    double spawnedAtMillis = 0;
    double phaseStartedAtMillis = 0;
    bool announced = false;
    bool domainWavePending = false;
    Vec2 domainWavePosition;
    double domainWaveRadius = 0;
    /// Primary mobs of the current surrounding cohort. They orbit the boss;
    /// each lost guardian is replaced in its own position.
    std::vector<Entity> helpers;
    /// Includes their initial Apex body-chain segments, which may remain
    /// alive after a head dies; retired when that guardian is replaced.
    std::vector<Entity> helperCohort;
    double helperRetryAtMillis = 0;
    double helperOrbitAngle = 0;
    double helperOrbitAtMillis = 0;
    double laserCheckedAtMillis = 0;
};

/// A projectile remembers the phase in which it was fired. Reflections change
/// its side, so combat additionally checks that it is still a hostile attack.
struct UniversalAttack {
    Entity root = NULL_ENTITY;
    std::uint8_t phase = 1;
};

struct UniversalDash {
    double nextAtMillis = 0;
    double untilMillis = 0;
    Vec2 velocity{};
};

struct UniversalDefenseCharges {
    Entity root = NULL_ENTITY;
    bool secondChanceSpent = false;
    double graceUntilMillis = 0;
};

/// One life's Second Chance save against each active Universal encounter. Switching
/// targets or equipment cannot replenish an earlier encounter's charges.
/// The account's living split bodies share the union of these entries.
struct UniversalDefenses {
    std::vector<UniversalDefenseCharges> encounters;

    // Find the matching entry in the universal defenses.
    // Time O(entries), space O(1).
    const UniversalDefenseCharges* find(Entity root) const {
        for (const auto& entry : encounters)
            if (entry.root == root) return &entry;
        return nullptr;
    }
};

/// A Second Chance save grants brief protection against the same volley.
inline constexpr double kUniversalSaveGraceMillis = 500.0;

/// Account identity is kept independently of the current flower and connection:
/// dying, splitting or reconnecting must not turn one contributor into two.
struct UniversalParticipant {
    std::string userId;
    Entity body = NULL_ENTITY;
    net::ConnectionId owner = 0;
};

struct UniversalContribution {
    UniversalParticipant participant;
    double damage = 0.0;
};

struct UniversalCohort {
    std::vector<UniversalContribution> members;
};

/// Event-only damage history. Cohorts can join but never split: leaving a
/// squad cannot lower the requirement for damage already dealt together.
struct UniversalDamageLedger {
    double initialMaxHealth = 0.0;
    double creditedDamage = 0.0;
    std::vector<UniversalCohort> cohorts;
};

} // namespace flix

FLIX_COMPONENT(flix::UniversalEvent);
FLIX_COMPONENT(flix::UniversalBoss);
FLIX_COMPONENT(flix::UniversalAttack);
FLIX_COMPONENT(flix::UniversalDash);
FLIX_COMPONENT(flix::UniversalDefenses);
FLIX_COMPONENT(flix::UniversalDamageLedger);
