// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/components/replication.h"

#include "server/replication.h"
#include "server/systems/combat.h"
#include "server/systems/loot.h"
#include "server/systems/petals.h"
#include "test_data.h"

using namespace flix;

namespace {
using Element = ElementalDamage;

struct ElementalFight {
    World world;
    CombatSystem combat;
    EventQueue events;
    Entity flower = world.create();
    Entity target = world.create();

    // Initialize the elemental fight.
    // Time O(T), space O(S) (including beginTick()).
    ElementalFight() {
        world.add<PlayerTag>(flower);
        world.add<Transform>(flower);
        world.add<MobTag>(target);
        world.add<Transform>(target);
        world.add<Health>(target, Health{10000, 10000});
        world.add<NetId>(target, NetId{42});
        combat.beginTick(world, 0, 0, events);
    }

    // Test for a hit.
    // Time O(T), space O(S) (including clear() and applyDamage()).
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

// Single stationary target in reach of every shot. Measures the output of the
// real mana, reload, projectile and reaction paths without aim variance.
struct ShootingBench {
    static constexpr double kTargetHealth = 1e10;
    const ContentRegistry& data = testsupport::shippedContent();
    World world;
    SpatialGrid grid;
    CommandBuffer commands{world};
    EventQueue events;
    PetalSystem petals;
    CombatSystem combat;
    Entity flower = world.create();
    Entity target = world.create();
    double now = 1000;
    std::array<int, static_cast<std::size_t>(Element::Count)> hits{};

    // Initialize the shooting bench.
    // Time O(cells + newSlots), space O(S) (including insert()).
    ShootingBench(double armor) {
        constexpr Vec2 centre{1000, 1000};
        world.add<PlayerTag>(flower);
        world.add<Transform>(flower, Transform{centre});
        world.add<Body>(flower, Body{kPlayerBaseRadius, 1.0});
        world.add<Motion>(flower);
        world.add<Knockback>(flower);
        world.add<Health>(flower, Health{1000, 1000});
        world.add<Faction>(flower, Faction{Team::Players});
        world.add<PlayerProgress>(flower);
        world.add<PlayerInput>(flower);
        world.add<PlayerModifiers>(flower);
        world.add<PlayerLocation>(flower);
        world.add<Loadout>(flower);
        world.add<PetalRing>(flower);
        world.add<MobTag>(target);
        world.add<Transform>(target, Transform{centre});
        world.add<Body>(target, Body{400.0, 10.0});
        world.add<Health>(target, Health{kTargetHealth, kTargetHealth});
        world.add<Armor>(target, Armor{armor});
        world.add<Faction>(target, Faction{Team::Hostiles});
        world.add<NetId>(target, NetId{42});
        grid.insert(target, Realm::Overworld, centre, 400.0);
    }

    // Equip the selected petal.
    // Time O(bytes), space O(bytes).
    void equip(int slot, const char* name, Rarity rarity) {
        const auto index = data.petalIndex(name);
        CHECK(index != kInvalidIndex);
        auto& item = world.get<Loadout>(flower).slots[slot];
        item.configIndex = index;
        item.rarity = rarity;
    }

    // Run the shooting bench.
    // Time O(n^2 + T), space O(entities + S).
    void run(int ticks, bool contact = false) {
        world.get<PlayerInput>(flower).current.flags = net::InputAttack;
        for (int i = 0; i < ticks; ++i) {
            now += net::kTickMillis;
            events.clear();
            combat.beginTick(world, now, net::kTickSeconds, events);
            petals.run(world, data, now, net::kTickSeconds, commands, nullptr, &events);
            commands.flush();
            if (contact) combat.runContactPhase(world, grid, data, now);
            Query<Projectile, Transform, Motion>{world}.each(
                // Inspect each projectile.
                // Callback time O(1), space O(1).
                [](Entity, Projectile& shot, Transform& at, Motion& motion) {
                    shot.lastPosition = at.position;
                    at.position += motion.velocity * net::kTickSeconds;
                });
            combat.runWorldPhase(world, grid, data, now, net::kTickSeconds);
            for (const auto& event : events.events()) {
                if (event.kind == net::EventKind::Damage && event.netId == 42 &&
                    event.otherNetId < hits.size()) ++hits[event.otherNetId];
            }
            // Give each shot one pass on the bench so it can't hit again
            // from the inside of this intentionally oversized target.
            std::vector<Entity> spent;
            Query<Projectile>{world}.collect(spent);
            for (Entity shot : spent) world.destroy(shot);
            spent.clear();
            Query<Dead>{world}.collect(spent);
            for (Entity entity : spent) world.destroy(entity);
        }
    }

