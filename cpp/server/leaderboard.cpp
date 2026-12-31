// The leaderboard: every account ranked by XP.
//
// And the weekly board beside it: this week's top Apex killers and damage
// dealers, a week being Friday 12:00 AM to Friday 12:00 AM US Central
// (shared/game/weekly_board.h). No rewards; it is a race, reset weekly.
//
// The week's figures are kept on each account's own row, under
// `extra.weeklyBoard` = { week, apexKills, damage }, where `week` is the
// week's start. A row whose `week` is not this one counts as zero, so the
// reset costs nothing: nobody's row has to be touched at midnight. Damage
// lands thousands of times a second, so it is summed in memory and written
// onto the rows every few seconds; kills are written as they happen.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "server/game_server_internal.h"
#include "shared/game/config.h"
#include "shared/game/weekly_board.h"

namespace flix {

namespace {

constexpr const char* kWeeklyBoardKey = "weeklyBoard";
constexpr double kWeeklyFlushMillis = 5000.0;

/// This week's part of a row: apex kills and damage, zero for a row last
/// written in another week.
struct WeeklyFigures {
    double apexKills = 0;
    double damage = 0;
};

// Read a row's figures for the week starting at `week`.
// Time O(log fields), space O(1).
WeeklyFigures weeklyFigures(const PlayerRecord& record, std::int64_t week) {
    const Json& entry = record.extra[kWeeklyBoardKey];
    if (!entry.isObject()) return {};
    if (static_cast<std::int64_t>(entry["week"].asDouble(0)) != week) return {};
    WeeklyFigures figures;
    figures.apexKills = std::max(0.0, entry["apexKills"].asDouble(0));
    figures.damage = std::max(0.0, entry["damage"].asDouble(0));
    return figures;
}

// Add to a row's figures for the week starting at `week`, starting it over
// when the row's last week was another.
// Time O(log fields), space O(1).
void addWeekly(PlayerRecord& record, std::int64_t week, double apexKills, double damage) {
    const WeeklyFigures was = weeklyFigures(record, week);
    Json& entry = record.extra[kWeeklyBoardKey];
    entry = Json::object();
    entry["week"] = static_cast<double>(week);
    entry["apexKills"] = was.apexKills + apexKills;
    entry["damage"] = was.damage + damage;
}

} // namespace

// Count one hit toward its dealer's week, if it is one the board counts.
// Time O(T), space O(1) (amortized) (including creditedSession()).
void GameServer::creditWeeklyDamage(Entity victim, Entity credited, double applied) {
    if (!(applied > 0.0) || !std::isfinite(applied)) return;
    // A wild mob: not a pet, not an NPC, not a target dummy.
    if (world_.has<Pet>(victim)) return;
    const MobType* type = world_.tryGet<MobType>(victim);
    if (type == nullptr || type->configIndex >= content().mobCount()) return;
    const MobConfig& mob = content().mob(type->configIndex);
    if (mob.npc.present || mob.id == "target_dummy") return;
    const Session* session = creditedSession(credited);
    if (session == nullptr || session->userId.empty()) return;
    // Custom's and an event kit's play is their own record's, not the account's.
    if (session->customRun || session->eventKit) return;
    weeklyDamagePending_[session->userId] += applied;
}

// Count one Apex kill toward the account's week.
// Time O(log fields), space O(1).
void GameServer::creditWeeklyApexKill(PlayerRecord& record) {
    addWeekly(record, weeklyBoardWeekStart(database_.nowMillis()), 1.0, 0.0);
    database_.markDirty();
}

// Write the buffered damage onto the rows.
// Time O(pending * log records), space O(1).
void GameServer::flushWeeklyBoard(double nowMillis) {
    if (nowMillis < nextWeeklyFlushMillis_ && nextWeeklyFlushMillis_ - nowMillis <= kWeeklyFlushMillis)
        return;
    nextWeeklyFlushMillis_ = nowMillis + kWeeklyFlushMillis;
    if (weeklyDamagePending_.empty()) return;
    const std::int64_t week = weeklyBoardWeekStart(database_.nowMillis());
    for (const auto& [userId, damage] : weeklyDamagePending_) {
        addWeekly(database_.progress(userId), week, 0.0, damage);
    }
    weeklyDamagePending_.clear();
    database_.markDirty();
}

// Handle the request for the weekly board.
// Time O(accounts * log fields), space O(accounts + bytes) (amortized).
void GameServer::handleWeeklyBoard(const Session& session, net::Connection& connection,
                                   ByteReader& reader) {
    (void)session;
    const bool includeAdmins = reader.boolean();
    if (!reader.ok()) return;
    // What is still in memory, so the board is never a flush behind.
    flushWeeklyBoard(clockMillis_ + 2 * kWeeklyFlushMillis);

    const std::int64_t now = database_.nowMillis();
    const std::int64_t week = weeklyBoardWeekStart(now);
    struct Row {
        const std::string* name;
        double value;
    };
    std::vector<Row> kills;
    std::vector<Row> damage;
    const Database& accounts = database_;
    for (const std::string& username : accounts.usernames()) {
        const Account* account = accounts.findUser(username);
        if (account == nullptr) continue;
        // Staff are off the board unless the asker ticked "Show Admins on
        // Leaderboard", as on the all-time one.
        if (account->admin && !includeAdmins) continue;
        const PlayerRecord* record = accounts.findProgress(account->id);
        if (record == nullptr) continue;
        const WeeklyFigures figures = weeklyFigures(*record, week);
        if (figures.apexKills > 0.0) kills.push_back({&account->username, figures.apexKills});
        if (figures.damage > 0.0) damage.push_back({&account->username, figures.damage});
    }

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::WeeklyBoard));
    w.f64(static_cast<double>(std::max<std::int64_t>(0, weeklyBoardNextReset(now) - now)));
    // Write one list, best first.
    // Callback time O(rows log rows + bytes), space O(1).
    const auto list = [&](std::vector<Row>& rows) {
        const std::size_t shown = std::min<std::size_t>(kWeeklyBoardRows, rows.size());
        // Compare rows by value, then by name for a stable order.
        // Callback time O(bytes), space O(1).
        std::partial_sort(rows.begin(), rows.begin() + static_cast<long>(shown), rows.end(),
                          [](const Row& a, const Row& b) {
                              return a.value != b.value ? a.value > b.value : *a.name < *b.name;
                          });
        w.u8(static_cast<std::uint8_t>(shown));
        for (std::size_t i = 0; i < shown; ++i) {
            w.str(*rows[i].name);
            w.f64(rows[i].value);
        }
    };
    list(kills);
    list(damage);
    connection.send(w);
}

