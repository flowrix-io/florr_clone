// The Infinite's discovered areas (shared/game/discovery.h,
// server/discovery.cpp) and what the fullscreen map reads of the generated
// world to draw them (GeneratedWorld::zoneSections, sectionKeyZone).

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "server/achievements.h"
#include "server_harness.h"
#include "shared/game/discovery.h"
#include "shared/game/generated_map.h"
#include "shared/game/map_elements.h"
#include "shared/game/terrain.h"
#include "test_data.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace flix;
using namespace flix::testsupport;

namespace {

// Get the body.
// Time O(players), space O(1).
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

/// Asks for the areas discovered in the zone rectangle and steps until the
/// answer lands, then a second, which refills the allowance it spent.
/// Ask the areas.
/// Time O(T), space O(S) (including requestDiscoveredAreas() and stepUntil()).
bool askAreas(Harness& h, NetClient& client, int x0, int y0, int x1, int y1) {
    const std::uint32_t before = client.discoveredAreas().revision;
    client.requestDiscoveredAreas(x0, y0, x1, y1);
    const bool answered =
        // Check the expected revision.
        // Callback time O(1), space O(1).
        h.stepUntil({&client}, [&] { return client.discoveredAreas().revision != before; }, 100);
    h.step(net::kTicksPerSecond, {&client});
    return answered;
}

// Check the even odd holds.
// Time O(items), space O(1).
bool evenOddHolds(const std::vector<Vec2>& p, Vec2 at) {
    bool inside = false;
    for (std::size_t i = 0, j = p.size() - 1; i < p.size(); j = i++) {
        if ((p[i].y > at.y) != (p[j].y > at.y) &&
            at.x < (p[j].x - p[i].x) * (at.y - p[i].y) / (p[j].y - p[i].y) + p[i].x) {
            inside = !inside;
        }
    }
    return inside;
}

} // namespace

// Check that section keys name their zone both sides of the origin.
// Time O(n^2 + T), space O(items + S).
TEST(section_keys_name_their_zone_both_sides_of_the_origin) {
    WorldMaps maps;
    std::string error;
    CHECK(maps.load(dataDir(), nullptr, error));
    GeneratedWorld* world = nullptr;
    for (const MapData& map : maps.maps())
        if (map.endless() != nullptr) world = map.endless();
    CHECK(world != nullptr);
    if (world == nullptr) return;
    for (const auto& zone : std::vector<std::pair<int, int>>{{0, 0}, {-1, -1}, {5, -7}, {-40, 33}, {1000, -2000}}) {
        const std::vector<GeneratedSection> sections = world->zoneSections(zone.first, zone.second);
        CHECK(!sections.empty());
        for (const GeneratedSection& section : sections) {
            int i = 0, j = 0;
            sectionKeyZone(section.key, i, j);
            CHECK_EQ(i, zone.first);
            CHECK_EQ(j, zone.second);
            // The label stands inside the area, whatever its shape.
            CHECK(evenOddHolds(section.polygon, section.label));
            CHECK_EQ(world->sectionAt(section.label).key, section.key);
        }
    }
}