    // Get the damage.
    // Time O(1), space O(1).
    double damage() { return kTargetHealth - world.get<Health>(target).current; }
    // Get the times.
    // Time O(1), space O(1).
    int times(Element element) const { return hits[static_cast<std::size_t>(element)]; }
};
}

// Check that elemental pairs convert only matching damage and glitch upgrades live reactions.
// Time O(T), space O(S) (including ElementalFight() and hit()).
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

// Check that elemental overload needs four distinct non glitch elements and bypasses armor.
// Time O(T), space O(S) (including ElementalFight() and hit()).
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
    fight.hit(Element::Cryo, 5100, Element::Cryo, 20);
}

// Check that elemental freeze boosts matching hits for five seconds.
// Time O(T), space O(S) (including ElementalFight() and hit()).
TEST(elemental_freeze_boosts_matching_hits_for_five_seconds) {
    ElementalFight fight;
    fight.hit(Element::Cryo, 100, Element::Cryo, 100);
    fight.hit(Element::Hydro, 200, Element::Freeze, 120);
    fight.hit(Element::Hydro, 5199, Element::Freeze, 120);
    fight.hit(Element::Hydro, 5200, Element::Hydro, 100);
}

// Check that elemental self reactions tick without applying new marks.
// Time O(T), space O(S) (including hit() and clear()).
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
        for (int pulse = 1; pulse <= 6; ++pulse) {
            fight.events.clear();
            fight.combat.beginTick(fight.world, 20 + 750 * pulse, 0.0, fight.events);
            CHECK_NEAR(start - fight.world.get<Health>(fight.target).current,
                       test.pulse * pulse, 1e-8);
        }
        fight.combat.beginTick(fight.world, 5300, 0.0, fight.events);
        CHECK_NEAR(start - fight.world.get<Health>(fight.target).current, 6 * test.pulse, 1e-8);
        fight.hit(test.element, 5320, test.element, 100);
    }
}

// Check that elemental two players burning one mob each tick their own pulse.
// Time O(events + T), space O(S).
TEST(elemental_two_players_burning_one_mob_each_tick_their_own_pulse) {
    // One mob, two flowers with Pyro. The first sets it Burning; the second's
    // hits used to only borrow the multiplier -- the burn was the first
    // flower's, at its strength and to its credit -- so "only one person can
    // use elemental sticks on a mob". Each now ticks its own pulse.
    ElementalFight fight;
    const Entity second = fight.world.create();
    fight.world.add<PlayerTag>(second);
    fight.world.add<Transform>(second);
    fight.hit(Element::Pyro, 10, Element::Pyro, 100);
    fight.hit(Element::Pyro, 20, Element::Burning, 125);
    // Check what hit the target.
    // Callback time O(T), space O(S) (including applyDamage()).
    const auto hitBy = [&](Entity who, double time) {
        fight.combat.applyDamage(fight.world, fight.target, who, 100.0, time, DamageKind::Direct,
                                 {Element::Pyro, 1.0});
    };
    hitBy(second, 30);
    hitBy(second, 40);
    int first = 0, other = 0;
    for (int pulse = 1; pulse <= 4; ++pulse) {
        fight.events.clear();
        fight.combat.beginTick(fight.world, 40 + 750 * pulse, 0.0, fight.events);
        for (const WireEvent& event : fight.events.events()) {
            if (event.kind != net::EventKind::Damage) continue;
            if (event.dealtBy == fight.flower) ++first;
            if (event.dealtBy == second) ++other;
        }
    }
    CHECK(first >= 3);
    CHECK(other >= 3);

    // The first flower leaves: its pulse ends, and the second's carries on.
    fight.world.destroy(fight.flower);
    first = other = 0;
    for (int pulse = 5; pulse <= 6; ++pulse) {
        fight.events.clear();
        fight.combat.beginTick(fight.world, 40 + 750 * pulse, 0.0, fight.events);
        for (const WireEvent& event : fight.events.events()) {
            if (event.kind != net::EventKind::Damage) continue;
            if (event.dealtBy == second) ++other;
            else ++first;
        }
    }
    CHECK_EQ(first, 0);
    CHECK(other >= 1);
}

// Check that elemental mana petal's strengthen the same armor piercing type.
// Time O(T), space O(S) (including shippedContent() and petalIndex()).
TEST(elemental_mana_petals_strengthen_the_same_armor_piercing_type) {
    ElementalFight free;
    ElementalFight paid;
    free.world.add<Armor>(free.target, Armor{150});
    paid.world.add<Armor>(paid.target, Armor{150});
    const auto& data = testsupport::shippedContent();
    const auto freeHit = data.petal(data.petalIndex("raindrop")).elementalHit();
    const auto paidHit = data.petal(data.petalIndex("magic_peas")).elementalHit();
    free.hit(freeHit.damage, 10, Element::Hydro, 85.0 * 2 / 3, freeHit.scale);
    paid.hit(paidHit.damage, 10, Element::Electro, 125.0 * 2 / 3, paidHit.scale);
    free.hit(Element::Cryo, 20, Element::Freeze, 0);
}

