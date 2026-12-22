// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"
#include "render_rig.h"

#include "client/render/sprites.h"
#include "client/render/world_renderer.h"
#include "client/ui/draw.h"
#include "server/replication.h"
#include "server/systems/combat.h"
#include "server/systems/mob_ai.h"
#include "server/systems/spawning.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/components/replication.h"
#include "shared/game/map_elements.h"

#include <array>
#include <cstdlib>
#include <set>

using namespace flix;

namespace {
constexpr Vec2 origin{30000, 30000};

// Load the Hel content.
// Time O(T), space O(S) (including loadContent() and dataDir()).
bool loadHelContent() {
    std::string error;
    return loadContent(testsupport::dataDir(), error);
}

struct HelSim {
    World world;
    Terrain terrain;
    SpatialGrid grid;
    SpawnSystem spawner;
    MobAiSystem ai{world, 47};
    CombatSystem combat;
    EventQueue events;
    Rng rng{71};
    double now = 10000;

    // Look up the mob.
    // Time O(bytes + T), space O(bytes + S) (including spawnMob() and mobIndex()).
    Entity mob(const char* id, Vec2 at = origin, Rarity rarity = Rarity::Common) {
        return spawner.spawnMob(world, terrain, content(), content().mobIndex(id), rarity,
                                at, Realm::Overworld, now, rng, false, 0.0);
    }
    // Look up the player.
    // Time O(1), space O(1).
    Entity player(Vec2 at) {
        const Entity e = world.create();
        world.add<PlayerTag>(e);
        world.add<Transform>(e, Transform{at, 0});
        world.add<Motion>(e);
        world.add<Body>(e, Body{kPlayerBaseRadius, 1});
        world.add<Health>(e, Health{100000, 100000});
        world.add<PlayerModifiers>(e);
        world.add<Faction>(e, Faction{Team::Players});
        return e;
    }
    // Set up the grid now.
    // Time O(bodies + T), space O(S).
    void gridNow() {
        grid.clear();
        Query<Transform, Body> bodies{world};
        // Add the body to the spatial grid.
        // Callback time O(cells + newSlots), space O(S) (including insert()).
        bodies.each([&](Entity e, Transform& at, Body& b) {
            if (!world.has<Dead>(e)) grid.insert(e, at.realm, at.position, b.radius);
        });
    }
    // Build the intent.
    // Time O(T), space O(S) (including gridNow() and run()).
    void intent() {
        gridNow();
        CommandBuffer commands{world};
        ai.run(world, terrain, grid, {{origin, Realm::Overworld}}, now,
               net::kTickSeconds, commands);
        commands.flush();
        now += net::kTickMillis;
    }
    // Look up the ring at the given position.
    // Time O(T), space O(S) (including tickPetalRings() and flush()).
    void ringAt(double time) {
        CommandBuffer commands{world};
        ai.tickPetalRings(world, commands, time);
        commands.flush();
    }
    // Build the contact.
    // Time O(T), space O(S) (including gridNow() and run()).
    void contact() {
        gridNow();
        CommandBuffer commands{world};
        combat.run(world, grid, content(), now, net::kTickSeconds, commands, events);
        commands.flush();
    }
};
}

// Check that Hel new mobs are reachable through the shipped Hel spawn group.
// Time O(n log n + T), space O(sites + bytes + S).
TEST(hel_new_mobs_are_reachable_through_the_shipped_hel_spawn_group) {
    CHECK(loadHelContent());
    HelSim sim;
    WorldMaps maps;
    std::string error;
    CHECK(maps.load(testsupport::dataDir(), &sim.terrain, error));
    bool found = false;
    const Realm realm = maps.realmOfId("hel", found);
    CHECK(found);
    sim.spawner.worldMaps = &maps;
    // Stock the actual map, including sleeping sites outside any viewport.
    CommandBuffer commands{sim.world};
    sim.spawner.run(sim.world, sim.terrain, content(), {}, sim.rng, sim.now,
                    net::kTickSeconds, commands);
    commands.flush();
    std::vector<SpawnSystem::LatentSite> sites;
    sim.spawner.latentSites(realm, sites);
    std::set<std::uint16_t> seen;
    for (const auto& site : sites) seen.insert(site.mobIndex);
    Query<MobTag, MobType, Transform> live{sim.world};
    // Check the matching mob.
    // Callback time O(log items), space O(1).
    live.each([&](Entity, MobTag&, MobType& type, Transform& at) {
        if (at.realm == realm) seen.insert(type.configIndex);
    });
    CHECK(!seen.empty());
    const auto group = content().mobGroupIndex("hel");
    CHECK(group != kInvalidIndex);
    // The map rolls random rarity, and every new mob must be eligible at
    // every ordinary tier rather than silently excluded by a missing group.
    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        std::set<std::uint16_t> rolled;
        for (int i = 0; i < 2000; ++i)
            rolled.insert(sim.spawner.chooseGroupMob(content(), group, clampRarity(tier), sim.rng));
        for (const char* id : {"hel_wasp", "hel_spider", "hel_centipede", "gambler"})
            CHECK(rolled.count(content().mobIndex(id)) != 0);
        CHECK(rolled.count(content().mobIndex("hel_centipede_body")) == 0);
    }
    // A real stocked Hel field contains all four additions under this fixed
    // seed; this also detects a map that stopped referring to the group.
    for (const char* id : {"hel_wasp", "hel_spider", "hel_centipede", "gambler"})
        CHECK(seen.count(content().mobIndex(id)) != 0);
}