// Check that the discovered areas table is a few bytes a zone and reads back whole.
// Time O(n^2 + T), space O(n^2 + S) (amortized).
TEST(the_discovered_areas_table_is_a_few_bytes_a_zone_and_reads_back_whole) {
    WorldMaps maps;
    std::string error;
    CHECK(maps.load(dataDir(), nullptr, error));
    GeneratedWorld* world = nullptr;
    for (const MapData& map : maps.maps())
        if (map.endless() != nullptr) world = map.endless();
    CHECK(world != nullptr);
    if (world == nullptr) return;

    // A walk's worth of ground: a block of zones round the door and a few far
    // off on both sides of the origin, every area of each.
    std::vector<std::uint64_t> keys;
    std::vector<std::pair<int, int>> zones;
    for (int j = -6; j <= 6; ++j)
        for (int i = -10; i <= 10; ++i) zones.push_back({i, j});
    zones.push_back({1000, -2000});
    zones.push_back({-3000000, 4000000});
    const int edge = kEndlessReachTiles / kSectionZoneTiles;
    zones.push_back({edge - 1, -edge});
    for (const auto& zone : zones)
        for (const GeneratedSection& section : world->zoneSections(zone.first, zone.second))
            keys.push_back(section.key);
    CHECK(keys.size() > zones.size());

    // The save format covers a wider range than the world has zones before it
    // repeats. Round-trip both signed extremes; asked about, they are copies,
    // whose areas have the original's keys.
    constexpr int lo = -(1 << 27);
    constexpr int hi = (1 << 27) - 1;
    for (const auto& zone : {std::pair<int, int>{hi, lo}, {lo, hi}}) {
        const std::vector<GeneratedSection> copies = world->zoneSections(zone.first, zone.second);
        CHECK(!copies.empty());
        for (const GeneratedSection& section : copies) {
            int i = 0, j = 0;
            sectionKeyZone(section.key, i, j);
            CHECK(i != zone.first && j != zone.second);
            CHECK_EQ(world->sectionAt(section.label).key, section.key);
        }
    }
    keys.push_back(sectionKey(hi, lo, 0));
    keys.push_back(sectionKey(lo, hi, 1));

    // Shuffled and doubled: the order and the repeats do not matter.
    std::vector<std::uint64_t> messy = keys;
    messy.insert(messy.end(), keys.rbegin(), keys.rend());
    const std::string text = encodeDiscoveredAreas(messy);
    CHECK(text.rfind("d1.", 0) == 0);
    CHECK_EQ(text, encodeDiscoveredAreas(keys));

    std::vector<std::uint64_t> back;
    CHECK(decodeDiscoveredAreas(text, back));
    std::sort(back.begin(), back.end());
    std::vector<std::uint64_t> want = keys;
    std::sort(want.begin(), want.end());
    want.erase(std::unique(want.begin(), want.end()), want.end());
    CHECK(back == want);

    // Against the old list of hex keys, about twenty bytes each in the table.
    std::size_t listBytes = 2;
    for (const std::uint64_t key : want) {
        char hex[24];
        std::snprintf(hex, sizeof hex, "%llx", static_cast<unsigned long long>(key));
        listBytes += std::string(hex).size() + 3;
    }
    std::printf("  %zu areas in %zu zones: %zu bytes, against %zu as a list (%.1f a zone)\n", want.size(),
                zones.size(), text.size(), listBytes, static_cast<double>(text.size()) / zones.size());
    CHECK(text.size() * 4 < listBytes);
    CHECK(text.size() < zones.size() * 6);

    // Empty is a string too, and anything else is refused.
    CHECK(decodeDiscoveredAreas(encodeDiscoveredAreas({}), back));
    CHECK(back.empty());
    CHECK(!decodeDiscoveredAreas("", back));
    CHECK(!decodeDiscoveredAreas("d2.AAAA", back));
    CHECK(!decodeDiscoveredAreas("d1.!!!!", back));
    CHECK(!decodeDiscoveredAreas("d1.gA", back));   // a varint that never ends
}

