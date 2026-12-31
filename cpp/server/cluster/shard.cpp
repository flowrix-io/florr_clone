// A simulation server of a sharded game: its players are sent to its port by
// the gateway, and their rows are on loan. See server/cluster/shard.h and
// cpp/docs/ARCHITECTURE.md, "Sharding".

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/cluster/shard.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

#include "server/auto_update.h"
#include "server/cluster/replication_codec.h"
#include "server/cluster/row_merge.h"
#include "server/account_limits.h"
#include "server/crypto.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"
#include "shared/ecs/predicates.h"
#include "shared/net/websocket.h"
#include "server/game_server_internal.h"
#include "server/systems/dungeons.h"
#include "server/systems/loot.h"
#include "server/systems/mode_spawning.h"
#include "server/systems/npcs.h"
#include "server/systems/petals.h"
#include "server/systems/spawning.h"
#include "server/text.h"
#include "shared/game/config.h"

namespace flix {

using cluster::ClientInfo;
using cluster::FlowerState;
using cluster::ToGateway;
using cluster::ToServer;

namespace {

constexpr double kStatsIntervalMillis = 1000.0;
constexpr double kMaxDialDelayMillis = 10000.0;
/// A refusal is not a fault that passes in a moment.
constexpr double kRefusedDialMillis = 15000.0;
/// How long a stopping server waits for the gateway to have read it out.
constexpr double kShardDrainMillis = 2000.0;
/// A pad into a biome nobody is simulating says so, and then leaves the
/// flower on it alone for a while.
constexpr double kShutPadMillis = 5000.0;

// Get an iterator to the first entry.
// Time O(1), space O(1).
ByteWriter begin(ToGateway message) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(message));
    return w;
}

} // namespace

// ---------------------------------------------------------------------------
// Starting, the link, and stopping
// ---------------------------------------------------------------------------

// Start the shard.
// Time O(n^2 log n), space O(bytes + maps + depth).
bool GameServer::startShard(std::string& errorOut) {
#ifndef __EMSCRIPTEN__
    if (config_.gatewaySecure) {
        errorOut = "wss gateway links require the Node build or a local TLS proxy";
        return false;
    }
#endif
    if (config_.clusterSecret.empty()) {
        errorOut = "a sharded game needs a cluster secret";
        return false;
    }
    hosted_.all = false;
    hosted_.realm.fill(false);
    for (int i = 0; i < kMaxRealms; ++i) {
        hosted_.realm[static_cast<std::size_t>(i)] = ubiquitousRealm(static_cast<Realm>(i));
    }
    shard_ = std::make_unique<Shard>(*this);
    // Every server takes its own players' sockets: the gateway relays none.
    shard_->door = std::make_unique<Shard::Door>(*this);
    net::Listener& door = shard_->door->listener;
    door.certPath = config_.certPath;
    door.keyPath = config_.keyPath;
    door.webRoot = config_.webRoot;
    door.bindHost = config_.bindHost;
    // A client in plain framing, or the gateway checking this server's domain
    // with a WebSocket at /reach.
    door.webSockets = true;
    // The gateway's own simulation has no port: its clients come to the
    // gateway's, the only one its proxied hostname reaches, and the gateway
    // hands their sockets over in this process (takeClient).
    if (!config_.localShard && !door.start(config_.port, errorOut)) {
        errorOut = "port " + std::to_string(config_.port) + ": " + errorOut;
        return false;
    }
    if (!shard_->journal.open(config_.leaseJournalPath, errorOut)) return false;
    shard_->dialer.maxFrameBytes = cluster::kLinkMaxFrame;
    shard_->dialer.serverLink = true;
    shard_->dialer.secure = config_.gatewaySecure;
    // Prepare pending changes before saving.
    // Callback time O(T), space O(S) (including shSendRows()).
    shard_->dialer.beforeWrite = [this] { shSendRows(); };
    // The rows go into the lease journal, and onto the link, before any byte
    // that shows them leaves for a client: the sessions' frames are drained
    // to their sockets only after this.
    // Prepare pending changes before saving.
    // Callback time O(T), space O(S) (including shSendRows()).
    listener_.beforeWrite = [this] { shSendRows(); };
    return true;
}

// Check whether the servers are linked.
// Time O(1), space O(1).
bool GameServer::linked() const {
    return shard_ && shard_->welcomed;
}

// Send a packet from the shard.
// Time O(bytes + frames + items), space O(bytes).
void GameServer::shSend(const ByteWriter& message) {
    if (shard_->welcomed) shard_->dialer.send(shard_->cipher.seal(message));
}

// Advance the shard by one tick.
// Time O(bytes + T), space O(S).
void GameServer::shService(int timeoutMillis) {
    Shard& s = *shard_;
    const double now = monotonicMillis();
    const auto state = s.dialer.state();
    if (state == net::Dialer::State::Idle || state == net::Dialer::State::Failed) {
        if (now >= s.nextDialMillis) {
            s.nextDialMillis = now + s.dialDelayMillis;
            s.dialDelayMillis = std::min(kMaxDialDelayMillis, s.dialDelayMillis * 2.0);
            std::string error;
            s.lastHeardMillis = now;
            if (!s.dialer.connect(config_.gatewayHost, config_.gatewayPort, error)) {
                std::fprintf(stderr, "[cluster] %s\n", error.c_str());
            }
        }
    }
    // Two sets of sockets and one wait, as on the gateway: the short one on
    // the players', whose input should not sit behind the link's silence.
    s.dialer.poll(*this->shard_, 0);
    if (s.door) s.door->listener.poll(*s.door, std::min(timeoutMillis, 1));
    s.dialer.poll(*this->shard_, 0);
    if (s.dialer.state() == net::Dialer::State::Connecting ||
        s.dialer.state() == net::Dialer::State::Connected) {
        if (now - s.lastHeardMillis > cluster::kLinkSilenceMillis) {
            s.dialer.disconnect();
            shLinkLost("it went silent");
        }
    }
    // The sessions: a close to report, a frame queued for a socket.
    listener_.poll(*this, 0);
    s.journal.sync(now);
}

// Flush messages on the shard.
// Time O(T), space O(S) (including shReturnIdle() and flush()).
void GameServer::shFlush() {
    shReturnIdle();
    listener_.flush();
    shSendRows();
    shard_->dialer.flush();
    if (shard_->door) shard_->door->listener.flush();
}

// Register the shard's link to the gateway.
// Time O(bytes + frames), space O(bytes).
void GameServer::shLinkOpened(net::Connection&) {
    Shard& s = *shard_;
    s.lastHeardMillis = monotonicMillis();
    s.cipher = cluster::LinkCipher{};
    s.greeting = linkGreeting();
    s.greeting.copy = !config_.copyPath.empty();
    s.greeting.local = config_.localShard;
    s.greeting.publicHost = config_.publicHost;
    s.greeting.publicPort = config_.publicPort;
    s.greeting.port = config_.port;
    ByteWriter w = begin(ToGateway::Hello);
    s.greeting.write(w);
    s.dialer.send(w);
}

// Handle a lost connection to the gateway.
// Time O(n^2 + T), space O(sessions + S) (amortized).
void GameServer::shLinkLost(const std::string& reason) {
    Shard& s = *shard_;
    if (s.welcomed) std::printf("[cluster] lost the gateway (%s)\n", reason.c_str());
    s.welcomed = false;
    s.slot = 0;
    s.cipher = cluster::LinkCipher{};
    // Without the gateway nobody here can be answered for: every client goes
    // back to it to sign in again (and waits there for it, if it is the one
    // that is gone).
    // Process each connection.
    // Callback time O(1), space O(1).
    if (s.door) s.door->listener.each([](net::Connection& c) { c.closeGracefully(); });
    if (s.door) s.door->sockets.clear();
    s.expected.clear();
    s.reportedUniversals.clear();
    // Nothing here is ours any more. Every row went back over the link or is
    // in the lease journal, which goes back the moment the link is up again;
    // the biomes are about to be dealt out again.
    std::vector<net::ConnectionId> all;
    for (const auto& entry : sessions_)
        all.push_back(entry.first);
    for (const net::ConnectionId id : all) {
        if (Session* session = sessionFor(id)) session->lease = 0;
        endSession(id);
        listener_.abandon(id);
    }
    for (const auto& [userId, client] : s.leased)
        database_.forgetProgress(userId);
    s.leased.clear();
    while (!s.hosted.empty()) {
        const Shard::Hosted hosted = s.hosted.back();
        s.hosted.pop_back();
        for (const Realm realm : hosted.realms) {
            hosted_.realm[realmIndex(realm)] = false;
            shClearRealm(realm);
        }
    }
    shHostedChanged();
    commands_.flush();
    // Apply a replicated database change.
    // Callback time O(1), space O(1).
    database_.drainReplica([](const std::string&, const std::string&) {},
                           // Apply a replicated database change.
                           // Callback time O(1), space O(1).
                           [](const std::string&, const std::string&) {});
}

// Check whether the shard is shutting down.
// Time O(n + T), space O(items + S) (amortized).
bool GameServer::shDraining() {
    Shard& s = *shard_;
    if (!s.welcomed) return false;
    if (s.drainUntilMillis < 0) {
        s.drainUntilMillis = monotonicMillis() + kShardDrainMillis;
        std::printf("[cluster] handing everything back\n");
        std::vector<std::string> names;
        for (const Shard::Hosted& hosted : s.hosted)
            names.push_back(hosted.biome);
        for (const std::string& name : names)
            shRelease(name);
        // And whoever was in a realm every server has its own of.
        for (auto& entry : sessions_) {
            if (entry.second.lease == 0) continue;
            if (entry.second.entity != NULL_ENTITY) dropBody(entry.second);
        }
        shFlush();
    }
    shService(0);
    shFlush();
    return s.dialer.pendingBytes() > 0 && monotonicMillis() < s.drainUntilMillis;
}

