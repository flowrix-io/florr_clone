#include "test.h"
#include "fixture_content.h"
#include "server/systems/combat.h"
#include "server/universal_combat.h"
#include "shared/core/world.h"
#include "shared/game/components.h"
#include "shared/game/config.h"
#include "shared/game/universal_laser.h"
#include "shared/game/spatial.h"

#include <limits>

using namespace flix;

namespace {

struct UniversalArena {
    World world;
    SpatialGrid grid;
    CommandBuffer commands{world};
    EventQueue events;
    CombatSystem combat;
    ContentRegistry content;

    Entity actor(Vec2 at, Team team, double hp = 100.0) {
        const Entity e = world.create();
        world.add<Transform>(e, Transform{at, 0.0});
        world.add<Motion>(e);
        world.add<Body>(e, Body{20.0, 1.0});
        world.add<Health>(e, Health{hp, hp});
        world.add<Faction>(e, Faction{team, false});
        return e;
    }

    Entity player(Vec2 at = {1000, 1000}) {
        const Entity e = actor(at, Team::Players);
        world.add<PlayerTag>(e);
        world.add<PlayerProgress>(e);
        return e;
    }

    Entity boss(std::uint8_t phase = 4, Vec2 at = {5000, 5000}) {
        const Entity e = actor(at, Team::Hostiles, 10000.0);
        world.add<MobTag>(e);
        world.add<MobType>(e, MobType{0, Rarity::Universal});
        world.add<UniversalEvent>(e, UniversalEvent{e});
        UniversalBoss state;
        state.phase = phase;
        world.add<UniversalBoss>(e, state);
        return e;
    }

    void bandage(Entity player) {
        auto& modifiers = world.ensure<PlayerModifiers>(player);
        modifiers.undeadMillis = 30000.0;
        modifiers.unrevivableMillis = 4000.0;
    }

    void secondChance(Entity player) {
        world.ensure<PlayerSkillTree>(player).skills.set(SkillId::SecondChance, 1);
    }

    Entity shot(Entity owner, Entity root, std::uint8_t phase, Vec2 at = {1000, 1000}) {
        const Entity e = world.create();
        Projectile projectile;
        projectile.owner = owner;
        projectile.damage = 1.0;
        projectile.remainingDistance = 1000.0;
        projectile.lastPosition = at;
        world.add<Projectile>(e, projectile);
        world.add<ProjectileTag>(e);
        world.add<Transform>(e, Transform{at, 0.0});
        world.add<Motion>(e, Motion{{100, 0}});
        world.add<Body>(e, Body{5, 0.1});
        world.add<UniversalAttack>(e, UniversalAttack{root, phase});
        return e;
    }

    void step(double now) {
        grid.clear();
        Query<Transform, Body> bodies{world};
        bodies.without<ProjectileTag>();
        bodies.each([&](Entity e, Transform& at, Body& body) {
            grid.insert(e, at.realm, at.position, body.radius);
        });
        combat.run(world, grid, content, now, net::kTickSeconds, commands, events);
    }