// Check that Hel centipede spawns a linked chain with independent health and correct stats.
// Time O(mobs + T), space O(S).
TEST(hel_centipede_spawns_a_linked_chain_with_independent_health_and_correct_stats) {
    CHECK(loadHelContent());
    HelSim sim;
    const auto head = sim.mob("hel_centipede");
    CHECK(head != NULL_ENTITY);
    CHECK_NEAR(sim.world.get<Health>(head).current, 50, .001);
    CHECK_NEAR(sim.world.get<ContactDamage>(head).amount, 30, .001);
    CHECK(sim.world.get<BodySegment>(head).head);
    int bodies = 0;
    Query<BodySegment, MobType, Health> chain{sim.world};
    // Check the health of the chain.
    // Callback time O(bytes), space O(bytes).
    chain.each([&](Entity e, BodySegment& segment, MobType& type, Health& hp) {
        ++bodies;
        CHECK(!content().mob(type.configIndex).sharedSegmentHealth);
        CHECK_NEAR(hp.current, 50, .001);
        if (e != head) {
            CHECK_EQ(type.configIndex, content().mobIndex("hel_centipede_body"));
            CHECK(segment.ahead != NULL_ENTITY);
            CHECK(sim.world.isAlive(segment.ahead));
        }
    });
    CHECK_EQ(bodies, 1 + content().mob(content().mobIndex("hel_centipede")).segmentCount);
    const auto spider = content().mobStats(content().mobIndex("hel_spider"), Rarity::Common);
    CHECK_NEAR(spider.health, 144, .001);
    CHECK_NEAR(spider.damage, 15, .001);
    CHECK_NEAR(spider.poisonPerSecond, 4, .001);
    CHECK_NEAR(spider.poisonDurationMillis, 2670, .001);
}

// Check that Hel wasp fires five straight half strength missiles and recoils.
// Time O(archetypes + entities + T), space O(S).
TEST(hel_wasp_fires_five_straight_half_strength_missiles_and_recoils) {
    CHECK(loadHelContent());
    HelSim sim;
    const Entity wasp = sim.mob("hel_wasp");
    const Entity player = sim.player(origin + Vec2{180, 0});
    sim.world.get<MobAi>(wasp).target = player;
    // A stinger: it swings its tail round onto the flower before the volley
    // leaves, so give it the wind-up and then some.
    Query<Projectile> anyShot{sim.world};
    for (int i = 0; i < 200 && anyShot.count() == 0; ++i) sim.intent();
    sim.intent();
    const auto regular = content().petalStats(content().petalIndex("wasp_missile"), Rarity::Common);
    int shots = 0;
    std::set<double> directions;
    Query<Projectile, Health, Motion> flying{sim.world};
    // Check each flying against the expected state.
    // Callback time O(log items + bytes), space O(bytes).
    flying.each([&](Entity, Projectile& shot, Health& hp, Motion& motion) {
        ++shots;
        CHECK_EQ(shot.owner, wasp);
        CHECK_EQ(shot.petalConfigIndex, content().petalIndex("hel_wasp_missile"));
        CHECK_NEAR(shot.damage, regular.damage * .5, .001);
        CHECK_NEAR(hp.current, regular.health * .5, .001);
        CHECK_NEAR(shot.waveAmplitude, 0, .001);
        directions.insert(motion.velocity.angle());
    });
    CHECK_EQ(shots, 5);
    CHECK_EQ(directions.size(), std::size_t{5});
    CHECK(sim.world.get<Transform>(wasp).position.x < origin.x);
}

