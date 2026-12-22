#pragma once
// Run the production client and server over loopback. Each fixture owns
// its database and drives both sides of the connection from the test thread.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "client/net_client.h"
#include "server/admin_db_key.h"
#include "server/db.h"
#include "server/game_server.h"
#include "server/systems/loot.h"
#include "server/systems/combat.h"
#include "server/systems/movement.h"
#include "server/systems/petals.h"
#include "shared/game/waves.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/query.h"
#include "shared/ecs/world.h"
#include "shared/game/config.h"
#include "shared/game/generated_map.h"
#include "fixture_content.h"   // the defaults a fixture petal is filled in with
#include "test_data.h"   // dataDir(), and the scratch files every fixture here is written to

namespace flix::testsupport {

/// A scratch database path for a test that opens a Database of its own: one
/// per test name and per process, so two runs at once never share it.
/// Choose a temporary path for the test.
/// Time O(bytes + iterations), space O(bytes).
inline std::string tempPath(const char* name) {
    return tempUnique(std::string("florr-itest-") + name, ".json");
}

/// The directory a harness keeps its server's files in: one per test name and
/// per process, so two runs at once never share an account table.
///
/// The database is `<home>/db/inventory.json`, one level down, because a
/// server writes beside its database as well as into it: `backup_db` and
/// `update` put their snapshots one level ABOVE the database's own directory
/// (Database::backupDirectoryFor), which for a database sitting directly in
/// TMPDIR was TMPDIR's PARENT -- shared by every run and every other program,
/// and, for a relative TMPDIR, the repo root's own db_backups/. One level down,
/// that is `<home>/db_backups`, and nothing a harness's server writes ever
/// reaches past `<home>`.
/// Get the harness home.
/// Time O(bytes + iterations), space O(bytes).
inline std::string harnessHome(const char* name) {
    return tempRoot() + "/florr-itest-" + name + "-" + std::to_string(::getpid());
}

/// What a harness puts on disk, and the cleanup of it.
///
/// A member of Harness declared BEFORE its server, so it is destroyed AFTER
/// it -- which is the whole point. ~GameServer destroys the Database, and
/// ~Database saves a dirty database on the way out (one is dirty at the end of
/// almost every test: a login, a registration, the first load of a missing
/// file). A removal in ~Harness's own body ran before that save, which then
/// wrote the file straight back, so every harness test left its database
/// behind. Only the files a harness writes are removed by name; the
/// directories are rmdir'd, which leaves alone one that still holds anything
/// -- a backup a test did not clean up says so by staying.
struct HarnessFiles {
    std::string home;
    std::string dbPath;

    // Initialize the harness files.
    // Time O(bytes + iterations), space O(bytes).
    explicit HarnessFiles(const char* name)
        : home(harnessHome(name)), dbPath(home + "/db/inventory.json") {
        // Both levels before anything opens the database: save() writes a
        // temporary file beside it and renames it into place, which needs the
        // directory to be there already.
        ::mkdir(home.c_str(), 0755);
        ::mkdir((home + "/db").c_str(), 0755);
        // A run that crashed with this pid left its files behind.
        std::remove(dbPath.c_str());
        std::remove((dbPath + ".journal").c_str());
        std::remove(admin_db::keyFileFor(dbPath).c_str());
        std::remove(AdminLog::fileFor(dbPath).c_str());
    }
    // Release resources held by the harness files.
    // Time O(bytes), space O(bytes).
    ~HarnessFiles() {
        std::remove(dbPath.c_str());
        std::remove((dbPath + ".tmp").c_str());
        std::remove((dbPath + ".journal").c_str());
        std::remove((dbPath + ".journal.tmp").c_str());
        std::remove(admin_db::keyFileFor(dbPath).c_str());
        std::remove(AdminLog::fileFor(dbPath).c_str());
        std::remove((AdminLog::fileFor(dbPath) + ".unreadable").c_str());
        std::remove((dbPath + ".cluster").c_str());
        std::remove((dbPath + ".replica").c_str());
        std::remove((dbPath + ".replica.journal").c_str());
        std::remove((dbPath + ".replica.of").c_str());
        ::rmdir((home + "/db").c_str());
        ::rmdir((home + "/db_backups").c_str());
        ::rmdir(home.c_str());
    }
    HarnessFiles(const HarnessFiles&) = delete;
    HarnessFiles& operator=(const HarnessFiles&) = delete;
};

/// A server on a free port with an empty database, plus the plumbing to step
/// it and its clients forward together.
struct Harness {
    /// Must stay ABOVE `server`: see HarnessFiles for why the order is the
    /// cleanup.
    HarnessFiles files;
    GameServer server;
    /// `files.dbPath`, kept under the name every test already reads.
    std::string dbPath;
    std::uint16_t port = 0;
    bool ready = false;
    double clock = 0;
    /// For tests that need to ask the terrain for a point. Separate from the
    /// server's own stream so a probe cannot shift what the simulation rolls.
    Rng probeRng{0xA11CE};

    /// `seed` runs against the database file BEFORE the server opens it, for
    /// tests that need an account to already own something.
    ///
    /// `contentDir` is the data directory to boot on, defaulting to the staged
    /// one. A test that needs a map the shipped data does not have -- a second
    /// realm to teleport into, a door that is not pickable -- stages one of its
    /// own with stageDataDir() or twoMapDataDir() below and passes it here. The
    /// alternative is bending the shipped map into a test rig, which makes the
    /// game's own data a test fixture and stops an author from changing it.
    /// `bots` is the bot population to run with, or -1 for the server's usual
    /// one. The bots are spread over every biome a player can pick, and each
    /// is born in one of its map's doors or beginner bands, so one can be
    /// standing exactly where a joining player is put down -- which is right
    /// for a live server and fatal to any test that says "these are the only
    /// flowers in sight" or "this mob lived long enough to act". Those pass 0;
    /// bot_tests.cpp leaves it alone. `configure`, if given, sees the config
    /// last, for a field none of the above covers.
    /// Initialize the test harness.
    /// Time O(attempts + bytes + T), space O(bytes + S) (including HarnessFiles() and start()).
    explicit Harness(const char* dbName,
                     const std::function<void(const std::string&)>& seed = {},
                     const std::string& contentDir = dataDir(), int bots = -1,
                     const std::function<void(ServerConfig&)>& configure = {})
        : files(dbName) {
        dbPath = files.dbPath;
        if (seed) seed(dbPath);

        ServerConfig config;
        config.dataDir = contentDir;
        config.databasePath = dbPath;
        config.worldSeed = 12345;
        config.botCount = bots;
        // The cheapest cost there is, as seedUser() writes its accounts at: a
        // test about accounts is not a test of how slow bcrypt is.
        config.passwordCost = crypto::kBcryptMinCost;
        // A rift that opened because the suite ran across the top of an hour
        // would be in every test's way; the tests of it turn it back on.
        config.hourlyRifts = false;
        // A disconnect takes the flower out at once, as the suite was written
        // for; the tests of the reconnect grace turn it back on.
        config.reconnectGraceMillis = 0;
        // A restart needs the original listener address. Other fixtures
        // can take a free port, starting at a different offset per process.
        config.port = 0;
        if (configure) configure(config);
        const auto requestedPort = config.port;
        constexpr int poolSize = 60;
        const int attempts = requestedPort ? 1 : poolSize;
        std::string error;
        for (int i = 0; i < attempts; ++i) {
            const auto candidate = static_cast<std::uint16_t>(47100 + (::getpid() + i) % poolSize);
            config.port = requestedPort ? requestedPort : candidate;
            if (!server.start(config, error)) continue;
            port = config.port;
            ready = true;
            break;
        }
        if (!ready) std::printf("  harness could not start a server: %s\n", error.c_str());
    }

