// The Infinite's checkpoints (shared/game/checkpoints.h, server/checkpoints.cpp):
// three per account, only on ground easier than 45, one per section, and
// thirty seconds between teleports -- each checked by a real server answering
// a real client.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "server_harness.h"
#include "shared/game/checkpoints.h"
#include "shared/game/generated_map.h"
#include "shared/game/map_elements.h"
#include "shared/game/terrain.h"
#include "test_data.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace flix;
using namespace flix::testsupport;

namespace {

/// Sends one request and steps until its answer lands; then a second of
/// ticks, which refills the request allowance it spent.
/// Ask the checkpoint.
/// Time O(T), space O(S) (including requestCheckpoint() and stepUntil()).
bool ask(Harness& h, NetClient& client, CheckpointOp op, int slot = 0) {
    const std::uint32_t before = client.checkpoints().revision;
    client.requestCheckpoint(op, slot);
    const bool answered =
        // Check the expected revision.
        // Callback time O(1), space O(1).
        h.stepUntil({&client}, [&] { return client.checkpoints().revision != before; }, 100);
    h.step(net::kTicksPerSecond, {&client});
    return answered;
}

/// The flower's body.
/// Get the body.
/// Time O(players), space O(1).
Transform* bodyOf(Harness& h) {
    Transform* found = nullptr;
    Query<PlayerTag, Transform> people{h.server.world()};
    // Find the matching player.
    // Callback time O(1), space O(1).
    people.each([&](Entity, PlayerTag&, Transform& t) { found = &t; });
    return found;
}

// Get the endless world.
// Time O(maps), space O(1).
GeneratedWorld* endlessWorld(Harness& h) {
    for (const MapData& map : h.server.worldMaps().maps())
        if (map.endless() != nullptr) return map.endless();
    return nullptr;
}

/// An open point, searched outward from `from` along a spiral of tile
/// centres, whose section passes `want`.
/// Find the open.
/// Time O(tiles * steps + T), space O(S).
template <class F>
bool findOpen(Harness& h, Realm realm, Vec2 from, double maxTiles, F want, Vec2& out) {
    GeneratedWorld* world = endlessWorld(h);
    for (double r = 8; r <= maxTiles; r += 8) {
        const int steps = std::max(8, static_cast<int>(r / 2));
        for (int k = 0; k < steps; ++k) {
            const double a = 6.283185307179586 * k / steps;
            int tx = 0, ty = 0;
            const Vec2 p{from.x + std::cos(a) * r * kTileSize, from.y + std::sin(a) * r * kTileSize};
            if (!h.server.terrain().nearestOpenTile(p, tx, ty, realm)) continue;
            const Vec2 open = Terrain::tileCenter(tx, ty);
            if (h.server.terrain().blocked(open, realm)) continue;
            if (!want(world->sectionAt(open))) continue;
            out = open;
            return true;
        }
    }
    return false;
}

} // namespace

