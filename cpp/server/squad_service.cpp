// Squads in the world. The rules are server/squads.h. What lives here is
// everything those rules deliberately know nothing about: which body a member
// currently owns, what to call them, who to tell, and which biome they are in.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/game_server.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/components/replication.h"
#include "shared/game/constants.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "server/text.h"

namespace flix {

std::string GameServer::squadRefusal(SquadMemberId who, const std::string& whoLabel) {
    if (hasUniversalDamage(who)) {
        return whoLabel + " credited with damage to a Universal mob. Squads are unavailable "
                          "until the fight ends.";
    }
    const Session* session = who.bot() ? nullptr : sessionFor(who.connection);
    if (!session || !session->split()) return {};
    return whoLabel + " split in two. A split flower squads with itself until the splitter "
                      "comes off the bar.";
}

void GameServer::enforceUniversalSolo(SquadMemberId member) {
    const bool invited = squads_.decline(member);
    const auto departure = squads_.leave(member);
    if (!invited && !departure.wasMember) return;
    if (net::Connection* peer = squadConnection(member)) {
        sendSquadUpdate(*peer, nullptr);
        sendNotice(*peer, net::NoticeSeverity::Warning,
                   departure.wasMember
                       ? "You were removed from your squad for damaging a Universal mob. "
                         "You can squad up again when the fight ends."
                       : "Squad invite canceled. You can't squad up while you have damage "
                         "credited to a Universal mob.");
    }
    if (!departure.wasMember) return;
    tellSquadOfDeparture(departure, squadDisplayName(member));
    // Later hits and drops in this same tick must see the departure too.
    if (auto* badge = world_.tryGet<SquadBadge>(squadEntityOf(member))) badge->squad = 0;
    rebuildSquadIndex();
}

// Get the squad account name.
// Time O(bytes), space O(bytes).
std::string GameServer::squadAccountName(SquadMemberId member) {
    if (!member.bot()) {
        const Session* session = sessionFor(member.connection);
        return session != nullptr && !session->username.empty() ? session->username : "Unknown";
    }
    // A bot has no account. The reference reads its "username" off its
    // nameplate for exactly this listing, and `/squad-invite` matches on the
    // same string, so the two agree by construction.
    if (const PlayerAccount* account = world_.tryGet<PlayerAccount>(member.entity)) {
        return account->username;
    }
    return "Unknown";
}

// Get the squad display name.
// Time O(bytes), space O(bytes).
std::string GameServer::squadDisplayName(SquadMemberId member) {
    if (!member.bot()) {
        const Session* session = sessionFor(member.connection);
        if (session == nullptr) return "Unknown";
        return session->nameplate();
    }
    return squadAccountName(member);
}

// Get the squad entity.
// Time O(1), space O(1) (expected).
Entity GameServer::squadEntityOf(SquadMemberId member) const {
    if (member.bot()) {
        return world_.isAlive(member.entity) ? member.entity : NULL_ENTITY;
    }
    const auto it = sessions_.find(member.connection);
    if (it == sessions_.end() || !it->second.playing()) return NULL_ENTITY;
    return it->second.entity;
}

// Get the squad connection.
// Time O(connections), space O(1).
net::Connection* GameServer::squadConnection(SquadMemberId member) {
    return member.bot() ? nullptr : listener_.find(member.connection);
}

// Send the squad invite.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendSquadInvite(net::Connection& connection, const std::string& inviter) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::SquadInviteReceived));
    w.str(inviter);
    w.u32(static_cast<std::uint32_t>(kSquadInviteMillis));
    connection.send(w);
}

