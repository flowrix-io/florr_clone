// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>
#include <string>

#include "fixture_content.h"
#include "server/collection_ranks.h"
#include "server/systems/loot.h"
#include "server_harness.h"
#include "shared/game/config.h"
#include "shared/game/daily_reward.h"
#include "test_data.h"

using namespace flix;

// The daily streak's petal (shared/game/daily_reward.h): the odds it rolls a
// tier with, what may never be given, and that one account's day always draws
// the same petal.

namespace {

/// Totals with `count` copies at each named tier and nothing anywhere else.
/// Get the holding.
/// Time O(tiers), space O(1).
DailyRewardTotals holding(std::initializer_list<std::pair<Rarity, double>> tiers) {
    DailyRewardTotals totals{};
    for (const auto& [tier, count] : tiers) totals[static_cast<std::size_t>(rarityIndex(tier))] = count;
    return totals;
}

/// Six petals, one per thing the roll must tell apart, and two mobs whose
/// generated eggs differ only in whether eggs of them may exist.
constexpr const char* kRewardMobs = R"({
    "ant": {"name": "Ant", "health": 10, "damage": 1, "size": 1, "noEggDrop": true},
    "bee": {"name": "Bee", "health": 10, "damage": 1, "size": 1}
})";
constexpr const char* kRewardPetals = R"({
    "plain":     {"name": "Plain",     "damage": 1, "health": 1, "size": 1, "minRarity": "common"},
    "late":      {"name": "Late",      "damage": 1, "health": 1, "size": 1, "minRarity": "mythic"},
    "operator":  {"name": "Operator",  "damage": 1, "health": 1, "size": 1, "isAdminPetal": true},
    "bespoke":   {"name": "Bespoke",   "damage": 1, "health": 1, "size": 1, "ownSource": true},
    "sacrifice": {"mechanics":{"sacrifice":true}, "name": "Sacrifice", "damage": 1, "health": 1, "size": 1},
    "forged":    {"name": "Forged",    "damage": 1, "health": 1, "size": 1, "minRarity": "universal"}
})";

// Get the reward fixture.
// Time O(bytes + T), space O(bytes + S) (including FixtureContent() and tempDir()).
test::FixtureContent rewardFixture() {
    return test::FixtureContent(testsupport::tempDir("flix_daily_reward_tests"), kRewardMobs,
                                kRewardPetals);
}

// Get the petal named.
// Time O(bytes), space O(bytes).
std::uint16_t petalNamed(const char* id) { return content().petalIndex(id); }

/// A pool that lets every petal through, so a fixture's roll is tested on the
/// config rules alone.
/// Visit every petal.
/// Time O(1), space O(1).
DailyRewardPool everyPetal() { return DailyRewardPool(content().petalCount(), true); }

} // namespace

// ---------------------------------------------------------------------------
// The odds
// ---------------------------------------------------------------------------

// Check that daily reward luck climbs with the streak and stops at day 100.
// Time O(1), space O(1).
TEST(daily_reward_luck_climbs_with_the_streak_and_stops_at_day_100) {
    CHECK_NEAR(dailyRewardLuck(0), 1.0, 1e-12);
    CHECK_NEAR(dailyRewardLuck(1), 1.02, 1e-12);
    CHECK_NEAR(dailyRewardLuck(50), 2.0, 1e-12);
    CHECK_NEAR(dailyRewardLuck(100), 3.0, 1e-12);
    CHECK_NEAR(dailyRewardLuck(400), 3.0, 1e-12);
    CHECK_NEAR(dailyRewardLuck(-3), 1.0, 1e-12);
}

// Check that daily reward best is the highest tier held and common for nothing.
// Time O(tiers), space O(1).
TEST(daily_reward_best_is_the_highest_tier_held_and_common_for_nothing) {
    CHECK_EQ(dailyRewardBest(DailyRewardTotals{}), Rarity::Common);
    CHECK_EQ(dailyRewardBest(holding({{Rarity::Rare, 3}, {Rarity::Epic, 1}})), Rarity::Epic);
    CHECK_EQ(dailyRewardBest(holding({{Rarity::Mythic, 4}, {Rarity::Common, 9}})), Rarity::Mythic);
}

