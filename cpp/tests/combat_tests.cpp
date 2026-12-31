// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"
#include "shared/ecs/components/universal.h"
#include "shared/game/petal_effects.h"

#include "server/replication.h"
#include "server/squads.h"
#include "server/systems/combat.h"
#include "server/systems/petals.h"
#include "server/systems/movement.h"
#include "server/systems/petals.h"
#include "shared/ecs/command_buffer.h"
#include "shared/ecs/components/bounty.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/effect.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/loadout.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/npc.h"
#include "shared/ecs/components/petal.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/query.h"
#include "shared/ecs/world.h"
#include "shared/game/config.h"
#include "shared/game/npc.h"
#include "shared/game/spatial.h"
#include "shared/game/terrain.h"
#include "shared/net/protocol.h"

#include <cmath>
#include <string>
#include <vector>
#include "fixture_content.h"

using namespace flix;

namespace {

// The world plus everything run() needs, so a test spends its lines on the
// behaviour under test rather than on assembling four collaborators.
struct Arena {
    World world;
    SpatialGrid grid;
    CommandBuffer commands{world};
    EventQueue events;
    CombatSystem combat;
    /// No content loaded: every petal reads as the registry's placeholder,
    /// which is inert. Tests that need real petal stats pass their own.
    ContentRegistry noContent;
    Query<Transform, Body> collidable{world};

    // Look up the actor.
    // Time O(1), space O(1).
    Entity actor(Vec2 at, double radius, double health, Team team, double mass = 1.0) {
        const Entity e = world.create();
        world.add<Transform>(e, Transform{at, 0.0});
        world.add<Motion>(e);
        world.add<Body>(e, Body{radius, mass});
        world.add<Health>(e, Health{health, health, 0.0, 0.0});
        world.add<Faction>(e, Faction{team, false});
        return e;
    }

    // Look up the player.
    // Time O(1), space O(1).
    Entity player(Vec2 at) {
        const Entity e = actor(at, 20.0, 100.0, Team::Players);
        world.add<PlayerTag>(e);
        world.add<PlayerProgress>(e);
        return e;
    }

    // Look up the mob.
    // Time O(1), space O(1).
    Entity mob(Vec2 at, double health, double xp = 0.0, double radius = 20.0) {
        const Entity e = actor(at, radius, health, Team::Hostiles);
        world.add<MobTag>(e);
        Bounty bounty;
        bounty.xp = xp;
        world.add<Bounty>(e, std::move(bounty));
        return e;
    }

    // The server rebuilds the broadphase at the top of every tick; a test that
    // forgets to would see combat find nothing and pass for the wrong reason.
    // Rebuild the grid.
    // Time O(entities + T), space O(S).
    void rebuildGrid() {
        grid.clear();
        // Add the body to the spatial grid.
        // Callback time O(cells + newSlots), space O(S) (including insert()).
        collidable.each([&](Entity e, Transform& transform, Body& body) {
            grid.insert(e, Realm::Overworld, transform.position, body.radius);
        });
    }

    // Advance the arena by one step.
    // Time O(T), space O(S) (including rebuildGrid() and run()).
    void step(double nowMillis, const ContentRegistry& content, double dt = net::kTickSeconds) {
        rebuildGrid();
        combat.run(world, grid, content, nowMillis, dt, commands, events);
    }
    // Advance the arena by one step.
    // Time O(T), space O(S).
    void step(double nowMillis) { step(nowMillis, noContent); }

    /// One tick against the grid GameServer builds, which files every body
    /// EXCEPT the projectiles: combat has to find those in its own index.
    /// Advance with server grid.
    /// Time O(bodies + T), space O(S).
    void stepWithServerGrid(double nowMillis) {
        grid.clear();
        Query<Transform, Body> bodies{world};
        bodies.without<ProjectileTag>();
        // Add the body to the spatial grid.
        // Callback time O(cells + newSlots), space O(S) (including insert()).
        bodies.each([&](Entity e, Transform& transform, Body& body) {
            grid.insert(e, Realm::Overworld, transform.position, body.radius);
        });
        combat.run(world, grid, noContent, nowMillis, net::kTickSeconds, commands, events);
    }

    // Get the health.
    // Time O(1), space O(1).
    double health(Entity e) { return world.get<Health>(e).current; }
};

// Get the slow factor.
// Time O(1), space O(1).
double slowFactorOf(World& world, Entity e) {
    const Afflictions* afflictions = world.tryGet<Afflictions>(e);
    return afflictions != nullptr ? afflictions->slowFactor : 1.0;
}

// Check that a shield is extra HP that runs down before health.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_shield_is_extra_hp_that_runs_down_before_health) {
    Arena arena;
    const Entity player = arena.player({0, 0});
    const Entity mob = arena.mob({100, 0}, 100);
    arena.world.add<ShieldState>(player, ShieldState{20.0});

    // Swallowed whole, and the pool pays for it.
    arena.combat.applyDamage(arena.world, player, mob, 15.0, 1000.0);
    CHECK_NEAR(arena.health(player), 100.0, 1e-9);
    CHECK_NEAR(arena.world.get<ShieldState>(player).amount, 5.0, 1e-9);

    // A drip drains it too; only the overflow reaches the bar.
    arena.combat.applyDamage(arena.world, player, mob, 8.0, 1100.0, DamageKind::Poison);
    CHECK_NEAR(arena.health(player), 97.0, 1e-9);
    CHECK(!arena.world.get<ShieldState>(player).active());

    // Spent: the next hit lands in full.
    arena.combat.applyDamage(arena.world, player, mob, 15.0, 1200.0);
    CHECK_NEAR(arena.health(player), 82.0, 1e-9);
}

// Check that a shield shrinks like gardns and is gone below half a point.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_shield_shrinks_like_gardns_and_is_gone_below_half_a_point) {
    Arena arena;
    const Entity player = arena.player({0, 0});
    arena.world.add<ShieldState>(player, ShieldState{50.0});

    // One time constant of ticks leaves 1/e of it, whatever its size.
    const int ticks = static_cast<int>(std::lround(kShieldDecaySeconds / net::kTickSeconds));
    double now = 1000.0;
    for (int i = 0; i < ticks; ++i) arena.step(now += net::kTickSeconds * 1000.0);
    const double expected = 50.0 * std::exp(-ticks * net::kTickSeconds / kShieldDecaySeconds);
    CHECK_NEAR(arena.world.get<ShieldState>(player).amount, expected, 1e-6);

    arena.world.get<ShieldState>(player).amount = 0.51;
    for (int i = 0; i < 30; ++i) arena.step(now += net::kTickSeconds * 1000.0);
    CHECK_NEAR(arena.world.get<ShieldState>(player).amount, 0.0, 1e-12);
}

// Check that a direct player hit grants the post hit window.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_direct_player_hit_grants_the_post_hit_window) {
    Arena arena;
    const Entity player = arena.player({0, 0});
    const Entity mob = arena.mob({100, 0}, 100);

    CHECK(!arena.combat.applyDamage(arena.world, player, mob, 10.0, 1000.0).refused);
    CHECK_NEAR(arena.health(player), 90.0, 1e-9);
    CHECK_NEAR(arena.world.get<Health>(player).hitCooldownUntilMillis, 1000.0 + kPostHitInvulnerabilityMillis, 1e-9);
    CHECK(arena.combat.applyDamage(arena.world, player, mob, 10.0, 999.0 + kPostHitInvulnerabilityMillis).refused);
    CHECK_NEAR(arena.health(player), 90.0, 1e-9);
    CHECK(!arena.combat.applyDamage(arena.world, player, mob, 10.0,
                                    1000.0 + kPostHitInvulnerabilityMillis).refused);
    CHECK_NEAR(arena.health(player), 80.0, 1e-9);
}

// Check that the post hit window is not replicated as invulnerability.
// Time O(T), space O(S) (including applyDamage()).
TEST(the_post_hit_window_is_not_replicated_as_invulnerability) {
    Arena arena;
    const Entity player = arena.player({0, 0});
    const Entity mob = arena.mob({100, 0}, 100);

    // A mob's bite refuses the next one for a moment, but the bar must not turn
    // the spawn shield's yellow every time it lands.
    CHECK(!arena.combat.applyDamage(arena.world, player, mob, 10.0, 1000.0).refused);
    CHECK(arena.combat.applyDamage(arena.world, player, mob, 10.0, 1010.0).refused);
    CHECK((computeEntityState(arena.world, player, 1010.0) & net::StateInvulnerable) == 0);

    // Real invulnerability still shows.
    arena.world.get<Health>(player).invulnerableUntilMillis = 5000.0;
    CHECK((computeEntityState(arena.world, player, 1010.0) & net::StateInvulnerable) != 0);
}

// Check that a sponge queues a direct hit and repays it after invulnerability.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sponge_queues_a_direct_hit_and_repays_it_after_invulnerability) {
    Arena arena;
    const Entity player = arena.player({0, 0});
    const Entity mob = arena.mob({100, 0}, 100);
    PlayerModifiers modifiers;
    modifiers.spongeDamageDurationMillis = 1000.0;
    modifiers.hasSponge = true;
    arena.world.add<PlayerModifiers>(player, modifiers);

    const DamageResult hit = arena.combat.applyDamage(arena.world, player, mob, 10.0, 1000.0);
    CHECK(!hit.refused);
    CHECK_NEAR(hit.applied, 0.0, 1e-12);
    CHECK_NEAR(arena.health(player), 100.0, 1e-9);
    CHECK_EQ(arena.world.get<SpongeDamageState>(player).effects.size(), std::size_t(1));

    arena.step(1000.0 + 0.5 * kPostHitInvulnerabilityMillis);
    CHECK_NEAR(arena.health(player), 100.0, 1e-9);
    arena.step(1000.0 + kPostHitInvulnerabilityMillis + net::kTickMillis);
    CHECK_NEAR(arena.health(player), 100.0 - 10.0 * net::kTickSeconds, 1e-9);
}

// --- synthetic content ------------------------------------------------------
//
// Hand-written rather than the shipped tables: these tests assert on exact
// numbers, and pinning them to whatever balance mobs.json currently ships
// would make a tuning change look like a combat regression.

struct Fixture {
    ContentRegistry registry;
    std::string error;
    bool ok = false;
    std::uint16_t sting = kInvalidIndex;
    std::uint16_t plain = kInvalidIndex;
    std::uint16_t jelly = kInvalidIndex;
    std::uint16_t venom = kInvalidIndex;
    std::uint16_t frost = kInvalidIndex;
    std::uint16_t spore = kInvalidIndex;
    std::uint16_t grunt = kInvalidIndex;
    std::uint16_t glitch = kInvalidIndex;
    std::uint16_t bubble = kInvalidIndex;
    std::uint16_t burr = kInvalidIndex;
    std::uint16_t taproot = kInvalidIndex;
    std::uint16_t dandy = kInvalidIndex;
    std::uint16_t privet = kInvalidIndex;
    std::uint16_t boney = kInvalidIndex;
    std::uint16_t clawy = kInvalidIndex;
    std::uint16_t dice = kInvalidIndex;
    std::uint16_t bean = kInvalidIndex;
    std::uint16_t fangy = kInvalidIndex;
    std::uint16_t moon = kInvalidIndex;
    std::uint16_t plank = kInvalidIndex;
    std::uint16_t tomato = kInvalidIndex;
    std::uint16_t basil = kInvalidIndex;
    std::uint16_t saucer = kInvalidIndex;
    std::uint16_t yinYang = kInvalidIndex;
    std::uint16_t divider = kInvalidIndex;
    std::uint16_t cpp = kInvalidIndex;
    std::uint16_t cMinus = kInvalidIndex;
    std::uint16_t triangle = kInvalidIndex;
    std::uint16_t clip = kInvalidIndex;
};

// Get the fixture.
// Time O(T), space O(S).
const Fixture& fixture() {
    // Read the current state.
    // Callback time O(T), space O(S) (including loadFixtureContent() and tempDir()).
    static const Fixture state = [] {
        Fixture f;
        // `poison` is per MILLISECOND in the JSON, so 0.01 is 10/second.
        f.ok = test::loadFixtureContent(f.registry, testsupport::tempDir("flix_combat_tests"),
            R"({
              "grunt":{"name":"Grunt","health":10,"damage":5,"size":1,"speed":0.2,"section":[0]},
              "glitch":{"name":"Glitch","health":250,"damage":25,"size":1,"speed":0.5,"section":[7]},
              "bubble":{"name":"Bubble","health":1,"damage":5,"size":1,"speed":0},
              "c++":{"name":"C++","health":175,"damage":22,"size":1,"speed":0.2,"groups":{"computer":0.01}},
              "c--":{"name":"C--","health":175,"damage":22,"size":1,"speed":0.2}
            })",
            R"({
              "frost":{"name":"Frost","damage":1,"health":5,"size":1,"slowFactor":0.5,"slowDuration":1000},
              "sting":{"name":"Sting","damage":10,"health":5,"size":1,"knockback":2,"damageCooldown":500},
              "plain":{"name":"Plain","damage":10,"health":5,"size":1},
              "jelly":{"mechanics":{"rarityShove":true},"rarityStats":{"knockback":[10.5,35,70,175,350,1260,7000,17500,35000,70000]},
                  "name":"Jelly","damage":1,"health":5,"size":1,"knockback":15},
              "dart":{"name":"Dart","damage":100,"health":10,"size":1,"unshotDamage":0.05},
              "full":{"name":"Full","damage":100,"health":10,"size":1},
              "dud":{"name":"Dud","damage":100,"health":10,"size":1,"unshotDamage":0},
              "honey":{"mechanics":{"lureRadius":400,"lureRadiusPerTier":50},"scaling":{"slowDurationGrowth":0.375},
                  "name":"Honey","damage":10,"health":10,"size":1},
              "venom":{"name":"Venom","damage":1,"health":5,"size":1,"poison":0.01,"poisonDuration":2000},
              "spore":{"name":"Spore","damage":0,"health":6,"size":1,"knockback":3,"poison":0.01,"poisonDuration":2000},
              "burr":{"name":"Burr","damage":5,"health":5,"size":1,"armorReduction":1.5},
              "taproot":{"name":"Taproot","damage":10,"health":10,"size":1,"armorPerStack":12},
              "dandy":{"name":"Dandy","damage":8,"health":8,"size":1,"noHealDuration":10000},
              "privet":{"mechanics":{"spentOnHit":true},"flatHealth":true,"scaling":{"reloadFactor":0.7,"reloadCapTier":"eternal"},
                  "name":"Privet","damage":0,"health":50,"size":0.6,"cooldown":4000,"extraPoisonDuration":200},
              "boney":{"name":"Boney","damage":14,"health":10,"size":1,"petalArmor":10},
              "clawy":{"name":"Clawy","damage":5,"health":10,"size":1,"clawCritDamage":100},
              "dice":{"mechanics":{"critChance":0.05,"critChancePerLuck":0.04,"critMultiplier":35},
                  "name":"Dice","damage":5,"health":10,"size":1},
              "bean":{"mechanics":{"aloneDamageScale":2},
                  "name":"Bean","damage":5,"health":10,"size":1},
              "fangy":{"name":"Fangy","damage":15,"health":1,"size":1,"lifesteal":0.35},
              "moon":{"mechanics":{"anchorRing":true},"scaling":{"radiusPerTier":30},
                  "name":"Moon","damage":10,"health":1000,"size":2.6},
              "plank":{"mechanics":{"shotDamageScale":20},
                  "name":"Plank","damage":18,"health":15,"size":3},
              "tomato":{"mechanics":{"growthStepMs":1000,"maxGrowth":14},
                  "name":"Tomato","damage":5,"health":10,"size":1},
              "basil":{"scaling":{"healBonus":0.2,"healBonusPerTier":0.05},
                  "name":"Basil","damage":5,"health":15,"size":1.3,"defendOnly":true,"ignoresMobs":true},
              "saucer":{"name":"Saucer","damage":10,"health":5,"size":1,"projectile":{"speed":300,"distance":500,"summonMobType":"grunt","summonMax":3}},
              "yin_yang":{"mechanics":{"cycleRingSpin":true,"invertCpp":true},
                  "name":"Yin Yang","damage":10,"health":10,"size":1},
              "divider":{"mechanics":{"divideMobs":true},
                  "name":"Divider","damage":0,"health":null,"size":1},
              "triangle":{"mechanics":{"damagePerCopy":0.8},
                  "name":"Triangle","damage":10,"health":1000,"size":1},
              "clip":{"name":"Clip","damage":10,"health":1000,"size":1,"bonusMobGroup":"computer","bonusMobGroupDamage":3}
            })",
            f.error);
        f.sting = f.registry.petalIndex("sting");
        f.plain = f.registry.petalIndex("plain");
        f.jelly = f.registry.petalIndex("jelly");
        f.venom = f.registry.petalIndex("venom");
        f.frost = f.registry.petalIndex("frost");
        f.spore = f.registry.petalIndex("spore");
        f.grunt = f.registry.mobIndex("grunt");
        f.glitch = f.registry.mobIndex("glitch");
        f.bubble = f.registry.mobIndex("bubble");
        f.burr = f.registry.petalIndex("burr");
        f.taproot = f.registry.petalIndex("taproot");
        f.dandy = f.registry.petalIndex("dandy");
        f.privet = f.registry.petalIndex("privet");
        f.boney = f.registry.petalIndex("boney");
        f.clawy = f.registry.petalIndex("clawy");
        f.dice = f.registry.petalIndex("dice");
        f.bean = f.registry.petalIndex("bean");
        f.fangy = f.registry.petalIndex("fangy");
        f.moon = f.registry.petalIndex("moon");
        f.plank = f.registry.petalIndex("plank");
        f.tomato = f.registry.petalIndex("tomato");
        f.basil = f.registry.petalIndex("basil");
        f.saucer = f.registry.petalIndex("saucer");
        f.yinYang = f.registry.petalIndex("yin_yang");
        f.divider = f.registry.petalIndex("divider");
        f.cpp = f.registry.mobIndex("c++");
        f.cMinus = f.registry.mobIndex("c--");
        f.triangle = f.registry.petalIndex("triangle");
        f.clip = f.registry.petalIndex("clip");
        return f;
    }();
    return state;
}

} // namespace

// Check that a shooter's petal deals only its unshot share by touch.
// Time O(T), space O(S) (including step()).
TEST(a_petal_not_yet_shot_deals_only_its_unshot_share) {
    const Fixture& f = fixture();
    Arena a;
    const Entity player = a.player({5000, 5000});
    const Entity weak = a.mob({1000, 1000}, 1000.0);
    const Entity none = a.mob({2000, 1000}, 1000.0);
    const Entity whole = a.mob({3000, 1000}, 1000.0);
    // Put one of the player's petals on a mob.
    // Callback time O(1), space O(1).
    const auto touch = [&](const char* id, Vec2 at) {
        const Entity petal = a.world.create();
        a.world.add<PetalTag>(petal);
        PetalInstance instance;
        instance.owner = player;
        instance.configIndex = f.registry.petalIndex(id);
        a.world.add<PetalInstance>(petal, instance);
        a.world.add<Transform>(petal, Transform{at, 0.0});
        a.world.add<Body>(petal, Body{10.0, 1.0});
        a.world.add<Health>(petal, Health{10.0, 10.0, 0.0, 0.0});
        a.world.add<HitCooldowns>(petal);
        a.world.add<Faction>(petal, Faction{Team::Players, false});
    };
    touch("dart", {1000, 1000});
    touch("dud", {2000, 1000});
    touch("full", {3000, 1000});
    a.step(1000.0, f.registry);
    const double full = 1000.0 - a.world.get<Health>(whole).current;
    CHECK(full >= 100.0);
    CHECK_NEAR(1000.0 - a.world.get<Health>(weak).current, full * 0.05, 1e-6);
    CHECK_NEAR(a.world.get<Health>(none).current, 1000.0, 1e-6);
}

// ---------------------------------------------------------------------------
// Honey
// ---------------------------------------------------------------------------

// Check that a honey lures every mob round its flower, hit or not.
// Time O(T), space O(S) (including step()).
TEST(a_honey_lures_every_mob_near_its_flower_and_not_only_what_it_hits) {
    const Fixture& f = fixture();
    const std::uint16_t honey = f.registry.petalIndex("honey");
    Arena a;
    const Entity player = a.player({1000, 1000});
    Loadout loadout;
    loadout.slots[0].configIndex = honey;
    loadout.slots[0].rarity = Rarity::Common;
    a.world.add<Loadout>(player, loadout);
    const Entity near = a.mob({1300, 1000}, 100.0);
    const Entity behind = a.mob({1000, 700}, 100.0);
    const Entity far = a.mob({2000, 1000}, 100.0);
    const Entity pet = a.mob({1050, 1000}, 100.0);
    a.world.add<Pet>(pet);

    // Get the flower a mob is lured by.
    // Callback time O(1), space O(1).
    const auto lurer = [&](Entity mob) {
        const Afflictions* lure = a.world.tryGet<Afflictions>(mob);
        return lure != nullptr ? lure->luredBy : NULL_ENTITY;
    };
    a.step(1000.0, f.registry);
    CHECK_EQ(lurer(near), player);
    CHECK_EQ(lurer(behind), player);
    CHECK_EQ(lurer(far), NULL_ENTITY);
    CHECK_EQ(lurer(pet), NULL_ENTITY);
    CHECK_NEAR(a.world.get<Afflictions>(near).luredUntilMillis, 31000.0, 1e-6);

    // Broken, it draws nothing: the lure already on a mob is left to run out.
    a.world.get<Loadout>(player).slots[0].broken = true;
    a.world.get<Transform>(far).position = {1200, 1000};
    a.step(2000.0, f.registry);
    CHECK_EQ(lurer(far), NULL_ENTITY);
    CHECK_NEAR(a.world.get<Afflictions>(near).luredUntilMillis, 31000.0, 1e-6);
}

// ---------------------------------------------------------------------------
// applyDamage: the single path
// ---------------------------------------------------------------------------

// Check that a damage event carries the share of max health the hit took.
// Time O(events + T), space O(events + S) (including beginTick() and applyDamage()).
TEST(a_damage_event_carries_the_share_of_max_health_the_hit_took) {
    // The client's hit flash is as bright as the hit was big against the
    // whole bar, so the event says that as well as the number.
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 200.0);
    a.world.add<NetId>(mob, NetId{11});

    a.combat.beginTick(a.world, 1000.0, net::kTickSeconds, a.events);
    a.combat.applyDamage(a.world, mob, player, 50.0, 1000.0);
    // Overkill: only what was left counts, against the same max.
    a.combat.applyDamage(a.world, mob, player, 500.0, 1001.0);

    std::vector<double> shares;
    for (const WireEvent& event : a.events.events()) {
        if (event.kind == net::EventKind::Damage && event.netId == 11) shares.push_back(event.radius);
    }
    CHECK_EQ(shares.size(), std::size_t(2));
    if (shares.size() == 2) {
        CHECK_NEAR(shares[0], 0.25, 1e-9);
        CHECK_NEAR(shares[1], 0.75, 1e-9);
    }
}

// Check that a struck petal is reported to flash and never to be numbered.
// Time O(T), space O(S) (including beginTick() and applyDamage()).
TEST(a_struck_petal_is_reported_to_flash_and_never_to_be_numbered) {
    // A petal has no number over it, but it is struck like any body -- the
    // bite it pays for its own swing, a flower's petal in PVP -- and flashes.
    Arena a;
    const Entity owner = a.player({2000, 2000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<NetId>(mob, NetId{11});
    const Entity petal = a.world.create();
    a.world.add<PetalTag>(petal);
    PetalInstance instance;
    instance.owner = owner;
    instance.slot = 3;
    a.world.add<PetalInstance>(petal, instance);
    a.world.add<Transform>(petal, Transform{{1025, 1000}, 0.0});
    a.world.add<Health>(petal, Health{40.0, 40.0, 0.0, 0.0});
    a.world.add<Faction>(petal, Faction{Team::Players, false});
    a.world.add<NetId>(petal, NetId{21});

    // Look up the events.
    // Callback time O(events), space O(events) (amortized).
    const auto eventsFor = [&](std::uint32_t netId) {
        std::vector<WireEvent> out;
        for (const WireEvent& event : a.events.events()) {
            if (event.kind == net::EventKind::Damage && event.netId == netId) out.push_back(event);
        }
        return out;
    };

    a.combat.beginTick(a.world, 1000.0, net::kTickSeconds, a.events);
    a.combat.applyDamage(a.world, petal, mob, 10.0, 1000.0, DamageKind::Recoil);
    a.combat.applyDamage(a.world, mob, petal, 10.0, 1000.0);
    std::vector<WireEvent> petalHits = eventsFor(21);
    CHECK_EQ(petalHits.size(), std::size_t(1));
    if (petalHits.size() == 1) {
        CHECK((petalHits[0].flag & net::DamageFlashOnly) != 0);
        CHECK_NEAR(petalHits[0].radius, 0.25, 1e-9);
        CHECK_NEAR(petalHits[0].position.x, 1025.0, 1e-9);
        // Worn in slot 3, so its tile on the owner's bar flashes too.
        CHECK_EQ(petalHits[0].wornBy, owner);
        CHECK_EQ(static_cast<int>(petalHits[0].wornSlot), 3);
        CHECK(!petalHits[0].wearerOnly);
    }
    // The mob's own hit is numbered as it always was.
    const std::vector<WireEvent> mobHits = eventsFor(11);
    CHECK_EQ(mobHits.size(), std::size_t(1));
    if (mobHits.size() == 1) {
        CHECK((mobHits[0].flag & net::DamageFlashOnly) == 0);
        CHECK_EQ(mobHits[0].wornBy, NULL_ENTITY);
    }

    // The blow that breaks it goes to the wearer alone, for the tile: a broken
    // petal is not drawn again, so nothing of it is left in the world.
    a.combat.applyDamage(a.world, petal, mob, 100.0, 1100.0, DamageKind::Recoil);
    CHECK(a.world.has<Dead>(petal));
    petalHits = eventsFor(21);
    CHECK_EQ(petalHits.size(), std::size_t(2));
    if (petalHits.size() == 2) {
        CHECK(petalHits[1].wearerOnly);
        CHECK_EQ(petalHits[1].wornBy, owner);
    }

    // A body with a pool and no tile -- a seed on a mob's ring -- flashes
    // while it stands and sends nothing for the blow that breaks it.
    const Entity seed = a.world.create();
    a.world.add<Transform>(seed, Transform{{1000, 1040}, 0.0});
    a.world.add<Health>(seed, Health{40.0, 40.0, 0.0, 0.0});
    a.world.add<Faction>(seed, Faction{Team::Hostiles, false});
    a.world.add<NetId>(seed, NetId{22});
    a.combat.applyDamage(a.world, seed, owner, 10.0, 1200.0);
    std::vector<WireEvent> seedHits = eventsFor(22);
    CHECK_EQ(seedHits.size(), std::size_t(1));
    if (seedHits.size() == 1) CHECK_EQ(seedHits[0].wornBy, NULL_ENTITY);
    a.combat.applyDamage(a.world, seed, owner, 100.0, 1300.0);
    CHECK(a.world.has<Dead>(seed));
    CHECK_EQ(eventsFor(22).size(), std::size_t(1));
}

// Check that damage reduces health and death marks dead exactly once.
// Time O(T), space O(S) (including applyDamage()).
TEST(damage_reduces_health_and_death_marks_dead_exactly_once) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0, 60.0);

    const DamageResult first = a.combat.applyDamage(a.world, mob, player, 30.0, 1000.0);
    CHECK(!first.refused);
    CHECK(!first.killed);
    CHECK_NEAR(first.applied, 30.0, 1e-9);
    CHECK_NEAR(a.health(mob), 70.0, 1e-9);
    // The white flash is set by the hit, not by a separate system.
    CHECK(a.world.get<Health>(mob).flashUntilMillis > 1000.0);
    CHECK(!a.world.has<Dead>(mob));

    // Overkill is clamped to what was actually left, so the ledger records
    // damage dealt and not damage swung.
    const DamageResult killing = a.combat.applyDamage(a.world, mob, player, 500.0, 1010.0);
    CHECK(killing.killed);
    CHECK_NEAR(killing.applied, 70.0, 1e-9);
    CHECK_NEAR(a.health(mob), 0.0, 1e-9);
    CHECK(a.world.has<Dead>(mob));
    CHECK_EQ(a.world.get<Dead>(mob).killer, player);

    // A corpse is not a target: a second killing blow would pay the bounty twice.
    const DamageResult afterwards = a.combat.applyDamage(a.world, mob, player, 10.0, 1020.0);
    CHECK(afterwards.refused);
    CHECK(!afterwards.killed);
    CHECK_EQ(a.combat.deaths().size(), std::size_t(1));
    CHECK_EQ(a.combat.deaths()[0].entity, mob);
    CHECK(!a.combat.deaths()[0].wasPlayer);
}

// Check that an invulnerable target takes nothing until protection lapses.
// Time O(T), space O(S) (including applyDamage()).
TEST(an_invulnerable_target_takes_nothing_until_protection_lapses) {
    Arena a;
    const Entity mob = a.mob({1000, 1000}, 100.0);
    const Entity player = a.player({1000, 1000});
    a.world.get<Health>(player).invulnerableUntilMillis = 5000.0;

    const DamageResult blocked = a.combat.applyDamage(a.world, player, mob, 50.0, 4999.0);
    CHECK(blocked.refused);
    CHECK_NEAR(blocked.applied, 0.0, 1e-12);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    // Not even a flash: a refused hit leaves no trace at all.
    CHECK_NEAR(a.world.get<Health>(player).flashUntilMillis, 0.0, 1e-12);

    // The bound is exclusive, so the tick it expires on already lands.
    const DamageResult landed = a.combat.applyDamage(a.world, player, mob, 50.0, 5000.0);
    CHECK(!landed.refused);
    CHECK_NEAR(a.health(player), 50.0, 1e-9);
}

// Check that non finite and zero damage are refused but negative damage heals mobs.
// Time O(T), space O(S) (including applyDamage()).
TEST(non_finite_and_zero_damage_are_refused_but_negative_damage_heals_mobs) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);

    const double nan = std::nan("");
    CHECK(a.combat.applyDamage(a.world, mob, player, nan, 0.0).refused);
    CHECK(a.combat.applyDamage(a.world, mob, player, INFINITY, 0.0).refused);
    CHECK(!a.combat.applyDamage(a.world, mob, player, -5.0, 0.0).refused);
    CHECK(a.combat.applyDamage(a.world, mob, player, 0.0, 0.0).refused);
    // A NaN that got through would sit below zero forever and never compare
    // its way back out.
    CHECK_NEAR(a.health(mob), 105.0, 1e-9);
    CHECK(!a.world.has<Dead>(mob));
}

// Check that a target with no health component cannot be damaged.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_target_with_no_health_component_cannot_be_damaged) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity scenery = a.world.create();
    a.world.add<Transform>(scenery, Transform{{1000, 1000}, 0.0});
    CHECK(a.combat.applyDamage(a.world, scenery, player, 10.0, 0.0).refused);
    CHECK(!a.world.has<Dead>(scenery));
}

// ---------------------------------------------------------------------------
// Shared segment health (the leech)
// ---------------------------------------------------------------------------

namespace {

/// A leech: a head plus `count` bodies, joined both ways and all drawing on the
/// head's pool. Built by hand rather than spawned so the test says what the
/// damage path is promised, without a content registry in the way.
/// Get the shared chain.
/// Time O(items), space O(items) (amortized).
std::vector<Entity> sharedChain(Arena& a, int count, double health) {
    std::vector<Entity> chain;
    chain.push_back(a.mob({1000, 1000}, health, 7.0));
    for (int i = 1; i <= count; ++i) {
        chain.push_back(a.mob({1000 + 40.0 * i, 1000}, health, 1.0));
    }
    for (std::size_t i = 0; i < chain.size(); ++i) {
        BodySegment link;
        link.sharedHealth = true;
        link.head = i == 0;
        link.chainHead = chain[0];
        link.segmentIndex = static_cast<int>(i);
        if (i > 0) link.ahead = chain[i - 1];
        if (i + 1 < chain.size()) link.behind = chain[i + 1];
        a.world.add<BodySegment>(chain[i], link);
    }
    return chain;
}

} // namespace

// Check that a leech spends one health pool however many bodies are hit.
// Time O(entities + items + T), space O(S) (including sharedChain() and applyDamage()).
TEST(a_leech_spends_one_health_pool_however_many_bodies_are_hit) {
    Arena a;
    const std::vector<Entity> chain = sharedChain(a, 9, 100.0);
    const Entity player = a.player({1000, 1000});

    // Hit the TAIL. The pool is the head's, so that is the bar that moves --
    // and every body reads the same fraction back, because a leech shows one
    // animal's health on ten sprites.
    const DamageResult tail = a.combat.applyDamage(a.world, chain.back(), player, 30.0, 1000.0);
    CHECK(!tail.refused);
    CHECK_NEAR(tail.applied, 30.0, 1e-9);
    for (const Entity segment : chain) CHECK_NEAR(a.health(segment), 70.0, 1e-9);
    // Hit anywhere, flash everywhere: the animal reacts, not the bead.
    for (const Entity segment : chain) {
        CHECK(a.world.get<Health>(segment).flashUntilMillis > 1000.0);
    }

    // A second body takes the pool down further still rather than starting a
    // fresh 100 of its own.
    a.combat.applyDamage(a.world, chain[4], player, 30.0, 1010.0);
    for (const Entity segment : chain) CHECK_NEAR(a.health(segment), 40.0, 1e-9);

    // The ledger is the head's alone, wherever the swings landed, so the XP,
    // the loot slots and the kill gallery cannot pay a leech out ten times.
    CHECK_EQ(a.world.get<Bounty>(chain[0]).contributors().size(), std::size_t(1));
    CHECK_NEAR(a.world.get<Bounty>(chain[0]).contributors()[0].damage, 60.0, 1e-9);
    for (std::size_t i = 1; i < chain.size(); ++i) {
        CHECK(a.world.get<Bounty>(chain[i]).contributors().empty());
    }
}

// Check that emptying a leechs pool kills every body at once.
// Time O(entities + deaths + T), space O(S) (including sharedChain() and applyDamage()).
TEST(emptying_a_leechs_pool_kills_every_body_at_once) {
    Arena a;
    const std::vector<Entity> chain = sharedChain(a, 9, 100.0);
    const Entity player = a.player({1000, 1000});

    // The killing blow lands on a middle segment: an animal with one pool is
    // finished wherever it is emptied, and nothing is left crawling.
    const DamageResult killing = a.combat.applyDamage(a.world, chain[3], player, 500.0, 1000.0);
    CHECK(killing.killed);
    for (const Entity segment : chain) {
        CHECK(a.world.has<Dead>(segment));
        CHECK_EQ(a.world.get<Dead>(segment).killer, player);
        CHECK_NEAR(a.health(segment), 0.0, 1e-9);
    }
    // One death record per body -- the reaper and the client both work off
    // them -- but only the head carries a ledger, so only the head pays.
    CHECK_EQ(a.combat.deaths().size(), chain.size());
    CHECK_EQ(a.combat.deaths()[0].entity, chain[0]);
    // And only the head's is a kill a blow made: the rest went down with it,
    // so a totem stacks once for the animal.
    CHECK(a.combat.deaths()[0].struck);
    for (std::size_t i = 1; i < a.combat.deaths().size(); ++i) {
        CHECK(!a.combat.deaths()[i].struck);
    }

    // And the corpse stays a corpse: a hit on any body afterwards is refused
    // rather than killing the animal a second time.
    CHECK(a.combat.applyDamage(a.world, chain.back(), player, 10.0, 1010.0).refused);
    CHECK_EQ(a.combat.deaths().size(), chain.size());
}

// Check that a status thrown at any leech body lands on the animal.
// Time O(items + T), space O(S).
TEST(a_status_thrown_at_any_leech_body_lands_on_the_animal) {
    Arena a;
    const std::vector<Entity> chain = sharedChain(a, 4, 100.0);
    const Entity player = a.player({1000, 1000});
    a.world.add<Armor>(chain[0], Armor{5.0});

    // Poison, a slow and an armour strip, all thrown at the TAIL. Each has to
    // arrive where the damage path will read it back: poison ticks against the
    // pool, the strip is subtracted from the pool owner's armour, and the slow
    // is only meaningful on the one body in the chain that steers.
    a.combat.applyPoison(a.world, chain.back(), player, 10.0, 1000.0, 0.0);
    a.combat.applySlow(a.world, chain.back(), 0.5, 1000.0, Rarity::Common, 0.0);
    a.combat.applyArmorShred(a.world, chain.back(), 4.0, 0.0);

    const Afflictions& head = a.world.get<Afflictions>(chain[0]);
    CHECK_NEAR(head.poisonPerSecond, 10.0, 1e-9);
    CHECK_NEAR(head.slowFactor, 0.5, 1e-9);
    CHECK_NEAR(head.armorShred, 4.0, 1e-9);
    for (std::size_t i = 1; i < chain.size(); ++i) CHECK(!a.world.has<Afflictions>(chain[i]));

    // And the strip is worth what it says: 5 armour less 4 stripped leaves 1
    // off a hit thrown at a body that carries no armour of its own.
    const DamageResult hit = a.combat.applyDamage(a.world, chain.back(), player, 20.0, 0.0);
    CHECK_NEAR(hit.applied, 19.0, 1e-9);
}

// Check that a centipede keeps a pool per segment.
// Time O(entities + T), space O(S) (including sharedChain() and applyDamage()).
TEST(a_centipede_keeps_a_pool_per_segment) {
    Arena a;
    const std::vector<Entity> chain = sharedChain(a, 4, 100.0);
    // The same chain with the flag off is the other family: each bead is its
    // own mob, which is what lets a centipede be cut in half.
    for (const Entity segment : chain) a.world.get<BodySegment>(segment).sharedHealth = false;
    const Entity player = a.player({1000, 1000});

    a.combat.applyDamage(a.world, chain[2], player, 500.0, 1000.0);
    CHECK(a.world.has<Dead>(chain[2]));
    CHECK(!a.world.has<Dead>(chain[0]));
    CHECK(!a.world.has<Dead>(chain[3]));
    CHECK_NEAR(a.health(chain[0]), 100.0, 1e-9);
    CHECK_NEAR(a.health(chain[3]), 100.0, 1e-9);
    CHECK_EQ(a.combat.deaths().size(), std::size_t(1));
}

// Check that a severed leech half carries the pool it was left with.
// Time O(items + T), space O(S) (including sharedChain() and applyDamage()).
TEST(a_severed_leech_half_carries_the_pool_it_was_left_with) {
    Arena a;
    const std::vector<Entity> chain = sharedChain(a, 4, 100.0);
    const Entity player = a.player({1000, 1000});
    a.combat.applyDamage(a.world, chain[2], player, 40.0, 1000.0);

    // The head is taken off the map without dying -- the despawn sweep, which
    // destroys rather than kills -- and the chain pass cuts the link behind
    // it. What is left is a shorter animal, still one pool, still the one it
    // had: the front of whatever remains owns it.
    a.world.destroy(chain[0]);
    a.world.get<BodySegment>(chain[1]).ahead = NULL_ENTITY;
    a.world.get<BodySegment>(chain[1]).head = true;

    a.combat.applyDamage(a.world, chain.back(), player, 25.0, 1010.0);
    for (std::size_t i = 1; i < chain.size(); ++i) CHECK_NEAR(a.health(chain[i]), 35.0, 1e-9);
    CHECK_NEAR(a.world.get<Bounty>(chain[1]).contributors()[0].damage, 25.0, 1e-9);
}

// ---------------------------------------------------------------------------
// Factions
// ---------------------------------------------------------------------------

// Check that same team damage is refused but PvP friendly fire lands.
// Time O(T), space O(S) (including applyDamage()).
TEST(same_team_damage_is_refused_but_pvp_friendly_fire_lands) {
    Arena a;
    const Entity first = a.player({1000, 1000});
    const Entity second = a.player({1000, 1000});

    CHECK(!CombatSystem::canDamage(a.world, first, second));
    CHECK(a.combat.applyDamage(a.world, second, first, 25.0, 0.0).refused);
    CHECK_NEAR(a.health(second), 100.0, 1e-9);

    // One side being in a PvP region is enough: a duellist's pets carry no
    // flag of their own and would otherwise be unable to fight.
    a.world.get<Faction>(first).friendlyFireEnabled = true;
    CHECK(CombatSystem::canDamage(a.world, first, second));
    CHECK(!a.combat.applyDamage(a.world, second, first, 25.0, 0.0).refused);
    CHECK_NEAR(a.health(second), 75.0, 1e-9);

    // Wild mobs never hurt each other whatever the players are doing.
    const Entity mobA = a.mob({1000, 1000}, 50.0);
    const Entity mobB = a.mob({1000, 1000}, 50.0);
    CHECK(!CombatSystem::canDamage(a.world, mobA, mobB));
    CHECK(CombatSystem::canDamage(a.world, mobA, first));
}

// Check that nothing can damage itself or what it owns.
// Time O(T), space O(S) (including applyDamage()).
TEST(nothing_can_damage_itself_or_what_it_owns) {
    Arena a;
    const Entity owner = a.player({1000, 1000});
    a.world.get<Faction>(owner).friendlyFireEnabled = true;   // even in PvP

    const Entity petal = a.world.create();
    a.world.add<PetalTag>(petal);
    // Named rather than positional: everything past `subCount` wants its own
    // default, and a positional list silently re-aims at the wrong field the
    // moment one is inserted above it.
    PetalInstance instance;
    instance.owner = owner;
    a.world.add<PetalInstance>(petal, instance);
    a.world.add<Transform>(petal, Transform{{1000, 1000}, 0.0});
    a.world.add<Body>(petal, Body{8.0, 1.0});

    const Entity pet = a.world.create();
    a.world.add<Pet>(pet, Pet{owner, 0});
    a.world.add<Health>(pet, Health{50.0, 50.0, 0.0, 0.0});
    a.world.add<Faction>(pet, Faction{Team::Players, true});

    CHECK(!CombatSystem::canDamage(a.world, petal, owner));
    CHECK(!CombatSystem::canDamage(a.world, petal, pet));    // resolves to the same flower
    CHECK(!CombatSystem::canDamage(a.world, owner, owner));
    CHECK(a.combat.applyDamage(a.world, owner, petal, 40.0, 0.0).refused);
    CHECK_NEAR(a.health(owner), 100.0, 1e-9);
}

// Check that a hazard with no faction hurts everything.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_hazard_with_no_faction_hurts_everything) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    // NULL_ENTITY is the environment. Refusing here instead would silently
    // disarm anything that forgot to give its source a Faction.
    CHECK(CombatSystem::canDamage(a.world, NULL_ENTITY, player));
    CHECK(!a.combat.applyDamage(a.world, player, NULL_ENTITY, 10.0, 0.0).refused);
    CHECK_NEAR(a.health(player), 90.0, 1e-9);
}

// ---------------------------------------------------------------------------
// Contact damage
// ---------------------------------------------------------------------------

// Check that contact reaches across the pet gap and the NPC slack.
// Time O(setup + ticks * tickCost), space O(state).
TEST(contact_reaches_across_the_pet_gap_and_the_npc_slack) {
    // Two pairs meet without overlapping: a pet and a wild mob across the gap
    // separation keeps between mob bodies, and a flower and an NPC across the
    // NPC's touch slack. The melee pass turns away far candidates before it
    // asks what kind of pair they are, and must not turn these away.
    Arena a;
    const Entity owner = a.player({5000, 5000});
    const Entity pet = a.actor({1000, 1000}, 15.0, 50.0, Team::Players);
    a.world.add<MobTag>(pet);
    a.world.add<Pet>(pet, Pet{owner, 0});
    a.world.add<ContactDamage>(pet, ContactDamage{10.0, 0.0});
    const double petGap = kMobCollisionBuffer * 0.6;
    const Entity wild = a.mob({1000 + 15.0 + 20.0 + petGap, 1000}, 100.0);
    a.world.add<ContactDamage>(wild, ContactDamage{10.0, 500.0});

    const Entity flower = a.player({3000, 1000});
    const Entity npc = a.actor({3000 + 20.0 + 30.0 + kNpcTouchSlack * 0.5, 1000}, 30.0, 500.0,
                               Team::Hostiles);
    a.world.add<NpcTag>(npc);
    a.world.add<ContactDamage>(npc, ContactDamage{10.0, 500.0});

    a.step(0.0);
    CHECK(a.health(wild) < 100.0);
    CHECK(a.health(pet) < 50.0);
    CHECK(a.health(flower) < 100.0);
}

// Check that a pet bites a hostile NPC every tick as it does a wild mob.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pet_bites_a_hostile_npc_every_tick_as_it_does_a_wild_mob) {
    // The target dummies are NPCs, not mobs. A pet on one used to be held to
    // its body's 500 ms window -- two bites a second where a wild mob takes
    // one every tick -- so the dummy read a fifteenth of a stick's damage.
    Arena a;
    const Entity owner = a.player({5000, 5000});
    const Entity pet = a.actor({1000, 1000}, 15.0, 50.0, Team::Players);
    a.world.add<MobTag>(pet);
    a.world.add<Pet>(pet, Pet{owner, 0});
    a.world.add<ContactDamage>(pet, ContactDamage{10.0, 500.0});
    const Entity dummy = a.actor({1000, 1000}, 30.0, 1e9, Team::Hostiles);
    a.world.add<NpcTag>(dummy);
    a.world.add<NetId>(dummy, NetId{4242});

    constexpr int kTicks = 15;
    int bites = 0;
    for (int i = 0; i < kTicks; ++i) {
        a.events.clear();
        a.step(i * net::kTickMillis);
        for (const WireEvent& event : a.events.events()) {
            if (event.kind == net::EventKind::Damage && event.netId == 4242) ++bites;
        }
    }
    CHECK(bites >= kTicks - 1);
}

// Check that a hostile NPC bites back a pet held off its skin.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_hostile_npc_bites_back_a_pet_held_off_its_skin) {
    // The movement pass holds a pet off an NPC at the radii plus half the
    // collision buffer. The pet bites across that gap (its pet reach), and the
    // NPC has to reach as far the other way: a dummy that could be bitten but
    // never bite back would flatter every pet tested on it.
    Arena a;
    const Entity owner = a.player({5000, 5000});
    const Entity pet = a.actor({1000, 1000}, 15.0, 50.0, Team::Players);
    a.world.add<MobTag>(pet);
    a.world.add<Pet>(pet, Pet{owner, 0});
    a.world.add<ContactDamage>(pet, ContactDamage{10.0, 0.0});
    const Entity dummy = a.actor({1000 + 15.0 + 30.0 + kMobCollisionBuffer * 0.5, 1000}, 30.0,
                                 1e9, Team::Hostiles);
    a.world.add<NpcTag>(dummy);
    a.world.add<ContactDamage>(dummy, ContactDamage{10.0, 0.0});
    a.step(0.0);
    CHECK(a.health(pet) < 50.0);
    CHECK(a.world.get<Health>(dummy).flashUntilMillis > 0.0);
}

// Check that mob contact is paced by the flowers post hit window alone.
// Time O(setup + ticks * tickCost), space O(state).
TEST(mob_contact_is_paced_by_the_flowers_post_hit_window_alone) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    // Co-located deliberately: the contact bounce (bounceOffMob) pushes a
    // flower out along the line between the two centres, and two bodies on one
    // point have no such line -- so they stay touching every tick, and this
    // test isolates the damage cadence.
    const Entity mob = a.mob({1000, 1000}, 100.0);
    // A per-victim interval on the ATTACKER is not consulted for mob body
    // contact: the reference's resolvePlayerMobContact carries no cooldown of
    // its own and leans entirely on the 50 ms invulnerability every hit
    // grants the flower.
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 500.0});

    a.step(0.0);
    CHECK_NEAR(a.health(player), 90.0, 1e-9);
    CHECK_NEAR(a.world.get<Health>(player).hitCooldownUntilMillis,
               kPostHitInvulnerabilityMillis, 1e-9);

    // The window spans one contact bite but not two, so resting contact
    // costs a hit every other bite -- not one a bite, and not one every
    // 500 ms. Half a second after the first is fifteen more bites
    // (kContactBitesPerSecond), seven of them landing.
    for (int tick = 1; tick <= 10; ++tick) a.step(tick * net::kTickMillis);
    CHECK_NEAR(a.health(player), 20.0, 1e-9);

    a.step(1000.0);
    CHECK_NEAR(a.health(player), 10.0, 1e-9);
}

// Check that a disc cuts mob contact and nothing else.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_disc_cuts_mob_contact_and_nothing_else) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 500.0});
    a.world.add<PlayerModifiers>(player);
    a.world.get<PlayerModifiers>(player).collisionDamageTakenScale = 0.25;

    a.step(0.0);
    CHECK_NEAR(a.health(player), 97.5, 1e-9);

    // Any other hit -- a petal, a shot, a field -- lands whole.
    a.combat.applyDamage(a.world, player, mob, 10.0, 1000.0);
    CHECK_NEAR(a.health(player), 87.5, 1e-9);

    // And the flower's own body slam is no collision TAKEN.
    a.world.add<ContactDamage>(player, ContactDamage{10.0, 0.0});
    const double before = a.health(mob);
    a.step(2000.0);
    CHECK_NEAR(a.health(mob), before - 10.0, 1e-9);
}

// Check that a bandage holds a killing blow off until its time is up.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bandage_holds_a_killing_blow_off_until_its_time_is_up) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({5000, 5000}, 100.0);
    a.world.add<PlayerModifiers>(player);
    PlayerModifiers& worn = a.world.get<PlayerModifiers>(player);
    worn.undeadMillis = 2000.0;
    worn.unrevivableMillis = 30000.0;
    worn.undeadBodyDamageScale = 0.25;

    // The killing blow leaves the flower standing at 1 HP, Undead.
    const DamageResult blow = a.combat.applyDamage(a.world, player, mob, 500.0, 1000.0);
    CHECK(!blow.killed);
    CHECK_NEAR(a.health(player), 1.0, 1e-9);
    CHECK(a.world.has<Undead>(player));
    CHECK(!a.world.has<Dead>(player));

    // Every later blow is held off too, and nothing heals it meanwhile.
    CHECK(!a.combat.applyDamage(a.world, player, mob, 500.0, 1500.0).killed);
    CHECK_NEAR(a.health(player), 1.0, 1e-9);
    CHECK(CombatSystem::healingBlocked(a.world, player, 1500.0));

    // Standing until the bandage's time is up -- the FIRST blow's clock...
    a.step(2950.0);
    CHECK(!a.world.has<Dead>(player));
    // ...and dead once it is, to the mob that struck the blow it was spared,
    // and out of a yggdrasil's reach for the bandage's while.
    a.step(3000.0);
    CHECK(a.world.has<Dead>(player));
    CHECK(a.world.get<Dead>(player).killer == mob);
    CHECK(!a.world.has<Undead>(player));
    CHECK(a.world.has<Unrevivable>(player));
    CHECK(a.world.get<Unrevivable>(player).active(3000.0 + 29999.0));
    CHECK(!a.world.get<Unrevivable>(player).active(3000.0 + 30000.0));
}

// Check that without a bandage a killing blow kills.
// Time O(T), space O(S) (including applyDamage()).
TEST(without_a_bandage_a_killing_blow_kills) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({5000, 5000}, 100.0);
    a.world.add<PlayerModifiers>(player);
    CHECK(a.combat.applyDamage(a.world, player, mob, 500.0, 1000.0).killed);
    CHECK(!a.world.has<Undead>(player));
}

// Check that an undead flower hits with what its bandage leaves of its body.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_undead_flower_hits_with_what_its_bandage_leaves_of_its_body) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 1000.0);
    a.world.add<ContactDamage>(player, ContactDamage{40.0, 0.0});
    a.world.add<Undead>(player, Undead{1e9, NULL_ENTITY, 30000.0, 0.25});
    a.step(1000.0);
    CHECK_NEAR(a.health(mob), 990.0, 1e-9);
}

// Check that a mob that rises undead stands through its killing blow then dies to its killer.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_that_rises_undead_stands_through_its_killing_blow_then_dies_to_its_killer) {
    // The mummy beetle (user, 2026-10-21): struck to 0 it is Undead for its
    // tier's time, holding at 1 HP, and dies when the time is up -- to the
    // flower that struck it down, for the drops and the XP.
    Arena a;
    const Entity player = a.player({5000, 5000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<RisesUndead>(mob, RisesUndead{2000.0});
    CHECK(!a.combat.applyDamage(a.world, mob, player, 500.0, 1000.0).killed);
    CHECK(!a.world.has<Dead>(mob));
    CHECK(a.world.has<Undead>(mob));
    CHECK_NEAR(a.health(mob), 1.0, 1e-9);
    // No later blow brings it nearer; the clock is the first blow's.
    CHECK(!a.combat.applyDamage(a.world, mob, player, 500.0, 2500.0).killed);
    CHECK_NEAR(a.health(mob), 1.0, 1e-9);
    a.step(2950.0);
    CHECK(!a.world.has<Dead>(mob));
    a.step(3000.0);
    CHECK(a.world.has<Dead>(mob));
    CHECK(a.world.get<Dead>(mob).killer == player);
    CHECK(!a.world.has<Undead>(mob));
    CHECK(!a.world.has<Unrevivable>(mob));
    bool recorded = false;
    for (const CombatSystem::DeathRecord& death : a.combat.deaths()) {
        if (death.entity == mob) recorded = death.killer == player;
    }
    CHECK(recorded);
}

// Check that a mob that does not rise undead dies to its killing blow.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_mob_that_does_not_rise_undead_dies_to_its_killing_blow) {
    Arena a;
    const Entity player = a.player({5000, 5000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    CHECK(a.combat.applyDamage(a.world, mob, player, 500.0, 1000.0).killed);
    CHECK(!a.world.has<Undead>(mob));
}

// Check that contact damage needs an actual overlap.
// Time O(setup + ticks * tickCost), space O(state).
TEST(contact_damage_needs_an_actual_overlap) {
    Arena a;
    const Entity player = a.player({1000, 1000});          // radius 20
    const Entity mob = a.mob({1000, 1000}, 100.0);         // radius 20
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 500.0});

    // Same broadphase cell, well outside touching range: the grid hands over
    // candidates, and the exact circle test is what decides.
    a.world.get<Transform>(mob).position = Vec2{1200, 1000};
    a.step(0.0);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);

    a.world.get<Transform>(mob).position = Vec2{1035, 1000};
    a.step(1000.0);
    CHECK_NEAR(a.health(player), 90.0, 1e-9);
}

// Check that a dead body stops dealing contact damage in the same tick.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dead_body_stops_dealing_contact_damage_in_the_same_tick) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1005, 1000}, 100.0);
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 500.0});
    a.combat.applyDamage(a.world, mob, player, 500.0, 0.0);
    CHECK(a.world.has<Dead>(mob));

    a.step(0.0);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
}

// ---------------------------------------------------------------------------
// Knockback
// ---------------------------------------------------------------------------

// Check that knockback replaces the pending displacement and is scaled by mass.
// Time O(1), space O(1).
TEST(knockback_replaces_the_pending_displacement_and_is_scaled_by_mass) {
    Arena a;
    const Entity light = a.actor({1000, 1000}, 10.0, 100.0, Team::Hostiles, 1.0);
    const Entity heavy = a.actor({1000, 1000}, 10.0, 100.0, Team::Hostiles, 4.0);

    a.combat.applyKnockback(a.world, light, Vec2{5, 0}, 5.0);
    a.combat.applyKnockback(a.world, light, Vec2{5, 0}, 5.0);
    // setMobKnockback() replaces rather than accumulates, so a dense petal
    // ring does not launch a mob farther for each overlapping instance.
    CHECK_NEAR(a.world.get<Knockback>(light).impulse.x, 5.0, 1e-9);
    CHECK_NEAR(a.world.get<Knockback>(light).impulse.y, 0.0, 1e-12);

    a.combat.applyKnockback(a.world, heavy, Vec2{5, 0}, 5.0);
    CHECK_NEAR(a.world.get<Knockback>(heavy).impulse.x, 5.0 / 4.0, 1e-9);

    // The push is a direction, not a displacement: a distant hit does not push
    // harder than a touching one.
    const Entity other = a.actor({1000, 1000}, 10.0, 100.0, Team::Hostiles, 1.0);
    a.combat.applyKnockback(a.world, other, Vec2{0, 400}, 5.0);
    CHECK_NEAR(a.world.get<Knockback>(other).impulse.y, 5.0, 1e-9);
    CHECK_NEAR(a.world.get<Knockback>(other).impulse.x, 0.0, 1e-12);
}

// Check that a weaker hit in the same tick does not erase a jellys shove.
// Time O(1), space O(1).
TEST(a_weaker_hit_in_the_same_tick_does_not_erase_a_jellys_shove) {
    // A lentil pulls the whole ring onto one mob, so a jelly and a plain petal
    // (knockback 5) land in the same tick. Whichever came second used to
    // replace the jelly's shove with its own nudge.
    Arena a;
    const Entity mob = a.actor({1000, 1000}, 10.0, 100.0, Team::Hostiles, 1.0);
    a.combat.applyKnockback(a.world, mob, Vec2{1, 0}, 350.0);
    a.combat.applyKnockback(a.world, mob, Vec2{0, 1}, 5.0);
    CHECK_NEAR(a.world.get<Knockback>(mob).impulse.x, 350.0, 1e-9);
    CHECK_NEAR(a.world.get<Knockback>(mob).impulse.y, 0.0, 1e-12);
    // A stronger one still takes over, and two do not add up.
    a.combat.applyKnockback(a.world, mob, Vec2{0, 1}, 700.0);
    CHECK_NEAR(a.world.get<Knockback>(mob).impulse.x, 0.0, 1e-12);
    CHECK_NEAR(a.world.get<Knockback>(mob).impulse.y, 700.0, 1e-9);
}

// Check that a carrot bounces off a mob like off a wall.
// Time O(1), space O(1).
TEST(a_carrot_bounces_off_a_mob_like_off_a_wall) {
    // Head-on into a mob to its right: straight back.
    Vec2 v = bounceOffBody(Vec2{600, 0}, Vec2{20, 0});
    CHECK_NEAR(v.x, -600.0, 1e-9);
    CHECK_NEAR(v.y, 0.0, 1e-9);
    // A glancing hit on a mob below the path: the part into it turns round,
    // the part along it is kept.
    v = bounceOffBody(Vec2{400, 300}, Vec2{0, 20});
    CHECK_NEAR(v.x, 400.0, 1e-9);
    CHECK_NEAR(v.y, -300.0, 1e-9);
    // Already moving away: untouched.
    v = bounceOffBody(Vec2{-100, 0}, Vec2{20, 0});
    CHECK_NEAR(v.x, -100.0, 1e-9);
    // Dead centre: straight back.
    v = bounceOffBody(Vec2{0, 500}, Vec2{0, 0});
    CHECK_NEAR(v.y, -500.0, 1e-9);
}

// Check that knockback preserves the typescript magnitude and skips static entities.
// Time O(1), space O(1).
TEST(knockback_preserves_the_typescript_magnitude_and_skips_static_entities) {
    Arena a;
    const Entity mover = a.actor({1000, 1000}, 10.0, 100.0, Team::Hostiles, 0.001);
    a.combat.applyKnockback(a.world, mover, Vec2{1, 0}, 1e6);
    CHECK_NEAR(a.world.get<Knockback>(mover).impulse.x, 1e9, 1e-3);

    // A nest has no Motion; pushing it would only cost an archetype move.
    const Entity nest = a.world.create();
    a.world.add<Transform>(nest, Transform{{1000, 1000}, 0.0});
    a.world.add<Body>(nest, Body{30.0, 100.0});
    a.combat.applyKnockback(a.world, nest, Vec2{1, 0}, 50.0);
    CHECK(!a.world.has<Knockback>(nest));

    // Exactly co-located: there is no direction to push along.
    const Entity stacked = a.actor({1000, 1000}, 10.0, 100.0, Team::Hostiles, 1.0);
    a.combat.applyKnockback(a.world, stacked, Vec2{0, 0}, 50.0);
    CHECK(!a.world.has<Knockback>(stacked));
}

/// Where a flower at (1000, 1000) ends up after one bounce off a standing
/// 20-unit mob 20 units to its west, and the velocity it leaves with: the
/// overlap taken back by the mob's share of the pair's Body masses -- both 1
/// in the arena, so half -- and gardn's kick plus twice the floored closing
/// speed.
constexpr double kBouncedX = 1000.0 + 20.0 * 0.5;
constexpr double kBounceSpeed = kGardnBounceKick + 2.0 * kGardnBounceMinClosing;

// Check that a contact hit pushes the victim away from the attacker.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_contact_hit_pushes_the_victim_away_from_the_attacker) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({980, 1000}, 100.0);
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 500.0});

    a.step(0.0);
    // gardn's bounce, not a 25-unit jump: the overlap now, and the rest as
    // velocity the flower's friction spends over the next few ticks.
    CHECK_NEAR(a.world.get<Transform>(player).position.x, kBouncedX, 1e-9);
    CHECK_NEAR(a.world.get<Transform>(player).position.y, 1000.0, 1e-9);
    CHECK_NEAR(a.world.get<Motion>(player).velocity.x, kBounceSpeed, 1e-9);
    CHECK_NEAR(a.world.get<Motion>(player).velocity.y, 0.0, 1e-9);
}

// Check that a flower running into a mob is bounced back off it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_running_into_a_mob_is_bounced_back_off_it) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    a.world.get<Motion>(player).velocity = Vec2{-300.0, 0.0};   // running west, into it
    const Entity mob = a.mob({980, 1000}, 100.0);
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 500.0});

    a.step(0.0);
    // The approach is cancelled and reversed: gardn adds twice the closing
    // speed, so the flower leaves at the speed it arrived plus the kick.
    CHECK_NEAR(a.world.get<Motion>(player).velocity.x, 300.0 + kGardnBounceKick, 1e-9);
}

// Check that a mob contact knocks an invulnerable player back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_contact_knocks_an_invulnerable_player_back) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    a.world.get<Health>(player).invulnerableUntilMillis = 1000.0;
    const Entity mob = a.mob({980, 1000}, 100.0);
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 500.0});

    a.step(0.0);
    // The bounce lands before the invulnerability branch. Damage is refused;
    // the bounce is not.
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    CHECK_NEAR(a.world.get<Transform>(player).position.x, kBouncedX, 1e-9);
    CHECK_NEAR(a.world.get<Motion>(player).velocity.x, kBounceSpeed, 1e-9);
}

// Check that only the first mob contact lands per player per tick.
// Time O(setup + ticks * tickCost), space O(state).
TEST(only_the_first_mob_contact_lands_per_player_per_tick) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity first = a.mob({1000, 1000}, 100.0);
    const Entity second = a.mob({1000, 1000}, 100.0);
    a.world.add<ContactDamage>(first, ContactDamage{10.0, 500.0});
    a.world.add<ContactDamage>(second, ContactDamage{10.0, 500.0});

    a.step(0.0);
    // playerState.ts breaks out of the candidate loop after the first contact.
    CHECK_NEAR(a.health(player), 90.0, 1e-9);
}

// Check that a glitch mobs touch marks the flower even while invulnerable.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_glitch_mobs_touch_marks_the_flower_even_while_invulnerable) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    Arena a;
    const Entity player = a.player({1000, 1000});
    a.world.add<PlayerVisuals>(player);
    a.world.get<Health>(player).invulnerableUntilMillis = 1000.0;
    const Entity mob = a.mob({980, 1000}, 100.0);
    a.world.add<MobType>(mob, MobType{f.glitch, Rarity::Common});
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 500.0});

    a.step(0.0, f.registry);
    // playerState.ts sets `glitched` beside the bump and above its
    // invulnerability branch: the damage is refused, the mark is not. It is
    // what the client's PlayerRenderGlitch bit is ORed from on the wire.
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    CHECK_NEAR(a.world.get<Transform>(player).position.x, kBouncedX, 1e-9);
    CHECK(a.world.get<PlayerVisuals>(player).glitched);

    // And it stays: nothing in combat clears it once the mob has gone.
    a.world.add<Dead>(mob);
    a.step(net::kTickMillis, f.registry);
    CHECK(a.world.get<PlayerVisuals>(player).glitched);
}

// Check that an ordinary mobs touch leaves no mark.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_ordinary_mobs_touch_leaves_no_mark) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    Arena a;
    const Entity player = a.player({1000, 1000});
    a.world.add<PlayerVisuals>(player);
    const Entity mob = a.mob({980, 1000}, 100.0);
    a.world.add<MobType>(mob, MobType{f.grunt, Rarity::Common});
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 500.0});

    a.step(0.0, f.registry);
    CHECK_NEAR(a.health(player), 90.0, 1e-9);
    CHECK(!a.world.get<PlayerVisuals>(player).glitched);
}

// ---------------------------------------------------------------------------
// Afflictions
// ---------------------------------------------------------------------------

// Check that poison ticks over time and then expires.
// Time O(setup + ticks * tickCost), space O(state).
TEST(poison_ticks_over_time_and_then_expires) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 1000.0);
    a.combat.applyPoison(a.world, mob, player, 10.0, 1000.0, 0.0);

    // Thirty fixed ticks is one second: 10/second lands 10 damage in total.
    for (int tick = 0; tick < net::kTicksPerSecond; ++tick) {
        a.step(tick * net::kTickMillis);
    }
    CHECK_NEAR(a.health(mob), 990.0, 1e-6);

    // Past its duration the affliction clears itself, so the replicated state
    // bit stops claiming the mob is poisoned.
    a.step(1000.0);
    a.step(1040.0);
    CHECK_NEAR(a.health(mob), 990.0, 1e-6);
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 0.0, 1e-12);
    CHECK(!a.world.get<Afflictions>(mob).poisoned(1040.0));
}

// Check that a poison kill still credits its source.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_poison_kill_still_credits_its_source) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 2.0, 100.0);
    a.combat.applyPoison(a.world, mob, player, 10.0, 5000.0, 0.0);

    for (int tick = 0; tick < 10 && !a.world.has<Dead>(mob); ++tick) {
        a.step(tick * net::kTickMillis);
    }
    CHECK(a.world.has<Dead>(mob));
    CHECK_EQ(a.world.get<Dead>(mob).killer, player);
    // The whole bounty, because the poison did every point of the damage.
    CHECK_NEAR(a.world.get<PlayerProgress>(player).totalXp, 100.0, 1e-9);
}

// Check that a player keeps one poison on a mob and different players add up.
// Time O(items + stacks), space O(stacks).
TEST(every_bite_on_a_mob_is_its_own_stack_and_they_all_tick) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity other = a.player({2000, 1000});
    const Entity mob = a.mob({1000, 1000}, 1000.0);

    a.combat.applyPoison(a.world, mob, player, 5.0, 1000.0, 0.0);
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 5.0, 1e-9);

    // Poison on a mob STACKS (user's rule, 2026-12-02): a second bite from the
    // same flower adds to the first instead of replacing it, stronger or
    // weaker, shorter or longer.
    a.combat.applyPoison(a.world, mob, player, 20.0, 200.0, 0.0);
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 25.0, 1e-9);
    a.combat.applyPoison(a.world, mob, player, 1.0, 3000.0, 0.0);
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 26.0, 1e-9);
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonUntilMillis, 3000.0, 1e-9);
    // Another flower's bites stack the same way, and the culprit named for
    // the client is the strongest single bite.
    a.combat.applyPoison(a.world, mob, other, 4.0, 2000.0, 0.0);
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 30.0, 1e-9);
    CHECK_EQ(a.world.get<Afflictions>(mob).poisonSource, player);
    CHECK_EQ(a.world.get<Afflictions>(mob).poisonStacks.size(), std::size_t{4});

    // Each bite lapses on its own clock: past the 200 ms one, the rest keep
    // going.
    a.step(0.0);
    a.step(250.0);
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 10.0, 1e-9);
}

TEST(one_petal_holds_one_poison_stack_however_often_it_bites) {
    // A petal that never breaks bites on every contact; held on a mob (a gas
    // and a lentil) it used to lay a new stack each time, up to the cap. Its
    // own next bite refreshes its stack instead -- and a second petal still
    // adds one of its own.
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 1e9);
    const Entity gas = a.world.create();
    a.world.add<PetalInstance>(gas, PetalInstance{});
    a.world.get<PetalInstance>(gas).owner = player;
    const Entity iris = a.world.create();
    a.world.add<PetalInstance>(iris, PetalInstance{});
    a.world.get<PetalInstance>(iris).owner = player;

    for (int i = 0; i < 20; ++i) {
        a.combat.applyPoison(a.world, mob, gas, 10.0, 1000.0, i * 50.0);
    }
    CHECK_EQ(a.world.get<Afflictions>(mob).poisonStacks.size(), std::size_t{1});
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 10.0, 1e-9);
    // Refreshed to the last bite's end.
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonUntilMillis, 19 * 50.0 + 1000.0, 1e-9);
    CHECK_EQ(a.world.get<Afflictions>(mob).poisonSource, player);

    a.combat.applyPoison(a.world, mob, iris, 10.0, 1000.0, 1000.0);
    CHECK_EQ(a.world.get<Afflictions>(mob).poisonStacks.size(), std::size_t{2});
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 20.0, 1e-9);
}

// Check that a player's two bodies share one poison on a mob.
// Time O(items + stacks), space O(stacks).
TEST(a_mob_past_its_poison_cap_keeps_the_bites_with_the_most_damage_left) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 1e9);
    for (std::size_t i = 0; i < kMaxPoisonStacks; ++i) {
        a.combat.applyPoison(a.world, mob, player, 1.0, 1000.0, 0.0);
    }
    CHECK_EQ(a.world.get<Afflictions>(mob).poisonStacks.size(), kMaxPoisonStacks);
    // A weaker bite than every live one is dropped; a stronger one displaces
    // one of the weakest. The list never grows past the cap.
    a.combat.applyPoison(a.world, mob, player, 0.5, 1000.0, 0.0);
    CHECK_EQ(a.world.get<Afflictions>(mob).poisonStacks.size(), kMaxPoisonStacks);
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 64.0, 1e-9);
    a.combat.applyPoison(a.world, mob, player, 10.0, 1000.0, 0.0);
    CHECK_EQ(a.world.get<Afflictions>(mob).poisonStacks.size(), kMaxPoisonStacks);
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 73.0, 1e-9);
}

TEST(one_players_full_poison_cap_never_evicts_another_players_bites) {
    // The cap is per poisoner: on a dummy three people are testing on, each
    // one's poison keeps all of its own stacks.
    Arena a;
    const Entity first = a.player({1000, 1000});
    const Entity second = a.player({1100, 1000});
    const Entity mob = a.mob({1000, 1000}, 1e9);
    for (std::size_t i = 0; i < kMaxPoisonStacks; ++i) {
        a.combat.applyPoison(a.world, mob, first, 10.0, 1000.0, 0.0);
    }
    for (std::size_t i = 0; i < kMaxPoisonStacks; ++i) {
        a.combat.applyPoison(a.world, mob, second, 1.0, 1000.0, 0.0);
    }
    CHECK_EQ(a.world.get<Afflictions>(mob).poisonStacks.size(), 2 * kMaxPoisonStacks);
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 11.0 * kMaxPoisonStacks, 1e-9);
}

// Check that a stronger slow replaces a weaker one but not the other way.
// Time O(1), space O(1).
TEST(a_stronger_slow_replaces_a_weaker_one_but_not_the_other_way) {
    Arena a;
    const Entity mob = a.mob({1000, 1000}, 100.0);

    a.combat.applySlow(a.world, mob, 0.8, 1000.0, Rarity::Common, 0.0);
    CHECK_NEAR(slowFactorOf(a.world, mob), 0.8, 1e-9);

    // Lower factor is a deeper slow.
    a.combat.applySlow(a.world, mob, 0.3, 200.0, Rarity::Common, 0.0);
    CHECK_NEAR(slowFactorOf(a.world, mob), 0.3, 1e-9);
    CHECK_NEAR(a.world.get<Afflictions>(mob).slowUntilMillis, 1000.0, 1e-9);

    a.combat.applySlow(a.world, mob, 0.95, 4000.0, Rarity::Common, 0.0);
    CHECK_NEAR(slowFactorOf(a.world, mob), 0.3, 1e-9);
    CHECK_NEAR(a.world.get<Afflictions>(mob).slowUntilMillis, 4000.0, 1e-9);

    // A factor of 1 is not a slow at all and must not create an affliction.
    const Entity fresh = a.mob({1000, 1000}, 100.0);
    a.combat.applySlow(a.world, fresh, 1.0, 1000.0, Rarity::Common, 0.0);
    CHECK(!a.world.has<Afflictions>(fresh));
}

// Check that an expired slow is cleared by the tick.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_expired_slow_is_cleared_by_the_tick) {
    Arena a;
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.combat.applySlow(a.world, mob, 0.5, 100.0, Rarity::Common, 0.0);
    a.step(0.0);
    CHECK(a.world.get<Afflictions>(mob).slowed(0.0));

    a.step(200.0);
    CHECK_NEAR(slowFactorOf(a.world, mob), 1.0, 1e-12);
    CHECK(!a.world.get<Afflictions>(mob).slowed(200.0));
}

// Check that stall power thins a slow landed on a higher tier mob.
// Time O(1), space O(1).
TEST(stall_power_thins_a_slow_landed_on_a_higher_tier_mob) {
    Arena a;
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<MobType>(mob, MobType{0, Rarity::Rare, 1.0});

    // Two tiers up: a ninth of the slow lands, so 0.1 becomes 1 - 0.9/9.
    a.combat.applySlow(a.world, mob, 0.1, 1000.0, Rarity::Common, 0.0);
    CHECK_NEAR(slowFactorOf(a.world, mob), 1.0 - 0.9 / 9.0, 1e-9);

    // Out-tiering it buys reliability, never a deeper slow than the petal has.
    const Entity common = a.mob({1000, 1000}, 100.0);
    a.world.add<MobType>(common, MobType{0, Rarity::Common, 1.0});
    a.combat.applySlow(a.world, common, 0.1, 1000.0, Rarity::Mythic, 0.0);
    CHECK_NEAR(slowFactorOf(a.world, common), 0.1, 1e-9);
}

// ---------------------------------------------------------------------------
// Bounty
// ---------------------------------------------------------------------------

// Check that each ranked contributor receives the mobs full XP.
// Time O(T), space O(S) (including applyDamage()).
TEST(each_ranked_contributor_receives_the_mobs_full_xp) {
    Arena a;
    const Entity first = a.player({1000, 1000});
    const Entity second = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0, 120.0);

    a.combat.applyDamage(a.world, mob, first, 75.0, 0.0);
    // Overkill: the excess must not inflate the last hitter's share.
    a.combat.applyDamage(a.world, mob, second, 900.0, 10.0);
    CHECK(a.world.has<Dead>(mob));

    CHECK_NEAR(a.world.get<PlayerProgress>(first).totalXp, 120.0, 1e-9);
    CHECK_NEAR(a.world.get<PlayerProgress>(second).totalXp, 120.0, 1e-9);
}

// Check that a squad is paid the mobs XP including the members who missed it.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_squad_is_paid_the_mobs_xp_including_the_members_who_missed_it) {
    // The XP half of the same rule the drops use, through the real kill path:
    // one squadmate lands every hit, and the mob's full XP reaches the other
    // two as well. A squad shares.
    Arena a;
    const Entity fighter = a.player({1000, 1000});
    const Entity passenger = a.player({1000, 1000});
    const Entity absentee = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0, 120.0);

    SquadEntityIndex squads;
    std::vector<SquadBody> members;
    for (const Entity member : {fighter, passenger, absentee}) {
        squads.group[member] = 0;
        // A signed-in player: a non-zero connection is what tells one from a
        // bot, and a bot is paid no free share.
        members.push_back(SquadBody{member, static_cast<net::ConnectionId>(member)});
    }
    squads.groups.push_back(std::move(members));
    a.combat.squads = &squads;

    a.combat.applyDamage(a.world, mob, fighter, 500.0, 0.0);
    CHECK(a.world.has<Dead>(mob));

    // Each is paid the mob's FULL xp, as every ranked recipient always is --
    // the corpse is not split between them.
    CHECK_NEAR(a.world.get<PlayerProgress>(fighter).totalXp, 120.0, 1e-9);
    CHECK_NEAR(a.world.get<PlayerProgress>(passenger).totalXp, 120.0, 1e-9);
    CHECK_NEAR(a.world.get<PlayerProgress>(absentee).totalXp, 120.0, 1e-9);
}

// Check that a mob killed by another mob pays nobody.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_mob_killed_by_another_mob_pays_nobody) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity killer = a.mob({1000, 1000}, 100.0);
    const Entity victim = a.mob({1000, 1000}, 100.0);
    a.world.get<Faction>(victim).team = Team::Neutral;

    a.combat.applyDamage(a.world, victim, killer, 500.0, 0.0);
    CHECK(a.world.has<Dead>(victim));
    CHECK_NEAR(a.world.get<PlayerProgress>(player).totalXp, 0.0, 1e-12);
}

// Check that crossing an XP threshold raises the level on the spot.
// Time O(T), space O(S) (including applyDamage() and levelFromTotalXp()).
TEST(crossing_an_xp_threshold_raises_the_level_on_the_spot) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 10.0, 250.0);

    a.combat.applyDamage(a.world, mob, player, 10.0, 0.0);
    const PlayerProgress& progress = a.world.get<PlayerProgress>(player);
    CHECK_NEAR(progress.totalXp, 250.0, 1e-9);
    CHECK_EQ(progress.level, levelFromTotalXp(250.0).level);
    CHECK(progress.level > 1);
}

// Check that a pets kill credits its owner.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_pets_kill_credits_its_owner) {
    Arena a;
    const Entity owner = a.player({1000, 1000});
    const Entity pet = a.actor({1000, 1000}, 15.0, 50.0, Team::Players);
    a.world.add<MobTag>(pet);
    a.world.add<Pet>(pet, Pet{owner, 0});
    const Entity mob = a.mob({1000, 1000}, 40.0, 80.0);

    CHECK_EQ(CombatSystem::creditedPlayer(a.world, pet), owner);
    a.combat.applyDamage(a.world, mob, pet, 100.0, 0.0);
    CHECK(a.world.has<Dead>(mob));
    // The owner, not the pet: XP has to reach an account.
    CHECK_EQ(a.world.get<Dead>(mob).killer, owner);
    CHECK(a.combat.deaths().back().struck);
    CHECK_NEAR(a.world.get<PlayerProgress>(owner).totalXp, 80.0, 1e-9);
}

// Check that a player's death is reported and pays no bounty.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_players_death_is_reported_and_pays_no_bounty) {
    Arena a;
    const Entity mob = a.mob({1000, 1000}, 100.0);
    const Entity player = a.player({1000, 1000});
    Bounty bounty;
    bounty.xp = 500.0;
    a.world.add<Bounty>(player, std::move(bounty));

    a.combat.applyDamage(a.world, player, mob, 200.0, 0.0);
    CHECK(a.world.has<Dead>(player));
    CHECK_EQ(a.combat.deaths().size(), std::size_t(1));
    CHECK(a.combat.deaths()[0].wasPlayer);
    CHECK_EQ(a.combat.deaths()[0].killer, mob);
    // Nothing is handed out for killing a flower here: the account keeps what
    // it had and the Died message is the whole of the consequence.
    CHECK_NEAR(a.world.get<PlayerProgress>(player).totalXp, 0.0, 1e-12);
}

// ---------------------------------------------------------------------------
// Projectiles
// ---------------------------------------------------------------------------

namespace {

// Spawn the shot.
// Time O(1), space O(1).
Entity spawnShot(Arena& a, Vec2 at, Vec2 velocity, double damage, double range,
                 Entity owner, Entity creditTo) {
    const Entity e = a.world.create();
    a.world.add<ProjectileTag>(e);
    Projectile projectile;
    projectile.owner = owner;
    projectile.creditTo = creditTo;
    projectile.damage = damage;
    projectile.remainingDistance = range;
    // Where the server seeds it at spawn. Left at the origin the shot would
    // read as having flown a segment from {0,0} to here, and combat tests that
    // whole segment.
    projectile.lastPosition = at;
    a.world.add<Projectile>(e, projectile);
    a.world.add<Transform>(e, Transform{at, 0.0});
    a.world.add<Motion>(e, Motion{velocity});
    a.world.add<Body>(e, Body{5.0, 0.1});
    return e;
}

} // namespace

// Check that a projectile hits the nearest target once and expires.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_projectile_hits_the_nearest_target_once_and_expires) {
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity near = a.mob({1000, 1000}, 100.0, 40.0);
    const Entity far = a.mob({1030, 1000}, 100.0, 40.0);
    const Entity shot = spawnShot(a, {1005, 1000}, {1000, 0}, 25.0, 500.0, player, player);

    a.step(0.0);
    CHECK_NEAR(a.health(near), 75.0, 1e-9);
    CHECK_NEAR(a.health(far), 100.0, 1e-9);   // consumed by the first thing it met
    CHECK(a.world.has<Dead>(shot));

    // Already marked: a second tick must not deal the damage again.
    a.step(40.0);
    CHECK_NEAR(a.health(near), 75.0, 1e-9);
}

// Check that a shot that flies on through a body flashes for what it cost.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_shot_that_flies_on_through_a_body_flashes_for_what_it_cost) {
    // A shot's pool is its penetration, and every body it passes through
    // takes some of it. One that survives the hit flashes for the share it
    // lost; one the hit spends is gone, and sends nothing.
    Arena a;
    const Entity player = a.player({500, 1000});
    a.mob({1000, 1000}, 1000.0);
    const Entity shot = spawnShot(a, {1005, 1000}, {1000, 0}, 25.0, 500.0, player, player);
    // What a body costs a shot is that body's own damage stat; this mob has
    // none to bite back with, and costs the default.
    a.world.add<Health>(shot, Health{5.0 * kProjectileDefaultBodyDamage,
                                     5.0 * kProjectileDefaultBodyDamage});
    a.world.add<NetId>(shot, NetId{31});

    a.step(0.0);
    CHECK(!a.world.has<Dead>(shot));
    CHECK_NEAR(a.world.get<Health>(shot).current, 4.0 * kProjectileDefaultBodyDamage, 1e-9);
    std::size_t flashes = 0;
    for (const WireEvent& event : a.events.events()) {
        if (event.kind != net::EventKind::Damage || event.netId != 31) continue;
        ++flashes;
        CHECK((event.flag & net::DamageFlashOnly) != 0);
        CHECK_NEAR(event.radius, 0.2, 1e-9);
    }
    CHECK_EQ(flashes, std::size_t(1));

    // The last of its pool: spent, and nothing sent.
    a.world.get<Health>(shot).current = kProjectileDefaultBodyDamage;
    a.world.get<Projectile>(shot).lastPosition = a.world.get<Transform>(shot).position;
    a.events.clear();
    a.step(1000.0);
    CHECK(a.world.has<Dead>(shot));
    for (const WireEvent& event : a.events.events()) {
        CHECK(event.kind != net::EventKind::Damage || event.netId != 31);
    }
}

// Check that a fast projectile cannot step over a body between ticks.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_fast_projectile_cannot_step_over_a_body_between_ticks) {
    Arena a;
    const Entity player = a.player({500, 2000});
    const Entity mob = a.mob({800, 1000}, 100.0);

    // A fast missile flies further in a tick than its own hit reach is wide:
    // this one covered 200 units in the tick and is 25 units of reach across.
    // Tested at its ENDPOINT it has already
    // passed the mob and misses forever; tested along the segment it flew, it
    // hits the thing that was standing in the way.
    const Entity shot = spawnShot(a, {900, 1000}, {5000, 0}, 25.0, 500.0, player, player);
    a.world.get<Projectile>(shot).lastPosition = Vec2{700, 1000};

    a.step(0.0);
    CHECK_NEAR(a.health(mob), 75.0, 1e-9);
    CHECK(a.world.has<Dead>(shot));
}

// Check that a projectile still misses what its path went wide of.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_projectile_still_misses_what_its_path_went_wide_of) {
    Arena a;
    const Entity player = a.player({500, 2000});
    // Beside the line rather than on it, by more than the two radii: sweeping
    // the segment must not turn the test into a corridor the width of the
    // whole tick's travel.
    const Entity mob = a.mob({800, 1040}, 100.0);

    const Entity shot = spawnShot(a, {900, 1000}, {5000, 0}, 25.0, 500.0, player, player);
    a.world.get<Projectile>(shot).lastPosition = Vec2{700, 1000};

    a.step(0.0);
    CHECK_NEAR(a.health(mob), 100.0, 1e-9);
    CHECK(!a.world.has<Dead>(shot));
}

// Check that a projectile expires when its range runs out.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_projectile_expires_when_its_range_runs_out) {
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    // Movement has already spent the shot's five-unit range before combat.
    const Entity shot = spawnShot(a, {1000, 1000}, {1000, 0}, 25.0, 5.0, player, player);
    a.world.get<Projectile>(shot).remainingDistance = 0.0;

    a.step(0.0);
    CHECK(a.world.has<Dead>(shot));
    // Range ran out first, so the overlapping mob is untouched.
    CHECK_NEAR(a.health(mob), 100.0, 1e-9);
}

// Check that a projectile passes through its own side.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_projectile_passes_through_its_own_side) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity pet = a.actor({1000, 1000}, 15.0, 50.0, Team::Players);
    a.world.add<Pet>(pet, Pet{player, 0});
    // Fired by the pet, credited to the flower: neither of them is a target.
    const Entity shot = spawnShot(a, {1000, 1000}, {100, 0}, 25.0, 500.0, pet, player);

    a.step(0.0);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    CHECK_NEAR(a.health(pet), 50.0, 1e-9);
    CHECK(!a.world.has<Dead>(shot));
    // Combat does not spend range a second time; MovementSystem owns flight.
    CHECK_NEAR(a.world.get<Projectile>(shot).remainingDistance, 500.0, 1e-9);
}

// Check that a mob shot credits nobody and still kills.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_shot_credits_nobody_and_still_kills) {
    Arena a;
    const Entity mob = a.mob({1000, 1000}, 100.0);
    const Entity player = a.player({1000, 1000});
    a.world.get<Health>(player).current = 10.0;
    const Entity shot = spawnShot(a, {1000, 1000}, {100, 0}, 25.0, 500.0, mob, NULL_ENTITY);
    a.world.add<Faction>(shot, Faction{Team::Hostiles, false});

    a.step(0.0);
    CHECK(a.world.has<Dead>(player));
    // The mob behind the shot is the killer, which is what the Died message
    // needs to name.
    CHECK_EQ(a.world.get<Dead>(player).killer, mob);
}

// ---------------------------------------------------------------------------
// Projectiles as bodies (the arras.io model)
// ---------------------------------------------------------------------------
//
// The tests above spawn shots with no Health at all, and they still pass: a
// shot with no pool is consumed by the first thing it meets, which is what
// every shot did before it had one. The pool is what the rest of this section
// is about.

namespace {

/// A shot that penetrates: the same body as spawnShot, plus the health pool
/// and the per-victim ledger that the two firing paths give a real one.
/// Spawn the durable shot.
/// Time O(1), space O(1).
Entity spawnDurableShot(Arena& a, Vec2 at, Vec2 velocity, double damage, double range,
                        Entity owner, Entity creditTo, double health,
                        Team team = Team::Players) {
    const Entity e = spawnShot(a, at, velocity, damage, range, owner, creditTo);
    a.world.add<Health>(e, Health{health, health});
    a.world.add<HitCooldowns>(e, HitCooldowns{});
    a.world.add<Faction>(e, Faction{team, false});
    return e;
}

} // namespace

// Check that a shot penetrates a line of mobs until its pool runs out.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_shot_penetrates_a_line_of_mobs_until_its_pool_runs_out) {
    Arena a;
    const Entity player = a.player({500, 1000});
    // Three bodies the shot is already overlapping. None declares contact
    // damage, so each costs the shot kProjectileDefaultBodyDamage.
    const Entity first = a.mob({1000, 1000}, 100.0);
    const Entity second = a.mob({1030, 1000}, 100.0);
    const Entity third = a.mob({1060, 1000}, 100.0);
    const Entity shot =
        spawnDurableShot(a, {1020, 1000}, {1000, 0}, 25.0, 500.0, player, player, 2.0);

    a.step(0.0);
    // Two paid for, in distance order from the shot; the third is behind a
    // pool that is already empty.
    CHECK_NEAR(a.health(second), 75.0, 1e-9);
    CHECK_NEAR(a.health(first), 75.0, 1e-9);
    CHECK_NEAR(a.health(third), 100.0, 1e-9);
    CHECK(a.world.has<Dead>(shot));
}

// Check that a shot passing through a body trades health for damage every tick.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_shot_passing_through_a_body_trades_health_for_damage_every_tick) {
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity mob = a.mob({1000, 1000}, 500.0);
    // Deep enough to survive several passes, so what governs the second hit is
    // the ledger and not the pool running out.
    const Entity shot =
        spawnDurableShot(a, {1000, 1000}, {1000, 0}, 25.0, 500.0, player, player, 100.0);

    a.step(0.0);
    CHECK_NEAR(a.health(mob), 475.0, 1e-9);
    CHECK_NEAR(a.health(shot), 99.0, 1e-9);
    CHECK(!a.world.has<Dead>(shot));

    // kPetalHitIntervalMillis is ZERO, and deliberately so: the reference
    // throttles only the three petals that name a `damageCooldown` and lets
    // every other one damage what it overlaps on every tick, paying for it out
    // of its own health. A shot is a petal that flies, so it does the same --
    // damage every tick, pool spent every tick. The ledger is what carries the
    // three throttled petals' volleys, not a default.
    a.step(net::kTickMillis);
    CHECK_NEAR(a.health(mob), 450.0, 1e-9);
    CHECK_NEAR(a.health(shot), 98.0, 1e-9);
}

// Check that a shot from a throttled petal waits out its own ledger.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_shot_from_a_throttled_petal_waits_out_its_own_ledger) {
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity mob = a.mob({1000, 1000}, 500.0);
    const Entity shot =
        spawnDurableShot(a, {1000, 1000}, {1000, 0}, 25.0, 500.0, player, player, 100.0);

    a.step(0.0);
    CHECK_NEAR(a.health(mob), 475.0, 1e-9);

    // Stand in for a `damageCooldown` petal by arming the shot's own ledger:
    // the entry is keyed on the VICTIM, so the shot may still hit anything
    // else it meets in the meantime.
    a.world.get<HitCooldowns>(shot).arm(mob, 500.0);
    a.step(net::kTickMillis);
    CHECK_NEAR(a.health(mob), 475.0, 1e-9);
    // The pool is untouched too: a refused hit costs the shot nothing.
    CHECK_NEAR(a.health(shot), 99.0, 1e-9);

    a.step(500.0);
    CHECK_NEAR(a.health(mob), 450.0, 1e-9);
}

// Check that a shot is spent whole on a flower.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_shot_is_spent_whole_on_a_flower) {
    Arena a;
    const Entity mob = a.mob({500, 1000}, 100.0);
    const Entity player = a.player({1000, 1000});
    // A pool that would carry it through a hundred mobs buys it nothing here:
    // a flower has no body damage to charge with, and a shot that survived
    // would sit inside a victim who is briefly invulnerable to it.
    const Entity shot = spawnDurableShot(a, {1000, 1000}, {1000, 0}, 25.0, 500.0, mob,
                                         NULL_ENTITY, 100.0, Team::Hostiles);

    a.step(0.0);
    CHECK_NEAR(a.health(player), 75.0, 1e-9);
    CHECK(a.world.has<Dead>(shot));
}

// Check that a glitch mobs shot marks the flower it hits.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_glitch_mobs_shot_marks_the_flower_it_hits) {
    Arena a;
    const Entity mob = a.mob({500, 1000}, 100.0);
    const Entity player = a.player({1000, 1000});
    a.world.add<PlayerVisuals>(player);
    const Entity shot = spawnShot(a, {1000, 1000}, {1000, 0}, 25.0, 500.0, mob, NULL_ENTITY);
    a.world.add<Faction>(shot, Faction{Team::Hostiles, false});
    a.world.get<Projectile>(shot).glitchInfecting = true;

    a.step(0.0);
    CHECK_NEAR(a.health(player), 75.0, 1e-9);
    CHECK(a.world.get<PlayerVisuals>(player).glitched);
}

// Check that a glitch shot marks an invulnerable flower it passes through.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_glitch_shot_marks_an_invulnerable_flower_it_passes_through) {
    Arena a;
    const Entity mob = a.mob({500, 1000}, 100.0);
    const Entity player = a.player({1000, 1000});
    a.world.add<PlayerVisuals>(player);
    a.world.get<Health>(player).invulnerableUntilMillis = 1000.0;
    const Entity shot = spawnShot(a, {1000, 1000}, {1000, 0}, 25.0, 500.0, mob, NULL_ENTITY);
    a.world.add<Faction>(shot, Faction{Team::Hostiles, false});
    a.world.get<Projectile>(shot).glitchInfecting = true;

    a.step(0.0);
    // server.ts applyProjectileHitToPlayer: the mark lands before the
    // invulnerability branch that refuses the damage.
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    CHECK(a.world.get<PlayerVisuals>(player).glitched);
}

// Check that an ordinary shot leaves no mark and a friendly glitch shot leaves none either.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_ordinary_shot_leaves_no_mark_and_a_friendly_glitch_shot_leaves_none_either) {
    Arena a;
    const Entity mob = a.mob({500, 1000}, 100.0);
    const Entity player = a.player({1000, 1000});
    a.world.add<PlayerVisuals>(player);
    const Entity plain = spawnShot(a, {1000, 1000}, {1000, 0}, 25.0, 500.0, mob, NULL_ENTITY);
    a.world.add<Faction>(plain, Faction{Team::Hostiles, false});
    // A glitch flower fighting FOR the flower (the Flower petal's pet squad)
    // shoots from the flower's own side, and its shots pass through it.
    const Entity friendly = spawnShot(a, {1000, 1000}, {1000, 0}, 25.0, 500.0, NULL_ENTITY,
                                      NULL_ENTITY);
    a.world.add<Faction>(friendly, Faction{Team::Players, false});
    a.world.get<Projectile>(friendly).glitchInfecting = true;

    a.step(0.0);
    CHECK_NEAR(a.health(player), 75.0, 1e-9);
    CHECK(!a.world.get<PlayerVisuals>(player).glitched);
}

// Check that opposing shots shoot each other down.
// Time O(setup + ticks * tickCost), space O(state).
TEST(opposing_shots_shoot_each_other_down) {
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity mob = a.mob({1500, 1000}, 100.0);
    const Entity outgoing =
        spawnDurableShot(a, {1000, 1000}, {1000, 0}, 12.0, 500.0, player, player, 10.0);
    const Entity incoming = spawnDurableShot(a, {1005, 1000}, {-1000, 0}, 4.0, 500.0, mob,
                                             NULL_ENTITY, 10.0, Team::Hostiles);

    a.step(0.0);
    // Each charged the other its damage stat: the trade is symmetric, and the
    // weaker pool is the one that empties.
    CHECK_NEAR(a.health(outgoing), 6.0, 1e-9);
    CHECK(a.world.has<Dead>(incoming));
    CHECK(!a.world.has<Dead>(outgoing));
}

// Check that shots from one side pass through each other.
// Time O(setup + ticks * tickCost), space O(state).
TEST(shots_from_one_side_pass_through_each_other) {
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity first =
        spawnDurableShot(a, {1000, 1000}, {1000, 0}, 12.0, 500.0, player, player, 10.0);
    const Entity second =
        spawnDurableShot(a, {1002, 1000}, {1000, 0}, 12.0, 500.0, player, player, 10.0);

    a.step(0.0);
    CHECK_NEAR(a.health(first), 10.0, 1e-9);
    CHECK_NEAR(a.health(second), 10.0, 1e-9);
    CHECK(!a.world.has<Dead>(first));
    CHECK(!a.world.has<Dead>(second));
}

// Count work instead of timing the machine. All the shots share one cell,
// while both owners are well outside the query.
TEST(a_dense_cloud_of_mob_shots_skips_all_allied_pairs) {
    Arena a;
    const Entity left = a.mob({200, 1000}, 100.0);
    const Entity right = a.mob({1800, 1000}, 100.0);
    for (int i = 0; i < 1024; ++i) {
        const Entity owner = i % 2 ? left : right;
        spawnDurableShot(a, {1000, 1000}, {}, 2.0, 500.0, owner, owner, 10.0, Team::Hostiles);
    }
    a.stepWithServerGrid(0.0);
    CHECK_EQ(a.combat.projectileCount(), 1024u);
    CHECK_EQ(a.combat.projectileCandidates(), 0u);
}

TEST(an_orphaned_shot_still_trades_with_a_mob_shot_between_allies) {
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity mob = a.mob({1500, 1000}, 100.0);
    const Entity first = spawnDurableShot(a, {1000, 1000}, {}, 2, 500, player, player, 100);
    const Entity middle =
        spawnDurableShot(a, {1001, 1000}, {}, 1, 500, mob, mob, 100, Team::Hostiles);
    const Entity last = spawnDurableShot(a, {1002, 1000}, {}, 2, 500, player, player, 100);
    a.world.destroy(player);
    a.world.get<Health>(first).invulnerableUntilMillis = 1000;
    a.world.get<Health>(last).invulnerableUntilMillis = 1000;
    a.stepWithServerGrid(0.0);
    CHECK_NEAR(a.health(middle), 96.0, 1e-9);
    CHECK_NEAR(a.health(first), 99.0, 1e-9);
    CHECK_NEAR(a.health(last), 99.0, 1e-9);
}

TEST(a_friendly_fire_mob_shot_hits_other_mobs_shots_but_skips_its_own) {
    Arena a;
    const Entity left = a.mob({200, 1000}, 100.0);
    const Entity right = a.mob({1800, 1000}, 100.0);
    const Entity first =
        spawnDurableShot(a, {1000, 1000}, {}, 2, 500, left, left, 100, Team::Hostiles);
    const Entity sibling =
        spawnDurableShot(a, {1001, 1000}, {}, 2, 500, left, left, 100, Team::Hostiles);
    const Entity other =
        spawnDurableShot(a, {1002, 1000}, {}, 1, 500, right, right, 100, Team::Hostiles);
    a.world.get<Faction>(first).friendlyFireEnabled = true;
    a.world.get<Health>(first).invulnerableUntilMillis = 1000;
    a.stepWithServerGrid(0.0);
    CHECK_EQ(a.combat.projectileCandidates(), 2u);
    CHECK_NEAR(a.health(first), 99.0, 1e-9);
    CHECK_NEAR(a.health(sibling), 100.0, 1e-9);
    CHECK_NEAR(a.health(other), 98.0, 1e-9);
}

TEST(shot_side_runs_work_past_the_group_table_limit_and_preserve_corruption) {
    Arena a;
    Entity last = NULL_ENTITY;
    for (int i = 0; i < 65; ++i) {
        last = a.player({500, 1000.0 + 60 * i});
        spawnDurableShot(a, {1000, 1000}, {}, 1, 500, last, last, 1000);
    }
    a.stepWithServerGrid(0.0);
    CHECK_EQ(a.combat.projectileCandidates(), 0u);
    a.world.ensure<PlayerVisuals>(last).corrupted = true;
    a.stepWithServerGrid(50.0);
    CHECK_EQ(a.combat.projectileCandidates(), 128u);
}

// Check that shots are found when the servers grid leaves them out.
// Time O(T), space O(S) (including stepWithServerGrid()).
TEST(shots_are_found_when_the_servers_grid_leaves_them_out) {
    // The server's broadphase files no projectiles; combat files them itself.
    // Every exchange a shot takes part in has to survive that: a shot landing
    // on a mob, two opposing shots trading, and one flower's own shots passing
    // through each other.
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity mob = a.mob({2000, 1000}, 100.0);
    // The one already on the mob: what it did is read off the mob's health.
    spawnDurableShot(a, {2000, 1000}, {1000, 0}, 12.0, 500.0, player, player, 10.0);
    const Entity outgoing =
        spawnDurableShot(a, {1000, 1000}, {1000, 0}, 12.0, 500.0, player, player, 10.0);
    const Entity sibling =
        spawnDurableShot(a, {1002, 1000}, {1000, 0}, 12.0, 500.0, player, player, 10.0);
    const Entity incoming = spawnDurableShot(a, {1005, 1000}, {-1000, 0}, 4.0, 500.0, mob,
                                             NULL_ENTITY, 10.0, Team::Hostiles);

    a.stepWithServerGrid(0.0);
    CHECK_NEAR(a.health(mob), 88.0, 1e-9);
    CHECK(a.world.has<Dead>(incoming));
    // The incoming shot's four points went to whichever of the pair it met
    // first; the pair themselves never touched each other.
    CHECK_NEAR(a.health(outgoing) + a.health(sibling), 16.0, 1e-9);
    CHECK(!a.world.has<Dead>(outgoing));
    CHECK(!a.world.has<Dead>(sibling));
}

// Check that a shot is found in its own realm wherever its realms others are.
// Time O(pairs + T), space O(S) (including stepWithServerGrid()).
TEST(a_shot_is_found_in_its_own_realm_wherever_its_realms_others_are) {
    // Combat's shot index clamps each query to the box its own realm's shots
    // were filed in. A shot at every edge of that box is still found, and one
    // on the very same coordinates in another realm never is.
    Arena a;
    const Entity player = a.player({500, 500});
    const Entity mob = a.mob({200, 200}, 100.0);
    const Vec2 edges[] = {{1000, 1000}, {5000, 3000}, {3000, 5000}, {5000, 5000}};
    std::vector<std::pair<Entity, Entity>> pairs;
    for (const Vec2 at : edges) {
        pairs.push_back(
            {spawnDurableShot(a, at, {1000, 0}, 4.0, 500.0, player, player, 10.0),
             spawnDurableShot(a, at + Vec2{5, 0}, {-1000, 0}, 4.0, 500.0, mob, NULL_ENTITY, 10.0,
                              Team::Hostiles)});
    }
    const Entity alone = spawnDurableShot(a, {9000, 9000}, {1000, 0}, 4.0, 500.0, player, player,
                                          10.0);
    const Entity elsewhere = spawnDurableShot(a, {9005, 9000}, {-1000, 0}, 4.0, 500.0, mob,
                                              NULL_ENTITY, 10.0, Team::Hostiles);
    a.world.get<Transform>(elsewhere).realm = Realm::Arena;

    a.stepWithServerGrid(0.0);
    for (const auto& pair : pairs) {
        CHECK(a.health(pair.first) < 10.0);
        CHECK(a.health(pair.second) < 10.0);
    }
    CHECK_NEAR(a.health(alone), 10.0, 1e-9);
    CHECK_NEAR(a.health(elsewhere), 10.0, 1e-9);
}

// Check that a volley skips only its own shots however they are interleaved in a cell.
// Time O(entities + T), space O(S) (including stepWithServerGrid()).
TEST(a_volley_skips_only_its_own_shots_however_they_are_interleaved_in_a_cell) {
    // The shot index steps over a flower's own shots a run at a time. Filed
    // one of ours, one of theirs, in turn, in a single cell, every run is one
    // shot long -- and each of ours still has to find every one of theirs.
    // Ours are shielded, so theirs cannot do the finding for them: whatever
    // theirs lose, ours found.
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity mob = a.mob({200, 1000}, 100.0);
    std::vector<Entity> ours;
    std::vector<Entity> theirs;
    for (int i = 0; i < 3; ++i) {
        const double x = 1000.0 + 4.0 * i;
        ours.push_back(
            spawnDurableShot(a, {x, 1000}, {1000, 0}, 2.0, 500.0, player, player, 100.0));
        a.world.get<Health>(ours.back()).invulnerableUntilMillis = 1000.0;
        theirs.push_back(spawnDurableShot(a, {x + 2.0, 1000}, {-1000, 0}, 1.0, 500.0, mob,
                                          NULL_ENTITY, 100.0, Team::Hostiles));
    }

    a.stepWithServerGrid(0.0);
    // Each of theirs met all three of ours, at two points a hit, and none of
    // ours touched another of ours.
    for (const Entity shot : theirs) CHECK_NEAR(a.health(shot), 94.0, 1e-9);
    for (const Entity shot : ours) CHECK_NEAR(a.health(shot), 97.0, 1e-9);
}

// Check that a flower's volley skips another flowers only when none of its shots can be hit.
// Time O(T), space O(S) (including stepWithServerGrid()).
TEST(a_flowers_volley_skips_another_flowers_only_when_none_of_its_shots_can_be_hit) {
    // A shot steps over another flower's shots when canDamage() refuses every
    // pairing of the two flowers' sides. Bob has two here, filed in one cell:
    // a plain shot first, which alice's cannot touch, then one flagged for
    // the ring, which it can. Alice's is shielded, so only her own hit test
    // can make the trade -- a table that judged bob by his first shot would
    // skip him whole and leave the flagged one untouched.
    Arena a;
    const Entity alice = a.player({500, 1000});
    const Entity bob = a.player({1500, 1000});
    const Entity plain =
        spawnDurableShot(a, {1002, 1000}, {-1000, 0}, 1.0, 500.0, bob, bob, 100.0);
    const Entity flagged =
        spawnDurableShot(a, {1004, 1000}, {-1000, 0}, 1.0, 500.0, bob, bob, 100.0);
    a.world.get<Faction>(flagged).friendlyFireEnabled = true;
    const Entity fromAlice =
        spawnDurableShot(a, {1000, 1000}, {1000, 0}, 2.0, 500.0, alice, alice, 100.0);
    a.world.get<Health>(fromAlice).invulnerableUntilMillis = 1000.0;

    a.stepWithServerGrid(0.0);
    CHECK_NEAR(a.health(flagged), 98.0, 1e-9);
    CHECK_NEAR(a.health(plain), 100.0, 1e-9);
    CHECK_NEAR(a.health(fromAlice), 99.0, 1e-9);
}

// Check that two duellists shots still shoot each other down.
// Time O(T), space O(S) (including stepWithServerGrid()).
TEST(two_duellists_shots_still_shoot_each_other_down) {
    // The shortcut that turns away a flower's own shots before any lookup must
    // not turn away ANOTHER flower's: in the arena two players' volleys trade
    // exactly as a player's and a mob's do.
    Arena a;
    const Entity alice = a.player({500, 1000});
    const Entity bob = a.player({1500, 1000});
    a.world.get<Faction>(alice).friendlyFireEnabled = true;
    a.world.get<Faction>(bob).friendlyFireEnabled = true;
    const Entity fromAlice =
        spawnDurableShot(a, {1000, 1000}, {1000, 0}, 12.0, 500.0, alice, alice, 10.0);
    const Entity fromBob =
        spawnDurableShot(a, {1005, 1000}, {-1000, 0}, 4.0, 500.0, bob, bob, 10.0);
    a.world.get<Faction>(fromAlice).friendlyFireEnabled = true;
    a.world.get<Faction>(fromBob).friendlyFireEnabled = true;

    a.stepWithServerGrid(0.0);
    CHECK_NEAR(a.health(fromAlice), 6.0, 1e-9);
    CHECK(a.world.has<Dead>(fromBob));
}

// Check that a shot shoves the mob it hits along its own momentum.
// Time O(setup + ticks * tickCost), space O(state).
/// A shot that lives through hitting a mob does not shove it: the mob pushes
/// the shot back onto its edge, and the shot keeps only the part of its speed
/// along that edge. A strong shot used to carry a mob off a flower that stood
/// still, which is how people were leaving their flowers to fight alone.
TEST(a_mob_pushes_a_shot_that_survives_hitting_it_instead_of_being_shoved) {
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    const Entity shot = spawnShot(a, {980, 1000}, {300, 0}, 25.0, 500.0, player, player);
    a.world.get<Body>(shot).mass = projectileMass(10.0);
    a.world.add<Health>(shot, Health{100.0, 100.0});
    a.world.add<HitCooldowns>(shot, HitCooldowns{});
    a.world.get<Projectile>(shot).petalConfigIndex = 0;

    const Vec2 before = a.world.get<Transform>(mob).position;
    a.step(0.0);
    CHECK(!a.world.has<Dead>(shot));
    // The mob is where it was.
    CHECK_NEAR(a.world.get<Transform>(mob).position.x, before.x, 1e-9);
    CHECK_NEAR(a.world.get<Transform>(mob).position.y, before.y, 1e-9);
    // The shot is on the mob's edge, on its own side, and no longer heading in.
    const double reach = a.world.get<Body>(mob).radius + a.world.get<Body>(shot).radius;
    const Vec2 shotAt = a.world.get<Transform>(shot).position;
    CHECK(shotAt.x < before.x);
    CHECK((shotAt - before).length() >= reach - 1e-6);
    CHECK(a.world.get<Motion>(shot).velocity.x <= 1e-9);
}

// ---------------------------------------------------------------------------
// Ground effects
// ---------------------------------------------------------------------------

// Check that a ground effect damages and slows only what stands in it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_ground_effect_damages_and_slows_only_what_stands_in_it) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity inside = a.mob({1050, 1000}, 100.0);
    const Entity outside = a.mob({1300, 1000}, 100.0);

    const Entity field = a.world.create();
    a.world.add<GroundEffectTag>(field);
    a.world.add<GroundEffect>(field, GroundEffect{GroundEffectKind::Poison, player, 100.0,
                                                  50.0, 0.5, Rarity::Common});
    a.world.add<Transform>(field, Transform{{1000, 1000}, 0.0});

    a.step(0.0);
    CHECK_NEAR(a.health(inside), 100.0 - 50.0 * net::kTickSeconds, 1e-9);
    CHECK_NEAR(a.health(outside), 100.0, 1e-9);
    CHECK_NEAR(slowFactorOf(a.world, inside), 0.5, 1e-9);
    CHECK_NEAR(slowFactorOf(a.world, outside), 1.0, 1e-12);
    // The owner is on the field's own side and is never hurt by it.
    CHECK_NEAR(a.health(player), 100.0, 1e-9);

    // The slow is refreshed every tick inside and lapses shortly after leaving.
    a.world.get<Transform>(inside).position = Vec2{1300, 1000};
    a.step(40.0);
    a.step(40.0 + kGroundEffectSlowLingerMillis + net::kTickMillis);
    CHECK_NEAR(slowFactorOf(a.world, inside), 1.0, 1e-12);
}

/// A web as a spider lays it: owned by the mob, carrying its side, and
/// flagged to catch flowers.
/// Get the mob web.
/// Time O(1), space O(1).
Entity mobWeb(Arena& a, Entity layer, Vec2 at, bool slowsFlowers = true) {
    const Entity field = a.world.create();
    a.world.add<GroundEffectTag>(field);
    GroundEffect web;
    web.kind = GroundEffectKind::Web;
    web.owner = layer;
    web.radius = 100.0;
    web.slowFactor = 0.5;
    web.slowsFlowers = slowsFlowers;
    a.world.add<GroundEffect>(field, web);
    a.world.add<Faction>(field, Faction{Team::Hostiles, false});
    a.world.add<Transform>(field, Transform{at, 0.0});
    return field;
}

/// An electric web as the magic_web petal lays it: owned by its flower and
/// firing a lightning strike from its centre every second.
/// Time O(1), space O(1).
Entity electricWeb(Arena& a, Entity owner, Vec2 at) {
    const Entity field = a.world.create();
    a.world.add<GroundEffectTag>(field);
    GroundEffect web;
    web.kind = GroundEffectKind::ElectricWeb;
    web.owner = owner;
    web.radius = 100.0;
    web.slowFactor = 0.5;
    web.damageIntervalMillis = 1000.0;
    web.lightningDamage = 10.0;
    a.world.add<GroundEffect>(field, web);
    a.world.add<Faction>(field, Faction{Team::Players, false});
    a.world.add<Transform>(field, Transform{at, 0.0});
    return field;
}

// Check that an electric web shocks mobs and never flowers -- not while its
// flower is alive, and not after that flower is gone (died or respawned).
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_electric_web_shocks_mobs_and_never_flowers_even_after_its_owner_is_gone) {
    Arena a;
    Entity owner = a.player({1000, 1000});
    const Entity other = a.player({1040, 1000});
    const Entity mob = a.mob({1060, 1000}, 1000.0);
    electricWeb(a, owner, {1000, 1000});

    a.step(1000.0);
    CHECK(a.health(mob) < 1000.0);
    CHECK_NEAR(a.health(owner), 100.0, 1e-9);
    CHECK_NEAR(a.health(other), 100.0, 1e-9);

    // The owner respawns: its old body is destroyed and a new one appears.
    const double mobAfterFirst = a.health(mob);
    a.world.destroy(owner);
    owner = a.player({1000, 1000});
    for (int i = 1; i <= 3; ++i) a.step(1000.0 + i * 1000.0);
    CHECK_NEAR(a.health(owner), 100.0, 1e-9);
    CHECK_NEAR(a.health(other), 100.0, 1e-9);
    CHECK_NEAR(a.health(mob), mobAfterFirst, 1e-9);
}

// Check that a mob's web holds a flower and spares its own side.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mobs_web_holds_a_flower_and_spares_its_own_side) {
    Arena a;
    const Entity spider = a.mob({3000, 3000}, 100.0);
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1050, 1000}, 100.0);
    mobWeb(a, spider, {1000, 1000});

    a.step(0.0);
    const Afflictions* flower = a.world.tryGet<Afflictions>(player);
    CHECK(flower != nullptr);
    CHECK(flower->webbed(0.0));
    CHECK_NEAR(flower->webbedFactor, 0.5, 1e-12);
    // The mob-only slow is left alone: nothing a petal does may reach the
    // field a flower's movement reads.
    CHECK(!flower->slowed(0.0));
    // A mob on the spider's own side walks through its web untouched.
    CHECK_NEAR(slowFactorOf(a.world, mob), 1.0, 1e-12);

    // Refreshed while inside, released shortly after walking out.
    a.world.get<Transform>(player).position = Vec2{3000, 1000};
    a.step(40.0);
    const double later = 40.0 + kGroundEffectSlowLingerMillis + net::kTickMillis;
    a.step(later);
    CHECK(!a.world.get<Afflictions>(player).webbed(later));
}

// Check that a web without the flag still never holds a flower.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_web_without_the_flag_still_never_holds_a_flower) {
    Arena a;
    const Entity spider = a.mob({3000, 3000}, 100.0);
    const Entity player = a.player({1000, 1000});
    mobWeb(a, spider, {1000, 1000}, false);

    a.step(0.0);
    const Afflictions* flower = a.world.tryGet<Afflictions>(player);
    CHECK(flower == nullptr || !flower->webbed(0.0));
}

// Check that a mob's web keeps its side after the spider is gone.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mobs_web_keeps_its_side_after_the_spider_is_gone) {
    Arena a;
    const Entity spider = a.mob({3000, 3000}, 100.0);
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1050, 1000}, 100.0);
    mobWeb(a, spider, {1000, 1000});
    // Gone outright, as a despawn takes it: an owner link that no longer
    // resolves must not turn the web into a hazard to every side.
    a.world.destroy(spider);

    a.step(0.0);
    CHECK(a.world.get<Afflictions>(player).webbed(0.0));
    CHECK_NEAR(slowFactorOf(a.world, mob), 1.0, 1e-12);
}

// Check that a timed ground effect expires and stops applying.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_timed_ground_effect_expires_and_stops_applying) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    const Entity field = a.world.create();
    a.world.add<GroundEffectTag>(field);
    a.world.add<GroundEffect>(field, GroundEffect{GroundEffectKind::Radiation, player, 100.0,
                                                  30.0, 1.0, Rarity::Common});
    a.world.add<Transform>(field, Transform{{1000, 1000}, 0.0});
    a.world.add<Lifetime>(field, Lifetime{net::kTickSeconds * 1.5});

    a.step(0.0);
    CHECK_NEAR(a.health(mob), 100.0 - 30.0 * net::kTickSeconds, 1e-9);
    a.step(net::kTickMillis);
    CHECK(a.world.has<Dead>(field));
    CHECK_NEAR(a.health(mob), 100.0 - 30.0 * net::kTickSeconds, 1e-9);
}

namespace {

/// A uranium cloud as the petal system lays one, 100 across: a pulse of
/// `pulse` to whatever stands in it, and a bite on the wearer at `ownerRate`.
/// Get the uranium cloud.
/// Time O(1), space O(1).
Entity uraniumCloud(Arena& a, Entity owner, Vec2 at, double pulse, double ownerRate,
                    double lifetimeSeconds) {
    const Entity field = a.world.create();
    a.world.add<GroundEffectTag>(field);
    GroundEffect cloud{GroundEffectKind::Radiation, owner, 100.0, 0.0, 1.0, Rarity::Common,
                       pulse, 1000.0};
    cloud.poisonDurationMillis = 2000.0;
    cloud.ownerPoisonPerSecond = ownerRate;
    a.world.add<GroundEffect>(field, cloud);
    a.world.add<Transform>(field, Transform{at, 0.0});
    a.world.add<Lifetime>(field, Lifetime{lifetimeSeconds});
    return field;
}

} // namespace

// Check that a uranium pulse hits each mob once weaker the further it stands.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_uranium_pulse_hits_each_mob_once_weaker_the_further_it_stands) {
    Arena a;
    // The wearer stands on its own petal and is never pulsed.
    const Entity player = a.player({1000, 1000});
    // Every mob is 20 across, and the distance is to its EDGE.
    const Entity onPetal = a.mob({1000, 1000}, 100.0);
    const Entity quarter = a.mob({1045, 1000}, 100.0);   // edge 25 out of 100
    const Entity halfway = a.mob({1070, 1000}, 100.0);   // edge 50 out
    const Entity grazing = a.mob({1115, 1000}, 100.0);   // edge 95 out
    const Entity outside = a.mob({1130, 1000}, 100.0);   // edge 110 out: past the rim
    const Entity field = uraniumCloud(a, player, {1000, 1000}, 40.0, 0.0, 1.0);

    // Most of it lands close in: (1 - gap/radius)^3 of the pulse.
    a.step(0.0);
    CHECK_NEAR(a.health(onPetal), 60.0, 1e-9);
    CHECK_NEAR(a.health(quarter), 100.0 - 40.0 * 0.421875, 1e-9);
    CHECK_NEAR(a.health(halfway), 95.0, 1e-9);
    CHECK_NEAR(a.health(grazing), 100.0 - 40.0 * 0.000125, 1e-9);
    CHECK_NEAR(a.health(outside), 100.0, 1e-9);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    // A blow, not a bite: nothing is left ticking on what it hit.
    const Afflictions* bitten = a.world.tryGet<Afflictions>(onPetal);
    CHECK(bitten == nullptr || bitten->poisonStacks.empty());

    // The pulse is spent. The cloud stands out its second, and a mob that
    // walks in meanwhile waits for the next one.
    a.world.get<Transform>(outside).position = {1000, 1000};
    a.step(net::kTickMillis);
    a.step(500.0);
    CHECK(!a.world.has<Dead>(field));
    CHECK_NEAR(a.health(onPetal), 60.0, 1e-9);
    CHECK_NEAR(a.health(outside), 100.0, 1e-9);
}

// Check that a uranium pulse deals a rival flower a quarter of a mob's share.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_uranium_pulse_deals_a_rival_flower_a_quarter_of_a_mobs_share) {
    Arena a;
    const Entity player = a.player({5000, 5000});
    const Entity rival = a.player({1070, 1000});
    const Entity mob = a.mob({1070, 1000}, 100.0);
    a.world.get<Faction>(player).friendlyFireEnabled = true;
    a.world.get<Faction>(rival).friendlyFireEnabled = true;
    uraniumCloud(a, player, {1000, 1000}, 40.0, 0.0, 1.0);

    // Half way out, an eighth of the pulse; the flower a quarter of that.
    a.step(0.0);
    CHECK_NEAR(a.health(mob), 95.0, 1e-9);
    CHECK_NEAR(a.health(rival), 98.75, 1e-9);
}

// Check that a uranium cloud poisons its wearer wherever it stands.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_uranium_cloud_poisons_its_wearer_wherever_it_stands) {
    Arena a;
    // Far outside the cloud: the bite is on the wearer, not on what is near.
    const Entity player = a.player({5000, 5000});
    uraniumCloud(a, player, {1000, 1000}, 30.0, 6.0, 1.0);

    a.step(0.0);
    const Afflictions& bitten = a.world.get<Afflictions>(player);
    CHECK_NEAR(bitten.poisonPerSecond, 6.0, 1e-9);
    CHECK_NEAR(bitten.poisonUntilMillis, 2000.0, 1e-9);
    // Sourceless: the flower's own side could never land it.
    CHECK_EQ(bitten.poisonSource, NULL_ENTITY);

    a.step(net::kTickMillis);
    CHECK_NEAR(a.health(player), 100.0 - 6.0 * net::kTickSeconds, 1e-9);
}

// Check that a uranium cloud never weakens a stronger bite on its wearer.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_uranium_cloud_never_weakens_a_stronger_bite_on_its_wearer) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity spider = a.mob({3000, 3000}, 100.0);
    a.combat.applyPoison(a.world, player, spider, 20.0, 1000.0, 0.0);
    uraniumCloud(a, player, {1000, 1000}, 30.0, 6.0, 5.0);

    // A flower carries one bite, and a weak uranium overwriting it would be
    // a cure for the mob's.
    a.step(0.0);
    CHECK_NEAR(a.world.get<Afflictions>(player).poisonPerSecond, 20.0, 1e-9);
    CHECK_EQ(a.world.get<Afflictions>(player).poisonSource, spider);

    // Once the mob's has run out, the uranium's takes hold.
    a.step(1000.0);
    CHECK_NEAR(a.world.get<Afflictions>(player).poisonPerSecond, 6.0, 1e-9);
    CHECK_NEAR(a.world.get<Afflictions>(player).poisonUntilMillis, 3000.0, 1e-9);
}

// Check that pollen hits each mob at most once per half second.
// Time O(setup + ticks * tickCost), space O(state).
TEST(pollen_hits_each_mob_at_most_once_per_half_second) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    const Entity field = a.world.create();
    a.world.add<GroundEffectTag>(field);
    a.world.add<GroundEffect>(field, GroundEffect{GroundEffectKind::Poison, player, 100.0,
                                                  0.0, 1.0, Rarity::Common, 7.0, 500.0});
    a.world.add<Transform>(field, Transform{{1000, 1000}, 0.0});

    a.step(1000.0);
    CHECK_NEAR(a.health(mob), 93.0, 1e-9);
    a.step(1200.0);
    CHECK_NEAR(a.health(mob), 93.0, 1e-9);
    a.step(1500.0);
    CHECK_NEAR(a.health(mob), 86.0, 1e-9);
}

// Check that dropped pollen is worn down by the mobs it bites and breaks.
// Time O(setup + ticks * tickCost), space O(state).
TEST(dropped_pollen_is_worn_down_by_the_mobs_it_bites_and_breaks) {
    Arena a;
    const Entity player = a.player({5000, 5000});
    // Get the puff.
    // Callback time O(1), space O(1).
    const auto puff = [&](double health) {
        const Entity field = a.world.create();
        a.world.add<GroundEffectTag>(field);
        GroundEffect effect{GroundEffectKind::Poison, player, 100.0,
                            0.0, 1.0, Rarity::Common, 7.0, 5000.0};
        effect.health = health;
        a.world.add<GroundEffect>(field, effect);
        a.world.add<Transform>(field, Transform{{1000, 1000}, 0.0});
        return field;
    };
    // Get the biter.
    // Callback time O(1), space O(1).
    const auto biter = [&](Vec2 at) {
        const Entity mob = a.mob(at, 100.0);
        a.world.add<ContactDamage>(mob, ContactDamage{10.0, 500.0});
        return mob;
    };

    // Two 10-damage bites off 25 leave it standing on 5.
    const Entity sturdy = puff(25.0);
    biter({1000, 1000});
    biter({1010, 1000});
    a.step(1000.0);
    CHECK(!a.world.has<Dead>(sturdy));
    CHECK_NEAR(a.world.get<GroundEffect>(sturdy).health, 5.0, 1e-9);

    // A third biter breaks it.
    biter({990, 1000});
    a.step(1100.0);
    CHECK(a.world.has<Dead>(sturdy));

    // A field with no health (a web, a bumble bee's trail) cannot be broken.
    Arena b;
    const Entity owner = b.player({5000, 5000});
    const Entity trail = b.world.create();
    b.world.add<GroundEffectTag>(trail);
    b.world.add<GroundEffect>(trail, GroundEffect{GroundEffectKind::Poison, owner, 100.0,
                                                  0.0, 1.0, Rarity::Common, 7.0, 5000.0});
    b.world.add<Transform>(trail, Transform{{1000, 1000}, 0.0});
    for (int i = 0; i < 5; ++i) {
        const Entity mob = b.mob({1000.0 + i, 1000}, 100.0);
        b.world.add<ContactDamage>(mob, ContactDamage{1000.0, 500.0});
    }
    b.step(1000.0);
    CHECK(!b.world.has<Dead>(trail));
}

// ---------------------------------------------------------------------------
// Petals, against real config
// ---------------------------------------------------------------------------

namespace {

// Equip the petal.
// Time O(1), space O(1).
Entity equipPetal(Arena& a, Entity owner, std::uint16_t configIndex, Rarity rarity, Vec2 at) {
    const Entity e = a.world.create();
    a.world.add<PetalTag>(e);
    PetalInstance instance;
    instance.owner = owner;
    instance.configIndex = configIndex;
    instance.rarity = rarity;
    a.world.add<PetalInstance>(e, instance);
    a.world.add<Transform>(e, Transform{at, 0.0});
    a.world.add<Body>(e, Body{8.0, 0.2});
    return e;
}

} // namespace

// Check that the contact clock bites as often a second at any tick rate.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_contact_clock_bites_as_often_a_second_at_any_tick_rate) {
    // The first tick bites once, at its own time; every whole second of ticks
    // after it holds the rate exactly.
    ContactClock clock;
    clock.advance();
    CHECK_EQ(clock.bites(), 1);
    CHECK_NEAR(clock.agoMillis(0), 0.0, 1e-12);
    int bites = 0;
    for (int tick = 0; tick < net::kTicksPerSecond * 3; ++tick) {
        clock.advance();
        bites += clock.bites();
    }
    CHECK_EQ(bites, kContactBitesPerSecond * 3);
}

// Check that the contact pace goes as often a second at any tick rate.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_contact_pace_goes_as_often_a_second_at_any_tick_rate) {
    ContactPaceClock clock;
    clock.advance();
    CHECK_EQ(clock.bites(), 1);
    int goes = 0;
    for (int tick = 0; tick < net::kTicksPerSecond * 3; ++tick) {
        clock.advance();
        CHECK(clock.bites() <= 1);
        goes += clock.bites();
    }
    CHECK_EQ(goes, kContactPacePerSecond * 3);
}

// Check that the contact clock puts every bite on its own even beat.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_contact_clock_puts_every_bite_on_its_own_even_beat) {
    // Two bites landing on one tick are not two at the same instant: each is
    // placed where it fell, a bite apart, all of them inside the tick -- which
    // is what lets the flower's post-hit window refuse the right one.
    ContactClock clock;
    std::vector<double> times;
    for (int tick = 0; tick < net::kTicksPerSecond * 2; ++tick) {
        clock.advance();
        const double now = tick * net::kTickMillis;
        for (int k = 0; k < clock.bites(); ++k) {
            const double ago = clock.agoMillis(k);
            CHECK(ago >= 0.0 && ago < net::kTickMillis);
            times.push_back(now - ago);
        }
    }
    CHECK(static_cast<int>(times.size()) >= kContactBitesPerSecond * 2 - 1);
    for (std::size_t i = 0; i < times.size(); ++i) {
        CHECK_NEAR(times[i], static_cast<double>(i) * kContactBiteMillis, 1e-9);
    }
}

// Check that a petal resting on a mob deals the same damage a second at any tick rate.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_resting_on_a_mob_deals_the_same_damage_a_second_at_any_tick_rate) {
    // Unthrottled contact lands on the contact clock, not on every tick, so a
    // second of it is kContactBitesPerSecond bites -- each of them
    // kPetalContactExchanges whole hits -- whatever net::kTicksPerSecond is.
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1040, 1000}, 100000.0);
    equipPetal(a, player, f.plain, Rarity::Common, {1025, 1000});
    // A tick to bite at its own time first, then a whole second of ticks:
    // the bites of (0, 1 s] after it.
    a.step(1000.0, f.registry);
    a.world.get<Transform>(mob).position = {1040, 1000};
    const double before = a.health(mob);
    for (int tick = 1; tick <= net::kTicksPerSecond; ++tick) {
        a.step(1000.0 + tick * net::kTickMillis, f.registry);
        a.world.get<Transform>(mob).position = {1040, 1000};
    }
    CHECK_NEAR(before - a.health(mob), 10.0 * kPetalContactExchanges * kContactBitesPerSecond,
               1e-6);
}

// Check that a mob resting on a flower bites on every other bite at any tick rate.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_resting_on_a_flower_bites_on_every_other_bite_at_any_tick_rate) {
    // Paced by the flower's post-hit window, which is a bite and a half: every
    // other bite of the contact clock lands, whatever the tick rate.
    Arena a;
    const Entity player = a.player({1000, 1000});
    a.world.get<Health>(player) = Health{100000.0, 100000.0, 0.0, 0.0};
    const Entity mob = a.mob({1035, 1000}, 1000.0);
    a.world.add<ContactDamage>(mob, ContactDamage{1.0, kMobHitIntervalMillis});
    for (int tick = 0; tick < net::kTicksPerSecond; ++tick) {
        a.step(1000.0 + tick * net::kTickMillis);
        a.world.get<Transform>(player).position = {1000, 1000};
        a.world.get<Transform>(mob).position = {1035, 1000};
    }
    CHECK_NEAR(a.health(player), 100000.0 - kContactBitesPerSecond / 2, 1e-6);
}

// Check that a triangle hits harder for every other triangle worn.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_triangle_hits_harder_for_every_other_triangle_worn) {
    // Each OTHER triangle on the active row adds 80% of the petal's own
    // damage: one hits for 10, two for 18 each, three for 26 each.
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;
    const auto& triangle = f.registry.petal(f.triangle).mechanics;
    for (int worn = 1; worn <= 3; ++worn) {
        Arena a;
        const Entity player = a.player({1000, 1000});
        if (!a.world.has<Loadout>(player)) a.world.add<Loadout>(player);
        Loadout& loadout = a.world.get<Loadout>(player);
        for (int i = 0; i < worn; ++i) {
            loadout.slots[static_cast<std::size_t>(i)].configIndex = f.triangle;
            loadout.slots[static_cast<std::size_t>(i)].rarity = Rarity::Common;
        }
        const Entity mob = a.mob({1040, 1000}, 1000.0);
        equipPetal(a, player, f.triangle, Rarity::Common, {1025, 1000});
        a.step(0.0, f.registry);
        CHECK_NEAR(a.health(mob), 1000.0 - kPetalContactExchanges * 10.0 * triangle.copyMultiplier(worn), 1e-9);
    }
    CHECK_NEAR(triangle.copyMultiplier(1), 1.0, 1e-12);
    // florr's +4 a triangle on a 5 base: each other triangle adds 0.8.
    CHECK_NEAR(triangle.copyMultiplier(2), 1.8, 1e-12);
    CHECK_NEAR(triangle.copyMultiplier(3), 2.6, 1e-12);
    CHECK_NEAR(5.0 * triangle.copyMultiplier(10), 41.0, 1e-9);
}

// Check that a petal hits with its config stats and its own cooldown.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_hits_with_its_config_stats_and_its_own_cooldown) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1040, 1000}, 200.0, 60.0);
    const Entity petal = equipPetal(a, player, f.sting, Rarity::Common, {1025, 1000});

    a.step(0.0, f.registry);
    CHECK_NEAR(a.health(mob), 190.0, 1e-9);          // sting: 10 damage at common
    CHECK(a.world.get<Knockback>(mob).impulse.x > 0.0);
    // Damage dealt by a petal is answerable to the flower wearing it.
    CHECK_EQ(CombatSystem::creditedPlayer(a.world, petal), player);
    CHECK_NEAR(a.world.get<Bounty>(mob).contributors().at(0).damage, 10.0, 1e-9);
    CHECK_EQ(a.world.get<Bounty>(mob).contributors().at(0).player, player);

    // damageCooldown of 500ms, not the tick rate.
    a.step(net::kTickMillis, f.registry);
    CHECK_NEAR(a.health(mob), 190.0, 1e-9);
    a.step(500.0, f.registry);
    CHECK_NEAR(a.health(mob), 180.0, 1e-9);
}

// Check that a lent petal enters its damage under the crowns wearer.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_lent_petal_enters_its_damage_under_the_crowns_wearer) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    Arena a;
    const Entity carrier = a.player({1000, 1000});
    const Entity champion = a.player({1400, 1000});
    const Entity mob = a.mob({1040, 1000}, 200.0, 60.0);
    const Entity petal = equipPetal(a, carrier, f.sting, Rarity::Common, {1025, 1000});
    a.world.get<PetalInstance>(petal).creditTo = champion;
    // Find the damage ledger.
    // Callback time O(contributors), space O(1).
    const auto ledgerOf = [&](Entity player) {
        for (const Bounty::Share& share : a.world.get<Bounty>(mob).contributors()) {
            if (share.player == player) return share.damage;
        }
        return 0.0;
    };

    a.step(0.0, f.registry);
    CHECK_NEAR(a.health(mob), 190.0, 1e-9);
    // The ledger -- loot, XP, the mob's grudge -- is the champion's...
    CHECK_NEAR(ledgerOf(champion), 10.0, 1e-9);
    CHECK_NEAR(ledgerOf(carrier), 0.0, 1e-9);
    // ...and nothing else: the petal still answers to the flower carrying it.
    CHECK_EQ(CombatSystem::creditedPlayer(a.world, petal), carrier);

    // With no champion left to enter it under, the carrier's own name goes in.
    a.world.destroy(champion);
    a.step(500.0, f.registry);
    CHECK_NEAR(a.health(mob), 180.0, 1e-9);
    CHECK_NEAR(ledgerOf(carrier), 10.0, 1e-9);
}

// Check that a petal without a knockback field uses the game default.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_without_a_knockback_field_uses_the_game_default) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    // The TypeScript build defaulted an omitted knockback to 5.  Most
    // ordinary petals omit the JSON field, so reading it as zero silently
    // removed their push in the native game.
    CHECK_NEAR(f.registry.petalStats(f.plain, Rarity::Common).knockback, 5.0, 1e-9);
    // Unlike damage, ordinary knockback does not use the rarity multiplier.
    CHECK_NEAR(f.registry.petalStats(f.sting, Rarity::Mythic).knockback, 2.0, 1e-9);
    // Jelly is the one TypeScript rarity-override table for this stat, at
    // 70% of TypeScript's figures since the 30% knockback cut.
    CHECK_NEAR(f.registry.petalStats(f.jelly, Rarity::Rare).knockback, 70.0, 1e-9);

    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1040, 1000}, 100.0);
    equipPetal(a, player, f.plain, Rarity::Common, {1025, 1000});

    a.step(0.0, f.registry);
    CHECK(a.world.has<Knockback>(mob));
    CHECK(a.world.get<Knockback>(mob).impulse.x > 0.0);
}

// Check that a popped bubble mob blasts everything near its skin.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_popped_bubble_mob_blasts_everything_near_its_skin) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    // Calculate the impulse.
    // Callback time O(1), space O(1).
    const auto pushOf = [](Arena& a, Entity e) {
        const Knockback* kb = a.world.tryGet<Knockback>(e);
        return kb != nullptr ? kb->impulse : Vec2{0, 0};
    };

    // Popped by a petal: the flower 20 past the skin, a heavy mob 20 past the
    // other side, a light one out of reach. Whatever the bubble's tier, each
    // in reach is shoved straight away from it, kBubbleMobPopDistance over
    // its mass.
    for (const Rarity tier : {Rarity::Common, Rarity::Mythic}) {
        Arena a;
        const Entity player = a.player({1000, 1000});
        const Entity bubble = a.mob({1060, 1000}, 1.0);
        a.world.add<MobType>(bubble, MobType{f.bubble, tier});
        const Entity heavy = a.mob({1120, 1000}, 1000.0);
        a.world.get<Body>(heavy).mass = 4.0;
        const Entity far = a.mob({1060, 1200}, 1000.0);
        equipPetal(a, player, f.plain, Rarity::Common, {1035, 1000});

        a.step(0.0, f.registry);
        CHECK(a.world.has<Dead>(bubble));
        CHECK_NEAR(pushOf(a, player).x, -kBubbleMobPopDistance, 1e-9);
        CHECK_NEAR(pushOf(a, player).y, 0.0, 1e-9);
        CHECK_NEAR(pushOf(a, heavy).x, kBubbleMobPopDistance / 4.0, 1e-9);
        CHECK_NEAR(pushOf(a, heavy).y, 0.0, 1e-9);
        CHECK_NEAR(pushOf(a, far).length(), 0.0, 1e-12);
    }

    // Popped by the attacking ring, its petals held out past the blast's own
    // reach: the flower is caught all the same, and only with that ring.
    for (const bool attacking : {true, false}) {
        Arena a;
        const Entity player = a.player({1000, 1000});
        a.world.add<PetalRing>(player, PetalRing{20.0 + (attacking ? kPetalOrbitAttackGap
                                                                   : kPetalOrbitRestGap)});
        // 155 apart, radius 20 each: 115 edge to edge, past kBubblePopReach.
        const Entity bubble = a.mob({1155, 1000}, 1.0);
        a.world.add<MobType>(bubble, MobType{f.bubble, Rarity::Common});
        equipPetal(a, player, f.plain, Rarity::Common, {1130, 1000});

        a.step(0.0, f.registry);
        CHECK(a.world.has<Dead>(bubble));
        CHECK_NEAR(pushOf(a, player).x, attacking ? -kBubbleMobPopDistance : 0.0, 1e-9);
    }

    // Popped from well outside its reach -- a petal far from its flower
    // stands in for a shot, a pet or poison: the killer is not thrown.
    {
        Arena a;
        const Entity player = a.player({400, 1000});
        const Entity bubble = a.mob({1060, 1000}, 1.0);
        a.world.add<MobType>(bubble, MobType{f.bubble, Rarity::Common});
        equipPetal(a, player, f.plain, Rarity::Common, {1035, 1000});

        a.step(0.0, f.registry);
        CHECK(a.world.has<Dead>(bubble));
        CHECK_NEAR(pushOf(a, player).length(), 0.0, 1e-12);
    }

    // Any other mob just dies.
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity grunt = a.mob({1060, 1000}, 1.0);
    a.world.add<MobType>(grunt, MobType{f.grunt, Rarity::Common});
    equipPetal(a, player, f.plain, Rarity::Common, {1035, 1000});
    a.step(0.0, f.registry);
    CHECK(a.world.has<Dead>(grunt));
    CHECK_NEAR(pushOf(a, player).length(), 0.0, 1e-12);
}

// Check that rarity scales a petal's damage off the config.
// Time O(setup + ticks * tickCost), space O(state).
TEST(rarity_scales_a_petals_damage_off_the_config) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1040, 1000}, 5000.0);
    equipPetal(a, player, f.sting, Rarity::Rare, {1025, 1000});

    a.step(0.0, f.registry);
    // Two tiers up the flat 3x ladder: 10 -> 90.
    CHECK_NEAR(a.health(mob), 5000.0 - 90.0, 1e-9);
}

// Check that a petal's damage takes the talent scale and not the loadout one.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petals_damage_takes_the_talent_scale_and_not_the_loadout_one) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    {
        // The loadout aggregate scales the FLOWER's own body damage and
        // nothing a petal does. The reference's getDamageMultiplier is the
        // damage TALENT times any damage_boost effect, and no petal
        // `playerModifiers.damage` is folded into the petal side at all.
        Arena a;
        const Entity player = a.player({1000, 1000});
        a.world.add<PlayerModifiers>(player);
        a.world.get<PlayerModifiers>(player).damageScale = 2.5;
        const Entity mob = a.mob({1040, 1000}, 200.0);
        equipPetal(a, player, f.sting, Rarity::Common, {1025, 1000});

        a.step(0.0, f.registry);
        CHECK_NEAR(a.health(mob), 190.0, 1e-9);      // sting's flat 10, unscaled
    }
    {
        // The talent does reach it, on its own steeper curve -- which is why
        // the two factors are published as two fields rather than collapsed.
        Arena a;
        const Entity player = a.player({1000, 1000});
        a.world.add<PlayerModifiers>(player);
        a.world.get<PlayerModifiers>(player).petalDamageScale = 2.5;
        const Entity mob = a.mob({1040, 1000}, 200.0);
        equipPetal(a, player, f.sting, Rarity::Common, {1025, 1000});

        a.step(0.0, f.registry);
        CHECK_NEAR(a.health(mob), 175.0, 1e-9);
    }
}

// Check that a petal lands the poison and slow its config carries.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_lands_the_poison_and_slow_its_config_carries) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity poisoned = a.mob({1040, 1000}, 500.0);
    const Entity chilled = a.mob({1040, 1200}, 500.0);
    equipPetal(a, player, f.venom, Rarity::Common, {1025, 1000});
    equipPetal(a, player, f.frost, Rarity::Common, {1025, 1200});

    a.step(0.0, f.registry);
    const Afflictions& venomed = a.world.get<Afflictions>(poisoned);
    CHECK_NEAR(venomed.poisonPerSecond, 10.0, 1e-9);      // 0.01/ms in the JSON
    CHECK_NEAR(venomed.poisonUntilMillis, 2000.0, 1e-9);
    // Attributed to the flower, so a kill after the petal breaks still pays.
    CHECK_EQ(venomed.poisonSource, player);
    CHECK_NEAR(slowFactorOf(a.world, chilled), 0.5, 1e-9);

    // The direct hit is 1, traded kPetalContactExchanges times a tick. The
    // next tick costs as much again -- a petal with no `damageCooldown` in its
    // config bites on every tick it stays in contact, which is what makes a
    // ring held on a mob a damage-per-second weapon -- plus one tick of the
    // poison it left behind.
    const double bite = kPetalContactExchanges * 1.0;
    CHECK_NEAR(a.health(poisoned), 500.0 - bite, 1e-9);
    a.step(net::kTickMillis, f.registry);
    CHECK_NEAR(a.health(poisoned), 500.0 - 2.0 * bite - 10.0 * net::kTickSeconds, 1e-6);
}

// Check that a zero damage petal still lands its riders and still pays for them.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_zero_damage_petal_still_lands_its_riders_and_still_pays_for_them) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    // iris, blue_iris, bubble and bomb all ship `"damage": 0` beside a real
    // health pool: the rider IS the petal. applyDamage refuses a swing of
    // nothing, and reading that refusal as "this hit was rejected" left all
    // four landing nothing at all -- no poison, no shove -- and, because a
    // petal pays for its swing in the same block, never wearing out either:
    // a one-hit-point iris sat on a mob for ever.
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1040, 1000}, 500.0);
    a.world.add<ContactDamage>(mob, ContactDamage{4.0, 0.0});
    const Entity petal = equipPetal(a, player, f.spore, Rarity::Common, {1025, 1000});
    a.world.add<Health>(petal, Health{6.0, 6.0, 0.0, 0.0});

    a.step(0.0, f.registry);

    CHECK_NEAR(a.health(mob), 500.0, 1e-9);     // it really does deal no damage
    CHECK_NEAR(a.health(petal), 2.0, 1e-9);     // and still pays the mob's 4
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 10.0, 1e-9);
    CHECK(a.world.get<Knockback>(mob).impulse.x > 0.0);

    // Second contact empties it, exactly as a damaging petal's would.
    a.step(net::kTickMillis, f.registry);
    CHECK_NEAR(a.health(petal), 0.0, 1e-9);
    CHECK(a.world.has<Dead>(petal));
}

// ---------------------------------------------------------------------------
// Evasion
// ---------------------------------------------------------------------------

// Check that a flower that dodges takes nothing but still spends the attack.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_flower_that_dodges_takes_nothing_but_still_spends_the_attack) {
    Arena a;
    const Entity player = a.player({0, 0});
    const Entity mob = a.mob({100, 0}, 100);
    PlayerModifiers modifiers;
    modifiers.evasion = 1.0;
    a.world.add<PlayerModifiers>(player, modifiers);
    ArmorStackState stacks;
    stacks.stacks = 3;
    stacks.perStack = 5.0;
    a.world.add<ArmorStackState>(player, stacks);

    const DamageResult hit = a.combat.applyDamage(a.world, player, mob, 10.0, 1000.0);
    CHECK(hit.dodged);
    CHECK(!hit.refused);
    CHECK_NEAR(hit.applied, 0.0, 1e-12);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    // The window a landed hit buys, or mob contact would simply try again on
    // the next tick and the dodge would have cost the mob nothing.
    CHECK_NEAR(a.world.get<Health>(player).hitCooldownUntilMillis, 1000.0 + kPostHitInvulnerabilityMillis, 1e-9);
    // Root banks for blows that land; one that went wide spends no stack.
    CHECK_EQ(a.world.get<ArmorStackState>(player).stacks, 3);

    // A drip is not an attack and cannot be side-stepped.
    a.combat.applyDamage(a.world, player, mob, 10.0, 1100.0, DamageKind::Poison);
    CHECK_NEAR(a.health(player), 90.0, 1e-9);
    a.combat.applyDamage(a.world, player, mob, 10.0, 1200.0, DamageKind::Periodic);
    CHECK_NEAR(a.health(player), 80.0, 1e-9);

    // Lightning is still a direct hit for a flower wearing a talisman.
    CHECK(a.combat.applyDamage(a.world, player, mob, 10.0, 1300.0, DamageKind::Lightning).dodged);
    CHECK_NEAR(a.health(player), 80.0, 1e-9);
}

// Check that a dodged petal lands no rider and costs the petal nothing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dodged_petal_lands_no_rider_and_costs_the_petal_nothing) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    // Venom deals damage, spore deals none -- the second is refused before
    // applyDamage would roll, so resolveMelee rolls for it. Both must miss.
    for (const std::uint16_t petalIndex : {f.venom, f.spore}) {
        Arena a;
        const Entity player = a.player({1000, 1000});
        // Out of the flower's own reach, inside the petal's.
        const Entity mob = a.mob({1050, 1000}, 500.0);
        a.world.add<ContactDamage>(mob, ContactDamage{4.0, 0.0});
        a.world.add<Evasion>(mob, Evasion{1.0});
        const Entity petal = equipPetal(a, player, petalIndex, Rarity::Common, {1025, 1000});
        a.world.add<Health>(petal, Health{6.0, 6.0, 0.0, 0.0});

        for (int tick = 0; tick < 10; ++tick) a.step(tick * net::kTickMillis, f.registry);

        CHECK_NEAR(a.health(mob), 500.0, 1e-9);
        CHECK_NEAR(a.health(petal), 6.0, 1e-9);   // touched nothing, paid nothing
        CHECK(!a.world.has<Afflictions>(mob) ||
              a.world.get<Afflictions>(mob).poisonPerSecond == 0.0);
        CHECK(!a.world.has<Knockback>(mob) || a.world.get<Knockback>(mob).impulse.x == 0.0);

        // The same petal lands the moment the mob stops dodging.
        a.world.get<Evasion>(mob).chance = 0.0;
        a.step(10 * net::kTickMillis, f.registry);
        CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 10.0, 1e-9);
        CHECK(a.health(petal) < 6.0);
    }
}

// Check that a dodged swing still spends a damage cooldown.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dodged_swing_still_spends_a_damage_cooldown) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1050, 1000}, 200.0);
    a.world.add<Evasion>(mob, Evasion{1.0});
    equipPetal(a, player, f.sting, Rarity::Common, {1025, 1000});

    a.step(0.0, f.registry);
    CHECK_NEAR(a.health(mob), 200.0, 1e-9);

    // Sting's 500 ms was spent on the miss: the next swing waits for it.
    a.world.get<Evasion>(mob).chance = 0.0;
    a.step(net::kTickMillis, f.registry);
    CHECK_NEAR(a.health(mob), 200.0, 1e-9);
    a.step(500.0, f.registry);
    CHECK_NEAR(a.health(mob), 190.0, 1e-9);
}

// Use guaranteed evasion to separate bypasses from unlucky rolls.
// Time O(T), space O(S) (including applyDamage()).
TEST(only_poison_and_lightning_bypass_fly_evasion) {
    Arena a;
    const Entity player = a.player({0, 0});
    const Entity fly = a.mob({100, 0}, 100.0);
    a.world.add<Evasion>(fly, Evasion{1.0});

    for (const auto kind : {DamageKind::Direct, DamageKind::Periodic, DamageKind::Recoil,
                            DamageKind::Reflect, DamageKind::Glitch, DamageKind::GlitchDrip,
                            DamageKind::UniversalDomain, DamageKind::UniversalLaser}) {
        const auto hit = a.combat.applyDamage(a.world, fly, player, 10.0, 1000.0, kind);
        CHECK(hit.dodged);
        CHECK(!hit.refused);
        CHECK_EQ(hit.applied, 0.0);
    }
    CHECK_EQ(a.health(fly), 100.0);

    for (const auto kind : {DamageKind::Poison, DamageKind::Lightning}) {
        const auto hit = a.combat.applyDamage(a.world, fly, player, 10.0, 1000.0, kind);
        CHECK(!hit.dodged);
        CHECK_EQ(hit.applied, 10.0);
    }
    CHECK_EQ(a.health(fly), 80.0);
}

// Check that a fly dodges about nine hits in ten.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_fly_dodges_about_nine_hits_in_ten) {
    Arena a;
    const Entity player = a.player({0, 0});
    const Entity fly = a.mob({100, 0}, 1e9);
    a.world.add<Evasion>(fly, Evasion{0.9});

    // A mob has no post-hit window, so every one of these is a fresh attack.
    constexpr int kHits = 4000;
    int dodged = 0;
    for (int i = 0; i < kHits; ++i) {
        if (a.combat.applyDamage(a.world, fly, player, 1.0, 1000.0 + i).dodged) ++dodged;
    }
    CHECK_NEAR(static_cast<double>(dodged) / kHits, 0.9, 0.02);
    CHECK_NEAR(a.health(fly), 1e9 - (kHits - dodged), 1e-6);
}

// Check that a dodged shot flies past without spending its pool.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dodged_shot_flies_past_without_spending_its_pool) {
    Arena a;
    const Entity player = a.player({0, 0});
    // No ContactDamage: the mob's body would chip the shot on its own. A hit
    // costs the shot kProjectileDefaultBodyDamage, one point, instead.
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<Evasion>(mob, Evasion{1.0});
    const Entity shot = spawnShot(a, {1000, 1000}, {0, 0}, 25.0, 500.0, player, player);
    a.world.add<Health>(shot, Health{3.0, 3.0, 0.0, 0.0});

    a.step(0.0);
    CHECK_NEAR(a.health(mob), 100.0, 1e-9);
    CHECK(a.world.isAlive(shot) && !a.world.has<Dead>(shot));
    CHECK_NEAR(a.world.get<Health>(shot).current, 3.0, 1e-9);

    // The contrast: once it lands, it pays.
    a.world.get<Evasion>(mob).chance = 0.0;
    a.step(1000.0);
    CHECK_NEAR(a.health(mob), 75.0, 1e-9);
    CHECK_NEAR(a.world.get<Health>(shot).current, 2.0, 1e-9);
}

// ---------------------------------------------------------------------------
// Salt
// ---------------------------------------------------------------------------

namespace {
/// A worn salt. The arena's mobs carry no MobType and so count as common,
/// which is the salt's own tier by default: the share lands unscaled.
/// Wear the salt.
/// Time O(1), space O(1).
void wearSalt(Arena& a, Entity player, double share = 0.25, Rarity tier = Rarity::Common) {
    PlayerModifiers modifiers;
    modifiers.damageReflection = share;
    modifiers.damageReflectionRarity = tier;
    a.world.add<PlayerModifiers>(player, modifiers);
}

// Get the mob of tier.
// Time O(1), space O(1).
Entity mobOfTier(Arena& a, Vec2 at, Rarity tier) {
    const Entity mob = a.mob(at, 1e6);
    MobType type;
    type.rarity = tier;
    a.world.add<MobType>(mob, type);
    return mob;
}
} // namespace

// Check that salt deals a share of what a hit took back to the mob behind it.
// Time O(T), space O(S) (including applyDamage()).
TEST(salt_deals_a_share_of_what_a_hit_took_back_to_the_mob_behind_it) {
    Arena a;
    const Entity player = a.player({0, 0});
    const Entity mob = a.mob({100, 0}, 100.0);
    wearSalt(a, player);
    // gardn blunts only a contact hit with armour; the repayment is not one.
    a.world.add<Armor>(mob, Armor{3.0});

    a.combat.applyDamage(a.world, player, mob, 20.0, 1000.0);
    CHECK_NEAR(a.health(player), 80.0, 1e-9);
    CHECK_NEAR(a.health(mob), 95.0, 1e-9);
    // It flashes the mob as gardn's does, and it is the FLOWER's damage: it
    // goes in the mob's ledger against the flower that wore the salt.
    CHECK(a.world.get<Health>(mob).flashUntilMillis >= 1000.0 + kHurtFlashMillis);
    const Bounty& bounty = a.world.get<Bounty>(mob);
    CHECK_EQ(bounty.contributors().size(), 1u);
    if (!bounty.contributors().empty()) {
        CHECK(bounty.contributors().front().player == player);
        CHECK_NEAR(bounty.contributors().front().damage, 5.0, 1e-9);
    }

    // What the flower LOST, not the swing: a shell that eats half the blow
    // halves the repayment too.
    // Spent by this hit, so it cannot eat the strike further down.
    a.world.add<ShieldState>(player, ShieldState{10.0});
    a.combat.applyDamage(a.world, player, mob, 20.0, 1100.0);
    CHECK_NEAR(a.health(player), 70.0, 1e-9);
    CHECK_NEAR(a.health(mob), 92.5, 1e-9);

    // A drip is not a hit, and is not reflected.
    a.combat.applyDamage(a.world, player, mob, 10.0, 1200.0, DamageKind::Poison);
    a.combat.applyDamage(a.world, player, mob, 10.0, 1300.0, DamageKind::Periodic);
    CHECK_NEAR(a.health(player), 50.0, 1e-9);
    CHECK_NEAR(a.health(mob), 92.5, 1e-9);

    // A lightning strike is a hit, and is.
    a.combat.applyDamage(a.world, player, mob, 10.0, 1400.0, DamageKind::Lightning);
    CHECK_NEAR(a.health(player), 40.0, 1e-9);
    CHECK_NEAR(a.health(mob), 90.0, 1e-9);
}

// Check that a flower without salt reflects nothing.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_flower_without_salt_reflects_nothing) {
    Arena a;
    const Entity player = a.player({0, 0});
    const Entity mob = a.mob({100, 0}, 100.0);
    a.world.add<PlayerModifiers>(player);

    a.combat.applyDamage(a.world, player, mob, 20.0, 1000.0);
    CHECK_NEAR(a.health(player), 80.0, 1e-9);
    CHECK_NEAR(a.health(mob), 100.0, 1e-9);
}

// Check that salt repays a killing blow and a repayment can kill.
// Time O(T), space O(S) (including applyDamage()).
TEST(salt_repays_a_killing_blow_and_a_repayment_can_kill) {
    Arena a;
    const Entity player = a.player({0, 0});
    const Entity mob = a.mob({100, 0}, 4.0, 10.0);
    wearSalt(a, player);

    // The flower takes 20 and pays back 5, which is more than the mob has: the
    // kill is the flower's, and so is the bounty.
    a.combat.applyDamage(a.world, player, mob, 20.0, 1000.0);
    CHECK(a.world.has<Dead>(mob));
    if (a.world.has<Dead>(mob)) CHECK(a.world.get<Dead>(mob).killer == player);
    CHECK(!a.world.has<Dead>(player));

    // A blow that kills the flower still took something, and is still repaid.
    const Entity other = a.mob({-100, 0}, 100.0);
    a.combat.applyDamage(a.world, player, other, 500.0, 1100.0);
    CHECK(a.world.has<Dead>(player));
    CHECK_NEAR(a.health(other), 100.0 - 80.0 * 0.25, 1e-9);
}

// Check that salt pays the actor behind a shot a seed or a pet and never a stray.
// Time O(T), space O(S) (including applyDamage()).
TEST(salt_pays_the_actor_behind_a_shot_a_seed_or_a_pet_and_never_a_stray) {
    Arena a;
    const Entity player = a.player({0, 0});
    const Entity mob = a.mob({500, 0}, 100.0);

    const Entity shot = spawnShot(a, {10, 0}, {0, 0}, 20.0, 500.0, mob, NULL_ENTITY);
    a.world.add<Health>(shot, Health{3.0, 3.0, 0.0, 0.0});
    CHECK(CombatSystem::reflectionTarget(a.world, shot) == mob);

    const Entity seed = a.world.create();
    a.world.add<MobRingPetal>(seed, MobRingPetal{mob, 0, 0.0});
    CHECK(CombatSystem::reflectionTarget(a.world, seed) == mob);

    // A pet's bite is its owner's doing -- gardn's pets carry their flower as
    // base_entity -- so a duellist's salt answers the duellist.
    const Entity rival = a.player({300, 0});
    const Entity pet = a.mob({200, 0}, 50.0);
    a.world.add<Pet>(pet, Pet{rival});
    CHECK(CombatSystem::reflectionTarget(a.world, pet) == rival);

    CHECK(CombatSystem::reflectionTarget(a.world, NULL_ENTITY) == NULL_ENTITY);
    // A shot that outlived its mob has nobody behind it to pay back.
    a.world.destroy(mob);
    CHECK(CombatSystem::reflectionTarget(a.world, shot) == NULL_ENTITY);

    wearSalt(a, player);
    a.combat.applyDamage(a.world, player, shot, 20.0, 1000.0);
    CHECK_NEAR(a.health(player), 80.0, 1e-9);
    CHECK_NEAR(a.health(shot), 3.0, 1e-9);
}

// Check that salt repays three times over per tier the attacker is below it.
// Time O(T), space O(S) (including applyDamage()).
TEST(salt_repays_three_times_over_per_tier_the_attacker_is_below_it) {
    Arena a;
    const Entity player = a.player({0, 0});
    wearSalt(a, player, 1.0, Rarity::Rare);

    // All of it from its own tier, x3 per tier below, a third per tier above.
    const struct { Rarity tier; double repaid; } kLadder[] = {
        {Rarity::Common, 90.0},
        {Rarity::Uncommon, 30.0},
        {Rarity::Rare, 10.0},
        {Rarity::Epic, 10.0 / 3.0},
        {Rarity::Legendary, 10.0 / 9.0},
    };
    double now = 1000.0;
    for (const auto& step : kLadder) {
        const Entity mob = mobOfTier(a, {100, 0}, step.tier);
        a.combat.applyDamage(a.world, player, mob, 10.0, now);
        CHECK_NEAR(1e6 - a.health(mob), step.repaid, 1e-6);
        now += 100.0;
    }

    // A shot is measured by the tier it was fired at, which is its mob's.
    const Entity shooter = mobOfTier(a, {500, 0}, Rarity::Uncommon);
    const Entity shot = spawnShot(a, {10, 0}, {0, 0}, 10.0, 500.0, shooter, NULL_ENTITY);
    a.world.get<Projectile>(shot).rarity = Rarity::Uncommon;
    a.combat.applyDamage(a.world, player, shot, 10.0, now);
    CHECK_NEAR(1e6 - a.health(shooter), 30.0, 1e-6);
}

// Check that a duellists salt measures the petal that hit it and pays its flower.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_duellists_salt_measures_the_petal_that_hit_it_and_pays_its_flower) {
    Arena a;
    const Entity player = a.player({0, 0});
    const Entity rival = a.player({100, 0});
    a.world.get<Faction>(player).friendlyFireEnabled = true;
    a.world.get<Faction>(rival).friendlyFireEnabled = true;
    wearSalt(a, player, 1.0, Rarity::Rare);

    const Entity petal = a.world.create();
    a.world.add<PetalTag>(petal);
    PetalInstance instance;
    instance.owner = rival;
    instance.rarity = Rarity::Epic;
    a.world.add<PetalInstance>(petal, instance);

    // An epic petal is a tier above a rare salt: a third of the 30 it took.
    a.combat.applyDamage(a.world, player, petal, 30.0, 1000.0);
    CHECK_NEAR(a.health(player), 70.0, 1e-9);
    CHECK_NEAR(a.health(rival), 90.0, 1e-9);
}

// Check that two salted duellists do not bounce one blow between them.
// Time O(T), space O(S) (including applyDamage()).
TEST(two_salted_duellists_do_not_bounce_one_blow_between_them) {
    Arena a;
    const Entity first = a.player({0, 0});
    const Entity second = a.player({100, 0});
    a.world.get<Faction>(first).friendlyFireEnabled = true;
    a.world.get<Faction>(second).friendlyFireEnabled = true;
    wearSalt(a, first);
    wearSalt(a, second);

    a.combat.applyDamage(a.world, first, second, 20.0, 1000.0);
    CHECK_NEAR(a.health(first), 80.0, 1e-9);
    CHECK_NEAR(a.health(second), 95.0, 1e-9);
}

// Check that a mob leaning on a salted flower pays for every bite.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_leaning_on_a_salted_flower_pays_for_every_bite) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 500.0});
    wearSalt(a, player);

    a.step(0.0);
    CHECK_NEAR(a.health(player), 90.0, 1e-9);
    CHECK_NEAR(a.health(mob), 97.5, 1e-9);

    // The same cadence the flower's post-hit window sets: every other contact
    // bite lands -- seven more in the half second -- and a quarter of each
    // comes back.
    for (int tick = 1; tick <= 10; ++tick) a.step(tick * net::kTickMillis);
    CHECK_NEAR(a.health(player), 20.0, 1e-9);
    CHECK_NEAR(a.health(mob), 100.0 - 80.0 * 0.25, 1e-9);
}

// Check that a petal never hits its own flower.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_never_hits_its_own_flower) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    equipPetal(a, player, f.sting, Rarity::Common, {1000, 1000});   // sitting on top of it

    for (int tick = 0; tick < 20; ++tick) a.step(tick * net::kTickMillis, f.registry);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
}

// Check that a split flowers ring pays nothing for touching its other half.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_split_flowers_ring_pays_nothing_for_touching_its_other_half) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    // One connection, two bodies -- what the splitter makes of a flower --
    // both in the PVP ring, where any two flowers' petals may swing at each
    // other. The swing at your own other half is refused, and it must cost the
    // petal nothing either: it used to be charged its point all the same, so
    // a duellist's ring wore itself down on the half it had parked.
    Arena a;
    const Entity steered = a.player({1000, 1000});
    const Entity parked = a.player({1040, 1000});
    for (const Entity half : {steered, parked}) {
        a.world.get<Faction>(half).friendlyFireEnabled = true;
        PlayerAccount account;
        account.connection = 7;
        a.world.add<PlayerAccount>(half, account);
    }
    const Entity petal = equipPetal(a, steered, f.plain, Rarity::Common, {1025, 1000});
    a.world.add<Health>(petal, Health{5.0, 5.0, 0.0, 0.0});

    for (int tick = 0; tick < 20; ++tick) a.step(tick * net::kTickMillis, f.registry);
    CHECK_NEAR(a.health(parked), 100.0, 1e-9);
    CHECK_NEAR(a.health(petal), 5.0, 1e-9);

    // On two connections the very same touch is a duel, and the petal pays.
    a.world.get<PlayerAccount>(parked).connection = 8;
    a.step(20 * net::kTickMillis, f.registry);
    CHECK(a.health(parked) < 100.0);
    CHECK_NEAR(a.health(petal), 5.0 - kPvpPetalSelfDamage, 1e-9);
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

// Check that a poison tick narrates itself as poison and a direct hit as a hit.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_poison_tick_narrates_itself_as_poison_and_a_direct_hit_as_a_hit) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    a.world.add<NetId>(player, NetId{8});
    // Far from everything else, so the only thing happening to it is poison.
    const Entity poisoned = a.mob({1000, 5000}, 500.0);
    a.world.add<NetId>(poisoned, NetId{7});

    const Entity attacker = a.mob({1010, 1000}, 100.0);
    a.world.add<ContactDamage>(attacker, ContactDamage{5.0, 500.0});
    a.world.add<NetId>(attacker, NetId{9});

    a.combat.applyPoison(a.world, poisoned, player, 10.0, 2000.0, 0.0);
    a.events.clear();
    a.step(0.0);

    CHECK(a.health(poisoned) < 500.0);
    CHECK_NEAR(a.health(player), 95.0, 1e-9);

    std::size_t damageEvents = 0;
    std::size_t poisonEvents = 0;
    std::uint32_t reported = 0;
    double amount = 0;
    for (const WireEvent& event : a.events.events()) {
        if (event.kind != net::EventKind::Damage) continue;
        ++damageEvents;
        if ((event.flag & net::DamagePoison) != 0) {
            ++poisonEvents;
            CHECK_EQ(event.netId, std::uint32_t(7));
            CHECK_NEAR(event.amount, 10.0 * net::kTickSeconds, 1e-9);
            continue;
        }
        reported = event.netId;
        amount = event.amount;
    }
    // Both are narrated. A poison tick reaches the reference's client on the
    // same batched enemiesDamaged channel a petal hit does -- flagged
    // `poisonOnly`, which is what lets the client colour it purple and offset
    // it away from the hit that landed in the same tick.
    CHECK_EQ(damageEvents, std::size_t(2));
    CHECK_EQ(poisonEvents, std::size_t(1));
    CHECK_EQ(reported, std::uint32_t(8));
    CHECK_NEAR(amount, 5.0, 1e-9);
}

// Check that the hit cooldown list is pruned rather than growing without bound.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_hit_cooldown_list_is_pruned_rather_than_growing_without_bound) {
    Arena a;
    const Entity attacker = a.mob({1000, 1000}, 1000.0);
    a.world.add<ContactDamage>(attacker, ContactDamage{1.0, 100.0});
    HitCooldowns cooldowns;
    for (int i = 0; i < 64; ++i) {
        cooldowns.arm(makeEntity(static_cast<std::uint32_t>(1000 + i), 1), 50.0);
    }
    a.world.add<HitCooldowns>(attacker, std::move(cooldowns));

    for (int tick = 0; tick <= kCooldownPruneTicks; ++tick) {
        a.step(tick * net::kTickMillis);
    }
    // Every entry expired long before the sweep; none of them survive it.
    CHECK_EQ(a.world.get<HitCooldowns>(attacker).entries.size(), std::size_t(0));
}

// ---------------------------------------------------------------------------
// Armour, and the bur that strips it
// ---------------------------------------------------------------------------

// Check that armor blunts physical hits but not electro or periodic damage.
// Time O(T), space O(S) (including applyDamage()).
TEST(armor_blunts_physical_hits_but_not_electro_or_periodic_damage) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0, 60.0);
    a.world.add<Armor>(mob, Armor{4.0});

    a.combat.applyDamage(a.world, mob, player, 10.0, 1000.0);
    CHECK_NEAR(a.health(mob), 94.0, 1e-9);
    // A player's lightning still counts as a hit, but an Electro petal's
    // (petals.json `element`) bypasses armor.
    a.combat.applyDamage(a.world, mob, player, 10.0, 1100.0, DamageKind::Lightning,
                         ElementalHit{ElementalDamage::Electro});
    CHECK_NEAR(a.health(mob), 84.0, 1e-9);
    // Lightning from a petal with no element is blunted like any hit: the
    // element comes from the data, never from the kind of damage.
    a.combat.applyDamage(a.world, mob, player, 10.0, 1150.0, DamageKind::Lightning);
    CHECK_NEAR(a.health(mob), 78.0, 1e-9);

    // A drip is not a hit. Armour that taxed each poison tick would be
    // immunity, since a tick is a thirtieth of a second's worth.
    a.combat.applyDamage(a.world, mob, player, 10.0, 1200.0, DamageKind::Poison);
    CHECK_NEAR(a.health(mob), 68.0, 1e-9);
    a.combat.applyDamage(a.world, mob, player, 10.0, 1300.0, DamageKind::Periodic);
    CHECK_NEAR(a.health(mob), 58.0, 1e-9);
}

// Check that armor heavier than the swing absorbs it without locking the mob.
// Time O(T), space O(S) (including applyDamage()).
TEST(armor_heavier_than_the_swing_absorbs_it_without_locking_the_mob) {
    Arena a;
    const Entity one = a.player({1000, 1000});
    const Entity two = a.player({1000, 1040});
    const Entity mob = a.mob({1000, 1000}, 100.0, 60.0);
    a.world.add<Armor>(mob, Armor{50.0});

    // Absorbed whole -- and NOT refused: the swing landed, it simply took
    // nothing off, which is what keeps a bur's strip and a petal's poison
    // working against something they cannot damage.
    const DamageResult soft = a.combat.applyDamage(a.world, mob, one, 20.0, 1000.0);
    CHECK(!soft.refused);
    CHECK_NEAR(soft.applied, 0.0, 1e-12);
    CHECK_NEAR(a.health(mob), 100.0, 1e-9);
    // No post-hit window: a mob's is shared by everyone attacking it, so the
    // weakest petal in a ring must not be able to shield it from the rest.
    CHECK_NEAR(a.world.get<Health>(mob).hitCooldownUntilMillis, 0.0, 1e-12);

    const DamageResult hard = a.combat.applyDamage(a.world, mob, two, 80.0, 1000.0);
    CHECK_NEAR(hard.applied, 30.0, 1e-9);
    CHECK_NEAR(a.health(mob), 70.0, 1e-9);
}

// Check that negative effective armor adds to every hit.
// Time O(T), space O(S) (including applyDamage()).
TEST(negative_effective_armor_adds_to_every_hit) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0, 60.0);
    a.world.add<Armor>(mob, Armor{-5.0});

    a.combat.applyDamage(a.world, mob, player, 10.0, 1000.0);
    CHECK_NEAR(a.health(mob), 85.0, 1e-9);
}

// Check that no mob wears armor in the custom mode.
// Time O(T), space O(S) (including applyDamage()).
TEST(no_mob_wears_armor_in_the_custom_mode) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0, 60.0);
    a.world.add<Armor>(mob, Armor{4.0});
    a.world.get<Transform>(player).realm = kCustomRealm;
    a.world.get<Transform>(mob).realm = kCustomRealm;

    // The whole swing lands, armour or not.
    CHECK_NEAR(CombatSystem::effectiveArmor(a.world, mob, 1000.0), 0.0, 1e-12);
    a.combat.applyDamage(a.world, mob, player, 10.0, 1000.0);
    CHECK_NEAR(a.health(mob), 90.0, 1e-9);
    // A bur's strip still counts: past zero it is extra, as anywhere.
    a.combat.applyArmorShred(a.world, mob, 3.0, 1100.0);
    CHECK_NEAR(CombatSystem::effectiveArmor(a.world, mob, 1100.0), -3.0, 1e-9);

    // The same mob anywhere else wears what it carries.
    a.world.get<Transform>(mob).realm = Realm::Overworld;
    CHECK_NEAR(CombatSystem::effectiveArmor(a.world, mob, 1100.0), 1.0, 1e-9);
}

// Check that an armor strip takes the deepest and grows back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_armor_strip_takes_the_deepest_and_grows_back) {
    Arena a;
    a.player({1000, 1000});   // the fight's other half; nothing below reads it
    const Entity mob = a.mob({1000, 1000}, 1000.0, 60.0);
    a.world.add<Armor>(mob, Armor{10.0});

    a.combat.applyArmorShred(a.world, mob, 4.0, 1000.0);
    CHECK_NEAR(CombatSystem::effectiveArmor(a.world, mob, 1000.0), 6.0, 1e-9);
    // Deeper wins.
    a.combat.applyArmorShred(a.world, mob, 25.0, 1100.0);
    CHECK_NEAR(CombatSystem::effectiveArmor(a.world, mob, 1100.0), -15.0, 1e-9);
    // Shallower does not dilute it, and does not shorten it either.
    a.combat.applyArmorShred(a.world, mob, 1.0, 1200.0);
    CHECK_NEAR(CombatSystem::effectiveArmor(a.world, mob, 1200.0), -15.0, 1e-9);

    // The deep strip was refreshed at 1100 and the shallow one at 1200, so the
    // window runs from the later of the two.
    CHECK_NEAR(CombatSystem::effectiveArmor(a.world, mob, 1200.0 + kArmorShredMillis - 1.0),
               -15.0, 1e-9);
    CHECK_NEAR(CombatSystem::effectiveArmor(a.world, mob, 1200.0 + kArmorShredMillis), 10.0, 1e-9);

    // And the lapsed number is cleared off the component rather than left
    // sitting there reading as a live debuff.
    a.step(1200.0 + kArmorShredMillis);
    CHECK_NEAR(a.world.get<Afflictions>(mob).armorShred, 0.0, 1e-12);
}

// Check that a flower has no armor to strip.
// Time O(1), space O(1).
TEST(a_flower_has_no_armor_to_strip) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    a.combat.applyArmorShred(a.world, player, 10.0, 1000.0);
    CHECK_NEAR(CombatSystem::effectiveArmor(a.world, player, 1000.0), 0.0, 1e-12);
}

// Check that a bur strips armor on contact even when armor ate its damage.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bur_strips_armor_on_contact_even_when_armor_ate_its_damage) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.burr == kInvalidIndex) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1040, 1000}, 500.0, 60.0);
    // Heavier than the bur's own 5 damage, so the first contact takes nothing
    // off the health bar -- and must still strip.
    a.world.add<Armor>(mob, Armor{9.0});
    equipPetal(a, player, f.burr, Rarity::Common, {1025, 1000});

    a.step(0.0, f.registry);
    CHECK_NEAR(a.health(mob), 500.0, 1e-9);
    CHECK_NEAR(a.world.get<Afflictions>(mob).armorShred, 1.5, 1e-9);
    CHECK_NEAR(CombatSystem::effectiveArmor(a.world, mob, 0.0), 7.5, 1e-9);

    // Once stripped below the swing, the same petal starts landing.
    a.world.get<Armor>(mob).amount = 1.0;
    a.step(net::kTickMillis, f.registry);
    CHECK_NEAR(a.health(mob), 500.0 - kPetalContactExchanges * (5.0 - (1.0 - 1.5)), 1e-9);
}

// Check that a burs strip rides the plain three times ladder.
// Time O(T), space O(S) (including fixture()).
TEST(a_burs_strip_rides_the_plain_three_times_ladder) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.burr == kInvalidIndex) return;

    // The figures the design states, tier by tier.
    static const double kExpected[kLadderRarityCount] = {
        1.5, 4.5, 13.5, 40.5, 121.5, 364.5, 1093.5, 3280.5, 9841.5, 29524.5,
    };
    for (int t = 0; t < kLadderRarityCount; ++t) {
        const PetalStats s = f.registry.petalStats(f.burr, clampRarity(t));
        CHECK_NEAR(s.armorReduction, kExpected[t], kExpected[t] * 1e-9);
    }
}

// Check that mob armor triples per tier and flattens above ultra.
// Time O(T), space O(S) (including fixture()).
TEST(mob_armor_triples_per_tier_and_flattens_above_ultra) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.grunt == kInvalidIndex) return;

    // `grunt` states no armour, so it wears the default 1 at common.
    static const double kExpected[kLadderRarityCount] = {
        1.0, 3.0, 9.0, 27.0, 81.0, 243.0, 729.0, 729.0, 729.0, 729.0,
    };
    for (int t = 0; t < kLadderRarityCount; ++t) {
        CHECK_NEAR(f.registry.mobStats(f.grunt, clampRarity(t)).armor, kExpected[t], 1e-9);
    }
}

// ---------------------------------------------------------------------------
// Root's stacking armour
// ---------------------------------------------------------------------------

// Check that a root stack blunts a direct hit and is spent doing it.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_root_stack_blunts_a_direct_hit_and_is_spent_doing_it) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<ArmorStackState>(player, ArmorStackState{2, 12.0, 0.0});

    a.combat.applyDamage(a.world, player, mob, 20.0, 1000.0);
    CHECK_NEAR(a.health(player), 92.0, 1e-9);
    CHECK_EQ(a.world.get<ArmorStackState>(player).stacks, 1);

    // One stack per hit, not one per point of damage: the second blow is
    // blunted by the same twelve and takes the bank to nothing.
    a.combat.applyDamage(a.world, player, mob, 20.0, 1100.0);
    CHECK_NEAR(a.health(player), 84.0, 1e-9);
    CHECK_EQ(a.world.get<ArmorStackState>(player).stacks, 0);

    // Out of stacks, the third lands whole. That is the petal: a bank, not a
    // standing reduction.
    a.combat.applyDamage(a.world, player, mob, 20.0, 1200.0);
    CHECK_NEAR(a.health(player), 64.0, 1e-9);
}

// Check that a root stack is spent even when it swallows the blow whole.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_root_stack_is_spent_even_when_it_swallows_the_blow_whole) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<ArmorStackState>(player, ArmorStackState{1, 50.0, 0.0});

    // Absorbed entirely -- and the stack goes with it. A stack that survived
    // the hits it stopped would make ten of them permanent immunity to
    // anything below the per-stack figure.
    a.combat.applyDamage(a.world, player, mob, 30.0, 1000.0);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    CHECK_EQ(a.world.get<ArmorStackState>(player).stacks, 0);
    // The flower still gets the post-hit window a shielded blow grants, which
    // is what stops one mob in contact draining the whole bank in a tick.
    CHECK(a.world.get<Health>(player).hitCooldownUntilMillis > 1000.0);
}

// Check that a drip neither spends a root stack nor is blunted by one.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_drip_neither_spends_a_root_stack_nor_is_blunted_by_one) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<ArmorStackState>(player, ArmorStackState{3, 12.0, 0.0});

    // A poison tick is a thirtieth of a second's worth of damage; subtracting
    // twelve from each of them would be immunity, and spending a stack on
    // each would empty a full bank in a third of a second.
    a.combat.applyDamage(a.world, player, mob, 5.0, 1000.0, DamageKind::Poison);
    a.combat.applyDamage(a.world, player, mob, 5.0, 1100.0, DamageKind::Periodic);
    CHECK_NEAR(a.health(player), 90.0, 1e-9);
    CHECK_EQ(a.world.get<ArmorStackState>(player).stacks, 3);

    // A strike is a landed hit in every other respect, so it spends one.
    a.combat.applyDamage(a.world, player, mob, 20.0, 1200.0, DamageKind::Lightning);
    CHECK_NEAR(a.health(player), 82.0, 1e-9);
    CHECK_EQ(a.world.get<ArmorStackState>(player).stacks, 2);
}

// Check that a mob never spends a root stack.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_mob_never_spends_a_root_stack) {
    // The component is a flower's. A mob carrying one -- which nothing puts
    // there -- must not get a second armour system behind Armor.
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<ArmorStackState>(mob, ArmorStackState{5, 40.0, 0.0});

    a.combat.applyDamage(a.world, mob, player, 20.0, 1000.0);
    CHECK_NEAR(a.health(mob), 80.0, 1e-9);
    CHECK_EQ(a.world.get<ArmorStackState>(mob).stacks, 5);
}

// Check that root armour lands ahead of a shell shield and a sponge.
// Time O(T), space O(S) (including applyDamage()).
TEST(root_armour_lands_ahead_of_a_shell_shield_and_a_sponge) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<ArmorStackState>(player, ArmorStackState{1, 12.0, 0.0});
    a.world.add<ShieldState>(player, ShieldState{5.0});
    PlayerModifiers modifiers;
    modifiers.spongeDamageDurationMillis = 1000.0;
    modifiers.hasSponge = true;
    a.world.add<PlayerModifiers>(player, modifiers);

    // 30 - 12 (stack) - 5 (shield) = 13, and what is left is what the sponge
    // takes on to pay back rather than damage landing now.
    a.combat.applyDamage(a.world, player, mob, 30.0, 1000.0);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    const SpongeDamageState& stored = a.world.get<SpongeDamageState>(player);
    CHECK_EQ(stored.effects.size(), std::size_t(1));
    if (!stored.effects.empty()) CHECK_NEAR(stored.effects[0].remainingDamage, 13.0, 1e-9);
}

// Check that a root stack stated as zero blunts nothing.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_root_stack_stated_as_zero_blunts_nothing) {
    // perStack is republished from the loadout every tick, so a zero here is
    // a flower whose root has just come off with the tick's write still to
    // come. It must not eat a stack for nothing.
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<ArmorStackState>(player, ArmorStackState{4, 0.0, 0.0});

    a.combat.applyDamage(a.world, player, mob, 20.0, 1000.0);
    CHECK_NEAR(a.health(player), 80.0, 1e-9);
    CHECK_EQ(a.world.get<ArmorStackState>(player).stacks, 4);
}

// Check that a roots stack rides the plain three times ladder.
// Time O(T), space O(S) (including fixture()).
TEST(a_roots_stack_rides_the_plain_three_times_ladder) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.taproot == kInvalidIndex) return;

    // Matched to mob damage, which is the same 3x ladder all the way up: what
    // a stack absorbs has to keep pace with what a mob of the tier hits for,
    // or root is immunity at one end and dead weight at the other.
    static const double kExpected[kLadderRarityCount] = {
        12.0, 36.0, 108.0, 324.0, 972.0, 2916.0, 8748.0, 26244.0, 78732.0, 236196.0,
    };
    for (int t = 0; t < kLadderRarityCount; ++t) {
        const PetalStats s = f.registry.petalStats(f.taproot, clampRarity(t));
        CHECK_NEAR(s.armorPerStack, kExpected[t], kExpected[t] * 1e-9);
    }
    // And a petal that states none has none, which is what keeps the counter
    // off every other tile on the bar.
    CHECK_NEAR(f.registry.petalStats(f.burr, Rarity::Common).armorPerStack, 0.0, 1e-12);
}

// ---------------------------------------------------------------------------
// Dandelion: the healing lockout
// ---------------------------------------------------------------------------

// Check that a dandelions lockout is flat across the rarity ladder.
// Time O(T), space O(S) (including fixture()).
TEST(a_dandelions_lockout_is_flat_across_the_rarity_ladder) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.dandy == kInvalidIndex) return;

    // gardn's `dandy_ticks` is 10 * SIM_RATE whatever tier the petal is, so an
    // apex dandelion locks healing for exactly as long as a common one. The
    // damage beside it still climbs, which is what keeps this an assertion
    // about the lockout rather than about the loader doing nothing at all.
    for (int t = 0; t < kRarityCount; ++t) {
        const PetalStats s = f.registry.petalStats(f.dandy, clampRarity(t));
        CHECK_NEAR(s.noHealDurationMillis, t == rarityIndex(Rarity::Admin) ? 100000.0 : 10000.0, 1e-9);
    }
    CHECK(f.registry.petalStats(f.dandy, Rarity::Mythic).damage >
          f.registry.petalStats(f.dandy, Rarity::Common).damage);
    // And a petal that states none has none: the rider must not reach every
    // other petal in the game.
    CHECK_NEAR(f.registry.petalStats(f.plain, Rarity::Common).noHealDurationMillis, 0.0, 1e-12);
}

// Check that a dandelion hit locks healing on what it touches.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dandelion_hit_locks_healing_on_what_it_touches) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.dandy == kInvalidIndex) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1030, 1000}, 200.0, 60.0);
    equipPetal(a, player, f.dandy, Rarity::Common, {1015, 1000});

    CHECK(!CombatSystem::healingBlocked(a.world, mob, 1000.0));
    a.step(1000.0, f.registry);
    CHECK(CombatSystem::healingBlocked(a.world, mob, 1000.0));
    // Ten seconds, from the hit.
    CHECK(CombatSystem::healingBlocked(a.world, mob, 10999.0));
    CHECK(!CombatSystem::healingBlocked(a.world, mob, 11001.0));
}

// ---------------------------------------------------------------------------
// Privet: extra poison, spent on the hit
// ---------------------------------------------------------------------------

// Check that extra poison deals the wearers own live poison at once and never poisons.
// Time O(stacks + T), space O(S) (including applyPoison() and applyExtraPoison()).
TEST(extra_poison_deals_the_wearers_own_live_poison_at_once_and_never_poisons) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity other = a.player({2000, 1000});
    const Entity mob = a.mob({1000, 1000}, 1000.0);

    a.combat.applyPoison(a.world, mob, player, 5.0, 1000.0, 0.0);
    a.combat.applyPoison(a.world, mob, other, 3.0, 2000.0, 0.0);
    a.combat.applyExtraPoison(a.world, mob, player, 200.0, 500.0);
    // 0.2 s of the wearer's own stack, 5 x 0.2, landed now. The other
    // flower's poison is theirs: a privet that dripped it too credited them
    // with the privet's work, and a target dummy read it as their DPS.
    CHECK_NEAR(a.health(mob), 1000.0 - 1.0, 1e-9);
    // ...and neither poison runs any longer for it.
    const Afflictions& afflictions = a.world.get<Afflictions>(mob);
    CHECK_EQ(afflictions.poisonStacks.size(), std::size_t{2});
    for (const PoisonStack& stack : afflictions.poisonStacks) {
        CHECK_NEAR(stack.untilMillis, stack.source == player ? 1000.0 : 2000.0, 1e-9);
    }
    // Each hit pays again: privets stack.
    a.combat.applyExtraPoison(a.world, mob, player, 200.0, 600.0);
    CHECK_NEAR(a.health(mob), 1000.0 - 2.0, 1e-9);

    // A lapsed stack pays nothing, though somebody else's is still live.
    a.combat.applyExtraPoison(a.world, mob, player, 200.0, 1500.0);
    CHECK_NEAR(a.health(mob), 1000.0 - 2.0, 1e-9);
    // The other flower's privet pays its own.
    a.combat.applyExtraPoison(a.world, mob, other, 200.0, 1500.0);
    CHECK_NEAR(a.health(mob), 1000.0 - 2.0 - 0.6, 1e-9);

    // A victim nobody poisoned gains nothing, not even an Afflictions row.
    const Entity clean = a.mob({1200, 1000}, 100.0);
    a.combat.applyExtraPoison(a.world, clean, player, 200.0, 500.0);
    CHECK(!a.world.has<Afflictions>(clean));
    CHECK_NEAR(a.health(clean), 100.0, 1e-9);

    // A flower's single bite pays only while it is live, lasts no longer, and
    // only to a privet of whoever bit it.
    const Entity flower = a.player({3000, 1000});
    a.combat.applyPoison(a.world, flower, mob, 4.0, 1000.0, 0.0);
    a.combat.applyExtraPoison(a.world, flower, player, 200.0, 500.0);
    CHECK_NEAR(a.health(flower), 100.0, 1e-9);
    a.combat.applyExtraPoison(a.world, flower, mob, 200.0, 500.0);
    CHECK_NEAR(a.health(flower), 100.0 - 0.8, 1e-9);
    CHECK_NEAR(a.world.get<Afflictions>(flower).poisonUntilMillis, 1000.0, 1e-9);
    a.combat.applyExtraPoison(a.world, flower, mob, 200.0, 5000.0);
    CHECK_NEAR(a.health(flower), 100.0 - 0.8, 1e-9);
}

// Check that an underground flower and its petals neither take nor deal damage.
// Time O(setup + ticks * tickCost), space O(state).
TEST(extra_poison_pays_on_every_stack_the_wearers_petals_laid) {
    // Poison is one stack per petal, so a privet's hit pays 0.2 s of all of
    // its wearer's -- and still none of another flower's.
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity other = a.player({2000, 1000});
    const Entity mob = a.mob({1000, 1000}, 1000.0);
    const auto petalOf = [&](Entity owner) {
        const Entity petal = a.world.create();
        a.world.add<PetalInstance>(petal, PetalInstance{});
        a.world.get<PetalInstance>(petal).owner = owner;
        return petal;
    };
    a.combat.applyPoison(a.world, mob, petalOf(player), 5.0, 1000.0, 0.0);
    a.combat.applyPoison(a.world, mob, petalOf(player), 10.0, 1000.0, 0.0);
    a.combat.applyPoison(a.world, mob, petalOf(other), 50.0, 1000.0, 0.0);
    a.combat.applyExtraPoison(a.world, mob, petalOf(player), 200.0, 500.0);
    CHECK_NEAR(a.health(mob), 1000.0 - (5.0 + 10.0) * 0.2, 1e-9);
}

TEST(an_underground_flower_and_its_petals_neither_take_nor_deal_damage) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    Arena a;
    const Entity player = a.player({1000, 1000});
    a.world.ensure<Afflictions>(player);
    const Entity mob = a.mob({1000, 1000}, 200.0);
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 0.0});
    const Entity petal = equipPetal(a, player, f.plain, Rarity::Common, {1015, 1000});
    CHECK(CombatSystem::canDamage(a.world, mob, player));
    CHECK(CombatSystem::canDamage(a.world, petal, mob));

    a.world.get<Afflictions>(player).burrowed = true;
    CHECK(CombatSystem::burrowed(a.world, player));
    CHECK(!CombatSystem::canDamage(a.world, mob, player));
    CHECK(!CombatSystem::canDamage(a.world, petal, mob));
    CHECK(!CombatSystem::canDamage(a.world, mob, petal));

    // Standing in the mob, a tick of contact costs either side nothing.
    const double flowerBefore = a.health(player);
    const double mobBefore = a.health(mob);
    a.step(1000.0, f.registry);
    CHECK_NEAR(a.health(player), flowerBefore, 1e-9);
    CHECK_NEAR(a.health(mob), mobBefore, 1e-9);

    // Back up, the same contact bites.
    a.world.get<Afflictions>(player).burrowed = false;
    CHECK(CombatSystem::canDamage(a.world, mob, player));
    a.step(2000.0, f.registry);
    CHECK(a.health(player) < flowerBefore);
}

// Check that a newly corrupted flower cannot damage other players but they can damage it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_newly_corrupted_flower_cannot_damage_other_players_but_they_can_damage_it) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity rival = a.player({1030, 1000});
    const Entity mob = a.mob({1000, 1200}, 200.0);
    const Entity petal = equipPetal(a, player, f.plain, Rarity::Common, {1025, 1000});
    const Entity theirs = equipPetal(a, rival, f.plain, Rarity::Common, {5000, 5000});
    a.world.add<Health>(petal, Health{50.0, 50.0, 0.0, 0.0});
    a.world.add<PlayerVisuals>(player);
    CHECK(!CombatSystem::canDamage(a.world, petal, rival));

    PetalSystem::corruptFlower(a.world, player, 0.0);
    CHECK(a.world.get<PlayerVisuals>(player).corrupted);
    CHECK(!CombatSystem::canDamage(a.world, player, rival));
    CHECK(!CombatSystem::canDamage(a.world, petal, rival));
    CHECK(!CombatSystem::canDamage(a.world, petal, theirs));
    // One way only, and only players: it can be fought, and it still farms.
    CHECK(CombatSystem::canDamage(a.world, rival, player));
    CHECK(CombatSystem::canDamage(a.world, theirs, player));
    CHECK(CombatSystem::canDamage(a.world, petal, mob));
    CHECK(CombatSystem::canDamage(a.world, mob, player));
    // In a PvP region too.
    a.world.get<Faction>(player).friendlyFireEnabled = true;
    a.world.get<Faction>(rival).friendlyFireEnabled = true;
    CHECK(!CombatSystem::canDamage(a.world, petal, rival));

    // The swing costs the petal nothing while it can land nothing.
    const double petalBefore = a.health(petal);
    a.step(1000.0, f.registry);
    CHECK_NEAR(a.health(rival), 100.0, 1e-9);
    CHECK_NEAR(a.health(petal), petalBefore, 1e-9);

    a.world.get<Faction>(player).friendlyFireEnabled = false;
    a.world.get<Faction>(rival).friendlyFireEnabled = false;
    a.world.get<PlayerVisuals>(player).corruptionHarmless = false;
    CHECK(CombatSystem::canDamage(a.world, petal, rival));
    a.step(2000.0, f.registry);
    CHECK(a.health(rival) < 100.0);
}

// Check that a privet hit deals the victims poison and spends the petal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_privet_hit_deals_the_victims_poison_and_spends_the_petal) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.privet == kInvalidIndex) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1030, 1000}, 200.0, 60.0);
    // A mob with no bite at all: the recoil alone would never break it.
    a.world.add<ContactDamage>(mob, ContactDamage{0.0, 0.0});
    a.combat.applyPoison(a.world, mob, player, 10.0, 3000.0, 900.0);
    const double health = f.registry.petalStats(f.privet, Rarity::Common).health;
    const Entity petal = equipPetal(a, player, f.privet, Rarity::Common, {1015, 1000});
    a.world.add<Health>(petal, Health{health, health, 0.0, 0.0});

    const double before = a.health(mob);
    a.step(1000.0, f.registry);
    const PetalStats stats = f.registry.petalStats(f.privet, Rarity::Common);
    // The poison runs exactly as long as it did; the hit paid its extra
    // poison as damage, on top of a tick's worth at most.
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonUntilMillis, 3900.0, 1e-9);
    CHECK(before - a.health(mob) >= 10.0 * stats.extraPoisonMillis / 1000.0 - 1e-9);
    // The landing is the whole of its life, whatever pool it had.
    CHECK(a.world.has<Dead>(petal) || a.health(petal) <= 0.0);
}

// Check that a privets extra poison climbs by tier its pool is flat and its reload climbs.
// Time O(T), space O(S) (including fixture()).
TEST(a_privets_extra_poison_and_pool_are_flat_and_only_its_reload_climbs) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.privet == kInvalidIndex) return;

    const PetalConfig& config = f.registry.petal(f.privet);
    for (int t = 0; t < kLadderRarityCount; ++t) {
        const PetalStats s = f.registry.petalStats(f.privet, clampRarity(t));
        CHECK_NEAR(s.extraPoisonMillis, config.extraPoisonMillis, 1e-9);
        CHECK_NEAR(s.health, config.health, 1e-9);
        CHECK_NEAR(s.reloadMillis, config.cooldownMillis * std::pow(0.7, std::min(t, 8)), 1e-6);
    }
    // Small steps through super, then the big ones.
    // Look up the entry at these coordinates.
    // Callback time O(1), space O(1).
    // A petal that states none has none.
    CHECK_NEAR(f.registry.petalStats(f.plain, Rarity::Common).extraPoisonMillis, 0.0, 1e-12);
}

// Check that a locked mob refuses the glitch petals negative damage heal.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_locked_mob_refuses_the_glitch_petals_negative_damage_heal) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.combat.applyDamage(a.world, mob, player, 40.0, 1000.0);
    CHECK_NEAR(a.health(mob), 60.0, 1e-9);

    // Negative damage is the one heal that arrives down the damage path.
    a.combat.applyDamage(a.world, mob, player, -10.0, 1100.0);
    CHECK_NEAR(a.health(mob), 70.0, 1e-9);

    // Refused as a HEAL, but not refused as a swing: the petal that delivered
    // it still made contact, and still pays for that contact.
    a.combat.applyNoHeal(a.world, mob, 10000.0, 1200.0);
    const DamageResult locked = a.combat.applyDamage(a.world, mob, player, -10.0, 1300.0);
    CHECK(!locked.refused);
    CHECK_NEAR(locked.applied, 0.0, 1e-12);
    CHECK_NEAR(a.health(mob), 70.0, 1e-9);

    // And it comes back once the lockout lapses.
    a.combat.applyDamage(a.world, mob, player, -10.0, 11300.0);
    CHECK_NEAR(a.health(mob), 80.0, 1e-9);
}

// Check that the longest lockout wins and never comes closer.
// Time O(1), space O(1).
TEST(the_longest_lockout_wins_and_never_comes_closer) {
    Arena a;
    const Entity mob = a.mob({1000, 1000}, 100.0);

    a.combat.applyNoHeal(a.world, mob, 10000.0, 1000.0);
    CHECK_NEAR(a.world.get<Afflictions>(mob).noHealUntilMillis, 11000.0, 1e-9);

    // A second, shorter dandelion cannot cut the live one short -- the rule
    // the slow and the armour strip already run on.
    a.combat.applyNoHeal(a.world, mob, 1000.0, 1500.0);
    CHECK_NEAR(a.world.get<Afflictions>(mob).noHealUntilMillis, 11000.0, 1e-9);

    // A later hit that WOULD outlast it extends it.
    a.combat.applyNoHeal(a.world, mob, 10000.0, 5000.0);
    CHECK_NEAR(a.world.get<Afflictions>(mob).noHealUntilMillis, 15000.0, 1e-9);

    // Nothing at all for a duration of zero, which is every other petal.
    const Entity other = a.mob({1200, 1000}, 100.0);
    a.combat.applyNoHeal(a.world, other, 0.0, 1000.0);
    CHECK(!CombatSystem::healingBlocked(a.world, other, 1000.0));
}

// Check that a dandelion seed carries the lockout to what it lands on.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dandelion_seed_carries_the_lockout_to_what_it_lands_on) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.dandy == kInvalidIndex) return;

    // What a dandelion MOB throws: an ordinary projectile whose ammunition is
    // the dandelion petal. Nothing about the lockout is stamped on the shot --
    // combat resolves it from the petal index and the tier, which is the whole
    // reason the mob's seeds behave like the petal they are made of.
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({500, 1000}, 100.0);
    const Entity shot = spawnShot(a, {990, 1000}, {1000, 0}, 5.0, 500.0, mob, mob);
    a.world.get<Projectile>(shot).petalConfigIndex = f.dandy;
    a.world.get<Projectile>(shot).rarity = Rarity::Common;
    a.world.add<Faction>(shot, Faction{Team::Hostiles, false});
    a.world.add<Health>(shot, Health{1.0, 1.0, 0.0, 0.0});
    a.world.add<HitCooldowns>(shot);

    CHECK(!CombatSystem::healingBlocked(a.world, player, 1000.0));
    a.step(1000.0, f.registry);
    CHECK(a.health(player) < 100.0);
    CHECK(CombatSystem::healingBlocked(a.world, player, 1000.0));
    CHECK(!CombatSystem::healingBlocked(a.world, player, 11001.0));
}

// Check that a summoning shot reports where it landed on a mob.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_summoning_shot_reports_where_it_landed_on_a_mob) {
    const Fixture& f = fixture();
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    const Entity shot = spawnDurableShot(a, {980, 1000}, {300, 0}, 10.0, 500.0, player, player, 5.0);
    Projectile& projectile = a.world.get<Projectile>(shot);
    projectile.petalConfigIndex = f.saucer;
    projectile.rarity = Rarity::Rare;
    projectile.slot = 2;

    a.step(1000.0, f.registry);
    CHECK(a.health(mob) < 100.0);
    const std::vector<ShotLanding>& landings = a.combat.shotLandings();
    CHECK_EQ(landings.size(), std::size_t(1));
    if (landings.size() != 1) return;
    CHECK_EQ(landings[0].owner, player);
    CHECK_EQ(static_cast<int>(landings[0].slot), 2);
    CHECK_EQ(landings[0].petalIndex, f.saucer);
    CHECK(landings[0].rarity == Rarity::Rare);
    CHECK_NEAR(landings[0].at.x, 980.0, 1e-9);
    CHECK_NEAR(landings[0].at.y, 1000.0, 1e-9);

    // Read per tick: the next one starts empty. The shot is taken away first,
    // since one with pool to spare lands on the same mob again.
    a.world.destroy(shot);
    a.step(1100.0, f.registry);
    CHECK(a.combat.shotLandings().empty());
}

// Check that only a summoning shot landing on a mob is reported.
// Time O(setup + ticks * tickCost), space O(state).
TEST(only_a_summoning_shot_landing_on_a_mob_is_reported) {
    const Fixture& f = fixture();
    Arena a;
    const Entity player = a.player({500, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    // An ordinary petal's shot on the same mob.
    const Entity plain = spawnDurableShot(a, {980, 1000}, {300, 0}, 10.0, 500.0, player, player, 5.0);
    a.world.get<Projectile>(plain).petalConfigIndex = f.plain;
    // A summoning shot from the other side, landing on a flower.
    const Entity target = a.player({2000, 1000});
    const Entity hostile =
        spawnDurableShot(a, {1980, 1000}, {300, 0}, 10.0, 500.0, mob, mob, 5.0, Team::Hostiles);
    a.world.get<Projectile>(hostile).petalConfigIndex = f.saucer;

    a.step(1000.0, f.registry);
    CHECK(a.health(mob) < 100.0);
    CHECK(a.health(target) < 100.0);
    CHECK(a.combat.shotLandings().empty());
}

// Check that a yin yang landing on a cpp turns it into a cminus.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_yin_yang_landing_on_a_cpp_turns_it_into_a_cminus) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;
    CHECK(f.yinYang != kInvalidIndex && f.cpp != kInvalidIndex && f.cMinus != kInvalidIndex);

    Arena a;
    const Entity player = a.player({1000, 1000});
    // Look up the mob.
    // Callback time O(1), space O(1).
    const auto mobOf = [&](Vec2 at, std::uint16_t type, double health) {
        const Entity e = a.mob(at, health);
        a.world.add<MobType>(e, MobType{type, Rarity::Rare});
        return e;
    };
    const Entity cpp = mobOf({1040, 1000}, f.cpp, 200.0);
    // Two on the one C++, which is still turned once.
    equipPetal(a, player, f.yinYang, Rarity::Common, {1025, 1000});
    equipPetal(a, player, f.yinYang, Rarity::Common, {1030, 1000});
    // A plain petal on another C++; a yin yang on a C--, which stays one.
    const Entity untouched = mobOf({3040, 1000}, f.cpp, 200.0);
    equipPetal(a, player, f.plain, Rarity::Common, {3025, 1000});
    const Entity cMinus = mobOf({5040, 1000}, f.cMinus, 200.0);
    equipPetal(a, player, f.yinYang, Rarity::Common, {5025, 1000});
    // A C++ the yin yang kills leaves a corpse, not a C--.
    const Entity dying = mobOf({7040, 1000}, f.cpp, 5.0);
    equipPetal(a, player, f.yinYang, Rarity::Common, {7025, 1000});

    a.step(1000.0, f.registry);
    CHECK(a.health(cpp) < 200.0);
    CHECK(a.health(untouched) < 200.0);
    CHECK(a.health(cMinus) < 200.0);
    CHECK(a.world.has<Dead>(dying));
    const std::vector<MobConversion>& turned = a.combat.conversions();
    CHECK_EQ(turned.size(), std::size_t(1));
    if (turned.size() != 1) return;
    CHECK_EQ(turned[0].mob, cpp);
    CHECK_EQ(turned[0].into, f.cMinus);

    // Read per tick, as the shot landings are.
    a.world.destroy(cpp);
    a.step(1100.0, f.registry);
    CHECK(a.combat.conversions().empty());
}

// Check that a divider landing on a mob books it by the petals tier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_divider_landing_on_a_mob_books_it_by_the_petals_tier) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;
    CHECK(f.divider != kInvalidIndex);

    Arena a;
    const Entity player = a.player({1000, 1000});
    // Look up the mob.
    // Callback time O(1), space O(1).
    const auto mobOf = [&](Vec2 at) {
        const Entity e = a.mob(at, 200.0);
        a.world.add<MobType>(e, MobType{f.grunt, Rarity::Rare});
        return e;
    };
    // Into two, whatever the tier below apex; into four at apex and above.
    const Entity pair = mobOf({1040, 1000});
    const Entity pairPetal = equipPetal(a, player, f.divider, Rarity::Super, {1025, 1000});
    const Entity quad = mobOf({3040, 1000});
    equipPetal(a, player, f.divider, Rarity::Apex, {3025, 1000});
    const Entity higher = mobOf({5040, 1000});
    equipPetal(a, player, f.divider, Rarity::Universal, {5025, 1000});

    // Another petal divides nothing. Nor does a miss, and neither a piece of a
    // divided mob nor a pet comes apart.
    mobOf({7040, 1000});
    equipPetal(a, player, f.plain, Rarity::Apex, {7025, 1000});
    const Entity dodger = mobOf({9040, 1000});
    a.world.add<Evasion>(dodger, Evasion{1.0});
    equipPetal(a, player, f.divider, Rarity::Super, {9025, 1000});
    const Entity piece = mobOf({11040, 1000});
    a.world.add<DividedMob>(piece, DividedMob{2});
    equipPetal(a, player, f.divider, Rarity::Super, {11025, 1000});
    const Entity pet = mobOf({13040, 1000});
    a.world.add<Pet>(pet);
    equipPetal(a, player, f.divider, Rarity::Super, {13025, 1000});

    // Up to its own tier: the mob's own tier is in reach and the one above is
    // not. Every mob here is rare.
    const Entity level = mobOf({15040, 1000});
    equipPetal(a, player, f.divider, Rarity::Rare, {15025, 1000});
    const Entity above = mobOf({17040, 1000});
    equipPetal(a, player, f.divider, Rarity::Uncommon, {17025, 1000});

    a.step(1000.0, f.registry);
    const std::vector<MobDivision>& divisions = a.combat.divisions();
    CHECK_EQ(divisions.size(), std::size_t(4));
    if (divisions.size() != 4) return;
    // Get the pieces for the selected petal.
    // Callback time O(mobs), space O(1).
    const auto piecesFor = [&](Entity mob) {
        for (const MobDivision& division : divisions) {
            if (division.mob == mob) return division.pieces;
        }
        return 0;
    };
    CHECK_EQ(piecesFor(pair), 2);
    CHECK_EQ(piecesFor(quad), 4);
    CHECK_EQ(piecesFor(higher), 4);
    CHECK_EQ(piecesFor(level), 2);
    CHECK_EQ(piecesFor(above), 0);
    // What the server needs to spend the slot that did it.
    for (const MobDivision& division : divisions) {
        if (division.mob != pair) continue;
        CHECK_EQ(division.petal, pairPetal);
        CHECK_EQ(division.owner, player);
    }
    // A swing of nothing still shoved it, as any petal does.
    CHECK_NEAR(a.health(pair), 200.0, 1e-9);

    // Read per tick, as the conversions are.
    a.world.destroy(pair);
    a.world.destroy(quad);
    a.world.destroy(higher);
    a.world.destroy(level);
    a.step(1100.0, f.registry);
    CHECK(a.combat.divisions().empty());
}


// ---------------------------------------------------------------------------
// A mob's own petal ring, which is made of entities
// ---------------------------------------------------------------------------

namespace {

/// A mob carrying a ring the server owns. The orbit is deliberately well clear
/// of the hull: at four radii a flower standing on a seed is nowhere near the
/// body, so a hit there can only have come from the seed.
const char* const kRingMobsJson = R"({
  "seedhead":{"name":"Seedhead","health":100,"damage":12,"size":1,"speed":0,"section":[0],
              "petal_ring":{"petalType":"dandy","count":8,"orbit":4.0,"hitScale":0.5,
                            "spin":false,"shootOnHit":true}},
  "spinner": {"name":"Spinner","health":100,"damage":12,"size":1,"speed":0,"section":[0],
              "petal_ring":{"petalType":"dandy","count":8,"orbit":4.0,"hitScale":0.5,
                            "shootOnHit":true}},
  "tightring":{"name":"Tightring","health":100,"damage":12,"size":1,"speed":0,"section":[0],
              "petal_ring":{"petalType":"dandy","count":8,"orbit":1.65,"hitScale":0.35,
                            "spin":false,"shootOnHit":true}}
})";

struct RingFixture {
    ContentRegistry registry;
    std::string error;
    bool ok = false;
    std::uint16_t seedhead = kInvalidIndex;
    std::uint16_t spinner = kInvalidIndex;
    std::uint16_t dandy = kInvalidIndex;
    std::uint16_t tightring = kInvalidIndex;
};

// Get the ring fixture.
// Time O(T), space O(S).
const RingFixture& ringFixture() {
    // Read the current state.
    // Callback time O(bytes + T), space O(bytes + S).
    static const RingFixture state = [] {
        RingFixture f;
        f.ok = test::loadFixtureContent(f.registry, testsupport::tempDir("flix_combat_ring_tests"),
                                        kRingMobsJson,
                                        R"({"dandy":{"name":"Dandy","damage":8,"health":20,"size":1,
                                                     "noHealDuration":10000}})",
                                        f.error);
        f.seedhead = f.registry.mobIndex("seedhead");
        f.spinner = f.registry.mobIndex("spinner");
        f.dandy = f.registry.petalIndex("dandy");
        f.tightring = f.registry.mobIndex("tightring");
        return f;
    }();
    return state;
}

/// A ring mob and its seeds, built the way SpawnSystem builds them: the seats
/// resolved against this mob's own body, one entity per seat.
/// Get the ring mob.
/// Time O(items + slots + T), space O(slots + S) (including ringFixture()).
Entity ringMob(Arena& a, std::uint16_t configIndex, Vec2 at, int seated, double radius = 20.0) {
    const Entity e = a.mob(at, 100.0, 0.0, radius);
    a.world.add<MobType>(e, MobType{configIndex, Rarity::Common, 1.0});
    a.world.add<ContactDamage>(e, ContactDamage{12.0, kMobHitIntervalMillis});
    const PetalRingSpec& spec = ringFixture().registry.mob(configIndex).petalRing;
    // A ring the loader refused as ammunition -- one that spins -- is fitted
    // to nothing at all, exactly as the spawner leaves it.
    if (!spec.present || !spec.shootOnHit) return e;

    const PetalStats seed = ringFixture().registry.petalStats(spec.petalIndex, Rarity::Common);
    MobPetalRing ring;
    ring.seats.assign(static_cast<std::size_t>(spec.count), NULL_ENTITY);
    ring.orbit = radius * spec.orbitScale;
    ring.seedRadius = radius * spec.hitScale;
    a.world.add<MobPetalRing>(e, ring);

    for (int i = 0; i < seated; ++i) {
        const double bearing = i * (kTau / spec.count);
        const Entity petal = a.world.create();
        a.world.add<MobRingPetal>(petal,
                                  MobRingPetal{e, static_cast<std::size_t>(i),
                                               seed.noHealDurationMillis});
        a.world.add<Transform>(
            petal, Transform{at + Vec2::fromAngle(bearing, radius * spec.orbitScale), bearing});
        a.world.add<Body>(petal, Body{radius * spec.hitScale, 1.0});
        a.world.add<Faction>(petal, Faction{Team::Hostiles, false});
        a.world.add<Health>(petal, Health{seed.health, seed.health, 0.0, 0.0});
        a.world.add<ContactDamage>(petal, ContactDamage{12.0, kMobHitIntervalMillis});
        a.world.add<HitCooldowns>(petal);
        a.world.get<MobPetalRing>(e).seats[static_cast<std::size_t>(i)] = petal;
    }
    return e;
}

/// Where seed `index` of an 8-seed ring on a radius-20 body sits.
/// Get the seat.
/// Time O(1), space O(1).
Vec2 seat(Vec2 mobAt, int index, int count = 8, double orbit = 80.0) {
    return mobAt + Vec2::fromAngle(index * kTau / count, orbit);
}

// Get the seat entity.
// Time O(1), space O(1).
Entity seatEntity(Arena& a, Entity mob, int index) {
    const MobPetalRing& ring = a.world.get<MobPetalRing>(mob);
    return ring.seats[static_cast<std::size_t>(index)];
}

} // namespace

// Check that a flower standing on a seed takes the mobs damage.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_standing_on_a_seed_takes_the_mobs_damage) {
    const RingFixture& f = ringFixture();
    CHECK(f.ok);
    if (!f.ok) return;

    Arena a;
    ringMob(a, f.seedhead, {1000, 1000}, 8);
    const Entity player = a.player(seat({1000, 1000}, 0));

    a.step(1000.0, f.registry);
    // The MOB's damage, not the petal's: the ring is how this mob hits.
    CHECK_NEAR(a.health(player), 88.0, 1e-9);
    // And it is a dandelion seed, so it locks healing exactly as the petal does.
    CHECK(CombatSystem::healingBlocked(a.world, player, 1000.0));
}

// Check that a seed is broken individually and its seat stays empty.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_seed_is_broken_individually_and_its_seat_stays_empty) {
    const RingFixture& f = ringFixture();
    CHECK(f.ok);
    if (!f.ok) return;

    // The whole reason the seeds are entities: a flower's petals can take them
    // off one at a time, and the one they break is the one they were touching.
    Arena a;
    const Entity mob = ringMob(a, f.seedhead, {1000, 1000}, 8);
    const Entity owner = a.player({1400, 1000});   // far away; only the petal is close
    const Entity petal = equipPetal(a, owner, f.dandy, Rarity::Common, seat({1000, 1000}, 0));
    a.world.add<Health>(petal, Health{100.0, 100.0, 0.0, 0.0});

    const Entity target = seatEntity(a, mob, 0);
    CHECK(target != NULL_ENTITY);
    const double before = a.world.get<Health>(target).current;
    a.step(1000.0, f.registry);
    CHECK(a.world.get<Health>(target).current < before);

    // Kept at it, the seed breaks -- and the MOB is untouched, because what
    // the petal was hitting was the seed.
    CHECK(a.world.get<Health>(mob).current > 99.0);
    for (int i = 1; i < 40 && !a.world.has<Dead>(target); ++i) {
        a.step(1000.0 + i * net::kTickMillis, f.registry);
    }
    CHECK(a.world.has<Dead>(target));

    // Standing in that seat is now safe; the neighbouring one still bites.
    Arena b;
    const Entity mob2 = ringMob(b, f.seedhead, {1000, 1000}, 8);
    b.world.add<Dead>(seatEntity(b, mob2, 0));
    const Entity inGap = b.player(seat({1000, 1000}, 0));
    const Entity onSeed = b.player(seat({1000, 1000}, 2));
    b.step(1000.0, f.registry);
    CHECK_NEAR(b.health(inGap), 100.0, 1e-9);
    CHECK_NEAR(b.health(onSeed), 88.0, 1e-9);
}

// Check that a whole animal lands one contact a tick however many seeds it wears.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_whole_animal_lands_one_contact_a_tick_however_many_seeds_it_wears) {
    const RingFixture& f = ringFixture();
    CHECK(f.ok);
    if (!f.ok) return;

    // Eight seeds plus a hull is nine contact bodies on one animal. They share
    // the one-per-tick rule, so walking into the middle of it costs what
    // walking into any other mob costs -- one hit and one shove, not nine.
    //
    // The tight ring is the shipped dandelion's shape, where the seats sit
    // INSIDE the hull's own reach: 33 units out on a body that reaches a
    // flower's centre at 40, so a flower at 35 is touching the hull and a
    // seed at once. That overlap is the whole reason this rule has to be
    // shared rather than per-body.
    Arena a;
    ringMob(a, f.tightring, {1000, 1000}, 8);
    const Entity player = a.player({1035, 1000});
    a.world.add<Health>(player, Health{10000.0, 10000.0, 0.0, 0.0});

    const double before = a.health(player);
    a.step(1000.0, f.registry);
    CHECK_NEAR(before - a.health(player), 12.0, 1e-9);
    // One bounce's worth of velocity, whichever body landed it -- nine would
    // be nine times this.
    CHECK_NEAR(a.world.get<Motion>(player).velocity.length(),
               kGardnBounceKick + 2.0 * kGardnBounceMinClosing, 1e-9);
}

namespace {

struct RecoilFixture {
    ContentRegistry registry;
    std::string error;
    bool ok = false;
    std::uint16_t walker = kInvalidIndex;    ///< `gardn_ai`
    std::uint16_t plodder = kInvalidIndex;   ///< without it -- passive, as every neutral
                                             ///< and hostile walker moves on gardn's
    std::uint16_t bead = kInvalidIndex;      ///< a centipede's body: a gardn chain
};

// Get the recoil fixture.
// Time O(T), space O(S).
const RecoilFixture& recoilFixture() {
    // Read the current state.
    // Callback time O(T), space O(S) (including loadFixtureContent() and tempDir()).
    static const RecoilFixture state = [] {
        RecoilFixture f;
        f.ok = test::loadFixtureContent(f.registry, testsupport::tempDir("flix_combat_recoil_tests"),
                                        R"({
  "walker": {"name":"Walker","health":100,"damage":5,"size":1,"speed":0.5,"gardn_ai":true},
  "plodder":{"name":"Plodder","health":100,"damage":5,"size":1,"speed":0.5,"ai_type":"passive"},
  "centipede":{"name":"Centipede","health":100,"damage":5,"size":1,"speed":0.5,"ai_type":"passive"},
  "centipede_body":{"name":"Centipede","health":100,"damage":5,"size":1,"speed":0.5,"ai_type":"passive"}
})",
                                        R"({"dandy":{"name":"Dandy","damage":8,"health":20,"size":1}})",
                                        f.error);
        f.walker = f.registry.mobIndex("walker");
        f.plodder = f.registry.mobIndex("plodder");
        f.bead = f.registry.mobIndex("centipede_body");
        return f;
    }();
    return state;
}

} // namespace

// Check that a gardn mob recoils off a flower it touches.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_gardn_mob_recoils_off_a_flower_it_touches) {
    const RecoilFixture& f = recoilFixture();
    CHECK(f.ok);
    if (!f.ok) return;

    // gardn knocks BOTH bodies apart when a mob touches a flower, so a
    // pursuer bumps and re-closes instead of burrowing into the flower's
    // centre. The mob's half goes into the velocity it carries, split by
    // gardn's masses: 1 for the flower, 1 + 30/25 for this body.
    // Get the velocity after touch.
    // Callback time O(T), space O(S) (including step()).
    const auto velocityAfterTouch = [&](std::uint16_t config) {
        Arena a;
        const Entity mob = a.mob({1000, 1000}, 100.0, 0.0, 30.0);
        a.world.get<Body>(mob).mass = bodyMassForRadius(30.0);
        a.world.add<MobType>(mob, MobType{config, Rarity::Common, 1.0});
        a.world.add<ContactDamage>(mob, ContactDamage{5.0, kMobHitIntervalMillis});
        a.world.get<Motion>(mob).velocity = Vec2{300.0, 0.0};   // charging east
        a.player({1045, 1000});
        a.step(1000.0, f.registry);
        return a.world.get<Motion>(mob).velocity;
    };

    const Vec2 walker = velocityAfterTouch(f.walker);
    CHECK_NEAR(walker.x, 300.0 - kGardnContactRecoil / 3.2, 1e-9);
    CHECK_NEAR(walker.y, 0.0, 1e-9);
    // Without the flag the mob's velocity is published raw by the AI every
    // tick, and combat leaves it alone.
    CHECK_NEAR(velocityAfterTouch(f.plodder).x, 300.0, 1e-9);
}

// Check that a mob reaches a flower another mob bounced into it this tick.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_reaches_a_flower_another_mob_bounced_into_it_this_tick) {
    const RecoilFixture& f = recoilFixture();
    CHECK(f.ok);
    if (!f.ok) return;

    // Contact rejects far candidates off the circle the grid filed each body
    // as, which goes stale the moment the phase moves a body. The flower here
    // is filed 47 units from the walker -- past every reach the pair could
    // have -- and the plodder's bounce (half its 20-unit overlap) carries it
    // to 37, inside the walker's 40. The walker must see where the flower IS:
    // it recoils off it, as every mob touching a flower does.
    Arena a;
    const Entity plodder = a.mob({980, 1000}, 100.0);
    a.world.add<MobType>(plodder, MobType{f.plodder, Rarity::Common, 1.0});
    a.world.add<ContactDamage>(plodder, ContactDamage{5.0, kMobHitIntervalMillis});
    const Entity walker = a.mob({1047, 1000}, 100.0);
    a.world.add<MobType>(walker, MobType{f.walker, Rarity::Common, 1.0});
    a.world.add<ContactDamage>(walker, ContactDamage{5.0, kMobHitIntervalMillis});
    const Entity player = a.player({1000, 1000});
    a.step(1000.0, f.registry);
    CHECK_NEAR(a.world.get<Transform>(player).position.x, 1010.0, 1e-9);
    CHECK(a.world.get<Motion>(walker).velocity.x > 0.0);
}

// Check that a flower bounces off a gardn mob rather than walking it along.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_bounces_off_a_gardn_mob_rather_than_walking_it_along) {
    const RecoilFixture& f = recoilFixture();
    CHECK(f.ok);
    if (!f.ok) return;

    // The flower's bounce is read off the velocities the pair MET with. When
    // the mob's recoil went first, the mob was already backing away when the
    // closing speed was measured, the flower was barely turned, and a flower
    // leaning on a ladybug pushed it across the field at half its own speed.
    Arena a;
    const Entity mob = a.mob({1000, 1000}, 100.0, 0.0, 30.0);
    a.world.get<Body>(mob).mass = bodyMassForRadius(30.0);
    a.world.add<MobType>(mob, MobType{f.walker, Rarity::Common, 1.0});
    a.world.add<ContactDamage>(mob, ContactDamage{5.0, kMobHitIntervalMillis});
    const Entity player = a.player({1045, 1000});
    a.world.get<Motion>(player).velocity = Vec2{-300.0, 0.0};   // running west, into it
    a.step(1000.0, f.registry);
    CHECK_NEAR(a.world.get<Motion>(player).velocity.x, 300.0 + kGardnBounceKick, 1e-9);
    // And the mob still takes its own recoil, away from the flower.
    CHECK_NEAR(a.world.get<Motion>(mob).velocity.x, -kGardnContactRecoil / 3.2, 1e-9);
}

// Check that a flower pushes a centipede bead off it and the pair ends just touching.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_pushes_a_centipede_bead_off_it_and_the_pair_ends_just_touching) {
    const RecoilFixture& f = recoilFixture();
    CHECK(f.ok);
    if (!f.ok) return;
    CHECK(f.registry.mob(f.bead).gardnChain);
    CHECK(!f.registry.mob(f.plodder).gardnChain);

    // gardn's _deal_push moves BOTH bodies, each by the other's share of the
    // mass, so the overlap is gone in one tick: 1 for the flower, 1 + 30/25
    // for this bead. Anything else that walks gives the flower its share and
    // keeps its own place.
    // Read the result after the change.
    // Callback time O(T), space O(S) (including step()).
    const auto after = [&](std::uint16_t config) {
        Arena a;
        const Entity mob = a.mob({1000, 1000}, 100.0, 0.0, 30.0);
        a.world.get<Body>(mob).mass = bodyMassForRadius(30.0);
        a.world.add<MobType>(mob, MobType{config, Rarity::Common, 1.0});
        a.world.add<ContactDamage>(mob, ContactDamage{5.0, kMobHitIntervalMillis});
        const Entity player = a.player({1040, 1000});           // 10 units of overlap
        a.step(1000.0, f.registry);
        return std::pair<Vec2, Vec2>{a.world.get<Transform>(mob).position,
                                     a.world.get<Transform>(player).position};
    };
    const double mobMass = bodyMassForRadius(30.0);
    const auto [bead, beadFlower] = after(f.bead);
    CHECK_NEAR(bead.x, 1000.0 - 10.0 * 1.0 / (1.0 + mobMass), 1e-9);
    CHECK_NEAR(bead.y, 1000.0, 1e-9);
    CHECK_NEAR(distance(bead, beadFlower), 50.0, 1e-9);
    const auto [plodder, plodderFlower] = after(f.plodder);
    CHECK_NEAR(plodder.x, 1000.0, 1e-9);
    CHECK(distance(plodder, plodderFlower) < 50.0);
}

// Check that a mob cannot squish a flower into a wall.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_cannot_squish_a_flower_into_a_wall) {
    // A mob meets walls as a point, so it walks right up to a wall with the
    // flower it is chasing pinned in between. The flower's share of the
    // overlap used to be written straight into its position: a super mob put
    // it through a sewers rail in one tick, or so deep into a dirt bank that
    // no face was in reach and it could not walk out. And once a wall held the
    // flower, the mob's centre walked past it and the same push threw the
    // flower out the far side of the mob. The flower is stepped through the
    // walls now, and what the wall refuses of its share the mob takes back.
    Terrain terrain;
    for (int ty = 0; ty < terrain.tileRows(); ++ty) terrain.setTile(10, ty, Tile::Solid);
    const double face = 10.0 * kTileSize;   // the wall's west face

    for (const bool anchored : {false, true}) {
        Arena a;
        a.combat.terrain = &terrain;
        const Entity player = a.player({face - 20.0, 5000.0});   // resting on the face
        a.world.get<Health>(player).invulnerableUntilMillis = 1e18;
        const double mobRadius = 300.0;
        const Entity mob = a.mob({face - 20.0 - (mobRadius + 20.0) + 1.0, 5000.0}, 1e9, 0.0,
                                 mobRadius);
        a.world.get<Body>(mob).mass = bodyMassForRadius(mobRadius);
        a.world.add<ContactDamage>(mob, ContactDamage{5.0, kMobHitIntervalMillis});
        if (anchored) {
            MobAi ai;
            ai.kind = AiKind::Stationary;
            a.world.add<MobAi>(mob, ai);
        }

        int intoTheWall = 0;
        int mobPastFlower = 0;
        int mobMovedWhileAnchored = 0;
        for (int tick = 0; tick < 90; ++tick) {
            // A walking mob charges 10 units a tick into the flower; one that
            // cannot walk was put down overlapping it and stays there.
            if (!anchored) a.world.get<Transform>(mob).position.x += 10.0;
            const Vec2 mobBefore = a.world.get<Transform>(mob).position;
            a.step(1000.0 + tick * net::kTickMillis);
            const Vec2 flower = a.world.get<Transform>(player).position;
            const Vec2 mobAt = a.world.get<Transform>(mob).position;
            if (flower.x > face - 20.0 + 1e-6 || terrain.blocked(flower, Realm::Overworld)) {
                ++intoTheWall;
            }
            if (!(mobAt.x < flower.x)) ++mobPastFlower;
            if (anchored && distance(mobAt, mobBefore) > 1e-9) ++mobMovedWhileAnchored;
        }
        CHECK_EQ(intoTheWall, 0);
        CHECK_EQ(mobPastFlower, 0);
        CHECK_EQ(mobMovedWhileAnchored, 0);
        // The walking mob is held at the flower's skin: no deeper than the one
        // tick's charge it has not been pushed back from yet.
        if (!anchored) {
            const double gap = a.world.get<Transform>(player).position.x -
                               a.world.get<Transform>(mob).position.x;
            CHECK(gap > mobRadius + 20.0 - 10.0 - 1e-6);
        }
    }
}

// Check that petals still hit a mob that a pinned flower holds off.
// Time O(setup + ticks * tickCost), space O(state).
TEST(petals_hit_a_mob_that_is_squishing_their_flower_into_a_wall) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;
    // The wall refuses the flower its share of the overlap, so contact throws
    // the mob back instead -- before the petals swing. Petals are laid on the
    // edge the mob had when the tick placed them, and one on the flower's side
    // of it was left swinging at the gap, tick after tick.
    Terrain terrain;
    for (int ty = 0; ty < terrain.tileRows(); ++ty) terrain.setTile(10, ty, Tile::Solid);
    const double face = 10.0 * kTileSize;

    Arena a;
    a.combat.terrain = &terrain;
    const Entity player = a.player({face - 20.0, 5000.0});
    a.world.get<Health>(player).invulnerableUntilMillis = 1e18;
    const double mobRadius = 100.0;
    const Entity mob = a.mob({face - 20.0 - (mobRadius + 20.0), 5000.0}, 1e9, 0.0, mobRadius);
    a.world.get<Body>(mob).mass = bodyMassForRadius(mobRadius);
    a.world.add<ContactDamage>(mob, ContactDamage{5.0, kMobHitIntervalMillis});
    const Entity petal = equipPetal(a, player, f.plain, Rarity::Common, {0, 0});
    const double charge = a.world.get<Body>(petal).radius + 5.0;

    int missed = 0;
    for (int tick = 0; tick < 20; ++tick) {
        Vec2& at = a.world.get<Transform>(mob).position;
        at.x += charge;
        const Vec2 before = at;
        // On the mob's edge, a little round from the flower.
        a.world.get<Transform>(petal).position = before + Vec2::fromAngle(0.3, mobRadius);
        const double health = a.health(mob);
        a.step(1000.0 + tick * net::kTickMillis, f.registry);
        // The premise: the flower did hold it off.
        CHECK(a.world.get<Transform>(mob).position.x < before.x);
        if (!(a.health(mob) < health)) ++missed;
    }
    CHECK_EQ(missed, 0);
}

// Check that a sandstorm passes through other mobs and its pet hits on the way.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sandstorm_passes_through_other_mobs_and_its_pet_hits_on_the_way) {
    // A sandstorm is wind: the separation pass neither pushes it nor lets it
    // push, wild or summoned (the config's no_mob_collision). A pet one still
    // deals its contact damage to every wild mob it blows through, and takes
    // the wild mob's bite back. A ladybug pet on the same path is the control:
    // it shoves the wild mob, so the harness is separating for real.
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    if (!error.empty()) return;
    const std::uint16_t sandstorm = content().mobIndex("sandstorm");
    const std::uint16_t ladybug = content().mobIndex("ladybug");
    CHECK(content().mob(sandstorm).noMobCollision);
    CHECK(!content().mob(ladybug).noMobCollision);

    for (const std::uint16_t petType : {sandstorm, ladybug}) {
        const bool phases = petType == sandstorm;
        Arena a;
        Terrain terrain;
        MovementSystem movement;
        a.combat.terrain = &terrain;

        const Vec2 wildAt{3000.0, 3000.0};
        const Entity owner = a.player({1000.0, 1000.0});
        const Entity pet = a.actor(wildAt - Vec2{100.0, 0.0}, 25.0, 1e9, Team::Players);
        a.world.add<MobTag>(pet);
        a.world.add<Pet>(pet, Pet{owner, 0});
        a.world.add<MobType>(pet, MobType{petType, Rarity::Common, 1.0});
        a.world.add<ContactDamage>(pet, ContactDamage{5.0, 0.0});

        const Entity wild = a.mob(wildAt, 1e9, 0.0, 25.0);
        a.world.add<MobType>(wild, MobType{ladybug, Rarity::Common, 1.0});
        a.world.add<ContactDamage>(wild, ContactDamage{5.0, kMobHitIntervalMillis});
        // A second wild sandstorm sits in the same spot: storms do not shove
        // each other either, and it must not shove the ladybug.
        const Entity storm = a.mob(wildAt, 1e9, 0.0, 25.0);
        a.world.add<MobType>(storm, MobType{sandstorm, Rarity::Common, 1.0});

        double nowMillis = 1000.0;
        double straySideways = 0.0;
        for (int tick = 0; tick < 30; ++tick) {
            a.world.get<Motion>(pet).velocity = {200.0, 0.0};   // what the pet AI does
            a.world.get<Motion>(wild).velocity = {};
            a.world.get<Motion>(storm).velocity = {};
            movement.run(a.world, terrain, nowMillis, net::kTickSeconds);
            a.step(nowMillis, content());
            nowMillis += net::kTickMillis;
            straySideways = std::max(
                straySideways, std::fabs(a.world.get<Transform>(pet).position.y - wildAt.y));
        }

        const double wildDrift = distance(a.world.get<Transform>(wild).position, wildAt);
        if (phases) {
            // Straight through and out the far side, nobody shoved.
            CHECK_NEAR(a.world.get<Transform>(pet).position.x,
                       wildAt.x - 100.0 + 200.0 * net::kTickSeconds * 30.0, 1e-6);
            CHECK_NEAR(straySideways, 0.0, 1e-9);
            CHECK_NEAR(wildDrift, 0.0, 1e-9);
            CHECK_NEAR(distance(a.world.get<Transform>(storm).position, wildAt), 0.0, 1e-9);
        } else {
            CHECK(wildDrift > 1.0);
        }
        // Either way the two bodies met, and both bit.
        CHECK(a.health(wild) < 1e9);
        CHECK(a.health(pet) < 1e9);
    }
}
// Check that pet sandstorms push each other apart and nothing else.
// Time O(T), space O(S) (including loadContent() and dataDir()).
TEST(pet_sandstorms_push_each_other_apart_and_nothing_else) {
    // pets_collide_with_own_kind: a stick's storms keep apart from one another,
    // whoever's they are, while wild storms and ladybugs still pass through.
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    if (!error.empty()) return;
    const std::uint16_t sandstorm = content().mobIndex("sandstorm");
    const std::uint16_t ladybug = content().mobIndex("ladybug");
    CHECK(content().mob(sandstorm).petsCollideWithOwnKind);
    CHECK(!content().mob(sandstorm).collidesWithOwnKind);
    CHECK(content().petal(content().petalIndex("stick")).mechanics.petsFight);
    CHECK(content().petal(content().petalIndex("magic_stick")).mechanics.petsFight);

    for (const bool sameOwner : {true, false}) {
        Arena a;
        Terrain terrain;
        MovementSystem movement;
        a.combat.terrain = &terrain;

        const Vec2 at{3000.0, 3000.0};
        const Entity owner = a.player({3000.0, 3100.0});
        const Entity rival = a.player({3000.0, 2900.0});
        // Get the pet storm.
        // Callback time O(1), space O(1).
        const auto petStorm = [&](Vec2 where, Entity whose) {
            const Entity pet = a.actor(where, 25.0, 1e9, Team::Players);
            a.world.add<MobTag>(pet);
            a.world.add<Pet>(pet, Pet{whose, 0});
            a.world.add<MobType>(pet, MobType{sandstorm, Rarity::Common, 1.0});
            return pet;
        };
        const Entity first = petStorm(at, owner);
        const Entity second = petStorm(at + Vec2{5.0, 0.0}, sameOwner ? owner : rival);
        const Entity wildLadybug = a.mob(at + Vec2{0.0, 5.0}, 1e9, 0.0, 25.0);
        a.world.add<MobType>(wildLadybug, MobType{ladybug, Rarity::Common, 1.0});
        const Entity wildStorm = a.mob(at + Vec2{0.0, -5.0}, 1e9, 0.0, 25.0);
        a.world.add<MobType>(wildStorm, MobType{sandstorm, Rarity::Common, 1.0});
        const Entity otherWildStorm = a.mob(at + Vec2{3.0, -5.0}, 1e9, 0.0, 25.0);
        a.world.add<MobType>(otherWildStorm, MobType{sandstorm, Rarity::Common, 1.0});

        double nowMillis = 1000.0;
        for (int tick = 0; tick < 60; ++tick) {
            movement.run(a.world, terrain, nowMillis, net::kTickSeconds);
            nowMillis += net::kTickMillis;
        }
        // Side by side, touching, not on top of each other.
        CHECK(distance(a.world.get<Transform>(first).position,
                       a.world.get<Transform>(second).position) > 48.0);
        CHECK_NEAR(distance(a.world.get<Transform>(wildLadybug).position, at + Vec2{0.0, 5.0}), 0.0, 1e-9);
        CHECK_NEAR(distance(a.world.get<Transform>(wildStorm).position, at + Vec2{0.0, -5.0}), 0.0, 1e-9);
        CHECK_NEAR(distance(a.world.get<Transform>(otherWildStorm).position, at + Vec2{3.0, -5.0}), 0.0, 1e-9);
    }
}

// Check that two players' sandstorm pets fight unless they share a squad.
// Time O(setup + ticks * tickCost), space O(state).
TEST(two_players_sandstorm_pets_fight_unless_they_share_a_squad) {
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    if (!error.empty()) return;
    enum class Case { Rivals, Squad, SameOwner };
    // What a second of blowing against each other costs the first storm.
    const auto lost = [&](Case which) {
        Arena a;
        Terrain terrain;
        MovementSystem movement;
        a.combat.terrain = &terrain;
        const Entity owner = a.player({3000.0, 3200.0});
        const Entity rival = a.player({3000.0, 2800.0});
        a.world.add<SquadBadge>(owner, SquadBadge{7});
        a.world.add<SquadBadge>(rival, SquadBadge{which == Case::Squad ? 7u : 0u});
        const auto storm = [&](double x, Entity whose) {
            const Entity pet = a.actor({x, 3000.0}, 25.0, 1000.0, Team::Players);
            a.world.add<MobTag>(pet);
            Pet tag{whose, 0};
            tag.fromEgg = true;
            a.world.add<Pet>(pet, tag);
            a.world.add<MobType>(pet, MobType{content().mobIndex("sandstorm"), Rarity::Common, 1.0});
            a.world.add<ContactDamage>(pet, ContactDamage{5.0, kMobHitIntervalMillis});
            return pet;
        };
        const Entity first = storm(3000.0, owner);
        const Entity second = storm(3010.0, which == Case::SameOwner ? owner : rival);
        double nowMillis = 1000.0;
        for (int tick = 0; tick < 60; ++tick) {
            movement.run(a.world, terrain, nowMillis, net::kTickSeconds);
            a.step(nowMillis, content());
            nowMillis += net::kTickMillis;
        }
        CHECK_NEAR(a.health(first), a.health(second), 1e-9);
        return 1000.0 - a.health(first);
    };
    CHECK(lost(Case::Rivals) > 0.0);
    CHECK_NEAR(lost(Case::Squad), 0.0, 1e-9);
    CHECK_NEAR(lost(Case::SameOwner), 0.0, 1e-9);
}
// Check that a spinning ring is decoration and bites nobody.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_spinning_ring_is_decoration_and_bites_nobody) {
    const RingFixture& f = ringFixture();
    CHECK(f.ok);
    if (!f.ok) return;

    // The server cannot say where a spinning ring's petals are -- the phase is
    // the viewer's own clock -- so it does not pretend to. Asked for both at
    // once, the LOADER is what says no, so a spinning ring is never fitted
    // with seeds in the first place.
    CHECK(!f.registry.mob(f.spinner).petalRing.shootOnHit);
    Arena a;
    const Entity mob = ringMob(a, f.spinner, {1000, 1000}, 8);
    CHECK(!a.world.has<MobPetalRing>(mob));
    const Entity player = a.player(seat({1000, 1000}, 0));
    const Vec2 on = seat({1000, 1000}, 0);

    for (int i = 0; i < 40; ++i) {
        a.world.get<Transform>(player).position = on;
        a.step(1000.0 + i * net::kTickMillis, f.registry);
    }
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
}

// Check that a bald ring bites nobody.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bald_ring_bites_nobody) {
    const RingFixture& f = ringFixture();
    CHECK(f.ok);
    if (!f.ok) return;

    Arena a;
    ringMob(a, f.seedhead, {1000, 1000}, 0);
    const Entity player = a.player(seat({1000, 1000}, 0));
    a.step(1000.0, f.registry);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
}

// Check that a hit books a seed against a mob's ammunition ring.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_hit_books_a_seed_against_a_mobs_ammunition_ring) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 100.0);
    MobPetalRing ring;
    ring.seats.assign(10, NULL_ENTITY);
    a.world.add<MobPetalRing>(mob, ring);

    a.combat.applyDamage(a.world, mob, player, 10.0, 1000.0);
    CHECK_EQ(a.world.get<MobPetalRing>(mob).pending, 1);

    // A poison tick is not a blow: a dandelion standing in a cloud would
    // otherwise empty itself thirty times a second.
    a.combat.applyDamage(a.world, mob, player, 5.0, 1100.0, DamageKind::Poison);
    a.combat.applyDamage(a.world, mob, player, 5.0, 1200.0, DamageKind::Periodic);
    CHECK_EQ(a.world.get<MobPetalRing>(mob).pending, 1);

    // The debt never runs past the ring it was built with.
    for (int i = 0; i < 20; ++i) {
        a.combat.applyDamage(a.world, mob, player, 1.0, 1300.0 + i, DamageKind::Lightning);
    }
    CHECK_EQ(a.world.get<MobPetalRing>(mob).pending, 10);

    // And a killing blow books nothing: a corpse sheds no seeds.
    a.world.get<MobPetalRing>(mob).pending = 0;
    CHECK(a.combat.applyDamage(a.world, mob, player, 500.0, 2000.0).killed);
    CHECK_EQ(a.world.get<MobPetalRing>(mob).pending, 0);
}

// ---------------------------------------------------------------------------
// Bone: armour the petal itself wears
// ---------------------------------------------------------------------------

// Check that a bones armor climbs the full ladder with no cap.
// Time O(T), space O(S) (including fixture()).
TEST(a_bones_armor_climbs_the_full_ladder_with_no_cap) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.boney == kInvalidIndex) return;

    // 3x a tier all the way up: no flattening above ultra any more.
    static const double kExpected[kLadderRarityCount] = {
        10.0, 30.0, 90.0, 270.0, 810.0, 2430.0, 7290.0, 21870.0, 65610.0, 196830.0,
    };
    for (int t = 0; t < kLadderRarityCount; ++t) {
        const PetalStats s = f.registry.petalStats(f.boney, clampRarity(t));
        CHECK_NEAR(s.petalArmor, kExpected[t], 1e-9);
    }
    CHECK_NEAR(f.registry.petalStats(f.plain, Rarity::Mythic).petalArmor, 0.0, 1e-12);
}

// Check that a bones armor blunts the bite it pays for every hit.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bones_armor_blunts_the_bite_it_pays_for_every_hit) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.boney == kInvalidIndex) return;

    // The same bite on a bone and on a petal with no armour: the bone pays
    // only what gets past its 10.
    for (const bool armored : {true, false}) {
        Arena a;
        const Entity player = a.player({1000, 1000});
        const Entity mob = a.mob({1040, 1000}, 500.0);
        a.world.add<ContactDamage>(mob, ContactDamage{15.0, 0.0});
        const Entity petal =
            equipPetal(a, player, armored ? f.boney : f.plain, Rarity::Common, {1025, 1000});
        a.world.add<Health>(petal, Health{50.0, 50.0, 0.0, 0.0});
        if (armored) a.world.add<Armor>(petal, Armor{10.0});

        a.step(0.0, f.registry);
        // Once for each of the tick's exchanges (kPetalContactExchanges).
        CHECK_NEAR(a.health(petal), 50.0 - kPetalContactExchanges * (armored ? 5.0 : 15.0), 1e-9);
        // Still a silent cost: the ring does not flash for paying it.
        CHECK_NEAR(a.world.get<Health>(petal).flashUntilMillis, 0.0, 1e-12);
    }

    // A bite the armour covers whole costs the bone nothing at all.
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1040, 1000}, 5000.0);
    a.world.add<ContactDamage>(mob, ContactDamage{4.0, 0.0});
    const Entity bone = equipPetal(a, player, f.boney, Rarity::Common, {1025, 1000});
    a.world.add<Health>(bone, Health{10.0, 10.0, 0.0, 0.0});
    a.world.add<Armor>(bone, Armor{10.0});
    ContactClock clock;
    int bites = 0;
    for (int tick = 0; tick < 30; ++tick) {
        clock.advance();
        bites += clock.bites();
        a.step(tick * net::kTickMillis, f.registry);
    }
    CHECK_NEAR(a.health(bone), 10.0, 1e-9);
    // And it kept swinging the whole time: 14 an exchange, every bite of
    // thirty ticks.
    CHECK_NEAR(a.health(mob), 5000.0 - kPetalContactExchanges * 14.0 * bites, 1e-9);
}

// Check that an apex mob bites petals and pets on the petal ladder and flowers in full.
// Time O(T), space O(S) (including applyDamage()).
TEST(an_apex_mob_bites_petals_and_pets_on_the_petal_ladder_and_flowers_in_full) {
    // Apex mob damage is fifty times eternal's; a petal or a pet takes the
    // plain 3x step instead (petalSideMobScale), a flower the whole of it.
    const double apexHit = 10.0 * mobDamageScale(Rarity::Apex);
    const double petalSide = 10.0 * petalStatScale(Rarity::Apex);
    Arena a;
    const Entity mob = a.mob({1000, 1000}, 100.0);
    a.world.add<MobType>(mob, MobType{0, Rarity::Apex, 1.0});
    const Entity owner = a.player({2000, 2000});
    a.world.get<Health>(owner) = Health{1e9, 1e9, 0.0, 0.0};

    const Entity petal = a.world.create();
    a.world.add<PetalTag>(petal);
    PetalInstance instance;
    instance.owner = owner;
    a.world.add<PetalInstance>(petal, instance);
    a.world.add<Health>(petal, Health{1e9, 1e9, 0.0, 0.0});
    a.combat.applyDamage(a.world, petal, mob, apexHit, 1000.0, DamageKind::Recoil);
    CHECK_NEAR(a.health(petal), 1e9 - petalSide, 1e-3);

    a.combat.applyDamage(a.world, owner, mob, apexHit, 1100.0);
    CHECK_NEAR(a.health(owner), 1e9 - apexHit, 1e-3);

    // An eternal mob is on both ladders at once: the petal pays it in full.
    const Entity eternal = a.mob({1200, 1000}, 100.0);
    a.world.add<MobType>(eternal, MobType{0, Rarity::Eternal, 1.0});
    a.world.get<Health>(petal).current = 1e9;
    a.combat.applyDamage(a.world, petal, eternal, 50.0, 1200.0, DamageKind::Recoil);
    CHECK_NEAR(a.health(petal), 1e9 - 50.0, 1e-3);
}

// Check that a bones armor blunts a shot but not a drip.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_bones_armor_blunts_a_shot_but_not_a_drip) {
    Arena a;
    const Entity mob = a.mob({1000, 1000}, 100.0);
    const Entity owner = a.player({2000, 2000});
    const Entity bone = a.world.create();
    a.world.add<PetalTag>(bone);
    PetalInstance instance;
    instance.owner = owner;
    a.world.add<PetalInstance>(bone, instance);
    a.world.add<Health>(bone, Health{100.0, 100.0, 0.0, 0.0});
    a.world.add<Armor>(bone, Armor{10.0});

    a.combat.applyDamage(a.world, bone, mob, 25.0, 1000.0);
    CHECK_NEAR(a.health(bone), 85.0, 1e-9);
    a.combat.applyDamage(a.world, bone, mob, 25.0, 1100.0, DamageKind::Recoil);
    CHECK_NEAR(a.health(bone), 70.0, 1e-9);
    // A drip is what armour lets through, on a petal exactly as on a mob.
    a.combat.applyDamage(a.world, bone, mob, 5.0, 1200.0, DamageKind::Periodic);
    CHECK_NEAR(a.health(bone), 65.0, 1e-9);
}

// ---------------------------------------------------------------------------
// Claw: an opening strike
// ---------------------------------------------------------------------------

// Check that a dice with enough luck always lands its multiplier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dice_with_enough_luck_always_lands_its_multiplier) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.dice == kInvalidIndex) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    // Enough luck points that the chance passes 100%.
    PlayerModifiers modifiers;
    modifiers.luck = kNeutralSpawnLuck + (1.0 - 0.05) / 0.04 + 1.0;
    a.world.add<PlayerModifiers>(player, modifiers);
    const Entity mob = a.mob({1040, 1000}, 500.0);
    equipPetal(a, player, f.dice, Rarity::Common, {1025, 1000});
    a.step(0.0, f.registry);
    CHECK_NEAR(a.health(mob), 500.0 - kPetalContactExchanges * 5.0 * 35.0, 1e-9);
}

// Check that the luck talent adds its points to a dice roll.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_luck_talent_adds_its_points_to_a_dice_roll) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.dice == kInvalidIndex) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    // The flower's own luck stops just short of a sure 35x; only apex Luck's
    // points carry the chance past 100%.
    const double apex = kLuckSkillBonus[kLadderRarityCount - 1];
    PlayerModifiers modifiers;
    modifiers.luck = kNeutralSpawnLuck + (1.0 - 0.05) / 0.04 - apex + 0.5;
    a.world.add<PlayerModifiers>(player, modifiers);
    a.world.add<PlayerSkillTree>(player);
    a.world.get<PlayerSkillTree>(player).skills.set(SkillId::Luck, kLadderRarityCount - 1);
    const Entity mob = a.mob({1040, 1000}, 500.0);
    equipPetal(a, player, f.dice, Rarity::Common, {1025, 1000});
    a.step(0.0, f.registry);
    CHECK_NEAR(a.health(mob), 500.0 - kPetalContactExchanges * 5.0 * 35.0, 1e-9);
    // Dice-only: the flower's luck, which spawns and drops read, is untouched.
    CHECK_NEAR(a.world.get<PlayerModifiers>(player).luck, modifiers.luck, 1e-12);
}

// Check that the poison talent scales a petal's poison rate and nothing else.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_poison_talent_scales_a_petals_poison_rate_and_nothing_else) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    PlayerModifiers modifiers;
    modifiers.poisonScale = 3.0;
    a.world.add<PlayerModifiers>(player, modifiers);
    const Entity mob = a.mob({1040, 1000}, 500.0);
    equipPetal(a, player, f.venom, Rarity::Common, {1025, 1000});

    a.step(0.0, f.registry);
    const Afflictions& venomed = a.world.get<Afflictions>(mob);
    // 10/s in the JSON, tripled; the duration is the petal's own.
    CHECK_NEAR(venomed.poisonPerSecond, 30.0, 1e-9);
    CHECK_NEAR(venomed.poisonUntilMillis, 2000.0, 1e-9);
    // The direct hit is untouched: that is the Damage talent's.
    const double bite = kPetalContactExchanges * 1.0;
    CHECK_NEAR(a.health(mob), 500.0 - bite, 1e-9);
    a.step(net::kTickMillis, f.registry);
    CHECK_NEAR(a.health(mob), 500.0 - 2.0 * bite - 30.0 * net::kTickSeconds, 1e-6);
}

// Check that the poison talent scales the poison a petal shot leaves.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_poison_talent_scales_the_poison_a_petal_shot_leaves) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;

    Arena a;
    const Entity player = a.player({500, 1000});
    PlayerModifiers modifiers;
    modifiers.poisonScale = 2.5;
    a.world.add<PlayerModifiers>(player, modifiers);
    const Entity mob = a.mob({1000, 1000}, 500.0);
    const Entity shot = spawnShot(a, {1005, 1000}, {1000, 0}, 1.0, 500.0, player, player);
    a.world.get<Projectile>(shot).petalConfigIndex = f.venom;

    a.step(0.0, f.registry);
    CHECK(a.world.has<Afflictions>(mob));
    if (!a.world.has<Afflictions>(mob)) return;
    CHECK_NEAR(a.world.get<Afflictions>(mob).poisonPerSecond, 25.0, 1e-9);
}

// Check that a bean hits harder only while no other player is in view.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bean_hits_harder_only_while_no_other_player_is_in_view) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.bean == kInvalidIndex) return;
    // Check how much damage the target took.
    // Callback time O(T), space O(S) (including step()).
    const auto hitTaken = [&](auto setup) {
        Arena a;
        const Entity player = a.player({1000, 1000});
        const Entity mob = a.mob({1040, 1000}, 500.0);
        equipPetal(a, player, f.bean, Rarity::Common, {1025, 1000});
        setup(a, player);
        a.step(0.0, f.registry);
        return 500.0 - a.health(mob);
    };
    // Check the damage dealt to the target.
    // Callback time O(1), space O(1).
    const double alone = hitTaken([](Arena&, Entity) {});
    // The view is a rectangle centred on the flower, its edge included: a
    // player at the corner is in view, one a unit past the side is not.
    const double halfW = kViewportWidth * 0.5;
    const double halfH = kViewportHeight * 0.5;
    // Check the damage dealt to the target.
    // Callback time O(1), space O(1).
    const double company = hitTaken([&](Arena& a, Entity) { a.player({1000 + halfW, 1000 + halfH}); });
    // Check the damage dealt to the target.
    // Callback time O(1), space O(1).
    const double outOfView = hitTaken([&](Arena& a, Entity) { a.player({1001 + halfW, 1000}); });
    // The flower's own reported view, not the default one.
    // Check the damage dealt to the target.
    // Callback time O(1), space O(1).
    const double narrowView = hitTaken([&](Arena& a, Entity player) {
        a.world.add<PlayerLocation>(player, PlayerLocation{Vec2{400.0, 400.0}});
        a.player({1000, 1300});
    });
    // Check the damage dealt to the target.
    // Callback time O(1), space O(1).
    const double otherRealm = hitTaken([](Arena& a, Entity) {
        const Entity other = a.player({1000, 1100});
        a.world.get<Transform>(other).realm = Realm::Arena;
    });
    // Any other player counts, a PvP opponent too.
    // Check the damage dealt to the target.
    // Callback time O(1), space O(1).
    const double duellist = hitTaken([](Arena& a, Entity player) {
        const Entity other = a.player({1000, 1100});
        a.world.get<Faction>(other).friendlyFireEnabled = true;
        a.world.get<Faction>(player).friendlyFireEnabled = true;
    });
    // Check the damage dealt to the target.
    // Callback time O(1), space O(1).
    const double downed = hitTaken([](Arena& a, Entity) {
        const Entity other = a.player({1000, 1100});
        a.world.add<Dead>(other);
    });
    CHECK_NEAR(alone, kPetalContactExchanges * 5.0 * 2.0, 1e-9);
    CHECK_NEAR(company, kPetalContactExchanges * 5.0, 1e-9);
    CHECK_NEAR(outOfView, alone, 1e-9);
    CHECK_NEAR(narrowView, alone, 1e-9);
    CHECK_NEAR(otherRealm, alone, 1e-9);
    CHECK_NEAR(duellist, kPetalContactExchanges * 5.0, 1e-9);
    CHECK_NEAR(downed, alone, 1e-9);
}

// Check that a group bonus petal hits only its groups mobs harder.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_group_bonus_petal_hits_only_its_groups_mobs_harder) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.clip == kInvalidIndex) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    // Look up the mob.
    // Callback time O(1), space O(1).
    const auto mobOf = [&](Vec2 at, std::uint16_t type) {
        const Entity e = a.mob(at, 500.0);
        a.world.add<MobType>(e, MobType{type, Rarity::Common});
        return e;
    };
    // In the group, however lightly it is weighted there: 10 x 3.
    const Entity member = mobOf({1040, 1000}, f.cpp);
    equipPetal(a, player, f.clip, Rarity::Common, {1025, 1000});
    // Outside it: the plain 10.
    const Entity outsider = mobOf({3040, 1000}, f.grunt);
    equipPetal(a, player, f.clip, Rarity::Common, {3025, 1000});
    a.step(0.0, f.registry);
    CHECK_NEAR(a.health(member), 500.0 - kPetalContactExchanges * 30.0, 1e-9);
    CHECK_NEAR(a.health(outsider), 500.0 - kPetalContactExchanges * 10.0, 1e-9);
}

// Check that a bonus group no mob lists refuses the load.
// Time O(bytes + T), space O(S) (including loadFixtureContent() and tempDir()).
TEST(a_bonus_group_no_mob_lists_refuses_the_load) {
    ContentRegistry registry;
    std::string error;
    const bool ok = test::loadFixtureContent(registry, testsupport::tempDir("flix_bonus_group"),
        R"({"grunt":{"name":"Grunt","health":10,"damage":5,"size":1,"speed":0.2,"groups":["garden"]}})",
        R"({"clip":{"name":"Clip","damage":10,"health":10,"size":1,"bonusMobGroup":"computr"}})",
        error);
    CHECK(!ok);
    CHECK(error.find("computr") != std::string::npos);
}

// Check that a claw adds its bonus only while the victim is above eighty percent.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_claw_adds_its_bonus_only_while_the_victim_is_above_eighty_percent) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.clawy == kInvalidIndex) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1040, 1000}, 500.0);
    equipPetal(a, player, f.clawy, Rarity::Common, {1025, 1000});

    // Fresh: the claw's 5 plus its 100.
    a.step(0.0, f.registry);
    CHECK_NEAR(a.health(mob), 395.0, 1e-9);
    // That blow took it to 79%, so from here on it is an ordinary 5.
    a.step(net::kTickMillis, f.registry);
    CHECK_NEAR(a.health(mob), 390.0, 1e-9);

    // ABOVE, not at: a victim sitting exactly on 80% gets no bonus.
    Arena b;
    const Entity flower = b.player({1000, 1000});
    const Entity worn = b.mob({1040, 1000}, 500.0);
    b.world.get<Health>(worn).current = 400.0;
    equipPetal(b, flower, f.clawy, Rarity::Common, {1025, 1000});
    b.step(0.0, f.registry);
    CHECK_NEAR(b.health(worn), 395.0, 1e-9);
}

// Check that a claws bonus climbs the damage ladder and takes the petal talent.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_claws_bonus_climbs_the_damage_ladder_and_takes_the_petal_talent) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.clawy == kInvalidIndex) return;

    CHECK_NEAR(f.registry.petalStats(f.clawy, Rarity::Common).critDamage, 100.0, 1e-9);
    CHECK_NEAR(f.registry.petalStats(f.clawy, Rarity::Rare).critDamage,
               100.0 * petalStatScale(Rarity::Rare), 1e-9);
    CHECK_NEAR(f.registry.petalStats(f.plain, Rarity::Rare).critDamage, 0.0, 1e-12);

    Arena a;
    const Entity player = a.player({1000, 1000});
    PlayerModifiers modifiers;
    modifiers.petalDamageScale = 2.0;
    a.world.add<PlayerModifiers>(player, modifiers);
    const Entity mob = a.mob({1040, 1000}, 1000.0);
    equipPetal(a, player, f.clawy, Rarity::Common, {1025, 1000});
    a.step(0.0, f.registry);
    CHECK_NEAR(a.health(mob), 1000.0 - (5.0 + 100.0) * 2.0, 1e-9);
}

// Check that a claw opens on a fresh leech off its shared pool.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_claw_opens_on_a_fresh_leech_off_its_shared_pool) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.clawy == kInvalidIndex) return;

    // The bead the claw touches mirrors the pool, but the question is asked of
    // the pool itself: a leech whose head is worn down is not fresh anywhere.
    Arena a;
    const std::vector<Entity> chain = sharedChain(a, 3, 500.0);
    a.world.get<Health>(chain[0]).current = 300.0;
    const Entity player = a.player({1120, 1100});
    equipPetal(a, player, f.clawy, Rarity::Common, {1120, 1025});
    a.step(0.0, f.registry);
    CHECK_NEAR(a.health(chain[0]), 295.0, 1e-9);
}

// ---------------------------------------------------------------------------
// Fang: lifesteal
// ---------------------------------------------------------------------------

// Check that a fang heals its flower a fraction of what the hit took off.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_fang_heals_its_flower_a_fraction_of_what_the_hit_took_off) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.fangy == kInvalidIndex) return;

    Arena a;
    const Entity player = a.player({1000, 1000});
    a.world.get<Health>(player).current = 50.0;
    const Entity mob = a.mob({1040, 1000}, 500.0);
    equipPetal(a, player, f.fangy, Rarity::Common, {1025, 1000});

    a.step(0.0, f.registry);
    // Each of the tick's exchanges feeds it.
    const double swung = kPetalContactExchanges * 15.0;
    CHECK_NEAR(a.health(mob), 500.0 - swung, 1e-9);
    CHECK_NEAR(a.health(player), 50.0 + swung * 0.35, 1e-9);

    // What the bar LOST, not what was swung: finishing a mob with 4 left
    // drinks 4's worth.
    a.world.get<Health>(mob).current = 4.0;
    a.step(net::kTickMillis, f.registry);
    CHECK(a.world.has<Dead>(mob));
    CHECK_NEAR(a.health(player), 50.0 + swung * 0.35 + 4.0 * 0.35, 1e-9);
}

// Check that a fang heals nothing through armor a lockout or a full bar.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_fang_heals_nothing_through_armor_a_lockout_or_a_full_bar) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.fangy == kInvalidIndex) return;

    // Armour heavier than the swing: nothing came off, nothing comes back.
    {
        Arena a;
        const Entity player = a.player({1000, 1000});
        a.world.get<Health>(player).current = 50.0;
        const Entity mob = a.mob({1040, 1000}, 500.0);
        a.world.add<Armor>(mob, Armor{20.0});
        equipPetal(a, player, f.fangy, Rarity::Common, {1025, 1000});
        a.step(0.0, f.registry);
        CHECK_NEAR(a.health(mob), 500.0, 1e-9);
        CHECK_NEAR(a.health(player), 50.0, 1e-9);
    }
    // A dandelion's lockout stops this heal as it stops every other.
    {
        Arena a;
        const Entity player = a.player({1000, 1000});
        a.world.get<Health>(player).current = 50.0;
        a.combat.applyNoHeal(a.world, player, 10000.0, 0.0);
        const Entity mob = a.mob({1040, 1000}, 500.0);
        equipPetal(a, player, f.fangy, Rarity::Common, {1025, 1000});
        a.step(0.0, f.registry);
        CHECK_NEAR(a.health(mob), 500.0 - kPetalContactExchanges * 15.0, 1e-9);
        CHECK_NEAR(a.health(player), 50.0, 1e-9);
    }
    // And a full bar stays exactly full.
    {
        Arena a;
        const Entity player = a.player({1000, 1000});
        const Entity mob = a.mob({1040, 1000}, 500.0);
        equipPetal(a, player, f.fangy, Rarity::Common, {1025, 1000});
        a.step(0.0, f.registry);
        CHECK_NEAR(a.health(mob), 500.0 - kPetalContactExchanges * 15.0, 1e-9);
        CHECK_NEAR(a.health(player), 100.0, 1e-9);
    }
}

// Check that a claw and a fang work on a duellist too.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_claw_and_a_fang_work_on_a_duellist_too) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (f.clawy == kInvalidIndex || f.fangy == kInvalidIndex) return;

    for (const bool claw : {true, false}) {
        Arena a;
        const Entity attacker = a.player({1000, 1000});
        const Entity victim = a.player({1200, 1000});
        a.world.get<Faction>(attacker).friendlyFireEnabled = true;
        a.world.get<Faction>(victim).friendlyFireEnabled = true;
        a.world.get<Health>(attacker).current = 50.0;
        a.world.get<Health>(victim).max = 1000.0;
        a.world.get<Health>(victim).current = 1000.0;
        equipPetal(a, attacker, claw ? f.clawy : f.fangy, Rarity::Common, {1180, 1000});

        a.step(0.0, f.registry);
        if (claw) {
            CHECK_NEAR(a.health(victim), 1000.0 - 105.0, 1e-9);
            CHECK_NEAR(a.health(attacker), 50.0, 1e-9);
        } else {
            CHECK_NEAR(a.health(victim), 1000.0 - 15.0, 1e-9);
            CHECK_NEAR(a.health(attacker), 50.0 + 15.0 * 0.35, 1e-9);
        }
    }
}

// ---------------------------------------------------------------------------
// Cotton: a hit on the flower lands on the cotton first
// ---------------------------------------------------------------------------

namespace {

/// A cotton on `flower`'s ring, as the petal system spawns one: a petal the
/// flower's loadout lists, marked to soak. No body, so nothing else in the
/// arena reaches it except through the flower.
/// Wear the cotton.
/// Time O(1), space O(1) (amortized).
Entity wearCotton(Arena& a, Entity flower, double health, std::uint8_t slot = 0) {
    if (!a.world.has<Loadout>(flower)) a.world.add<Loadout>(flower);
    const Entity e = a.world.create();
    a.world.add<PetalTag>(e);
    PetalInstance instance;
    instance.owner = flower;
    instance.slot = slot;
    instance.soaksOwnerDamage = true;
    a.world.add<PetalInstance>(e, instance);
    a.world.add<Transform>(e, Transform{a.world.get<Transform>(flower).position, 0.0});
    a.world.add<Health>(e, Health{health, health, 0.0, 0.0});
    a.world.add<Faction>(e, Faction{Team::Players, false});
    a.world.get<Loadout>(flower).spawned.push_back(e);
    return e;
}

} // namespace

// ---------------------------------------------------------------------------
// Nazar: a hit on the flower pays a charge and lands at 2%
// ---------------------------------------------------------------------------

namespace {

constexpr int kNazarCharges = 3;
constexpr double kNazarHitScale = 0.02;

/// A nazar on `flower`'s ring, as the petal system spawns one: no health pool,
/// a handful of charges.
/// Wear the nazar.
/// Time O(1), space O(1) (amortized).
Entity wearNazar(Arena& a, Entity flower, std::uint8_t charges = kNazarCharges) {
    if (!a.world.has<Loadout>(flower)) a.world.add<Loadout>(flower);
    const Entity e = a.world.create();
    a.world.add<PetalTag>(e);
    PetalInstance instance;
    instance.owner = flower;
    instance.wardHitScale = kNazarHitScale;
    instance.charges = charges;
    a.world.add<PetalInstance>(e, instance);
    a.world.add<Transform>(e, Transform{a.world.get<Transform>(flower).position, 0.0});
    a.world.add<Faction>(e, Faction{Team::Players, false});
    a.world.get<Loadout>(flower).spawned.push_back(e);
    return e;
}

// Find the charges on the target.
// Time O(1), space O(1).
int chargesOn(Arena& a, Entity nazar) { return a.world.get<PetalInstance>(nazar).charges; }

} // namespace

// Check that a nazar lands a hit at two percent for one charge until it has none.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_nazar_lands_a_hit_at_two_percent_for_one_charge_until_it_has_none) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1100, 1000}, 100.0);
    const Entity nazar = wearNazar(a, player);

    double expected = 100.0;
    for (int spent = 1; spent <= kNazarCharges; ++spent) {
        const DamageResult hit =
            a.combat.applyDamage(a.world, player, mob, 10.0, 1000.0 * spent);
        CHECK(!hit.refused);
        expected -= 10.0 * kNazarHitScale;
        CHECK_NEAR(a.health(player), expected, 1e-9);
        CHECK_EQ(chargesOn(a, nazar), kNazarCharges - spent);
    }

    // Flat, it wards nothing, and the hit lands whole.
    a.combat.applyDamage(a.world, player, mob, 10.0, 9000.0);
    CHECK_NEAR(a.health(player), expected - 10.0, 1e-9);
    CHECK_EQ(chargesOn(a, nazar), 0);
}

// Check that a nazars cut lightens what the shield and the cotton behind it catch.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_nazars_cut_lightens_what_the_shield_and_the_cotton_behind_it_catch) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1100, 1000}, 100.0);
    wearNazar(a, player);
    a.world.add<ShieldState>(player);
    a.world.get<ShieldState>(player).amount = 50.0;

    a.combat.applyDamage(a.world, player, mob, 100.0, 1000.0);
    CHECK_NEAR(a.world.get<ShieldState>(player).amount, 50.0 - 100.0 * kNazarHitScale, 1e-9);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
}

// Check that a second nazar is more charges and not a deeper cut.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_second_nazar_is_more_charges_and_not_a_deeper_cut) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1100, 1000}, 100.0);
    const Entity first = wearNazar(a, player, 1);
    const Entity second = wearNazar(a, player);

    a.combat.applyDamage(a.world, player, mob, 10.0, 1000.0);
    CHECK_NEAR(a.health(player), 100.0 - 10.0 * kNazarHitScale, 1e-9);
    CHECK_EQ(chargesOn(a, first), 0);
    CHECK_EQ(chargesOn(a, second), kNazarCharges);

    // The first is flat, so the second answers the next hit.
    a.combat.applyDamage(a.world, player, mob, 10.0, 2000.0);
    CHECK_NEAR(a.health(player), 100.0 - 20.0 * kNazarHitScale, 1e-9);
    CHECK_EQ(chargesOn(a, second), kNazarCharges - 1);
}

// Check that a nazar pays nothing for a drip or for a hit that never lands.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_nazar_pays_nothing_for_a_drip_or_for_a_hit_that_never_lands) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1100, 1000}, 100.0);
    const Entity nazar = wearNazar(a, player);

    // A drip lands whole and costs no charge.
    a.combat.applyDamage(a.world, player, mob, 1.0, 1000.0, DamageKind::Poison);
    CHECK_NEAR(a.health(player), 99.0, 1e-9);
    CHECK_EQ(chargesOn(a, nazar), kNazarCharges);

    // Armour that stops the hit outright leaves nothing to ward.
    a.world.add<Armor>(player, Armor{50.0});
    a.combat.applyDamage(a.world, player, mob, 10.0, 2000.0);
    CHECK_NEAR(a.health(player), 99.0, 1e-9);
    CHECK_EQ(chargesOn(a, nazar), kNazarCharges);
}

// Check that a cotton takes a hit in its flowers place and the overflow passes.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_cotton_takes_a_hit_in_its_flowers_place_and_the_overflow_passes) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1100, 1000}, 100.0);
    const Entity cotton = wearCotton(a, player, 2.0);

    const DamageResult hit = a.combat.applyDamage(a.world, player, mob, 10.0, 1000.0);
    CHECK(!hit.refused);
    CHECK_NEAR(hit.applied, 8.0, 1e-9);
    CHECK_NEAR(a.health(player), 92.0, 1e-9);
    // The cotton took its 2 as an ordinary blow, and broke doing it.
    CHECK_NEAR(a.health(cotton), 0.0, 1e-9);
    CHECK(a.world.has<Dead>(cotton));

    // Broken, it catches nothing more.
    a.combat.applyDamage(a.world, player, mob, 10.0, 2000.0);
    CHECK_NEAR(a.health(player), 82.0, 1e-9);
}

// Check that a cotton that catches the whole hit spares the flower but opens its window.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_cotton_that_catches_the_whole_hit_spares_the_flower_but_opens_its_window) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1100, 1000}, 100.0);
    const Entity cotton = wearCotton(a, player, 20.0);

    const DamageResult hit = a.combat.applyDamage(a.world, player, mob, 10.0, 1000.0);
    CHECK(!hit.refused);
    CHECK_NEAR(hit.applied, 0.0, 1e-12);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    CHECK_NEAR(a.health(cotton), 10.0, 1e-9);
    // The petal visibly took it; the flower did not.
    CHECK(a.world.get<Health>(cotton).flashUntilMillis > 1000.0);
    CHECK_NEAR(a.world.get<Health>(player).flashUntilMillis, 0.0, 1e-12);
    // But the flower was hit, and is owed the window a hit buys -- or a mob
    // touching it would take the cotton apart on consecutive ticks.
    CHECK_NEAR(a.world.get<Health>(player).hitCooldownUntilMillis, 1000.0 + kPostHitInvulnerabilityMillis, 1e-9);
    CHECK(a.combat.applyDamage(a.world, player, mob, 10.0, 999.0 + kPostHitInvulnerabilityMillis).refused);
    CHECK_NEAR(a.health(cotton), 10.0, 1e-9);
}

// Check that a cotton catches drips too but not a dodged blow.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_cotton_catches_drips_too_but_not_a_dodged_blow) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1100, 1000}, 100.0);
    const Entity cotton = wearCotton(a, player, 20.0);

    // Every kind lands on it first, poison included.
    a.combat.applyDamage(a.world, player, mob, 6.0, 1000.0, DamageKind::Poison);
    a.combat.applyDamage(a.world, player, mob, 6.0, 1100.0, DamageKind::Periodic);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    CHECK_NEAR(a.health(cotton), 8.0, 1e-9);

    PlayerModifiers modifiers;
    modifiers.evasion = 1.0;
    a.world.add<PlayerModifiers>(player, modifiers);
    CHECK(a.combat.applyDamage(a.world, player, mob, 10.0, 1200.0).dodged);
    CHECK_NEAR(a.health(cotton), 8.0, 1e-9);
}

// Check that a cotton catches what the shield let through.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_cotton_catches_what_the_shield_let_through) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1100, 1000}, 100.0);
    a.world.add<ShieldState>(player, ShieldState{6.0});
    const Entity cotton = wearCotton(a, player, 20.0);
    a.combat.applyDamage(a.world, player, mob, 10.0, 1000.0);
    CHECK_NEAR(a.health(cotton), 16.0, 1e-9);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
}

// Check that a cotton sits behind the sponge and catches its repayment.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_cotton_sits_behind_the_sponge_and_catches_its_repayment) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    // Far enough that the ticks below are no contact of its own.
    const Entity mob = a.mob({4000, 1000}, 100.0);
    PlayerModifiers modifiers;
    modifiers.spongeDamageDurationMillis = 1000.0;
    modifiers.hasSponge = true;
    a.world.add<PlayerModifiers>(player, modifiers);
    const Entity cotton = wearCotton(a, player, 20.0);

    // The sponge defers the whole blow; the cotton is not touched up front.
    a.combat.applyDamage(a.world, player, mob, 10.0, 1000.0);
    CHECK_NEAR(a.health(cotton), 20.0, 1e-9);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    CHECK_NEAR(a.world.get<SpongeDamageState>(player).effects[0].remainingDamage, 10.0, 1e-9);

    // Each tick's repayment lands on the cotton instead of the flower.
    a.step(1000.0 + 2.0 * net::kTickMillis);
    CHECK_NEAR(a.health(cotton), 20.0 - 10.0 * net::kTickSeconds, 1e-9);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
}

// Check that two cottons each take what they can before the flower does.
// Time O(T), space O(S) (including applyDamage()).
TEST(two_cottons_each_take_what_they_can_before_the_flower_does) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1100, 1000}, 100.0);
    const Entity first = wearCotton(a, player, 3.0, 0);
    const Entity second = wearCotton(a, player, 3.0, 1);
    // A second instance in the FIRST slot is the same shared pool mirrored,
    // and must not be spent a second time.
    const Entity mirror = wearCotton(a, player, 3.0, 0);

    a.combat.applyDamage(a.world, player, mob, 10.0, 1000.0);
    CHECK_NEAR(a.health(first), 0.0, 1e-9);
    CHECK_NEAR(a.health(second), 0.0, 1e-9);
    CHECK_NEAR(a.health(mirror), 3.0, 1e-9);
    CHECK_NEAR(a.health(player), 96.0, 1e-9);
}

// Check that a mob biting a flower bites its cotton first.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_biting_a_flower_bites_its_cotton_first) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1030, 1000}, 100.0);
    a.world.add<ContactDamage>(mob, ContactDamage{10.0, 0.0});
    const Entity cotton = wearCotton(a, player, 25.0);

    a.step(0.0);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    CHECK_NEAR(a.health(cotton), 15.0, 1e-9);
}

// Check that a mob bites a loose petal on its own interval and the petal swings at nothing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_bites_a_loose_petal_on_its_own_interval_and_the_petal_swings_at_nothing) {
    Arena arena;
    const Entity owner = arena.player({-1000, 0});
    // The movement pass leaves a mob flush against a loose petal, never
    // overlapping it, so the wax is put exactly at the sum of the two radii.
    const Entity mob = arena.mob({0, 0}, 100.0);
    arena.world.add<ContactDamage>(mob, ContactDamage{7.0, 500.0});
    const Entity wax = arena.actor({50.0, 0}, 30.0, 1000.0, Team::Players, kLoosePetalMass);
    arena.world.add<PetalTag>(wax);
    PetalInstance instance;
    instance.owner = owner;
    arena.world.add<PetalInstance>(wax, instance);
    arena.world.add<LoosePetal>(wax);

    // One bite. Had the wax swung as a ring petal does -- a zero-damage swing,
    // its default knockback making it a hit -- it would also have paid the
    // mob's 7 back as recoil (986 here), and shoved the mob.
    arena.step(1000.0);
    CHECK_NEAR(arena.health(wax), 993.0, 1e-9);
    CHECK_NEAR(arena.health(mob), 100.0, 1e-9);
    CHECK(!arena.world.has<Knockback>(mob));

    // Paced by the mob's own contact interval, not every tick of contact.
    arena.step(1040.0);
    CHECK_NEAR(arena.health(wax), 993.0, 1e-9);
    arena.step(1500.0);
    CHECK_NEAR(arena.health(wax), 986.0, 1e-9);

    // Clear of it -- past the flush slack -- the mob bites nothing.
    arena.world.get<Transform>(wax).position = {52.0, 0};
    arena.step(2100.0);
    CHECK_NEAR(arena.health(wax), 986.0, 1e-9);
}

// Check that a moon hits the mobs pressed against it and pays only their bites.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_moon_hits_the_mobs_pressed_against_it_and_pays_only_their_bites) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;
    Arena arena;
    const Entity owner = arena.player({-1000, 0});
    // Flush against the mob, as the movement pass leaves the two.
    const Entity mob = arena.mob({0, 0}, 100.0);
    arena.world.add<ContactDamage>(mob, ContactDamage{7.0, 500.0});
    const Entity moon = arena.actor({50.0, 0}, 30.0, 1000.0, Team::Players, kLoosePetalMass);
    arena.world.add<PetalTag>(moon);
    PetalInstance instance;
    instance.owner = owner;
    instance.configIndex = f.moon;
    arena.world.add<PetalInstance>(moon, instance);
    arena.world.add<LoosePetal>(moon);
    arena.world.add<RingAnchor>(moon);

    // Unlike wax it swings, at its own damage -- and the mob's one bite is all
    // it pays: no recoil on top, which would have left it at 986.
    arena.step(1000.0, f.registry);
    CHECK_NEAR(arena.health(mob), 90.0, 1e-9);
    CHECK_NEAR(arena.health(moon), 993.0, 1e-9);

    // A flower pressed against it is shoved by the movement pass and never
    // hit -- even a duellist its owner's ring would be allowed to hit.
    const Entity rival = arena.player({90.0, 0});
    arena.world.get<Faction>(rival).friendlyFireEnabled = true;
    arena.world.get<Faction>(owner).friendlyFireEnabled = true;
    arena.step(1100.0, f.registry);
    CHECK_NEAR(arena.health(rival), 100.0, 1e-9);
}

// Check that an eternal or above breaks a moon in one hit whatever its health.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_eternal_or_above_breaks_a_moon_in_one_hit) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;
    enum class By { Body, Shot, Pet };
    // What one hit from a mob of this tier leaves of a moon with a billion health.
    const auto left = [&](Rarity tier, By by) {
        Arena arena;
        const Entity owner = arena.player({-1000, 0});
        const Entity mob = arena.mob({by == By::Shot ? 5000.0 : 0.0, 0}, 1e12);
        arena.world.add<MobType>(mob, MobType{0, tier, 1.0});
        const Entity moon = arena.actor({50.0, 0}, 30.0, 1e9, Team::Players, 1.0);
        arena.world.add<PetalTag>(moon);
        PetalInstance instance;
        instance.owner = owner;
        instance.configIndex = f.moon;
        arena.world.add<PetalInstance>(moon, instance);
        arena.world.add<LoosePetal>(moon);
        arena.world.add<RingAnchor>(moon);
        Entity source = mob;
        if (by == By::Body) {
            // Through the contact pass itself.
            arena.world.add<ContactDamage>(mob, ContactDamage{7.0, 500.0});
            arena.step(1000.0, f.registry);
            return arena.health(moon);
        }
        if (by == By::Shot) {
            source = arena.world.create();
            Projectile shot;
            shot.owner = mob;
            arena.world.add<Projectile>(source, shot);
            arena.world.add<Faction>(source, Faction{Team::Hostiles, false});
        } else {
            // Somebody else's pet is no boss.
            Pet pet;
            pet.owner = arena.player({-2000, 0});
            arena.world.add<Pet>(mob, pet);
        }
        arena.combat.applyDamage(arena.world, moon, source, 7.0, 1000.0, DamageKind::Direct);
        return arena.health(moon);
    };
    for (const Rarity tier : {Rarity::Eternal, Rarity::Apex, Rarity::Universal}) {
        CHECK(left(tier, By::Body) <= 0.0);
        CHECK(left(tier, By::Shot) <= 0.0);
        CHECK(left(tier, By::Pet) > 9e8);
    }
    // A super still has to chew through it.
    CHECK(left(Rarity::Super, By::Body) > 9e8);
    CHECK(left(Rarity::Super, By::Shot) > 9e8);
}

// Check that a colony shares a hit only with the termites in reach of the struck one.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_colony_shares_a_hit_only_with_the_termites_in_reach_of_the_struck_one) {
    // Two common termites are connected within 100 units of each other, and a
    // hit reaches only the ones connected to the struck termite ITSELF: A-B
    // and B-C are 90 apart, so a hit on A is shared with B and not with C,
    // which is 180 from A -- no chaining through B. D, 600 away, takes
    // nothing either. Every share is the attacker's hit on that termite: it
    // is on that termite's own ledger. The reach grows with RARITY as a body does
    // (a rare one reaches 100 x kMobSizeScale[rare] / kMobSizeScale[common],
    // about 163) and not with the body: a rare termite connects to a common
    // one 150 away that could not have reached it, while a common termite
    // three times the usual size reaches no further than any other.
    Arena arena;
    const Entity player = arena.player({0, 0});
    // Get the termite.
    // Callback time O(1), space O(1).
    const auto termite = [&](Vec2 at, Rarity rarity, double radius = 20.0) {
        const Entity e = arena.mob(at, 100, 0.0, radius);
        MobType type;
        type.rarity = rarity;
        arena.world.add<MobType>(e, type);
        arena.world.add<ColonyMember>(e);
        return e;
    };
    const Entity a = termite({0, 500}, Rarity::Common);
    const Entity b = termite({90, 500}, Rarity::Common);
    const Entity c = termite({180, 500}, Rarity::Common);
    const Entity d = termite({780, 500}, Rarity::Common);
    const Entity rare = termite({0, 1500}, Rarity::Rare);
    const Entity common = termite({150, 1500}, Rarity::Common);
    const Entity bulky = termite({0, 2500}, Rarity::Common, 60.0);
    const Entity beside = termite({150, 2500}, Rarity::Common);

    arena.combat.applyDamage(arena.world, a, player, 30.0, 1000.0);
    CHECK_NEAR(arena.health(a), 85.0, 1e-9);
    CHECK_NEAR(arena.health(b), 85.0, 1e-9);
    CHECK_NEAR(arena.health(c), 100.0, 1e-9);
    CHECK_NEAR(arena.health(d), 100.0, 1e-9);
    CHECK_NEAR(arena.health(rare), 100.0, 1e-9);
    const Bounty& shared = arena.world.get<Bounty>(b);
    CHECK_EQ(shared.contributors().size(), std::size_t(1));
    if (!shared.contributors().empty()) {
        CHECK(shared.contributors()[0].player == player);
        CHECK_NEAR(shared.contributors()[0].damage, 15.0, 1e-9);
    }
    CHECK(arena.world.get<Bounty>(c).contributors().empty());

    arena.combat.applyDamage(arena.world, common, player, 20.0, 2000.0);
    CHECK_NEAR(arena.health(common), 90.0, 1e-9);
    CHECK_NEAR(arena.health(rare), 90.0, 1e-9);

    arena.combat.applyDamage(arena.world, bulky, player, 20.0, 3000.0);
    CHECK_NEAR(arena.health(bulky), 80.0, 1e-9);
    CHECK_NEAR(arena.health(beside), 100.0, 1e-9);

    // A straggler takes its hit alone.
    arena.combat.applyDamage(arena.world, d, player, 30.0, 4000.0);
    CHECK_NEAR(arena.health(d), 70.0, 1e-9);
    CHECK_NEAR(arena.health(a), 85.0, 1e-9);
}

// Check that a colony shares every hit evenly and a lone termite does not.
// Time O(entities + T), space O(S) (including applyDamage()).
TEST(a_colony_shares_every_hit_evenly_and_a_lone_termite_does_not) {
    // A termite in a dungeon takes a third of a 30-point hit and so do the
    // other two; the nest outside is credited for the whole swing. A mob
    // that is not of the colony takes the hit alone.
    Arena arena;
    const Entity player = arena.player({0, 0});
    const Entity nest = arena.mob({5000, 0}, 750, 0);
    arena.world.add<DungeonEntrance>(nest);
    std::vector<Entity> colony;
    for (int i = 0; i < 3; ++i) {
        const Entity termite = arena.mob({100.0 + 50.0 * i, 0}, 100);
        arena.world.add<DungeonDweller>(termite, DungeonDweller{nest});
        arena.world.add<ColonyMember>(termite);
        colony.push_back(termite);
    }
    {
        DungeonEntrance& door = arena.world.get<DungeonEntrance>(nest);
        door.claimed = true;
        door.broodHealth = 300;
    }

    const DamageResult hit = arena.combat.applyDamage(arena.world, colony[0], player, 30.0, 1000.0);
    CHECK(!hit.refused);
    CHECK_NEAR(hit.applied, 30.0, 1e-9);
    for (const Entity termite : colony) CHECK_NEAR(arena.health(termite), 90.0, 1e-9);
    // The nest's ledger holds the whole swing, scaled to its own health.
    const Bounty& ledger = arena.world.get<Bounty>(nest);
    CHECK_EQ(ledger.contributors().size(), std::size_t(1));
    if (!ledger.contributors().empty()) CHECK_NEAR(ledger.contributors()[0].damage, 30.0 * 750 / 300, 1e-9);

    // Shares that kill: each member dies on its own share, and the ones
    // already dead drop out of the split.
    arena.world.get<Health>(colony[2]).current = 5.0;
    arena.combat.applyDamage(arena.world, colony[0], player, 30.0, 2000.0);
    CHECK(arena.world.has<Dead>(colony[2]));
    CHECK_NEAR(arena.health(colony[0]), 80.0, 1e-9);
    arena.combat.applyDamage(arena.world, colony[1], player, 20.0, 3000.0);
    CHECK_NEAR(arena.health(colony[0]), 70.0, 1e-9);
    CHECK_NEAR(arena.health(colony[1]), 70.0, 1e-9);

    const Entity loner = arena.mob({-300, 0}, 100);
    arena.combat.applyDamage(arena.world, loner, player, 30.0, 4000.0);
    CHECK_NEAR(arena.health(loner), 70.0, 1e-9);

    // Armour blunts the hit ONCE, before it is shared: two termites wearing 4
    // each take (24 - 4) / 2 apiece, not (12 - 4) each. Per share, a colony
    // big enough would shrug off every hit in the game.
    arena.world.add<Armor>(colony[0], Armor{4.0});
    arena.world.add<Armor>(colony[1], Armor{4.0});
    arena.combat.applyDamage(arena.world, colony[0], player, 24.0, 5000.0);
    CHECK_NEAR(arena.health(colony[0]), 60.0, 1e-9);
    CHECK_NEAR(arena.health(colony[1]), 60.0, 1e-9);
}


// ---------------------------------------------------------------------------
// The termite petals
// ---------------------------------------------------------------------------

namespace {

/// A wild mob's shot, parked where a petal will reach it.
/// Get the hostile shot.
/// Time O(1), space O(1).
Entity hostileShot(Arena& a, Entity mob, Vec2 at, double health) {
    const Entity e = a.world.create();
    a.world.add<ProjectileTag>(e);
    a.world.add<Transform>(e, Transform{at, 0.0});
    a.world.add<Motion>(e);
    a.world.add<Body>(e, Body{6.0, 1.0});
    a.world.add<Health>(e, Health{health, health, 0.0, 0.0});
    a.world.add<Faction>(e, Faction{Team::Hostiles, false});
    a.world.add<HitCooldowns>(e);
    Projectile projectile;
    projectile.owner = mob;
    projectile.creditTo = mob;
    projectile.remainingDistance = 1000.0;
    projectile.lastPosition = at;
    a.world.add<Projectile>(e, projectile);
    return e;
}

/// What one tick of a petal touching a fresh 10000-HP shot takes off it.
/// Identify the source of the shot loss.
/// Time O(T), space O(S) (including fixture() and step()).
double shotLossFrom(std::uint16_t petal) {
    const Fixture& f = fixture();
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({3000, 3000}, 100.0);
    const Entity shot = hostileShot(a, mob, {1100, 1000}, 10000.0);
    equipPetal(a, player, petal, Rarity::Common, {1100, 1000});
    a.step(1000.0, f.registry);
    return 10000.0 - a.health(shot);
}

} // namespace

// Check that a petal in another flowers volley hits only the shots it can damage.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_in_another_flowers_volley_hits_only_the_shots_it_can_damage) {
    // The melee pass asks once per flower's shots whether a source can damage
    // any of them, and steps over the lot when it cannot. Bob's two shots sit
    // on alice's petal: a plain one first, which her petal cannot touch, then
    // one flagged for the ring, which it can. A pass that judged bob by his
    // first shot would leave the flagged one whole. The petal has no health,
    // so neither shot can hit it back and only the petal decides.
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;
    Arena a;
    const Entity alice = a.player({1000, 1000});
    const Entity bob = a.player({3000, 1000});
    const Entity plain =
        spawnDurableShot(a, {1100, 1000}, {0, 0}, 1.0, 500.0, bob, bob, 100.0);
    const Entity flagged =
        spawnDurableShot(a, {1102, 1000}, {0, 0}, 1.0, 500.0, bob, bob, 100.0);
    a.world.get<Faction>(flagged).friendlyFireEnabled = true;
    equipPetal(a, alice, f.plain, Rarity::Common, {1100, 1000});

    a.step(1000.0, f.registry);
    CHECK(a.health(flagged) < 100.0);
    CHECK_NEAR(a.health(plain), 100.0, 1e-9);
}

// Check that a plank hits a shot twenty times as hard as a mob.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_plank_hits_a_shot_twenty_times_as_hard_as_a_mob) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;
    // Against a mob it is an ordinary 18, traded kPetalContactExchanges times.
    {
        Arena a;
        const Entity player = a.player({1000, 1000});
        const Entity mob = a.mob({1100, 1000}, 1000.0);
        equipPetal(a, player, f.plank, Rarity::Common, {1100, 1000});
        a.step(1000.0, f.registry);
        CHECK_NEAR(a.health(mob), 1000.0 - kPetalContactExchanges * 18.0, 1e-9);
    }
    // Against a shot, 20x -- where a plain petal of the same damage is not.
    CHECK(shotLossFrom(f.plank) >= 18.0 * 20.0 - 1e-9);
    CHECK(shotLossFrom(f.plain) < 18.0 * 20.0);
}

// Check that a basil and a mob pass through each other.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_basil_and_a_mob_pass_through_each_other) {
    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;
    CHECK(f.registry.petal(f.basil).ignoresMobs);
    // The flag rides the instance (petals.cpp sets it at spawn); this
    // hand-built one is given it the same way.
    // Equip the test petal on the player.
    // Callback time O(1), space O(1).
    const auto wear = [&](Arena& a, Entity player, std::uint16_t config, Vec2 at) {
        const Entity petal = equipPetal(a, player, config, Rarity::Common, at);
        a.world.add<Health>(petal, Health{15.0, 15.0, 0.0, 0.0});
        a.world.get<PetalInstance>(petal).ignoresMobs = f.registry.petal(config).ignoresMobs;
        return petal;
    };

    // Sitting on a mob: neither hurts the other. A plain petal in its place
    // hits, so the overlap is real.
    {
        Arena a;
        const Entity player = a.player({1000, 1000});
        const Entity mob = a.mob({1100, 1000}, 1000.0);
        const Entity basil = wear(a, player, f.basil, {1100, 1000});
        a.step(1000.0, f.registry);
        CHECK_NEAR(a.health(mob), 1000.0, 1e-9);
        CHECK_NEAR(a.health(basil), 15.0, 1e-9);
        CHECK(!CombatSystem::canDamage(a.world, basil, mob));
        CHECK(!CombatSystem::canDamage(a.world, mob, basil));
    }
    {
        Arena a;
        const Entity player = a.player({1000, 1000});
        const Entity mob = a.mob({1100, 1000}, 1000.0);
        wear(a, player, f.plain, {1100, 1000});
        a.step(1000.0, f.registry);
        CHECK_NEAR(a.health(mob), 1000.0 - kPetalContactExchanges * 10.0, 1e-9);
    }

    // A mob's shot flies through it, and it does not swing at the shot.
    {
        Arena a;
        const Entity player = a.player({1000, 1000});
        const Entity mob = a.mob({3000, 3000}, 100.0);
        const Entity shot = hostileShot(a, mob, {1100, 1000}, 50.0);
        a.world.get<Projectile>(shot).damage = 10.0;
        const Entity basil = wear(a, player, f.basil, {1100, 1000});
        a.step(1000.0, f.registry);
        CHECK(a.world.isAlive(shot));
        CHECK_NEAR(a.health(shot), 50.0, 1e-9);
        CHECK_NEAR(a.health(basil), 15.0, 1e-9);
    }
}

// Check that a tomato grows a base hit a second up to fourteen.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_tomato_grows_a_base_hit_a_second_up_to_fourteen) {
    const auto& growth = fixture().registry.petal(fixture().tomato).mechanics;
    CHECK_NEAR(growth.damageGrowth(0.0), 1.0, 1e-12);
    CHECK_NEAR(growth.damageGrowth(999.0), 1.0, 1e-12);
    CHECK_NEAR(growth.damageGrowth(1000.0), 2.0, 1e-12);
    CHECK_NEAR(growth.damageGrowth(13000.0), 14.0, 1e-12);
    CHECK_NEAR(growth.damageGrowth(600000.0), 14.0, 1e-12);

    const Fixture& f = fixture();
    CHECK(f.ok);
    if (!f.ok) return;
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1100, 1000}, 1000.0);
    const Entity tomato = equipPetal(a, player, f.tomato, Rarity::Common, {1100, 1000});
    a.world.get<PetalInstance>(tomato).spawnedAtMillis = 0.0;
    // Out for five seconds: six base hits, traded kPetalContactExchanges times.
    a.step(5000.0, f.registry);
    CHECK_NEAR(a.health(mob), 1000.0 - kPetalContactExchanges * 5.0 * 6.0, 1e-9);
}

// Check that a relic splits a hit over the squads other wearers.
// Time O(T), space O(S) (including applyDamage()).
TEST(a_relic_splits_a_hit_over_the_squads_other_wearers) {
    Arena a;
    const Entity hit = a.player({1000, 1000});
    const Entity wearer = a.player({3000, 1000});
    const Entity bystander = a.player({5000, 1000});
    const Entity mob = a.mob({1100, 1000}, 100.0);
    for (const Entity p : {hit, wearer, bystander}) a.world.add<PlayerModifiers>(p);
    a.world.get<PlayerModifiers>(hit).sharesDamage = true;
    a.world.get<PlayerModifiers>(wearer).sharesDamage = true;

    // Not squadded: the relic has nobody to share with.
    a.combat.applyDamage(a.world, hit, mob, 30.0, 1000.0);
    CHECK_NEAR(a.health(hit), 70.0, 1e-9);

    SquadEntityIndex squads;
    squads.groups.push_back({SquadBody{hit, 1}, SquadBody{wearer, 2}, SquadBody{bystander, 3}});
    for (const Entity p : {hit, wearer, bystander}) squads.group[p] = 0;
    a.combat.squads = &squads;

    // Squadded: the two wearers take half each, the one without a relic none.
    const DamageResult shared = a.combat.applyDamage(a.world, hit, mob, 30.0, 2000.0);
    CHECK(!shared.refused);
    CHECK_NEAR(shared.applied, 30.0, 1e-9);
    CHECK_NEAR(a.health(hit), 55.0, 1e-9);
    CHECK_NEAR(a.health(wearer), 85.0, 1e-9);
    CHECK_NEAR(a.health(bystander), 100.0, 1e-9);

    // A wearer in another realm is out of it.
    a.world.get<Transform>(wearer).realm = Realm::Arena;
    a.combat.applyDamage(a.world, hit, mob, 10.0, 3000.0);
    CHECK_NEAR(a.health(hit), 45.0, 1e-9);
    CHECK_NEAR(a.health(wearer), 85.0, 1e-9);
}

// Check that rubber soaks the lightning aimed at its flower and nothing else.
// Time O(T), space O(S) (including applyDamage()).
TEST(rubber_soaks_the_lightning_aimed_at_its_flower_and_nothing_else) {
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1100, 1000}, 100.0);
    const Entity rubber = wearCotton(a, player, 30.0);
    a.world.get<PetalInstance>(rubber).soaksOwnerDamage = false;
    a.world.get<PetalInstance>(rubber).soaksOwnerLightning = true;

    a.combat.applyDamage(a.world, player, mob, 12.0, 1000.0, DamageKind::Lightning);
    CHECK_NEAR(a.health(player), 100.0, 1e-9);
    CHECK_NEAR(a.health(rubber), 18.0, 1e-9);

    // An ordinary hit goes straight past it.
    a.combat.applyDamage(a.world, player, mob, 12.0, 2000.0);
    CHECK_NEAR(a.health(player), 88.0, 1e-9);
    CHECK_NEAR(a.health(rubber), 18.0, 1e-9);
}

// Check that rubber scales the knockback its flower takes.
// Time O(1), space O(1).
TEST(rubber_scales_the_knockback_its_flower_takes) {
    Arena a;
    const Entity plain = a.player({1000, 1000});
    const Entity rubbery = a.player({3000, 1000});
    a.world.add<PlayerModifiers>(rubbery);
    a.world.get<PlayerModifiers>(rubbery).knockbackTakenScale = 2.5;
    a.combat.applyKnockback(a.world, plain, {1, 0}, 10.0);
    a.combat.applyKnockback(a.world, rubbery, {1, 0}, 10.0);
    CHECK_NEAR(a.world.get<Knockback>(rubbery).impulse.x,
               2.5 * a.world.get<Knockback>(plain).impulse.x, 1e-9);
}

// Check that admin glitch full heals a mob but respects healing lockouts.
// Time O(T), space O(S) (including fixture() and applyDamage()).
TEST(admin_glitch_full_heals_a_mob_but_respects_healing_lockouts) {
    const Fixture& f = fixture();
    Arena a;
    const Entity player = a.player({1000, 1000});
    const Entity mob = a.mob({1000, 1000}, 1000000.0);
    const Entity petal = equipPetal(a, player, f.plain, Rarity::Admin, {1000, 1000});
    a.world.get<Health>(mob).current = 1.0;
    const auto healed = a.combat.applyDamage(a.world, mob, petal, -10.0, 1000.0);
    CHECK_NEAR(a.health(mob), 1000000.0, 1e-9);
    CHECK_NEAR(healed.applied, -999999.0, 1e-9);
    a.world.get<Health>(mob).current = 10.0;
    a.combat.applyNoHeal(a.world, mob, 10000.0, 1100.0);
    a.combat.applyDamage(a.world, mob, petal, -10.0, 1200.0);
    CHECK_NEAR(a.health(mob), 10.0, 1e-9);
}

namespace {

constexpr double kPrismMirrorReturnedShares[kRarityCount] = {
    0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.7, 4.0, 400.0, 400.0, 400.0
};

/// 40 at common, on the 3x petal damage ladder.
/// Get the prism damage cap.
/// Time O(T), space O(S) (including shippedContent() and petalIndex()).
double prismDamageCap(Rarity rarity) {
    const ContentRegistry& content = testsupport::shippedContent();
    return content.petalStats(content.petalIndex("prism_mirror"), rarity).reflectionDamageCap;
}

// Equip the prism mirror.
// Time O(T), space O(S) (including shippedContent() and petalIndex()).
Entity equipPrismMirror(Arena& arena, Entity owner, Vec2 at,
                       Rarity rarity = Rarity::Common) {
    const ContentRegistry& content = testsupport::shippedContent();
    const auto index = content.petalIndex("prism_mirror");
    CHECK(index != kNoPetal);
    const Entity mirror = equipPetal(arena, owner, index, rarity, at);
    const PetalStats stats = content.petalStats(index, rarity);
    if (stats.breakable) arena.world.add<Health>(mirror, Health{stats.health, stats.health});
    return mirror;
}

} // namespace

// Check that prism mirror preserves the projectile and reverses every bearing at every rarity.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_preserves_the_projectile_and_reverses_every_bearing_at_every_rarity) {
    const ContentRegistry& content = testsupport::shippedContent();
    const auto index = content.petalIndex("prism_mirror");
    CHECK(index != kNoPetal);
    if (index == kNoPetal) return;
    for (int tier = 0; tier < kRarityCount; ++tier) {
        for (const Vec2 incoming : {Vec2{300, 0}, Vec2{0, -300}, Vec2{-180, 240}}) {
            Arena a;
            const Entity owner = a.player({1500, 1000});
            const Entity shooter = a.mob({500, 1000}, 100.0);
            const Entity mirror = equipPrismMirror(a, owner, {1000, 1000},
                                                   static_cast<Rarity>(tier));
            const Entity shot = spawnDurableShot(a, {1000, 1000}, incoming, 23.0, 900.0,
                                                shooter, shooter, 7.0, Team::Hostiles);
            a.world.add<NetId>(shot, NetId{41});
            a.world.get<Projectile>(shot).petalConfigIndex = content.petalIndex("hornet_missile");
            a.world.get<Projectile>(shot).rarity = Rarity::Rare;
            a.world.get<HitCooldowns>(shot).arm(shooter, 99999.0);
            a.step(1000.0, content);

            CHECK(a.world.isAlive(shot));
            CHECK(!a.world.has<Dead>(shot));
            CHECK_EQ(a.world.get<NetId>(shot).value, 41u);
            CHECK_EQ(a.world.get<Faction>(shot).team, Team::Players);
            CHECK_EQ(a.world.get<Projectile>(shot).owner, owner);
            CHECK_EQ(a.world.get<Projectile>(shot).creditTo, owner);
            CHECK_EQ(CombatSystem::creditedPlayer(a.world, shot), owner);
            CHECK_NEAR(a.health(shot), 7.0, 1e-9);
            const double returnedShare = kPrismMirrorReturnedShares[tier];
            CHECK_NEAR(a.world.get<Projectile>(shot).damage, 23.0 * returnedShare, 1e-9);
            CHECK_EQ(a.world.get<Projectile>(shot).rarity, Rarity::Rare);
            CHECK_EQ(a.world.get<Projectile>(shot).petalConfigIndex,
                     content.petalIndex("hornet_missile"));
            const double boost = 1.5 + 0.25 * tier;
            const Vec2 velocity = a.world.get<Motion>(shot).velocity;
            CHECK_NEAR(velocity.x, -incoming.x * boost, 1e-9);
            CHECK_NEAR(velocity.y, -incoming.y * boost, 1e-9);
            CHECK_NEAR(std::cos(a.world.get<Transform>(shot).angle),
                       velocity.x / velocity.length(), 1e-9);
            CHECK_NEAR(std::sin(a.world.get<Transform>(shot).angle),
                       velocity.y / velocity.length(), 1e-9);
            CHECK(a.world.get<HitCooldowns>(shot).ready(shooter, 1000.0));
            CHECK(a.world.has<Dead>(mirror));
            CHECK_NEAR(a.health(owner), 100.0, 1e-9);
        }
    }
}

// Check that prism mirror return can kill the original shooter and credits its player.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_return_can_kill_the_original_shooter_and_credits_its_player) {
    const ContentRegistry& content = testsupport::shippedContent();
    Arena a;
    const Entity owner = a.player({1500, 1000});
    const Entity shooter = a.mob({500, 1000}, 20.0, 40.0);
    equipPrismMirror(a, owner, {1000, 1000}, Rarity::Apex);
    const Entity shot = spawnDurableShot(a, {1000, 1000}, {300, 0}, 50.0, 2000.0,
                                        shooter, shooter, 7.0, Team::Hostiles);
    a.step(1000.0, content);
    CHECK(!a.world.has<Dead>(shot));
    a.world.get<Transform>(shot).position = {500, 1000};
    a.step(1100.0, content);
    CHECK(a.world.has<Dead>(shooter));
    CHECK_EQ(a.world.get<Dead>(shooter).killer, owner);
    // Credited XP may level the owner up and refill a larger health pool.
    CHECK(a.health(owner) >= 100.0);
    CHECK_NEAR(a.health(owner), a.world.get<Health>(owner).max, 1e-9);
    CHECK(a.world.get<PlayerProgress>(owner).totalXp > 0.0);
}

// Check that prism mirror super eternal and apex return their damage share to the shooter.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_super_eternal_and_apex_return_their_damage_share_to_the_shooter) {
    const ContentRegistry& content = testsupport::shippedContent();
    for (const Rarity rarity : {Rarity::Super, Rarity::Eternal, Rarity::Apex}) {
        Arena a;
        const Entity owner = a.player({1500, 1000});
        // Survive even Apex's 400x return so the exact dealt damage, rather
        // than a health floor at zero, verifies that amplification reaches hits.
        const Entity shooter = a.mob({500, 1000}, 50000.0);
        equipPrismMirror(a, owner, {1000, 1000}, rarity);
        const Entity shot = spawnDurableShot(a, {1000, 1000}, {300, 0}, 80.0, 2000.0,
                                            shooter, shooter, 7.0, Team::Hostiles);
        a.step(1000.0, content);
        a.world.get<Transform>(shot).position = {500, 1000};
        a.step(1100.0, content);
        const double returnedDamage = 80.0 * kPrismMirrorReturnedShares[rarityIndex(rarity)];
        CHECK_NEAR(a.health(shooter), 50000.0 - returnedDamage, 1e-9);
        CHECK(!a.world.has<Dead>(shooter));
        CHECK_NEAR(a.health(owner), 100.0, 1e-9);
    }
}

// Check that prism mirror intercepts fast glitch shots before the flower behind it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_intercepts_fast_glitch_shots_before_the_flower_behind_it) {
    const ContentRegistry& content = testsupport::shippedContent();
    Arena a;
    const Entity owner = a.player({1050, 1000});
    a.world.add<PlayerVisuals>(owner);
    const Entity shooter = a.mob({500, 1000}, 100.0);
    const Entity mirror = equipPrismMirror(a, owner, {950, 1000});
    const Entity shot = spawnDurableShot(a, {1100, 1000}, {3000, 0}, 25.0, 2000.0,
                                        shooter, shooter, 7.0, Team::Hostiles);
    a.world.get<Projectile>(shot).lastPosition = {700, 1000};
    a.world.get<Projectile>(shot).glitchInfecting = true;
    a.step(1000.0, content);
    CHECK(!a.world.has<Dead>(shot));
    CHECK(a.world.has<Dead>(mirror));
    CHECK_EQ(a.world.get<Projectile>(shot).owner, owner);
    CHECK_NEAR(a.health(owner), 100.0, 1e-9);
    CHECK(!a.world.get<PlayerVisuals>(owner).glitched);
    CHECK(a.world.get<Transform>(shot).position.x <= 950.0);
    CHECK(a.world.get<Projectile>(shot).glitchInfecting);
}

// Check that prism mirror leaves friendly projectiles untouched.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_leaves_friendly_projectiles_untouched) {
    const ContentRegistry& content = testsupport::shippedContent();
    Arena a;
    const Entity owner = a.player({1500, 1000});
    const Entity friendPlayer = a.player({500, 1000});
    const Entity mirror = equipPrismMirror(a, owner, {1000, 1000});
    const Entity shot = spawnDurableShot(a, {1000, 1000}, {300, 0}, 25.0, 2000.0,
                                        friendPlayer, friendPlayer, 7.0, Team::Players);
    a.step(1000.0, content);
    CHECK(!a.world.has<Dead>(shot));
    CHECK(!a.world.has<Dead>(mirror));
    CHECK_EQ(a.world.get<Projectile>(shot).owner, friendPlayer);
    CHECK_NEAR(a.world.get<Motion>(shot).velocity.x, 300.0, 1e-9);
    CHECK_NEAR(a.health(shot), 7.0, 1e-9);
}

// Check that prism mirror reverses a weaving shots actual arrival and holds the return line.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_reverses_a_weaving_shots_actual_arrival_and_holds_the_return_line) {
    const ContentRegistry& content = testsupport::shippedContent();
    Arena a;
    Terrain terrain;
    MovementSystem movement;
    const Entity owner = a.player({1500, 1000});
    const Entity shooter = a.mob({500, 1000}, 100.0);
    const Vec2 origin{900, 1000};
    const Entity shot = spawnDurableShot(a, origin, {300, 0}, 25.0, 2000.0,
                                        shooter, shooter, 7.0, Team::Hostiles);
    a.world.get<Projectile>(shot).waveAmplitude = 10.0;
    a.world.get<Projectile>(shot).waveFrequency = 3.0;
    movement.run(a.world, terrain, 1000.0, 0.1);
    const Vec2 arrival = a.world.get<Transform>(shot).position;
    const Vec2 incoming = (arrival - origin) * 10.0;
    CHECK(std::abs(incoming.y) > 1.0);
    equipPrismMirror(a, owner, arrival);
    // A stale launch seeker must not retarget the returned shot on its next tick.
    a.world.get<Projectile>(shot).seekRange = 1000.0;
    a.world.get<Projectile>(shot).seekCone = kPi;
    a.step(1000.0, content, 0.1);
    const Vec2 velocity = a.world.get<Motion>(shot).velocity;
    CHECK_NEAR(velocity.x, -incoming.x * 1.5, 1e-8);
    CHECK_NEAR(velocity.y, -incoming.y * 1.5, 1e-8);
    CHECK_NEAR(a.world.get<Projectile>(shot).waveAmplitude, 0.0, 1e-9);
    CHECK_NEAR(a.world.get<Projectile>(shot).seekRange, 0.0, 1e-9);
    const Vec2 reflectedAt = a.world.get<Transform>(shot).position;
    movement.run(a.world, terrain, 1100.0, 0.1);
    const Vec2 after = a.world.get<Transform>(shot).position;
    CHECK_NEAR(after.x, reflectedAt.x + velocity.x * 0.1, 1e-8);
    CHECK_NEAR(after.y, reflectedAt.y + velocity.y * 0.1, 1e-8);
}

// Check that prism mirror reflection updates projectile team and position caches in the same phase.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_reflection_updates_projectile_team_and_position_caches_in_the_same_phase) {
    const ContentRegistry& content = testsupport::shippedContent();
    Arena a;
    const Entity owner = a.player({1500, 1000});
    const Entity shooter = a.mob({500, 1000}, 100.0);
    equipPrismMirror(a, owner, {950, 1000});
    const Entity returning = spawnDurableShot(a, {1100, 1000}, {3000, 0}, 23.0, 2000.0,
                                             shooter, shooter, 100.0, Team::Hostiles);
    a.world.get<Projectile>(returning).lastPosition = {700, 1000};
    // Outside the mirror's reach, but touching the returned shot's FIRST
    // contact at x=937. Initially both shots are hostile and cannot collide.
    const Entity following = spawnDurableShot(a, {932, 1000}, {300, 0}, 5.0, 2000.0,
                                             shooter, shooter, 100.0, Team::Hostiles);
    a.step(1000.0, content);
    CHECK_EQ(a.world.get<Projectile>(returning).owner, owner);
    CHECK_EQ(a.world.get<Faction>(returning).team, Team::Players);
    CHECK_NEAR(a.health(returning), 95.0, 1e-9);
    CHECK_NEAR(a.health(following), 97.7, 1e-9);
}

// Check that prism mirror reflects contact even when damage is temporarily blocked.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_reflects_contact_even_when_damage_is_temporarily_blocked) {
    const ContentRegistry& content = testsupport::shippedContent();
    for (const bool swept : {false, true}) {
        Arena a;
        const Entity owner = a.player({1500, 1000});
        const Entity shooter = a.mob({500, 1000}, 100.0);
        const Entity mirror = equipPrismMirror(a, owner, {1000, 1000});
        const Entity shot = spawnDurableShot(a, {swept ? 1200.0 : 1000.0, 1000},
                                             {300, 0}, 23.0, 2000.0,
                                             shooter, shooter, 7.0, Team::Hostiles);
        // Test temporary damage protection as well as the ordinary unbreakable
        // mirror, which intentionally carries no Health component.
        a.world.add<Health>(mirror, Health{1.0, 1.0, 0.0, 10000.0});
        a.world.get<Health>(shot).invulnerableUntilMillis = 10000.0;
        if (swept) a.world.get<Projectile>(shot).lastPosition = {700, 1000};
        a.step(1000.0, content);
        CHECK_EQ(a.world.get<Projectile>(shot).owner, owner);
        CHECK_NEAR(a.world.get<Motion>(shot).velocity.x, -450.0, 1e-9);
        CHECK_NEAR(a.health(shot), 7.0, 1e-9);
        CHECK(a.world.has<Dead>(mirror));
    }
}

// Check that prism mirror distinguishes a swept arrival from later wall bounce contact.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_distinguishes_a_swept_arrival_from_later_wall_bounce_contact) {
    const ContentRegistry& content = testsupport::shippedContent();
    for (const bool swept : {false, true}) {
        Arena a;
        Terrain terrain;
        MovementSystem movement;
        for (int y = 0; y < terrain.tileRows(); ++y) terrain.setTile(10, y, Tile::Solid);
        const double wall = 10.0 * kTileSize;
        const Entity owner = a.player({wall - 400, 1200});
        const Entity shooter = a.mob({wall - 500, 1000}, 100.0);
        const Entity shot = spawnDurableShot(a, {wall - 100, 1000}, {600, 0}, 23.0, 2000.0,
                                             shooter, shooter, 7.0, Team::Hostiles);
        a.world.get<Projectile>(shot).bouncesOffWalls = true;
        movement.run(a.world, terrain, 1000.0, 0.2);
        CHECK(a.world.get<Motion>(shot).velocity.x < 0.0);
        const Vec2 end = a.world.get<Transform>(shot).position;
        // The swept mirror was met on the eastbound path BEFORE the wall;
        // an overlapping mirror is met AFTER the shot turned westward.
        const Entity mirror = equipPrismMirror(a, owner,
                                                swept ? Vec2{wall - 50, 1000} : end);
        a.step(1000.0, content);
        CHECK(a.world.has<Dead>(mirror));
        CHECK_EQ(a.world.get<Projectile>(shot).owner, owner);
        CHECK_NEAR(a.world.get<Motion>(shot).velocity.x, swept ? -900.0 : 900.0, 1e-9);
        CHECK_NEAR(a.health(shot), 7.0, 1e-9);
    }
}

// Check that prism mirror melee uses its reflection percentage without extra talent scaling.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_melee_uses_its_reflection_percentage_without_extra_talent_scaling) {
    const ContentRegistry& content = testsupport::shippedContent();
    const struct { const char* id; Rarity rarity; } targets[] = {
        {"ladybug", Rarity::Common}, {"hornet", Rarity::Rare}, {"scorpion", Rarity::Apex}
    };
    for (int tier = 0; tier < kRarityCount; ++tier) {
        for (const auto& target : targets) {
            Arena a;
            const Entity owner = a.player({1500, 1000});
            a.world.add<PlayerModifiers>(owner);
            a.world.get<PlayerModifiers>(owner).petalDamageScale = 7.0;
            const auto type = content.mobIndex(target.id);
            const double bodyDamage = content.mobStats(type, target.rarity).damage;
            CHECK(bodyDamage > 0.0);
            // Keep the target alive after the full 400x Apex body return.
            const double initialHealth = bodyDamage * 600.0;
            const Entity mob = a.mob({1000, 1000}, initialHealth);
            // As the spawner does: ContactDamage is already scaled to the
            // mob's tier. Apply only the mirror's return percentage, never
            // its ordinary petal damage ladder or the owner's talent bonus.
            a.world.add<MobType>(mob, MobType{type, target.rarity});
            a.world.add<ContactDamage>(mob, ContactDamage{bodyDamage});
            const Entity mirror = equipPrismMirror(a, owner, {1010, 1000},
                                                   static_cast<Rarity>(tier));
            a.step(1000.0, content);
            const double returnedShare = kPrismMirrorReturnedShares[tier];
            // ...up to the tier's damage cap, which the owner's bonus does not
            // lift either.
            const double expected = std::min(bodyDamage * returnedShare,
                                              prismDamageCap(static_cast<Rarity>(tier)));
            CHECK_NEAR(initialHealth - a.health(mob), expected, 1e-6);
            CHECK(!a.world.has<Dead>(mob));
            CHECK(!a.world.has<Health>(mirror));
            CHECK(!a.world.has<Dead>(mirror));
            CHECK(!a.world.has<Knockback>(mob));
        }
    }
}

// Check that prism mirror body hits on an apex hornet stop at the damage cap before armor.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_body_hits_on_an_apex_hornet_stop_at_the_damage_cap_before_armor) {
    const ContentRegistry& content = testsupport::shippedContent();
    const auto hornetIndex = content.mobIndex("hornet");
    CHECK(hornetIndex != kInvalidIndex);
    if (hornetIndex == kInvalidIndex) return;
    const auto& hornet = content.mobStats(hornetIndex, Rarity::Apex);
    // Apex mob damage is 3x eternal's (2026-12-13): 50 x 19683.
    CHECK_NEAR(hornet.damage, 984150.0, 1e-9);
    CHECK_NEAR(hornet.armor, 729.0, 1e-9);
    // Uncapped, an Eternal and an Apex mirror would return 4x and 400x of
    // that 984k body. The cap (350 at common, on the 3x petal damage ladder)
    // is reached first, and armour comes off what is left.
    const struct { Rarity rarity; double netHit; } cases[] = {
        {Rarity::Eternal, 2296350.0 - 729.0},
        {Rarity::Apex, 6889050.0 - 729.0}
    };
    for (const auto& sample : cases) {
        CHECK_NEAR(prismDamageCap(sample.rarity) - hornet.armor, sample.netHit, 1e-9);
        Arena a;
        const Entity owner = a.player({1500, 1000});
        a.world.add<PlayerModifiers>(owner);
        a.world.get<PlayerModifiers>(owner).petalDamageScale = 7.0;
        const Entity target = a.mob({1000, 1000}, hornet.health);
        a.world.add<MobType>(target, MobType{hornetIndex, Rarity::Apex});
        a.world.add<ContactDamage>(target, ContactDamage{hornet.damage});
        a.world.add<Armor>(target, Armor{hornet.armor});
        const Entity mirror = equipPrismMirror(a, owner, {1010, 1000}, sample.rarity);
        a.step(1000.0, content);
        CHECK_NEAR(hornet.health - a.health(target), sample.netHit, 1e-6);
        a.step(1999.0, content);
        CHECK_NEAR(hornet.health - a.health(target), sample.netHit, 1e-6);
        a.step(2000.0, content);
        CHECK_NEAR(hornet.health - a.health(target), sample.netHit * 2.0, 1e-6);
        CHECK(!a.world.has<Dead>(target));
        CHECK(!a.world.has<Dead>(mirror));
    }
}

// Check that prism mirror returned shots stop at the damage cap.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_returned_shots_stop_at_the_damage_cap) {
    const ContentRegistry& content = testsupport::shippedContent();
    for (const Rarity rarity : {Rarity::Common, Rarity::Rare, Rarity::Apex}) {
        Arena a;
        const Entity owner = a.player({1500, 1000});
        const Entity shooter = a.mob({500, 1000}, 1e12);
        equipPrismMirror(a, owner, {1000, 1000}, rarity);
        // Far more than any tier's cap even at common's 10%.
        const double incoming = 1e9;
        const Entity shot = spawnDurableShot(a, {1000, 1000}, {300, 0}, incoming, 2000.0,
                                            shooter, shooter, 7.0, Team::Hostiles);
        a.step(1000.0, content);
        CHECK_EQ(a.world.get<Projectile>(shot).owner, owner);
        CHECK_NEAR(a.world.get<Projectile>(shot).damage, prismDamageCap(rarity), 1e-9);
        a.world.get<Transform>(shot).position = {500, 1000};
        a.step(1100.0, content);
        CHECK_NEAR(1e12 - a.health(shooter), prismDamageCap(rarity), 1e-3);
    }
}

// Check that glass hits every mob in a clump but each one only once a second.
// Time O(setup + ticks * tickCost), space O(state).
TEST(glass_hits_every_mob_in_a_clump_but_each_one_only_once_a_second) {
    const ContentRegistry& content = testsupport::shippedContent();
    const auto index = content.petalIndex("glass");
    CHECK(index != kNoPetal);
    if (index == kNoPetal) return;
    CHECK(content.petal(index).damageCooldownPerMob);
    const double damage = content.petalStats(index, Rarity::Common).damage;
    CHECK(damage > 0.0);

    Arena a;
    const Entity owner = a.player({1500, 1000});
    const Entity first = a.mob({1010, 1000}, 1000.0);
    const Entity second = a.mob({990, 1000}, 1000.0);
    const Entity third = a.mob({1000, 1012}, 1000.0);
    const Entity glass = equipPetal(a, owner, index, Rarity::Common, {1000, 1000});

    // One instance, three mobs, one tick: each is struck.
    a.step(1000.0, content);
    for (const Entity mob : {first, second, third}) {
        CHECK_NEAR(a.health(mob), 1000.0 - damage, 1e-9);
    }
    // ...and none of them again inside the second, however long it stays.
    a.step(1000.0 + net::kTickMillis, content);
    a.step(1999.0, content);
    for (const Entity mob : {first, second, third}) {
        CHECK_NEAR(a.health(mob), 1000.0 - damage, 1e-9);
    }
    // A mob arriving mid-window has no window of its own yet.
    const Entity late = a.mob({1000, 988}, 1000.0);
    a.step(1500.0, content);
    CHECK_NEAR(a.health(late), 1000.0 - damage, 1e-9);
    // The first three come round together; the late one keeps its own clock.
    a.step(2000.0, content);
    for (const Entity mob : {first, second, third}) {
        CHECK_NEAR(a.health(mob), 1000.0 - 2.0 * damage, 1e-9);
    }
    CHECK_NEAR(a.health(late), 1000.0 - damage, 1e-9);
    a.step(2500.0, content);
    CHECK_NEAR(a.health(late), 1000.0 - 2.0 * damage, 1e-9);
    // Unbreakable on contact still, and its ledger holds the clump, no more.
    CHECK(!a.world.has<Dead>(glass));
    CHECK(a.world.get<HitCooldowns>(glass).entries.size() <= std::size_t(4));
}

// Check that prism mirror phases through mobs without recoil or knockback like glass.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_phases_through_mobs_without_recoil_or_knockback_like_glass) {
    const ContentRegistry& content = testsupport::shippedContent();
    Arena a;
    Terrain terrain;
    MovementSystem movement;
    const Entity owner = a.player({1500, 1000});
    const Entity mob = a.mob({980, 1000}, 20000.0);
    a.world.add<ContactDamage>(mob, ContactDamage{10000.0});
    a.world.get<Motion>(mob).velocity = {300, 0};
    const Entity mirror = equipPrismMirror(a, owner, {1000, 1000});

    a.step(1000.0, content);
    // 10% of a 10000 body, held to common's cap of 350.
    CHECK_NEAR(a.health(mob), 19650.0, 1e-9);
    CHECK(!a.world.has<Health>(mirror));
    CHECK(!a.world.has<Dead>(mirror));
    CHECK(!a.world.has<Knockback>(mob));
    CHECK(!a.world.has<Knockback>(mirror));
    movement.run(a.world, terrain, 1100.0, 0.1);
    CHECK_NEAR(a.world.get<Transform>(mob).position.x, 1010.0, 1e-9);
    a.step(1100.0, content);
    movement.run(a.world, terrain, 1200.0, 0.1);
    CHECK_NEAR(a.world.get<Transform>(mob).position.x, 1040.0, 1e-9);
    CHECK_NEAR(a.world.get<Transform>(mirror).position.x, 1000.0, 1e-9);
    CHECK_NEAR(a.health(mob), 19650.0, 1e-9);
    CHECK(!a.world.has<Dead>(mirror));
}

// Check that prism mirror copies each new targets live damage on its global hit interval.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_copies_each_new_targets_live_damage_on_its_global_hit_interval) {
    const ContentRegistry& content = testsupport::shippedContent();
    Arena a;
    const Entity owner = a.player({1500, 1000});
    const Entity first = a.mob({1000, 1000}, 200.0);
    const Entity second = a.mob({1300, 1000}, 200.0);
    a.world.add<ContactDamage>(first, ContactDamage{20.0});
    a.world.add<ContactDamage>(second, ContactDamage{75.0});
    const Entity mirror = equipPrismMirror(a, owner, {1000, 1000});
    a.step(1000.0, content);
    CHECK_NEAR(a.health(first), 198.0, 1e-9);
    // A new target cannot bypass the global cooldown, and its damage must
    // be read at the hit rather than cached from the first victim.
    a.world.get<Transform>(first).position = {500, 1000};
    a.world.get<Transform>(second).position = {1000, 1000};
    a.step(1100.0, content);
    a.step(1999.0, content);
    CHECK_NEAR(a.health(second), 200.0, 1e-9);
    a.step(2000.0, content);
    CHECK_NEAR(a.health(second), 192.5, 1e-9);
    // A live body-damage change (such as division) is followed on the next
    // hit, without respawning or re-equipping the mirror.
    a.world.get<ContactDamage>(second).amount = 13.0;
    a.step(3000.0, content);
    CHECK_NEAR(a.health(second), 191.2, 1e-9);
    CHECK(!a.world.has<Health>(mirror));
    CHECK(!a.world.has<Dead>(mirror));
}

// Check that prism mirror reflects even while its glass like melee hit is recharging.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_reflects_even_while_its_glass_like_melee_hit_is_recharging) {
    const ContentRegistry& content = testsupport::shippedContent();
    for (const bool swept : {false, true}) {
        Arena a;
        const Entity owner = a.player({1500, 1000});
        const Entity mob = a.mob({1010, 1000}, 100.0);
        a.world.add<ContactDamage>(mob, ContactDamage{37.0});
        const Entity mirror = equipPrismMirror(a, owner, {1000, 1000});
        a.step(1000.0, content);
        CHECK_NEAR(a.health(mob), 96.3, 1e-9);
        CHECK(!a.world.get<HitCooldowns>(mirror).globalReady(1100.0));
        a.world.get<Transform>(mob).position = {500, 1000};
        const Entity shot = spawnDurableShot(a, {swept ? 1200.0 : 1000.0, 1000},
                                             {300, 0}, 80.0, 2000.0,
                                             mob, mob, 7.0, Team::Hostiles);
        if (swept) a.world.get<Projectile>(shot).lastPosition = {700, 1000};
        a.step(1100.0, content);
        CHECK_EQ(a.world.get<Projectile>(shot).owner, owner);
        CHECK_NEAR(a.world.get<Projectile>(shot).damage, 8.0, 1e-9);
        CHECK_NEAR(a.world.get<Motion>(shot).velocity.x, -450.0, 1e-9);
        CHECK_NEAR(a.health(shot), 7.0, 1e-9);
        CHECK(a.world.has<Dead>(mirror));
    }
}

// Check that prism mirror does not invent damage for zero or missing mob body attacks.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_does_not_invent_damage_for_zero_or_missing_mob_body_attacks) {
    const ContentRegistry& content = testsupport::shippedContent();
    for (const bool hasContact : {false, true}) {
        Arena a;
        const Entity owner = a.player({1500, 1000});
        const Entity mob = a.mob({1000, 1000}, 100.0);
        if (hasContact) a.world.add<ContactDamage>(mob, ContactDamage{0.0});
        const Entity mirror = equipPrismMirror(a, owner, {1010, 1000});
        a.step(1000.0, content);
        CHECK_NEAR(a.health(mob), 100.0, 1e-9);
        CHECK(!a.world.has<Dead>(mirror));
        CHECK(!a.world.has<Knockback>(mob));
        // Zero contact still respects the normal hit cadence, but acquiring
        // a body attack changes what this same mirror copies next time.
        a.world.ensure<ContactDamage>(mob).amount = 40.0;
        a.step(1100.0, content);
        CHECK_NEAR(a.health(mob), 100.0, 1e-9);
        a.step(2000.0, content);
        CHECK_NEAR(a.health(mob), 96.0, 1e-9);
    }
}

// Check that prism mirror copies actual body damage before normal target defenses.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_copies_actual_body_damage_before_normal_target_defenses) {
    const ContentRegistry& content = testsupport::shippedContent();
    Arena a;
    const Entity owner = a.player({1500, 1000});
    a.world.add<PlayerModifiers>(owner);
    a.world.get<PlayerModifiers>(owner).petalDamageScale = 20.0;
    const Entity mob = a.mob({1000, 1000}, 1000.0);
    a.world.add<ContactDamage>(mob, ContactDamage{60.0});
    a.world.add<PlayerModifiers>(mob);
    a.world.get<PlayerModifiers>(mob).damageScale = 1.5;
    a.world.add<Armor>(mob, Armor{3.0});
    equipPrismMirror(a, owner, {1010, 1000});
    a.step(1000.0, content);
    // The mob currently deals 60 * 1.5 = 90. Common returns 10% (9),
    // then its armor subtracts 3. The owner's 20x petal bonus is not applied.
    CHECK_NEAR(a.health(mob), 994.0, 1e-9);
    a.world.get<Health>(mob).invulnerableUntilMillis = 10000.0;
    a.step(2000.0, content);
    CHECK_NEAR(a.health(mob), 994.0, 1e-9);
}

// Check that prism mirror does not copy body damage from other players.
// Time O(setup + ticks * tickCost), space O(state).
TEST(prism_mirror_does_not_copy_body_damage_from_other_players) {
    const ContentRegistry& content = testsupport::shippedContent();
    Arena a;
    const Entity owner = a.player({1500, 1000});
    const Entity opponent = a.player({1000, 1000});
    a.world.get<Faction>(owner).friendlyFireEnabled = true;
    a.world.get<Faction>(opponent).friendlyFireEnabled = true;
    a.world.add<ContactDamage>(opponent, ContactDamage{80.0});
    const Entity mirror = equipPrismMirror(a, owner, {1010, 1000});
    a.step(1000.0, content);
    CHECK_NEAR(a.health(opponent), 100.0, 1e-9);
    CHECK(!a.world.has<Dead>(mirror));
}


// Check that universal projectiles take normal plank damage and apex guardian shots keep twenty
// times.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_projectiles_take_normal_plank_damage_and_apex_guardian_shots_keep_twenty_times) {
    const Fixture& f = fixture();
    CHECK(f.ok); if (!f.ok) return;
    for (std::uint8_t phase : {1, 2, 3, 4}) for (bool guardian : {false, true}) {
        if (guardian && phase < 3) continue;
        Arena a;
        const Entity player = a.player({1000, 1000});
        const Entity root = a.mob({5000, 5000}, 10000);
        a.world.add<MobType>(root, MobType{0, Rarity::Universal});
        a.world.add<UniversalEvent>(root, UniversalEvent{root});
        UniversalBoss boss; boss.phase = phase;
        a.world.add<UniversalBoss>(root, boss);
        Entity shooter = root;
        if (guardian) {
            shooter = a.mob({3000, 3000}, 1000);
            a.world.add<MobType>(shooter, MobType{0, Rarity::Apex});
            a.world.add<UniversalEvent>(shooter, UniversalEvent{root});
            a.world.get<UniversalBoss>(root).helpers.push_back(shooter);
        }
        const Entity shot = hostileShot(a, shooter, {1100, 1000}, 10000);
        a.world.get<Projectile>(shot).rarity = guardian ? Rarity::Apex : Rarity::Universal;
        if (!guardian) a.world.add<UniversalAttack>(shot, UniversalAttack{root, phase});
        equipPetal(a, player, f.plank, Rarity::Common, {1100, 1000});
        a.step(1000, f.registry);
        CHECK_NEAR(10000 - a.health(shot), guardian ? 360 : 18, 1e-9);
    }
}