// Send the squad update.
// Time O(members + rows * bytes + frames), space O(bytes + members) (expected, amortized).
void GameServer::sendSquadUpdate(net::Connection& connection, const Squad* squad) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::SquadUpdate));
    if (squad == nullptr) {
        w.boolean(false);
        connection.send(w);
        return;
    }
    w.boolean(true);
    w.str(squad->id);
    w.boolean(squad->isPublic);

    // A ROW PER BODY, not per member. A splitter's owner is one member with
    // two flowers, and the party HUD is a list of bars over bodies -- a member
    // that showed only the half being steered would leave the other one, the
    // one you cannot see because you are not looking through it, with no
    // health bar anywhere on the screen.
    std::vector<std::pair<SquadMemberId, Entity>> rows;
    rows.reserve(squad->members.size() + 1);
    for (const SquadMemberId& member : squad->members) {
        rows.emplace_back(member, squadEntityOf(member));
        if (member.bot()) continue;
        const auto found = sessions_.find(member.connection);
        if (found != sessions_.end() && found->second.split()) {
            rows.emplace_back(member, found->second.splitOther);
        }
    }

    w.u8(static_cast<std::uint8_t>(rows.size()));
    for (const auto& row : rows) {
        w.str(squadAccountName(row.first));
        w.str(squadDisplayName(row.first));
        // The wire id, not the entity: it is what the client's own world is
        // keyed by, and it is 0 for a member with no body just now -- somebody
        // sitting on the title screen, or waiting on a death card.
        const NetId* id = row.second != NULL_ENTITY ? world_.tryGet<NetId>(row.second) : nullptr;
        w.u32(id != nullptr ? id->value : 0);
        std::uint8_t flags = 0;
        // The leader mark rides the member's OWN row, which is the first one
        // it has: a flower does not lead a squad twice for being two flowers.
        if (squad->leader == row.first && row.second == squadEntityOf(row.first)) flags |= 1u;
        if (row.first.bot()) flags |= 2u;
        w.u8(flags);
    }
    connection.send(w);
}

// Broadcast the squad update.
// Time O(members + T), space O(S).
void GameServer::broadcastSquadUpdate(const Squad& squad) {
    for (const SquadMemberId& member : squad.members) {
        if (net::Connection* peer = squadConnection(member)) sendSquadUpdate(*peer, &squad);
    }
}

// Send the squad system.
// Time O(members + T), space O(S) (including squadConnection() and sendChatTo()).
void GameServer::sendSquadSystem(const Squad& squad, const std::string& text) {
    // On the Squad channel rather than System, which is what tells a member
    // whether a line was said to the world or to the four of them. No author:
    // it is the server's notice, and the client colours it as the squad's.
    for (const SquadMemberId& member : squad.members) {
        if (net::Connection* peer = squadConnection(member)) {
            sendChatTo(*peer, net::ChatChannel::Squad, "", text);
        }
    }
}

// Resolve the squad target.
// Time O(bots * bytes + sessions * bytes), space O(bytes).
bool GameServer::resolveSquadTarget(const std::string& name, SquadMemberId& out) {
    if (Session* session = sessionForUser(name)) {
        out = squadIdOf(*session);
        return true;
    }
    // Then a bot, by nameplate: bots own no account, and inviting one is half
    // of what squads are for on a quiet server.
    const std::string key = lowerCase(trimmed(name));
    if (key.empty()) return false;
    for (const Bot& bot : bots_) {
        if (bot.entity == NULL_ENTITY || !world_.isAlive(bot.entity)) continue;
        if (lowerCase(bot.name) != key) continue;
        out = SquadMemberId::ofBot(bot.entity);
        return true;
    }
    return false;
}

// Update the depart squad.
// Time O(T), space O(S) (including leave() and sendSquadUpdate()).
void GameServer::departSquad(Session& session, net::Connection* connection,
                             const std::string& leaverName) {
    const SquadRoster::Departure departure = squads_.leave(squadIdOf(session));
    if (!departure.wasMember) return;
    if (connection != nullptr) sendSquadUpdate(*connection, nullptr);
    tellSquadOfDeparture(departure, leaverName);
}

// Update the tell squad of departure.
// Time O(bytes + T), space O(bytes + S).
void GameServer::tellSquadOfDeparture(const SquadRoster::Departure& departure,
                                      const std::string& leaverName) {
    Squad* remaining = squads_.find(departure.squadId);
    if (remaining == nullptr) return;
    // Promotion first, then the departure: that is the order the reference
    // emits them in, because the promotion happens inside its leaveSquad and
    // the "has left" line is said by the caller afterwards.
    // Nameplates are escaped wherever they land in a notice: the client reads
    // these lines as markup, and a nameplate is whatever its player typed.
    if (departure.promoted.valid()) {
        sendSquadSystem(*remaining, escapedMarkup(squadDisplayName(departure.promoted)) +
                                        " is now the squad leader.");
    }
    sendSquadSystem(*remaining, escapedMarkup(leaverName) + " has left the squad.");
    broadcastSquadUpdate(*remaining);
}

