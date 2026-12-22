// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"

#include "server/systems/spawning.h"
#include "test_data.h"

#include <algorithm>
#include <cmath>
#include <set>

using namespace flix;

namespace {

// Access the data in the universal spawning.
// Time O(T), space O(S) (including shippedContent()).
const ContentRegistry& data() { return testsupport::shippedContent(); }

struct UniversalBand {
    double difficulty;
    const char* mobs;
    Rect bounds{20000.0, 20000.0, 20000.0, 20000.0};
    std::vector<Vec2> polygon{};
};

struct UniversalWorld {
    World world;
    Terrain terrain;
    WorldMaps maps;
    SpawnSystem spawner;
    Rng rng{0x9142u};

    // Initialize the universal world.
    // Time O(n^2 log n + T), space O(bytes + S).
    explicit UniversalWorld(const std::vector<UniversalBand>& bands = {{100.0,
        "bee 20% centipede 20% ant_hole 20% pharaoh_beetle 20% tomb 20% target_dummy 1% titan 1%"}}) {
        const std::string dir = testsupport::tempDir("flix-universal-spawning");
        testsupport::writeText(dir + "/fixture.tsj", R"({
          "name":"fixture","type":"tileset","version":"1.10",
          "tilewidth":300,"tileheight":300,"tilecount":1,"columns":0,
          "grid":{"orientation":"orthogonal","width":300,"height":300},
          "tiles":[{"id":0,"image":"tiles/grass_c_0.svg","imagewidth":300,"imageheight":300}]
        })");
        Json fixture = Json::parseOrNull(R"({
          "type":"map","orientation":"orthogonal","infinite":false,
          "width":1,"height":1,"tilewidth":256,"tileheight":256,
          "tilesets":[{"firstgid":1,"source":"fixture.tsj"}],
          "layers":[
            {"type":"tilelayer","name":"ground","width":1,"height":1,"data":[0]},
            {"type":"objectgroup","name":"spawns","objects":[]}
          ]
        })");
        for (const UniversalBand& band : bands) {
            Json object = Json::object();
            object["id"] = static_cast<int>(fixture["layers"][1]["objects"].size()) + 1;
            object["class"] = "spawn";
            object["x"] = band.bounds.x;
            object["y"] = band.bounds.y;
            object["width"] = band.bounds.w;
            object["height"] = band.bounds.h;
            object["properties"] = Json::parseOrNull(R"([
              {"name":"difficulty","type":"float","value":0},
              {"name":"mobs","type":"string","value":""}
            ])");
            object["properties"][0]["value"] = band.difficulty;
            object["properties"][1]["value"] = band.mobs;
            if (!band.polygon.empty()) {
                object["polygon"] = Json::array();
                for (const Vec2 at : band.polygon) {
                    Json point = Json::object();
                    point["x"] = at.x;
                    point["y"] = at.y;
                    object["polygon"].push(std::move(point));
                }
            }
            fixture["layers"][1]["objects"].push(std::move(object));
        }
        CHECK(testsupport::writeText(dir + "/world.tmj", fixture.dump()));
        MapData map;
        map.setId("universal-fixture");
        std::string error;
        CHECK(map.loadTiled(dir + "/world.tmj", error));
        maps.adoptSingle(map);
        spawner.worldMaps = &maps;
    }

    // Spawn the test entity.
    // Time O(bytes + T), space O(bytes + S) (including spawnUniversalMob() and mobIndex()).
    Entity spawn(const char* id) {
        return spawner.spawnUniversalMob(world, terrain, data(), data().mobIndex(id),
                                         Realm::Overworld, 1000.0, rng);
    }

    // Check for the candidate.
    // Time O(candidates + T), space O(S).
    bool hasCandidate(const char* id) {
        const auto candidates = spawner.universalCandidates(data());
        // Check the entry against the requested mob index and realm.
        // Callback time O(bytes), space O(bytes).
        return std::any_of(candidates.begin(), candidates.end(), [&](const auto& candidate) {
            return candidate.mobIndex == data().mobIndex(id) && candidate.realm == Realm::Overworld;
        });
    }
};

} // namespace

