// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "test.h"

#include "server/systems/spawning.h"
#include "shared/game/worldgen.h"

#include <string>

using namespace flix;

// The Infinite's ant nests stand thicker than the rest of the realm
// (endlessBiomeCrowding), and only they do.

// Check that the infinites ant nests are a fifth more crowded.
// Time O(1), space O(1).
TEST(the_infinites_ant_nests_are_a_fifth_more_crowded) {
    CHECK_EQ(endlessBiomeCrowding("ant_hell"), 1.2);
    CHECK_EQ(endlessBiomeCrowding("fire_ant_hell"), 1.2);
}

// Check that every other infinite biome keeps its crowd.
// Time O(bytes), space O(bytes).
TEST(every_other_infinite_biome_keeps_its_crowd) {
    int nests = 0;
    for (int biome = 0; biome < worldgen::kBiomeCount; ++biome) {
        const std::string id = worldgen::biomeInfo(biome).id;
        if (id == "ant_hell" || id == "fire_ant_hell") {
            ++nests;
            continue;
        }
        CHECK_EQ(endlessBiomeCrowding(id), 1.0);
    }
    // Both ids are the generator's own: a renamed biome would quietly lose it.
    CHECK_EQ(nests, 2);
}
