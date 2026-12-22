// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "client/camera.h"
#include "client/render/world_renderer.h"
#include "client/world_view.h"
#include "server/systems/combat.h"
#include "shared/ecs/command_buffer.h"
#include "shared/ecs/components/bounty.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/effect.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/petal.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/query.h"
#include "shared/ecs/world.h"
#include "shared/game/config.h"
#include "shared/game/map_elements.h"
#include "shared/game/spatial.h"
#include "shared/net/protocol.h"

#include <cmath>
#include <string>
#include <vector>
#include "fixture_content.h"
#include "render_rig.h"

using namespace flix;

namespace {

// A glitch petal's hit is rolled on the server and painted green on the client.
// The percentages here are written out rather than read from combat.h: they are
// what was asked for, and a constant a test reads out of the code under test
// cannot catch that code changing it.

constexpr double kPetalDamage = 100.0;
constexpr double kWeakHit = 50.0;     // -50%
constexpr double kStrongHit = 176.25;  // +76.25%

/// Hand-written, never the shipped tables. `plain` and `glitch_plain` are one
/// petal and its form. `bolt` is there to show a form outranks the cyan of the
/// petal it copied.
struct GlitchContent {
    ContentRegistry registry;
    std::string error;
    bool ok = false;
    std::uint16_t target = kInvalidIndex;
    std::uint16_t plain = kInvalidIndex;
    std::uint16_t glitched = kInvalidIndex;
    std::uint16_t glitchedBolt = kInvalidIndex;
};

// Get the glitch content.
// Time O(T), space O(S).
const GlitchContent& glitchContent() {
    // Read the current state.
    // Callback time O(T), space O(S) (including loadFixtureContent() and tempDir()).
    static const GlitchContent state = [] {
        GlitchContent c;
        c.ok = test::loadFixtureContent(c.registry, testsupport::tempDir("flix_glitch_tests"),
            R"({"target":{"name":"Target","health":500,"damage":0,"size":1,"speed":0.2}})",
            R"({
              "plain":{"name":"Plain","damage":100,"health":50,"size":1},
              "glitch_plain":{"name":"Glitch Plain","damage":100,"health":50,"size":1},
              "bolt":{"name":"Bolt","damage":100,"health":50,"size":1,"lightningDamage":true},
              "glitch_bolt":{"name":"Glitch Bolt","damage":100,"health":50,"size":1,
                             "lightningDamage":true}
            })",
            c.error);
        c.target = c.registry.mobIndex("target");
        c.plain = c.registry.petalIndex("plain");
        c.glitched = c.registry.petalIndex("glitch_plain");
        c.glitchedBolt = c.registry.petalIndex("glitch_bolt");
        return c;
    }();
    return state;
}

/// The world plus the four things a combat tick needs, the shape
/// combat_tests.cpp and lightning_tests.cpp use.
struct Sim {
    World world;
    SpatialGrid grid;
    CommandBuffer commands{world};
    EventQueue events;
    CombatSystem combat;
    Query<Transform, Body> collidable{world};
    std::uint32_t nextNetId = 1;
    double now = 10000.0;

    // Look up the actor.
    // Time O(1), space O(1).
    Entity actor(Vec2 at, double radius, double health, Team team) {
        const Entity e = world.create();
        world.add<Transform>(e, Transform{at, 0.0});
        world.add<Motion>(e);
        world.add<Body>(e, Body{radius, 1.0});
        world.add<Health>(e, Health{health, health, 0.0, 0.0});
        world.add<Faction>(e, Faction{team, false});
        world.add<NetId>(e, NetId{nextNetId++});
        return e;
    }

    // Look up the player.
    // Time O(1), space O(1).
    Entity player(Vec2 at) {
        const Entity e = actor(at, 20.0, 1e9, Team::Players);
        world.add<PlayerTag>(e);
        world.add<PlayerProgress>(e);
        return e;
    }

    /// Enough health that a long run of hits never kills it.
    /// Look up the mob.
    /// Time O(T), space O(S) (including glitchContent()).
    Entity mob(Vec2 at) {
        const Entity e = actor(at, 20.0, 1e9, Team::Hostiles);
        world.add<MobTag>(e);
        world.add<MobType>(e, MobType{glitchContent().target, Rarity::Common, 1.0});
        world.add<Bounty>(e, Bounty{});
        return e;
    }

