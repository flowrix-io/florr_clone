// Achievements (shared/game/achievements.h): the table, the progress read off
// a record, and the claim end to end over loopback -- which pays a name style
// (shared/game/name_styles.h), worn on the nameplate.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <set>
#include <string>

#include "server/achievements.h"
#include "server_harness.h"
#include "shared/game/config.h"
#include "shared/game/name_styles.h"
#include "shared/game/trials.h"
#include "test_data.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

// Find the matching index.
// Time O(iterations), space O(1).
int indexOf(const char* id) {
    const int index = achievementIndex(id);
    CHECK(index >= 0);
    return index;
}

// Get the def.
// Time O(iterations), space O(1).
const AchievementDef& def(const char* id) { return kAchievements[indexOf(id)]; }

} // namespace

// Check that every achievement has a unique ID a target and a real mob.
// Time O(n log n + T), space O(bytes + S).
TEST(every_achievement_has_a_unique_id_a_target_and_a_real_mob) {
    std::set<std::string> ids;
    for (const AchievementDef& a : kAchievements) {
        CHECK(ids.insert(a.id).second);
        CHECK(a.target > 0);
        CHECK(std::string(a.name).size() > 0);
        CHECK(std::string(a.description).size() > 0);
        CHECK(static_cast<int>(a.difficulty) < kAchievementDifficultyCount);
        CHECK(rarityIndex(a.rarity) < kRarityCount);
        if (a.goal == AchievementGoal::MobKills) {
            CHECK(shippedContent().mobIndex(a.mob) != kInvalidIndex);
        }
        if (a.goal == AchievementGoal::TrialFloors) CHECK(a.target <= kTrialFloorCount);
    }
    // Every difficulty and more than one rarity is in use.
    std::set<int> difficulties;
    std::set<int> rarities;
    std::set<int> secretRarities;
    for (const AchievementDef& a : kAchievements) {
        difficulties.insert(static_cast<int>(a.difficulty));
        (a.secret ? secretRarities : rarities).insert(rarityIndex(a.rarity));
    }
    CHECK_EQ(static_cast<int>(difficulties.size()), kAchievementDifficultyCount);
    // The ladder runs Common through Apex, every rung of it.
    for (int r = rarityIndex(Rarity::Common); r <= rarityIndex(Rarity::Apex); ++r) {
        CHECK(rarities.count(r) == 1);
    }
    // Universal is only ever secret, and every Impossible row is too.
    CHECK(rarities.count(rarityIndex(Rarity::Universal)) == 0);
    CHECK(secretRarities.count(rarityIndex(Rarity::Universal)) == 1);
    for (const AchievementDef& a : kAchievements) {
        if (a.impossible) CHECK(a.secret);
    }
    CHECK(rarities.count(rarityIndex(Rarity::Admin)) == 0);
    CHECK_EQ(achievementIndex("no_such_achievement"), -1);
}

// Check that the panel lists achievements by rarity then difficulty.
// Time O(items log items), space O(items).
TEST(the_panel_lists_achievements_by_rarity_then_difficulty) {
    const std::vector<int>& order = achievementDisplayOrder();
    CHECK_EQ(static_cast<int>(order.size()), kAchievementCount);
    CHECK_EQ(static_cast<int>(std::set<int>(order.begin(), order.end()).size()), kAchievementCount);
    for (std::size_t n = 1; n < order.size(); ++n) {
        const AchievementDef& before = kAchievements[order[n - 1]];
        const AchievementDef& after = kAchievements[order[n]];
        CHECK(achievementTierRank(before) <= achievementTierRank(after));
        if (achievementTierRank(before) == achievementTierRank(after))
            CHECK(before.difficulty <= after.difficulty);
    }
    CHECK(kAchievements[order.front()].rarity == Rarity::Common);
    CHECK(kAchievements[order.back()].impossible);
}