// Check that daily reward best never climbs past eternal.
// Time O(tiers), space O(1).
TEST(daily_reward_best_never_climbs_past_eternal) {
    // Apex is earned, not handed out for logging in: an account that holds
    // one rolls as one whose best is eternal.
    CHECK_EQ(dailyRewardBest(holding({{Rarity::Apex, 4}, {Rarity::Common, 9}})), Rarity::Eternal);
    CHECK_EQ(dailyRewardBest(holding({{Rarity::Eternal, 1}})), Rarity::Eternal);
    CHECK_EQ(dailyRewardBest(holding({{Rarity::Ultra, 1}})), Rarity::Ultra);
    for (const int streak : {1, 100}) {
        const DailyRewardOdds odds = dailyRewardOdds(holding({{Rarity::Apex, 1000}}), streak);
        for (const Rarity tier : odds.tier) CHECK(rarityIndex(tier) <= rarityIndex(Rarity::Eternal));
    }
}

// Check that daily reward odds for a veteran with four apex.
// Time O(tiers), space O(1).
TEST(daily_reward_odds_for_a_veteran_with_four_apex) {
    // A real account: its apex are never given, but they now lift the top
    // chance a little past the base cap; its supers cap the second tier.
    const DailyRewardTotals veteran = holding({
        {Rarity::Common, 5539791}, {Rarity::Uncommon, 3727395}, {Rarity::Rare, 893258},
        {Rarity::Epic, 605482},    {Rarity::Legendary, 2402247}, {Rarity::Mythic, 41360},
        {Rarity::Ultra, 38892},    {Rarity::Super, 1064},       {Rarity::Eternal, 376},
        {Rarity::Apex, 4},
    });
    const DailyRewardOdds odds = dailyRewardOdds(veteran, 1);
    CHECK_EQ(odds.best, Rarity::Eternal);
    CHECK_EQ(odds.tier[0], Rarity::Eternal);
    CHECK_EQ(odds.tier[1], Rarity::Super);
    CHECK_EQ(odds.tier[2], Rarity::Ultra);
    // The 4 apex lift the top chance just past the base cap (4^2 / scale), and
    // the supers still cap the second tier.
    CHECK_NEAR(odds.chance[0], kDailyRewardBestCap + 16.0 / kDailyRewardApexCapScale, 1e-12);
    CHECK_NEAR(odds.chance[1], kDailyRewardSecondCap, 1e-12);
    CHECK_NEAR(odds.chance[2], 1.0 - odds.chance[0] - odds.chance[1], 1e-12);
}

// Check that more apex raises the top chance and never gives above eternal.
// Time O(tiers), space O(1).
TEST(daily_reward_more_apex_raises_the_top_chance) {
    const auto chanceWith = [](double apex) {
        return dailyRewardOdds(holding({{Rarity::Eternal, 376}, {Rarity::Apex, apex}}), 1).chance[0];
    };
    const double none = chanceWith(0);
    const double few = chanceWith(1);
    const double many = chanceWith(64);
    CHECK(few > none);
    CHECK(many > few);
    CHECK_NEAR(none, kDailyRewardBestCap, 1e-12);
    CHECK_NEAR(many, kDailyRewardBestCapMax, 1e-12);  // 64^2 / scale reaches the max
    const DailyRewardOdds odds =
        dailyRewardOdds(holding({{Rarity::Eternal, 376}, {Rarity::Apex, 64}}), 1);
    for (const Rarity tier : odds.tier) CHECK(rarityIndex(tier) <= rarityIndex(Rarity::Eternal));
}

// Check that daily reward odds for a newer account with four mythics.
// Time O(tiers), space O(1).
TEST(daily_reward_odds_for_a_newer_account_with_four_mythics) {
    // Four of the best is all but out of reach, the tier below is not.
    const DailyRewardOdds odds =
        dailyRewardOdds(holding({{Rarity::Legendary, 376}, {Rarity::Mythic, 4}}), 1);
    CHECK_EQ(odds.best, Rarity::Mythic);
    CHECK_NEAR(odds.chance[0], 1.02 * 16.0 / 16000.0, 1e-12);          // 0.102%
    CHECK_NEAR(odds.chance[1], 1.02 * 376.0 * 376.0 / 500000.0, 1e-12);  // 28.8%
    CHECK_NEAR(odds.chance[2], 1.0 - odds.chance[0] - odds.chance[1], 1e-12);
}

// Check that daily reward odds cap the top two tiers and leave the third ten percent.
// Time O(tiers), space O(1).
TEST(daily_reward_odds_cap_the_top_two_tiers_and_leave_the_third_ten_percent) {
    const DailyRewardOdds odds =
        dailyRewardOdds(holding({{Rarity::Legendary, 5000}, {Rarity::Mythic, 64}}), 100);
    CHECK_NEAR(odds.chance[0], kDailyRewardBestCap, 1e-12);
    CHECK_NEAR(odds.chance[1], kDailyRewardSecondCap, 1e-12);
    CHECK_NEAR(odds.chance[2], 0.10, 1e-12);
}