    /// A petal of `owner`'s sitting on `at`, with enough health to outlast a test.
    /// Look up the petal.
    /// Time O(1), space O(1).
    Entity petal(Entity owner, Vec2 at, std::uint16_t configIndex) {
        const Entity e = world.create();
        world.add<Transform>(e, Transform{at, 0.0});
        world.add<Body>(e, Body{10.0, 1.0});
        world.add<Health>(e, Health{1e9, 1e9, 0.0, 0.0});
        PetalInstance instance;
        instance.owner = owner;
        instance.configIndex = configIndex;
        world.add<PetalInstance>(e, instance);
        world.add<NetId>(e, NetId{nextNetId++});
        return e;
    }

    /// The one-tick field a lightning petal's strike leaves at `at`, as
    /// PetalSystem::emitDamageBurst lays it: `glitch` is a glitch lightning's.
    /// Get the strike.
    /// Time O(1), space O(1).
    Entity strike(Entity owner, Vec2 at, bool glitch) {
        const Entity e = world.create();
        world.add<GroundEffectTag>(e);
        world.add<Transform>(e, Transform{at, 0.0, Realm::Overworld});
        world.add<GroundEffect>(e, GroundEffect{GroundEffectKind::Poison, owner, 300.0, 0.0,
                                                1.0, Rarity::Common, kPetalDamage, 0.0});
        world.add<Lifetime>(e, Lifetime{net::kTickSeconds * 1.5});
        world.add<LightningBurst>(e, LightningBurst{glitch});
        return e;
    }

    /// One tick, far enough after the last that no hit window is still shut.
    /// Advance the simulation by one step.
    /// Time O(entities + T), space O(S).
    void step() {
        now += 1000.0;
        events.clear();
        grid.clear();
        // Add the body to the spatial grid.
        // Callback time O(cells + newSlots), space O(S) (including insert()).
        collidable.each([&](Entity e, Transform& transform, Body& body) {
            grid.insert(e, Realm::Overworld, transform.position, body.radius);
        });
        combat.run(world, grid, glitchContent().registry, now, net::kTickSeconds, commands, events);
    }

    /// This tick's numbers on `e`.
    /// Find the numbers on the target.
    /// Time O(events), space O(events) (amortized).
    std::vector<WireEvent> numbersOn(Entity e) {
        std::vector<WireEvent> out;
        const std::uint32_t id = world.get<NetId>(e).value;
        for (const WireEvent& event : events.events()) {
            if (event.kind == net::EventKind::Damage && event.netId == id) out.push_back(event);
        }
        return out;
    }
};

// Check for a green pixel.
// Time O(1), space O(1).
bool isGreen(const WireEvent& event) { return (event.flag & net::DamageGlitch) != 0; }

/// How many of a run's hits came out at each of the three amounts, and how many
/// came out at anything else, which should be none.
struct Tally {
    int weak = 0;
    int strong = 0;
    int regular = 0;
    int other = 0;
    double sum = 0;

    // Add an entry to the tally.
    // Time O(1), space O(1).
    void add(double amount) {
        sum += amount;
        if (std::fabs(amount - kWeakHit) < 1e-6) ++weak;
        else if (std::fabs(amount - kStrongHit) < 1e-6) ++strong;
        else if (std::fabs(amount - kPetalDamage) < 1e-6) ++regular;
        else ++other;
    }
    // Get the total.
    // Time O(1), space O(1).
    int total() const { return weak + strong + regular + other; }
};

/// Each share within 3 points of its target and the average within 4 of 118%.
/// The stream is seeded, so a run is the same every time; the bands are wide
/// enough to survive a change of seed (more than 4 sigma at this many hits) and
/// narrow enough to catch a percentage being wrong.
/// Check the shares.
/// Time O(1), space O(1).
void checkShares(const Tally& tally) {
    CHECK_EQ(tally.other, 0);
    const double total = tally.total();
    CHECK(total > 0.0);
    CHECK_NEAR(tally.weak / total, 0.25, 0.03);
    CHECK_NEAR(tally.strong / total, 0.40, 0.03);
    CHECK_NEAR(tally.regular / total, 0.35, 0.03);
    CHECK_NEAR(tally.sum / total, 118.0, 4.0);
}

