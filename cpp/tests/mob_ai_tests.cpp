// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "server/replication.h"
#include "server/systems/combat.h"
#include "server/systems/mob_ai.h"
#include "server/systems/movement.h"
#include "server/systems/spawning.h"

// The hold below is sized against the CLIENT's facing ease, so the test that
// guards it reads that rate from the client rather than restating it.
#include "client/interpolation.h"

#include "shared/ecs/components/effect.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"
#include "shared/game/config.h"
#include "shared/game/spatial.h"
#include "shared/game/spider_geometry.h"
#include "shared/game/terrain.h"

#include "fixture_content.h"
#include "test_data.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace flix;

namespace {

// --- the shipped content ----------------------------------------------------
//
// The AI reads mob speed, attack cadence and the two art flags out of the
// process-wide registry, so these tests steer REAL mobs rather than invented
// ones -- all but the one whose flag no shipped mob that moves carries any
// more, which gets a fixture (FixtureContent, below).

/// Loaded from the staged content directory, the one a harness server boots
/// on (test_data.h), so a test file that loads content before or after this
/// one ends up with exactly the same registry.
/// Check whether the content is ready.
/// Time O(T), space O(S).
bool contentReady() {
    // Check whether the operation succeeded.
    // Callback time O(T), space O(S) (including loadContent() and dataDir()).
    static const bool ok = [] {
        std::string error;
        return loadContent(testsupport::dataDir(), error);
    }();
    return ok;
}

/// A fixture pair in the PROCESS-WIDE registry -- the one the AI reads -- for
/// a property no shipped mob the AI can steer carries any more
/// (fixture_content.h). Declared before the Sim, so the Sim -- whose AI caches
/// what it read off the fixture -- is gone first.
using test::FixtureContent;

// --- the harness ------------------------------------------------------------

/// One tick of the server, cut down to the two phases these tests care about:
/// the AI, and a movement stand-in that does nothing but integrate the velocity
/// the AI asked for. Keeping the stand-in that dumb is the point -- it is the
/// contract this system is written against.
struct Sim {
    World world;
    Terrain terrain;
    SpatialGrid grid;
    MobAiSystem ai;
    Query<Transform, Motion> movers{world};
    Query<Transform> placed{world};
    Query<PlayerTag, Transform> players{world};

    std::vector<ViewBox> active;
    /// The clock starts well after zero on purpose: MobAi::lastAttackMillis
    /// defaults to 0, and a clock that also starts at 0 would make "never
    /// attacked" indistinguishable from "attacked just now".
    double now = 10000.0;
    double dt = net::kTickSeconds;
    bool autoActive = true;

    std::uint64_t totalConsidered = 0;
    std::uint64_t totalSkipped = 0;
    std::uint64_t totalScans = 0;
    std::uint64_t totalAttacks = 0;
    std::uint64_t totalPromotions = 0;

    // Initialize the simulation.
    // Time O(1), space O(1).
    Sim() : ai(world) {}
    explicit Sim(std::uint64_t seed) : ai(world, seed) {}

    // Get the position.
    // Time O(1), space O(1).
    Vec2 positionOf(Entity e) { return world.get<Transform>(e).position; }
    // Get the velocity.
    // Time O(1), space O(1).
    Vec2 velocityOf(Entity e) { return world.get<Motion>(e).velocity; }
    // Get the angle.
    // Time O(1), space O(1).
    double angleOf(Entity e) { return world.get<Transform>(e).angle; }
    // Get the brain.
    // Time O(1), space O(1).
    MobAi& brainOf(Entity e) { return world.get<MobAi>(e); }
    // Get the gap.
    // Time O(1), space O(1).
    double gap(Entity a, Entity b) { return distance(positionOf(a), positionOf(b)); }

    // Spawn the mob.
    // Time O(items + bytes + slots), space O(bytes + slots).
    Entity spawnMob(const char* id, Vec2 at, Rarity rarity = Rarity::Common) {
        const std::uint16_t index = content().mobIndex(id);
        const MobStats stats = content().mobStats(index, rarity);
        const Entity e = world.create();
        world.add<MobTag>(e);
        world.add<Transform>(e, Transform{at, 0.0});
        world.add<Motion>(e);
        world.add<Body>(e, Body{stats.radius, stats.mass});
        world.add<Health>(e, Health{stats.health, stats.health, 0, 0});
        world.add<MobType>(e, MobType{index, rarity, 1.0});
        world.add<Faction>(e, Faction{Team::Hostiles, false});
        world.add<ContactDamage>(e, ContactDamage{stats.damage, kMobHitIntervalMillis});
        world.add<Bounty>(e, Bounty{stats.xp, {}});

        MobAi brain;
        brain.kind = stats.ai;
        brain.aggroRange = stats.aggroRange;
        world.add<MobAi>(e, brain);

        // As SpawnSystem does: a ring that is ammunition is stocked at spawn,
        // seats and seeds both.
        const PetalRingSpec& spec = content().mob(index).petalRing;
        if (spec.present && spec.shootOnHit && spec.petalIndex != kInvalidIndex) {
            const PetalStats seed = content().petalStats(spec.petalIndex, rarity);
            MobPetalRing ring;
            ring.seats.assign(static_cast<std::size_t>(spec.count), NULL_ENTITY);
            ring.orbit = stats.radius * spec.orbitScale;
            ring.seedRadius = stats.radius * spec.hitScale;
            world.add<MobPetalRing>(e, ring);
            for (int i = 0; i < spec.count; ++i) {
                const double bearing = i * (kTau / spec.count);
                const Entity petal = world.create();
                world.add<MobRingPetal>(petal, MobRingPetal{e, static_cast<std::size_t>(i),
                                                            seed.noHealDurationMillis});
                world.add<Transform>(
                    petal, Transform{at + Vec2::fromAngle(bearing, ring.orbit), bearing});
                world.add<Body>(petal, Body{ring.seedRadius, 1.0});
                world.add<Faction>(petal, Faction{Team::Hostiles, false});
                world.add<Health>(petal, Health{seed.health, seed.health, 0, 0});
                world.add<ContactDamage>(petal, ContactDamage{stats.damage, kMobHitIntervalMillis});
                world.add<HitCooldowns>(petal);
                world.get<MobPetalRing>(e).seats[static_cast<std::size_t>(i)] = petal;
            }
        }
        return e;
    }

    /// Seeds still seated on `mob`.
    /// Get the ring.
    /// Time O(slots), space O(1).
    int ringOf(Entity mob) {
        const MobPetalRing* ring = world.tryGet<MobPetalRing>(mob);
        if (ring == nullptr) return -1;
        int seated = 0;
        for (const Entity seed : ring->seats) {
            if (seed != NULL_ENTITY) ++seated;
        }
        return seated;
    }

    /// Shots in flight. The ring pass defers its create, so this is only
    /// meaningful after the tick that fired has flushed.
    /// Get the shots.
    /// Time O(entities), space O(1).
    std::size_t shots() {
        std::size_t count = 0;
        Query<Projectile> live{world};
        // Count matching projectiles.
        // Callback time O(1), space O(1).
        live.each([&](Entity, Projectile&) { ++count; });
        return count;
    }

    // Spawn the player.
    // Time O(1), space O(1).
    Entity spawnPlayer(Vec2 at, double aggroBonus = 0.0, double aggroRangeScale = 1.0) {
        const Entity e = world.create();
        world.add<PlayerTag>(e);
        world.add<Transform>(e, Transform{at, 0.0});
        world.add<Motion>(e);
        world.add<Body>(e, Body{kPlayerBaseRadius, 1.0});
        world.add<Health>(e, Health{kPlayerBaseHealth, kPlayerBaseHealth, 0, 0});
        PlayerModifiers mods;
        mods.aggroRadiusBonus = aggroBonus;
        mods.aggroRangeScale = aggroRangeScale;
        world.add<PlayerModifiers>(e, mods);
        return e;
    }

    /// What combat does to a mob: takes health, lights the damage flash, and
    /// credits the ledger. The AI reads exactly those three and nothing else.
    /// Hurt the simulation.
    /// Time O(1), space O(1).
    void hurt(Entity mob, Entity by, double damage = 5.0) {
        Health& health = world.get<Health>(mob);
        health.current -= damage;
        health.flashUntilMillis = now + 250.0;
        if (Bounty* bounty = world.tryGet<Bounty>(mob)) bounty->credit(by, damage);
    }

    // Rebuild the grid.
    // Time O(entities + T), space O(S).
    void rebuildGrid() {
        grid.clear();
        // Add the placed to the spatial grid.
        // Callback time O(cells + newSlots), space O(S) (including insert()).
        placed.each([&](Entity e, Transform& transform) {
            const Body* body = world.tryGet<Body>(e);
            grid.insert(e, Realm::Overworld, transform.position, body != nullptr ? body->radius : 0.0);
        });
    }

    // Refresh the active.
    // Time O(items + players), space O(1).
    void refreshActive() {
        if (!autoActive) return;
        active.clear();
        // Collect matching players.
        // Callback time O(1), space O(1) (amortized).
        players.each([&](Entity, PlayerTag&, Transform& transform) {
            active.push_back({transform.position, transform.realm});
        });
    }

    // Build the accumulate.
    // Time O(1), space O(1).
    void accumulate() {
        const MobAiSystem::Stats& s = ai.stats();
        totalConsidered += s.considered;
        totalSkipped += s.skipped;
        totalScans += s.targetScans;
        totalAttacks += s.attacks;
        totalPromotions += s.promotions;
    }

    /// The intent phase alone, with the chain placement the server runs after
    /// movement -- there is no movement here, so the two meet the same bodies.
    /// Facing is an invariant that holds BETWEEN intent and movement, so
    /// asserting it needs a tick that stops there.
    /// Update the intent.
    /// Time O(items + T), space O(S).
    void tickIntent(int count = 1) {
        for (int i = 0; i < count; ++i) {
            rebuildGrid();
            refreshActive();
            CommandBuffer commands(world);
            ai.run(world, terrain, grid, active, now, dt, commands);
            ai.placeChains(world, terrain, active);
            accumulate();
            commands.flush();
            now += net::kTickMillis;
        }
    }

    // Advance the simulation by one tick.
    // Time O(items * entities + T), space O(S).
    void tick(int count = 1) {
        for (int i = 0; i < count; ++i) {
            rebuildGrid();
            refreshActive();
            CommandBuffer commands(world);
            ai.run(world, terrain, grid, active, now, dt, commands);
            accumulate();
            // Inspect each mover.
            // Callback time O(1), space O(1).
            movers.each([&](Entity, Transform& transform, Motion& motion) {
                transform.position += motion.velocity * dt;
            });
            // After the stand-in movement, which is where GameServer calls
            // both: a segment and a seat are placed off a body that has just
            // moved.
            ai.placeChains(world, terrain, active);
            ai.tickPetalRings(world, commands);
            commands.flush();
            now += net::kTickMillis;
        }
    }
};

/// Middle of the map, well away from the world edge that reads as wall.
const Vec2 kOrigin{30000.0, 30000.0};

/// Attaches `self` to the chain behind `ahead`.
/// Link the mob AI.
/// Time O(1), space O(1).
void link(Sim& sim, Entity self, Entity ahead, double spacing) {
    BodySegment segment;
    segment.ahead = ahead;
    segment.spacing = spacing;
    segment.head = ahead == NULL_ENTITY;
    sim.world.add<BodySegment>(self, segment);
}

} // namespace

// ---------------------------------------------------------------------------
// Facing
// ---------------------------------------------------------------------------

// Check that facing turns toward travel at a limited rate.
// Time O(1), space O(1).
TEST(facing_turns_toward_travel_at_a_limited_rate) {
    // A quarter turn asked for, a tenth of a radian allowed.
    CHECK_NEAR(steerFacing(0.0, Vec2{0, 1}, false, false, 0.1), 0.1, 1e-12);
    CHECK_NEAR(steerFacing(0.0, Vec2{0, -1}, false, false, 0.1), -0.1, 1e-12);
    // Enough budget to arrive exactly.
    CHECK_NEAR(steerFacing(0.0, Vec2{0, 1}, false, false, 10.0), kPi / 2, 1e-12);
}

// Check that facing takes the short way round the wrap.
// Time O(1), space O(1).
TEST(facing_takes_the_short_way_round_the_wrap) {
    // 3.0 to -3.0 is a 0.28 radian turn, not a 6 radian one.
    const double turned = steerFacing(3.0, Vec2::fromAngle(-3.0), false, false, 1.0);
    CHECK_NEAR(turned, -3.0, 1e-12);
    // And it went the short way: never through zero.
    CHECK(std::fabs(steerFacing(3.0, Vec2::fromAngle(-3.0), false, false, 0.1)) > 3.0);
}

// Check that facing holds its angle when there is no travel.
// Time O(1), space O(1).
TEST(facing_holds_its_angle_when_there_is_no_travel) {
    CHECK_NEAR(steerFacing(1.25, Vec2{0, 0}, false, false, 10.0), 1.25, 1e-12);
    CHECK_NEAR(steerFacing(1.25, Vec2{1e-9, 0}, false, false, 10.0), 1.25, 1e-12);
    // A non-finite turn budget turns nothing rather than poisoning the angle.
    CHECK_NEAR(steerFacing(1.25, Vec2{0, 1}, false, false, std::nan("")), 1.25, 1e-12);
}

// Check that facing honours hide rotation and reversed.
// Time O(1), space O(1).
TEST(facing_honours_hide_rotation_and_reversed) {
    // hideRotation wins over everything, travel and reversed included.
    CHECK_NEAR(steerFacing(2.0, Vec2{0, 1}, true, false, 10.0), 0.0, 1e-12);
    CHECK_NEAR(steerFacing(2.0, Vec2{0, 1}, true, true, 10.0), 0.0, 1e-12);
    // Reversed art points backwards along the travel.
    CHECK_NEAR(std::fabs(steerFacing(kPi, Vec2{1, 0}, false, true, 10.0)), kPi, 1e-12);
    CHECK_NEAR(steerFacing(0.0, Vec2{0, 1}, false, true, 10.0), -kPi / 2, 1e-12);
}

// Check that a mob faces its new heading on the tick it picks it.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_mob_faces_its_new_heading_on_the_tick_it_picks_it) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{0, 250});

    sim.tickIntent();
    // The reference assigns a mob's facing outright from the vector it is
    // travelling along -- `Math.atan2(moveY * speed, moveX * speed)`, with no
    // rate limit anywhere -- so the quarter turn onto the target is paid in
    // full on the tick the target is picked. Easing there instead would leave
    // the sprite aimed at where the mob used to be going for a third of a
    // second, which is most of a hop.
    CHECK_NEAR(sim.angleOf(mob), kPi / 2, 1e-9);
    sim.tickIntent(20);
    CHECK_NEAR(sim.angleOf(mob), kPi / 2, 0.05);
}

// Check that reversed mobs face away from where they are going.
// Time O(T), space O(S) (including tempDir() and mobIndex()).
TEST(reversed_mobs_face_away_from_where_they_are_going) {
    // A neutral mob that hops, drawn reversed. No shipped mob is both any
    // more: the roach this was written against was redrawn facing forwards,
    // and the one reversed mob left, garbage, never moves at all. So the flag
    // goes on a fixture mob built like the roach.
    FixtureContent fixture(testsupport::tempDir("flix_mob_ai_fixture"), R"({
        "hopper": {"name": "Hopper", "health": 50, "damage": 20, "size": 2.3, "speed": 1,
                   "cooldown": 2000, "range": 300, "ai_type": "neutral", "groups": ["sewers"],
                   "reversed": true, "color": "#914911", "image": "<svg/>"}
    })",
                           R"({
        "basic": {"name": "Basic", "damage": 10, "health": 10, "size": 1, "cooldown": 2500,
                  "count": 1, "color": "#ffffff", "image": "<svg/>"}
    })");
    CHECK(fixture.loaded());
    if (!fixture.loaded()) return;
    CHECK(content().mob(content().mobIndex("hopper")).reversed);
    Sim sim;
    const Entity mob = sim.spawnMob("hopper", kOrigin);         // neutral, reversed art
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{400, 0});
    sim.hurt(mob, player);

    sim.tickIntent(15);
    CHECK_EQ(sim.brainOf(mob).target, player);
    // Travelling +x, drawn pointing -x.
    CHECK(sim.velocityOf(mob).x > 0.0);
    CHECK(std::fabs(sim.angleOf(mob)) > 2.9);
}

// ---------------------------------------------------------------------------
// Hostile
// ---------------------------------------------------------------------------

// Check that no idle mover travels faster for being bigger.
// Time O(bytes + T), space O(bytes + S).
TEST(no_idle_mover_travels_faster_for_being_bigger) {
    CHECK(contentReady());

    // An idle mob's pace comes from its authored speed and nothing else: a
    // mythic covers the ground its common does. All three idle movers were
    // once stated per body, so an apex hopped, cruised and strolled at several
    // times a flower's top speed. One of each: the hop (a roach), the bee
    // cruise (a bee) and the walk to a point (a centipede head). None is
    // `gardn_ai`, whose hop ignores speed as well (see the test below).
    //
    // Measured as PATH LENGTH rather than displacement, so the answer does not
    // depend on which way the moves in the window happened to be aimed. Every
    // Sim seeds the AI alike, so each tier draws the same headings.
    // Look up the path.
    // Callback time O(T), space O(S) (including spawnMob() and tickIntent()).
    const auto pathOf = [](const char* id, Rarity rarity, bool chainHead) {
        Sim sim;
        sim.autoActive = false;          // nobody watching: the LOD's permissive case
        const Entity mob = sim.spawnMob(id, kOrigin, rarity);
        if (chainHead) link(sim, mob, NULL_ENTITY, 0.0);
        double path = 0.0;
        for (int i = 0; i < 240; ++i) {  // 8s at 30 TPS: two full hop cycles
            sim.tickIntent();
            path += sim.velocityOf(mob).length() * sim.dt;
        }
        return path;
    };

    for (const char* id : {"roach", "bee", "centipede"}) {
        CHECK(!content().mob(content().mobIndex(id)).gardnMotion);
        const bool head = std::string(id) == "centipede";
        const double common = pathOf(id, Rarity::Common, head);
        CHECK(common > 50.0);            // it really did move
        for (int t = 0; t < kLadderRarityCount; ++t) {
            CHECK_NEAR(pathOf(id, clampRarity(t), head), common, 1e-6);
        }
    }
}

// Check that a gardn mob hops gardns stride whatever its speed or size.
// Time O(T), space O(S) (including contentReady() and mobIndex()).
TEST(a_gardn_mob_hops_gardns_stride_whatever_its_speed_or_size) {
    CHECK(contentReady());

    // gardn ramps every walker's idle hop at the same 2 * PLAYER_ACCELERATION
    // * (r - r^2), so a ladybug covers the ground an ant does. Hopping on its
    // authored speed instead, a ladybug at a tenth of a flower's speed crept
    // twelve units a cycle and looked parked. Both are `gardn_ai`, nearly five
    // times apart in authored speed.
    // Look up the path.
    // Callback time O(ticks + T), space O(S) (including spawnMob() and tickIntent()).
    const auto pathOf = [](const char* id, Rarity rarity = Rarity::Common) {
        Sim sim;
        sim.autoActive = false;
        const Entity mob = sim.spawnMob(id, kOrigin, rarity);
        double path = 0.0;
        for (int i = 0; i < ticksFor(8.0); ++i) {  // 8s: two full hop cycles
            sim.tickIntent();
            path += sim.velocityOf(mob).length() * sim.dt;
        }
        return path;
    };
    CHECK(content().mob(content().mobIndex("ladybug")).gardnMotion);
    const double ladybug = pathOf("ladybug");
    CHECK_NEAR(ladybug, pathOf("soldier_ant"), 1e-6);
    // Two of gardn's 200-unit hops, less the tail of the second one's coast.
    CHECK_NEAR(ladybug, 400.0, 10.0);
    // Nor does size: a beetle, half as wide again, and every tier up to an
    // apex hop exactly what a common ladybug does.
    CHECK_NEAR(pathOf("beetle"), ladybug, 1e-6);
    for (int t = 0; t < kLadderRarityCount; ++t) {
        CHECK_NEAR(pathOf("ladybug", clampRarity(t)), ladybug, 1e-6);
    }
}

// Check that a gardn pursuit builds into its speed and carries it through a turn.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_gardn_pursuit_builds_into_its_speed_and_carries_it_through_a_turn) {
    CHECK(contentReady());
    Sim sim;
    const Entity ant = sim.spawnMob("soldier_ant", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{200, 0});
    const double chase =
        content().mobStats(content().mobIndex("soldier_ant"), Rarity::Common).chaseSpeed;
    // gardn's (1 - 1/3) per 20 Hz tick, over one of this server's ticks.
    const double decay = std::pow(2.0 / 3.0, sim.dt * 20.0);

    // Off a standing start the velocity builds toward the chase speed rather
    // than being handed all of it on the first tick.
    sim.tickIntent();
    CHECK_NEAR(sim.velocityOf(ant).x, chase * (1.0 - decay), 1e-6);
    CHECK_NEAR(sim.velocityOf(ant).y, 0.0, 1e-9);
    sim.tickIntent(29);
    CHECK_NEAR(sim.velocityOf(ant).length(), chase, chase * 1e-3);

    // The flower darts behind it. The mob faces round at once, as gardn's does,
    // but its momentum still carries it on for the tick -- it swings wide
    // instead of pivoting on the spot.
    sim.world.get<Transform>(player).position = kOrigin + Vec2{-200, 0};
    const double before = sim.velocityOf(ant).x;
    sim.tickIntent();
    CHECK_NEAR(sim.velocityOf(ant).x, before * decay - chase * (1.0 - decay), 1e-6);
    CHECK(sim.velocityOf(ant).x > 0.0);
    CHECK(std::cos(sim.angleOf(ant)) < -0.99);

    // Losing the flower drops it into the idle second from the speed it had,
    // so it coasts to a stop rather than halting dead.
    sim.world.add<Dead>(player);
    const Vec2 coasting = sim.velocityOf(ant);
    sim.tickIntent();
    CHECK(sim.brainOf(ant).target == NULL_ENTITY);
    CHECK_NEAR(sim.velocityOf(ant).x, coasting.x * decay, 1e-6);
}

// Check that hostile mob charges a player inside its range.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hostile_mob_charges_a_player_inside_its_range) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);    // range 300
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{200, 0});

    const double before = sim.gap(mob, player);
    sim.tick(10);
    CHECK_EQ(sim.brainOf(mob).target, player);
    CHECK(sim.velocityOf(mob).x > 0.0);
    CHECK(sim.gap(mob, player) < before - 30.0);
}

// Check that hostile mob never notices a flower standing on its spot in another realm.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(hostile_mob_never_notices_a_flower_standing_on_its_spot_in_another_realm) {
    CHECK(contentReady());
    // The player scan walks every flower rather than a realm's grid layer, so
    // the realm is its own test: a maze flower at the overworld mob's very
    // coordinates is a world away. (This fixture files every body as an
    // overworld one, so only that test can tell the two flowers apart.)
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);    // range 300
    const Entity elsewhere = sim.spawnPlayer(kOrigin + Vec2{100, 0});
    sim.world.get<Transform>(elsewhere).realm = Realm::Maze;
    // Somebody in the overworld has to be looking, or the mob is unseen and
    // does not think at all -- which would pass this test for the wrong reason.
    sim.autoActive = false;
    sim.active = {ViewBox{kOrigin, Realm::Overworld}};
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    CHECK(sim.totalScans > 0);

    // The same flower in the mob's own realm is charged, so the scan did run.
    const Entity here = sim.spawnPlayer(kOrigin + Vec2{200, 0});
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, here);
}

// Check that hostile mob ignores a player beyond its range.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hostile_mob_ignores_a_player_beyond_its_range) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{900, 0});                    // outside 300, inside LOD

    sim.tick(25);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    // It looked and found nobody -- as opposed to never having looked.
    CHECK(sim.totalScans > 0);
    CHECK_EQ(sim.totalSkipped, std::uint64_t(0));
}

// Check that a raised aggro radius is noticed from further away.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_raised_aggro_radius_is_noticed_from_further_away) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    // 200 past the mob's 300, but the player reads as 250 units closer.
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{500, 0}, 250.0);

    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, player);
}

// Check that worn poo shrinks the range a mob notices that player from.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(worn_poo_shrinks_the_range_a_mob_notices_that_player_from) {
    CHECK(contentReady());
    // 270 from the centre: inside a soldier ant's 300, outside the 225 a
    // common poo leaves it. The bare flower beside it is the control.
    Sim hidden;
    const Entity mob = hidden.spawnMob("soldier_ant", kOrigin);
    hidden.spawnPlayer(kOrigin + Vec2{270.0, 0}, 0.0, 0.75);
    hidden.tickIntent(5);
    CHECK_EQ(hidden.brainOf(mob).target, NULL_ENTITY);
    CHECK(hidden.totalScans > 0);

    Sim seen;
    const Entity control = seen.spawnMob("soldier_ant", kOrigin);
    const Entity bare = seen.spawnPlayer(kOrigin + Vec2{270.0, 0});
    seen.tickIntent(5);
    CHECK_EQ(seen.brainOf(control).target, bare);

    // Inside the shrunk range it is noticed as ever.
    Sim close;
    const Entity near = close.spawnMob("soldier_ant", kOrigin);
    const Entity stinky = close.spawnPlayer(kOrigin + Vec2{200.0, 0}, 0.0, 0.75);
    close.tickIntent(5);
    CHECK_EQ(close.brainOf(near).target, stinky);
}

// Check that aggro is measured from the mobs centre not its skin.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(aggro_is_measured_from_the_mobs_centre_not_its_skin) {
    CHECK(contentReady());
    // A mob meets the world as a point, and notices from that point. Just
    // outside the range from the centre is outside it, however much body the
    // mob has between its centre and the flower.
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin, Rarity::Mythic);
    const double range = sim.brainOf(mob).aggroRange;
    const double skin = sim.world.get<Body>(mob).radius;
    CHECK(skin > 100.0);   // enough body that measuring from it would matter
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{range + 20.0, 0});
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);

    sim.world.get<Transform>(player).position = kOrigin + Vec2{range - 20.0, 0};
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, player);
}

// Check that poo shrinks the whole range body included.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(poo_shrinks_the_whole_range_body_included) {
    CHECK(contentReady());
    // Apex poo leaves a 300 range at about 17 units -- less than the ant's own
    // radius -- and nothing is exempt from the cut: a flower brushing the
    // mob's body is past what is left, so it goes unnoticed.
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const double skin = sim.world.get<Body>(mob).radius;
    sim.spawnPlayer(kOrigin + Vec2{skin + 10.0, 0}, 0.0, std::pow(0.75, 10));
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
}

// Check that a mob picks the bare flower over a nearer one wearing poo.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_mob_picks_the_bare_flower_over_a_nearer_one_wearing_poo) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    // 180 out is 45 inside the 225 a common poo leaves; 220 out is 80 inside
    // a bare 300. The poo flower is nearer, but the bare one stands out more.
    sim.spawnPlayer(kOrigin + Vec2{180.0, 0}, 0.0, 0.75);
    const Entity bare = sim.spawnPlayer(kOrigin + Vec2{-220.0, 0});
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, bare);
}

// Check that a hostile mob lets go past half again its aggro range.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_hostile_mob_lets_go_past_half_again_its_aggro_range) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const double range = sim.brainOf(mob).aggroRange;
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{200, 0});
    sim.tickIntent(2);
    CHECK_EQ(sim.brainOf(mob).target, player);

    // gardn's _focus_lose_clause: past the range it noticed the flower from,
    // a hostile mob keeps chasing...
    sim.world.get<Transform>(player).position = kOrigin + Vec2{range * 1.5 - 20.0, 0};
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(mob).target, player);

    // ...until the flower is half as far again, and from there it cannot be
    // re-acquired either.
    sim.world.get<Transform>(player).position = kOrigin + Vec2{range * 1.5 + 20.0, 0};
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
}

