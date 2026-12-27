// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"
#include "fixture_content.h"

#include <array>
#include <set>

#include "server/cluster/link.h"
#include "server/replication.h"
#include "server/systems/combat.h"
#include "server/systems/petals.h"
#include "shared/game/gambling_petals.h"

using namespace flix;

namespace {

// Get the gambling content.
// Time O(T), space O(S) (including loadFixtureContent() and tempDir()).
const ContentRegistry& gamblingContent() {
    static ContentRegistry registry;
    if (!registry.loaded()) {
        std::string error;
        CHECK(test::loadFixtureContent(registry, testsupport::tempDir("hel_gambling_content"),
            R"({"bug":{"name":"Bug","health":100,"damage":0,"size":1,"speed":0}})",
            R"({
              "domino":{"mechanics":{"reloadRoll":"domino"},
                  "name":"Domino","damage":1,"health":16,"size":1,"cooldown":1000,"count":1},
              "card":{"mechanics":{"reloadRoll":"card"},
                  "name":"Card","damage":5,"health":30,"size":1,"cooldown":2500,"count":1},
              "chip":{"mechanics":{"evasion":0.9},
                  "name":"Chip","damage":7,"health":1,"size":1,"cooldown":2500,"count":1}
            })", error));
    }
    return registry;
}

ReloadRoll rollFor(const char* id) {
    const auto& registry = gamblingContent();
    return registry.petal(registry.petalIndex(id)).mechanics.reloadRoll;
}

struct GamblingRig {
    World world;
    CommandBuffer commands{world};
    EventQueue events;
    PetalSystem petals;
    CombatSystem combat;
    SpatialGrid grid;
    Entity owner = NULL_ENTITY;
    double now = 1000;

    // Initialize the gambling rig.
    // Time O(1), space O(1).
    GamblingRig() {
        owner = world.create();
        world.add<PlayerTag>(owner);
        world.add<Transform>(owner, Transform{{1000, 1000}, 0});
        world.add<Body>(owner, Body{20, 1});
        world.add<Health>(owner, Health{100, 100});
        world.add<Faction>(owner, Faction{Team::Players, false});
        world.add<PlayerProgress>(owner);
        world.add<PlayerInput>(owner);
        world.add<PlayerModifiers>(owner);
        world.add<PlayerLocation>(owner);
        world.add<Loadout>(owner);
        world.add<PetalRing>(owner);
        world.add<Afflictions>(owner);
        world.add<HitCooldowns>(owner);
    }
    // Advance the gambling rig by one step.
    // Time O(T), space O(S) (including run() and gamblingContent()).
    void step(double elapsed = net::kTickMillis) {
        now += elapsed;
        petals.run(world, gamblingContent(), now, net::kTickSeconds, commands, nullptr, &events);
        commands.flush();
    }
    // Equip the selected petal.
    // Time O(bytes + T), space O(bytes + S).
    void equip(const char* id, Rarity rarity = Rarity::Common) {
        auto& slot = world.get<Loadout>(owner).slots[0];
        const auto index = gamblingContent().petalIndex(id);
        slot.configIndex = index;
        slot.rarity = rarity;
        step();
        step(gamblingContent().petalStats(index, rarity).reloadMillis + 1);
    }
    // Look up the petal.
    // Time O(1), space O(1).
    Entity petal() {
        const auto& list = world.get<Loadout>(owner).spawned;
        return list.empty() ? NULL_ENTITY : list.front();
    }
    // Reload the gambling rig.
    // Time O(T), space O(S) (including step()).
    void reload() {
        world.get<Health>(petal()).current = 0;
        step();
        const double due = world.get<Loadout>(owner).slots[0].reloadReadyAtMillis;
        CHECK(due > now);
        step(due - now + 1);
        CHECK(petal() != NULL_ENTITY);
    }
    // Look up the mob.
    // Time O(1), space O(1).
    Entity mob(Vec2 at = {3000, 3000}) {
        const Entity e = world.create();
        world.add<MobTag>(e);
        world.add<Transform>(e, Transform{at, 0});
        world.add<Body>(e, Body{10, 1});
        world.add<Health>(e, Health{1000000, 1000000});
        world.add<Faction>(e, Faction{Team::Hostiles, false});
        world.add<ContactDamage>(e, ContactDamage{0, 500});
        world.add<Bounty>(e);
        return e;
    }
    // Get the swing.
    // Time O(bodies + T), space O(S).
    double swing(Entity target) {
        const Entity attacker = petal();
        world.get<Transform>(attacker).position = world.get<Transform>(target).position;
        const double before = world.get<Health>(target).current;
        grid.clear();
        Query<Transform, Body> bodies{world};
        // Add the body to the spatial grid.
        // Callback time O(cells + newSlots), space O(S) (including insert()).
        bodies.each([&](Entity e, Transform& at, Body& body) {
            grid.insert(e, at.realm, at.position, body.radius);
        });
        combat.run(world, grid, gamblingContent(), now, net::kTickSeconds, commands, events);
        return before - world.get<Health>(target).current;
    }
};

} // namespace

