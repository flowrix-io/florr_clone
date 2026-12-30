// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "client/ui/item_tile.h"
#include "client/ui/menu_widgets.h"
#include "client/ui/petal_hover.h"
#include "fixture_content.h"
#include "server_harness.h"
#include "shared/game/shop.h"
#include "shared/game/skills.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace flix;
using flix::testsupport::awaitProfile;
using flix::testsupport::connectClient;
using flix::testsupport::dataDir;
using flix::testsupport::Harness;
using flix::testsupport::loginNew;
using flix::testsupport::onlyPlayer;
using flix::testsupport::seedStack;

// What the menus can actually do to an account: spend talent points, buy a
// petal, and read the board. Every one of these is a request the
// client sends and a Profile it must get back, so they are tested over a real
// socket rather than against the handlers directly.

namespace {

/// What the first authentication of a UTC day pays. Every account these tests
/// create or seed has never claimed, so its streak starts at one and the
/// daily-login reward is one star -- on top of whatever the test put there.
constexpr int kFirstLoginStars = 1;

/// Writes an account with the given stars and kills straight into a database
/// file, for the cases a test cannot reach by playing.
/// Set up the account.
/// Time O(T), space O(S) (including load() and createUser()).
void seedAccount(const std::string& path, const std::string& username,
                 const std::string& password, double stars, double totalXp) {
    Database db;
    std::string error;
    db.load(path, error);
    db.setPasswordCost(4);   // the default cost makes this the slowest test
    const CreateResult created = db.createUser(username, password);
    if (!created.ok()) return;
    PlayerRecord& record = db.progress(created.account->id);
    record.stars = stars;
    record.totalXp = totalXp;
    record.recordKill("bee", Rarity::Common);
    record.recordKill("bee", Rarity::Common);
    record.recordKill("bee", Rarity::Rare);
    db.markDirty();
    db.save();
}

/// Puts a star code into the database's own `codes` table -- the key the
/// TypeScript build's admin commands wrote, which this one reads and writes.
/// Set up the code.
/// Time O(log fields + bytes + T), space O(bytes + S).
void seedCode(const std::string& path, const std::string& code, int stars, int maxUses) {
    Database db;
    std::string error;
    db.load(path, error);
    Json entry = Json::object();
    entry["code"] = Json(code);
    entry["stars"] = Json(stars);
    entry["uses"] = Json(0);
    if (maxUses > 0) entry["maxUses"] = Json(maxUses);
    db.rawTable("codes")[code] = std::move(entry);
    db.markDirty();
    db.save();
}

/// Waits for the shop's reply channel to answer, and hands the answer back
/// with `pending` cleared, as the panel reads it.
/// Wait for the shop answer.
/// Time O(T), space O(S) (including stepUntil()).
bool awaitShopAnswer(Harness& h, NetClient& client, ShopOutcome& out) {
    // Check the shop transaction result.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.shopOutcome().pending; }, 200)) return false;
    out = client.shopOutcome();
    client.shopOutcome().pending = false;
    return true;
}

/// Waits for the newest page of the global feed to land.
/// Wait for the feed.
/// Time O(T), space O(S) (including requestNotifications() and stepUntil()).
bool awaitFeed(Harness& h, NetClient& client) {
    client.requestNotifications(50, 0);
    // Check the notification request.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return !client.notificationsPending(); }, 200);
}

/// The shop prices a card and rolls its rotation off the process-wide
/// content. A test that does either with no harness up yet -- before booting
/// one, or with none at all -- loads that content itself, from the directory a
/// harness would boot on, instead of pricing against whatever the test before
/// it happened to leave there (or nothing, when it runs alone).
/// Make sure the shipped game data is loaded.
/// Time O(T), space O(S) (including loadContent() and dataDir()).
bool ensureShippedContent() {
    std::string error;
    return loadContent(dataDir(), error);
}

/// A small catalogue for the shop's rules about particular petals: plain ones
/// enough to fill every card of a rotation, and one of each kind the shop
/// treats specially. Written here rather than read off petals.json, whose
/// petals the author rebalances, re-floors and hides whenever they like.
const char* const kShopFixtureMobs = R"JSON({
  "plain": {"name": "Plain", "health": 3, "damage": 1, "size": 1, "noEggDrop": true}
})JSON";
const char* const kShopFixturePetals = R"JSON({
  "plain_1": {"name": "Plain 1", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "plain_2": {"name": "Plain 2", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "plain_3": {"name": "Plain 3", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "plain_4": {"name": "Plain 4", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "plain_5": {"name": "Plain 5", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "plain_6": {"name": "Plain 6", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "plain_7": {"name": "Plain 7", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "plain_8": {"name": "Plain 8", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "plain_9": {"name": "Plain 9", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "plain_10": {"name": "Plain 10", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "plain_11": {"name": "Plain 11", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "plain_12": {"name": "Plain 12", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "sacrifice": {"mechanics":{"sacrifice":true}, "name": "Sacrifice", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
  "floored": {"name": "Floored", "health": 5, "damage": 15, "size": 1, "cooldown": 5000, "count": 1,
    "minRarity": "super"},
  "staff_only": {"name": "Staff Only", "health": 10, "damage": 10, "size": 1, "cooldown": 2500,
    "count": 1, "isAdminPetal": true}
})JSON";

/// The catalogue above in the process-wide registry for as long as it lives.
/// Get the shop fixture.
/// Time O(bytes + T), space O(bytes + S) (including FixtureContent() and tempDir()).
test::FixtureContent shopFixture() {
    return test::FixtureContent(testsupport::tempDir("flix_menu_shop_fixture"), kShopFixtureMobs,
                                kShopFixturePetals);
}

} // namespace

// ---------------------------------------------------------------------------
// Talent points
// ---------------------------------------------------------------------------

// Check that talent points are the level minus what the tree holds.
// Time O(tiers), space O(1).
TEST(talent_points_are_the_level_minus_what_the_tree_holds) {
    SkillSet skills;
    CHECK_EQ(skills.spent(), 0);
    CHECK_EQ(availableTalentPoints(10, skills), 10);

    // Buying rare means having bought common and uncommon too, so the cost is
    // the sum of the ladder, not the price of the top tier.
    skills.set(SkillId::Damage, rarityIndex(Rarity::Rare));
    CHECK_EQ(skills.spent(), 1 + 2 + 3);
    CHECK_EQ(availableTalentPoints(10, skills), 4);

    // A tree worth more than the level can never mint negative points.
    CHECK_EQ(availableTalentPoints(2, skills), 0);
}

// Check that a talent multiplier is neutral until a tier is bought.
// Time O(1), space O(1).
TEST(a_talent_multiplier_is_neutral_until_a_tier_is_bought) {
    SkillSet skills;
    CHECK_NEAR(skills.statScale(SkillId::PlayerHealth), 1.0, 1e-9);
    skills.set(SkillId::PlayerHealth, rarityIndex(Rarity::Mythic));
    CHECK_NEAR(skills.statScale(SkillId::PlayerHealth), kFlowerHealthSkillScale[5], 1e-9);
    CHECK_NEAR(skills.effectScale(SkillId::Healing), 1.0, 1e-9);
}

// Check that a common talent tier is worth something.
// Time O(1), space O(1).
TEST(a_common_talent_tier_is_worth_something) {
    // Common is the first tier bought (index 0), so it has to move the number.
    CHECK(kStatSkillScale[0] > 1.0);
    CHECK(kEffectSkillScale[0] > 1.0);
    CHECK(kHealthSkillScale[0] > 1.0);
    CHECK(kAbsorbSkillScale[0] > 1.0);
    CHECK(kReloadSkillScale[0] < 1.0);
    SkillSet skills;
    skills.set(SkillId::PlayerHealth, rarityIndex(Rarity::Common));
    CHECK(skills.statScale(SkillId::PlayerHealth) > 1.0);
    // And still less than the tier above it.
    CHECK(kStatSkillScale[0] < kStatSkillScale[1]);
    CHECK(kReloadSkillScale[0] > kReloadSkillScale[1]);
}

// Check that talents are bought one tier at a time.
// Time O(setup + ticks * tickCost), space O(state).
TEST(talents_are_bought_one_tier_at_a_time) {
    Harness h("talent-order");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "talentine", "password7"));
    CHECK_EQ(client.profile().talentPoints(), 1);

    // Skipping to a higher tier is refused outright: accepting it would sell
    // three tiers for the price of one.
    client.requestUpgradeSkill(SkillId::Damage, rarityIndex(Rarity::Rare));
    h.step(20, {&client});
    CHECK_EQ(client.profile().skills.level(SkillId::Damage), -1);

    client.requestUpgradeSkill(SkillId::Damage, 0);
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.skills.level(SkillId::Damage) == 0;
    }));
    CHECK_EQ(client.profile().talentPoints(), 0);

    // The second tier costs two, and a level-1 account has spent its only one.
    client.requestUpgradeSkill(SkillId::Damage, 1);
    h.step(20, {&client});
    CHECK_EQ(client.profile().skills.level(SkillId::Damage), 0);
}

// Check that the reload branch is bought over the wire like any other.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_reload_branch_is_bought_over_the_wire_like_any_other) {
    Harness h("talent-reload");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "reloadie", "password7"));

    // The branch was added between Absorption and Second Chance, which moved
    // the fork's id along by one. Both halves of the wire read that id out of
    // the same table, so buying the new branch and finding the fork untouched
    // is what says they still agree.
    client.requestUpgradeSkill(SkillId::Reload, 0);
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.skills.level(SkillId::Reload) == 0;
    }));
    CHECK_EQ(client.profile().skills.level(SkillId::SecondChance), -1);
    CHECK_NEAR(client.profile().skills.reloadScale(), kReloadSkillScale[0], 1e-12);
}

// Check that the pet health branch is bought over the wire like any other.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_pet_health_branch_is_bought_over_the_wire_like_any_other) {
    Harness h("talent-pet");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "petkeeper", "password7"));

    // The branch was appended after Second Chance rather than filed beside
    // Petal Health, so no id an older build knows moved. Buying it and finding
    // both of its neighbours on the wire untouched is what says the two
    // halves still read the same table.
    client.requestUpgradeSkill(SkillId::PetHealth, 0);
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.skills.level(SkillId::PetHealth) == 0;
    }));
    CHECK_EQ(client.profile().skills.level(SkillId::SecondChance), -1);
    CHECK_EQ(client.profile().skills.level(SkillId::PetalHealth), -1);
    CHECK_EQ(client.profile().talentPoints(), 0);
}

// Check that second chance stays locked until flower health is rare.
// Time O(setup + ticks * tickCost), space O(state).
TEST(second_chance_stays_locked_until_flower_health_is_rare) {
    Harness h("talent-fork");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "forkner", "password7"));
    client.requestUpgradeSkill(SkillId::SecondChance, 0);
    h.step(20, {&client});
    CHECK_EQ(client.profile().skills.level(SkillId::SecondChance), -1);
    // The prerequisite is a property of the tree, not of the panel: the same
    // answer has to come back from a client that never drew a node.
    CHECK(!client.profile().skills.secondChanceUnlocked());
}

// Check that duplicator is priced on its own and hangs off mythic absorption.
// Time O(bytes + tiers), space O(bytes).
TEST(duplicator_is_priced_on_its_own_and_hangs_off_mythic_absorption) {
    SkillSet skills;
    CHECK(!skills.prerequisiteMet(SkillId::Duplicator));
    skills.set(SkillId::Absorbing, rarityIndex(Rarity::Legendary));
    CHECK(!skills.prerequisiteMet(SkillId::Duplicator));
    skills.set(SkillId::Absorbing, rarityIndex(Rarity::Mythic));
    CHECK(skills.prerequisiteMet(SkillId::Duplicator));
    // Second Chance's fork is still its own: Absorption does not open it.
    CHECK(!skills.secondChanceUnlocked());

    // Duplicator 15, Triplicator 20 -- not the ladder's 1 and 2 -- and the
    // refund total counts them at the same price the purchase charged.
    const int absorption = skills.spent();
    skills.set(SkillId::Duplicator, 0);
    CHECK_EQ(skills.spent() - absorption, 15);
    skills.set(SkillId::Duplicator, 1);
    CHECK_EQ(skills.spent() - absorption, 15 + 20);
    CHECK_EQ(std::string(skillTierLabel(SkillId::Duplicator, 0)), std::string("Duplicator"));
    CHECK_EQ(std::string(skillTierLabel(SkillId::Duplicator, 1)), std::string("Triplicator"));
}

