#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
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

// Compare the universal participants.
// Time O(bytes), space O(1).
inline bool sameUniversalParticipant(const UniversalParticipant& a, const UniversalParticipant& b) {
    if (!a.userId.empty() || !b.userId.empty()) return !a.userId.empty() && a.userId == b.userId;
    if (a.owner != 0 || b.owner != 0) return a.owner != 0 && a.owner == b.owner;
    return a.body != NULL_ENTITY && a.body == b.body;
}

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

inline constexpr double kUniversalDamageFloorPercent = 1.5;

// Get the universal damage floor percent.
// Time O(1), space O(1).
inline double universalDamageFloorPercent(std::size_t people) {
    if (people <= 1) return kUniversalDamageFloorPercent;
    if (people == 2) return 50.0;
    if (people == 3) return 75.0;
    // Four is the current squad limit. Historical cohorts may grow when
    // players change squads; every further step halves the remaining gap to 90%.
    return 90.0 - 7.5 * std::pow(0.5, static_cast<double>(people - 4));
}

// Get the universal cohort damage.
// Time O(members), space O(1).
inline double universalCohortDamage(const UniversalCohort& cohort) {
    double damage = 0.0;
    for (const UniversalContribution& member : cohort.members)
        damage += member.damage;
    return damage;
}

namespace universal_detail {

// Check whether the universal loot is valid.
// Time O(1), space O(1).
inline bool valid(const UniversalParticipant& participant) {
    return !participant.userId.empty() || participant.owner != 0 || participant.body != NULL_ENTITY;
}

// Add an entry to the universal loot.
// Time O(members * bytes), space O(1) (amortized).
inline void add(UniversalCohort& cohort, const UniversalContribution& incoming) {
    if (!valid(incoming.participant)) return;
    for (UniversalContribution& member : cohort.members) {
        if (!sameUniversalParticipant(member.participant, incoming.participant)) continue;
        member.damage += incoming.damage;
        // A current roster knows the player's latest body/connection. A dead
        // member still keeps its stable account identity and damage history.
        if (incoming.participant.body != NULL_ENTITY)
            member.participant.body = incoming.participant.body;
        if (incoming.participant.owner != 0) member.participant.owner = incoming.participant.owner;
        return;
    }
    cohort.members.push_back(incoming);
}

// Check whether the two areas overlap.
// Time O(members * items + T), space O(1) (including sameUniversalParticipant()).
inline bool overlaps(const UniversalCohort& cohort, const std::vector<UniversalParticipant>& roster) {
    for (const UniversalContribution& member : cohort.members) {
        for (const UniversalParticipant& participant : roster) {
            if (sameUniversalParticipant(member.participant, participant)) return true;
        }
    }
    return false;
}

// Get the merge.
// Time O(items * members + items^2 + T), space O(1) (including overlaps() and add()).
inline std::size_t merge(UniversalDamageLedger& ledger, const std::vector<UniversalParticipant>& roster,
                         bool create) {
    UniversalCohort merged;
    bool touched = false;
    for (auto it = ledger.cohorts.begin(); it != ledger.cohorts.end();) {
        if (!overlaps(*it, roster)) {
            ++it;
            continue;
        }
        touched = true;
        for (const UniversalContribution& member : it->members)
            add(merged, member);
        it = ledger.cohorts.erase(it);
    }
    if (!touched && !create) return ledger.cohorts.size();
    for (const UniversalParticipant& participant : roster)
        add(merged, {participant, 0.0});
    if (merged.members.empty()) return ledger.cohorts.size();
    ledger.cohorts.push_back(std::move(merged));
    return ledger.cohorts.size() - 1;
}

} // namespace universal_detail

/// Run on current complete squad rosters before rewards are selected, as well
/// as when damage lands. Joining a squad after the last hit still joins its
/// requirement; members who have left remain in the historical cohort.
/// Refresh the universal roster.
/// Time O(T), space O(1) (including merge()).
inline void refreshUniversalRoster(UniversalDamageLedger& ledger,
                                   const std::vector<UniversalParticipant>& currentRoster) {
    universal_detail::merge(ledger, currentRoster, false);
}

