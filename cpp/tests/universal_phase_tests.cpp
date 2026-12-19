#include "test.h"
#include "server_harness.h"
#include "server/systems/spawning.h"
#include "server/universal_helpers.h"
#include "server/game_server_internal.h"
#include "shared/game/universal_phase.h"

#include <algorithm>
#include <limits>
#include <set>

using namespace flix;
using namespace flix::testsupport;

namespace {
Entity phaseRoot(World& world, const char* species = "bee", double born = 1000.0) {
    const Entity root = world.create();
    world.add<MobTag>(root);
    world.add<MobType>(root, MobType{content().mobIndex(species), Rarity::Universal});
    world.add<Transform>(root, Transform{{30000, 30000}, 0, Realm::Overworld});
    world.add<Body>(root, Body{10, 100});
    world.add<Health>(root, Health{100, 100});
    world.add<ContactDamage>(root, ContactDamage{20, kMobHitIntervalMillis});
    world.add<UniversalEvent>(root, UniversalEvent{root});
    UniversalBoss boss;
    boss.spawnedAtMillis = born;
    boss.phaseStartedAtMillis = born;
    world.add<UniversalBoss>(root, boss);
    return root;
}

std::vector<std::uint8_t> phaseCaptions(const GameServer& server) {
    std::vector<std::uint8_t> phases;
    for (const auto& event : GameServerPeer::universalEvents(server).events()) {
        if (event.kind == net::EventKind::UniversalPhase) phases.push_back(event.flag);
    }
    return phases;
}

std::string helperRingData(const std::string& name) {
    // Open ground fixes the geometry independently of the shipped maps' walls.
    return stageDataDir(name, {{"ring", fixtureMap(128, 128,
        fixtureDoor("ring", "Ring", 16000, 16000, 256, 256), {})}});
}

Entity fullSizePhaseRoot(World& world, const char* species) {
    const Entity root = phaseRoot(world, species);
    world.get<Body>(root).radius = content().mobStats(content().mobIndex(species), Rarity::Apex).radius;
    world.get<Transform>(root).position = {16384, 16384};
    return root;
}

void checkSpawnedRing(World& world, Entity root, const std::vector<Entity>& helpers) {
    const Vec2 centre = world.get<Transform>(root).position;
    const double bossRadius = world.get<Body>(root).radius;
    CHECK(helpers.size() >= 6);
    if (helpers.size() < 6) return;
    std::vector<double> angles;
    double firstRadius = -1;
    for (std::size_t i = 0; i < helpers.size(); ++i) {
        const auto& at = world.get<Transform>(helpers[i]);
        const double bodyRadius = world.get<Body>(helpers[i]).radius;
        const Vec2 offset = at.position - centre;
        const double radius = offset.length();
        if (firstRadius < 0) firstRadius = radius;
        CHECK_NEAR(radius, firstRadius, 1e-7);
        CHECK(radius > bossRadius + bodyRadius);
        double angle = std::atan2(offset.y, offset.x);
        if (angle < 0) angle += kTau;
        angles.push_back(angle);
        const Entity next = helpers[(i + 1) % helpers.size()];
        const double gap = distance(at.position, world.get<Transform>(next).position) -
                           bodyRadius - world.get<Body>(next).radius;
        CHECK(gap >= 0);
        CHECK(gap < 0.25 * bodyRadius);
    }
    std::sort(angles.begin(), angles.end());
    for (std::size_t i = 0; i < angles.size(); ++i) {
        const double next = i + 1 < angles.size() ? angles[i + 1] : angles[0] + kTau;
        CHECK_NEAR(next - angles[i], kTau / angles.size(), 1e-10);
    }
}
}

