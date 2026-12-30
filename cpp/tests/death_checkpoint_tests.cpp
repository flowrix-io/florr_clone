#include "test.h"
#include "server_harness.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

std::string withCheckpoint(const std::string& text, const Json& levels,
                           const char* key = "checkpoint_levels") {
    Json doc = Json::parseOrNull(text);
    for (Json& layer : doc["layers"].items()) {
        if (layer["name"].asString() != "spawns") continue;
        Json property = Json::object();
        property["name"] = key;
        property["type"] = levels.isString() ? "string" : "float";
        property["value"] = levels;
        layer["properties"].push(std::move(property));
    }
    return doc.dump();
}

const std::string bands = fixtureBand(256, 512, 768, 2048, "garden", 0) + "," +
                          fixtureBand(1024, 512, 768, 2048, "garden", 67) + "," +
                          fixtureBand(1792, 512, 768, 2048, "garden", 85) + "," +
                          fixtureBand(2688, 512, 768, 2048, "garden", 100);

} // namespace

TEST(death_checkpoint_ready_uses_the_latest_death_for_two_retries_then_the_door) {
    const auto doors = fixtureDoor("west", "West", 300, 600, 500, 500) + "," +
                       fixtureDoor("east", "East", 300, 1300, 500, 500);
    const auto home = fixtureMap(16, 16, fixtureDoor("home", "Home", 300, 600, 500, 500), {}, bands);
    const auto away = withCheckpoint(fixtureMap(16, 16, doors, {}, bands), "100, 85");
    const auto dir = stageDataDir("death-checkpoint", {{"home", home}, {"away", away}});
    CHECK(!dir.empty());
    if (dir.empty()) return;
    Harness h("death-checkpoint", {}, dir, 0);
    removeDataDir(dir);
    CHECK(h.ready);
    if (!h.ready) return;
    NetClient client;
    CHECK(loginNew(h, client, "runner", "password7"));
    World& world = h.server.world();
    const Realm second = worldRealm(1);
    const auto ready = [&](const std::string& pick) {
        client.setTitlePick(pick);
        // Give the JoinGame / LeaveGame request budget time to refill.
        h.step(2 * net::kTicksPerSecond, {&client});
        client.joinGame(1280, 720, pick);
        CHECK(h.stepUntil({&client}, [&] { return client.selfPlaced(); }));
        const Entity body = onlyPlayer(world);
        if (body == NULL_ENTITY) return Vec2{};
        CHECK(!client.dead() && !world.has<Dead>(body));
        const Transform& at = world.get<Transform>(body);
        CHECK_EQ(client.view().realm(), at.realm);
        CHECK_EQ(at.realm, pick == "home" ? Realm::Overworld : second);
        return at.position;
    };
    const auto abandon = [&](double x) {
        CHECK(GameServerPeer::carry(h.server, "runner", second, {x, 1536}));
        CHECK(!client.dead());
        client.leaveGame();
        CHECK(h.stepUntil({&client}, [&] { return onlyPlayer(world) == NULL_ENTITY; }));
    };
    const auto die = [&](double x) {
        CHECK(GameServerPeer::carry(h.server, "runner", second, {x, 1536}));
        const Entity body = onlyPlayer(world);
        if (body == NULL_ENTITY) return;
        world.get<Health>(body).current = 0;
        world.add<Dead>(body, Dead{});
        CHECK(h.stepUntil({&client}, [&] { return client.dead(); }));
        // A displaced corpse must not move the checkpoint.
        world.get<Transform>(body).position.x = 3000;
        client.leaveGame();
        CHECK(h.stepUntil({&client}, [&] { return onlyPlayer(world) == NULL_ENTITY; }));
    };
    const auto* west = h.server.worldMaps().forRealm(second)->playerSpawn("west");
    const auto* homeDoor = h.server.worldMaps().forRealm(Realm::Overworld)->playerSpawn("home");
    CHECK(west->contains(ready("west")));
    die(1400); // below both levels
    CHECK(west->contains(ready("west")));
    die(2200);
    CHECK_NEAR(ready("east").x, 1792, 1e-5); // different door in the same biome
    die(3000);
    CHECK_NEAR(ready("west").x, 2624, 1e-5); // latest death, across the hand-drawn gap
    die(3000);
    CHECK(west->contains(ready("west"))); // retries exhausted, new run
    die(2200);
    CHECK_NEAR(ready("west").x, 1792, 1e-5);
    die(2200);
    client.setTitlePick("home");
    CHECK(west->contains(ready("west"))); // switching away and back discards it
    die(2200);
    CHECK(homeDoor->contains(ready("home")));
    client.leaveGame();
    CHECK(west->contains(ready("west"))); // no stored death from a previous biome
    die(2200);
    client.setTitlePick("west", true);
    CHECK(west->contains(ready("west"))); // prestige is a distinct biome
    abandon(1400);
    CHECK(west->contains(ready("west"))); // below both checkpoints
    abandon(3000);
    CHECK_NEAR(ready("west").x, 2624, 1e-5);
    abandon(2200);
    CHECK_NEAR(ready("west").x, 1792, 1e-5); // latest live exit selects the zone
    die(3000);
    CHECK(west->contains(ready("west"))); // both returns already used by abandoning
    abandon(3000);
    client.setTitlePick("home");
    CHECK(west->contains(ready("west"))); // a biome switch cancels a live exit too
}

