#pragma once

#include "server/systems/loot.h"
#include "test_data.h"

namespace flix::testsupport {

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
