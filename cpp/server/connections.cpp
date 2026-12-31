// The connection layer: sessions coming and going, the handshake, and the one
// switch that bills every client message and hands it to its handler.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "server/cluster/linking.h"
#include "server/loot_eligibility.h"
#include "server/routine_log_policy.h"
#include "server/text.h"
#include "server/universal_loot.h"
#include "shared/ecs/components/drop.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"
#include "shared/game/config.h"
#include "shared/net/websocket.h"

namespace flix {

// Find the session.
// Time O(1), space O(1) (expected).
Session* GameServer::sessionFor(net::ConnectionId id) {
    auto it = sessions_.find(id);
    return it == sessions_.end() ? nullptr : &it->second;
}

// Get the session for entity.
// Time O(sessions), space O(1).
Session* GameServer::sessionForEntity(Entity e) {
    for (auto& entry : sessions_) {
        // EITHER half. A splitter's parked body is still this person's -- a
        // drop it walks over, a kill its ring lands and a pad it is standing
        // on all belong to the same account -- and a lookup that only knew
        // about the steered one would credit them to nobody.
        if (entry.second.owns(e)) return &entry.second;
    }
    return nullptr;
}

// Get the credited session.
// Time O(sessions * bytes), space O(1).
Session* GameServer::creditedSession(Entity body) {
    if (Session* session = sessionForEntity(body)) return session;
    if (body == NULL_ENTITY) return nullptr;
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        // The account the body played for, still signed in on this socket.
        if (session.lastBody == body && !session.userId.empty() &&
            session.lastBodyUserId == session.userId) {
            return &session;
        }
    }
    return nullptr;
}

// Get the session for user.
// Time O(sessions * bytes), space O(bytes).
Session* GameServer::sessionForUser(const std::string& username) {
    const std::string key = lowerCase(username);
    if (key.empty()) return nullptr;
    for (auto& [id, session] : sessions_) {
        if (session.authenticated() && lowerCase(session.username) == key) return &session;
    }
    return nullptr;
}

// Get the connection for user.
// Time O(sessions * bytes + connections), space O(bytes).
net::Connection* GameServer::connectionForUser(const std::string& username) {
    const Session* session = sessionForUser(username);
    return session ? listener_.find(session->connection) : nullptr;
}

// Handle a new connection.
// Time O(bytes + T), space O(bytes + S) (including doorTakes() and clientAddress()).
void GameServer::onConnect(net::Connection& connection) {
    // Another server, at this port for the link between them: only a server
    // on its own, with a key, waiting to be joined, has anything to say to
    // one (a gateway's port takes them in gwDoorOpened). Not a session.
    if (connection.path() == net::ws::kLinkPath) {
        if (!gateway_ && !shard_)
            doorTakes(connection);
        else
            connection.closeGracefully();
        return;
    }
    // A gateway checking a domain that leads here, to a server that is none of
    // its: nothing to answer.
    if (connection.path() == net::ws::kReachPath) {
        connection.closeGracefully();
        return;
    }
    Session session;
    session.connection = connection.id();
    session.connectedAtMillis = monotonicMillis();
    session.clientAddress = clientAddress(connection.peer(), connection.forwarded());
    sessions_[connection.id()] = std::move(session);
    views_[connection.id()] = ClientView{};
}

namespace {

/// "8.3s", "4m 12s", "2h 03m": short enough for a log line, exact enough to
/// tell a socket that never got going from one that ran for an hour.
/// Format the span text.
/// Time O(bytes), space O(bytes).
std::string spanText(double millis) {
    const double seconds = std::max(0.0, millis / 1000.0);
    char text[32];
    if (seconds < 60.0) {
        std::snprintf(text, sizeof text, "%.1fs", seconds);
    } else if (seconds < 3600.0) {
        const int whole = static_cast<int>(seconds);
        std::snprintf(text, sizeof text, "%dm %02ds", whole / 60, whole % 60);
    } else {
        const int minutes = static_cast<int>(seconds / 60.0);
        std::snprintf(text, sizeof text, "%dh %02dm", minutes / 60, minutes % 60);
    }
    return text;
}

// Prepare the text.
// Time O(1), space O(1).
const char* stageText(const Session& session) {
    if (session.playing()) return "playing";
    if (session.authenticated()) return "signed in";
    return session.stage == SessionStage::Greeting ? "before its hello" : "not signed in";
}

} // namespace

// Log the disconnect.
// Time O(bytes + items), space O(bytes) (expected).
void GameServer::logDisconnect(const net::Connection& connection, const std::string& reason) const {
    const auto found = sessions_.find(connection.id());
    // The links between servers (/link, /reach) have no session and are
    // reported by the cluster code that owns them.
    if (found == sessions_.end()) return;
    const Session& session = found->second;
    if (!shouldLogRoutineActivity(session.username)) return;
    const double now = monotonicMillis();
    const std::string heard =
        session.lastHeardMillis > 0 ? spanText(now - session.lastHeardMillis) + " ago" : "never";
    // Why it closed, in the words of whichever layer saw it first: the
    // transport's own caps ("outbound backlog exceeded", "close timed out",
    // "closed by server"), or the socket's -- a close frame's code, a socket
    // error code, or a connection that ended with no close frame at all.
    std::printf("[disconnect] %s (connection %u, %s) after %s, last heard from %s, "
                "%zu KB queued: %s\n",
                session.username.empty() ? "-" : session.username.c_str(),
                static_cast<unsigned>(connection.id()), stageText(session),
                spanText(now - session.connectedAtMillis).c_str(), heard.c_str(),
                connection.backlogBytes() / 1024, reason.empty() ? "no reason given" : reason.c_str());
    std::fflush(stdout);
}

