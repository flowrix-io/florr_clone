// Buying and refunding talent tiers, on whichever track -- the
// account's or the maze's -- the flower is playing.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/game_server.h"

#include "shared/game/config.h"
#include "shared/game/skills.h"

namespace flix {

// Handle the request for a skill upgrade.
// Time O(bytes + T), space O(bytes + S).
void GameServer::handleUpgradeSkill(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::uint8_t rawSkill = reader.u8();
    const int tier = reader.u8();
    if (!reader.ok() || !session.authenticated()) return;
    if (rawSkill >= kSkillCount) return;

    const SkillId id = static_cast<SkillId>(rawSkill);
    PlayerRecord& record = liveRecord(session);
    if (session.playingIn(Realm::Arena)) {
        sendNotice(connection, net::NoticeSeverity::Warning, "Talents are disabled in the arena.");
        return;
    }
    if (session.playingIn(kCustomRealm)) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "Talents are disabled in the Custom mode.");
        return;
    }
    // The maze buys from its own tree with its own points.
    const bool maze = session.playingIn(Realm::Maze);
    SkillSet& skills = maze ? record.mazeSkills : record.skills;
    const int points = maze ? record.mazeTalentPoints() : record.talentPoints();
    // Prestige opens the prestige biomes, which the maze track never visits:
    // bought there it would be points spent on nothing.
    if (maze && id == SkillId::Prestige) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "Prestige cannot be bought on the maze's tree.");
        return;
    }

    // Tiers are bought one at a time, in order. Accepting an arbitrary target
    // would let a client skip the tiers below it and pay for one of them.
    if (tier < 0 || tier >= skillTierCount(id) || tier != skills.level(id) + 1) {
        sendNotice(connection, net::NoticeSeverity::Warning, "Talents are bought in order.");
        return;
    }
    if (!skills.prerequisiteMet(id)) {
        const SkillFork& fork = *skillFork(id);
        sendNotice(connection, net::NoticeSeverity::Warning,
                   std::string(skillTierLabel(id, tier)) + " needs " + rarityLabel(fork.requirement) +
                       " " + kSkillLabels[static_cast<std::size_t>(fork.parent)] + ".");
        return;
    }

    const int cost = skillTierCost(id, tier);
    if (points < cost) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "Not enough talent points (need " + std::to_string(cost) + ").");
        return;
    }

    skills.set(id, tier);
    recordEdited(session, connection);
}

// Refund a talent or reset the whole tree.
// Time O(T), space O(S) (including sendNotice() and leaveWorld()).
void GameServer::handleRefundSkills(Session& session, net::Connection& connection,
                                    std::optional<SkillStep> from) {
    if (!session.authenticated()) return;
    if (session.playingIn(Realm::Arena)) {
        sendNotice(connection, net::NoticeSeverity::Warning, "Talents are disabled in the arena.");
        return;
    }
    if (session.playingIn(kCustomRealm)) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "Talents are disabled in the Custom mode.");
        return;
    }
    const bool maze = session.playingIn(Realm::Maze);
    // A full reset installs an empty tree. Validate a partial refund on a
    // copy so a stale request never dirties the account's journal.
    SkillSet next;
    if (from) {
        const PlayerRecord& record = viewRecord(session);
        next = maze ? record.mazeSkills : record.skills;
        if (!refundSkill(next, from->id, from->tier)) return;
    }
    if (maze)
        liveRecord(session).mazeSkills = next;
    else
        liveRecord(session).skills = next;

    // Neither half of a split flower can stay in a prestige biome after
    // losing Prestige. An unrelated refund leaves its current world alone.
    bool leftWorld = false;
    if (!maze && !session.eventKit && (!from || from->id == SkillId::Prestige)) {
        session.prestige = false;
        if (session.playing()) {
            for (const Entity body : bodiesOf(session)) {
                if (body == NULL_ENTITY || !world_.isAlive(body)) continue;
                const Transform* at = world_.tryGet<Transform>(body);
                if (at == nullptr || !worldMaps_.isPrestige(at->realm)) continue;
                leaveWorld(session);
                ByteWriter w;
                w.u8(static_cast<std::uint8_t>(net::ServerMessage::LeftWorld));
                connection.send(w);
                leftWorld = true;
                break;
            }
        }
    }
    recordEdited(session, connection);
    if (leftWorld) {
        sendNotice(connection, net::NoticeSeverity::Info,
                   from ? "Prestige refunded. You are back on the title screen."
                        : "Talents reset; every point refunded. Without Prestige you are back "
                          "on the title screen.");
    } else if (!from) {
        sendNotice(connection, net::NoticeSeverity::Info, "Talents reset; every point refunded.");
    }
}

} // namespace flix