// Check that universal encounter stats scale size and speed without changing existing NPCs.
// Time O(items), space O(1).
TEST(universal_encounter_stats_scale_size_and_speed_without_changing_existing_npcs) {
    for (std::uint16_t i = 0; i < data().mobCount(); ++i) {
        const MobStats apex = data().mobStats(i, Rarity::Apex);
        const MobStats ordinary = data().mobStats(i, Rarity::Universal);
        const MobStats event = data().universalMobStats(i);
        CHECK_NEAR(ordinary.health, apex.health, std::max(1.0, apex.health) * 1e-12);
        CHECK_NEAR(ordinary.radius, apex.radius, 1e-12);
        CHECK_NEAR(ordinary.speed, apex.speed, 1e-12);
        CHECK_NEAR(ordinary.chaseSpeed, apex.chaseSpeed, 1e-12);
        CHECK_NEAR(ordinary.mass, apex.mass, 1e-12);
        CHECK_NEAR(event.health, apex.health * 10.0, std::max(1.0, event.health) * 1e-12);
        CHECK_NEAR(event.damage, apex.damage * 5.0, std::max(1.0, event.damage) * 1e-12);
        CHECK_NEAR(event.poisonPerSecond, apex.poisonPerSecond * 5.0,
                   std::max(1.0, event.poisonPerSecond) * 1e-12);
        CHECK_NEAR(event.radius, apex.radius * 5.0, 1e-12);
        CHECK_NEAR(event.speed, apex.speed * 5.0, 1e-12);
        CHECK_NEAR(event.chaseSpeed, apex.chaseSpeed * 5.0, 1e-12);
        CHECK_NEAR(event.cruiseSpeed, apex.cruiseSpeed * 5.0, 1e-12);
        CHECK_NEAR(event.disguiseSpeed, apex.disguiseSpeed * 5.0, 1e-12);
        CHECK_NEAR(event.mass / bodyMassForRadius(event.radius),
                   apex.mass / bodyMassForRadius(apex.radius), 1e-9);
        CHECK_NEAR(event.armor, apex.armor, 1e-12);
        CHECK_NEAR(event.attackCooldownMillis, apex.attackCooldownMillis, 1e-12);
    }
}

// Check that universal encounter requires explicit spawn path.
// Time O(T), space O(S) (including spawnMob() and mobIndex()).
TEST(universal_encounter_requires_explicit_spawn_path) {
    UniversalWorld fixture;
    const Entity generic = fixture.spawner.spawnMob(
        fixture.world, fixture.terrain, data(), data().mobIndex("bee"), Rarity::Universal,
        {30000.0, 30000.0}, Realm::Overworld, 1000.0, fixture.rng, false);
    CHECK(generic != NULL_ENTITY);
    CHECK(fixture.world.get<MobType>(generic).rarity == Rarity::Apex);
    CHECK(!fixture.world.has<UniversalEvent>(generic));

    const Entity event = fixture.spawn("bee");
    CHECK(event != NULL_ENTITY);
    if (event == NULL_ENTITY) return;
    CHECK(fixture.world.get<MobType>(event).rarity == Rarity::Universal);
    CHECK(fixture.world.get<Replicated>(event).rarity == Rarity::Universal);
    CHECK_EQ(fixture.world.get<UniversalEvent>(event).root, event);
    CHECK(fixture.world.has<KeepAwake>(event));
    CHECK_NEAR(fixture.world.get<Health>(event).max,
               data().universalMobStats(data().mobIndex("bee")).health, 1e-6);
    CHECK_NEAR(fixture.world.get<ContactDamage>(event).amount,
               data().universalMobStats(data().mobIndex("bee")).damage, 1e-6);
    CHECK_NEAR(fixture.world.get<Body>(event).radius,
               fixture.world.get<Body>(generic).radius * 5.0, 1e-6);
    CHECK(!fixture.spawner.divideMob(fixture.world, fixture.terrain, data(), event, 3,
                                     2000.0, fixture.rng));
    CHECK(fixture.spawner.convertMob(fixture.world, fixture.terrain, data(), event,
                                     data().mobIndex("hornet"), 2000.0, fixture.rng) == NULL_ENTITY);
}

