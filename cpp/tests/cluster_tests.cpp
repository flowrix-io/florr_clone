// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "client/net_client.h"
#include "pickup_fixture.h"
#include "server/cluster/host.h"
#include "server/cluster/lease_journal.h"
#include "server/cluster/link.h"
#include "server/cluster/membership.h"
#include "server/cluster/placement.h"
#include "server/cluster/replication_codec.h"
#include "server/cluster/row_merge.h"
#include "server/game_server.h"
#include "server_harness.h"
#include "server/systems/spawning.h"
#include "shared/ecs/components/bounty.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/drop.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/loadout.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/components/universal.h"
#include "shared/ecs/query.h"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace flix;

// Sharding: one gateway, servers that each simulate some of the biomes, and
// players who are meant to notice nothing. cpp/docs/ARCHITECTURE.md, "Sharding".

namespace {

using flix::testsupport::GameServerPeer;
using flix::testsupport::HarnessFiles;
using flix::testsupport::seedStack;
using flix::testsupport::seedUser;

constexpr const char* kPassword = "password7";

/// A gateway and its servers, all real, all in this process, joined by the
/// sockets they would be joined by anywhere else.
struct Cluster {
    HarnessFiles files;
    GameServer gateway;
    std::vector<std::unique_ptr<GameServer>> servers;
    /// Each server's own port, in `servers`' order.
    std::vector<std::uint16_t> serverPorts;
    std::uint16_t port = 0;
    std::uint16_t linkPort = 0;
    double clock = 0;
    bool ready = false;

    // Initialize the cluster.
    // Time O(bytes + T), space O(bytes + S).
    Cluster(const char* name, int count, const std::function<void(const std::string&)>& seed = {},
            const std::function<void(ServerConfig&)>& configure = {})
        : files(name) {
        if (seed) seed(files.dbPath);
        ServerConfig config;
        config.dataDir = flix::testsupport::dataDir();
        config.databasePath = files.dbPath;
        config.worldSeed = 12345;
        config.botCount = 0;
        config.passwordCost = crypto::kBcryptMinCost;
        config.hourlyRifts = false;
        config.role = ServerConfig::Role::Gateway;
        config.clusterSecret = "a secret between servers";
        config.expectedShards = count;
        if (configure) configure(config);
        std::string error;
        bool up = false;
        for (std::uint16_t candidate = 47200; candidate < 47240 && !up; ++candidate) {
            config.port = candidate;
            up = gateway.start(config, error);
        }
        if (!up) {
            std::printf("  cluster could not start a gateway: %s\n", error.c_str());
            return;
        }
        port = config.port;
        // Servers dial the game's own port.
        linkPort = config.port;
        for (int i = 0; i < count; ++i) addServer(std::string(1, static_cast<char>('A' + i)));
        // Check whether the biome has the expected server.
        // Callback time O(servers + T), space O(S) (including serverOfBiome()).
        ready = stepUntil({}, [&] {
            // Check whether the servers are linked.
            // Callback time O(1), space O(1).
            const auto linked = [](const auto& s) { return s->linked(); };
            if (!std::all_of(servers.begin(), servers.end(), linked)) return false;
            return !gateway.serverOfBiome("garden").empty() && !gateway.serverOfBiome("desert").empty();
        });
    }

    /// `publicHost`: the proxied hostname its players are sent to (on its own
    /// port here, where there is no proxy to answer on the gateway's).
    /// Add the server.
    /// Time O(items + bytes + T), space O(bytes + S) (including dataDir() and start()).
    GameServer& addServer(const std::string& name, const std::string& secret = "a secret between servers",
                          const std::string& copyPath = "", const std::string& publicHost = "") {
        ServerConfig config;
        config.copyPath = copyPath;
        config.publicHost = publicHost;
        config.dataDir = flix::testsupport::dataDir();
        config.worldSeed = 999;
        config.botCount = 0;
        config.hourlyRifts = false;
        config.role = ServerConfig::Role::Shard;
        config.clusterSecret = secret;
        config.gatewayPort = linkPort;
        config.shardName = name;
        // Its own port, which its players are sent to: the gateway relays
        // none of their traffic.
        servers.push_back(std::make_unique<GameServer>());
        std::string error;
        bool up = false;
        for (std::uint16_t candidate = static_cast<std::uint16_t>(port + 200); !up && candidate < port + 260;
             ++candidate) {
            config.port = candidate;
            if (!publicHost.empty()) config.publicPort = candidate;
            up = servers.back()->start(config, error);
            if (!up) servers.back() = std::make_unique<GameServer>();
        }
        CHECK(up);
        serverPorts.push_back(config.port);
        return *servers.back();
    }

    // Advance all servers and clients in the test cluster.
    // Time O(ticks * (clients + servers * stepCost)), space O(peakState).
    void step(int ticks, std::vector<NetClient*> clients) {
        for (int i = 0; i < ticks; ++i) {
            for (NetClient* c : clients) c->poll(0);
            gateway.serviceNetwork(1);
            for (auto& s : servers) s->serviceNetwork(1);
            clock += net::kTickMillis;
            for (auto& s : servers) s->tick(clock);
            gateway.serviceNetwork(1);
            gateway.tick(clock);
            for (NetClient* c : clients) c->poll(1);
        }
    }

    // Run the cluster until the expected state is reached.
    // Time O(ticks * (clients + servers * stepCost)), space O(peakState).
    template <class F>
    bool stepUntil(std::vector<NetClient*> clients, F done, int maxTicks = 600) {
        for (int i = 0; i < maxTicks; ++i) {
            step(1, clients);
            if (done()) return true;
        }
        return false;
    }

    /// The server simulating `biome`.
    /// Find the server.
    /// Time O(servers * bytes + T), space O(S) (including serverOfBiome()).
    GameServer* serverFor(const std::string& biome) {
        const std::string name = gateway.serverOfBiome(biome);
        for (std::size_t i = 0; i < servers.size(); ++i) {
            if (name == std::string(1, static_cast<char>('A' + i))) return servers[i].get();
        }
        return nullptr;
    }

    // Sign in to the game.
    // Time O(bytes + T), space O(bytes + S).
    bool signIn(NetClient& client, const char* name) {
        client.contentHash = content().contentHash();
        if (!client.connect("127.0.0.1", port)) return false;
        // Check whether the client is ready.
        // Callback time O(1), space O(1).
        if (!stepUntil({&client}, [&] { return client.status() == NetClient::Status::Ready; })) return false;
        client.requestLogin(name, kPassword);
        // Check whether the client is signed in.
        // Callback time O(1), space O(1).
        return stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; });
    }

    /// A client whose socket went with its server: back at the gateway, it
    /// signs in again, as the app does on a reconnection.
    /// Sign in again.
    /// Time O(items + bytes + T), space O(items + bytes + S) (including stepUntil() and requestLogin()).
    bool signInAgain(NetClient& client, const char* name, std::vector<NetClient*> all = {}) {
        all.push_back(&client);
        // Check whether the client reconnected.
        // Callback time O(1), space O(1).
        if (!stepUntil(all, [&] { return client.reconnected; }, 3000)) return false;
        client.reconnected = false;
        client.requestLogin(name, kPassword);
        // Check whether the client is signed in.
        // Callback time O(1), space O(1).
        return stepUntil(all, [&] { return client.status() == NetClient::Status::LoggedIn; });
    }

    // Join the game.
    // Time O(items + T), space O(items + S) (including joinGame() and stepUntil()).
    bool join(NetClient& client, std::vector<NetClient*> all, const std::string& door = "") {
        all.push_back(&client);
        client.joinGame(1920, 1080, door, "flower");
        // Check whether the client is in the game.
        // Callback time O(1), space O(1).
        return stepUntil(all, [&] { return client.status() == NetClient::Status::Playing; });
    }

    // Look up the realm.
    // Time O(bytes), space O(bytes).
    Realm realm(const char* map) {
        bool found = false;
        return gateway.worldMaps().realmOfId(map, found);
    }
};

/// Two servers that between them hold the garden and the desert apart.
/// Check the separation between the bodies.
/// Time O(bytes + T), space O(bytes + S).
bool apart(Cluster& c) {
    if (!c.ready) return false;
    if (c.gateway.serverOfBiome("garden") != c.gateway.serverOfBiome("desert")) return true;
    const std::string other = c.gateway.serverOfBiome("garden") == "A" ? "B" : "A";
    std::string why;
    if (!c.gateway.moveBiome("desert", other, why)) return false;
    // Check whether the biome has the expected server.
    // Callback time O(T), space O(S) (including serverOfBiome()).
    return c.stepUntil({}, [&] { return c.gateway.serverOfBiome("desert") == other; });
}

// Build a stack for the test.
// Time O(stacks + bytes), space O(bytes).
int stacked(const NetClient& client, const char* petal, Rarity rarity) {
    const std::uint16_t index = content().petalIndex(petal);
    int total = 0;
    for (const auto& stack : client.profile().inventory) {
        if (stack.petalIndex == index && stack.rarity == rarity) total += static_cast<int>(stack.count);
    }
    return total;
}

// Get the owned.
// Time O(bytes + log fields), space O(bytes).
int owned(Cluster& c, const char* user, const char* key, Rarity rarity) {
    const Account* account = c.gateway.database().findUser(user);
    const PlayerRecord* record = c.gateway.database().findProgress(account->id);
    return record != nullptr ? record->itemCount(rarity, key) : 0;
}

// Check for the expected chat message.
// Time O(bytes^2), space O(1).
bool heard(const NetClient& client, const std::string& text) {
    for (const auto& line : client.chat()) {
        if (line.text.find(text) != std::string::npos) return true;
    }
    return false;
}

// Set up the two.
// Time O(bytes + slots + T), space O(bytes + slots + S).
void seedTwo(const std::string& path) {
    seedUser(path, "alice", kPassword);
    seedUser(path, "bobby", kPassword);
    seedUser(path, "admin1", kPassword, true);
    seedStack(path, "alice", "petal_rose", Rarity::Common, 40);
    Database db;
    std::string error;
    db.load(path, error);
    PlayerRecord& record = db.progress(db.findUser("alice")->id);
    record.loadout.assign(kLoadoutSlots, std::nullopt);
    for (int i = 0; i < 3; ++i) {
        StoredItem basic;
        basic.petalType = "basic";
        record.loadout[static_cast<std::size_t>(i)] = basic;
    }
    db.markDirty();
    db.save();
}

} // namespace

// ---------------------------------------------------------------------------
// The placement rules
// ---------------------------------------------------------------------------

// Check that no server is ever dealt every biome.
// Time O(n^2), space O(biomes + items + servers).
TEST(no_server_is_ever_dealt_every_biome) {
    using namespace cluster;
    for (int servers = 1; servers <= 4; ++servers) {
        for (int biomes = 1; biomes <= 9; ++biomes) {
            std::vector<BiomeLoad> loads(static_cast<std::size_t>(biomes));
            for (int i = 0; i < biomes; ++i) loads[static_cast<std::size_t>(i)].cost = i;
            std::vector<int> count(static_cast<std::size_t>(servers), 0);
            for (const Move& m : placeOrphans(loads, std::vector<ServerLoad>(static_cast<std::size_t>(servers)))) {
                ++count[static_cast<std::size_t>(m.to)];
            }
            for (const int n : count) CHECK(n < biomes);
            // And with anybody to share with, nothing is left over.
            int placed = 0;
            for (const int n : count) placed += n;
            if (servers > 1 && biomes > 1) CHECK_EQ(placed, biomes);
        }
    }
}

// Check that a dead servers biomes go to the quietest survivors.
// Time O(n^2), space O(biomes + items + servers).
TEST(a_dead_servers_biomes_go_to_the_quietest_survivors) {
    using namespace cluster;
    std::vector<BiomeLoad> loads{{0, 5.0}, {1, 9.0}, {2, 1.0}, {0, 4.0}};
    std::vector<ServerLoad> servers{{false}, {true}, {true}};
    const std::vector<Move> moves = placeOrphans(loads, servers);
    CHECK_EQ(moves.size(), std::size_t{2});
    for (const Move& m : moves) CHECK_EQ(m.to, 2);
}

// Check that a biome with people in it moves only off a struggling server.
// Time O(servers + biomes), space O(servers).
TEST(a_biome_with_people_in_it_moves_only_off_a_struggling_server) {
    using namespace cluster;
    std::vector<BiomeLoad> loads{{0, 10.0, 8}, {0, 6.0, 4}, {1, 1.0, 1}};
    std::vector<ServerLoad> calm{{true, 10.0}, {true, 2.0}};
    CHECK_EQ(rebalance(loads, calm).biome, -1);
    std::vector<ServerLoad> hot{{true, kOverloadedTickMillis + 5.0}, {true, 2.0}};
    const Move move = rebalance(loads, hot);
    CHECK_EQ(move.biome, 1);
    CHECK_EQ(move.to, 1);
    // Nor one with a boss standing in it, however hot.
    loads[0].pinned = loads[1].pinned = true;
    CHECK_EQ(rebalance(loads, hot).biome, -1);
}

// Check that an empty biome is moved to even the load and then left alone.
// Time O(servers + biomes), space O(servers).
TEST(an_empty_biome_is_moved_to_even_the_load_and_then_left_alone) {
    using namespace cluster;
    std::vector<BiomeLoad> loads{{0, 4.0}, {0, 4.0}, {0, 4.0}, {1, 1.0}};
    const std::vector<ServerLoad> servers(2);
    Move move = rebalance(loads, servers);
    CHECK(move.biome >= 0 && move.biome < 3);
    loads[static_cast<std::size_t>(move.biome)].server = 1;
    CHECK_EQ(rebalance(loads, servers).biome, -1);
}

// ---------------------------------------------------------------------------
// Two owners of one row
// ---------------------------------------------------------------------------

// Check that a row edited on both sides keeps both edits.
// Time O(n + T), space O(nodes + bytes + S).
TEST(a_row_edited_on_both_sides_keeps_both_edits) {
    const Json base = Json::parseOrNull(
        R"({"totalXP":100,"stars":50,"inventory":{"common":{"petal_rose":5,"petal_bone":2}},)"
        R"("loadout":[null,{"petalType":"basic"}],"equippedSkinId":"a"})");
    // The gateway sells two roses and equips a skin...
    Json sold = base;
    sold["stars"] = Json(80);
    sold["inventory"]["common"]["petal_rose"] = Json(3);
    sold["equippedSkinId"] = Json("b");
    // ...while the flower picks one up, loses its bones and gains XP.
    Json played = base;
    played["totalXP"] = Json(130);
    played["inventory"]["common"]["petal_rose"] = Json(6);
    played["inventory"]["common"].erase("petal_bone");

    Json merged = played;
    applyRowDifference(merged, rowDifference(base, sold));
    const Json& m = merged;
    CHECK_EQ(m["totalXP"].asInt(), 130);
    CHECK_EQ(m["stars"].asInt(), 80);
    CHECK_EQ(m["inventory"]["common"]["petal_rose"].asInt(), 4);
    CHECK(!m["inventory"]["common"].contains("petal_bone"));
    CHECK_EQ(m["equippedSkinId"].asString(), std::string("b"));
    CHECK(rowDifference(base, base).isNull());
}

// Check that a stack given or emptied crosses as an amount.
// Time O(nodes + log fields + T), space O(nodes + S).
TEST(a_stack_given_or_emptied_crosses_as_an_amount) {
    const Json empty = Json::parseOrNull(R"({"inventory":{}})");
    const Json full = Json::parseOrNull(R"({"inventory":{"rare":{"petal_rose":7}}})");
    Json row = full;
    applyRowDifference(row, rowDifference(full, empty));
    CHECK_EQ(std::as_const(row)["inventory"]["rare"]["petal_rose"].asInt(), 0);
    row = full;
    applyRowDifference(row, rowDifference(empty, full));
    CHECK_EQ(std::as_const(row)["inventory"]["rare"]["petal_rose"].asInt(), 14);
    // Spending what the other side already spent leaves none, not a debt.
    Json spent = empty;
    applyRowDifference(spent, rowDifference(full, empty));
    CHECK_EQ(std::as_const(spent)["inventory"]["rare"]["petal_rose"].asInt(), 0);
}

// ---------------------------------------------------------------------------
// The link
// ---------------------------------------------------------------------------