// Clean up after a disconnect.
// Time O(log items + T), space O(S).
void GameServer::onDisconnect(net::Connection& connection, const std::string& reason) {
    if (door_ && door_->diallers.erase(connection.id()) != 0) return;
    logDisconnect(connection, reason);
    // This server is done with the client: so is its socket, wherever it is.
    if (shard_) shClientClosed(connection.id());
    if (gateway_) gwClientClosed(connection.id());
    // A player out in the world is held for a moment rather than taken out:
    // a refresh or a blip should not cost them their place or their damage.
    if (parkSession(connection.id())) return;
    endSession(connection.id());
}

// Park the session.
// Time O(bytes + T), space O(S) (expected).
bool GameServer::parkSession(net::ConnectionId id) {
    Session* session = sessionFor(id);
    if (session == nullptr || session->parkedUntilMillis > 0) return false;
    if (!(config_.reconnectGraceMillis > 0)) return false;
    // One server, one body, an ordinary map: everything else has state on
    // other servers, a chamber or a ring that a held flower would tangle.
    if (shard_ || gateway_ || door_) return false;
    if (!session->playing() || session->split() || session->inTrial()) return false;
    if (isDiscRealm(session->realm) || session->arena || session->eventKit ||
        session->adminArenaAdmitted) {
        return false;
    }
    if (session->controlling != 0 || session->controlledBy != 0) return false;
    const Health* health = world_.tryGet<Health>(session->entity);
    if (health == nullptr || !health->alive()) return false;

    // What a disconnect would do now that does not touch the body: the squad
    // is keyed by connection and the grant is for one connection's life.
    departSquad(*session, nullptr, squadDisplayName(squadIdOf(*session)));
    revokeTempAdmin(id);
    // Standing still, petals at rest: nobody is steering it.
    if (PlayerInput* input = world_.tryGet<PlayerInput>(session->entity)) {
        input->current = net::InputFrame{};
    }
    views_.erase(id);
    heldPickupCues_.erase(id);
    // The tick clock, not the wall: a test runs the server on a synthetic one.
    session->parkedUntilMillis = clockMillis_ + config_.reconnectGraceMillis;
    if (shouldLogRoutineActivity(session->username)) {
        std::printf("[SESSION] %s dropped; holding their flower %.0f s for a reconnect\n",
                    session->username.c_str(), config_.reconnectGraceMillis / 1000.0);
        std::fflush(stdout);
    }
    return true;
}

// Remove the parked sessions.
// Time O(sessions + items + T), space O(sessions + S) (including endSession()).
void GameServer::reapParkedSessions() {
    const double now = clockMillis_;
    std::vector<net::ConnectionId> done;
    for (const auto& [id, session] : sessions_) {
        if (session.parkedUntilMillis <= 0) continue;
        const Health* health =
            world_.isAlive(session.entity) ? world_.tryGet<Health>(session.entity) : nullptr;
        if (now >= session.parkedUntilMillis || health == nullptr || !health->alive()) {
            done.push_back(id);
        }
    }
    for (const net::ConnectionId id : done)
        endSession(id);
}