// Check that duplicator adds copies only to petals that already have two.
// Time O(1), space O(1).
TEST(duplicator_adds_copies_only_to_petals_that_already_have_two) {
    SkillSet skills;
    skills.set(SkillId::Absorbing, rarityIndex(Rarity::Mythic));
    CHECK_EQ(skills.petalCopies(4), 4);
    skills.set(SkillId::Duplicator, 0);
    CHECK_EQ(skills.petalCopies(0), 0);
    CHECK_EQ(skills.petalCopies(1), 1);
    CHECK_EQ(skills.petalCopies(2), 3);
    CHECK_EQ(skills.petalCopies(4), 5);
    // Triplicator replaces Duplicator's one copy with two; it does not stack.
    skills.set(SkillId::Duplicator, 1);
    CHECK_EQ(skills.petalCopies(1), 1);
    CHECK_EQ(skills.petalCopies(4), 6);
    CHECK_EQ(skills.petalCopies(kMaxPetalCopies - 1), kMaxPetalCopies);

    // A record holding the branch without the mythic tier under it grants
    // nothing, exactly as the panel shows the node locked.
    skills.set(SkillId::Absorbing, rarityIndex(Rarity::Legendary));
    CHECK_EQ(skills.petalCopies(4), 4);
}

// Check that duplicator and triplicator are bought over the wire after mythic absorption.
// Time O(setup + ticks * tickCost), space O(state).
TEST(duplicator_and_triplicator_are_bought_over_the_wire_after_mythic_absorption) {
    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount()).
    Harness h("talent-duplicator", [](const std::string& path) {
        seedAccount(path, "copycat", "password7", 0, 1e15);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("copycat", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) { return p.level > 100; }));

    // Refused below mythic Absorption, however many points are in hand.
    client.requestUpgradeSkill(SkillId::Duplicator, 0);
    h.step(20, {&client});
    CHECK_EQ(client.profile().skills.level(SkillId::Duplicator), -1);

    for (int tier = 0; tier <= rarityIndex(Rarity::Mythic); ++tier) {
        client.requestUpgradeSkill(SkillId::Absorbing, tier);
        // Check whether the player has reached the expected level.
        // Callback time O(1), space O(1).
        CHECK(awaitProfile(h, client, [tier](const Profile& p) {
            return p.skills.level(SkillId::Absorbing) == tier;
        }));
    }

    const int before = client.profile().talentPoints();
    client.requestUpgradeSkill(SkillId::Duplicator, 0);
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.skills.level(SkillId::Duplicator) == 0;
    }));
    CHECK_EQ(client.profile().talentPoints(), before - 15);

    client.requestUpgradeSkill(SkillId::Duplicator, 1);
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.skills.level(SkillId::Duplicator) == 1;
    }));
    CHECK_EQ(client.profile().talentPoints(), before - 15 - 20);
}

// Check that magnetism hangs off legendary absorption and is priced on its own.
// Time O(tiers + bytes), space O(1).
TEST(magnetism_hangs_off_legendary_absorption_and_is_priced_on_its_own) {
    SkillSet skills;
    CHECK(!skills.prerequisiteMet(SkillId::Magnetism));
    skills.set(SkillId::Absorbing, rarityIndex(Rarity::Epic));
    CHECK(!skills.prerequisiteMet(SkillId::Magnetism));
    skills.set(SkillId::Absorbing, rarityIndex(Rarity::Legendary));
    CHECK(skills.prerequisiteMet(SkillId::Magnetism));
    // Legendary opens Magnetism but not Duplicator, which waits for mythic.
    CHECK(!skills.prerequisiteMet(SkillId::Duplicator));
    CHECK_EQ(skillTierCount(SkillId::Magnetism), 3);

    const int absorption = skills.spent();
    CHECK_NEAR(skills.magnetismBonus(), 0.0, 1e-12);
    skills.set(SkillId::Magnetism, 0);
    CHECK_EQ(skills.spent() - absorption, 2);
    CHECK_NEAR(skills.magnetismBonus(), 500.0, 1e-12);
    skills.set(SkillId::Magnetism, 2);
    CHECK_EQ(skills.spent() - absorption, 2 + 4 + 6);
    // Each tier replaces the one below rather than stacking on it.
    CHECK_NEAR(skills.magnetismBonus(), 1500.0, 1e-12);
    CHECK(refundSkill(skills, SkillId::Magnetism, 1));
    CHECK_EQ(skills.spent() - absorption, 2);
    CHECK_NEAR(skills.magnetismBonus(), 500.0, 1e-12);
    CHECK(skillFromKey("magnetism") == SkillId::Magnetism);
}

// Check that luck is a root branch that only adds dice luck.
// Time O(bytes + tiers), space O(1).
TEST(luck_is_a_root_branch_that_only_adds_dice_luck) {
    SkillSet skills;
    CHECK(skillFork(SkillId::Luck) == nullptr);
    CHECK(skills.prerequisiteMet(SkillId::Luck));
    CHECK_EQ(skillTierCount(SkillId::Luck), kLadderRarityCount);
    CHECK(skillFromKey("luck") == SkillId::Luck);
    CHECK_NEAR(skills.diceLuckBonus(), 0.0, 1e-12);
    skills.set(SkillId::Luck, 0);
    CHECK_EQ(skills.spent(), 1);
    CHECK_NEAR(skills.diceLuckBonus(), kLuckSkillBonus[0], 1e-12);
    skills.set(SkillId::Luck, kLadderRarityCount - 1);
    CHECK_NEAR(skills.diceLuckBonus(), kLuckSkillBonus[kLadderRarityCount - 1], 1e-12);
    // A corrupt tier grants nothing.
    skills.set(SkillId::Luck, kLadderRarityCount);
    CHECK_NEAR(skills.diceLuckBonus(), 0.0, 1e-12);
}

// Check that poison is a root branch on the petal damage curve.
// Time O(bytes + tiers), space O(1).
TEST(poison_is_a_root_branch_on_the_petal_damage_curve) {
    SkillSet skills;
    CHECK(skillFork(SkillId::Poison) == nullptr);
    CHECK(skills.prerequisiteMet(SkillId::Poison));
    CHECK_EQ(skillTierCount(SkillId::Poison), kLadderRarityCount);
    CHECK(skillFromKey("poison") == SkillId::Poison);
    CHECK_NEAR(skills.poisonScale(), 1.0, 1e-12);
    skills.set(SkillId::Poison, 0);
    CHECK_EQ(skills.spent(), 1);
    CHECK_NEAR(skills.poisonScale(), kEffectSkillScale[0], 1e-12);
    skills.set(SkillId::Poison, kLadderRarityCount - 1);
    CHECK_NEAR(skills.poisonScale(), kEffectSkillScale[kLadderRarityCount - 1], 1e-12);
    // It is a branch of its own: the Damage one is untouched.
    CHECK_NEAR(skills.effectScale(SkillId::Damage), 1.0, 1e-12);
    // A corrupt tier grants nothing.
    skills.set(SkillId::Poison, kLadderRarityCount);
    CHECK_NEAR(skills.poisonScale(), 1.0, 1e-12);
}

// Time O(setup + tiers * ticks * tickCost), space O(state).
TEST(petal_rotation_upgrades_and_refunds_change_the_live_orbit_speed) {
    Harness h("talent-rotation", [](const std::string& path) {
        seedAccount(path, "spinner", "password7", 0, 1e15);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(testsupport::loginAs(h, client, "spinner", "password7"));
    client.joinGame(1280, 720, {}, "spinner");
    CHECK(h.stepUntil({&client}, [&] { return client.selfPlaced(); }));
    const auto& self = client.view().self();
    client.setPetalSpinFraction(0.5);
    CHECK(h.stepUntil({&client}, [&] { return self.petalSpinFraction == 0.5; }));
    CHECK_NEAR(self.petalSpinRate, 1.625, 1e-6);

    constexpr SkillId id = SkillId::PetalRotation;
    constexpr int mythic = rarityIndex(Rarity::Mythic);
    const int points = client.profile().talentPoints();
    CHECK_EQ(skillTierCount(id), mythic + 1);
    const int cost = skillPurchaseCost(client.profile().skills, id, mythic);
    CHECK(skillPurchasePath(client.profile().skills, id, mythic + 1).empty());
    for (int tier = 0; tier <= mythic; ++tier) {
        const double before = self.petalSpinRate;
        client.requestUpgradeSkill(id, tier);
        const double expected = 1.625 * scaleAt(kPetalRotationSkillScale, tier);
        CHECK(h.stepUntil({&client}, [&] {
            return client.profile().skills.level(id) == tier &&
                   std::abs(self.petalSpinRate - expected) < 1e-6;
        }));
        CHECK(self.petalSpinRate > before);
    }
    CHECK_NEAR(self.petalSpinRate, 1.625 * 3.0, 1e-6);
    client.requestUpgradeSkill(id, rarityIndex(Rarity::Ultra));
    h.step(10, {&client});
    CHECK_EQ(client.profile().skills.level(id), mythic);
    CHECK_EQ(client.profile().talentPoints(), points - cost);
    client.requestRefundSkill(id, 0);
    CHECK(h.stepUntil({&client}, [&] {
        return client.profile().skills.level(id) == -1 && self.petalSpinRate == 1.625;
    }));
    CHECK_EQ(client.profile().talentPoints(), points);
    CHECK_NEAR(self.petalSpinFraction, 0.5, 1e-6);
}

// Check that magnetism is bought over the wire after legendary absorption.
// Time O(setup + ticks * tickCost), space O(state).
TEST(magnetism_is_bought_over_the_wire_after_legendary_absorption) {
    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount()).
    Harness h("talent-magnetism", [](const std::string& path) {
        seedAccount(path, "magneto", "password7", 0, 1e15);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("magneto", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) { return p.level > 100; }));

    client.requestUpgradeSkill(SkillId::Magnetism, 0);
    h.step(20, {&client});
    CHECK_EQ(client.profile().skills.level(SkillId::Magnetism), -1);

    for (int tier = 0; tier <= rarityIndex(Rarity::Legendary); ++tier) {
        client.requestUpgradeSkill(SkillId::Absorbing, tier);
        // Check whether the player has reached the expected level.
        // Callback time O(1), space O(1).
        CHECK(awaitProfile(h, client, [tier](const Profile& p) {
            return p.skills.level(SkillId::Absorbing) == tier;
        }));
    }

    const int before = client.profile().talentPoints();
    for (int tier = 0; tier < 3; ++tier) {
        client.requestUpgradeSkill(SkillId::Magnetism, tier);
        // Check whether the player has reached the expected level.
        // Callback time O(1), space O(1).
        CHECK(awaitProfile(h, client, [tier](const Profile& p) {
            return p.skills.level(SkillId::Magnetism) == tier;
        }));
    }
    CHECK_EQ(client.profile().talentPoints(), before - 2 - 4 - 6);
}

// Check that a purchase path runs through every missing tier parent first.
// Time O(items + tiers), space O(items + tiers).
TEST(a_purchase_path_runs_through_every_missing_tier_parent_first) {
    SkillSet skills;
    // Nothing owned: Second Chance's second tier needs Flower Health up to
    // rare first, then both of its own tiers.
    const std::vector<SkillStep> path = skillPurchasePath(skills, SkillId::SecondChance, 1);
    CHECK_EQ(path.size(), std::size_t{5});
    CHECK(path[0].id == SkillId::PlayerHealth && path[0].tier == 0);
    CHECK(path[2].id == SkillId::PlayerHealth && path[2].tier == rarityIndex(Rarity::Rare));
    CHECK(path[3].id == SkillId::SecondChance && path[3].tier == 0);
    CHECK(path[4].id == SkillId::SecondChance && path[4].tier == 1);
    // Flower Health is on the utility ladder (kUtilityTierCost); Second
    // Chance on the full one.
    CHECK_EQ(skillPurchaseCost(skills, SkillId::SecondChance, 1), 1 + 1 + 2 + 1 + 2);

    // A parent already past the fork's tier adds nothing; an owned tier, or
    // one past the branch's top, is no purchase at all.
    skills.set(SkillId::PlayerHealth, rarityIndex(Rarity::Epic));
    CHECK_EQ(skillPurchaseCost(skills, SkillId::SecondChance, 0), 1);
    CHECK(skillPurchasePath(skills, SkillId::PlayerHealth, 1).empty());
    CHECK(skillPurchasePath(skills, SkillId::Magnetism, 3).empty());
    CHECK_EQ(skillPurchaseCost(skills, SkillId::PlayerHealth, rarityIndex(Rarity::Mythic)), 5 + 7);
}

// Check that a held node buys its whole path in one burst of requests.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_held_node_buys_its_whole_path_in_one_burst_of_requests) {
    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount()).
    Harness h("talent-path", [](const std::string& path) {
        seedAccount(path, "pathfinder", "password7", 0, 1e15);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("pathfinder", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) { return p.level > 100; }));

    // What the talent tree sends when a hold completes: every step at once,
    // before any answer comes back. The server takes them in order.
    const int before = client.profile().talentPoints();
    const int cost = skillPurchaseCost(client.profile().skills, SkillId::Duplicator, 0);
    for (const SkillStep& step :
         skillPurchasePath(client.profile().skills, SkillId::Duplicator, 0)) {
        client.requestUpgradeSkill(step.id, step.tier);
    }
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.skills.level(SkillId::Duplicator) == 0;
    }));
    CHECK_EQ(client.profile().skills.level(SkillId::Absorbing), rarityIndex(Rarity::Mythic));
    CHECK_EQ(client.profile().talentPoints(), before - cost);
}

