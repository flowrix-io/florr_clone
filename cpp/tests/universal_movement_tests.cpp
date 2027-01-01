// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"
#include "server/universal_dash.h"

#include "fixture_content.h"
#include "server/systems/mob_ai.h"
#include "server/systems/movement.h"
#include "server/systems/spawning.h"
#include "shared/ecs/components/universal.h"
#include "shared/game/map_elements.h"
#include "shared/game/universal_phase.h"
#include "test_data.h"

using namespace flix;

namespace {

constexpr Vec2 kStart{20000.0, 30000.0};

// Load the shipped game data for the test.
// Time O(T), space O(S) (including loadContent() and dataDir()).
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

    // Initialize the movement fixture.
    // Time O(bytes), space O(bytes).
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
        if (encounter) {
            world.add<UniversalEvent>(mob, UniversalEvent{mob});
            if (rarity == Rarity::Universal) world.add<UniversalBoss>(mob);
        }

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

    // Get the think.
    // Time O(T), space O(S) (including run() and flush()).
    double think() {
        CommandBuffer commands{world};
        ai.run(world, terrain, grid, {}, now, net::kTickSeconds, commands);
        commands.flush();
        if (target != NULL_ENTITY) CHECK_EQ(world.get<MobAi>(mob).target, target);
        now += net::kTickMillis;
        return world.get<Motion>(mob).velocity.length();
    }

    // Move the movement fixture.
    // Time O(T), space O(S) (including run()).
    double move() {
        const Vec2 before = world.get<Transform>(mob).position;
        MovementSystem movement;
        movement.run(world, terrain, now, net::kTickSeconds);
        return distance(before, world.get<Transform>(mob).position);
    }
};

} // namespace

// Check that universal movement scales chases overrides weaves and fixed jumps.
// Time O(bytes + T), space O(S).
TEST(universal_movement_scales_chases_overrides_weaves_and_fixed_jumps) {
    loadShippedContent();
    for (const char* id : {"bee", "hornet", "wasp", "ladybug", "crab",
                           "evil_centipede", "digger", "shell", "lurker"}) {
        MovementFixture apex{id, Rarity::Apex, false, true};
        MovementFixture universal{id, Rarity::Universal, true, true};
        const double ordinary = apex.think();
        if (!(ordinary > 0.0)) std::printf("    (%s did not begin pursuing)\n", id);
        CHECK(ordinary > 0.0);
        CHECK_NEAR(universal.think(), ordinary * 5.0, 1e-8);
        CHECK_NEAR(universal.move(), apex.move() * 5.0, 1e-8);
    }
}

// Check that universal movement scales idle hops cruises crawls and roaming.
// Time O(ticks + T), space O(S).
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
            CHECK_NEAR(universal.think(), ordinary * 5.0, 1e-8);
        }
        CHECK(peak > 0.0);
    }
}

// Check that universal movement scales disguises without boosting NPCs or helpers.
// Time O(T), space O(S) (including loadShippedContent() and think()).
TEST(universal_movement_scales_disguises_without_boosting_npcs_or_helpers) {
    loadShippedContent();
    MovementFixture apex{"lurker", Rarity::Apex, false, true, true};
    MovementFixture universal{"lurker", Rarity::Universal, true, true, true};
    MovementFixture ordinaryUniversal{"lurker", Rarity::Universal, false, true, true};
    MovementFixture helper{"lurker", Rarity::Apex, true, true, true};
    const double ordinary = apex.think();
    CHECK(ordinary > 0.0);
    CHECK_NEAR(universal.think(), ordinary * 5.0, 1e-8);
    CHECK_NEAR(ordinaryUniversal.think(), ordinary, 1e-8);
    CHECK_NEAR(helper.think(), ordinary, 1e-8);

    // The event shares the same config/tier cache row with Apex. Removing
    // its marker immediately restores ordinary movement in that same AI.
    universal.world.remove<UniversalEvent>(universal.mob);
    apex.world.get<Motion>(apex.mob).velocity = {};
    universal.world.get<Motion>(universal.mob).velocity = {};
    CHECK_NEAR(universal.think(), apex.think(), 1e-8);
}