    double hp(Entity e) { return world.get<Health>(e).current; }
    UniversalDefenseCharges defenses(Entity player, Entity root) {
        const auto* state = world.get<UniversalDefenses>(player).find(root);
        CHECK(state != nullptr);
        return state ? *state : UniversalDefenseCharges{};
    }
};

TEST(universal_phase_four_contact_kills_without_a_save) {
    UniversalArena a;
    const Entity player = a.player();
    const Entity boss = a.boss(4, {1000, 1000});
    a.world.add<ContactDamage>(boss, ContactDamage{1.0});
    a.step(1000.0);
    CHECK(a.world.has<Dead>(player));
    CHECK_NEAR(a.hp(player), 0.0, 1e-9);
    CHECK_EQ(a.combat.deaths().size(), std::size_t{1});
}

TEST(universal_phase_four_projectile_uses_its_firing_phase) {
    for (std::uint8_t firingPhase : {std::uint8_t{3}, std::uint8_t{4}}) {
        UniversalArena a;
        const Entity player = a.player();
        const Entity boss = a.boss(4);
        a.shot(boss, boss, firingPhase);
        a.step(1000.0);
        CHECK_EQ(a.world.has<Dead>(player), firingPhase == 4);
        CHECK_NEAR(a.hp(player), firingPhase == 4 ? 0.0 : 99.0, 1e-9);
    }
}

TEST(universal_bandage_saves_one_lethal_hit_and_grants_a_short_volley_grace) {
    UniversalArena a;
    const Entity player = a.player();
    const Entity boss = a.boss();
    a.bandage(player);
    a.combat.applyDamage(a.world, player, boss, 1.0, 1000.0);
    CHECK(!a.world.has<Dead>(player));
    CHECK(!a.world.has<Undead>(player));
    CHECK(a.defenses(player, boss).bandageSpent);
    CHECK(a.combat.applyDamage(a.world, player, boss, 1.0, 1499.0).refused);
    CHECK(!a.world.has<Dead>(player));
    a.combat.applyDamage(a.world, player, boss, 1.0, 1500.0);
    CHECK(a.world.has<Dead>(player));
    CHECK(!a.world.has<Undead>(player));
    CHECK(a.combat.applyDamage(a.world, player, boss, 1.0, 2000.0).refused);
    CHECK_EQ(a.combat.deaths().size(), std::size_t{1});
}

TEST(universal_bandage_save_does_not_schedule_a_death_before_the_next_hit) {
    UniversalArena a;
    const Entity player = a.player();
    const Entity boss = a.boss();
    a.bandage(player);
    a.combat.applyDamage(a.world, player, boss, 1.0, 1000.0);
    a.step(40000.0); // Beyond the normal Bandage's thirty-second duration.
    CHECK(!a.world.has<Dead>(player));
    CHECK(!a.world.has<Undead>(player));
    CHECK_NEAR(a.hp(player), 1.0, 1e-9);
    a.combat.applyDamage(a.world, player, boss, 1.0, 40001.0);
    CHECK(a.world.has<Dead>(player));
}

TEST(universal_second_chance_and_bandage_save_two_hits_not_three_across_phases) {
    UniversalArena a;
    const Entity player = a.player();
    const Entity boss = a.boss(3);
    a.bandage(player);
    a.secondChance(player);
    a.combat.universalDomainWave(a.world, boss, {1000, 1000}, Realm::Overworld, 100.0, 1000.0);
    CHECK(!a.world.has<Dead>(player));
    CHECK(a.defenses(player, boss).secondChanceSpent);
    CHECK(!a.defenses(player, boss).bandageSpent);
    a.world.get<UniversalBoss>(boss).phase = 4;
    // Phase four ignores the talent's longer ordinary invulnerability.
    a.combat.applyDamage(a.world, player, boss, 1.0, 1500.0);
    CHECK(!a.world.has<Dead>(player));
    CHECK(a.defenses(player, boss).bandageSpent);
    // A cooldown reset and a fresh loadout cannot replenish encounter saves.
    a.world.get<SecondChance>(player).readyAtMillis = 0.0;
    a.world.remove<PlayerModifiers>(player);
    a.bandage(player);
    a.combat.applyDamage(a.world, player, boss, 1.0, 2000.0);
    CHECK(a.world.has<Dead>(player));
}

TEST(universal_second_chance_alone_saves_only_one_hit) {
    UniversalArena a;
    const Entity player = a.player();
    const Entity boss = a.boss();
    a.secondChance(player);
    a.combat.applyDamage(a.world, player, boss, 1.0, 1000.0);
    CHECK(!a.world.has<Dead>(player));
    a.world.get<SecondChance>(player).readyAtMillis = 0.0;
    a.combat.applyDamage(a.world, player, boss, 1.0, 1500.0);
    CHECK(a.world.has<Dead>(player));
}

TEST(universal_switching_between_bosses_does_not_refresh_either_encounters_saves) {
    UniversalArena a;
    const Entity player = a.player();
    const Entity first = a.boss();
    const Entity second = a.boss();
    a.bandage(player);
    a.secondChance(player);
    a.combat.applyDamage(a.world, player, first, 1.0, 1000.0);
    a.combat.applyDamage(a.world, player, second, 1.0, 40000.0);
    CHECK(!a.world.has<Dead>(player));
    CHECK(a.defenses(player, first).secondChanceSpent);
    CHECK(a.defenses(player, second).secondChanceSpent);
    a.combat.applyDamage(a.world, player, first, 1.0, 41000.0);
    a.combat.applyDamage(a.world, player, second, 1.0, 42000.0);
    CHECK(!a.world.has<Dead>(player));
    CHECK(a.defenses(player, first).bandageSpent);
    CHECK(a.defenses(player, second).bandageSpent);
    CHECK_EQ(a.world.get<UniversalDefenses>(player).encounters.size(), std::size_t{2});
    // The global Second Chance timer is ready again, but neither that nor
    // fighting the second boss restores a save against the first one.
    a.combat.applyDamage(a.world, player, first, 1.0, 80000.0);
    CHECK(a.world.has<Dead>(player));
}

TEST(universal_splitter_halves_share_each_bosses_saves_and_discard_finished_encounters) {
    UniversalArena a;
    const Entity first = a.player();
    const Entity second = a.player({1100, 1000});
    const Entity bossA = a.boss();
    const Entity bossB = a.boss();
    for (Entity player : {first, second}) {
        a.world.add<PlayerAccount>(player, PlayerAccount{"same-account", "Player", 7});
        a.bandage(player);
    }
    a.combat.applyDamage(a.world, first, bossA, 1.0, 1000.0);
    a.combat.applyDamage(a.world, second, bossB, 1.0, 2000.0);
    CHECK(a.defenses(second, bossA).bandageSpent);
    CHECK(a.defenses(first, bossB).bandageSpent);
    a.combat.applyDamage(a.world, second, bossA, 1.0, 3000.0);
    CHECK(a.world.has<Dead>(second));

    a.world.add<Dead>(bossA);
    a.world.destroy(bossB);
    const Entity bossC = a.boss();
    a.combat.applyDamage(a.world, first, bossC, 1.0, 4000.0);
    CHECK(!a.world.has<Dead>(first));
    const auto& history = a.world.get<UniversalDefenses>(first);
    CHECK_EQ(history.encounters.size(), std::size_t{1});
    CHECK(history.find(bossA) == nullptr);
    CHECK(history.find(bossB) == nullptr);
    CHECK(a.defenses(first, bossC).bandageSpent);
}

TEST(universal_phase_three_fatal_damage_cannot_reuse_a_bandage) {
    UniversalArena a;
    const Entity player = a.player();
    const Entity boss = a.boss(3);
    a.bandage(player);
    a.combat.applyDamage(a.world, player, boss, 200.0, 1000.0);
    CHECK(!a.world.has<Dead>(player));
    a.combat.applyDamage(a.world, player, boss, 200.0, 2000.0);
    CHECK(a.world.has<Dead>(player));
}

TEST(universal_encounter_preserves_ordinary_bandage_and_periodic_damage_rules) {
    UniversalArena a;
    const Entity ordinaryPlayer = a.player();
    const Entity poisonedPlayer = a.player({1200, 1000});
    const Entity ordinary = a.actor({5000, 4000}, Team::Hostiles);
    const Entity boss = a.boss(4);
    a.bandage(ordinaryPlayer);
    a.bandage(poisonedPlayer);
    for (double now : {1000.0, 2000.0, 3000.0}) {
        a.combat.applyDamage(a.world, ordinaryPlayer, ordinary, 200.0, now);
        a.combat.applyDamage(a.world, poisonedPlayer, boss, 200.0, now, DamageKind::Poison);
    }
    CHECK(!a.world.has<Dead>(ordinaryPlayer));
    CHECK(!a.world.has<Dead>(poisonedPlayer));
    CHECK(!a.world.has<UniversalDefenses>(ordinaryPlayer));
    CHECK(!a.world.has<UniversalDefenses>(poisonedPlayer));
    CHECK_NEAR(a.world.get<Undead>(ordinaryPlayer).untilMillis, 31000.0, 1e-9);
    CHECK_NEAR(a.world.get<Undead>(poisonedPlayer).untilMillis, 31000.0, 1e-9);
    // Already Undead is an already-spent Bandage, not a third protection.
    a.combat.applyDamage(a.world, poisonedPlayer, boss, 1.0, 4000.0);
    CHECK(a.world.has<Dead>(poisonedPlayer));
    CHECK(!a.world.has<Undead>(poisonedPlayer));
    CHECK_NEAR(a.world.get<Unrevivable>(poisonedPlayer).untilMillis, 8000.0, 1e-9);
}

TEST(universal_lethal_hits_bypass_ordinary_defenses_without_spending_them) {
    UniversalArena a;
    const Entity player = a.player();
    const Entity boss = a.boss();
    a.world.add<Armor>(player, Armor{1000000});
    a.world.add<Evasion>(player, Evasion{1.0});
    a.world.add<ShieldState>(player, ShieldState{1000000});
    a.world.add<ArmorStackState>(player, ArmorStackState{5, 1000000});
    auto& modifiers = a.world.ensure<PlayerModifiers>(player);
    modifiers.evasion = 1.0;
    modifiers.spongeDamageDurationMillis = 30000.0;
    a.world.get<Health>(player).invulnerableUntilMillis = 100000.0;
    a.world.get<Health>(player).hitCooldownUntilMillis = 100000.0;
    a.world.add<Loadout>(player);
    const Entity cotton = a.world.create();
    PetalInstance instance;
    instance.owner = player;
    instance.soaksOwnerDamage = true;
    a.world.add<PetalInstance>(cotton, instance);
    a.world.add<PetalTag>(cotton);
    a.world.add<Health>(cotton, Health{1000000, 1000000});
    a.world.get<Loadout>(player).spawned.push_back(cotton);
    a.combat.applyDamage(a.world, player, boss, 1.0, 1000.0);
    CHECK(a.world.has<Dead>(player));
    CHECK_NEAR(a.world.get<ShieldState>(player).amount, 1000000.0, 1e-9);
    CHECK_EQ(a.world.get<ArmorStackState>(player).stacks, 5);
    CHECK_NEAR(a.hp(cotton), 1000000.0, 1e-9);
    CHECK(!a.world.has<SpongeDamageState>(player));
}

TEST(universal_lethal_hits_preserve_god_mode_and_intangible_protection) {
    UniversalArena a;
    const Entity god = a.player();
    const Entity intangible = a.player({1200, 1000});
    const Entity boss = a.boss();
    a.world.get<Health>(god).invulnerableUntilMillis = std::numeric_limits<double>::infinity();
    a.world.add<Intangible>(intangible);
    CHECK(a.combat.applyDamage(a.world, god, boss, 1.0, 1000.0).refused);
    CHECK(a.combat.applyDamage(a.world, intangible, boss, 1.0, 1000.0).refused);
    CHECK_NEAR(a.hp(god), 100.0, 1e-9);
    CHECK_NEAR(a.hp(intangible), 100.0, 1e-9);
}

TEST(universal_domain_wave_hits_only_overlapping_living_players_in_its_realm) {
    UniversalArena a;
    const Entity boss = a.boss(3);
    const Entity inside = a.player();
    const Entity touching = a.player({1120, 1000});
    const Entity outside = a.player({1121, 1000});
    const Entity otherRealm = a.player();
    a.world.get<Transform>(otherRealm).realm = Realm::Maze;
    a.combat.beginTick(a.world, 1000.0, net::kTickSeconds, a.events);
    a.combat.universalDomainWave(a.world, boss, {1000, 1000}, Realm::Overworld, 100.0, 1000.0);
    CHECK(a.world.has<Dead>(inside));
    CHECK(a.world.has<Dead>(touching));
    CHECK(!a.world.has<Dead>(outside));
    CHECK(!a.world.has<Dead>(otherRealm));
    CHECK_EQ(a.combat.deaths().size(), std::size_t{2});
}

TEST(universal_splitter_bodies_share_defenses_but_a_new_life_starts_fresh) {
    UniversalArena a;
    const Entity first = a.player();
    const Entity second = a.player({1100, 1000});
    const Entity boss = a.boss();
    for (Entity player : {first, second}) {
        a.world.add<PlayerAccount>(player, PlayerAccount{"same-account", "Player", 7});
        a.bandage(player);
        a.secondChance(player);
    }
    a.combat.applyDamage(a.world, first, boss, 1.0, 1000.0);
    CHECK(a.combat.applyDamage(a.world, second, boss, 1.0, 1000.0).refused);
    a.combat.applyDamage(a.world, second, boss, 1.0, 1500.0);
    CHECK(a.defenses(first, boss).bandageSpent);
    CHECK(a.defenses(second, boss).secondChanceSpent);
    a.combat.applyDamage(a.world, first, boss, 1.0, 2000.0);
    a.combat.applyDamage(a.world, second, boss, 1.0, 2000.0);
    CHECK(a.world.has<Dead>(first));
    CHECK(a.world.has<Dead>(second));
    const Entity respawn = a.player();
    a.world.add<PlayerAccount>(respawn, PlayerAccount{"same-account", "Player", 7});
    a.bandage(respawn);
    a.combat.applyDamage(a.world, respawn, boss, 1.0, 2500.0);
    CHECK(!a.world.has<Dead>(respawn));
}

TEST(universal_reflected_projectile_does_not_inherit_boss_lethality) {
    UniversalArena a;
    const Entity player = a.player();
    const Entity reflector = a.player({2000, 2000});
    const Entity boss = a.boss();
    const Entity shot = a.shot(boss, boss, 4);
    // Reflection rewrites both ownership fields and the projectile's team.
    auto& reflected = a.world.get<Projectile>(shot);
    reflected.owner = reflector;
    reflected.creditTo = reflector;
    a.world.add<Faction>(shot, Faction{Team::Players, false});
    a.step(1000.0);
    CHECK(!a.world.has<Dead>(player));
    CHECK_NEAR(a.hp(player), 100.0, 1e-9);
    CHECK(!a.world.has<UniversalDefenses>(player));
}

TEST(universal_ordinary_offspring_do_not_inherit_boss_lethality_but_segments_do) {
    for (Rarity rarity : {Rarity::Eternal, Rarity::Apex, Rarity::Universal}) {
        UniversalArena a;
        const Entity player = a.player();
        const Entity boss = a.boss();
        const Entity part = a.actor({1000, 1000}, Team::Hostiles, 1000.0);
        a.world.add<MobTag>(part);
        a.world.add<MobType>(part, MobType{0, rarity});
        a.world.add<UniversalEvent>(part, UniversalEvent{boss});
        a.world.add<ContactDamage>(part, ContactDamage{1.0});
        a.step(1000.0);
        CHECK_EQ(a.world.has<Dead>(player), rarity == Rarity::Universal);
        CHECK_NEAR(a.hp(player), rarity == Rarity::Universal ? 0.0 : 99.0, 1e-9);
    }
}

TEST(universal_orphaned_shots_and_invalid_roots_do_not_execute_players) {
    UniversalArena a;
    const Entity player = a.player();
    const Entity boss = a.boss();
    a.shot(boss, boss, 4);
    a.world.add<Dead>(boss);
    a.step(1000.0);
    CHECK(!a.world.has<Dead>(player));
    CHECK_NEAR(a.hp(player), 99.0, 1e-9);
}

TEST(universal_lightning_scales_from_apex_for_authored_and_body_based_damage) {
    for (bool explicitDamage : {false, true}) {
        for (std::uint8_t phase : {std::uint8_t{1}, std::uint8_t{2}, std::uint8_t{3}}) {
            UniversalArena a;
            std::string error;
            const std::string mobs = explicitDamage
                ? R"({"shocker":{"name":"Shocker","health":500,"damage":0.001,"size":1,
                    "lightning":{"radius":300,"damage":2}}})"
                : R"({"shocker":{"name":"Shocker","health":500,"damage":0.001,"size":1,
                    "lightning":{"radius":300}}})";
            const bool loaded = test::loadFixtureContent(a.content,
                testsupport::tempDir("flix_universal_lightning"),
                mobs, R"({"basic":{"name":"Basic","damage":1,"health":1,"size":1}})", error);
            if (!loaded) std::printf("    (Universal lightning fixture: %s)\n", error.c_str());
            CHECK(loaded);
            if (!loaded) continue;
            const auto index = a.content.mobIndex("shocker");
            CHECK(index != kInvalidIndex);
            if (index == kInvalidIndex) continue;
            const Entity player = a.player();
            const Entity boss = a.boss(phase, {1200, 1000});
            a.world.get<MobType>(boss).configIndex = index;
            const double base = explicitDamage ? 2.0 : a.content.mobStats(index, Rarity::Apex).damage;
            const double multiplier = phase == 1 ? 2.0 : phase == 2 ? 4.0 : 10.0;
            const double damage = base * multiplier;
            a.world.add<Health>(player, Health{damage * 10.0, damage * 10.0});
            a.step(1000.0);
            CHECK_NEAR(a.hp(player), damage * 9.0, 1e-6);
        }
    }
}

} // namespace