// Check that elemental venom requires two applications not one poison and its ticks.
// Time O(events + T), space O(S).
TEST(elemental_venom_requires_two_applications_not_one_poison_and_its_ticks) {
    ElementalFight fight;
    fight.combat.applyPoison(fight.world, fight.target, fight.flower, 100, 3000, 10, {Element::Toxo});
    fight.combat.beginTick(fight.world, 1010, 1.0, fight.events);
    CHECK_NEAR(fight.world.get<Health>(fight.target).current, 10000 - 100.0 * 2 / 3, 1e-8);
    fight.combat.applyPoison(fight.world, fight.target, fight.flower, 100, 3000, 1020, {Element::Toxo});
    fight.events.clear();
    fight.combat.beginTick(fight.world, 1770, 0.75, fight.events);
    // Each bite is its own stack, so both tick, as one line (one source, one
    // element), converted by Venom; then Venom's own pulse.
    CHECK_NEAR(fight.world.get<Health>(fight.target).current,
               10000 - (100 + 2 * 75 * 1.25 + 10.5) * 2 / 3, 1e-8);
    CHECK_EQ(fight.events.events().size(), std::size_t{2});
    for (const auto& event : fight.events.events()) {
        CHECK_EQ(event.otherNetId, static_cast<unsigned>(Element::Venom));
    }
}

// Check that elemental reassigned petals use the new types on their actual hit paths.
// Time O(T), space O(S) (including equip() and run()).
TEST(elemental_reassigned_petals_use_the_new_types_on_their_actual_hit_paths) {
    ShootingBench iris(0);
    iris.equip(0, "blue_iris", Rarity::Common);
    iris.run(ticksFor(5), true);
    // Repeated Cryo applications from the same petal trigger Extreme Cold.
    CHECK(iris.times(Element::ExtremeCold) > 0);
    CHECK(iris.damage() > 0);
    CHECK_EQ(iris.times(Element::Toxo), 0);

    ShootingBench leaf(0);
    leaf.equip(0, "blood_leaf", Rarity::Common);
    leaf.run(ticksFor(4));
    // No contact phase: this can only be the Blood Leaf explosion.
    CHECK(leaf.times(Element::Pyro) > 0);

    ShootingBench stinger(0);
    stinger.equip(0, "blood_stinger", Rarity::Common);
    stinger.run(ticksFor(9), true);
    CHECK(stinger.times(Element::Pyro) > 0);

    const auto& data = stinger.data;
    CHECK_EQ(data.petal(data.petalIndex("glass")).element, Element::None);
    CHECK_EQ(data.petal(data.petalIndex("magic_missile")).element, Element::None);
}