// Check that Hel spider web fields begin at super and keep their authored cadence.
// Time O(fields + archetypes + T), space O(S).
TEST(hel_spider_web_fields_begin_at_super_and_keep_their_authored_cadence) {
    CHECK(loadHelContent());
    const auto& spec = content().mob(content().mobIndex("hel_spider")).web;
    CHECK(spec.minRarity == Rarity::Super);
    for (Rarity rarity : {Rarity::Ultra, Rarity::Super}) {
        HelSim sim;
        const Entity spider = sim.mob("hel_spider", origin, rarity);
        sim.intent();
        int count = 0;
        Query<GroundEffect> fields{sim.world};
        // Count matching fields.
        // Callback time O(1), space O(1).
        fields.each([&](Entity, GroundEffect& field) {
            ++count;
            CHECK_EQ(field.owner, spider);
            CHECK(field.kind == GroundEffectKind::Web);
            CHECK(field.slowsFlowers);
            CHECK_NEAR(field.radius, sim.world.get<Body>(spider).radius * spec.radiusScale, .001);
        });
        CHECK_EQ(count, rarity == Rarity::Super ? 1 : 0);
        sim.now = 10000 + spec.intervalMillis;
        sim.intent();
        CHECK_EQ(fields.count(), rarity == Rarity::Super ? std::size_t{2} : std::size_t{0});
    }
}

// Check that Hel gambler petals rotate break reload and do not hurt their owner.
// Time O(n + T), space O(items + S).
TEST(hel_gambler_petals_rotate_break_reload_and_do_not_hurt_their_owner) {
    CHECK(loadHelContent());
    HelSim sim;
    const Entity gambler = sim.mob("gambler");
    CHECK(sim.world.get<Faction>(gambler).friendlyFireEnabled);
    CHECK_EQ(sim.world.get<MobPetalRing>(gambler).seats.size(), std::size_t{5});
    const auto seats = sim.world.get<MobPetalRing>(gambler).seats;
    const auto before = sim.world.get<Transform>(seats[0]).position;
    for (const auto petal : seats) {
        CHECK(!CombatSystem::canDamage(sim.world, petal, gambler));
        CHECK(!CombatSystem::canDamage(sim.world, gambler, petal));
        CHECK(!CombatSystem::canDamage(sim.world, petal, seats[1]));
        CHECK_EQ(sim.world.get<Replicated>(petal).kind, net::EntityKind::Petal);
    }
    CHECK_EQ(sim.world.get<Replicated>(seats[2]).typeIndex, content().petalIndex("clover"));
    sim.ringAt(1000);
    CHECK(distance(before, sim.world.get<Transform>(seats[0]).position) > 10);
    sim.world.add<Dead>(seats[0]);
    sim.ringAt(1100);
    CHECK_EQ(sim.world.get<MobPetalRing>(gambler).seats[0], NULL_ENTITY);
    sim.ringAt(3599);
    CHECK_EQ(sim.world.get<MobPetalRing>(gambler).seats[0], NULL_ENTITY);
    sim.ringAt(3600);
    CHECK(sim.world.get<MobPetalRing>(gambler).seats[0] != NULL_ENTITY);
    CHECK(sim.world.get<MobPetalRing>(gambler).seats[0] != seats[0]);
    const Entity upper = sim.mob("gambler", origin + Vec2{1000, 0}, Rarity::Apex);
    CHECK_EQ(sim.world.get<MobPetalRing>(upper).seats.size(), std::size_t{10});
    const auto remaining = sim.world.get<MobPetalRing>(gambler).seats;
    sim.world.destroy(gambler);
    sim.ringAt(4000);
    for (Entity petal : remaining) CHECK(!sim.world.isAlive(petal));
}

