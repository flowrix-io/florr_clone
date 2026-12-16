#include "test.h"

#include "fixture_content.h"
#include "server/systems/mob_ai.h"
#include "server/systems/movement.h"
#include "shared/game/map_elements.h"
#include "test_data.h"

using namespace flix;

namespace {

constexpr Vec2 kStart{20000.0, 30000.0};

void loadShippedContent() {
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
}

// Identical clocks, headings and random seeds let the tests compare actual
// AI output, including inertia and capped gaits, rather than only stat tables.
struct MovementFixture {
    World world;
    Terrain terrain;
    SpatialGrid grid;
    MobAiSystem ai{world, 0x9112u};
    Entity mob = NULL_ENTITY;
    Entity target = NULL_ENTITY;
    double now = 10000.0;

    MovementFixture(const char* id, Rarity rarity, bool encounter, bool chase = false,
                    bool disguised = false) {
        const auto index = content().mobIndex(id);
        CHECK(index != kInvalidIndex);
        const auto stats = encounter && rarity == Rarity::Universal
                               ? content().universalMobStats(index)
                               : content().mobStats(index, rarity);
        mob = world.create();
        world.add<MobTag>(mob);
        world.add<Transform>(mob, Transform{kStart, 0.0});
        world.add<Motion>(mob);
        world.add<Body>(mob, Body{stats.radius, stats.mass});
        world.add<Health>(mob, Health{stats.health, stats.health});
        world.add<MobType>(mob, MobType{index, rarity, 1.0, {}});
        world.add<Faction>(mob, Faction{Team::Hostiles, false});
        MobAi brain;
        brain.kind = chase ? AiKind::Hostile : stats.ai;
        brain.aggroRange = kMobTargetRetainRadius;
        brain.disguised = disguised;
        brain.nextHeadingMillis = now + 10000.0;
        brain.crawlTurn = 1;
        world.add<MobAi>(mob, brain);
        world.add<PassiveMotion>(mob, PassiveMotion{PassiveState::Moving, now - 1500.0, {}});
        const auto& config = content().mob(index);
        if (config.beeFlight) world.add<Wobble>(mob, Wobble{0.0});
        if (config.segmentCount > 0 || config.chainBody) {
            BodySegment head;
            head.head = true;
            world.add<BodySegment>(mob, head);
        }
        if (encounter) world.add<UniversalEvent>(mob, UniversalEvent{mob});

        if (chase) {
            const Entity player = world.create();
            world.add<PlayerTag>(player);
            world.add<Transform>(player,
                Transform{kStart + Vec2{kMobTargetRetainRadius * 0.8, 0.0}, 0.0});
            world.add<Body>(player, Body{kPlayerBaseRadius, 1.0});
            world.add<Health>(player, Health{100.0, 100.0});
            world.add<Faction>(player, Faction{Team::Players, false});
            world.get<MobAi>(mob).target = player;
            target = player;
        }
    }

    double think() {
        CommandBuffer commands{world};
        ai.run(world, terrain, grid, {}, now, net::kTickSeconds, commands);
        commands.flush();
        if (target != NULL_ENTITY) CHECK_EQ(world.get<MobAi>(mob).target, target);
        now += net::kTickMillis;
        return world.get<Motion>(mob).velocity.length();
    }

    double move() {
        const Vec2 before = world.get<Transform>(mob).position;
        MovementSystem movement;
        movement.run(world, terrain, now, net::kTickSeconds);
        return distance(before, world.get<Transform>(mob).position);
    }
};

} // namespace

TEST(universal_movement_scales_chases_overrides_weaves_and_fixed_jumps) {
    loadShippedContent();
    for (const char* id : {"bee", "hornet", "wasp", "ladybug", "crab",
                           "evil_centipede", "digger", "shell", "lurker"}) {
        MovementFixture apex{id, Rarity::Apex, false, true};
        MovementFixture universal{id, Rarity::Universal, true, true};
        const double ordinary = apex.think();
        if (!(ordinary > 0.0)) std::printf("    (%s did not begin pursuing)\n", id);
        CHECK(ordinary > 0.0);
        CHECK_NEAR(universal.think(), ordinary * 1.1, 1e-8);
        CHECK_NEAR(universal.move(), apex.move() * 1.1, 1e-8);
    }
}

TEST(universal_movement_scales_idle_hops_cruises_crawls_and_roaming) {
    loadShippedContent();
    for (const char* id : {"bee", "hornet", "wasp", "bumble_bee", "ladybug", "javascript",
                           "centipede", "centipede_body", "evil_centipede", "digger", "sandstorm"}) {
        MovementFixture apex{id, Rarity::Apex, false};
        MovementFixture universal{id, Rarity::Universal, true};
        double peak = 0.0;
        for (int tick = 0; tick < ticksFor(2.0); ++tick) {
            const double ordinary = apex.think();
            peak = std::max(peak, ordinary);
            CHECK_NEAR(universal.think(), ordinary * 1.1, 1e-8);
        }
        CHECK(peak > 0.0);
    }
}