// Remove the bot from squad.
// Time O(T), space O(S) (including forMember() and squadDisplayName()).
void GameServer::removeBotFromSquad(Entity body) {
    const SquadMemberId member = SquadMemberId::ofBot(body);
    if (squads_.forMember(member) == nullptr) return;
    // Read while the body is still alive: a destroyed bot has no nameplate to
    // put in the line its squad is about to be sent.
    const std::string name = squadDisplayName(member);
    tellSquadOfDeparture(squads_.leave(member), name);
}

int GameServer::squadMemberLevel(SquadMemberId member) const {
    // Live progress can be ahead of the saved account, including on a different shard.
    if (const auto* live = world_.tryGet<PlayerProgress>(squadEntityOf(member))) {
        return live->level;
    }
    const auto it = sessions_.find(member.connection);
    if (it == sessions_.end()) return 0;
    const Session& session = it->second;
    if (shard_ && !session.lease) return session.remoteSquadLevel;
    if (session.elsewhere.slot && session.elsewhere.state.level > 0) {
        return session.elsewhere.state.level;
    }
    const double xp = viewRecord(session).totalXp;
    if (session.squadLevelXp != xp) {
        session.cachedSquadLevel = levelFromTotalXp(xp).level;
        session.squadLevelXp = xp;
    }
    return session.cachedSquadLevel;
}

SquadLevelRange GameServer::squadJoinRange(const Squad& squad) const {
    return squadLevelRange(squadMemberLevel(squad.leader));
}

// Check the current leader after promotions and level changes, before the
// reward index is built. Two teammates may be at opposite ends of the range.
void GameServer::enforceSquadLevelLimits() {
    std::vector<std::pair<SquadMemberId, SquadLevelRange>> leaving;
    for (const auto& entry : squads_.all()) {
        const Squad& squad = entry.second;
        if (squad.members.size() < 2) continue;
        const SquadLevelRange range = squadJoinRange(squad);
        for (const auto& member : squad.members) {
            if (member != squad.leader && !range.contains(squadMemberLevel(member))) {
                leaving.emplace_back(member, range);
            }
        }
    }
    // Leaving changes the roster, so finish walking it first.
    for (const auto& [member, range] : leaving) {
        if (member.bot()) {
            removeBotFromSquad(member.entity);
            continue;
        }
        Session* session = sessionFor(member.connection);
        if (!session) continue;
        auto* peer = squadConnection(member);
        departSquad(*session, peer, squadDisplayName(member));
        if (peer) {
            sendNotice(*peer, net::NoticeSeverity::Warning,
                       "You left the squad because your level is outside the leader's range of " +
                           range.label() + ".");
        }
    }
}

// Get the squad member biome.
// Time O(log fields + entries * bytes), space O(bytes) (expected).
std::string GameServer::squadMemberBiome(SquadMemberId member) const {
    if (member.bot()) return biomeOfEntity(member.entity);
    const auto it = sessions_.find(member.connection);
    if (it == sessions_.end()) return {};
    const Session& session = it->second;
    // A live body first, corpse included: a player on a death card is still
    // standing where they fell, and their squad is still the one there.
    if (session.entity != NULL_ENTITY && world_.isAlive(session.entity)) {
        const std::string biome = biomeOfEntity(session.entity);
        if (!biome.empty()) return biome;
    }
    // On another server of a sharded game, which said where.
    if (!session.elsewhereBiome.empty()) return session.elsewhereBiome;
    // Nobody home: where their spawn choice is about to put them, which is
    // what the squad will have to live with the moment they press play.
    //
    // Only a choice they actually MADE, though. spawnRealmFor() answers the
    // overworld for a session that has picked nothing -- that is the door the
    // picker opens on, not a place the player has said they are going -- and
    // taking it at its word made every lobby a garden lobby: a flower in the
    // desert could invite nobody who was not already standing in the world,
    // while one in the garden could invite everybody, because everybody with
    // no body was "in the garden". Unknown is unknown, and unknown is no
    // objection; the arrival is caught by enforceSquadBiome when they press
    // play.
    if (session.spawnChoice.empty()) return {};
    return biomeOfRealm(spawnRealmFor(session));
}

