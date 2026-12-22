// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"
#include "render_rig.h"
#include "server/systems/petals.h"
#include "server/systems/combat.h"
#include "client/ui/menu_widgets.h"
#include "client/ui/petal_hover.h"
#include "shared/game/hel.h"

using namespace flix;

namespace {
struct EyeRig {
    World world;
    CommandBuffer commands{world};
    PetalSystem petals;
    EventQueue events;
    Entity player;
    double now = 1000;
    // Initialize the eye rig.
    // Time O(T), space O(S) (including loadContent() and dataDir()).
    EyeRig() {
        std::string error;
        CHECK(loadContent(testsupport::dataDir(), error));
        player = world.create();
        world.add<PlayerTag>(player);
        world.add<Transform>(player, Transform{{1000, 1000}, 0});
        world.add<Motion>(player);
        world.add<Knockback>(player);
        world.add<Body>(player, Body{kPlayerBaseRadius, 1});
        world.add<Health>(player, Health{100, 100});
        world.add<Faction>(player, Faction{Team::Players, false});
        world.add<PlayerProgress>(player);
        world.add<PlayerInput>(player);
        world.add<PlayerModifiers>(player);
        world.add<PlayerLocation>(player);
        world.add<Loadout>(player);
        world.add<PetalRing>(player);
        world.add<Afflictions>(player);
        world.add<HitCooldowns>(player);
    }
    // Equip the selected petal.
    // Time O(bytes), space O(bytes).
    void equip(int slot, const char* id, Rarity rarity = Rarity::Mythic) {
        auto& item = world.get<Loadout>(player).slots[slot];
        item.configIndex = content().petalIndex(id); item.rarity = rarity;
    }
    // Advance the eye rig by one tick.
    // Time O(items + T), space O(S) (including run() and flush()).
    void tick(int count = 1) {
        for (int i = 0; i < count; ++i) {
            now += net::kTickMillis;
            petals.run(world, content(), now, net::kTickSeconds, commands, nullptr, &events);
            commands.flush();
        }
    }
    // Look up the mob.
    // Time O(1), space O(1).
    Entity mob(int number = 0) {
        Entity e = world.create();
        world.add<MobTag>(e);
        world.add<Transform>(e, Transform{{1080.0 + number * 5, 1000}, 0});
        world.add<Body>(e, Body{10, 1});
        world.add<Health>(e, Health{1000000, 1000000});
        world.add<Faction>(e, Faction{Team::Hostiles, false});
        world.add<HitCooldowns>(e);
        return e;
    }
    // Get the bursts.
    // Time O(entities), space O(1).
    std::vector<Entity> bursts() {
        std::vector<Entity> found;
        Query<LightningBurst> query{world};
        // Collect matching entities.
        // Callback time O(1), space O(1) (amortized).
        query.each([&](Entity e, LightningBurst&) { found.push_back(e); });
        return found;
    }
    // Check whether the eye rig is ready.
    // Time O(T), space O(S) (including equip() and tick()).
    void ready() { equip(0, "magic_third_eye"); equip(1, "magic_orb"); tick(100); }
};
}

// Check that Hel magic eye spends half mana on attack and hits only seven targets.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hel_magic_eye_spends_half_mana_on_attack_and_hits_only_seven_targets) {
    EyeRig rig; rig.ready();
    std::vector<Entity> mobs;
    for (int i = 0; i < 9; ++i) mobs.push_back(rig.mob(i));
    const double mana = rig.world.get<ManaPool>(rig.player).current;
    rig.world.get<PlayerInput>(rig.player).current.flags = net::InputDefend;
    rig.tick();
    CHECK(rig.bursts().empty());
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, mana, .001);
    rig.world.get<PlayerInput>(rig.player).current.flags = net::InputAttack;
    rig.tick();
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, mana * .5, .001);
    auto bursts = rig.bursts();
    CHECK_EQ(bursts.size(), std::size_t{1});
    if (bursts.empty()) return;
    CHECK_EQ(rig.world.get<LightningBurst>(bursts.front()).targets.size(), std::size_t{7});
    const double expected = mana * .5 * magicEyeDamagePerMana(Rarity::Mythic);
    SpatialGrid grid;
    Query<Transform, Body> bodies{rig.world};
    // Add the body to the spatial grid.
    // Callback time O(cells + newSlots), space O(S) (including insert()).
    bodies.each([&](Entity e, Transform& at, Body& body) { grid.insert(e, at.realm, at.position, body.radius); });
    CombatSystem combat;
    combat.run(rig.world, grid, content(), rig.now, net::kTickSeconds, rig.commands, rig.events);
    rig.commands.flush();
    for (int i = 0; i < 9; ++i)
        CHECK_NEAR(rig.world.get<Health>(mobs[i]).current, 1000000 - (i < 7 ? expected : 0), .001);
}