TEST(universal_movement_scales_disguises_without_boosting_npcs_or_helpers) {
    loadShippedContent();
    MovementFixture apex{"lurker", Rarity::Apex, false, true, true};
    MovementFixture universal{"lurker", Rarity::Universal, true, true, true};
    MovementFixture ordinaryUniversal{"lurker", Rarity::Universal, false, true, true};
    MovementFixture helper{"lurker", Rarity::Apex, true, true, true};
    const double ordinary = apex.think();
    CHECK(ordinary > 0.0);
    CHECK_NEAR(universal.think(), ordinary * 1.1, 1e-8);
    CHECK_NEAR(ordinaryUniversal.think(), ordinary, 1e-8);
    CHECK_NEAR(helper.think(), ordinary, 1e-8);

    // The event shares the same config/tier cache row with Apex. Removing
    // its marker immediately restores ordinary movement in that same AI.
    universal.world.remove<UniversalEvent>(universal.mob);
    apex.world.get<Motion>(apex.mob).velocity = {};
    universal.world.get<Motion>(universal.mob).velocity = {};
    CHECK_NEAR(universal.think(), apex.think(), 1e-8);
}

TEST(universal_movement_keeps_the_boost_when_a_stated_cruise_hits_the_player_speed_cap) {
    test::FixtureContent fixture{testsupport::tempDir("flix-universal-movement"), R"({
      "fast_bee":{"size":1,"health":10,"damage":1,"speed":2,"cruiseSpeed":2,
                  "ai_type":"passive","bee_ai":"idle"}
    })", R"({"basic":{"size":1,"health":10,"damage":1,"cooldown":1000}})"};
    CHECK(fixture.loaded());
    if (!fixture.loaded()) return;
    MovementFixture apex{"fast_bee", Rarity::Apex, false};
    MovementFixture universal{"fast_bee", Rarity::Universal, true};
    double peak = 0.0;
    for (int tick = 0; tick < ticksFor(2.0); ++tick) {
        const double ordinary = apex.think();
        peak = std::max(peak, ordinary);
        CHECK_NEAR(universal.think(), ordinary * 1.1, 1e-8);
    }
    CHECK_NEAR(peak, kMaxWanderSpeed, 1e-8);
}

namespace {

// Hel's pit on the shipped map: a mob walked across the "+" and out through
// the pit's ring wall, as a Universal encounter or as an ordinary mob.
struct HelPit {
    World world;
    Terrain terrain;
    WorldMaps maps;
    MovementSystem movement;
    Realm realm = Realm::Overworld;
    Vec2 centre{};
    double tile = 0.0;

    HelPit() {
        loadShippedContent();
        std::string error;
        CHECK(maps.load(testsupport::dataDir(), &terrain, error));
        movement.worldMaps = &maps;
        bool found = false;
        for (const MapData& map : maps.maps()) {
            if (map.id() == "hel") {
                realm = map.realm();
                found = true;
            }
        }
        CHECK(found);
        const Rect bounds = terrain.realmBounds(realm);
        centre = Vec2{bounds.x + bounds.w * 0.5, bounds.y + bounds.h * 0.5};
        tile = bounds.w / 214.0;
    }

    Vec2 at(double angleDegrees, double tiles) const {
        return centre + Vec2::fromAngle(angleDegrees * kPi / 180.0, tiles * tile);
    }

    // Walks a mob from `from` at `velocity` for `ticks`, with a player beside
    // it so it is awake; returns where it ended up.
    Vec2 walk(Vec2 from, Vec2 velocity, bool universal, int ticks) {
        const Entity mob = world.create();
        world.add<MobTag>(mob);
        world.add<Transform>(mob, Transform{from, 0.0, realm});
        world.add<Motion>(mob);
        world.add<Body>(mob, Body{40.0, 1.0});
        world.add<Knockback>(mob, Knockback{});
        world.add<Health>(mob, Health{100, 100, 0, 0});
        world.add<Faction>(mob, Faction{Team::Hostiles, false});
        world.add<MobAi>(mob, MobAi{});
        if (universal) world.add<UniversalEvent>(mob, UniversalEvent{mob});
        const Entity player = world.create();
        world.add<PlayerTag>(player);
        world.add<Transform>(player, Transform{from, 0.0, realm});
        world.add<Motion>(player);
        world.add<Body>(player, Body{kPlayerBaseRadius, 1.0});
        world.add<PlayerInput>(player, PlayerInput{});
        world.add<Health>(player, Health{100, 100, 0, 0});
        world.add<Faction>(player, Faction{Team::Players, false});
        double now = 1000.0;
        for (int i = 0; i < ticks; ++i) {
            world.get<Motion>(mob).velocity = velocity;
            world.get<Transform>(player).position = world.get<Transform>(mob).position;
            movement.run(world, terrain, now, net::kTickSeconds);
            now += net::kTickSeconds * 1000.0;
        }
        const Vec2 end = world.get<Transform>(mob).position;
        world.destroy(mob);
        world.destroy(player);
        return end;
    }
};

} // namespace