// Check that Hel domino roll is stable between reloads and blank ends really deal zero.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hel_domino_roll_is_stable_between_reloads_and_blank_ends_really_deal_zero) {
    GamblingRig rig;
    rig.equip("domino");
    std::set<int> products;
    for (int i = 0; i < 150; ++i) {
        const auto& state = rig.world.get<PetalSlotState>(rig.owner).slots[0];
        const auto roll = state.gamblingRoll;
        CHECK(validGamblingRoll(ReloadRoll::Domino, roll));
        const double damage = gamblingDamageScale(ReloadRoll::Domino, roll);
        products.insert(static_cast<int>(damage));
        CHECK_EQ(rig.world.get<PetalInstance>(rig.petal()).gamblingDamageScale, damage);
        CHECK_EQ(state.counter, damage);
        rig.step();
        CHECK_EQ(rig.world.get<PetalSlotState>(rig.owner).slots[0].gamblingRoll, roll);
        const Entity target = rig.mob();
        if (damage == 0) rig.world.get<ContactDamage>(target).amount = 3;
        // Contact trades kPetalContactExchanges times a contact bite (the
        // petal has the health to come through the first), so a swing lands
        // that often for each of the tick's bites. A zero swing trades once a
        // bite, and pays the mob's 3 for each.
        const double dealt = rig.swing(target);
        const int bites = rig.combat.contactBites();
        CHECK_NEAR(dealt, damage * kPetalContactExchanges * bites, 1e-7);
        if (damage == 0) CHECK_EQ(rig.world.get<Health>(rig.petal()).current, 16 - 3 * bites);
        rig.world.destroy(target);
        rig.reload();
    }
    CHECK(products.count(0) > 0);
    CHECK(products.count(36) > 0);
    CHECK(products.size() > 10);
}

// Check that Hel card redraw changes damage and health together without healing between ticks.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hel_card_redraw_changes_damage_and_health_together_without_healing_between_ticks) {
    GamblingRig rig;
    rig.equip("card");
    std::set<int> suits;
    for (int i = 0; i < 40; ++i) {
        const auto& state = rig.world.get<PetalSlotState>(rig.owner).slots[0];
        const auto suit = state.gamblingRoll;
        suits.insert(suit);
        CHECK(suit < 4);
        CHECK_EQ(state.counter, suit + 1);
        const double expectedHp = 30 - 5 * suit;
        CHECK_EQ(rig.world.get<Health>(rig.petal()).max, expectedHp);
        CHECK_EQ(rig.world.get<Health>(rig.petal()).current, expectedHp);
        const Entity target = rig.mob();
        const double dealt = rig.swing(target);
        CHECK_NEAR(dealt, 5.0 * (suit + 1) * kPetalContactExchanges * rig.combat.contactBites(),
                   1e-7);
        rig.world.destroy(target);
        rig.world.get<Health>(rig.petal()).current -= 3;
        rig.step();
        CHECK_EQ(rig.world.get<Health>(rig.petal()).current, expectedHp - 3);
        CHECK_EQ(rig.world.get<PetalSlotState>(rig.owner).slots[0].gamblingRoll, suit);
        rig.reload();
    }
    CHECK_EQ(suits.size(), 4u);
}

// Check that Hel card and domino keep flowrix rarity and damage talent scaling.
// Time O(bytes + T), space O(bytes + S).
TEST(hel_card_and_domino_keep_flowrix_rarity_and_damage_talent_scaling) {
    for (const char* id : {"card", "domino"}) {
        for (const Rarity rarity : {Rarity::Rare, Rarity::Super, Rarity::Apex}) {
            GamblingRig rig;
            auto& skills = rig.world.add<PlayerSkillTree>(rig.owner).skills;
            skills.set(SkillId::Damage, rarityIndex(Rarity::Legendary));
            skills.set(SkillId::PetalHealth, rarityIndex(Rarity::Legendary));
            const double hpScale = skills.healthScale(SkillId::PetalHealth);
            const double damageScale = skills.effectScale(SkillId::Damage);
            rig.equip(id, rarity);
            const auto& state = rig.world.get<PetalSlotState>(rig.owner).slots[0];
            const PetalStats stats = gamblingContent().petalStats(gamblingContent().petalIndex(id), rarity);
            CHECK_EQ(rig.world.get<Health>(rig.petal()).max,
                std::round(std::round(stats.health * hpScale) *
                           gamblingHealthScale(rollFor(id), state.gamblingRoll)));
            const Entity target = rig.mob();
            const double expected = stats.damage * gamblingDamageScale(rollFor(id), state.gamblingRoll) * damageScale;
            rig.world.get<Health>(target).current = rig.world.get<Health>(target).max = 1e16;
            CHECK_NEAR(rig.swing(target), expected * kPetalContactExchanges, 2.0);
        }
    }
}

