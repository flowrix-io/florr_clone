#include "test.h"

#include "server/systems/combat.h"
#include "shared/core/world.h"
#include "shared/game/components.h"
#include "shared/game/config.h"
#include "shared/game/elements.h"
#include "shared/game/spatial.h"
#include "shared/net/protocol.h"

#include <cmath>
#include <string>
#include <vector>
#include "fixture_content.h"
#include "test_data.h"

using namespace flix;

namespace {

// Petal elements and their reactions (shared/game/elements.h). The figures the
// combat tests check are read from kReactions on purpose: they are balance
// numbers meant to be tuned, and what is under test is that a reaction lands
// its own, whatever they are.

int id(Reaction reaction) { return static_cast<int>(reaction); }

// --- the pure resolver -------------------------------------------------------

constexpr double kNow = 100000.0;

ElementOutcome hit(ElementalState& state, Element element, double at = kNow) {
    return resolveElementHit(state, element, true, at);
}

TEST(a_lone_element_leaves_an_aura_and_reacts_with_nothing) {
    ElementalState state;
    const ElementOutcome first = hit(state, Element::Fire);
    CHECK_EQ(id(first.reaction), id(Reaction::None));
    CHECK(state.hasAura(Element::Fire, kNow + 1.0));
    CHECK(!state.hasAura(Element::Fire, kNow + kElementAuraMillis));
}

TEST(pyro_on_hydro_vaporizes_and_consumes_both_auras) {
    ElementalState state;
    hit(state, Element::Water);
    const ElementOutcome out = hit(state, Element::Fire, kNow + 100.0);
    CHECK_EQ(id(out.reaction), id(Reaction::Vaporize));
    CHECK(out.triggered);
    CHECK(out.converts);
    CHECK(!state.hasAura(Element::Water, kNow + 101.0));
    CHECK(!state.hasAura(Element::Fire, kNow + 101.0));
}

TEST(every_pair_makes_the_reaction_it_was_asked_for) {
    struct Pair {
        Element first;
        Element second;
        Reaction made;
    };
    const Pair pairs[] = {
        {Element::Fire, Element::Water, Reaction::Vaporize},
        {Element::Water, Element::Fire, Reaction::Vaporize},
        {Element::Water, Element::Ice, Reaction::Freeze},
        {Element::Ice, Element::Fire, Reaction::LesserVaporize},
        {Element::Ice, Element::Lightning, Reaction::Conduct},
        {Element::Water, Element::Lightning, Reaction::Charged},
        {Element::Fire, Element::Fire, Reaction::Burning},
        {Element::Ice, Element::Ice, Reaction::ExtremeCold},
        {Element::Poison, Element::Poison, Reaction::Venom},
    };
    for (const Pair& pair : pairs) {
        ElementalState state;
        hit(state, pair.first);
        CHECK_EQ(id(hit(state, pair.second, kNow + 10.0).reaction), id(pair.made));
    }
}

TEST(pairs_with_no_reaction_just_add_auras) {
    ElementalState state;
    hit(state, Element::Fire);
    CHECK_EQ(id(hit(state, Element::Lightning).reaction), id(Reaction::None));
    CHECK_EQ(id(hit(state, Element::Poison).reaction), id(Reaction::None));
    CHECK(state.hasAura(Element::Fire, kNow));
    CHECK(state.hasAura(Element::Lightning, kNow));
    CHECK(state.hasAura(Element::Poison, kNow));
    // Hydro then finds the first aura it reacts with: Pyro, for Vaporize.
    CHECK_EQ(id(hit(state, Element::Water).reaction), id(Reaction::Vaporize));
    CHECK(state.hasAura(Element::Lightning, kNow));
}

TEST(a_running_reaction_converts_its_elements_until_it_runs_out) {
    ElementalState state;
    hit(state, Element::Fire);
    hit(state, Element::Water);  // Vaporize
    const ElementOutcome later = hit(state, Element::Fire, kNow + 1000.0);
    CHECK_EQ(id(later.reaction), id(Reaction::Vaporize));
    CHECK(!later.triggered);
    CHECK(later.converts);
    // Converted damage is the reaction's, not an element's: it leaves no aura.
    CHECK(!state.hasAura(Element::Fire, kNow + 1000.0));
    // Something that is not one of its elements is left alone.
    CHECK_EQ(id(hit(state, Element::Lightning, kNow + 1000.0).reaction), id(Reaction::None));
    // And past its window Pyro is plain Pyro again.
    const ElementOutcome after = hit(state, Element::Fire, kNow + kReactionMillis + 1.0);
    CHECK_EQ(id(after.reaction), id(Reaction::None));
}

TEST(a_new_pair_replaces_the_running_reaction) {
    ElementalState state;
    hit(state, Element::Fire);
    hit(state, Element::Water);  // Vaporize
    hit(state, Element::Lightning, kNow + 10.0);
    const ElementOutcome out = hit(state, Element::Water, kNow + 20.0);
    CHECK_EQ(id(out.reaction), id(Reaction::Charged));
    CHECK(out.triggered);
    CHECK_EQ(id(state.running(kNow + 30.0)), id(Reaction::Charged));
}

TEST(a_drip_never_leaves_an_aura_or_starts_a_reaction) {
    ElementalState state;
    CHECK_EQ(id(resolveElementHit(state, Element::Poison, false, kNow).reaction),
             id(Reaction::None));
    CHECK(!state.hasAura(Element::Poison, kNow));
    hit(state, Element::Poison);
    CHECK_EQ(id(resolveElementHit(state, Element::Poison, false, kNow).reaction),
             id(Reaction::None));
    // Once Venom runs, the drip is converted by it.
    hit(state, Element::Poison);
    const ElementOutcome drip = resolveElementHit(state, Element::Poison, false, kNow + 1.0);
    CHECK_EQ(id(drip.reaction), id(Reaction::Venom));
    CHECK(drip.converts);
}

TEST(glitch_enhances_the_four_reactions_that_have_a_super_form) {
    struct Case {
        Element first;
        Element second;
        Reaction enhanced;
    };
    const Case cases[] = {
        {Element::Ice, Element::Lightning, Reaction::Superconduct},
        {Element::Water, Element::Lightning, Reaction::Supercharged},
        {Element::Fire, Element::Water, Reaction::RapidVaporize},
        {Element::Water, Element::Ice, Reaction::DeepFreeze},
    };
    for (const Case& c : cases) {
        ElementalState state;
        hit(state, c.first);
        hit(state, c.second);
        const ElementOutcome out = hit(state, Element::Glitch, kNow + 10.0);
        CHECK_EQ(id(out.reaction), id(c.enhanced));
        CHECK(out.triggered);
        CHECK(!out.converts);  // glitch's own damage is untouched
        CHECK_EQ(id(state.running(kNow + 20.0)), id(c.enhanced));
        // Still converting the same two elements, on the same clock.
        CHECK_EQ(id(hit(state, c.first, kNow + 30.0).reaction), id(c.enhanced));
        CHECK_EQ(id(state.running(kNow + kReactionMillis + 1.0)), id(Reaction::None));
    }
}

TEST(glitch_does_nothing_on_its_own) {
    ElementalState state;
    CHECK_EQ(id(hit(state, Element::Glitch).reaction), id(Reaction::None));
    CHECK(!state.hasAura(Element::Glitch, kNow));
    // Nor to a reaction with no super form.
    hit(state, Element::Fire);
    hit(state, Element::Fire);  // Burning
    CHECK_EQ(id(hit(state, Element::Glitch).reaction), id(Reaction::None));
    CHECK_EQ(id(state.running(kNow)), id(Reaction::Burning));
    // And it never makes a reaction with an aura.
    ElementalState fresh;
    hit(fresh, Element::Water);
    CHECK_EQ(id(hit(fresh, Element::Glitch).reaction), id(Reaction::None));
    CHECK(fresh.hasAura(Element::Water, kNow));
}

TEST(wind_is_inert) {
    ElementalState state;
    hit(state, Element::Fire);
    CHECK_EQ(id(hit(state, Element::Wind).reaction), id(Reaction::None));
    CHECK(!state.hasAura(Element::Wind, kNow));
    CHECK(state.hasAura(Element::Fire, kNow));
}

TEST(a_burn_adds_what_it_had_left_and_restarts_its_clock) {
    ElementalState state;
    state.addBurn(10.0, 2000.0, NULL_ENTITY, Reaction::Burning, kNow);
    CHECK_NEAR(state.dotPerSecond, 10.0, 1e-9);
    // Half-way: 10 left, plus 20 more, spread over a fresh 2 s.
    state.addBurn(10.0, 2000.0, NULL_ENTITY, Reaction::Burning, kNow + 1000.0);
    CHECK_NEAR(state.dotPerSecond, 15.0, 1e-9);
    CHECK_NEAR(state.dotUntilMillis, kNow + 3000.0, 1e-9);
}

TEST(element_names_parse_with_their_reaction_aliases) {
    Element out = Element::None;
    CHECK(parseElement("fire", out));
    CHECK_EQ(static_cast<int>(out), static_cast<int>(Element::Fire));
    CHECK(parseElement("cryo", out));
    CHECK_EQ(static_cast<int>(out), static_cast<int>(Element::Ice));
    CHECK(parseElement("ice", out));
    CHECK_EQ(static_cast<int>(out), static_cast<int>(Element::Ice));
    CHECK(parseElement("electro", out));
    CHECK_EQ(static_cast<int>(out), static_cast<int>(Element::Lightning));
    CHECK(parseElement("", out));
    CHECK_EQ(static_cast<int>(out), static_cast<int>(Element::None));
    CHECK(!parseElement("frost", out));
}

TEST(every_reaction_fits_below_the_triggered_bit) {
    CHECK(kReactionCount < kReactionTriggeredBit);
    for (std::size_t i = 1; i < kReactionCount; ++i) {
        const ReactionSpec& spec = kReactions[i];
        CHECK(spec.name[0] != '\0');
        CHECK(spec.damageScale >= 1.0);
        CHECK(elementReacts(spec.a));
        CHECK(elementReacts(spec.b));
    }
}

// --- content -----------------------------------------------------------------

struct ElementContent {
    ContentRegistry registry;
    std::string error;
    bool ok = false;
    std::uint16_t target = kInvalidIndex;
    std::uint16_t fire = kInvalidIndex;
    std::uint16_t water = kInvalidIndex;
    std::uint16_t ice = kInvalidIndex;
    std::uint16_t lightning = kInvalidIndex;
    std::uint16_t plain = kInvalidIndex;
    std::uint16_t glitched = kInvalidIndex;
};

const ElementContent& elementContent() {
    static const ElementContent state = [] {
        ElementContent c;
        c.ok = test::loadFixtureContent(c.registry, testsupport::tempDir("flix_element_tests"),
            R"({"target":{"name":"Target","health":500,"damage":0,"size":1,"speed":0.2}})",
            R"({
              "ember":{"name":"Ember","damage":100,"health":50,"size":1,"element":"fire"},
              "drop":{"name":"Drop","damage":100,"health":50,"size":1,"element":"hydro"},
              "shard":{"name":"Shard","damage":100,"health":50,"size":1,"element":"cryo"},
              "spark":{"name":"Spark","damage":100,"health":50,"size":1,"element":"lightning"},
              "plain":{"name":"Plain","damage":100,"health":50,"size":1},
              "glitch_plain":{"name":"Glitch Plain","damage":100,"health":50,"size":1}
            })",
            c.error);
        c.target = c.registry.mobIndex("target");
        c.fire = c.registry.petalIndex("ember");
        c.water = c.registry.petalIndex("drop");
        c.ice = c.registry.petalIndex("shard");
        c.lightning = c.registry.petalIndex("spark");
        c.plain = c.registry.petalIndex("plain");
        c.glitched = c.registry.petalIndex("glitch_plain");
        return c;
    }();
    return state;
}