TEST(universal_encounter_goes_through_hel_pits_cross_and_ring_wall) {
    HelPit hel;
    // Across the "+": from one quarter of the pit, west over its north-south
    // arm into the next quarter.
    const Vec2 quarter = hel.centre + Vec2{10.0 * hel.tile, 10.0 * hel.tile};
    const Vec2 west{-300.0, 0.0};
    const Vec2 universal = hel.walk(quarter, west, true, 400);
    const Vec2 ordinary = hel.walk(quarter, west, false, 400);
    CHECK(universal.x < hel.centre.x - 8.0 * hel.tile);
    CHECK(ordinary.x > hel.centre.x);
    // Out through the pit's ring wall (21.5-28 tiles out, no gate at 20
    // degrees) and on through the Mythic ring's (35-40.5), where an ordinary
    // mob is held at the first.
    const Vec2 inside = hel.at(20.0, 18.0);
    const Vec2 outward = Vec2::fromAngle(20.0 * kPi / 180.0, 300.0);
    const double out = (hel.walk(inside, outward, true, 400) - hel.centre).length() / hel.tile;
    const double held = (hel.walk(inside, outward, false, 400) - hel.centre).length() / hel.tile;
    CHECK(out > 41.0);
    CHECK(held < 22.0);
}

TEST(universal_encounter_goes_through_walls_anywhere_on_hel) {
    // Far from the pit too: from the Mythic ring out through its outer wall
    // (35-40.5 tiles) and the Legendary ring's (48-54.5).
    HelPit hel;
    const Vec2 lane = hel.at(20.0, 31.0);
    const Vec2 outward = Vec2::fromAngle(20.0 * kPi / 180.0, 300.0);
    const double universal = (hel.walk(lane, outward, true, 600) - hel.centre).length() / hel.tile;
    const double ordinary = (hel.walk(lane, outward, false, 600) - hel.centre).length() / hel.tile;
    CHECK(universal > 55.0);
    CHECK(ordinary < 37.0);
}

namespace {

// Does a hostile mob at `mobAt` in Hel take aim at a flower at `playerAt`?
// One movement step first, which is what marks a Universal as phasing.
bool helMobTargets(HelPit& hel, Vec2 mobAt, Vec2 playerAt, bool universal) {
    const auto index = content().mobIndex("hornet");
    CHECK(index != kInvalidIndex);
    const Rarity rarity = universal ? Rarity::Universal : Rarity::Apex;
    const auto stats = universal ? content().universalMobStats(index) : content().mobStats(index, rarity);
    World& world = hel.world;
    const Entity mob = world.create();
    world.add<MobTag>(mob);
    world.add<Transform>(mob, Transform{mobAt, 0.0, hel.realm});
    world.add<Motion>(mob);
    world.add<Body>(mob, Body{stats.radius, stats.mass});
    world.add<Knockback>(mob, Knockback{});
    world.add<Health>(mob, Health{stats.health, stats.health});
    world.add<MobType>(mob, MobType{index, rarity, 1.0, {}});
    world.add<Faction>(mob, Faction{Team::Hostiles, false});
    MobAi brain;
    brain.kind = AiKind::Hostile;
    brain.aggroRange = 4000.0;
    world.add<MobAi>(mob, brain);
    if (universal) world.add<UniversalEvent>(mob, UniversalEvent{mob});
    const Entity player = world.create();
    world.add<PlayerTag>(player);
    world.add<Transform>(player, Transform{playerAt, 0.0, hel.realm});
    world.add<Motion>(player);
    world.add<Body>(player, Body{kPlayerBaseRadius, 1.0});
    world.add<PlayerInput>(player, PlayerInput{});
    world.add<Health>(player, Health{100.0, 100.0});
    world.add<Faction>(player, Faction{Team::Players, false});

    double now = 10000.0;
    hel.movement.run(world, hel.terrain, now, net::kTickSeconds);
    world.get<Transform>(mob).position = mobAt;
    world.get<Transform>(player).position = playerAt;
    SpatialGrid grid;
    MobAiSystem ai{world, 0x41u};
    bool aimed = false;
    for (int i = 0; i < 10 && !aimed; ++i) {
        CommandBuffer commands{world};
        ai.run(world, hel.terrain, grid, {}, now, net::kTickSeconds, commands);
        commands.flush();
        aimed = world.get<MobAi>(mob).target == player;
        world.get<Transform>(mob).position = mobAt;
        now += net::kTickMillis;
    }
    world.destroy(mob);
    world.destroy(player);
    return aimed;
}

} // namespace

