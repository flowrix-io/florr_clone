#include "test.h"

#include "server/replication.h"
#include "server/systems/combat.h"

using namespace flix;

namespace {
using Element = ElementalDamage;

struct ElementalFight {
    World world;
    CombatSystem combat;
    EventQueue events;
    Entity flower = world.create();
    Entity target = world.create();

    ElementalFight() {
        world.add<PlayerTag>(flower);
        world.add<Transform>(flower);
        world.add<MobTag>(target);
        world.add<Transform>(target);
        world.add<Health>(target, Health{10000, 10000});
        world.add<NetId>(target, NetId{42});
        combat.beginTick(world, 0, 0, events);
    }

    void hit(Element input, double time, Element output, double damage, double scale = 1.0) {
        events.clear();
        CHECK_NEAR(combat.applyDamage(world, target, flower, 100.0, time, DamageKind::Direct,
                                     {input, scale}).applied, damage, 1e-8);
        if (damage <= 0.0) return;
        CHECK_EQ(events.events().size(), std::size_t{1});
        if (!events.events().empty()) {
            CHECK_EQ(events.events().front().otherNetId, static_cast<unsigned>(output));
        }
    }
};
}

TEST(elemental_pairs_convert_only_matching_damage_and_glitch_upgrades_live_reactions) {
    for (const auto pyroFirst : {true, false}) {
        ElementalFight fight;
        const auto first = pyroFirst ? Element::Pyro : Element::Hydro;
        const auto second = pyroFirst ? Element::Hydro : Element::Pyro;
        fight.hit(Element::Glitch, 10, Element::Glitch, 100);
        fight.hit(first, 20, first, 100);
        fight.hit(second, 30, Element::Vaporize, 200);
        fight.hit(Element::None, 40, Element::None, 100);
        fight.hit(Element::Toxo, 50, Element::Toxo, 100);
        fight.hit(Element::Glitch, 60, Element::Glitch, 100);
        fight.hit(first, 70, Element::RapidVaporization, 250);
        fight.hit(second, 7100, second, 100);
    }
    struct Pair {
        Element first, second, reaction, upgraded;
        double multiplier, upgradedMultiplier;
    };
    for (const auto& pair : std::array{
             Pair{Element::Cryo, Element::Pyro, Element::Melt, Element::Melt, 1.5, 1.5},
             Pair{Element::Hydro, Element::Cryo, Element::Freeze, Element::DeepFreeze, 1.2, 1.5},
             Pair{Element::Cryo, Element::Electro, Element::Conduct, Element::Superconduct, 1.4, 1.9},
             Pair{Element::Hydro, Element::Electro, Element::Charged, Element::Supercharged, 1.6, 2.1},
         }) {
        ElementalFight fight;
        fight.hit(pair.first, 10, pair.first, 100);
        fight.hit(pair.second, 20, pair.reaction, 100 * pair.multiplier);
        fight.hit(Element::Glitch, 30, Element::Glitch, 100);
        fight.hit(pair.second, 40, pair.upgraded, 100 * pair.upgradedMultiplier);
    }
}

TEST(elemental_overload_needs_four_distinct_non_glitch_elements_and_bypasses_armor) {
    ElementalFight fight;
    fight.world.add<Armor>(fight.target, Armor{80});
    fight.hit(Element::Pyro, 10, Element::Pyro, 100);
    fight.hit(Element::Toxo, 20, Element::Toxo, 100);
    fight.hit(Element::Electro, 30, Element::Electro, 100);
    fight.hit(Element::Glitch, 40, Element::Glitch, 20);
    fight.hit(Element::Toxo, 50, Element::Venom, 125);
    fight.hit(Element::Cryo, 60, Element::Overload, 350);
    fight.hit(Element::Hydro, 70, Element::Overload, 350);
    fight.hit(Element::None, 80, Element::None, 20);
    fight.hit(Element::Cryo, 5000, Element::Cryo, 20);
}

TEST(elemental_self_reactions_tick_without_applying_new_marks) {
    struct Case { Element element, reaction; double scaledHit, pulse; };
    for (const auto& test : std::array{
             Case{Element::Pyro, Element::Burning, 125, 12},
             Case{Element::Cryo, Element::ExtremeCold, 120, 10},
             Case{Element::Toxo, Element::Venom, 125, 14},
         }) {
        ElementalFight fight;
        fight.hit(test.element, 10, test.element, 100);
        fight.hit(test.element, 20, test.reaction, test.scaledHit);
        const double start = fight.world.get<Health>(fight.target).current;
        for (int pulse = 1; pulse <= 4; ++pulse) {
            fight.events.clear();
            fight.combat.beginTick(fight.world, 20 + 750 * pulse, 0.0, fight.events);
            CHECK_NEAR(start - fight.world.get<Health>(fight.target).current,
                       test.pulse * pulse, 1e-8);
        }
        fight.combat.beginTick(fight.world, 4100, 0.0, fight.events);
        CHECK_NEAR(start - fight.world.get<Health>(fight.target).current, 4 * test.pulse, 1e-8);
        fight.hit(test.element, 4120, test.element, 100);
    }
}

TEST(elemental_mana_petals_strengthen_the_same_armor_piercing_type) {
    ElementalFight free;
    ElementalFight paid;
    free.world.add<Armor>(free.target, Armor{150});
    paid.world.add<Armor>(paid.target, Armor{150});
    free.hit(Element::Hydro, 10, Element::Hydro, 85, elementalPetalScale(false));
    paid.hit(Element::Hydro, 10, Element::Hydro, 125, elementalPetalScale(true));
    free.hit(Element::Cryo, 20, Element::Freeze, 0);
}

TEST(elemental_venom_requires_two_applications_not_one_poison_and_its_ticks) {
    ElementalFight fight;
    fight.combat.applyPoison(fight.world, fight.target, fight.flower, 100, 3000, 10, true);
    fight.combat.beginTick(fight.world, 1010, 1.0, fight.events);
    CHECK_NEAR(fight.world.get<Health>(fight.target).current, 9900, 1e-8);
    fight.combat.applyPoison(fight.world, fight.target, fight.flower, 100, 3000, 1020, true);
    fight.events.clear();
    fight.combat.beginTick(fight.world, 1770, 0.75, fight.events);
    CHECK_NEAR(fight.world.get<Health>(fight.target).current, 9900 - 75 * 1.25 - 10.5, 1e-8);
    CHECK_EQ(fight.events.events().size(), std::size_t{2});
    for (const auto& event : fight.events.events()) {
        CHECK_EQ(event.otherNetId, static_cast<unsigned>(Element::Venom));
    }
}
