// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "server_harness.h"
#include "shared/core/civil_date.h"
#include "shared/game/absorb.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/world.h"
#include "shared/game/constants.h"

#include <optional>

using namespace flix;
using flix::testsupport::awaitProfile;
using flix::testsupport::connectClient;
using flix::testsupport::dataDir;
using flix::testsupport::Harness;
using flix::testsupport::loginAs;
using flix::testsupport::onlyPlayer;
using flix::testsupport::seedStack;
using flix::testsupport::seedUser;

// Absorbing: the craft window's Absorb side, which destroys petals for XP.
// The price is shared/game/absorb.h's; the requests go over a real socket,
// because the Profile that comes back is what the window redraws from.

namespace {

std::int64_t wallMillis;

void seedProgress(const std::string& path, int level, double into = 0,
                  std::optional<Rarity> talent = std::nullopt) {
    Database db;
    std::string error;
    db.load(path, error);
    const Account* account = db.findUser("eater");
    if (account == nullptr) return;
    PlayerRecord& record = db.progress(account->id);
    record.totalXp = into;
    for (int i = 1; i < level; ++i) record.totalXp += xpForNextLevel(i);
    if (talent) record.skills.set(SkillId::Absorbing, rarityIndex(*talent));
    db.markDirty();
    db.save();
}

/// Sends one Absorb and hands its answer back with `pending` cleared, as the
/// panel reads it.
/// Check whether the absorb is absorb.
/// Time O(T), space O(S) (including requestAbsorb() and stepUntil()).
bool absorb(Harness& h, NetClient& client, const std::vector<NetClient::AbsorbStack>& stacks,
            AbsorbOutcome& out) {
    client.requestAbsorb(stacks);
    // Check whether the absorption result has arrived.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.absorbOutcome().pending; }, 200)) return false;
    out = client.absorbOutcome();
    client.absorbOutcome().pending = false;
    return true;
}

} // namespace

// Check that absorbing a rare pays one XP and each tier scales by 13.2.
// Time O(1), space O(1).
TEST(absorbing_a_rare_pays_one_xp_and_each_tier_scales_by_13_point_2) {
    CHECK_NEAR(absorbXpPerPetal(Rarity::Rare), 1.0, 1e-12);
    for (int i = 1; i < kLadderRarityCount; ++i) {
        const double lower = absorbXpPerPetal(static_cast<Rarity>(i - 1));
        const double higher = absorbXpPerPetal(static_cast<Rarity>(i));
        CHECK_NEAR(higher / lower, 13.2, 1e-12);
    }
}

// Check that a request is floored once so fractions add up.
// Time O(1), space O(1).
TEST(a_request_is_floored_once_so_fractions_add_up) {
    const SkillSet none;
    // A rare is worth 174.24 commons or 13.2 uncommons.
    CHECK_EQ(absorbXpTotal(175.0 * absorbUnits(Rarity::Common), none), 1.0);
    CHECK_EQ(absorbXpTotal(174.0 * absorbUnits(Rarity::Common), none), 0.0);
    CHECK_EQ(absorbXpTotal(14.0 * absorbUnits(Rarity::Uncommon), none), 1.0);
    CHECK_EQ(absorbXpTotal(13.0 * absorbUnits(Rarity::Uncommon), none), 0.0);
    CHECK_EQ(absorbXpTotal(3.0 * absorbUnits(Rarity::Epic) + absorbUnits(Rarity::Rare), none),
             40.0);

    // The talent multiplies before the floor, and a total that is whole on
    // paper stays whole: 50 rares at 2.52x is 126, not 125.
    SkillSet legendary;
    legendary.set(SkillId::Absorbing, rarityIndex(Rarity::Legendary));
    CHECK_EQ(absorbXpTotal(50.0 * absorbUnits(Rarity::Rare), legendary), 126.0);
    SkillSet apex;
    apex.set(SkillId::Absorbing, rarityIndex(Rarity::Apex));
    CHECK_EQ(absorbXpTotal(absorbUnits(Rarity::Rare), apex), 8.0);
}