// Process a message from the gateway.
// Time O(n + T), space O(bytes + S) (expected).
void GameServer::shLinkMessage(ByteReader& frame) {
    Shard& s = *shard_;
    s.lastHeardMillis = monotonicMillis();
    std::vector<std::byte> plain;
    if (!s.cipher.open(frame.rest(), frame.remaining(), plain)) {
        std::fprintf(stderr, "[cluster] a frame from the gateway does not open; dialling again\n");
        s.dialer.disconnect();
        shLinkLost("its frames do not open");
        return;
    }
    ByteReader reader(plain);
    const auto message = static_cast<ToServer>(reader.u8());
    if (!s.welcomed) {
        switch (message) {
            case ToServer::Challenge: {
                if (s.cipher.started()) return;
                const std::string nonce = reader.str();
                const std::string proof = reader.str();
                if (!reader.ok() || !crypto::constantTimeEquals(
                                        proof, cluster::linkProof(config_.clusterSecret, "gateway",
                                                                  s.greeting.digest(), nonce))) {
                    std::fprintf(stderr, "[cluster] the gateway does not hold our cluster key\n");
                    s.dialer.disconnect();
                    return;
                }
                ByteWriter w = begin(ToGateway::Proof);
                w.str(cluster::linkProof(config_.clusterSecret, "server", nonce, s.greeting.digest()));
                s.dialer.send(w);
                s.cipher.start(config_.clusterSecret, s.greeting.digest(), nonce, false);
                return;
            }
            case ToServer::Welcome: {
                // Said by nobody who has not proven the key: unsealed, it is
                // somebody else's word.
                if (!s.cipher.started()) return;
                s.slot = reader.u8();
                const std::int64_t mazeDay = reader.i64();
                const std::uint64_t taken = reader.u64();
                s.gatewayPublicHost = reader.str();
                s.gatewayPublicPort = reader.u16();
                s.gatewayDirectPort = reader.u16();
                s.webhookMask = reader.u16();
                if (!reader.ok()) return;
                // A new authenticated link cannot deliver old-link frames.
                // The gateway does not replay pending Universal requests on
                // reconnect, so prior-generation results can be released.
                universalSpawnResults_.clear();
                // Straight, it is wherever this server dials it -- unless that
                // is this machine, which the client knows by its own name.
                const std::string& dialled = config_.gatewayHost;
                const bool loopback =
                    dialled.rfind("127.", 0) == 0 || dialled == "localhost" || dialled == "::1";
                s.gatewayDirectHost = loopback ? std::string() : dialled;
                s.welcomed = true;
                s.dialDelayMillis = 250;
                netIds_.startFrom(cluster::netIdBase(s.slot));
                setActiveMazeDay(mazeDay);
                std::printf("[cluster] joined the gateway at %s:%u\n", config_.gatewayHost.c_str(),
                            static_cast<unsigned>(config_.gatewayPort));
                shRecover(taken);
                return;
            }
            case ToServer::Refused: {
                const std::string why = reader.str();
                std::fprintf(stderr, "[cluster] the gateway refused this server: %s\n", why.c_str());
                if (config_.membership.role == cluster::Membership::Role::Shard) {
                    // Nobody but this server's own operator can put it right,
                    // and a process that exits over and over is no easier to.
                    s.nextDialMillis = monotonicMillis() + kRefusedDialMillis;
                    s.dialer.disconnect();
                    return;
                }
                // Another build is on its way to this box, or should be: the
                // supervisor starts whatever is there now. Dialling again as
                // the same build would be refused again.
                s.refused = true;
                exitCode_ = kRestartExit;
                stop();
                return;
            }
            case ToServer::Leave:
                if (s.cipher.started()) shLeave();
                return;
            default:
                return;
        }
    }

    switch (message) {
        case ToServer::Heartbeat:
            s.webhookMask = reader.u16();
            break;
        case ToServer::Address: {
            const std::string host = reader.str();
            const std::uint16_t port = reader.u16();
            if (!reader.ok()) return;
            s.gatewayPublicHost = host;
            s.gatewayPublicPort = port;
            break;
        }
        case ToServer::CopyBegin:
        case ToServer::CopyRows:
        case ToServer::CopyComplete:
            shCopyMessage(static_cast<std::uint8_t>(message), reader);
            break;
        case ToServer::Deliver: {
            // The gateway's word to a client of ours, behind what this server
            // has queued for it.
            const net::ConnectionId id = reader.u32();
            net::Connection* client = reader.ok() ? listener_.find(id) : nullptr;
            if (client != nullptr && reader.remaining() > 0)
                client->send(reader.rest(), reader.remaining());
            break;
        }
        case ToServer::Expect: {
            const net::ConnectionId id = reader.u32();
            const std::string ticket = reader.str();
            Session* session = reader.ok() ? sessionFor(id) : nullptr;
            if (session == nullptr || ticket.empty()) break;
            session->expected = true;
            session->transit.clear();
            session->transitBytes = 0;
            s.expected[ticket] = Shard::Ticket{id, monotonicMillis() + cluster::kAttachPatienceMillis};
            break;
        }
        case ToServer::Handled: {
            const net::ConnectionId id = reader.u32();
            Session* session = reader.ok() ? sessionFor(id) : nullptr;
            if (session == nullptr) break;
            session->awaitingGateway = false;
            // What it sent behind the request, in order, until another such.
            while (true) {
                session = sessionFor(id);
                if (session == nullptr || session->awaitingGateway || session->heldForGateway.empty())
                    break;
                const std::vector<std::byte> frame = std::move(session->heldForGateway.front());
                session->heldForGateway.pop_front();
                ByteReader held(frame);
                shClientFrame(id, held);
            }
            break;
        }
        case ToServer::RowsTaken: {
            const std::uint64_t seq = reader.u64();
            if (reader.ok()) s.journal.taken(seq);
            break;
        }
        case ToServer::Leave:
            shLeave();
            break;
        case ToServer::Update: {
            const double delay = reader.f64();
            // Its own box's build: a server started by hand on the gateway's
            // runs the files the gateway is replacing.
            if (!reader.ok() || config_.membership.role != cluster::Membership::Role::Shard) break;
            updateRestartDelayMillis_ = delay;
            if (!autoupdate::start(autoupdate::defaultUrl())) {
                std::fprintf(stderr, "[cluster] could not update: %s\n",
                             autoupdate::lastStatus().c_str());
            }
            break;
        }
        case ToServer::Client: {
            const net::ConnectionId id = reader.u32();
            if (reader.ok()) shClient(id, reader);
            break;
        }
        case ToServer::ClientGone: {
            const net::ConnectionId id = reader.u32();
            Session* session = reader.ok() ? sessionFor(id) : nullptr;
            if (session == nullptr) break;
            // Its body out, its row settled and home, and only then forgotten.
            departSquad(*session, nullptr, squadDisplayName(squadIdOf(*session)));
            dropBody(*session);
            if (session->lease != 0) shReturnLease(*session, nullptr);
            // What it was still to be told -- a redirect home, say -- before
            // the connection is let go of, and the socket with it.
            listener_.flush();
            if (Session* still = sessionFor(id)) shCloseDoor(*still);
            listener_.abandon(id);
            endSession(id);
            break;
        }
        case ToServer::ClientFrame: {
            const net::ConnectionId id = reader.u32();
            net::Connection* connection = listener_.find(id);
            Session* session = sessionFor(id);
            if (connection == nullptr || session == nullptr || reader.remaining() == 0) break;
            const auto kind = static_cast<net::ClientMessage>(reader.rest()[0]);
            // Without a row on loan there is no account here to act on: only
            // what a squad or an admin console asks of a server it is not on.
            if (session->lease == 0 && kind != net::ClientMessage::Chat &&
                kind != net::ClientMessage::AdminTools && kind != net::ClientMessage::GuildSquadAll &&
                kind != net::ClientMessage::GuildInviteToSquad) {
                break;
            }
            ByteReader frame(reader.rest(), reader.remaining());
            onMessage(*connection, frame);
            break;
        }
        case ToServer::Grant:
            shGrant(reader);
            break;
        case ToServer::RowPatch:
            shPatch(reader);
            break;
        case ToServer::Fence: {
            const net::ConnectionId id = reader.u32();
            const std::uint32_t fence = reader.u32();
            if (!reader.ok()) break;
            Session* session = sessionFor(id);
            const std::uint8_t access = session != nullptr ? shNpcAccess(*session) : 0;
            shReturnIdle();
            // Everything asked for before the fence, on the link ahead of its
            // answer: the rows, and the replies.
            listener_.flush();
            shSendRows();
            ByteWriter w = begin(ToGateway::FenceAck);
            w.u32(id);
            w.u32(fence);
            w.u8(access);
            shSend(w);
            break;
        }
        case ToServer::Account: {
            const Json row = Json::parseOrNull(reader.blob());
            if (!reader.ok() || !row.isObject()) break;
            const Account account = parseAccountRecord(row, row["username"].asString());
            database_.putAccount(account);
            break;
        }
        case ToServer::UniversalSpawn:
            shUniversalSpawn(reader);
            break;
        case ToServer::Table: {
            const std::string key = reader.str();
            std::string text;
            if (!cluster::readBlock(reader, text)) {
                s.dialer.disconnect();
                return shLinkLost("invalid table");
            }
            database_.putTable(key, Json::parseOrNull(text), false);
            if (key == kDungeonKeyProgressTable) {
                loot_->restoreDungeonKeyProgress(dungeonKeyProgress(database_.storedTable(key)));
            }
            break;
        }
        case ToServer::Host:
            shHost(reader);
            break;
        case ToServer::Release: {
            const std::string biome = reader.str();
            if (reader.ok()) shRelease(biome);
            break;
        }
        case ToServer::Reachable: {
            for (bool& open : s.reachable)
                open = reader.boolean();
            std::string hosts = reader.str();
            if (reader.ok() && !config_.localShard) {
                // The sign-in fallback is known only to the shard that dialled it.
                if (s.gatewayPublicHost.empty() && config_.gatewaySecure && !s.gatewayDirectHost.empty())
                    hosts += " " + config_.gatewayHost + ":" + std::to_string(config_.gatewayPort);
                s.door->listener.setClusterHosts(hosts);
            }
            break;
        }
        case ToServer::Restart:
            exitCode_ = kRestartExit;
            stop();
            break;
        case ToServer::BotRaid:
            triggerBotRaid(clockMillis_);
            break;
        case ToServer::SquadLeaving: {
            const net::ConnectionId id = reader.u32();
            const std::string to = reader.str();
            if (reader.ok()) shSquadLeaving(id, to);
            break;
        }
        case ToServer::Squad: {
            const cluster::SquadState squad = cluster::SquadState::read(reader);
            if (reader.ok()) shSquadArrived(squad);
            break;
        }
        default:
            break;
    }
}