TEST(petals_json_element_is_read_onto_the_petal) {
    const ElementContent& c = elementContent();
    CHECK(c.ok);
    if (!c.ok) return;
    CHECK_EQ(static_cast<int>(c.registry.petal(c.fire).element), static_cast<int>(Element::Fire));
    CHECK_EQ(static_cast<int>(c.registry.petal(c.water).element),
             static_cast<int>(Element::Water));
    CHECK_EQ(static_cast<int>(c.registry.petal(c.ice).element), static_cast<int>(Element::Ice));
    CHECK_EQ(static_cast<int>(c.registry.petal(c.plain).element),
             static_cast<int>(Element::None));
}

TEST(an_unknown_element_is_refused_at_load) {
    ContentRegistry registry;
    std::string error;
    const bool ok = test::loadFixtureContent(
        registry, testsupport::tempDir("flix_element_bad"),
        R"({"target":{"name":"Target","health":500,"damage":0,"size":1,"speed":0.2}})",
        R"({"bad":{"name":"Bad","damage":1,"health":1,"size":1,"element":"frost"}})", error);
    CHECK(!ok);
    CHECK(error.find("frost") != std::string::npos);
}

TEST(the_shipped_petals_all_name_known_elements) {
    // Loading at all is the proof every element petals.json names parses (an
    // unknown one refuses the load); the count, that they reached the petals.
    const ContentRegistry& shipped = testsupport::shippedContent();
    std::size_t tagged = 0;
    for (std::size_t i = 0; i < shipped.petalCount(); ++i) {
        if (shipped.petal(static_cast<std::uint16_t>(i)).element != Element::None) ++tagged;
    }
    CHECK(tagged > 0);
}