// The AFK goals count off the record; the join-date goals open on Jan 1 of
// the year after theirs and read the account's join date.
TEST(afk_and_join_date_achievements) {
    PlayerRecord record;
    for (int i = 0; i < 24; ++i) recordAfkDespawn(record);
    CHECK(!achievementComplete(def("afk_25"), achievementStats(record)));
    recordAfkDespawn(record);
    CHECK(achievementComplete(def("afk_25"), achievementStats(record)));
    CHECK(!achievementComplete(def("afk_close_call"), achievementStats(record)));
    recordAfkCloseCall(record);
    CHECK(achievementComplete(def("afk_close_call"), achievementStats(record)));

    constexpr std::int64_t kDay = 86400000LL;
    constexpr std::int64_t k2027 = 20819 * kDay; // 2027-01-01T00:00Z
    AchievementContext context;
    context.nowMillis = k2027 - 1;
    context.createdAtMillis = 0;
    // Not open yet on the last moment of 2026.
    CHECK(!achievementComplete(def("og"), achievementStats(record, context)));
    CHECK(!achievementComplete(def("joined_2026"), achievementStats(record, context)));
    context.nowMillis = k2027;
    CHECK(achievementComplete(def("og"), achievementStats(record, context)));
    CHECK(achievementComplete(def("joined_2026"), achievementStats(record, context)));
    // Joined in 2026: no OG, but 2026.
    context.createdAtMillis = k2027 - 30 * kDay;
    CHECK(!achievementComplete(def("og"), achievementStats(record, context)));
    CHECK(achievementComplete(def("joined_2026"), achievementStats(record, context)));
    // Joined in 2027: neither.
    context.createdAtMillis = k2027 + kDay;
    CHECK(!achievementComplete(def("joined_2026"), achievementStats(record, context)));
    // An account that was not looked up completes neither.
    context.createdAtMillis = -1;
    CHECK(!achievementComplete(def("og"), achievementStats(record, context)));
    CHECK(!achievementComplete(def("joined_2026"), achievementStats(record, context)));
}

// Check that the appended achievements read off the record.
// Time O(T), space O(S) (including achievementComplete() and def()).
TEST(the_appended_achievements_read_off_the_record) {
    PlayerRecord record;
    CHECK(!achievementComplete(def("craft_ultra"), achievementStats(record)));
    recordCraft(record, Rarity::Mythic);
    CHECK(!achievementComplete(def("craft_ultra"), achievementStats(record)));
    recordCraft(record, Rarity::Super);
    CHECK(achievementComplete(def("craft_ultra"), achievementStats(record)));
    // A lower craft afterwards does not lower the best.
    recordCraft(record, Rarity::Common);
    CHECK(achievementComplete(def("craft_ultra"), achievementStats(record)));

    record.addItem(Rarity::Apex, "petal_rose", 3);
    CHECK_EQ(achievementProgress(def("apex_hoard"), achievementStats(record)), 3.0);
    record.addItem(Rarity::Universal, "petal_basic", 2);
    // Universal counts as Apex or better.
    CHECK(achievementComplete(def("apex_hoard"), achievementStats(record)));
    CHECK(achievementComplete(def("petal_universal"), achievementStats(record)));
    CHECK(def("petal_universal").secret);
    CHECK(def("apex_hoard").secret);
    CHECK(!def("species_50").secret);
}

TEST(infinite_exploration_achievements_unlock_at_each_zone_milestone) {
    PlayerRecord record;
    int zones = 0;
    for (const int target : {10, 100, 500, 1000, 5000}) {
        const auto& milestone = def(("infinite_" + std::to_string(target)).c_str());
        CHECK(!milestone.secret);
        CHECK_EQ(milestone.target, target);
        while (zones < target - 1) {
            recordInfiniteZone(record);
            ++zones;
        }
        CHECK_EQ(achievementProgress(milestone, achievementStats(record)), target - 1);
        recordInfiniteZone(record);
        ++zones;
        CHECK(achievementComplete(milestone, achievementStats(record)));
    }

    const auto saved = achievementStats(parsePlayerRecord(playerRecordJson(record)));
    CHECK_EQ(saved.infiniteZones, 5000);
    CHECK_EQ(achievementProgress(def("infinite_10"), saved), 10);
}