// Check that a glowing flower is held on half again its raised circle.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_poo_coming_back_mid_chase_does_not_shake_a_hostile_mob) {
    CHECK(contentReady());
    // The poo broke, a mob noticed the flower, and the poo reloaded: the
    // smaller circle is for noticing, so the chase goes on to the usual leash.
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const double range = sim.brainOf(mob).aggroRange;
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{200, 0});
    sim.tickIntent(2);
    CHECK_EQ(sim.brainOf(mob).target, player);

    sim.world.ensure<PlayerModifiers>(player).aggroRangeScale = 0.75;
    sim.world.get<Transform>(player).position = kOrigin + Vec2{range * 1.3, 0};
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, player);
}

TEST(a_glowing_flower_is_held_on_half_again_its_raised_circle) {
    CHECK(contentReady());
    // The leash is measured off the circle the flower was NOTICED in, so a
    // bulb that drew the mob from past its own range does not lose it again
    // on the next tick.
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const double range = sim.brainOf(mob).aggroRange;
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{range + 100.0, 0}, 150.0);
    sim.tickIntent(2);
    CHECK_EQ(sim.brainOf(mob).target, player);

    sim.world.get<Transform>(player).position =
        kOrigin + Vec2{(range + 150.0) * 1.5 - 20.0, 0};
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(mob).target, player);
}

// Check that a wall drops a hostile target only after a second and a half.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_wall_drops_a_hostile_target_only_after_a_second_and_a_half) {
    CHECK(contentReady());
    // A spider: its 900-unit leash covers the far side of the wall, so only
    // the wall can be what lets go.
    const int wallTx = Terrain::toTileCoord(kOrigin.x) + 1;
    const int row = Terrain::toTileCoord(kOrigin.y);
    const Vec2 inSight = kOrigin + Vec2{-300, 0};

    {
        Sim sim;
        for (int ty = 0; ty < kTilesPerAxis; ++ty) sim.terrain.setTile(wallTx, ty, Tile::Solid);
        const Entity mob = sim.spawnMob("spider", kOrigin);
        const Entity player = sim.spawnPlayer(inSight);
        sim.tickIntent(2);
        CHECK_EQ(sim.brainOf(mob).target, player);
        // Hit during the chase: over there that provokes nothing, since the
        // mob already has a target, so it must not restart the chase later.
        sim.hurt(mob, player);
        sim.tickIntent();

        // Ducking behind the wall is not a free escape: gardn waits six
        // quarter-second sight checks before giving up.
        sim.world.get<Transform>(player).position = Terrain::tileCenter(wallTx + 1, row);
        sim.tickIntent(ticksFor(41 / 30.0));                         // ~1.37 s
        CHECK_EQ(sim.brainOf(mob).target, player);
        sim.tickIntent(ticksFor(10 / 30.0));                         // past 1.5 s
        CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);

        // Gone for good: no re-acquisition through the wall, and the hit it
        // took mid-chase does not provoke it all over again.
        sim.tickIntent(ticksFor(30 / 30.0));
        CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);

        // A NEW hit from behind the wall provokes a new chase, with a full
        // grace of its own rather than the one the last chase used up.
        sim.hurt(mob, player);
        sim.tickIntent(ticksFor(41 / 30.0));
        CHECK_EQ(sim.brainOf(mob).target, player);
    }
    {
        // Seen again part way through, and the grace starts over.
        Sim sim;
        for (int ty = 0; ty < kTilesPerAxis; ++ty) sim.terrain.setTile(wallTx, ty, Tile::Solid);
        const Entity mob = sim.spawnMob("spider", kOrigin);
        const Entity player = sim.spawnPlayer(inSight);
        sim.tickIntent(2);
        sim.world.get<Transform>(player).position = Terrain::tileCenter(wallTx + 1, row);
        sim.tickIntent(ticksFor(30 / 30.0));
        sim.world.get<Transform>(player).position = inSight;
        sim.tickIntent();
        sim.world.get<Transform>(player).position = Terrain::tileCenter(wallTx + 1, row);
        sim.tickIntent(ticksFor(30 / 30.0));
        CHECK_EQ(sim.brainOf(mob).target, player);
    }
}

// Check that a neutral mob chases what hurt it through a wall.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_neutral_mob_chases_what_hurt_it_through_a_wall) {
    CHECK(contentReady());
    // gardn's neutral AI has no lose clause: neither range nor walls end it.
    Sim sim;
    const int wallTx = Terrain::toTileCoord(kOrigin.x) + 1;
    for (int ty = 0; ty < kTilesPerAxis; ++ty) sim.terrain.setTile(wallTx, ty, Tile::Solid);
    const Entity mob = sim.spawnMob("worker_ant", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{-150, 0});
    sim.hurt(mob, player);
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(mob).target, player);

    sim.world.get<Transform>(player).position =
        Terrain::tileCenter(wallTx + 1, Terrain::toTileCoord(kOrigin.y));
    sim.tickIntent(90);                             // three seconds
    CHECK_EQ(sim.brainOf(mob).target, player);
}

// Check that a hostile mob turns on whoever hurt it from inside its leash.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_hostile_mob_turns_on_whoever_hurt_it_from_inside_its_leash) {
    CHECK(contentReady());
    // gardn's damage handler targets the attacker of ANY mob with no live
    // target; the hostile lose clause then decides whether it is kept.
    Sim near;
    const Entity mob = near.spawnMob("soldier_ant", kOrigin);
    const double range = near.brainOf(mob).aggroRange;
    const Entity sniper = near.spawnPlayer(kOrigin + Vec2{range + 100.0, 0});
    near.tickIntent(5);
    CHECK_EQ(near.brainOf(mob).target, NULL_ENTITY);     // out of range: unnoticed
    near.hurt(mob, sniper);
    near.tickIntent();
    CHECK_EQ(near.brainOf(mob).target, sniper);

    // Past the leash the provocation is dropped on the tick it is adopted.
    Sim far;
    const Entity distant = far.spawnMob("soldier_ant", kOrigin);
    const Entity farSniper = far.spawnPlayer(kOrigin + Vec2{range * 1.5 + 50.0, 0});
    far.hurt(distant, farSniper);
    far.tickIntent(3);
    CHECK_EQ(far.brainOf(distant).target, NULL_ENTITY);
}

// Check that an aggro range past the retain radius acquires only what it can hold.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(an_aggro_range_past_the_retain_radius_acquires_only_what_it_can_hold) {
    CHECK(contentReady());
    // Top-tier ranges outgrow the retain radius. Past it a mob would lock on
    // and let go on alternate ticks, so acquisition stops where retention does.
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    sim.world.get<MobAi>(mob).aggroRange = kMobTargetRetainRadius * 2.0;
    const Entity player =
        sim.spawnPlayer(kOrigin + Vec2{kMobTargetRetainRadius + 200.0, 0}, 500.0);
    // A flower zoomed out far enough to keep the mob seen at these distances:
    // what is under test is the retain radius, not the seen gate.
    sim.autoActive = false;
    sim.active = {ViewBox{kOrigin, Realm::Overworld, Vec2{1e5, 1e5}}};
    sim.tickIntent(10);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);

    sim.world.get<Transform>(player).position =
        kOrigin + Vec2{kMobTargetRetainRadius - 200.0, 0};
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, player);
    sim.tickIntent(10);
    CHECK_EQ(sim.brainOf(mob).target, player);
}

// Check that aggro drops when the target dies.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(aggro_drops_when_the_target_dies) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{150, 0});
    sim.tickIntent(2);
    CHECK_EQ(sim.brainOf(mob).target, player);

    // Dead is a tag, so the corpse is still in the world this tick.
    sim.world.add<Dead>(player, Dead{mob});
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
}

// Check that a held target costs no further broadphase queries.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_held_target_costs_no_further_broadphase_queries) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{150, 0});

    sim.tick(50);
    CHECK(sim.brainOf(mob).target != NULL_ENTITY);
    CHECK_EQ(sim.totalScans, std::uint64_t(1));
    CHECK_EQ(sim.totalConsidered, std::uint64_t(50));
}

// Check that a mob with nothing to chase goes looking again every tick.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_with_nothing_to_chase_goes_looking_again_every_tick) {
    CHECK(contentReady());
    Sim sim;
    sim.spawnMob("soldier_ant", kOrigin);
    // Visible to LOD, out of aggro range: the mob keeps looking and keeps
    // failing, which is the case a decision clock would have throttled.
    sim.spawnPlayer(kOrigin + Vec2{900, 0});

    sim.tick(50);                                   // two seconds
    CHECK_EQ(sim.totalConsidered, std::uint64_t(50));
    // The reference pays the broadphase query per mob per tick whenever the
    // cached target fails to revalidate; only a HELD target skips it (see
    // a_held_target_costs_no_further_broadphase_queries). Putting the scan on
    // a clock instead makes a mob ignore a player who walks up to it for as
    // long as the clock says, which reads as the field lagging the flower.
    CHECK_EQ(sim.totalScans, std::uint64_t(50));
}

// ---------------------------------------------------------------------------
// Passive and neutral
// ---------------------------------------------------------------------------

// Check that passive mob never seeks a player standing next to it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(passive_mob_never_seeks_a_player_standing_next_to_it) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("bee", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{40, 0});

    sim.tick(30);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    CHECK_EQ(sim.totalScans, std::uint64_t(0));     // passives never run the scan at all
    CHECK_EQ(sim.totalAttacks, std::uint64_t(0));
}

// Check that a honey's lure draws in a passive mob, until it runs out.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_lured_passive_mob_goes_to_the_flower_until_the_lure_ends) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("bee", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{300, 0});
    Afflictions& lured = sim.world.ensure<Afflictions>(mob);
    lured.luredBy = player;
    lured.luredUntilMillis = sim.now + 1000.0;

    const double before = sim.gap(mob, player);
    sim.tick(10);
    CHECK_EQ(sim.brainOf(mob).target, player);
    CHECK(sim.gap(mob, player) < before - 5.0);

    sim.now += 2000.0;
    sim.tick(2);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
}

// Check that a passive mob that is hit neither retaliates nor bolts.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_passive_mob_that_is_hit_neither_retaliates_nor_bolts) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("bee", kOrigin);            // common bee: passive
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{60, 0});

    sim.hurt(mob, player);
    sim.tick(3);
    // The reference has no mob flee state at all: `ai_type: passive` never
    // acquires a target, and being hit provokes only a NEUTRAL mob (which is
    // what a bee becomes from rare up). A common bee being shot keeps hopping
    // about on the idle machine -- which is why it stays inside the ring that
    // is hitting it rather than bolting out of reach.
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    CHECK_NEAR(sim.brainOf(mob).fleeUntilMillis, 0.0, 1e-12);

    sim.tick(120);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    // Still drifting around where it was, not four seconds of flight away.
    CHECK(distance(sim.positionOf(mob), kOrigin) < kEnemyWanderRange * 2.0);
}

// Check that no amount of damage turns a passive mob on its attacker.
// Time O(setup + ticks * tickCost), space O(state).
TEST(no_amount_of_damage_turns_a_passive_mob_on_its_attacker) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("bee", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{60, 0});

    // Hit once per second for four seconds. Over there this is four more
    // entries on the damage ledger and nothing else: the provocation path is
    // gated on `ai_type: neutral`, so a passive mob's ledger is only ever read
    // to decide who gets the XP.
    for (int i = 0; i < 4; ++i) {
        sim.hurt(mob, player);
        sim.tick(25);
    }
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    CHECK_NEAR(sim.brainOf(mob).fleeUntilMillis, 0.0, 1e-12);
    CHECK_EQ(sim.totalScans, std::uint64_t(0));   // and it never went looking
}

// Check that a mob with no damage ledger has nobody to flee from.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_with_no_damage_ledger_has_nobody_to_flee_from) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("bee", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{60, 0});
    sim.world.remove<Bounty>(mob);

    // The flash is lit but nothing recorded who lit it.
    sim.world.get<Health>(mob).flashUntilMillis = sim.now + 250.0;
    sim.tick(3);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    CHECK_NEAR(sim.brainOf(mob).fleeUntilMillis, 0.0, 1e-12);
    (void)player;
}

// Check that elemental freeze stalls a common mob and slows a fast boss.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(elemental_freeze_stalls_a_common_mob_and_slows_a_fast_boss) {
    CHECK(contentReady());
    constexpr ElementalDamage freeze = ElementalDamage::Freeze;
    for (Rarity rarity : {Rarity::Common, Rarity::Apex}) {
        Sim sim;
        const Entity mob = sim.spawnMob("spider", kOrigin, rarity);
        sim.spawnPlayer(kOrigin + Vec2{220, 0});
        // Measure chase speed after the Apex spider's stationary opening spin.
        if (rarity == Rarity::Apex) sim.tickIntent(1 + kSpiderSpinTicks + kSpiderSpinHoldTicks);
        sim.tickIntent(20);
        const double before = sim.velocityOf(mob).length();
        CHECK(before > 0.0);

        auto& status = sim.world.add<ElementalStatus>(mob);
        const double until = sim.now + 3000;
        status.reactions.front().damage = freeze;
        status.reactions.front().until = until;
        sim.tickIntent(20);
        const double slowed = sim.velocityOf(mob).length();
        if (rarity == Rarity::Common) {
            CHECK_NEAR(slowed, 0.0, 1e-8);
        } else {
            CHECK(slowed > 0.0 && slowed < before * 0.75);
        }
        sim.now = until + 1;
        sim.tickIntent(20);
        CHECK(sim.velocityOf(mob).length() > slowed);
    }
}

// Check that neutral mob retaliates only after it is hurt.
// Time O(setup + ticks * tickCost), space O(state).
TEST(neutral_mob_retaliates_only_after_it_is_hurt) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("worker_ant", kOrigin);     // neutral, range 300
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{150, 0});

    sim.tick(25);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    CHECK_EQ(sim.totalScans, std::uint64_t(0));                 // it never went looking

    sim.hurt(mob, player);
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(mob).target, player);
    CHECK(sim.velocityOf(mob).x > 0.0);                         // toward, not away
    CHECK_EQ(sim.totalScans, std::uint64_t(0));                 // still no broadphase query
}

// Check that a glowing flower draws a neutral mob inside its raised circle.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_glowing_flower_draws_a_neutral_mob_inside_its_raised_circle) {
    CHECK(contentReady());
    // 400 from a worker ant: past its own 300, inside the 450 a 150 bulb
    // bonus raises it to. Unprovoked, it comes anyway.
    Sim seen;
    const Entity mob = seen.spawnMob("worker_ant", kOrigin);     // neutral, range 300
    const Entity glowing = seen.spawnPlayer(kOrigin + Vec2{400, 0}, 150.0);
    seen.tickIntent(5);
    CHECK_EQ(seen.brainOf(mob).target, glowing);
    CHECK(seen.velocityOf(mob).x > 0.0);

    // Past the raised circle it is left alone, as a hostile mob would leave it.
    Sim far;
    const Entity distant = far.spawnMob("worker_ant", kOrigin);
    far.spawnPlayer(kOrigin + Vec2{500, 0}, 150.0);
    far.tickIntent(5);
    CHECK_EQ(far.brainOf(distant).target, NULL_ENTITY);

    // A raised RANGE glows as well as a raised radius does.
    Sim scaled;
    const Entity ranged = scaled.spawnMob("worker_ant", kOrigin);
    const Entity bright = scaled.spawnPlayer(kOrigin + Vec2{350, 0}, 0.0, 1.25);
    scaled.tickIntent(5);
    CHECK_EQ(scaled.brainOf(ranged).target, bright);
}

// Check that a neutral mob drawn by a glow passes over the bare flower beside it.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_neutral_mob_drawn_by_a_glow_passes_over_the_bare_flower_beside_it) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("worker_ant", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{0, 100});                      // bare, much nearer
    const Entity glowing = sim.spawnPlayer(kOrigin + Vec2{400, 0}, 150.0);
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, glowing);
}

// Check that a neutral mob never scans while nobody glows.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_neutral_mob_never_scans_while_nobody_glows) {
    CHECK(contentReady());
    // Poo is a changed aggro, not a raised one: a neutral mob ignores the
    // flower wearing it, and with no glow anywhere it never pays the query.
    Sim sim;
    const Entity mob = sim.spawnMob("worker_ant", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{100, 0}, 0.0, 0.75);
    sim.spawnPlayer(kOrigin + Vec2{-100, 0});
    sim.tick(25);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    CHECK_EQ(sim.totalScans, std::uint64_t(0));
}

// Check that neutral mob loses interest when its target runs far enough.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(neutral_mob_loses_interest_when_its_target_runs_far_enough) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("worker_ant", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{150, 0});
    sim.hurt(mob, player);
    // Kept seen however far the flower runs: the retain radius is under test.
    sim.autoActive = false;
    sim.active = {ViewBox{kOrigin, Realm::Overworld, Vec2{1e5, 1e5}}};
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(mob).target, player);

    // No leash on a neutral mob over there: the provoked target is held until
    // it is five viewports away (this server's stand-in for gardn's culling),
    // not until it leaves the aggro range.
    sim.world.get<Transform>(player).position = kOrigin + Vec2{700, 0};
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(mob).target, player);

    sim.world.get<Transform>(player).position =
        kOrigin + Vec2{kMobTargetRetainRadius + 500.0, 0};
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
}

// Check that retaliation reaches further than the mobs own aggro range.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(retaliation_reaches_further_than_the_mobs_own_aggro_range) {
    CHECK(contentReady());
    Sim sim;
    Sim far;
    {
        // Provocation is not bounded by the aggro range over there: the damage
        // handler writes the target outright and the AI only ever validates it
        // against the retain radius. Three times its own range is still a
        // target a worker ant comes for.
        const Entity mob = sim.spawnMob("worker_ant", kOrigin);   // range 300
        const Entity sniper = sim.spawnPlayer(kOrigin + Vec2{900, 0});
        sim.hurt(mob, sniper);
        sim.tickIntent(3);
        CHECK_EQ(sim.brainOf(mob).target, sniper);
        CHECK_EQ(sim.totalScans, std::uint64_t(0));   // and never a broadphase query
    }
    {
        // Past the retain radius, though, the validator drops it on the very
        // tick it was adopted: retaliation never leaves a mob charging the
        // horizon after something it can no longer reach.
        const Entity mob = far.spawnMob("worker_ant", kOrigin);
        const Entity sniper =
            far.spawnPlayer(kOrigin + Vec2{kMobTargetRetainRadius + 500.0, 0});
        far.hurt(mob, sniper);
        far.tickIntent(5);
        CHECK_EQ(far.brainOf(mob).target, NULL_ENTITY);
        CHECK_EQ(far.totalScans, std::uint64_t(0));
    }
}

// Check that a neutral mob lets go of the provoker that died.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_neutral_mob_lets_go_of_the_provoker_that_died) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("worker_ant", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{60, 0});
    sim.hurt(mob, player);
    sim.tickIntent(2);
    CHECK_EQ(sim.brainOf(mob).target, player);

    sim.world.add<Dead>(player, Dead{mob});
    sim.tickIntent(2);
    // Dropped by the same revalidation a hostile mob runs -- and NOT picked up
    // again, because provocation only fires when the damage ledger grows and a
    // corpse deals no more damage.
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
}

// Check that a wandering mob drifts but stays near its anchor.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_wandering_mob_drifts_but_stays_near_its_anchor) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("worker_ant", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{600, 0});                    // in LOD, out of everything else

    sim.tick(400);                                              // sixteen seconds of walking
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    const double drifted = distance(sim.positionOf(mob), kOrigin);
    CHECK(drifted > 1.0);                                       // it did move
    // The homeward bias keeps it in its territory; one wander interval of
    // overshoot past kMobWanderRadius is expected, a walk to the next biome is not.
    CHECK(drifted < kMobWanderRadius * 2.0);
}

// ---------------------------------------------------------------------------
// Sandstorm and stationary
// ---------------------------------------------------------------------------

// Check that sandstorm ignores a player standing in it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(sandstorm_ignores_a_player_standing_in_it) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("sandstorm", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{25, 0});
    CHECK_EQ(sim.brainOf(mob).kind, AiKind::Sandstorm);

    sim.hurt(mob, player);                                      // provocation changes nothing
    sim.tick(40);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    CHECK_EQ(sim.totalScans, std::uint64_t(0));
    CHECK_EQ(sim.totalAttacks, std::uint64_t(0));
    // Still blowing, and drawn upright (the config hides its rotation).
    CHECK(sim.velocityOf(mob).length() > 10.0);
    CHECK_NEAR(sim.angleOf(mob), 0.0, 1e-12);
}

// Check that a sandstorm holds its heading until its own clock re rolls it.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_sandstorm_holds_its_heading_until_its_own_clock_re_rolls_it) {
    // Re-rolled outright, three times a second, and never in between: a storm
    // that swung its old heading instead would cross the map as a cloud on a
    // course rather than churning about where it is (see steerSandstorm).
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("sandstorm", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{300, 0});

    sim.tickIntent();
    const double held = sim.brainOf(mob).wanderAngle;
    const double due = sim.brainOf(mob).nextHeadingMillis;
    CHECK(due > sim.now);
    for (int i = 0; i < 100 && sim.now < due; ++i) {
        sim.tickIntent();
        CHECK_NEAR(sim.brainOf(mob).wanderAngle, held, 0.0);
    }
    // The first tick on or past the clock rolls a new one, and sets the clock
    // a full interval on from that tick.
    sim.tickIntent();
    CHECK(sim.brainOf(mob).wanderAngle != held);
    CHECK_NEAR(sim.brainOf(mob).nextHeadingMillis,
               sim.now - net::kTickMillis + kSandstormHeadingMillis, 1e-6);
}

// Check that a stationary mob never moves.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_stationary_mob_never_moves) {
    CHECK(contentReady());
    Sim sim;
    const Entity nest = sim.spawnMob("ant_hole", kOrigin);
    sim.brainOf(nest).kind = AiKind::Stationary;
    sim.spawnPlayer(kOrigin + Vec2{50, 0});
    // Even carrying momentum from a knockback, it stops dead.
    sim.world.get<Motion>(nest).velocity = Vec2{120, -80};

    sim.tick(20);
    CHECK_NEAR(sim.velocityOf(nest).length(), 0.0, 1e-12);
    CHECK_NEAR(distance(sim.positionOf(nest), kOrigin), 0.0, 1e-12);
    CHECK_EQ(sim.brainOf(nest).target, NULL_ENTITY);
}

// ---------------------------------------------------------------------------
// Contact attacks
// ---------------------------------------------------------------------------

// Check that a mob in contact stamps its attack on the configured cadence.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_mob_in_contact_stamps_its_attack_on_the_configured_cadence) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);    // cooldown 2000ms
    sim.spawnPlayer(kOrigin + Vec2{10, 0});                     // well inside reach

    sim.tickIntent();
    CHECK_EQ(sim.totalAttacks, std::uint64_t(1));
    CHECK_NEAR(sim.brainOf(mob).lastAttackMillis, 10000.0, 1e-9);

    sim.tickIntent(ticksFor(40 / 30.0));                                         // 1.6s: still on cooldown
    CHECK_EQ(sim.totalAttacks, std::uint64_t(1));
    sim.tickIntent(ticksFor(20 / 30.0));                                         // past 2s
    CHECK_EQ(sim.totalAttacks, std::uint64_t(2));
}

// Check that a mob out of reach does not stamp an attack.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_mob_out_of_reach_does_not_stamp_an_attack) {
    CHECK(contentReady());
    Sim sim;
    sim.spawnMob("soldier_ant", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{250, 0});

    sim.tickIntent(20);
    CHECK_EQ(sim.totalAttacks, std::uint64_t(0));
}

// Check that the combat hit ledger gates the attack the AI intends.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(the_combat_hit_ledger_gates_the_attack_the_ai_intends) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{10, 0});

    // Combat says this victim was hit moments ago and is not due again.
    HitCooldowns hits;
    hits.arm(player, sim.now + 5000.0);
    sim.world.add<HitCooldowns>(mob, hits);

    sim.tickIntent(40);
    CHECK_EQ(sim.totalAttacks, std::uint64_t(0));
    CHECK_NEAR(sim.brainOf(mob).lastAttackMillis, 0.0, 1e-12);
}

// ---------------------------------------------------------------------------
// Level of detail
// ---------------------------------------------------------------------------

/// Just past the default screen's streamed box, on x: what no default flower
/// at kOrigin sees.
const double kUnseenReach = ViewBox{}.half.x;

// Check that a mob no flower sees neither thinks nor moves.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_no_flower_sees_neither_thinks_nor_moves) {
    CHECK(contentReady());
    Sim sim;
    const Entity near = sim.spawnMob("soldier_ant", kOrigin + Vec2{100, 0});
    const Vec2 farAt = kOrigin + Vec2{kUnseenReach + 500.0, 0};
    const Entity far = sim.spawnMob("soldier_ant", farAt);
    sim.spawnPlayer(kOrigin);

    sim.tick(10);
    CHECK_EQ(sim.totalConsidered, std::uint64_t(20));
    // Every tick of the far one's, and none of the near one's.
    CHECK_EQ(sim.totalSkipped, std::uint64_t(10));
    CHECK(sim.velocityOf(near).length() > 0.0);
    // Not slowed: held exactly where it was put.
    CHECK_NEAR(sim.velocityOf(far).length(), 0.0, 1e-12);
    CHECK_NEAR(distance(sim.positionOf(far), farAt), 0.0, 1e-12);
}

// Check that a mob whose body reaches into a streamed box is seen.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_whose_body_reaches_into_a_streamed_box_is_seen) {
    CHECK(contentReady());
    Sim sim;
    // Centre outside the box, edge of the body inside it.
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const double radius = sim.world.get<Body>(mob).radius;
    CHECK(radius > 2.0);
    sim.world.get<Transform>(mob).position = kOrigin + Vec2{kUnseenReach + radius * 0.5, 0};
    sim.spawnPlayer(kOrigin);

    sim.tick(5);
    CHECK_EQ(sim.totalSkipped, std::uint64_t(0));
}

// Check that a boss thinks every tick however far from everybody it stands.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_boss_thinks_every_tick_however_far_from_everybody_it_stands) {
    // Super and up is always loaded: announced to the whole server and
    // raided, it keeps living wherever it stands.
    CHECK(contentReady());
    Sim sim;
    const Vec2 away = kOrigin + Vec2{kUnseenReach + 500.0, 0};
    sim.spawnMob("soldier_ant", away);                    // scenery, at the same spot
    sim.spawnMob("soldier_ant", away + Vec2{200, 0}, Rarity::Super);
    sim.spawnPlayer(kOrigin);

    sim.tick(10);
    CHECK_EQ(sim.totalConsidered, std::uint64_t(20));
    // Every tick of the ordinary mob's, and not one of the boss's.
    CHECK_EQ(sim.totalSkipped, std::uint64_t(10));
}

// Check that an empty activity field is permissive not a freeze.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_empty_activity_field_is_permissive_not_a_freeze) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{100, 0});
    sim.autoActive = false;
    sim.active.clear();

    sim.tick(10);
    // An EMPTY activity field means "everything is active", exactly as the
    // reference's MobActivityField does -- with nobody connected the tick
    // early-returns anyway, and a test or bench that forgets to publish the
    // players must see unmodified behaviour rather than a world at a fifth
    // speed. Only a field that HAS players and does not list this one throttles
    // (see mobs_further_than_the_active_radius_think_one_tick_in_five).
    CHECK_EQ(sim.totalSkipped, std::uint64_t(0));
    CHECK_EQ(sim.brainOf(mob).target, player);
    CHECK(sim.velocityOf(mob).length() > 0.0);
}

// ---------------------------------------------------------------------------
// Segmented bodies
// ---------------------------------------------------------------------------