// --- combat ------------------------------------------------------------------

struct Sim {
    World world;
    EventQueue events;
    CombatSystem combat;
    std::uint32_t nextNetId = 1;
    double now = 10000.0;

    Sim() { combat.content = &elementContent().registry; }

    Entity actor(Vec2 at, double health, Team team) {
        const Entity e = world.create();
        world.add<Transform>(e, Transform{at, 0.0});
        world.add<Motion>(e);
        world.add<Body>(e, Body{20.0, 1.0});
        world.add<Health>(e, Health{health, health, 0.0, 0.0});
        world.add<Faction>(e, Faction{team, false});
        world.add<NetId>(e, NetId{nextNetId++});
        return e;
    }

    Entity player(Vec2 at) {
        const Entity e = actor(at, 1e9, Team::Players);
        world.add<PlayerTag>(e);
        world.add<PlayerProgress>(e);
        return e;
    }

    Entity mob(Vec2 at) {
        const Entity e = actor(at, 1e9, Team::Hostiles);
        world.add<MobTag>(e);
        world.add<MobType>(e, MobType{elementContent().target, Rarity::Common, 1.0});
        world.add<Bounty>(e, Bounty{});
        return e;
    }

    Entity petal(Entity owner, std::uint16_t configIndex) {
        const Entity e = world.create();
        world.add<Transform>(e, Transform{{0.0, 0.0}, 0.0});
        world.add<Body>(e, Body{10.0, 1.0});
        world.add<Health>(e, Health{1e9, 1e9, 0.0, 0.0});
        PetalInstance instance;
        instance.owner = owner;
        instance.configIndex = configIndex;
        world.add<PetalInstance>(e, instance);
        world.add<NetId>(e, NetId{nextNetId++});
        return e;
    }

