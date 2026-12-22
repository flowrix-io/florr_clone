// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "server_harness.h"
#include "shared/game/absorb.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/world.h"
#include "shared/game/constants.h"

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

/// Seeds an account's Absorption talent, for the cases about the multiplier.
/// Set up the absorbing.
/// Time O(T), space O(S) (including load() and findUser()).
void seedAbsorbing(const std::string& path, const std::string& username, Rarity tier) {
    Database db;
    std::string error;
    db.load(path, error);
    const Account* account = db.findUser(username);
    if (account == nullptr) return;
    db.progress(account->id).skills.set(SkillId::Absorbing, rarityIndex(tier));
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

    h.step(10, {&client});
    const Profile& p = client.profile();
    CHECK_EQ(p.stackCount(rose, Rarity::Rare), 10u);
    CHECK_EQ(p.stackCount(light, Rarity::Epic), 3u);
    CHECK_EQ(p.stackCount(basic, Rarity::Rare), 5u);
    CHECK_EQ(p.stackCount(rose, Rarity::Universal), 1u);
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
        seedAbsorbing(path, "eater", Rarity::Legendary);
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