// Check that segments trail the one ahead at their spacing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(segments_trail_the_one_ahead_at_their_spacing) {
    CHECK(contentReady());
    Sim sim;
    const Entity head = sim.spawnMob("centipede", kOrigin);
    const Entity first = sim.spawnMob("centipede_body", kOrigin + Vec2{10, 0});
    const Entity second = sim.spawnMob("centipede_body", kOrigin + Vec2{20, 0});
    link(sim, head, NULL_ENTITY, 40.0);
    link(sim, first, head, 40.0);
    link(sim, second, first, 40.0);
    sim.spawnPlayer(kOrigin + Vec2{200, 0});

    // Between intent and movement the chain is exact: each segment sits on the
    // one ahead's CURRENT position, and the walk is head-first so `second` sees
    // `first` already placed.
    sim.tickIntent();
    CHECK_NEAR(sim.gap(first, head), 40.0, 1e-9);
    CHECK_NEAR(sim.gap(second, first), 40.0, 1e-9);
    CHECK(sim.world.get<BodySegment>(head).head);
    CHECK_EQ(sim.world.get<BodySegment>(head).behind, first);
    CHECK_EQ(sim.world.get<BodySegment>(first).behind, second);
    CHECK_EQ(sim.world.get<BodySegment>(second).behind, NULL_ENTITY);

    // And once the head is moving, the body follows without stretching.
    sim.tick(40);
    CHECK_NEAR(sim.gap(first, head), 40.0, 6.0);
    CHECK_NEAR(sim.gap(second, first), 40.0, 6.0);
}

// Check that a segment on top of its leader unfolds instead of producing nan.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_segment_on_top_of_its_leader_unfolds_instead_of_producing_nan) {
    CHECK(contentReady());
    Sim sim;
    const Entity head = sim.spawnMob("centipede", kOrigin);
    const Entity first = sim.spawnMob("centipede_body", kOrigin);   // exactly coincident
    link(sim, head, NULL_ENTITY, 40.0);
    link(sim, first, head, 40.0);
    sim.spawnPlayer(kOrigin + Vec2{200, 0});

    sim.tickIntent();
    CHECK(std::isfinite(sim.positionOf(first).x));
    CHECK(std::isfinite(sim.positionOf(first).y));
    CHECK_NEAR(sim.gap(first, head), 40.0, 1e-9);
}

// Check that a segment with no spacing falls back to its own body.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_segment_with_no_spacing_falls_back_to_its_own_body) {
    CHECK(contentReady());
    Sim sim;
    const Entity head = sim.spawnMob("centipede", kOrigin);
    const Entity first = sim.spawnMob("centipede_body", kOrigin + Vec2{5, 0});
    link(sim, head, NULL_ENTITY, 0.0);
    link(sim, first, head, 0.0);
    sim.spawnPlayer(kOrigin + Vec2{200, 0});

    sim.tickIntent();
    const double radius = sim.world.get<Body>(first).radius;
    CHECK_NEAR(sim.gap(first, head), radius * kSegmentSpacingPerRadius, 1e-9);
}

// Check that a decapitated segment is promoted and keeps its own tail.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_decapitated_segment_is_promoted_and_keeps_its_own_tail) {
    CHECK(contentReady());
    Sim sim;
    const Entity head = sim.spawnMob("centipede", kOrigin);
    const Entity first = sim.spawnMob("centipede_body", kOrigin + Vec2{40, 0});
    const Entity second = sim.spawnMob("centipede_body", kOrigin + Vec2{80, 0});
    link(sim, head, NULL_ENTITY, 40.0);
    link(sim, first, head, 40.0);
    link(sim, second, first, 40.0);
    sim.spawnPlayer(kOrigin + Vec2{200, 0});
    sim.tickIntent();

    sim.world.destroy(head);
    sim.tickIntent();
    CHECK(sim.world.get<BodySegment>(first).head);
    CHECK_EQ(sim.world.get<BodySegment>(first).ahead, NULL_ENTITY);
    CHECK(!sim.world.get<BodySegment>(second).head);
    CHECK_EQ(sim.world.get<BodySegment>(second).ahead, first);
    CHECK_EQ(sim.totalPromotions, std::uint64_t(1));

    // The promoted half is an animal again: it steers under its own AI.
    sim.tick(30);
    CHECK(sim.velocityOf(first).length() > 0.0);
    CHECK_NEAR(sim.gap(second, first), 40.0, 6.0);
}

// Check that a segment behind a corpse is promoted before the reaper runs.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_segment_behind_a_corpse_is_promoted_before_the_reaper_runs) {
    CHECK(contentReady());
    Sim sim;
    const Entity head = sim.spawnMob("centipede", kOrigin);
    const Entity first = sim.spawnMob("centipede_body", kOrigin + Vec2{40, 0});
    link(sim, head, NULL_ENTITY, 40.0);
    link(sim, first, head, 40.0);
    sim.spawnPlayer(kOrigin + Vec2{200, 0});

    // Dead, but not yet destroyed -- the state every system sees mid-tick.
    sim.world.add<Dead>(head, Dead{NULL_ENTITY});
    sim.tickIntent();
    CHECK(sim.world.get<BodySegment>(first).head);
    CHECK_EQ(sim.totalPromotions, std::uint64_t(1));
}

// Check that a cycle in the chain is cut rather than walked forever.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_cycle_in_the_chain_is_cut_rather_than_walked_forever) {
    CHECK(contentReady());
    Sim sim;
    const Entity a = sim.spawnMob("centipede_body", kOrigin);
    const Entity b = sim.spawnMob("centipede_body", kOrigin + Vec2{40, 0});
    link(sim, a, b, 40.0);
    link(sim, b, a, 40.0);
    sim.spawnPlayer(kOrigin + Vec2{200, 0});

    // No head exists, so nothing roots the walk; both are promoted instead.
    sim.tickIntent();
    CHECK(sim.world.get<BodySegment>(a).head);
    CHECK(sim.world.get<BodySegment>(b).head);
    CHECK_EQ(sim.totalPromotions, std::uint64_t(2));
}

// Check that two segments claiming one leader do not make the chain a tree.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(two_segments_claiming_one_leader_do_not_make_the_chain_a_tree) {
    CHECK(contentReady());
    Sim sim;
    const Entity head = sim.spawnMob("centipede", kOrigin);
    const Entity first = sim.spawnMob("centipede_body", kOrigin + Vec2{40, 0});
    const Entity rogue = sim.spawnMob("centipede_body", kOrigin + Vec2{0, 40});
    link(sim, head, NULL_ENTITY, 40.0);
    link(sim, first, head, 40.0);
    link(sim, rogue, head, 40.0);
    sim.spawnPlayer(kOrigin + Vec2{200, 0});

    sim.tickIntent();
    const bool oneKept = sim.world.get<BodySegment>(first).head != sim.world.get<BodySegment>(rogue).head;
    CHECK(oneKept);
    CHECK_EQ(sim.totalPromotions, std::uint64_t(1));
}

// Check that a distant chain is still walked so it is never mistaken for a cycle.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_distant_chain_is_still_walked_so_it_is_never_mistaken_for_a_cycle) {
    CHECK(contentReady());
    Sim sim;
    const Vec2 away = kOrigin + Vec2{kUnseenReach + 1000.0, 0};
    const Entity head = sim.spawnMob("centipede", away);
    const Entity first = sim.spawnMob("centipede_body", away + Vec2{40, 0});
    link(sim, head, NULL_ENTITY, 40.0);
    link(sim, first, head, 40.0);
    sim.spawnPlayer(kOrigin);

    sim.tickIntent(5);
    CHECK(!sim.world.get<BodySegment>(first).head);
    CHECK_EQ(sim.world.get<BodySegment>(first).ahead, head);
    CHECK_EQ(sim.totalPromotions, std::uint64_t(0));
    // Skipped, so nothing moved.
    CHECK_NEAR(distance(sim.positionOf(first), away + Vec2{40, 0}), 0.0, 1e-12);
}

// ---------------------------------------------------------------------------
// Nests
// ---------------------------------------------------------------------------

namespace {

// Create the nest.
// Time O(bytes + items + slots), space O(bytes + slots).
Entity makeNest(Sim& sim, const char* childId, int maxAlive, int rarityOffset,
                Rarity rarity = Rarity::Rare) {
    const Entity nest = sim.spawnMob("ant_hole", kOrigin, rarity);
    sim.brainOf(nest).kind = AiKind::Stationary;

    Spawner spawner;
    spawner.childConfigIndex = content().mobIndex(childId);
    spawner.rarityOffset = rarityOffset;
    spawner.intervalMillis = 200.0;
    spawner.nextSpawnMillis = 0.0;
    spawner.childLifetimeMillis = 8000.0;
    spawner.maxAlive = maxAlive;
    sim.world.add<Spawner>(nest, spawner);
    return nest;
}

/// One escort on `nest`'s brood list, as SpawnSystem::runNests would have put
/// it there. The AI spawns nothing; all it does with the list is prune it.
/// Add the escort.
/// Time O(1), space O(1) (amortized).
Entity addEscort(Sim& sim, Entity nest) {
    const Entity child = sim.world.create();
    sim.world.add<MobTag>(child);
    sim.world.add<Transform>(child, Transform{kOrigin + Vec2{200, 0}, 0.0});
    sim.world.get<Spawner>(nest).children.push_back(child);
    return child;
}

} // namespace

// Check that a nests brood never counts a corpse or a gone escort.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_nests_brood_never_counts_a_corpse_or_a_gone_escort) {
    CHECK(contentReady());
    Sim sim;
    const Entity nest = makeNest(sim, "baby_ant", 3, 0);
    sim.spawnPlayer(kOrigin + Vec2{100, 0});
    const Entity standing = addEscort(sim, nest);
    const Entity tagged = addEscort(sim, nest);
    const Entity destroyed = addEscort(sim, nest);

    // One escort is tagged dead (still in the world, not yet reaped), another
    // is destroyed outright. Neither may go on occupying one of the slots
    // SpawnSystem::runNests counts against maxAlive.
    sim.world.add<Dead>(tagged, Dead{NULL_ENTITY});
    sim.world.destroy(destroyed);

    sim.tick();
    const std::vector<Entity>& brood = sim.world.get<Spawner>(nest).children;
    CHECK_EQ(brood.size(), std::size_t(1));
    if (!brood.empty()) CHECK_EQ(brood.front(), standing);
}

// Check that a dying nest releases its brood rather than taking it along.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dying_nest_releases_its_brood_rather_than_taking_it_along) {
    CHECK(contentReady());
    Sim sim;
    const Entity nest = makeNest(sim, "baby_ant", 3, 0);
    sim.spawnPlayer(kOrigin + Vec2{100, 0});
    std::vector<Entity> brood;
    for (int i = 0; i < 3; ++i) brood.push_back(addEscort(sim, nest));

    sim.world.add<Dead>(nest, Dead{NULL_ENTITY});
    sim.tick(10);
    CHECK(sim.world.get<Spawner>(nest).children.empty());
    for (const Entity child : brood) CHECK(sim.world.isAlive(child));
}

// Check that a big nests escorts are leashed from its rim not its centre.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_big_nests_escorts_are_leashed_from_its_rim_not_its_centre) {
    // An ultra server is 630 units in radius. Measured from its centre, the
    // 600-unit leash lies INSIDE its own body: every glitch it spawned marched
    // straight back into the middle of it and could never get out again.
    CHECK(contentReady());
    Sim sim;
    const Entity server = sim.spawnMob("server", kOrigin, Rarity::Ultra);
    sim.brainOf(server).kind = AiKind::Stationary;
    const double rim = sim.world.get<Body>(server).radius;
    CHECK(rim > kSummonRetreatRadius);

    // Where the spawner puts an escort: just clear of the body.
    const Entity glitch = sim.spawnMob("glitch", kOrigin + Vec2{rim + 60.0, 0}, Rarity::Ultra);
    sim.world.add<HoleTether>(glitch, HoleTether{server, kOrigin, false});
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{rim + 350.0, 0});

    sim.tick(25);
    CHECK_EQ(sim.brainOf(glitch).target, player);
    CHECK(!sim.world.get<HoleTether>(glitch).returning);
    CHECK(sim.gap(glitch, server) > rim);

    // Dragged well past the leash it still gives up and walks home -- to the
    // rim, where it can defend from, and not into the middle of the body.
    sim.world.destroy(player);
    sim.world.get<Transform>(glitch).position = kOrigin + Vec2{rim + kSummonRetreatRadius + 200.0, 0};
    sim.tick(1);
    CHECK(sim.world.get<HoleTether>(glitch).returning);
    for (int i = 0; i < 500 && sim.world.get<HoleTether>(glitch).returning; ++i) sim.tick(1);
    CHECK(!sim.world.get<HoleTether>(glitch).returning);
    CHECK(sim.gap(glitch, server) > rim);
    CHECK(sim.gap(glitch, server) < rim + kSummonArriveDistance + 20.0);
}

// ---------------------------------------------------------------------------
// Robustness
// ---------------------------------------------------------------------------

// Check that a slow reduces the speed the mob asks for.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_slow_reduces_the_speed_the_mob_asks_for) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);    // gardn's 0.95
    sim.spawnPlayer(kOrigin + Vec2{280, 0});

    sim.tickIntent(30);
    const double full = sim.velocityOf(mob).length();
    CHECK_NEAR(full, 0.95 * kPlayerMaxSpeed, 1.0);

    Afflictions slow;
    slow.slowFactor = 0.5;
    slow.slowUntilMillis = sim.now + 60000.0;
    sim.world.add<Afflictions>(mob, slow);
    sim.tickIntent(30);
    CHECK_NEAR(sim.velocityOf(mob).length(), 0.95 * kPlayerMaxSpeed * 0.5, 1.0);
}

// Check that a mob type outside the content tables is inert rather than undefined.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_type_outside_the_content_tables_is_inert_rather_than_undefined) {
    CHECK(contentReady());
    Sim sim;
    const Entity e = sim.world.create();
    sim.world.add<MobTag>(e);
    sim.world.add<Transform>(e, Transform{kOrigin, 0.0});
    sim.world.add<Motion>(e, Motion{Vec2{50, 50}});
    sim.world.add<Body>(e, Body{20.0, 1.0});
    sim.world.add<MobType>(e, MobType{60000, Rarity::Common, 1.0});
    MobAi brain;
    brain.kind = AiKind::Hostile;
    brain.aggroRange = 400.0;
    sim.world.add<MobAi>(e, brain);
    sim.spawnPlayer(kOrigin + Vec2{100, 0});

    sim.tick(60);
    // It thought, it found the player, and it was given nothing to move with:
    // the velocity it started with decays away and none replaces it.
    CHECK(sim.brainOf(e).target != NULL_ENTITY);
    CHECK_NEAR(sim.velocityOf(e).length(), 0.0, 1e-6);
}

// Check that a pet is not steered by the wild mob AI.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pet_is_not_steered_by_the_wild_mob_ai) {
    CHECK(contentReady());
    Sim sim;
    const Entity pet = sim.spawnMob("soldier_ant", kOrigin);
    sim.world.add<Pet>(pet, Pet{NULL_ENTITY, 0});
    sim.spawnPlayer(kOrigin + Vec2{100, 0});

    sim.tick(20);
    // The wild pass never sees it -- a pet is on the pet query, and the two do
    // not overlap.
    CHECK_EQ(sim.totalConsidered, std::uint64_t(0));
    // And it does not hunt the flower standing next to it: a pet's target is a
    // wild MOB, and there is not one in this world.
    CHECK_EQ(sim.brainOf(pet).target, NULL_ENTITY);
    // An ownerless pet is not frozen either -- the reference wanders it, at
    // the wander step rather than a chase -- so it drifts around where it was
    // rather than closing on the player.
    CHECK(distance(sim.positionOf(pet), kOrigin) < kEnemyWanderRange * 2.0);
}

// Check that a sandstorm pet past its leash comes home rather than vanishing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sandstorm_pet_past_its_leash_comes_home_rather_than_vanishing) {
    CHECK(contentReady());
    Sim sim;
    const Entity owner = sim.spawnPlayer(kOrigin);
    // Off the owner's screen entirely, which is where it used to be destroyed.
    const Entity storm = sim.spawnMob("sandstorm", kOrigin + Vec2{kViewportWidth, 0});
    sim.world.add<Pet>(storm, Pet{owner, 0});

    sim.tick();
    CHECK(sim.world.isAlive(storm));
    CHECK(sim.brainOf(storm).petReturning);
    CHECK(sim.velocityOf(storm).x < 0.0);

    int ticks = 0;
    while (sim.gap(storm, owner) >= kSandstormPetHomeDistance && ticks < 400) {
        sim.tick();
        ++ticks;
    }
    CHECK(sim.world.isAlive(storm));
    CHECK(sim.gap(storm, owner) < kSandstormPetHomeDistance);
    // Home it shadows the owner again, and a motionless owner has nothing to
    // shadow -- so it settles rather than orbiting.
    sim.tick();
    CHECK(!sim.brainOf(storm).petReturning);
    CHECK_NEAR(sim.velocityOf(storm).length(), 0.0, 1e-9);
}

// Check that a sandstorm pet pulls ahead of a running owner but stays on its leash.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sandstorm_pet_pulls_ahead_of_a_running_owner_but_stays_on_its_leash) {
    CHECK(contentReady());
    Sim sim;
    const Entity owner = sim.spawnPlayer(kOrigin);
    const Entity storm = sim.spawnMob("sandstorm", kOrigin + Vec2{50, 0});
    sim.world.add<Pet>(storm, Pet{owner, 0});

    // Thirty seconds flat out: long enough to have pulled away six times over
    // under the old drift, and to have lapped the leash several times now.
    const int ticks = static_cast<int>(30.0 / net::kTickSeconds);
    double farthest = 0.0;
    bool turned = false;
    for (int i = 0; i < ticks; ++i) {
        sim.world.get<Motion>(owner).velocity = Vec2{kPlayerMaxSpeed, 0};
        sim.tick();
        if (!sim.world.isAlive(storm)) break;
        farthest = std::max(farthest, sim.gap(storm, owner));
        turned = turned || sim.brainOf(storm).petReturning;
    }
    CHECK(sim.world.isAlive(storm));
    CHECK(turned);
    // One tick's travel is all it may overshoot the leash by before turning.
    const double step = kPlayerMaxSpeed * kSandstormPetReturnSpeedFactor * net::kTickSeconds;
    CHECK(farthest <= kSandstormPetLeash + step);
    CHECK(farthest < kViewportHeight * 0.5);
}

// Check that storm pets stay side by side however many there are.
// Time O(setup + ticks * tickCost), space O(state).
TEST(storm_pets_stay_side_by_side_however_many_there_are) {
    CHECK(contentReady());
    // A few small ones, a crowd too big for the plain leash, and a full thirty.
    struct Crowd { int count; double radius; };
    for (const Crowd crowd : {Crowd{4, 44.0}, Crowd{8, 220.0}, Crowd{30, 130.0}}) {
        for (const bool walking : {false, true}) {
            Sim sim;
            MovementSystem movement;
            const Entity owner = sim.spawnPlayer(kOrigin);
            sim.world.add<PlayerInput>(owner);
            sim.world.add<Knockback>(owner);
            sim.world.add<Afflictions>(owner);
            std::vector<Entity> storms;
            for (int i = 0; i < crowd.count; ++i) {
                // Hatched in a heap.
                const Entity storm =
                    sim.spawnMob("sandstorm", kOrigin + Vec2::fromAngle(i * 1.0, 20.0 + i * 5.0), Rarity::Ultra);
                sim.world.get<Body>(storm).radius = crowd.radius;
                sim.world.get<Faction>(storm).team = Team::Players;
                sim.world.add<Pet>(storm, Pet{owner, 0});
                storms.push_back(storm);
            }
            double deepest = 0.0;
            int turnedHome = 0;
            for (int i = 0; i < 12 * net::kTicksPerSecond; ++i) {
                if (walking) {
                    PlayerInput& input = sim.world.get<PlayerInput>(owner);
                    input.current.moveStrength = 1.0;
                    input.current.moveAngle = std::floor(i * net::kTickSeconds / 1.5) * 1.9;
                }
                sim.tickIntent();
                movement.run(sim.world, sim.terrain, sim.now, net::kTickSeconds);
                if (i < 6 * net::kTicksPerSecond) continue;
                for (std::size_t a = 0; a < storms.size(); ++a) {
                    if (sim.brainOf(storms[a]).petReturning) ++turnedHome;
                    CHECK(sim.gap(storms[a], owner) <= kSandstormPetCrowdMax + 100.0);
                    for (std::size_t b = a + 1; b < storms.size(); ++b) {
                        deepest = std::max(deepest, 1.0 - sim.gap(storms[a], storms[b]) / (2.0 * crowd.radius));
                    }
                }
            }
            // They lean on each other as any two mobs do, and never pile up.
            CHECK(deepest < 0.5);
            // Standing still, nobody is forever shoved out and running back.
            if (!walking) CHECK_EQ(turnedHome, 0);
        }
    }
}

// Check that a pet fights the wild mob nearest its owner not itself.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pet_fights_the_wild_mob_nearest_its_owner_not_itself) {
    CHECK(contentReady());
    Sim sim;
    const Entity owner = sim.spawnPlayer(kOrigin);
    const Entity pet = sim.spawnMob("soldier_ant", kOrigin + Vec2{400, 0});
    sim.world.add<Pet>(pet, Pet{owner, 0});
    // Right beside the pet, but further from the flower than the other one.
    const Entity byPet = sim.spawnMob("rock", kOrigin + Vec2{450, 0});
    const Entity byOwner = sim.spawnMob("rock", kOrigin + Vec2{-200, 0});
    (void)byPet;

    sim.tick();
    CHECK_EQ(sim.brainOf(pet).target, byOwner);
    // And it chases it on the wild one's pursuit.
    CHECK(sim.velocityOf(pet).x < 0.0);
}

// Check that a pet goes for a target dummy but never the oracle.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pet_goes_for_a_target_dummy_but_never_the_oracle) {
    // A target dummy stands on the hostiles' side to be hit -- a pet included,
    // whose bites its DPS line counts. The players' own NPCs are left alone.
    CHECK(contentReady());
    Sim sim;
    const Entity owner = sim.spawnPlayer(kOrigin);
    const Entity pet = sim.spawnMob("soldier_ant", kOrigin + Vec2{400, 0});
    sim.world.add<Pet>(pet, Pet{owner, 0});
    // Get the NPC.
    // Callback time O(1), space O(1).
    const auto npc = [&](Vec2 at, Team side) {
        const Entity e = sim.world.create();
        sim.world.add<NpcTag>(e);
        sim.world.add<Faction>(e, Faction{side, false});
        sim.world.add<Transform>(e, Transform{at, 0.0});
        sim.world.add<Body>(e, Body{40.0, 1.0});
        sim.world.add<Health>(e, Health{1000, 1000});
        return e;
    };
    const Entity oracle = npc(kOrigin + Vec2{-100, 0}, Team::Players);
    const Entity dummy = npc(kOrigin + Vec2{-300, 0}, Team::Hostiles);
    (void)oracle;
    sim.tick();
    CHECK_EQ(sim.brainOf(pet).target, dummy);
}

// Check that a pet switches to a mob that comes nearer its owner.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pet_switches_to_a_mob_that_comes_nearer_its_owner) {
    CHECK(contentReady());
    Sim sim;
    const Entity owner = sim.spawnPlayer(kOrigin);
    const Entity pet = sim.spawnMob("soldier_ant", kOrigin + Vec2{100, 0});
    sim.world.add<Pet>(pet, Pet{owner, 0});
    const Entity first = sim.spawnMob("rock", kOrigin + Vec2{500, 0});
    sim.tick();
    CHECK_EQ(sim.brainOf(pet).target, first);

    // Inside the margin it keeps its fight; well inside it, it switches.
    const Entity close = sim.spawnMob("rock", kOrigin + Vec2{0, 500.0 - kPetRetargetMargin * 0.5});
    sim.tick();
    CHECK_EQ(sim.brainOf(pet).target, first);
    sim.world.get<Transform>(close).position = kOrigin + Vec2{0, 200};
    sim.tick();
    CHECK_EQ(sim.brainOf(pet).target, close);
}

// Check that a pet off its owners screen drops its fight and walks back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pet_off_its_owners_screen_drops_its_fight_and_walks_back) {
    CHECK(contentReady());
    for (const char* id : {"soldier_ant", "ladybug"}) {
        Sim sim;
        const Entity owner = sim.spawnPlayer(kOrigin);
        const Entity pet = sim.spawnMob(id, kOrigin + Vec2{kViewportWidth, 0});
        sim.world.add<Pet>(pet, Pet{owner, 0});

        sim.tick();
        // A passive one used to be retired here; now every pet walks back.
        CHECK(sim.world.isAlive(pet));
        CHECK(sim.brainOf(pet).petReturning);
        CHECK_EQ(sim.brainOf(pet).target, NULL_ENTITY);
        CHECK(sim.velocityOf(pet).x < 0.0);

        CHECK(sim.world.isAlive(pet));
        int ticks = 0;
        while (sim.brainOf(pet).petReturning && ticks < 1200) {
            sim.tick();
            ++ticks;
        }
        CHECK(!sim.brainOf(pet).petReturning);
        CHECK(sim.gap(pet, owner) < kPetHomeDistance);
        CHECK(!sim.brainOf(pet).petRecall);
    }
}

// Check that a pet behind a wall is stuck rather than teleported or recalled.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pet_behind_a_wall_is_stuck_rather_than_teleported_or_recalled) {
    CHECK(contentReady());
    Sim sim;
    const int wallTx = Terrain::toTileCoord(kOrigin.x) + 3;
    for (int ty = 0; ty < kTilesPerAxis; ++ty) sim.terrain.setTile(wallTx, ty, Tile::Solid);
    const Entity owner = sim.spawnPlayer(kOrigin);
    const Vec2 start = kOrigin + Vec2{kViewportWidth, 0};
    const Entity pet = sim.spawnMob("soldier_ant", start);
    sim.world.add<Pet>(pet, Pet{owner, 0});
    CHECK(sim.terrain.segmentBlocked(start, kOrigin, Realm::Overworld));

    // The stand-in movement ignores walls, so the wall's hold is played by
    // putting the pet back where it was after every tick.
    const double step = sim.world.get<Body>(pet).radius + 50.0;
    for (int i = 0; i < static_cast<int>(2.0 * kPetTrappedMillis / net::kTickMillis); ++i) {
        sim.tick();
        CHECK(distance(sim.positionOf(pet), start) < step);
        sim.world.get<Transform>(pet).position = start;
    }
    CHECK(sim.brainOf(pet).petReturning);
    CHECK(!sim.brainOf(pet).petRecall);
    // Still pushing at its owner, into the wall.
    CHECK(sim.velocityOf(pet).x < 0.0);
}

// Check that a pet trapped in sight of its owner is flagged for recall.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pet_trapped_in_sight_of_its_owner_is_flagged_for_recall) {
    CHECK(contentReady());
    Sim sim;
    const Entity owner = sim.spawnPlayer(kOrigin);
    const Vec2 start = kOrigin + Vec2{kViewportWidth, 0};
    const Entity pet = sim.spawnMob("soldier_ant", start);
    sim.world.add<Pet>(pet, Pet{owner, 0});

    // Held in place with a clear line to its owner: it is getting nowhere.
    const int trapped = static_cast<int>(kPetTrappedMillis / net::kTickMillis);
    for (int i = 0; i < trapped - 5; ++i) {
        sim.tick();
        sim.world.get<Transform>(pet).position = start;
    }
    CHECK(!sim.brainOf(pet).petRecall);
    for (int i = 0; i < 10; ++i) {
        sim.tick();
        sim.world.get<Transform>(pet).position = start;
    }
    CHECK(sim.brainOf(pet).petRecall);
}

namespace {

/// Puts a cursor of `tier` on `owner`, its pointer `aimDistance` out along
/// `aimAngle` -- what the petal pass and handleInput would leave there.
/// Wear the cursor.
/// Time O(1), space O(1).
void wearCursor(Sim& sim, Entity owner, Rarity tier, double aimAngle, std::uint16_t aimDistance) {
    PlayerModifiers& mods = sim.world.get<PlayerModifiers>(owner);
    mods.controlsPets = true;
    mods.petControlRarity = tier;
    net::InputFrame& input = sim.world.ensure<PlayerInput>(owner).current;
    input.aimAngle = aimAngle;
    input.aimDistance = aimDistance;
}

} // namespace