TEST(a_talent_refund_only_removes_forks_that_lose_their_prerequisite) {
    SkillSet skills;
    skills.set(SkillId::Absorbing, rarityIndex(Rarity::Ultra));
    skills.set(SkillId::Duplicator, 1);
    skills.set(SkillId::Magnetism, 2);
    const int before = skills.spent();

    CHECK(refundSkill(skills, SkillId::Absorbing, rarityIndex(Rarity::Mythic)));
    CHECK_EQ(skills.level(SkillId::Absorbing), rarityIndex(Rarity::Legendary));
    CHECK_EQ(skills.level(SkillId::Duplicator), -1);
    CHECK_EQ(skills.level(SkillId::Magnetism), 2);
    CHECK_EQ(before - skills.spent(), 10 + 7 + 15 + 20);

    const int remaining = skills.spent();
    CHECK(!refundSkill(skills, SkillId::Absorbing, rarityIndex(Rarity::Mythic)));
    CHECK(!refundSkill(skills, SkillId::Count, 0));
    CHECK(!refundSkill(skills, SkillId::Magnetism, -1));
    CHECK(!refundSkill(skills, SkillId::Magnetism, 3));
    CHECK_EQ(skills.spent(), remaining);

    CHECK(refundSkill(skills, SkillId::Absorbing, rarityIndex(Rarity::Legendary)));
    CHECK_EQ(skills.level(SkillId::Magnetism), -1);
    CHECK_EQ(remaining - skills.spent(), 5 + 2 + 4 + 6);
}

TEST(refunding_a_talent_returns_its_points_and_preserves_unrelated_purchases) {
    Harness h("talent-refund", [](const std::string& path) {
        seedAccount(path, "gardener", "password7", 0, 1e15);
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(testsupport::loginAs(h, client, "gardener", "password7"));
    CHECK(awaitProfile(h, client, [](const Profile& p) { return p.level > 100; }));
    const int before = client.profile().talentPoints();
    client.requestUpgradeSkill(SkillId::Damage, 0);
    for (const SkillStep& step : skillPurchasePath(client.profile().skills, SkillId::SecondChance, 1))
        client.requestUpgradeSkill(step.id, step.tier);
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.skills.level(SkillId::SecondChance) == 1;
    }));
    CHECK_EQ(client.profile().talentPoints(), before - 8);

    client.requestRefundSkill(SkillId::PlayerHealth, rarityIndex(Rarity::Rare));
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.skills.level(SkillId::PlayerHealth) == rarityIndex(Rarity::Uncommon);
    }));
    CHECK_EQ(client.profile().skills.level(SkillId::SecondChance), -1);
    CHECK_EQ(client.profile().skills.level(SkillId::Damage), 0);
    CHECK_EQ(client.profile().talentPoints(), before - 3);

    // Stale and invalid requests must neither buy a tier nor reset the tree.
    client.requestRefundSkill(SkillId::PlayerHealth, rarityIndex(Rarity::Rare));
    client.requestRefundSkill(SkillId::Count, 0);
    client.requestRefundSkill(SkillId::Damage, 255);
    client.requestRefundSkill(SkillId::Damage, 0);
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.skills.level(SkillId::Damage) == -1;
    }));
    CHECK_EQ(client.profile().skills.level(SkillId::PlayerHealth), rarityIndex(Rarity::Uncommon));
    CHECK_EQ(client.profile().talentPoints(), before - 2);
}

// Check that resetting talents hands every point back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(resetting_talents_hands_every_point_back) {
    Harness h("talent-reset");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "resetta", "password7"));
    client.requestUpgradeSkill(SkillId::PetalHealth, 0);
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.skills.level(SkillId::PetalHealth) == 0;
    }));
    CHECK_EQ(client.profile().talentPoints(), 0);

    client.requestResetSkills();
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) {
        return p.skills.level(SkillId::PetalHealth) == -1;
    }));
    CHECK_EQ(client.profile().talentPoints(), 1);
}

// Check that a bought talent survives a reconnect.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bought_talent_survives_a_reconnect) {
    Harness h("talent-persist");
    if (!h.ready) { CHECK(false); return; }

    NetClient first;
    CHECK(loginNew(h, first, "lasting", "password7"));
    first.requestUpgradeSkill(SkillId::PlayerHealth, 0);
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, first, [](const Profile& p) {
        return p.skills.level(SkillId::PlayerHealth) == 0;
    }));
    first.disconnect();
    h.step(5, {});

    NetClient second;
    CHECK(connectClient(h, second));
    second.requestLogin("lasting", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&second}, [&] { return second.status() == NetClient::Status::LoggedIn; }));
    // Check whether the player has reached the expected level.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, second, [](const Profile& p) {
        return p.skills.level(SkillId::PlayerHealth) == 0;
    }));
}

// ---------------------------------------------------------------------------
// The shop
// ---------------------------------------------------------------------------

// Check that the shop never stocks a sacrifice or an admin petal.
// Time O(offers + bytes + T), space O(bytes + S).
TEST(the_shop_never_stocks_a_sacrifice_or_an_admin_petal) {
    // Hel's alone to hand out: a sacrifice at a tier the market deals in
    // would be a boss for a handful of stars. An admin petal is never for sale
    // whatever its price says.
    const test::FixtureContent fixture = shopFixture();
    CHECK(fixture.loaded());
    if (!fixture.loaded()) return;
    const std::uint16_t sacrifice = content().petalIndex(kSacrificePetalId);
    const std::uint16_t staffOnly = content().petalIndex("staff_only");
    CHECK(sacrifice != kInvalidIndex);
    CHECK(staffOnly != kInvalidIndex);
    CHECK(!shopSellsPetal(sacrifice));
    CHECK(!shopSellsPetal(staffOnly));
    CHECK(shopSellsPetal(content().petalIndex("plain_1")));
    for (std::int64_t rotation = 0; rotation < 500; ++rotation) {
        for (const ShopOffer& offer : shopOffers(rotation)) {
            CHECK(offer.petalIndex != sacrifice);
            CHECK(offer.petalIndex != staffOnly);
        }
    }
}

TEST(the_dungeon_key_appears_in_the_rotating_shop) {
    CHECK(ensureShippedContent());
    const auto key = content().petalIndex(kDungeonKeyPetalId);
    CHECK(shopMayOffer(key, kShopWatchAnyTier));
    for (int rotation = 0; rotation < 500; ++rotation) {
        for (const auto& offer : shopOffers(rotation)) {
            if (offer.petalIndex != key) continue;
            CHECK(offer.price > 0);
            return;
        }
    }
    CHECK(false);
}

// Check that the shop never offers a petal below its floor.
// Time O(offers + T), space O(S).
TEST(the_shop_never_offers_a_petal_below_its_floor) {
    // A minRarity of super: it only ever lands on a super or eternal card,
    // never on a mythic or ultra one, and a purchase named below it is not for
    // sale.
    const test::FixtureContent fixture = shopFixture();
    CHECK(fixture.loaded());
    if (!fixture.loaded()) return;
    const std::uint16_t floored = content().petalIndex("floored");
    CHECK(floored != kInvalidIndex);
    CHECK(shopSellsPetal(floored));
    CHECK(!petalComesAt(content().petal(floored), Rarity::Ultra));
    CHECK(petalComesAt(content().petal(floored), Rarity::Super));
    int offered = 0;
    for (std::int64_t rotation = 0; rotation < 3000; ++rotation) {
        for (const ShopOffer& offer : shopOffers(rotation)) {
            if (offer.petalIndex != floored) continue;
            ++offered;
            CHECK(rarityIndex(offer.rarity) >= rarityIndex(Rarity::Super));
        }
    }
    CHECK(offered > 0);
}

// Check that every rotation is two mythic two ultra four super two eternal.
// Time O(offers * items + T), space O(S).
TEST(every_rotation_is_two_mythic_two_ultra_four_super_two_eternal) {
    CHECK(ensureShippedContent());
    for (std::int64_t rotation = 0; rotation < 2000; ++rotation) {
        const std::vector<ShopOffer> offers = shopOffers(rotation);
        CHECK_EQ(offers.size(), static_cast<std::size_t>(kShopOfferCount));
        int mythic = 0, ultra = 0, super = 0, eternal = 0;
        for (std::size_t i = 0; i < offers.size(); ++i) {
            // Laid out cheap to dear, the same order every hour.
            CHECK(offers[i].rarity == kShopOfferTiers[i]);
            mythic += offers[i].rarity == Rarity::Mythic;
            ultra += offers[i].rarity == Rarity::Ultra;
            super += offers[i].rarity == Rarity::Super;
            eternal += offers[i].rarity == Rarity::Eternal;
            CHECK(petalComesAt(content().petal(offers[i].petalIndex), offers[i].rarity));
            // No petal twice in one hour, whatever the tiers.
            for (std::size_t j = 0; j < i; ++j) CHECK(offers[j].petalIndex != offers[i].petalIndex);
        }
        CHECK_EQ(mythic, 2);
        CHECK_EQ(ultra, 2);
        CHECK_EQ(super, 4);
        CHECK_EQ(eternal, 2);
    }
}

// Check that shop prices climb by tier and top tiers are not for sale.
// Time O(items + offers + T), space O(S).
TEST(shop_prices_climb_by_tier_and_top_tiers_are_not_for_sale) {
    CHECK(ensureShippedContent());
    // The price is the petal's own `price` field, run up the ladder at 3.5x a
    // tier -- whatever the author priced it at. Every petal has one: the load
    // would have been refused otherwise, so there is no longer a default for
    // an unpriced petal to fall through to.
    int priced = 0;
    for (std::uint16_t i = 0; i < content().petalCount(); ++i) {
        const double price = content().petal(i).price;
        CHECK(std::isfinite(price));
        CHECK(shopPrice(i, Rarity::Common) >= 0.0);
        CHECK_NEAR(shopPrice(i, Rarity::Common), std::floor(price), 1e-9);
        CHECK_NEAR(shopPrice(i, Rarity::Uncommon), std::floor(price * 3.5), 1e-9);
        CHECK_NEAR(shopPrice(content().petal(i).id, Rarity::Rare), shopPrice(i, Rarity::Rare), 1e-9);
        if (price < 1.0) continue;
        ++priced;
        CHECK(shopPrice(i, Rarity::Legendary) > shopPrice(i, Rarity::Uncommon));
    }
    CHECK(priced > 0);
    // An id no petal answers to is not a petal and has no price at all.
    CHECK_NEAR(shopPrice("a-petal-that-does-not-exist", Rarity::Common), 0.0, 1e-12);

    CHECK(shopSellsRarity(Rarity::Super));
    CHECK(!shopSellsRarity(Rarity::Eternal));
    CHECK(!shopSellsRarity(Rarity::Apex));
    CHECK(!shopSellsRarity(Rarity::Universal));
    CHECK(!shopSellsRarity(Rarity::Admin));
    // An eternal is only ever on a card; nothing above it is even that.
    for (std::int64_t rotation = 0; rotation < 500; ++rotation) {
        for (const ShopOffer& offer : shopOffers(rotation)) {
            CHECK(rarityIndex(offer.rarity) <= rarityIndex(Rarity::Eternal));
        }
    }
}