// Check that universal encounter segments share one reward root.
// Time O(mobs + T), space O(S).
TEST(universal_encounter_segments_share_one_reward_root) {
    UniversalWorld fixture;
    const Entity head = fixture.spawn("centipede");
    CHECK(head != NULL_ENTITY);
    if (head == NULL_ENTITY) return;
    int roots = 0;
    int segments = 0;
    Query<UniversalEvent, MobType> marked{fixture.world};
    // Check each entity against the expected state.
    // Callback time O(1), space O(1).
    marked.each([&](Entity entity, UniversalEvent& event, MobType& type) {
        CHECK_EQ(event.root, head);
        CHECK(type.rarity == Rarity::Universal);
        CHECK(fixture.world.has<KeepAwake>(entity));
        CHECK_NEAR(fixture.world.get<Body>(entity).radius,
                   data().mobStats(type.configIndex, Rarity::Apex).radius * 5.0, 1e-6);
        if (event.root == entity) ++roots;
        else ++segments;
    });
    CHECK_EQ(roots, 1);
    CHECK_EQ(segments, data().mob(data().mobIndex("centipede")).segmentCount);
}

// Check that universal encounter spawn clearance respects its five times apex body.
// Time O(T), space O(S) (including spawn()).
TEST(universal_encounter_spawn_clearance_respects_its_five_times_apex_body) {
    UniversalWorld fixture({{100.0, "bee", {30000.0, 30000.0, 10.0, 10.0}}});
    CommandBuffer commands{fixture.world};
    // Set the viewer.
    // Callback time O(T), space O(S) (including run() and flush()).
    const auto setViewer = [&](Vec2 position) {
        // Gather the viewer without stocking unrelated ambient mobs.
        fixture.spawner.mobCap = 0;
        fixture.spawner.run(fixture.world, fixture.terrain, data(),
                            {{position, Realm::Overworld}}, fixture.rng, 1000.0, 0.0, commands);
        commands.flush();
        fixture.spawner.mobCap = kMaxLiveMobs;
    };
    // The five-times-Apex body must fit beyond the flower's
    // exclusion radius. Every point in this tiny nearby band must refuse.
    setViewer({29750.0, 30000.0});
    CHECK(fixture.spawn("bee") == NULL_ENTITY);
    setViewer({20000.0, 30000.0});
    const Entity event = fixture.spawn("bee");
    CHECK(event != NULL_ENTITY);
    if (event == NULL_ENTITY) return;
    const double gap = distance(fixture.world.get<Transform>(event).position, {20000.0, 30000.0}) -
                       fixture.world.get<Body>(event).radius - kPlayerBaseRadius;
    CHECK(gap >= kMinSpawnDistance);
}

// Check that universal encounter nest helpers are marked before they can pay loot.
// Time O(mobs + T), space O(S).
TEST(universal_encounter_nest_helpers_are_marked_before_they_can_pay_loot) {
    UniversalWorld fixture;
    const Entity head = fixture.spawn("ant_hole");
    CHECK(head != NULL_ENTITY);
    if (head == NULL_ENTITY) return;
    int helpers = 0;
    Query<UniversalEvent, MobType> marked{fixture.world};
    // Count matching entities.
    // Callback time O(1), space O(1).
    marked.each([&](Entity entity, UniversalEvent& event, MobType& type) {
        CHECK_EQ(event.root, head);
        if (entity == head) return;
        ++helpers;
        CHECK(rarityIndex(type.rarity) <= rarityIndex(Rarity::Apex));
        CHECK(!fixture.world.has<RisesUndead>(entity));
    });
    CHECK_EQ(helpers, static_cast<int>(data().mob(data().mobIndex("ant_hole")).initialSpawns.size()));
    const Entity pharaoh = fixture.spawn("pharaoh_beetle");
    CHECK(pharaoh != NULL_ENTITY);
    if (pharaoh != NULL_ENTITY) CHECK(!fixture.world.has<RisesUndead>(pharaoh));
}

