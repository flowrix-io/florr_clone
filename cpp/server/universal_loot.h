#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cmath>
#include <string>
#include <vector>

#include "shared/ecs/components/universal.h"

namespace flix {

// Compare the universal participants.
// Time O(bytes), space O(1).
inline bool sameUniversalParticipant(const UniversalParticipant& a, const UniversalParticipant& b) {
    if (!a.userId.empty() || !b.userId.empty()) return !a.userId.empty() && a.userId == b.userId;
    if (a.owner != 0 || b.owner != 0) return a.owner != 0 && a.owner == b.owner;
    return a.body != NULL_ENTITY && a.body == b.body;
}

/// Each account must deal this percentage of the boss's starting max HP.
inline constexpr double kUniversalDamageFloorPercent = 1.5;

// Time O(1), space O(1).
inline double universalDamageFloor(const UniversalDamageLedger& ledger) {
    return ledger.initialMaxHealth * kUniversalDamageFloorPercent / 100.0;
}

// Time O(members * idBytes), space O(idBytes) (amortized).
inline void recordUniversalDamage(UniversalDamageLedger& ledger, const UniversalParticipant& actor,
                                  double applied, double initialMaxHealth) {
    if (!std::isfinite(applied) || applied <= 0.0) return;
    if (actor.userId.empty() && actor.owner == 0 && actor.body == NULL_ENTITY) return;
    if (!(ledger.initialMaxHealth > 0.0)) {
        if (!std::isfinite(initialMaxHealth) || initialMaxHealth <= 0.0) return;
        ledger.initialMaxHealth = initialMaxHealth;
    }
    // Only count HP actually removed. Healing can extend the fight past one health bar.
    ledger.creditedDamage += applied;
    for (UniversalContribution& member : ledger.members) {
        if (!sameUniversalParticipant(member.participant, actor)) continue;
        member.damage += applied;
        if (actor.body != NULL_ENTITY) member.participant.body = actor.body;
        if (actor.owner != 0) member.participant.owner = actor.owner;
        return;
    }
    ledger.members.push_back({actor, applied});
}

// Bots and disconnected accounts have no owner to receive a reward.
// Time O(members + recipients * idBytes), space O(recipients * idBytes).
inline std::vector<UniversalParticipant>
selectUniversalRecipients(const UniversalDamageLedger& ledger) {
    std::vector<UniversalParticipant> recipients;
    if (!(ledger.initialMaxHealth > 0.0)) return recipients;
    const double floor = universalDamageFloor(ledger);
    for (const UniversalContribution& member : ledger.members) {
        if (member.participant.owner != 0 && member.damage >= floor)
            recipients.push_back(member.participant);
    }
    return recipients;
}

// Time O(members * idBytes), space O(1).
inline double universalDamageFor(const UniversalDamageLedger& ledger, const std::string& userId) {
    if (userId.empty()) return 0.0;
    for (const auto& member : ledger.members) {
        if (member.participant.userId == userId) return member.damage;
    }
    return 0.0;
}

} // namespace flix