    /// Advances the simulation by `ticks`, servicing both ends each step.
    ///
    /// The server's socket and its simulation are stepped separately, exactly
    /// as run() interleaves them, so a test sees the same ordering production
    /// does rather than a convenient fiction.
    ///
    /// Each poll may wait a millisecond, because loopback delivery is not
    /// instant -- on macOS about one send in five is not yet readable when the
    /// sender returns -- and a poll that gave up at once would see a reply a
    /// step late. But a wait only ever ends early because bytes arrived, and
    /// the peer runs on this same thread, so once everything it wrote has been
    /// read, the wait cannot end in anything: it is a millisecond spent for
    /// nothing, and it used to be most of the suite's running time. So each
    /// poll waits exactly when something may still be on its way to it (see
    /// clientWait and serverWait) and otherwise looks and moves on, which
    /// delivers every byte on the same step it was delivered on before.
    /// Advance the test server and its clients.
    /// Time O(ticks * (clients + stepCost)), space O(peakState) (including client and server state).
    void step(int ticks, std::vector<NetClient*> clients) {
        for (int i = 0; i < ticks; ++i) {
            for (NetClient* c : clients) c->poll(clientWait(*c));
            server.serviceNetwork(serverWait(clients));
            clock += net::kTickMillis;
            server.tick(clock);
            server.serviceNetwork(0);
            for (NetClient* c : clients) c->poll(clientWait(*c));
        }
    }

    /// The server's end of `client`'s connection, or null when it cannot be
    /// told apart: the connect has not finished, the server has not accepted
    /// it yet, or the server is already hanging up on it. Paired by port: the
    /// client's local port is the server's view of its peer's.
    /// Get the server end.
    /// Time O(connections), space O(1).
    net::Connection* serverEndOf(const NetClient& client) {
        const net::Connection* mine = client.dialer().connection();
        if (mine == nullptr || !mine->open() || !client.dialer().connected()) return nullptr;
        const int port = socketPort(mine->fd(), false);
        if (port <= 0) return nullptr;
        net::Connection* theirs = nullptr;
        // Check the matching connection.
        // Callback time O(1), space O(1).
        server.listener().each([&](net::Connection& c) {
            if (theirs == nullptr && c.open() && !c.closing() && socketPort(c.fd(), true) == port) {
                theirs = &c;
            }
        });
        return theirs;
    }

    /// How long `client`'s poll may wait: a millisecond while the server has
    /// written it bytes it has not read -- or while that cannot be told -- and
    /// none once it has read everything the server sent. Also while it holds
    /// bytes the kernel has not taken yet, as before: a full socket can empty
    /// during the wait, and on one with room the poll returns at once anyway.
    /// Get the client wait.
    /// Time O(connections + T), space O(S) (including polling).
    int clientWait(const NetClient& client) {
        const net::Connection* theirs = serverEndOf(client);
        if (theirs == nullptr) return 1;
        const net::Connection& mine = *client.dialer().connection();
        return theirs->bytesWritten() > mine.bytesRead() || mine.pendingBytes() > 0 ? 1 : 0;
    }

    /// How long the server's poll may wait: a millisecond while any client
    /// has written it bytes it has not read, while a client is still being
    /// accepted, while it holds a connection none of `clients` accounts for
    /// -- a client the test is not stepping may have sent it anything -- and
    /// while it has bytes queued that the kernel has not taken yet.
    /// Get the server wait.
    /// Time O(clients * connections + T), space O(S) (including polling).
    int serverWait(const std::vector<NetClient*>& clients) {
        std::size_t accounted = 0;
        for (const NetClient* c : clients) {
            const net::Connection* mine = c->dialer().connection();
            if (mine == nullptr || !mine->open()) continue;
            const net::Connection* theirs = serverEndOf(*c);
            if (theirs == nullptr || mine->bytesWritten() > theirs->bytesRead()) return 1;
            ++accounted;
        }
        if (accounted != server.listener().connectionCount()) return 1;
        bool queued = false;
        // Inspect each connection.
        // Callback time O(1), space O(1).
        server.listener().each([&](net::Connection& c) { queued = queued || c.pendingBytes() > 0; });
        return queued ? 1 : 0;
    }

    /// A socket's own port (`peer` false) or its peer's (`peer` true), or 0.
    /// Get the socket port.
    /// Time O(1), space O(1).
    static int socketPort(int fd, bool peer) {
        sockaddr_storage address{};
        socklen_t length = sizeof address;
        auto* raw = reinterpret_cast<sockaddr*>(&address);
        if ((peer ? ::getpeername(fd, raw, &length) : ::getsockname(fd, raw, &length)) != 0) return 0;
        if (address.ss_family == AF_INET) {
            return ntohs(reinterpret_cast<const sockaddr_in*>(&address)->sin_port);
        }
        if (address.ss_family == AF_INET6) {
            return ntohs(reinterpret_cast<const sockaddr_in6*>(&address)->sin6_port);
        }
        return 0;
    }

    /// Steps until `done` holds or the budget runs out; returns whether it did.
    /// Advance the test until the condition is met or time runs out.
    /// Time O(ticks * (clients + stepCost) + T), space O(peakState + S) (including predicate calls).
    template <class F>
    bool stepUntil(std::vector<NetClient*> clients, F done, int maxTicks = 400) {
        for (int i = 0; i < maxTicks; ++i) {
            step(1, clients);
            if (done()) return true;
        }
        return false;
    }
};

// ---------------------------------------------------------------------------
// Synthetic map fixtures
// ---------------------------------------------------------------------------
//
// A data directory the server can boot on, built out of the staged content's
// mobs and petals plus maps written here. Anything that depends on how the
// maps are laid out -- a teleporter that lands somewhere, a door an admin may
// name but the picker may not offer -- gets a world of its own, so the test
// holds still while the author redraws the shipped maps, and a fixture the
// test can read is a better statement of the invariant than a rectangle
// hidden in the game's art.

/// The tileset every fixture map paints from: ground, wall, water, and one
/// DIAGONAL wall whose collision is half its cell.
///
/// Nothing is tagged solid, because there is no such tag: a cell blocks where
/// a layer with `has_collision` paints a tile that CARRIES COLLISION SHAPES,
/// which is Tiled's own semantic (shared/game/tiled_map.h). So each blocking
/// tile here declares an `objectgroup`, exactly as maps/tileset.tsj does --
/// the three whole-cell ones a rectangle over the entire tile, and
/// `castle_tri` a triangle over the half below its diagonal. A tile with no
/// objectgroup (the grass) contributes no collision wherever it is painted,
/// which is what makes the background layer scenery twice over.
///
/// The shapes are in the TILE'S OWN IMAGE SPACE, which is what Tiled's Tile
/// Collision Editor draws in and what the loader reads them in -- 300 here,
/// against 256-unit cells, so the load scales them by 256/300 and a whole-tile
/// shape still comes out a whole cell. (This is an image-collection tileset, so
/// every tile declares its image size and the tileset-level
/// tilewidth/tileheight is only the display grid; the two agree here.) Every
/// shape below is the whole tile or a fixed fraction of it, so the scale never
/// makes an expected number in a test an arithmetic puzzle.
///
/// `water` is the one tag left on a tile and it says only what KIND of blocker
/// a colliding cell is -- exactly as maps/tileset.tsj uses it.
/// Build the test tileset.
/// Time O(1), space O(1).
inline std::string fixtureTileset() {
    return R"({
 "columns": 0,
 "grid": { "height": 300, "orientation": "orthogonal", "width": 300 },
 "name": "fixture",
 "tilecount": 4,
 "tiledversion": "1.10.1",
 "tileheight": 300,
 "tilerendersize": "grid",
 "tilewidth": 300,
 "type": "tileset",
 "version": "1.10",
 "tiles": [
  { "id": 0, "image": "tiles/grass_c_0.svg", "imageheight": 300, "imagewidth": 300,
    "properties": [ { "name": "covers_everything", "type": "bool", "value": true } ] },
  { "id": 1, "image": "tiles/castle_c_0.svg", "imageheight": 300, "imagewidth": 300,
    "properties": [ { "name": "covers_everything", "type": "bool", "value": true } ],
    "objectgroup": { "draworder": "index", "id": 2, "name": "", "opacity": 1,
      "type": "objectgroup", "visible": true, "x": 0, "y": 0,
      "objects": [ { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true,
                     "x": 0, "y": 0, "width": 300, "height": 300 } ] } },
  { "id": 2, "image": "tiles/water_c_0.svg", "imageheight": 300, "imagewidth": 300,
    "properties": [ { "name": "water", "type": "bool", "value": true },
                    { "name": "covers_everything", "type": "bool", "value": true } ],
    "objectgroup": { "draworder": "index", "id": 2, "name": "", "opacity": 1,
      "type": "objectgroup", "visible": true, "x": 0, "y": 0,
      "objects": [ { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true,
                     "x": 0, "y": 0, "width": 300, "height": 300 } ] } },
  { "id": 3, "image": "tiles/castle_tri_0.svg", "imageheight": 300, "imagewidth": 300,
    "properties": [ { "name": "covers_everything", "type": "bool", "value": true } ],
    "objectgroup": { "draworder": "index", "id": 2, "name": "", "opacity": 1,
      "type": "objectgroup", "visible": true, "x": 0, "y": 0,
      "objects": [ { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true,
                     "x": 0, "y": 0, "width": 0, "height": 0,
                     "polygon": [ { "x": 0, "y": 0 }, { "x": 300, "y": 300 },
                                  { "x": 0, "y": 300 } ] } ] } }
 ]
})";
}