// Send the rows on the shard.
// Time O(T), space O(S) (including drainReplica() and flush()).
void GameServer::shSendRows() {
    Shard& s = *shard_;
    ByteWriter rows;
    std::uint16_t count = 0;
    database_.drainReplica(
        // Apply a replicated database change.
        // Callback time O(n log n), space O(bytes + depth) (expected).
        [&](const std::string& userId, const std::string& text) {
            // Only what is on loan. A row this server has no loan for is one
            // it has no business having touched, and must never be the copy
            // that wins.
            const auto lent = s.leased.find(userId);
            Session* session = lent != s.leased.end() ? sessionFor(lent->second) : nullptr;
            if (session == nullptr || session->lease == 0) return;
            // A mutable lookup may have left the bytes unchanged. A new
            // patch acknowledgement must still follow the journal entry.
            if (session->sentPatchAck == session->patchAck && session->sentRow == text) return;
            s.journal.changed(userId, session->lease, text);
            rows.str(userId);
            rows.u32(session->lease);
            rows.u32(session->patchAck);
            cluster::writeRowDelta(rows, session->sentRow, text, !config_.localShard);
            session->sentRow = text;
            session->sentPatchAck = session->patchAck;
            ++count;
        },
        // Send the updated table to the gateway.
        // Callback time O(bytes + frames + items), space O(bytes).
        [&](const std::string& key, const std::string& text) {
            ByteWriter w = begin(ToGateway::Table);
            w.str(key);
            cluster::writeBlock(w, text, !config_.localShard);
            shSend(w);
        });
    if (count == 0) return;
    // On this server's disk before any byte that shows them leaves; on the
    // link for the gateway, which says when they are on its own.
    s.journal.flush();
    ByteWriter w = begin(ToGateway::Rows);
    w.u64(s.journal.lastSeq());
    w.u16(count);
    w.raw(rows.data(), rows.size());
    shSend(w);
}

// ---------------------------------------------------------------------------
// Clients and their rows
// ---------------------------------------------------------------------------

// Look up the client on the shard.
// Time O(bytes + T), space O(bytes + S) (expected).
void GameServer::shClient(net::ConnectionId id, ByteReader& reader) {
    const ClientInfo info = ClientInfo::read(reader);
    if (!reader.ok()) return;
    Session* session = sessionFor(id);
    if (session == nullptr) {
        net::Connection& connection =
            // Deliver the packet to the shard client.
            // Callback time O(T), space O(S) (including shDeliver()).
            listener_.adopt(id, info.address, [this, id](const std::byte* data, std::size_t size) {
                shDeliver(id, data, size);
            });
        onConnect(connection);
        session = sessionFor(id);
        session->clientAddress = info.address;
        session->stage = SessionStage::Authenticated;
    }
    const bool otherAccount = session->userId != info.userId;
    if (otherAccount && !session->userId.empty()) {
        // Never in practice -- an account change calls everything in first --
        // but a body must not pass to another account on the strength of that.
        if (session->entity != NULL_ENTITY) dropBody(*session);
        if (session->lease != 0) shReturnLease(*session, nullptr);
        departSquad(*session, nullptr, squadDisplayName(squadIdOf(*session)));
    }
    session->userId = info.userId;
    session->username = info.username;
    session->elsewhereBiome = info.elsewhere;
    session->remoteSquadLevel = info.squadLevel;
    if (info.universalDamageElsewhere && !session->universalDamageElsewhere)
        enforceUniversalSolo(squadIdOf(*session));
    session->universalDamageElsewhere = info.universalDamageElsewhere;
    setPetalSpinFraction(*session, info.petalSpinFraction);
    if (session->lease == 0) {
        session->displayName = info.displayName;
        session->spawnChoice = info.spawnChoice;
    }
    const bool wasAdmin = effectiveAdmin(*session);
    session->admin = info.admin;
    session->adminTier = info.adminTier;
    if (info.grantTier != kNotAnAdmin) {
        tempAdmins_[id] = {info.grantedBy, clockMillis_, info.grantTier};
    } else {
        tempAdmins_.erase(id);
    }
    if (wasAdmin && !effectiveAdmin(*session) && session->controlling != 0) {
        endControl(*session, "Control ended: your admin access ended.", true);
    }
}

// Apply the grant received from the gateway.
// Time O(bytes + items + T), space O(S) (expected).
void GameServer::shGrant(ByteReader& reader) {
    Shard& s = *shard_;
    const net::ConnectionId id = reader.u32();
    const std::uint32_t lease = reader.u32();
    std::string row;
    if (!cluster::readBlock(reader, row)) {
        s.dialer.disconnect();
        return shLinkLost("invalid grant");
    }
    const std::uint32_t revision = reader.u32();
    const double oracle = reader.f64();
    const double trader = reader.f64();
    const FlowerState state = FlowerState::read(reader);
    Session* session = sessionFor(id);
    net::Connection* connection = listener_.find(id);
    if (!reader.ok() || session == nullptr || connection == nullptr) return;
    s.journal.granted(session->userId, lease, row);
    session->sentRow = row;
    session->sentPatchAck = 0;
    database_.putProgressText(session->userId, std::move(row), false);
    s.leased[session->userId] = id;
    session->lease = lease;
    session->patchAck = 0;
    session->profileRevision = revision;
    session->profileShadow = Session::ProfileShadow{};
    session->toldState.clear();
    session->elsewhereBiome.clear();
    oracleReadyAt_[session->userId] = clockMillis_ + oracle;
    traderReadyAt_[session->userId] = clockMillis_ + trader;
    shEnter(*session, *connection, state);
    // Refused at the door: the row goes straight home.
    if (session->lease != 0 && !session->playing()) shReturnLease(*session, nullptr);
}

// Bring the player into the shard.
// Time O(bytes + T), space O(bytes + S) (expected).
void GameServer::shEnter(Session& session, net::Connection& connection, const FlowerState& state) {
    session.displayName = state.displayName;
    session.spawnChoice = state.spawnChoice;
    session.prestige = state.prestige;
    session.checkpoint = state.checkpoint;
    session.trialFloor = 0;
    session.trialRealm = Realm::Overworld;
    session.adminArenaAdmitted = state.arenaAdmitted;
    session.adminArenaHasReturn = state.arenaReturn;
    session.adminArenaReturnRealm = state.arenaReturnRealm;
    session.adminArenaReturnPosition = state.arenaReturnPosition;
    session.adminArenaReturnChoice = state.arenaReturnChoice;
    const bool confinedToHel = helConfinementRemaining(session) > 0;
    if (confinedToHel) {
        session.spawnChoice.clear();
        session.prestige = false;
    }

    // A returning lease cannot bypass a Dark Mark by carrying an old walk
    // destination. The account row is authoritative across every shard.
    if (state.how == FlowerState::How::Walk && confinedToHel && state.realm != spawnRealmFor(session)) {
        FlowerState redirected = state;
        redirected.how = FlowerState::How::Fresh;
        redirected.realm = spawnRealmFor(session);
        redirected.trialFloor = 0;
        redirected.spawnChoice.clear();
        redirected.prestige = false;
        shReturnLease(session, &redirected);
        return;
    }

    if (state.how != FlowerState::How::Walk) {
        if (state.trialFloor > 0 && !confinedToHel) {
            for (int i = 0; i < kTrialRealmCount; ++i) {
                if (trials_[static_cast<std::size_t>(i)].phase != TrialPhase::Idle) continue;
                session.trialFloor = state.trialFloor;
                session.trialRealm = trialRealm(i);
                break;
            }
            if (session.trialFloor == 0) {
                sendNotice(connection, net::NoticeSeverity::Bad,
                           "Every Trial Grounds instance is currently in use. Please try again.");
                return;
            }
        }
        if (!hosted_.hosts(spawnRealmFor(session))) {
            // The biome left while this flower was on its way to it.
            FlowerState again = state;
            again.realm = spawnRealmFor(session);
            shReturnLease(session, &again);
            return;
        }
        if (spawnPlayer(session, state.how == FlowerState::How::Join) == NULL_ENTITY) {
            sendNotice(connection, net::NoticeSeverity::Bad, "Could not find a spawn point.");
            return;
        }
        if (state.viewWidth > 0) {
            world_.get<PlayerLocation>(session.entity).viewport =
                claimableViewport(world_, session.entity, content(), state.viewWidth, state.viewHeight);
        }
        views_[session.connection].reset();
        if (state.how == FlowerState::How::Join) {
            welcomeIntoWorld(session, connection);
            return;
        }
        sendRealmChange(session, world_.get<Transform>(session.entity).position);
        sendRiftState(connection);
        if (state.dead) onPlayerRevived(session.entity, NULL_ENTITY);
        sendProfile(session, connection);
        return;
    }

    if (!hosted_.hosts(state.realm)) {
        shReturnLease(session, &state);
        return;
    }
    session.realm = state.realm;
    session.arena.reset();
    session.eventKit.reset();
    session.eventRestricted.reset();
    if (state.realm == Realm::Arena) session.arena = startArenaRun(database_.progress(session.userId));
    if (state.realm == kAdminArenaRealm) applyHostedKit(session);
    // The hosted arena's walls are only known here: whoever sent the flower in
    // had a copy of the last one saved.
    const Vec2 at =
        state.realm == kAdminArenaRealm
            ? terrain_->findOpenSpawn(rng_, terrain_->spawnPoint(state.realm), kTileSize, state.realm)
            : terrain_->resolveCircle(state.position, kPlayerBaseRadius, state.realm);
    const Entity body = createPlayerBody(session, state.realm, at);
    restoreHelCorruption(session, body);
    session.entity = body;
    session.stage = SessionStage::Playing;
    session.deathReported = false;
    session.splitReadyAtMillis = clockMillis_ + state.splitLeft;
    session.lastInputSequence = state.inputSequence;

    petals_->restoreRing(world_, content(), body, state.ring, clockMillis_);
    // This life's look and PvP state, as they were where it walked from.
    // serviceDisguises keeps a disguise only while the petal is still worn,
    // and updateReusableCorruption grants no fresh harmless opening to a
    // flower already corrupted.
    if (PlayerVisuals* visuals = world_.tryGet<PlayerVisuals>(body)) {
        if (state.disguiseMob < content().fileMobCount()) {
            visuals->disguiseMob = state.disguiseMob;
            visuals->disguiseRarity = clampLadderRarity(state.disguiseRarity);
        }
        visuals->corrupted = visuals->corrupted || state.corrupted;
        if (state.equippedCorruption < kRarityCount) {
            visuals->equippedCorruption = static_cast<Rarity>(state.equippedCorruption);
        }
        if (state.corruptionHarmlessLeft >= 0.0) {
            visuals->corruptionHarmless = true;
            visuals->corruptionHarmlessUntilMillis = clockMillis_ + state.corruptionHarmlessLeft;
        } else if (visuals->isCorrupted()) {
            visuals->corruptionHarmless = false;
        }
    }
    Health& health = world_.get<Health>(body);
    health.current = health.max * clamp(state.health, 0.0, 1.0);
    health.invulnerableUntilMillis = state.god
                                         ? std::numeric_limits<double>::infinity()
                                         : monotonicMillis() + std::max(0.0, state.invulnerableLeft);
    world_.ensure<ShieldState>(body).amount = std::max(0.0, state.shield);
    if (state.mana > 0.0) world_.ensure<ManaPool>(body).current = state.mana;
    world_.get<Transform>(body).angle = state.angle;
    TeleporterState& pads = world_.ensure<TeleporterState>(body);
    pads.clearCharge();
    pads.cooldownUntilMillis = clockMillis_ + kTeleporterCooldownMillis;
    pads.arriving = true;
    if (state.viewWidth > 0) {
        world_.get<PlayerLocation>(body).viewport =
            claimableViewport(world_, body, content(), state.viewWidth, state.viewHeight);
    }
    if (state.phase) setAdminPhase(session, true);
    if (state.dead) {
        world_.get<Health>(body).current = 0;
        world_.add<Dead>(body, Dead{});
        session.deathReported = true;
    }
    // What the same body did here before it went away: see Session::lastBody.
    if (session.lastBody != NULL_ENTITY && session.lastBodyUserId == session.userId) {
        handOverCredit(session.lastBody, body);
    }
    session.lastBody = NULL_ENTITY;
    session.lastBodyUserId.clear();
    sendRealmChange(session, at);
    sendRiftState(connection);
    sendProfile(session, connection);
    enforceSquadBiome(squadIdOf(session));
    if (const Squad* squad = squads_.forMember(squadIdOf(session))) broadcastSquadUpdate(*squad);
}