// Check that achievement progress is read off the record.
// Time O(log fields + T), space O(S) (amortized).
TEST(achievement_progress_is_read_off_the_record) {
    PlayerRecord record;
    CHECK_EQ(achievementProgress(def("first_blood"), achievementStats(record)), 0.0);

    record.recordKill("ladybug", Rarity::Common);
    record.recordKill("ladybug", Rarity::Legendary);
    record.recordKill("bee", Rarity::Mythic);
    record.totalXp = 0;
    record.addItem(Rarity::Epic, "petal_rose", 2);
    record.addItem(Rarity::Common, "petal_basic", 5);
    StoredItem worn;
    worn.petalType = "light";
    worn.rarity = Rarity::Legendary;
    record.loadout.push_back(worn);
    record.dailyStreak = 4;
    record.stars = 1500;
    record.equippedSkinId = "skin1";
    record.extra["trialGrounds"]["cleared"] = 0b1011;

    const AchievementStats stats = achievementStats(record);
    CHECK_EQ(stats.totalKills, 3.0);
    CHECK_EQ(stats.speciesKilled, 2);
    CHECK_EQ(stats.petalSpecies, 3);
    CHECK_EQ(stats.trialFloorsCleared, 3);

    CHECK_EQ(achievementProgress(def("first_blood"), stats), 1.0);
    CHECK(achievementComplete(def("first_blood"), stats));
    CHECK_EQ(achievementProgress(def("ladybug_100"), stats), 2.0);
    CHECK(!achievementComplete(def("ladybug_100"), stats));
    // Legendary and up: the legendary ladybug and the mythic bee.
    CHECK(achievementComplete(def("kill_legendary"), stats));
    CHECK(achievementComplete(def("kill_mythic"), stats));
    CHECK(!achievementComplete(def("kill_ultra"), stats));
    // The worn legendary counts, and so does the bag's epic.
    CHECK(achievementComplete(def("petal_epic"), stats));
    CHECK(achievementComplete(def("petal_legendary"), stats));
    CHECK(!achievementComplete(def("petal_mythic"), stats));
    CHECK(achievementComplete(def("streak_3"), stats));
    CHECK_EQ(achievementProgress(def("streak_7"), stats), 4.0);
    CHECK(achievementComplete(def("stars_1000"), stats));
    CHECK(achievementComplete(def("dress_up"), stats));
    CHECK(achievementComplete(def("trial_1"), stats));
    CHECK(!achievementComplete(def("trial_6"), stats));
    // Capped at the target, so a bar never runs past its end.
    CHECK_EQ(achievementProgress(def("stars_1000"), stats), 1000.0);
}

// Check that only known claims count toward the meta achievements.
// Time O(log fields + bytes + T), space O(bytes + S).
TEST(only_known_claims_count_toward_the_meta_achievements) {
    PlayerRecord record;
    record.extra[kAchievementsKey]["first_blood"] = 1.0;
    record.extra[kAchievementsKey]["level_10"] = 1.0;
    record.extra[kAchievementsKey]["retired_one"] = 1.0;
    const AchievementStats stats = achievementStats(record);
    CHECK_EQ(stats.claimed, 2);
    CHECK(achievementClaimed(record, def("first_blood")));
    CHECK(!achievementClaimed(record, def("bee_100")));
    CHECK_EQ(achievementProgress(def("half_done"), stats), 2.0);
}

// Check that every achievement pays its own name style.
// Time O(bytes), space O(bytes).
TEST(every_achievement_pays_its_own_name_style) {
    // The table's shape is checked at compile time; this is what it says.
    for (int i = 0; i < kAchievementCount; ++i) {
        CHECK_EQ(std::string(kNameStyles[i].achievement), std::string(kAchievements[i].id));
        CHECK(nameStyleOf(nameStyleByte(i)) == &kNameStyles[i]);
    }
    CHECK(nameStyleOf(kNoNameStyle) == nullptr);
    CHECK(nameStyleOf(static_cast<std::uint8_t>(kAchievementCount + 1)) == nullptr);
    CHECK_EQ(nameStyleByte(-1), kNoNameStyle);
    CHECK_EQ(nameStyleByte(kAchievementCount), kNoNameStyle);
}