// Check that infinite checkpoints place teleport cool down and remove.
// Time O(setup + ticks * tickCost), space O(state).
TEST(infinite_checkpoints_place_teleport_cool_down_and_remove) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("checkpoints", [](const std::string& path) {
        seedUser(path, "marker", "password7", false);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    WorldMaps clientMaps;
    std::string mapsError;
    CHECK(clientMaps.load(dataDir(), nullptr, mapsError));
    NetClient client;
    client.setWorldMaps(&clientMaps);
    CHECK(loginAs(h, client, "marker", "password7"));
    client.joinGame(1920, 1080, "infinite", "Marker");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    h.step(net::kTicksPerSecond * 2, {&client});

    Transform* body = bodyOf(h);
    CHECK(body != nullptr);
    if (body == nullptr) return;
    const Realm realm = body->realm;
    CHECK(h.server.terrain().isEndless(realm));
    GeneratedWorld* world = endlessWorld(h);
    CHECK(world != nullptr);
    if (world == nullptr || !h.server.terrain().isEndless(realm)) return;
    const Vec2 door = body->position;
    // The flower is moved onto ground of difficulty 45+ and left there a
    // second; whatever lives there must not end a test about checkpoints by
    // killing it ("Not while dead").
    Query<PlayerTag, Health> flowers{h.server.world()};
    // Inspect the health of the flower.
    // Callback time O(1), space O(1).
    flowers.each([](Entity, PlayerTag&, Health& health) { health.invulnerableUntilMillis = 1e300; });

    // Nothing yet.
    CHECK(ask(h, client, CheckpointOp::List));
    CHECK(client.checkpoints().known);
    CHECK_EQ(client.checkpoints().entries.size(), std::size_t{0});

    // At the door, where the ground is eased to common.
    const GeneratedSection doorSection = world->sectionAt(door);
    CHECK(doorSection.difficulty < kCheckpointDifficultyLimit);
    CHECK(ask(h, client, CheckpointOp::Place));
    CHECK_EQ(client.checkpoints().reason, std::string());
    CHECK_EQ(client.checkpoints().entries.size(), std::size_t{1});
    if (client.checkpoints().entries.size() != 1) return;
    CHECK_EQ(client.checkpoints().entries[0].section, doorSection.key);
    CHECK_EQ(client.checkpoints().entries[0].name, doorSection.name);

    // A second in the same section is refused, even a few steps away.
    CHECK(ask(h, client, CheckpointOp::Place));
    CHECK_EQ(client.checkpoints().reason, std::string("Already one in this area"));
    CHECK_EQ(client.checkpoints().entries.size(), std::size_t{1});

    // Another easy section takes one.
    Vec2 second;
    // Check whether the position is open.
    // Callback time O(1), space O(1).
    CHECK(findOpen(h, realm, door, 200, [&](const GeneratedSection& s) {
        return s.key != 0 && s.key != doorSection.key && s.difficulty < kCheckpointDifficultyLimit;
    }, second));
    bodyOf(h)->position = second;
    h.step(2, {&client});
    CHECK(ask(h, client, CheckpointOp::Place));
    CHECK_EQ(client.checkpoints().reason, std::string());
    CHECK_EQ(client.checkpoints().entries.size(), std::size_t{2});

    // Hard ground takes none.
    Vec2 hard;
    // Check whether the position is open.
    // Callback time O(1), space O(1).
    if (findOpen(h, realm, door, 1500, [&](const GeneratedSection& s) {
            return s.key != 0 && s.difficulty >= kCheckpointDifficultyLimit;
        }, hard)) {
        bodyOf(h)->position = hard;
        h.step(2, {&client});
        CHECK(ask(h, client, CheckpointOp::Place));
        CHECK_EQ(client.checkpoints().reason,
                 "Difficulty must be under " + std::to_string(static_cast<int>(kCheckpointDifficultyLimit)));
        CHECK_EQ(client.checkpoints().entries.size(), std::size_t{2});
    } else {
        std::printf("  no ground of difficulty %.0f+ within 1500 tiles; skipped\n", kCheckpointDifficultyLimit);
    }

    // Teleport home, to slot 0: the flower lands at the door.
    CHECK(ask(h, client, CheckpointOp::Teleport, 0));
    CHECK_EQ(client.checkpoints().reason, std::string());
    CHECK(distance(bodyOf(h)->position, door) < kTileSize);
    // And again at once: refused, and the flower stays put.
    bodyOf(h)->position = second;
    h.step(2, {&client});
    CHECK(ask(h, client, CheckpointOp::Teleport, 0));
    CHECK(client.checkpoints().reason.rfind("Teleport ready in ", 0) == 0);
    CHECK(distance(bodyOf(h)->position, door) > kTileSize);
    // Thirty seconds on, it goes.
    h.step(net::kTicksPerSecond * 30, {&client});
    CHECK(ask(h, client, CheckpointOp::Teleport, 0));
    CHECK_EQ(client.checkpoints().reason, std::string());
    CHECK(distance(bodyOf(h)->position, door) < kTileSize);

    // A third, then the cap.
    Vec2 third;
    // Check whether the position is open.
    // Callback time O(entries), space O(1).
    CHECK(findOpen(h, realm, door, 300, [&](const GeneratedSection& s) {
        if (s.key == 0 || s.difficulty >= kCheckpointDifficultyLimit) return false;
        for (const CheckpointState::Entry& e : client.checkpoints().entries)
            if (e.section == s.key) return false;
        return true;
    }, third));
    bodyOf(h)->position = third;
    h.step(2, {&client});
    CHECK(ask(h, client, CheckpointOp::Place));
    CHECK_EQ(client.checkpoints().entries.size(), std::size_t{3});
    Vec2 fourth;
    // Check whether the position is open.
    // Callback time O(entries), space O(1).
    CHECK(findOpen(h, realm, door, 400, [&](const GeneratedSection& s) {
        if (s.key == 0 || s.difficulty >= kCheckpointDifficultyLimit) return false;
        for (const CheckpointState::Entry& e : client.checkpoints().entries)
            if (e.section == s.key) return false;
        return true;
    }, fourth));
    bodyOf(h)->position = fourth;
    h.step(2, {&client});
    CHECK(ask(h, client, CheckpointOp::Place));
    CHECK_EQ(client.checkpoints().reason, "All " + std::to_string(kMaxCheckpoints) + " checkpoints used");
    CHECK_EQ(client.checkpoints().entries.size(), std::size_t{3});

    // Removing one frees its slot, and the rest move up.
    const std::uint64_t secondKey = client.checkpoints().entries[1].section;
    CHECK(ask(h, client, CheckpointOp::Remove, 0));
    CHECK_EQ(client.checkpoints().entries.size(), std::size_t{2});
    CHECK_EQ(client.checkpoints().entries[0].section, secondKey);
    CHECK(ask(h, client, CheckpointOp::Remove, 7));
    CHECK_EQ(client.checkpoints().reason, std::string("Checkpoint not found"));

    // They are the account's: on its row.
    const Account* account = h.server.database().findUser("marker");
    CHECK(account != nullptr);
    if (account == nullptr) return;
    const PlayerRecord* record = h.server.database().findProgress(account->id);
    CHECK(record != nullptr);
    if (record != nullptr) CHECK_EQ(record->checkpoints.size(), std::size_t{2});
}

// Check that infinite checkpoints survive a save and a load.
// Time O(bytes + T), space O(state + S) (including database operations).
TEST(infinite_checkpoints_survive_a_save_and_a_load) {
    const std::string path = tempPath("checkpoints-db");
    std::remove(path.c_str());
    std::remove((path + ".journal").c_str());
    std::string id;
    {
        Database db;
        std::string error;
        db.load(path, error);
        db.setPasswordCost(4);
        CreateResult created = db.createUser("keeper", "password7");
        CHECK(created.ok());
        if (!created.ok()) return;
        id = created.account->id;
        SavedCheckpoint a;
        a.map = "infinite";
        a.x = -123456789.25;
        a.y = 98765.5;
        a.section = 0xFEDCBA9876543210ull;   // past what a JSON number holds exactly
        a.name = "Verdant Glade";
        a.difficulty = 23;
        SavedCheckpoint b = a;
        b.section = 7;
        b.name = "The Dunes of Korvalen";
        db.progress(id).checkpoints = {a, b};
        db.markDirty();
        CHECK(db.save());
    }
    Database db;
    std::string error;
    CHECK(db.load(path, error));
    const PlayerRecord* record = db.findProgress(id);
    CHECK(record != nullptr);
    if (record != nullptr) {
        CHECK_EQ(record->checkpoints.size(), std::size_t{2});
        if (record->checkpoints.size() == 2) {
            const SavedCheckpoint& a = record->checkpoints[0];
            CHECK_EQ(a.map, std::string("infinite"));
            CHECK_EQ(a.x, -123456789.25);
            CHECK_EQ(a.y, 98765.5);
            CHECK(a.section == 0xFEDCBA9876543210ull);
            CHECK_EQ(a.name, std::string("Verdant Glade"));
            CHECK_EQ(a.difficulty, 23);
            CHECK(record->checkpoints[1].section == 7u);
        }
    }
    std::remove(path.c_str());
    std::remove((path + ".journal").c_str());
}

// Check that infinite checkpoints are refused outside the infinite.
// Time O(setup + ticks * tickCost), space O(state).
TEST(infinite_checkpoints_are_refused_outside_the_infinite) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("checkpoints-elsewhere", [](const std::string& path) {
        seedUser(path, "garden", "password7", false);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "garden", "password7"));
    client.joinGame(1920, 1080, "", "Garden");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    CHECK(ask(h, client, CheckpointOp::Place));
    CHECK_EQ(client.checkpoints().reason, std::string("Only in the Infinite"));
    CHECK_EQ(client.checkpoints().entries.size(), std::size_t{0});
}