// Adopt the parked session.
// Time O(sessions * bytes + drops + T), space O(bytes + S) (expected).
void GameServer::adoptParkedSession(Session& session, net::Connection& connection) {
    if (session.userId.empty() || session.playing()) return;
    auto held = sessions_.end();
    for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
        if (it->first != session.connection && it->second.parkedUntilMillis > 0 &&
            it->second.userId == session.userId) {
            held = it;
            break;
        }
    }
    if (held == sessions_.end()) return;
    const net::ConnectionId oldId = held->first;
    const Health* health =
        world_.isAlive(held->second.entity) ? world_.tryGet<Health>(held->second.entity) : nullptr;
    if (health == nullptr || !health->alive()) {
        endSession(oldId);
        return;
    }

    // The held session is the game -- the body, where it spawned, its damage
    // board, its kit -- and the fresh one is the CLIENT: the socket, the
    // token it signed in with, what that client has been told and the
    // budgets it is spending. Everything per-client is taken from the fresh
    // session; everything else carries over.
    Session fresh = std::move(session);
    Session taken = std::move(held->second);
    sessions_.erase(oldId);
    taken.parkedUntilMillis = 0;
    taken.connection = fresh.connection;
    taken.connectedAtMillis = fresh.connectedAtMillis;
    taken.lastHeardMillis = fresh.lastHeardMillis;
    taken.clientAddress = fresh.clientAddress;
    taken.username = fresh.username;
    taken.token = fresh.token;
    taken.admin = fresh.admin;
    taken.adminTier = fresh.adminTier;
    taken.adminDbUnlockedFor = fresh.adminDbUnlockedFor;
    taken.controlling = 0;
    taken.controlledBy = 0;
    taken.boardNextSendMillis = 0;
    taken.boardShown = false;
    taken.boardWanted = fresh.boardWanted;
    taken.boardSuper = fresh.boardSuper;
    taken.profileRevision = fresh.profileRevision;
    taken.nextProfileCheckMillis = fresh.nextProfileCheckMillis;
    taken.stacksDue = std::move(fresh.stacksDue);
    taken.killsDue = std::move(fresh.killsDue);
    taken.profileDue = fresh.profileDue;
    taken.profileShadow = std::move(fresh.profileShadow);
    taken.adminToolsRevision = fresh.adminToolsRevision;
    taken.lastInputSequence = 0;
    taken.cursorDragged = NULL_ENTITY;
    taken.cursorButtons = 0;
    taken.deathReported = false;
    taken.loginAttemptsAllowed = fresh.loginAttemptsAllowed;
    taken.chatAllowance = fresh.chatAllowance;
    taken.receivedChat = std::move(fresh.receivedChat);
    taken.nextChatMillis = fresh.nextChatMillis;
    taken.commandAllowance = fresh.commandAllowance;
    taken.inputAllowance = fresh.inputAllowance;
    taken.inventoryAllowance = fresh.inventoryAllowance;
    taken.requestAllowance = fresh.requestAllowance;
    taken.lastRefillMillis = fresh.lastRefillMillis;
    taken.profileViewNextMillis = fresh.profileViewNextMillis;
    taken.guildMapIds = std::move(fresh.guildMapIds);
    taken.stage = SessionStage::Playing;
    session = std::move(taken);

    // The few things in the world that name the old socket rather than the
    // body: the account tag the body wears and the claims on loot lying out.
    const net::ConnectionId newId = session.connection;
    if (PlayerAccount* account = world_.tryGet<PlayerAccount>(session.entity)) {
        account->connection = newId;
    }
    Query<DropItem> drops{world_};
    // Process each drop.
    // Callback time O(loot), space O(1).
    drops.each([&](Entity, DropItem& drop) {
        for (LootClaim& claim : drop.eligible) {
            if (claim.owner == oldId) claim.owner = newId;
        }
        for (LootClaim& claim : drop.pickedUpBy) {
            if (claim.owner == oldId) claim.owner = newId;
        }
    });

    if (shouldLogRoutineActivity(session.username)) {
        std::printf("[SESSION] %s reconnected within the grace period; back in their flower\n",
                    session.username.c_str());
        std::fflush(stdout);
    }
    views_[newId].reset();
    welcomeIntoWorld(session, connection);
}

// End the session.
// Time O(T), space O(S) (including departSquad() and squadDisplayName()).
void GameServer::endSession(net::ConnectionId id) {
    if (Session* session = sessionFor(id)) {
        // Before the body is destroyed, so the line the squad is told still
        // knows what this flower was called.
        departSquad(*session, nullptr, squadDisplayName(squadIdOf(*session)));
        // Still standing when the player went: the next join puts them back.
        rememberLogoutSpot(*session);
        // The session is erased below: its body goes first.
        dropBody(*session);
        if (shard_ && session->lease != 0) shReturnLease(*session, nullptr);
        if (gateway_) gwRelease(*session);
    }
    revokeTempAdmin(id);
    sessions_.erase(id);
    views_.erase(id);
    heldPickupCues_.erase(id);
}

// Remove the sessions without sockets.
// Time O(sessions + items * bytes + T), space O(sessions + S) (expected, amortized).
void GameServer::reapSessionsWithoutSockets() {
    // Collected first: endSession erases from sessions_, and it tells the
    // squad, which reads other sessions, so nothing may be ended mid-walk.
    std::vector<net::ConnectionId> orphaned;
    for (const auto& entry : sessions_) {
        // A held session has no socket on purpose; reapParkedSessions owns it.
        if (entry.second.parkedUntilMillis > 0) continue;
        if (listener_.find(entry.first) == nullptr) orphaned.push_back(entry.first);
    }
    for (const net::ConnectionId id : orphaned) {
        const Session& session = sessions_.at(id);
        if (shouldLogRoutineActivity(session.username)) {
            std::printf(
                "[SESSION] connection %u closed without a disconnect; ending its session (%s%s)\n",
                static_cast<unsigned>(id),
                session.username.empty() ? "not signed in" : session.username.c_str(),
                session.entity != NULL_ENTITY ? ", in the world" : "");
        }
        std::fflush(stdout);
        endSession(id);
    }
}

// Remove the ungreeted.
// Time O(sessions * connections), space O(1).
void GameServer::reapUngreeted() {
    // Generous: the shipping client's Hello is its first frame, sent from the
    // transport's own connect callback, so only a socket that means to say
    // nothing is still here after this.
    constexpr double kGreetingMillis = 15000.0;
    const double now = monotonicMillis();
    for (const auto& [id, session] : sessions_) {
        if (session.stage != SessionStage::Greeting) continue;
        if (now - session.connectedAtMillis < kGreetingMillis) continue;
        if (net::Connection* connection = listener_.find(id)) connection->closeGracefully();
    }
}