// Check that universal encounter death summons keep the original reward root.
// Time O(mobs + T), space O(S).
TEST(universal_encounter_death_summons_keep_the_original_reward_root) {
    UniversalWorld fixture;
    CommandBuffer commands{fixture.world};
    bool found = false;
    for (int i = 0; i < 30 && !found; ++i) {
        const Entity tomb = fixture.spawn("tomb");
        CHECK(tomb != NULL_ENTITY);
        if (tomb == NULL_ENTITY) return;
        fixture.spawner.answerDeaths(fixture.world, fixture.terrain, data(), {tomb}, fixture.rng,
                                     2000.0, 0.0, commands);
        Query<UniversalEvent, MobType> marked{fixture.world};
        // Find the matching entity.
        // Callback time O(bytes), space O(bytes).
        marked.each([&](Entity entity, UniversalEvent& event, MobType& type) {
            if (event.root != tomb || entity == tomb) return;
            found = true;
            CHECK_EQ(type.configIndex, data().mobIndex("mummy_beetle"));
            CHECK(type.rarity != Rarity::Universal);
            CHECK(!fixture.world.has<RisesUndead>(entity));
        });
    }
    CHECK(found);
}

// Check that universal encounter helpers end with the root without extra deaths.
// Time O(helpers + entities + T), space O(S).
TEST(universal_encounter_helpers_end_with_the_root_without_extra_deaths) {
    UniversalWorld fixture;
    CommandBuffer commands{fixture.world};
    const Entity head = fixture.spawn("centipede");
    CHECK(head != NULL_ENTITY);
    if (head == NULL_ENTITY) return;
    std::vector<Entity> helpers;
    Query<UniversalEvent> marked{fixture.world};
    // Collect matching entities.
    // Callback time O(1), space O(1) (amortized).
    marked.each([&](Entity entity, UniversalEvent& event) {
        if (event.root == head && entity != head) helpers.push_back(entity);
    });
    CHECK(!helpers.empty());
    fixture.world.add<Dead>(head);
    fixture.spawner.answerDeaths(fixture.world, fixture.terrain, data(), {}, fixture.rng,
                                 2000.0, 0.0, commands);
    commands.flush();
    CHECK(fixture.world.isAlive(head)); // Its corpse is still owed the one reward.
    for (const Entity helper : helpers) CHECK(!fixture.world.isAlive(helper));
}

// Check that universal encounter candidates ignore hosting but placement obeys it.
// Time O(candidates + T), space O(S).
TEST(universal_encounter_candidates_ignore_hosting_but_placement_obeys_it) {
    UniversalWorld fixture;
    HostedRealms hosted;
    hosted.all = false;
    fixture.spawner.hosted = &hosted;
    const auto candidates = fixture.spawner.universalCandidates(data());
    CHECK(!candidates.empty());
    for (const auto& candidate : candidates) {
        const MobConfig& mob = data().mob(candidate.mobIndex);
        CHECK(!mob.npc.present);
        CHECK(!mob.neverAmbient);
        CHECK(!mob.chainBody);
        CHECK(!mob.dungeon.present);
    }
    CHECK(fixture.spawn("bee") == NULL_ENTITY);
    hosted.realm[realmIndex(Realm::Overworld)] = true;
    CHECK(fixture.spawn("bee") != NULL_ENTITY);
    CHECK(fixture.spawn("target_dummy") == NULL_ENTITY);
    CHECK(fixture.spawn("titan") == NULL_ENTITY);
}

// Check that universal encounter native mobs move from lower bands to the biomes ultra zone.
// Time O(T), space O(S) (including hasCandidate() and spawn()).
TEST(universal_encounter_native_mobs_move_from_lower_bands_to_the_biomes_ultra_zone) {
    // The bee is native only to Common and Super ground here. An event still
    // offers it, but must put it inside the hornets' triangular Ultra zone.
    UniversalWorld fixture({
        {0.0, "bee", {10000.0, 20000.0, 10000.0, 10000.0}},
        {100.0, "hornet", {25000.0, 20000.0, 10000.0, 10000.0},
            {{0.0, 0.0}, {10000.0, 0.0}, {0.0, 10000.0}}},
        {200.0, "bee", {40000.0, 20000.0, 10000.0, 10000.0}},
    });
    CHECK(fixture.hasCandidate("bee"));
    CHECK(fixture.hasCandidate("hornet"));
    CHECK(!fixture.hasCandidate("beetle"));
    CHECK(fixture.spawn("beetle") == NULL_ENTITY);
    const MapElement& ultra = fixture.maps.maps().front().elements()[1];
    for (int i = 0; i < 32; ++i) {
        const Entity event = fixture.spawn("bee");
        CHECK(event != NULL_ENTITY);
        if (event == NULL_ENTITY) continue;
        const Transform& at = fixture.world.get<Transform>(event);
        CHECK(at.realm == Realm::Overworld);
        CHECK(ultra.contains(at.position));
        CHECK(dominantTierForDifficulty(fixture.spawner.difficultyAt(at.realm, at.position)) ==
              Rarity::Ultra);
        CHECK(!fixture.terrain.blocked(at.position, at.realm));
    }
}

