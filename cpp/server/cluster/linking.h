#pragma once
// A server on its own, being linked to another: GameServer::Door, where it is
// dialled (its own game port, by a server's WebSocket at /link), and
// GameServer::Probe, where it dials. The methods are GameServer's
// (server/cluster/linking.cpp).

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <map>
#include <string>

#include "server/cluster/link.h"
#include "server/cluster/membership.h"
#include "server/game_server.h"
#include "shared/net/transport.h"

namespace flix {

/// The servers dialling this one's game port to join it: sockets of the game's
/// own listener opened as a WebSocket at /link. They have no session.
struct GameServer::Door {
    // Initialize the door.
    // Time O(1), space O(1).
    explicit Door(GameServer& server) : owner(server) {}
    static constexpr std::size_t kMaxDiallers = 32;

    struct Dialler {
        cluster::Greeting greeting;
        std::string digest;
        std::string nonce;
        bool greeted = false;
        double sinceMillis = 0;
    };

    GameServer& owner;
    std::map<net::ConnectionId, Dialler> diallers;
    /// Somebody is joining: when to become a gateway, a moment after they were
    /// told they may, or -1.
    double openingAtMillis = -1;
};

struct GameServer::Probe : net::TransportHandler {
    // Initialize the probe.
    // Time O(1), space O(1).
    explicit Probe(GameServer& server) : owner(server) {
        // A WebSocket at /link on the other server's game port, plainly
        // whatever certificate it has.
        dialer.serverLink = true;
    }
    // Handle a new connection.
    // Time O(bytes + frames), space O(bytes).
    void onConnect(net::Connection&) override { owner.probeOpened(); }
    // Process an incoming message.
    // Time O(bytes + items + frames), space O(bytes + items).
    void onMessage(net::Connection&, ByteReader& reader) override { owner.probeMessage(reader); }
    // Clean up after a disconnect.
    // Time O(bytes), space O(bytes).
    void onDisconnect(net::Connection&, const std::string& reason) override {
        // The refusal that came first is the reason, and this only its end.
        if (verdict.empty()) verdict = reason.empty() ? "the connection was lost" : reason;
    }

    GameServer& owner;
    net::Dialer dialer;
    cluster::Greeting greeting;
    cluster::LinkCipher cipher;
    cluster::Membership wanted;
    /// Whoever asked, if still there to be told.
    net::ConnectionId admin = 0;
    double untilMillis = 0;
    bool ready = false;
    std::string verdict;
};

} // namespace flix