// Handle the request for the leaderboard.
// Time O(n^2), space O(rows + accounts + bytes) (amortized).
void GameServer::handleLeaderboard(const Session& session, net::Connection& connection,
                                   ByteReader& reader) {
    const bool includeAdmins = reader.boolean();
    if (!reader.ok()) return;
    // Ranked over ACCOUNTS, not over the players currently online: the board is
    // a record of progress, and a top player who logged off has not lost it.
    struct Row {
        const std::string* name;
        double totalXp;
    };
    std::vector<Row> rows;
    rows.reserve(database_.userCount());
    // Every account, through the const lookup: the board only reads, and any
    // player may ask for it as often as they like. The mutable lookup drops
    // each row's cached text, so one request used to have the next save
    // re-serialise the whole users table on the tick thread (Database::Table).
    const Database& accounts = database_;
    for (const std::string& username : accounts.usernames()) {
        const Account* account = accounts.findUser(username);
        if (account == nullptr) continue;
        // Staff are off the board unless the asker ticked "Show Admins on
        // Leaderboard". The browser's getLeaderboard(limit, includeAdmins)
        // honours that for any caller, not only an admin: it reveals names
        // and XP, which the board shows for everyone else anyway.
        if (account->admin && !includeAdmins) continue;
        const PlayerRecord* record = accounts.findProgress(account->id);
        rows.push_back({&account->username, record ? record->totalXp : 0.0});
    }

    // The browser client asks for limit=50 and the panel scrolls all fifty;
    // still one byte on the wire, so the count below stays a u8.
    constexpr std::size_t kRows = 50;
    const std::size_t shown = std::min(kRows, rows.size());
    std::partial_sort(rows.begin(), rows.begin() + static_cast<long>(shown), rows.end(),
                      // Rank players by total XP.
                      // Callback time O(1), space O(1).
                      [](const Row& a, const Row& b) { return a.totalXp > b.totalXp; });

    // The count beside the title is over every account, not over the 50 rows
    // sent. The active-today figure rides along only for an admin, which is
    // how the browser's payload leaves the field out for everyone else -- and 0
    // is the same answer as "absent" to the panel, since the asker is always
    // active today themselves.
    const std::int64_t dayAgo = database_.nowMillis() - 24 * 60 * 60 * 1000;
    std::uint32_t activeToday = 0;
    if (session.admin) {
        for (const std::string& username : accounts.usernames()) {
            const Account* account = accounts.findUser(username);
            if (account && account->lastActiveAtMillis >= dayAgo) ++activeToday;
        }
    }

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Leaderboard));
    w.u8(static_cast<std::uint8_t>(shown));
    w.u32(static_cast<std::uint32_t>(database_.userCount()));
    w.u32(activeToday);
    for (std::size_t i = 0; i < shown; ++i) {
        w.str(*rows[i].name);
        w.u16(static_cast<std::uint16_t>(levelFromTotalXp(rows[i].totalXp).level));
        w.f64(rows[i].totalXp);
    }
    connection.send(w);
}

} // namespace flix