// Check that universal encounter ultra zone uses the weighted difficulty blend.
// Time O(T), space O(S) (including hasCandidate() and spawn()).
TEST(universal_encounter_ultra_zone_uses_the_weighted_difficulty_blend) {
    // Both sides of pure Ultra count when Ultra dominates: the shipped
    // Garden's 90/92/98 and Ant Hell's 105/130 are all examples. At 175 the
    // unweighted blend favours Super, but Ultra's weight still makes it Ultra.
    for (const double difficulty : {90.0, 92.0, 98.0, 100.0, 105.0, 130.0, 175.0}) {
        UniversalWorld fixture({{difficulty, "bee"}});
        CHECK(dominantTierForDifficulty(difficulty) == Rarity::Ultra);
        CHECK(fixture.hasCandidate("bee"));
        CHECK(fixture.spawn("bee") != NULL_ENTITY);
    }
}

// Check that universal encounter has no candidates or fallback without ultra ground.
// Time O(T), space O(S) (including universalCandidates() and spawn()).
TEST(universal_encounter_has_no_candidates_or_fallback_without_ultra_ground) {
    for (const double difficulty : {-1.0, 0.0, 85.0, 180.0, 200.0, 300.0}) {
        UniversalWorld fixture({{difficulty, "bee"}});
        CHECK(fixture.spawner.universalCandidates(data()).empty());
        CHECK(fixture.spawn("bee") == NULL_ENTITY);
    }
    UniversalWorld bandless(std::vector<UniversalBand>{});
    CHECK(bandless.spawner.universalCandidates(data()).empty());
    CHECK(bandless.spawn("bee") == NULL_ENTITY);
}

// Check that universal encounter does not fall back when ultra ground is blocked.
// Time O(T), space O(S) (including hasCandidate() and blocked()).
TEST(universal_encounter_does_not_fall_back_when_ultra_ground_is_blocked) {
    UniversalWorld fixture({
        {0.0, "bee", {10000.0, 20000.0, 10000.0, 10000.0}},
        {100.0, "hornet", {30000.0, 20000.0, 10000.0, 10000.0}},
    });
    for (int ty = 77; ty <= 118; ++ty) {
        for (int tx = 116; tx <= 157; ++tx) fixture.terrain.setTile(tx, ty, Tile::Solid);
    }
    CHECK(fixture.hasCandidate("bee"));
    CHECK(!fixture.terrain.blocked({15000.0, 25000.0}, Realm::Overworld));
    CHECK(fixture.spawn("bee") == NULL_ENTITY);
}

// Check that universal encounter obeys the effective band on overlapping ground.
// Time O(T), space O(S) (including spawn() and difficultyAt()).
TEST(universal_encounter_obeys_the_effective_band_on_overlapping_ground) {
    // Band lookups use map order. The later Ultra rectangle does not turn
    // the Common ground covering its left half into Ultra ground.
    UniversalWorld fixture({
        {0.0, "bee", {20000.0, 20000.0, 10000.0, 20000.0}},
        {100.0, "hornet", {20000.0, 20000.0, 20000.0, 20000.0}},
    });
    for (int i = 0; i < 32; ++i) {
        const Entity event = fixture.spawn("bee");
        CHECK(event != NULL_ENTITY);
        if (event == NULL_ENTITY) continue;
        const Transform& at = fixture.world.get<Transform>(event);
        CHECK(at.position.x > 30000.0);
        CHECK(dominantTierForDifficulty(fixture.spawner.difficultyAt(at.realm, at.position)) ==
              Rarity::Ultra);
    }
    UniversalWorld covered({{0.0, "bee"}, {100.0, "hornet"}});
    CHECK(covered.spawn("bee") == NULL_ENTITY);
}