// Check that Hel gambler acquires other mobs and exchanges real contact damage.
// Time O(T), space O(S) (including loadHelContent() and mob()).
TEST(hel_gambler_acquires_other_mobs_and_exchanges_real_contact_damage) {
    CHECK(loadHelContent());
    HelSim sim;
    const Entity gambler = sim.mob("gambler");
    const Entity rival = sim.mob("gambler", origin + Vec2{400, 0});
    const Entity victim = sim.mob("hel_beetle", origin + Vec2{200, 0});
    const Entity player = sim.player(origin + Vec2{450, 0});
    CHECK(CombatSystem::canDamage(sim.world, gambler, rival));
    CHECK(CombatSystem::canDamage(sim.world, gambler, victim));
    CHECK(CombatSystem::canDamage(sim.world, victim, gambler));
    CHECK(CombatSystem::canDamage(sim.world, gambler, player));
    sim.intent();
    CHECK_EQ(sim.world.get<MobAi>(gambler).target, victim);
    CHECK(sim.world.get<Motion>(gambler).velocity.x > 0);
    const Entity petal = sim.world.get<MobPetalRing>(gambler).seats[0];
    sim.world.get<Transform>(petal).position = sim.world.get<Transform>(victim).position;
    // Retaliation acquires an idle victim; it does not steal an existing chase.
    sim.world.get<MobAi>(victim).target = NULL_ENTITY;
    const double hp = sim.world.get<Health>(victim).current;
    sim.contact();
    CHECK(sim.world.get<Health>(victim).current < hp);
    CHECK_EQ(sim.world.get<MobAi>(victim).target, gambler);
    CHECK(sim.world.has<Dead>(petal) || sim.world.get<Health>(petal).current < sim.world.get<Health>(petal).max);
}

// Check that Hel mob art and gambler gallery loadout render for visual review.
// Time O(bytes + T), space O(bytes + S).
TEST(hel_mob_art_and_gambler_gallery_loadout_render_for_visual_review) {
    CHECK(loadHelContent()); CHECK(testsupport::fontsReady());
    SpriteCache sprites;
    CHECK(sprites.build(content(), testsupport::dataDir()));
    WorldRenderer renderer;
    renderer.setContent(&content()); renderer.setSprites(&sprites);
    Canvas sheet = Canvas::createVirtual(1200, 300);
    ui::setFill(sheet, 0x23171Du); sheet.fillRect(0, 0, 1200, 300);
    const std::array<const char*, 4> ids = {"hel_wasp", "hel_spider", "hel_centipede", "gambler"};
    for (std::size_t i = 0; i < ids.size(); ++i) {
        Canvas tile = Canvas::createVirtual(300, 300);
        ui::setFill(tile, 0x23171Du); tile.fillRect(0, 0, 300, 300);
        const auto blank = tile.getImageData(0, 0, 300, 300);
        const auto index = content().mobIndex(ids[i]);
        if (i == 3) {
            tile.save(); tile.translate(150, 150);
            renderer.drawRendererMobPicture(tile, index, Rarity::Super, 27, 0);
            tile.restore();
        } else sprites.drawMob(tile, index, Rarity::Super, 150, 150, 85, 0, 0);
        CHECK(testsupport::differingPixels(blank, tile.getImageData(0, 0, 300, 300)) > 1200);
        sheet.putImageData(tile.getImageData(0, 0, 300, 300), 300, 300, static_cast<int>(i * 300), 0);
    }
    if (const char* output = std::getenv("FLIX_HEL_VISUAL_DIR"))
        sheet.savePPM(std::string(output) + "/hel-mobs.ppm");
}

