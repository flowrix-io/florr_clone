#include "test.h"

#include <stdexcept>
#include <string>

#include "shared/ecs/prefabs/drop.h"
#include "shared/ecs/prefabs/effect.h"
#include "shared/ecs/prefabs/mob.h"
#include "shared/ecs/prefabs/npc.h"
#include "shared/ecs/prefabs/petal.h"
#include "shared/ecs/prefabs/player.h"
#include "shared/ecs/prefabs/projectile.h"
#include "shared/ecs/query.h"

using namespace flix;

TEST(ecs_create_with_reuses_the_full_archetype_and_preserves_values) {
    World world;
    Query<PlayerAccount, Health> players{world};
    CHECK_EQ(players.count(), 0u);
    const auto before = world.archetypeCount();
    const std::string name(100, 'a');
    PlayerAccount account;
    account.username = name;
    const Entity first = world.createWith(account, Health{12, 40});
    CHECK_EQ(world.archetypeCount(), before + 1);
    CHECK_EQ(world.version(), 1u);
    CHECK_EQ(players.first(), first);

    // Copy from a live row even when the next insertion grows its column.
    for (int i = 0; i < 32; ++i) {
        world.createWith(Health{5, 10}, world.get<PlayerAccount>(first));
    }
    CHECK_EQ(world.archetypeCount(), before + 1);
    CHECK_EQ(players.count(), 33u);
    CHECK(world.destroy(first));
    const Entity next = world.createWith(Health{}, PlayerAccount{});
    CHECK_EQ(entityIndex(next), entityIndex(first));
    CHECK(!world.isAlive(first));
    players.each([&](Entity e, PlayerAccount& who, Health& hp) {
        CHECK_EQ(who.username, e == next ? std::string{} : name);
        CHECK_EQ(hp.current, e == next ? 1.0 : 5.0);
    });
}

TEST(ecs_create_with_rejects_duplicate_types_before_allocating_a_slot) {
    World world;
    bool rejected = false;
    try {
        world.createWith(Health{}, Motion{}, Health{});
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    CHECK(rejected);
    CHECK_EQ(world.version(), 0u);
    CHECK_EQ(world.size(), 0u);
}

TEST(ecs_players_mobs_and_npcs_have_distinct_simulation_roles) {
    World world;
    const Entity flower = prefab::player(world, {}, Faction{Team::Players}, {}, 10);
    CHECK(world.has<Loadout>(flower));
    CHECK(world.has<PlayerInput>(flower));
    CHECK(!world.has<PlayerProgress>(flower));
    CHECK_EQ(world.get<Replicated>(flower).kind, net::EntityKind::Player);

    MobType type;
    type.configIndex = 23;
    const Entity wild = prefab::mob(world, type, {}, {}, {}, {}, {}, {});
    const Entity pet =
        prefab::mob(world, type, {}, {}, Faction{Team::Players}, {}, {}, {}, Pet{flower});
    CHECK_EQ(world.get<Pet>(pet).owner, flower);
    CHECK(!world.has<Bounty>(pet));
    CHECK_EQ(world.get<Replicated>(pet).spawnFlags, net::SpawnIsPet);
    CHECK_EQ(world.get<Replicated>(wild).spawnFlags, 0);
    CHECK_EQ(world.get<Replicated>(wild).kind, net::EntityKind::Mob);

    Npc service;
    service.configIndex = type.configIndex;
    const Entity npc = prefab::npc(world, service, {}, {}, {}, {}, {});
    CHECK_EQ(world.get<Replicated>(npc).typeIndex, type.configIndex);
    CHECK_EQ(world.get<Replicated>(npc).kind, net::EntityKind::Npc);
    CHECK(!world.has<MobType>(npc));
    CHECK(!world.has<MobAi>(npc));
    CHECK_EQ(Query<NpcTag>{world}.count(), 1u);
    CHECK_EQ(Query<PlayerTag>{world}.count(), 1u);
    CHECK_EQ(Query<MobTag>{world}.count(), 2u);
    CHECK_EQ(Query<MobTag>{world}.without<Pet>().first(), wild);
}

TEST(ecs_ring_seeds_stay_out_of_loadout_queries_and_shots_and_drops_have_their_own_roles) {
    World world;
    PetalInstance instance;
    instance.configIndex = 12;
    instance.rarity = Rarity::Rare;
    const Entity petal = prefab::petal(world, instance, {}, {}, true);
    const Entity seed =
        prefab::ringPetal(world, {}, {}, {}, {}, {}, {}, instance.configIndex, instance.rarity);
    CHECK_EQ(world.get<Replicated>(seed).kind, net::EntityKind::Petal);
    CHECK_EQ(world.get<Replicated>(seed).spawnFlags, net::SpawnRingPetal);
    CHECK(!world.has<PetalTag>(seed));
    CHECK(!world.has<PetalInstance>(seed));
    CHECK(world.has<MobRingPetal>(seed));
    CHECK(world.has<LoosePetal>(petal));
    CHECK_EQ(world.get<Replicated>(petal).spawnFlags, net::SpawnLoosePetal);

    Projectile ammo;
    ammo.petalConfigIndex = instance.configIndex;
    ammo.rarity = instance.rarity;
    const Transform at{{35, 42}, 0};
    const Entity shot = prefab::projectile(world, ammo, at, {}, {}, 2, 3, Lifetime{4});
    CHECK(world.get<Projectile>(shot).lastPosition == at.position);
    CHECK(world.has<HitCooldowns>(shot));
    CHECK_EQ(world.get<Replicated>(shot).kind, net::EntityKind::Projectile);
    CHECK_EQ(world.get<Replicated>(shot).typeIndex, instance.configIndex);

    DropItem item;
    item.configIndex = instance.configIndex;
    item.eligible.emplace_back(petal);
    const Entity drop = prefab::drop(world, item, at, {}, Lifetime{20});
    CHECK_EQ(world.get<Replicated>(drop).kind, net::EntityKind::Drop);
    CHECK_EQ(world.get<DropItem>(drop).eligible.size(), 1u);
    CHECK(!world.has<Motion>(drop));
    CHECK_EQ(Query<PetalTag>{world}.count(), 1u);
    CHECK_EQ(Query<ProjectileTag>{world}.first(), shot);
    CHECK_EQ(Query<DropTag>{world}.first(), drop);
}

TEST(ecs_effect_queries_separate_persistent_fields_bursts_and_visuals) {
    World world;
    GroundEffect web;
    web.kind = GroundEffectKind::Web;
    const Entity field = prefab::groundEffect(world, web, {}, Lifetime{10});
    const Entity burst = prefab::damageBurst(world, {}, {});
    const Entity ritual = prefab::sacrifice(world, {}, {});
    const Entity shell = prefab::remains(world, {}, {}, Rarity::Rare, Lifetime{1});

    CHECK_EQ(Query<GroundEffectTag>{world}.count(), 2u);
    CHECK_EQ((Query<GroundEffect, Lifetime>{world}.first()), field);
    CHECK(world.get<GroundEffect>(burst).oneShot);
    CHECK(!world.has<Replicated>(burst));
    CHECK(!world.has<Lifetime>(burst));
    CHECK(!world.has<GroundEffect>(ritual));
    CHECK(!world.has<GroundEffect>(shell));
    CHECK_EQ(world.get<Replicated>(ritual).typeIndex,
             static_cast<std::uint16_t>(GroundEffectKind::Sacrifice));
    CHECK_EQ(world.get<Replicated>(shell).typeIndex,
             static_cast<std::uint16_t>(GroundEffectKind::OpenTomb));
}