// Process an incoming message.
// Time O(log items + bytes + T), space O(bytes + S).
void GameServer::onMessage(net::Connection& connection, ByteReader& reader) {
    // A server dialling to join this one: not a session.
    if (door_ && door_->diallers.count(connection.id()) != 0) {
        doorMessage(connection, reader);
        return;
    }
    Session* session = sessionFor(connection.id());
    if (!session) return;
    session->lastHeardMillis = monotonicMillis();

    const auto id = static_cast<net::ClientMessage>(reader.u8());

    // Nothing but the handshake is accepted until the protocol has been agreed.
    // A client that skips it cannot reach any game logic at all.
    if (session->stage == SessionStage::Greeting && id != net::ClientMessage::Hello) {
        connection.closeGracefully();
        return;
    }

    // In a sharded game most of what a playing client asks for is asked of the
    // server its flower is on, whose bill it is.
    if (gateway_ && gwRoute(*session, connection, id, reader)) return;

    // Bill before dispatch, including invalid requests. These handlers can
    // reapply a whole ring, scan the bag and send a full Profile; without a
    // shared ceiling a modified client can do that once per packet, and
    // alternate message types to evade a per-handler limit. Excess requests
    // have no side effects and produce no reply to amplify the flood.
    switch (id) {
        case net::ClientMessage::AdminTools:
        case net::ClientMessage::SetLoadout:
        case net::ClientMessage::SwapLoadout:
        case net::ClientMessage::SwapLoadoutRows:
        case net::ClientMessage::SaveLoadoutPreset:
        case net::ClientMessage::LoadLoadoutPreset:
        case net::ClientMessage::Craft:
        case net::ClientMessage::OracleCraft:
        case net::ClientMessage::Trade:
        case net::ClientMessage::TitanForge:
        case net::ClientMessage::Assemble:
        case net::ClientMessage::Absorb:
        case net::ClientMessage::BuyPetal:
        case net::ClientMessage::RollKillCoins:
        case net::ClientMessage::ClaimTrialReward:
        case net::ClientMessage::ClaimAchievement:
        case net::ClientMessage::UpgradeSkill:
        case net::ClientMessage::RefundSkill:
        case net::ClientMessage::ResetSkills:
        case net::ClientMessage::RedeemCode:
            if (!session->authenticated() || !spend(session->inventoryAllowance)) return;
            break;
        // The same rule for everything else that is dear to answer. Not
        // gated on sign-in here: the leaderboard and the feed are read from
        // the title screen, and each handler below checks its own standing.
        case net::ClientMessage::JoinGame:
        case net::ClientMessage::LeaveGame:
        case net::ClientMessage::Respawn:
        case net::ClientMessage::EquipSkin:
        case net::ClientMessage::DeleteSkin:
        case net::ClientMessage::DeleteChat:
        case net::ClientMessage::VoteSkin:
        case net::ClientMessage::FavoriteSkin:
        case net::ClientMessage::RequestLeaderboard:
        case net::ClientMessage::RequestWeeklyBoard:
        case net::ClientMessage::RequestNotifications:
        case net::ClientMessage::GuildCreate:
        case net::ClientMessage::GuildEdit:
        case net::ClientMessage::GuildInvite:
        case net::ClientMessage::GuildAccept:
        case net::ClientMessage::GuildDecline:
        case net::ClientMessage::GuildKick:
        case net::ClientMessage::GuildLeave:
        case net::ClientMessage::GuildSquadAll:
        case net::ClientMessage::GuildInviteToSquad:
        case net::ClientMessage::StartTrialChamber:
        case net::ClientMessage::GuildSetOfficer:
        case net::ClientMessage::SetProfileHidden:
        case net::ClientMessage::SetProfileShowsBuilds:
        case net::ClientMessage::Checkpoint:
        case net::ClientMessage::RequestDiscoveredAreas:
        case net::ClientMessage::RequestAchievements:
        case net::ClientMessage::SetNameStyle:
            if (!spend(session->requestAllowance)) return;
            break;
        // PublishSkin and EditSkin are billed too, but by their handler, which
        // says so: a player retrying a refused design should hear why nothing
        // happened. So are BrowseSkins and FetchSkins, whose handlers answer a
        // refusal so that the client knows to ask again.
        default:
            break;
    }

    if (session->eventKit || session->elsewhere.state.eventKit) {
        switch (id) {
            case net::ClientMessage::Craft:
            case net::ClientMessage::OracleCraft:
            case net::ClientMessage::Trade:
            case net::ClientMessage::TitanForge:
            case net::ClientMessage::Assemble:
            case net::ClientMessage::Absorb:
            case net::ClientMessage::BuyPetal:
            case net::ClientMessage::ClaimTrialReward:
            case net::ClientMessage::ClaimAchievement:
            case net::ClientMessage::RollKillCoins:
                sendNotice(connection, net::NoticeSeverity::Warning,
                           "Economy changes are disabled during hosted events.");
                return;
            default:
                break;
        }
    }

    // The bag is read-only on a Trial Grounds run: nothing is crafted, traded,
    // bought, redeemed or claimed into it until the run is over. Loadout
    // changes still go through -- they move petals, they make none.
    if (session->inTrial()) {
        switch (id) {
            case net::ClientMessage::Craft:
            case net::ClientMessage::OracleCraft:
            case net::ClientMessage::Trade:
            case net::ClientMessage::TitanForge:
            case net::ClientMessage::Assemble:
            case net::ClientMessage::Absorb:
            case net::ClientMessage::BuyPetal:
            case net::ClientMessage::ClaimTrialReward:
            case net::ClientMessage::RedeemCode:
            case net::ClientMessage::ClaimAchievement:
            case net::ClientMessage::RollKillCoins:
                sendNotice(connection, net::NoticeSeverity::Warning,
                           "Your inventory is read-only in the Trial Grounds.");
                return;
            default:
                break;
        }
    }

    switch (id) {
        case net::ClientMessage::Hello:
            handleHello(*session, connection, reader);
            break;
        case net::ClientMessage::Register:
            handleRegister(*session, connection, reader);
            break;
        case net::ClientMessage::RegisterGuest:
            handleRegisterGuest(*session, connection);
            break;
        case net::ClientMessage::SetUsername:
            handleSetUsername(*session, connection, reader);
            break;
        case net::ClientMessage::SetProfileHidden:
            handleSetProfileHidden(*session, connection, reader);
            break;
        case net::ClientMessage::SetProfileShowsBuilds:
            handleSetProfileShowsBuilds(*session, connection, reader);
            break;
        case net::ClientMessage::Login:
            handleLogin(*session, connection, reader);
            break;
        case net::ClientMessage::ResumeSession:
            handleResume(*session, connection, reader);
            break;
        case net::ClientMessage::ChangePassword:
            handleChangePassword(*session, connection, reader);
            break;
        case net::ClientMessage::JoinGame:
            handleJoin(*session, connection, reader);
            break;
        case net::ClientMessage::LeaveGame:
            handleLeave(*session, connection);
            break;
        case net::ClientMessage::Input:
            handleInput(*session, reader);
            break;
        case net::ClientMessage::SetPetalSpin: {
            // Like /rot-speed, this belongs to the session on the gateway.
            // A client can request a fraction, never an equipment bonus.
            const double fraction = reader.f32();
            if (reader.ok() && reader.remaining() == 0 && session->authenticated())
                setPetalSpinFraction(*session, fraction);
            break;
        }
        case net::ClientMessage::Chat:
            handleChat(*session, connection, reader);
            break;
        case net::ClientMessage::DeleteChat:
            handleDeleteChat(*session, connection, reader);
            break;
        case net::ClientMessage::SetLoadout:
            handleSetLoadout(*session, connection, reader);
            break;
        case net::ClientMessage::ProfileCheck:
            handleProfileCheck(*session, connection, reader);
            break;
        case net::ClientMessage::SwapLoadout:
            handleSwapLoadout(*session, connection, reader);
            break;
        case net::ClientMessage::SwapLoadoutRows:
            handleSwapLoadoutRows(*session, connection);
            break;
        case net::ClientMessage::SaveLoadoutPreset:
            handleSaveLoadoutPreset(*session, connection, reader);
            break;
        case net::ClientMessage::LoadLoadoutPreset:
            handleLoadLoadoutPreset(*session, connection, reader);
            break;
        case net::ClientMessage::UsePetal:
            handleUsePetal(*session, reader);
            break;
        case net::ClientMessage::Craft:
            handleCraft(*session, connection, reader);
            break;
        case net::ClientMessage::OracleCraft:
            handleOracleCraft(*session, connection, reader);
            break;
        case net::ClientMessage::Trade:
            handleTrade(*session, connection, reader);
            break;
        case net::ClientMessage::TitanForge:
            handleTitanForge(*session, connection, reader);
            break;
        case net::ClientMessage::Assemble:
            handleAssemble(*session, connection, reader);
            break;
        case net::ClientMessage::Absorb:
            handleAbsorb(*session, connection, reader);
            break;
        case net::ClientMessage::TitanHolder:
            handleTitanHolder(*session, connection, reader);
            break;
        case net::ClientMessage::Respawn:
            handleRespawn(*session);
            break;
        case net::ClientMessage::Ping:
            handlePing(connection, reader);
            break;
        case net::ClientMessage::UpgradeSkill:
            handleUpgradeSkill(*session, connection, reader);
            break;
        case net::ClientMessage::RefundSkill: {
            const SkillStep from{static_cast<SkillId>(reader.u8()), reader.u8()};
            if (reader.ok()) handleRefundSkills(*session, connection, from);
            break;
        }
        case net::ClientMessage::ResetSkills:
            handleRefundSkills(*session, connection);
            break;
        case net::ClientMessage::BuyPetal:
            handleBuyPetal(*session, connection, reader);
            break;
        case net::ClientMessage::RollKillCoins:
            handleRollKillCoins(*session, connection);
            break;
        case net::ClientMessage::RedeemCode:
            handleRedeemCode(*session, connection, reader);
            break;
        case net::ClientMessage::RequestLeaderboard:
            handleLeaderboard(*session, connection, reader);
            break;
        case net::ClientMessage::RequestWeeklyBoard:
            handleWeeklyBoard(*session, connection, reader);
            break;
        case net::ClientMessage::RequestNotifications:
            handleNotifications(connection, reader);
            break;
        case net::ClientMessage::SetMobDamageBoard: {
            const std::uint8_t bits = reader.u8();
            if (reader.ok()) {
                session->boardWanted = (bits & 1) != 0;
                session->boardSuper = (bits & 2) != 0;
            }
            break;
        }
        case net::ClientMessage::SetExploring: {
            const std::uint8_t on = reader.u8();
            if (reader.ok()) session->exploring = on != 0;
            break;
        }
        case net::ClientMessage::SetTitlePick: {
            std::string pick = reader.str();
            const bool prestige = reader.boolean();
            if (!reader.ok() || pick.size() > net::kMaxTitlePickLength) break;
            if (!session->playing() && session->checkpoint.origin) {
                const MapData* map = worldMaps_.forRealm(session->checkpoint.origin->realm);
                const SpawnChoice* door = worldMaps_.choice(pick);
                const bool sameBiome =
                    map && map->prestige() == prestige &&
                    (door ? door->biome == map->biome()
                          : (pick.empty() || pick == "default") && map->realm() == Realm::Overworld);
                if (!sameBiome) session->checkpoint = {};
            }
            session->titlePick = std::move(pick);
            break;
        }
        case net::ClientMessage::Checkpoint:
            handleCheckpoint(*session, connection, reader);
            break;
        case net::ClientMessage::RequestDiscoveredAreas:
            handleRequestDiscoveredAreas(*session, connection, reader);
            break;
        case net::ClientMessage::GuildCreate:
            handleGuildCreate(*session, connection, reader);
            break;
        case net::ClientMessage::GuildEdit:
            handleGuildEdit(*session, connection, reader);
            break;
        case net::ClientMessage::GuildInvite:
            handleGuildInvite(*session, connection, reader);
            break;
        case net::ClientMessage::GuildAccept:
            handleGuildAccept(*session, connection);
            break;
        case net::ClientMessage::GuildDecline:
            handleGuildDecline(*session, connection);
            break;
        case net::ClientMessage::GuildKick:
            handleGuildKick(*session, connection, reader);
            break;
        case net::ClientMessage::GuildLeave:
            handleGuildLeave(*session, connection);
            break;
        case net::ClientMessage::GuildSquadAll:
            handleGuildSquadAll(*session, connection);
            break;
        case net::ClientMessage::GuildInviteToSquad:
            handleGuildInviteToSquad(*session, connection, reader);
            break;
        case net::ClientMessage::GuildSetOfficer:
            handleGuildSetOfficer(*session, connection, reader);
            break;
        case net::ClientMessage::AdminTools:
            handleAdminTools(*session, connection, reader);
            break;
        case net::ClientMessage::PublishSkin:
            handlePublishSkin(*session, connection, reader);
            break;
        case net::ClientMessage::EditSkin:
            handleEditSkin(*session, connection, reader);
            break;
        case net::ClientMessage::EquipSkin:
            handleEquipSkin(*session, connection, reader);
            break;
        case net::ClientMessage::DeleteSkin:
            handleDeleteSkin(*session, connection, reader);
            break;
        case net::ClientMessage::VoteSkin:
            handleVoteSkin(*session, connection, reader);
            break;
        case net::ClientMessage::FavoriteSkin:
            handleFavoriteSkin(*session, connection, reader);
            break;
        case net::ClientMessage::BrowseSkins:
            handleBrowseSkins(*session, connection, reader);
            break;
        case net::ClientMessage::FetchSkins:
            handleFetchSkins(*session, connection, reader);
            break;
        case net::ClientMessage::ClaimTrialReward:
            handleClaimTrialReward(*session, connection, reader);
            break;
        case net::ClientMessage::StartTrialChamber:
            handleStartTrialChamber(*session, reader);
            break;
        case net::ClientMessage::RequestAchievements:
            sendAchievements(*session, connection);
            break;
        case net::ClientMessage::ClaimAchievement:
            handleClaimAchievement(*session, connection, reader);
            break;
        case net::ClientMessage::SetNameStyle:
            handleSetNameStyle(*session, connection, reader);
            break;
        case net::ClientMessage::Logout:
            handleLogout(*session);
            break;
        case net::ClientMessage::AdminDb:
            handleAdminDb(*session, connection, reader);
            break;
        case net::ClientMessage::AdminDashboard:
            handleAdminDashboard(*session, connection, reader);
            break;
        default:
            break;
    }
}