// Get the squad biome.
// Time O(members * bytes + T), space O(bytes + S).
std::string GameServer::squadBiome(const Squad& squad) const {
    // A member with a BODY first, the leader's if they have one: where the
    // squad actually is beats where somebody sitting on the title screen has
    // said they intend to go. Without that order a leader who backed out to
    // the picker and clicked a different door would redefine the squad's
    // biome from the menu and lock out the members still playing in it.
    const std::string leaders = biomeOfEntity(squadEntityOf(squad.leader));
    if (!leaders.empty()) return leaders;
    for (const SquadMemberId& member : squad.members) {
        const std::string biome = biomeOfEntity(squadEntityOf(member));
        if (!biome.empty()) return biome;
    }
    // Nobody is in the world: fall back to what they have chosen, so a party
    // formed on the title screen still cannot form across two doors.
    for (const SquadMemberId& member : squad.members) {
        const std::string biome = squadMemberBiome(member);
        if (!biome.empty()) return biome;
    }
    return {};
}

// Bulk searches only need the verdict. Format a refusal for direct requests.
bool GameServer::squadAccepts(const Squad& squad, SquadMemberId who, std::string* refusal,
                              const std::string& whoLabel) const {
    const std::string theirs = squadMemberBiome(who);
    const std::string ours = squadBiome(squad);
    // An unpicked spawn door does not yet constrain the biome.
    if (!theirs.empty() && !ours.empty() && theirs != ours) {
        if (refusal) {
            *refusal = whoLabel + " in " + biomeLabel(theirs) + ", and the squad is in " +
                       biomeLabel(ours) + ". A squad cannot span biomes.";
        }
        return false;
    }
    const int level = squadMemberLevel(who);
    const SquadLevelRange range = squadJoinRange(squad);
    if (range.contains(level)) return true;
    if (refusal) {
        *refusal = whoLabel + " level " + std::to_string(level) +
                   ". This squad can accept levels " + range.label() + ".";
    }
    return false;
}

std::vector<const Squad*> GameServer::publicSquadsFor(SquadMemberId who) const {
    auto open = squads_.publicSquads();
    open.erase(std::remove_if(open.begin(), open.end(), [&](const Squad* squad) {
        return !squadAccepts(*squad, who);
    }), open.end());
    return open;
}

// Enforce the squad biome.
// Time O(members * bytes + T), space O(bytes + S).
void GameServer::enforceSquadBiome(SquadMemberId member) {
    Squad* squad = squads_.forMember(member);
    if (squad == nullptr) return;
    // Against the REST of the squad, not against squadBiome(): a leader who
    // walked out would otherwise redefine the squad's biome and throw
    // everybody else out of their own party instead of leaving it themselves.
    // BODIES only, on both sides. A member with no body has not gone
    // anywhere: they are on the title screen or on a death card, their door
    // is an intention rather than a place, and throwing somebody out of a
    // squad because a squadmate is browsing the picker is a bug the join-time
    // checks would never make.
    const std::string theirs = biomeOfEntity(squadEntityOf(member));
    if (theirs.empty()) return;
    std::string elsewhere;
    for (const SquadMemberId& other : squad->members) {
        if (other == member) continue;
        const std::string biome = biomeOfEntity(squadEntityOf(other));
        if (biome.empty()) continue;
        if (biome == theirs) return; // somebody is still here: this is not the one who left
        if (elsewhere.empty()) elsewhere = biome;
    }
    // Read before the departure: leaving can disband the squad outright, and
    // the line telling somebody what they just left cannot be read off it
    // afterwards.
    if (elsewhere.empty()) return;

    const std::string name = squadDisplayName(member);
    if (member.bot()) {
        removeBotFromSquad(member.entity);
        return;
    }
    Session* session = sessionFor(member.connection);
    if (session == nullptr) return;
    net::Connection* connection = listener_.find(member.connection);
    departSquad(*session, connection, name);
    if (connection != nullptr) {
        sendNotice(*connection, net::NoticeSeverity::Warning,
                   "You left your squad by leaving " + biomeLabel(elsewhere) +
                       ". A squad cannot span biomes.");
    }
}