// Check that the store rotates hourly and both sides derive the same ten cards.
// Time O(items + T), space O(S).
TEST(the_store_rotates_hourly_and_both_sides_derive_the_same_ten_cards) {
    CHECK(ensureShippedContent());
    const std::int64_t rotation = shopRotation(1'700'000'000);
    // The same hour is the same store, twice over: the generator is what the
    // client draws and what the server prices against, so a second call that
    // disagreed would be a purchase refused at random.
    const std::vector<ShopOffer> first = shopOffers(rotation);
    const std::vector<ShopOffer> again = shopOffers(rotation);
    CHECK_EQ(first.size(), static_cast<std::size_t>(kShopOfferCount));
    CHECK_EQ(again.size(), first.size());
    for (std::size_t i = 0; i < first.size(); ++i) {
        CHECK_EQ(again[i].petalIndex, first[i].petalIndex);
        CHECK_EQ(static_cast<int>(again[i].rarity), static_cast<int>(first[i].rarity));
        CHECK_NEAR(again[i].price, first[i].price, 1e-9);
    }

    // The next hour is a different store.
    const std::vector<ShopOffer> next = shopOffers(rotation + 1);
    bool moved = false;
    for (std::size_t i = 0; i < first.size() && i < next.size(); ++i) {
        if (next[i].petalIndex != first[i].petalIndex) moved = true;
    }
    CHECK(moved);

    // An hour is an hour, and a card never costs more than the ladder says.
    const std::int64_t started = shopRotationEnd(rotation) - kShopRotationSeconds;
    CHECK_EQ(shopRotation(started), rotation);
    CHECK_EQ(shopRotation(started + kShopRotationSeconds - 1), rotation);
    CHECK_EQ(shopRotation(started + kShopRotationSeconds), rotation + 1);
    for (std::size_t i = 0; i < first.size(); ++i) {
        const ShopOffer& offer = first[i];
        CHECK(shopSellsPetal(offer.petalIndex));
        CHECK(offer.rarity == kShopOfferTiers[i]);
        CHECK(offer.price > 0);
        CHECK(offer.price <= shopPrice(offer.petalIndex, offer.rarity));
        CHECK(offer.discountPercent >= 0 && offer.discountPercent <= 30);
    }
}

// Check that a watched petal is found the first hour it is offered.
// Time O(T), space O(S) (including ensureShippedContent() and shopOffers()).
TEST(a_watched_petal_is_found_the_first_hour_it_is_offered) {
    CHECK(ensureShippedContent());
    const std::int64_t current = shopRotation(1'700'000'000);
    const std::vector<ShopOffer> offers = shopOffers(current);
    if (offers.empty()) { CHECK(false); return; }
    const ShopOffer& card = offers.front();
    const ShopWatch any{card.petalIndex, kShopWatchAnyTier, current};
    const ShopWatch exact{card.petalIndex, rarityIndex(card.rarity), current};
    const ShopWatch wrongTier{card.petalIndex, rarityIndex(Rarity::Eternal), current};
    CHECK_EQ(watchedShopRotation({any}, current), current);
    CHECK_EQ(watchedShopRotation({exact}, current), current);
    CHECK_EQ(watchedShopRotation({wrongTier}, current), std::int64_t(-1));
    CHECK_EQ(watchedShopRotation({}, current), std::int64_t(-1));

    // One that was away is told what a lock would still hold, and no more:
    // not before its watch began, and not once the lock would have run out.
    const ShopWatch old{card.petalIndex, rarityIndex(card.rarity), current - 5};
    const std::int64_t found = watchedShopRotation({old}, current + 3);
    CHECK(found >= current - 5);
    CHECK(found <= current);
    const ShopWatch later{card.petalIndex, rarityIndex(card.rarity), current + 1};
    CHECK_EQ(watchedShopRotation({later}, current), std::int64_t(-1));
    const std::int64_t gone = watchedShopRotation({exact}, current + kShopLockRotations);
    CHECK(gone != current);

    CHECK(shopMayOffer(card.petalIndex, kShopWatchAnyTier));
    CHECK(!shopMayOffer(card.petalIndex, rarityIndex(Rarity::Common)));
    CHECK(!shopMayOffer(kInvalidIndex, kShopWatchAnyTier));
}

// Check that the store locks itself on a watched petal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_store_locks_itself_on_a_watched_petal) {
    CHECK(ensureShippedContent());
    // The hour must not turn half way through.
    const std::int64_t rotation = shopRotation(shopClockNow());
    const std::vector<ShopOffer> offers = shopOffers(rotation);
    if (offers.empty()) { CHECK(false); return; }
    const ShopOffer& card = offers.front();
    // A petal the store can show and is not showing.
    std::uint16_t absent = kNoPetal;
    for (const std::uint16_t index : content().petalDisplayOrder()) {
        if (!shopMayOffer(index, kShopWatchAnyTier)) continue;
        if (std::none_of(offers.begin(), offers.end(),
                         // Check the entry against the requested petal index.
                         // Callback time O(1), space O(1).
                         [&](const ShopOffer& o) { return o.petalIndex == index; })) {
            absent = index;
            break;
        }
    }
    if (absent == kNoPetal) { CHECK(false); return; }

    // Create the test accounts.
    // Callback time O(n^2 + T), space O(bytes + nodes + S).
    Harness h("shop-watch", [&](const std::string& path) {
        seedAccount(path, "wanda", "password7", 0, 0);
        // Asked for three hours ago by somebody who has been away since.
        seedAccount(path, "archie", "password7", 0, 0);
        seedAccount(path, "fiona", "password7", 0, 0);
        Database db;
        std::string error;
        CHECK(db.load(path, error));
        Json row = Json::object();
        row["petal"] = Json(content().petal(shopOffers(rotation - 3).front().petalIndex).id);
        row["tier"] = Json(-1.0);
        row["since"] = Json(static_cast<double>(rotation - 3));
        Json rows = Json::array();
        rows.push(row);
        db.rawTable("shopWatches")[db.findUser("archie")->id] = rows;
        // One asking for as many as it may, none of them due until next hour.
        Json many = Json::array();
        for (const std::uint16_t index : content().petalDisplayOrder()) {
            if (many.size() >= kMaxShopWatches) break;
            if (index == card.petalIndex || !shopMayOffer(index, kShopWatchAnyTier)) continue;
            Json next = Json::object();
            next["petal"] = Json(content().petal(index).id);
            next["tier"] = Json(-1.0);
            next["since"] = Json(static_cast<double>(rotation + 1));
            many.push(next);
        }
        db.rawTable("shopWatches")[db.findUser("fiona")->id] = many;
        db.markDirty();
        CHECK(db.save());
    });
    if (!h.ready) { CHECK(false); return; }

    // Request the shop data and wait for a new revision.
    // Callback time O(log fields + bytes + T), space O(bytes + S).
    const auto ask = [&](NetClient& client, const char* action, std::uint16_t petal, int tier,
                         bool on) -> const Json& {
        const double before = client.adminTools("shop")["revision"].asDouble(0);
        Json q = Json::object();
        q["kind"] = "shop";
        q["action"] = action;
        if (petal != kNoPetal) q["petal"] = content().petal(petal).id;
        q["tier"] = static_cast<double>(tier);
        q["on"] = on;
        client.requestAdminTools(q);
        // Check for a new revision of the admin panel.
        // Callback time O(log fields), space O(1).
        CHECK(h.stepUntil({&client}, [&] {
            return client.adminTools("shop")["revision"].asDouble(0) > before;
        }));
        return client.adminTools("shop");
    };
    // Look up the sign.
    // Callback time O(bytes + T), space O(bytes + S).
    const auto signIn = [&](NetClient& client, const char* name) {
        CHECK(connectClient(h, client));
        client.requestLogin(name, "password7");
        CHECK(h.stepUntil({&client},
                          // Check whether the client is signed in.
                          // Callback time O(1), space O(1).
                          [&] { return client.status() == NetClient::Status::LoggedIn; }));
    };

    NetClient client;
    signIn(client, "wanda");
    // Not on offer: remembered, and the store stays live.
    CHECK(!ask(client, "watch", absent, kShopWatchAnyTier, true)["locked"].asBool());
    CHECK_EQ(client.adminTools("shop")["watches"].size(), std::size_t(1));
    // Asked for twice is asked for once; a tier the store never sells, not at all.
    CHECK_EQ(ask(client, "watch", absent, kShopWatchAnyTier, true)["watches"].size(), std::size_t(1));
    CHECK_EQ(ask(client, "watch", absent, rarityIndex(Rarity::Common), true)["watches"].size(),
             std::size_t(1));
    CHECK_EQ(ask(client, "watch", absent, 4000, true)["watches"].size(), std::size_t(1));
    // Not the tier on offer.
    CHECK(!ask(client, "watch", card.petalIndex, rarityIndex(Rarity::Eternal), true)["locked"].asBool());
    // On offer: locked there and then, and still locked with the watch off.
    const Json& hit = ask(client, "watch", card.petalIndex, rarityIndex(card.rarity), true);
    CHECK(hit["locked"].asBool());
    CHECK_EQ(hit["rotation"].asDouble(), static_cast<double>(rotation));
    CHECK(ask(client, "watch", card.petalIndex, rarityIndex(card.rarity), false)["locked"].asBool());
    ask(client, "watch", card.petalIndex, rarityIndex(card.rarity), true);
    // Unlocked stays unlocked for the rest of the hour, watch and all.
    CHECK(!ask(client, "unlock", kNoPetal, 0, false)["locked"].asBool());
    CHECK(!ask(client, "status", kNoPetal, 0, false)["locked"].asBool());
    CHECK_EQ(client.adminTools("shop")["watches"].size(), std::size_t(3));
    CHECK_EQ(ask(client, "clear_watches", kNoPetal, 0, false)["watches"].size(), std::size_t(0));

    // No more than the cap.
    NetClient full;
    signIn(full, "fiona");
    CHECK_EQ(ask(full, "status", kNoPetal, 0, false)["watches"].size(), kMaxShopWatches);
    CHECK_EQ(ask(full, "watch", card.petalIndex, kShopWatchAnyTier, true)["watches"].size(),
             kMaxShopWatches);

    // Away while it was on offer: the store is still at the hour it appeared.
    NetClient back;
    signIn(back, "archie");
    const Json& away = ask(back, "status", kNoPetal, 0, false);
    CHECK(away["locked"].asBool());
    CHECK_EQ(away["rotation"].asDouble(), static_cast<double>(rotation - 3));
}

// Check that an offer is charged its discounted price and a wrong slot is refused.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_offer_is_charged_its_discounted_price_and_a_wrong_slot_is_refused) {
    CHECK(ensureShippedContent());
    const std::vector<ShopOffer> offers = shopOffers(shopRotation(shopClockNow()));
    if (offers.empty()) { CHECK(false); return; }

    // The cheapest card, so one seeded balance covers whatever the hour rolled.
    std::size_t slot = 0;
    for (std::size_t i = 1; i < offers.size(); ++i) {
        if (offers[i].price < offers[slot].price) slot = i;
    }
    const ShopOffer& offer = offers[slot];
    const int price = static_cast<int>(offer.price);

    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount()).
    Harness h("shop-offer", [&](const std::string& path) {
        seedAccount(path, "olive", "password7", price + 5, 0);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("olive", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stars == price + 5 + kFirstLoginStars;
    }));

    const std::uint32_t before = client.profile().stackCount(offer.petalIndex, offer.rarity);
    client.requestBuyPetal(offer.petalIndex, offer.rarity, static_cast<int>(slot));
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stars == 5 + kFirstLoginStars;
    }));
    CHECK_EQ(client.profile().stackCount(offer.petalIndex, offer.rarity), before + 1);

    // A slot that does not hold what it claims buys nothing: the client names
    // the card, and the server checks that card against its own rotation.
    const double stars = client.profile().stars;
    const std::size_t other = (slot + 1) % offers.size();
    client.requestBuyPetal(offer.petalIndex, offer.rarity, static_cast<int>(other));
    ShopOutcome answer;
    CHECK(awaitShopAnswer(h, client, answer));
    CHECK(!answer.ok);
    CHECK_EQ(client.profile().stars, stars);
}