// Check that a worn cursor walks pets at or below its tier to the pointer.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_worn_cursor_walks_pets_at_or_below_its_tier_to_the_pointer) {
    CHECK(contentReady());
    Sim sim;
    const Entity owner = sim.spawnPlayer(kOrigin);
    wearCursor(sim, owner, Rarity::Rare, 0.0, 500);
    const Entity below = sim.spawnMob("soldier_ant", kOrigin + Vec2{0, 200}, Rarity::Uncommon);
    const Entity level = sim.spawnMob("soldier_ant", kOrigin + Vec2{0, -200}, Rarity::Rare);
    const Entity above = sim.spawnMob("soldier_ant", kOrigin + Vec2{-200, 200}, Rarity::Epic);
    sim.world.add<Pet>(below, Pet{owner, 0});
    sim.world.add<Pet>(level, Pet{owner, 0});
    sim.world.add<Pet>(above, Pet{owner, 0});
    // A wild mob by the owner: the pet ABOVE the cursor's tier goes for it,
    // and the ones at its tier or below walk past it to the pointer (user's
    // rule, 2026-12-02 -- a pet at the cursor's own tier used to fight).
    const Entity prey = sim.spawnMob("rock", kOrigin + Vec2{-300, 0});

    sim.tick(300);
    CHECK(distance(sim.positionOf(below), kOrigin + Vec2{500, 0}) < 15.0);
    CHECK(distance(sim.positionOf(level), kOrigin + Vec2{500, 0}) < 30.0);
    CHECK_EQ(sim.brainOf(below).target, NULL_ENTITY);
    CHECK_EQ(sim.brainOf(level).target, NULL_ENTITY);
    CHECK_EQ(sim.brainOf(above).target, prey);

    // It follows the pointer when the pointer moves, and settles on it.
    wearCursor(sim, owner, Rarity::Rare, kPi * 0.5, 300);
    sim.tick(300);
    CHECK(distance(sim.positionOf(below), kOrigin + Vec2{0, 300}) < 15.0);
    CHECK(sim.velocityOf(below).length() < 15.0);
}

// Check that a cursor pointer is held to the screen its owner claims.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_cursor_pointer_is_held_to_the_screen_its_owner_claims) {
    CHECK(contentReady());
    Sim sim;
    const Entity owner = sim.spawnPlayer(kOrigin);
    // A client naming a point across the map.
    wearCursor(sim, owner, Rarity::Rare, 0.0, 60000);
    const Entity pet = sim.spawnMob("soldier_ant", kOrigin, Rarity::Common);
    sim.world.add<Pet>(pet, Pet{owner, 0});

    // No claim on record is the default screen.
    sim.tick(600);
    CHECK(std::abs(sim.positionOf(pet).x - (kOrigin.x + kViewportWidth * 0.5)) < 15.0);
    CHECK(!sim.brainOf(pet).petReturning);

    // A zoomed-out player sees further, so it points further -- past the box
    // an uncontrolled pet is called home from, without being called home.
    sim.world.add<PlayerLocation>(owner, PlayerLocation{Vec2{2400, 1350}});
    sim.tick(600);
    CHECK(std::abs(sim.positionOf(pet).x - (kOrigin.x + 1200.0)) < 15.0);
    CHECK(!sim.brainOf(pet).petReturning);

    // Taking the cursor off hands the pet back to its own rules, which walk
    // it home from there.
    sim.world.get<PlayerModifiers>(owner).controlsPets = false;
    sim.tick();
    CHECK(sim.brainOf(pet).petReturning);
    CHECK(sim.velocityOf(pet).x < 0.0);
}

// Check that a summoned centipedes body follows it and goes with it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_summoned_centipedes_body_follows_it_and_goes_with_it) {
    CHECK(contentReady());
    Sim sim;
    const Entity owner = sim.spawnPlayer(kOrigin);
    const Entity head = sim.spawnMob("centipede", kOrigin + Vec2{kViewportWidth, 0});
    sim.world.add<Pet>(head, Pet{owner, 0});
    link(sim, head, NULL_ENTITY, 0.0);
    sim.world.get<BodySegment>(head).chainHead = head;
    std::vector<Entity> body;
    Entity ahead = head;
    for (int i = 1; i <= 3; ++i) {
        const Entity segment =
            sim.spawnMob("centipede_body", kOrigin + Vec2{kViewportWidth + 60.0 * i, 0});
        sim.world.add<Pet>(segment, Pet{owner, 0});
        link(sim, segment, ahead, 60.0);
        sim.world.get<BodySegment>(segment).chainHead = head;
        body.push_back(segment);
        ahead = segment;
    }

    // The head walks home; the body is carried along behind it rather than
    // each segment walking home on its own.
    sim.tick(30);
    CHECK(sim.brainOf(head).petReturning);
    for (const Entity segment : body) {
        CHECK(!sim.brainOf(segment).petReturning);
        CHECK(sim.world.get<BodySegment>(segment).chainHead == head);
    }
    // Placed at its spacing, give or take the one step the head took after.
    CHECK(distance(sim.positionOf(body.front()), sim.positionOf(head)) <= 60.0 + 20.0);

    // Recalled: the body goes too, rather than turning into three stray pets.
    sim.world.destroy(head);
    sim.tick(5);
    for (const Entity segment : body) CHECK(!sim.world.isAlive(segment));
    CHECK_EQ(sim.totalPromotions, std::uint64_t(0));
}

// Check that a dead mob stops steering.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dead_mob_stops_steering) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{150, 0});
    sim.tick(10);
    CHECK(sim.velocityOf(mob).length() > 0.0);

    sim.world.add<Dead>(mob, Dead{NULL_ENTITY});
    sim.world.get<Motion>(mob).velocity = Vec2{0, 0};
    sim.tick(10);
    CHECK_EQ(sim.totalConsidered, std::uint64_t(10));            // ten from before the death
    CHECK_NEAR(sim.velocityOf(mob).length(), 0.0, 1e-12);
}

// Check that a degenerate time step is a no op.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_degenerate_time_step_is_a_no_op) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{150, 0});
    sim.world.get<Motion>(mob).velocity = Vec2{7, -3};
    sim.rebuildGrid();
    sim.refreshActive();

    CommandBuffer commands(sim.world);
    for (const double step : {0.0, -0.02, std::nan("")}) {
        sim.ai.run(sim.world, sim.terrain, sim.grid, sim.active, sim.now, step, commands);
        CHECK_EQ(sim.ai.stats().considered, std::uint64_t(0));
        CHECK_NEAR(sim.velocityOf(mob).x, 7.0, 1e-12);
        CHECK_NEAR(sim.velocityOf(mob).y, -3.0, 1e-12);
        CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    }
    CHECK(commands.empty());
}

// Check that a mob does not aggro through a wall.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_mob_does_not_aggro_through_a_wall) {
    CHECK(contentReady());
    Sim sim;
    // A solid column of tiles between the two, spanning the mob's whole range.
    const int wallTx = Terrain::toTileCoord(kOrigin.x) + 1;
    for (int ty = 0; ty < kTilesPerAxis; ++ty) sim.terrain.setTile(wallTx, ty, Tile::Solid);

    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    sim.spawnPlayer(Terrain::tileCenter(wallTx + 1, Terrain::toTileCoord(kOrigin.y)));

    sim.tickIntent(10);
    CHECK(sim.totalScans > 0);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
}

// ---------------------------------------------------------------------------
// Volleys
// ---------------------------------------------------------------------------

namespace {

/// The one shot a volley left in the world, or NULL_ENTITY while the shooter
/// is still on cooldown.
/// Get the first shot.
/// Time O(shots), space O(1).
Entity firstShot(Sim& sim) {
    Query<ProjectileTag, Transform, Body, Motion, Projectile> shots(sim.world);
    Entity found = NULL_ENTITY;
    // Find the matching shot.
    // Callback time O(1), space O(1).
    shots.each([&](Entity e, ProjectileTag&, Transform&, Body&, Motion&, Projectile&) {
        if (found == NULL_ENTITY) found = e;
    });
    return found;
}

/// How many shots a volley has put in the world. Under tickIntent() nothing
/// moves or expires, so this only ever counts up: it is a fire counter.
/// Get the shot count.
/// Time O(shots), space O(1).
int shotCount(Sim& sim) {
    Query<ProjectileTag> shots(sim.world);
    int n = 0;
    // Count matching shots.
    // Callback time O(1), space O(1).
    shots.each([&](Entity, ProjectileTag&) { ++n; });
    return n;
}

/// Ticks until the shooter fires, so the test does not depend on the mob's
/// decision cadence.
/// Fire and catch.
/// Time O(ticks + T), space O(S) (including tick() and firstShot()).
Entity fireAndCatch(Sim& sim, int maxTicks = 200) {
    for (int i = 0; i < maxTicks; ++i) {
        sim.tick();
        const Entity shot = firstShot(sim);
        if (shot != NULL_ENTITY) return shot;
    }
    return NULL_ENTITY;
}

} // namespace

TEST(stinger_spin_is_rolled_once_per_ready_volley) {
    CHECK(contentReady());
    // Identical fights with different seeds. Set the idle flight phase so
    // the first random draw belongs to the first ready attack.
    for (const auto seed : {3, 1, 2}) {
        Sim sim(seed);
        const Entity mob = sim.spawnMob("hornet", kOrigin, Rarity::Super);
        sim.world.add<Wobble>(mob);
        sim.spawnPlayer(kOrigin + Vec2{850, 0});
        Rng rolls(seed);
        for (int attack = 0; attack < 5; ++attack) {
            const bool spin = rolls.chance(kStingerSpinChance);
            const auto before = sim.shots();
            for (int i = 0; i < ticksFor(3) && sim.shots() == before &&
                            sim.brainOf(mob).stingerSpinTick == 0; ++i) {
                sim.tickIntent();
            }
            CHECK_EQ(sim.brainOf(mob).stingerSpinTick < 0, spin);
            CHECK_EQ(sim.shots() - before, spin ? 0u : 1u);
            if (spin) break;
        }
    }
}

TEST(super_stingers_shake_then_fire_from_the_tail_for_exactly_three_turns) {
    CHECK(contentReady());
    for (const char* id : {"hornet", "wasp", "hel_wasp"}) {
        for (bool quiet : {false, true}) {
            Sim sim(1); // A normal attack, a spin and another normal attack.
            const Entity mob = sim.spawnMob(id, kOrigin, Rarity::Super);
            if (quiet) sim.world.add<QuietBoss>(mob);
            const Entity player = sim.spawnPlayer(kOrigin + Vec2{850, 0});
            const auto& spec = content().mob(content().mobIndex(id)).projectile;
            const Rarity grade = quiet ? Rarity::Mythic : Rarity::Ultra;
            const auto ammo = content().petalStats(spec.ammoPetalIndex, grade);
            const auto state = [&] {
                return computeEntityState(sim.world, mob, sim.now - net::kTickMillis);
            };
            std::uint32_t fired = 0;
            sim.ai.allocateNetId = [&] { return ++fired; };
            for (int i = 0; i < ticksFor(9) && !(state() & net::StateStingShaking); ++i)
                sim.tickIntent();
            CHECK(fired > 0);
            CHECK(state() & net::StateStingShaking);
            const auto before = fired;
            double last = sim.angleOf(mob);
            for (int i = 0; i < kStingerShakeTicks; ++i) {
                CHECK(state() & net::StateStingShaking);
                CHECK(!(state() & net::StateUnloaded));
                CHECK_EQ(fired, before);
                CHECK_NEAR(sim.angleOf(mob), last, 1e-9);
                sim.tickIntent();
            }

            // The target can strafe without dragging the muzzle around with it.
            sim.world.get<Transform>(player).position = kOrigin + Vec2{0, 900};
            double turn = 0.0;
            int volleys = 0;
            std::vector<double> bearings;
            Query<Projectile, NetId> shots(sim.world);
            for (int i = 0; i < ticksFor(5); ++i) {
                CHECK(!(state() & net::StateStingShaking));
                const double step = angleDelta(last, sim.angleOf(mob));
                CHECK(step > 0 && step < kPi / 2);
                turn += step;
                last = sim.angleOf(mob);
                const auto previous = before + volleys * spec.count;
                if (fired > previous) {
                    CHECK_EQ(fired - previous, static_cast<unsigned>(spec.count));
                    ++volleys;
                    shots.each([&](Entity e, Projectile& p, NetId& netId) {
                        if (netId.value <= previous) return;
                        CHECK_EQ(p.owner, mob);
                        CHECK_EQ(p.petalConfigIndex, spec.ammoPetalIndex);
                        CHECK(p.rarity == grade);
                        CHECK(sim.world.get<Replicated>(e).rarity == grade);
                        CHECK_NEAR(p.damage, ammo.damage, 1e-8);
                        CHECK_NEAR(sim.world.get<Health>(e).max, ammo.health, 1e-8);
                        CHECK((p.waveAmplitude > 0) == (std::string(id) == "wasp"));
                        const double slot = (netId.value - previous - 1) - (spec.count - 1) * 0.5;
                        const double angle = last + kPi + slot * spec.shotSpacing(spec.count);
                        const double bearing = sim.velocityOf(e).angle();
                        CHECK_NEAR(angleDelta(angle, bearing), 0, 1e-8);
                        // Later passes fill gaps, including between the Hel Wasp's fan shots.
                        for (double prior : bearings)
                            CHECK(std::abs(angleDelta(prior, bearing)) > 0.01);
                        bearings.push_back(bearing);
                    });
                }
                if (state() & net::StateUnloaded) break;
                CHECK(state() & net::StateStingSpinning);
                sim.tickIntent();
            }
            CHECK_NEAR(turn, 3.0 * kTau, 1e-8);
            CHECK_EQ(volleys, 37);
            CHECK_EQ(bearings.size(), static_cast<std::size_t>(volleys * spec.count));
            CHECK(state() & net::StateUnloaded);
            const auto after = fired;
            sim.tickIntent(ticksFor(kStingerAimHoldMillis / 1000.0));
            CHECK(!(state() & net::StateStingSpinning));
            CHECK_NEAR(angleDelta(last, sim.angleOf(mob)), 0, 1e-8);
            CHECK_EQ(fired, after);
            for (int i = 0; i < ticksFor(3) && fired == after; ++i) sim.tickIntent();
            CHECK_EQ(fired - after, static_cast<unsigned>(spec.count));
            shots.each([&](Entity, Projectile& p, NetId& netId) {
                if (netId.value > after) CHECK(p.rarity == Rarity::Super);
            });
        }
    }
}

TEST(stinger_spin_requires_super_or_higher_and_uses_the_boss_rules) {
    CHECK(contentReady());
    for (const char* id : {"hornet", "wasp", "hel_wasp"}) {
        Sim sim;
        const Entity mob = sim.spawnMob(id, kOrigin, Rarity::Ultra);
        sim.spawnPlayer(kOrigin + Vec2{600, 0});
        for (int i = 0; i < ticksFor(12); ++i) {
            sim.tickIntent();
            CHECK_EQ(sim.brainOf(mob).stingerSpinTick, 0);
        }
        CHECK(sim.shots() > 0);
    }
    for (const auto rarity : {Rarity::Super, Rarity::Eternal, Rarity::Apex, Rarity::Universal}) {
        Sim sim(7); // Spin on the opening volley.
        const Entity mob = sim.spawnMob("hornet", kOrigin, rarity);
        const Entity player = sim.spawnPlayer(kOrigin + Vec2{900, 0});
        sim.world.get<Transform>(mob).realm = kWavesRealm;
        sim.world.get<Transform>(player).realm = kWavesRealm;
        if (rarity == Rarity::Universal) {
            sim.world.add<UniversalEvent>(mob, UniversalEvent{mob});
            sim.world.add<UniversalBoss>(mob);
        }
        sim.brainOf(mob).target = player;
        const Entity e = fireAndCatch(sim);
        CHECK(e != NULL_ENTITY);
        if (e == NULL_ENTITY) continue;
        const Rarity expected = rarity == Rarity::Super ? Rarity::Mythic : Rarity::Ultra;
        const auto& p = sim.world.get<Projectile>(e);
        CHECK(p.rarity == expected);
        CHECK_NEAR(p.damage, content().petalStats(p.petalConfigIndex, expected).damage, 1e-8);
    }
}

// Check that a hornets missile inherits the hornets size.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_hornets_missile_inherits_the_hornets_size) {
    CHECK(contentReady());
    Sim sim;
    const Entity hornet = sim.spawnMob("hornet", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{200, 0});

    const Entity shot = fireAndCatch(sim);
    CHECK(shot != NULL_ENTITY);

    // A hornet is not a size-1 mob, so its missiles are not what a size-1
    // shooter of the same tier fires -- which is the whole of "a projectile
    // inherits the size of the entity that spawned it". Derived from the
    // shooter's BODY here for the same reason the server derives it there: it
    // is the one number that already carries both the authored size and the
    // rarity step.
    const std::uint16_t ammo = content().petalIndex("hornet_missile");
    const PetalStats stats = content().petalStats(ammo, Rarity::Common);
    const double ownerScale = sim.world.get<Body>(hornet).radius / kMobBaseRadius;
    const double expected =
        std::max(1.0, stats.size * kProjectileRadiusPerSize * ownerScale / kProjectileSizeDivisor);
    CHECK_NEAR(sim.world.get<Body>(shot).radius, expected, 1e-9);
    // A size-1 shooter's scale is kMobSizeScale[0]; the hornet's own size is
    // really reaching the shot.
    CHECK(std::fabs(ownerScale - kMobSizeScale[0]) > 0.1 * kMobSizeScale[0]);

    // And it is a body, not a token: a mass on the same area scale a mob's
    // uses, and the ammunition's own health as the pool that lets it
    // penetrate.
    CHECK_NEAR(sim.world.get<Body>(shot).mass, projectileMass(expected), 1e-12);
    CHECK_NEAR(sim.world.get<Health>(shot).max, stats.health, 1e-9);
    CHECK(sim.world.has<HitCooldowns>(shot));
}

// Check that a divided mobs piece fires its share of the shot.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_divided_mobs_piece_fires_its_share_of_the_shot) {
    CHECK(contentReady());
    Sim whole;
    whole.spawnMob("hornet", kOrigin);
    whole.spawnPlayer(kOrigin + Vec2{200, 0});
    const Entity full = fireAndCatch(whole);

    Sim divided;
    const Entity piece = divided.spawnMob("hornet", kOrigin);
    divided.world.add<DividedMob>(piece, DividedMob{4});
    divided.spawnPlayer(kOrigin + Vec2{200, 0});
    const Entity share = fireAndCatch(divided);

    CHECK(full != NULL_ENTITY);
    CHECK(share != NULL_ENTITY);
    if (full == NULL_ENTITY || share == NULL_ENTITY) return;
    CHECK(whole.world.get<Projectile>(full).damage > 0.0);
    CHECK_NEAR(divided.world.get<Projectile>(share).damage,
               whole.world.get<Projectile>(full).damage * 0.25, 1e-9);
}

// Check that a stinger shooter comes round before it fires.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_stinger_shooter_comes_round_before_it_fires) {
    CHECK(contentReady());
    Sim sim;
    const Entity hornet = sim.spawnMob("hornet", kOrigin);
    // Inside the hornet's 300-unit aggro range, measured from its centre: with
    // nothing integrating velocity below, a flower out of range never comes
    // into it.
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{250, 0});

    // The INTENT phase only, so nothing but the AI moves anything: the mob
    // stays put and the bearing to the flower stays due east for the whole
    // manoeuvre.
    int ticksTurning = 0;
    Entity shot = NULL_ENTITY;
    for (int i = 0; i < 200 && shot == NULL_ENTITY; ++i) {
        sim.tickIntent();
        shot = firstShot(sim);
        if (shot == NULL_ENTITY) ++ticksTurning;
    }
    CHECK(shot != NULL_ENTITY);
    if (shot == NULL_ENTITY) return;

    // The turn was a MANOEUVRE and not a snap. A hornet on a 2 s cadence gets
    // its first volley on the tick the cooldown allows one, so anything past
    // that tick is time spent coming round.
    CHECK(ticksTurning > 1);

    // Tail on the flower when the missile went, not face.
    const double bearing = (sim.positionOf(player) - sim.positionOf(hornet)).angle();
    const double tail = wrapAngle(sim.angleOf(hornet) + kPi);
    CHECK(std::fabs(angleDelta(tail, bearing)) <= kStingerAimTolerance + 1e-9);
    // Which is to say it is pointing AWAY: the player is due east and the
    // hornet is looking west.
    CHECK(std::cos(sim.angleOf(hornet)) < 0.0);

    // And the missile still goes at the flower, from the stinger end -- just
    // clear of the body along the shot, where the client drew it loaded,
    // rather than out of the mob's middle.
    const Vec2 launch = sim.world.get<Motion>(shot).velocity;
    CHECK(launch.x > 0.0);
    // Measured against the shooter AFTER it has rocked back, so the gap is the
    // muzzle offset plus however much of the recoil cap the volley spent.
    const Vec2 muzzle = sim.world.get<Transform>(shot).position - sim.positionOf(hornet);
    const double radius = sim.world.get<Body>(hornet).radius + sim.world.get<Body>(shot).radius;
    CHECK(muzzle.length() >= radius - 1e-9);
    CHECK(muzzle.length() <= radius + kProjectileMaxRecoil + 1e-9);
    CHECK(muzzle.x > 0.0);
}

// Check that a stinger shooter holds the pose before it shoots.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_stinger_shooter_holds_the_pose_before_it_shoots) {
    CHECK(contentReady());
    Sim sim;
    const Entity hornet = sim.spawnMob("hornet", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{250, 0});

    // Get the bearing.
    // Callback time O(1), space O(1).
    const auto bearing = [&] {
        return (sim.positionOf(player) - sim.positionOf(hornet)).angle();
    };
    // The same measure the volley gate uses: how far the TAIL is off the
    // flower, which is a half turn less the nose's offset.
    // Get the aimed.
    // Callback time O(1), space O(1).
    const auto aimed = [&] {
        return kPi - std::fabs(angleDelta(bearing(), sim.angleOf(hornet))) <=
               kStingerAimTolerance;
    };

    // Up to the tick it comes round -- and nothing fires on the way. This is
    // the OPENING shot of an engagement, whose cooldown expired long before
    // the mob ever saw a flower; it is telegraphed like every other one rather
    // than going off the instant the mob is round.
    int ticksToAim = -1;
    for (int i = 0; i < 200; ++i) {
        sim.tickIntent();
        CHECK_EQ(shotCount(sim), 0);
        if (aimed()) { ticksToAim = i + 1; break; }
    }
    CHECK(ticksToAim > 0);

    // Then it SITS there, still not shooting. The hold is what the drawn mob
    // needs: the client eases toward the server's facing rather than replaying
    // it, so a volley let go on the tick the SERVER comes round leaves a mob
    // the player can see is still side-on. Holding lets that gap decay.
    int ticksHeld = 0;
    for (int i = 0; i < 200; ++i) {
        sim.tickIntent();
        if (shotCount(sim) > 0) break;
        CHECK(aimed());                 // and never drifts off the pose while it waits
        ++ticksHeld;
    }
    CHECK_EQ(shotCount(sim), 1);
    // It really waited, and it waited as long as the constant says.
    CHECK(ticksHeld > 0);
    CHECK_NEAR(ticksHeld * net::kTickMillis, kStingerAimHoldMillis, net::kTickMillis * 2.0);

    // And the constant is long enough to do the job it exists for. Anchored to
    // the CLIENT's ease rather than to itself: the drawn facing closes on the
    // server's exponentially, so a hold of two time constants takes whatever
    // the swing left over down to an eighth of it. Shrink the hold below this
    // -- or speed the swing up without revisiting it -- and the missile starts
    // leaving a mob the player can see is pointing somewhere else again, which
    // is a bug no assertion about the hold matching itself would catch.
    const double clientEaseSeconds = easeTimeConstant(kDefaultInterpolationAmount);
    CHECK(kStingerAimHoldMillis >= 2000.0 * clientEaseSeconds);
}

// Check that a stinger shooter retraces its swing around a moving flower.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_stinger_shooter_retraces_its_swing_around_a_moving_flower) {
    CHECK(contentReady());
    // The flower ORBITS, and that is the entire point of this test.
    //
    // At the top of a swing the mob's offset from the bearing is within a hair
    // of half a turn, and which SIDE of the wrap an angleDelta reports it on is
    // decided by whichever way the bearing last drifted. Against a pinned
    // flower it drifts not at all, always reports the same side, and the
    // retrace always looks right -- which is how a mob that unwound the far way
    // round for half of all real players shipped past a green test. Anything
    // asserting the swing has to move the flower, and has to move it both ways.
    for (const double rate : {0.35, -0.35, 1.2, -1.2, 2.5, -2.5}) {
        Sim sim;
        const Entity hornet = sim.spawnMob("hornet", kOrigin);
        const Entity player = sim.spawnPlayer(kOrigin + Vec2{250, 0});

        double theta = 0.0;
        double spun = 0.0;
        double previous = sim.angleOf(hornet);
        double spunAtShot = 0.0;
        double bearingAtShot = 0.0;
        bool haveShot = false;
        int shots = 0;
        int intervals = 0;

        for (int i = 0; i < 300; ++i) {
            // Intent only, so nothing integrates the mob: it holds the origin
            // and the bearing to the flower IS the orbit angle.
            sim.world.get<Transform>(player).position = kOrigin + Vec2::fromAngle(theta, 250.0);
            const int before = shotCount(sim);
            sim.tickIntent();
            theta += rate * net::kTickSeconds;

            // Signed, so a swing that comes home the way it went out cancels
            // and one that carries on round does not.
            spun += angleDelta(previous, sim.angleOf(hornet));
            previous = sim.angleOf(hornet);

            if (shotCount(sim) > before) {
                ++shots;
                if (haveShot) {
                    // Between two volleys the mob starts and finishes nose-on,
                    // so the only rotation it is allowed to keep is the
                    // bearing's own. A swing that unwound the far way round
                    // shows up here as a whole extra turn.
                    CHECK_NEAR(spun - spunAtShot, theta - bearingAtShot, 0.5);
                    ++intervals;
                }
                spunAtShot = spun;
                bearingAtShot = theta;
                haveShot = true;
            }
        }
        CHECK(shots >= 3);
        CHECK(intervals >= 2);
    }
}

// Check that a stinger shooter noses back round after the shot.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_stinger_shooter_noses_back_round_after_the_shot) {
    CHECK(contentReady());
    Sim sim;
    const Entity hornet = sim.spawnMob("hornet", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{250, 0});

    // Intent only, so the pair stay put and the bearing is due east for the
    // whole run: every angle below can be read against zero.
    // Convert the value to fire.
    // Callback time O(T), space O(S) (including shotCount() and tickIntent()).
    const auto toFire = [&] {
        const int before = shotCount(sim);
        for (int i = 0; i < 200; ++i) {
            sim.tickIntent();
            if (shotCount(sim) > before) return i + 1;
        }
        return -1;
    };

    CHECK(toFire() > 0);
    // Rear-on at the shot, which is the wind-up half of the cycle.
    CHECK(std::cos(sim.angleOf(hornet)) < 0.0);

    // It comes back round, over the same swing it went out on: one rate for
    // the family, so the recovery costs exactly what the wind-up did. And it
    // RETRACES -- the offset from the bearing shrinks from a half turn to
    // nothing without ever changing sign.
    //
    // That is the whole point of stepping the offset rather than steering at
    // the bearing: from exactly tail-on the two ways home are the same half
    // turn, an ordinary shortest-path turn breaks the tie the same way it
    // broke it on the way out, and the mob completes a full revolution per
    // shot instead of coming back.
    const double wound = angleDelta((sim.positionOf(player) - sim.positionOf(hornet)).angle(),
                                    sim.angleOf(hornet));
    CHECK_NEAR(std::fabs(wound), kPi, kStingerAimTolerance);
    const double side = wound < 0.0 ? -1.0 : 1.0;

    int ticksBack = -1;
    double previous = std::fabs(wound);
    for (int i = 0; i < 200; ++i) {
        sim.tickIntent();
        const double bearing = (sim.positionOf(player) - sim.positionOf(hornet)).angle();
        const double offset = angleDelta(bearing, sim.angleOf(hornet));
        // Still on the side it wound onto, and closer to the nose than it was.
        if (std::fabs(offset) > 1e-9) CHECK(offset * side > 0.0);
        CHECK(std::fabs(offset) < previous + 1e-9);
        previous = std::fabs(offset);
        if (std::fabs(offset) < 1e-9) { ticksBack = i + 1; break; }
    }
    CHECK(ticksBack > 1);
    // Within a tick of the swing either side: the mob starts the leg already a
    // step into it, and the last step is clamped to land exactly on the nose.
    CHECK_NEAR(ticksBack * net::kTickMillis, kStingerWindupMillis, net::kTickMillis * 2.0);

    // And it STAYS there: the next wind-up is a swing's worth of time before
    // the volley is due, not the instant the nose comes round.
    for (int i = 0; i < 10; ++i) {
        sim.tickIntent();
        CHECK_NEAR(sim.angleOf(hornet), 0.0, 1e-9);
    }
    CHECK_EQ(shotCount(sim), 1);
}