// Check that only exploring flowers discover the areas they stand in for everybody.
// Time O(setup + ticks * tickCost), space O(state).
TEST(only_exploring_flowers_discover_the_areas_they_stand_in_for_everybody) {
    std::uint64_t seededKey = 0;
    GeneratedSection second;
    {
        // An area far from anywhere, stored the old way, as a list of hex
        // keys: still read, and rewritten as the string.
        WorldMaps maps;
        std::string error;
        CHECK(maps.load(dataDir(), nullptr, error));
        for (const MapData& map : maps.maps()) {
            if (!map.endless()) continue;
            // Leave a second area of this zone undiscovered.
            for (int i = -500; i < -450; ++i) {
                const auto& sections = map.endless()->zoneSections(i, 700);
                if (sections.size() < 2) continue;
                seededKey = sections.front().key;
                second = sections[1];
                break;
            }
        }
        if (seededKey == 0) { CHECK(false); return; }
    }
    // Create the test accounts.
    // Callback time O(bytes + log fields + T), space O(bytes + S).
    Harness h("discovery", [&](const std::string& path) {
        seedUser(path, "walker", "password7", false);
        seedUser(path, "watcher", "password7", false);
        Database db;
        std::string error;
        db.load(path, error);
        const Account* account = db.findUser("walker");
        if (!account) { CHECK(false); return; }
        PlayerRecord& walker = db.progress(account->id);
        for (int i = 0; i < 9; ++i) recordInfiniteZone(walker);
        char hex[24];
        std::snprintf(hex, sizeof hex, "%llx", static_cast<unsigned long long>(seededKey));
        Json list = Json::array();
        list.push(Json(std::string(hex)));
        db.rawTable("discoveredAreas")["infinite"] = std::move(list);
        db.markDirty();
        db.save();
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    WorldMaps clientMaps;
    std::string mapsError;
    CHECK(clientMaps.load(dataDir(), nullptr, mapsError));
    NetClient client;
    client.setWorldMaps(&clientMaps);
    CHECK(loginAs(h, client, "walker", "password7"));
    client.joinGame(1920, 1080, "infinite", "Walker");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    Query<PlayerTag, Health> flowers{h.server.world()};
    // Inspect the health of the flower.
    // Callback time O(1), space O(1).
    flowers.each([](Entity, PlayerTag&, Health& health) { health.invulnerableUntilMillis = 1e300; });
    h.step(net::kTicksPerSecond * 2, {&client});

    Transform* body = bodyOf(h);
    GeneratedWorld* world = endlessWorld(h);
    CHECK(body != nullptr && world != nullptr);
    if (body == nullptr || world == nullptr) return;
    const Realm realm = body->realm;
    const Vec2 start = body->position;
    const GeneratedSection home = world->sectionAt(start);
    CHECK(home.key != 0);
    int hi = 0, hj = 0;
    sectionKeyZone(home.key, hi, hj);

    // Standing in it with Explore off discovers nothing.
    CHECK(askAreas(h, client, hi - 2, hj - 2, hi + 2, hj + 2));
    CHECK(client.discoveredAreas().known);
    CHECK(client.discoveredAreas().keys.count(home.key) == 0);
    CHECK_EQ(client.discoveredAreas().total, 1u);   // the seeded one
    CHECK(client.takeFreshDiscoveries().empty());
    const int first = achievementIndex("infinite_10");
    const int next = achievementIndex("infinite_100");
    CHECK_EQ(client.achievements().at(first).progress, 9);

    // The seeded old-form area was read.
    int si = 0, sj = 0;
    sectionKeyZone(seededKey, si, sj);
    CHECK(askAreas(h, client, si - 1, sj - 1, si + 1, sj + 1));
    CHECK(client.discoveredAreas().keys.count(seededKey) == 1);

    // With it on, the area is discovered, and this player is told.
    client.setExploring(true);
    h.step(net::kTicksPerSecond, {&client});
    std::vector<std::uint64_t> fresh = client.takeFreshDiscoveries();
    CHECK_EQ(fresh.size(), static_cast<std::size_t>(1));
    CHECK(!fresh.empty() && fresh.front() == home.key);
    CHECK(client.discoveredAreas().keys.count(home.key) == 1);
    // ...once: standing on adds nothing.
    h.step(net::kTicksPerSecond, {&client});
    CHECK(client.takeFreshDiscoveries().empty());
    client.claimAchievement(first);
    CHECK(h.stepUntil({&client}, [&] { return client.achievements().at(first).claimed; }));
    CHECK_EQ(client.achievements().at(next).progress, 10);

    // An area far off, to walk to.
    int tx = 0, ty = 0;
    CHECK(h.server.terrain().nearestOpenTile(
        {start.x + 40.0 * kSectionZoneTiles * kTileSize, start.y}, tx, ty, realm));
    const Vec2 far = Terrain::tileCenter(tx, ty);
    const GeneratedSection away = world->sectionAt(far);
    CHECK(away.key != 0 && away.key != home.key);
    int ai = 0, aj = 0;
    sectionKeyZone(away.key, ai, aj);

    // Turned off again, walking there discovers nothing...
    client.setExploring(false);
    h.step(net::kTicksPerSecond / 2, {&client});
    bodyOf(h)->position = far;
    h.step(net::kTicksPerSecond, {&client});
    CHECK(askAreas(h, client, ai - 1, aj - 1, ai + 1, aj + 1));
    CHECK(client.discoveredAreas().keys.count(away.key) == 0);
    CHECK(client.takeFreshDiscoveries().empty());
    // ...and back on, it is.
    client.setExploring(true);
    h.step(net::kTicksPerSecond, {&client});
    fresh = client.takeFreshDiscoveries();
    CHECK(!fresh.empty() && fresh.back() == away.key);
    CHECK(askAreas(h, client, ai - 1, aj - 1, ai + 1, aj + 1));
    CHECK(client.discoveredAreas().keys.count(away.key) == 1);
    CHECK(client.discoveredAreas().total >= 3);

    // A flower outside the Infinite is told nothing.
    NetClient other;
    other.setWorldMaps(&clientMaps);
    CHECK(loginAs(h, other, "watcher", "password7"));
    CHECK(askAreas(h, other, hi - 2, hj - 2, hi + 2, hj + 2));
    CHECK(other.discoveredAreas().x1 < other.discoveredAreas().x0);
    CHECK(other.discoveredAreas().keys.empty());

    // A rectangle wider than the server answers is held to its most, round
    // the middle of what was asked.
    CHECK(askAreas(h, client, ai - 500, aj - 500, ai + 500, aj + 500));
    CHECK_EQ(client.discoveredAreas().x1 - client.discoveredAreas().x0 + 1, kDiscoveryQueryMaxZones);
    CHECK_EQ(client.discoveredAreas().y1 - client.discoveredAreas().y0 + 1, kDiscoveryQueryMaxZones);

    // Saved with the database, for everybody, as one short string that holds
    // all three.
    h.server.persistAll();
    const Json& table = h.server.database().storedTable("discoveredAreas");
    CHECK(table.isObject());
    const Json& stored = table["infinite"];
    CHECK(stored.isString());
    std::vector<std::uint64_t> keys;
    CHECK(decodeDiscoveredAreas(stored.asString(), keys));
    // Check whether the discovery has the requested entry.
    // Callback time O(keys), space O(1).
    const auto has = [&](std::uint64_t key) { return std::find(keys.begin(), keys.end(), key) != keys.end(); };
    CHECK(has(home.key));
    CHECK(has(away.key));
    CHECK(has(seededKey));
    CHECK_EQ(keys.size(), static_cast<std::size_t>(3));

    // A second explorer cannot earn the first one's discovery again.
    other.joinGame(1920, 1080, "infinite", "Watcher");
    CHECK(h.stepUntil({&client, &other}, [&] { return other.status() == NetClient::Status::Playing; }));
    const Session* watcher = GameServerPeer::sessionOf(h.server, "watcher");
    if (!watcher || !watcher->playing()) { CHECK(false); return; }
    h.server.world().get<Health>(watcher->entity).invulnerableUntilMillis = 1e300;
    h.server.world().get<Transform>(watcher->entity).position = start;
    other.setExploring(true);
    h.step(net::kTicksPerSecond, {&client, &other});
    CHECK(other.takeFreshDiscoveries().empty());

    // A new area in the previously saved zone still lights up on the map,
    // but only home and away were new zones for the achievement.
    CHECK(h.server.terrain().nearestOpenTile(second.label, tx, ty, realm));
    h.server.world().get<Transform>(watcher->entity).position = Terrain::tileCenter(tx, ty);
    h.step(net::kTicksPerSecond, {&client, &other});
    fresh = other.takeFreshDiscoveries();
    CHECK(!fresh.empty() && fresh.back() == second.key);
    client.requestAchievements();
    other.requestAchievements();
    h.step(net::kTicksPerSecond, {&client, &other});
    CHECK_EQ(client.achievements().at(next).progress, 11);
    CHECK_EQ(other.achievements().at(next).progress, 0);
}