// Check that an eternal card sells the eternal the ladder will not.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_eternal_card_sells_the_eternal_the_ladder_will_not) {
    CHECK(ensureShippedContent());
    const std::vector<ShopOffer> offers = shopOffers(shopRotation(shopClockNow()));
    std::size_t slot = offers.size();
    for (std::size_t i = 0; i < offers.size(); ++i) {
        if (offers[i].rarity == Rarity::Eternal &&
            (slot == offers.size() || offers[i].price < offers[slot].price)) {
            slot = i;
        }
    }
    if (slot == offers.size()) { CHECK(false); return; }
    const ShopOffer& offer = offers[slot];
    const double price = offer.price;

    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount()).
    Harness h("shop-eternal", [&](const std::string& path) {
        seedAccount(path, "una", "password7", price + 5, 0);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("una", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stars == price + 5 + kFirstLoginStars;
    }));

    // Named without a card, the same petal at the same tier is not for sale.
    client.requestBuyPetal(offer.petalIndex, Rarity::Eternal);
    ShopOutcome refused;
    CHECK(awaitShopAnswer(h, client, refused));
    CHECK(!refused.ok);
    CHECK_EQ(client.profile().stackCount(offer.petalIndex, Rarity::Eternal), 0u);

    // Bought from the card, it is, at the card's price.
    client.requestBuyPetal(offer.petalIndex, Rarity::Eternal, static_cast<int>(slot));
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stars == 5 + kFirstLoginStars;
    }));
    CHECK_EQ(client.profile().stackCount(offer.petalIndex, Rarity::Eternal), 1u);
}

// Check that a magic petal is drawn at the size of the petal it is the form of.
// Time O(items * bytes + T), space O(S).
TEST(a_magic_petal_is_drawn_at_the_size_of_the_petal_it_is_the_form_of) {
    // A magic petal's artwork IS its ordinary form's document in cyan, down to
    // the viewBox, so its tile has to be measured the same way. Without that
    // they fell through to the generic 20-unit fallback: a magic
    // leaf half the size of a leaf and lying flat where a leaf lies back, and
    // a magic cactus at half the width of a cactus.
    //
    // Every magic petal the shipped file has, whichever those are: the icon
    // table is built once off the process-wide content, so this cannot swap a
    // fixture in under it, and which petals have a magic form is the author's
    // call. (That a magic form is found by its id is config_tests'.) Glitch
    // forms are held to the same rule.
    std::string error;
    CHECK(loadContent(dataDir(), error));

    for (std::uint16_t magic = 0; magic < content().petalCount(); ++magic) {
        std::uint16_t base = content().magicSourceOf(magic);
        if (base == kInvalidIndex) base = content().glitchSourceOf(magic);
        if (base == kInvalidIndex) continue;
        // Where gardn has no row for the base, each is drawn off its own
        // visual_scale, so a pair the author scaled apart is free to differ.
        if (content().petal(magic).visualScale != content().petal(base).visualScale) continue;

        // Measured at the BASE petal's own size stat. `size` is not what the
        // inherited measurement is made of -- a gardn row is a fixed drawn
        // width and ignores it -- so the two petals are free to disagree
        // there.
        const double sizeStat = content().petal(base).size;

        const ui::PetalIconMetric want = ui::petalIconMetric(base, sizeStat);
        const ui::PetalIconMetric got = ui::petalIconMetric(magic, sizeStat);
        if (std::fabs(got.diameter - want.diameter) > 1e-9 ||
            std::fabs(got.tilt - want.tilt) > 1e-12) {
            std::printf("    %s is drawn at %g tilted %g; %s at %g tilted %g\n",
                        content().petal(magic).id.c_str(), got.diameter, got.tilt,
                        content().petal(base).id.c_str(), want.diameter, want.tilt);
        }
        CHECK_NEAR(got.diameter, want.diameter, 1e-9);
        CHECK_NEAR(got.tilt, want.tilt, 1e-12);
    }
}

// Check that a petal gardn lacks is drawn as large as basic.
// Time O(T), space O(S) (including loadContent() and dataDir()).
TEST(a_petal_gardn_lacks_is_drawn_as_large_as_basic) {
    // An unscaled petal no table row measures is fitted to basic by its
    // PICTURE, not by its box. splitter's disc covers under nine tenths of its
    // padded viewBox, and fitting the box drew it at 0.77 of basic.
    std::string error;
    CHECK(loadContent(dataDir(), error));
    SpriteCache sprites;
    sprites.build(content(), dataDir());

    const std::uint16_t basic = content().petalIndex("basic");
    const std::uint16_t splitter = content().petalIndex("splitter");
    if (basic == kInvalidIndex || splitter == kInvalidIndex) { CHECK(false); return; }
    // Padded, or the rest says nothing.
    CHECK(sprites.petalCoverage(splitter) < 0.95);

    const double size = content().petal(splitter).size;
    const double picture =
        ui::petalIconMetric(splitter, size, &sprites).diameter * sprites.petalCoverage(splitter);
    CHECK_NEAR(picture, ui::petalIconMetric(basic, 1.0).diameter * size, 1e-9);

    // A petal that authors a visual_scale states its whole box with it,
    // padding and all -- basil's is florr's 42 / 26 -- and is taken as written.
    const std::uint16_t basil = content().petalIndex("basil");
    if (basil == kInvalidIndex) { CHECK(false); return; }
    const PetalConfig& scaled = content().petal(basil);
    if (scaled.visualScale != 1.0) {
        CHECK_NEAR(ui::petalIconMetric(basil, scaled.size, &sprites).diameter,
                   ui::kPetalIconSize * scaled.size * scaled.visualScale, 1e-9);
    }
}

// Check that the totem tile shows florrs picture at florrs size.
// Time O(T), space O(S) (including loadContent() and dataDir()).
TEST(the_totem_tile_shows_florrs_picture_at_florrs_size) {
    // florr's totem draws 38.3 across, and the tile puts that picture on the
    // plate whatever its padded box is. florr adds no tilt; ours turns it
    // back -1 (user's choice).
    std::string error;
    CHECK(loadContent(dataDir(), error));
    const std::uint16_t totem = content().petalIndex("totem");
    if (totem == kInvalidIndex) { CHECK(false); return; }
    const ui::PetalIconMetric icon = ui::petalIconMetric(totem, content().petal(totem).size);
    CHECK_NEAR(icon.tilt, -1.0, 1e-12);
    // What the plate shows is the row's 38.3, over the 95.5% of its box the
    // row says the picture covers. (Whether the shipped document still covers
    // that much is the art's, and the author's to redraw.) A row is a fixed
    // drawn width, so the entry's own size does not move it.
    CHECK_NEAR(icon.diameter * 0.955, 38.3, 1e-9);
    CHECK_NEAR(ui::petalIconMetric(totem, content().petal(totem).size * 2.0).diameter,
               icon.diameter, 1e-9);
}

// Check that a balance past 32 bits reaches the client and is debited exactly.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_balance_past_32_bits_reaches_the_client_and_is_debited_exactly) {
    // The balance is a JS number on the reference and a JSON number in the
    // file; it used to cross the wire as a u32 and sit in an int at both ends,
    // which is a cliff in the middle of an otherwise exact pipeline. A code
    // for ten billion stars was not "slightly off" after it -- it was a
    // different number, and the shop then charged against that.
    CHECK(ensureShippedContent());
    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); return; }
    const double price = shopPrice("rose", Rarity::Common);
    constexpr double kBalance = 10'000'000'000.0;   // > 2^32

    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount()).
    Harness h("shop-rich", [&](const std::string& path) {
        seedAccount(path, "croesus", "password7", kBalance, 0);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("croesus", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stars == kBalance + kFirstLoginStars;
    }));

    // And the purchase takes the price off THAT, rather than off whatever a
    // narrowing cast of it happened to produce.
    client.requestBuyPetal(rose, Rarity::Common);
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stars == kBalance + kFirstLoginStars - price;
    }));
}

// Check that a purchase without the stars is refused.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_purchase_without_the_stars_is_refused) {
    Harness h("shop-broke");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "pauline", "password7"));
    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); return; }
    const std::uint32_t before = client.profile().stackCount(rose, Rarity::Common);

    client.requestBuyPetal(rose, Rarity::Common);
    h.step(20, {&client});
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Common), before);
    CHECK_EQ(client.profile().stars, kFirstLoginStars);
}

// Check that a purchase spends the servers price not the clients.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_purchase_spends_the_servers_price_not_the_clients) {
    CHECK(ensureShippedContent());
    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); return; }
    const int price = static_cast<int>(shopPrice("rose", Rarity::Common));

    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount()).
    Harness h("shop-buy", [&](const std::string& path) {
        seedAccount(path, "richard", "password7", price + 5, 0);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("richard", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stars == price + 5 + kFirstLoginStars;
    }));

    const std::uint32_t before = client.profile().stackCount(rose, Rarity::Common);
    client.requestBuyPetal(rose, Rarity::Common);
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stars == 5 + kFirstLoginStars;
    }));
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Common), before + 1);

    // Eternal is not for sale at any balance.
    client.requestBuyPetal(rose, Rarity::Eternal);
    h.step(20, {&client});
    CHECK_EQ(client.profile().stars, 5 + kFirstLoginStars);
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Eternal), 0u);
}

// Check that a star code pays once and names its refusals.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_star_code_pays_once_and_names_its_refusals) {
    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount() and seedCode()).
    Harness h("shop-code", [](const std::string& path) {
        seedAccount(path, "coder", "password7", 0, 0);
        seedCode(path, "FREESTARS", 250, 0);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("coder", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) { return p.stars == kFirstLoginStars; }));

    // Typed the way a player types it: trimmed and upper-cased server-side.
    ShopOutcome answer;
    client.requestRedeemCode("  freestars ");
    CHECK(awaitShopAnswer(h, client, answer));
    CHECK(answer.redeem);
    CHECK(answer.ok);
    CHECK_EQ(answer.stars, 250);
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) { return p.stars == 250 + kFirstLoginStars; }));

    // The same account cannot spend it twice, and an unknown code says so
    // rather than quietly doing nothing.
    client.requestRedeemCode("FREESTARS");
    CHECK(awaitShopAnswer(h, client, answer));
    CHECK(!answer.ok);
    CHECK_EQ(answer.message, std::string("Code already redeemed"));
    client.requestRedeemCode("NOTACODE");
    CHECK(awaitShopAnswer(h, client, answer));
    CHECK(!answer.ok);
    CHECK_EQ(answer.message, std::string("Invalid code"));
    CHECK_EQ(client.profile().stars, 250 + kFirstLoginStars);
}

// Check that a refused purchase answers on the shops own channel.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_refused_purchase_answers_on_the_shops_own_channel) {
    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount()).
    Harness h("shop-refuse", [](const std::string& path) {
        seedAccount(path, "pauper", "password7", 0, 0);
    });
    if (!h.ready) { CHECK(false); return; }

    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("pauper", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));

    ShopOutcome answer;
    client.requestBuyPetal(rose, Rarity::Common);
    CHECK(awaitShopAnswer(h, client, answer));
    CHECK(!answer.redeem);
    CHECK(!answer.ok);
    CHECK_EQ(answer.message, std::string("Not enough stars."));
}