constexpr int kFrameSize = 400;
constexpr Vec2 kHitAt{1000.0, 1000.0};

/// One frame of one number reported with `flags`, and the channels' sums over
/// every pixel painted. Nothing else is on the screen; the outline is a
/// near-black grey that adds to all three alike.
struct Ink {
    double r = 0;
    double g = 0;
    double b = 0;
    std::size_t pixels = 0;
};

/// Sums the channels of every pixel that is not black.
/// Get the ink.
/// Time O(items), space O(1).
Ink inkOf(const std::vector<std::uint8_t>& rgba) {
    Ink ink;
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) {
        if (rgba[i] == 0 && rgba[i + 1] == 0 && rgba[i + 2] == 0) continue;
        ink.r += rgba[i];
        ink.g += rgba[i + 1];
        ink.b += rgba[i + 2];
        ++ink.pixels;
    }
    return ink;
}

/// A frame of one lightning strike with `flags` on its event, minus a frame of
/// the bare ground, channel by channel: what the bolts alone added.
/// Render the bolts.
/// Time O(T), space O(S).
Ink renderBolts(std::uint8_t flags) {
    // Render the next frame.
    // Callback time O(T), space O(S) (including setRealm() and ingestEvents()).
    const auto frame = [&](bool strike) {
        Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
        const Camera camera = testsupport::frameCamera(kFrameSize, kHitAt);
        WorldView view;
        view.setRealm(Realm::Overworld);
        WorldRenderer renderer;
        if (strike) {
            ViewEvent e;
            e.kind = net::EventKind::Lightning;
            e.position = kHitAt;
            e.radius = 1000.0;
            e.flag = flags;
            e.points = {{kHitAt.x + 150.0, kHitAt.y}, {kHitAt.x, kHitAt.y + 150.0}};
            view.events().push_back(e);
            renderer.ingestEvents(view);
        }
        renderer.update(0.0);
        renderer.draw(canvas, view, camera, kHitAt, 0.0);
        return inkOf(canvas.getImageData(0, 0, kFrameSize, kFrameSize));
    };
    const Ink ground = frame(false);
    const Ink bolts = frame(true);
    return Ink{bolts.r - ground.r, bolts.g - ground.g, bolts.b - ground.b, 0};
}

// Render the number.
// Time O(T), space O(S) (including fontsReady() and setRealm()).
Ink renderNumber(std::uint8_t flags) {
    CHECK(testsupport::fontsReady());
    Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
    const Camera camera = testsupport::frameCamera(kFrameSize, kHitAt);
    WorldView view;
    view.setRealm(Realm::Overworld);
    WorldRenderer renderer;
    renderer.options.hideOtherDamage = false;

    ViewEvent hit;
    hit.kind = net::EventKind::Damage;
    hit.netId = 7;
    hit.amount = 88.0;
    hit.position = kHitAt;
    hit.flag = flags;
    view.events().push_back(hit);
    renderer.ingestEvents(view);
    renderer.update(0.0);
    renderer.draw(canvas, view, camera, kHitAt, 0.0);

    return inkOf(canvas.getImageData(0, 0, kFrameSize, kFrameSize));
}

} // namespace

// Check that a glitch roll is 25 percent weak then 40 percent strong then regular.
// Time O(1), space O(1).
TEST(a_glitch_roll_is_25_percent_weak_then_40_percent_strong_then_regular) {
    CHECK_NEAR(glitchDamageScale(0.0), 0.5, 1e-12);
    CHECK_NEAR(glitchDamageScale(0.249), 0.5, 1e-12);
    CHECK_NEAR(glitchDamageScale(0.251), 1.7625, 1e-12);
    CHECK_NEAR(glitchDamageScale(0.649), 1.7625, 1e-12);
    CHECK_NEAR(glitchDamageScale(0.651), 1.0, 1e-12);
    CHECK_NEAR(glitchDamageScale(0.999), 1.0, 1e-12);
}