/// One `player_spawns` object: a door rectangle with its authored properties.
///
/// `spawnId` empty exercises the id fallback the shipped map relies on -- no
/// Tiled name, no `spawnId`, just a label.
/// Build the test door.
/// Time O(bytes), space O(bytes).
inline std::string fixtureDoor(const std::string& spawnId, const std::string& label,
                               double x, double y, double w, double h, bool pickable = true,
                               double order = 0.0) {
    std::string out = "{ \"id\": " + std::to_string(static_cast<int>(x + y) + 1) +
                      ", \"name\": \"\", \"type\": \"player_spawn\", \"visible\": true," +
                      " \"rotation\": 0, \"x\": " + std::to_string(x) +
                      ", \"y\": " + std::to_string(y) + ", \"width\": " + std::to_string(w) +
                      ", \"height\": " + std::to_string(h) + ", \"properties\": [";
    if (!spawnId.empty()) {
        out += "{ \"name\": \"spawnId\", \"type\": \"string\", \"value\": \"" + spawnId + "\" },";
    }
    out += "{ \"name\": \"label\", \"type\": \"string\", \"value\": \"" + label + "\" },";
    out += "{ \"name\": \"order\", \"type\": \"float\", \"value\": " + std::to_string(order) + " },";
    out += std::string("{ \"name\": \"pickable\", \"type\": \"bool\", \"value\": ") +
           (pickable ? "true" : "false") + " }]}";
    return out;
}

/// One `spawns` object WITH a difficulty: a spawn BAND, which owns a
/// population of its own at the tier that difficulty buys. Ground no band
/// covers grows nothing at all, so a fixture map that wants mobs needs one of
/// these whatever else it carries. (The same object with no difficulty is a
/// mob REGION, which only answers a band standing on it that named no roster;
/// no fixture here needs one.)
///
/// A number, not a rarity name -- zero is fully common and three hundred is
/// eternal with a little apex in it; see the difficulty curve in
/// shared/game/difficulty.h. Written as a float property because that is what
/// Tiled writes for any number an author types into one.
/// Build the test band.
/// Time O(bytes), space O(bytes).
inline std::string fixtureBand(double x, double y, double w, double h, const std::string& mobs,
                               double difficulty) {
    return "{ \"id\": 81, \"name\": \"\", \"type\": \"spawn\", \"visible\": true,"
           " \"rotation\": 0, \"x\": " + std::to_string(x) +
           ", \"y\": " + std::to_string(y) + ", \"width\": " + std::to_string(w) +
           ", \"height\": " + std::to_string(h) + ", \"properties\": ["
           "{ \"name\": \"difficulty\", \"type\": \"float\", \"value\": " +
           std::to_string(difficulty) + " },"
           "{ \"name\": \"mobs\", \"type\": \"string\", \"value\": \"" + mobs + "\" }]}";
}

/// One `teleporters` object: a POINT, which is how every pad is authored.
/// Build the test pad.
/// Time O(bytes), space O(bytes).
inline std::string fixturePad(double x, double y, const std::string& targetMap,
                              const std::string& targetSpawn) {
    return "{ \"id\": 90, \"name\": \"\", \"type\": \"teleporter\", \"visible\": true,"
           " \"rotation\": 0, \"width\": 0, \"height\": 0, \"x\": " + std::to_string(x) +
           ", \"y\": " + std::to_string(y) + ", \"properties\": ["
           "{ \"name\": \"targetMap\", \"type\": \"string\", \"value\": \"" + targetMap + "\" },"
           "{ \"name\": \"targetSpawn\", \"type\": \"string\", \"value\": \"" + targetSpawn +
           "\" }]}";
}

/// One `teleporters` object in the paired form: the pad's own `id` and the
/// pad it leads to, `to`, which may be on any map.
/// Build the test linked pad.
/// Time O(bytes), space O(bytes).
inline std::string fixtureLinkedPad(double x, double y, const std::string& id,
                                    const std::string& to) {
    return "{ \"id\": 91, \"name\": \"\", \"type\": \"\", \"visible\": true, \"point\": true,"
           " \"rotation\": 0, \"width\": 0, \"height\": 0, \"x\": " + std::to_string(x) +
           ", \"y\": " + std::to_string(y) + ", \"properties\": ["
           "{ \"name\": \"id\", \"type\": \"string\", \"value\": \"" + id + "\" },"
           "{ \"name\": \"to\", \"type\": \"string\", \"value\": \"" + to + "\" }]}";
}

/// One `npcs` object: a POINT naming the NPC that stands there and its tier.
/// An empty `npc` writes the object without one, which the reader drops.
/// Build the test NPC.
/// Time O(bytes), space O(bytes).
inline std::string fixtureNpc(double x, double y, const std::string& npc,
                              const std::string& rarity) {
    std::string out = "{ \"id\": 95, \"name\": \"\", \"type\": \"npc\", \"visible\": true,"
                      " \"point\": true, \"rotation\": 0, \"width\": 0, \"height\": 0,"
                      " \"x\": " + std::to_string(x) + ", \"y\": " + std::to_string(y) +
                      ", \"properties\": [";
    std::string properties;
    if (!npc.empty()) {
        properties += "{ \"name\": \"npc\", \"type\": \"string\", \"value\": \"" + npc + "\" }";
    }
    if (!rarity.empty()) {
        if (!properties.empty()) properties += ",";
        properties += "{ \"name\": \"rarity\", \"type\": \"string\", \"value\": \"" + rarity +
                      "\" }";
    }
    return out + properties + "]}";
}

