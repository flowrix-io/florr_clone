#pragma once

#include <cmath>
#include <string>
#include <vector>

#include "shared/core/entity.h"
#include "shared/core/component.h"
#include "shared/net/protocol.h"

namespace flix {

/// Account identity is kept independently of the current flower and connection:
/// dying, splitting or reconnecting must not turn one contributor into two.
struct UniversalParticipant {
    std::string userId;
    Entity body = NULL_ENTITY;
    net::ConnectionId owner = 0;
};

inline bool sameUniversalParticipant(const UniversalParticipant& a,
                                     const UniversalParticipant& b) {
    if (!a.userId.empty() || !b.userId.empty()) return !a.userId.empty() && a.userId == b.userId;
    if (a.owner != 0 || b.owner != 0) return a.owner != 0 && a.owner == b.owner;
    return a.body != NULL_ENTITY && a.body == b.body;
}

struct UniversalContribution {
    UniversalParticipant participant;
    double damage = 0.0;
};

/// Event-only damage history, one row per account. Each row is judged on its
/// own damage: no squad pooling and no cap on how many accounts are paid
/// beyond the one the floor implies (at 1.5%, at most 66 can reach it).
struct UniversalDamageLedger {
    double initialMaxHealth = 0.0;
    double creditedDamage = 0.0;
    std::vector<UniversalContribution> members;
};

/// The share of the encounter's starting health one account must deal itself.
inline constexpr double kUniversalDamageFloorPercent = 1.5;

inline double universalDamageFloor(const UniversalDamageLedger& ledger) {
    return ledger.initialMaxHealth * kUniversalDamageFloorPercent / 100.0;
}

namespace universal_detail {

inline bool valid(const UniversalParticipant& participant) {
    return !participant.userId.empty() || participant.owner != 0 || participant.body != NULL_ENTITY;
}

} // namespace universal_detail

inline void recordUniversalDamage(UniversalDamageLedger& ledger,
                                  const UniversalParticipant& actor,
                                  double applied, double initialMaxHealth) {
    if (!std::isfinite(applied) || applied <= 0.0 || !universal_detail::valid(actor)) return;
    if (!(ledger.initialMaxHealth > 0.0)) {
        if (!std::isfinite(initialMaxHealth) || initialMaxHealth <= 0.0) return;
        ledger.initialMaxHealth = initialMaxHealth;
    }
    // `applied` is HP actually removed, so overkill and hits on a corpse earn
    // nothing. Healing can make a long fight require more than one health bar.
    ledger.creditedDamage += applied;
    for (UniversalContribution& member : ledger.members) {
        if (!sameUniversalParticipant(member.participant, actor)) continue;
        member.damage += applied;
        // The latest body/connection; a split, respawn or reconnect is still
        // the same account and the same row.
        if (actor.body != NULL_ENTITY) member.participant.body = actor.body;
        if (actor.owner != 0) member.participant.owner = actor.owner;
        return;
    }
    ledger.members.push_back({actor, applied});
}

inline std::vector<UniversalParticipant> selectUniversalRecipients(const UniversalDamageLedger& ledger) {
    std::vector<UniversalParticipant> recipients;
    if (!(ledger.initialMaxHealth > 0.0)) return recipients;
    const double floor = universalDamageFloor(ledger);
    for (const UniversalContribution& member : ledger.members) {
        // Bots deal damage but cannot bank an inventory reward. An absent
        // human is resolved by account later.
        if (member.damage >= floor && member.participant.owner != 0) {
            recipients.push_back(member.participant);
        }
    }
    return recipients;
}

inline double universalDamageFor(const UniversalDamageLedger& ledger, const std::string& userId) {
    if (userId.empty()) return 0.0;
    for (const UniversalContribution& member : ledger.members) {
        if (member.participant.userId == userId) return member.damage;
    }
    return 0.0;
}

} // namespace flix

FLIX_COMPONENT(flix::UniversalDamageLedger);