// Check that universal encounter shipped biomes place native mobs on ultra ground.
// Time O(n^2 + T), space O(candidates + S).
TEST(universal_encounter_shipped_biomes_place_native_mobs_on_ultra_ground) {
    World world;
    Terrain terrain;
    WorldMaps maps;
    SpawnSystem spawner;
    Rng rng{0x79142u};
    std::string error;
    CHECK(maps.load(testsupport::dataDir(), &terrain, error));
    spawner.worldMaps = &maps;
    const auto candidates = spawner.universalCandidates(data());
    std::set<Realm> checked;
    for (const auto& candidate : candidates) {
        if (!checked.insert(candidate.realm).second) continue;
        const MapData* map = maps.forRealm(candidate.realm);
        CHECK(map != nullptr);
        if (map == nullptr) continue;
        CHECK(!map->prestige());
        CHECK(map->endless() == nullptr);
        const Entity event = spawner.spawnUniversalMob(world, terrain, data(), candidate.mobIndex,
                                                       candidate.realm, 1000.0, rng);
        CHECK(event != NULL_ENTITY);
        if (event == NULL_ENTITY) continue;
        const Transform& at = world.get<Transform>(event);
        CHECK(at.realm == candidate.realm);
        CHECK(!terrain.blocked(at.position, at.realm));
        bool onUltra = false;
        for (const MapElement& element : map->elements()) {
            if (!element.isSpawnBand() || !element.contains(at.position)) continue;
            onUltra = dominantTierForDifficulty(element.difficulty) == Rarity::Ultra;
            break;
        }
        CHECK(onUltra);
    }
    // Garden, Desert, Computer, Ocean, Jungle, Hel, Ant Hell, Sewers, Pyramid.
    CHECK_EQ(checked.size(), std::size_t{9});
}

// Check that universal encounter spawns in the ultra zone of its own area.
// Time O(T), space O(S) (including UniversalWorld() and spawn()).
TEST(universal_encounter_spawns_in_the_ultra_zone_of_its_own_area) {
    // Two areas on one map, each with its own Ultra zone: a mob of one area
    // never lands in the other's.
    UniversalWorld fixture({{100.0, "bee", Rect{0.0, 0.0, 15000.0, 15000.0}},
                            {100.0, "hornet", Rect{40000.0, 0.0, 15000.0, 15000.0}}});
    for (int i = 0; i < 20; ++i) {
        const Entity bee = fixture.spawn("bee");
        CHECK(bee != NULL_ENTITY);
        if (bee != NULL_ENTITY) CHECK(fixture.world.get<Transform>(bee).position.x < 20000.0);
        const Entity hornet = fixture.spawn("hornet");
        CHECK(hornet != NULL_ENTITY);
        if (hornet != NULL_ENTITY) CHECK(fixture.world.get<Transform>(hornet).position.x > 35000.0);
    }
    // A mob that lives only in its own (non-Ultra) zone, like a boss, uses
    // the Ultra zone nearest that zone.
    UniversalWorld boss({{100.0, "bee", Rect{0.0, 0.0, 15000.0, 15000.0}},
                         {100.0, "hornet", Rect{40000.0, 0.0, 15000.0, 15000.0}},
                         {130.0, "ladybug", Rect{40000.0, 20000.0, 5000.0, 5000.0}}});
    for (int i = 0; i < 20; ++i) {
        const Entity ladybug = boss.spawn("ladybug");
        CHECK(ladybug != NULL_ENTITY);
        if (ladybug != NULL_ENTITY) CHECK(boss.world.get<Transform>(ladybug).position.x > 35000.0);
    }
}