/// A Tiled map `cols` x `rows`, plus whatever objects the caller names on each
/// of the object layers the game reads.
///
/// Deliberately the same shape the real reader sees: one external tileset,
/// plain-array layer data, and THREE tile layers whose `has_collision`
/// properties are the only thing that decides collision --
///
///     background   has_collision false   painted everywhere, never blocks
///     water        has_collision true    the water tiles
///     walls        has_collision true    the solid tiles
///
/// -- exactly as maps/garden.tmj is built. `solidAt` says which cells the
/// walls layer paints; the default is a one-cell border, which is what most
/// callers want. `waterAt` is the same for the water layer, and a cell it
/// claims is a blocker of a different KIND: it still stops a body, and its
/// shape is what inWater() is true of. `diagonalAt` paints the DIAGONAL wall tile,
/// whose authored shape is the triangle below its diagonal -- a cell that
/// blocks half of itself, which is what the whole map is made of now and what
/// a whole-cell collision reader cannot tell from a full wall.
///
/// Note the background layer: it paints every cell, INCLUDING the ones under
/// the walls, and it never blocks a thing -- twice over, since its tile
/// carries no collision shapes either.
/// Build the test map.
/// Time O(tiles + bytes + T), space O(tiles + bytes + S) (including layer serialization).
inline std::string fixtureMap(int cols, int rows, const std::string& doors,
                              const std::string& pads, const std::string& spawns = {},
                              const std::function<bool(int, int)>& solidAt = {},
                              const std::function<bool(int, int)>& waterAt = {},
                              const std::function<bool(int, int)>& diagonalAt = {},
                              const std::string& npcs = {}) {
    std::string background, wall, water;
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < cols; ++x) {
            const bool border = x == 0 || y == 0 || x == cols - 1 || y == rows - 1;
            const bool diagonal = diagonalAt && diagonalAt(x, y);
            const bool solid = !diagonal && (solidAt ? solidAt(x, y) : border);
            const bool wet = waterAt && waterAt(x, y) && !solid && !diagonal;
            if (!background.empty()) { background += ","; wall += ","; water += ","; }
            background += "1";
            wall += diagonal ? "4" : (solid ? "2" : "0");
            water += wet ? "3" : "0";
        }
    }
    const std::string size = std::to_string(cols);
    const std::string tall = std::to_string(rows);
    // Tiled writes a layer's custom properties exactly like this, and the
    // property is absent rather than false on a layer nobody ticked -- which
    // is the case the reader has to read as "scenery".
    const char* collides = R"("properties": [ { "name": "has_collision", "type": "bool", "value": true } ],)";
    std::string out = R"({
 "compressionlevel": -1, "infinite": false, "orientation": "orthogonal",
 "renderorder": "right-down", "tiledversion": "1.10.1", "type": "map",
 "version": "1.10", "nextlayerid": 9, "nextobjectid": 9,
 "tilewidth": 256, "tileheight": 256,
 "width": )" + size + R"(, "height": )" + tall + R"(,
 "tilesets": [ { "firstgid": 1, "source": "fixture.tsj" } ],
 "layers": [
  { "type": "tilelayer", "id": 1, "name": "background", "opacity": 1, "visible": true,
    "x": 0, "y": 0, "width": )" + size + R"(, "height": )" + tall + R"(,
    "data": [)" + background + R"(] },
  { "type": "tilelayer", "id": 2, "name": "water", "opacity": 1, "visible": true,
    )" + collides + R"(
    "x": 0, "y": 0, "width": )" + size + R"(, "height": )" + tall + R"(,
    "data": [)" + water + R"(] },
  { "type": "tilelayer", "id": 3, "name": "walls", "opacity": 1, "visible": true,
    )" + collides + R"(
    "x": 0, "y": 0, "width": )" + size + R"(, "height": )" + tall + R"(,
    "data": [)" + wall + R"(] },
  { "type": "objectgroup", "id": 4, "name": "player_spawns", "draworder": "topdown",
    "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [)" + doors + R"(] },
  { "type": "objectgroup", "id": 5, "name": "teleporters", "draworder": "topdown",
    "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [)" + pads + R"(] },
  { "type": "objectgroup", "id": 6, "name": "spawns", "draworder": "topdown",
    "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [)" + spawns + R"(] },
  { "type": "objectgroup", "id": 7, "name": "npcs", "draworder": "topdown",
    "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [)" + npcs + R"(] }
 ]
})";
    return out;
}

/// The wall pattern for a map at least as SOLID as the shipped ones.
///
/// garden.tmj paints a colliding tile on about half its cells -- water, dirt
/// and castle all collide -- and every placement path on the server has to
/// survive that. So does this: a solid border, one clear room at the top left
/// for the door, and everywhere else walls except a grid of corridors, one row
/// in four and one column in five. That is 60% solid and, unlike a scatter of
/// open cells, it is CONNECTED: a body can walk from any open cell to any
/// other, which is what makes it a map rather than a set of pockets.
/// Get the dense walls.
/// Time O(1), space O(1).
inline std::function<bool(int, int)> denseWalls(int cols, int rows, int roomCols, int roomRows) {
    // Choose wall tiles for a dense test map.
    // Callback time O(1), space O(1).
    return [cols, rows, roomCols, roomRows](int x, int y) {
        if (x == 0 || y == 0 || x == cols - 1 || y == rows - 1) return true;
        if (x >= 1 && y >= 1 && x <= roomCols && y <= roomRows) return false;   // the door's room
        return !(y % 4 == 1 || x % 5 == 1);
    };
}

/// A data directory with the staged content and the caller's maps in it.
///
/// `maps` is (file stem, .tmj text). The manifest is written in that order, so
/// maps[0] is the overworld and maps[1] the next realm -- the same rule the
/// shipped maps.json follows. Returns the directory, or "" when it could not
/// be staged.
/// Prepare the data directory.
/// Time O(maps * bytes + iterations), space O(bytes).
inline std::string stageDataDir(const std::string& name,
                                const std::vector<std::pair<std::string, std::string>>& maps) {
    const std::string dir = tempDir("florr-fixture-" + name + "-" + std::to_string(::getpid()));
    // All three are what a server boots on -- a directory with no drop table
    // is refused at start like one with no mobs -- so a failed copy of any of
    // them fails the staging rather than the server a test then starts.
    for (const char* file : {"mobs.json", "petals.json", "mob_drops.json"}) {
        if (!copyFile(dataDir() + "/" + file, dir + "/" + file)) return std::string();
    }
    if (!writeText(dir + "/fixture.tsj", fixtureTileset())) return std::string();
    // The art itself is optional: a missing tile file is one warning in the
    // client's sprite cache, never a failure, and no test here renders. It is
    // copied flat, beside the tileset, because the loader resolves a tile's
    // image by its file name alone.
    copyFile(dataDir() + "/grass_c_0.svg", dir + "/grass_c_0.svg");
    copyFile(dataDir() + "/castle_c_0.svg", dir + "/castle_c_0.svg");
    copyFile(dataDir() + "/water_c_0.svg", dir + "/water_c_0.svg");
    copyFile(dataDir() + "/castle_tri_0.svg", dir + "/castle_tri_0.svg");

    std::string manifest = "{\n  \"maps\": [";
    for (std::size_t i = 0; i < maps.size(); ++i) {
        if (!writeText(dir + "/" + maps[i].first + ".tmj", maps[i].second)) return std::string();
        if (i != 0) manifest += ",";
        manifest += "\n    { \"file\": \"" + maps[i].first + ".tmj\" }";
    }
    manifest += "\n  ]\n}\n";
    if (!writeText(dir + "/maps.json", manifest)) return std::string();
    return dir;
}

/// The standard two-map fixture world.
///
/// `meadow` is the overworld: two pickable doors, `meadow` first in button
/// order, and a pad in cell (12, 3) into `warren`. `warren` is a second,
/// differently-sized realm whose only door, `warren_gate`, is NOT pickable --
/// the arrangement the picker's two lists exist for. The shipped termite mound
/// has doors like that too, but this keeps its own, so a test of the picker
/// does not move when the mound is redrawn.
/// Get two map data directory.
/// Time O(bytes + T), space O(bytes + S).
inline std::string twoMapDataDir(const std::string& name) {
    // Placed in CELLS times the cell size rather than in spelled-out pixels:
    // a door is meant to sit on particular ground, and only the cell says
    // which ground that is.
    const double cell = kTileSize;
    const std::string meadow =
        fixtureMap(24, 24,
                   fixtureDoor("meadow", "Meadow", cell * 2, cell * 2, cell * 4, cell * 4, true,
                               0.0) +
                       "," +
                       fixtureDoor("dunes", "Dunes", cell * 16, cell * 16, cell * 4, cell * 4,
                                   true, 1.0),
                   fixturePad(cell * 12, cell * 3, "warren", "warren_gate"));
    const std::string warren =
        fixtureMap(16, 16,
                   fixtureDoor("warren_gate", "Warren", cell * 3, cell * 3, cell * 3, cell * 3,
                               false, 0.0),
                   std::string());
    return stageDataDir(name, {{"meadow", meadow}, {"warren", warren}});
}

/// A one-map world that is MOSTLY WALL, denser still than the shipped garden.
///
/// 32x32 cells, three fifths of it solid, with two doors:
///
///   `hollow` -- pickable, order 0, in the one clear room. This is where a
///               join with no choice lands.
///   `cellar` -- NOT pickable, and drawn over a single cell that is SOLID all
///               the way across. A door an author placed badly, which is the
///               case every "give up and use the rectangle's centre" fallback
///               used to hand back a point inside a wall for.
///
/// Every placement path the server has -- the join, the respawn, the bots, a
/// band fill, a drop -- runs on this, and a path that quietly gives up on a
/// dense map shows up here rather than in the game.
/// Get the dense map data directory.
/// Time O(bytes + T), space O(bytes + S).
inline std::string denseMapDataDir(const std::string& name) {
    const int side = 32;
    const double cell = kTileSize;
    const std::string world =
        fixtureMap(side, side,
                   fixtureDoor("hollow", "Hollow", cell * 2, cell * 2, cell * 4, cell * 4, true,
                               0.0) +
                       "," +
                       // Cell (12, 14) exactly: denseWalls() makes it solid, and
                       // a door over exactly one solid cell is the case the
                       // fallback exists for.
                       fixtureDoor("cellar", "Cellar", cell * 12, cell * 14, cell, cell, false,
                                   1.0),
                   std::string(),
                   // A difficulty-0 BAND over the whole map, so the spawner has
                   // somewhere to put anything at all: ground no band covers
                   // grows nothing, and this fixture exists to watch mobs be
                   // placed on awkward terrain. It names its roster outright
                   // because the map's id is its default mob group and
                   // `hollow` is not a group mobs.json defines.
                   fixtureBand(0, 0, side * kTileSize, side * kTileSize, "garden 100%", 0.0),
                   denseWalls(side, side, 6, 6));
    return stageDataDir(name, {{"hollow", world}});
}

/// A copy of the staged data directory -- the shipped content and every
/// shipped map, the very files a server boots on -- with ONE map edited, for a
/// test that needs the real world with something in it the shipped files no
/// longer carry.
///
/// `edit` is handed `mapStem`'s parsed document to change in place, and false
/// from it fails the staging. Every other file is copied byte for byte, and
/// only what a server reads is copied at all: the content, the drop table, the
/// manifest, its maps and the tilesets they name -- not the tile art or the
/// font, which no harness server draws. An empty `mapStem` edits no map and
/// copies them all. Returns the directory, or "" when it could not be staged.
/// Prepare the shipped data directory.
/// Time O(n^3 + T), space O(bytes + entries * items + S) (amortized).
inline std::string stageShippedDataDir(const std::string& name, const std::string& mapStem,
                                       const std::function<bool(Json&)>& edit) {
    const std::string dir = tempDir("florr-fixture-" + name + "-" + std::to_string(::getpid()));
    for (const char* file : {"mobs.json", "petals.json", "mob_drops.json", "maps.json"}) {
        if (!copyFile(dataDir() + "/" + file, dir + "/" + file)) return std::string();
    }
    Json manifest;
    std::string error;
    if (!Json::parseFile(dataDir() + "/maps.json", manifest, error)) return std::string();
    std::vector<std::string> tilesets;
    bool edited = false;
    for (const Json& entry : manifest["maps"].items()) {
        // A generated map has no file: it is baked from the manifest (copied
        // above) and the tileset it paints with.
        if (isGeneratedMapEntry(entry)) {
            if (std::find(tilesets.begin(), tilesets.end(), "tileset.tsj") == tilesets.end()) {
                tilesets.push_back("tileset.tsj");
            }
            continue;
        }
        const std::string file = entry["file"].asString();
        Json map;
        if (file.empty() || !Json::parseFile(dataDir() + "/" + file, map, error)) {
            return std::string();
        }
        const Json& read = map;
        for (const Json& tileset : read["tilesets"].items()) {
            const std::string source = tileset["source"].asString();
            if (source.empty()) continue;
            if (std::find(tilesets.begin(), tilesets.end(), source) == tilesets.end()) {
                tilesets.push_back(source);
            }
        }
        if (file != mapStem + ".tmj") {
            if (!copyFile(dataDir() + "/" + file, dir + "/" + file)) return std::string();
            continue;
        }
        if (!edit(map) || !map.writeFile(dir + "/" + file)) return std::string();
        edited = true;
    }
    // A stem the manifest does not name edits nothing, and a test that
    // thought it had changed the world would be testing the shipped one.
    if (!mapStem.empty() && !edited) return std::string();
    for (const std::string& tileset : tilesets) {
        if (!copyFile(dataDir() + "/" + tileset, dir + "/" + tileset)) return std::string();
    }
    return dir;
}

/// Adds `petals` -- a JSON object of entries the test writes -- to the
/// petals.json of a directory stageDataDir() or stageShippedDataDir() made,
/// beside the shipped ones, for a test that runs a server with a petal of its
/// own. What a shipped petal does, and whether it is there at all, is the
/// author's to change, so a test about a kind of petal brings one rather than
/// equipping whichever shipped petal is that kind today. Each entry gets the
/// fixture defaults (fixture_content.h fixturePetals); an id the shipped file
/// also uses is replaced. False when the file could not be rewritten.
/// Add the petals.
/// Time O(n^2), space O(bytes + depth).
inline bool addPetals(const std::string& dir, const std::string& petals) {
    Json merged;
    Json added;
    std::string error;
    if (!Json::parseFile(dir + "/petals.json", merged, error) ||
        !Json::parse(test::fixturePetals(petals), added, error) || !merged.isObject() ||
        !added.isObject()) {
        std::printf("  the fixture petals could not be staged: %s\n", error.c_str());
        return false;
    }
    for (const std::string& id : added.keys()) merged[id] = added[id];
    return merged.writeFile(dir + "/petals.json");
}

/// A copy of the staged data directory, every shipped map included, with
/// `petals` added to its petals.json (addPetals). Returns the directory, or ""
/// when it could not be staged.
/// Prepare the data directory with petals.
/// Time O(bytes + T), space O(bytes + S).
inline std::string stageDataDirWithPetals(const std::string& name, const std::string& petals) {
    const std::string dir = stageShippedDataDir(name, std::string(), {});
    if (dir.empty() || !addPetals(dir, petals)) return std::string();
    return dir;
}

/// Deletes a directory stageDataDir() or stageShippedDataDir() made, files
/// and all.
/// Remove the data directory.
/// Time O(bytes), space O(bytes).
inline void removeDataDir(const std::string& dir) {
    if (dir.empty()) return;
    // No <filesystem>: this tree targets a toolchain without it in the wasm
    // build, and the fixture's shape is known -- flat files and nothing else.
    const std::string command = "rm -rf '" + dir + "'";
    if (std::system(command.c_str()) != 0) {
        std::printf("  could not remove fixture dir %s\n", dir.c_str());
    }
}

// Connect a test client to the server.
// Time O(T), space O(S) (including connect() and stepUntil()).
inline bool connectClient(Harness& h, NetClient& client) {
    client.contentHash = content().contentHash();
    if (!client.connect("127.0.0.1", h.port)) return false;
    // Check whether the client is ready.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Ready; });
}

/// Registers `name` and waits for the account state to arrive.
/// Sign in to the new.
/// Time O(bytes + T), space O(bytes + S).
inline bool loginNew(Harness& h, NetClient& client, const char* name, const char* password) {
    if (!connectClient(h, client)) return false;
    client.requestRegister(name, password);
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; });
}