// Check that universal phase movement uses apex relative pace without rewriting the cached drive.
// Time O(archetypes + T), space O(S).
TEST(universal_phase_movement_uses_apex_relative_pace_without_rewriting_the_cached_drive) {
    loadShippedContent();
    for (const char* species : {"bee", "ladybug", "digger"}) {
        for (std::uint8_t phase : {2, 3, 4}) {
            MovementFixture apex{species, Rarity::Apex, false, true};
            MovementFixture universal{species, Rarity::Universal, true, true};
            universal.world.get<UniversalBoss>(universal.mob).phase = phase;
            const double speed = apex.think();
            CHECK(speed > 0.0);
            CHECK_NEAR(universal.think(), speed * universalPhaseStats(phase).speedScale, 1e-8);
            CHECK_NEAR(universal.move(), apex.move() * universalPhaseStats(phase).speedScale, 1e-8);
            CHECK_EQ(Query<Projectile>{universal.world}.count(), std::size_t(0));
        }
    }
}

// Check that universal phase volley damage cadence and spin use launch phase.
// Time O(shots + T), space O(shots + S).
TEST(universal_phase_volley_damage_cadence_and_spin_use_launch_phase) {
    test::FixtureContent fixture{testsupport::tempDir("flix-universal-phase-volley"), R"({
      "shooter":{"size":1,"health":100,"damage":10,"speed":1,
        "ai_type":"hostile","cooldown":2000,"projectile":{
          "petalType":"basic","count":1,"speed":300,"distance":10000}}
    })", R"({"basic":{"size":1,"health":10,"damage":5,"cooldown":1000}})"};
    CHECK(fixture.loaded());
    if (!fixture.loaded()) return;
    for (std::uint8_t phase : {1, 2, 3, 4}) {
        MovementFixture shooter{"shooter", Rarity::Universal, true, true};
        auto& boss = shooter.world.get<UniversalBoss>(shooter.mob);
        boss.phase = phase;
        boss.phaseStartedAtMillis = shooter.now - 250.0;
        const double firstAt = shooter.now;
        shooter.think();
        // The body and its ordinary volley face the target.
        CHECK_NEAR(shooter.world.get<Transform>(shooter.mob).angle, 0.0, 1e-8);
        Query<Projectile, UniversalAttack, Transform> shots{shooter.world};
        int count = 0;
        // Count matching shots.
        // Callback time O(bytes), space O(bytes).
        shots.each([&](Entity, Projectile& shot, UniversalAttack& attack, Transform& at) {
            ++count;
            CHECK_EQ(attack.root, shooter.mob);
            CHECK_EQ(attack.phase, phase);
            CHECK_NEAR(shot.damage, content().petalStats(content().petalIndex("basic"), Rarity::Apex).damage *
                       universalPhaseStats(phase).projectileDamageScale, 1e-8);
            CHECK_NEAR(at.angle, 0.0, 1e-8);
        });
        CHECK_EQ(count, 1);
        // Use the authored Apex cadence at every health level.
        const double interval = 2000.0;
        shooter.now = firstAt + interval - 1;
        shooter.think();
        std::vector<Entity> before;
        shots.collect(before);
        CHECK_EQ(before.size(), std::size_t(1));
        // Just beyond the exact reload boundary.
        shooter.now = firstAt + interval + 1e-6;
        shooter.think();
        std::vector<Entity> after;
        shots.collect(after);
        CHECK_EQ(after.size(), std::size_t(2));
    }
}