    /// One landed hit of `amount` from `source`, late enough that no post-hit
    /// window is still shut, and the damage event it reported.
    WireEvent strike(Entity victim, Entity source, double amount,
                     DamageKind kind = DamageKind::Direct) {
        now += 500.0;
        events.clear();
        combat.beginTick(world, now, net::kTickSeconds, events);
        combat.applyDamage(world, victim, source, amount, now, kind);
        WireEvent found;
        const std::uint32_t victimId = world.get<NetId>(victim).value;
        for (const WireEvent& event : events.events()) {
            if (event.kind == net::EventKind::Damage && event.netId == victimId) found = event;
        }
        return found;
    }
};

Reaction reactionOf(const WireEvent& event) {
    return static_cast<Reaction>(event.reaction & ~kReactionTriggeredBit);
}
bool triggered(const WireEvent& event) { return (event.reaction & kReactionTriggeredBit) != 0; }

TEST(a_fire_hit_on_a_wet_mob_lands_as_vaporize) {
    const ElementContent& c = elementContent();
    if (!c.ok) return;
    Sim sim;
    const Entity owner = sim.player({0.0, 0.0});
    const Entity target = sim.mob({100.0, 0.0});
    const Entity drop = sim.petal(owner, c.water);
    const Entity ember = sim.petal(owner, c.fire);

    const WireEvent wet = sim.strike(target, drop, 100.0);
    CHECK_NEAR(wet.amount, 100.0, 1e-9);
    CHECK_EQ(id(reactionOf(wet)), id(Reaction::None));

    const WireEvent burst = sim.strike(target, ember, 100.0);
    const double scale = reactionSpec(Reaction::Vaporize).damageScale;
    CHECK_NEAR(burst.amount, 100.0 * scale, 1e-9);
    CHECK_EQ(id(reactionOf(burst)), id(Reaction::Vaporize));
    CHECK(triggered(burst));

    // Hydro again inside the window is converted too, but starts nothing.
    const WireEvent again = sim.strike(target, drop, 100.0);
    CHECK_NEAR(again.amount, 100.0 * scale, 1e-9);
    CHECK_EQ(id(reactionOf(again)), id(Reaction::Vaporize));
    CHECK(!triggered(again));
}