/// Logs an account a seed wrote in, and waits for the account state to arrive.
/// Sign in as the selected player.
/// Time O(bytes + T), space O(bytes + S).
inline bool loginAs(Harness& h, NetClient& client, const char* name, const char* password) {
    if (!connectClient(h, client)) return false;
    client.requestLogin(name, password);
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; });
}

/// Pages the whole Browse listing `sort` + `search` into `client`, a page at a
/// time, as a player scrolling to the bottom of the tab would; `others` are
/// stepped too. Every skin it lists is then in skinCatalog() as well. False if
/// a page never arrives.
/// Check the browse all.
/// Time O(items + T), space O(items + S) (including browseSkins() and stepUntil()).
inline bool browseAll(Harness& h, NetClient& client, std::vector<NetClient*> others = {},
                      SkinSort sort = SkinSort::Newest, const std::string& search = {}) {
    others.push_back(&client);
    for (int page = 0; page < 100; ++page) {
        client.browseSkins(sort, search, true);
        const NetClient::SkinBrowse& listing = client.skinBrowse();
        if (!listing.pending) {
            if (listing.loaded && listing.skins.size() >= listing.total) return true;
            return false;   // refused, or not signed in: nothing is on its way
        }
        // Check whether the list of skins has updated.
        // Callback time O(1), space O(1).
        if (!h.stepUntil(others, [&] { return !client.skinBrowse().pending; })) return false;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Seeds: accounts written into the database before the server opens it
// ---------------------------------------------------------------------------

/// A registered account with a known password, so a test can log clients in
/// against the same database. `admin` sets the account's admin flag, which is
/// what makes it a full admin -- never its name -- and `adminTier` its tier.
/// Create a test account.
/// Time O(bytes * log records), space O(bytes) (including the database round trip).
inline void seedUser(const std::string& path, const std::string& username,
                     const std::string& password, bool admin = false,
                     int adminTier = kTopAdminTier) {
    Database db;
    std::string error;
    db.load(path, error);
    db.setPasswordCost(4);   // the default cost makes this the slowest step of a test
    CreateResult created = db.createUser(username, password);
    if (created.ok() && admin) {
        created.account->admin = true;
        created.account->adminTier = adminTier;
    }
    db.markDirty();
    db.save();
}

enum class DailyGift { Claimed, Pending };

// Tests that count a specific stack need a predictable starting inventory.
// Claim today's streak here so signing in can't add a random copy to that stack.
// Add a stack to the test inventory.
// Time O(bytes * log records), space O(bytes) (including the database round trip).
inline void seedStack(const std::string& path, const std::string& username, const char* itemKey,
                      Rarity rarity, int count, DailyGift gift = DailyGift::Claimed) {
    Database db;
    std::string error;
    db.load(path, error);
    const Account* account = db.findUser(username);
    if (account == nullptr) return;
    if (gift == DailyGift::Claimed) db.processDailyStreak(account->id);
    db.progress(account->id).addItem(rarity, itemKey, count);
    db.markDirty();
    db.save();
}

// ---------------------------------------------------------------------------
// What a client was told
// ---------------------------------------------------------------------------

/// Waits for a profile whose `predicate` holds. The server answers every
/// request that changes an account with a fresh Profile, so a state change is
/// observable without polling anything else.
/// Wait for the expected profile change.
/// Time O(ticks * stepCost + T), space O(peakState + S) (including profile checks).
template <class F>
bool awaitProfile(Harness& h, NetClient& client, F predicate) {
    // Check whether the profile reflects the change.
    // Callback time O(T), space O(S).
    return h.stepUntil({&client}, [&] { return predicate(client.profile()); }, 200);
}

/// Every chat line this client holds, joined -- the whole transcript as one
/// haystack, because command output is many lines and a test cares that the
/// answer is somewhere in it, not which line carried it.
/// Collect the chat transcript.
/// Time O(bytes), space O(bytes) (amortized).
inline std::string transcript(const NetClient& client) {
    std::string all;
    for (const ChatLine& line : client.chat()) {
        all += line.author;
        all += ": ";
        all += line.text;
        all += '\n';
    }
    return all;
}

/// Whether `needle` is anywhere in that transcript, author names included.
/// Format the saw text.
/// Time O(bytes * pattern), space O(bytes).
inline bool sawText(const NetClient& client, const std::string& needle) {
    return transcript(client).find(needle) != std::string::npos;
}

/// sawText over only the lines that landed after `mark`, a chatSequence()
/// reading -- for a test that asks the same question twice and needs the
/// second answer, not the first one still sitting in the transcript.
/// Check the saw text since.
/// Time O(n^3), space O(bytes).
inline bool sawTextSince(const NetClient& client, std::uint64_t mark, const std::string& needle) {
    const std::vector<ChatLine>& lines = client.chat();
    const std::uint64_t landed = client.chatSequence() - mark;
    const std::size_t fresh =
        landed < lines.size() ? static_cast<std::size_t>(landed) : lines.size();
    for (std::size_t i = lines.size() - fresh; i < lines.size(); ++i) {
        if ((lines[i].author + ": " + lines[i].text).find(needle) != std::string::npos) return true;
    }
    return false;
}

/// Sends `text` and steps until the transcript grows, so a test does not have
/// to guess how many ticks a reply takes.
/// Send a chat message.
/// Time O(T), space O(S) (including sendChat() and stepUntil()).
inline bool say(Harness& h, NetClient& client, const std::string& text, int maxTicks = 120) {
    const std::size_t before = client.chat().size();
    client.sendChat(text);
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return client.chat().size() > before; }, maxTicks);
}