// Start the client handshake.
// Time O(T), space O(S) (including writeWelcome() and send()).
void GameServer::handleHello(Session& session, net::Connection& connection, ByteReader& reader) {
    // Once per socket. The shipping client sends its Hello from
    // NetClient::onConnect, which the transport calls once per dial, so a
    // second one on a live socket is a modified client -- and it used to be
    // honoured. The stage went back to Anonymous with the body, the account
    // and any temporary grant all still on the session, and everything that
    // looks after a body asks playing(): the periodic save, the disconnect,
    // leaveWorld and the next join. So the flower stood in the world for
    // nobody, unsaved and walking its last input, a steered one included, and
    // every (Hello, Resume, Join) left another -- without limit, for one free
    // account, until a restart. A repeat is closed instead, and the stage it
    // arrived at is left alone: the close then runs through onDisconnect like
    // any other, which saves the body and takes it out. Were a re-handshake
    // ever wanted, it would have to be a signOut(), never a bare stage write.
    if (session.stage != SessionStage::Greeting) {
        connection.closeGracefully();
        return;
    }

    const std::uint16_t version = reader.u16();
    const std::uint32_t clientContent = reader.u32();
    if (!reader.ok()) {
        connection.closeGracefully();
        return;
    }

    ByteWriter w;
    const bool ok = writeWelcome(w, version, clientContent);
    connection.send(w);
    if (!ok) {
        connection.closeGracefully();
        return;
    }
    session.stage = SessionStage::Anonymous;
    // The skin studio's petal and mob designs, before anything could show
    // one: they are types the client's content does not have
    // (custom_mode.cpp).
    sendCreationDesigns(connection);
}