TEST(a_petal_with_no_element_is_untouched_by_a_running_reaction) {
    const ElementContent& c = elementContent();
    if (!c.ok) return;
    Sim sim;
    const Entity owner = sim.player({0.0, 0.0});
    const Entity target = sim.mob({100.0, 0.0});
    sim.strike(target, sim.petal(owner, c.water), 100.0);
    sim.strike(target, sim.petal(owner, c.fire), 100.0);
    const WireEvent plain = sim.strike(target, sim.petal(owner, c.plain), 100.0);
    CHECK_NEAR(plain.amount, 100.0, 1e-9);
    CHECK_EQ(id(reactionOf(plain)), id(Reaction::None));
}

TEST(freeze_slows_the_mob_it_lands_on) {
    const ElementContent& c = elementContent();
    if (!c.ok) return;
    Sim sim;
    const Entity owner = sim.player({0.0, 0.0});
    const Entity target = sim.mob({100.0, 0.0});
    sim.strike(target, sim.petal(owner, c.water), 100.0);
    sim.strike(target, sim.petal(owner, c.ice), 100.0);
    const Afflictions* afflictions = sim.world.tryGet<Afflictions>(target);
    CHECK(afflictions != nullptr);
    if (afflictions == nullptr) return;
    CHECK(afflictions->slowed(sim.now));
    CHECK_NEAR(afflictions->slowFactor, reactionSpec(Reaction::Freeze).slowFactor, 1e-9);
}

TEST(conduct_strips_the_mobs_armour) {
    const ElementContent& c = elementContent();
    if (!c.ok) return;
    Sim sim;
    const Entity owner = sim.player({0.0, 0.0});
    const Entity target = sim.mob({100.0, 0.0});
    sim.strike(target, sim.petal(owner, c.ice), 100.0);
    sim.strike(target, sim.petal(owner, c.lightning), 100.0);
    const Afflictions* afflictions = sim.world.tryGet<Afflictions>(target);
    CHECK(afflictions != nullptr);
    if (afflictions == nullptr) return;
    const ReactionSpec& spec = reactionSpec(Reaction::Conduct);
    CHECK_NEAR(afflictions->armorShred, 100.0 * spec.damageScale * spec.armorShredShare, 1e-9);
}

TEST(glitch_turns_conduct_into_superconduct_without_scaling_itself) {
    const ElementContent& c = elementContent();
    if (!c.ok) return;
    Sim sim;
    const Entity owner = sim.player({0.0, 0.0});
    const Entity target = sim.mob({100.0, 0.0});
    sim.strike(target, sim.petal(owner, c.ice), 100.0);
    sim.strike(target, sim.petal(owner, c.lightning), 100.0);
    const WireEvent glitch =
        sim.strike(target, sim.petal(owner, c.glitched), 100.0, DamageKind::Glitch);
    CHECK_NEAR(glitch.amount, 100.0, 1e-9);
    CHECK_EQ(id(reactionOf(glitch)), id(Reaction::Superconduct));
    CHECK(triggered(glitch));
    const WireEvent cold = sim.strike(target, sim.petal(owner, c.ice), 100.0);
    CHECK_NEAR(cold.amount, 100.0 * reactionSpec(Reaction::Superconduct).damageScale, 1e-9);
    CHECK_EQ(id(reactionOf(cold)), id(Reaction::Superconduct));
}