// Check that a glitch hit averages 118 percent of the petals damage.
// Time O(1), space O(1).
TEST(a_glitch_hit_averages_118_percent_of_the_petals_damage) {
    // Over evenly spaced rolls, so this is the table's own average and owes
    // nothing to the seed.
    constexpr int kRolls = 1000000;
    double sum = 0.0;
    for (int i = 0; i < kRolls; ++i) sum += glitchDamageScale((i + 0.5) / kRolls);
    CHECK_NEAR(sum / kRolls, 1.18, 1e-4);
}

// Check that a glitch petals hits are green and come at the three rolled amounts.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_glitch_petals_hits_are_green_and_come_at_the_three_rolled_amounts) {
    const GlitchContent& content = glitchContent();
    CHECK(content.ok);
    Sim sim;
    const Entity mob = sim.mob({0, 0});
    const Entity player = sim.player({600, 0});
    sim.petal(player, {25, 0}, content.glitched);

    Tally tally;
    for (int i = 0; i < 4000; ++i) {
        const double before = sim.world.get<Health>(mob).current;
        sim.step();
        // One number per exchange (kPetalContactExchanges) of each of the
        // tick's contact bites, each rolled.
        const std::vector<WireEvent> numbers = sim.numbersOn(mob);
        CHECK_EQ(numbers.size(),
                 std::size_t(kPetalContactExchanges * sim.combat.contactBites()));
        double lost = 0.0;
        for (const WireEvent& number : numbers) {
            CHECK(isGreen(number));
            tally.add(number.amount);
            lost += number.amount;
        }
        // The numbers are what the bar actually lost, not repainted labels.
        CHECK_NEAR(before - sim.world.get<Health>(mob).current, lost, 1e-6);
    }
    CHECK(tally.total() >= 4000 * kPetalContactExchanges);
    checkShares(tally);
}

// Check that an ordinary petals hits are never green and never rolled.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_ordinary_petals_hits_are_never_green_and_never_rolled) {
    const GlitchContent& content = glitchContent();
    CHECK(content.ok);
    Sim sim;
    const Entity mob = sim.mob({0, 0});
    const Entity player = sim.player({600, 0});
    sim.petal(player, {25, 0}, content.plain);

    for (int i = 0; i < 200; ++i) {
        sim.step();
        const std::vector<WireEvent> numbers = sim.numbersOn(mob);
        CHECK_EQ(numbers.size(),
                 std::size_t(kPetalContactExchanges * sim.combat.contactBites()));
        for (const WireEvent& number : numbers) {
            CHECK(!isGreen(number));
            CHECK_NEAR(number.amount, kPetalDamage, 1e-9);
        }
    }
}

// Check that a glitch petals shot is rolled and green like its body.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_glitch_petals_shot_is_rolled_and_green_like_its_body) {
    const GlitchContent& content = glitchContent();
    CHECK(content.ok);
    Sim sim;
    const Entity mob = sim.mob({0, 0});
    const Entity player = sim.player({600, 0});

    Tally tally;
    for (int i = 0; i < 4000; ++i) {
        const Entity shot = sim.world.create();
        sim.world.add<ProjectileTag>(shot);
        Projectile projectile;
        projectile.owner = player;
        projectile.creditTo = player;
        projectile.damage = kPetalDamage;
        projectile.remainingDistance = 1000.0;
        projectile.petalConfigIndex = content.glitched;
        projectile.lastPosition = {-15, 0};
        sim.world.add<Projectile>(shot, projectile);
        sim.world.add<Transform>(shot, Transform{{-15, 0}, 0.0});
        sim.world.add<Motion>(shot, Motion{{0, 0}});
        sim.world.add<Body>(shot, Body{5.0, 0.1});

        sim.step();
        const std::vector<WireEvent> numbers = sim.numbersOn(mob);
        CHECK_EQ(numbers.size(), std::size_t(1));
        if (!numbers.empty()) {
            CHECK(isGreen(numbers[0]));
            tally.add(numbers[0].amount);
        }
        sim.world.destroy(shot);
    }
    CHECK_EQ(tally.total(), 4000);
    checkShares(tally);
}