TEST(universal_phase_four_apex_guardians_ignore_shovel_for_contact_and_owned_attacks_only) {
    for (std::uint8_t phase : {3, 4}) for (int attackKind : {0, 1, 2}) {
        UniversalArena a;
        const Entity player = a.player();
        a.world.ensure<Afflictions>(player).burrowed = true;
        const Entity root = a.boss(phase);
        const Entity guardian = a.actor({1000, 1000}, Team::Hostiles);
        a.world.add<MobTag>(guardian);
        a.world.add<MobType>(guardian, MobType{0, Rarity::Apex});
        a.world.add<UniversalEvent>(guardian, UniversalEvent{root});
        a.world.get<UniversalBoss>(root).helpers.push_back(guardian);
        Entity attack = guardian;
        if (attackKind == 1) {
            attack = a.shot(guardian, root, phase);
            a.world.remove<UniversalAttack>(attack);
        } else if (attackKind == 2) {
            attack = a.world.create();
            a.world.add<MobRingPetal>(attack, MobRingPetal{guardian});
        }
        CHECK_EQ(CombatSystem::canDamage(a.world, attack, player), phase == 4);
        a.combat.applyDamage(a.world, player, attack, 10, 1000);
        CHECK_NEAR(a.hp(player), phase == 4 ? 0 : 100, 1e-9);
        CHECK(CombatSystem::burrowed(a.world, player));
        CHECK(!CombatSystem::canDamage(a.world, player, guardian));
        CHECK(!CombatSystem::canDamage(a.world, root, player));
        // An unrelated Apex with the same event marker does not gain this ability.
        a.world.get<UniversalBoss>(root).helpers.clear();
        CHECK(!CombatSystem::canDamage(a.world, attack, player));
        a.world.get<UniversalBoss>(root).helpers.push_back(guardian);
        a.world.add<Dead>(root);
        CHECK(!CombatSystem::canDamage(a.world, attack, player));
    }
}