/// The player flowers this client's own view holds, its own included.
/// Choose the destination for the players visible.
/// Time O(entities), space O(1).
inline std::size_t playersVisibleTo(const NetClient& client) {
    std::size_t n = 0;
    for (const auto& e : client.view().entities()) {
        if (e.second.kind == net::EntityKind::Player) ++n;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Bodies in the server's world
// ---------------------------------------------------------------------------

/// The flower whose nameplate reads `name` -- the account's name, unless its
/// join chose another -- or NULL_ENTITY.
/// Get the body named.
/// Time O(players * bytes), space O(1).
inline Entity bodyNamed(World& world, const std::string& name) {
    Entity found = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> players{world};
    // Find the player by account.
    // Callback time O(bytes), space O(1).
    players.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.username == name) found = e;
    });
    return found;
}

/// The one flower in the world that belongs to an account: the body of a
/// test's only client, or NULL_ENTITY before it has joined.
///
/// A bot is a flower too, and owns no account -- its PlayerAccount carries no
/// userId -- so it is skipped by that rather than by which archetype row a
/// query happens to visit last. Taking "the last PlayerTag" used to find the
/// client only because of the order the rows were in, and with the usual bot
/// population running that is not an order anything promises.
/// Find the only player in the test world.
/// Time O(players), space O(1).
inline Entity onlyPlayer(World& world) {
    Entity found = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> players{world};
    // Find the player by account.
    // Callback time O(1), space O(1).
    players.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (!account.userId.empty()) found = e;
    });
    return found;
}

// ---------------------------------------------------------------------------
// Past the socket
// ---------------------------------------------------------------------------

