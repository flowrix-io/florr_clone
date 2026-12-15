#include "test.h"

#include "fixture_content.h"
#include "server/systems/mob_ai.h"
#include "server/systems/movement.h"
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