TEST(universal_apex_ring_contact_is_lethal_only_in_phase_four) {
    for (std::uint8_t phase : {3, 4}) {
        UniversalArena a;
        const Entity player = a.player();
        const Entity root = a.boss(phase);
        const Entity guardian = a.actor({1000, 1000}, Team::Hostiles, 1000);
        a.world.add<MobTag>(guardian);
        a.world.add<MobType>(guardian, MobType{0, Rarity::Apex});
        a.world.add<UniversalEvent>(guardian, UniversalEvent{root});
        a.world.add<ContactDamage>(guardian, ContactDamage{1});
        a.world.get<UniversalBoss>(root).helpers.push_back(guardian);
        a.step(1000);
        CHECK_EQ(a.world.has<Dead>(player), phase == 4);
        CHECK_NEAR(a.hp(player), phase == 4 ? 0 : 99, 1e-9);
    }
}

TEST(universal_apex_ring_and_boss_share_bandage_and_second_chance_saves) {
    UniversalArena a;
    const Entity player = a.player();
    const Entity root = a.boss(4);
    const Entity guardian = a.actor({1000, 1000}, Team::Hostiles, 1000);
    a.world.add<MobTag>(guardian);
    a.world.add<MobType>(guardian, MobType{0, Rarity::Apex});
    a.world.add<UniversalEvent>(guardian, UniversalEvent{root});
    a.world.get<UniversalBoss>(root).helpers.push_back(guardian);
    a.bandage(player); a.secondChance(player);
    a.combat.applyDamage(a.world, player, guardian, 1, 1000);
    CHECK(!a.world.has<Dead>(player)); CHECK(a.defenses(player, root).secondChanceSpent);
    a.combat.applyDamage(a.world, player, root, 1, 2000);
    CHECK(!a.world.has<Dead>(player)); CHECK(a.defenses(player, root).bandageSpent);
    a.combat.applyDamage(a.world, player, guardian, 1, 3000);
    CHECK(a.world.has<Dead>(player));
}