// Check that a glitch form is green even when it copied a lightning petal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_glitch_form_is_green_even_when_it_copied_a_lightning_petal) {
    const GlitchContent& content = glitchContent();
    CHECK(content.ok);
    Sim sim;
    const Entity mob = sim.mob({0, 0});
    const Entity player = sim.player({600, 0});
    sim.petal(player, {25, 0}, content.glitchedBolt);

    sim.step();
    const std::vector<WireEvent> numbers = sim.numbersOn(mob);
    CHECK_EQ(numbers.size(), std::size_t(kPetalContactExchanges));
    for (const WireEvent& number : numbers) {
        CHECK(isGreen(number));
        CHECK((number.flag & net::DamageLightning) == 0);
    }
}

// Check that a glitch lightnings strike rolls each mob on its own and is green.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_glitch_lightnings_strike_rolls_each_mob_on_its_own_and_is_green) {
    const GlitchContent& content = glitchContent();
    CHECK(content.ok);
    Sim sim;
    const Entity near = sim.mob({0, 0});
    const Entity far = sim.mob({150, 0});
    const Entity player = sim.player({600, 600});

    Tally tally;
    int differed = 0;
    for (int i = 0; i < 4000; ++i) {
        const Entity burst = sim.strike(player, {50, 0}, true);
        sim.step();
        const std::vector<WireEvent> a = sim.numbersOn(near);
        const std::vector<WireEvent> b = sim.numbersOn(far);
        CHECK_EQ(a.size(), std::size_t(1));
        CHECK_EQ(b.size(), std::size_t(1));
        if (!a.empty() && !b.empty()) {
            // Green, and not the cyan a lightning strike is otherwise painted.
            CHECK(isGreen(a[0]));
            CHECK(isGreen(b[0]));
            CHECK((a[0].flag & net::DamageLightning) == 0);
            tally.add(a[0].amount);
            tally.add(b[0].amount);
            if (std::fabs(a[0].amount - b[0].amount) > 1e-6) ++differed;
        }
        if (sim.world.isAlive(burst)) sim.world.destroy(burst);
    }
    CHECK_EQ(tally.total(), 8000);
    checkShares(tally);
    // One roll per mob struck, not one per strike: two independent rolls
    // disagree 1 - (0.25^2 + 0.4^2 + 0.35^2) = 65.5% of the time.
    CHECK_NEAR(differed / 4000.0, 0.655, 0.03);
}

// Check that a plain lightning strike stays cyan and unrolled.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_plain_lightning_strike_stays_cyan_and_unrolled) {
    const GlitchContent& content = glitchContent();
    CHECK(content.ok);
    Sim sim;
    const Entity mob = sim.mob({0, 0});
    const Entity player = sim.player({600, 600});

    for (int i = 0; i < 200; ++i) {
        const Entity burst = sim.strike(player, {50, 0}, false);
        sim.step();
        const std::vector<WireEvent> numbers = sim.numbersOn(mob);
        CHECK_EQ(numbers.size(), std::size_t(1));
        if (!numbers.empty()) {
            CHECK(!isGreen(numbers[0]));
            CHECK((numbers[0].flag & net::DamageLightning) != 0);
            CHECK_NEAR(numbers[0].amount, kPetalDamage, 1e-9);
        }
        if (sim.world.isAlive(burst)) sim.world.destroy(burst);
    }
}

// Check that a glitch petal hitting a duellist is rolled and green.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_glitch_petal_hitting_a_duellist_is_rolled_and_green) {
    const GlitchContent& content = glitchContent();
    CHECK(content.ok);
    Sim sim;
    const Entity first = sim.player({0, 0});
    const Entity second = sim.player({600, 0});
    sim.world.get<Faction>(first).friendlyFireEnabled = true;
    sim.world.get<Faction>(second).friendlyFireEnabled = true;
    sim.petal(second, {25, 0}, content.glitched);

    Tally tally;
    for (int i = 0; i < 4000; ++i) {
        sim.step();
        const std::vector<WireEvent> numbers = sim.numbersOn(first);
        CHECK_EQ(numbers.size(), std::size_t(1));
        if (numbers.empty()) continue;
        CHECK(isGreen(numbers[0]));
        tally.add(numbers[0].amount);
    }
    CHECK_EQ(tally.total(), 4000);
    checkShares(tally);
}