// Check that universal phase ring reload uses the phase reached before deferred spawn.
// Time O(T), space O(S) (including tempDir() and tickPetalRings()).
TEST(universal_phase_ring_reload_uses_the_phase_reached_before_deferred_spawn) {
    test::FixtureContent fixture{testsupport::tempDir("flix-universal-phase-ring"), R"({
      "flower":{"size":1,"health":100,"damage":10,"speed":1,
        "petal_ring":{"petalType":"basic","count":1,"combatOrbit":true}}
    })", R"({"basic":{"size":1,"health":10,"damage":5,"cooldown":1000}})"};
    CHECK(fixture.loaded());
    if (!fixture.loaded()) return;
    MovementFixture flower{"flower", Rarity::Universal, true};
    flower.world.get<UniversalBoss>(flower.mob).phase = 2;
    MobPetalRing ring;
    ring.seats = {NULL_ENTITY};
    ring.reloadAtMillis = {0};
    ring.orbit = 20;
    ring.seedRadius = 5;
    ring.orbiting = true;
    flower.world.add<MobPetalRing>(flower.mob, ring);
    CommandBuffer commands{flower.world};
    flower.ai.tickPetalRings(flower.world, commands, flower.now);
    // World combat happens after ring AI and before this buffer flush.
    flower.world.get<UniversalBoss>(flower.mob).phase = 3;
    commands.flush();
    const Entity seed = flower.world.get<MobPetalRing>(flower.mob).seats[0];
    CHECK(seed != NULL_ENTITY);
    if (seed == NULL_ENTITY) return;
    CHECK_EQ(flower.world.get<UniversalAttack>(seed).phase, 3);
    CHECK_NEAR(flower.world.get<ContactDamage>(seed).amount,
               content().mobStats(content().mobIndex("flower"), Rarity::Apex).damage * 5.0, 1e-8);
}

// Check that universal phase dropped projectiles use apex damage and phase drop interval.
// Time O(entities + shots + T), space O(shots + S).
TEST(universal_phase_dropped_projectiles_use_apex_damage_and_phase_drop_interval) {
    test::FixtureContent fixture{testsupport::tempDir("flix-universal-phase-drop"), R"({
      "dropper":{"size":1,"health":100,"damage":10,"speed":1,"ai_type":"passive",
        "dropProjectile":{"petalType":"basic","intervalMs":2000,"lifetimeMs":10000}}
    })", R"({"basic":{"size":1,"health":10,"damage":5,"cooldown":1000}})"};
    CHECK(fixture.loaded());
    if (!fixture.loaded()) return;
    for (std::uint8_t phase : {2, 3, 4}) {
        MovementFixture apex{"dropper", Rarity::Apex, false};
        MovementFixture universal{"dropper", Rarity::Universal, true};
        universal.world.get<UniversalBoss>(universal.mob).phase = phase;
        const double firstAt = universal.now;
        apex.think();
        universal.think();
        Query<Projectile> apexShots{apex.world};
        Query<Projectile, UniversalAttack> eventShots{universal.world};
        std::vector<Entity> baseline;
        apexShots.collect(baseline);
        CHECK_EQ(baseline.size(), std::size_t(1));
        if (baseline.empty()) continue;
        const double apexDamage = apex.world.get<Projectile>(baseline[0]).damage;
        CHECK(!apex.world.has<UniversalAttack>(baseline[0]));
        int checked = 0;
        // Check each event shot against the expected state.
        // Callback time O(1), space O(1).
        eventShots.each([&](Entity shotEntity, Projectile& shot, UniversalAttack& attack) {
            ++checked;
            CHECK_EQ(attack.root, universal.mob);
            CHECK_EQ(attack.phase, phase);
            CHECK_NEAR(shot.damage, apexDamage * 5.0, 1e-8);
            CHECK_NEAR(universal.world.get<Motion>(shotEntity).velocity.length(), 0.0, 1e-12);
            CHECK_NEAR(universal.world.get<Lifetime>(shotEntity).remainingSeconds, 10.0, 1e-12);
        });
        CHECK_EQ(checked, 1);
        const double interval = 2000.0;
        universal.now = firstAt + interval - 1;
        universal.think();
        std::vector<Entity> before;
        eventShots.collect(before);
        CHECK_EQ(before.size(), std::size_t(1));
        universal.now = firstAt + interval;
        apex.now = universal.now;
        universal.think();
        apex.think();
        std::vector<Entity> after;
        eventShots.collect(after);
        apexShots.collect(baseline);
        CHECK_EQ(after.size(), std::size_t(2));
        CHECK_EQ(baseline.size(), std::size_t(2));
        // An already dropped attack does not change when the boss advances.
        universal.world.get<UniversalBoss>(universal.mob).phase = 4;
        for (const Entity shot : after) {
            CHECK_EQ(universal.world.get<UniversalAttack>(shot).phase, phase);
            CHECK_NEAR(universal.world.get<Projectile>(shot).damage,
                       apexDamage * 5.0, 1e-8);
        }
    }
}