// Check that a flower state survives the link.
// Time O(items^2 + bytes + slots * items), space O(bytes) (amortized).
TEST(a_flower_state_survives_the_link) {
    cluster::FlowerState s;
    s.how = cluster::FlowerState::How::Walk;
    s.realm = static_cast<Realm>(5);
    s.position = {1234.5678901, 99999.125};
    s.spawnChoice = "desert:1";
    s.checkpoint.used = 1;
    s.checkpoint.origin = RealmPoint{{111, 222}, s.realm};
    s.health = 0.375;
    s.inputSequence = 77;
    s.ring.push_back({3, 4, true, 1250.0, 0.5, {10.f, 0.f}});
    s.ring.back().terminalForm = 27;
    s.ring.back().terminalDeployed = true;
    ByteWriter w;
    s.write(w);
    ByteReader r(w.buffer());
    const cluster::FlowerState back = cluster::FlowerState::read(r);
    CHECK(r.ok() && r.remaining() == 0);
    CHECK(back.how == s.how && back.realm == s.realm);
    CHECK_EQ(back.position.x, s.position.x);
    CHECK_EQ(back.spawnChoice, s.spawnChoice);
    CHECK_EQ(back.checkpoint.used, 1);
    CHECK(back.checkpoint.origin && back.checkpoint.origin->realm == s.realm &&
          back.checkpoint.origin->position == s.checkpoint.origin->position);
    CHECK_EQ(back.ring.size(), std::size_t{1});
    CHECK_EQ(back.ring[0].reloadLeft, 1250.0);
    CHECK_EQ(back.ring[0].terminalForm, 27u);
    CHECK(back.ring[0].terminalDeployed);
    CHECK_EQ(back.ring[0].grainsLeft.size(), std::size_t{2});
    CHECK_EQ(back.disguiseMob, std::uint16_t{0xFFFF});
    CHECK(!back.corrupted && back.corruptionHarmlessLeft < 0.0);
}

// Check that a disguise and a corruption survive the link.
// Time O(items^2 + bytes + slots * items), space O(bytes).
TEST(a_disguise_and_a_corruption_survive_the_link) {
    cluster::FlowerState s;
    s.how = cluster::FlowerState::How::Walk;
    s.disguiseMob = 12;
    s.disguiseRarity = 3;
    s.corrupted = true;
    s.equippedCorruption = 9;
    s.corruptionHarmlessLeft = 4500.0;
    ByteWriter w;
    s.write(w);
    ByteReader r(w.buffer());
    const cluster::FlowerState back = cluster::FlowerState::read(r);
    CHECK(r.ok() && r.remaining() == 0);
    CHECK_EQ(back.disguiseMob, std::uint16_t{12});
    CHECK_EQ(back.disguiseRarity, std::uint8_t{3});
    CHECK(back.corrupted);
    CHECK_EQ(back.equippedCorruption, std::uint8_t{9});
    CHECK_EQ(back.corruptionHarmlessLeft, 4500.0);
}

// Check that a server without the secret is given nothing.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_server_without_the_secret_is_given_nothing) {
    Cluster c("cluster-secret", 2);
    CHECK(c.ready);
    GameServer& stranger = c.addServer("stranger", "a guess");
    c.step(60, {});
    CHECK(!stranger.linked());
}

// ---------------------------------------------------------------------------
// The game
// ---------------------------------------------------------------------------

TEST(cluster_restarts_restore_dungeon_key_progress_for_the_same_server) {
    Cluster c("cluster-key", 2);
    if (!c.ready) { CHECK(false); return; }
    const auto kill = [](GameServer& s, int count) {
        return testsupport::apexKeyDrops(s.world(), GameServerPeer::loot(s), content(), count);
    };
    CHECK_EQ(kill(*c.servers[0], 2), 0);
    CHECK_EQ(kill(*c.servers[1], 5), 0);
    CHECK(c.stepUntil({}, [&] {
        const auto& saved = c.gateway.database().storedTable("dungeonKeyProgress");
        return saved["name:A"].asInt(-1) == 2 && saved["name:B"].asInt(-1) == 5;
    }));
    c.servers.back()->shutdown();
    c.servers.pop_back();
    c.serverPorts.pop_back();
    c.step(5, {});
    GameServer& replacement = c.addServer("B");
    CHECK(c.stepUntil({}, [&] {
        return replacement.database().storedTable("dungeonKeyProgress")["local"].asInt(-1) == 5;
    }));
    CHECK_EQ(kill(replacement, 1), 1);
    CHECK(c.stepUntil({}, [&] {
        const auto& saved = c.gateway.database().storedTable("dungeonKeyProgress");
        return saved["name:A"].asInt(-1) == 2 && saved["name:B"].asInt(-1) == 0;
    }));
}

// Check that every biome has one server and no server has them all.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(every_biome_has_one_server_and_no_server_has_them_all) {
    Cluster c("cluster-deal", 3);
    CHECK(c.ready);
    std::set<std::string> used;
    for (const std::string& biome : c.gateway.biomeNames()) {
        const std::string server = c.gateway.serverOfBiome(biome);
        CHECK(!server.empty());
        used.insert(server);
        int hosts = 0;
        for (auto& s : c.servers) {
            for (const MapData& map : c.gateway.worldMaps().maps()) {
                if (map.prestige() || map.biome() != biome || map.id() != biome) continue;
                if (s->hostsRealm(map.realm())) ++hosts;
            }
        }
        if (biome == "garden" || biome == "desert" || biome == "ocean") CHECK_EQ(hosts, 1);
    }
    CHECK_EQ(used.size(), std::size_t{3});
    std::string why;
    CHECK(!c.gateway.hostsRealm(Realm::Overworld));
}

TEST(a_pipelined_gateway_attach_never_overtakes_the_welcome) {
    Cluster c("cluster-attach-order", 2, seedTwo);
    CHECK(c.ready);
    struct Returning : net::TransportHandler {
        bool welcomed = false;
        bool answered = false;
        void onConnect(net::Connection& connection) override {
            ByteWriter hello;
            hello.u8(static_cast<std::uint8_t>(net::ClientMessage::Hello));
            hello.u16(net::kProtocolVersion);
            hello.u32(content().contentHash());
            hello.boolean(true);
            connection.send(hello);
            ByteWriter attach;
            attach.u8(static_cast<std::uint8_t>(net::ClientMessage::Attach));
            attach.str("expired-ticket");
            connection.send(attach);
        }
        void onMessage(net::Connection&, ByteReader& reader) override {
            const auto message = static_cast<net::ServerMessage>(reader.u8());
            if (message == net::ServerMessage::Welcome) welcomed = true;
            if (message == net::ServerMessage::Attached) {
                CHECK(welcomed);
                CHECK(!reader.boolean() && reader.ok());
                answered = true;
            }
        }
    } visitor;
    net::Dialer dialer;
    std::string error;
    CHECK(dialer.connect("127.0.0.1", c.port, error));
    CHECK(c.stepUntil({}, [&] {
        dialer.poll(visitor, 1);
        return visitor.answered;
    }));
}

// Check that a player joins moves and sees mobs through the gateway.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_player_joins_moves_and_sees_mobs_through_the_gateway) {
    Cluster c("cluster-play", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return alice.view().self().netId != 0; }));
    CHECK(GameServerPeer::bodyOf(*c.serverFor("garden"), "alice") != NULL_ENTITY);
    CHECK(GameServerPeer::bodyOf(*c.serverFor("desert"), "alice") == NULL_ENTITY);
    CHECK(GameServerPeer::bodyOf(c.gateway, "alice") == NULL_ENTITY);

    const Vec2 from = alice.view().self().position;
    for (int i = 0; i < 30; ++i) {
        net::InputFrame input;
        input.sequence = static_cast<std::uint32_t>(i + 1);
        input.moveAngle = 0.0;
        input.moveStrength = 1.0;
        alice.sendInput(input);
        c.step(1, {&alice});
    }
    CHECK((alice.view().self().position - from).length() > 50.0);

    alice.leaveGame();
    // Check the expected lease count.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return c.gateway.leaseCount() == 0; }));
    CHECK(GameServerPeer::bodyOf(*c.serverFor("garden"), "alice") == NULL_ENTITY);
    // And back in, through another door, on the other server.
    CHECK(c.join(alice, {}, "desert"));
    // Check whether the player has the expected body.
    // Callback time O(T), space O(S) (including bodyOf() and serverFor()).
    CHECK(c.stepUntil({&alice}, [&] {
        return GameServerPeer::bodyOf(*c.serverFor("desert"), "alice") != NULL_ENTITY;
    }));
}

// Check that what a flower earns on a server is the gateways at once.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(what_a_flower_earns_on_a_server_is_the_gateways_at_once) {
    Cluster c("cluster-earn", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    GameServer& garden = *c.serverFor("garden");
    const Entity body = GameServerPeer::bodyOf(garden, "alice");
    garden.world().get<PlayerProgress>(body).totalXp += 5000.0;
    GameServerPeer::record(garden, "alice").addItem(Rarity::Rare, "petal_bone", 3);
    c.step(10, {&alice});
    const Account* account = c.gateway.database().findUser("alice");
    CHECK_NEAR(c.gateway.database().findProgress(account->id)->totalXp, 5000.0, 1.0);
    CHECK_EQ(owned(c, "alice", "petal_bone", Rarity::Rare), 3);
    // The server goes without a word. Nothing that was shown is lost.
    GameServerPeer::cutLink(garden);
    c.step(5, {&alice});
    CHECK_EQ(owned(c, "alice", "petal_bone", Rarity::Rare), 3);
}

// Check that a craft and a purchase back to back spend the same bag once.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_craft_and_a_purchase_back_to_back_spend_the_same_bag_once) {
    // Set up the test scenario.
    // Callback time O(T), space O(S) (including seedTwo() and load()).
    Cluster c("cluster-fence", 2, [](const std::string& path) {
        seedTwo(path);
        Database db;
        std::string error;
        db.load(path, error);
        db.progress(db.findUser("alice")->id).stars = 1e6;
        db.markDirty();
        db.save();
    });
    CHECK(apart(c));
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    const std::uint16_t rose = content().petalIndex("rose");
    // The craft is the garden server's, the purchase the gateway's: both, and
    // a second craft behind them, in one flush.
    alice.requestCraft(rose, Rarity::Common, 40);
    alice.requestBuyPetal(rose, Rarity::Common);
    alice.requestCraft(rose, Rarity::Common, 40);
    // Check the shop transaction result.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return alice.shopOutcome().pending; }));
    c.step(20, {&alice});
    // Forty went in, whatever came back of them; one was bought on top.
    const Account* account = c.gateway.database().findUser("alice");
    const PlayerRecord* row = c.gateway.database().findProgress(account->id);
    CHECK(row->stars < 1e6);
    CHECK(owned(c, "alice", "petal_rose", Rarity::Common) <= 5);
    CHECK(owned(c, "alice", "petal_rose", Rarity::Common) >= 1);
    // And both ends, and the client, agree.
    GameServer& garden = *c.serverFor("garden");
    CHECK_EQ(GameServerPeer::record(garden, "alice").itemCount(Rarity::Common, "petal_rose"),
             owned(c, "alice", "petal_rose", Rarity::Common));
    CHECK_EQ(stacked(alice, "rose", Rarity::Common), owned(c, "alice", "petal_rose", Rarity::Common));
    CHECK_NEAR(garden.world().get<PlayerProgress>(GameServerPeer::bodyOf(garden, "alice")).stars,
               row->stars, 0.5);
}

TEST(checkpoint_survives_continue_and_abandon_game_through_the_gateway) {
    Cluster c("cluster-checkpoint", 2, seedTwo);
    NetClient alice;
    CHECK(c.ready && c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}, "computer"));
    const Realm realm = c.realm("computer");
    const MapData* map = c.gateway.worldMaps().forRealm(realm);
    CHECK(map != nullptr);
    if (!map) return;
    const auto& bands = map->elements();
    const auto band = std::find_if(bands.begin(), bands.end(), [](const MapElement& zone) {
        return zone.isSpawnBand() && zone.checkpoint;
    });
    CHECK(band != bands.end());
    if (band == bands.end()) return;
    Rng rng{1337};
    Vec2 origin;
    CHECK(map->spawnInElement(*band, rng, c.gateway.terrain(), origin));
    const auto crossing = map->checkpointSpawn(origin, c.gateway.terrain());
    CHECK(crossing);
    if (!crossing) return;

    for (int attempt = 1; attempt <= 4; ++attempt) {
        GameServer* host = c.serverFor("computer");
        CHECK(host != nullptr);
        if (!host) return;
        World& world = host->world();
        const Entity body = GameServerPeer::bodyOf(*host, "alice");
        world.get<Transform>(body).position = origin;
        // A death, then two live exits. Both paths share the two returns.
        if (attempt == 1) {
            world.get<Health>(body).current = 0;
            world.add<Dead>(body, Dead{});
            CHECK(c.stepUntil({&alice}, [&] { return alice.dead(); }));
        }
        alice.leaveGame();
        if (attempt == 4) {
            // Switching immediately after abandoning may share a packet with LeaveGame.
            alice.setTitlePick("garden");
            alice.setTitlePick("computer");
        }
        CHECK(c.stepUntil({&alice}, [&] { return c.gateway.leaseCount() == 0; }));
        CHECK(c.join(alice, {}, "computer"));
        CHECK(c.stepUntil({&alice}, [&] { return alice.selfPlaced(); }));
        const Vec2 arrival = alice.view().self().position;
        if (attempt <= 2)
            CHECK(distance(arrival, *crossing) < kTileSize);
        else
            CHECK(map->playerSpawn("computer")->contains(arrival));
    }
}

// Check that a pad to another servers biome carries the flower across.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_pad_to_another_servers_biome_carries_the_flower_across) {
    Cluster c("cluster-cross", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    // Past the reload every slot of a new flower owes.
    // Check whether the player has the expected body.
    // Callback time O(T), space O(S) (including serverFor() and bodyOf()).
    CHECK(c.stepUntil({&alice}, [&] {
        GameServer& server = *c.serverFor("garden");
        return server.world().get<Loadout>(GameServerPeer::bodyOf(server, "alice")).spawned.size() == 3;
    }));
    GameServer& garden = *c.serverFor("garden");
    GameServer& desert = *c.serverFor("desert");
    const Entity before = GameServerPeer::bodyOf(garden, "alice");
    alice.sendChat("/rot-speed 0.25");
    CHECK(c.stepUntil({&alice}, [&] {
        return garden.world().get<PlayerInput>(before).petalSpinFraction == 0.25;
    }));
    Health& health = garden.world().get<Health>(before);
    health.invulnerableUntilMillis = 0;
    health.current = health.max * 0.5;
    garden.world().get<PlayerProgress>(before).totalXp = 12345.0;
    const Realm to = c.realm("desert");
    const Vec2 at = c.gateway.terrain().spawnPoint(to);
    CHECK(GameServerPeer::carry(garden, "alice", to, at));
    // Check whether the player has the expected body.
    // Callback time O(sessions * bytes), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return GameServerPeer::bodyOf(desert, "alice") != NULL_ENTITY; }));
    CHECK(GameServerPeer::bodyOf(garden, "alice") == NULL_ENTITY);
    const Entity after = GameServerPeer::bodyOf(desert, "alice");
    CHECK(desert.world().get<Transform>(after).realm == to);
    CHECK((desert.world().get<Transform>(after).position - at).length() < 300.0);
    CHECK(desert.world().get<Health>(after).fraction() < 0.7);
    CHECK_NEAR(desert.world().get<PlayerProgress>(after).totalXp, 12345.0, 1.0);
    CHECK_NEAR(desert.world().get<PlayerInput>(after).petalSpinFraction, 0.25, 1e-9);
    // Check which realm the client sees.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return alice.view().realm() == to && alice.view().self().netId != 0; }));
    CHECK(alice.status() == NetClient::Status::Playing);
    CHECK_EQ(c.gateway.leaseCount(), std::size_t{1});
    // Petals that were out are out again without serving a reload.
    c.step(3, {&alice});
    CHECK_EQ(desert.world().get<Loadout>(GameServerPeer::bodyOf(desert, "alice")).spawned.size(),
             std::size_t{3});
    CHECK_NEAR(alice.view().self().petalSpinFraction, 0.25, 1e-6);
    alice.setPetalSpinFraction(0.75);
    CHECK(c.stepUntil({&alice}, [&] { return alice.view().self().petalSpinFraction == 0.75; }));
    CHECK_NEAR(desert.world().get<PlayerInput>(after).petalSpinFraction, 0.75, 1e-9);
}