// Check that a name style steps rather than eases.
// Time O(log items + iterations), space O(1).
TEST(a_name_style_steps_rather_than_eases) {
    // Animated colours land on a few steps a cycle, so the text atlas sees
    // the same coloured glyph again and bakes it.
    std::set<std::uint32_t> seen;
    const NameStyle& rainbow = kNameStyles[indexOf("kill_apex")];
    for (int frame = 0; frame < 600; ++frame) {
        seen.insert(nameStyleColor(rainbow, 0.0, frame / 60.0));
    }
    CHECK(static_cast<int>(seen.size()) <= kNameStyleSteps);
    CHECK(seen.size() > 1);
    // A flat style is its one colour everywhere, always.
    const NameStyle& flat = kNameStyles[indexOf("first_blood")];
    CHECK(nameStyleUniform(flat));
    CHECK_EQ(nameStyleColor(flat, 0.9, 12.3), flat.a);
    // Two colours run from one end of the name to the other.
    const NameStyle& duo = kNameStyles[indexOf("level_30")];
    CHECK_EQ(nameStyleColor(duo, 0.0, 0.0), duo.a);
    CHECK_EQ(nameStyleColor(duo, 1.0, 0.0), duo.b);
}

// Check that only a claimed style is worn.
// Time O(log fields + bytes + T), space O(bytes + S) (including wornNameStyle() and indexOf()).
TEST(only_a_claimed_style_is_worn) {
    PlayerRecord record;
    CHECK_EQ(wornNameStyle(record), kNoNameStyle);
    record.extra[kNameStyleKey] = std::string("first_blood");
    // Named, but never claimed: an edited row.
    CHECK_EQ(wornNameStyle(record), kNoNameStyle);
    record.extra[kAchievementsKey]["first_blood"] = 1.0;
    CHECK_EQ(wornNameStyle(record), nameStyleByte(indexOf("first_blood")));
    record.extra[kNameStyleKey] = std::string("retired_one");
    CHECK_EQ(wornNameStyle(record), kNoNameStyle);
}

// Check that a complete achievement is claimed once and unlocks its name style.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_complete_achievement_is_claimed_once_and_unlocks_its_name_style) {
    // Create the test account.
    // Callback time O(T), space O(S) (including seedUser() and load()).
    Harness h("achievement-claim", [](const std::string& path) {
        seedUser(path, "hunter", "password7");
        Database db;
        std::string error;
        db.load(path, error);
        const Account* account = db.findUser("hunter");
        if (account == nullptr) return;
        PlayerRecord& row = db.progress(account->id);
        row.recordKill("ladybug", Rarity::Common);
        row.totalXp = 1e7;  // well past level 10
        db.markDirty();
        db.save();
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "hunter", "password7"));

    // Sign-in sends the progress unasked.
    // Check whether the count matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        return client.achievements().size() == static_cast<std::size_t>(kAchievementCount);
    }));
    const int firstBlood = indexOf("first_blood");
    const int second = indexOf("level_10");
    const int bees = indexOf("bee_100");
    // Process one row.
    // Callback time O(1), space O(1).
    const auto row = [&](int i) { return client.achievements()[static_cast<std::size_t>(i)]; };
    CHECK(client.claimableAchievements() >= 2);
    CHECK_EQ(row(firstBlood).progress, 1.0);
    CHECK(!row(firstBlood).claimed);

    Session* session = GameServerPeer::sessionOf(h.server, "hunter");
    if (session == nullptr) { CHECK(false); return; }
    const PlayerRecord* before = h.server.database().findProgress(session->userId);
    if (before == nullptr) { CHECK(false); return; }
    const double starsBefore = before->stars;

    // Looking writes nothing to the row.
    const std::uint64_t version = h.server.database().progressVersion(session->userId);
    client.requestAchievements();
    h.step(5, {&client});
    CHECK_EQ(h.server.database().progressVersion(session->userId), version);

    // The first claim pays no stars, and its style goes straight on.
    client.claimAchievement(firstBlood);
    // Check the claimed reward.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return row(firstBlood).claimed; }));
    const PlayerRecord* after = h.server.database().findProgress(session->userId);
    if (after == nullptr) { CHECK(false); return; }
    CHECK_NEAR(after->stars, starsBefore, 1e-6);
    CHECK(achievementClaimed(*after, kAchievements[firstBlood]));
    CHECK_EQ(wornNameStyle(*after), nameStyleByte(firstBlood));
    CHECK(row(firstBlood).styleWorn);

    // A second claim unlocks its style but leaves the worn one on.
    client.claimAchievement(second);
    // Check the claimed reward.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return row(second).claimed; }));
    CHECK(row(firstBlood).styleWorn);
    CHECK(!row(second).styleWorn);

    // Claiming again, or claiming one not yet done, does nothing.
    client.claimAchievement(firstBlood);
    client.claimAchievement(bees);
    h.step(10, {&client});
    const PlayerRecord* last = h.server.database().findProgress(session->userId);
    if (last == nullptr) { CHECK(false); return; }
    CHECK_NEAR(last->stars, starsBefore, 1e-6);
    CHECK(!achievementClaimed(*last, kAchievements[bees]));
    CHECK(!row(bees).claimed);

    // A style not unlocked cannot be worn...
    client.setNameStyle(bees);
    h.step(10, {&client});
    CHECK(row(firstBlood).styleWorn);
    CHECK(!row(bees).styleWorn);
    // ...one that is can, and can come off again.
    client.setNameStyle(second);
    // Check the equipped achievement style.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return row(second).styleWorn; }));
    CHECK(!row(firstBlood).styleWorn);
    client.setNameStyle(-1);
    // Check the equipped achievement style.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !row(second).styleWorn; }));
    const PlayerRecord* bare = h.server.database().findProgress(session->userId);
    if (bare == nullptr) { CHECK(false); return; }
    CHECK_EQ(wornNameStyle(*bare), kNoNameStyle);
    CHECK(!bare->extra.contains(kNameStyleKey));
}