// Check that universal phase fired ring petals use projectile scale and faster shedding.
// Time O(n + T), space O(items + shots + S).
TEST(universal_phase_fired_ring_petals_use_projectile_scale_and_faster_shedding) {
    test::FixtureContent fixture{testsupport::tempDir("flix-universal-phase-shed"), R"({
      "flower":{"size":1,"health":100,"damage":10,"speed":1,"petal_ring":{
        "petalType":"basic","count":20,"spin":false,"shootOnHit":true,
        "shotSpeed":300,"shotDistance":1000}}
    })", R"({"basic":{"size":1,"health":10,"damage":5,"cooldown":1000}})"};
    CHECK(fixture.loaded());
    if (!fixture.loaded()) return;
    const auto index = content().mobIndex("flower");
    const auto apexStats = content().mobStats(index, Rarity::Apex);
    const auto& spec = content().mob(index).petalRing;
    // Fit the ring.
    // Callback time O(T), space O(S) (including spawnMobRingSeeds()).
    const auto fitRing = [&](MovementFixture& flower, Rarity rarity, double bodyScale) {
        MobPetalRing ring;
        ring.seats.resize(20, NULL_ENTITY);
        ring.pending = 20;
        ring.orbit = 30;
        ring.seedRadius = 5;
        flower.world.add<MobPetalRing>(flower.mob, ring);
        spawnMobRingSeeds(flower.world, content(), flower.mob, spec,
                          apexStats.damage * bodyScale, apexStats.mass, rarity, {});
    };
    for (std::uint8_t phase : {2, 3, 4}) {
        MovementFixture apex{"flower", Rarity::Apex, false};
        MovementFixture universal{"flower", Rarity::Universal, true};
        universal.world.get<UniversalBoss>(universal.mob).phase = phase;
        fitRing(apex, Rarity::Apex, 1.0);
        fitRing(universal, Rarity::Universal, 5.0);
        const auto seats = universal.world.get<MobPetalRing>(universal.mob).seats;
        for (const Entity seat : seats) {
            CHECK_NEAR(universal.world.get<ContactDamage>(seat).amount,
                       apexStats.damage * (5.0), 1e-8);
        }
        CommandBuffer ordinaryCommands{apex.world};
        CommandBuffer eventCommands{universal.world};
        apex.ai.tickPetalRings(apex.world, ordinaryCommands, apex.now);
        universal.ai.tickPetalRings(universal.world, eventCommands, universal.now);
        ordinaryCommands.flush();
        eventCommands.flush();
        Query<Projectile> apexShots{apex.world};
        Query<Projectile, UniversalAttack> eventShots{universal.world};
        std::vector<Entity> baseline;
        std::vector<Entity> fired;
        apexShots.collect(baseline);
        eventShots.collect(fired);
        CHECK_EQ(baseline.size(), std::size_t(1));
        CHECK_EQ(fired.size(), std::size_t(1));
        if (baseline.empty()) continue;
        const double apexShotDamage = apex.world.get<Projectile>(baseline[0]).damage;
        CHECK(!apex.world.has<UniversalAttack>(baseline[0]));
        for (const Entity shot : fired) {
            CHECK_EQ(universal.world.get<UniversalAttack>(shot).root, universal.mob);
            CHECK_EQ(universal.world.get<UniversalAttack>(shot).phase, phase);
            CHECK_NEAR(universal.world.get<Projectile>(shot).damage,
                       apexShotDamage * 5.0, 1e-8);
        }
        CHECK_EQ(universal.world.get<MobPetalRing>(universal.mob).pending, 19);
    }
}

// Check that universal movement keeps the boost when a stated cruise hits the player speed cap.
// Time O(ticks + T), space O(S).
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
        CHECK_NEAR(universal.think(), ordinary * 5.0, 1e-8);
    }
    CHECK_NEAR(peak, kMaxWanderSpeed, 1e-8);
}

namespace {

// Hel on the shipped map: a mob walked out through the pit's ring wall and
// the rings beyond, as a Universal encounter or as an ordinary mob.
struct HelPit {
    World world;
    Terrain terrain;
    WorldMaps maps;
    MovementSystem movement;
    Realm realm = Realm::Overworld;
    Vec2 centre{};
    double tile = 0.0;

    // Initialize the Hel pit.
    // Time O(maps + T), space O(S).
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

