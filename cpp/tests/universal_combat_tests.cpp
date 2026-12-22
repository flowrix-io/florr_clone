// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"
#include "fixture_content.h"
#include "server/systems/combat.h"
#include "shared/ecs/command_buffer.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/components/universal.h"
#include "shared/ecs/query.h"
#include "shared/ecs/world.h"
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

    // Look up the actor.
    // Time O(1), space O(1).
    Entity actor(Vec2 at, Team team, double hp = 100.0) {
        const Entity e = world.create();
        world.add<Transform>(e, Transform{at, 0.0});
        world.add<Motion>(e);
        world.add<Body>(e, Body{20.0, 1.0});
        world.add<Health>(e, Health{hp, hp});
        world.add<Faction>(e, Faction{team, false});
        return e;
    }

    // Look up the player.
    // Time O(1), space O(1).
    Entity player(Vec2 at = {1000, 1000}) {
        const Entity e = actor(at, Team::Players);
        world.add<PlayerTag>(e);
        world.add<PlayerProgress>(e);
        return e;
    }

    // Get the boss.
    // Time O(1), space O(1).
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

    // Build the bandage.
    // Time O(1), space O(1).
    void bandage(Entity player) {
        auto& modifiers = world.ensure<PlayerModifiers>(player);
        modifiers.undeadMillis = 30000.0;
        modifiers.unrevivableMillis = 4000.0;
    }

    // Get the second chance.
    // Time O(1), space O(1).
    void secondChance(Entity player) {
        world.ensure<PlayerSkillTree>(player).skills.set(SkillId::SecondChance, 1);
    }

    // Get the shot.
    // Time O(1), space O(1).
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

    // Advance the universal arena by one step.
    // Time O(bodies + T), space O(S).
    void step(double now) {
        grid.clear();
        Query<Transform, Body> bodies{world};
        bodies.without<ProjectileTag>();
        // Add the body to the spatial grid.
        // Callback time O(cells + newSlots), space O(S) (including insert()).
        bodies.each([&](Entity e, Transform& at, Body& body) {
            grid.insert(e, at.realm, at.position, body.radius);
        });
        combat.run(world, grid, content, now, net::kTickSeconds, commands, events);
    }

    // Get the HP.
    // Time O(1), space O(1).
    double hp(Entity e) { return world.get<Health>(e).current; }
    // Get the defenses.
    // Time O(entries), space O(1).
    UniversalDefenseCharges defenses(Entity player, Entity root) {
        const auto* state = world.get<UniversalDefenses>(player).find(root);
        CHECK(state != nullptr);
        return state ? *state : UniversalDefenseCharges{};
    }
};


// Check that universal contact and projectiles never become automatic executions.
// Time O(T), space O(S) (including applyDamage()).
TEST(universal_contact_and_projectiles_never_become_automatic_executions) {
    UniversalArena a; Entity player=a.player();Entity boss=a.boss();
    a.combat.applyDamage(a.world,player,boss,10,1000);
    CHECK_NEAR(a.hp(player),90,1e-9);CHECK(!a.world.has<Dead>(player));
    Entity shot=a.shot(boss,boss,4);
    a.combat.applyDamage(a.world,player,shot,10,2000);
    CHECK_NEAR(a.hp(player),80,1e-9);
}
// Check that universal bandage and second chance work as in ordinary combat.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_bandage_and_second_chance_work_as_in_ordinary_combat) {
    UniversalArena a;Entity player=a.player();Entity boss=a.boss();
    a.bandage(player);a.secondChance(player);
    a.combat.applyDamage(a.world,player,boss,200,1000);
    CHECK(!a.world.has<Dead>(player));CHECK(!a.world.has<Undead>(player));
    a.world.get<Health>(player).invulnerableUntilMillis=0;
    for(double now:{10000.,11000.,39000.}) {
        a.combat.applyDamage(a.world,player,boss,200,now);
        CHECK(!a.world.has<Dead>(player));CHECK(a.world.has<Undead>(player));
        CHECK_NEAR(a.world.get<Undead>(player).untilMillis,40000,1e-9);
    }
    a.step(40000);CHECK(a.world.has<Dead>(player));
}
// Check that universal shovel blocks body projectiles and orbiting petals.
// Time O(T), space O(S) (including applyDamage()).
TEST(universal_shovel_blocks_body_projectiles_and_orbiting_petals) {
    UniversalArena a;Entity player=a.player();Entity boss=a.boss();
    a.world.ensure<Afflictions>(player).burrowed=true;
    Entity petal=a.actor({1000,1000},Team::Hostiles);
    a.world.add<MobRingPetal>(petal,MobRingPetal{boss});
    Entity shot=a.shot(boss,boss,1);
    for(Entity source:{boss,petal,shot}) CHECK(a.combat.applyDamage(a.world,player,source,1000,1000).refused);
    CHECK_NEAR(a.hp(player),100,1e-9);
}
// Check that universal ring contacts use the petal damage without body multiplier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_ring_contacts_use_the_petal_damage_without_body_multiplier) {
    UniversalArena a;Entity player=a.player();Entity boss=a.boss();
    Entity petal=a.actor({1000,1000},Team::Hostiles);
    a.world.add<MobRingPetal>(petal,MobRingPetal{boss});
    a.world.add<ContactDamage>(petal,ContactDamage{17,1000});
    a.world.add<UniversalAttack>(petal,UniversalAttack{boss,1});
    a.step(1000);CHECK_NEAR(a.hp(player),83,1e-9);
}
} // namespace
