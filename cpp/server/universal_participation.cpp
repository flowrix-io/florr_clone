#include "server/game_server.h"

#include <algorithm>

#include "server/universal_loot.h"

namespace flix {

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
            if (!session.authenticated() || session.userId != participant.userId ||
                session.arena || session.eventKit || session.inTrial()) continue;
            participant = universalParticipant(SquadMemberId::ofSession(session.connection));
            break;
        }
    }
}

void GameServer::creditUniversalDamage(Entity victim, Entity credited, double applied) {
    const auto* event = world_.tryGet<UniversalEvent>(victim);
    const auto* health = world_.tryGet<Health>(victim);
    if (event == nullptr || event->root != victim || health == nullptr || applied <= 0.0) return;
    SquadMemberId who = SquadMemberId::ofBot(credited);
    if (const Session* session = creditedSession(credited)) {
        if (session->userId.empty() || session->arena || session->eventKit || session->inTrial()) return;
        who = SquadMemberId::ofSession(session->connection);
    } else if (!world_.has<PlayerTag>(credited)) {
        return;
    }
    const UniversalParticipant actor = universalParticipant(who);
    const double maxHealth = health->max;
    auto& ledger = world_.ensure<UniversalDamageLedger>(victim);
    recordUniversalDamage(ledger, actor, applied, maxHealth);
}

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