// Write the welcome.
// Time O(bytes), space O(bytes).
bool GameServer::writeWelcome(ByteWriter& w, std::uint16_t version, std::uint32_t clientContent) const {
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Welcome));
    w.u16(net::kProtocolVersion);
    if (version != net::kProtocolVersion) {
        w.boolean(false);
        w.str("This client speaks protocol " + std::to_string(version) + "; the server speaks " +
              std::to_string(net::kProtocolVersion) + ". Please update.");
        return false;
    }
    if (clientContent != content().contentHash()) {
        // Mob and petal stats are read from JSON by both sides. If the two read
        // different files, every number the client shows is quietly wrong --
        // far better to say so at connect time.
        w.boolean(false);
        w.str("Your game content does not match the server's. Please update.");
        return false;
    }
    w.boolean(true);
    w.str("");
    return true;
}

// Reply to the client's ping.
// Time O(bytes + frames), space O(bytes).
void GameServer::handlePing(net::Connection& connection, ByteReader& reader) {
    const std::uint64_t clientTime = reader.u64();
    if (!reader.ok()) return;
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Pong));
    w.u64(clientTime);
    w.u64(static_cast<std::uint64_t>(monotonicMillis()));
    connection.send(w);
}

// Send the notice.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendNotice(net::Connection& connection, net::NoticeSeverity severity,
                            const std::string& text) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Notice));
    w.u8(static_cast<std::uint8_t>(severity));
    w.str(text);
    connection.send(w);
}