// Check that elemental sticks spend mana and drop only through the elemental stick row.
// Time O(items * drops + bytes + T), space O(bytes + S).
TEST(elemental_sticks_spend_mana_and_drop_only_through_the_elemental_stick_row) {
    const auto& data = testsupport::shippedContent();
    DropTables drops;
    std::string error;
    CHECK(drops.load(data, testsupport::dataFile("mob_drops.json"), error));
    struct Stick { const char* id; Element element; };
    for (const auto& stick : std::array{
             Stick{"fire_stick", Element::Pyro}, Stick{"water_stick", Element::Hydro},
             Stick{"ice_stick", Element::Cryo}, Stick{"poison_stick", Element::Toxo},
             Stick{"lightning_stick", Element::Electro}, Stick{"glitch_stick", Element::Glitch},
         }) {
        const auto index = data.petalIndex(stick.id);
        if (index == kInvalidIndex) { CHECK(false); continue; }
        CHECK_EQ(data.petal(index).element, stick.element);
        const double damage = stick.element == Element::Glitch ? 37.5 : 50.0;  // 3/4 of 50 and 66.7 (2026-12-15)
        CHECK_NEAR(data.petal(index).elementalDamage.value_or(-1), damage, 1e-8);
        CHECK_NEAR(data.petal(index).elementalHit().scale, 1.0, 1e-8);
        CHECK_NEAR(data.petalStats(index, Rarity::Common).damage, damage, 1e-8);
        CHECK_NEAR(data.petalStats(index, Rarity::Rare).damage, damage * petalStrengthScale(Rarity::Rare), 1e-8);
        CHECK_NEAR(data.petalStats(index, Rarity::Common).requiredMana, 11.0, 1e-8);
        CHECK_NEAR(data.petal(index).cooldownMillis, 900.0, 1e-8);
        CHECK(petalHasOwnSource(data.petal(index)));
        // Never a `random` row's pick and never named by a row: the
        // `elemental_stick` row is the one way a mob hands a stick out.
        CHECK(petalIsElementalStick(data.petal(index)));
        const auto& random = drops.droppablePetals();
        CHECK(std::find(random.begin(), random.end(), index) == random.end());
        const auto& sticks = drops.elementalSticks();
        CHECK(std::find(sticks.begin(), sticks.end(), index) != sticks.end());
        for (std::size_t mob = 0; mob < data.mobCount(); ++mob) {
            for (const auto& drop : drops.forMob(static_cast<std::uint16_t>(mob))) {
                CHECK(drop.petalIndex != index);
            }
        }

        ShootingBench unfunded(0);
        unfunded.equip(0, stick.id, Rarity::Common);
        unfunded.run(ticksFor(4));
        CHECK_NEAR(unfunded.damage(), 0.0, 1e-8);
        ShootingBench funded(0);
        funded.equip(0, stick.id, Rarity::Common);
        funded.equip(1, "magic_orb", Rarity::Common);
        funded.run(ticksFor(4));
        CHECK(funded.times(stick.element) > 0);
        if (stick.element == Element::Hydro || stick.element == Element::Glitch) {
            // Neither element reacts on its own, so every shot deals the listed damage.
            CHECK_NEAR(funded.damage(), damage * funded.times(stick.element), 1e-4);
        }
    }
}

// Check that the magicians elemental stick row hands out any elemental stick.
// Time O(n + T), space O(bytes + S).
TEST(the_magicians_elemental_stick_row_hands_out_any_elemental_stick) {
    const auto& data = testsupport::shippedContent();
    DropTables drops;
    std::string error;
    CHECK(drops.load(data, testsupport::dataFile("mob_drops.json"), error));

    // Every `<element>_stick`, and nothing else -- not the plain Stick, not
    // the Magic Stick summoner.
    const auto& sticks = drops.elementalSticks();
    CHECK_EQ(sticks.size(), std::size_t{6});
    for (const char* other : {"stick", "magic_stick"}) {
        CHECK(std::find(sticks.begin(), sticks.end(), data.petalIndex(other)) == sticks.end());
    }

    const DropTables::Entry* row = nullptr;
    for (const auto& entry : drops.forMob(data.mobIndex("magician"))) {
        if (entry.kind == DropTables::Kind::ElementalStick) row = &entry;
    }
    CHECK(row != nullptr);
    if (row == nullptr) return;
    CHECK_EQ(row->petalIndex, kNoPetal);

    // Drawn per copy, so every stick comes out of enough of them.
    Rng rng(7);
    std::vector<int> seen(data.petalCount(), 0);
    for (int i = 0; i < 600; ++i) {
        const std::uint16_t pick = drops.petalFor(*row, rng, Rarity::Common);
        CHECK(std::find(sticks.begin(), sticks.end(), pick) != sticks.end());
        if (pick < seen.size()) ++seen[pick];
    }
    for (const std::uint16_t stick : sticks) CHECK(seen[stick] > 0);
}

// Check that elemental stick of glitch upgrades a reaction in combat.
// Time O(T), space O(S) (including equip() and run()).
TEST(elemental_stick_of_glitch_upgrades_a_reaction_in_combat) {
    ShootingBench kit(0);
    kit.equip(0, "water_stick", Rarity::Common);
    kit.equip(1, "fire_stick", Rarity::Common);
    kit.equip(2, "glitch_stick", Rarity::Common);
    kit.equip(3, "magic_orb", Rarity::Common);
    kit.equip(4, "magic_orb", Rarity::Common);
    // Long enough for a glitch bolt to land while a Vaporize is live: every
    // stick orbits half a second before it fires (ProjectileSpec::armMillis).
    kit.run(ticksFor(25));
    CHECK(kit.times(Element::Glitch) > 0);
    CHECK(kit.times(Element::RapidVaporization) > 0);
}