TEST(absorb_preview_keeps_only_the_petals_needed_for_the_remaining_xp) {
    std::vector<NetClient::AbsorbStack> stacks{{0, Rarity::Eternal, 55}};
    const double base = capAbsorbStacks(stacks, dailyAbsorbXpLimit(240));
    CHECK_EQ(absorbPayout(base, SkillSet{}), 264492640);
    CHECK_EQ(stacks.front().count, 50u);

    AbsorbUsage daily;
    for (int i = 0; i < 49; ++i) {
        stacks = {{0, Rarity::Eternal, 1}};
        daily.baseXp += capAbsorbStacks(stacks, daily.remaining(240));
    }
    stacks = {{0, Rarity::Eternal, 2}};
    daily.baseXp += capAbsorbStacks(stacks, daily.remaining(240));
    CHECK_EQ(stacks.front().count, 1u);
    CHECK_EQ(daily.remaining(240), 0.0);

    // The uncommon fraction counts towards the same point as the commons.
    stacks = {{0, Rarity::Uncommon, 1}, {1, Rarity::Common, kMaxStackCount},
              {2, Rarity::Apex, 1}};
    CHECK_EQ(capAbsorbStacks(stacks, 1), 1);
    CHECK_EQ(stacks.size(), 2u);
    CHECK_EQ(stacks.back().count, 162u);
    CHECK_EQ(capAbsorbStacks(stacks, 0), 0);
    CHECK(stacks.empty());
}

// Check that the basic and universals cannot be absorbed.
// Time O(bytes), space O(1).
TEST(the_basic_and_universals_cannot_be_absorbed) {
    PetalConfig basic;
    basic.id = "basic";
    PetalConfig rose;
    rose.id = "rose";
    CHECK(!absorbable(basic, Rarity::Common));
    CHECK(!absorbable(basic, Rarity::Mythic));
    CHECK(absorbable(rose, Rarity::Common));
    CHECK(absorbable(rose, Rarity::Apex));
    CHECK(!absorbable(rose, Rarity::Universal));
}

// Check that absorbing on the title screen pays the account.
// Time O(setup + ticks * tickCost), space O(state).
TEST(absorbing_on_the_title_screen_pays_the_account) {
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("absorb-title", [](const std::string& path) {
        seedUser(path, "eater", "password7");
        seedStack(path, "eater", "petal_rose", Rarity::Rare, 10);
        seedStack(path, "eater", "petal_light", Rarity::Epic, 3);
        seedStack(path, "eater", "petal_light", Rarity::Common, 100);
        seedProgress(path, 23); // Half of this level allows the full 36 XP.
    });
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t rose = content().petalIndex("rose");
    const std::uint16_t light = content().petalIndex("light");
    if (rose == kInvalidIndex || light == kInvalidIndex) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "eater", "password7"));
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Rare) == 10u &&
               p.stackCount(light, Rarity::Common) == 100u;
    }));
    const double before = client.profile().totalXp;

    // The three stacks pay floor(10 + 2 × 13.2 + 60 / 174.24).
    AbsorbOutcome outcome;
    CHECK(absorb(h, client,
                 {{rose, Rarity::Rare, 10}, {light, Rarity::Epic, 2}, {light, Rarity::Common, 60}},
                 outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.xpGained, 36.0);
    CHECK_EQ(outcome.absorbed, 72u);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Rare) == 0u && p.stackCount(light, Rarity::Epic) == 1u &&
               p.stackCount(light, Rarity::Common) == 40u && p.totalXp == before + 36.0;
    }));
}