/// The suite's one reach past GameServer's public interface: its friend
/// (server/game_server.h declares it).
///
/// Everything else in this file reaches the server from outside, the way the
/// rest of the world can -- a socket, the database file, the world() it
/// exposes -- and a test should do the same whenever it can; the top of this
/// file says why. This is for the tests that cannot: a guard against a state
/// no message leads to any more -- a session whose stage stopped saying
/// Playing while its body stood, which a repeated Hello used to leave -- can
/// be watched working only by putting a session into that state by hand.
/// Untested, a guard like that is indistinguishable from dead code, and the
/// next tidy-up takes it out.
///
/// Defined here and nowhere else, so every test file that includes this one
/// shares the one definition.
struct GameServerPeer {
    // Set up the universal phases.
    // Time O(T), space O(S) (including serviceUniversalPetalRings()).
    static void universalPhases(GameServer& server, double now) {
        server.serviceUniversalPetalRings(now);
    }
    // Expire the universals.
    // Time O(T), space O(S) (including serviceUniversalPetalRings()).
    static void expireUniversals(GameServer& server, double now) {
        server.serviceUniversalPetalRings(now);
    }
    // Get the universal events.
    // Time O(1), space O(1).
    static const EventQueue& universalEvents(const GameServer& server) { return server.events_; }
    // Get the universal command.
    // Time O(T), space O(S) (including adminUniversal()).
    static std::string universalCommand(GameServer& server, Session& session, const std::string& args) {
        return server.adminUniversal(session, args);
    }
    // Set up the universal spawn request.
    // Time O(log fields + bytes + items), space O(bytes).
    static void seedUniversalSpawnRequest(GameServer& server, const Json& request, bool bypass) {
        if (bypass) {
            server.database_.rawTable("universalBypassRequests")[request["requestId"].asString()] = request;
        } else {
            server.database_.rawTable("universalSpawn") = request;
        }
        server.database_.markDirty();
    }
    // Complete the universal spawn.
    // Time O(T), space O(S).
    static void completeUniversalSpawn(GameServer& server, const std::string& request,
                                       bool placed, int slot) {
        server.completeUniversalSpawn(request, placed, slot);
    }
    // Deliver the universal spawn.
    // Time O(bytes + T), space O(bytes + S) (including shUniversalSpawn()).
    static void deliverUniversalSpawn(GameServer& server, const std::string& request,
                                      std::uint16_t mob, Realm realm) {
        ByteWriter message;
        message.str(request);
        message.u16(mob);
        message.u8(static_cast<std::uint8_t>(realm));
        message.boolean(false);
        ByteReader reader(message.buffer());
        server.shUniversalSpawn(reader);
    }
    // Restore a player transferred from another shard.
    // Time O(T), space O(S) (including sessionOf() and shEnter()).
    static void enterFromShard(GameServer& server, const std::string& name,
                               net::Connection& connection, const cluster::FlowerState& state) {
        if (Session* session = sessionOf(server, name)) server.shEnter(*session, connection, state);
    }
    // Process the Hel.
    // Time O(T), space O(S) (including serviceHelPetals()).
    static void serviceHel(GameServer& server, double now) {
        server.clockMillis_ = now;
        server.serviceHelPetals(now);
    }
    // Get the dark marks.
    // Time O(1), space O(1).
    static auto& darkMarks(GameServer& server) { return server.darkMarks_; }
    // Place the dark mark.
    // Time O(n), space O(bytes).
    static bool placeDarkMark(GameServer& server, Entity petal, Entity target, double now) {
        server.clockMillis_ = now;
        return server.placeDarkMark(petal, target, now);
    }
    // Activate the Hel corruption.
    // Time O(T), space O(S) (including sessionOf() and activateHelCorruption()).
    static void activateHelCorruption(GameServer& server, const std::string& name) {
        if (Session* session = sessionOf(server, name)) server.activateHelCorruption(*session);
    }
    // Apply the account.
    // Time O(T), space O(S) (including sessionOf() and applyAccountToSession()).
    static void applyAccount(GameServer& server, const std::string& name) {
        if (Session* session = sessionOf(server, name)) server.applyAccountToSession(*session);
    }
    // Clear the Hel corruption.
    // Time O(sessions * bytes + log fields), space O(bytes).
    static void clearHelCorruption(GameServer& server, const std::string& name) {
        if (Session* session = sessionOf(server, name)) server.clearHelCorruption(*session);
    }
    // Restore the Hel corruption.
    // Time O(sessions * bytes + log fields), space O(bytes).
    static void restoreHelCorruption(GameServer& server, const std::string& name, Entity body) {
        if (Session* session = sessionOf(server, name)) server.restoreHelCorruption(*session, body);
    }
    // Find the spawn realm.
    // Time O(n^2), space O(bytes).
    static Realm spawnRealmFor(GameServer& server, const std::string& name) {
        Session* session = sessionOf(server, name);
        return session ? server.spawnRealmFor(*session) : Realm::Overworld;
    }
    /// The one game of waves.
    /// Get the waves.
    /// Time O(1), space O(1).
    static auto& waves(GameServer& server) { return server.waves_; }
    // Format the rift place label.
    // Time O(T), space O(S).
    static std::string riftPlaceLabel(const GameServer& server, Realm realm) {
        return server.riftPlaceLabel(realm);
    }
    /// The Trial Grounds runs, one per trial realm, and the clock they run on.
    /// Get the trials.
    /// Time O(1), space O(1).
    static auto& trials(GameServer& server) { return server.trials_; }
    // Get the clock time in milliseconds.
    // Time O(1), space O(1).
    static double clockMillis(const GameServer& server) { return server.clockMillis_; }
    /// What each phase of the last tick() took, in the order it ran: the
    /// stamps the slow-tick log and the debug panel are built from.
    /// Get last tick phases.
    /// Time O(items), space O(items) (amortized).
    static std::vector<std::pair<const char*, double>> lastTickPhases(const GameServer& server) {
        std::vector<std::pair<const char*, double>> out;
        double from = server.tickStartedMillis_;
        for (std::size_t i = 0; i < server.tickPhaseCount_; ++i) {
            out.emplace_back(server.tickPhases_[i].name, server.tickPhases_[i].endedMillis - from);
            from = server.tickPhases_[i].endedMillis;
        }
        return out;
    }
    /// Splits `username`'s flower now, as wearing a splitter does.
    /// Split the game server peer.
    /// Time O(sessions * bytes + T), space O(S) (including splitSession()).
    static bool split(GameServer& server, const std::string& username) {
        for (auto& entry : server.sessions_) {
            Session& session = entry.second;
            if (session.username == username && session.playing()) return server.splitSession(session);
        }
        return false;
    }
    /// Carries `username`'s flower to `realm`, as a pad would. False when this
    /// server has no such flower.
    /// Carry the game server peer.
    /// Time O(sessions * bytes + T), space O(S) (including moveEntityToRealm()).
    static bool carry(GameServer& server, const std::string& username, Realm realm, Vec2 to) {
        for (auto& entry : server.sessions_) {
            Session& session = entry.second;
            if (session.username != username || !session.playing()) continue;
            server.moveEntityToRealm(session.entity, realm, to);
            return true;
        }
        return false;
    }
    // Get the body.
    // Time O(sessions * bytes), space O(1).
    static Entity bodyOf(GameServer& server, const std::string& username) {
        for (auto& entry : server.sessions_) {
            if (entry.second.username == username && entry.second.playing()) return entry.second.entity;
        }
        return NULL_ENTITY;
    }
    // Record the game server peer.
    // Time O(bytes), space O(1).
    static PlayerRecord& record(GameServer& server, const std::string& username) {
        const Account* account = std::as_const(server.database_).findUser(username);
        return server.database_.progress(account->id);
    }
    // Build the chat.
    // Time O(sessions * bytes + T), space O(S) (including find() and handleChatCommand()).
    static void chat(GameServer& server, const std::string& username, const std::string& line) {
        for (auto& entry : server.sessions_) {
            if (entry.second.username != username) continue;
            if (net::Connection* c = server.listener_.find(entry.first)) {
                server.handleChatCommand(entry.second, *c, line);
                return;
            }
        }
    }
    // Get the loot.
    // Time O(1), space O(1).
    static LootSystem& loot(GameServer& server) { return *server.loot_; }
    // Get the custom runs.
    // Time O(1), space O(1).
    static auto& customRuns(GameServer& server) { return server.customRuns_; }
    // Announce the rare pickup.
    // Time O(T), space O(S).
    static void announceRarePickup(GameServer& server, const Session& session,
                                   std::uint16_t petalIndex, Rarity rarity) {
        server.announceRarePickup(session, petalIndex, rarity);
    }
    // Announce the boss defeat.
    // Time O(T), space O(S).
    static void announceBossDefeat(GameServer& server, Entity mob) {
        server.announceBossDefeat(mob, server.world_.get<MobType>(mob), {});
    }
    // Get the custom petal drop clock.
    // Time O(1), space O(1).
    static double& customPetalDropClock(GameServer& server) {
        return server.nextCustomPetalDropMillis_;
    }
    // Get the modes.
    // Time O(1), space O(1).
    static ModeSpawner& modes(GameServer& server) { return *server.modes_; }
    /// Snapshots held back from backed-up connections (GameServer::replicate).
    /// Only the live loop's log line resets it, and tick() never prints it.
    /// Get the skipped snapshots.
    /// Time O(1), space O(1).
    static std::uint64_t skippedSnapshots(const GameServer& server) {
        return server.skippedSnapshots_;
    }
    /// Cuts a server of a sharded game off, as a crash does.
    /// Cut the link.
    /// Time O(T), space O(S) (including shLinkLost()).
    static void cutLink(GameServer& server) { server.shLinkLost("cut by a test"); }
    /// Whether this account has found the secret Trial Grounds room.
    /// Check whether the trial grounds are unlocked.
    /// Time O(log fields + bytes), space O(1).
    static bool trialGroundsUnlocked(GameServer& server, Session& session) {
        return server.trialGroundsUnlocked(session);
    }
    // Get the unlocked trial floor.
    // Time O(n), space O(1).
    static int unlockedTrialFloor(GameServer& server, Session& session) {
        return server.unlockedTrialFloor(session);
    }
    // Get the spawning.
    // Time O(1), space O(1).
    static SpawnSystem& spawning(GameServer& server) { return *server.spawning_; }
    // Get the NPCs.
    // Time O(1), space O(1).
    static NpcSystem& npcs(GameServer& server) { return *server.npcs_; }
    /// The tick's three broadphases: the shared one, separation's, and the
    /// petals' attraction grid.
    /// Get the grid.
    /// Time O(1), space O(1).
    static const SpatialGrid& grid(const GameServer& server) { return server.grid_; }
    // Get the separation grid.
    // Time O(1), space O(1).
    static const SpatialGrid& separationGrid(const GameServer& server) {
        return server.movement_->separationGrid();
    }
    // Get the attraction grid.
    // Time O(1), space O(1).
    static const SpatialGrid& attractionGrid(const GameServer& server) {
        return server.petals_->attractionGrid();
    }
    /// Runs this wave's clock out, the red one too: the next step starts the
    /// next wave whatever is left on the disc.
    /// End this wave.
    /// Time O(1), space O(1).
    static void endThisWave(GameServer& server) {
        server.waves_.timer = waveLength(server.waves_.wave);
        server.waves_.redTimer = server.waves_.timer;
    }