// A corrupted flower stays corrupted on the next server, inside the same
// harmless opening: walking through a pad neither cures it nor buys it a
// fresh one.
// Check that a corrupted flower stays corrupted across servers.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_corrupted_flower_stays_corrupted_across_servers) {
    Cluster c("cluster-corrupt", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    // Check whether the player has the expected body.
    // Callback time O(T), space O(S) (including serverFor() and bodyOf()).
    CHECK(c.stepUntil({&alice}, [&] {
        GameServer& server = *c.serverFor("garden");
        return GameServerPeer::bodyOf(server, "alice") != NULL_ENTITY;
    }));
    GameServer& garden = *c.serverFor("garden");
    GameServer& desert = *c.serverFor("desert");
    PlayerVisuals& visuals = garden.world().get<PlayerVisuals>(GameServerPeer::bodyOf(garden, "alice"));
    visuals.corrupted = true;
    visuals.corruptionHarmless = true;
    visuals.corruptionHarmlessUntilMillis = GameServerPeer::clockMillis(garden) + 4000.0;
    const Realm to = c.realm("desert");
    CHECK(GameServerPeer::carry(garden, "alice", to, c.gateway.terrain().spawnPoint(to)));
    // Check whether the player has the expected body.
    // Callback time O(sessions * bytes), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return GameServerPeer::bodyOf(desert, "alice") != NULL_ENTITY; }));
    const Entity after = GameServerPeer::bodyOf(desert, "alice");
    if (after == NULL_ENTITY) return;
    const PlayerVisuals& there = desert.world().get<PlayerVisuals>(after);
    CHECK(there.corrupted);
    CHECK(there.corruptionHarmless);
    CHECK(there.corruptionHarmlessUntilMillis - GameServerPeer::clockMillis(desert) <= 4000.0);
}

// Check that a flower that crosses servers starts its ping and server stats over.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_flower_that_crosses_servers_starts_its_ping_and_server_stats_over) {
    Cluster c("cluster-cross-stats", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    alice.sendPing();
    // Check whether the server replied to a ping.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return alice.averagePingMillis() > 0; }));
    const std::uint32_t epoch = alice.serverEpoch();

    GameServer& garden = *c.serverFor("garden");
    GameServer& desert = *c.serverFor("desert");
    const Realm to = c.realm("desert");
    CHECK(GameServerPeer::carry(garden, "alice", to, c.gateway.terrain().spawnPoint(to)));
    // Check which realm the client sees.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return alice.view().realm() == to && alice.view().self().netId != 0; }));
    CHECK(GameServerPeer::bodyOf(desert, "alice") != NULL_ENTITY);
    // Another server: what the debug panel averaged over the last one goes,
    // and the round trips are timed against the new one alone.
    CHECK(alice.serverEpoch() != epoch);
    CHECK_EQ(alice.averagePingMillis(), 0.0);
    alice.sendPing();
    // Check whether the server replied to a ping.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return alice.averagePingMillis() > 0; }));
}

TEST(webhooks_reach_the_gateway_once_from_a_playing_flower) {
    std::vector<std::string> events;
    Cluster c("cluster-webhooks", 2, seedTwo, [&](ServerConfig& config) {
        config.webhookMask = [] { return 3; };
        config.publishWebhook = [&](const std::string& type, const std::string& json) {
            events.push_back(type);
            const Json data = Json::parseOrNull(json);
            if (type == "chat.message") CHECK_EQ(data["text"].asString(), "hello across the water");
            if (type == "craft.result") CHECK_EQ(data["player"].asString(), "alice");
        };
    });
    if (!apart(c)) { CHECK(false); return; }
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    alice.sendChat("hello across the water");
    alice.requestCraft(content().petalIndex("rose"), Rarity::Common, 40);
    CHECK(c.stepUntil({&alice}, [&] { return events.size() >= 2; }));
    c.step(10, {&alice});
    CHECK_EQ(events.size(), std::size_t(2));
    CHECK_EQ(std::count(events.begin(), events.end(), "chat.message"), 1);
    CHECK_EQ(std::count(events.begin(), events.end(), "craft.result"), 1);
}

// Check that global chat reaches every server and local chat stays put.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(global_chat_reaches_every_server_and_local_chat_stays_put) {
    Cluster c("cluster-chat", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice, bobby;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.signIn(bobby, "bobby"));
    CHECK(c.join(alice, {&bobby}));
    CHECK(c.join(bobby, {&alice}, "desert"));
    alice.sendChat("hello across the water");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return heard(bobby, "hello across the water"); }));
    c.step(30, {&alice, &bobby});
    alice.sendChat("/l only over here");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return heard(alice, "only over here"); }));
    c.step(10, {&alice, &bobby});
    CHECK(!heard(bobby, "only over here"));
    c.step(30, {&alice, &bobby});
    alice.sendChat("/w bobby psst");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return heard(bobby, "psst"); }));
}

// Check that chat deletion on a shard reaches the original audience.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(chat_deletion_on_a_shard_reaches_the_original_audience) {
    Cluster c("cluster-delete-chat", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice, bobby, admin;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.signIn(bobby, "bobby"));
    CHECK(c.signIn(admin, "admin1"));
    CHECK(c.join(alice, {&admin, &bobby}));
    CHECK(c.join(admin, {&alice, &bobby}));
    CHECK(c.join(bobby, {&alice, &admin}, "desert"));
    const std::vector<NetClient*> all{&alice, &admin, &bobby};
    // Local chat only reaches the speaker's viewport. Independent garden
    // spawns can be several screens apart.
    GameServer* garden = c.serverFor("garden");
    CHECK(garden != nullptr);
    if (!garden) return;
    const Entity speaker = GameServerPeer::bodyOf(*garden, "alice");
    const Entity listener = GameServerPeer::bodyOf(*garden, "admin1");
    CHECK(speaker != NULL_ENTITY && listener != NULL_ENTITY);
    if (speaker == NULL_ENTITY || listener == NULL_ENTITY) return;
    World& world = garden->world();
    const auto& from = world.get<Transform>(speaker);
    int x = 0, y = 0;
    CHECK(garden->terrain().nearestOpenTile({from.position.x + 150.0, from.position.y}, x, y, from.realm));
    world.get<Transform>(listener).position = Terrain::tileCenter(x, y);
    c.step(3, all);
    alice.sendChat("/l garden only");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil(all, [&] { return heard(admin, "garden only") && heard(alice, "garden only"); }));
    CHECK(!heard(bobby, "garden only"));
    // Read the admin reply to the removal request.
    // Callback time O(bytes^2 + items + T), space O(items + S).
    const auto remove = [&](const std::string& text) {
        for (const auto& line : admin.chat()) {
            if (line.text == text) admin.deleteChat(line.messageId);
        }
        // Check for the expected chat message.
        // Callback time O(bytes^2), space O(1).
        return c.stepUntil(all, [&] {
            return !heard(admin, text) && !heard(alice, text) && !heard(bobby, text);
        });
    };
    CHECK(remove("garden only"));
    CHECK(admin.chatBubbles().all().empty());
    bobby.sendChat("both shores");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil(all, [&] { return heard(admin, "both shores") && heard(bobby, "both shores"); }));
    CHECK(remove("both shores"));
}

// Check that universal spawns use one gateway clock across admins on different shards.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(universal_spawns_use_one_gateway_clock_across_admins_on_different_shards) {
    // Create the test account.
    // Callback time O(bytes + T), space O(bytes + S) (including seedTwo() and seedUser()).
    Cluster c("cluster-universal", 2, [](const std::string& path) {
        seedTwo(path);
        seedUser(path, "admin2", kPassword, true);
    });
    CHECK(apart(c));
    if (!c.ready) return;
    NetClient first, second;
    CHECK(c.signIn(first, "admin1"));
    CHECK(c.signIn(second, "admin2"));
    CHECK(c.join(first, {&second}));
    CHECK(c.join(second, {&first}, "desert"));
    first.sendChat("/admin universal spawn");
    second.sendChat("/admin universal spawn");
    // Check whether the database reflects the change.
    // Callback time O(log fields), space O(1).
    CHECK(c.stepUntil({&first, &second}, [&] {
        return c.gateway.database().storedTable("universalSpawn")["placed"].asBool();
    }));
    c.step(12, {&first, &second});
    const Json saved = c.gateway.database().storedTable("universalSpawn");
    CHECK(!saved["pending"].asBool());
    CHECK(saved["readyAt"].asDouble() > c.gateway.database().nowMillis() + 71.0 * 60 * 60 * 1000);
    int roots = 0;
    for (const auto& server : c.servers) {
        Query<UniversalEvent> mobs{server->world()};
        // Inspect each mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, UniversalEvent& event) { roots += event.root == e; });
    }
    CHECK_EQ(roots, 1);
    CHECK(heard(first, "Universal cooldown:") || heard(second, "Universal cooldown:"));
    CHECK_EQ(c.gateway.database().storedTable("notifications").size(), std::size_t(1));
    second.requestNotifications(20, 0);
    // Check whether the notification list has updated.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&first, &second}, [&] { return !second.notifications().empty(); }));
    CHECK(second.notifications().front().message.find("A Universal ") == 0);
    second.sendChat("/admin universal spawn");
    c.step(15, {&first, &second});
    CHECK_EQ(c.gateway.database().storedTable("universalSpawn")["requestId"].asString(),
             saved["requestId"].asString());
}

// Check that universal selected mob crosses the gateway to its native shard.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(universal_selected_mob_crosses_the_gateway_to_its_native_shard) {
    Cluster c("cluster-universal-choice", 2, seedTwo);
    if (!apart(c)) { CHECK(false); return; }
    NetClient admin;
    CHECK(c.signIn(admin, "admin1"));
    CHECK(c.join(admin, {}, "desert"));
    GameServer* garden = c.serverFor("garden");
    GameServer* desert = c.serverFor("desert");
    CHECK(garden != nullptr);
    CHECK(desert != nullptr);
    CHECK(garden != desert);
    if (garden == nullptr || desert == nullptr) return;
    CHECK(GameServerPeer::bodyOf(*desert, "admin1") != NULL_ENTITY);

    admin.sendChat("/admin universal spawn not_a_real_mob");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&admin}, [&] { return heard(admin, "Unknown mob"); }));
    CHECK(c.gateway.database().storedTable("universalSpawn").isNull());
    // The command begins on the desert shard, the gateway owns the choice
    // and cooldown, and the exact selected species is sent to the garden.
    admin.sendChat("/admin universal spawn BeE");
    // Check whether the database reflects the change.
    // Callback time O(log fields), space O(1).
    CHECK(c.stepUntil({&admin}, [&] {
        return c.gateway.database().storedTable("universalSpawn")["placed"].asBool();
    }));
    const Json saved = c.gateway.database().storedTable("universalSpawn");
    CHECK_EQ(saved["mob"].asString(), std::string("bee"));
    CHECK_EQ(saved["realm"].asInt(), static_cast<int>(realmIndex(c.realm("garden"))));
    CHECK(!saved["pending"].asBool());
    int roots = 0;
    for (const auto& server : c.servers) {
        Query<UniversalEvent, MobType, Transform> mobs{server->world()};
        // Check each mob against the expected state.
        // Callback time O(bytes), space O(bytes).
        mobs.each([&](Entity entity, UniversalEvent& event, MobType& type, Transform& transform) {
            if (event.root != entity) return;
            ++roots;
            CHECK(server.get() == garden);
            CHECK_EQ(content().mob(type.configIndex).id, std::string("bee"));
            CHECK_EQ(type.rarity, Rarity::Universal);
            CHECK_EQ(transform.realm, c.realm("garden"));
        });
    }
    CHECK_EQ(roots, 1);
    CHECK_EQ(c.gateway.database().storedTable("notifications").size(), std::size_t(1));
    CHECK(c.gateway.database().storedTable("notifications")[0]["message"].asString().find(
              "A Universal Bee ") == 0);
    admin.sendChat("/admin universal spawn ladybug");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&admin}, [&] { return heard(admin, "Universal cooldown:"); }));
    CHECK_EQ(c.gateway.database().storedTable("universalSpawn").dump(), saved.dump());
}

// Check that universal bypass crosses shards without overwriting an in flight normal spawn.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(universal_bypass_crosses_shards_without_overwriting_an_in_flight_normal_spawn) {
    // Create the test account.
    // Callback time O(bytes + T), space O(bytes + S) (including seedTwo() and seedUser()).
    Cluster c("cluster-universal-bypass", 2, [](const std::string& path) {
        seedTwo(path);
        seedUser(path, "admin2", kPassword, true);
    });
    if (!apart(c)) { CHECK(false); return; }
    NetClient first, second;
    CHECK(c.signIn(first, "admin1"));
    CHECK(c.signIn(second, "admin2"));
    CHECK(c.join(first, {&second}));
    CHECK(c.join(second, {&first}, "desert"));
    GameServer* garden = c.serverFor("garden");
    CHECK(garden != nullptr);
    if (!garden) return;
    // Get the roots.
    // Callback time O(servers * mobs), space O(1).
    const auto roots = [&] {
        int count = 0;
        for (const auto& server : c.servers) {
            Query<UniversalEvent> mobs{server->world()};
            // Inspect each mob.
            // Callback time O(1), space O(1).
            mobs.each([&](Entity entity, UniversalEvent& event) { count += event.root == entity; });
        }
        return count;
    };

    // Both requests leave their players' shards before either result comes
    // back: one normal clock reservation and one separate bypass record.
    first.sendChat("/admin universal spawn bee");
    second.sendChat("/admin universal bypass bee");
    // Check whether the database reflects the change.
    // Callback time O(log fields), space O(1).
    CHECK(c.stepUntil({&first, &second}, [&] {
        return c.gateway.database().storedTable("notifications").size() == 2;
    }));
    CHECK_EQ(roots(), 2);
    const Json normal = c.gateway.database().storedTable("universalSpawn");
    CHECK(normal["placed"].asBool());
    CHECK(!normal["pending"].asBool());
    CHECK_EQ(c.gateway.database().storedTable("universalBypassRequests").size(), std::size_t{0});
    // Completion updates the gateway's database before its reply crosses
    // the shard link and reaches this client on a later network step.
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&first, &second}, [&] {
        return heard(second, "normal Universal cooldown is unchanged");
    }));

    second.sendChat("/admin universal bypass Soldier Ant");
    // Check whether the database reflects the change.
    // Callback time O(log fields), space O(1).
    CHECK(c.stepUntil({&first, &second}, [&] {
        return c.gateway.database().storedTable("notifications").size() == 3;
    }));
    CHECK_EQ(roots(), 3);
    CHECK_EQ(c.gateway.database().storedTable("universalSpawn").dump(), normal.dump());
    CHECK_EQ(c.gateway.database().storedTable("universalBypassRequests").size(), std::size_t{0});

    // Re-delivery of the older normal request, after two bypass requests,
    // must use its remembered result instead of spawning another boss.
    GameServerPeer::deliverUniversalSpawn(*garden, normal["requestId"].asString(),
                                          content().mobIndex("bee"), c.realm("garden"));
    c.step(5, {&first, &second});
    CHECK_EQ(roots(), 3);
    CHECK_EQ(c.gateway.database().storedTable("notifications").size(), std::size_t{3});
    CHECK_EQ(c.gateway.database().storedTable("universalSpawn").dump(), normal.dump());

    // A biome moving before delivery can make the chosen host refuse. Its
    // failed bypass result clears only that bypass, never the normal clock.
    Json failed = normal;
    failed["requestId"] = "bypass-host-moved";
    failed["pending"] = true;
    failed["placed"] = false;
    failed["realm"] = static_cast<int>(realmIndex(c.realm("desert")));
    failed.erase("readyAt");
    GameServerPeer::seedUniversalSpawnRequest(c.gateway, failed, true);
    GameServerPeer::deliverUniversalSpawn(*garden, "bypass-host-moved",
                                          content().mobIndex("bee"), c.realm("desert"));
    // Check whether the database reflects the change.
    // Callback time O(log fields), space O(1).
    CHECK(c.stepUntil({&first, &second}, [&] {
        return c.gateway.database().storedTable("universalBypassRequests").size() == 0;
    }));
    CHECK_EQ(roots(), 3);
    CHECK_EQ(c.gateway.database().storedTable("universalSpawn").dump(), normal.dump());
    CHECK_EQ(c.gateway.database().storedTable("notifications").size(), std::size_t{3});
}