// Rebuild the lookup from bodies to squads.
// Time O(sessions + squads + members + T), space O(members + splits + S).
void GameServer::rebuildSquadIndex() {
    squadIndex_.clear();
    for (const auto& entry : squads_.all()) {
        std::vector<SquadBody> bodies;
        for (const SquadMemberId& member : entry.second.members) {
            Entity body = squadEntityOf(member);
            // BETWEEN LIVES is still in the squad. A member who died to the
            // boss and is on the title screen, or loading back in, when it
            // falls is filed by the body they last played -- the one their
            // damage is still credited to (Session::lastBody) -- so the squad
            // still shares, and their share is reserved for their connection
            // (LootSystem::ownerOfGoneBody). Skipping them broke the squad up
            // at the worst moment: the survivor was paid alone and the dead
            // member's drops went to a body nobody could ever claim them as.
            if (body == NULL_ENTITY && !member.bot()) {
                const auto found = sessions_.find(member.connection);
                if (found != sessions_.end()) {
                    const Session& session = found->second;
                    if (session.lastBody != NULL_ENTITY && !session.userId.empty() &&
                        session.lastBodyUserId == session.userId) {
                        bodies.push_back(SquadBody{session.lastBody, member.connection, true});
                    }
                }
                continue;
            }
            if (body == NULL_ENTITY) continue;
            // A split member brings BOTH its flowers. They are one person --
            // contenderSize() in loot_eligibility.h counts them as one and
            // pays them one share -- and filing only the steered one would
            // leave the parked half ranking against its own owner as a
            // stranger, competing for the slots the corpse has.
            if (!member.bot()) {
                const auto found = sessions_.find(member.connection);
                if (found != sessions_.end() && found->second.split()) {
                    const PlayerAccount* other = world_.tryGet<PlayerAccount>(found->second.splitOther);
                    bodies.push_back(
                        SquadBody{found->second.splitOther, other != nullptr ? other->connection : 0});
                }
            }
            // BOTS INCLUDED. A bot is a member like any other here: its
            // damage pools into the squad's score and it counts in the
            // average, so a player squadded with bots is paid for what the
            // squad killed. What a bot does NOT get is a free share -- it
            // owns no account, so SquadBody::banks() is false and
            // loot_eligibility.h hands it nothing it did not earn. Leaving
            // bots out of the index entirely was worse in both directions:
            // it made a human-plus-bots squad rank as a solo player, which
            // on a quiet server is every squad there is.
            const PlayerAccount* account = world_.tryGet<PlayerAccount>(body);
            bodies.push_back(SquadBody{body, account != nullptr ? account->connection : 0});
        }
        // One body in the world is not a pool: leaving it out keeps the
        // ordinary case -- a squad whose other members are on the title screen
        // -- ranking exactly as a solo player does.
        if (bodies.size() < 2) continue;
        const std::size_t group = squadIndex_.groups.size();
        for (const SquadBody& member : bodies)
            squadIndex_.group[member.body] = group;
        squadIndex_.groups.push_back(std::move(bodies));
    }
    // A splitter's two bodies still earn one share when Universal damage
    // removes their private squad. Never give one account two reward slots.
    for (const auto& [id, session] : sessions_) {
        if (!session.split() || !session.playing() || squadIndex_.membersOf(session.entity)) continue;
        const auto group = squadIndex_.groups.size();
        squadIndex_.group[session.entity] = squadIndex_.group[session.splitOther] = group;
        squadIndex_.groups.push_back({{session.entity, id}, {session.splitOther, id}});
    }
}

// Get the squad or create.
// Time O(T), space O(S) (including forMember() and create()).
Squad* GameServer::squadOrCreate(Session& session, net::Connection& connection) {
    const SquadMemberId me = squadIdOf(session);
    if (Squad* existing = squads_.forMember(me)) return existing;
    Squad* squad = squads_.create(me, false, rng_);
    // A squad made this way is announced nowhere else, so the client that
    // caused it would otherwise not know it exists.
    if (squad != nullptr) sendSquadUpdate(connection, squad);
    return squad;
}

// Collect the squad bodies.
// Time O(squads * members), space O(members) (amortized).
void GameServer::collectSquadBodies(const Session& session, std::vector<Entity>& out) {
    out.clear();
    // A split flower's own other half, first and whatever else is true: it is
    // the one body on the map this client must never lose sight of, because
    // switching to it is one click away and a half that had scrolled off the
    // viewport would be switched into blind.
    if (session.split()) out.push_back(session.splitOther);
    const SquadMemberId me = squadIdOf(session);
    const Squad* squad = squads_.forMember(me);
    if (squad == nullptr) return;
    for (const SquadMemberId& member : squad->members) {
        if (member == me) continue;
        const Entity body = squadEntityOf(member);
        if (body != NULL_ENTITY) out.push_back(body);
    }
}

} // namespace flix