// Check that Hel magic eye uses the best copy and cannot bypass its reload with spares.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hel_magic_eye_uses_the_best_copy_and_cannot_bypass_its_reload_with_spares) {
    EyeRig rig;
    rig.equip(0, "magic_third_eye", Rarity::Mythic);
    rig.equip(1, "magic_orb", Rarity::Mythic);
    rig.equip(2, "magic_third_eye", Rarity::Super);
    rig.equip(3, "magic_third_eye", Rarity::Super);
    rig.tick(100); rig.mob();
    const double mana = rig.world.get<ManaPool>(rig.player).current;
    rig.world.get<PlayerInput>(rig.player).current.flags = net::InputAttack;
    rig.tick();
    const auto bursts = rig.bursts();
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, mana * .5, .001);
    CHECK_EQ(bursts.size(), std::size_t{1});
    if (bursts.empty()) return;
    CHECK_NEAR(rig.world.get<GroundEffect>(bursts.front()).damagePerHit,
               mana * .5 * magicEyeDamagePerMana(Rarity::Super), .001);
    rig.tick(5);
    CHECK_EQ(rig.bursts().size(), std::size_t{1});
    // The worn Orb can legitimately replenish mana during these ticks; the
    // burst count is what proves spare eyes cannot bypass the shared reload.
    rig.tick(40);
    CHECK(rig.bursts().size() >= 2);
}

// Check that Hel magic eye needs mana and a nearby enemy but grants no third eye range.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hel_magic_eye_needs_mana_and_a_nearby_enemy_but_grants_no_third_eye_range) {
    EyeRig rig; rig.equip(0, "magic_third_eye"); rig.tick(100);
    rig.world.get<PlayerInput>(rig.player).current.flags = net::InputAttack;
    rig.mob(); rig.tick();
    CHECK(rig.bursts().empty());
    CHECK(rig.world.tryGet<ManaPool>(rig.player) == nullptr);
    CHECK_NEAR(rig.world.get<PlayerModifiers>(rig.player).attackRange, 0, .001);

    EyeRig empty; empty.ready();
    const double mana = empty.world.get<ManaPool>(empty.player).current;
    empty.world.get<PlayerInput>(empty.player).current.flags = net::InputAttack;
    empty.tick(50);
    CHECK(empty.bursts().empty());
    CHECK_NEAR(empty.world.get<ManaPool>(empty.player).current, mana, .001);
}

// Check that Hel magic eye has a mythic floor an orb conversion and clear mana tooltip.
// Time O(lines * bytes + T), space O(S).
TEST(hel_magic_eye_has_a_mythic_floor_an_orb_conversion_and_clear_mana_tooltip) {
    EyeRig rig;
    const auto eye = content().petalIndex("magic_third_eye");
    CHECK_EQ(content().magicFormOf(content().petalIndex("third_eye")), eye);
    CHECK(!petalComesAt(content().petal(eye), Rarity::Legendary));
    CHECK(petalComesAt(content().petal(eye), Rarity::Mythic));
    const auto lines = ui::petalTooltip(eye, Rarity::Mythic, SkillSet{}, 1, 100);
    bool mana = false, targets = false, damage = false;
    for (const auto& line : lines) {
        mana |= line.text == "Mana cost: 50% of current mana";
        targets |= line.text == "Lightning targets: 7";
        damage |= line.text.find("Damage / mana:") == 0;
    }
    CHECK(mana && targets && damage);
}