// Check that universal here routes to the operators current shard.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(universal_here_routes_to_the_operators_current_shard) {
    Cluster c("cluster-universal-here",2,seedTwo);
    CHECK(apart(c));
    NetClient admin;CHECK(c.signIn(admin,"admin1"));
    CHECK(c.join(admin,{},"desert"));
    GameServer* desert=c.serverFor("desert");CHECK(desert);if(!desert)return;
    admin.sendChat("/admin universal bypass here bee");
    // Check whether the database reflects the change.
    // Callback time O(log fields), space O(1).
    CHECK(c.stepUntil({&admin},[&]{return c.gateway.database().storedTable("notifications").size()==1;}));
    int roots=0;
    // Count matching entities.
    // Callback time O(bytes), space O(bytes).
    Query<UniversalBoss,Transform>{desert->world()}.each([&](Entity,UniversalBoss&,Transform& t){
        ++roots;CHECK_EQ(t.realm,c.realm("desert"));
    });
    CHECK_EQ(roots,1);
    CHECK(c.gateway.database().storedTable("universalSpawn").isNull());
    CHECK_EQ(c.gateway.database().storedTable("universalBypassRequests").size(),std::size_t(0));
}

namespace {

// Seed a chat moderator.
// Time O(bytes * log records), space O(bytes).
void seedModerator(const std::string& path, const std::string& username, const std::string& password) {
    flix::testsupport::seedUser(path, username, password);
    Database db;
    std::string error;
    db.load(path, error);
    db.findUser(username)->chatModerator = true;
    db.markDirty();
    db.save();
}

} // namespace

// Check that the moderators sacrifice wait is one across every server.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(the_moderators_sacrifice_wait_is_one_across_every_server) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Cluster c("cluster-sac-here", 2, [](const std::string& path) {
        seedModerator(path, "mona", kPassword);
        seedModerator(path, "mike", kPassword);
        seedUser(path, "boss", kPassword, true, 4);
    });
    CHECK(apart(c));
    if (!c.ready) return;
    NetClient first, second;
    CHECK(c.signIn(first, "mona"));
    CHECK(c.signIn(second, "mike"));
    CHECK(c.join(first, {&second}));
    CHECK(c.join(second, {&first}, "desert"));
    first.sendChat("/mod sac");
    CHECK(c.stepUntil({&first, &second}, [&] { return heard(first, "Sacrifice summoned."); }));
    CHECK(c.stepUntil({&first, &second}, [&] { return heard(second, "An Apex crawling sacrifice has spawned in"); }));
    second.sendChat("/mod sac");
    CHECK(c.stepUntil({&first, &second}, [&] { return heard(second, "A moderator has already summoned"); }));
    int runners = 0;
    for (const auto& server : c.servers) {
        Query<SacrificeRunner> running{server->world()};
        // Count the running sacrifices.
        // Callback time O(1), space O(1).
        running.each([&](Entity, SacrificeRunner& runner) {
            if (runner.decoyOf == NULL_ENTITY) ++runners;
        });
    }
    CHECK_EQ(runners, 1);

    // The console's name for it is not theirs; an admin has both, and no wait.
    const std::uint64_t asked = second.chatSequence();
    second.sendChat("/admin sac_here");
    CHECK(c.stepUntil({&first, &second}, [&] {
        return flix::testsupport::sawTextSince(second, asked, "Command does not exist.");
    }));
    NetClient boss;
    CHECK(c.signIn(boss, "boss"));
    CHECK(c.join(boss, {&first, &second}));
    for (const char* line : {"/mod sac", "/admin sac_here"}) {
        const std::uint64_t mark = boss.chatSequence();
        boss.sendChat(line);
        CHECK(c.stepUntil({&first, &second, &boss}, [&] {
            return flix::testsupport::sawTextSince(boss, mark, "Sacrifice summoned. It can be caught in 15 seconds.");
        }));
    }
}

// Check that players online counts a sharded game and lets go of who left.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(players_online_counts_a_sharded_game_and_lets_go_of_who_left) {
    Cluster c("cluster-online", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice, bobby, admin;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.signIn(bobby, "bobby"));
    CHECK(c.signIn(admin, "admin1"));
    CHECK(c.join(alice, {&bobby, &admin}));
    CHECK(c.join(bobby, {&alice, &admin}, "desert"));
    // Two flowers on two servers, one person on the title screen.
    admin.sendChat("/players-online");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&alice, &bobby, &admin}, [&] {
        return heard(admin, "Players online: <b>3</b> (in game: <b>2</b>, on title screen: <b>1</b>)");
    }));
    c.step(30, {&alice, &bobby, &admin});

    // One closes the tab while in the world: the socket at that server's own
    // port goes, and the gateway must stop counting them.
    alice.disconnect();
    // Check whether the player has the expected body.
    // Callback time O(T), space O(S) (including bodyOf() and serverFor()).
    CHECK(c.stepUntil({&bobby, &admin}, [&] {
        return GameServerPeer::bodyOf(*c.serverFor("garden"), "alice") == NULL_ENTITY;
    }));
    c.step(30, {&bobby, &admin});
    admin.sendChat("/players-online");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&bobby, &admin}, [&] {
        return heard(admin, "Players online: <b>2</b> (in game: <b>1</b>, on title screen: <b>1</b>)");
    }));

    // And one who leaves from the title screen.
    c.step(30, {&bobby, &admin});
    bobby.leaveGame();
    // Check the expected lease count.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&bobby, &admin}, [&] { return c.gateway.leaseCount() == 0; }));
    bobby.disconnect();
    c.step(30, {&admin});
    admin.sendChat("/players-online");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&admin}, [&] {
        return heard(admin, "Players online: <b>1</b> (in game: <b>0</b>, on title screen: <b>1</b>)");
    }));
}

// Check that an admins give reaches a flower on any server.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(an_admins_give_reaches_a_flower_on_any_server) {
    Cluster c("cluster-give", 2, seedTwo);
    CHECK(apart(c));
    NetClient admin, bobby;
    CHECK(c.signIn(admin, "admin1"));
    CHECK(c.signIn(bobby, "bobby"));
    CHECK(c.join(admin, {&bobby}));
    CHECK(c.join(bobby, {&admin}, "desert"));
    admin.sendChat("/admin give bobby rose epic 4");
    // Check the expected epic.
    // Callback time O(stacks + bytes), space O(bytes).
    CHECK(c.stepUntil({&admin, &bobby}, [&] { return stacked(bobby, "rose", Rarity::Epic) == 4; }));
    CHECK_EQ(owned(c, "bobby", "petal_rose", Rarity::Epic), 4);
    // A world verb aimed at a player runs on the server that has the player.
    const Entity body = GameServerPeer::bodyOf(*c.serverFor("desert"), "bobby");
    const Vec2 target =
        c.serverFor("desert")->world().get<Transform>(body).position + Vec2{300.0, 0.0};
    admin.sendChat("/admin teleport bobby " + std::to_string(static_cast<int>(target.x)) + " " +
                   std::to_string(static_cast<int>(target.y)));
    // Check the assigned server.
    // Callback time O(T), space O(S) (including serverFor()).
    CHECK(c.stepUntil({&admin, &bobby}, [&] {
        return (c.serverFor("desert")->world().get<Transform>(body).position - target).length() < 150.0;
    }));
    admin.sendChat("/admin shards");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&admin, &bobby}, [&] { return heard(admin, "tick"); }));
}

TEST(admin_alt_reaches_the_live_shard_and_syncs_the_gateway) {
    Cluster c("cluster-alt", 2, seedTwo);
    CHECK(apart(c));
    NetClient admin, bobby;
    CHECK(c.signIn(admin, "admin1"));
    CHECK(c.signIn(bobby, "bobby"));
    CHECK(c.join(admin, {&bobby}));
    CHECK(c.join(bobby, {&admin}, "desert"));
    admin.sendChat("/admin alt bobby");
    CHECK(c.stepUntil({&admin, &bobby}, [&] { return bobby.profile().level == 289; }));
    const std::string id = c.gateway.database().findUser("bobby")->id;
    CHECK(c.stepUntil({&admin, &bobby}, [&] {
        const auto* row = c.gateway.database().findProgress(id);
        return row && levelFromTotalXp(row->totalXp).level == 289;
    }));
    const auto* row = c.gateway.database().findProgress(id);
    CHECK(row != nullptr);
    if (!row) return;
    int eternals = 0;
    for (const auto& key : row->inventory["unique"].keys())
        eternals += PlayerRecord::stackCount(row->inventory["unique"][key]);
    CHECK_EQ(eternals, 392);
    const Entity body = GameServerPeer::bodyOf(*c.serverFor("desert"), "bobby");
    CHECK_EQ(c.serverFor("desert")->world().get<PlayerProgress>(body).level, 289);
}

// Check that a biome moves between servers under the people in it.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_biome_moves_between_servers_under_the_people_in_it) {
    Cluster c("cluster-move", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    c.step(20, {&alice});
    GameServer& from = *c.serverFor("garden");
    const std::string toName = c.gateway.serverOfBiome("garden") == "A" ? "B" : "A";
    const Vec2 at = from.world().get<Transform>(GameServerPeer::bodyOf(from, "alice")).position;
    // Something lying on the ground, reserved for her.
    const net::ConnectionId owner =
        from.world().get<PlayerAccount>(GameServerPeer::bodyOf(from, "alice")).connection;
    const Vec2 far = at + Vec2{4000.0, 0.0};
    const Entity drop = GameServerPeer::loot(from).spawnDrop(
        from.world(), content().petalIndex("bone"), Rarity::Epic, far, Realm::Overworld, {});
    from.world().get<DropItem>(drop).eligible.emplace_back(NULL_ENTITY, owner);

    std::string why;
    CHECK(c.gateway.moveBiome("garden", toName, why));
    // Check whether the biome has the expected server.
    // Callback time O(T), space O(S) (including serverOfBiome()).
    CHECK(c.stepUntil({&alice}, [&] { return c.gateway.serverOfBiome("garden") == toName; }));
    GameServer& to = *c.serverFor("garden");
    // Check whether the player has the expected body.
    // Callback time O(sessions * bytes), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return GameServerPeer::bodyOf(to, "alice") != NULL_ENTITY; }));
    CHECK(&to != &from);
    CHECK((to.world().get<Transform>(GameServerPeer::bodyOf(to, "alice")).position - at).length() < 200.0);
    int drops = 0;
    Query<DropItem> lying{to.world()};
    // Count matching lying.
    // Callback time O(bytes), space O(bytes).
    lying.each([&](Entity, DropItem& item) {
        if (item.configIndex == content().petalIndex("bone") && item.rarity == Rarity::Epic) {
            ++drops;
            CHECK_EQ(item.eligible.size(), std::size_t{1});
        }
    });
    CHECK_EQ(drops, 1);
    // Nothing of the garden is left behind.
    int left = 0;
    Query<MobTag, Transform> mobs{from.world()};
    // Inspect each mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity, MobTag&, Transform& t) { left += t.realm == Realm::Overworld ? 1 : 0; });
    c.step(60, {&alice});
    CHECK_EQ(left, 0);
    CHECK(alice.status() == NetClient::Status::Playing);
}

// Check that a player who came through the proxy is never sent to a server's own port.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_player_who_came_through_the_proxy_is_never_sent_to_a_servers_own_port) {
    Cluster c("cluster-proxied", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    // As the gateway sees a socket from a Cloudflare edge carrying the
    // visitor's address (account_limit_tests has the headers themselves).
    Session* session = GameServerPeer::sessionOf(c.gateway, "alice");
    CHECK(session != nullptr);
    if (session == nullptr) return;
    session->elsewhere.viaProxy = true;
    // Neither server has a hostname behind the proxy: she stays where she is,
    // and is told.
    alice.joinGame(1920, 1080, "", "flower");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return heard(alice, "cannot be reached"); }));
    c.step(20, {&alice});
    CHECK(alice.status() == NetClient::Status::LoggedIn);
    CHECK(GameServerPeer::bodyOf(*c.serverFor("garden"), "alice") == NULL_ENTITY);
    CHECK_EQ(c.gateway.leaseCount(), std::size_t{0});

    // A server that has one: she goes there, and plays.
    c.addServer("C", "a secret between servers", "", "127.0.0.1");
    // Check whether the new server joined the cluster.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return c.servers.back()->linked(); }));
    std::string why;
    CHECK(c.gateway.assignBiomes({"garden"}, "C", why));
    // Check whether the biome has the expected server.
    // Callback time O(T), space O(S) (including serverOfBiome()).
    CHECK(c.stepUntil({&alice}, [&] { return c.gateway.serverOfBiome("garden") == "C"; }));
    CHECK(c.join(alice, {}));
    CHECK(GameServerPeer::bodyOf(*c.servers.back(), "alice") != NULL_ENTITY);
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return alice.view().self().netId != 0; }));
}

// Check that an admin gives a server the domain proxied players reach it at.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(an_admin_gives_a_server_the_domain_proxied_players_reach_it_at) {
    Cluster c("cluster-domain", 2, seedTwo);
    CHECK(apart(c));
    NetClient admin, alice;
    CHECK(c.signIn(admin, "admin1"));
    CHECK(c.signIn(alice, "alice"));
    Session* session = GameServerPeer::sessionOf(c.gateway, "alice");
    CHECK(session != nullptr);
    if (session == nullptr) return;
    // Through Cloudflare, and neither server knows the name it has there.
    session->elsewhere.viaProxy = true;
    const std::string garden = c.gateway.serverOfBiome("garden");
    std::size_t at = 0;
    while (at < c.servers.size() && std::string(1, static_cast<char>('A' + at)) != garden) ++at;
    CHECK(at < c.servers.size());
    if (at >= c.servers.size()) return;
    alice.joinGame(1920, 1080, "", "flower");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&alice, &admin}, [&] { return heard(alice, "cannot be reached"); }));

    // What is not a hostname is refused, and changes nothing.
    admin.sendChat("/admin shards domain " + garden + " not/a:host");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&alice, &admin}, [&] { return heard(admin, "is not a hostname"); }));
    c.step(20, {&alice, &admin});
    // Here, where no proxy answers, its own port stands in for the 443 a
    // proxied hostname is reached on.
    const std::string domain = "127.0.0.1:" + std::to_string(c.serverPorts[at]);
    admin.sendChat("/admin shards domain " + garden + " https://" + domain + "/");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(bytes).
    CHECK(c.stepUntil({&alice, &admin}, [&] { return heard(admin, "Looking at whether " + domain); }));
    // The gateway goes round by it, and finds that server there.
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(bytes).
    CHECK(c.stepUntil({&alice, &admin}, [&] { return heard(admin, domain + " reaches " + garden); }));
    // Without a port, a domain is 443, said outright: a player who came to the
    // gateway's own port straight would otherwise take that port there.
    {
        std::string host;
        std::uint16_t port = 1;
        session->elsewhere.viaProxy = false;
        admin.sendChat("/admin shards domain " + garden + " shard.example.com");
        // Check for the expected chat message.
        // Callback time O(bytes^2), space O(1).
        CHECK(c.stepUntil({&alice, &admin}, [&] { return heard(admin, "whether shard.example.com"); }));
        CHECK(GameServerPeer::redirectTarget(c.gateway, *session, c.gateway.slotOf(garden), host, port));
        CHECK_EQ(host, std::string("shard.example.com"));
        CHECK_EQ(port, std::uint16_t{443});
        session->elsewhere.viaProxy = true;
        c.step(20, {&alice, &admin});
        admin.sendChat("/admin shards domain " + garden + " " + domain);
        // Check for the expected chat message.
        // Callback time O(bytes^2), space O(bytes).
        CHECK(c.stepUntil({&alice, &admin}, [&] { return heard(admin, domain + " reaches " + garden); }));
    }
    // Kept with the game, not with the server.
    CHECK_EQ(c.gateway.database().storedTable("cluster")["domains"][std::string(1, static_cast<char>('a' + at))].asString(), domain);
    CHECK(c.join(alice, {&admin}));
    CHECK(GameServerPeer::bodyOf(*c.servers[at], "alice") != NULL_ENTITY);
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice, &admin}, [&] { return alice.view().self().netId != 0; }));

    c.step(20, {&alice, &admin});
    admin.sendChat("/admin shards domain");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(bytes).
    CHECK(c.stepUntil({&alice, &admin}, [&] { return heard(admin, garden + ": " + domain + ", reaches it"); }));
    c.step(20, {&alice, &admin});
    // The gateway's own, which every server is told of.
    admin.sendChat("/admin shards domain gateway play.example.com");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&alice, &admin}, [&] { return heard(admin, "The gateway is play.example.com"); }));
    CHECK_EQ(c.gateway.database().storedTable("cluster")["address"].asString(), std::string("play.example.com"));

    // The link was already open when the domain changed. Inspect the
    // redirect directly, without trying to resolve a public test name.
    struct Visitor : net::TransportHandler {
        std::string host;
        std::uint16_t port = 0;
        void onConnect(net::Connection& c) override {
            ByteWriter hello;
            hello.u8(static_cast<std::uint8_t>(net::ClientMessage::Hello));
            hello.u16(net::kProtocolVersion);
            hello.u32(content().contentHash());
            c.send(hello);
        }
        void onMessage(net::Connection&, ByteReader& r) override {
            if (static_cast<net::ServerMessage>(r.u8()) != net::ServerMessage::Redirect) return;
            host = r.str();
            port = r.u16();
            CHECK(r.str().empty() && r.ok());
        }
    } visitor;
    net::Dialer dialer;
    std::string error;
    CHECK(dialer.connect("127.0.0.1", c.serverPorts[at], error));
    CHECK(c.stepUntil({&alice, &admin}, [&] {
        dialer.poll(visitor, 1);
        return !visitor.host.empty();
    }));
    CHECK_EQ(visitor.host, std::string("play.example.com"));
    CHECK_EQ(visitor.port, 443);
}

