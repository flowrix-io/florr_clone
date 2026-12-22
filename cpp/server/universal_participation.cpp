// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/game_server.h"
#include "shared/ecs/components/universal.h"

#include <algorithm>
#include <utility>

#include "server/universal_loot.h"

namespace flix {

// Get the universal participant.
// Time O(bytes), space O(bytes).
UniversalParticipant GameServer::universalParticipant(SquadMemberId member) {
    if (member.bot()) {
        return {"bot:" + std::to_string(member.entity), member.entity, 0};
    }
    const Session* session = sessionFor(member.connection);
    if (session == nullptr || session->userId.empty()) return {};
    Entity body = session->playing() ? session->entity : NULL_ENTITY;
    if (body == NULL_ENTITY && session->lastBodyUserId == session->userId) {
        body = session->lastBody;
    }
    return {session->userId, body, session->connection};
}

// Get the universal roster.
// Time O(members * bytes), space O(members + bytes) (amortized).
std::vector<UniversalParticipant> GameServer::universalRoster(const Squad& squad) {
    std::vector<UniversalParticipant> roster;
    for (const SquadMemberId member : squad.members) {
        UniversalParticipant participant = universalParticipant(member);
        if (!participant.userId.empty()) roster.push_back(std::move(participant));
    }
    return roster;
}

// Refresh the universal squad.
// Time O(entities + T), space O(S).
void GameServer::refreshUniversalSquad(const Squad& squad) {
    const auto roster = universalRoster(squad);
    // Run at the membership change, not just at death: joining and leaving
    // between hits must not turn damage earned as a squad into solo damage.
    Query<UniversalDamageLedger> encounters{world_};
    encounters.each(
        // Process each encounter.
        // Callback time O(T), space O(1) (including refreshUniversalRoster()).
        [&](Entity, UniversalDamageLedger& ledger) { refreshUniversalRoster(ledger, roster); });
}

// Refresh the universal participation.
// Time O(members * sessions * idBytes + T), space O(idBytes + S) (including squad updates).
void GameServer::refreshUniversalParticipation(UniversalDamageLedger& ledger) {
    for (const auto& entry : squads_.all()) {
        refreshUniversalRoster(ledger, universalRoster(entry.second));
    }
    // A death, respawn, splitter swap or reconnect changes bodies, never the
    // account that earned the share. Do not pay the old socket's next login.
    for (auto& cohort : ledger.cohorts) {
        for (auto& member : cohort.members) {
            auto& participant = member.participant;
            if (participant.userId.rfind("bot:", 0) == 0) continue;
            participant.owner = 0;
            participant.body = NULL_ENTITY;
            for (const auto& entry : sessions_) {
                const Session& session = entry.second;
                if (!session.authenticated() || session.userId != participant.userId || session.arena ||
                    session.eventKit || session.inTrial())
                    continue;
                participant = universalParticipant(SquadMemberId::ofSession(session.connection));
                break;
            }
        }
    }
}

// Credit the universal damage.
// Time O(items + T), space O(items + S).
void GameServer::creditUniversalDamage(Entity victim, Entity credited, double applied) {
    const auto* event = world_.tryGet<UniversalEvent>(victim);
    const auto* health = world_.tryGet<Health>(victim);
    if (event == nullptr || event->root != victim || health == nullptr || applied <= 0.0) return;
    SquadMemberId who = SquadMemberId::ofBot(credited);
    if (const Session* session = creditedSession(credited)) {
        if (session->userId.empty() || session->arena || session->eventKit || session->inTrial())
            return;
        who = SquadMemberId::ofSession(session->connection);
    } else if (!world_.has<PlayerTag>(credited)) {
        return;
    }
    const UniversalParticipant actor = universalParticipant(who);
    std::vector<UniversalParticipant> roster{actor};
    if (const Squad* squad = squads_.forMember(who)) roster = universalRoster(*squad);
    const double maxHealth = health->max;
    auto& ledger = world_.ensure<UniversalDamageLedger>(victim);
    recordUniversalDamage(ledger, actor, roster, applied, maxHealth);
}

// Get the universal recipients.
// Time O(recipients^2 + T), space O(recipients + S) (amortized).
std::vector<Entity> GameServer::universalRecipients(Entity corpse) {
    const auto* event = world_.tryGet<UniversalEvent>(corpse);
    if (event == nullptr || event->root != corpse) return {};
    auto* ledger = world_.tryGet<UniversalDamageLedger>(corpse);
    if (ledger == nullptr) return {};
    refreshUniversalParticipation(*ledger);
    std::vector<Entity> recipients;
    for (const auto& participant : selectUniversalRecipients(*ledger)) {
        if (participant.body != NULL_ENTITY &&
            std::find(recipients.begin(), recipients.end(), participant.body) == recipients.end()) {
            recipients.push_back(participant.body);
        }
    }
    return recipients;
}

} // namespace flix