// Record damage dealt to a Universal.
// Time O(items + T), space O(1) (including merge() and add()).
inline void recordUniversalDamage(UniversalDamageLedger& ledger, const UniversalParticipant& actor,
                                  std::vector<UniversalParticipant> currentRoster, double applied,
                                  double initialMaxHealth) {
    if (!std::isfinite(applied) || applied <= 0.0 || !universal_detail::valid(actor)) return;
    if (!(ledger.initialMaxHealth > 0.0)) {
        if (!std::isfinite(initialMaxHealth) || initialMaxHealth <= 0.0) return;
        ledger.initialMaxHealth = initialMaxHealth;
    }
    if (std::none_of(currentRoster.begin(), currentRoster.end(),
                     // Check whether the entry matches.
                     // Callback time O(1), space O(1).
                     [&](const auto& member) { return sameUniversalParticipant(actor, member); }))
        currentRoster.push_back(actor);
    const std::size_t group = universal_detail::merge(ledger, currentRoster, true);
    if (group >= ledger.cohorts.size()) return;
    // `applied` is HP actually removed, so overkill and hits on a corpse earn
    // nothing. Healing can make a long fight require more than one health bar.
    universal_detail::add(ledger.cohorts[group], {actor, applied});
    ledger.creditedDamage += applied;
}

/// A contributor without a squad still has the same account-stable solo row.
/// Record damage dealt to a Universal.
/// Time O(T), space O(1).
inline void recordUniversalDamage(UniversalDamageLedger& ledger, const UniversalParticipant& actor,
                                  double applied, double initialMaxHealth) {
    recordUniversalDamage(ledger, actor, {actor}, applied, initialMaxHealth);
}

// Get the universal damage floor.
// Time O(1), space O(1).
inline double universalDamageFloor(const UniversalDamageLedger& ledger) {
    return ledger.initialMaxHealth * kUniversalDamageFloorPercent / 100.0;
}

// Select the universal recipients.
// Time O(items * members), space O(items * members) (amortized).
inline std::vector<UniversalParticipant>
selectUniversalRecipients(const UniversalDamageLedger& ledger) {
    std::vector<UniversalParticipant> recipients;
    if (!(ledger.initialMaxHealth > 0.0)) return recipients;
    for (const UniversalCohort& cohort : ledger.cohorts) {
        const double floor =
            ledger.initialMaxHealth * universalDamageFloorPercent(cohort.members.size()) / 100.0;
        if (universalCohortDamage(cohort) < floor) continue;
        for (const UniversalContribution& member : cohort.members) {
            // Bots count toward a squad's size and damage but cannot bank an
            // inventory reward. An absent human is resolved by account later.
            if (member.participant.owner != 0) recipients.push_back(member.participant);
        }
    }
    return recipients;
}

// Find the universal cohort damage.
// Time O(n^3 + T), space O(1) (including universalCohortDamage()).
inline double universalCohortDamageFor(const UniversalDamageLedger& ledger, const std::string& userId) {
    for (const UniversalCohort& cohort : ledger.cohorts) {
        for (const UniversalContribution& member : cohort.members) {
            if (!userId.empty() && member.participant.userId == userId)
                return universalCohortDamage(cohort);
        }
    }
    return 0.0;
}

/// Individual contribution remains available for diagnostics; the HUD uses
/// universalCohortDamageFor to show the share tested against the squad floor.
/// Find the universal damage.
/// Time O(n^3), space O(1).
inline double universalDamageFor(const UniversalDamageLedger& ledger, const std::string& userId) {
    if (userId.empty()) return 0.0;
    for (const auto& cohort : ledger.cohorts) {
        for (const auto& member : cohort.members) {
            if (member.participant.userId == userId) return member.damage;
        }
    }
    return 0.0;
}

} // namespace flix

FLIX_COMPONENT(flix::UniversalDamageLedger);