// Check that a domain that leads elsewhere or nowhere takes no biomes.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_domain_that_leads_elsewhere_or_nowhere_takes_no_biomes) {
    Cluster c("cluster-reach", 2, seedTwo);
    CHECK(apart(c));
    NetClient admin;
    CHECK(c.signIn(admin, "admin1"));
    const std::string garden = c.gateway.serverOfBiome("garden");
    std::size_t at = 0;
    while (at < c.servers.size() && std::string(1, static_cast<char>('A' + at)) != garden) ++at;
    CHECK(at < c.servers.size());
    if (at >= c.servers.size()) return;
    const std::size_t other = 1 - at;
    // Pointed at the other server's port: somebody answers, and it is not it.
    const std::string wrong = "127.0.0.1:" + std::to_string(c.serverPorts[other]);
    admin.sendChat("/admin shards domain " + garden + " " + wrong);
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(bytes).
    CHECK(c.stepUntil({&admin}, [&] { return heard(admin, wrong + " does not reach " + garden); }));
    CHECK(heard(admin, "not this one"));
    // So its biomes go to a server players can reach.
    // Check whether the collection is empty.
    // Callback time O(bytes + T), space O(S) (including serverOfBiome()).
    CHECK(c.stepUntil({&admin}, [&] {
        const std::string now = c.gateway.serverOfBiome("garden");
        return !now.empty() && now != garden;
    }, 600));
    for (const std::string& biome : c.gateway.biomeNames()) CHECK(c.gateway.serverOfBiome(biome) != garden);
    c.step(20, {&admin});
    // Nobody there at all: the same.
    admin.sendChat("/admin shards domain " + garden + " 127.0.0.1:1");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(bytes).
    CHECK(c.stepUntil({&admin}, [&] { return heard(admin, "127.0.0.1:1 does not reach " + garden); }));
    admin.sendChat("/admin shards domain");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&admin}, [&] { return heard(admin, "its biomes are on the gateway"); }));
}

// Check that a lost servers players come back on another.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_lost_servers_players_come_back_on_another) {
    Cluster c("cluster-lost", 3, seedTwo);
    CHECK(apart(c));
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    c.step(20, {&alice});
    const std::string was = c.gateway.serverOfBiome("garden");
    // The process dies: its socket closes and it never speaks again.
    for (std::size_t i = 0; i < c.servers.size(); ++i) {
        if (was != std::string(1, static_cast<char>('A' + i))) continue;
        c.servers[i] = std::make_unique<GameServer>();
        ServerConfig config;
        config.dataDir = flix::testsupport::dataDir();
        config.role = ServerConfig::Role::Shard;
        config.clusterSecret = "not the one any more";
        config.gatewayPort = c.linkPort;
        std::string error;
        // A port of its own, not the default one something else may hold.
        bool up = false;
        for (std::uint16_t candidate = static_cast<std::uint16_t>(c.port + 300); !up && candidate < c.port + 360;
             ++candidate) {
            config.port = candidate;
            up = c.servers[i]->start(config, error);
            if (!up) c.servers[i] = std::make_unique<GameServer>();
        }
        CHECK(up);
    }
    // Check whether the collection is empty.
    // Callback time O(bytes + T), space O(S) (including serverOfBiome()).
    CHECK(c.stepUntil({&alice}, [&] {
        const std::string now = c.gateway.serverOfBiome("garden");
        return !now.empty() && now != was;
    }));
    // Its socket was that server's, and went with it: the client is back at
    // the gateway, signs in, and plays on whoever has the garden now.
    CHECK(c.signInAgain(alice, "alice"));
    CHECK(c.join(alice, {}));
    // Check whether the player has the expected body.
    // Callback time O(T), space O(S) (including bodyOf() and serverFor()).
    CHECK(c.stepUntil({&alice}, [&] {
        return GameServerPeer::bodyOf(*c.serverFor("garden"), "alice") != NULL_ENTITY;
    }));
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return alice.view().self().netId != 0; }));
    CHECK(alice.status() == NetClient::Status::Playing);
    for (const std::string& biome : c.gateway.biomeNames()) {
        CHECK(!c.gateway.serverOfBiome(biome).empty());
    }
}

// Check that signing in twice takes the flower home before it plays again.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(signing_in_twice_takes_the_flower_home_before_it_plays_again) {
    Cluster c("cluster-twice", 2, seedTwo);
    CHECK(apart(c));
    NetClient first, second;
    CHECK(c.signIn(first, "alice"));
    CHECK(c.join(first, {}));
    GameServer& garden = *c.serverFor("garden");
    garden.world().get<PlayerProgress>(GameServerPeer::bodyOf(garden, "alice")).totalXp = 777.0;
    CHECK(c.signIn(second, "alice"));
    CHECK(c.join(second, {&first}, "desert"));
    c.step(5, {&first, &second});
    CHECK(GameServerPeer::bodyOf(garden, "alice") == NULL_ENTITY);
    GameServer& desert = *c.serverFor("desert");
    const Entity body = GameServerPeer::bodyOf(desert, "alice");
    CHECK(body != NULL_ENTITY);
    if (body != NULL_ENTITY) CHECK_NEAR(desert.world().get<PlayerProgress>(body).totalXp, 777.0, 1.0);
    CHECK_EQ(c.gateway.leaseCount(), std::size_t{1});
}

TEST(universal_squad_restriction_follows_an_account_to_another_shard) {
    Cluster c("cluster-universal-squad", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    GameServer& garden = *c.serverFor("garden");
    const Entity boss = garden.world().create();
    auto& hp = garden.world().add<Health>(boss);
    hp.current = hp.max = 1000;
    garden.world().add<UniversalEvent>(boss, UniversalEvent{boss});
    GameServerPeer::creditUniversal(garden, boss, GameServerPeer::bodyOf(garden, "alice"), 1);
    CHECK(GameServerPeer::carry(garden, "alice", c.realm("desert"),
                                c.gateway.terrain().spawnPoint(c.realm("desert"))));
    CHECK(c.stepUntil({&alice}, [&] {
        return GameServerPeer::bodyOf(*c.serverFor("desert"), "alice") != NULL_ENTITY;
    }));
    alice.sendChat("/squad-create");
    CHECK(c.stepUntil({&alice}, [&] { return heard(alice, "credited with damage to a Universal mob"); }));
    CHECK(!alice.squad().inSquad);
    garden.world().destroy(boss);
    CHECK(c.stepUntil({&alice}, [&] {
        auto* session = GameServerPeer::sessionOf(*c.serverFor("desert"), "alice");
        return session && !session->universalDamageElsewhere;
    }));
    alice.sendChat("/squad-create");
    CHECK(c.stepUntil({&alice}, [&] { return alice.squad().inSquad; }));
}

TEST(a_shard_checks_the_exact_squad_level_of_a_lobby_player) {
    Cluster c("cluster-squad-limits", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice, bobby;
    double level7 = 0;
    for (int level = 1; level < 7; ++level) level7 += xpForNextLevel(level);
    GameServerPeer::record(c.gateway, "bobby").totalXp = level7;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.signIn(bobby, "bobby"));
    CHECK(c.join(alice, {&bobby}));
    alice.sendChat("/squad-create");
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return alice.squad().inSquad; }));
    alice.sendChat("/squad-invite bobby");
    CHECK(c.stepUntil({&alice, &bobby}, [&] {
        return heard(alice, "bobby is level 7.");
    }));
    CHECK(!bobby.squadInvite().waiting);
    GameServerPeer::record(c.gateway, "bobby").totalXp = level7 - 1;
    alice.sendChat("/squad-invite bobby");
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return bobby.squadInvite().waiting; }));
}

// Check that a squad works one server and follows its only body.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_squad_works_one_server_and_follows_its_only_body) {
    Cluster c("cluster-squad", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice, bobby;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.signIn(bobby, "bobby"));
    CHECK(c.join(alice, {&bobby}));
    // Bobby is on the title screen: a squad may hold him all the same.
    alice.sendChat("/squad-create");
    // Check whether the squad state matches.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return alice.squad().members.size() == 1; }));
    alice.sendChat("/squad-invite bobby");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return heard(bobby, "invited you to their squad"); }));
    bobby.sendChat("/squad-accept");
    // Check whether the squad state matches.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return alice.squad().members.size() == 2; }));
    CHECK_EQ(bobby.squad().members.size(), std::size_t{2});
    c.step(30, {&alice, &bobby});
    bobby.sendChat("/s here");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return heard(alice, "here"); }));
    // She walks to the other server, and the squad goes with her.
    CHECK(GameServerPeer::carry(*c.serverFor("garden"), "alice", c.realm("desert"),
                                c.gateway.terrain().spawnPoint(c.realm("desert"))));
    // Check whether the player has the expected body.
    // Callback time O(T), space O(S) (including bodyOf() and serverFor()).
    CHECK(c.stepUntil({&alice, &bobby}, [&] {
        return GameServerPeer::bodyOf(*c.serverFor("desert"), "alice") != NULL_ENTITY;
    }));
    c.step(20, {&alice, &bobby});
    CHECK_EQ(alice.squad().members.size(), std::size_t{2});
    // He joins the garden instead: two biomes are not one squad.
    CHECK(c.join(bobby, {&alice}));
    // Check whether the squad state matches.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return alice.squad().members.size() == 1; }));
    CHECK(bobby.squad().members.empty());
}

// ---------------------------------------------------------------------------
// Where an admin wants the biomes
// ---------------------------------------------------------------------------

// Check that an assigned biome is dealt to its home and stays there.
// Time O(n^2), space O(biomes + items + servers).
TEST(an_assigned_biome_is_dealt_to_its_home_and_stays_there) {
    using namespace cluster;
    std::vector<BiomeLoad> loads(5);
    for (int i = 0; i < 5; ++i) loads[static_cast<std::size_t>(i)].cost = 1.0;
    loads[3].home = loads[4].home = 1;
    loads[0].home = 0;
    std::vector<ServerLoad> servers(2);
    std::vector<int> at(5, -1);
    for (const Move& m : placeOrphans(loads, servers)) at[static_cast<std::size_t>(m.biome)] = m.to;
    CHECK_EQ(at[3], 1);
    CHECK_EQ(at[4], 1);
    CHECK_EQ(at[0], 0);
    // However lopsided, a biome that is home is not moved for the load's sake.
    std::vector<BiomeLoad> heavy{{1, 9.0}, {1, 8.0}, {1, 7.0}, {0, 0.1}};
    for (BiomeLoad& b : heavy) b.home = b.server;
    CHECK_EQ(rebalance(heavy, servers).biome, -1);
    // Away from home with home up, it goes there, people in it or not.
    heavy[2].home = 0;
    heavy[2].humans = 5;
    const std::vector<Move> home = homecomings(heavy, servers);
    CHECK_EQ(home.size(), std::size_t{1});
    CHECK(!home.empty() && home[0].biome == 2 && home[0].to == 0);
    // Not to a server that is down, and not out from under a boss.
    CHECK(homecomings(heavy, {{false}, {true}}).empty());
    heavy[2].pinned = true;
    CHECK(homecomings(heavy, servers).empty());
    // Every biome assigned to one server leaves one of them elsewhere.
    for (BiomeLoad& b : loads) b.home = 0;
    int zero = 0;
    for (const Move& m : placeOrphans(loads, servers)) zero += m.to == 0 ? 1 : 0;
    CHECK_EQ(zero, 4);
}

// Check that an admin assigns biomes and the assignment outlives the server.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(an_admin_assigns_biomes_and_the_assignment_outlives_the_server) {
    Cluster c("cluster-assign", 2, seedTwo);
    CHECK(c.ready);
    NetClient admin;
    CHECK(c.signIn(admin, "admin1"));
    CHECK(c.join(admin, {}));
    admin.sendChat("/admin shards assign B garden desert ocean");
    // Check every entry.
    // Callback time O(bytes + T), space O(bytes + S) (including serverOfBiome()).
    const auto all = [&](const std::string& server) {
        for (const char* biome : {"garden", "desert", "ocean"}) {
            if (c.gateway.serverOfBiome(biome) != server) return false;
        }
        return true;
    };
    // Until the reply, too: the gateway's own split may already have put all
    // three on B, and then the first test passes before the command is read.
    // Check for the expected chat message.
    // Callback time O(T), space O(S) (including heard()).
    CHECK(c.stepUntil({&admin}, [&] {
        return all("B") && heard(admin, "Assigned garden, desert, ocean to B");
    }));
    CHECK(heard(admin, "Assigned garden, desert, ocean to B"));
    // It is the database's: copied with it, and read back by the next gateway.
    const Json& kept = c.gateway.database().storedTable("cluster");
    CHECK_EQ(kept["assign"]["desert"].asString(), std::string("B"));
    // Nothing is left half done by a name that is wrong.
    std::string why;
    CHECK(!c.gateway.assignBiomes({"garden", "nowhere"}, "A", why));
    CHECK_EQ(c.gateway.database().storedTable("cluster")["assign"]["garden"].asString(), std::string("B"));
    CHECK(!c.gateway.assignBiomes({"all"}, "A", why));
    CHECK(why.find("every biome") != std::string::npos);

    // B dies: somebody else has them. B is back: so are they.
    c.servers[1]->stop();
    while (c.servers[1]->step()) c.step(1, {&admin});
    c.servers[1]->shutdown();
    // Check that server A took over all biomes.
    // Callback time O(T), space O(S).
    CHECK(c.stepUntil({&admin}, [&] { return all("A"); }));
    c.servers.erase(c.servers.begin() + 1);
    c.addServer("B");
    // Check that server B reclaimed its biomes.
    // Callback time O(T), space O(S).
    CHECK(c.stepUntil({&admin}, [&] { return all("B"); }));
    // The admin's flower was on B, and so was the socket.
    CHECK(c.signInAgain(admin, "admin1"));

    c.step(40, {&admin});
    admin.sendChat("/admin shards unassign all");
    // Check whether the database reflects the change.
    // Callback time O(log fields), space O(1).
    CHECK(c.stepUntil({&admin}, [&] {
        return c.gateway.database().storedTable("cluster")["assign"].size() == 0;
    }));
    c.step(40, {&admin});
    admin.sendChat("/admin shards balance off");
    // Check the saved biome assignments.
    // Callback time O(log fields), space O(1).
    CHECK(c.stepUntil({&admin}, [&] {
        const Json& balance = c.gateway.database().storedTable("cluster")["balance"];
        return balance.isBool() && !balance.asBool();
    }));
}