// Check that a craft request is pooled and answered once.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_craft_request_is_pooled_and_answered_once) {
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedAccount() and seedStack()).
    Harness h("craft-pool", [](const std::string& path) {
        seedAccount(path, "smith", "password7", 0, 0);
        seedStack(path, "smith", "petal_rose", Rarity::Common, 15);
    });
    if (!h.ready) { CHECK(false); return; }

    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("smith", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Common) == 15u;
    }));

    // Three batches in ONE request: the server crafts them as a pool, recycling
    // what a failure hands back until fewer than five are left, and answers
    // with a single result rather than one per batch.
    client.requestCraft(rose, Rarity::Common, 15);
    // Check whether the crafting result has arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.craftOutcome().pending; }, 200));
    const CraftOutcome outcome = client.craftOutcome();
    client.craftOutcome().pending = false;

    // Whatever the rolls were, the pool is spent down to a sub-batch tail, and
    // the two counts the panel draws from are the account's actual holdings.
    CHECK(outcome.petalsReturned < 5);
    CHECK_EQ(outcome.success, outcome.crafted > 0);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Common) ==
                   static_cast<std::uint32_t>(outcome.petalsReturned) &&
               p.stackCount(rose, Rarity::Uncommon) ==
                   static_cast<std::uint32_t>(outcome.crafted);
    }));

    // Nothing else follows: one request, one result.
    h.step(20, {&client});
    CHECK(!client.craftOutcome().pending);
}

// Check that a full stack crafts whole in one request.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_full_stack_crafts_whole_in_one_request) {
    // Two ways a deep stack broke the forge. The count went over the wire as a
    // u16, so shift-staging 65,540 petals asked for 4 -- under one batch, and
    // refused as "not enough petals". And the pool was rolled one attempt at a
    // time: a full stack is ~800 million rolls, seconds of frozen tick. The
    // stack above is seeded just short of full so the upgrades have to stop
    // at the cap rather than wrap it negative and erase it.
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedAccount() and seedStack()).
    Harness h("craft-deep", [](const std::string& path) {
        seedAccount(path, "smith", "password7", 0, 0);
        seedStack(path, "smith", "petal_rose", Rarity::Common, kMaxStackCount);
        seedStack(path, "smith", "petal_rose", Rarity::Uncommon, kMaxStackCount - 10);
    });
    if (!h.ready) { CHECK(false); return; }

    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); return; }
    const auto full = static_cast<std::uint32_t>(kMaxStackCount);

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("smith", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Common) == full;
    }));

    client.requestCraft(rose, Rarity::Common, kMaxStackCount);
    // Check whether the crafting result has arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.craftOutcome().pending; }, 200));
    const CraftOutcome outcome = client.craftOutcome();
    client.craftOutcome().pending = false;

    // 64% odds on ~430 million attempts lands about 335 million; anything
    // like that proves the whole pool was crafted, and past 65,535 proves the
    // count survived the wire both ways.
    CHECK(outcome.success);
    CHECK(outcome.crafted > 300000000);
    CHECK(outcome.petalsReturned < 5);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Common) ==
                   static_cast<std::uint32_t>(outcome.petalsReturned) &&
               p.stackCount(rose, Rarity::Uncommon) == full;
    }));
}

// Check that a stack badge stays short however deep the stack.
// Time O(bytes), space O(bytes).
TEST(a_stack_badge_stays_short_however_deep_the_stack) {
    CHECK_EQ(ui::stackCountText(0), std::string("0"));
    CHECK_EQ(ui::stackCountText(9999), std::string("9999"));
    CHECK_EQ(ui::stackCountText(10000), std::string("10K"));
    CHECK_EQ(ui::stackCountText(12345), std::string("12.3K"));
    // Down, never up: 99,999 is not 100K of anything.
    CHECK_EQ(ui::stackCountText(99999), std::string("99.9K"));
    CHECK_EQ(ui::stackCountText(456789), std::string("456K"));
    CHECK_EQ(ui::stackCountText(999999), std::string("999K"));
    CHECK_EQ(ui::stackCountText(1000000), std::string("1M"));
    CHECK_EQ(ui::stackCountText(65540), std::string("65.5K"));
    CHECK_EQ(ui::stackCountText(static_cast<std::uint64_t>(kMaxStackCount)), std::string("2.1B"));
    CHECK_EQ(ui::stackCountText(4294967295u), std::string("4.2B"));
}

// Check that the forge refuses a universal stack and keeps every petal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_forge_refuses_a_universal_stack_and_keeps_every_petal) {
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedAccount() and seedStack()).
    Harness h("craft-universal", [](const std::string& path) {
        seedAccount(path, "smith", "password7", 0, 0);
        seedStack(path, "smith", "petal_rose", Rarity::Universal, 50);
    });
    if (!h.ready) { CHECK(false); return; }

    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("smith", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Universal) == 50u;
    }));

    // A client that asks anyway -- the panel never stages one -- is refused
    // whole: nothing taken, nothing made.
    client.requestCraft(rose, Rarity::Universal, 50);
    // Check whether the crafting result has arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.craftOutcome().pending; }, 200));
    const CraftOutcome outcome = client.craftOutcome();
    client.craftOutcome().pending = false;
    CHECK(!outcome.success);
    CHECK_EQ(outcome.crafted, 0);

    h.step(10, {&client});
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Universal), 50u);
}

// Check that a super craft is announced in chat and written to the feed.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_super_craft_is_announced_in_chat_and_written_to_the_feed) {
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedAccount() and seedStack()).
    Harness h("craft-notice", [](const std::string& path) {
        seedAccount(path, "smith", "password7", 0, 0);
        // Ultra -> super is a 1% roll, so the pool has to be deep enough that
        // failing every attempt is not a thing that happens: 20,000 petals is
        // four thousand tries, and 0.99^4000 is about 2e-18.
        seedStack(path, "smith", "petal_rose", Rarity::Ultra, 20000);
    });
    if (!h.ready) { CHECK(false); return; }

    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); return; }
    // The petal's display name is the author's; the sentence around it is not.
    const std::string name = content().petal(rose).name;

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("smith", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Ultra) == 20000u;
    }));

    const std::size_t chatBefore = client.chat().size();
    client.requestCraft(rose, Rarity::Ultra, 20000);
    // Check whether the crafting result has arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.craftOutcome().pending; }, 400));
    CHECK(client.craftOutcome().crafted > 0);
    client.craftOutcome().pending = false;

    // ONE line however many the pool produced, naming the count: the craft is
    // announced, not each petal it yielded.
    const int count = client.craftOutcome().crafted;
    const std::string made = count > 1 ? name + " x" + std::to_string(count) : name;
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.chat().size() > chatBefore; }, 200));
    CHECK_EQ(client.chat().size(), chatBefore + 1);
    // Marked up, as the TypeScript build's line was: the tier's own palette
    // colour paints the sentence, and the account and the flower's name are
    // separately coloured inside it -- which is why the handle is not
    // contiguous with the words before it.
    const std::string line = client.chat().back().text;
    CHECK(line.find("<b style=\"color: #2bffa3;\">A Super " + made + " has been crafted by ") == 0);
    CHECK(line.find("<b style=\"color: #00ff00;\">@smith</b>") != std::string::npos);
    CHECK(line.find("<b style=\"color: yellow;\">smith</b>") != std::string::npos);

    // And the same sentence, flat, in the feed the panel draws.
    CHECK(awaitFeed(h, client));
    CHECK_EQ(client.notifications().size(), static_cast<std::size_t>(1));
    const NotificationEntry& notice = client.notifications().front();
    CHECK_EQ(static_cast<int>(notice.kind), static_cast<int>(net::NotificationKind::SuperCraft));
    CHECK_EQ(notice.message, "A Super " + made + " has been crafted by @smith [smith]");
    CHECK(notice.message.find('<') == std::string::npos);
    // The petal itself rides along, so the row can draw it as its icon.
    CHECK_EQ(notice.subject, rose);
}

// Check that a feed row from before subjects finds its petal or mob in its sentence.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_feed_row_from_before_subjects_finds_its_petal_or_mob_in_its_sentence) {
    // The sentences are written from the shipped names before a server is up.
    CHECK(ensureShippedContent());
    const std::uint16_t rose = content().petalIndex("rose");
    const std::uint16_t bee = content().mobIndex("bee");
    if (rose == kInvalidIndex || bee == kInvalidIndex) { CHECK(false); return; }
    const std::string rosePetal = content().petal(rose).name;
    const std::string beeMob = content().mob(bee).name;

    // Create the test account.
    // Callback time O(bytes + T), space O(bytes + S).
    Harness h("feed-legacy", [&](const std::string& path) {
        Database db;
        std::string error;
        db.load(path, error);
        Json& feed = db.rawArrayTable("notifications");
        // Process one row.
        // Callback time O(log fields + bytes), space O(bytes).
        const auto row = [&](const std::string& id, const std::string& type,
                             const std::string& message, double stamp) {
            Json entry = Json::object();
            entry["id"] = Json(id);
            entry["type"] = Json(type);
            entry["message"] = Json(message);
            entry["timestamp"] = Json(stamp);
            feed.push(std::move(entry));
        };
        // Newest last; the feed sends newest first.
        row("a", "apex_craft", "An Apex " + rosePetal + " x3 has been crafted by @x [x]", 1000.0);
        row("b", "universal_craft", "The Universal " + rosePetal + " has been forged by @x [x]",
            2000.0);
        row("c", "universal_spawn",
            "A Universal " + beeMob + " has spawned in an Ultra zone in Garden!", 3000.0);
        row("d", "star_code", "A star code was redeemed by @x [x]!", 4000.0);
        row("e", "super_craft", "A Super Nonexistent Petal has been crafted by @x [x]", 5000.0);
        db.markDirty();
        db.save();
        seedAccount(path, "reader", "password7", 0, 0);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("reader", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    CHECK(awaitFeed(h, client));
    const std::vector<NotificationEntry>& feed = client.notifications();
    CHECK_EQ(feed.size(), static_cast<std::size_t>(5));
    if (feed.size() != 5) return;
    CHECK_EQ(feed[0].subject, kInvalidIndex);  // a petal this build does not have
    CHECK_EQ(feed[1].subject, kInvalidIndex);  // a star code is about no petal
    CHECK_EQ(static_cast<int>(feed[2].kind), static_cast<int>(net::NotificationKind::UniversalSpawn));
    CHECK_EQ(feed[2].subject, bee);
    CHECK_EQ(feed[3].subject, rose);
    CHECK_EQ(feed[4].subject, rose);
}

// Check that a craft below super is announced to nobody.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_craft_below_super_is_announced_to_nobody) {
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedAccount() and seedStack()).
    Harness h("craft-quiet", [](const std::string& path) {
        seedAccount(path, "smith", "password7", 0, 0);
        seedStack(path, "smith", "petal_rose", Rarity::Common, 500);
    });
    if (!h.ready) { CHECK(false); return; }

    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("smith", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Common) == 500u;
    }));

    const std::size_t chatBefore = client.chat().size();
    client.requestCraft(rose, Rarity::Common, 500);
    // Check whether the crafting result has arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.craftOutcome().pending; }, 400));
    CHECK(client.craftOutcome().crafted > 0);
    client.craftOutcome().pending = false;

    // An uncommon is crafted every few seconds by everyone playing. The feed
    // and the transcript both stay empty.
    CHECK(awaitFeed(h, client));
    CHECK(client.notifications().empty());
    CHECK_EQ(client.chat().size(), chatBefore);
}

// Check that a redeemed star code is written to the feed.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_redeemed_star_code_is_written_to_the_feed) {
    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount() and seedCode()).
    Harness h("code-notice", [](const std::string& path) {
        seedAccount(path, "coder", "password7", 0, 0);
        seedCode(path, "FREESTARS", 250, 0);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("coder", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));

    ShopOutcome answer;
    client.requestRedeemCode("freestars");
    CHECK(awaitShopAnswer(h, client, answer));
    CHECK(answer.ok);

    CHECK(awaitFeed(h, client));
    CHECK_EQ(client.notifications().size(), static_cast<std::size_t>(1));
    const NotificationEntry& notice = client.notifications().front();
    CHECK_EQ(static_cast<int>(notice.kind), static_cast<int>(net::NotificationKind::StarCode));
    // The star the TypeScript build wrote, but never the code: the feed is
    // readable before sign-in, and a code with uses left would be public.
    CHECK_EQ(notice.message,
             std::string("A star code was redeemed by @coder [coder]! +250 \xE2\xAD\x90 Stars"));
    CHECK(notice.message.find("FREESTARS") == std::string::npos);
    CHECK_EQ(notice.subject, kInvalidIndex);
}