// Check that a colony shares one glitch roll rather than rolling per termite.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_colony_shares_one_glitch_roll_rather_than_rolling_per_termite) {
    const GlitchContent& content = glitchContent();
    CHECK(content.ok);
    Sim sim;
    const Entity struck = sim.mob({0, 0});
    const Entity left = sim.mob({-60, 0});
    const Entity right = sim.mob({0, 60});
    sim.world.add<ColonyMember>(struck);
    sim.world.add<ColonyMember>(left);
    sim.world.add<ColonyMember>(right);
    const Entity player = sim.player({600, 0});
    // Clear of the other two, so `struck` is the only one this petal touches.
    sim.petal(player, {20, -20}, content.glitched);

    Tally tally;
    for (int i = 0; i < 4000; ++i) {
        sim.step();
        const std::vector<WireEvent> a = sim.numbersOn(struck);
        const std::vector<WireEvent> b = sim.numbersOn(left);
        const std::vector<WireEvent> c = sim.numbersOn(right);
        // One number per exchange (kPetalContactExchanges) of each of the
        // tick's contact bites, on each.
        const std::size_t hits =
            std::size_t(kPetalContactExchanges * sim.combat.contactBites());
        CHECK_EQ(a.size(), hits);
        CHECK_EQ(b.size(), hits);
        CHECK_EQ(c.size(), hits);
        if (a.size() != hits || b.size() != hits || c.size() != hits) continue;
        for (std::size_t h = 0; h < hits; ++h) {
            // One hit, split evenly: three shares of the same roll, all green.
            CHECK_NEAR(a[h].amount, b[h].amount, 1e-6);
            CHECK_NEAR(a[h].amount, c[h].amount, 1e-6);
            CHECK(isGreen(a[h]));
            CHECK(isGreen(b[h]));
            CHECK(isGreen(c[h]));
            tally.add(a[h].amount + b[h].amount + c[h].amount);
        }
    }
    CHECK(tally.total() >= 4000 * kPetalContactExchanges);
    checkShares(tally);
}

// Check that a glitch number is painted green and the others keep their colours.
// Time O(T), space O(S) (including renderNumber()).
TEST(a_glitch_number_is_painted_green_and_the_others_keep_their_colours) {
    // #00ff00: green is the whole of it. The near-black outline adds a little to
    // all three channels alike, so red and blue stay small rather than at zero.
    const Ink glitch = renderNumber(net::DamageGlitch);
    CHECK(glitch.pixels > 50);
    CHECK(glitch.r < glitch.g * 0.4);
    CHECK(glitch.b < glitch.g * 0.4);

    // Whose hit it was, added per viewer by the replicator, changes nothing.
    const Ink mine = renderNumber(net::DamageGlitch | net::DamageByViewer);
    CHECK(mine.pixels > 50);
    CHECK(mine.r < mine.g * 0.4);

    // An ordinary hit is still red-dominant.
    const Ink hit = renderNumber(0);
    CHECK(hit.pixels > 50);
    CHECK(hit.r > hit.g * 1.5);
}

// Check that a glitch lightnings bolts are green and a plain strikes stay white.
// Time O(T), space O(S) (including renderBolts()).
TEST(a_glitch_lightnings_bolts_are_green_and_a_plain_strikes_stay_white) {
    // What the bolts add over the bare ground, whatever colour that is. White
    // raises red and blue with green; #00ff00 raises green alone, and takes
    // red and blue away from the ground it covers.
    const Ink white = renderBolts(0);
    CHECK(white.r > 1000.0);
    CHECK(white.b > 1000.0);

    const Ink green = renderBolts(net::DamageGlitch);
    CHECK(green.g > 1000.0);
    CHECK(green.r < green.g * 0.2);
    CHECK(green.b < green.g * 0.2);
}