// Check that the wind up does not cost a stinger shooter its cadence.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(the_wind_up_does_not_cost_a_stinger_shooter_its_cadence) {
    CHECK(contentReady());
    Sim sim;
    sim.spawnMob("hornet", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{250, 0});

    // Convert the value to fire.
    // Callback time O(T), space O(S) (including shotCount() and tickIntent()).
    const auto toFire = [&] {
        const int before = shotCount(sim);
        for (int i = 0; i < 400; ++i) {
            sim.tickIntent();
            if (shotCount(sim) > before) return i + 1;
        }
        return -1;
    };

    CHECK(toFire() > 0);
    const int gap = toFire();
    CHECK(gap > 0);
    // A hornet's config says 2000 ms and a hornet shoots every 2000 ms. The
    // mob starts its swing BEFORE the volley is due precisely so the flag
    // stays a behaviour rather than a silent rate nerf; begun on expiry
    // instead this would be a wind-up longer.
    const double cooldown = content().mob(content().mobIndex("hornet")).cooldownMillis;
    CHECK_NEAR(gap * net::kTickMillis, cooldown, net::kTickMillis + 1e-9);
}

// Check that a stingers sting is gone from the shot until it has reloaded.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_stingers_sting_is_gone_from_the_shot_until_it_has_reloaded) {
    CHECK(contentReady());
    // The sting IS the missile: the client draws it on the tail while the mob
    // is loaded and none at all from the shot until the next one is due, off
    // net::StateUnloaded.
    Sim sim;
    const Entity hornet = sim.spawnMob("hornet", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{250, 0});
    // Check whether the area has been unloaded.
    // Callback time O(1), space O(1).
    const auto unloadedAt = [&](double nowMillis) {
        return (computeEntityState(sim.world, hornet, nowMillis) & net::StateUnloaded) != 0;
    };

    // Loaded the whole way through the wind-up. That rewinds the volley clock
    // to telegraph the opening shot, and a sting read off that clock went
    // missing from a mob that had not fired anything.
    bool everUnloaded = false;
    for (int i = 0; i < 400 && shotCount(sim) == 0; ++i) {
        everUnloaded = everUnloaded || unloadedAt(sim.now);
        sim.tickIntent();
    }
    CHECK(shotCount(sim) == 1);
    CHECK(!everUnloaded);

    // Bare from the tick the missile left until its cooldown is up, and
    // loaded again from then on.
    const double firedAt = sim.now - net::kTickMillis;
    const double cooldown = content().mob(content().mobIndex("hornet")).cooldownMillis;
    CHECK(unloadedAt(firedAt));
    CHECK(unloadedAt(firedAt + cooldown - 1.0));
    CHECK(!unloadedAt(firedAt + cooldown));

    // A mob that does not carry its ammunition on its tail never says so.
    Sim other;
    const Entity glitch = other.spawnMob("glitch", kOrigin);
    other.spawnPlayer(kOrigin + Vec2{300, 0});
    CHECK(fireAndCatch(other) != NULL_ENTITY);
    CHECK((computeEntityState(other.world, glitch, other.now) & net::StateUnloaded) == 0);
}

// Check that a mob that shoots out of its face still does.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_mob_that_shoots_out_of_its_face_still_does) {
    CHECK(contentReady());
    // The flag is per-mob, and every other shooter keeps the behaviour it had:
    // heading and facing are one vector, and the volley leaves on the tick the
    // cooldown allows it.
    Sim sim;
    const Entity glitch = sim.spawnMob("glitch", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{300, 0});

    const Entity shot = fireAndCatch(sim);
    CHECK(shot != NULL_ENTITY);
    if (shot == NULL_ENTITY) return;
    const double bearing = (sim.positionOf(player) - sim.positionOf(glitch)).angle();
    CHECK(std::fabs(angleDelta(sim.angleOf(glitch), bearing)) < 0.2);
    // Out of the centre, not off a stinger it does not have. The residual is
    // the shooter's own recoil, which moves the mob and not the shot.
    CHECK(distance(sim.world.get<Transform>(shot).position, sim.positionOf(glitch)) <=
          kProjectileMaxRecoil + 1e-9);
}

// Check that a wasp throws its own weaving missile and a hornet does not.
// Time O(T), space O(S) (including contentReady() and petalIndex()).
TEST(a_wasp_throws_its_own_weaving_missile_and_a_hornet_does_not) {
    CHECK(contentReady());
    const std::uint16_t waspMissile = content().petalIndex("wasp_missile");
    const std::uint16_t hornetMissile = content().petalIndex("hornet_missile");
    CHECK(waspMissile != kInvalidIndex);
    CHECK(waspMissile != hornetMissile);

    Sim wasp;
    wasp.spawnMob("wasp", kOrigin);
    wasp.spawnPlayer(kOrigin + Vec2{300, 0});
    const Entity stinger = fireAndCatch(wasp);
    CHECK(stinger != NULL_ENTITY);
    if (stinger == NULL_ENTITY) return;
    CHECK_EQ(wasp.world.get<Projectile>(stinger).petalConfigIndex, waspMissile);

    // The weave is stamped at the firing site, off the AMMUNITION, and scaled
    // by the shot it is riding -- so it is a shape rather than a fixed
    // wobble in world units.
    const Projectile& p = wasp.world.get<Projectile>(stinger);
    CHECK(p.waveAmplitude > 0.0);
    CHECK(p.waveFrequency > 0.0);
    const double radius = wasp.world.get<Body>(stinger).radius;
    CHECK_NEAR(p.waveAmplitude, content().petal(waspMissile).waveAmplitude * radius, 1e-9);
    // The frequency is the authored rate over the shot's calibre: speed is the
    // file's number at every size, so the pitch is the only thing that can
    // stretch the wavelength to match a bigger missile. A wasp is a size-1.3
    // mob, so even its common missile is above stock and this is not a 1.
    const ProjectileSpec& waspSpec = content().mob(content().mobIndex("wasp")).projectile;
    const double waspStock =
        std::max(1.0, content().petalStats(waspSpec.ammoPetalIndex, Rarity::Common).size *
                          kProjectileRadiusPerSize / kProjectileSizeDivisor);
    CHECK(radius > waspStock);
    CHECK_NEAR(p.waveFrequency, content().petal(waspMissile).waveFrequency / (radius / waspStock),
               1e-9);

    Sim hornet;
    hornet.spawnMob("hornet", kOrigin);
    hornet.spawnPlayer(kOrigin + Vec2{300, 0});
    const Entity missile = fireAndCatch(hornet);
    CHECK(missile != NULL_ENTITY);
    if (missile == NULL_ENTITY) return;
    CHECK_EQ(hornet.world.get<Projectile>(missile).petalConfigIndex, hornetMissile);
    CHECK_NEAR(hornet.world.get<Projectile>(missile).waveAmplitude, 0.0, 1e-12);
}

// Check that a bigger wasp weaves wider.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_bigger_wasp_weaves_wider) {
    CHECK(contentReady());
    Sim common;
    const Entity smallWasp = common.spawnMob("wasp", kOrigin);
    common.spawnPlayer(kOrigin + Vec2{300, 0});
    const Entity small = fireAndCatch(common);

    Sim mythic;
    const Entity bigWasp = mythic.spawnMob("wasp", kOrigin, Rarity::Mythic);
    mythic.spawnPlayer(kOrigin + Vec2{300, 0});
    const Entity large = fireAndCatch(mythic);

    CHECK(small != NULL_ENTITY);
    CHECK(large != NULL_ENTITY);
    if (small == NULL_ENTITY || large == NULL_ENTITY) return;
    // Amplitude is stated against the shot's own radius, so the ladder carries
    // it for free and the two missiles trace the same shape at two sizes.
    const Projectile& big = mythic.world.get<Projectile>(large);
    const Projectile& little = common.world.get<Projectile>(small);
    CHECK(big.waveAmplitude > little.waveAmplitude);
    const double amplitudeRatio = big.waveAmplitude / little.waveAmplitude;
    CHECK_NEAR(amplitudeRatio,
               mythic.world.get<Body>(large).radius / common.world.get<Body>(small).radius, 1e-9);

    // The PITCH drops by exactly that factor, and that is the point rather than
    // an oversight: a wavelength is speed over frequency, speed is the same at
    // both sizes, so the only way the wavelength grows with the amplitude is
    // for the frequency to fall. Leaving the pitch alone would give the big
    // missile a common missile's wavelength at four times the swing -- a buzz,
    // not the same curve at a larger size.
    CHECK(big.waveFrequency < little.waveFrequency);
    CHECK_NEAR(little.waveFrequency / big.waveFrequency, amplitudeRatio, 1e-9);

    // Which is the claim worth testing: wavelength is speed over frequency, and
    // it comes out in the same proportion the amplitude did. Measured off the
    // muzzle rather than the launch vector, so the wasp's own travel -- its
    // business, not the weave's -- stays out of the number.
    // Get the muzzle.
    // Callback time O(1), space O(1).
    const auto muzzle = [](Sim& sim, Entity shot, Entity shooter) {
        return (sim.world.get<Motion>(shot).velocity -
                sim.world.get<Motion>(shooter).velocity)
            .length();
    };
    const double bigWavelength = muzzle(mythic, large, bigWasp) / big.waveFrequency;
    const double littleWavelength = muzzle(common, small, smallWasp) / little.waveFrequency;
    CHECK_NEAR(bigWavelength / littleWavelength, amplitudeRatio, 1e-9);
}

// Check that a bigger shooters shot flies at the same speed.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_bigger_shooters_shot_flies_at_the_same_speed) {
    CHECK(contentReady());
    Sim common;
    const Entity smallHornet = common.spawnMob("hornet", kOrigin);
    common.spawnPlayer(kOrigin + Vec2{200, 0});
    const Entity slow = fireAndCatch(common);

    Sim mythic;
    const Entity bigHornet = mythic.spawnMob("hornet", kOrigin, Rarity::Mythic);
    mythic.spawnPlayer(kOrigin + Vec2{200, 0});
    const Entity fast = fireAndCatch(mythic);

    CHECK(slow != NULL_ENTITY);
    CHECK(fast != NULL_ENTITY);
    if (slow == NULL_ENTITY || fast == NULL_ENTITY) return;

    // The shots really are different sizes -- the calibre ladder is untouched,
    // it is only speed that stopped riding it.
    const double radiusRatio =
        mythic.world.get<Body>(fast).radius / common.world.get<Body>(slow).radius;
    CHECK(radiusRatio > 1.5);
    CHECK(mythic.world.get<Body>(bigHornet).radius > common.world.get<Body>(smallHornet).radius);

    // `speed` in mobs.json is what the shot flies at, at every size and every
    // tier. Measured off the shot's own bearing so the shooter's inherited
    // travel, which is its own business, stays out of it.
    // Calculate the gun speed.
    // Callback time O(1), space O(1).
    const auto gunSpeed = [](Sim& sim, Entity shot, Entity shooter) {
        const Vec2 launched = sim.world.get<Motion>(shot).velocity;
        return (launched - sim.world.get<Motion>(shooter).velocity).length();
    };
    const ProjectileSpec& spec = content().mob(content().mobIndex("hornet")).projectile;
    CHECK_NEAR(gunSpeed(common, slow, smallHornet), spec.speed, 1e-6);
    CHECK_NEAR(gunSpeed(mythic, fast, bigHornet), spec.speed, 1e-6);
}

// Check that a glitch volley carries the infection and a hornets does not.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_glitch_volley_carries_the_infection_and_a_hornets_does_not) {
    CHECK(contentReady());
    // The stamp is what combat reads when the shot lands, so it has to come
    // off the SHOOTER's config -- the ammunition petal says nothing about it.
    {
        Sim sim;
        sim.spawnMob("glitch", kOrigin);
        sim.spawnPlayer(kOrigin + Vec2{200, 0});
        const Entity shot = fireAndCatch(sim);
        CHECK(shot != NULL_ENTITY);
        if (shot != NULL_ENTITY) CHECK(sim.world.get<Projectile>(shot).glitchInfecting);
    }
    {
        Sim sim;
        sim.spawnMob("hornet", kOrigin);
        sim.spawnPlayer(kOrigin + Vec2{200, 0});
        const Entity shot = fireAndCatch(sim);
        CHECK(shot != NULL_ENTITY);
        if (shot != NULL_ENTITY) CHECK(!sim.world.get<Projectile>(shot).glitchInfecting);
    }
}

// Check that a bigger hornet fires a bigger missile.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_bigger_hornet_fires_a_bigger_missile) {
    CHECK(contentReady());
    Sim common;
    common.spawnMob("hornet", kOrigin);
    common.spawnPlayer(kOrigin + Vec2{200, 0});
    const Entity small = fireAndCatch(common);

    Sim mythic;
    mythic.spawnMob("hornet", kOrigin, Rarity::Mythic);
    mythic.spawnPlayer(kOrigin + Vec2{200, 0});
    const Entity large = fireAndCatch(mythic);

    CHECK(small != NULL_ENTITY);
    CHECK(large != NULL_ENTITY);
    CHECK(mythic.world.get<Body>(large).radius > common.world.get<Body>(small).radius);
}

// Check that a mantis fires its peas in bursts of three.
// Time O(items + T), space O(items + S) (amortized).
TEST(a_mantis_fires_its_peas_in_bursts_of_three) {
    CHECK(contentReady());
    Sim sim;
    sim.spawnMob("mantis", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{300, 0});

    const ProjectileSpec& spec = content().mob(content().mobIndex("mantis")).projectile;
    CHECK(spec.present);
    CHECK_EQ(spec.burstCount, 3);
    // One pea per shot, three shots: a burst, not a fan. Were this the other
    // way round the mantis would be a shotgun and the test below would pass on
    // a single volley.
    CHECK_EQ(spec.count, 1);
    CHECK(spec.burstIntervalMillis > 0.0);

    // The INTENT phase only: nothing moves, so the bearing holds and no shot
    // ever expires -- shotCount is a pure fire counter, and the clock at the
    // tick a shot appears is the moment it was fired.
    std::vector<double> firedAt;
    int counted = 0;
    for (int i = 0; i < 200; ++i) {
        const double at = sim.now;
        sim.tickIntent();
        const int total = shotCount(sim);
        for (; counted < total; ++counted) firedAt.push_back(at);
    }
    // Eight seconds of ticks against a cycle of a cadence plus two gaps: two
    // full bursts over is a floor, not the expected count.
    CHECK(firedAt.size() >= 6);
    if (firedAt.size() < 6) return;

    // And what it fires is peas: the shot carries the ammunition's own petal,
    // which is what the client draws it as.
    const Entity pea = firstShot(sim);
    CHECK(pea != NULL_ENTITY);
    if (pea == NULL_ENTITY) return;
    CHECK_EQ(sim.world.get<Projectile>(pea).petalConfigIndex, content().petalIndex("peas"));

    const double cadence = content().mobStats(content().mobIndex("mantis"), Rarity::Common)
                               .attackCooldownMillis;
    CHECK(cadence > 0.0);
    // What the config ASKS FOR, not what this test would like it to be: the
    // whole contract of `burstInterval` is that the authored number is the
    // number that fires, so the expectation is derived from the data and the
    // test says nothing about which of the two clocks is the longer one. A
    // mantis authored to space its peas a full cadence apart is a mantis whose
    // peas come out evenly, and that is a config decision, not a bug.
    const double inBurst = spec.burstIntervalMillis;
    for (std::size_t i = 1; i < firedAt.size(); ++i) {
        const double gap = firedAt[i] - firedAt[i - 1];
        // The cadence runs from the LAST pea of a burst, so a new burst opens a
        // full cooldown later -- the burst is not squeezed inside the mantis's
        // stated rate.
        const double expected = i % 3 == 0 ? cadence : inBurst;
        // Never early, and never later than the first tick that owes the shot.
        CHECK(gap >= expected - 1e-9);
        CHECK(gap < expected + net::kTickMillis);
    }
}

// Check that a mantis fires its authored gap at every tier including the biggest.
// Time O(iterations + T), space O(S).
TEST(a_mantis_fires_its_authored_gap_at_every_tier_including_the_biggest) {
    CHECK(contentReady());
    const std::uint16_t mantis = content().mobIndex("mantis");
    const ProjectileSpec& spec = content().mob(mantis).projectile;

    // The authored gap is what fires, at EVERY tier, apex included. A number in
    // mobs.json that the engine scales, clamps or floors behind the author's
    // back is a number that cannot be tuned -- and the failure is invisible:
    // the biggest mantis is exactly where a size-derived adjustment grows to
    // the length of the cadence, and a burst whose gap equals its own pause is
    // a burst the player cannot see at all.
    //
    // The whole ladder, because the top of it is where that goes wrong.
    for (int tier = rarityIndex(Rarity::Common); tier < kLadderRarityCount; ++tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        Sim sim;
        const Entity mob = sim.spawnMob("mantis", kOrigin, rarity);
        // Clear of the mob's own skin -- at ultra the body alone is hundreds of
        // units across -- and well inside the aggro range of every tier.
        sim.spawnPlayer(kOrigin + Vec2{sim.world.get<Body>(mob).radius + 200.0, 0});

        double firedAt[2] = {0.0, 0.0};
        int counted = 0;
        for (int i = 0; i < 400 && counted < 2; ++i) {
            const double at = sim.now;
            sim.tickIntent();
            const int total = shotCount(sim);
            while (counted < total && counted < 2) firedAt[counted++] = at;
        }
        CHECK_EQ(counted, 2);
        if (counted < 2) continue;

        const Entity pea = firstShot(sim);
        CHECK(pea != NULL_ENTITY);
        if (pea == NULL_ENTITY) continue;

        const double gap = firedAt[1] - firedAt[0];
        CHECK(gap >= spec.burstIntervalMillis - 1e-9);
        CHECK(gap < spec.burstIntervalMillis + net::kTickMillis);
        // And it still READS as a burst at this tier: the gap inside one is a
        // fraction of the pause that follows it. This is the assertion that an
        // engine-side adjustment fails -- stretch the gap with the shooter's
        // size and the line above still passes while an apex mantis fires an
        // even stream of peas, which is precisely the bug this pair guards.
        const double cadence =
            content().mobStats(mantis, rarity).attackCooldownMillis;
        CHECK(gap < cadence * 0.75);
    }
}

// Check that a burst left hanging by a lost target starts over rather than resuming.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_burst_left_hanging_by_a_lost_target_starts_over_rather_than_resuming) {
    CHECK(contentReady());
    Sim sim;
    const Entity mantis = sim.spawnMob("mantis", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{300, 0});

    Entity shot = NULL_ENTITY;
    for (int i = 0; i < 200 && shot == NULL_ENTITY; ++i) {
        sim.tickIntent();
        shot = firstShot(sim);
    }
    CHECK(shot != NULL_ENTITY);
    // Two peas still owed when the flower leaves.
    CHECK_EQ(int(sim.brainOf(mantis).burstRemaining), 2);

    // Well outside the mantis's aggro range, for longer than its whole cadence.
    sim.world.get<Transform>(player).position = kOrigin + Vec2{20000, 0};
    const int before = shotCount(sim);
    sim.tickIntent(100);
    CHECK_EQ(shotCount(sim), before);

    // Back in range: the remainder of the abandoned burst must NOT go off on
    // the tick the mantis re-acquires -- what follows is a fresh burst of
    // three, opening with a shot that leaves the counter at two again.
    sim.world.get<Transform>(player).position = kOrigin + Vec2{300, 0};
    for (int i = 0; i < 200 && shotCount(sim) == before; ++i) sim.tickIntent();
    CHECK(shotCount(sim) == before + 1);
    CHECK_EQ(int(sim.brainOf(mantis).burstRemaining), 2);
}

// Check that a volley carries the shooters own travel.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_volley_carries_the_shooters_own_travel) {
    CHECK(contentReady());
    Sim sim;
    // A shooter STILL CLOSING, which is the only kind that has any travel to
    // carry: one sitting at its standoff is stopped by design (see
    // shooterStandoff) and its volley rightly inherits nothing. A mythic's
    // reach is long enough to open fire from well outside the gap it holds.
    sim.spawnMob("hornet", kOrigin, Rarity::Mythic);
    sim.spawnPlayer(kOrigin + Vec2{1200, 0});

    const Entity shot = fireAndCatch(sim);
    CHECK(shot != NULL_ENTITY);

    // The launch vector is the gun's plus the shooter's, so the difference
    // between the two is a clean speed on the shot's own bearing. Measured
    // rather than asserted against a literal, because the hornet is manoeuvring
    // and its velocity at the moment it fired is its own business.
    const Vec2 launched = sim.world.get<Motion>(shot).velocity;
    const double bearing = sim.world.get<Transform>(shot).angle;
    const ProjectileSpec& spec = content().mob(content().mobIndex("hornet")).projectile;
    // The gun's own contribution is the authored speed, whatever calibre this
    // shot came out at.
    const double muzzle = spec.speed;
    const Vec2 gun = Vec2::fromAngle(bearing, muzzle);
    const Vec2 inherited = launched - gun;
    // Something was inherited, and it is a mob's speed rather than a second
    // copy of the gun's.
    CHECK(inherited.length() > 1e-6);
    CHECK(inherited.length() <
          content().mobStats(content().mobIndex("hornet"), Rarity::Mythic).chaseSpeed * 1.05);
}

// Check that a firing mob rocks back a little and no further.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_firing_mob_rocks_back_a_little_and_no_further) {
    CHECK(contentReady());
    Sim sim;
    const Entity hornet = sim.spawnMob("hornet", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{200, 0});

    // The INTENT phase alone, so the harness never integrates the velocity the
    // AI asked for. The only thing that can move the shooter across one of
    // these ticks is the recoil written straight to its position.
    Vec2 before = sim.positionOf(hornet);
    Entity shot = NULL_ENTITY;
    for (int i = 0; i < 200 && shot == NULL_ENTITY; ++i) {
        before = sim.positionOf(hornet);
        sim.tickIntent();
        shot = firstShot(sim);
    }
    CHECK(shot != NULL_ENTITY);

    // A nudge, and pointing back down the barrel. The cap is what says this is
    // not diep.io: whatever the shooter and its ammunition, one volley moves it
    // a handful of units at most.
    const Vec2 kick = sim.positionOf(hornet) - before;
    CHECK(kick.length() > 0.0);
    CHECK(kick.length() <= kProjectileMaxRecoil + 1e-9);
    // The player is due east, so the shot went east and the shooter went west.
    CHECK(kick.x < 0.0);
}

// ---------------------------------------------------------------------------
// The bee cruise
// ---------------------------------------------------------------------------

namespace {

/// The slowest and the fastest the mob travelled over `ticks` of having
/// nothing to chase. A hopper rests between hops and a cruiser never does, so
/// the pair of them is what tells the two machines apart.
struct DriftSpeeds {
    double slowest = 1e30;
    double fastest = 0.0;
};

// Drift the speeds.
// Time O(ticks + T), space O(S) (including spawnMob() and tick()).
DriftSpeeds driftSpeeds(const char* id, int ticks = 120) {
    Sim sim;
    const Entity mob = sim.spawnMob(id, kOrigin);
    DriftSpeeds out;
    // A second of settling first: every drift starts from a standstill, and
    // the first hop's worth of that would look like a rest to the test.
    sim.tick(30);
    for (int i = 0; i < ticks; ++i) {
        sim.tick();
        const double speed = sim.velocityOf(mob).length();
        out.slowest = std::min(out.slowest, speed);
        out.fastest = std::max(out.fastest, speed);
    }
    return out;
}

} // namespace

// Check that hornets and wasps cruise instead of hopping.
// Time O(T), space O(S) (including contentReady() and driftSpeeds()).
TEST(hornets_and_wasps_cruise_instead_of_hopping) {
    CHECK(contentReady());
    // gardn runs both on tick_bee_passive, so off a target they fly the bee's
    // weaving line rather than the walker's hop. The two machines are told
    // apart by what happens BETWEEN moves: a hopper spends a second of every
    // cycle at a standstill, and a cruiser never stops.
    for (const char* id : {"hornet", "wasp", "bee"}) {
        const DriftSpeeds drift = driftSpeeds(id);
        CHECK(drift.fastest > 0.0);
        CHECK(drift.slowest > 0.25 * drift.fastest);
    }
    // The contrast, so the assertion above is known to be able to fail: a
    // ladybug hops, and comes to a dead stop between hops.
    const DriftSpeeds hopper = driftSpeeds("ladybug");
    CHECK(hopper.slowest < 0.05 * hopper.fastest);
}

// Check that a cruise is flown at the bees rate whatever the mob is authored at.
// Time O(bytes + T), space O(bytes + S).
TEST(a_cruise_is_flown_at_the_bees_rate_whatever_the_mob_is_authored_at) {
    CHECK(contentReady());
    // The cruise is sustained where the hop is pulsed, so the same authored
    // speed carries a cruising mob some six times as fast as a hopping one. A
    // hornet is authored at four times a bee's speed; uncapped it would drift
    // at 280 u/s, faster than it chases. The ceiling is gardn's flat rate,
    // kBeeCruiseSpeed, whatever the mob.
    for (const char* id : {"hornet", "wasp"}) {
        const DriftSpeeds drift = driftSpeeds(id);
        CHECK(drift.fastest <= kBeeCruiseSpeed + 1e-9);
        CHECK(drift.fastest < content().mobStats(content().mobIndex(id), Rarity::Common).speed);
    }
    // And the ceiling is the BEE's own cruise restated, so the mob it was
    // tuned on is untouched by it: a bee still reaches the speed it always
    // flew at rather than being clipped down to a new one.
    const DriftSpeeds bee = driftSpeeds("bee");
    CHECK(bee.fastest > 0.95 * kBeeCruiseSpeed);
    CHECK(bee.fastest <= kBeeCruiseSpeed + 1e-9);
}

// Check that a stated cruise speed sets both the thrust and the ceiling.
// Time O(1), space O(1).
TEST(a_stated_cruise_speed_sets_both_the_thrust_and_the_ceiling) {
    // Unstated is the shared rule, untouched: the authored speed pushes under
    // the flat ceiling.
    const BeeCruiseDrive shared = beeCruiseDrive(120.0, 0.0);
    CHECK_NEAR(shared.thrust, 120.0, 1e-12);
    CHECK_NEAR(shared.ceiling, kBeeCruiseSpeed, 1e-12);
    // A bee's own 30 u/s settles exactly at kBeeCruiseSpeed, so its pulse
    // dips it to half. Stated, the thrust is the one whose PULSED dip still
    // settles at the ceiling, whatever the authored speed.
    CHECK_NEAR(30.0 * kBeeCruiseTerminalPerSpeed, kBeeCruiseSpeed, 1e-9);
    const BeeCruiseDrive stated = beeCruiseDrive(600.0, 180.0);
    CHECK_NEAR(stated.ceiling, 180.0, 1e-12);
    CHECK_NEAR(stated.thrust * kBeeCruiseTerminalPerSpeed * kBeePulseScale, 180.0, 1e-9);
    // No idle move outruns a flower, a stated cruise included.
    CHECK_NEAR(beeCruiseDrive(30.0, 10000.0).ceiling, kMaxWanderSpeed, 1e-12);
}