    // Look up an entry by index.
    // Time O(1), space O(1).
    Vec2 at(double angleDegrees, double tiles) const {
        return centre + Vec2::fromAngle(angleDegrees * kPi / 180.0, tiles * tile);
    }

    // Walks a mob from `from` at `velocity` for `ticks`, with a player beside
    // it so it is awake; returns where it ended up.
    // Get the walk.
    // Time O(ticks + T), space O(S) (including run()).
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

// Check that universal encounter phases walls without a Hel map registry.
// Time O(T), space O(S) (including HelPit() and walk()).
TEST(universal_encounter_phases_walls_without_a_hel_map_registry) {
    HelPit hel;
    hel.movement.worldMaps = nullptr;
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

// Check that universal encounter goes through walls anywhere on Hel.
// Time O(T), space O(S) (including HelPit() and walk()).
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
// Check the Hel mob targets.
// Time O(T), space O(S) (including mobIndex() and run()).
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

// Check that universal encounter sees through the Hel walls it walks through.
// Time O(T), space O(S) (including segmentBlocked() and helMobTargets()).
TEST(universal_encounter_sees_through_the_hel_walls_it_walks_through) {
    HelPit hel;
    // From the pit to a flower behind its ring wall: walled off from each other.
    const Vec2 pit = hel.at(20.0, 18.0);
    const Vec2 mythic = hel.at(20.0, 31.0);
    CHECK(hel.terrain.segmentBlocked(pit, mythic, hel.realm));
    CHECK(helMobTargets(hel, pit, mythic, true));
    CHECK(!helMobTargets(hel, pit, mythic, false));
    // Through the pit's ring wall to a flower in the Mythic ring: seen.
    CHECK(helMobTargets(hel, hel.at(20.0, 24.0), hel.at(20.0, 32.0), true));
    CHECK(!helMobTargets(hel, hel.at(20.0, 24.0), hel.at(20.0, 32.0), false));
    // And past the Mythic ring's own wall: Hel's walls hide nobody from it.
    CHECK(helMobTargets(hel, hel.at(20.0, 28.0), hel.at(20.0, 43.0), true));
    CHECK(!helMobTargets(hel, hel.at(20.0, 28.0), hel.at(20.0, 43.0), false));
}

// Check that mobs part by rarity mass and a universal shoulders others aside.
// Time O(T), space O(S) (including loadShippedContent()).
TEST(mobs_part_by_rarity_mass_and_a_universal_shoulders_others_aside) {
    // Two mobs laid over each other are pushed apart. Of one tier, they part
    // evenly; a Universal against an apex, the apex gives way.
    loadShippedContent();
    struct Moves { double first; double second; };
    // Get the part.
    // Callback time O(T), space O(S) (including mobIndex() and run()).
    const auto part = [](bool universal) {
        World world;
        Terrain terrain;
        MovementSystem movement;
        const auto index = content().mobIndex("hornet");
        const auto stats = content().mobStats(index, Rarity::Apex);
        // Spawn the requested entity.
        // Callback time O(1), space O(1).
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


// Check that universal apex offspring cannot target shovel players in any phase.
// Time O(T), space O(S) (including loadShippedContent() and think()).
TEST(universal_apex_offspring_cannot_target_shovel_players_in_any_phase) {
    loadShippedContent();
    for (std::uint8_t phase : {3, 4}) {
        MovementFixture f{"hornet", Rarity::Apex, false, true};
        const Entity player = f.target;
        f.target = NULL_ENTITY;
        f.world.get<Transform>(player).position = kStart + Vec2{500, 0};
        f.world.ensure<Afflictions>(player).burrowed = true;
        f.world.get<MobAi>(f.mob).target = NULL_ENTITY;
        const Entity root = f.world.create();
        f.world.add<Health>(root, Health{100, 100});
        UniversalBoss boss; boss.phase = phase; boss.helpers.push_back(f.mob);
        f.world.add<UniversalBoss>(root, boss);
        f.world.add<UniversalEvent>(f.mob, UniversalEvent{root});
        for (int tick = 0; tick < 3; ++tick) {
            f.think();
            CHECK_EQ(f.world.get<MobAi>(f.mob).target, NULL_ENTITY);
        }
    }
}

// Check that universal dash locks nearest living target and respects shovel and realms.
// Time O(T), space O(S) (including loadShippedContent() and runUniversalDashes()).
TEST(universal_dash_locks_nearest_living_target_and_respects_shovel_and_realms) {
    loadShippedContent();
    MovementFixture f{"bee",Rarity::Universal,true,true};
    World& w=f.world; Rng rng{123};
    const Vec2 origin=w.get<Transform>(f.mob).position;
    w.get<Transform>(f.target).position=origin+Vec2{200,0};
    // Look up the player.
    // Callback time O(1), space O(1).
    const auto player=[&](Vec2 delta,Realm realm,bool burrowed,bool dead){
        Entity p=w.create();w.add<PlayerTag>(p);w.add<Transform>(p,Transform{origin+delta,0,realm});
        w.add<Health>(p,Health{dead?0.0:100.0,100});
        if(dead)w.add<Dead>(p);
        Afflictions a;a.burrowed=burrowed;w.add<Afflictions>(p,a);return p;
    };
    player({0,5},Realm::Overworld,false,true);
    player({0,10},Realm::Maze,false,false);
    const Entity hidden=player({0,20},Realm::Overworld,true,false);
    player({0,300},Realm::Overworld,false,false);
    runUniversalDashes(w,content(),1000,rng);
    const double due=w.get<UniversalDash>(f.mob).nextAtMillis;
    CHECK(due>=9000&&due<=13000);
    runUniversalDashes(w,content(),due,rng);
    const Vec2 velocity=w.get<Motion>(f.mob).velocity;
    CHECK(velocity.x>0);CHECK_NEAR(velocity.y,0,1e-9);
    w.get<Transform>(f.target).position=origin+Vec2{0,100};
    runUniversalDashes(w,content(),due+300,rng);
    CHECK_NEAR(w.get<Motion>(f.mob).velocity.x,velocity.x,1e-9);
    w.get<Motion>(f.mob).velocity={1,2};
    runUniversalDashes(w,content(),due+651,rng);
    CHECK_NEAR(w.get<Motion>(f.mob).velocity.x,1,1e-9);
    w.get<Afflictions>(hidden).burrowed=false;
    const double next=w.get<UniversalDash>(f.mob).nextAtMillis;
    runUniversalDashes(w,content(),next,rng);
    CHECK_NEAR(w.get<Motion>(f.mob).velocity.x,0,1e-9);
    CHECK(w.get<Motion>(f.mob).velocity.y>0);
    MovementFixture ordinary{"bee",Rarity::Apex,false,true};
    runUniversalDashes(ordinary.world,content(),1000,rng);
    CHECK(!ordinary.world.has<UniversalDash>(ordinary.mob));
}

TEST(universal_queen_moves_at_ten_times_apex_speed_without_changing_ordinary_queens) {
    loadShippedContent();
    const auto index = content().mobIndex("queen_ant");
    const auto normal = content().mobStats(index, Rarity::Apex);
    const auto event = content().universalMobStats(index);
    CHECK_NEAR(event.speed, normal.speed * 10.0, 1e-8);
    CHECK_NEAR(event.chaseSpeed, normal.chaseSpeed * 10.0, 1e-8);
    MovementFixture apex{"queen_ant", Rarity::Apex, false, true};
    MovementFixture queen{"queen_ant", Rarity::Universal, true, true};
    const double speed = apex.think();
    CHECK(speed > 0.0);
    CHECK_NEAR(queen.think(), speed * 10.0, 1e-8);
    CHECK_NEAR(queen.move(), apex.move() * 10.0, 1e-8);
    // Full-speed movement must also survive the physics displacement limit.
    apex.world.get<Motion>(apex.mob).velocity = {normal.chaseSpeed, 0};
    queen.world.get<Motion>(queen.mob).velocity = {event.chaseSpeed, 0};
    CHECK_NEAR(queen.move(), apex.move() * 10.0, 1e-8);
    queen.world.remove<UniversalEvent>(queen.mob);
    apex.world.get<Motion>(apex.mob).velocity = {};
    queen.world.get<Motion>(queen.mob).velocity = {};
    CHECK_NEAR(queen.think(), apex.think(), 1e-8);
}