TEST(universal_lasers_kill_players_and_pets_but_spare_ring_other_realms_and_safe_gaps) {
    for (std::uint8_t phase : {3, 4}) {
        UniversalArena a;
        const Vec2 centre{5000, 5000};
        const Entity boss = a.boss(phase, centre);
        const Entity victim = a.player(centre + Vec2{500, 0});
        const Entity opposite = a.player(centre - Vec2{500, 0});
        const Entity safe = a.player(centre + Vec2{0, 500});
        const Entity distant = a.player(centre + Vec2{3000, 0});
        const Entity otherRealm = a.player(centre + Vec2{500, 0});
        a.world.get<Transform>(otherRealm).realm = Realm::Maze;
        const Entity god = a.player(centre + Vec2{600, 0});
        a.world.get<Health>(god).invulnerableUntilMillis = std::numeric_limits<double>::infinity();
        const Entity pet = a.actor(centre + Vec2{700, 0}, Team::Players);
        a.world.add<MobTag>(pet);
        a.world.add<Pet>(pet).owner = safe;
        const Entity petal = a.actor(centre + Vec2{800, 0}, Team::Players);
        a.world.add<PetalInstance>(petal).owner = safe;
        const Entity guardian = a.actor(centre + Vec2{900, 0}, Team::Hostiles);
        a.world.add<MobTag>(guardian);
        a.world.add<MobType>(guardian, MobType{0, Rarity::Apex});
        a.world.add<UniversalEvent>(guardian, UniversalEvent{boss});
        a.world.get<UniversalBoss>(boss).helpers.push_back(guardian);
        a.combat.universalLasers(a.world, boss, 1, 1900, 1999);
        CHECK_NEAR(a.hp(victim), 100, 1e-9);
        a.combat.universalLasers(a.world, boss, 1, 1999, 2000);
        for (Entity e : {victim, opposite, pet, petal}) CHECK(a.world.has<Dead>(e));
        for (Entity e : {safe, distant, otherRealm, god, guardian, boss}) CHECK(!a.world.has<Dead>(e));
    }
}