// ---------------------------------------------------------------------------
// The link itself
// ---------------------------------------------------------------------------

TEST(cluster_gateway_urls_keep_the_same_transport_after_a_restart) {
    HarnessFiles files("gateway-url");
    const std::string path = cluster::membershipPathFor(files.dbPath);
    cluster::Membership m;
    m.role = cluster::Membership::Role::Shard;
    m.key = "a secret between servers";
    const auto address = [&](const std::string& text, const std::string& host, int port, bool tls) {
        m.gatewayPort = 3000;
        CHECK(cluster::parseGateway(text, m.gatewayHost, m.gatewayPort, m.gatewaySecure));
        std::string note;
        CHECK(m.save(path, note));
        const auto saved = cluster::Membership::load(path, note);
        CHECK(note.empty());
        CHECK_EQ(saved.gatewayHost, host);
        CHECK_EQ(saved.gatewayPort, port);
        CHECK_EQ(saved.gatewaySecure, tls);
    };
    address("play.example.org", "play.example.org", 443, true);
    address("WSS://Play.Example.org:9443/link", "play.example.org", 9443, true);
    address("https://play.example.org/", "play.example.org", 443, true);
    address("play.example.org:2096", "play.example.org", 2096, true);
    address("play.example.org:3000", "play.example.org", 3000, false);
    address("ws://play.example.org:2096", "play.example.org", 2096, false);
    address("http://lan", "lan", 80, false);
    address("127.0.0.1:2096", "127.0.0.1", 2096, false);
    address("localhost", "localhost", 3000, false);
    address("10.0.0.1", "10.0.0.1", 3000, false);
    for (const char* bad : {"", "wss://", "ftp://a", "https://a/ws", "a:0", "a:65536",
                            "a:443x", "a:-1", "a..b", "x@a", "a?query", "a#port", "a\\b", "a b"}) {
        CHECK(!cluster::parseGateway(bad, m.gatewayHost, m.gatewayPort, m.gatewaySecure));
    }
}

TEST(cluster_row_deltas_send_only_the_changed_bytes_and_round_trip_exactly) {
    std::string base(10000, 'a');
    base += "99";
    base.append(15000, 'b');
    std::string next = base;
    next.replace(10000, 2, "100");
    const auto check = [&](const std::string& after) {
        ByteWriter w;
        cluster::writeRowDelta(w, base, after, true);
        w.u32(123);
        ByteReader r(w.buffer());
        std::string row;
        CHECK(cluster::readRowDelta(r, base, row));
        CHECK_EQ(row, after);
        CHECK_EQ(r.u32(), 123u);
        CHECK(r.ok() && r.remaining() == 0);
        base = after;
        return w.size() - 4;
    };
    CHECK(check(next) < 20);
    CHECK(check(next) < 12);
    next.erase(10000, 3);
    CHECK(check(next) < 12);
    check("");
    check(std::string("a\0b", 3));
    CHECK(check(std::string(15000, 'z')) < 200);
    ByteWriter invalid;
    invalid.varU32(10000);
    invalid.varU32(5001);
    invalid.blob("");
    ByteReader bad(invalid.buffer());
    std::string row;
    CHECK(!cluster::readRowDelta(bad, base, row));
}

TEST(cluster_replication_packs_large_batches_and_rejects_bad_lengths) {
    std::string batch;
    for (int i = 0; i < 1000; ++i)
        batch += "{\"inventory\":{\"rare\":{\"petal_rose\":3}},\"xp\":" + std::to_string(i) + "}";
    ByteWriter w;
    cluster::writeBlock(w, "small");
    CHECK_EQ(w.size(), std::size_t{9});
    const auto offset = w.size();
    cluster::writeBlock(w, batch);
    CHECK(w.size() < batch.size() / 4);
    ByteReader r(w.buffer());
    std::string decoded;
    CHECK(cluster::readBlock(r, decoded) && decoded == "small");
    CHECK(cluster::readBlock(r, decoded) && decoded == batch);
    CHECK(r.ok() && r.remaining() == 0);
    ByteReader truncated(w.data() + offset, w.size() - offset - 1);
    CHECK(!cluster::readBlock(truncated, decoded));
    w.buffer().back() ^= std::byte{1};
    ByteReader damaged(w.data() + offset, w.size() - offset);
    CHECK(!cluster::readBlock(damaged, decoded));
    ByteWriter huge;
    huge.u32(0x80000001u);
    huge.u32(cluster::kLinkMaxFrame + 1);
    huge.u8(0);
    ByteReader oversize(huge.buffer());
    CHECK(!cluster::readBlock(oversize, decoded));
}

// Check that a membership from when servers linked on a port of their own says so.
// Time O(bytes + T), space O(bytes + S).
TEST(a_membership_from_when_servers_linked_on_a_port_of_their_own_says_so) {
    HarnessFiles files("membership-old-port");
    const std::string path = cluster::membershipPathFor(files.dbPath);
    {
        std::FILE* f = std::fopen(path.c_str(), "wb");
        CHECK(f != nullptr);
        if (f == nullptr) return;
        std::fputs("{\"role\":\"shard\",\"key\":\"correct-horse-battery-staple\",\"name\":\"east\","
                   "\"id\":\"abcd\",\"port\":3100,\"gateway\":\"10.0.0.1\",\"gatewayPort\":3100}\n",
                   f);
        std::fclose(f);
    }
    std::string note;
    cluster::Membership m = cluster::Membership::load(path, note);
    CHECK(note.empty());
    CHECK(m.role == cluster::Membership::Role::Shard);
    CHECK(m.oldLinkPort);
    CHECK(!m.gatewaySecure);
    CHECK_EQ(m.gatewayPort, std::uint16_t{3100});
    // Written again, it is of now: the gateway's port is its game port.
    m.gatewayPort = 3000;
    m.oldLinkPort = false;
    std::string error;
    CHECK(m.save(path, error));
    const cluster::Membership again = cluster::Membership::load(path, note);
    CHECK(!again.oldLinkPort);
    CHECK_EQ(again.gatewayPort, std::uint16_t{3000});
    CHECK_EQ(again.gatewayHost, std::string("10.0.0.1"));
}

// Check that a server link is refused by a game port with nobody to link.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_server_link_is_refused_by_a_game_port_with_nobody_to_link) {
    // A server on its own with no key, and a server's WebSocket at /link.
    HarnessFiles files("link-no-key");
    GameServer server;
    ServerConfig config;
    config.dataDir = flix::testsupport::dataDir();
    config.databasePath = files.dbPath;
    config.botCount = 0;
    config.hourlyRifts = false;
    std::string error;
    bool up = false;
    for (std::uint16_t candidate = 47500; candidate < 47540 && !up; ++candidate) {
        config.port = candidate;
        up = server.start(config, error);
    }
    CHECK(up);
    if (!up) return;
    struct Quiet : net::TransportHandler {
        bool closed = false;
        // Handle a new connection.
        // Time O(T), space O(S).
        void onConnect(net::Connection&) override {}
        // Process an incoming message.
        // Time O(T), space O(S).
        void onMessage(net::Connection&, ByteReader&) override {}
        // Clean up after a disconnect.
        // Time O(T), space O(S).
        void onDisconnect(net::Connection&, const std::string&) override { closed = true; }
    } quiet;
    net::Dialer dialer;
    dialer.serverLink = true;
    CHECK(dialer.connect("127.0.0.1", config.port, error));
    const double end = monotonicMillis() + 3000.0;
    while (!quiet.closed && monotonicMillis() < end) {
        dialer.poll(quiet, 0);
        server.step();
    }
    CHECK(quiet.closed);
    server.stop();
    while (server.step()) {
    }
    server.shutdown();
}

// Check that chacha20 poly1305 is rfc 8439s.
// Time O(bytes), space O(bytes).
TEST(chacha20_poly1305_is_rfc_8439s) {
    // Section 2.8.2, whole.
    std::uint8_t key[32];
    for (int i = 0; i < 32; ++i) key[i] = static_cast<std::uint8_t>(0x80 + i);
    const std::uint8_t nonce[12] = {7, 0, 0, 0, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47};
    const std::uint8_t aad[12] = {0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7};
    const std::string text =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
        "sunscreen would be it.";
    std::vector<std::uint8_t> sealed(text.size() + crypto::kAeadTagBytes);
    crypto::aeadSeal(key, nonce, aad, sizeof aad, reinterpret_cast<const std::uint8_t*>(text.data()),
                     text.size(), sealed.data());
    CHECK_EQ(crypto::toHex(sealed.data(), 16), std::string("d31a8d34648e60db7b86afbc53ef7ec2"));
    CHECK_EQ(crypto::toHex(sealed.data() + text.size(), 16), std::string("1ae10b594f09e26a7e902ecbd0600691"));
    std::vector<std::uint8_t> opened(text.size());
    CHECK(crypto::aeadOpen(key, nonce, aad, sizeof aad, sealed.data(), sealed.size(), opened.data()));
    CHECK_EQ(std::string(opened.begin(), opened.end()), text);
    sealed[40] ^= 1;
    CHECK(!crypto::aeadOpen(key, nonce, aad, sizeof aad, sealed.data(), sealed.size(), opened.data()));
}

// Check that a sealed frame opens once in order and only for the other end.
// Time O(width + bytes + items), space O(width + bytes + items).
TEST(a_sealed_frame_opens_once_in_order_and_only_for_the_other_end) {
    cluster::LinkCipher gateway, server, stranger;
    gateway.start("the key between them", "server nonce", "gateway nonce", true);
    server.start("the key between them", "server nonce", "gateway nonce", false);
    stranger.start("another key entirely", "server nonce", "gateway nonce", false);
    std::vector<std::byte> out;
    for (const std::size_t size : {std::size_t{0}, std::size_t{1}, std::size_t{63}, std::size_t{64}, std::size_t{200000}}) {
        ByteWriter w;
        w.buffer().resize(size, std::byte{0x5a});
        const ByteWriter sealed = server.seal(w);
        CHECK(!stranger.open(sealed.data(), sealed.size(), out));
        // Sent back where it came from, it is not the other end's.
        CHECK(!server.open(sealed.data(), sealed.size(), out));
        CHECK(gateway.open(sealed.data(), sealed.size(), out));
        CHECK(out == w.buffer());
        // Again, it is not the next frame.
        CHECK(!gateway.open(sealed.data(), sealed.size(), out));
    }
    ByteWriter w;
    w.str("one");
    const ByteWriter skipped = server.seal(w);
    const ByteWriter next = server.seal(w);
    CHECK(!gateway.open(next.data(), next.size(), out));
    CHECK(gateway.open(skipped.data(), skipped.size(), out));
}

// ---------------------------------------------------------------------------
// The database on every server
// ---------------------------------------------------------------------------

TEST(two_replicas_catch_changes_before_and_after_their_snapshot_cursor) {
    HarnessFiles second("cluster-overlapping-copy");
    Cluster c("cluster-copy-cursor", 2, [](const std::string& path) {
        Database db;
        std::string error;
        CHECK(db.load(path, error));
        db.setPasswordCost(crypto::kBcryptMinCost);
        CHECK(db.createUser("alice", kPassword).ok());
        db.progress(db.findUser("alice")->id).stars = 1;
        // More than ten batches, even with very compressible data.
        const std::string row = "{\"extra\":\"" + std::string(16384, 'x') + "\"}";
        for (int i = 0; i < 200; ++i)
            db.putProgressText("sample" + std::to_string(i), row, false);
        CHECK(db.createUser("bobby", kPassword).ok());
        db.progress(db.findUser("bobby")->id).stars = 2;
        CHECK(db.save());
    });
    CHECK(c.ready);
    const std::string first = c.files.dbPath + ".replica";
    const std::string late = second.dbPath + ".replica";
    const Database& main = c.gateway.database();
    GameServer& a = c.addServer("C", "a secret between servers", first);
    GameServer& b = c.addServer("D", "a secret between servers", late);
    CHECK(c.stepUntil({}, [&] { return a.linked() && b.linked(); }));
    c.step(2, {});
    CHECK(::access(first.c_str(), F_OK) != 0 && ::access(late.c_str(), F_OK) != 0);
    GameServerPeer::record(c.gateway, "alice").stars = 100;
    GameServerPeer::record(c.gateway, "bobby").stars = 200;
    c.step(1, {});
    ::usleep(140000);
    CHECK(c.stepUntil({}, [&] {
        return ::access(first.c_str(), F_OK) == 0 && ::access(late.c_str(), F_OK) == 0;
    }));
    c.step(5, {});
    for (const auto& path : {first, late}) {
        Database copy;
        std::string error;
        CHECK(copy.load(path, error));
        for (const auto& key : main.playerIds()) {
            const auto* player = copy.findProgress(key);
            CHECK(player != nullptr);
            if (player) CHECK_EQ(copy.progressText(key), main.progressText(key));
        }
        CHECK_EQ(copy.playerIds().size(), main.playerIds().size());
    }
}

TEST(cluster_updates_survive_crossed_edits_and_a_new_replica) {
    HarnessFiles second("cluster-late-copy");
    Cluster c("cluster-active-copy", 2, seedTwo);
    CHECK(c.ready);
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    GameServer* garden = c.serverFor("garden");
    CHECK(garden != nullptr);
    if (!garden || alice.status() != NetClient::Status::Playing) return;
    const std::string first = c.files.dbPath + ".replica";
    const std::string late = second.dbPath + ".replica";
    const auto addCopy = [&](const char* name, const std::string& path) {
        GameServer& replica = c.addServer(name, "a secret between servers", path);
        CHECK(c.stepUntil({&alice}, [&] { return replica.linked() && ::access(path.c_str(), F_OK) == 0; }));
    };
    addCopy("C", first);
    // Both writers change the same stack before either polls its socket.
    // The gateway's merged row differs from the base of the next delta.
    GameServerPeer::record(c.gateway, "alice").addItem(Rarity::Rare, "petal_bone", 10);
    GameServerPeer::record(*garden, "alice").addItem(Rarity::Rare, "petal_bone", 5);
    for (int i = 0; i < 4; ++i) {
        if (i == 2) addCopy("D", late);
        GameServerPeer::record(*garden, "alice").addItem(Rarity::Rare, "petal_bone", 1);
        c.step(8, {&alice});
        CHECK_EQ(owned(c, "alice", "petal_bone", Rarity::Rare), 16 + i);
        ::usleep(140000); // Shared changes are flushed every 125 ms of wall time.
        c.step(8, {&alice});
    }
    CHECK(garden->linked());
    for (const auto& path : {first, late}) {
        Database db;
        std::string error;
        CHECK(db.load(path, error));
        const Account* account = std::as_const(db).findUser("alice");
        const PlayerRecord* record = account ? db.findProgress(account->id) : nullptr;
        CHECK(record != nullptr);
        if (record) CHECK_EQ(record->itemCount(Rarity::Rare, "petal_bone"), 19);
    }
}