// Return the player's lease to the gateway.
// Time O(bytes + items + T), space O(bytes + S) (expected).
void GameServer::shReturnLease(Session& session, const FlowerState* onward) {
    Shard& s = *shard_;
    if (session.lease == 0) return;
    // The frames already queued for it first, with the rows behind them.
    listener_.flush();
    shSendRows();
    const std::string row = database_.progressText(session.userId);
    const std::uint64_t seq = s.journal.returned(session.userId, session.lease, row);
    s.journal.flush();
    ByteWriter w = begin(ToGateway::LeaseReturned);
    w.u64(seq);
    w.u32(session.connection);
    w.str(session.userId);
    w.u32(session.lease);
    w.u32(session.patchAck);
    cluster::writeRowDelta(w, session.sentRow, row, !config_.localShard);
    w.u32(session.profileRevision);
    w.f64(oracleWaitMillis(session.userId));
    w.f64(traderWaitMillis(session.userId));
    w.boolean(onward != nullptr);
    if (onward != nullptr)
        onward->write(w);
    else
        session.checkpoint.write(w);
    shSend(w);
    s.leased.erase(session.userId);
    database_.forgetProgress(session.userId);
    session.lease = 0;
    session.sentRow = std::string{};
    session.toldState.clear();
    session.profileShadow = Session::ProfileShadow{};
    clearProfileDue(session);
}

// Send the chat on the shard.
// Time O(recipients + bytes + T), space O(bytes + S) (including shSendRows() and shSend()).
void GameServer::shSendChat(net::ChatChannel channel, const std::string& author,
                            const std::string& text, std::uint32_t speakerNetId,
                            const std::vector<net::ConnectionId>& recipients) {
    // Behind the rows: what it says somebody found or made is theirs by then.
    shSendRows();
    ByteWriter w = begin(ToGateway::Chat);
    w.u8(static_cast<std::uint8_t>(channel));
    w.str(author);
    w.str(text);
    w.u32(speakerNetId);
    for (net::ConnectionId id : recipients)
        w.u32(id);
    shSend(w);
}

// Forward a notification from the shard.
// Time O(bytes + T), space O(bytes + S) (including shSendRows() and shSend()).
void GameServer::shNotify(const std::string& type, const std::string& message,
                          const std::string& subject) {
    shSendRows();
    ByteWriter w = begin(ToGateway::Notification);
    w.str(type);
    w.str(message);
    w.str(subject);
    shSend(w);
}

// Report a forged Titan to the gateway.
// Time O(bytes + T), space O(bytes + S) (including shSendRows() and shSend()).
void GameServer::shTitanForged(const Session& session, std::uint16_t petalIndex) {
    shSendRows();
    ByteWriter w = begin(ToGateway::TitanForged);
    w.str(session.userId);
    w.str(session.username);
    w.u16(petalIndex);
    shSend(w);
}

// Report a Universal discovery to the gateway.
// Time O(bytes + T), space O(bytes + S) (including shSendRows() and shSend()).
void GameServer::shUniversalFound(const Session& session, std::uint16_t petalIndex) {
    // Behind the rows, as a forge is: the finder's row already holds it.
    shSendRows();
    ByteWriter w = begin(ToGateway::UniversalFound);
    w.str(session.userId);
    w.str(session.username);
    w.u16(petalIndex);
    shSend(w);
}

// Ask the titan holder on the shard.
// Time O(bytes + frames + items), space O(bytes).
void GameServer::shAskTitanHolder(const Session& session, std::uint16_t petalIndex) {
    ByteWriter w = begin(ToGateway::TitanHolder);
    w.u32(session.connection);
    w.u16(petalIndex);
    shSend(w);
}

// Credit the kill on the shard.
// Time O(bytes + frames + items), space O(bytes).
void GameServer::shCreditKill(const std::string& userId, const std::string& mob, Rarity rarity,
                              double stars) {
    ByteWriter w = begin(ToGateway::CreditKill);
    w.str(userId);
    w.str(mob);
    w.u8(static_cast<std::uint8_t>(rarity));
    w.f64(stars);
    shSend(w);
}

// Bank the absent loot on the shard.
// Time O(n^3 + T), space O(bytes + S).
void GameServer::shBankAbsentLoot(const Session* only, double nowMillis) {
    Shard& s = *shard_;
    if (only == nullptr) {
        if (nowMillis < s.nextAbsentLootMillis) return;
        s.nextAbsentLootMillis = nowMillis + 1000.0;
    }
    // Somebody this server knows by their connection, signed in, whose row is
    // not on loan here: they are playing somewhere else, or between lives.
    // Only their Eternal+ drops follow them into their bag.
    // Get the absent.
    // Callback time O(1), space O(1).
    const auto absent = [&](net::ConnectionId owner) -> const Session* {
        if (owner == 0) return nullptr;
        const Session* session = sessionFor(owner);
        if (session == nullptr || session->userId.empty()) return nullptr;
        if (session->lease != 0 || session->playing()) return nullptr;
        return session;
    };
    // Check whether the entry belongs to this shard.
    // Callback time O(1), space O(1).
    const auto mine = [&](const Session* session) {
        return session != nullptr && (only == nullptr || session == only);
    };
    struct Owed {
        std::uint16_t petal;
        Rarity rarity;
        std::uint32_t count;
    };
    std::vector<std::pair<std::string, std::vector<Owed>>> owed;
    // Check whether a reward is still owed.
    // Callback time O(items + strings), space O(1) (amortized).
    const auto owe = [&](const std::string& userId, std::uint16_t petal, Rarity rarity) {
        auto user = std::find_if(owed.begin(), owed.end(),
                                 // Check whether the entry matches.
                                 // Callback time O(1), space O(1).
                                 [&](const auto& entry) { return entry.first == userId; });
        if (user == owed.end()) user = owed.insert(owed.end(), {userId, {}});
        for (Owed& item : user->second) {
            if (item.petal == petal && item.rarity == rarity) {
                ++item.count;
                return;
            }
        }
        user->second.push_back({petal, rarity, 1});
    };
    std::vector<Entity> finished;
    Query<DropItem, Transform> drops{world_};
    // Collect bodies belonging to the player.
    // Callback time O(loot + items + T), space O(S) (amortized).
    drops.each([&](Entity e, DropItem& item, Transform& at) {
        // A free-for-all is nobody's in particular.
        if (item.eligible.empty() || !LootSystem::canAutoPickUp(item.rarity)) return;
        // The ring's loot is the run's, and a run ends at the ring's edge:
        // left lying there, it is not the account's to bank whole.
        if (at.realm == Realm::Arena || at.realm == kAdminArenaRealm || at.realm == kCustomRealm ||
            !content().petalAllowedIn(item.configIndex, at.realm))
            return;
        if (item.singleCopy) {
            // One copy, raced for: it waits while anybody it is reserved for
            // is still here to take it.
            if (!item.pickedUpBy.empty()) return;
            const Session* taker = nullptr;
            for (const LootClaim& claim : item.eligible) {
                if (claim.owner == 0) continue;
                const Session* session = absent(claim.owner);
                if (session == nullptr) return;
                if (taker == nullptr && mine(session)) taker = session;
            }
            if (taker == nullptr) return;
            owe(taker->userId, item.configIndex, item.rarity);
            item.pickedUpBy.emplace_back(NULL_ENTITY, taker->connection);
            finished.push_back(e);
            return;
        }
        bool took = false;
        for (const LootClaim& claim : item.eligible) {
            if (claimed(item.pickedUpBy, claim.body, claim.owner)) continue;
            const Session* session = absent(claim.owner);
            if (!mine(session)) continue;
            owe(session->userId, item.configIndex, item.rarity);
            item.pickedUpBy.push_back(claim);
            took = true;
        }
        if (!took) return;
        const bool done =
            // Check the entry against the requested picked up by and body.
            // Callback time O(claims), space O(1).
            std::all_of(item.eligible.begin(), item.eligible.end(), [&](const LootClaim& claim) {
                return claimed(item.pickedUpBy, claim.body, claim.owner);
            });
        if (done) finished.push_back(e);
    });
    for (const Entity e : finished)
        commands_.destroy(e);
    if (owed.empty()) return;
    // Behind every row this server changed, as any word about a bag is.
    shSendRows();
    for (const auto& [userId, items] : owed) {
        ByteWriter w = begin(ToGateway::CreditLoot);
        w.str(userId);
        w.u16(static_cast<std::uint16_t>(items.size()));
        for (const Owed& item : items) {
            w.str(content().petal(item.petal).id);
            w.u8(static_cast<std::uint8_t>(item.rarity));
            w.u32(item.count);
        }
        shSend(w);
    }
}

// Remove expired temporary admin privileges.
// Time O(bytes + frames + items), space O(bytes).
void GameServer::shTempAdminEnded(net::ConnectionId id) {
    ByteWriter w = begin(ToGateway::TempAdminEnded);
    w.u32(id);
    shSend(w);
}

// Clean up a disconnected shard client.
// Time O(n), space O(bytes).
void GameServer::shClientClosed(net::ConnectionId id) {
    // Its socket here goes with it, and the gateway ends the session.
    if (Session* session = sessionFor(id)) shCloseDoor(*session);
    ByteWriter w = begin(ToGateway::ClientClose);
    w.u32(id);
    shSend(w);
}