// Check the mana petals' own rules: growth, buffs, the build limit and unshot damage.
// Time O(T), space O(S).
TEST(mana_petals_follow_their_own_balance_rules) {
    const auto& data = testsupport::shippedContent();
    // Get one petal's stats.
    // Callback time O(1), space O(1).
    const auto stats = [&](const char* id, Rarity r) { return data.petalStats(data.petalIndex(id), r); };
    // A cast's cost keeps pace with the orb that feeds it, and halves at apex.
    for (const Rarity r : {Rarity::Mythic, Rarity::Super, Rarity::Eternal, Rarity::Apex}) {
        const double orb = stats("magic_orb", r).mana * (r == Rarity::Apex ? 0.5 : 1.0);
        CHECK_NEAR(stats("magic_stinger", r).requiredMana / orb, 5.0 / 33.0, 1e-9);
        CHECK_NEAR(stats("magic_missile", r).requiredMana / orb, 6.0 / 33.0, 1e-9);
        CHECK_NEAR(stats("magic_peas", r).requiredMana / orb, 2.2 / 33.0, 1e-9);
        CHECK_NEAR(stats("fire_stick", r).requiredMana / orb, 11.0 / 33.0, 1e-9);
        CHECK_NEAR(stats("magic_stick", r).petManaCost / orb, 52.0 / 33.0, 1e-9);
        CHECK_NEAR(stats("magic_wand", r).petManaCost, 5.555556 * petalManaScale(r), 1e-6);
    }
    CHECK_NEAR(stats("magic_leaf", Rarity::Super).passiveManaPerSecond, 10.2 * 128, 1e-6);
    CHECK_NEAR(stats("magic_leaf", Rarity::Eternal).passiveManaPerSecond, 10.2 * 128 * 2.5, 1e-6);
    CHECK_NEAR(stats("magic_leaf", Rarity::Apex).passiveManaPerSecond, 10.2 * 128 * 7.5, 1e-6);
    CHECK_NEAR(stats("magic_orb", Rarity::Super).mana, 33.0 * 128, 1e-6);
    CHECK_NEAR(stats("magic_orb", Rarity::Apex).mana, 33.0 * 512 * 1.45, 1e-6);
    CHECK_NEAR(stats("magic_bubble", Rarity::Common).requiredMana, 20.0, 1e-9);
    CHECK_NEAR(stats("magic_bubble", Rarity::Apex).requiredMana, 20.0 * std::pow(1.6, 9) * 1.45 / 2.0, 1e-6);
    CHECK_NEAR(stats("magic_bubble", Rarity::Apex).reloadMillis, 1000.0 * std::pow(0.75, 9), 1e-6);
    CHECK_NEAR(stats("computer_chip", Rarity::Apex).damage, 4.56 * 19683, 1e-3);
    CHECK_NEAR(stats("computer_chip", Rarity::Apex).health, 38.0 * 19683, 1e-3);

    const std::uint16_t berry = data.petalIndex("magic_peas");
    CHECK_EQ(data.petal(berry).unshotDamage, 0.0);
    CHECK_NEAR(data.petal(data.petalIndex("magic_missile")).unshotDamage, 0.05, 1e-12);
    Loadout bar;
    for (const int slot : {1, 3, 4}) bar.slots[static_cast<std::size_t>(slot)].configIndex = berry;
    CHECK(!petalPastLimit(data, bar, 0));
    CHECK(!petalPastLimit(data, bar, 1));
    CHECK(!petalPastLimit(data, bar, 3));
    CHECK(petalPastLimit(data, bar, 4));
    bar.slots[1].configIndex = kNoPetal;
    CHECK(!petalPastLimit(data, bar, 4));
}

// Check that elemental mixed sticks beat same slot magic missiles on the bench.
// Time O(T), space O(S) (including equip() and run()).
TEST(elemental_mixed_sticks_beat_same_slot_magic_missiles_on_the_bench) {
    for (const Rarity rarity : {Rarity::Common, Rarity::Legendary, Rarity::Apex}) {
        for (const double armor : {0.0, 20.0 * petalStrengthScale(rarity)}) {
            ShootingBench mixed(armor), single(armor), missiles(armor);
            for (auto* kit : {&mixed, &single, &missiles}) {
                kit->equip(2, "magic_orb", rarity);
            }
            mixed.equip(0, "water_stick", rarity);
            mixed.equip(1, "fire_stick", rarity);
            single.equip(0, "water_stick", rarity);
            single.equip(1, "water_stick", rarity);
            missiles.equip(0, "magic_missile", rarity);
            missiles.equip(1, "magic_missile", rarity);
            for (auto* kit : {&mixed, &single, &missiles}) kit->run(ticksFor(20));
            CHECK(mixed.times(Element::Vaporize) >= 4);
            CHECK(single.damage() > 0 && missiles.damage() > 0);
            CHECK(mixed.damage() > 1.2 * single.damage());
            CHECK(mixed.damage() > 1.2 * missiles.damage());
        }
    }
}