// Send the mob damage board.
// Time O(n^2 + T), space O(items + S) (amortized).
void GameServer::sendMobDamageBoard(Session& session, net::Connection& connection, double nowMillis,
                                    BoardResults& boards) {
    if (nowMillis < session.boardNextSendMillis) return;
    session.boardNextSendMillis = nowMillis + 250.0;

    // Clear the player's open leaderboard.
    // Callback time O(bytes + frames), space O(bytes).
    const auto clear = [&] {
        if (!session.boardShown) return;
        session.boardShown = false;
        ByteWriter w;
        w.u8(static_cast<std::uint8_t>(net::ServerMessage::MobDamageBoard));
        w.u8(0);
        connection.send(w);
    };
    // Turned off in the client's settings: nothing is built or sent.
    if (!session.boardWanted) {
        clear();
        return;
    }

    // Pick up what combat has recorded since the last look.
    constexpr double kLingerMillis = 120000.0;
    constexpr std::size_t kMaxTracks = 16;
    if (PlayerLocation* location = world_.tryGet<PlayerLocation>(session.entity)) {
        for (const Entity m : location->damagedBoardMobs) {
            const bool known = std::any_of(session.boardTracks.begin(), session.boardTracks.end(),
                                           // Check the entry against the requested mob.
                                           // Callback time O(1), space O(1).
                                           [&](const Session::BoardTrack& t) { return t.mob == m; });
            if (!known && session.boardTracks.size() < kMaxTracks) {
                session.boardTracks.push_back({m, 0.0, nowMillis});
            }
        }
        location->damagedBoardMobs.clear();
    }

    // Every tracked mob is kept until it is gone or this player stopped hitting
    // it two minutes ago. The client hangs each share on that mob's boss bar,
    // so a mob off screen simply shows nothing.
    const Transform* here = world_.tryGet<Transform>(session.entity);
    // Look up the group.
    // Callback time O(1), space O(1) (expected).
    const auto groupOf = [&](Entity body) -> long {
        const auto it = squadIndex_.group.find(body);
        return it == squadIndex_.group.end() ? -1 : static_cast<long>(it->second);
    };
    const long myGroup = groupOf(session.entity);
    // Ordinary bosses pool squad damage. Universal events use each account's
    // own contribution, including both bodies of a split flower.
    // Respond to my side event.
    // Callback time O(sessions * bytes), space O(1).
    const auto onMySide = [&](Entity body) {
        if (session.owns(body)) return true;
        if (myGroup < 0) return false;
        if (groupOf(body) == myGroup) return true;
        const Session* who = creditedSession(body);
        return who != nullptr && groupOf(who->entity) == myGroup;
    };

    struct Share {
        std::uint32_t netId = 0;
        std::uint16_t permille = 0;
        bool eligible = false;
    };
    std::vector<Share> shares;
    std::vector<Bounty::Share> ranked;
    for (auto it = session.boardTracks.begin(); it != session.boardTracks.end();) {
        const Entity trackedMob = it->mob;
        const Bounty* ledger = world_.tryGet<Bounty>(it->mob);
        const MobType* kind = world_.tryGet<MobType>(it->mob);
        const Health* hp = world_.tryGet<Health>(it->mob);
        const Transform* at = world_.tryGet<Transform>(it->mob);
        const NetId* id = world_.tryGet<NetId>(it->mob);
        bool keep = world_.isAlive(it->mob) && !world_.has<Dead>(it->mob) && ledger != nullptr &&
                    kind != nullptr && hp != nullptr && hp->max > 0.0 && at != nullptr && id != nullptr;
        double mine = 0.0;
        if (keep) {
            mine = std::max(0.0, ledger->damageBy(session.entity));
            if (session.splitOther != session.entity)
                mine += std::max(0.0, ledger->damageBy(session.splitOther));
            if (mine > it->own) {
                it->own = mine;
                it->lastHitMillis = nowMillis;
            }
            keep = mine > 0.0 && nowMillis - it->lastHitMillis <= kLingerMillis;
        }
        if (!keep) {
            it = session.boardTracks.erase(it);
            continue;
        }
        ++it;
        // Eternal, Apex and Universal always, Super unless the player turned it off.
        const Rarity tier = kind->rarity;
        const bool shownTier = tier == Rarity::Eternal || tier == Rarity::Apex ||
                               tier == Rarity::Universal ||
                               (tier == Rarity::Super && session.boardSuper);
        if (!shownTier || (here != nullptr && at->realm != here->realm)) continue;

        const auto [board, firstViewer] = boards.try_emplace(trackedMob);
        auto& result = board->second;
        auto& recipients = result.recipients;
        if (world_.has<UniversalEvent>(trackedMob)) {
            if (firstViewer) recipients = universalRecipients(trackedMob);
            const auto* eventLedger = world_.tryGet<UniversalDamageLedger>(trackedMob);
            if (eventLedger == nullptr || eventLedger->initialMaxHealth <= 0.0) continue;
            Share out;
            out.netId = id->value;
            const double personal = universalDamageFor(*eventLedger, session.userId);
            out.permille = static_cast<std::uint16_t>(
                std::lround(std::clamp(personal / eventLedger->initialMaxHealth, 0.0, 1.0) * 1000.0));
            out.eligible = std::any_of(recipients.begin(), recipients.end(),
                                       // Check the entry against the requested owns.
                                       // Callback time O(1), space O(1).
                                       [&](Entity body) { return session.owns(body); });
            shares.push_back(out);
            continue;
        }

        if (firstViewer) {
            rankContributors(world_, ledger, Credit::IncludeDeparted, ranked);
            result.hasContributors = !ranked.empty();
            selectMobRewardRecipients(world_, trackedMob, tier, ranked, &squadIndex_, recipients);
        }
        if (!result.hasContributors) continue;

        // Solo damage is already indexed by body. Squad totals also include
        // damage from old bodies credited to a current squadmate.
        double ours = mine;
        if (myGroup >= 0) {
            ours = 0;
            for (const auto& share : ledger->contributors()) {
                if (share.damage <= 0.0 || !onMySide(share.player)) continue;
                if (world_.isAlive(share.player) && !world_.has<PlayerTag>(share.player)) continue;
                ours += share.damage;
            }
        }
        Share out;
        out.netId = id->value;
        // Out of the MOB'S health, not out of the damage dealt: the ledger
        // counts damage swung, so it can reach 100% before the mob dies.
        out.permille =
            static_cast<std::uint16_t>(std::lround(std::clamp(ours / hp->max, 0.0, 1.0) * 1000.0));
        // Gold is personal: the percent is the squad's, but the cap can fall
        // inside a squad, and a squadmate being paid is not this flower being
        // paid.
        out.eligible = std::any_of(recipients.begin(), recipients.end(),
                                   // Check the entry against the requested owns.
                                   // Callback time O(1), space O(1).
                                   [&](Entity body) { return session.owns(body); });
        shares.push_back(out);
    }
    if (shares.empty()) {
        clear();
        return;
    }

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::MobDamageBoard));
    w.u8(static_cast<std::uint8_t>(shares.size()));
    for (const Share& share : shares) {
        w.u32(share.netId);
        w.u16(share.permille);
        w.u8(share.eligible ? 1 : 0);
    }
    session.boardShown = true;
    connection.send(w);
}

// Send the shop result.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendShopResult(net::Connection& connection, net::ShopResultKind kind, bool ok,
                                double stars, const std::string& message, std::uint16_t petalIndex,
                                Rarity rarity) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::ShopResult));
    w.u8(static_cast<std::uint8_t>(kind));
    w.boolean(ok);
    w.f64(std::max(0.0, stars));
    w.str(message);
    w.u16(petalIndex);
    w.u8(static_cast<std::uint8_t>(rarity));
    connection.send(w);
}

// Broadcast to authenticated.
// Time O(T), space O(S) (including each()).
void GameServer::broadcastToAuthenticated(const ByteWriter& message) {
    // Check the matching connection.
    // Callback time O(bytes + frames), space O(bytes).
    listener_.each([&](net::Connection& connection) {
        const Session* session = sessionFor(connection.id());
        if (session && hearsHere(*session)) connection.send(message);
    });
}

} // namespace flix