// Check that lurker creeps as a bush until a hit lands then runs as a leafy flower.
// Time O(T), space O(S) (including loadHelContent() and mobIndex()).
TEST(lurker_creeps_as_a_bush_until_a_hit_lands_then_runs_as_a_leafy_flower) {
    CHECK(loadHelContent());
    const std::uint16_t index = content().mobIndex("lurker");
    const MobConfig& lurker = content().mob(index);
    CHECK(lurker.disguise.present);
    CHECK_EQ(lurker.disguise.mobIndex, content().mobIndex("bush"));
    CHECK(lurker.disguise.hideRotation);
    CHECK(!lurker.hideRotation);
    // A flower face covered in leaves, its ring only drawn.
    CHECK(lurker.petalRing.present);
    CHECK(lurker.petalRing.flowerFace);
    CHECK(!lurker.petalRing.shootOnHit && !lurker.petalRing.combatOrbit);
    CHECK(lurker.petalRing.leaves > 0);
    const MobStats stats = content().mobStats(index, Rarity::Apex);
    CHECK(stats.speed > 0.0);
    CHECK_NEAR(stats.disguiseSpeed / stats.speed, 0.06, 1e-9);

    HelSim sim;
    const Entity mob = sim.mob("lurker", origin, Rarity::Apex);
    const Entity player = sim.player(origin + Vec2{300, 0});
    CHECK(sim.world.get<MobAi>(mob).disguised);
    CHECK((computeEntityState(sim.world, mob, sim.now) & net::StateDisguised) != 0);

    // Disguised: never faster than the bush's creep, and upright.
    double fastest = 0.0;
    for (int i = 0; i < 40; ++i) {
        sim.intent();
        fastest = std::max(fastest, sim.world.get<Motion>(mob).velocity.length());
        CHECK_EQ(sim.world.get<Transform>(mob).angle, 0.0);
    }
    CHECK(fastest <= stats.disguiseSpeed * 1.0001);
    CHECK(sim.world.get<MobAi>(mob).disguised);

    // The first hit that lands ends the disguise, for good.
    CHECK(sim.combat.applyDamage(sim.world, mob, player, 1e6, sim.now).applied > 0.0);
    CHECK(!sim.world.has<Dead>(mob));
    CHECK(!sim.world.get<MobAi>(mob).disguised);
    CHECK((computeEntityState(sim.world, mob, sim.now) & net::StateDisguised) == 0);

    fastest = 0.0;
    for (int i = 0; i < 40; ++i) {
        sim.intent();
        fastest = std::max(fastest, sim.world.get<Motion>(mob).velocity.length());
    }
    CHECK(fastest > stats.disguiseSpeed * 4.0);
    CHECK(fastest <= stats.speed * 1.0001);
    CHECK(!sim.world.get<MobAi>(mob).disguised);
}

// Check that lurker picture is a flower covered in leaves.
// Time O(bytes + T), space O(bytes + S).
TEST(lurker_picture_is_a_flower_covered_in_leaves) {
    CHECK(loadHelContent());
    SpriteCache sprites;
    CHECK(sprites.build(content(), testsupport::dataDir()));
    WorldRenderer renderer;
    renderer.setContent(&content()); renderer.setSprites(&sprites);
    // Get the green.
    // Callback time O(items), space O(1).
    const auto green = [](const std::vector<std::uint8_t>& px) {
        int n = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4)
            if (px[i + 1] > 120 && px[i] < 90 && px[i + 2] < 110) ++n;
        return n;
    };
    // Get the yellow.
    // Callback time O(items), space O(1).
    const auto yellow = [](const std::vector<std::uint8_t>& px) {
        int n = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4)
            if (px[i] > 200 && px[i + 1] > 200 && px[i + 2] < 140) ++n;
        return n;
    };
    Canvas sheet = Canvas::createVirtual(600, 300);
    ui::setFill(sheet, 0x23171Du); sheet.fillRect(0, 0, 600, 300);
    // The revealed flower, and the bush it passes for.
    Canvas tile = Canvas::createVirtual(300, 300);
    ui::setFill(tile, 0x23171Du); tile.fillRect(0, 0, 300, 300);
    tile.save(); tile.translate(150, 150);
    renderer.drawRendererMobPicture(tile, content().mobIndex("lurker"), Rarity::Super, 80, 0);
    tile.restore();
    const auto flower = tile.getImageData(0, 0, 300, 300);
    CHECK(green(flower) > 4000);   // the leaves
    CHECK(yellow(flower) > 4000);  // and the face still shows through them
    sheet.putImageData(flower, 300, 300, 0, 0);
    Canvas bush = Canvas::createVirtual(300, 300);
    ui::setFill(bush, 0x23171Du); bush.fillRect(0, 0, 300, 300);
    sprites.drawMob(bush, content().mobIndex("bush"), Rarity::Super, 150, 150, 160, 0, 0);
    sheet.putImageData(bush.getImageData(0, 0, 300, 300), 300, 300, 300, 0);
    if (const char* output = std::getenv("FLIX_HEL_VISUAL_DIR"))
        sheet.savePPM(std::string(output) + "/lurker.ppm");
}

// Check that a disguise is refused on a mob that shoots.
// Time O(items + T), space O(S) (including loadHelContent()).
TEST(a_disguise_is_refused_on_a_mob_that_shoots) {
    CHECK(loadHelContent());
    for (std::uint16_t i = 0; i < content().mobCount(); ++i) {
        const MobConfig& config = content().mob(i);
        if (config.disguise.present) CHECK(!config.projectile.present);
    }
}