// Check that universal encounter ant hell keeps each ant in its own area.
// Time O(candidates * bytes + T), space O(bytes + S).
TEST(universal_encounter_ant_hell_keeps_each_ant_in_its_own_area) {
    World world;
    Terrain terrain;
    WorldMaps maps;
    SpawnSystem spawner;
    Rng rng{0x41a7u};
    std::string error;
    CHECK(maps.load(testsupport::dataDir(), &terrain, error));
    spawner.worldMaps = &maps;
    // Ultra zones in ant_hell.tmj as x ranges: ah2 (ant), ah1 (fire ant),
    // and the two termite ones (termite and ah3).
    // Get the expected.
    // Callback time O(bytes), space O(1).
    const auto expected = [](const std::string& id) -> std::pair<double, double> {
        if (id.find("termite") != std::string::npos) return {18848.0, 31488.0};
        if (id.find("fire_ant") != std::string::npos) return {12731.0, 18000.0};
        return {725.0, 5700.0};
    };
    int checked = 0;
    for (const auto& candidate : spawner.universalCandidates(data())) {
        const MapData* map = maps.forRealm(candidate.realm);
        if (map == nullptr || map->id() != "ant_hell") continue;
        const std::string id = data().mob(candidate.mobIndex).id;
        if (id.find("ant") == std::string::npos && id.find("termite") == std::string::npos) continue;
        const auto [lo, hi] = expected(id);
        for (int i = 0; i < 5; ++i) {
            const Entity event = spawner.spawnUniversalMob(world, terrain, data(), candidate.mobIndex,
                                                           candidate.realm, 1000.0, rng);
            CHECK(event != NULL_ENTITY);
            if (event == NULL_ENTITY) continue;
            const double x = world.get<Transform>(event).position.x;
            CHECK(x >= lo && x <= hi);
            world.destroy(event);
            ++checked;
        }
    }
    CHECK(checked > 0);
}

// Check that a universal sacrifice brings a universal encounter and charges no clock.
// Time O(items + T), space O(items + S).
TEST(a_universal_sacrifice_brings_a_universal_encounter_and_charges_no_clock) {
    UniversalWorld fixture;
    const Vec2 at{30000.0, 30000.0};
    // The boss clocks as they stand before: a Universal touches none of them.
    CHECK(fixture.hasCandidate("bee"));  // stages the bands and their clocks
    const auto before = fixture.spawner.bossClocks();
    for (int i = 0; i < 20; ++i) {
        const SpawnSystem::Sacrifice plan = fixture.spawner.summonSacrifice(
            fixture.world, fixture.terrain, data(), Rarity::Universal, at, Realm::Overworld,
            1000.0 + i, fixture.rng);
        CHECK(plan.outcome == SpawnSystem::SacrificeOutcome::Summoned);
        CHECK(plan.rarity == Rarity::Universal);
        CHECK(plan.mob != NULL_ENTITY);
        if (plan.mob == NULL_ENTITY) continue;
        // A full encounter: the event's own marker, at Universal.
        CHECK(fixture.world.has<UniversalEvent>(plan.mob));
        CHECK(fixture.world.get<MobType>(plan.mob).rarity == Rarity::Universal);
        CHECK(!data().mob(fixture.world.get<MobType>(plan.mob).configIndex).neverAmbient);
        fixture.world.destroy(plan.mob);
    }
    const auto& after = fixture.spawner.bossClocks();
    CHECK_EQ(after.size(), before.size());
    for (std::size_t i = 0; i < after.size() && i < before.size(); ++i) {
        CHECK_NEAR(after[i].eternalReadyMillis, before[i].eternalReadyMillis, 1e-9);
        CHECK_NEAR(after[i].apexReadyMillis, before[i].apexReadyMillis, 1e-9);
    }
}

// Check that a universal sacrifice needs ultra ground.
// Time O(T), space O(S) (including universalCandidates() and planSacrifice()).
TEST(a_universal_sacrifice_needs_ultra_ground) {
    // Mythic ground takes an apex sacrifice, but not a Universal one.
    UniversalWorld mythic({{83.0, "bee 50% centipede 50%"}});
    (void)mythic.spawner.universalCandidates(data());  // stages the bands
    const Vec2 at{30000.0, 30000.0};
    const SpawnSystem::Sacrifice universal = mythic.spawner.planSacrifice(
        mythic.world, data(), Rarity::Universal, at, Realm::Overworld, mythic.rng);
    CHECK(universal.outcome == SpawnSystem::SacrificeOutcome::LowGround);
    const SpawnSystem::Sacrifice apex = mythic.spawner.planSacrifice(
        mythic.world, data(), Rarity::Apex, at, Realm::Overworld, mythic.rng);
    CHECK(apex.outcome == SpawnSystem::SacrificeOutcome::Summoned);
}