// Check that an absorb short of one stack takes nothing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_absorb_short_of_one_stack_takes_nothing) {
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("absorb-short", [](const std::string& path) {
        seedUser(path, "eater", "password7");
        seedStack(path, "eater", "petal_rose", Rarity::Rare, 10);
        seedStack(path, "eater", "petal_light", Rarity::Epic, 3);
        seedStack(path, "eater", "petal_basic", Rarity::Rare, 5);
        seedStack(path, "eater", "petal_rose", Rarity::Universal, 1);
        seedStack(path, "eater", "petal_rose", Rarity::Common, 1);
    });
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t rose = content().petalIndex("rose");
    const std::uint16_t light = content().petalIndex("light");
    const std::uint16_t basic = content().petalIndex("basic");
    if (rose == kInvalidIndex || light == kInvalidIndex || basic == kInvalidIndex) {
        CHECK(false);
        return;
    }

    NetClient client;
    CHECK(loginAs(h, client, "eater", "password7"));
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Rare) == 10u;
    }));
    const double before = client.profile().totalXp;

    // One stack the bag cannot cover refuses the lot.
    AbsorbOutcome outcome;
    CHECK(absorb(h, client, {{rose, Rarity::Rare, 10}, {light, Rarity::Epic, 4}}, outcome));
    CHECK(!outcome.success);
    CHECK_EQ(outcome.xpGained, 0.0);
    CHECK(!outcome.reason.empty());
    // Naming a stack twice asks for the sum, and the sum is checked.
    CHECK(absorb(h, client, {{rose, Rarity::Rare, 6}, {rose, Rarity::Rare, 6}}, outcome));
    CHECK(!outcome.success);
    // A basic, at any tier, and a universal are never absorbed.
    CHECK(absorb(h, client, {{rose, Rarity::Rare, 1}, {basic, Rarity::Rare, 5}}, outcome));
    CHECK(!outcome.success);
    CHECK(absorb(h, client, {{rose, Rarity::Universal, 1}}, outcome));
    CHECK(!outcome.success);
    // A selection that pays less than one XP cannot destroy a petal.
    CHECK(absorb(h, client, {{rose, Rarity::Common, 1}}, outcome));
    CHECK(!outcome.success);
    CHECK_EQ(outcome.absorbed, 0u);

    h.step(10, {&client});
    const Profile& p = client.profile();
    CHECK_EQ(p.stackCount(rose, Rarity::Rare), 10u);
    CHECK_EQ(p.stackCount(light, Rarity::Epic), 3u);
    CHECK_EQ(p.stackCount(basic, Rarity::Rare), 5u);
    CHECK_EQ(p.stackCount(rose, Rarity::Universal), 1u);
    CHECK_EQ(p.stackCount(rose, Rarity::Common), 1u);
    CHECK_EQ(p.absorbUsage.baseXp, 0);
    CHECK_EQ(p.totalXp, before);
}

// Check that the absorption talent multiplies what absorbing pays.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_absorption_talent_multiplies_what_absorbing_pays) {
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedUser() and seedStack()).
    Harness h("absorb-talent", [](const std::string& path) {
        seedUser(path, "eater", "password7");
        seedStack(path, "eater", "petal_rose", Rarity::Rare, 50);
        seedProgress(path, 40, 0, Rarity::Legendary);
    });
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "eater", "password7"));
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Rare) == 50u;
    }));
    AbsorbOutcome outcome;
    CHECK(absorb(h, client, {{rose, Rarity::Rare, 50}}, outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.xpGained, 126.0);
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.absorbUsage.baseXp == 50 && p.absorbUsage.remaining(p.level) == 100;
    }));
}

// Check that absorbing in the world levels the flower up on the spot.
// Time O(setup + ticks * tickCost), space O(state).
TEST(absorbing_in_the_world_levels_the_flower_up_on_the_spot) {
    Harness h(
        "absorb-live",
        // Prepare the test inventory.
        // Callback time O(bytes * log records), space O(bytes).
        [](const std::string& path) {
            seedUser(path, "eater", "password7");
            seedStack(path, "eater", "petal_rose", Rarity::Legendary, 2);
            seedProgress(path, 54, xpForNextLevel(54) - 100);
        },
        dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "eater", "password7"));
    client.joinGame(1920, 1080, {}, "Eater");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                      200));
    World& world = h.server.world();
    const Entity body = onlyPlayer(world);
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    const double before = world.get<PlayerProgress>(body).totalXp;
    const int levelBefore = world.get<PlayerProgress>(body).level;

    // Two legendaries pay 348 XP. The live flower should level up immediately.
    AbsorbOutcome outcome;
    CHECK(absorb(h, client, {{rose, Rarity::Legendary, 2}}, outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.xpGained, 348.0);
    const PlayerProgress& progress = world.get<PlayerProgress>(body);
    CHECK_EQ(progress.totalXp, before + 348.0);
    CHECK(progress.level > levelBefore);
    CHECK_EQ(progress.level, levelFromTotalXp(before + 348.0).level);
    // The level-up landed with the XP: the new level's health, full.
    const Health& health = world.get<Health>(body);
    CHECK(health.max > maxHealthForLevel(levelBefore));
    CHECK_EQ(health.current, health.max);
    // And the record was brought level with the body straight away, so the
    // Profile that followed already counts it.
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.totalXp == before + 348.0 && p.stackCount(rose, Rarity::Legendary) == 0u;
    }));
}