// Check that Hel chip dodges contact recoil but never shields the flower or evades lightning.
// Time O(T), space O(S) (including equip() and applyDamage()).
TEST(hel_chip_dodges_contact_recoil_but_never_shields_the_flower_or_evades_lightning) {
    GamblingRig rig;
    rig.equip("chip");
    const Entity chip = rig.petal();
    CHECK(rig.world.has<Evasion>(chip));
    CHECK_EQ(rig.world.get<Evasion>(chip).chance, 0.9);
    CHECK(!rig.world.has<Evasion>(rig.owner));
    CHECK_EQ(rig.world.get<PlayerModifiers>(rig.owner).evasion, 0.0);
    rig.world.get<Evasion>(chip).chance = 1.0;
    auto& hp = rig.world.get<Health>(chip);
    hp.max = hp.current = 100;
    const Entity enemy = rig.mob();
    for (const auto kind : {DamageKind::Direct, DamageKind::Recoil}) {
        const auto hit = rig.combat.applyDamage(rig.world, chip, enemy, 5, rig.now, kind);
        CHECK(hit.dodged);
        CHECK_EQ(rig.world.get<Health>(chip).current, 100);
    }
    for (const auto kind : {DamageKind::Lightning, DamageKind::Periodic, DamageKind::Poison}) {
        const double before = rig.world.get<Health>(chip).current;
        const auto hit = rig.combat.applyDamage(rig.world, chip, enemy, 5, rig.now, kind);
        CHECK(!hit.dodged);
        CHECK_EQ(rig.world.get<Health>(chip).current, before - 5);
    }
    const double flowerBefore = rig.world.get<Health>(rig.owner).current;
    const auto bodyHit = rig.combat.applyDamage(rig.world, rig.owner, enemy, 5, rig.now);
    CHECK(!bodyHit.dodged);
    CHECK_EQ(rig.world.get<Health>(rig.owner).current, flowerBefore - 5);
}

// Check that Hel chip ninety percent evasion still allows hits and does not become immunity.
// Time O(T), space O(S) (including equip() and applyDamage()).
TEST(hel_chip_ninety_percent_evasion_still_allows_hits_and_does_not_become_immunity) {
    GamblingRig rig;
    rig.equip("chip");
    const Entity chip = rig.petal();
    const Entity enemy = rig.mob();
    rig.world.get<Health>(chip).max = rig.world.get<Health>(chip).current = 10000;
    int dodged = 0;
    for (int i = 0; i < 2000; ++i) {
        if (rig.combat.applyDamage(rig.world, chip, enemy, 1, rig.now + i * 1000,
                                  DamageKind::Recoil).dodged) ++dodged;
    }
    CHECK(dodged > 1700 && dodged < 1900);
    CHECK_EQ(rig.world.get<Health>(chip).current, 10000 - (2000 - dodged));
}

// Check that Hel gambling roll and worn health survive shard serialization without a free redraw.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hel_gambling_roll_and_worn_health_survive_shard_serialization_without_a_free_redraw) {
    for (const char* id : {"card", "domino"}) {
        GamblingRig original;
        original.equip(id);
        original.world.get<Health>(original.petal()).current *= 0.5;
        const auto roll = original.world.get<PetalSlotState>(original.owner).slots[0].gamblingRoll;
        const double hp = original.world.get<Health>(original.petal()).current;
        cluster::FlowerState state;
        state.how = cluster::FlowerState::How::Walk;
        state.ring = original.petals.captureRing(original.world, gamblingContent(), original.owner, original.now);
        ByteWriter bytes;
        state.write(bytes);
        ByteReader reader(bytes.buffer());
        const auto arrived = cluster::FlowerState::read(reader);
        CHECK(reader.ok() && reader.remaining() == 0);
        CHECK_EQ(arrived.ring[0].gamblingRoll, roll);
        GamblingRig destination;
        destination.world.get<Loadout>(destination.owner).slots[0] =
            original.world.get<Loadout>(original.owner).slots[0];
        destination.petals.restoreRing(destination.world, gamblingContent(), destination.owner,
                                       arrived.ring, destination.now);
        destination.step();
        CHECK(destination.petal() != NULL_ENTITY);
        CHECK_EQ(destination.world.get<PetalSlotState>(destination.owner).slots[0].gamblingRoll, roll);
        CHECK_EQ(destination.world.get<PetalInstance>(destination.petal()).gamblingDamageScale,
                 gamblingDamageScale(rollFor(id), roll));
        CHECK_NEAR(destination.world.get<Health>(destination.petal()).current, hp, 1e-7);
    }
}