TEST(death_checkpoint_levels_select_the_highest_listed_entrance_below_an_unlisted_death) {
    const std::string track = fixtureBand(256, 512, 512, 2048, "garden", 67) + "," +
                              fixtureBand(768, 512, 512, 2048, "garden", 85.5) + "," +
                              fixtureBand(1280, 512, 512, 2048, "garden", 90) + "," +
                              fixtureBand(1792, 512, 512, 2048, "garden", 100);
    const auto text = withCheckpoint(fixtureMap(16, 16, {}, {}, track), "100, 85.5, 85.5");
    const auto dir = stageDataDir("checkpoint-levels", {{"track", text}});
    CHECK(!dir.empty());
    if (dir.empty()) return;
    Terrain terrain;
    MapData map;
    std::string error;
    CHECK(terrain.loadTiledMap(dir + "/track.tmj", error));
    CHECK(map.loadTiled(dir + "/track.tmj", error));
    removeDataDir(dir);
    const auto between = map.checkpointSpawn({1500, 1536}, terrain);
    CHECK(between && between->x == 768);
    const auto highest = map.checkpointSpawn({2100, 1536}, terrain);
    CHECK(highest && highest->x == 1792);
}

TEST(death_checkpoint_requires_an_enabled_layer_and_a_safe_adjacent_lower_band) {
    const auto raw = fixtureMap(16, 16, {}, {}, bands);
    const auto blocked = fixtureMap(16, 16, {}, {}, bands, [](int x, int) { return x == 7; });
    // A one-tile intervening zone must not be mistaken for an unmarked gap.
    const std::string narrow = fixtureBand(256, 512, 1024, 2048, "garden", 85) + "," +
                               fixtureBand(1280, 512, 256, 2048, "garden", 67) + "," +
                               fixtureBand(1536, 512, 1024, 2048, "garden", 100);
    const auto dir = stageDataDir(
        "checkpoint-geometry", {{"plain", raw},
                                {"enabled", withCheckpoint(raw, 85)},
                                {"blocked", withCheckpoint(blocked, 85)},
                                {"typo", withCheckpoint(raw, 85, "checkpoint_level")},
                                {"narrow", withCheckpoint(fixtureMap(16, 16, {}, {}, narrow), 100)}});
    CHECK(!dir.empty());
    if (dir.empty()) return;
    Terrain terrain;
    WorldMaps maps;
    std::string error;
    const bool loaded = maps.load(dir, &terrain, error);
    removeDataDir(dir);
    CHECK(loaded);
    if (!loaded) return;
    const Vec2 death{2200, 1536};
    CHECK(!maps.maps()[0].checkpointSpawn(death, terrain));
    const MapData& map = maps.maps()[1];
    CHECK(!map.checkpointSpawn({1400, 1536}, terrain)); // below the first checkpoint
    const auto beyond = map.checkpointSpawn({3000, 1536}, terrain);
    CHECK(beyond && beyond->x == 1792);                 // 100 is beyond the only listed checkpoint, 85
    CHECK(!map.checkpointSpawn({2624, 1536}, terrain)); // in the gap
    CHECK(!maps.maps()[2].checkpointSpawn(death, terrain));
    CHECK(!maps.maps()[3].checkpointSpawn(death, terrain));
    const auto adjacent = maps.maps()[4].checkpointSpawn(death, terrain);
    CHECK(adjacent && adjacent->x == 1536);
    const std::vector<MobDisc> blockers{{{1792, 1536}, 100}};
    const auto point = map.checkpointSpawn(death, terrain, &blockers);
    CHECK(point);
    if (point) {
        CHECK_NEAR(point->x, 1792, 1e-6);
        CHECK(distance(*point, blockers.front().position) >= 100 + kPlayerBaseRadius);
    }
    const std::vector<MobDisc> crowd(6, {{1792, 1536}, 5});
    const auto clear = map.checkpointSpawn(death, terrain, &crowd);
    CHECK(clear && distance(*clear, crowd.front().position) > 200);
}

TEST(death_checkpoint_follows_a_polygon_edge_and_the_next_lower_neighbour) {
    // Opposite windings, both with the same bounding box. A nearer but
    // much easier third band borders the bottom of the harder triangle.
    const std::string polygons = R"(
        {"x":512,"y":512,"properties":[{"name":"difficulty","value":85}],
         "polygon":[{"x":0,"y":0},{"x":0,"y":1536},{"x":1536,"y":0}]},
        {"x":512,"y":512,"properties":[{"name":"difficulty","value":100}],
         "polygon":[{"x":1536,"y":0},{"x":1536,"y":1536},{"x":0,"y":1536}]},
    )" + fixtureBand(512, 2048, 1536, 768, "garden", 15);
    const auto text = withCheckpoint(fixtureMap(16, 16, {}, {}, polygons), 100);
    const auto dir = stageDataDir("checkpoint-polygon", {{"triangles", text}});
    CHECK(!dir.empty());
    if (dir.empty()) return;
    Terrain terrain;
    MapData map;
    std::string error;
    CHECK(terrain.loadTiledMap(dir + "/triangles.tmj", error));
    CHECK(map.loadTiled(dir + "/triangles.tmj", error));
    removeDataDir(dir);
    CHECK(!map.checkpointSpawn({800, 800}, terrain));
    const auto crossing = map.checkpointSpawn({1800, 2000}, terrain);
    CHECK(crossing);
    if (crossing) CHECK_NEAR(crossing->x + crossing->y, 2560, 1e-6);
    // Blocking the entire diagonal must not open the easier bottom exit.
    const std::vector<MobDisc> blockers{{{925, 925}, 1200}};
    CHECK(!map.checkpointSpawn({1800, 2000}, terrain, &blockers));
}