TEST(absorb_daily_limit_survives_level_up_relogin_and_resets_at_utc_midnight) {
    Harness h("absorb-daily", [](const std::string& path) {
        seedUser(path, "eater", "password7");
        seedStack(path, "eater", "petal_rose", Rarity::Rare, 30);
        seedStack(path, "eater", "petal_light", Rarity::Epic, 2);
        seedProgress(path, 1, 12);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const auto rose = content().petalIndex("rose");
    const auto light = content().petalIndex("light");
    const auto day = utcDayNumber(h.server.database().nowMillis());
    const auto midnight = (day + 1) * kUtcDayMillis;
    wallMillis = midnight - 60000;
    testsupport::GameServerPeer::setDatabaseClock(h.server, [] { return wallMillis; });

    NetClient first;
    CHECK(loginAs(h, first, "eater", "password7"));
    CHECK_EQ(dailyAbsorbXpLimit(1), 7);
    AbsorbOutcome outcome;
    CHECK(absorb(h, first, {{rose, Rarity::Rare, 4}}, outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.xpGained, 4.0);
    CHECK(awaitProfile(h, first, [](const Profile& p) {
        return p.level == 2 && p.absorbUsage.remaining(p.level) == 3;
    }));
    // The database representation must also keep the original level and the
    // usage, even when a fresh process loads it after a level-up.
    const auto& db = h.server.database();
    const auto* account = db.findUser("eater");
    if (!account) { CHECK(false); return; }
    const auto saved = parsePlayerRecord(Json::parseOrNull(db.progressText(account->id)));
    CHECK_EQ(saved.absorbedOn(day).remaining(2), 3);
    CHECK_EQ(saved.absorbedOn(day + 1).remaining(2), 8);
    first.disconnect();
    h.step(5, {});

    NetClient back;
    CHECK(loginAs(h, back, "eater", "password7"));
    CHECK(awaitProfile(h, back, [](const Profile& p) {
        return p.level == 2 && p.absorbUsage.remaining(p.level) == 3;
    }));
    back.joinGame(1920, 1080, {}, "Eater");
    CHECK(h.stepUntil({&back}, [&] { return back.status() == NetClient::Status::Playing; }, 200));
    CHECK(absorb(h, back, {{rose, Rarity::Rare, 10}, {light, Rarity::Epic, 1}}, outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.xpGained, 3.0);
    CHECK_EQ(outcome.absorbed, 3u);
    CHECK(awaitProfile(h, back, [&](const Profile& p) {
        return p.totalXp == 19 && p.absorbUsage.remaining(p.level) == 0 &&
               p.stackCount(rose, Rarity::Rare) == 23 && p.stackCount(light, Rarity::Epic) == 2;
    }));

    wallMillis = midnight - 1;
    CHECK(absorb(h, back, {{light, Rarity::Epic, 1}}, outcome));
    CHECK(!outcome.success);
    CHECK(!outcome.reason.empty());
    CHECK_EQ(outcome.absorbed, 0u);
    CHECK_EQ(outcome.xpGained, 0.0);
    wallMillis = midnight;
    CHECK(absorb(h, back, {{light, Rarity::Epic, 2}}, outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.xpGained, 8.0);
    CHECK_EQ(outcome.absorbed, 1u);
    CHECK(awaitProfile(h, back, [&](const Profile& p) {
        return p.totalXp == 27 && p.absorbUsage.baseXp == 8 && p.stackCount(light, Rarity::Epic) == 1;
    }));
}

TEST(absorb_fifty_eternal_ceiling_applies_before_talents_and_across_requests) {
    Harness h("absorb-eternal", [](const std::string& path) {
        seedUser(path, "eater", "password7");
        seedStack(path, "eater", "petal_rose", Rarity::Eternal, 55);
        seedProgress(path, 240, 0, Rarity::Apex);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const auto rose = content().petalIndex("rose");
    NetClient client;
    CHECK(loginAs(h, client, "eater", "password7"));
    CHECK(awaitProfile(h, client, [](const Profile& p) { return p.level == 240; }));
    const double before = client.profile().totalXp;
    const double ceiling = 50 * absorbXpPerPetal(Rarity::Eternal);
    CHECK_EQ(dailyAbsorbXpLimit(240), ceiling);
    const double boosted = absorbXpTotal(50 * absorbUnits(Rarity::Eternal), client.profile().skills);
    CHECK_EQ(boosted, 2115941120.0);
    AbsorbOutcome outcome;
    CHECK(absorb(h, client, {{rose, Rarity::Eternal, 5}}, outcome));
    CHECK(outcome.success);
    const double first = outcome.xpGained;
    CHECK_EQ(first, absorbXpTotal(5 * absorbUnits(Rarity::Eternal), client.profile().skills));
    CHECK(absorb(h, client, {{rose, Rarity::Eternal, 50}}, outcome));
    CHECK(outcome.success);
    CHECK_EQ(first + outcome.xpGained, boosted);
    CHECK_EQ(outcome.absorbed, 45u);
    CHECK(absorb(h, client, {{rose, Rarity::Eternal, 1}}, outcome));
    CHECK(!outcome.success);
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.totalXp == before + boosted && p.stackCount(rose, Rarity::Eternal) == 5 &&
               p.absorbUsage.remaining(p.level) == 0;
    }));
}

TEST(absorb_half_level_cap_counts_fractional_base_xp_before_talents) {
    Harness h("absorb-fraction", [](const std::string& path) {
        seedUser(path, "eater", "password7");
        seedStack(path, "eater", "petal_rose", Rarity::Common, 100);
        seedStack(path, "eater", "petal_rose", Rarity::Rare, 12);
        seedProgress(path, 1, 0, Rarity::Apex);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const auto rose = content().petalIndex("rose");
    NetClient client;
    CHECK(loginAs(h, client, "eater", "password7"));
    AbsorbOutcome outcome;
    // Less than one base XP can still pay a whole point. It must be charged.
    CHECK(absorb(h, client, {{rose, Rarity::Common, 22}}, outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.xpGained, 1.0);
    CHECK(awaitProfile(h, client, [](const Profile& p) { return p.totalXp == 1; }));
    const double spent = 22 * absorbXpPerPetal(Rarity::Common);
    CHECK_NEAR(client.profile().absorbUsage.baseXp, spent, 1e-10);
    const auto& db = h.server.database();
    const auto* account = db.findUser("eater");
    if (!account) { CHECK(false); return; }
    const auto saved = parsePlayerRecord(Json::parseOrNull(db.progressText(account->id)));
    CHECK_NEAR(saved.absorbUsage.baseXp, spent, 1e-10);

    // The remaining 6.87... base XP buys 54 XP at 8x. A level-up cannot
    // renew the original seven-point budget.
    CHECK(absorb(h, client, {{rose, Rarity::Rare, 12}}, outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.absorbed, 7u);
    CHECK_EQ(outcome.xpGained, 54.0);
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.totalXp == 55 && p.absorbUsage.baseXp == 7 && p.absorbUsage.remaining(p.level) == 0 &&
               p.stackCount(rose, Rarity::Rare) == 5;
    }));
    CHECK(absorb(h, client, {{rose, Rarity::Rare, 1}}, outcome));
    CHECK(!outcome.success);
}