TEST(universal_encounter_sees_through_the_hel_walls_it_walks_through) {
    HelPit hel;
    // Either side of the pit's north-south "+" arm: walled off from each other.
    const Vec2 east = hel.centre + Vec2{7.0 * hel.tile, 10.0 * hel.tile};
    const Vec2 west = hel.centre + Vec2{-7.0 * hel.tile, 10.0 * hel.tile};
    CHECK(hel.terrain.segmentBlocked(east, west, hel.realm));
    CHECK(helMobTargets(hel, east, west, true));
    CHECK(!helMobTargets(hel, east, west, false));
    // Through the pit's ring wall to a flower in the Mythic ring: seen.
    CHECK(helMobTargets(hel, hel.at(20.0, 24.0), hel.at(20.0, 32.0), true));
    CHECK(!helMobTargets(hel, hel.at(20.0, 24.0), hel.at(20.0, 32.0), false));
    // And past the Mythic ring's own wall: Hel's walls hide nobody from it.
    CHECK(helMobTargets(hel, hel.at(20.0, 28.0), hel.at(20.0, 43.0), true));
    CHECK(!helMobTargets(hel, hel.at(20.0, 28.0), hel.at(20.0, 43.0), false));
}

TEST(mobs_part_by_rarity_mass_and_a_universal_shoulders_others_aside) {
    // Two mobs laid over each other are pushed apart. Of one tier, they part
    // evenly; a Universal against an apex, the apex gives way.
    loadShippedContent();
    struct Moves { double first; double second; };
    const auto part = [](bool universal) {
        World world;
        Terrain terrain;
        MovementSystem movement;
        const auto index = content().mobIndex("hornet");
        const auto stats = content().mobStats(index, Rarity::Apex);
        const auto spawn = [&](Vec2 at, bool event) {
            const Entity mob = world.create();
            world.add<MobTag>(mob);
            world.add<Transform>(mob, Transform{at, 0.0});
            world.add<Motion>(mob);
            world.add<Body>(mob, Body{stats.radius, stats.mass});
            world.add<Knockback>(mob, Knockback{});
            world.add<Health>(mob, Health{stats.health, stats.health});
            world.add<MobType>(mob, MobType{index, event ? Rarity::Universal : Rarity::Apex, 1.0, {}});
            world.add<Faction>(mob, Faction{Team::Hostiles, false});
            world.add<MobAi>(mob, MobAi{});
            if (event) world.add<UniversalEvent>(mob, UniversalEvent{mob});
            return mob;
        };
        const Vec2 firstAt = kStart;
        const Vec2 secondAt = kStart + Vec2{stats.radius * 0.5, 0.0};
        const Entity a = spawn(firstAt, universal);
        const Entity b = spawn(secondAt, false);
        const Entity player = world.create();
        world.add<PlayerTag>(player);
        world.add<Transform>(player, Transform{kStart + Vec2{0.0, 300.0}, 0.0});
        world.add<Motion>(player);
        world.add<Body>(player, Body{kPlayerBaseRadius, 1.0});
        world.add<PlayerInput>(player, PlayerInput{});
        world.add<Health>(player, Health{100.0, 100.0});
        world.add<Faction>(player, Faction{Team::Players, false});
        double now = 10000.0;
        for (int i = 0; i < 3; ++i) {
            movement.run(world, terrain, now, net::kTickSeconds);
            now += net::kTickMillis;
        }
        return Moves{distance(world.get<Transform>(a).position, firstAt),
                     distance(world.get<Transform>(b).position, secondAt)};
    };
    const Moves even = part(false);
    CHECK(even.first > 1.0);
    CHECK_NEAR(even.first, even.second, 1e-6);
    const Moves shove = part(true);
    CHECK(shove.second > 1.0);
    // Universal 20 against apex 14: each moves in inverse proportion, 14 : 20.
    CHECK(shove.first < shove.second * 0.8);
    CHECK_NEAR(shove.first / shove.second, rarityMass(Rarity::Apex) / rarityMass(Rarity::Universal), 0.05);
    CHECK(rarityMass(Rarity::Universal) > rarityMass(Rarity::Apex));
    for (int tier = 1; tier < kLadderRarityCount; ++tier) {
        CHECK(rarityMass(static_cast<Rarity>(tier)) > rarityMass(static_cast<Rarity>(tier - 1)));
    }
}