// Check that every server keeps the whole database and every change to it.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(every_server_keeps_the_whole_database_and_every_change_to_it) {
    Cluster c("cluster-copy", 2, seedTwo);
    CHECK(c.ready);
    const std::string path = c.files.dbPath + ".replica";
    c.addServer("C", "a secret between servers", path);
    // Check whether the data was copied.
    // Callback time O(T), space O(S) (including load() and findUser()).
    const auto copied = [&] {
        Database copy;
        std::string error;
        return copy.load(path, error) && copy.findUser("alice") != nullptr;
    };
    // Check the contents of the saved database.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({}, [&] {
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr;
    }));
    // Changes after the first pass: an account made, one that earned, a table.
    NetClient carol, admin;
    carol.contentHash = admin.contentHash = content().contentHash();
    CHECK(carol.connect("127.0.0.1", c.port));
    // Check whether the client is ready.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&carol}, [&] { return carol.status() == NetClient::Status::Ready; }));
    carol.requestRegister("caroline", kPassword);
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(c.stepUntil({&carol}, [&] { return carol.status() == NetClient::Status::LoggedIn; }));
    CHECK(c.signIn(admin, "admin1"));
    admin.sendChat("/admin give alice rose mythic 7");
    c.step(5, {&carol, &admin});
    std::string why;
    CHECK(c.gateway.assignBiomes({"desert"}, "A", why));
    for (int i = 0; i < 4; ++i) {
        // One full change interval, measured by the wall clock.
        ::usleep(140000);
        c.step(10, {&carol, &admin});
    }
    CHECK(copied());
    c.servers.back()->stop();
    while (c.servers.back()->step()) c.step(1, {&carol, &admin});
    c.servers.back()->shutdown();
    c.servers.pop_back();

    Database copy;
    std::string error;
    CHECK(copy.load(path, error));
    CHECK_EQ(copy.usernames().size(), c.gateway.database().usernames().size());
    // As good as the one it is a copy of: the passwords work, and the sessions.
    CHECK(copy.verifyPassword("alice", kPassword));
    CHECK(copy.verifyPassword("caroline", kPassword));
    const Account* alice = std::as_const(copy).findUser("alice");
    const PlayerRecord* record = alice != nullptr ? copy.findProgress(alice->id) : nullptr;
    CHECK(record != nullptr);
    if (record != nullptr) CHECK_EQ(record->itemCount(Rarity::Mythic, "petal_rose"), 7);
    CHECK_EQ(copy.storedTable("cluster")["assign"]["desert"].asString(), std::string("A"));
    CHECK_EQ(copy.storedTable("ipSalt").asString(), c.gateway.database().storedTable("ipSalt").asString());
}

// ---------------------------------------------------------------------------
// Two servers, linked from inside the game
// ---------------------------------------------------------------------------

namespace {

/// A server of its own, as `npm start` runs one: whatever its file says it is.
struct Lone {
    HarnessFiles files;
    ServerHost host;
    std::uint16_t port = 0;
    bool up = false;

    // Initialize the lone.
    // Time O(items + T), space O(S).
    Lone(const char* name, std::uint16_t from, const std::function<void(const std::string&)>& seed)
        : files(name) {
        seed(files.dbPath);
        for (std::uint16_t candidate = from; candidate < from + 20 && !up; ++candidate) {
            port = candidate;
            std::string error;
            up = host.start(config(), false, error);
        }
    }
    // Get the config.
    // Time O(bytes), space O(bytes).
    ServerConfig config() const {
        ServerConfig c;
        c.dataDir = flix::testsupport::dataDir();
        c.databasePath = files.dbPath;
        c.port = port;
        c.botCount = 0;
        c.passwordCost = crypto::kBcryptMinCost;
        c.hourlyRifts = false;
        return c;
    }
};

struct Pair {
    Lone a;
    Lone b;
    // Initialize the test pair.
    // Time O(T), space O(S) (including Lone()).
    Pair(const char* one, const char* two)
        // Create the test account.
        // Callback time O(bytes * log records), space O(bytes).
        : a(one, 47400, seedTwo), b(two, 47430, [](const std::string& path) {
              seedUser(path, "boss2", kPassword, true);
          }) {}

    /// Really: the links, the copies and the restarts run on the wall clock.
    /// Run the test until the expected condition holds.
    /// Time O(iterations * clients + T), space O(S) (including poll() and step()).
    template <class F>
    bool until(std::vector<NetClient*> clients, F done, double seconds = 20.0) {
        const double end = monotonicMillis() + seconds * 1000.0;
        while (monotonicMillis() < end) {
            for (NetClient* c : clients) c->poll(0);
            a.host.step();
            b.host.step();
            if (done()) return true;
        }
        return false;
    }
    // Run the test pair.
    // Time O(T), space O(S) (including until()).
    void run(std::vector<NetClient*> clients, double seconds) {
        // Check whether the test should keep running.
        // Callback time O(1), space O(1).
        until(std::move(clients), [] { return false; }, seconds);
    }
    // Sign in to the game.
    // Time O(bytes + T), space O(bytes + S).
    bool signIn(NetClient& client, std::uint16_t port, const char* name) {
        client.contentHash = content().contentHash();
        if (!client.connect("127.0.0.1", port)) return false;
        // Check whether the client is ready.
        // Callback time O(1), space O(1).
        if (!until({&client}, [&] { return client.status() == NetClient::Status::Ready; }, 5.0)) return false;
        client.requestLogin(name, kPassword);
        // Check whether the client is signed in.
        // Callback time O(1), space O(1).
        return until({&client}, [&] {
            return client.status() == NetClient::Status::LoggedIn;
        }, 5.0);
    }
    // Send a chat message.
    // Time O(T), space O(S) (including sendChat() and until()).
    bool say(NetClient& client, const std::string& line, const std::string& answer) {
        client.sendChat(line);
        // Check for the expected chat message.
        // Callback time O(bytes^2), space O(1).
        const bool answered = until({&client}, [&] { return heard(client, answer); }, 5.0);
        // Past the half-second between two lines.
        run({&client}, 0.6);
        return answered;
    }
    // Get the session on the first server.
    // Time O(1), space O(1).
    GameServer* sa() { return a.host.server(); }
    // Get the session on the second server.
    // Time O(1), space O(1).
    GameServer* sb() { return b.host.server(); }
};

constexpr const char* kKey = "correct-horse-battery-staple";

/// Gives both the same key and joins B to A.
/// Link the cluster.
/// Time O(bytes + T), space O(bytes + S).
bool link(Pair& p) {
    NetClient admin, boss;
    if (!p.signIn(admin, p.a.port, "admin1") || !p.signIn(boss, p.b.port, "boss2")) return false;
    // The game's own port: servers dial it as players do.
    const std::string door = std::to_string(p.a.port);
    if (!p.say(admin, "/admin cluster key " + std::string(kKey), "can connect here")) return false;
    if (!p.say(boss, "/admin cluster key " + std::string(kKey), "Key set")) {
        return false;
    }
    // The key is nowhere on anybody's screen.
    if (heard(admin, kKey) || heard(boss, kKey)) return false;
    boss.sendChat("/admin cluster connect 127.0.0.1:" + door + " east");
    // Check whether the count matches.
    // Callback time O(T), space O(S) (including serverNames() and serverOfBiome()).
    return p.until({&admin, &boss}, [&] {
        return p.sa() != nullptr && p.sb() != nullptr && p.sa()->role() == ServerConfig::Role::Gateway &&
               p.sb()->role() == ServerConfig::Role::Shard && p.sb()->linked() &&
               p.sa()->serverNames().size() == 2 && !p.sa()->serverOfBiome("garden").empty();
    });
}

} // namespace

// Check that two servers are linked by a key and a command and unlinked by another.
// Time O(setup + ticks * tickCost), space O(state).
TEST(two_servers_are_linked_by_a_key_and_a_command_and_unlinked_by_another) {
    Pair p("link-a", "link-b");
    CHECK(p.a.up && p.b.up);
    CHECK(link(p));
    const std::vector<std::string> names = p.sa()->serverNames();
    CHECK(std::find(names.begin(), names.end(), "east") != names.end());

    // Two servers: the one that was joined has biomes of its own, and neither
    // has all of them.
    CHECK(p.a.host.simulation() != nullptr);
    const std::vector<std::string> biomes = p.sa()->biomeNames();
    // Check whether the biome has the expected server.
    // Callback time O(biomes + T), space O(S).
    CHECK(p.until({}, [&] {
        return std::all_of(biomes.begin(), biomes.end(),
                           // Check the entry against the requested sa.
                           // Callback time O(T), space O(S) (including serverOfBiome()).
                           [&](const std::string& b) { return !p.sa()->serverOfBiome(b).empty(); });
    }));
    std::set<std::string> holders;
    for (const std::string& biome : biomes) holders.insert(p.sa()->serverOfBiome(biome));
    CHECK_EQ(holders.size(), std::size_t{2});

    // B's own port still answers, with A's game: A's accounts, and a flower
    // on whichever server has its biome.
    NetClient alice, stranger, admin;
    CHECK(p.signIn(alice, p.b.port, "alice"));
    alice.joinGame(1920, 1080, "", "flower");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(p.until({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }, 10.0));
    // Check whether the client view reflects the change.
    // Callback time O(1), space O(1).
    CHECK(p.until({&alice}, [&] { return !alice.view().entities().empty(); }, 10.0));
    CHECK(!p.signIn(stranger, p.b.port, "boss2"));
    stranger.disconnect();
    CHECK(p.signIn(admin, p.a.port, "admin1"));
    CHECK(p.say(admin, "/admin shards assign east garden", "Assigned garden to east"));
    // Check whether the biome has the expected server.
    // Callback time O(T), space O(S) (including serverOfBiome()).
    CHECK(p.until({&alice, &admin}, [&] { return p.sa()->serverOfBiome("garden") == "east"; }));
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(p.until({&alice, &admin}, [&] { return alice.status() == NetClient::Status::Playing; }, 5.0));

    // And the database is on B's disk.
    // Check the expected state of the first player.
    // Callback time O(bytes + T), space O(bytes + S) (including load() and findUser()).
    CHECK(p.until({&alice, &admin}, [&] {
        Database copy;
        std::FILE* f = std::fopen((p.b.files.dbPath + ".replica").c_str(), "rb");
        if (f == nullptr) return false;
        std::fclose(f);
        std::string error;
        return copy.load(p.b.files.dbPath + ".replica", error) && copy.findUser("alice") != nullptr;
    }, 10.0));
    CHECK(p.say(admin, "/admin cluster", "copied"));

    admin.sendChat("/admin cluster disconnect east");
    // Check the sessions on both servers.
    // Callback time O(1), space O(1).
    CHECK(p.until({&alice, &admin}, [&] {
        return p.sa() != nullptr && p.sb() != nullptr && p.sa()->role() == ServerConfig::Role::Alone &&
               p.sb()->role() == ServerConfig::Role::Alone;
    }));
    // Each with its own accounts again.
    NetClient boss, again;
    CHECK(p.signIn(boss, p.b.port, "boss2"));
    CHECK(p.signIn(again, p.a.port, "alice"));
    boss.sendChat("/admin cluster");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(p.until({&boss}, [&] { return heard(boss, "on its own, has a key"); }, 5.0));
}

// Check that a server keeps a long name and its domain by it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_server_keeps_a_long_name_and_its_domain_by_it) {
    Pair p("longname-a", "longname-b");
    CHECK(p.a.up && p.b.up);
    NetClient admin, boss;
    CHECK(p.signIn(admin, p.a.port, "admin1"));
    CHECK(p.signIn(boss, p.b.port, "boss2"));
    CHECK(p.say(admin, "/admin cluster key " + std::string(kKey), "can connect here"));
    CHECK(p.say(boss, "/admin cluster key " + std::string(kKey), "Key set"));
    // Longer than a player's name may be, as a hostname-like name is.
    const std::string name = "us-east-shard-number-one";
    boss.sendChat("/admin cluster connect ws://127.0.0.1:" + std::to_string(p.a.port) + "/link " + name);
    // Check whether the name has changed.
    // Callback time O(servers * bytes), space O(bytes).
    CHECK(p.until({&admin, &boss}, [&] {
        return p.sa() != nullptr && p.sa()->role() == ServerConfig::Role::Gateway && p.sa()->slotOf(name) != 0;
    }, 30.0));
    NetClient again;
    CHECK(p.signIn(again, p.a.port, "admin1"));
    // Its domain is set by the name it is listed under, and found by it.
    const std::string domain = "127.0.0.1:" + std::to_string(p.b.port);
    CHECK(p.say(again, "/admin shards domain " + name + " " + domain, "Looking at whether " + domain));
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(bytes).
    CHECK(p.until({&again}, [&] { return heard(again, domain + " reaches " + name); }, 15.0));
}

// Check that the gateway's own simulation takes its players on the gateways port.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_gateways_own_simulation_takes_its_players_on_the_gateways_port) {
    Pair p("own-a", "own-b");
    CHECK(p.a.up && p.b.up);
    CHECK(link(p));
    GameServer* own = p.a.host.simulation();
    CHECK(own != nullptr);
    if (own == nullptr) return;
    std::string name;
    for (const std::string& n : p.sa()->serverNames()) {
        if (n != "east") name = n;
    }
    NetClient admin, alice;
    CHECK(p.signIn(admin, p.a.port, "admin1"));
    CHECK(p.say(admin, "/admin shards assign " + name + " garden", "Assigned garden to " + name));
    // Check whether the biome has the expected server.
    // Callback time O(T), space O(S) (including serverOfBiome()).
    CHECK(p.until({&admin}, [&] { return p.sa()->serverOfBiome("garden") == name; }));
    // It listens on no port of its own: the gateway's proxied hostname reaches
    // only the gateway's.
    {
        net::Dialer probe;
        std::string error;
        if (probe.connect("127.0.0.1", static_cast<std::uint16_t>(p.a.port + 1), error)) {
            net::TransportHandler nobody;
            for (int i = 0; i < 200 && probe.state() == net::Dialer::State::Connecting; ++i) probe.poll(nobody, 2);
        }
        CHECK(probe.state() != net::Dialer::State::Connected);
    }
    CHECK(p.signIn(alice, p.a.port, "alice"));
    alice.joinGame(1920, 1080, "", "flower");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(p.until({&alice, &admin}, [&] { return alice.status() == NetClient::Status::Playing; }, 10.0));
    // Check whether the client view reflects the change.
    // Callback time O(1), space O(1).
    CHECK(p.until({&alice, &admin}, [&] { return !alice.view().entities().empty(); }, 10.0));
    CHECK(GameServerPeer::bodyOf(*own, "alice") != NULL_ENTITY);
    // Chat is the gateway's, asked of it over the link.
    alice.sendChat("hello from the gateway's own garden");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(p.until({&alice, &admin}, [&] { return heard(admin, "hello from the gateway's own garden"); }, 5.0));
}

// Check that a gateway simulates what no server players can reach would have.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_gateway_simulates_what_no_server_players_can_reach_would_have) {
    // A gateway started without a simulation, behind a proxy (it has a
    // domain), and a server nobody has given one.
    HarnessFiles files("reach-own");
    seedTwo(files.dbPath);
    ServerConfig config;
    config.dataDir = flix::testsupport::dataDir();
    config.databasePath = files.dbPath;
    config.botCount = 0;
    config.passwordCost = crypto::kBcryptMinCost;
    config.hourlyRifts = false;
    config.role = ServerConfig::Role::Gateway;
    config.clusterSecret = "a secret between servers";
    config.expectedShards = 1;
    config.publicHost = "play.example.com";
    ServerHost host;
    bool up = false;
    for (std::uint16_t candidate = 47460; candidate < 47480 && !up; ++candidate) {
        config.port = candidate;
        std::string error;
        up = host.start(config, true, error);
    }
    CHECK(up);
    if (!up) return;
    CHECK(host.simulation() == nullptr);
    GameServer shard;
    ServerConfig own;
    own.dataDir = flix::testsupport::dataDir();
    own.botCount = 0;
    own.hourlyRifts = false;
    own.role = ServerConfig::Role::Shard;
    own.clusterSecret = config.clusterSecret;
    own.gatewayPort = config.port;
    own.shardName = "east";
    bool shardUp = false;
    for (std::uint16_t candidate = 47480; candidate < 47500 && !shardUp; ++candidate) {
        own.port = candidate;
        std::string error;
        shardUp = shard.start(own, error);
    }
    CHECK(shardUp);
    // Run the test until the expected condition holds.
    // Callback time O(iterations * clients + T), space O(S) (including poll() and step()).
    const auto until = [&](std::vector<NetClient*> clients, auto done, double seconds) {
        const double end = monotonicMillis() + seconds * 1000.0;
        while (monotonicMillis() < end) {
            for (NetClient* c : clients) c->poll(0);
            host.step();
            shard.step();
            if (done()) return true;
        }
        return false;
    };
    // It starts one of its own, and every biome is there, none on east.
    // Check the expected simulation.
    // Callback time O(1), space O(1).
    CHECK(until({}, [&] { return host.simulation() != nullptr; }, 20.0));
    // Check whether the collection is empty.
    // Callback time O(biomes + T), space O(S).
    CHECK(until({}, [&] {
        const std::vector<std::string> biomes = host.server()->biomeNames();
        // Check the entry against the requested server.
        // Callback time O(T), space O(S) (including serverOfBiome()).
        return std::all_of(biomes.begin(), biomes.end(), [&](const std::string& b) {
            const std::string at = host.server()->serverOfBiome(b);
            return !at.empty() && at != "east";
        });
    }, 30.0));
    // Given a domain that leads to it, east is fit to have biomes again.
    NetClient admin;
    admin.contentHash = content().contentHash();
    CHECK(admin.connect("127.0.0.1", config.port));
    // Check whether the client is ready.
    // Callback time O(1), space O(1).
    CHECK(until({&admin}, [&] { return admin.status() == NetClient::Status::Ready; }, 5.0));
    admin.requestLogin("admin1", kPassword);
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(until({&admin}, [&] { return admin.status() == NetClient::Status::LoggedIn; }, 5.0));
    const std::string domain = "127.0.0.1:" + std::to_string(own.port);
    admin.sendChat("/admin shards domain east " + domain);
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(bytes).
    CHECK(until({&admin}, [&] { return heard(admin, domain + " reaches east"); }, 15.0));
    admin.sendChat("/admin shards assign east garden");
    // Check whether the biome has the expected server.
    // Callback time O(T), space O(S) (including serverOfBiome()).
    CHECK(until({&admin}, [&] { return host.server()->serverOfBiome("garden") == "east"; }, 20.0));
}

