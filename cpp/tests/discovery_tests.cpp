// The Infinite's discovered areas (shared/game/discovery.h,
// server/discovery.cpp) and what the fullscreen map reads of the generated
// world to draw them (GeneratedWorld::zoneSections, sectionKeyZone).

#include "test.h"

#include "server_harness.h"
#include "shared/game/discovery.h"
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

Transform* bodyOf(Harness& h) {
    Transform* found = nullptr;
    Query<PlayerTag, Transform> people{h.server.world()};
    people.each([&](Entity, PlayerTag&, Transform& t) { found = &t; });
    return found;
}

GeneratedWorld* endlessWorld(Harness& h) {
    for (const MapData& map : h.server.worldMaps().maps())
        if (map.endless() != nullptr) return map.endless();
    return nullptr;
}

/// Asks for the areas discovered in the zone rectangle and steps until the
/// answer lands, then a second, which refills the allowance it spent.
bool askAreas(Harness& h, NetClient& client, int x0, int y0, int x1, int y1) {
    const std::uint32_t before = client.discoveredAreas().revision;
    client.requestDiscoveredAreas(x0, y0, x1, y1);
    const bool answered =
        h.stepUntil({&client}, [&] { return client.discoveredAreas().revision != before; }, 100);
    h.step(net::kTicksPerSecond, {&client});
    return answered;
}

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

TEST(flowers_discover_the_areas_they_stand_in_for_everybody) {
    Harness h("discovery", [](const std::string& path) {
        seedUser(path, "walker", "password7", false);
        seedUser(path, "watcher", "password7", false);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    WorldMaps clientMaps;
    std::string mapsError;
    CHECK(clientMaps.load(dataDir(), nullptr, mapsError));
    NetClient client;
    client.setWorldMaps(&clientMaps);
    CHECK(loginAs(h, client, "walker", "password7"));
    client.joinGame(1920, 1080, "infinite", "Walker");
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    Query<PlayerTag, Health> flowers{h.server.world()};
    flowers.each([](Entity, PlayerTag&, Health& health) { health.invulnerableUntilMillis = 1e300; });
    h.step(net::kTicksPerSecond * 2, {&client});

    Transform* body = bodyOf(h);
    GeneratedWorld* world = endlessWorld(h);
    CHECK(body != nullptr && world != nullptr);
    if (body == nullptr || world == nullptr) return;
    const Realm realm = body->realm;
    const GeneratedSection home = world->sectionAt(body->position);
    CHECK(home.key != 0);
    int hi = 0, hj = 0;
    sectionKeyZone(home.key, hi, hj);

    // An area far off, to walk to.
    int tx = 0, ty = 0;
    CHECK(h.server.terrain().nearestOpenTile(
        {body->position.x + 40.0 * kSectionZoneTiles * kTileSize, body->position.y}, tx, ty, realm));
    const Vec2 far = Terrain::tileCenter(tx, ty);
    const GeneratedSection away = world->sectionAt(far);
    CHECK(away.key != 0 && away.key != home.key);
    int ai = 0, aj = 0;
    sectionKeyZone(away.key, ai, aj);

    // Asked about the far zones first: the door's area is discovered, but
    // it is not in that rectangle, so it is counted and not sent.
    CHECK(askAreas(h, client, ai - 1, aj - 1, ai + 1, aj + 1));
    CHECK(client.discoveredAreas().known);
    CHECK(client.discoveredAreas().total >= 1);
    CHECK(client.discoveredAreas().keys.count(home.key) == 0);
    CHECK(client.discoveredAreas().keys.count(away.key) == 0);

    // Round the door, it is: discovered by standing in it.
    CHECK(askAreas(h, client, hi - 2, hj - 2, hi + 2, hj + 2));
    CHECK(client.discoveredAreas().keys.count(home.key) == 1);
    CHECK_EQ(client.discoveredAreas().x0, hi - 2);
    CHECK_EQ(client.discoveredAreas().x1, hi + 2);

    // The far one is, once the flower has been there.
    bodyOf(h)->position = far;
    h.step(net::kTicksPerSecond, {&client});
    CHECK(askAreas(h, client, ai - 1, aj - 1, ai + 1, aj + 1));
    CHECK(client.discoveredAreas().keys.count(away.key) == 1);
    CHECK(client.discoveredAreas().total >= 2);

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

    // Saved with the database, for everybody: the table holds both.
    h.server.persistAll();
    const Json& table = h.server.database().storedTable("discoveredAreas");
    CHECK(table.isObject());
    const Json& list = table["infinite"];
    CHECK(list.isArray());
    int found = 0;
    char homeText[24], awayText[24];
    std::snprintf(homeText, sizeof homeText, "%llx", static_cast<unsigned long long>(home.key));
    std::snprintf(awayText, sizeof awayText, "%llx", static_cast<unsigned long long>(away.key));
    for (const Json& entry : list.items())
        if (entry.asString() == homeText || entry.asString() == awayText) ++found;
    CHECK_EQ(found, 2);
}