// Check that a mythic kill is worth stars and a common one is not.
// Time O(1), space O(1).
TEST(a_mythic_kill_is_worth_stars_and_a_common_one_is_not) {
    CHECK_EQ(starsForKill(Rarity::Common), 0);
    CHECK_EQ(starsForKill(Rarity::Legendary), 0);
    CHECK_EQ(starsForKill(Rarity::Mythic), 1);
    CHECK_EQ(starsForKill(Rarity::Apex), 3000);
}

// ---------------------------------------------------------------------------
// The kill ledger and the board
// ---------------------------------------------------------------------------

// Check that the kill ledger reaches the gallery.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_kill_ledger_reaches_the_gallery) {
    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount()).
    Harness h("kills", [](const std::string& path) {
        seedAccount(path, "hunter", "password7", 0, 500);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("hunter", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));

    const std::uint16_t bee = content().mobIndex("bee");
    if (bee == kInvalidIndex) { CHECK(false); return; }
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.killCount(bee, Rarity::Common) == 2;
    }));
    CHECK_EQ(client.profile().killCount(bee, Rarity::Rare), 1u);
    CHECK_EQ(client.profile().killCount(bee, Rarity::Mythic), 0u);
}

// Check that the leaderboard ranks accounts by lifetime XP.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_leaderboard_ranks_accounts_by_lifetime_xp) {
    // Create the test accounts.
    // Callback time O(T), space O(S) (including seedAccount()).
    Harness h("board", [](const std::string& path) {
        seedAccount(path, "small", "password7", 0, 10);
        seedAccount(path, "large", "password7", 0, 900000);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("small", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));

    client.requestLeaderboard();
    // Check whether the leaderboard has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.leaderboard().empty(); }, 200));
    CHECK_EQ(client.leaderboard().size(), static_cast<std::size_t>(2));
    CHECK_EQ(client.leaderboard()[0].name, std::string("large"));
    CHECK(client.leaderboard()[0].totalXp > client.leaderboard()[1].totalXp);
    // The level travels with the row: the panel must not have to re-derive it
    // from XP with a curve that could drift from the server's.
    CHECK(client.leaderboard()[0].level > client.leaderboard()[1].level);
}

// Check that admins rank on the leaderboard only when asked for.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admins_rank_on_the_leaderboard_only_when_asked_for) {
    // Create the test accounts.
    // Callback time O(T), space O(S) (including seedAccount() and load()).
    Harness h("board-admins", [](const std::string& path) {
        seedAccount(path, "player", "password7", 0, 10);
        seedAccount(path, "staff", "password7", 0, 900000);
        Database db;
        std::string error;
        db.load(path, error);
        if (Account* staff = db.findUser("staff")) staff->admin = true;
        db.markDirty();
        db.save();
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("player", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));

    // Off by default: the admin outranks everyone and still is not shown.
    client.requestLeaderboard();
    // Check whether the leaderboard request finished.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.leaderboardPending(); }, 200));
    CHECK_EQ(client.leaderboard().size(), static_cast<std::size_t>(1));
    CHECK_EQ(client.leaderboard()[0].name, std::string("player"));

    // The settings switch: asked for by a non-admin, and honoured, as the
    // TypeScript server honoured ?includeAdmins=true for any caller.
    client.requestLeaderboard(true);
    // Check whether the leaderboard request finished.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.leaderboardPending(); }, 200));
    CHECK_EQ(client.leaderboard().size(), static_cast<std::size_t>(2));
    CHECK_EQ(client.leaderboard()[0].name, std::string("staff"));
}

// Check that killing a mob credits the ledger and pays its stars.
// Time O(setup + ticks * tickCost), space O(state).
TEST(killing_a_mob_credits_the_ledger_and_pays_its_stars) {
    Harness h("kill-credit");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "slayer", "password7"));
    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    // Reaching into the world is the only way to make a kill deterministic:
    // waiting for a real fight to resolve is a test that fails on a slow
    // machine. Everything from the damage onward is the shipping path. The
    // usual bots are running, so the flower is found by its account rather
    // than as whichever one a query visits last.
    World& world = h.server.world();
    const Entity player = onlyPlayer(world);
    CHECK(player != NULL_ENTITY);
    if (player == NULL_ENTITY) return;

    // Mobs arrive on the spawner's own schedule, and the starter petals need a
    // tick or two to reach the ring, so wait for both -- and take a mob IN THE
    // PLAYER'S REALM. Every map with spawn bands stocks its own, and one from
    // another map cannot be parked on this flower: the park below moves a
    // position, and the same position in another coordinate space is not the
    // same place, so the two never touch and the kill never happens.
    const Realm realm = world.get<Transform>(player).realm;
    Entity mob = NULL_ENTITY;
    Query<MobTag, MobType, Transform> mobs{world};
    Query<PetalInstance, Transform> petals{world};
    // Check the matching mob.
    // Callback time O(mobs + petals), space O(1).
    const bool armed = h.stepUntil({&client}, [&] {
        mob = NULL_ENTITY;
        // Find the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, MobType&, Transform& at) {
            if (mob == NULL_ENTITY && at.realm == realm) mob = e;
        });
        bool anyPetal = false;
        // Inspect each petal.
        // Callback time O(1), space O(1).
        petals.each([&](Entity, PetalInstance&, Transform&) { anyPetal = true; });
        return mob != NULL_ENTITY && anyPetal;
    }, 600);
    CHECK(armed);
    if (!armed) return;

    const std::uint16_t mobIndex = world.get<MobType>(mob).configIndex;
    // Mythic, so the kill is worth a star as well as a tally.
    world.get<MobType>(mob).rarity = Rarity::Mythic;
    // And unarmoured, because whatever this map happened to stock may be one
    // whose armour a starting ring cannot get through -- an ultra bee wears
    // 729, and the stock basic petal swings 10. This test is about the kill
    // ledger; armour has its own tests.
    if (world.has<Armor>(mob)) world.get<Armor>(mob).amount = 0.0;

    // Check whether the entity was removed.
    // Callback time O(1), space O(1).
    const bool credited = h.stepUntil({&client}, [&] {
        if (client.profile().killCount(mobIndex, Rarity::Mythic) > 0) return true;
        if (!world.isAlive(mob) || world.has<Dead>(mob)) return false;
        // Park the mob on the flower, one hit from death. The TypeScript
        // player pipeline resolves this body contact before moveEnemies(), so
        // this is deterministic without predicting next tick's petal angle.
        // The MAX comes down with it: a kill is only credited to a flower
        // that did 1% of the mob's health, and one body hit on whatever this
        // map stocked need not be 1% of its spawned pool.
        world.get<Transform>(mob).position = world.get<Transform>(player).position;
        world.get<Health>(mob).max = 1.0;
        world.get<Health>(mob).current = 1.0;
        world.get<Health>(mob).invulnerableUntilMillis = 0;
        world.get<Health>(player).current = world.get<Health>(player).max;
        return false;
    }, 200);
    CHECK(credited);
    if (!credited) return;
    CHECK_EQ(client.profile().stars, starsForKill(Rarity::Mythic) + kFirstLoginStars);
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------

// Check that a talent tree round trips through the database.
// Time O(bytes + T), space O(state + S) (including database operations).
TEST(a_talent_tree_round_trips_through_the_database) {
    const std::string path = flix::testsupport::tempPath("skill-json");
    std::remove(path.c_str());
    {
        Database db;
        std::string error;
        db.load(path, error);
        db.setPasswordCost(4);
        const CreateResult created = db.createUser("treeholder", "password7");
        CHECK(created.ok());
        if (!created.ok()) return;
        PlayerRecord& record = db.progress(created.account->id);
        record.totalXp = 100000;
        record.skills.set(SkillId::Healing, rarityIndex(Rarity::Epic));
        record.skills.set(SkillId::Absorbing, rarityIndex(Rarity::Common));
        record.skills.set(SkillId::Reload, rarityIndex(Rarity::Eternal));
        record.skills.set(SkillId::PetHealth, rarityIndex(Rarity::Legendary));
        record.skills.set(SkillId::Duplicator, 1);
        record.skills.set(SkillId::PetalRotation, rarityIndex(Rarity::Mythic));
        // A save from the longer branch should keep Mythic and refund higher tiers.
        record.mazeSkills.set(SkillId::PetalRotation, rarityIndex(Rarity::Apex));
        db.markDirty();
        CHECK(db.save());
    }

    Database reopened;
    std::string error;
    CHECK(reopened.load(path, error));
    const Account* account = reopened.findUser("treeholder");
    CHECK(account != nullptr);
    if (account != nullptr) {
        const PlayerRecord* record = reopened.findProgress(account->id);
        CHECK(record != nullptr);
        if (record != nullptr) {
            CHECK_EQ(record->skills.level(SkillId::Healing), rarityIndex(Rarity::Epic));
            CHECK_EQ(record->skills.level(SkillId::Absorbing), rarityIndex(Rarity::Common));
            CHECK_EQ(record->skills.level(SkillId::Reload), rarityIndex(Rarity::Eternal));
            CHECK_NEAR(record->skills.reloadScale(), 0.292, 1e-12);
            CHECK_NEAR(record->skills.petalRotationScale(), 3.0, 1e-12);
            CHECK_EQ(record->mazeSkills.level(SkillId::PetalRotation), rarityIndex(Rarity::Mythic));
            CHECK_EQ(record->mazeSkills.spent(), 19);
            CHECK_EQ(record->skills.level(SkillId::PetHealth), rarityIndex(Rarity::Legendary));
            CHECK_NEAR(record->skills.healthScale(SkillId::PetHealth), 1.6, 1e-12);
            // Triplicator, stored as the Duplicator branch's second tier.
            CHECK_EQ(record->skills.level(SkillId::Duplicator), 1);
            CHECK_EQ(record->skills.level(SkillId::Damage), -1);
        }
    }
    std::remove(path.c_str());
}

// Check that a saved tier past the top of its branch loads clamped.
// Time O(bytes + T), space O(state + S) (including database operations).
TEST(a_saved_tier_past_the_top_of_its_branch_loads_clamped) {
    // Reload used to go to apex. An account saved back then keeps the eternal
    // tier it paid for on the way up, and gets back only the apex tier's cost,
    // rather than losing the whole branch.
    const std::string path = flix::testsupport::tempPath("skill-clamp-json");
    std::remove(path.c_str());
    {
        Database db;
        std::string error;
        db.load(path, error);
        db.setPasswordCost(4);
        const CreateResult created = db.createUser("apexreload", "password7");
        CHECK(created.ok());
        if (!created.ok()) return;
        PlayerRecord& record = db.progress(created.account->id);
        record.totalXp = 100000;
        record.skills.set(SkillId::Reload, rarityIndex(Rarity::Apex));
        db.markDirty();
        CHECK(db.save());
    }

    Database reopened;
    std::string error;
    CHECK(reopened.load(path, error));
    const Account* account = reopened.findUser("apexreload");
    CHECK(account != nullptr);
    if (account != nullptr) {
        const PlayerRecord* record = reopened.findProgress(account->id);
        CHECK(record != nullptr);
        if (record != nullptr) {
            CHECK_EQ(skillTierCount(SkillId::Reload), rarityIndex(Rarity::Eternal) + 1);
            CHECK_EQ(record->skills.level(SkillId::Reload), rarityIndex(Rarity::Eternal));
            CHECK_NEAR(record->skills.reloadScale(), 0.292, 1e-12);
        }
    }
    std::remove(path.c_str());
}