// Check that a bumble bee cruises faster than a bee.
// Time O(T), space O(S) (including contentReady() and mobIndex()).
TEST(a_bumble_bee_cruises_faster_than_a_bee) {
    CHECK(contentReady());
    const MobStats stats = content().mobStats(content().mobIndex("bumble_bee"), Rarity::Common);
    CHECK(stats.cruiseSpeed > kBeeCruiseSpeed);
    const DriftSpeeds bumble = driftSpeeds("bumble_bee");
    const DriftSpeeds bee = driftSpeeds("bee");
    CHECK(bumble.fastest > 1.5 * bee.fastest);
    // Up to its own stated cruise and no further.
    CHECK(bumble.fastest > 0.95 * stats.cruiseSpeed);
    CHECK(bumble.fastest <= stats.cruiseSpeed + 1e-9);
}

namespace {

/// The slowest and fastest a cruise flies between its first second and its
/// first heading re-pick, stepped at the server's own rate.
/// Get the cruise between repicks.
/// Time O(1), space O(1).
DriftSpeeds cruiseBetweenRepicks(BeeCruiseDrive drive) {
    Rng rng{7};
    BeeCruise cruise;
    cruise.headingPickedMillis = 0.0;
    DriftSpeeds out;
    for (double now = 0.0; now < kBeeHeadingMillis - net::kTickMillis; now += net::kTickMillis) {
        const double speed =
            stepBeeCruise(cruise, drive.thrust, drive.ceiling, now, net::kTickSeconds, rng)
                .length();
        if (now < 1000.0) continue;
        out.slowest = std::min(out.slowest, speed);
        out.fastest = std::max(out.fastest, speed);
    }
    return out;
}

} // namespace

// Check that a stated cruise holds its speed where a bees pulses.
// Time O(1), space O(1).
TEST(a_stated_cruise_holds_its_speed_where_a_bees_pulses) {
    // A bee sags to half its cruise for a third of every beat.
    const DriftSpeeds bee = cruiseBetweenRepicks(beeCruiseDrive(30.0, 0.0));
    CHECK(bee.fastest > 0.95 * kBeeCruiseSpeed);
    CHECK(bee.slowest < 0.6 * bee.fastest);
    // A stated cruise does not: the same beat at twice the speed was a lurch.
    const DriftSpeeds steady = cruiseBetweenRepicks(beeCruiseDrive(600.0, 180.0));
    CHECK(steady.fastest <= 180.0 + 1e-9);
    CHECK(steady.slowest > 0.98 * 180.0);
}

// Check that a cruising stinger still drops everything for a flower.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_cruising_stinger_still_drops_everything_for_a_flower) {
    CHECK(contentReady());
    // The flag is on the PASSIVE machine only. A hornet that cruised past a
    // flower rather than turning on it would be a very peaceful hornet.
    Sim sim;
    const Entity hornet = sim.spawnMob("hornet", kOrigin);
    sim.tick(60);                       // long enough to be well into a cruise
    sim.spawnPlayer(kOrigin + Vec2{200, 0});
    CHECK(fireAndCatch(sim) != NULL_ENTITY);
    CHECK(sim.brainOf(hornet).target != NULL_ENTITY);
}

namespace {

/// A chasing mob's velocity split along and across its bearing on the flower,
/// over `ticks` of the intent phase alone -- so neither side moves and the
/// bearing holds still while the weave, if any, sweeps across it.
struct ChaseSplit {
    double slowestClosing = 1e30;
    double fastestClosing = 0.0;
    double widestSwing = 0.0;   ///< radians the heading strayed off the bearing
};

/// `provoke` hurts the mob first, for one that only chases what hit it.
///
/// `settle` ticks are run before anything is measured, for a mob on gardn's
/// integrator: its velocity builds into the chase rather than starting at it.
/// Get the chase split.
/// Time O(ticks + T), space O(S) (including spawnMob() and tickIntent()).
ChaseSplit chaseSplit(const char* id, double playerGap, Rarity rarity = Rarity::Common,
                      bool provoke = false, int ticks = 80, int settle = 0) {
    Sim sim;
    const Entity mob = sim.spawnMob(id, kOrigin, rarity);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{playerGap, 0});
    if (provoke) sim.hurt(mob, player);
    ChaseSplit out;
    int moving = 0;
    for (int i = 0; i < ticks + settle; ++i) {
        sim.tickIntent();
        if (i < settle) continue;
        const Vec2 velocity = sim.velocityOf(mob);
        if (velocity.lengthSq() < 1e-9) continue;
        ++moving;
        const Vec2 toward = sim.positionOf(player) - sim.positionOf(mob);
        const Vec2 along = toward * (1.0 / toward.length());
        const double closing = velocity.x * along.x + velocity.y * along.y;
        out.slowestClosing = std::min(out.slowestClosing, closing);
        out.fastestClosing = std::max(out.fastestClosing, closing);
        out.widestSwing = std::max(out.widestSwing,
                                   std::abs(angleDelta(toward.angle(), velocity.angle())));
    }
    CHECK(sim.brainOf(mob).target == player);
    CHECK(moving > ticks / 2);
    return out;
}

// Get the chase speed.
// Time O(bytes), space O(bytes).
double chaseSpeedOf(const char* id, Rarity rarity = Rarity::Common) {
    return content().mobStats(content().mobIndex(id), rarity).chaseSpeed;
}

/// Where a common shooter's flower has to stand to be chased: inside the aggro
/// range, which is measured from the mob's centre, and outside the standoff it
/// holds. Midway, because the two are only a few units apart for a hornet.
/// Get the inside aggro outside standoff.
/// Time O(bytes), space O(bytes).
double insideAggroOutsideStandoff(const char* id) {
    const std::uint16_t index = content().mobIndex(id);
    const MobStats stats = content().mobStats(index, Rarity::Common);
    const double standoff = shooterStandoff(content().mob(index).projectile.distance,
                                            stats.radius, kPlayerBaseRadius);
    CHECK(standoff < stats.aggroRange);
    return (standoff + stats.aggroRange) * 0.5;
}

} // namespace

// Check that a bee AI always mob weaves on the chase without losing ground.
// Time O(T), space O(S) (including contentReady() and chaseSplit()).
TEST(a_bee_ai_always_mob_weaves_on_the_chase_without_losing_ground) {
    CHECK(contentReady());
    // Four seconds covers more than a whole period of the sway, so the swing
    // reaches its full width whatever phase the mob was spawned with.
    // Hostile, so on gardn's integrator: measured once the velocity has built
    // into the pursuit, and to within what its lag behind the sway costs.
    const ChaseSplit fly = chaseSplit("fly", 200.0, Rarity::Common, false, 120, 30);
    CHECK(fly.widestSwing > 0.95 * kBeeChaseWeave);
    CHECK(fly.widestSwing <= kBeeChaseWeave + 1e-9);
    // And the weave is ADDED across the pursuit: the closing rate is the full
    // chase speed on every tick, so a flower running straight away gains
    // nothing from it.
    CHECK_NEAR(fly.slowestClosing, chaseSpeedOf("fly"), 1.0);
    CHECK_NEAR(fly.fastestClosing, chaseSpeedOf("fly"), 1.0);
}

TEST(a_super_fly_becomes_invulnerable_for_half_a_second_on_its_chase_cooldown) {
    CHECK(contentReady());
    Sim sim;
    const Entity fly = sim.spawnMob("fly", {1000, 1000}, Rarity::Super);
    const auto invulnerable = [&](double when) {
        return (computeEntityState(sim.world, fly, when) & net::StateInvulnerable) != 0;
    };
    sim.tickIntent();
    CHECK(!invulnerable(sim.now));

    const Entity player = sim.spawnPlayer({1200, 1000});
    const double start = sim.now;
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(fly).target, player);
    CHECK(invulnerable(start));
    sim.tickIntent();
    CHECK(invulnerable(start + 499));
    CHECK(!invulnerable(start + 500));

    // Even poison and lightning, which normally bypass evasion, are blocked.
    CombatSystem combat;
    for (const auto kind : {DamageKind::Direct, DamageKind::Poison, DamageKind::Lightning}) {
        CHECK(combat.applyDamage(sim.world, fly, player, 10, start + 499, kind).refused);
    }
    CHECK_EQ(combat.applyDamage(sim.world, fly, player, 10, start + 500, DamageKind::Poison).applied,
             10.0);

    const double ready = start + content().mob(content().mobIndex("fly")).cooldownMillis;
    sim.now = ready - 1;
    sim.tickIntent();
    CHECK(!invulnerable(ready - 1));
    sim.now = ready;
    sim.tickIntent();
    CHECK(invulnerable(ready));
    CHECK(!invulnerable(ready + 500));
}

TEST(only_super_and_higher_flies_gain_invulnerability_on_pursuit) {
    CHECK(contentReady());
    Sim sim;
    const Entity player = sim.spawnPlayer({1200, 1000});
    const Entity ultra = sim.spawnMob("fly", {1000, 1000}, Rarity::Ultra);
    const Entity apex = sim.spawnMob("fly", {1000, 1000}, Rarity::Apex);
    const Entity moth = sim.spawnMob("moth", {1000, 1000}, Rarity::Super);
    sim.hurt(moth, player);
    sim.tickIntent();
    for (const Entity mob : {ultra, apex, moth}) {
        CHECK_EQ(sim.brainOf(mob).target, player);
        CHECK_EQ(sim.world.get<Health>(mob).shielded(sim.now), mob == apex);
    }
}

// Check that a fast chaser weaves as wide as a slow one.
// Time O(T), space O(S) (including contentReady() and chaseSplit()).
TEST(a_fast_chaser_weaves_as_wide_as_a_slow_one) {
    CHECK(contentReady());
    // The weave is an angle, not a sideways speed. A flat sideways speed is a
    // swing that narrows as the pursuit gets faster: the bee chases at a
    // flower's 292.5 u/s, and under a flat 100 u/s sway it flew all but
    // straight. A rare bee is neutral, so it has to be hit before it chases --
    // and, neutral, it moves on gardn's integrator, which builds its velocity
    // into the pursuit and lags the sway a little. So it is measured once it
    // has settled, and to within what that lag costs.
    const ChaseSplit bee = chaseSplit("bee", 200.0, Rarity::Rare, true, 120, 30);
    CHECK_NEAR(chaseSpeedOf("bee", Rarity::Rare), 0.975 * kPlayerMaxSpeed, 1e-9);
    CHECK(bee.widestSwing > 0.95 * kBeeChaseWeave);
    CHECK(bee.widestSwing <= kBeeChaseWeave + 1e-9);
    CHECK_NEAR(bee.slowestClosing, chaseSpeedOf("bee", Rarity::Rare), 1.0);
    CHECK_NEAR(bee.fastestClosing, chaseSpeedOf("bee", Rarity::Rare), 1.0);
}

// Check that a bee AI idle stinger closes on a flower straight.
// Time O(T), space O(S) (including contentReady() and chaseSplit()).
TEST(a_bee_ai_idle_stinger_closes_on_a_flower_straight) {
    CHECK(contentReady());
    // Same cruise off a target as the fly, but the approach is the line its
    // shot is aimed along. Outside the wasp's standoff, so it keeps closing
    // and there is a velocity to measure. The wasp and not the hornet: the
    // hornet's flower stands inside the ease band, where it starts to circle
    // (`hornet_ai`).
    CHECK(chaseSplit("wasp", insideAggroOutsideStandoff("wasp")).widestSwing < 1e-6);
}

// ---------------------------------------------------------------------------
// Standoff
// ---------------------------------------------------------------------------

// Check that a shooter closes to its standoff and stops there.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_shooter_closes_to_its_standoff_and_stops_there) {
    CHECK(contentReady());
    Sim sim;
    const Entity wasp = sim.spawnMob("wasp", kOrigin);
    // A wasp, because a hornet circles where it holds (`hornet_ai`, below).
    // Inside the wasp's aggro range and outside the gap it wants to hold, so
    // the only way it reaches the standoff is by walking there.
    const double start = insideAggroOutsideStandoff("wasp");
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{start, 0});

    const std::uint16_t index = content().mobIndex("wasp");
    const double radius = sim.world.get<Body>(wasp).radius;
    // A common shooter's reach IS its authored `distance` (see
    // kProjectileReachReferenceScale), which is what makes this readable.
    const double standoff = shooterStandoff(content().mob(index).projectile.distance, radius,
                                            kPlayerBaseRadius);
    CHECK(standoff < start);

    sim.tick(200);
    // It closed...
    CHECK(sim.gap(wasp, player) < start);
    // ...to the gap and no further. A tick of travel of slack either way,
    // because the mob stops on the tick it arrives rather than mid-step.
    const double chase = content().mobStats(index, Rarity::Common).chaseSpeed;
    const double step = 2.0 * chase * net::kTickSeconds;
    CHECK(sim.gap(wasp, player) > standoff - step);
    CHECK(sim.gap(wasp, player) < standoff + step + kProjectileMaxRecoil);
    // And it has SETTLED: nothing here strafes, and what is left of its travel
    // is the mob re-closing the few units its own recoil opens under it each
    // volley -- inside the ease band that is a crawl, not a mob still closing.
    CHECK(sim.velocityOf(wasp).length() <=
          chase * kProjectileMaxRecoil / kShooterStandoffEase + 1e-9);
    // Holding is not disengaging -- it still has the flower and is still
    // shooting at it from out there.
    CHECK(sim.brainOf(wasp).target != NULL_ENTITY);
    CHECK(shotCount(sim) > 0);
}

// Check that a hornet circles its flower where it holds instead of hanging still.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_hornet_circles_its_flower_where_it_holds_instead_of_hanging_still) {
    CHECK(contentReady());
    const std::uint16_t index = content().mobIndex("hornet");
    CHECK(content().mob(index).hornetStrafe);
    CHECK(!content().mob(content().mobIndex("wasp")).hornetStrafe);

    Sim sim;
    const Entity hornet = sim.spawnMob("hornet", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{insideAggroOutsideStandoff("hornet"), 0});
    const double radius = sim.world.get<Body>(hornet).radius;
    const double standoff = shooterStandoff(content().mob(index).projectile.distance, radius,
                                            kPlayerBaseRadius);
    const double chase = content().mobStats(index, Rarity::Common).chaseSpeed;

    // Ten seconds: long enough to go a good way round the flower.
    const Vec2 startBearing = sim.positionOf(hornet) - sim.positionOf(player);
    double sideways = 0.0;
    for (int i = 0; i < 300; ++i) {
        sim.tick();
        const Vec2 toFlower = sim.positionOf(player) - sim.positionOf(hornet);
        const double gap = toFlower.length();
        // It keeps its range the whole way round: never inside a tick's
        // travel of the ring, never out past what its missiles carry.
        if (i >= 60) {
            CHECK(gap > standoff - 2.0 * chase * net::kTickSeconds);
            CHECK(gap < content().mob(index).projectile.distance + kPlayerBaseRadius);
            // gardn's {-y, x}: the bearing turned a quarter, one way only.
            const Vec2 side{-toFlower.y / gap, toFlower.x / gap};
            sideways = std::max(sideways, sim.velocityOf(hornet).x * side.x +
                                              sim.velocityOf(hornet).y * side.y);
            CHECK(sim.velocityOf(hornet).x * side.x + sim.velocityOf(hornet).y * side.y > -1.0);
        }
    }
    // Circling at gardn's fifth of its chase speed, give or take the ease band.
    CHECK(sideways > 0.5 * kHornetStrafeScale * chase);
    CHECK(sideways <= kHornetStrafeScale * chase + 1e-6);
    // And it has gone round the flower, not sat at one point beside it.
    const Vec2 endBearing = sim.positionOf(hornet) - sim.positionOf(player);
    CHECK(std::abs(angleDelta(startBearing.angle(), endBearing.angle())) > 0.5);
    // Still fighting: the circling is how it holds, not a disengagement.
    CHECK_EQ(sim.brainOf(hornet).target, player);
    CHECK(shotCount(sim) > 0);
}

// Check that a flower that walks into a shooter reaches it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_that_walks_into_a_shooter_reaches_it) {
    CHECK(contentReady());
    // The standoff is a mob declining to CLOSE, never a mob giving ground. The
    // difference is the whole of whether a shooter is dangerous or merely
    // untouchable, and it is invisible in the code that holds the gap -- so it
    // is asserted here, from the flower's side.
    for (const char* id : {"hornet", "wasp", "mantis"}) {
        Sim sim;
        const Entity mob = sim.spawnMob(id, kOrigin);
        const Entity player = sim.spawnPlayer(kOrigin + Vec2{330, 0});

        const double touching = sim.world.get<Body>(mob).radius + kPlayerBaseRadius;
        bool reached = false;
        for (int i = 0; i < 400 && !reached; ++i) {
            // A flower walking straight in at its own top speed.
            Transform& at = sim.world.get<Transform>(player);
            const Vec2 toMob = sim.positionOf(mob) - at.position;
            const double gap = toMob.length();
            if (gap > 0.0) {
                at.position += toMob * (std::min(kPlayerMaxSpeed * net::kTickSeconds, gap) / gap);
            }
            sim.tick();
            reached = sim.gap(mob, player) <= touching;
        }
        CHECK(reached);
    }
}

// Check that a shooter holds no further out than its missiles carry.
// Time O(T), space O(S) (including contentReady()).
TEST(a_shooter_holds_no_further_out_than_its_missiles_carry) {
    CHECK(contentReady());
    // The standoff is a feel number and the reach is a content one; nothing
    // makes them agree. A mob that backed out of its own range would keep a
    // textbook distance and never land a shot again.
    for (const double reach : {50.0, 200.0, 333.0, 5000.0}) {
        for (const double radius : {20.0, 200.0}) {
            const double standoff = shooterStandoff(reach, radius, kPlayerBaseRadius);
            CHECK(standoff <= reach + kPlayerBaseRadius);
            CHECK(standoff <= kShooterStandoffGap + radius + kPlayerBaseRadius);
            CHECK(standoff > 0.0);
        }
    }
    // With reach to spare it is the reference's own gap, measured skin to skin.
    CHECK_NEAR(shooterStandoff(1e6, 40.0, 20.0), kShooterStandoffGap + 60.0, 1e-9);
}

// Check that a shooter closes instead of firing at what it cannot hit.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_shooter_closes_instead_of_firing_at_what_it_cannot_hit) {
    CHECK(contentReady());
    Sim sim;
    // A target is held for five viewports, so it can stand well past the
    // missiles' reach: a rare hornet's die at 433, and this flower is 600 off.
    // Firing anyway is a mob visibly shooting at something it cannot reach,
    // on a cadence then unavailable for the shot it could.
    const Entity hornet = sim.spawnMob("hornet", kOrigin, Rarity::Rare);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{600, 0});
    sim.world.get<MobAi>(hornet).target = player;

    // Intent only: the mob holds the origin, so the gap stays the one set here.
    sim.tickIntent(200);
    CHECK_EQ(sim.brainOf(hornet).target, player);       // it kept the target
    CHECK_EQ(shotCount(sim), 0);                        // and it held its fire

    // Walk the flower into range and the volley comes.
    sim.world.get<Transform>(player).position = kOrigin + Vec2{400, 0};
    for (int i = 0; i < 200 && shotCount(sim) == 0; ++i) sim.tickIntent();
    CHECK(shotCount(sim) > 0);
}

// Check that a top tier shooter still aggros and fires from outside its own body.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_top_tier_shooter_still_aggros_and_fires_from_outside_its_own_body) {
    CHECK(contentReady());
    // Aggro is measured from the mob's centre, and that only works because the
    // range grows with the body. When it did not, a super wasp was 436 units
    // in radius and carried a 300-unit range, which put its whole aggro circle
    // inside itself -- it never saw a flower, never chased one and never fired,
    // at super and at every tier above it.
    for (const Rarity rarity : {Rarity::Super, Rarity::Eternal, Rarity::Apex}) {
        for (const char* id : {"hornet", "wasp"}) {
            Sim sim;
            const Entity mob = sim.spawnMob(id, kOrigin, rarity);
            const double radius = sim.world.get<Body>(mob).radius;
            // Just clear of the body: as close as a flower can stand without
            // being inside the mob, and the case that used to fail.
            sim.spawnPlayer(kOrigin + Vec2{radius + 100.0, 0});

            CHECK(fireAndCatch(sim) != NULL_ENTITY);
            CHECK(sim.brainOf(mob).target != NULL_ENTITY);
        }
    }
}

// Check that every mobs aggro range grows with its body.
// Time O(items + T), space O(S) (including contentReady() and mobIndex()).
TEST(every_mobs_aggro_range_grows_with_its_body) {
    CHECK(contentReady());
    // No per-mob rarity table: every mob's range rides the body-size ladder,
    // apex included, so range over radius is the same at every tier.
    for (std::size_t i = 0; i < content().mobCount(); ++i) {
        const auto index = static_cast<std::uint16_t>(i);
        const MobStats common = content().mobStats(index, Rarity::Common);
        for (int tier = 0; tier < kLadderRarityCount; ++tier) {
            const MobStats s = content().mobStats(index, static_cast<Rarity>(tier));
            CHECK_NEAR(s.aggroRange * common.radius, common.aggroRange * s.radius,
                       std::fabs(s.aggroRange * common.radius) * 1e-9);
        }
    }
    // A ladybug is neutral from rare up, apex included: there is no tier at
    // which it goes back to hunting on its own.
    const std::uint16_t ladybug = content().mobIndex("ladybug");
    for (int tier = rarityIndex(Rarity::Rare); tier < kLadderRarityCount; ++tier) {
        CHECK(content().mobStats(ladybug, static_cast<Rarity>(tier)).ai == AiKind::Neutral);
    }
}

// Check that a common shooters reach is the number written in the config.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_common_shooters_reach_is_the_number_written_in_the_config) {
    CHECK(contentReady());
    Sim sim;
    sim.spawnMob("hornet", kOrigin);
    sim.spawnPlayer(kOrigin + Vec2{200, 0});

    const Entity shot = fireAndCatch(sim);
    CHECK(shot != NULL_ENTITY);

    // The whole point of stating reach in common-tier units: what a designer
    // writes in mobs.json is what a common shooter's missile actually flies.
    // Under the reference's flat divisor this was a sixth of it, which is how
    // the shipped hornet ended up firing 83 units at a target it only aggros
    // within 300.
    const ProjectileSpec& spec = content().mob(content().mobIndex("hornet")).projectile;
    CHECK_NEAR(sim.world.get<Projectile>(shot).remainingDistance, spec.distance, 1e-9);
}

// Check that a higher tier shooter reaches proportionally further.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_higher_tier_shooter_reaches_proportionally_further) {
    CHECK(contentReady());
    Sim common;
    common.spawnMob("hornet", kOrigin);
    common.spawnPlayer(kOrigin + Vec2{200, 0});
    const Entity near = fireAndCatch(common);

    Sim mythic;
    mythic.spawnMob("hornet", kOrigin, Rarity::Mythic);
    mythic.spawnPlayer(kOrigin + Vec2{200, 0});
    const Entity far = fireAndCatch(mythic);

    CHECK(near != NULL_ENTITY);
    CHECK(far != NULL_ENTITY);

    // On the body-size ladder, not the flat divisor: mythic over common.
    const double expected = kMobSizeScale[rarityIndex(Rarity::Mythic)] / kMobSizeScale[0];
    const double ratio = mythic.world.get<Projectile>(far).remainingDistance /
                         common.world.get<Projectile>(near).remainingDistance;
    CHECK_NEAR(ratio, expected, 1e-9);
}

// Check that a shooter can always reach what it has aggroed.
// Time O(items * bytes + T), space O(S) (including contentReady()).
TEST(a_shooter_can_always_reach_what_it_has_aggroed) {
    CHECK(contentReady());
    // The bug the rescale was really about. A mob that opens fire on something
    // it cannot possibly hit is a mob whose volley is decoration, so every
    // shooting mob's authored reach must cover the range it acquires targets
    // at -- checked against the shipped content rather than one mob.
    for (std::size_t i = 0; i < content().mobCount(); ++i) {
        const auto index = static_cast<std::uint16_t>(i);
        const MobConfig& config = content().mob(index);
        if (!config.projectile.present) continue;
        const MobStats stats = content().mobStats(index, Rarity::Common);
        const double reach = config.projectile.distance *
                             kMobSizeScale[0] / kProjectileReachReferenceScale;
        if (reach < stats.aggroRange) {
            std::printf("  %s reaches %.1f but aggros at %.1f\n", config.id.c_str(), reach,
                        stats.aggroRange);
        }
        CHECK(reach >= stats.aggroRange);
    }
}

// ---------------------------------------------------------------------------
// Ammunition rings
// ---------------------------------------------------------------------------

// Check that the dandelion ships a ring of ten seeds it can shed.
// Time O(bytes + T), space O(bytes + S) (including contentReady() and mobIndex()).
TEST(the_dandelion_ships_a_ring_of_ten_seeds_it_can_shed) {
    CHECK(contentReady());
    const PetalRingSpec& ring = content().mob(content().mobIndex("dandelion")).petalRing;
    CHECK(ring.present);
    CHECK(ring.shootOnHit);
    CHECK_EQ(ring.count, 10);
    CHECK_EQ(ring.petalId, std::string("dandelion"));
    // A seed head is part of the BODY and holds still. It has to: the seats
    // are where the server puts real bodies and where a shed seed leaves
    // from, and a spinning ring's phase belongs to the viewer.
    CHECK(!ring.spins);

    // The seats have to be somewhere a flower can actually stand, or the ring
    // is collision nobody will ever meet: outside the hull, and wide enough
    // that a seed reaches past it. Both measured against the shipped body.
    const MobStats stats = content().mobStats(content().mobIndex("dandelion"), Rarity::Common);
    const double orbit = stats.radius * ring.orbitScale;
    const double seedReach = stats.radius * ring.hitScale + kPlayerBaseRadius;
    CHECK(ring.hitScale > 0.0);
    CHECK(orbit > stats.radius);
    CHECK(orbit + seedReach > stats.radius + kPlayerBaseRadius);

    // The glitch flower's ring is the other kind of ring in every respect:
    // decoration the server never touches, spinning, upright, and left on the
    // defaults that were constants before any of this was a knob.
    const PetalRingSpec& glitch = content().mob(content().mobIndex("glitch_flower")).petalRing;
    CHECK(!glitch.shootOnHit);
    CHECK(glitch.spins);
    CHECK(!glitch.followRotation);   // decoration keeps its own knobs
    CHECK_NEAR(glitch.orbitScale, kMobPetalRingOrbitScale, 1e-9);
    CHECK_NEAR(glitch.petalScale, kMobPetalRingPetalScale, 1e-9);
}

// Check that a hit dandelion sheds one seed along the bearing it sat on.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_hit_dandelion_sheds_one_seed_along_the_bearing_it_sat_on) {
    CHECK(contentReady());
    Sim sim;
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{200.0, 0.0});
    const Entity mob = sim.spawnMob("dandelion", kOrigin);
    CHECK_EQ(sim.ringOf(mob), 10);

    // Nothing owed, nothing fired: a dandelion nobody is fighting stands there
    // with a full head of seeds.
    sim.tick(10);
    CHECK_EQ(sim.ringOf(mob), 10);
    CHECK_EQ(sim.shots(), std::size_t(0));

    // One hit, booked the way combat books it.
    sim.hurt(mob, player, 5.0);
    sim.world.get<MobPetalRing>(mob).pending = 1;
    sim.tick();
    CHECK_EQ(sim.ringOf(mob), 9);
    CHECK_EQ(sim.shots(), std::size_t(1));

    // It leaves along the bearing of the seat it just vacated -- NOT at the
    // flower that hit it, which is standing due east. Ten seeds, so the one
    // that goes is index 9: a tenth of a turn short of due east.
    const PetalRingSpec& spec = content().mob(content().mobIndex("dandelion")).petalRing;
    const double seat = wrapAngle(9.0 * kTau / spec.count);
    Entity shot = NULL_ENTITY;
    Query<Projectile, Transform> live{sim.world};
    // Inspect each projectile.
    // Callback time O(1), space O(1).
    live.each([&](Entity e, Projectile&, Transform&) { shot = e; });
    CHECK(shot != NULL_ENTITY);
    if (shot == NULL_ENTITY) return;
    CHECK_NEAR(wrapAngle(sim.world.get<Transform>(shot).angle - seat), 0.0, 1e-6);
    CHECK(std::fabs(wrapAngle(sim.world.get<Transform>(shot).angle)) > 0.1);

    // And it is born on the RING, at the seat it left, rather than in the
    // middle of the body: what the player watched vanish is what flew.
    const double mobRadius = sim.world.get<Body>(mob).radius;
    const Vec2 from = sim.positionOf(mob) + Vec2::fromAngle(seat, mobRadius * spec.orbitScale);
    CHECK_NEAR(distance(sim.world.get<Transform>(shot).position, from), 0.0, 1e-6);

    // At the SIZE it was on the ring, which is the same radius the ring
    // collided with. A seed that halved on the way out -- which is what the
    // ammunition petal's own calibre ladder gave -- reads as a different
    // object being thrown rather than as the seed coming off.
    CHECK_NEAR(sim.world.get<Body>(shot).radius, mobRadius * spec.hitScale, 1e-9);
    // The seed IS a dandelion petal, which is what carries the healing lockout
    // to whatever it lands on.
    CHECK_EQ(sim.world.get<Projectile>(shot).petalConfigIndex, content().petalIndex("dandelion"));
}