// Return idle players to the gateway.
// Time O(sessions + items + T), space O(sessions + S) (including shReturnLease()).
void GameServer::shReturnIdle() {
    std::vector<net::ConnectionId> idle;
    for (const auto& entry : sessions_) {
        if (entry.second.lease != 0 && !entry.second.playing()) idle.push_back(entry.first);
    }
    for (const net::ConnectionId id : idle) {
        if (Session* session = sessionFor(id)) shReturnLease(*session, nullptr);
    }
}

// Apply the incoming changes to the shard.
// Time O(bytes + T), space O(S) (expected).
void GameServer::shPatch(ByteReader& reader) {
    const std::string userId = reader.str();
    const std::uint32_t lease = reader.u32();
    const std::uint32_t seq = reader.u32();
    const Json change = Json::parseOrNull(reader.blob());
    if (!reader.ok()) return;
    const auto lent = shard_->leased.find(userId);
    Session* session = lent != shard_->leased.end() ? sessionFor(lent->second) : nullptr;
    if (session == nullptr || session->lease != lease) return;
    session->patchAck = seq;
    // Banked first, as every edit from outside does: the body is the XP and
    // star authority, and what it has earned since is not in the row yet.
    persistPlayer(*session);
    PlayerRecord& record = database_.progress(userId);
    Json value = playerRecordJson(record);
    applyRowDifference(value, change);
    record = parsePlayerRecord(value);
    // Ahead of the row it is now part of: the gateway's row has this edit, so
    // a recovery (shRecover) must hand back what was done here, not it again.
    shard_->journal.patched(userId, lease, change.dump(0));
    database_.markDirty();
    adminDbRefreshLive(userId);
}

// ---------------------------------------------------------------------------
// Flowers leaving for another server
// ---------------------------------------------------------------------------

// Capture the player's state on the shard.
// Time O(bytes + entities + entries), space O(bytes).
FlowerState GameServer::shCapture(Session& session, FlowerState::How how) {
    FlowerState state;
    state.how = how;
    state.displayName = session.displayName;
    state.spawnChoice = session.spawnChoice;
    state.prestige = session.prestige;
    state.checkpoint = session.checkpoint;
    state.arenaAdmitted = session.adminArenaAdmitted;
    state.arenaReturn = session.adminArenaHasReturn;
    state.arenaReturnRealm = session.adminArenaReturnRealm;
    state.arenaReturnPosition = session.adminArenaReturnPosition;
    state.arenaReturnChoice = session.adminArenaReturnChoice;
    const Entity body = session.entity;
    if (body == NULL_ENTITY || !world_.isAlive(body)) return state;
    if (const Transform* at = world_.tryGet<Transform>(body)) {
        state.realm = at->realm;
        state.position = at->position;
        state.angle = at->angle;
    }
    if (const PlayerLocation* location = world_.tryGet<PlayerLocation>(body)) {
        state.viewWidth = location->viewport.x;
        state.viewHeight = location->viewport.y;
    }
    state.dead = world_.has<Dead>(body);
    if (how != FlowerState::How::Walk) return state;
    if (const Health* health = world_.tryGet<Health>(body)) {
        state.health = health->fraction();
        state.god = std::isinf(health->invulnerableUntilMillis);
        if (!state.god) {
            state.invulnerableLeft = std::max(0.0, health->invulnerableUntilMillis - monotonicMillis());
        }
    }
    if (const ShieldState* shield = world_.tryGet<ShieldState>(body)) state.shield = shield->amount;
    if (const ManaPool* mana = world_.tryGet<ManaPool>(body)) state.mana = mana->current;
    if (const PlayerInput* input = world_.tryGet<PlayerInput>(body)) state.phase = input->adminPhase;
    state.splitLeft = std::max(0.0, session.splitReadyAtMillis - clockMillis_);
    state.inputSequence = session.lastInputSequence;
    state.ring = petals_->captureRing(world_, content(), body, clockMillis_);
    if (const PlayerVisuals* visuals = world_.tryGet<PlayerVisuals>(body)) {
        state.disguiseMob = visuals->disguiseMob;
        state.disguiseRarity = static_cast<std::uint8_t>(rarityIndex(visuals->disguiseRarity));
        state.corrupted = visuals->corrupted;
        state.equippedCorruption = static_cast<std::uint8_t>(rarityIndex(visuals->equippedCorruption));
        if (visuals->corruptionHarmless) {
            state.corruptionHarmlessLeft =
                std::max(0.0, visuals->corruptionHarmlessUntilMillis - clockMillis_);
        }
    }
    return state;
}

// Update the cross to server.
// Time O(bytes + T), space O(bytes + S).
void GameServer::crossToServer(Session& session, Realm realm, Vec2 position) {
    net::Connection* connection = listener_.find(session.connection);
    if (!shard_->reachable[realmIndex(realm)]) {
        if (TeleporterState* pads = world_.tryGet<TeleporterState>(session.entity)) {
            pads->clearCharge();
            pads->cooldownUntilMillis = clockMillis_ + kShutPadMillis;
        }
        if (connection != nullptr) {
            sendNotice(*connection, net::NoticeSeverity::Warning,
                       "The way to " + biomeLabel(biomeOfRealm(realm)) + " is closed right now.");
        }
        return;
    }
    // One body crosses. A split flower is one person going one way.
    endSplit(session, clockMillis_, false);
    persistPlayer(session);
    // The iris closes over the frame from before the jump, as a pad's does.
    sendTeleported(session.entity);
    FlowerState state = shCapture(session, FlowerState::How::Walk);
    state.realm = realm;
    state.position = position;
    despawnPlayer(session, false);
    shReturnLease(session, &state);
    // Reserved Eternal+ drops go with the player.
    shBankAbsentLoot(&session, clockMillis_);
}

// Check the respawn elsewhere.
// Time O(T), space O(S) (including spawnRealmFor() and shCapture()).
bool GameServer::respawnElsewhere(Session& session) {
    if (!shard_ || hosted_.hosts(spawnRealmFor(session))) return false;
    FlowerState state = shCapture(session, FlowerState::How::Fresh);
    state.realm = spawnRealmFor(session);
    // A respawn and not a raising: the far side has nothing to announce.
    state.dead = false;
    if (session.entity != NULL_ENTITY) despawnPlayer(session, false);
    shReturnLease(session, &state);
    shBankAbsentLoot(&session, clockMillis_);
    return true;
}

// ---------------------------------------------------------------------------
// Biomes coming and going
// ---------------------------------------------------------------------------

// Apply the updated hosted game settings.
// Time O(biomes), space O(1).
void GameServer::shHostedChanged() {
    botBiomesReady_ = false;
    botBiomes_.clear();
    botMapCeiling_ = -1;
}

// Start hosting the shard.
// Time O(items + bytes + T), space O(bytes + S) (amortized).
void GameServer::shHost(ByteReader& reader) {
    Shard& s = *shard_;
    Shard::Hosted hosted;
    hosted.biome = reader.str();
    for (int n = reader.u8(); n > 0 && reader.ok(); --n) {
        hosted.realms.push_back(realmFromByte(reader.u8()));
    }
    const std::string drops = reader.blob();
    if (!reader.ok()) return;
    for (const Realm realm : hosted.realms)
        hosted_.realm[realmIndex(realm)] = true;
    shHostedChanged();
    restoreBossClock(hosted.biome, clockMillis_);
    // The Infinite's discovered areas as the gateway has them (sent ahead of
    // this, kBiomeTables). The first restore ran on this server's first tick,
    // before any biome was dealt here, on an empty table; this one adds to it.
    restoreDiscoveredAreas();
    bool found = false;
    const Realm hel = worldMaps_.realmOfId("hel", found);
    for (const Realm realm : hosted.realms) {
        if (found && realm == hel) {
            // Whatever its clock said last, wherever it said it.
            sacrificeReadyMillis_ = -1.0;
            savedSacrificeReadyMillis_ = -1.0;
            sacrificeDrop_ = NULL_ENTITY;
        }
        if (realm == kAdminArenaRealm) {
            initHostedArena();
            sizeBroadphases();
        }
    }
    npcs_->placeMissing(world_, *terrain_, content(), clockMillis_);
    shPlaceDrops(drops);
    std::printf("[cluster] simulating %s\n", hosted.biome.c_str());
    s.hosted.push_back(std::move(hosted));
}

// Release the player from the shard.
// Time O(n + T), space O(bytes + sessions + S) (amortized).
void GameServer::shRelease(const std::string& biome) {
    Shard& s = *shard_;
    const auto found = std::find_if(s.hosted.begin(), s.hosted.end(),
                                    // Check the entry against the requested biome.
                                    // Callback time O(bytes), space O(1).
                                    [&](const Shard::Hosted& h) { return h.biome == biome; });
    if (found == s.hosted.end()) {
        // Nothing to hand over is still an answer: the gateway is waiting.
        ByteWriter w = begin(ToGateway::Released);
        w.str(biome);
        w.blob({});
        shSend(w);
        return;
    }
    const Shard::Hosted hosted = *found;
    s.hosted.erase(found);
    // Its boss clocks as they are, a standing boss's cooldown handed back.
    if (bossClocksRestored_) {
        spawning_->noteStandingBosses(world_, commands_);
        persistBossClocks();
        shSendRows();
    }
    // What was explored since the last periodic persist, ahead of Released.
    persistDiscoveredAreas();
    // Get the leaving.
    // Callback time O(items), space O(1).
    const auto leaving = [&](Realm realm) {
        return std::find(hosted.realms.begin(), hosted.realms.end(), realm) != hosted.realms.end();
    };
    // Everybody in it, as they stand: they come out on the same ground on
    // another server.
    std::vector<net::ConnectionId> going;
    for (const auto& entry : sessions_) {
        if (entry.second.lease != 0 && entry.second.playing() && leaving(entry.second.realm)) {
            going.push_back(entry.first);
        }
    }
    for (const Realm realm : hosted.realms)
        hosted_.realm[realmIndex(realm)] = false;
    for (const net::ConnectionId id : going) {
        Session* session = sessionFor(id);
        if (session == nullptr || !session->playing()) continue;
        endSplit(*session, clockMillis_, false);
        // An arena run or a hosted kit belongs to the server that lent it:
        // settled here, taken up afresh there.
        persistPlayer(*session);
        const FlowerState state = shCapture(*session, FlowerState::How::Walk);
        despawnPlayer(*session, false);
        shReturnLease(*session, &state);
    }
    // A rift opened here leads to a disc that was only ever this server's.
    if (waves_.phase != WavePhase::Idle && leaving(waves_.riftRealm)) closeWaves();
    const std::string drops = shTakeDrops(hosted.realms);
    for (Bot& bot : bots_) {
        if (leaving(bot.realm)) destroyBot(bot);
    }
    bots_.erase(
        // Choose which bots to remove.
        // Callback time O(items), space O(1).
        std::remove_if(bots_.begin(), bots_.end(), [&](const Bot& bot) { return leaving(bot.realm); }),
        bots_.end());
    for (const Realm realm : hosted.realms)
        shClearRealm(realm);
    shHostedChanged();
    commands_.flush();
    savedBossClocks_.erase(std::remove_if(savedBossClocks_.begin(), savedBossClocks_.end(),
                                          // Choose which saved boss clocks to remove.
                                          // Callback time O(bytes), space O(1).
                                          [&](const SavedBossClock& c) { return c.biome == biome; }),
                           savedBossClocks_.end());
    shSendRows();
    ByteWriter w = begin(ToGateway::Released);
    w.str(biome);
    w.blob(drops);
    shSend(w);
    std::printf("[cluster] handed %s over\n", biome.c_str());
}

