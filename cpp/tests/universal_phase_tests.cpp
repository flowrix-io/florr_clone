// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "test.h"
#include "server_harness.h"
#include "server/systems/spawning.h"
#include "server/systems/mob_ai.h"
#include "server/systems/movement.h"
#include "server/universal_dash.h"
#include "server/universal_petals.h"
#include "server/game_server_internal.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"
#include "shared/game/universal_phase.h"
using namespace flix;
using namespace flix::testsupport;
namespace {
// Get the phase root.
// Time O(bytes), space O(bytes).
Entity phaseRoot(World& world, const char* species = "bee", double born = 1000) {
    const auto index = content().mobIndex(species);
    const auto stats = content().universalMobStats(index);
    Entity root = world.create();
    world.add<MobTag>(root);
    world.add<MobType>(root, MobType{index, Rarity::Universal});
    world.add<Transform>(root, Transform{{16000,16000},0,Realm::Overworld});
    world.add<Body>(root, Body{stats.radius,stats.mass});
    world.add<Health>(root, Health{stats.health,stats.health});
    world.add<ContactDamage>(root, ContactDamage{stats.damage,kMobHitIntervalMillis});
    world.add<Faction>(root, Faction{Team::Hostiles,false});
    world.add<UniversalEvent>(root, UniversalEvent{root});
    UniversalBoss boss; boss.spawnedAtMillis = born;
    world.add<UniversalBoss>(root,boss);
    return root;
}
}
// Check that universal every species gains one random stat based ring at half health.
// Time O(setup + T), space O(state + S).
TEST(universal_every_species_gains_one_random_stat_based_ring_at_half_health) {
    Harness h("universal-petal-ring",{},dataDir(),0);
    CHECK(h.ready); if (!h.ready) return;
    World& w=h.server.world();
    bool magic=false;
    for (std::uint16_t index=0; index<content().mobCount(); ++index) {
        Entity root=phaseRoot(w);
        w.get<MobType>(root).configIndex=index;
        w.get<Body>(root).radius=content().universalMobStats(index).radius;
        const double size=w.get<Body>(root).radius;
        const double damage=w.get<ContactDamage>(root).amount;
        GameServerPeer::universalPhases(h.server,2000);
        CHECK(!w.has<MobPetalRing>(root));
        w.get<Health>(root).current=w.get<Health>(root).max*.501;
        GameServerPeer::universalPhases(h.server,3000);
        CHECK(!w.has<MobPetalRing>(root));
        w.get<Health>(root).current=w.get<Health>(root).max*.5;
        GameServerPeer::universalPhases(h.server,4000);
        CHECK(w.get<UniversalBoss>(root).petalRingActivated);
        const auto ring=w.get<MobPetalRing>(root);
        CHECK_EQ(ring.seats.size(),kUniversalPetalRingCount);
        CHECK(ring.seedRadius >= 144);
        CHECK(ring.orbit >= size * std::max(1.0,content().mob(index).visualScale) + ring.seedRadius * 2);
        const auto pool=universalPetalPool(content());
        for (std::size_t i=0; i<ring.seats.size(); ++i) {
            Entity petal=ring.seats[i];
            CHECK(w.isAlive(petal));
            const auto rep=w.get<Replicated>(petal);
            CHECK_EQ(rep.rarity,Rarity::Universal);
            CHECK_EQ(rep.typeIndex,ring.encounterPetals[i]);
            CHECK(std::find(pool.begin(),pool.end(),rep.typeIndex)!=pool.end());
            const auto stats=content().petalStats(rep.typeIndex,Rarity::Universal);
            CHECK_NEAR(w.get<Health>(petal).max,stats.health,1e-6);
            CHECK_NEAR(w.get<ContactDamage>(petal).amount,stats.damage,1e-6);
            CHECK_NEAR(w.get<Body>(petal).radius,std::max(stats.radius * kUniversalRingSizeScale,ring.seedRadius),1e-6);
            CHECK(w.has<NetId>(petal));
            CHECK(!w.has<Bounty>(petal));
            CHECK(!w.has<MobTag>(petal));
            magic |= content().petal(rep.typeIndex).id.find("magic_")==0;
        }
        // Healing or further damage does not reroll the ring or scale stats.
        w.get<Health>(root).current=w.get<Health>(root).max;
        GameServerPeer::universalPhases(h.server,5000);
        w.get<Health>(root).current=1;
        GameServerPeer::universalPhases(h.server,6000);
        CHECK(w.get<MobPetalRing>(root).seats==ring.seats);
        CHECK_NEAR(w.get<Body>(root).radius,size,1e-9);
        CHECK_NEAR(w.get<ContactDamage>(root).amount,damage,1e-9);
        CHECK(w.get<UniversalBoss>(root).helpers.empty());
        for (Entity seed:ring.seats) w.destroy(seed);
        w.destroy(root);
    }
    CHECK(magic);
    for(const auto& event:GameServerPeer::universalEvents(h.server).events())
        CHECK(event.kind!=net::EventKind::UniversalPhase);
}
// Check that universal random petal pool excludes extreme damage and includes magic.
// Time O(items + bytes + T), space O(bytes + S).
TEST(universal_random_petal_pool_excludes_extreme_damage_and_includes_magic) {
    std::string error; CHECK(loadContent(dataDir(),error));
    const auto pool=universalPetalPool(content());
    CHECK(!pool.empty());
    for(const char* id:{"sparkle","spray","concentrated_spray","nuke","magic_speed_nuke_missile","stinger","prism_mirror"})
        CHECK(std::find(pool.begin(),pool.end(),content().petalIndex(id))==pool.end());
    CHECK(std::find(pool.begin(),pool.end(),content().petalIndex("magic_leaf"))!=pool.end());
}
// Check that universal petal ring reloads each own stat and cleans up when owner despawns.
// Time O(setup + T), space O(state + S).
TEST(universal_petal_ring_reloads_each_own_stat_and_cleans_up_when_owner_despawns) {
    Harness h("universal-ring-reload",{},dataDir(),0);
    CHECK(h.ready); if(!h.ready)return;
    World& w=h.server.world(); Entity root=phaseRoot(w);
    w.get<Health>(root).current=1;
    GameServerPeer::universalPhases(h.server,1000);
    auto ring=w.get<MobPetalRing>(root);
    Entity lost=ring.seats[0];
    const double reload=content().petalStats(ring.encounterPetals[0],Rarity::Universal).reloadMillis;
    w.destroy(lost);
    MobAiSystem ai{w,10}; CommandBuffer commands{w};
    ai.tickPetalRings(w,commands,2000); commands.flush();
    CHECK_EQ(w.get<MobPetalRing>(root).seats[0],NULL_ENTITY);
    ai.tickPetalRings(w,commands,2000+reload-1);commands.flush();
    CHECK_EQ(w.get<MobPetalRing>(root).seats[0],NULL_ENTITY);
    ai.tickPetalRings(w,commands,2000+reload);commands.flush();
    CHECK(w.isAlive(w.get<MobPetalRing>(root).seats[0]));
    for(std::size_t i=1;i<ring.seats.size();++i) CHECK_EQ(w.get<MobPetalRing>(root).seats[i],ring.seats[i]);
    w.destroy(root); ai.tickPetalRings(w,commands,50000);commands.flush();
    CHECK_EQ(Query<MobRingPetal>{w}.count(),std::size_t(0));
}
// Check that universal half health replaces existing ring and dead mobs never activate.
// Time O(setup + T), space O(state + S).
TEST(universal_half_health_replaces_existing_ring_and_dead_mobs_never_activate) {
    Harness h("universal-ring-replace",{},dataDir(),0);
    CHECK(h.ready);if(!h.ready)return;
    World& w=h.server.world();Entity root=phaseRoot(w);
    Entity old=w.create();MobPetalRing existing;existing.seats={old};w.add<MobPetalRing>(root,existing);
    w.get<Health>(root).current=1;GameServerPeer::universalPhases(h.server,2000);
    CHECK(!w.isAlive(old));CHECK_EQ(w.get<MobPetalRing>(root).seats.size(),kUniversalPetalRingCount);
    Entity dead=phaseRoot(w);w.get<Health>(dead).current=0;w.add<Dead>(dead);
    GameServerPeer::universalPhases(h.server,3000);CHECK(!w.has<MobPetalRing>(dead));
}
// Check that universal final phase keeps normal viewport even for a giant nearby boss.
// Time O(T), space O(S) (including loadContent() and dataDir()).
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

