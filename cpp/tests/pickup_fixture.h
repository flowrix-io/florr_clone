#pragma once

#include "server/systems/loot.h"
#include "test_data.h"

namespace flix::testsupport {

/// Run the server's configured loot system against credited Apex kills in
/// a fresh world, so restart tests can check the actual payout.
inline int apexKeyDrops(World& world, LootSystem& loot, const ContentRegistry& registry, int kills) {
    const Entity player = world.create();
    world.add<PlayerTag>(player);
    world.add<PlayerAccount>(player, PlayerAccount{"one", "One", 41, false, "one"});
    for (int i = 0; i < kills; ++i) {
        const Entity corpse = world.create();
        world.add<MobTag>(corpse);
        world.add<Transform>(corpse, Transform{{500, 500}, 0.0});
        MobType type;
        type.configIndex = registry.mobIndex("garbage");
        type.rarity = Rarity::Apex;
        world.add<MobType>(corpse, type);
        Bounty bounty;
        bounty.credit(player, 10.0);
        world.add<Bounty>(corpse, std::move(bounty));
        world.add<Dead>(corpse, Dead{player});
    }
    CommandBuffer commands{world};
    SpatialGrid grid;
    EventQueue events;
    Rng rng(637);
    loot.run(world, grid, registry, rng, 0.0, net::kTickSeconds, commands, events);
    commands.flush();
    const auto key = registry.petalIndex(kDungeonKeyPetalId);
    int keys = 0;
    Query<DropItem> drops{world};
    drops.each([&](Entity, DropItem& item) {
        if (item.configIndex == key) ++keys;
    });
    return keys;
}

/// A sponge has no generated egg. Give every contributor the same four roses
/// so pickup tests exercise both sides of the cutoff on a single kill.
inline bool loadPickupDrops(LootSystem& loot, const ContentRegistry& registry) {
    const auto path = tempDir("flix_pickup_drops") + "/mob_drops.json";
    std::string error;
    loot.universalCrownChance = 0.0;
    return writeText(path, R"({"sponge":{"drops":[
        {"itemType":"rose","rarity":"common","probability":1,"bonus":true,"fixedRarity":true},
        {"itemType":"rose","rarity":"super","probability":1,"bonus":true,"fixedRarity":true},
        {"itemType":"rose","rarity":"eternal","probability":1,"bonus":true,"fixedRarity":true},
        {"itemType":"rose","rarity":"apex","probability":1,"bonus":true,"fixedRarity":true}
    ]}})") && loot.loadTables(registry, path, error);
}

} // namespace flix::testsupport
