// Achievements (shared/game/achievements.h): the table, the progress read off
// a record, and the claim end to end over loopback.

#include "test.h"

#include <set>
#include <string>

#include "server/achievements.h"
#include "server_harness.h"
#include "shared/game/config.h"
#include "shared/game/trials.h"
#include "test_data.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

int indexOf(const char* id) {
    const int index = achievementIndex(id);
    CHECK(index >= 0);
    return index;
}

const AchievementDef& def(const char* id) { return kAchievements[indexOf(id)]; }

} // namespace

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
        CHECK(achievementRewardStars(a) > 0);
    }
    // Harder pays more.
    for (int d = 1; d < kAchievementDifficultyCount; ++d) {
        CHECK(kAchievementDifficultyStars[static_cast<std::size_t>(d)] >
              kAchievementDifficultyStars[static_cast<std::size_t>(d - 1)]);
    }
    // Every difficulty and more than one rarity is in use.
    std::set<int> difficulties;
    std::set<int> rarities;
    for (const AchievementDef& a : kAchievements) {
        difficulties.insert(static_cast<int>(a.difficulty));
        rarities.insert(rarityIndex(a.rarity));
    }
    CHECK_EQ(static_cast<int>(difficulties.size()), kAchievementDifficultyCount);
    // The ladder runs Common through Apex, every rung of it.
    for (int r = rarityIndex(Rarity::Common); r <= rarityIndex(Rarity::Apex); ++r) {
        CHECK(rarities.count(r) == 1);
    }
    CHECK(rarities.count(rarityIndex(Rarity::Universal)) == 0);
    CHECK(rarities.count(rarityIndex(Rarity::Admin)) == 0);
    CHECK_EQ(achievementIndex("no_such_achievement"), -1);
}

TEST(the_panel_lists_achievements_by_rarity_then_difficulty) {
    const std::vector<int>& order = achievementDisplayOrder();
    CHECK_EQ(static_cast<int>(order.size()), kAchievementCount);
    CHECK_EQ(static_cast<int>(std::set<int>(order.begin(), order.end()).size()), kAchievementCount);
    for (std::size_t n = 1; n < order.size(); ++n) {
        const AchievementDef& before = kAchievements[order[n - 1]];
        const AchievementDef& after = kAchievements[order[n]];
        CHECK(rarityIndex(before.rarity) <= rarityIndex(after.rarity));
        if (before.rarity == after.rarity) CHECK(before.difficulty <= after.difficulty);
    }
    CHECK(kAchievements[order.front()].rarity == Rarity::Common);
    CHECK(kAchievements[order.back()].rarity == Rarity::Apex);
}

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

TEST(a_complete_achievement_is_claimed_once_and_pays_its_stars) {
    Harness h("achievement-claim", [](const std::string& path) {
        seedUser(path, "hunter", "password7");
        Database db;
        std::string error;
        db.load(path, error);
        const Account* account = db.findUser("hunter");
        if (account == nullptr) return;
        db.progress(account->id).recordKill("ladybug", Rarity::Common);
        db.markDirty();
        db.save();
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "hunter", "password7"));

    // Sign-in sends the progress unasked.
    CHECK(h.stepUntil({&client}, [&] {
        return client.achievements().size() == static_cast<std::size_t>(kAchievementCount);
    }));
    const int firstBlood = indexOf("first_blood");
    const int bees = indexOf("bee_100");
    CHECK(client.claimableAchievements() >= 1);
    CHECK_EQ(client.achievements()[static_cast<std::size_t>(firstBlood)].progress, 1.0);
    CHECK(!client.achievements()[static_cast<std::size_t>(firstBlood)].claimed);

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

    client.claimAchievement(firstBlood);
    CHECK(h.stepUntil({&client}, [&] {
        return client.achievements()[static_cast<std::size_t>(firstBlood)].claimed;
    }));
    const PlayerRecord* after = h.server.database().findProgress(session->userId);
    if (after == nullptr) { CHECK(false); return; }
    const double paid = achievementRewardStars(kAchievements[firstBlood]);
    CHECK_NEAR(after->stars, starsBefore + paid, 1e-6);
    CHECK(achievementClaimed(*after, kAchievements[firstBlood]));

    // A second claim, and a claim of one not yet done, pay nothing.
    client.claimAchievement(firstBlood);
    client.claimAchievement(bees);
    h.step(10, {&client});
    const PlayerRecord* last = h.server.database().findProgress(session->userId);
    if (last == nullptr) { CHECK(false); return; }
    CHECK_NEAR(last->stars, starsBefore + paid, 1e-6);
    CHECK(!achievementClaimed(*last, kAchievements[bees]));
    CHECK(!client.achievements()[static_cast<std::size_t>(bees)].claimed);
}

TEST(an_achievement_claimed_in_the_world_is_still_paid_after_the_next_tick) {
    // The flower holds the live stars and its record follows it every tick:
    // a reward paid only onto the record would be wiped by the next sync.
    Harness h("achievement-claim-in-world", [](const std::string& path) {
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
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    CHECK(h.stepUntil({&client}, [&] {
        return client.achievements().size() == static_cast<std::size_t>(kAchievementCount);
    }));

    Session* session = GameServerPeer::sessionOf(h.server, "walker");
    if (session == nullptr) { CHECK(false); return; }
    const PlayerRecord* before = h.server.database().findProgress(session->userId);
    if (before == nullptr) { CHECK(false); return; }
    const double starsBefore = before->stars;

    const int level10 = indexOf("level_10");
    client.claimAchievement(level10);
    CHECK(h.stepUntil({&client}, [&] {
        return client.achievements()[static_cast<std::size_t>(level10)].claimed;
    }));
    h.step(10, {&client});
    const PlayerRecord* record = h.server.database().findProgress(session->userId);
    if (record == nullptr) { CHECK(false); return; }
    CHECK_NEAR(record->stars, starsBefore + achievementRewardStars(kAchievements[level10]), 1e-6);
}