// Check that a dandelion sheds one seed a tick and stops when it is bald.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dandelion_sheds_one_seed_a_tick_and_stops_when_it_is_bald) {
    CHECK(contentReady());
    Sim sim;
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{200.0, 0.0});
    const Entity mob = sim.spawnMob("dandelion", kOrigin);

    // A ring of petals is thirty contacts a second. Paying them all off in the
    // tick they arrived would empty the mob instantly and stack ten shots on
    // one pixel, so the debt is capped at the ring and spent one a tick.
    sim.hurt(mob, player, 1.0);
    sim.world.get<MobPetalRing>(mob).pending = 40;
    sim.tick();
    CHECK_EQ(sim.ringOf(mob), 9);
    CHECK_EQ(sim.shots(), std::size_t(1));

    sim.tick(9);
    CHECK_EQ(sim.ringOf(mob), 0);
    CHECK_EQ(sim.shots(), std::size_t(10));

    // Bald: the rest of the debt is dropped rather than carried, or it would
    // all come out again the moment a seed grew back.
    sim.tick(5);
    CHECK_EQ(sim.shots(), std::size_t(10));
    CHECK_EQ(sim.world.get<MobPetalRing>(mob).pending, 0);
}

// Check that a shed seed never grows back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_shed_seed_never_grows_back) {
    CHECK(contentReady());
    Sim sim;
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{200.0, 0.0});
    const Entity mob = sim.spawnMob("dandelion", kOrigin);

    sim.hurt(mob, player, 1.0);
    sim.world.get<MobPetalRing>(mob).pending = 2;
    sim.tick(2);
    CHECK_EQ(sim.ringOf(mob), 8);

    // The ring is a magazine the mob was built with, not a resource it
    // recovers: half a minute of being left alone puts nothing back.
    sim.tick(900);
    CHECK_EQ(sim.ringOf(mob), 8);
    CHECK_EQ(sim.shots(), std::size_t(2));
}

// Check that a rings seeds do not outlive the mob they grew on.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_rings_seeds_do_not_outlive_the_mob_they_grew_on) {
    CHECK(contentReady());

    // A seed is a piece of an animal, so it goes when the animal does -- by
    // either road. A mob DIES (Dead, then the reaper) and a mob DESPAWNS
    // (destroyed outright, no Dead tag ever), and a ring left behind by
    // either is a hitbox sitting in an empty field damaging whoever walks
    // through it, for the rest of the server's life.
    {
        Sim sim;
        const Entity mob = sim.spawnMob("dandelion", kOrigin);
        CHECK_EQ(sim.ringOf(mob), 10);
        std::vector<Entity> seeds;
        for (const Entity seed : sim.world.get<MobPetalRing>(mob).seats) seeds.push_back(seed);

        sim.world.add<Dead>(mob);
        sim.tick(2);
        // Marked, so the reaper announces them and the ring pops with the body.
        for (const Entity seed : seeds) {
            CHECK(sim.world.tryGet<Dead>(seed) != nullptr);
        }
    }
    {
        Sim sim;
        const Entity mob = sim.spawnMob("dandelion", kOrigin);
        std::vector<Entity> seeds;
        for (const Entity seed : sim.world.get<MobPetalRing>(mob).seats) seeds.push_back(seed);

        sim.world.destroy(mob);
        sim.tick(2);
        // Destroyed outright, as the mob was: scenery being recycled says
        // nothing, so its ring throws no death puffs either.
        for (const Entity seed : seeds) CHECK(!sim.world.isAlive(seed));
    }
}

// ---------------------------------------------------------------------------
// Webs
// ---------------------------------------------------------------------------

namespace {

// Find the webs in the selected area.
// Time O(entities), space O(1).
std::vector<Entity> websIn(World& world) {
    std::vector<Entity> out;
    Query<GroundEffect, Transform, Lifetime> live{world};
    // Collect matching entities.
    // Callback time O(1), space O(1) (amortized).
    live.each([&](Entity e, GroundEffect&, Transform&, Lifetime&) { out.push_back(e); });
    return out;
}

} // namespace

TEST(super_pet_sandstorms_pull_only_wild_mobs_and_keep_their_leash) {
    CHECK(contentReady());
    for (Rarity tier : {Rarity::Ultra, Rarity::Super, Rarity::Eternal}) {
        Sim sim;
        const Entity owner = sim.spawnPlayer(kOrigin + Vec2{100, 0});
        const Entity storm = sim.spawnMob("sandstorm", kOrigin, tier);
        sim.world.add<Pet>(storm, Pet{owner, 0});
        sim.world.get<Faction>(storm).team = Team::Players;
        const auto rock = [&] { return sim.spawnMob("rock", kOrigin + Vec2{200, 0}); };
        const Entity wild = rock(), pet = rock(), ally = rock(), other = rock();
        sim.world.add<Pet>(pet, Pet{owner, 1});
        sim.world.get<Faction>(ally).team = Team::Players;
        sim.world.get<Transform>(other).realm = Realm::Maze;
        sim.tickIntent();
        const double pull = tier >= Rarity::Super ? kSandstormSuckSpeed * sim.dt * 0.5 : 0.0;
        CHECK_NEAR(sim.gap(wild, storm), 200.0 - pull, 1e-9);
        CHECK_NEAR(sim.gap(owner, storm), 100.0, 1e-9);
        for (Entity e : {pet, ally, other}) CHECK_NEAR(sim.gap(e, storm), 200.0, 1e-9);
        CHECK_EQ(sim.brainOf(storm).target, NULL_ENTITY);
    }
}

TEST(super_pet_flies_and_spiders_use_their_abilities_with_or_without_cursor_control) {
    CHECK(contentReady());
    for (bool cursor : {false, true}) {
        Sim sim;
        const Entity owner = sim.spawnPlayer(kOrigin);
        if (cursor) wearCursor(sim, owner, Rarity::Super, 0, 450);
        const auto pet = [&](const char* id) {
            const Entity e = sim.spawnMob(id, kOrigin, Rarity::Super);
            sim.world.add<Pet>(e, Pet{owner, 0});
            sim.world.get<Faction>(e).team = Team::Players;
            return e;
        };
        const Entity fly = pet("fly"), spider = pet("spider"), hel = pet("hel_spider");
        const Entity prey = sim.spawnMob("rock", kOrigin + Vec2{30, 0});
        const double start = sim.now;
        sim.tickIntent();
        CHECK_EQ(sim.brainOf(fly).target, prey);
        CHECK_EQ(sim.world.get<Health>(fly).invulnerableUntilMillis, start + kFlyInvulnerabilityMillis);
        CHECK(sim.brainOf(spider).webSpinTicksLeft > 0);
        CHECK(sim.brainOf(hel).webSpinTicksLeft > 0);
        sim.tickIntent(kSpiderSpinTicks);
        const auto webs = websIn(sim.world);
        CHECK_EQ(webs.size(), 2u);
        for (Entity web : webs) {
            const auto source = sim.world.get<GroundEffect>(web).owner;
            CHECK(source == spider || source == hel);
            CHECK_EQ(sim.world.get<Faction>(web).team, Team::Players);
        }
    }
}

TEST(super_pet_stingers_fire_boss_grade_spins_for_their_owner_without_boss_rewards) {
    CHECK(contentReady());
    for (const char* id : {"hornet", "wasp", "hel_wasp"}) {
        Sim sim(7);
        const Entity owner = sim.spawnPlayer(kOrigin);
        const Entity pet = sim.spawnMob(id, kOrigin, Rarity::Super);
        sim.world.add<Pet>(pet, Pet{owner, 0});
        sim.world.get<Faction>(pet).team = Team::Players;
        sim.spawnMob("rock", kOrigin + Vec2{700, 0});
        CHECK(!isBossMob(sim.world, pet, sim.world.get<MobType>(pet), nullptr));
        for (int i = 0; i < ticksFor(20) && sim.brainOf(pet).stingerSpinTick == 0; ++i)
            sim.tickIntent();
        CHECK(sim.brainOf(pet).stingerSpinTick < 0);
        sim.tickIntent(kStingerShakeTicks + kStingerSpinVolleyTicks);
        int spinningShots = 0;
        Query<Projectile> shots{sim.world};
        shots.each([&](Entity e, Projectile& shot) {
            if (shot.rarity == Rarity::Super) return;
            ++spinningShots;
            CHECK_EQ(shot.rarity, Rarity::Ultra);
            CHECK_EQ(shot.owner, pet);
            CHECK_EQ(shot.creditTo, owner);
            CHECK_EQ(sim.world.get<Faction>(e).team, Team::Players);
        });
        CHECK(spinningShots > 0);
    }
}

TEST(super_spiders_turn_twice_in_one_second_and_drop_one_web_twice_their_visual_size) {
    CHECK(contentReady());
    for (const char* id : {"spider", "hel_spider"}) {
        for (Rarity rarity : {Rarity::Super, Rarity::Apex}) {
            Sim sim;
            const Entity spider = sim.spawnMob(id, kOrigin, rarity);
            sim.world.get<Body>(spider).radius *= 1.25;
            const auto& config = content().mob(content().mobIndex(id));
            const double visualRadius = sim.world.get<Body>(spider).radius *
                spiderVisualRadiusScale(config.id == "hel_spider", config.visualScale);
            const Entity player = sim.spawnPlayer(kOrigin + Vec2{1.8 * visualRadius, 0});
            sim.world.get<Transform>(spider).angle = 2.75;
            sim.world.get<Motion>(spider).velocity = {100, 0};
            const auto spinning = [&] {
                return (computeEntityState(sim.world, spider, sim.now) & net::StateMobSpinning) != 0;
            };
            sim.tick();
            CHECK(spinning());
            CHECK(websIn(sim.world).empty());
            CHECK_NEAR(sim.angleOf(spider), 2.75, 1e-9);

            // A moving target must not add any extra rotation to the attack.
            sim.world.get<Transform>(player).position = kOrigin + Vec2{0, 3 * visualRadius};
            const double spinStart = sim.now;
            double turned = 0;
            for (int i = 0; i < kSpiderSpinTicks; ++i) {
                const double before = sim.angleOf(spider);
                sim.tick();
                const double step = angleDelta(before, sim.angleOf(spider));
                CHECK(step > 0 && step < kPi);
                turned += step;
                if (i + 1 == kSpiderSpinTicks / 2) CHECK_NEAR(turned, kTau, 1e-9);
                if (i + 1 < kSpiderSpinTicks) CHECK(websIn(sim.world).empty());
            }
            CHECK_NEAR(sim.now - spinStart, 1000.0, 1e-9);
            CHECK_NEAR(turned, 2 * kTau, 1e-9);
            CHECK_NEAR(distance(sim.positionOf(spider), kOrigin), 0.0, 1e-9);
            const auto webs = websIn(sim.world);
            CHECK_EQ(webs.size(), std::size_t(1));
            if (webs.size() != 1) continue;
            const auto& field = sim.world.get<GroundEffect>(webs.front());
            CHECK(field.kind == GroundEffectKind::Web && field.slowsFlowers);
            CHECK_EQ(field.owner, spider);
            CHECK_EQ(field.rarity, rarity);
            CHECK_NEAR(field.radius, 2.0 * visualRadius, 1e-9);
            CHECK_NEAR(distance(sim.positionOf(webs.front()), kOrigin), 0.0, 1e-9);
            sim.tick(kSpiderSpinHoldTicks);
            CHECK(!spinning());
            CHECK_NEAR(sim.angleOf(spider), 2.75, 1e-9);
            CHECK_EQ(websIn(sim.world).size(), std::size_t(1));
            sim.tick();
            CHECK(sim.velocityOf(spider).y > 0);
        }
    }
}

TEST(spider_spin_requires_super_rarity_and_a_target_in_web_range_every_ten_seconds) {
    CHECK(contentReady());
    for (const char* id : {"spider", "hel_spider"}) {
        Sim sim;
        const Entity spider = sim.spawnMob(id, kOrigin, Rarity::Super);
        const Entity ultra = sim.spawnMob(id, kOrigin, Rarity::Ultra);
        const auto& config = content().mob(content().mobIndex(id));
        const double visualRadius = sim.world.get<Body>(spider).radius *
            spiderVisualRadiusScale(config.id == "hel_spider", config.visualScale);
        const double reach = 2 * visualRadius + kPlayerBaseRadius;
        const Entity player = sim.spawnPlayer(kOrigin + Vec2{reach + 1, 0});
        sim.tickIntent();
        CHECK_EQ(sim.brainOf(spider).target, player);
        CHECK_EQ(sim.brainOf(spider).webSpinTicksLeft, 0);

        sim.world.get<Transform>(player).position = kOrigin + Vec2{reach - 1, 0};
        const double ready = sim.now + 10000.0;
        sim.tickIntent();
        CHECK(sim.brainOf(spider).webSpinTicksLeft > 0);
        sim.world.get<Transform>(player).position = kOrigin + Vec2{50, 0};
        sim.tickIntent(kSpiderSpinTicks + kSpiderSpinHoldTicks);
        CHECK_EQ(sim.brainOf(ultra).target, player);
        CHECK_EQ(sim.brainOf(ultra).webSpinTicksLeft, 0);
        while (sim.now < ready) {
            sim.tickIntent();
            CHECK_EQ(sim.brainOf(spider).webSpinTicksLeft, 0);
        }
        sim.tickIntent();
        CHECK(sim.brainOf(spider).webSpinTicksLeft > 0);
    }
}

// Check that a spider lays a web where it stands once a second.
// Time O(T), space O(S) (including contentReady() and mobIndex()).
TEST(a_spider_lays_a_web_where_it_stands_once_a_second) {
    CHECK(contentReady());
    const WebSpec& spec = content().mob(content().mobIndex("spider")).web;
    CHECK(spec.present);

    Sim sim;
    const Entity spider = sim.spawnMob("spider", kOrigin, Rarity::Legendary);
    // gardn lays on `lifetime % TPS == 0`, which is true the tick it is born.
    sim.tickIntent();
    std::vector<Entity> webs = websIn(sim.world);
    CHECK_EQ(webs.size(), std::size_t(1));
    if (webs.size() != 1) return;

    const Entity web = webs[0];
    const GroundEffect& field = sim.world.get<GroundEffect>(web);
    CHECK(field.kind == GroundEffectKind::Web);
    CHECK(field.slowsFlowers);
    CHECK_EQ(field.owner, spider);
    CHECK(field.rarity == Rarity::Legendary);
    CHECK_NEAR(field.slowFactor, spec.slowFactor, 1e-12);
    // Off the body that is there, so a legendary spider lays a legendary web.
    CHECK_NEAR(field.radius, sim.world.get<Body>(spider).radius * spec.radiusScale, 1e-9);
    CHECK(distance(sim.positionOf(web), kOrigin) < 1e-9);
    CHECK_NEAR(sim.world.get<Lifetime>(web).remainingSeconds, spec.lifetimeMillis / 1000.0,
               1e-9);
    // The side is COPIED onto the web, so it outlives the spider that laid it.
    CHECK(sim.world.get<Faction>(web).team == Team::Hostiles);
    CHECK(sim.world.has<Replicated>(web));

    // Two and a half seconds on: one at 1 s and one at 2 s, and no more.
    sim.tickIntent(ticksFor(75 / 30.0));
    CHECK_EQ(websIn(sim.world).size(), std::size_t(3));
}

// Check that only a legendary spider or above lays webs.
// Time O(T), space O(S) (including contentReady() and mobIndex()).
TEST(only_a_legendary_spider_or_above_lays_webs) {
    CHECK(contentReady());
    const WebSpec& spec = content().mob(content().mobIndex("spider")).web;
    CHECK(spec.minRarity == Rarity::Legendary);
    for (int t = 0; t < kLadderRarityCount; ++t) {
        const Rarity rarity = clampRarity(t);
        Sim sim;
        sim.spawnMob("spider", kOrigin, rarity);
        sim.tickIntent(ticksFor(45 / 30.0));   // a second and a half: two webs if it lays at all
        const std::size_t laid = websIn(sim.world).size();
        if (rarityIndex(rarity) >= rarityIndex(Rarity::Legendary)) {
            CHECK_EQ(laid, std::size_t(2));
        } else {
            CHECK_EQ(laid, std::size_t(0));
        }
    }
}

// Check that a mob without a web block lays nothing.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_mob_without_a_web_block_lays_nothing) {
    CHECK(contentReady());
    Sim sim;
    sim.spawnMob("soldier_ant", kOrigin);
    sim.tickIntent(60);
    CHECK_EQ(websIn(sim.world).size(), std::size_t(0));
}

// ---------------------------------------------------------------------------
// Dropped projectiles
// ---------------------------------------------------------------------------

// Check that a bumble bee drops still pollen at its tail once a second.
// Time O(T), space O(S) (including contentReady() and mobIndex()).
TEST(a_bumble_bee_drops_still_pollen_at_its_tail_once_a_second) {
    CHECK(contentReady());
    const DropProjectileSpec& spec = content().mob(content().mobIndex("bumble_bee")).dropProjectile;
    CHECK(spec.present);
    CHECK_EQ(spec.petalIndex, content().petalIndex("bumble_bee_pollen"));
    CHECK_NEAR(spec.lifetimeMillis, 3000.0, 1e-9);

    Sim sim;
    const Entity bee = sim.spawnMob("bumble_bee", kOrigin);
    // Due the tick it first thinks, as a web is.
    sim.tickIntent();
    CHECK_EQ(shotCount(sim), 1);
    const Entity pollen = firstShot(sim);
    if (pollen == NULL_ENTITY) return;

    const Projectile& shot = sim.world.get<Projectile>(pollen);
    const PetalStats ammo = content().petalStats(spec.petalIndex, Rarity::Common);
    CHECK_EQ(shot.petalConfigIndex, spec.petalIndex);
    CHECK(shot.rarity == Rarity::Common);
    CHECK_EQ(shot.owner, bee);
    CHECK_NEAR(shot.damage, ammo.damage, 1e-9);
    // The petal as a ring wears it, grown with the body that dropped it.
    const double beeRadius = sim.world.get<Body>(bee).radius;
    CHECK_NEAR(sim.world.get<Body>(pollen).radius, ammo.radius * beeRadius / kMobBaseRadius, 1e-9);
    // Born still, and ended by its lifetime alone.
    CHECK(sim.velocityOf(pollen).lengthSq() == 0.0);
    CHECK_NEAR(sim.world.get<Lifetime>(pollen).remainingSeconds, 3.0, 1e-9);
    CHECK(sim.world.get<Faction>(pollen).team == Team::Hostiles);
    CHECK(sim.world.get<Replicated>(pollen).kind == net::EntityKind::Projectile);
    // Out of the tail: a body radius from where the bee stood, behind where
    // it is going.
    const Vec2 back = sim.positionOf(pollen) - kOrigin;
    const Vec2 going = sim.velocityOf(bee);
    CHECK_NEAR(back.length(), beeRadius, 1e-9);
    CHECK(going.lengthSq() > 0.0);
    CHECK(back.x * going.x + back.y * going.y < 0.0);

    // Two and a half seconds on: one at 1 s and one at 2 s, and no more.
    sim.tickIntent(ticksFor(75 / 30.0));
    CHECK_EQ(shotCount(sim), 3);
}

// Check that dropped pollen lies where it fell for three seconds then goes.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(dropped_pollen_lies_where_it_fell_for_three_seconds_then_goes) {
    CHECK(contentReady());
    Sim sim;
    MovementSystem movement;
    sim.spawnMob("bumble_bee", kOrigin);
    sim.tickIntent();
    const Entity pollen = firstShot(sim);
    CHECK(pollen != NULL_ENTITY);
    if (pollen == NULL_ENTITY) return;
    const Vec2 fell = sim.positionOf(pollen);

    // The real mover, which is what spends a shot. A tick short of three
    // seconds it is still there, and has not moved.
    const int ticksInThreeSeconds = static_cast<int>(std::lround(3.0 / sim.dt));
    // Simulate movement for the requested number of ticks.
    // Callback time O(ticks + T), space O(S) (including run()).
    const auto move = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            movement.run(sim.world, sim.terrain, sim.now, sim.dt);
            sim.now += net::kTickMillis;
        }
    };
    move(ticksInThreeSeconds - 1);
    CHECK(sim.world.isAlive(pollen));
    CHECK(!sim.world.has<Dead>(pollen));
    CHECK(distance(sim.positionOf(pollen), fell) < 1e-9);
    // Past it -- the mover's one tick of slack included -- it is spent.
    move(3);
    CHECK(sim.world.has<Dead>(pollen));
}

// Check that a mob without a drop block drops nothing.
// Time O(T), space O(S) (including contentReady() and mobIndex()).
TEST(a_mob_without_a_drop_block_drops_nothing) {
    CHECK(contentReady());
    CHECK(!content().mob(content().mobIndex("bee")).dropProjectile.present);
    Sim sim;
    sim.spawnMob("bee", kOrigin);
    sim.tickIntent(60);
    CHECK_EQ(shotCount(sim), 0);
}

// ---------------------------------------------------------------------------
// The crab
// ---------------------------------------------------------------------------

// Check that a crab sidesteps left right left then charges on a locked heading.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_crab_sidesteps_left_right_left_then_charges_on_a_locked_heading) {
    CHECK(contentReady());
    Sim sim;
    const Entity crab = sim.spawnMob("crab", kOrigin);
    // On the ring exactly, so the radial term is zero and every step is
    // sideways.
    const double ring = sim.world.get<Body>(crab).radius + kCrabStrafeGap;
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{ring, 0});
    const double strafe = content().mobStats(content().mobIndex("crab"), Rarity::Common).chaseSpeed;
    CHECK_NEAR(strafe, 1.25 * kPlayerMaxSpeed, 1e-9);

    sim.tickIntent();                               // engages: the first leg starts
    CHECK_EQ(sim.brainOf(crab).target, player);

    // Three legs of 0.8 s, sideways across the flower, flipping each time, and
    // facing it the whole way.
    sim.tickIntent(ticksFor(19 / 30.0));                             // ~0.63 s
    CHECK(sim.velocityOf(crab).y > 0.95 * strafe);
    CHECK_NEAR(sim.velocityOf(crab).x, 0.0, 1e-6);
    CHECK(std::cos(sim.angleOf(crab)) > 0.999);
    sim.tickIntent(ticksFor(25 / 30.0));                             // ~1.47 s
    CHECK(sim.velocityOf(crab).y < -0.95 * strafe);
    sim.tickIntent(ticksFor(25 / 30.0));                             // ~2.30 s
    CHECK(sim.velocityOf(crab).y > 0.95 * strafe);

    // At 2.4 s it locks onto the flower and charges. The flower dodging after
    // the commit changes nothing: the charge goes where it was aimed.
    sim.tickIntent(ticksFor(6 / 30.0));                              // ~2.5 s
    CHECK_EQ(sim.brainOf(crab).crabPhase, CrabPhase::Charge);
    sim.world.get<Transform>(player).position = kOrigin + Vec2{0, ring};
    sim.tickIntent(ticksFor(20 / 30.0));                             // ~3.17 s
    CHECK(sim.velocityOf(crab).x > 0.99 * strafe * kCrabChargeScale);
    CHECK(std::abs(sim.velocityOf(crab).y) < 5.0);
    CHECK(std::cos(sim.angleOf(crab)) > 0.999);

    // After 1.5 s of charge it is sidling again, facing where the flower is.
    sim.tickIntent(ticksFor(30 / 30.0));                             // ~4.17 s
    CHECK_EQ(sim.brainOf(crab).crabPhase, CrabPhase::Strafe);
    CHECK(std::sin(sim.angleOf(crab)) > 0.999);
}

// Check that a sidling crab closes on its ring from outside and backs out from inside.
// Time O(T), space O(S) (including contentReady()).
TEST(a_sidling_crab_closes_on_its_ring_from_outside_and_backs_out_from_inside) {
    CHECK(contentReady());
    // Look up the radial.
    // Callback time O(T), space O(S) (including spawnMob() and tickIntent()).
    const auto radialAt = [](double offset) {
        Sim sim;
        const Entity crab = sim.spawnMob("crab", kOrigin);
        const double ring = sim.world.get<Body>(crab).radius + kCrabStrafeGap;
        sim.spawnPlayer(kOrigin + Vec2{ring + offset, 0});
        sim.tickIntent(10);
        return sim.velocityOf(crab).x;
    };
    CHECK(radialAt(30.0) > 0.0);           // still inside its 300 aggro range
    CHECK(radialAt(-100.0) < 0.0);
}

// Check that a crab that loses its target starts its next fight from the first leg.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_crab_that_loses_its_target_starts_its_next_fight_from_the_first_leg) {
    CHECK(contentReady());
    Sim sim;
    const Entity crab = sim.spawnMob("crab", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{200, 0});
    sim.tickIntent(ticksFor(80 / 30.0));                             // into the charge
    CHECK_EQ(sim.brainOf(crab).crabPhase, CrabPhase::Charge);
    sim.world.add<Dead>(player, Dead{crab});
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(crab).target, NULL_ENTITY);
    CHECK_EQ(sim.brainOf(crab).crabPhase, CrabPhase::None);
}

// ---------------------------------------------------------------------------
// The jumper (`jump`)
// ---------------------------------------------------------------------------

// Check that an unprovoked shell neither moves nor turns watched or not.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_unprovoked_shell_neither_moves_nor_turns_watched_or_not) {
    CHECK(contentReady());
    const std::uint16_t index = content().mobIndex("shell");
    CHECK(content().mob(index).jump.present);
    for (int t = 0; t < kLadderRarityCount; ++t) {
        CHECK(!content().mobStats(index, clampRarity(t)).gardnMotion);
    }

    for (const bool watched : {true, false}) {
        Sim sim;
        sim.autoActive = watched;
        const Entity shell = sim.spawnMob("shell", kOrigin);
        sim.world.get<Transform>(shell).angle = 1.0;
        // A drift heading of its own, which an idle hop would turn it to.
        sim.brainOf(shell).wanderAngle = 2.5;
        // A bare flower in sight: a neutral mob walks past it.
        sim.spawnPlayer(kOrigin + Vec2{150, 0});
        sim.tick(240);                                  // two idle hop cycles
        CHECK_EQ(sim.brainOf(shell).target, NULL_ENTITY);
        CHECK_NEAR(sim.positionOf(shell).x, kOrigin.x, 1e-9);
        CHECK_NEAR(sim.positionOf(shell).y, kOrigin.y, 1e-9);
        CHECK_NEAR(sim.angleOf(shell), 1.0, 1e-12);
    }
}