// Check that a server with another key is not linked and goes on as it was.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_server_with_another_key_is_not_linked_and_goes_on_as_it_was) {
    Pair p("nolink-a", "nolink-b");
    CHECK(p.a.up && p.b.up);
    NetClient admin, boss;
    CHECK(p.signIn(admin, p.a.port, "admin1"));
    CHECK(p.signIn(boss, p.b.port, "boss2"));
    const std::string door = std::to_string(p.a.port);
    // Not without a key at all, and not with one that is no key.
    CHECK(p.say(boss, "/admin cluster connect 127.0.0.1:" + door, "Set the key first"));
    CHECK(p.say(boss, "/admin cluster key short", "A key is at least"));
    CHECK(p.say(admin, "/admin cluster key " + std::string(kKey), "can connect here"));
    CHECK(p.say(boss, "/admin cluster key some-other-key-entirely", "Key set"));
    CHECK(p.say(boss, "/admin cluster connect 127.0.0.1:" + door, "not this server's key"));
    // Nobody there.
    CHECK(p.say(boss, "/admin cluster connect 127.0.0.1:1", "Not linked to 127.0.0.1:1"));
    // Itself.
    CHECK(p.say(boss, "/admin cluster connect 127.0.0.1:" + std::to_string(p.b.port), "this very server"));
    CHECK(p.sa()->role() == ServerConfig::Role::Alone);
    CHECK(p.sb()->role() == ServerConfig::Role::Alone);
    CHECK(boss.status() == NetClient::Status::LoggedIn);
    // Somebody who is nobody is told nothing.
    NetClient bobby;
    CHECK(p.signIn(bobby, p.a.port, "bobby"));
    bobby.sendChat("/admin cluster key " + std::string(kKey));
    p.run({&bobby}, 1.0);
    CHECK(!heard(bobby, "Key set"));
}

// Check that a linked servers copy becomes the gateways database when it is promoted.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_linked_servers_copy_becomes_the_gateways_database_when_it_is_promoted) {
    Pair p("promote-a", "promote-b");
    CHECK(p.a.up && p.b.up);
    CHECK(link(p));
    // Check the contents of the saved database.
    // Callback time O(bytes), space O(bytes).
    CHECK(p.until({}, [&] {
        std::FILE* f = std::fopen((p.b.files.dbPath + ".replica").c_str(), "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr;
    }, 10.0));
    p.run({}, 1.5);
    // A is gone for good. B, stopped and started with --promote:
    p.b.host.stop();
    while (p.b.host.step()) p.a.host.step();
    p.a.host.stop();
    while (p.a.host.step()) {
    }
    std::string note;
    CHECK(cluster::promote(p.b.files.dbPath, note));
    Database db;
    std::string error;
    CHECK(db.load(p.b.files.dbPath, error));
    CHECK(db.verifyPassword("alice", kPassword));
    CHECK(db.findUser("boss2") == nullptr);
    const cluster::Membership m = cluster::Membership::load(cluster::membershipPathFor(p.b.files.dbPath), error);
    CHECK(m.role == cluster::Membership::Role::Gateway);
    CHECK_EQ(m.key, std::string(kKey));
    // What was B's own is beside it, and there is nothing left to promote.
    const std::string aside = p.b.files.dbPath.substr(0, p.b.files.dbPath.rfind('/')) + "/database_independent.json";
    Database own;
    CHECK(own.load(aside, error));
    CHECK(own.findUser("boss2") != nullptr);
    CHECK(!cluster::promote(p.b.files.dbPath, note));
    // What a third server would be told: on its own again, with its key.
    CHECK(cluster::unlink(p.b.files.dbPath, note));
    CHECK(cluster::Membership::load(cluster::membershipPathFor(p.b.files.dbPath), error).role ==
          cluster::Membership::Role::Alone);
    CHECK(!cluster::unlink(p.b.files.dbPath, note));
    std::remove(aside.c_str());
    std::remove((aside + ".journal").c_str());
}

// Check that a copy never overwrites a database that is not its own.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_copy_never_overwrites_a_database_that_is_not_its_own) {
    Cluster c("cluster-aside", 2, seedTwo);
    CHECK(c.ready);
    const std::string dir = c.files.dbPath.substr(0, c.files.dbPath.rfind('/'));
    const std::string path = dir + "/elsewhere.json";
    const std::string first = dir + "/database_independent.json";
    const std::string second = dir + "/database_independent-2.json";
    // Check whether the player reached the destination.
    // Callback time O(1), space O(1).
    const auto there = [](const std::string& file) {
        std::FILE* f = std::fopen(file.c_str(), "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr;
    };
    // Check whether the cluster has the requested entry.
    // Callback time O(bytes + T), space O(bytes + S) (including load() and findUser()).
    const auto has = [](const std::string& file, const char* user) {
        Database db;
        std::string error;
        return db.load(file, error) && db.findUser(user) != nullptr;
    };
    // Copy the data to the destination.
    // Callback time O(servers + bytes + T), space O(bytes + S).
    const auto copyTo = [&](const char* name) {
        c.addServer(name, "a secret between servers", path);
        // Check for the database ownership file.
        // Callback time O(bytes), space O(bytes).
        const bool copied = c.stepUntil({}, [&] { return there(path + ".of"); });
        c.servers.back()->stop();
        while (c.servers.back()->step()) c.step(1, {});
        c.servers.back()->shutdown();
        c.servers.pop_back();
        return copied;
    };
    // Somebody's own game is at the path the copy was told to use.
    seedUser(path, "hermit", kPassword);
    CHECK(copyTo("C"));
    CHECK(has(path, "alice"));
    CHECK(has(first, "hermit"));
    // The same cluster's copy again is this one brought up to date.
    CHECK(copyTo("C"));
    CHECK(has(path, "alice"));
    CHECK(!there(second));
    // Another database of somebody's, and the first is still not written over.
    for (const char* suffix : {"", ".journal", ".journal.next", ".of"}) std::remove((path + suffix).c_str());
    seedUser(path, "recluse", kPassword);
    CHECK(copyTo("C"));
    CHECK(has(path, "alice"));
    CHECK(has(first, "hermit"));
    CHECK(has(second, "recluse"));
    for (const std::string& file : {path, first, second}) {
        for (const char* suffix : {"", ".journal", ".journal.next", ".of", ".was", ".tmp"}) {
            std::remove((file + suffix).c_str());
        }
    }
}

// A browser reads a Redirect and the gateway's hang-up in the same poll: the
// close is already visible when the frame is. That close is the gateway
// letting go of a session it has sent on, and must not be taken for a lost
// connection -- which raised the reconnect banner, never dialled the server
// the Redirect named, and a second later signed the player in again at the
// gateway instead.
// Check that a hang up right behind a redirect is not a lost connection.
// Time O(bytes + T), space O(bytes + S) (including onMessage() and onDisconnect()).
TEST(a_hang_up_right_behind_a_redirect_is_not_a_lost_connection) {
    NetClient client;
    net::Connection gateway(-1, 1, "gateway:3000");
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Redirect));
    w.str("shard.example");
    w.u16(443);
    w.str("0123456789abcdef0123456789abcdef");
    ByteReader redirect(w.buffer());
    client.onMessage(gateway, redirect);
    client.onDisconnect(gateway, "peer closed");
    CHECK(client.status() != NetClient::Status::Failed);
    CHECK(client.lastError().empty());
}

// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(only_eternal_and_higher_loot_follows_a_player_leaving_a_server) {
    Cluster c("cluster-loot-left", 2, seedTwo);
    CHECK(apart(c));
    NetClient alice;
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {}));
    c.step(20, {&alice});
    GameServer& garden = *c.serverFor("garden");
    GameServer& desert = *c.serverFor("desert");
    const Entity body = GameServerPeer::bodyOf(garden, "alice");
    const Vec2 at = garden.world().get<Transform>(body).position;
    const net::ConnectionId owner = garden.world().get<PlayerAccount>(body).connection;
    const auto reserve = [&](Rarity rarity) {
        return GameServerPeer::loot(garden).spawnDrop(garden.world(), content().petalIndex("bone"),
            rarity, at + Vec2{3000.0, 0.0}, Realm::Overworld, {body});
    };
    const Entity eternal = reserve(Rarity::Eternal);
    const Entity super = reserve(Rarity::Super);
    const Entity epic = reserve(Rarity::Epic);
    const Entity theirs = GameServerPeer::loot(garden).spawnDrop(
        garden.world(), content().petalIndex("bone"), Rarity::Eternal, at + Vec2{3000.0, 0.0},
        Realm::Overworld, {});
    garden.world().get<DropItem>(theirs).eligible.emplace_back(NULL_ENTITY, owner + 1000);
    c.step(2, {&alice});
    CHECK_EQ(owned(c, "alice", "petal_bone", Rarity::Eternal), 0);

    const Realm to = c.realm("desert");
    CHECK(GameServerPeer::carry(garden, "alice", to, c.gateway.terrain().spawnPoint(to)));
    // Check whether the player has the expected body.
    // Callback time O(sessions * bytes), space O(1).
    CHECK(c.stepUntil({&alice}, [&] { return GameServerPeer::bodyOf(desert, "alice") != NULL_ENTITY; }));
    CHECK(c.stepUntil({&alice}, [&] { return stacked(alice, "bone", Rarity::Eternal) == 1; }));
    CHECK_EQ(GameServerPeer::record(desert, "alice").itemCount(Rarity::Eternal, "petal_bone"), 1);
    CHECK(!garden.world().isAlive(eternal));
    CHECK(garden.world().isAlive(theirs));
    // A later sweep must neither pay twice nor take the lower tiers.
    c.step(60, {&alice});
    CHECK_EQ(owned(c, "alice", "petal_bone", Rarity::Eternal), 1);
    CHECK_EQ(owned(c, "alice", "petal_bone", Rarity::Super), 0);
    CHECK_EQ(owned(c, "alice", "petal_bone", Rarity::Epic), 0);
    for (Entity drop : {super, epic}) {
        const auto* item = garden.world().tryGet<DropItem>(drop);
        CHECK(item && LootSystem::mayPickUp(*item, NULL_ENTITY, owner));
    }
}

// Check that a kill that lands after its flower crossed servers pays its bag.
// Time O(setup + ticks * servers * tickCost), space O(state) (across the cluster).
TEST(a_kill_after_crossing_servers_pays_only_eternal_and_higher_loot) {
    Cluster c("cluster-loot-late", 2, seedTwo);
    CHECK(apart(c));
    // Bobby stays in the garden: a server nobody is on simulates nothing.
    NetClient alice, bobby;
    CHECK(c.signIn(bobby, "bobby"));
    CHECK(c.join(bobby, {}));
    CHECK(c.signIn(alice, "alice"));
    CHECK(c.join(alice, {&bobby}));
    c.step(20, {&alice, &bobby});
    GameServer& garden = *c.serverFor("garden");
    GameServer& desert = *c.serverFor("desert");
    const Entity body = GameServerPeer::bodyOf(garden, "alice");
    const Vec2 at = garden.world().get<Transform>(body).position;
    Rng rng(7);
    CHECK(testsupport::loadPickupDrops(GameServerPeer::loot(garden), content()));
    const Entity mob = GameServerPeer::spawning(garden).spawnMob(
        garden.world(), garden.terrain(), content(), content().mobIndex("sponge"),
        Rarity::Legendary, at + Vec2{2500.0, 0.0}, Realm::Overworld, 0, rng, false);
    CHECK(mob != NULL_ENTITY);
    if (mob == NULL_ENTITY) return;
    garden.world().get<Bounty>(mob).credit(body, garden.world().get<Health>(mob).max);

    const int commonBefore = owned(c, "alice", "petal_rose", Rarity::Common);

    const Realm to = c.realm("desert");
    CHECK(GameServerPeer::carry(garden, "alice", to, c.gateway.terrain().spawnPoint(to)));
    // Finished off after she has gone -- her body with her -- by nobody, as a
    // poison tick would.
    c.step(3, {&alice, &bobby});
    CHECK(!garden.world().isAlive(body));
    CHECK(garden.world().isAlive(mob));
    garden.world().get<Health>(mob).current = 0;
    garden.world().add<Dead>(mob, Dead{NULL_ENTITY});
    // Check whether the player has the expected body.
    // Callback time O(sessions * bytes), space O(1).
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return GameServerPeer::bodyOf(desert, "alice") != NULL_ENTITY; }));
    CHECK(c.stepUntil({&alice, &bobby}, [&] { return stacked(alice, "rose", Rarity::Eternal) == 1; }));
    c.step(60, {&alice, &bobby});
    for (Rarity rarity : {Rarity::Common, Rarity::Super, Rarity::Eternal, Rarity::Apex}) {
        const int expected = rarity == Rarity::Common ? commonBefore : (rarity >= Rarity::Eternal ? 1 : 0);
        CHECK_EQ(owned(c, "alice", "petal_rose", rarity), expected);
        CHECK_EQ(GameServerPeer::record(desert, "alice").itemCount(rarity, "petal_rose"), expected);
    }
    std::multiset<Rarity> lying;
    Query<DropItem> drops{garden.world()};
    drops.each([&](Entity, DropItem& item) {
        if (claimed(item.eligible, body, 0)) lying.insert(item.rarity);
    });
    CHECK(lying == std::multiset<Rarity>({Rarity::Common, Rarity::Super}));
}

// A server that dies with a row the gateway has not taken hands over the
// difference. An edit of the gateway's that reached the row on loan (a market
// sale, loot banked at a crossing) is in the gateway's row already: handed
// over again with the server's own changes, it would be paid twice.
// Check that a recovered row does not hand back the gateway's own patch.
// Time O(log fields + T), space O(S).
TEST(a_recovered_row_does_not_hand_back_the_gateways_own_patch) {
    cluster::LeaseJournal journal;
    std::string error;
    CHECK(journal.open("", error));
    const std::uint64_t lent = journal.granted("u1", 7, R"({"stars":10,"name":"a"})");
    // The gateway sells something of this player's: +3 stars, patched in here.
    const Json patch = rowDifference(Json::parseOrNull(R"({"stars":10})"), Json::parseOrNull(R"({"stars":13})"));
    journal.patched("u1", 7, patch.dump(0));
    // Then the flower earns 5 here and the row goes on the link, untaken.
    journal.changed("u1", 7, R"({"stars":18,"name":"a"})");
    const auto lost = journal.unacknowledged(lent);
    CHECK_EQ(lost.size(), std::size_t(1));
    if (lost.size() != 1) return;
    // The gateway's row has the sale; the recovery adds only the 5 earned.
    Json gateway = Json::parseOrNull(R"({"stars":13,"name":"a"})");
    applyRowDifference(gateway, rowDifference(Json::parseOrNull(lost[0].base), Json::parseOrNull(lost[0].row)));
    CHECK_EQ(gateway["stars"].asDouble(), 18.0);
}