TEST(burning_keeps_burning_after_the_hit_as_its_own_damage) {
    const ElementContent& c = elementContent();
    if (!c.ok) return;
    Sim sim;
    const Entity owner = sim.player({0.0, 0.0});
    const Entity target = sim.mob({100.0, 0.0});
    const Entity ember = sim.petal(owner, c.fire);
    sim.strike(target, ember, 100.0);
    sim.strike(target, ember, 100.0);  // Burning
    const Health before = sim.world.get<Health>(target);

    // The next tick pays out a tick's worth of the burn, reported as Burning,
    // credited to the flower, and not scaled again by the reaction.
    sim.now += net::kTickMillis;
    sim.events.clear();
    sim.combat.beginTick(sim.world, sim.now, net::kTickSeconds, sim.events);
    const ReactionSpec& spec = reactionSpec(Reaction::Burning);
    const double perSecond = 100.0 * spec.damageScale * spec.dotShare;
    CHECK_NEAR(before.current - sim.world.get<Health>(target).current,
               perSecond * net::kTickSeconds, 1e-6);
    bool reported = false;
    for (const WireEvent& event : sim.events.events()) {
        if (event.kind != net::EventKind::Damage) continue;
        CHECK_EQ(id(reactionOf(event)), id(Reaction::Burning));
        CHECK(!triggered(event));
        CHECK(event.dealtBy == owner);
        reported = true;
    }
    CHECK(reported);
}

TEST(flowers_react_too) {
    const ElementContent& c = elementContent();
    if (!c.ok) return;
    Sim sim;
    const Entity attacker = sim.player({0.0, 0.0});
    // On the other side, so the attacker's petals may hit it.
    const Entity victim = sim.actor({100.0, 0.0}, 1e9, Team::Hostiles);
    sim.world.add<PlayerTag>(victim);
    sim.world.add<PlayerProgress>(victim);
    sim.strike(victim, sim.petal(attacker, c.water), 100.0);
    const WireEvent frozen = sim.strike(victim, sim.petal(attacker, c.ice), 100.0);
    CHECK_EQ(id(reactionOf(frozen)), id(Reaction::Freeze));
    CHECK(triggered(frozen));
    const Afflictions* afflictions = sim.world.tryGet<Afflictions>(victim);
    CHECK(afflictions != nullptr);
    if (afflictions == nullptr) return;
    // A flower's slow is the one its movement reads.
    CHECK(afflictions->webbed(sim.now));
}

TEST(poison_drips_are_converted_by_venom) {
    const ElementContent& c = elementContent();
    if (!c.ok) return;
    Sim sim;
    const Entity target = sim.mob({100.0, 0.0});
    sim.world.ensure<Afflictions>(target).elements.active = Reaction::Venom;
    sim.world.ensure<Afflictions>(target).elements.activeUntilMillis = sim.now + 100000.0;
    const WireEvent drip = sim.strike(target, NULL_ENTITY, 10.0, DamageKind::Poison);
    // A drip with no element named reads none off a missing source.
    CHECK_NEAR(drip.amount, 10.0, 1e-9);

    sim.now += 500.0;
    sim.events.clear();
    sim.combat.beginTick(sim.world, sim.now, net::kTickSeconds, sim.events);
    sim.combat.applyDamage(sim.world, target, NULL_ENTITY, 10.0, sim.now, DamageKind::Poison,
                           ElementalHit::of(Element::Poison));
    double amount = 0;
    for (const WireEvent& event : sim.events.events()) {
        if (event.kind == net::EventKind::Damage) amount = event.amount;
    }
    CHECK_NEAR(amount, 10.0 * reactionSpec(Reaction::Venom).damageScale, 1e-9);
}

} // namespace
