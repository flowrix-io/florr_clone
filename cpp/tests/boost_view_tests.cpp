// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"

#include "client/boost_view.h"
#include "shared/net/farming_notices.h"

using namespace flix;

// Check that farming boost notices only update the receiving client.
// Time O(n log n + T), space O(bytes + S) (including consume() and appendLootAdjustment()).
TEST(farming_boost_notices_only_update_the_receiving_client) {
    BoostView alice, bob;
    CHECK(!alice.consume("Found a petal!"));
    CHECK(alice.consume(std::string(net::kFarmBoostTag) + "1.250000"));
    CHECK(alice.multiplier == 1.25);
    CHECK(!bob.multiplier);

    std::string message;
    net::appendLootAdjustment(message, 7, Rarity::Rare, 3);
    net::appendLootAdjustment(message, 7, Rarity::Common, -1);
    net::appendLootAdjustment(message, 7, Rarity::Rare, -1);
    CHECK(alice.consume(message));
    CHECK_EQ(alice.pendingLoot.at({7, Rarity::Rare}), 2);
    CHECK_EQ(alice.pendingLoot.at({7, Rarity::Common}), -1);
    CHECK(bob.pendingLoot.empty());
}

// Check that malformed farming notices stay out of chat and leave the HUD alone.
// Time O(bytes + T + entries * log items), space O(bytes + S) (including consume()).
TEST(malformed_farming_notices_stay_out_of_chat_and_leave_the_hud_alone) {
    BoostView view;
    view.multiplier = 2.0;
    for (const char* value : {"", "-1", "nan", "inf", "1x"}) {
        CHECK(view.consume(std::string(net::kFarmBoostTag) + value));
        CHECK(view.multiplier == 2.0);
    }
    CHECK(view.consume(std::string(net::kFarmLootTag) + "-1,0,1;4,888,1;65536,1,3;2,0,0;1,0,"));
    CHECK(view.pendingLoot.empty());
}

TEST(farming_boost_clock_resets_the_hud_without_losing_loot_corrections) {
    BoostView view;
    const std::string timer = net::kFarmBoostTimeTag;
    CHECK(view.consume(timer + "754000"));
    CHECK(view.consume(std::string(net::kFarmBoostTag) + "1.250000"));
    for (const char* invalid : {"", "-1", "nan", "1.5", "100ms", "999999999999"})
        CHECK(view.consume(timer + invalid));
    CHECK_EQ(view.countdown(), "12:34");
    CHECK(view.multiplier == 1.25);
    CHECK(view.consume(std::string(net::kFarmLootTag) + "7,0,2;"));
    CHECK(view.consume(timer + "0"));
    CHECK_EQ(view.remainingSeconds(), 0);
    CHECK(!view.multiplier);
    CHECK_EQ(view.pendingLoot.at({7, Rarity::Common}), 2);
}