// Clear the realm on the shard.
// Time O(entities + T), space O(S) (including forgetRealm()).
void GameServer::shClearRealm(Realm realm) {
    std::vector<Entity> gone;
    Query<Transform> everything{world_};
    // Collect matching entities.
    // Callback time O(1), space O(1) (amortized).
    everything.each([&](Entity e, Transform& at) {
        if (at.realm != realm || world_.has<PlayerTag>(e)) return;
        // A petal or a pet goes with its flower, and every flower here has
        // gone through despawnPlayer or destroyBot.
        gone.push_back(e);
    });
    for (const Entity e : gone)
        commands_.destroy(e);
    spawning_->forgetRealm(realm);
}

// Take the drops on the shard.
// Time O(n^2), space O(depth + bytes).
std::string GameServer::shTakeDrops(const std::vector<Realm>& realms) {
    Json list = Json::array();
    Query<DropItem, Transform, Lifetime> drops{world_};
    // Find the matching drop.
    // Callback time O(n), space O(bytes).
    drops.each([&](Entity e, DropItem& item, Transform& at, Lifetime& life) {
        if (std::find(realms.begin(), realms.end(), at.realm) == realms.end()) return;
        // A sacrifice's fake stays behind: it would arrive as a real one.
        const SacrificeRunner* legs = world_.tryGet<SacrificeRunner>(e);
        if (legs != nullptr && legs->decoyOf != NULL_ENTITY) return;
        Json row = Json::object();
        row["petal"] = Json(content().petal(item.configIndex).id);
        row["rarity"] = Json(static_cast<int>(item.rarity));
        row["realm"] = Json(static_cast<int>(at.realm));
        row["x"] = Json(at.position.x);
        row["y"] = Json(at.position.y);
        row["left"] = Json(life.remainingSeconds);
        row["single"] = Json(item.singleCopy);
        row["humans"] = Json(item.humansOnly);
        row["sacrifice"] = Json(e == sacrificeDrop_);
        row["runs"] = Json(world_.has<SacrificeRunner>(e));
        row["notMods"] = Json(item.notForModerators);
        row["heldFor"] = Json(std::max(0.0, item.pickableAtMillis - clockMillis_));
        // Reserved by connection, which is the same number on every server; a
        // claim with none was a bot's, and no bot crosses.
        // Get the owners.
        // Callback time O(claims), space O(1).
        const auto owners = [](const std::vector<LootClaim>& claims) {
            Json out = Json::array();
            for (const LootClaim& claim : claims) {
                if (claim.owner != 0) out.push(Json(static_cast<double>(claim.owner)));
            }
            return out;
        };
        row["reserved"] = Json(!item.eligible.empty());
        row["eligible"] = owners(item.eligible);
        row["taken"] = owners(item.pickedUpBy);
        list.push(std::move(row));
    });
    return list.size() > 0 ? list.dump(0) : std::string();
}

// Place the drops on the shard.
// Time O(n^2 + T), space O(bytes + S).
void GameServer::shPlaceDrops(const std::string& text) {
    if (text.empty()) return;
    const Json list = Json::parseOrNull(text);
    for (const Json& row : list.items()) {
        const std::uint16_t petal = content().petalIndex(row["petal"].asString());
        if (petal == kInvalidIndex) continue;
        // Get the claims.
        // Callback time O(items), space O(items) (amortized).
        const auto claims = [](const Json& owners) {
            std::vector<LootClaim> out;
            for (const Json& owner : owners.items()) {
                out.emplace_back(NULL_ENTITY, static_cast<net::ConnectionId>(owner.asDouble()));
            }
            return out;
        };
        std::vector<LootClaim> eligible = claims(row["eligible"]);
        // Reserved for nobody who can come for it: not a free-for-all.
        if (row["reserved"].asBool() && eligible.empty()) continue;
        const Realm realm = realmFromByte(static_cast<std::uint8_t>(row["realm"].asInt()));
        const Entity drop = loot_->spawnDrop(world_, petal, static_cast<Rarity>(row["rarity"].asInt()),
                                             Vec2{row["x"].asDouble(), row["y"].asDouble()}, realm, {});
        if (drop == NULL_ENTITY) continue;
        DropItem& item = world_.get<DropItem>(drop);
        item.eligible = std::move(eligible);
        item.singleCopy = row["single"].asBool();
        item.humansOnly = row["humans"].asBool();
        item.notForModerators = row["notMods"].asBool();
        if (row["heldFor"].asDouble() > 0.0) item.pickableAtMillis = clockMillis_ + row["heldFor"].asDouble();
        item.pickedUpBy = claims(row["taken"]);
        world_.get<Lifetime>(drop).remainingSeconds = row["left"].asDouble();
        if (row["sacrifice"].asBool()) sacrificeDrop_ = drop;
        if (row["runs"].asBool()) letSacrificeRun(drop, false);
    }
}

// Restore the boss clock.
// Time O(log fields + clocks * bytes), space O(bytes) (amortized).
void GameServer::restoreBossClock(const std::string& biome, double nowMillis) {
    const Json& entry = database_.storedTable("bossClocks")[biome];
    if (!entry.isObject() || !entry["uniqueReadyAt"].isNumber() || !entry["apexReadyAt"].isNumber()) {
        return;
    }
    const double offset = nowMillis - static_cast<double>(database_.nowMillis());
    const double eternal =
        std::min(entry["uniqueReadyAt"].asDouble() + offset, nowMillis + kEternalSpawnCooldownMillis);
    const double apex =
        std::min(entry["apexReadyAt"].asDouble() + offset, nowMillis + kApexSpawnCooldownMaxMillis);
    const double due = entry["apexDueAt"].isNumber()
                           ? std::max(1.0, std::min(entry["apexDueAt"].asDouble() + offset,
                                                    nowMillis + kApexOverdueMaxMillis))
                           : 0.0;
    const auto pending = content().mobIndex(entry["pendingEndlessApex"].asString());
    spawning_->restoreBossClock(biome, eternal, apex, due, pending);
    savedBossClocks_.erase(std::remove_if(savedBossClocks_.begin(), savedBossClocks_.end(),
                                          // Choose which saved boss clocks to remove.
                                          // Callback time O(bytes), space O(1).
                                          [&](const SavedBossClock& c) { return c.biome == biome; }),
                           savedBossClocks_.end());
    savedBossClocks_.push_back(SavedBossClock{biome, eternal, apex, due, pending});
}

// ---------------------------------------------------------------------------
// Clients at this server's own port
// ---------------------------------------------------------------------------
//
// The gateway signs a client in and, when its flower comes here, sends its
// socket here with a ticket (ToServer::Expect, ServerMessage::Redirect). The
// socket says Hello and Attach; from then on it is the session the gateway
// numbered, and nothing between the two passes through anyone else.

// Set up an incoming connection on the shard.
// Time O(bytes), space O(1) (expected).
void GameServer::shDoorOpened(net::Connection& socket) {
    if (shard_->welcomed && socket.path() == net::ws::kReachPath) {
        // The gateway, come round through this server's domain to see that
        // it leads here.
        Shard::Door::Socket reach;
        reach.reach = true;
        shard_->door->sockets[socket.id()] = reach;
        return;
    }
    // Servers link to the gateway, never to one of its servers.
    if (!shard_->welcomed || socket.path() == net::ws::kLinkPath) {
        // Nobody signed in can have been sent here yet: it goes back to the
        // gateway.
        socket.closeGracefully();
        return;
    }
    shard_->door->sockets[socket.id()] = Shard::Door::Socket{};
}

// Process an incoming connection frame on the shard.
// Time O(bytes + T), space O(bytes + S) (expected).
void GameServer::shDoorFrame(net::Connection& socket, ByteReader& reader) {
    Shard& s = *shard_;
    const auto at = s.door->sockets.find(socket.id());
    if (at == s.door->sockets.end() || socket.closing()) return;
    if (at->second.client != 0) {
        shClientFrame(at->second.client, reader);
        return;
    }
    if (at->second.reach) {
        // One nonce of the gateway's, answered with the key over this link's
        // greeting: this server, the one linked now, and nobody without the
        // key. Then nothing more.
        const std::string nonce = reader.str();
        if (reader.ok() && nonce.size() == 32) {
            ByteWriter w;
            w.str(cluster::linkProof(config_.clusterSecret, "reach", nonce, s.greeting.digest()));
            socket.send(w);
        }
        socket.closeGracefully();
        return;
    }
    const auto kind = static_cast<net::ClientMessage>(reader.u8());
    if (!at->second.greeted) {
        // The same handshake as anywhere: this build, this content.
        if (kind != net::ClientMessage::Hello) {
            socket.closeGracefully();
            return;
        }
        const std::uint16_t version = reader.u16();
        const std::uint32_t contentHash = reader.u32();
        const bool attaching = reader.ok() && reader.remaining() > 0 && reader.boolean();
        ByteWriter w;
        const bool ok = reader.ok() && writeWelcome(w, version, contentHash);
        socket.send(w);
        if (!ok) {
            socket.closeGracefully();
            return;
        }
        at->second.greeted = true;
        if (!attaching) {
            // Not sent here: signing in is the gateway's, and it is there --
            // a page served from this port, or a bookmark from before this
            // server was linked. Nothing it says is passed on. Through the
            // proxy to the gateway's proxied hostname; straight to its port
            // only from straight here.
            const bool viaProxy = cameThroughProxy(socket.peer(), socket.forwarded());
            // A public gateway address wins. Otherwise the verified wss
            // endpoint also works when the gateway listens on a private port.
            const bool publicLink = config_.gatewaySecure && !s.gatewayDirectHost.empty() &&
                                    config_.gatewayHost.find('.') != std::string::npos &&
                                    config_.gatewayHost.find_first_not_of("0123456789.") != std::string::npos;
            if (s.gatewayPublicHost.empty() && !publicLink && viaProxy) {
                sendNotice(
                    socket, net::NoticeSeverity::Bad,
                    "This server is part of a larger game, and the game's address is not set up yet.");
            } else {
                ByteWriter there;
                there.u8(static_cast<std::uint8_t>(net::ServerMessage::Redirect));
                if (!s.gatewayPublicHost.empty()) {
                    there.str(s.gatewayPublicHost);
                    there.u16(s.gatewayPublicPort ? s.gatewayPublicPort : 443);
                } else if (publicLink) {
                    there.str(config_.gatewayHost);
                    there.u16(config_.gatewayPort);
                } else {
                    there.str(s.gatewayDirectHost);
                    there.u16(s.gatewayDirectPort);
                }
                there.str("");
                socket.send(there);
            }
            socket.closeGracefully();
        }
        return;
    }
    if (kind != net::ClientMessage::Attach) {
        socket.closeGracefully();
        return;
    }
    const std::string ticket = reader.str();
    if (!reader.ok()) {
        socket.closeGracefully();
        return;
    }
    shAttach(socket, ticket);
}

