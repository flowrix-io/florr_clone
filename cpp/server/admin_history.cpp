// The admin log's two ends in the server: writing a line for every `/admin`
// command, and the pages `/admin history` browses (server/admin_log.h).
//
// The menu's pages travel on the AdminTools channel, kind "admin_history",
// as the poll history's do: JSON both ways, so the log adds no message.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <cstdio>
#include <utility>

#include "server/game_server.h"
#include "server/text.h"

namespace flix {

namespace {

/// Rows in one page. The menu scrolls within a page and steps between them.
constexpr int kHistoryPage = 50;
/// A filter longer than this is cut: nothing it could match is longer.
constexpr std::size_t kMaxFilterBytes = 64;

// Check for a matching admin history.
// Time O(bytes), space O(bytes).
bool matches(const AdminLogEntry& entry, const std::string& filter) {
    if (filter.empty()) return true;
    return lowerCase(entry.username).find(filter) != std::string::npos ||
           lowerCase(entry.lentBy).find(filter) != std::string::npos ||
           lowerCase(entry.command).find(filter) != std::string::npos;
}

} // namespace

// Record the admin command.
// Time O(words * bytes + bytes^2 + entries), space O(bytes) (expected).
void GameServer::recordAdminCommand(const Session& session, const std::string& command) {
    // A shard runs what its gateway forwarded, and the gateway wrote it.
    if (config_.role == ServerConfig::Role::Shard) return;
    AdminLogEntry entry;
    entry.atMillis = database_.nowMillis();
    entry.tier = adminTier(session);
    entry.username = session.username;
    if (!session.admin) {
        const auto grant = tempAdmins_.find(session.connection);
        if (grant != tempAdmins_.end()) entry.lentBy = grant->second.grantedBy;
    }
    entry.command = adminCommandForLog(trimmed(command));
    const bool wasOpen = adminLog_.isOpen();
    if (!adminLog_.append(std::move(entry)) && wasOpen) {
        std::fprintf(stderr, "[admin] log: could not write to %s\n", adminLog_.path().c_str());
    }
}

// Send the admin history.
// Time O(n^2 + T), space O(bytes + nodes + S) (including matches() and sendAdminTools()).
void GameServer::sendAdminHistory(Session& session, net::Connection& connection, int offset,
                                  const std::string& rawFilter, bool open) {
    std::string filter = lowerCase(trimmed(rawFilter));
    if (filter.size() > kMaxFilterBytes) filter.resize(kMaxFilterBytes);

    const auto& entries = adminLog_.entries();
    int total = 0;
    for (const AdminLogEntry& entry : entries) {
        if (matches(entry, filter)) ++total;
    }
    // Past the end -- the filter narrowed under a later page -- is the last
    // page there is.
    if (offset < 0) offset = 0;
    if (offset >= total) offset = total == 0 ? 0 : ((total - 1) / kHistoryPage) * kHistoryPage;

    Json rows = Json::array();
    int seen = 0;
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        if (!matches(*it, filter)) continue;
        if (seen++ < offset) continue;
        Json row = Json::object();
        row["at"] = static_cast<double>(it->atMillis);
        row["user"] = it->username;
        row["tier"] = it->tier;
        row["lentBy"] = it->lentBy;
        row["command"] = it->command;
        rows.push(row);
        if (static_cast<int>(rows.size()) >= kHistoryPage) break;
    }

    Json data = Json::object();
    data["rows"] = rows;
    data["total"] = total;
    data["stored"] = static_cast<double>(entries.size());
    data["offset"] = offset;
    data["pageSize"] = kHistoryPage;
    data["filter"] = filter;
    data["open"] = open;
    data["saved"] = adminLog_.isOpen();
    sendAdminTools(session, connection, "admin_history", true, {}, data);
}

} // namespace flix
