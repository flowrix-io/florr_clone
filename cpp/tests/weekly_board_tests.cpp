// The weekly leaderboard: its week, and the board end to end over loopback.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <chrono>
#include <string>

#include "server_harness.h"
#include "shared/game/weekly_board.h"
#include "test_data.h"

using namespace flix;
using namespace flix::testsupport;

// A week starts at Friday 12:00 AM US Central, daylight saving or not, and
// that midnight itself is the new week's.
static_assert(weeklyBoardWeekStart(1798653600000LL) == 1798178400000LL,
              "Wed 2026-12-30 noon CST is in the week of Fri 2026-12-25");
static_assert(weeklyBoardNextReset(1798653600000LL) == 1798783200000LL,
              "and that week resets Fri 2027-01-01 12:00 AM CST");
static_assert(weeklyBoardWeekStart(1815713940000LL) == 1815109200000LL,
              "Thu 2027-07-15 11:59 PM CDT is in the week of Fri 2027-07-09");
static_assert(weeklyBoardWeekStart(1815714000000LL) == 1815714000000LL,
              "Fri 2027-07-16 12:00 AM CDT starts its own week");

namespace {

/// Put `apexKills` and `damage` on an account's week starting at `week`.
/// Time O(bytes * log records), space O(bytes) (including the database round trip).
void seedWeek(const std::string& path, const std::string& username, std::int64_t week,
              double apexKills, double damage) {
    Database db;
    std::string error;
    db.load(path, error);
    const Account* account = db.findUser(username);
    if (account == nullptr) return;
    Json entry = Json::object();
    entry["week"] = static_cast<double>(week);
    entry["apexKills"] = apexKills;
    entry["damage"] = damage;
    db.progress(account->id).extra["weeklyBoard"] = entry;
    db.markDirty();
    db.save();
}

} // namespace

// Check that the weekly board ranks this week only, and leaves staff off.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_weekly_board_ranks_this_week_only_and_leaves_staff_off) {
    const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    const std::int64_t week = weeklyBoardWeekStart(now);
    // Seed the accounts and their weeks.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("weekly-board", [&](const std::string& path) {
        seedUser(path, "asker", "password7");
        seedUser(path, "ann", "password7");
        seedUser(path, "bob", "password7");
        seedUser(path, "old", "password7");
        seedUser(path, "staff", "password7", true);
        seedWeek(path, "ann", week, 5, 900);
        seedWeek(path, "bob", week, 9, 100);
        // Last week's figures are this week's zero.
        seedWeek(path, "old", week - 7LL * 86400000LL, 500, 99999);
        seedWeek(path, "staff", week, 1000, 99999);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient asker;
    CHECK(loginAs(h, asker, "asker", "password7"));
    asker.requestWeeklyBoard(false);
    // Check whether the board arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker}, [&] { return asker.weeklyBoard().received; }));
    const WeeklyBoardState& board = asker.weeklyBoard();
    CHECK_EQ(board.apexKills.size(), std::size_t(2));
    CHECK_EQ(board.damage.size(), std::size_t(2));
    if (board.apexKills.size() == 2 && board.damage.size() == 2) {
        CHECK(board.apexKills[0].name == "bob" && board.apexKills[0].value == 9.0);
        CHECK(board.apexKills[1].name == "ann" && board.apexKills[1].value == 5.0);
        CHECK(board.damage[0].name == "ann" && board.damage[0].value == 900.0);
        CHECK(board.damage[1].name == "bob");
    }
    // Under a week to go, and never nothing.
    CHECK(board.resetInMillis > 0.0 && board.resetInMillis <= 7.0 * 86400000.0);
}