// Get the shard slot.
// Time O(1), space O(1).
int GameServer::shardSlot() const {
    return shard_ && shard_->welcomed ? shard_->slot : 0;
}

// Take the client.
// Time O(bytes + T), space O(S) (expected).
void GameServer::takeClient(std::unique_ptr<net::Connection> socket, const std::string& ticket,
                            const std::vector<std::vector<std::byte>>& after) {
    if (!shard_ || !shard_->door || !socket) return;
    Shard& s = *shard_;
    net::Connection& taken = s.door->listener.take(std::move(socket));
    // Its Hello was the gateway's to answer, and was answered.
    s.door->sockets[taken.id()].greeted = true;
    shAttach(taken, ticket);
    const net::ConnectionId id = taken.id();
    for (const std::vector<std::byte>& frame : after) {
        net::Connection* now = s.door->listener.find(id);
        if (now == nullptr || now->closing()) return;
        ByteReader reader(frame.data(), frame.size());
        shDoorFrame(*now, reader);
    }
}

// Attach the incoming player to the shard.
// Time O(bytes + items + T), space O(S) (expected).
void GameServer::shAttach(net::Connection& socket, const std::string& ticket) {
    Shard& s = *shard_;
    const auto found = s.expected.find(ticket);
    Session* session = nullptr;
    if (found != s.expected.end()) {
        if (found->second.expiresMillis >= monotonicMillis())
            session = sessionFor(found->second.client);
        s.expected.erase(found);
    }
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Attached));
    if (session == nullptr || !session->expected || session->door != 0) {
        // It goes back to the gateway, which signs it in again.
        w.boolean(false);
        socket.send(w);
        socket.closeGracefully();
        return;
    }
    const net::ConnectionId id = session->connection;
    s.door->sockets[socket.id()].client = id;
    session->door = socket.id();
    session->expected = false;
    w.boolean(true);
    socket.send(w);
    // What was said to it on its way, already behind the lease journal.
    bool sentOn = false;
    for (const std::vector<std::byte>& frame : session->transit) {
        socket.send(frame.data(), frame.size());
        // Sent on again before it got here: nothing after that is this socket's.
        if (!frame.empty() &&
            static_cast<net::ServerMessage>(frame[0]) == net::ServerMessage::Redirect) {
            sentOn = true;
            break;
        }
    }
    session->transit.clear();
    session->transitBytes = 0;
    if (sentOn) {
        shCloseDoor(*session);
        return;
    }
    ByteWriter told = begin(ToGateway::Attached);
    told.u32(id);
    shSend(told);
}

// Clean up a closed connection on the shard.
// Time O(bytes + frames + items), space O(bytes) (expected).
void GameServer::shDoorClosed(net::Connection& socket) {
    Shard& s = *shard_;
    const auto at = s.door->sockets.find(socket.id());
    if (at == s.door->sockets.end()) return;
    const net::ConnectionId id = at->second.client;
    s.door->sockets.erase(at);
    Session* session = id != 0 ? sessionFor(id) : nullptr;
    if (session == nullptr || session->door != socket.id()) return;
    session->door = 0;
    // The client is gone: the gateway ends the session, and says so here.
    ByteWriter w = begin(ToGateway::ClientClose);
    w.u32(id);
    shSend(w);
}

// Close the door on the shard.
// Time O(connections), space O(1) (expected).
void GameServer::shCloseDoor(Session& session) {
    if (session.door == 0 || !shard_->door) return;
    if (net::Connection* socket = shard_->door->listener.find(session.door)) socket->closeGracefully();
    shard_->door->sockets.erase(session.door);
    session.door = 0;
}

// Process a frame from the shard client.
// Time O(T), space O(S) (including onMessage() and shNpcAccess()).
void GameServer::shClientFrame(net::ConnectionId id, ByteReader& reader) {
    Session* session = sessionFor(id);
    net::Connection* client = listener_.find(id);
    if (session == nullptr || client == nullptr || client->closing() || reader.remaining() == 0) return;
    const auto kind = static_cast<net::ClientMessage>(reader.rest()[0]);
    if (kind == net::ClientMessage::Hello || kind == net::ClientMessage::Attach) {
        // A second handshake on a live socket, as handleHello refuses one.
        client->closeGracefully();
        return;
    }
    // Hold the message until the gateway is ready.
    // Callback time O(1), space O(1) (amortized).
    const auto hold = [&] {
        if (session->heldForGateway.size() >= 256) {
            client->closeGracefully();
            return;
        }
        session->heldForGateway.emplace_back(reader.rest(), reader.rest() + reader.remaining());
    };
    // What the flower does is this server's; so is leaving the world with it.
    const bool here = session->lease != 0 && (cluster::whereHandled(kind) == cluster::Where::There ||
                                              kind == net::ClientMessage::LeaveGame);
    if (here) {
        // Behind a purchase whose answer it may need -- but a flower still
        // steers while it shops.
        if (session->awaitingGateway && kind != net::ClientMessage::Input &&
            kind != net::ClientMessage::Ping) {
            hold();
            return;
        }
        onMessage(*client, reader);
        // A title pick or Ready can follow LeaveGame in this very same read.
        // Return the checkpoint before forwarding any of those lobby frames.
        if (kind == net::ClientMessage::LeaveGame && !session->playing())
            shReturnLease(*session, nullptr);
        return;
    }
    // The gateway's to answer. Everything sent before it has been carried
    // out here; the rows it may be about go ahead of it on the link.
    const bool awaits = cluster::awaitsGateway(kind) && session->lease != 0;
    if (awaits && session->awaitingGateway) {
        hold();
        return;
    }
    const std::uint8_t access = awaits ? shNpcAccess(*session) : 0;
    shSendRows();
    ByteWriter w(reader.remaining() + 8);
    w.u8(static_cast<std::uint8_t>(ToGateway::FromClient));
    w.u32(id);
    w.u8(access);
    w.raw(reader.rest(), reader.remaining());
    shSend(w);
    if (awaits) session->awaitingGateway = true;
}

// Get the door backlog bytes on the shard.
// Time O(connections), space O(1).
std::size_t GameServer::shDoorBacklogBytes(const Session& session) const {
    if (session.door == 0 || !shard_ || !shard_->door) return 0;
    const net::Connection* socket = shard_->door->listener.find(session.door);
    return socket != nullptr ? socket->backlogBytes() : 0;
}

// Deliver messages on the shard.
// Time O(items + T), space O(S) (amortized).
void GameServer::shDeliver(net::ConnectionId id, const std::byte* data, std::size_t size) {
    Session* session = sessionFor(id);
    if (session == nullptr || size == 0) return;
    const auto kind = static_cast<net::ServerMessage>(data[0]);
    if ((session->door != 0 || session->expected) &&
        (kind == net::ServerMessage::SquadUpdate || kind == net::ServerMessage::SquadInviteReceived)) {
        // The gateway does not see this frame, and its squad commands go to
        // wherever the squad is.
        ByteWriter note = begin(ToGateway::SquadNote);
        note.u32(id);
        note.u8(static_cast<std::uint8_t>(kind));
        note.u8(size > 1 ? static_cast<std::uint8_t>(data[1]) : 0);
        shSend(note);
    }
    if (session->door != 0) {
        net::Connection* socket = shard_->door ? shard_->door->listener.find(session->door) : nullptr;
        if (socket == nullptr) return;
        socket->send(data, size);
        if (static_cast<net::ServerMessage>(data[0]) == net::ServerMessage::Redirect) {
            // Sent on elsewhere: this was the last of this socket.
            shCloseDoor(*session);
        }
        return;
    }
    if (session->expected) {
        // On its way here: kept for it.
        if (session->transitBytes + size > cluster::kMaxTransitBytes) {
            session->transit.clear();
            session->transitBytes = 0;
            session->expected = false;
            return;
        }
        session->transit.emplace_back(data, data + size);
        session->transitBytes += size;
        return;
    }
    // A client whose socket is elsewhere -- in a squad here, or answered by an
    // admin command run here: the gateway knows where.
    ByteWriter w(size + 8);
    w.u8(static_cast<std::uint8_t>(ToGateway::ClientFrame));
    w.u32(id);
    w.raw(data, size);
    shSend(w);
}

// Check whether the shard is hosting the market.
// Time O(log fields + bytes + entities), space O(1).
bool GameServer::shAtMarket(Session& session) {
    // Banked first: what the body earned is in the row the gateway spends.
    if (session.playing()) persistPlayer(session);
    const bool standing =
        session.playing() && world_.isAlive(session.entity) && !world_.has<Dead>(session.entity);
    const Transform* at = standing ? world_.tryGet<Transform>(session.entity) : nullptr;
    if (at == nullptr) return false;
    if (npcs_->findService(world_, NpcService::Market, at->position, at->realm,
                           kNpcServiceReach + kNpcServiceSlack) != NULL_ENTITY) {
        session.marketAccess = true;
    }
    return session.marketAccess && session.controlling == 0 && session.controlledBy == 0 &&
           !session.arena && !session.eventKit;
}

