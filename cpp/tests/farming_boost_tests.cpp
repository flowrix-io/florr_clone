// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "test.h"

#include "server/farming_boost.h"

using namespace flix;

// Check that farming boost rewards movement and standing still costs the same amount.
// Time O(bytes), space O(bytes).
TEST(farming_boost_rewards_movement_and_standing_still_costs_the_same_amount) {
    farm_boost::State state;
    farm_boost::tick(state, {0, 0}, 0, 0);
    farm_boost::onKill(state, Rarity::Super, 1000);
    CHECK_NEAR(state.boost, 1.015, 1e-9);
    farm_boost::onKill(state, Rarity::Super, 21000);
    CHECK_NEAR(state.boost, 1.0, 1e-9);
    farm_boost::tick(state, {512, 0}, 22000, 0);
    farm_boost::onKill(state, Rarity::Ultra, 22000);
    CHECK_NEAR(state.boost, 1.0015, 1e-9);
}

// Check that farming boost counts boss damage as activity and only expires bonuses.
// Time O(bytes), space O(bytes).
TEST(farming_boost_counts_boss_damage_as_activity_and_only_expires_bonuses) {
    farm_boost::State state;
    state.boost = 3.0;
    state.lastKill = 0;
    constexpr double minute = 60000;
    farm_boost::tick(state, {}, 4 * minute, 100);
    CHECK_EQ(state.boost, 3.0);
    farm_boost::tick(state, {}, 8 * minute, 100);
    CHECK_EQ(state.boost, 2.0);
    farm_boost::tick(state, {}, 9 * minute, 100);
    CHECK_EQ(state.boost, 1.0);
    state.boost = 0.5;
    farm_boost::tick(state, {}, 15 * minute, 100);
    CHECK_EQ(state.boost, 0.5);
}

// Check that farming boost splits fractional drops and keeps common remainders per account.
// Time O(iterations), space O(iterations).
TEST(farming_boost_splits_fractional_drops_and_keeps_common_remainders_per_account) {
    farm_boost::State alice, bob;
    alice.boost = 1.5;
    const auto loot = farm_boost::boostedDrop(alice, Rarity::Ultra);
    CHECK_EQ(loot.size(), 2u);
    if (loot.size() != 2) return;
    CHECK(loot[0] == std::make_pair(Rarity::Ultra, 1));
    CHECK(loot[1] == std::make_pair(Rarity::Mythic, 15));

    alice.boost = bob.boost = 0.5;
    CHECK(farm_boost::boostedDrop(alice, Rarity::Common).empty());
    CHECK(farm_boost::boostedDrop(bob, Rarity::Common).empty());
    const auto next = farm_boost::boostedDrop(alice, Rarity::Common);
    CHECK_EQ(next.size(), 1u);
    if (!next.empty()) CHECK(next.front() == std::make_pair(Rarity::Common, 1));
    CHECK_EQ(bob.commonCarry, 0.5);
}
