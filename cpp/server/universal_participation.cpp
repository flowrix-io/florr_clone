// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/game_server.h"
#include "shared/ecs/components/universal.h"

#include <algorithm>

#include "server/universal_loot.h"

namespace flix {

namespace {

// Time O(idBytes), space O(idBytes).
UniversalParticipant universalParticipant(const Session& session) {
    Entity body = session.playing() ? session.entity : NULL_ENTITY;
    if (body == NULL_ENTITY && session.lastBodyUserId == session.userId) {
        body = session.lastBody;
    }
    return {session.userId, body, session.connection};
}

} // namespace

// Time O(members * sessions * idBytes), space O(idBytes).
void GameServer::refreshUniversalParticipation(UniversalDamageLedger& ledger) {
    // A death, respawn, splitter swap or reconnect changes bodies, never the
    // account that earned the share. Do not pay the old socket's next login.
    for (auto& member : ledger.members) {
        auto& participant = member.participant;
        if (participant.userId.rfind("bot:", 0) == 0) continue;
        participant.owner = 0;
        participant.body = NULL_ENTITY;
        for (const auto& entry : sessions_) {
            const Session& session = entry.second;
            if (!session.authenticated() || session.userId != participant.userId || session.arena ||
                session.eventKit || session.inTrial())
                continue;
            participant = universalParticipant(session);
            break;
        }
    }
}

// Time O((sessions + members) * idBytes), space O(idBytes) (amortized).
void GameServer::creditUniversalDamage(Entity victim, Entity credited, double applied) {
    const auto* event = world_.tryGet<UniversalEvent>(victim);
    const auto* health = world_.tryGet<Health>(victim);
    if (event == nullptr || event->root != victim || health == nullptr || applied <= 0.0) return;
    UniversalParticipant actor;
    if (const Session* session = creditedSession(credited)) {
        if (session->userId.empty() || session->arena || session->eventKit || session->inTrial())
            return;
        actor = universalParticipant(*session);
    } else if (world_.has<PlayerTag>(credited)) {
        actor = {"bot:" + std::to_string(credited), credited, 0};
    } else {
        return;
    }
    const double maxHealth = health->max;
    auto& ledger = world_.ensure<UniversalDamageLedger>(victim);
    recordUniversalDamage(ledger, actor, applied, maxHealth);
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