TEST(universal_lasers_sweep_between_ticks_and_share_existing_limited_saves) {
    UniversalArena a;
    const Vec2 centre{5000, 5000};
    const Entity boss = a.boss(3, centre);
    const Entity swept = a.player(centre + Vec2::fromAngle(.3, 1000));
    a.combat.universalLasers(a.world, boss, 1, 2000, 4000);
    CHECK(a.world.has<Dead>(swept));
    const Entity saved = a.player(centre + Vec2{500, 0});
    a.bandage(saved);
    a.secondChance(saved);
    for (int hit = 0; hit < 3; ++hit) {
        const double now = 20000.0 + hit * 1000.0;
        a.world.get<Transform>(saved).position = centre + Vec2::fromAngle((now - 2000) * .001 * kPi / 10, 500);
        a.combat.universalLasers(a.world, boss, 1, now, now);
        CHECK_EQ(a.world.has<Dead>(saved), hit == 2);
    }
    const Entity afterDeath = a.player(centre + Vec2{500, 0});
    a.world.add<Dead>(boss);
    a.combat.universalLasers(a.world, boss, 1, 2000, 2000);
    CHECK(!a.world.has<Dead>(afterDeath));
}

TEST(universal_laser_geometry_has_finite_ends_and_catches_wraparound_sweeps) {
    const UniversalLaserShape shape{100, 1000, 10};
    CHECK(universalLaserHits({500, 0}, 0, shape, 0, 0));
    CHECK(universalLaserHits({-500, 0}, 0, shape, 0, 0));
    CHECK(!universalLaserHits({0, 0}, 10, shape, 0, 0));
    CHECK(!universalLaserHits({1030, 0}, 10, shape, 0, 0));
    CHECK(!universalLaserHits({500, 30}, 10, shape, 0, 0));
    CHECK(universalLaserHits(Vec2::fromAngle(.02, 800), 0, shape, kTau-.1, kTau+.1));
    CHECK(!universalLaserHits(Vec2::fromAngle(.3, 800), 0, shape, kTau-.1, kTau+.1));
    CHECK(universalLaserHits({0, 500}, 0, shape, 0, kTau));
}