// Check that a worn name style shows on the flower and survives a respawn.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_worn_name_style_shows_on_the_flower_and_survives_a_respawn) {
    // Create the test account.
    // Callback time O(T), space O(S) (including seedUser() and load()).
    Harness h("achievement-style-in-world", [](const std::string& path) {
        seedUser(path, "walker", "password7");
        Database db;
        std::string error;
        db.load(path, error);
        const Account* account = db.findUser("walker");
        if (account == nullptr) return;
        db.progress(account->id).totalXp = 1e7;  // well past level 10
        db.markDirty();
        db.save();
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "walker", "password7"));
    client.joinGame(1920, 1080);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    // Check whether the count matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        return client.achievements().size() == static_cast<std::size_t>(kAchievementCount);
    }));

    Session* session = GameServerPeer::sessionOf(h.server, "walker");
    if (session == nullptr) { CHECK(false); return; }
    // Check whether the achievement is drawn.
    // Callback time O(1), space O(1) (expected).
    const auto drawn = [&]() -> std::uint8_t {
        const auto& entities = client.view().entities();
        const auto self = entities.find(client.view().self().netId);
        return self == entities.end() ? std::uint8_t{0xFF} : self->second.nameStyle;
    };
    CHECK_EQ(drawn(), kNoNameStyle);

    // Claimed in the world, the style is on the flower at once: on the body
    // the server holds and on the plate the client draws.
    const int level10 = indexOf("level_10");
    client.claimAchievement(level10);
    // Check whether the item was drawn.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return drawn() == nameStyleByte(level10); }));
    const PlayerVisuals* visuals = h.server.world().tryGet<PlayerVisuals>(session->entity);
    CHECK(visuals != nullptr && visuals->nameStyle == nameStyleByte(level10));

    // A new body -- here a split's second flower -- is built wearing it.
    CHECK(GameServerPeer::split(h.server, "walker"));
    CHECK(session->splitOther != NULL_ENTITY);
    if (session->splitOther != NULL_ENTITY) {
        const PlayerVisuals* twin = h.server.world().tryGet<PlayerVisuals>(session->splitOther);
        CHECK(twin != nullptr && twin->nameStyle == nameStyleByte(level10));
    }

    // Taken off, the plate goes plain again -- on both flowers.
    client.setNameStyle(-1);
    // Check whether the item was drawn.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return drawn() == kNoNameStyle; }));
    if (session->splitOther != NULL_ENTITY) {
        const PlayerVisuals* twin = h.server.world().tryGet<PlayerVisuals>(session->splitOther);
        CHECK(twin != nullptr && twin->nameStyle == kNoNameStyle);
    }
}