TEST(universal_phase_crossings_preserve_health_and_do_not_reverse_on_healing) {
    Harness h("universal-phase-boundaries", {}, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    World& world = h.server.world();
    const Entity root = phaseRoot(world);
    GameServerPeer::universalPhases(h.server, 1000);
    CHECK_EQ(world.get<UniversalBoss>(root).phase, 1);
    world.get<Health>(root).current = 90;
    GameServerPeer::universalPhases(h.server, 2000);
    CHECK_EQ(world.get<UniversalBoss>(root).phase, 2);
    CHECK_NEAR(world.get<Body>(root).radius, 25, 1e-12);
    CHECK_NEAR(world.get<Body>(root).mass, 625, 1e-12);
    CHECK_NEAR(world.get<ContactDamage>(root).amount, 40, 1e-12);
    world.get<Health>(root).current = 60;
    GameServerPeer::universalPhases(h.server, 3000);
    CHECK_EQ(world.get<UniversalBoss>(root).phase, 3);
    CHECK_NEAR(world.get<Body>(root).radius, 50, 1e-12);
    CHECK_NEAR(world.get<ContactDamage>(root).amount, 100, 1e-12);
    CHECK_NEAR(world.get<UniversalBoss>(root).domainWaveRadius, 100, 1e-12);
    world.get<Health>(root).current = 50;
    GameServerPeer::universalPhases(h.server, 4000);
    CHECK_EQ(world.get<UniversalBoss>(root).phase, 4);
    CHECK_NEAR(world.get<Body>(root).radius, 70, 1e-12);
    CHECK_NEAR(world.get<Health>(root).max, 100, 1e-12);
    world.get<Health>(root).current = 100;
    GameServerPeer::universalPhases(h.server, 5000);
    GameServerPeer::universalPhases(h.server, 5000);
    CHECK_EQ(world.get<UniversalBoss>(root).phase, 4);
    CHECK_NEAR(world.get<UniversalBoss>(root).phaseStartedAtMillis, 4000, 1e-12);
    CHECK_NEAR(world.get<Body>(root).radius, 70, 1e-12);
    CHECK(phaseCaptions(h.server) == std::vector<std::uint8_t>({1, 2, 3, 4}));
}

TEST(universal_phase_large_hit_visits_each_boundary_and_keeps_phase_three_wave_size) {
    Harness h("universal-phase-skip", {}, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    World& world = h.server.world();
    const Entity root = phaseRoot(world);
    world.get<Health>(root).current = 45;
    GameServerPeer::universalPhases(h.server, 2000);
    CHECK(phaseCaptions(h.server) == std::vector<std::uint8_t>({1, 2, 3, 4}));
    CHECK(world.get<UniversalBoss>(root).domainWavePending);
    CHECK_NEAR(world.get<UniversalBoss>(root).domainWaveRadius, 100, 1e-12);
    CHECK_NEAR(world.get<Body>(root).radius, 70, 1e-12);
    CHECK_NEAR(world.get<Health>(root).current, 45, 1e-12);
}

TEST(universal_phase_helper_ring_refills_individual_losses_and_expands_in_phase_four) {
    const auto dir = helperRingData("universal-helper-ring");
    CHECK(!dir.empty());
    Harness h("universal-phase-helpers", {}, dir, 0);
    CHECK(h.ready);
    if (!h.ready) return;
    World& world = h.server.world();
    // Lurker's authored minimum is Apex: the dedicated helper path must
    // still make Apex Lurkers without weakening ordinary spawn rules.
    const Entity root = fullSizePhaseRoot(world, "lurker");
    world.get<Health>(root).current = 60;
    GameServerPeer::universalPhases(h.server, 2000);
    const auto original = world.get<UniversalBoss>(root).helpers;
    std::set<Entity> distinct(original.begin(), original.end());
    CHECK_EQ(distinct.size(), std::size_t(18));
    CHECK(distinct.count(NULL_ENTITY) == 0);
    CHECK(world.get<UniversalBoss>(root).helperCohort == original);
    if (original.size() != 18) return;
    checkSpawnedRing(world, root, original);
    for (const Entity helper : original) {
        CHECK(world.isAlive(helper));
        if (!world.isAlive(helper)) continue;
        CHECK_EQ(world.get<MobType>(helper).configIndex, content().mobIndex("lurker"));
        CHECK_EQ(world.get<MobType>(helper).rarity, Rarity::Apex);
        CHECK_EQ(world.get<UniversalEvent>(helper).root, root);
        CHECK(!world.has<UniversalBoss>(helper));
        CHECK_NEAR(world.get<Health>(helper).max,
                   content().mobStats(content().mobIndex("lurker"), Rarity::Apex).health, 1e-6);
    }
    // The ambient biome census must not cull encounter helpers down
    // to its one ordinary Apex boss or make them occupy that boss clock.
    CommandBuffer commands{world};
    Rng rng{19};
    auto& spawning = GameServerPeer::spawning(h.server);
    spawning.run(world, h.server.terrain(), content(), {}, rng, 2500, 0, commands);
    commands.flush();
    for (const Entity helper : original) CHECK(world.isAlive(helper));
    for (const auto& clock : spawning.bossClocks()) CHECK(!clock.eternalStanding);
    const double survivorHealth = world.get<Health>(original[2]).max * .5;
    world.get<Health>(original[2]).current = survivorHealth;
    world.add<Dead>(original[0]);
    world.destroy(original[1]);
    GameServerPeer::universalPhases(h.server, 3000);
    const auto refilled = world.get<UniversalBoss>(root).helpers;
    CHECK_EQ(refilled.size(), original.size());
    CHECK(refilled[0] != original[0]); CHECK(refilled[1] != original[1]);
    for (std::size_t i = 2; i < original.size(); ++i) CHECK_EQ(refilled[i], original[i]);
    CHECK_NEAR(world.get<Health>(original[2]).current, survivorHealth, 1e-6);
    checkSpawnedRing(world, root, refilled);
    // Phase 4 expands the ring while retaining every surviving guardian.
    world.get<Health>(root).current = 50;
    GameServerPeer::universalPhases(h.server, 4000);
    const auto replaced = world.get<UniversalBoss>(root).helpers;
    CHECK_EQ(replaced.size(), std::size_t(24));
    for (std::size_t i = 0; i < refilled.size(); ++i) CHECK_EQ(replaced[i], refilled[i]);
    checkSpawnedRing(world, root, replaced);
    GameServerPeer::universalPhases(h.server, 4000);
    CHECK(world.get<UniversalBoss>(root).helpers == replaced);
    int living = 0;
    Query<UniversalEvent, MobType> members{world};
    members.each([&](Entity e, UniversalEvent& event, MobType& type) {
        if (event.root == root && e != root && !world.has<Dead>(e) && type.rarity == Rarity::Apex) ++living;
    });
    CHECK_EQ(living, 24);
}

TEST(universal_phase_helper_replacement_retires_surviving_old_segments_without_loot) {
    const auto dir = helperRingData("universal-helper-chains");
    CHECK(!dir.empty());
    Harness h("universal-phase-helper-chains", {}, dir, 0);
    CHECK(h.ready);
    if (!h.ready) return;
    World& world = h.server.world();
    const Entity root = fullSizePhaseRoot(world, "centipede");
    world.get<Health>(root).current = 60;
    GameServerPeer::universalPhases(h.server, 2000);
    const auto helpers = world.get<UniversalBoss>(root).helpers;
    const auto cohort = world.get<UniversalBoss>(root).helperCohort;
    CHECK_EQ(helpers.size(), std::size_t(18));
    CHECK(cohort.size() > helpers.size());
    if (helpers.empty() || cohort.size() <= helpers.size()) return;
    // Keep just one body segment alive after every helper head has died.
    const Entity survivor = cohort.back();
    CHECK(world.has<BodySegment>(survivor));
    CHECK(!world.get<BodySegment>(survivor).head);
    for (const Entity member : cohort) {
        if (member != survivor) world.add<Dead>(member);
    }
    GameServerPeer::universalPhases(h.server, 3000);
    CHECK(!world.isAlive(survivor));
    CHECK_EQ(Query<DropTag>{world}.count(), std::size_t(0));
    // A separate innate offspring has the same encounter marker, but does
    // not belong to this cohort and must not prevent its next formation.
    const Entity other = world.create();
    world.add<MobTag>(other);
    world.add<MobType>(other, MobType{content().mobIndex("bee"), Rarity::Ultra});
    world.add<Health>(other, Health{100, 100});
    world.add<UniversalEvent>(other, UniversalEvent{root});
    GameServerPeer::universalPhases(h.server, 4000);
    const auto replacement = world.get<UniversalBoss>(root).helpers;
    CHECK_EQ(replacement.size(), helpers.size());
    const std::set<Entity> previous(cohort.begin(), cohort.end());
    for (const Entity helper : replacement) CHECK(previous.count(helper) == 0);
    CHECK(isStanding(world, other));
}

TEST(universal_phase_helper_ring_defers_until_capacity_can_fit_a_whole_formation) {
    const auto dir = helperRingData("universal-helper-capacity");
    CHECK(!dir.empty());
    Harness h("universal-phase-helper-capacity", {}, dir, 0);
    CHECK(h.ready);
    if (!h.ready) return;
    World& world = h.server.world();
    const Entity root = fullSizePhaseRoot(world, "bee");
    world.get<Health>(root).current = 60;
    auto& spawning = GameServerPeer::spawning(h.server);
    const auto savedCap = spawning.mobCap;
    spawning.mobCap = 10;
    GameServerPeer::universalPhases(h.server, 2000);
    CHECK(world.get<UniversalBoss>(root).helpers.empty());
    CHECK(world.get<UniversalBoss>(root).helperCohort.empty());
    int spawned = 0;
    Query<UniversalEvent> members{world};
    members.each([&](Entity entity, UniversalEvent& event) {
        if (entity != root && event.root == root) ++spawned;
    });
    CHECK_EQ(spawned, 0);
    spawning.mobCap = savedCap;
    GameServerPeer::universalPhases(h.server, 3000);
    CHECK_EQ(world.get<UniversalBoss>(root).helpers.size(), std::size_t(18));
}

TEST(universal_phase_helper_ring_rolls_back_when_the_final_helpers_chain_is_cut_short) {
    const auto dir = helperRingData("universal-helper-final-chain");
    CHECK(!dir.empty());
    Harness h("universal-phase-helper-final-chain", {}, dir, 0);
    CHECK(h.ready);
    if (!h.ready) return;
    World& world = h.server.world();
    const Entity root = fullSizePhaseRoot(world, "centipede");
    world.get<Health>(root).current = 60;
    const auto& config = content().mob(content().mobIndex("centipede"));
    CHECK(config.segmentCount > 0);
    CHECK(config.initialSpawns.empty());
    auto& spawning = GameServerPeer::spawning(h.server);
    const auto savedCap = spawning.mobCap;
    const int completeCohort = 18 * (1 + config.segmentCount);
    // All 18 heads fit. Only the final bead of the final animal cannot spawn.
    spawning.mobCap = spawning.census().mobs + completeCohort - 1;
    GameServerPeer::universalPhases(h.server, 2000);
    CHECK_EQ(spawning.census().mobs, spawning.mobCap);
    CHECK(world.get<UniversalBoss>(root).helpers.empty());
    CHECK(world.get<UniversalBoss>(root).helperCohort.empty());
    int remaining = 0;
    Query<UniversalEvent> encounters{world};
    encounters.each([&](Entity entity, UniversalEvent& event) {
        if (entity != root && event.root == root) ++remaining;
    });
    CHECK_EQ(remaining, 0);
    CHECK_EQ(Query<DropTag>{world}.count(), std::size_t(0));
    spawning.mobCap = savedCap;
    GameServerPeer::universalPhases(h.server, 3000);
    CHECK_EQ(world.get<UniversalBoss>(root).helpers.size(), std::size_t(18));
    CHECK_EQ(world.get<UniversalBoss>(root).helperCohort.size(),
             static_cast<std::size_t>(completeCohort));
}

TEST(universal_phase_helper_ring_bound_covers_shipped_collision_sizes_and_rejects_invalid_sizes) {
    std::string error;
    CHECK(loadContent(dataDir(), error));
    std::size_t largestThree = 0, largestFour = 0;
    for (std::uint16_t index = 0; index < content().mobCount(); ++index) {
        const auto& config = content().mob(index);
        if (config.neverAmbient || !(config.size > 0)) continue;
        const double jitter = config.maxRandomSize();
        const double apex = content().mobStats(index, Rarity::Apex).radius * jitter;
        const double guardian = content().mobStats(index, Rarity::Apex).radius * jitter;
        const auto three = universalHelperRing(5 * apex, guardian);
        const auto four = universalHelperRing(7 * apex, guardian);
        largestThree = std::max(largestThree, three.count);
        largestFour = std::max(largestFour, four.count);
        CHECK(three.count <= 18);
        CHECK(four.count <= 24);
        CHECK(four.count < kUniversalHelperRingLimit);
    }
    CHECK_EQ(largestThree, std::size_t(18));
    CHECK_EQ(largestFour, std::size_t(24));
    CHECK_EQ(universalHelperRing(10, 0).count, std::size_t(0));
    CHECK_EQ(universalHelperRing(-10, 1).count, std::size_t(0));
    CHECK_EQ(universalHelperRing(std::numeric_limits<double>::infinity(), 1).count, std::size_t(0));
    CHECK_EQ(universalHelperRing(10, std::numeric_limits<double>::quiet_NaN()).count, std::size_t(0));
    CHECK_EQ(universalHelperRing(1e12, 1).count, kUniversalHelperRingLimit);
    const auto tiny = universalHelperRing(0.01, 10);
    CHECK_EQ(tiny.count, std::size_t(6));
    CHECK(2 * tiny.radius * std::sin(kPi / tiny.count) > 20);
}

TEST(universal_phase_timeout_runs_without_players_and_destroys_attacks_without_loot) {
    Harness h("universal-phase-timeout", {}, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    World& world = h.server.world();
    const Entity root = phaseRoot(world);
    const Entity shot = world.create();
    Projectile projectile;
    projectile.owner = root;
    world.add<Projectile>(shot, projectile);
    const Entity seed = world.create();
    world.add<MobRingPetal>(seed, MobRingPetal{root});
    h.server.tick(1000 + kUniversalBossTimeoutMillis - 1);
    CHECK(world.isAlive(root));
    h.server.tick(1000 + kUniversalBossTimeoutMillis);
    CHECK(!world.isAlive(root));
    CHECK(!world.isAlive(shot));
    CHECK(!world.isAlive(seed));
    Query<DropTag> drops{world};
    std::vector<Entity> found;
    drops.collect(found);
    CHECK(found.empty());
}

TEST(universal_phase_four_outlives_the_deadline_and_dead_roots_never_summon) {
    Harness h("universal-phase-deadline-exemption", {}, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    World& world = h.server.world();
    const Entity survivor = phaseRoot(world);
    world.get<Health>(survivor).current = 50;
    GameServerPeer::universalPhases(h.server, 2000);
    GameServerPeer::expireUniversals(h.server, 1000 + 2 * kUniversalBossTimeoutMillis);
    CHECK(world.isAlive(survivor));
    const Entity dead = phaseRoot(world);
    world.get<Health>(dead).current = 0;
    world.add<Dead>(dead);
    GameServerPeer::universalPhases(h.server, 3000);
    CHECK_EQ(world.get<UniversalBoss>(dead).phase, 1);
    CHECK(world.get<UniversalBoss>(dead).helpers.empty());
    CHECK(world.get<UniversalBoss>(dead).helperCohort.empty());
}

TEST(universal_apex_guardians_orbit_and_follow_the_boss_with_phase_specific_speeds) {
    Harness h("universal-orbit", {}, helperRingData("universal-orbit-map"), 0);
    CHECK(h.ready); if (!h.ready) return;
    World& w = h.server.world();
    Entity root = fullSizePhaseRoot(w, "bee");
    w.get<Health>(root).current = 60;
    GameServerPeer::universalPhases(h.server, 2000);
    const auto helpers = w.get<UniversalBoss>(root).helpers;
    CHECK(!helpers.empty()); if (helpers.empty()) return;
    const Vec2 centre = w.get<Transform>(root).position;
    const Vec2 offset = w.get<Transform>(helpers.front()).position - centre;
    w.get<Transform>(root).position += Vec2{100, 50};
    GameServerPeer::universalPhases(h.server, 2500);
    const Vec2 turned = w.get<Transform>(helpers.front()).position - w.get<Transform>(root).position;
    const double slow = universalOrbitRate(3) * .5;
    CHECK_NEAR(turned.x, offset.x * std::cos(slow) - offset.y * std::sin(slow), 1e-6);
    CHECK_NEAR(turned.y, offset.x * std::sin(slow) + offset.y * std::cos(slow), 1e-6);
    w.get<Health>(root).current = 50;
    GameServerPeer::universalPhases(h.server, 2500);
    const Vec2 fastStart = w.get<Transform>(helpers.front()).position - w.get<Transform>(root).position;
    GameServerPeer::universalPhases(h.server, 3000);
    const Vec2 fastEnd = w.get<Transform>(helpers.front()).position - w.get<Transform>(root).position;
    CHECK_NEAR(fastEnd.x, -fastStart.y, 1e-6);
    CHECK_NEAR(fastEnd.y, fastStart.x, 1e-6);
    CHECK_EQ(w.get<MobType>(helpers.front()).rarity, Rarity::Apex);
    checkSpawnedRing(w, root, w.get<UniversalBoss>(root).helpers);
}

TEST(universal_final_phase_keeps_normal_viewport_even_for_a_giant_nearby_boss) {
    std::string error; CHECK(loadContent(dataDir(), error));
    World w;
    Entity player = w.create();
    w.add<Transform>(player, Transform{{30000, 30000}, 0, Realm::Overworld});
    const Entity root = phaseRoot(w);
    w.get<Body>(root).radius = 1500;
    const auto normal = claimableViewport(w, player, content(), 20000, 20000);
    CHECK_NEAR(normal.x, 2600, 1e-6);
    w.get<UniversalBoss>(root).phase = 4;
    const auto wide = claimableViewport(w, player, content(), 20000, 20000);
    CHECK_NEAR(wide.x, normal.x, 1e-6); CHECK_NEAR(wide.y, normal.y, 1e-6);
    w.get<Body>(root).radius = 15000;
    const auto giant = claimableViewport(w, player, content(), 65535, 65535);
    CHECK_NEAR(giant.x, normal.x, 1e-6); CHECK_NEAR(giant.y, normal.y, 1e-6);
    w.get<Body>(root).radius = 1500;
    w.get<Transform>(player).realm = Realm::Maze;
    CHECK_NEAR(claimableViewport(w, player, content(), 20000, 20000).x, 2600, 1e-6);
    w.get<Transform>(player).realm = Realm::Overworld;
    w.get<Transform>(player).position.x += 20000;
    CHECK_NEAR(claimableViewport(w, player, content(), 20000, 20000).x, 2600, 1e-6);
}

TEST(universal_lasers_run_in_server_ticks_and_replicate_an_offscreen_source) {
    Harness h("universal-laser-live-tick", {}, helperRingData("universal-laser-map"), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    NetClient client;
    CHECK(loginNew(h, client, "lasertester", "test-password"));
    client.joinGame(1080, 720, "ring");
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));
    World& world = h.server.world();
    const Entity player = onlyPlayer(world);
    CHECK(player != NULL_ENTITY);
    if (player == NULL_ENTITY) return;
    const Entity root = phaseRoot(world, "hornet", h.clock);
    world.get<Transform>(root).position = {16000, 16000};
    world.get<Body>(root).radius = 2000;
    world.get<Health>(root).current = 60;
    world.get<UniversalEvent>(root).appliedPhase = 3;
    auto& state = world.get<UniversalBoss>(root);
    state.phase = 3;
    state.announced = true;
    state.phaseStartedAtMillis = h.clock;
    world.add<NetId>(root, NetId{900000});
    Replicated rep;
    rep.kind = net::EntityKind::Mob;
    rep.typeIndex = content().mobIndex("hornet");
    rep.rarity = Rarity::Universal;
    world.add<Replicated>(root, rep);
    world.get<Transform>(player).position = {22000, 16000};
    world.get<Motion>(player).velocity = {};
    h.step(2, {&client});
    CHECK(world.isAlive(player) && !world.has<Dead>(player));
    CHECK(client.view().entities().count(900000) == 1);
    CHECK(h.stepUntil({&client}, [&] { return !world.isAlive(player) || world.has<Dead>(player); }, 100));
}