// Get the NPC access on the shard.
// Time O(log fields + bytes + entities), space O(1).
std::uint8_t GameServer::shNpcAccess(Session& session) {
    std::uint8_t access = shAtMarket(session) ? cluster::kAtMarket : 0;
    // The roll is not remembered as the market is: standing there now is the
    // whole of it, as at the trader.
    const bool standing =
        session.playing() && world_.isAlive(session.entity) && !world_.has<Dead>(session.entity);
    const Transform* at = standing ? world_.tryGet<Transform>(session.entity) : nullptr;
    if (at != nullptr && npcs_->findService(world_, NpcService::KillCoins, at->position, at->realm,
                                            kNpcServiceReach + kNpcServiceSlack) != NULL_ENTITY) {
        access |= cluster::kAtKillCoins;
    }
    return access;
}

// Restore the shard after a disconnect.
// Time O(rows * bytes + T), space O(bytes + S).
void GameServer::shRecover(std::uint64_t taken) {
    Shard& s = *shard_;
    // Whatever the gateway has is not to be numbered again.
    s.journal.startFrom(taken);
    s.journal.taken(taken);
    const std::vector<cluster::LeaseJournal::Recovery> rows = s.journal.unacknowledged(taken);
    // Every lease the journal knows of ended with the link: what is handed
    // over now is all of them will ever hand over.
    s.journal.closeAll();
    if (rows.empty()) return;
    std::printf("[cluster] handing the gateway %zu row%s it never took\n", rows.size(),
                rows.size() == 1 ? "" : "s");
    ByteWriter w = begin(ToGateway::Recovered);
    w.u64(s.journal.lastSeq());
    w.u16(static_cast<std::uint16_t>(std::min<std::size_t>(rows.size(), 0xFFFF)));
    for (std::size_t i = 0; i < rows.size() && i < 0xFFFF; ++i) {
        w.str(rows[i].user);
        w.blob(rows[i].base);
        w.blob(rows[i].row);
    }
    shSend(w);
}

// Remove the player from the shard.
// Time O(bytes + nodes * log fields), space O(bytes + depth).
void GameServer::shLeave() {
    if (config_.membership.role != cluster::Membership::Role::Shard) {
        std::fprintf(stderr, "[cluster] asked to leave, but --role shard says to stay\n");
        return;
    }
    cluster::Membership m = config_.membership;
    m.role = cluster::Membership::Role::Alone;
    std::string error;
    if (!relink(std::move(m), error))
        std::fprintf(stderr, "[cluster] could not leave: %s\n", error.c_str());
}

// ---------------------------------------------------------------------------
// Squads
// ---------------------------------------------------------------------------
//
// A squad works one biome, and a biome is one server's, so a squad lives on
// the server its biome is on and the code that keeps it is the single
// server's. What is left over is a squad whose only body walks to another
// server: it goes along.

// Report each new contributor once and an empty user when the root goes away.
void GameServer::shReportUniversalDamage(Entity root, const std::string& userId) {
    if (!userId.empty()) shard_->reportedUniversals.insert(root);
    ByteWriter w = begin(ToGateway::UniversalDamage);
    w.u64(root);
    w.str(userId);
    shSend(w);
}

// Prepare a squad to leave the shard.
// Time O(members * bytes + T), space O(bytes + S) (amortized).
void GameServer::shSquadLeaving(net::ConnectionId id, const std::string& toBiome) {
    Session* session = sessionFor(id);
    if (session == nullptr) return;
    const SquadMemberId me = squadIdOf(*session);
    Squad* squad = squads_.forMember(me);
    if (squad == nullptr) return;
    std::string here;
    for (const SquadMemberId& member : squad->members) {
        if (member == me) continue;
        const std::string biome = biomeOfEntity(squadEntityOf(member));
        if (!biome.empty()) here = biome;
    }
    net::Connection* connection = listener_.find(id);
    if (!here.empty() && here != toBiome) {
        departSquad(*session, connection, squadDisplayName(me));
        if (connection != nullptr) {
            sendNotice(*connection, net::NoticeSeverity::Warning,
                       "You left your squad by leaving " + biomeLabel(here) +
                           ". A squad cannot span biomes.");
        }
        return;
    }
    cluster::SquadState moved;
    moved.id = squad->id;
    moved.isPublic = squad->isPublic;
    moved.leader = squad->leader.connection;
    for (const SquadMemberId& member : squad->members) {
        if (!member.bot()) moved.members.push_back(member.connection);
    }
    squads_.disband(moved.id);
    listener_.flush();
    ByteWriter w = begin(ToGateway::SquadMoved);
    w.u32(id);
    moved.write(w);
    shSend(w);
}

// Handle a squad arriving on the shard.
// Time O(members + bytes + T), space O(bytes + S) (amortized).
void GameServer::shSquadArrived(const cluster::SquadState& state) {
    Squad squad;
    squad.id = state.id;
    squad.isPublic = state.isPublic;
    for (const net::ConnectionId member : state.members) {
        const SquadMemberId who = SquadMemberId::ofSession(member);
        if (sessionFor(member) == nullptr || squads_.forMember(who) != nullptr) continue;
        if (hasUniversalDamage(who)) {
            if (auto* peer = squadConnection(who)) sendSquadUpdate(*peer, nullptr);
            continue;
        }
        squad.members.push_back(who);
        if (member == state.leader) squad.leader = who;
    }
    if (squad.members.empty()) return;
    if (!squad.leader.valid()) squad.leader = squad.members.front();
    if (const Squad* placed = squads_.adopt(std::move(squad))) broadcastSquadUpdate(*placed);
}

// ---------------------------------------------------------------------------
// Once a tick
// ---------------------------------------------------------------------------

// Advance the shard by one tick.
// Time O(n^2 + T), space O(bytes + S) (expected, amortized).
void GameServer::shTick(double) {
    Shard& s = *shard_;
    const double now = monotonicMillis();
    shServiceCopy(now);
    for (auto it = s.expected.begin(); it != s.expected.end();) {
        it = it->second.expiresMillis < now ? s.expected.erase(it) : std::next(it);
    }
    if (!s.welcomed) return;
    for (auto it = s.reportedUniversals.begin(); it != s.reportedUniversals.end();) {
        if (isStanding(world_, *it) && world_.has<UniversalDamageLedger>(*it)) {
            ++it;
        } else {
            shReportUniversalDamage(*it, {});
            it = s.reportedUniversals.erase(it);
        }
    }
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (session.lease == 0 || !session.playing()) continue;
        cluster::ClientState state;
        state.playing = true;
        state.dead = world_.has<Dead>(session.entity);
        state.split = session.split();
        state.arena = session.arena != nullptr;
        state.eventKit = session.eventKit != nullptr;
        state.controlled = session.controlling != 0 || session.controlledBy != 0;
        state.realm = session.realm;
        if (const NetId* id = world_.tryGet<NetId>(session.entity)) state.netId = id->value;
        if (const PlayerProgress* live = world_.tryGet<PlayerProgress>(session.entity)) {
            state.level = live->level;
        }
        ByteWriter told;
        state.write(told);
        // The waits are durations, different every tick: told when something
        // else is, and compared without them.
        if (told.buffer() == session.toldState) continue;
        session.toldState = told.buffer();
        state.oracleWait = oracleWaitMillis(session.userId);
        state.traderWait = traderWaitMillis(session.userId);
        ByteWriter w = begin(ToGateway::ClientState);
        w.u32(session.connection);
        state.write(w);
        shSend(w);
    }
    if (now >= s.nextHeartbeatMillis) {
        s.nextHeartbeatMillis = now + cluster::kLinkHeartbeatMillis;
        shSend(begin(ToGateway::Heartbeat));
    }
    if (now < s.nextStatsMillis) return;
    s.nextStatsMillis = now + kStatsIntervalMillis;
    cluster::ServerStats stats;
    stats.tickMillis = s.tickMillis;
    std::array<cluster::ServerStats::RealmLoad, kMaxRealms> loads{};
    Query<PlayerTag, Transform> flowers{world_};
    // Count matching flowers.
    // Callback time O(1), space O(1).
    flowers.each([&](Entity e, PlayerTag&, Transform& at) {
        if (!world_.has<Dead>(e)) ++loads[realmIndex(at.realm)].flowers;
    });
    for (const auto& entry : sessions_) {
        if (entry.second.playing()) ++loads[realmIndex(entry.second.realm)].humans;
    }
    Query<MobTag, Transform, MobType> mobs{world_};
    // Process each mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobTag&, Transform& at, MobType& type) {
        cluster::ServerStats::RealmLoad& load = loads[realmIndex(at.realm)];
        ++load.mobs;
        if (rarityIndex(type.rarity) >= rarityIndex(Rarity::Eternal) && !world_.has<Pet>(e)) {
            load.boss = true;
        }
    });
    for (int i = 0; i < kMaxRealms; ++i) {
        cluster::ServerStats::RealmLoad& load = loads[static_cast<std::size_t>(i)];
        if (load.flowers == 0 && load.mobs == 0) continue;
        load.realm = static_cast<Realm>(i);
        stats.realms.push_back(load);
    }
    for (const SpawnSystem::BiomeBossClock& clock : spawning_->bossClocks()) {
        if (!clock.scattered) continue;
        const bool ours = std::any_of(s.hosted.begin(), s.hosted.end(),
                                      // Check the entry against the requested biome.
                                      // Callback time O(bytes), space O(1).
                                      [&](const Shard::Hosted& h) { return h.biome == clock.biome; });
        if (!ours) continue;
        stats.clocks.push_back({clock.biome, clock.eternalReadyMillis - clockMillis_,
                                clock.apexReadyMillis - clockMillis_});
    }
    ByteWriter w = begin(ToGateway::Stats);
    stats.write(w);
    shSend(w);
}

// Announce by place.
// Time O(n + T), space O(bytes + sessions + S) (amortized).
void GameServer::announceByPlace(const std::string& here, const std::string& elsewhere,
                                 const std::function<bool(const Session&)>& isHere) {
    if (shard_) {
        shSendRows();
        ByteWriter w = begin(ToGateway::Announce);
        w.str(here);
        w.str(elsewhere);
        std::vector<net::ConnectionId> present;
        for (const auto& entry : sessions_) {
            if (entry.second.lease != 0 && isHere(entry.second)) present.push_back(entry.first);
        }
        w.u16(static_cast<std::uint16_t>(present.size()));
        for (const net::ConnectionId id : present)
            w.u32(id);
        shSend(w);
        return;
    }
    for (auto& entry : sessions_) {
        if (!entry.second.authenticated()) continue;
        net::Connection* connection = listener_.find(entry.first);
        if (connection == nullptr) continue;
        sendChatTo(*connection, net::ChatChannel::System, "", isHere(entry.second) ? here : elsewhere);
    }
}

} // namespace flix