namespace {

/// A one-cell fixture map, with `properties` as its map properties, adopted as
/// the overworld.
/// Drain the world.
/// Time O(bytes + T), space O(bytes + S).
bool drainWorld(WorldMaps& out, const std::string& name, const std::string& properties) {
    const std::string dir = testsupport::tempDir("flix-glitch-drain-" + name);
    testsupport::writeText(dir + "/fixture.tsj", R"({"name": "fixture", "type": "tileset", "version": "1.10",
 "tilewidth": 300, "tileheight": 300, "tilecount": 1, "columns": 0,
 "grid": {"orientation": "orthogonal", "width": 300, "height": 300},
 "tiles": [{"id": 0, "image": "tiles/grass_c_0.svg", "imagewidth": 300, "imageheight": 300}]})");
    std::string body = R"({"type": "map", "orientation": "orthogonal", "infinite": false,
      "width": 1, "height": 1, "tilewidth": 256, "tileheight": 256,)";
    if (!properties.empty()) body += "\"properties\": [" + properties + "],";
    body += R"("tilesets": [{"firstgid": 1, "source": "fixture.tsj"}], "layers": [
        {"type": "tilelayer", "name": "ground", "width": 1, "height": 1, "data": [0]}]})";
    testsupport::writeText(dir + "/" + name + ".tmj", body);
    MapData map;
    std::string error;
    if (!map.loadTiled(dir + "/" + name + ".tmj", error)) return false;
    out.adoptSingle(std::move(map));
    return true;
}

}  // namespace

// Check that a map with glitch damage drains every flower in it green.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_map_with_glitch_damage_drains_every_flower_in_it_green) {
    CHECK(glitchContent().ok);
    WorldMaps maps;
    CHECK(drainWorld(maps, "drain",
                     R"({"name": "glitchDamagePerSecond", "type": "float", "value": 2})"));
    const MapData* map = maps.forRealm(Realm::Overworld);
    CHECK(map != nullptr);
    if (map == nullptr) return;
    CHECK_NEAR(map->glitchDamagePerSecond(), 2.0, 1e-9);

    Sim sim;
    sim.combat.worldMaps = &maps;
    const Entity flower = sim.player({0, 0});
    const double before = sim.world.get<Health>(flower).current;
    constexpr int kSteps = 50;
    for (int i = 0; i < kSteps; ++i) {
        sim.step();
        const std::vector<WireEvent> numbers = sim.numbersOn(flower);
        CHECK_EQ(numbers.size(), std::size_t(1));
        if (numbers.empty()) continue;
        CHECK(isGreen(numbers[0]));
        CHECK_NEAR(numbers[0].amount, 2.0 * net::kTickSeconds, 1e-9);
    }
    // 2 a second, by the simulated clock: dt is what the drain is paid in.
    // Loose: the flower's 1e9 pool rounds each drip in the seventh decimal.
    CHECK_NEAR(before - sim.world.get<Health>(flower).current, 2.0 * net::kTickSeconds * kSteps,
               1e-3);
}

// Check that a map without glitch damage drains nobody.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_map_without_glitch_damage_drains_nobody) {
    CHECK(glitchContent().ok);
    WorldMaps maps;
    CHECK(drainWorld(maps, "calm", ""));
    Sim sim;
    sim.combat.worldMaps = &maps;
    const Entity flower = sim.player({0, 0});
    const double before = sim.world.get<Health>(flower).current;
    for (int i = 0; i < 10; ++i) {
        sim.step();
        CHECK(sim.numbersOn(flower).empty());
    }
    CHECK_EQ(sim.world.get<Health>(flower).current, before);
}

// Check that a glitch drain scales with the realms rarity like a mob's damage.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_glitch_drain_scales_with_the_realms_rarity_like_a_mobs_damage) {
    CHECK(glitchContent().ok);
    WorldMaps maps;
    CHECK(drainWorld(maps, "scaled",
                     R"({"name": "glitchDamagePerSecond", "type": "float", "value": 2})"));
    // The 3x mob damage ladder, written out: rare is 9x, eternal 6561x.
    const std::pair<Rarity, double> cases[] = {{Rarity::Rare, 18.0}, {Rarity::Eternal, 13122.0}};
    for (const auto& [rarity, perSecond] : cases) {
        Sim sim;
        sim.combat.worldMaps = &maps;
        // Check the realm rarity.
        // Callback time O(1), space O(1).
        sim.combat.realmRarity = [rarity = rarity](Realm, Rarity& out) {
            out = rarity;
            return true;
        };
        const Entity flower = sim.player({0, 0});
        sim.step();
        const std::vector<WireEvent> numbers = sim.numbersOn(flower);
        CHECK_EQ(numbers.size(), std::size_t(1));
        if (numbers.empty()) continue;
        CHECK(isGreen(numbers[0]));
        CHECK_NEAR(numbers[0].amount, perSecond * net::kTickSeconds, 1e-6);
    }
}