// Check that a provoked shell jumps its distance at its target then rests a second.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_provoked_shell_jumps_its_distance_at_its_target_then_rests_a_second) {
    CHECK(contentReady());
    Sim sim;
    const Entity shell = sim.spawnMob("shell", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{300, 0});
    sim.hurt(shell, player);

    // Takes off on the tick it is provoked, straight at the flower, and
    // lands its jump distance (200, data/mobs.json) on.
    sim.tick();
    CHECK_EQ(sim.brainOf(shell).target, player);
    CHECK(sim.velocityOf(shell).x > 0.0);
    CHECK(std::cos(sim.angleOf(shell)) > 0.999);
    // Ticks run until the first one on the ground, which ends the count.
    int air = 1;
    while (sim.velocityOf(shell).lengthSq() > 0.0 && air < 30) {
        sim.tick();
        ++air;
    }
    CHECK_NEAR((air - 1) * net::kTickMillis, kMobJumpMillis, net::kTickMillis);
    CHECK_NEAR(sim.positionOf(shell).x, kOrigin.x + 200.0, 1e-6);
    CHECK_NEAR(sim.positionOf(shell).y, kOrigin.y, 1e-6);

    // On the ground for a second, turning to follow the flower but going
    // nowhere.
    const Vec2 landed = sim.positionOf(shell);
    sim.world.get<Transform>(player).position = landed + Vec2{0, 300};
    int ground = 0;
    while (sim.velocityOf(shell).lengthSq() == 0.0 && ground < 90) {
        CHECK_NEAR(sim.positionOf(shell).x, landed.x, 1e-9);
        CHECK_NEAR(sim.positionOf(shell).y, landed.y, 1e-9);
        sim.tick();
        ++ground;
    }
    CHECK(std::sin(sim.angleOf(shell)) > 0.999);
    // The second take-off: the full pause after landing, give or take a tick.
    CHECK_NEAR((air - 1 + ground) * net::kTickMillis, kMobJumpMillis + 1000.0,
               net::kTickMillis);

    // And that jump goes where the flower went: followed to its landing, and
    // no further -- a 200-unit jump lands near enough the flower to set off
    // the next once the pause is up.
    for (int t = 0; t < 30 && sim.velocityOf(shell).lengthSq() > 0.0; ++t) sim.tick();
    CHECK_NEAR(sim.positionOf(shell).x, landed.x, 1e-6);
    CHECK_NEAR(sim.positionOf(shell).y, landed.y + 200.0, 1e-6);
}

// Check that a shell that loses its target mid jump lands and holds still.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_shell_that_loses_its_target_mid_jump_lands_and_holds_still) {
    CHECK(contentReady());
    Sim sim;
    const Entity shell = sim.spawnMob("shell", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{0, 300});
    sim.hurt(shell, player);
    sim.tick(3);                                        // in the air
    CHECK(sim.velocityOf(shell).y > 0.0);
    sim.world.add<Dead>(player, Dead{shell});
    sim.tick(60);
    CHECK_EQ(sim.brainOf(shell).target, NULL_ENTITY);
    CHECK_NEAR(sim.positionOf(shell).x, kOrigin.x, 1e-6);
    CHECK_NEAR(sim.positionOf(shell).y, kOrigin.y + 200.0, 1e-6);
    const double angle = sim.angleOf(shell);
    CHECK(std::sin(angle) > 0.999);
    sim.tick(120);
    CHECK_NEAR(sim.positionOf(shell).y, kOrigin.y + 200.0, 1e-6);
    CHECK_NEAR(sim.angleOf(shell), angle, 1e-12);
}

// Check that a webbed shell jumps short in proportion.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_webbed_shell_jumps_short_in_proportion) {
    CHECK(contentReady());
    Sim sim;
    const Entity shell = sim.spawnMob("shell", kOrigin);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{300, 0});
    Afflictions afflictions;
    afflictions.slowFactor = 0.5;
    afflictions.slowUntilMillis = sim.now + 60000.0;
    sim.world.add<Afflictions>(shell, afflictions);
    sim.hurt(shell, player);
    sim.tick(15);
    CHECK_NEAR(sim.positionOf(shell).x, kOrigin.x + 100.0, 1e-6);
}

// ---------------------------------------------------------------------------
// Mending (`recover`)
// ---------------------------------------------------------------------------

// Check that a starfish under forty percent mends to full in ten seconds.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_starfish_under_forty_percent_mends_to_full_in_ten_seconds) {
    CHECK(contentReady());
    CHECK(content().mob(content().mobIndex("starfish")).recover.present);
    Sim sim;
    const Entity mob = sim.spawnMob("starfish", kOrigin);
    // Read the mob's remaining health.
    // Callback time O(1), space O(1).
    const auto hp = [&] { return sim.world.get<Health>(mob).current; };
    const double max = sim.world.get<Health>(mob).max;
    sim.world.get<Health>(mob).current = 0.39 * max;
    // The only flower is far off, so nobody sees the mob the whole time --
    // and the mend runs at full rate anyway.
    sim.spawnPlayer(kOrigin + Vec2{kUnseenReach * 2.0, 0});

    const int ticks = static_cast<int>(std::lround(10.0 / sim.dt));
    sim.tick(ticks - 1);
    CHECK(sim.totalSkipped > 0);
    CHECK(hp() < max);
    CHECK(hp() > 0.99 * max);
    CHECK(sim.brainOf(mob).recoverPerSecond > 0.0);
    sim.tick(2);
    CHECK_NEAR(hp(), max, 1e-9);
    CHECK_NEAR(sim.brainOf(mob).recoverPerSecond, 0.0, 1e-12);
}

// Check that a starfish above the line and a mob without the block do not mend.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_starfish_above_the_line_and_a_mob_without_the_block_do_not_mend) {
    CHECK(contentReady());
    CHECK(!content().mob(content().mobIndex("soldier_ant")).recover.present);
    Sim sim;
    const Entity starfish = sim.spawnMob("starfish", kOrigin);
    const Entity ant = sim.spawnMob("soldier_ant", kOrigin + Vec2{2000, 0});
    const double starfishMax = sim.world.get<Health>(starfish).max;
    const double antMax = sim.world.get<Health>(ant).max;
    sim.world.get<Health>(starfish).current = 0.41 * starfishMax;
    sim.world.get<Health>(ant).current = 0.1 * antMax;

    sim.tick(60);
    CHECK_NEAR(sim.world.get<Health>(starfish).current, 0.41 * starfishMax, 1e-9);
    CHECK_NEAR(sim.world.get<Health>(ant).current, 0.1 * antMax, 1e-9);
    CHECK_NEAR(sim.brainOf(starfish).recoverPerSecond, 0.0, 1e-12);
}

// Check that a hit taken while mending costs the starfish time.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_hit_taken_while_mending_costs_the_starfish_time) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("starfish", kOrigin);
    const double max = sim.world.get<Health>(mob).max;
    sim.world.get<Health>(mob).current = 0.3 * max;
    sim.tick();
    const double rate = sim.brainOf(mob).recoverPerSecond;
    CHECK_NEAR(rate, 0.7 * max / 10.0, 1e-9);

    // Knocked back down halfway through: the rate stays what it was, so the
    // ten seconds are up with the hit still unmended.
    const int ticks = static_cast<int>(std::lround(10.0 / sim.dt));
    sim.tick(ticks / 2);
    sim.world.get<Health>(mob).current -= 0.2 * max;
    sim.tick(ticks - ticks / 2);
    CHECK_NEAR(sim.brainOf(mob).recoverPerSecond, rate, 1e-12);
    CHECK(sim.world.get<Health>(mob).current < 0.85 * max);
}

// Check that a dandelion lockout holds a starfish mend without ending it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dandelion_lockout_holds_a_starfish_mend_without_ending_it) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("starfish", kOrigin);
    // Read the mob's remaining health.
    // Callback time O(1), space O(1).
    const auto hp = [&] { return sim.world.get<Health>(mob).current; };
    const double max = sim.world.get<Health>(mob).max;
    sim.world.get<Health>(mob).current = 0.2 * max;
    Afflictions afflictions;
    afflictions.noHealUntilMillis = sim.now + 3000.0;
    sim.world.add<Afflictions>(mob, afflictions);

    sim.tick(60);                                   // two seconds, all locked
    CHECK_NEAR(hp(), 0.2 * max, 1e-9);
    CHECK(sim.brainOf(mob).recoverPerSecond > 0.0); // still mending, so still running

    sim.tick(60);                                   // the lockout lapses at three
    CHECK(hp() > 0.2 * max);
    CHECK(hp() < max);
}

// Check that a mending starfish runs from the flower and hunts again once whole.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mending_starfish_runs_from_the_flower_and_hunts_again_once_whole) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("starfish", kOrigin);    // hostile, range 300
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{150, 0});
    const double max = sim.world.get<Health>(mob).max;
    sim.hurt(mob, player, 0.65 * max);

    const double before = sim.gap(mob, player);
    sim.tick(ticksFor(30 / 30.0));
    CHECK_EQ(sim.brainOf(mob).target, player);
    CHECK(sim.velocityOf(mob).x < 0.0);
    CHECK(sim.gap(mob, player) > before + 50.0);
    // Running is not hunting: the client must not spin it as if it were.
    CHECK((computeEntityState(sim.world, mob, sim.now) & net::StateChasing) == 0);

    // Whole again, it turns on a flower in its range like any hostile mob.
    sim.tick(static_cast<int>(std::lround(10.0 / sim.dt)));
    CHECK_NEAR(sim.world.get<Health>(mob).current, max, 1e-9);
    sim.world.get<Transform>(player).position = sim.positionOf(mob) + Vec2{150, 0};
    sim.tick(ticksFor(10 / 30.0));
    CHECK_EQ(sim.brainOf(mob).target, player);
    CHECK(sim.velocityOf(mob).x > 0.0);
    CHECK((computeEntityState(sim.world, mob, sim.now) & net::StateChasing) != 0);
}

// ---------------------------------------------------------------------------
// The centipede crawl (`centipede_ai`)
// ---------------------------------------------------------------------------

namespace {

/// A centipede head as the chain pass sees one: a mob at the front of a chain.
/// Its body is left off -- the head alone is what steers.
/// Spawn the head.
/// Time O(items + bytes + slots), space O(bytes + slots).
Entity spawnHead(Sim& sim, const char* id, Vec2 at) {
    const Entity head = sim.spawnMob(id, at);
    link(sim, head, NULL_ENTITY, 0.0);
    return head;
}

// Get the stroll.
// Time O(bytes), space O(bytes).
double strollOf(const char* id) {
    return content().mobStats(content().mobIndex(id), Rarity::Common).speed * kMobWanderSpeedScale;
}

} // namespace

// Check that an idle centipede crawls without stopping on a heading that bends both ways.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_idle_centipede_crawls_without_stopping_on_a_heading_that_bends_both_ways) {
    CHECK(contentReady());
    for (const char* id : {"centipede", "centipede_body", "desert_centipede",
                           "desert_centipede_body", "evil_centipede", "evil_centipede_body"}) {
        CHECK(content().mob(content().mobIndex(id)).centipedeCrawl);
    }
    Sim sim;
    const Entity head = spawnHead(sim, "centipede", kOrigin);
    const double stroll = strollOf("centipede");
    CHECK(stroll > 0.0);

    // A minute: a dozen flips of the bend on average.
    double last = sim.angleOf(head);
    int left = 0;
    int right = 0;
    for (int i = 0; i < static_cast<int>(60.0 / sim.dt); ++i) {
        sim.tick();
        // Never a stop: every tick at the stroll a chain head walks at.
        CHECK_NEAR(sim.velocityOf(head).length(), stroll, 1e-9);
        // And never a jink: every tick bends gardn's 0.2 rad/s one way or the
        // other, and the head points along where it is going.
        const double turn = angleDelta(last, sim.angleOf(head));
        CHECK_NEAR(std::abs(turn), kCentipedeTurnRate * sim.dt, 1e-9);
        CHECK_NEAR(angleDelta(sim.velocityOf(head).angle(), sim.angleOf(head)), 0.0, 1e-9);
        if (turn > 0.0) ++left;
        else ++right;
        last = sim.angleOf(head);
    }
    CHECK(left > 0);
    CHECK(right > 0);
}

// Check that a crawling centipede turns off a wall instead of grinding into it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_crawling_centipede_turns_off_a_wall_instead_of_grinding_into_it) {
    CHECK(contentReady());
    Sim sim;
    const int wallTx = Terrain::toTileCoord(kOrigin.x) + 1;
    for (int ty = 0; ty < kTilesPerAxis; ++ty) sim.terrain.setTile(wallTx, ty, Tile::Solid);
    const double face = wallTx * kTileSize;
    // Facing straight at the wall, 200-odd units off it.
    const Entity head = spawnHead(sim, "centipede", kOrigin);
    CHECK(face - kOrigin.x > 100.0);

    // The stand-in movement walks through walls, so a head that did not turn
    // would be found inside this one.
    bool turned = false;
    for (int i = 0; i < 300 && !turned; ++i) {
        sim.tick();
        turned = sim.velocityOf(head).x < 0.0;
    }
    CHECK(turned);
    CHECK(sim.positionOf(head).x < face);
    CHECK(sim.positionOf(head).x > face - kWallProbeDistance - 2.0 * strollOf("centipede") * sim.dt);
}

// Check that a desert centipede turns on what hurt it and a garden one never does.
// Time O(T), space O(S) (including contentReady() and mobIndex()).
TEST(a_desert_centipede_turns_on_what_hurt_it_and_a_garden_one_never_does) {
    CHECK(contentReady());
    // gardn: tick_centipede_neutral for the desert one at every tier,
    // tick_centipede_passive for the garden one.
    const std::uint16_t desert = content().mobIndex("desert_centipede");
    for (int t = 0; t < kLadderRarityCount; ++t) {
        CHECK(content().mobStats(desert, clampRarity(t)).ai == AiKind::Neutral);
    }
    CHECK(content().mobStats(content().mobIndex("centipede"), Rarity::Common).ai ==
          AiKind::Passive);

    {
        Sim sim;
        const Entity head = spawnHead(sim, "desert_centipede", kOrigin);
        const Entity player = sim.spawnPlayer(kOrigin + Vec2{0, 300});
        sim.tickIntent(3);
        CHECK_EQ(sim.brainOf(head).target, NULL_ENTITY);   // a bare flower is walked past
        sim.hurt(head, player);
        sim.tickIntent();
        CHECK_EQ(sim.brainOf(head).target, player);
        const double chase = content().mobStats(desert, Rarity::Common).chaseSpeed;
        CHECK_NEAR(sim.velocityOf(head).y, chase, 1e-9);

        // Its target gone, it crawls on from where the chase pointed it
        // rather than snapping back to its old heading.
        sim.world.add<Dead>(player, Dead{head});
        sim.tickIntent();
        CHECK_EQ(sim.brainOf(head).target, NULL_ENTITY);
        CHECK_NEAR(sim.velocityOf(head).length(), strollOf("desert_centipede"), 1e-9);
        CHECK(std::sin(sim.velocityOf(head).angle()) > 0.999);
    }
    {
        Sim sim;
        const Entity head = spawnHead(sim, "centipede", kOrigin);
        const Entity player = sim.spawnPlayer(kOrigin + Vec2{0, 300});
        sim.hurt(head, player);
        sim.tickIntent(5);
        CHECK_EQ(sim.brainOf(head).target, NULL_ENTITY);
        CHECK_NEAR(sim.velocityOf(head).length(), strollOf("centipede"), 1e-9);
    }
}

// Check that a centipedes beads touch and a pushed one swings about its joint.
// Time O(bytes + T), space O(bytes + S).
TEST(a_centipedes_beads_touch_and_a_pushed_one_swings_about_its_joint) {
    CHECK(contentReady());
    // gardn's Segment.cc: a bead sits its leader's radius plus its own plus
    // 0.01 behind it -- touching. The leech keeps the tube its art is drawn as.
    for (const char* id : {"centipede", "desert_centipede", "evil_centipede"}) {
        const MobConfig& config = content().mob(content().mobIndex(id));
        CHECK(config.gardnChain);
        CHECK_NEAR(config.segmentSpacing(35.0, 30.0), 65.0 + kGardnSegmentGap, 1e-12);
    }
    const MobConfig& leech = content().mob(content().mobIndex("leech"));
    CHECK(!leech.gardnChain);
    CHECK_NEAR(leech.segmentSpacing(35.0, 30.0), 30.0 * kSegmentSpacingPerRadius, 1e-12);

    Sim sim;
    const Entity head = spawnHead(sim, "centipede", kOrigin);
    const double radius = sim.world.get<Body>(head).radius;
    const double spacing = content().mob(content().mobIndex("centipede")).segmentSpacing(radius, radius);
    const Entity bead = sim.spawnMob("centipede_body", kOrigin - Vec2{spacing, 0.0});
    link(sim, bead, head, spacing);
    const Entity tail = sim.spawnMob("centipede_body", kOrigin - Vec2{2.0 * spacing, 0.0});
    link(sim, tail, bead, spacing);

    // Something shoves the middle bead sideways -- a flower, a petal, another
    // bead -- before the chain is placed. It keeps its spacing but not its old
    // line: the body bends at the joint, and the tail is drawn after it.
    sim.world.get<Transform>(bead).position += Vec2{0.0, 30.0};
    sim.tickIntent();
    CHECK_NEAR(sim.gap(bead, head), spacing, 1e-9);
    CHECK_NEAR(sim.gap(tail, bead), spacing, 1e-9);
    CHECK(sim.positionOf(bead).y > kOrigin.y + 20.0);
    CHECK(sim.positionOf(tail).y > kOrigin.y + 1.0);
}

// ---------------------------------------------------------------------------
// The digger (`digger_ai`)
// ---------------------------------------------------------------------------

Entity spawnWildDigger(Sim& sim) {
    SpawnSystem spawning;
    Rng rng(42);
    return spawning.spawnMob(sim.world, sim.terrain, content(), content().mobIndex("digger"),
                             Rarity::Common, kOrigin, Realm::Overworld, sim.now, rng);
}

// Check that an idle digger roams one heading for five seconds then picks another.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_idle_digger_roams_one_heading_for_five_seconds_then_picks_another) {
    CHECK(contentReady());
    const std::uint16_t index = content().mobIndex("digger");
    CHECK(content().mob(index).diggerAi);
    const double speed = content().mobStats(index, Rarity::Common).speed;

    Sim sim;
    const Entity digger = spawnWildDigger(sim);
    sim.tick();
    const double heading = sim.brainOf(digger).wanderAngle;
    const int roam = static_cast<int>(kDiggerRoamMillis / net::kTickMillis);
    for (int i = 1; i < roam - 1; ++i) {
        sim.tick();
        CHECK_NEAR(sim.brainOf(digger).wanderAngle, heading, 1e-12);
    }
    // Pushing the whole way, so it is going at its full speed by now -- not
    // stopped between hops, as a hopping mob would be some of the time.
    CHECK_NEAR(sim.velocityOf(digger).length(), speed, 0.01 * speed);
    CHECK_NEAR(angleDelta(sim.velocityOf(digger).angle(), heading), 0.0, 1e-3);

    sim.tick(3);
    CHECK(std::abs(angleDelta(sim.brainOf(digger).wanderAngle, heading)) > 1e-9);
}

TEST(a_hostile_can_hunt_a_wild_digger_when_no_player_is_nearby) {
    CHECK(contentReady());
    Sim sim;
    const Entity digger = spawnWildDigger(sim);
    const Entity soldier = sim.spawnMob("soldier_ant", kOrigin + Vec2{100, 0});
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(soldier).target, digger);
    CHECK_EQ(sim.brainOf(digger).target, soldier);

    const Entity player = sim.spawnPlayer(kOrigin + Vec2{250, 0});
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(soldier).target, player);
    CHECK_EQ(sim.brainOf(digger).target, soldier);
}

// Check that a digger fights until its last tenth then runs from its target.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_digger_fights_until_its_last_tenth_then_runs_from_its_target) {
    CHECK(contentReady());
    Sim sim;
    const Entity digger = spawnWildDigger(sim);
    const Entity player = sim.spawnPlayer(kOrigin + Vec2{-100, 0});
    sim.world.add<Faction>(player, Faction{Team::Players});
    const Entity pet = sim.spawnMob("soldier_ant", kOrigin + Vec2{-50, 0});
    sim.world.get<Faction>(pet).team = Team::Players;
    sim.world.add<Pet>(pet, Pet{player, 0});
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(digger).target, NULL_ENTITY);
    CHECK_EQ(sim.brainOf(pet).target, NULL_ENTITY);
    const Entity enemy = sim.spawnMob("rock", kOrigin + Vec2{300, 0});
    const double max = sim.world.get<Health>(digger).max;

    // At a tenth and a bit it is still fighting.
    sim.world.get<Health>(digger).current = 0.11 * max;
    sim.tickIntent(30);
    CHECK_EQ(sim.brainOf(digger).target, enemy);
    CHECK_EQ(sim.brainOf(pet).target, enemy);
    CHECK(sim.velocityOf(digger).x > 0.0);
    CHECK(!sim.brainOf(digger).fleeing);
    CHECK((computeEntityState(sim.world, digger, sim.now) & net::StateChasing) != 0);

    // At a tenth it turns tail, at the speed it was chasing at, and keeps the
    // target only to run from it.
    sim.world.get<Health>(digger).current = 0.1 * max;
    sim.tickIntent(30);
    CHECK_EQ(sim.brainOf(digger).target, enemy);
    CHECK(sim.brainOf(digger).fleeing);
    const double chase = content().mobStats(content().mobIndex("digger"), Rarity::Common).chaseSpeed;
    CHECK_NEAR(sim.velocityOf(digger).x, -chase, 0.01 * chase);
    CHECK((computeEntityState(sim.world, digger, sim.now) & net::StateChasing) == 0);
    const double before = sim.gap(digger, enemy);
    sim.tick(30);
    CHECK(sim.gap(digger, enemy) > before + 100.0);
}

// ---------------------------------------------------------------------------
// The Disguise petal: a flower passing for a mob's own kind
// ---------------------------------------------------------------------------

namespace {

/// Worn at `petal`: a common mob is fooled by anything above common.
/// Apply the selected disguise.
/// Time O(bytes), space O(bytes).
void disguiseAs(Sim& sim, Entity flower, const char* mobId, Rarity petal = Rarity::Rare) {
    PlayerVisuals& visuals = sim.world.ensure<PlayerVisuals>(flower);
    visuals.disguiseMob = content().mobIndex(mobId);
    visuals.disguisePetalRarity = petal;
}

} // namespace

// Check that a hostile mob does not hunt a flower disguised as its own kind.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_hostile_mob_does_not_hunt_a_flower_disguised_as_its_own_kind) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);    // hostile, range 300
    const Entity flower = sim.spawnPlayer(kOrigin + Vec2{150, 0});
    disguiseAs(sim, flower, "soldier_ant");
    sim.tick(25);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);
    // It looked, and passed the flower over: not a mob that never thought.
    CHECK(sim.totalScans > 0);

    // A bare flower beside it is hunted as ever.
    const Entity bare = sim.spawnPlayer(kOrigin + Vec2{-150, 0});
    sim.tickIntent(2);
    CHECK_EQ(sim.brainOf(mob).target, bare);
}

// Check that a disguise fools only mobs below the petals own rarity.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_disguise_fools_only_mobs_below_the_petals_own_rarity) {
    CHECK(contentReady());
    // Below the petal: fooled.
    Sim below;
    const Entity weak = below.spawnMob("soldier_ant", kOrigin, Rarity::Uncommon);
    const Entity hidden = below.spawnPlayer(kOrigin + Vec2{150, 0});
    disguiseAs(below, hidden, "soldier_ant", Rarity::Rare);
    below.tickIntent(5);
    CHECK_EQ(below.brainOf(weak).target, NULL_ENTITY);
    CHECK(below.totalScans > 0);

    // The petal's own tier sees through it...
    Sim same;
    const Entity peer = same.spawnMob("soldier_ant", kOrigin, Rarity::Rare);
    const Entity seenBySame = same.spawnPlayer(kOrigin + Vec2{150, 0});
    disguiseAs(same, seenBySame, "soldier_ant", Rarity::Rare);
    same.tickIntent(2);
    CHECK_EQ(same.brainOf(peer).target, seenBySame);

    // ...and so does every tier above it.
    Sim above;
    const Entity strong = above.spawnMob("soldier_ant", kOrigin, Rarity::Epic);
    const Entity seenByAbove = above.spawnPlayer(kOrigin + Vec2{150, 0});
    disguiseAs(above, seenByAbove, "soldier_ant", Rarity::Rare);
    above.tickIntent(2);
    CHECK_EQ(above.brainOf(strong).target, seenByAbove);
}

// Check that no disguise fools a super or higher.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(no_disguise_fools_a_super_or_higher) {
    CHECK(contentReady());
    // Up to ultra the best petals fool; above it nothing does, at any tier.
    Sim ultra;
    const Entity fooled = ultra.spawnMob("soldier_ant", kOrigin, Rarity::Ultra);
    const Entity hidden = ultra.spawnPlayer(kOrigin + Vec2{150, 0});
    disguiseAs(ultra, hidden, "soldier_ant", Rarity::Universal);
    ultra.tickIntent(5);
    CHECK_EQ(ultra.brainOf(fooled).target, NULL_ENTITY);

    for (const Rarity tier : {Rarity::Super, Rarity::Eternal, Rarity::Apex}) {
        Sim sim;
        const Entity boss = sim.spawnMob("soldier_ant", kOrigin, tier);
        const Entity flower = sim.spawnPlayer(kOrigin + Vec2{150, 0});
        disguiseAs(sim, flower, "soldier_ant", Rarity::Universal);
        sim.tickIntent(2);
        CHECK_EQ(sim.brainOf(boss).target, flower);
    }
}

// Check that a mob that sees through the disguise keeps chasing through it.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_mob_that_sees_through_the_disguise_keeps_chasing_through_it) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin, Rarity::Rare);
    const Entity flower = sim.spawnPlayer(kOrigin + Vec2{150, 0});
    sim.tickIntent(2);
    CHECK_EQ(sim.brainOf(mob).target, flower);
    disguiseAs(sim, flower, "soldier_ant", Rarity::Rare);
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, flower);
}

// Check that a disguise fools only the mob it passes for.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_disguise_fools_only_the_mob_it_passes_for) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const Entity flower = sim.spawnPlayer(kOrigin + Vec2{150, 0});
    disguiseAs(sim, flower, "bee");
    sim.tickIntent(2);
    CHECK_EQ(sim.brainOf(mob).target, flower);
}

// Check that a disguised flower that hurts the mob is turned on.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_disguised_flower_that_hurts_the_mob_is_turned_on) {
    CHECK(contentReady());
    // Neutral aggro survives the disguise: the mob still answers a hit, and
    // keeps on the flower that hurt it.
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const Entity flower = sim.spawnPlayer(kOrigin + Vec2{150, 0});
    disguiseAs(sim, flower, "soldier_ant");
    sim.tickIntent(5);
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);

    sim.hurt(mob, flower);
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(mob).target, flower);
    sim.tickIntent(30);
    CHECK_EQ(sim.brainOf(mob).target, flower);
}

// Check that a hostile mob lets go of a flower that puts on its disguise.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_hostile_mob_lets_go_of_a_flower_that_puts_on_its_disguise) {
    CHECK(contentReady());
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const Entity flower = sim.spawnPlayer(kOrigin + Vec2{150, 0});
    sim.tickIntent(2);
    CHECK_EQ(sim.brainOf(mob).target, flower);

    disguiseAs(sim, flower, "soldier_ant");
    sim.tickIntent();
    CHECK_EQ(sim.brainOf(mob).target, NULL_ENTITY);

    // Taken off, and the mob hunts it again.
    sim.world.get<PlayerVisuals>(flower).disguiseMob = PlayerVisuals::kNoDisguise;
    sim.tickIntent(2);
    CHECK_EQ(sim.brainOf(mob).target, flower);
}

// Check that a glowing disguised flower still draws its own kind.
// Time O(T), space O(S) (including contentReady() and spawnMob()).
TEST(a_glowing_disguised_flower_still_draws_its_own_kind) {
    CHECK(contentReady());
    // A bulb is what draws a neutral mob, so a hostile one fooled into
    // neutrality is drawn by it too.
    Sim sim;
    const Entity mob = sim.spawnMob("soldier_ant", kOrigin);
    const Entity flower = sim.spawnPlayer(kOrigin + Vec2{150, 0}, 150.0);
    disguiseAs(sim, flower, "soldier_ant");
    sim.tickIntent(2);
    CHECK_EQ(sim.brainOf(mob).target, flower);
}