// Check that daily reward odds floor rungs below common at common.
// Time O(tiers), space O(1).
TEST(daily_reward_odds_floor_rungs_below_common_at_common) {
    const DailyRewardOdds uncommon = dailyRewardOdds(holding({{Rarity::Uncommon, 2}}), 1);
    CHECK_EQ(uncommon.tier[0], Rarity::Uncommon);
    CHECK_EQ(uncommon.tier[1], Rarity::Common);
    CHECK_EQ(uncommon.tier[2], Rarity::Common);

    const DailyRewardOdds empty = dailyRewardOdds(DailyRewardTotals{}, 1);
    for (const Rarity tier : empty.tier) CHECK_EQ(tier, Rarity::Common);
    CHECK_NEAR(empty.chance[0] + empty.chance[1] + empty.chance[2], 1.0, 1e-12);
}

// Check that daily reward odds always sum to one.
// Time O(tiers), space O(1).
TEST(daily_reward_odds_always_sum_to_one) {
    const std::array<double, 6> stocks{0, 1, 4, 64, 376, 2'000'000};
    for (const double best : stocks) {
        for (const double below : stocks) {
            for (const int streak : {1, 37, 100}) {
                const DailyRewardOdds odds = dailyRewardOdds(
                    holding({{Rarity::Legendary, below}, {Rarity::Mythic, best < 1 ? 1 : best}}), streak);
                const double sum = odds.chance[0] + odds.chance[1] + odds.chance[2];
                CHECK_NEAR(sum, 1.0, 1e-12);
                for (const double chance : odds.chance) CHECK(chance >= 0.0);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// What may be given
// ---------------------------------------------------------------------------

// Check that daily reward never gives what has a source of its own.
// Time O(T), space O(S) (including rewardFixture() and dailyRewardMayGive()).
TEST(daily_reward_never_gives_what_has_a_source_of_its_own) {
    const test::FixtureContent fixture = rewardFixture();
    if (!fixture.loaded()) { CHECK(false); return; }

    CHECK(dailyRewardMayGive(petalNamed("plain"), Rarity::Apex));
    CHECK(dailyRewardMayGive(petalNamed("late"), Rarity::Apex));
    CHECK(dailyRewardMayGive(petalNamed("bee_egg"), Rarity::Apex));

    CHECK(!dailyRewardMayGive(petalNamed("operator"), Rarity::Apex));   // admin only
    CHECK(!dailyRewardMayGive(petalNamed("bespoke"), Rarity::Apex));    // ownSource
    CHECK(!dailyRewardMayGive(petalNamed("sacrifice"), Rarity::Apex));  // its own ritual
    CHECK(!dailyRewardMayGive(petalNamed("forged"), Rarity::Apex));     // above the ladder
    CHECK(!dailyRewardMayGive(petalNamed("ant_egg"), Rarity::Apex));    // noEggDrop mob
    CHECK(!dailyRewardMayGive(kNoPetal, Rarity::Apex));
}

// Check that daily reward never gives a petal that starts above your best.
// Time O(T), space O(S) (including rewardFixture() and dailyRewardMayGive()).
TEST(daily_reward_never_gives_a_petal_that_starts_above_your_best) {
    const test::FixtureContent fixture = rewardFixture();
    if (!fixture.loaded()) { CHECK(false); return; }

    CHECK(!dailyRewardMayGive(petalNamed("late"), Rarity::Legendary));
    CHECK(dailyRewardMayGive(petalNamed("late"), Rarity::Mythic));
}

// ---------------------------------------------------------------------------
// The roll
// ---------------------------------------------------------------------------

// Check that daily reward one account one day always draws the same petal.
// Time O(T), space O(S) (including rewardFixture() and holding()).
TEST(daily_reward_one_account_one_day_always_draws_the_same_petal) {
    const test::FixtureContent fixture = rewardFixture();
    if (!fixture.loaded()) { CHECK(false); return; }

    const DailyRewardTotals totals = holding({{Rarity::Super, 300}, {Rarity::Eternal, 12}});
    for (std::int64_t day = 20000; day < 20050; ++day) {
        const DailyRewardPetal first = rollDailyRewardPetal(totals, 7, "user-1", day, everyPetal());
        const DailyRewardPetal again = rollDailyRewardPetal(totals, 7, "user-1", day, everyPetal());
        CHECK(first.given());
        CHECK_EQ(first.petalIndex, again.petalIndex);
        CHECK_EQ(first.rarity, again.rarity);
    }
}

// Check that daily reward rolls only givable petals at or above their lowest tier.
// Time O(log items + T), space O(S).
TEST(daily_reward_rolls_only_givable_petals_at_or_above_their_lowest_tier) {
    const test::FixtureContent fixture = rewardFixture();
    if (!fixture.loaded()) { CHECK(false); return; }

    // Best mythic, so `late` (mythic and up) is givable, but the two rungs below
    // the best are not tiers it comes at: drawn on one, it comes at mythic.
    const DailyRewardTotals totals = holding({{Rarity::Mythic, 2}, {Rarity::Legendary, 30}});
    const std::set<std::uint16_t> givable{petalNamed("plain"), petalNamed("late"),
                                          petalNamed("bee_egg")};
    int lateSeen = 0;
    for (std::int64_t day = 0; day < 2000; ++day) {
        const DailyRewardPetal petal = rollDailyRewardPetal(totals, 3, "user-2", day, everyPetal());
        CHECK(givable.count(petal.petalIndex) == 1);
        CHECK(rarityIndex(petal.rarity) <= rarityIndex(Rarity::Mythic));
        if (petal.petalIndex == petalNamed("late")) {
            ++lateSeen;
            CHECK_EQ(petal.rarity, Rarity::Mythic);
        }
    }
    CHECK(lateSeen > 0);
}

// Check that daily reward tiers land at the odds and petals evenly.
// Time O(petals + log items + T), space O(S).
TEST(daily_reward_tiers_land_at_the_odds_and_petals_evenly) {
    const test::FixtureContent fixture = rewardFixture();
    if (!fixture.loaded()) { CHECK(false); return; }

    // Both top chances capped: 25% mythic, 65% legendary, 10% epic -- read
    // off the petals that come at every tier; `late` starts at mythic, so it
    // always comes at mythic.
    const DailyRewardTotals totals = holding({{Rarity::Legendary, 5000}, {Rarity::Mythic, 64}});
    constexpr int kDays = 40000;
    std::map<Rarity, int> tiers;
    std::map<std::uint16_t, int> petals;
    int anyTier = 0;
    for (std::int64_t day = 0; day < kDays; ++day) {
        const DailyRewardPetal petal = rollDailyRewardPetal(totals, 100, "user-3", day, everyPetal());
        ++petals[petal.petalIndex];
        if (petal.petalIndex == petalNamed("late")) {
            CHECK_EQ(petal.rarity, Rarity::Mythic);
            continue;
        }
        ++tiers[petal.rarity];
        ++anyTier;
    }
    CHECK_NEAR(tiers[Rarity::Mythic] / double(anyTier), 0.25, 0.015);
    CHECK_NEAR(tiers[Rarity::Legendary] / double(anyTier), 0.65, 0.015);
    CHECK_NEAR(tiers[Rarity::Epic] / double(anyTier), 0.10, 0.015);
    // Three givable petals, each as likely as the others.
    CHECK_EQ(petals.size(), std::size_t{3});
    for (const auto& [index, count] : petals) CHECK_NEAR(count / double(kDays), 1.0 / 3.0, 0.015);
}

// Check that daily reward rolls only petals in the pool.
// Time O(T), space O(S) (including rewardFixture() and petalNamed()).
TEST(daily_reward_rolls_only_petals_in_the_pool) {
    const test::FixtureContent fixture = rewardFixture();
    if (!fixture.loaded()) { CHECK(false); return; }

    DailyRewardPool pool(content().petalCount(), false);
    pool[petalNamed("plain")] = true;
    const DailyRewardTotals totals = holding({{Rarity::Mythic, 2}});
    for (std::int64_t day = 0; day < 500; ++day) {
        CHECK_EQ(rollDailyRewardPetal(totals, 3, "user-4", day, pool).petalIndex, petalNamed("plain"));
    }
    // An empty pool gives nothing rather than something it should not.
    CHECK(!rollDailyRewardPetal(totals, 3, "user-4", 0, DailyRewardPool{}).given());
}

// Check that the shipped daily pool has everyday drops and no admin or rare petals.
// Time O(items + bytes + T), space O(S).
TEST(the_shipped_daily_pool_has_everyday_drops_and_no_admin_or_rare_petals) {
    const ContentRegistry& data = testsupport::shippedContent();
    DropTables drops;
    std::string error;
    CHECK(drops.load(data, testsupport::dataFile("mob_drops.json"), error));
    const DailyRewardPool pool = dailyRewardPool(data, drops);
    CHECK_EQ(pool.size(), std::size_t{data.petalCount()});

    std::size_t given = 0;
    for (std::uint16_t i = 0; i < data.petalCount(); ++i) {
        if (!pool[i]) continue;
        ++given;
        CHECK(!data.petal(i).isAdminPetal);
        CHECK(!petalHasOwnSource(data.petal(i)));
        CHECK(!data.isMagicForm(i));
        CHECK(!data.isGlitchForm(i));
    }
    CHECK(given > 20);

    // Check whether the point is inside.
    // Callback time O(bytes), space O(bytes).
    const auto in = [&](const char* id) {
        const std::uint16_t index = data.petalIndex(id);
        return index != kInvalidIndex && pool[index];
    };
    for (const char* everyday : {"rose", "light", "stinger", "leaf", "pollen"}) CHECK(in(everyday));
    for (const char* rare : {"spaceship", "mimic", "nazar", "c--", "c++", "yggdrasil", "basil",
                             "golden_leaf", "splitter", "moon", "heaviest", "coin", "mjolnir",
                             "corruption", "champion_crown", "sacrifice", "nuke", "infinity",
                             "magic_leaf", "glitch_light", "prism_mirror", "lightning_cutter"}) {
        if (in(rare)) std::printf("daily pool should not hold %s\n", rare);
        CHECK(!in(rare));
    }
}

// Check that daily reward different accounts on one day do not share a draw.
// Time O(T), space O(S) (including rewardFixture() and dailyRewardSeed()).
TEST(daily_reward_different_accounts_on_one_day_do_not_share_a_draw) {
    const test::FixtureContent fixture = rewardFixture();
    if (!fixture.loaded()) { CHECK(false); return; }

    CHECK(dailyRewardSeed("user-a", 20000) != dailyRewardSeed("user-b", 20000));
    CHECK(dailyRewardSeed("user-a", 20000) != dailyRewardSeed("user-a", 20001));
}

// ---------------------------------------------------------------------------
// End to end: a real sign-in grants it, says so, and a second one does not
// ---------------------------------------------------------------------------

// Check that signing in on a new day grants the days petal and tells the client.
// Time O(setup + ticks * tickCost), space O(state).
TEST(signing_in_on_a_new_day_grants_the_days_petal_and_tells_the_client) {
    using namespace testsupport;
    // Forty supers: super is the best tier held, so every grant lands on super
    // or the two rungs below it, and nothing above.
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("daily-reward-grant", [](const std::string& path) {
        seedUser(path, "streaker", "password7");
        seedStack(path, "streaker", "petal_basic", Rarity::Super, 40, DailyGift::Pending);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "streaker", "password7"));
    // Check whether the daily streak arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.dailyStreak().known; }));
    const DailyStreak streak = client.dailyStreak();
    CHECK(streak.newDay);
    CHECK_EQ(streak.streak, 1);
    CHECK(!streak.petalId.empty());

    const std::uint16_t index = content().petalIndex(streak.petalId);
    CHECK(index != kInvalidIndex);
    CHECK(dailyRewardMayGive(index, Rarity::Super));
    CHECK(rarityIndex(streak.petalRarity) >= rarityIndex(Rarity::Mythic));
    CHECK(rarityIndex(streak.petalRarity) <= rarityIndex(Rarity::Super));

    // What the client was told is what the bag got: exactly one copy.
    const Account* account = h.server.database().findUser("streaker");
    if (account == nullptr) { CHECK(false); return; }
    const PlayerRecord* record = h.server.database().findProgress(account->id);
    if (record == nullptr) { CHECK(false); return; }
    const bool sameStack = streak.petalId == "basic" && streak.petalRarity == Rarity::Super;
    CHECK_EQ(record->itemCount(streak.petalRarity, "petal_" + streak.petalId), sameStack ? 41 : 1);

    // A second sign-in the same day is a reconnect: no petal, nothing granted.
    NetClient again;
    CHECK(loginAs(h, again, "streaker", "password7"));
    // Check whether the daily streak arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&again}, [&] { return again.dailyStreak().known; }));
    CHECK(!again.dailyStreak().newDay);
    CHECK(again.dailyStreak().petalId.empty());
    CHECK_EQ(record->itemCount(streak.petalRarity, "petal_" + streak.petalId), sameStack ? 41 : 1);
}