// Check that universal encounter stats are constantly five times apex with ten times health.
// Time O(items + T), space O(S) (including loadContent() and dataDir()).
TEST(universal_encounter_stats_are_constantly_five_times_apex_with_ten_times_health) {
    std::string error;CHECK(loadContent(dataDir(),error));
    for(std::uint16_t index=0;index<content().mobCount();++index) {
        const auto a=content().mobStats(index,Rarity::Apex);
        const auto u=content().universalMobStats(index);
        CHECK_NEAR(u.health,a.health*10,1e-5);
        CHECK_NEAR(u.damage,a.damage*5,1e-5);
        CHECK_NEAR(u.radius,a.radius*5,1e-5);
        CHECK_NEAR(u.speed,a.speed*5,1e-5);
        CHECK_NEAR(u.chaseSpeed,a.chaseSpeed*5,1e-5);
        CHECK_NEAR(u.cruiseSpeed,a.cruiseSpeed*5,1e-5);
    }
}

TEST(a_universal_digger_dashes_at_its_prey_and_spares_players_when_its_ring_opens) {
    Harness h("universal-digger", {}, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    World& world = h.server.world();
    Terrain terrain;
    SpawnSystem spawning;
    Rng rng{42};
    const Vec2 origin{16000, 16000};
    const Entity digger = spawning.spawnUniversalMobHere(world, terrain, content(),
        content().mobIndex("digger"), origin, Realm::Overworld, 1000, rng);
    const Entity player = world.create();
    world.add<PlayerTag>(player);
    world.add<Faction>(player, Faction{Team::Players});
    world.add<Transform>(player, Transform{origin + Vec2{100, 0}});
    world.add<Body>(player, Body{20, 2});
    world.add<Motion>(player);
    world.add<Health>(player, Health{100, 100});

    runUniversalDashes(world, content(), 1000, rng);
    const double due = world.get<UniversalDash>(digger).nextAtMillis;
    runUniversalDashes(world, content(), due, rng);
    CHECK_EQ(world.get<UniversalDash>(digger).untilMillis, 0.0);
    const Entity enemy = spawning.spawnMob(world, terrain, content(), content().mobIndex("soldier_ant"),
        Rarity::Common, origin + Vec2{0, 300}, Realm::Overworld, due, rng);
    world.get<MobAi>(digger).target = enemy;
    runUniversalDashes(world, content(), due + 1000, rng);
    CHECK_NEAR(world.get<Motion>(digger).velocity.x, 0, 1e-9);
    CHECK(world.get<Motion>(digger).velocity.y > 0);

    world.get<Health>(digger).current = world.get<Health>(digger).max * 0.5;
    GameServerPeer::universalPhases(h.server, due + 2000);
    CHECK(!world.has<Knockback>(player));
    const auto& seats = world.get<MobPetalRing>(digger).seats;
    CHECK_EQ(seats.size(), kUniversalPetalRingCount);
    for (Entity petal : seats) CHECK_EQ(world.get<Faction>(petal).team, Team::Players);
}

// Check that universal ring activation launches nearby players once without damage or visual
// events.
// Time O(setup + T), space O(state + S).
TEST(universal_ring_activation_launches_nearby_players_once_without_damage_or_visual_events) {
    Harness h("universal-ring-knockback",{},dataDir(),0);
    CHECK(h.ready);if(!h.ready)return;
    World& w=h.server.world();Entity root=phaseRoot(w);
    const Vec2 origin=w.get<Transform>(root).position;
    // Look up the flower.
    // Callback time O(1), space O(1).
    const auto flower=[&](Vec2 delta,Realm realm=Realm::Overworld){
        Entity e=w.create();w.add<PlayerTag>(e);w.add<Transform>(e,Transform{origin+delta,0,realm});
        w.add<Body>(e,Body{20,2});w.add<Motion>(e);w.add<PlayerInput>(e);
        w.add<Health>(e,Health{100,100});return e;
    };
    const Entity right=flower({500,0}),left=flower({-500,0}),centre=flower({0,0});
    const Entity distant=flower({100000,0}),otherRealm=flower({500,0},Realm::Maze);
    const Entity dead=flower({0,500});w.add<Dead>(dead);
    const Entity hidden=flower({0,-500});Afflictions a;a.burrowed=true;w.add<Afflictions>(hidden,a);
    const Entity intangible=flower({0,600});w.add<Intangible>(intangible);
    const Entity rubber=flower({0,700});PlayerModifiers mods;mods.knockbackTakenScale=.5;
    w.add<PlayerModifiers>(rubber,mods);
    GameServerPeer::universalPhases(h.server,1000);
    CHECK(!w.has<Knockback>(right));
    const auto eventCount=GameServerPeer::universalEvents(h.server).events().size();
    w.get<Health>(root).current=w.get<Health>(root).max*.5;
    GameServerPeer::universalPhases(h.server,2000);
    CHECK_NEAR(w.get<Knockback>(right).impulse.x,1200,1e-8);
    CHECK_NEAR(w.get<Knockback>(left).impulse.x,-1200,1e-8);
    CHECK_NEAR(w.get<Knockback>(centre).impulse.length(),1200,1e-8);
    CHECK_NEAR(w.get<Knockback>(rubber).impulse.y,600,1e-8);
    for(Entity e:{distant,otherRealm,dead,hidden,intangible})CHECK(!w.has<Knockback>(e));
    for(Entity e:{right,left,centre,rubber})CHECK_NEAR(w.get<Health>(e).current,100,1e-8);
    CHECK_EQ(GameServerPeer::universalEvents(h.server).events().size(),eventCount);
    MovementSystem movement;Terrain terrain;
    movement.runPlayerPhase(w,terrain,2010,net::kTickSeconds);
    CHECK(w.get<Transform>(right).position.x>origin.x+500);
    CHECK(w.get<Transform>(left).position.x<origin.x-500);
    CHECK_NEAR(w.get<Knockback>(right).impulse.length(),0,1e-8);
    w.get<Health>(root).current=w.get<Health>(root).max;
    GameServerPeer::universalPhases(h.server,3000);
    w.get<Health>(root).current=1;
    GameServerPeer::universalPhases(h.server,4000);
    CHECK_NEAR(w.get<Knockback>(right).impulse.length(),0,1e-8);
    CHECK_EQ(GameServerPeer::universalEvents(h.server).events().size(),eventCount);
}