// Check that number abbreviations cover every thousand tier through 10 to 57.
// Time O(digits * bytes), space O(bytes).
TEST(number_abbreviations_cover_every_thousand_tier_through_10_to_57) {
    const char* suffixes[] = {"K", "M", "B", "T", "Qa", "Qi", "Sx", "Sp", "Oc", "No",
                              "Dc", "UD", "DD", "TD", "QaD", "QiD", "SxD", "SpD", "OcD"};
    for (int i = 0; i < 19; ++i) {
        const double value = std::pow(10.0, (i + 1) * 3);
        CHECK_EQ(ui::abbreviate(value), "1" + std::string(suffixes[i]));
        CHECK_EQ(ui::abbreviate(-value), "-1" + std::string(suffixes[i]));
        CHECK_EQ(ui::formatCompact(value), "1.0" + std::string(suffixes[i]));
        CHECK_EQ(ui::abbreviate(value * 1.5), "1.5" + std::string(suffixes[i]));
    }
    CHECK_EQ(ui::abbreviate(950), std::string("950"));
    CHECK_EQ(ui::abbreviate(999950), std::string("1M"));
    CHECK_EQ(ui::abbreviate(0), std::string("0"));
    CHECK(ui::abbreviate(1e60).find('e') != std::string::npos);
    CHECK(ui::withSeparators(1e57).size() > 60);
}

// Check that two to 64 displays without signed integer overflow.
// Time O(digits * bytes), space O(bytes).
TEST(two_to_64_displays_without_signed_integer_overflow) {
    CHECK_EQ(ui::abbreviate(0x1p64), std::string("18.4Qi"));
    CHECK_EQ(ui::formatWhole(0x1p64), std::string("18446744073709551616"));
    CHECK_EQ(ui::withSeparators(0x1p64), std::string("18,446,744,073,709,551,616"));
}

// Check that an egg or a stick card shows the wait before its pet comes out.
// Time O(bytes + T), space O(bytes + S).
TEST(an_egg_or_a_stick_card_shows_the_wait_before_its_pet_comes_out) {
    // An egg or a stick reloads, then sits on the ring for its reload AGAIN
    // before the pet hatches, so its card reads "reload + reload" the way a
    // dahlia's reads "reload + charge". A plain petal still shows one figure.
    CHECK(ensureShippedContent());
    // Get the badge.
    // Callback time O(bytes), space O(bytes).
    const auto badge = [](const char* id) {
        const std::uint16_t index = content().petalIndex(id);
        if (index == kInvalidIndex) return std::string("<missing>");
        const auto lines = ui::petalTooltip(index, Rarity::Rare, SkillSet{}, 1.0, 100.0);
        if (lines.empty() || lines.front().badges.empty()) return std::string("<none>");
        return lines.front().badges.back().text;
    };
    // Get the seconds.
    // Callback time O(bytes), space O(bytes).
    const auto seconds = [](double millis) {
        char buffer[32];
        std::snprintf(buffer, sizeof buffer, "%.1fs", millis / 1000.0);
        return std::string(buffer);
    };
    for (const char* id : {"stick", "magic_stick", "soldier_ant_egg"}) {
        const std::uint16_t index = content().petalIndex(id);
        CHECK(index != kInvalidIndex);
        if (index == kInvalidIndex) continue;
        const double reload = content().petalStats(index, Rarity::Rare).reloadMillis;
        // The second figure is the summon's own timer: the reload times
        // petSummonIntervalScale, which is half a second for an egg.
        const double wait = reload * content().petal(index).petSummonIntervalScale;
        CHECK_EQ(badge(id), seconds(reload) + " + " + seconds(wait));
    }
    CHECK(badge("basic").find('+') == std::string::npos);
}

// Check that elemental petal cards show damage at the selected rarity.
// Time O(items * bytes + items * lines + T), space O(bytes + S).
TEST(holding_alt_shows_a_petals_exact_reload) {
    CHECK(ensureShippedContent());
    const std::uint16_t index = content().petalIndex("bubble");
    const auto badgeAt = [&](Rarity rarity, double scale) {
        return ui::petalTooltip(index, rarity, SkillSet{}, scale, 100.0).front().badges.back();
    };
    for (int r = 0; r <= rarityIndex(Rarity::Universal); ++r) {
        const Rarity rarity = static_cast<Rarity>(r);
        const ui::TooltipBadge badge = badgeAt(rarity, 1.0);
        std::printf("  bubble %s: %s | %s\n", rarityName(rarity), badge.shown(false).c_str(),
                    badge.shown(true).c_str());
        CHECK_EQ(badge.shown(false), badge.text);
        CHECK_EQ(badge.shown(true), badge.altText);
    }
    // Rounded away on the header, spelled out under ALT.
    const double reload = content().petalStats(index, Rarity::Super).reloadMillis;
    const ui::TooltipBadge quick = badgeAt(Rarity::Super, 70.0 / reload);
    CHECK_EQ(quick.shown(false), std::string("0.1s + 0.1s"));
    CHECK_EQ(quick.shown(true), std::string("0.07s + 0.1s"));
}

TEST(monstera_card_shows_peak_healing_and_radius) {
    CHECK(ensureShippedContent());
    const auto index = content().petalIndex("monstera");
    CHECK(index != kInvalidIndex);
    if (index == kInvalidIndex) return;
    const auto lines = ui::petalTooltip(index, Rarity::Legendary, SkillSet{}, 1.0, 100.0);
    const auto shows = [&](const char* text) {
        return std::any_of(lines.begin(), lines.end(),
                           [text](const auto& line) { return line.text == text; });
    };
    CHECK(shows("Max Heal: 113.4/s"));
    CHECK(shows("Heal Radius: 300"));
}

TEST(elemental_petal_cards_show_damage_at_the_selected_rarity) {
    CHECK(ensureShippedContent());
    // Check the contents of the menu.
    // Callback time O(bytes + lines), space O(bytes).
    const auto shows = [](const char* id, Rarity rarity, const char* label) {
        const auto lines = ui::petalTooltip(content().petalIndex(id), rarity, SkillSet{}, 1.0, 100.0);
        // Check the entry against the requested text.
        // Callback time O(1), space O(1).
        return std::any_of(lines.begin(), lines.end(), [label](const auto& line) {
            return line.text == label;
        });
    };
    CHECK(shows("fire_stick", Rarity::Common, "Pyro elemental damage: 50"));
    CHECK(shows("glitch_stick", Rarity::Common, "Crypto elemental damage: 37.5"));
    CHECK(shows("fire_stick", Rarity::Rare, "Pyro elemental damage: 450"));
    CHECK(shows("raindrop", Rarity::Common, "Hydro elemental damage: 12.5 per aura hit"));
    CHECK(shows("blood_leaf", Rarity::Common, "Pyro elemental damage: 39.7 per blast"));
    CHECK(shows("battery", Rarity::Common, "Electro elemental damage: 42.5 per discharge"));
    CHECK(shows("blue_iris", Rarity::Common, "Cryo elemental damage over time: 34 (17/s)"));
    CHECK(shows("iris", Rarity::Common, "Toxo elemental damage over time: 24 (8/s)"));
    CHECK(shows("javascript", Rarity::Common, "Crypto elemental damage: 37.4"));

    for (const auto index : content().petalDisplayOrder()) {
        const auto type = content().petal(index).element;
        if (type == ElementalDamage::None) continue;
        const auto& element = elementalLabel(type);
        const auto lines = ui::petalTooltip(index, Rarity::Common, SkillSet{}, 1.0, 100.0);
        const auto label = std::string(element.name) + " elemental damage";
        // Check the entry against the requested label color and color.
        // Callback time O(1), space O(1).
        CHECK(std::any_of(lines.begin(), lines.end(), [&](const auto& line) {
            return line.labelColor == element.color && line.text.find(label) == 0 &&
                   line.text.find_first_of("0123456789") != std::string::npos;
        }));
    }
}

// Check that a multi piece petal card shows the whole slots damage.
// Time O(bytes + T), space O(bytes + S).
TEST(a_multi_piece_petal_card_shows_the_whole_slots_damage) {
    // Sand fields several grains per slot; its card's damage is every grain's
    // hit added up, not one grain's. A single-piece petal is unchanged.
    CHECK(ensureShippedContent());
    // Damage the row.
    // Callback time O(bytes^2), space O(bytes).
    const auto damageRow = [](const char* id) {
        const std::uint16_t index = content().petalIndex(id);
        if (index == kInvalidIndex) return std::string("<missing>");
        for (const auto& line : ui::petalTooltip(index, Rarity::Rare, SkillSet{}, 1.0, 100.0)) {
            if (line.altText.rfind("Damage: ", 0) == 0) return line.altText;
        }
        return std::string("<none>");
    };
    for (const char* id : {"sand", "basic"}) {
        const std::uint16_t index = content().petalIndex(id);
        CHECK(index != kInvalidIndex);
        if (index == kInvalidIndex) continue;
        const PetalStats stats = content().petalStats(index, Rarity::Rare);
        char expected[48];
        std::snprintf(expected, sizeof expected, "Damage: %.0f",
                      std::round(stats.damage * std::max(1, stats.count)));
        CHECK_EQ(damageRow(id), std::string(expected));
    }
    const std::uint16_t sand = content().petalIndex("sand");
    if (sand != kInvalidIndex) {
        const PetalStats stats = content().petalStats(sand, Rarity::Common);
        CHECK(stats.count > 1);
        // petals.json's damage is the whole slot's: the grains split it, and
        // the card adds them back up to the authored figure.
        CHECK(std::fabs(stats.damage * stats.count - content().petal(sand).damage) < 1e-9);
        CHECK(std::fabs(stats.poisonPerSecond * stats.count -
                        content().petal(sand).poisonPerSecond) < 1e-9);
    }
    const std::uint16_t grapes = content().petalIndex("grapes");
    if (grapes != kInvalidIndex) {
        const PetalStats stats = content().petalStats(grapes, Rarity::Common);
        CHECK(stats.count > 1);
        CHECK(std::fabs(stats.poisonPerSecond * stats.count -
                        content().petal(grapes).poisonPerSecond) < 1e-12);
    }
}

// Check that the cards show what scripted petals actually do.
// Time O(bytes^2 + T), space O(S).
TEST(the_cards_show_what_scripted_petals_actually_do) {
    // Petals whose effect is code rather than a stat still show their numbers:
    // the glitch lightning's reach, a bomb's blast, a battery's charges, an
    // egg's pets, a volley's shot count.
    CHECK(ensureShippedContent());
    // Check the contents of the menu.
    // Callback time O(n^3), space O(bytes).
    const auto shows = [](const char* id, const std::string& needle) {
        const std::uint16_t index = content().petalIndex(id);
        if (index == kInvalidIndex) return false;
        for (const auto& line : ui::petalTooltip(index, Rarity::Rare, SkillSet{}, 1.0, 100.0)) {
            if (line.text.find(needle) != std::string::npos) return true;
        }
        return false;
    };
    CHECK(shows("glitch_lightning", "Targets: All within"));
    CHECK(shows("glitch_lightning", " ~ "));
    CHECK(shows("bomb", "per blast"));
    CHECK(shows("bomb", "Blast Radius: "));
    CHECK(shows("battery", "Charges: 3"));
    CHECK(shows("capacitor", "max per discharge"));
    CHECK(shows("stick", "Pets: 2x"));
    CHECK(shows("stick", "Pet Damage: "));
    CHECK(shows("rainbow", "Shots: "));
    CHECK(shows("blood_stinger", "Self Damage: "));
    CHECK(shows("divider", "Divides: "));
    // Gas's poison used to have no duration, so it never landed (applyPoison
    // turns a zero duration away) and its card showed nothing.
    CHECK(shows("gas", "Toxo elemental damage over time: "));
    CHECK(shows("gas", "Shots: 10"));
    // The triangle's description is its own numbers at the card's tier: a rare
    // one deals 63 damage, and each additional Triangle adds 80%.
    const std::uint16_t triangle = content().petalIndex("triangle");
    CHECK(triangle != kInvalidIndex);
    if (triangle != kInvalidIndex) {
        bool said = false;
        for (const auto& line : ui::petalTooltip(triangle, Rarity::Rare, SkillSet{}, 1.0, 100.0)) {
            if (line.text.find("adds +50.4 damage to every Triangle") != std::string::npos) {
                said = true;
            }
        }
        CHECK(said);
    }
}