    /// Sets when Hel's next sacrifice appears, on the server's clock -- zero
    /// is "on the next tick that simulates". The sacrifice on the ground, if any.
    /// Set up the wind sacrifice clock.
    /// Time O(1), space O(1).
    static void windSacrificeClock(GameServer& server, double readyMillis) {
        server.sacrificeReadyMillis_ = readyMillis;
    }
    // Get the sacrifice drop.
    // Time O(1), space O(1).
    static Entity sacrificeDrop(const GameServer& server) { return server.sacrificeDrop_; }
    // Get the sacrifice ready time in milliseconds.
    // Time O(1), space O(1).
    static double sacrificeReadyMillis(const GameServer& server) {
        return server.sacrificeReadyMillis_;
    }
    // Set the database clock.
    // Time O(1), space O(1).
    static void setDatabaseClock(GameServer& server, Database::ClockFn clock) {
        server.database_.setClock(clock);
    }
    // Credit the universal.
    // Time O(T), space O(S) (including creditUniversalDamage()).
    static void creditUniversal(GameServer& server, Entity target, Entity actor, double damage) {
        server.creditUniversalDamage(target, actor, damage);
    }
    // Get the universal recipients.
    // Time O(T), space O(S).
    static std::vector<Entity> universalRecipients(GameServer& server, Entity target) {
        return server.universalRecipients(target);
    }
    // Damage and bank kills.
    // Time O(T), space O(S) (including applyDamage() and bankKills()).
    static void damageAndBankKills(GameServer& server, Entity target, Entity source,
                                    double damage, double nowMillis) {
        server.combat_->applyDamage(server.world_, target, source, damage, nowMillis);
        server.bankKills();
    }

    /// The drops picked up on the last tick that ran the loot pass, as the
    /// server is about to bank them: the one record of loot arriving that no
    /// snapshot can drop or merge.
    /// Get last pickups.
    /// Time O(1), space O(1).
    static const std::vector<LootSystem::Pickup>& lastPickups(const GameServer& server) {
        return server.loot_->pickups();
    }

    /// The session signed in as `username`, or nullptr. None for a socket that
    /// has closed, because a disconnect erases the session, or that has signed
    /// out, because a sign-out clears the name.
    /// Get the session.
    /// Time O(sessions * bytes), space O(1).
    static Session* sessionOf(GameServer& server, const std::string& username) {
        if (username.empty()) return nullptr;
        for (auto& entry : server.sessions_) {
            if (entry.second.username == username) return &entry.second;
        }
        return nullptr;
    }

    /// Re-files the session signed in as `username` under `orphanId`, a
    /// connection id the listener has never issued, and points its bodies
    /// there too. What that leaves is the state a transport that closes a
    /// socket without reporting it produces -- a session, and the flower it
    /// steers, with no connection behind them -- reached without such a
    /// transport, which is what the server's audit for it needs to be tested
    /// against now that the one that did exists no more. Its real socket stays
    /// open and no longer has a session: what it sends is ignored and its
    /// eventual close finds nothing to end. False if there is no such session.
    /// Detach from socket.
    /// Time O(sessions * bytes), space O(1) (expected).
    static bool detachFromSocket(GameServer& server, const std::string& username,
                                 net::ConnectionId orphanId) {
        for (auto it = server.sessions_.begin(); it != server.sessions_.end(); ++it) {
            if (it->second.username != username) continue;
            const net::ConnectionId was = it->first;
            Session session = std::move(it->second);
            server.sessions_.erase(it);
            session.connection = orphanId;
            for (const Entity body : {session.entity, session.splitOther}) {
                if (PlayerAccount* account = server.world().tryGet<PlayerAccount>(body)) {
                    account->connection = orphanId;
                }
            }
            server.sessions_[orphanId] = std::move(session);
            auto view = server.views_.find(was);
            if (view != server.views_.end()) {
                server.views_[orphanId] = std::move(view->second);
                server.views_.erase(was);
            }
            return true;
        }
        return false;
    }

    /// step()'s half of the tick profile, for tests that drive tick() by hand
    /// (Harness::step does, and step() is the only caller of either half).
    ///
    /// foldTick stands in for one tick that stamped `phases` in that order,
    /// each `eachMillis` long, and took `tookMillis` in all. foldLastTick folds
    /// the stamps the last real tick() left. Both count the tick toward the
    /// window's average and worst, as step() does.
    /// Combine the tick.
    /// Time O(n^2), space O(1).
    static void foldTick(GameServer& server, const std::vector<const char*>& phases,
                         double eachMillis, double tookMillis) {
        server.tickStartedMillis_ = 0;
        server.tickPhaseCount_ = 0;
        double at = 0;
        for (const char* name : phases) {
            at += eachMillis;
            server.tickPhases_[server.tickPhaseCount_++] = GameServer::TickPhase{name, at};
        }
        foldLastTick(server, tookMillis);
    }
    // Combine last tick.
    // Time O(n^2), space O(1).
    static void foldLastTick(GameServer& server, double tookMillis) {
        server.debugTickAccumMillis_ += tookMillis;
        server.debugTickMaxMillis_ = std::max(server.debugTickMaxMillis_, tookMillis);
        ++server.debugTickSamples_;
        server.foldTickPhases(tookMillis);
    }
    /// The once-a-second DebugStats, now.
    /// Broadcast the debug stats.
    /// Time O(T), space O(S).
    static void broadcastDebugStats(GameServer& server) { server.broadcastDebugStats(); }
    /// The gateway: where `session` would be sent to reach the server in `slot`.
    /// Redirect the target.
    /// Time O(servers + bytes * log strings), space O(bytes).
    static bool redirectTarget(GameServer& gateway, const Session& session, int slot, std::string& host,
                               std::uint16_t& port) {
        return gateway.gwRedirectTarget(session, slot, host, port);
    }
};

} // namespace flix::testsupport
