// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/net_client.h"

#include <algorithm>
#include <utility>

#include "shared/core/text.h"

namespace flix {

namespace {

/// Account documents are filed by name, which the server matches whatever the
/// case -- so `/admin db BOB` must still recognise the answer about "bob".
/// Compare the admin database keys.
/// Time O(bytes), space O(bytes).
bool sameAdminDbKey(net::AdminDbScope scope, const std::string& a, const std::string& b) {
    if (scope != net::AdminDbScope::Account) return a == b;
    return lowerCase(a) == lowerCase(b);
}

} // namespace

// Start the admin database.
// Time O(bytes), space O(1).
void NetClient::beginAdminDb(ByteWriter& w, net::AdminDbOp op) {
    beginMessage(w, net::ClientMessage::AdminDb);
    w.u8(static_cast<std::uint8_t>(op));
}

// Update the admin database list.
// Time O(bytes + accounts + frames), space O(bytes).
void NetClient::adminDbList(const std::string& search, std::uint32_t offset) {
    // A new query replaces the rows at once, so a list that took a moment to
    // answer never shows one query's rows under another's search box.
    if (offset == 0 || search != adminDb_.listSearch) {
        adminDb_.accounts.clear();
        adminDb_.listTotal = 0;
        offset = 0;
    }
    adminDb_.listSearch = search;
    adminDb_.listPending = true;
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::List);
    w.str(search);
    w.u32(offset);
    send(w);
}

// Update the admin database tables.
// Time O(bytes + frames), space O(bytes).
void NetClient::adminDbTables() {
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::Tables);
    send(w);
}

// Update the admin database open.
// Time O(items + steps * bytes + frames), space O(bytes).
void NetClient::adminDbOpen(net::AdminDbScope scope, const std::string& key) {
    adminDb_.documentOpen = true;
    adminDb_.scope = scope;
    adminDb_.key = key;
    adminDb_.flags = 0;
    adminDb_.loaded = false;
    adminDb_.root = net::AdminDbNode{};
    adminDb_.fetching.clear();
    adminDbFetch({});
}

// Update the admin database close.
// Time O(items), space O(1).
void NetClient::adminDbClose() {
    adminDb_.documentOpen = false;
    adminDb_.loaded = false;
    adminDb_.root = net::AdminDbNode{};
    adminDb_.fetching.clear();
}

// Update the admin database fetch.
// Time O(steps * bytes + frames), space O(bytes) (amortized).
void NetClient::adminDbFetch(const net::AdminDbPath& path) {
    if (!adminDb_.documentOpen) return;
    adminDb_.fetching.push_back(path);
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::Fetch);
    w.u8(static_cast<std::uint8_t>(adminDb_.scope));
    w.str(adminDb_.key);
    net::writeAdminDbPath(w, path);
    send(w);
}

// Update the admin database set.
// Time O(steps * bytes + frames), space O(bytes).
void NetClient::adminDbSet(const net::AdminDbPath& path, const std::string& json) {
    if (!adminDb_.documentOpen) return;
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::Set);
    w.u8(static_cast<std::uint8_t>(adminDb_.scope));
    w.str(adminDb_.key);
    net::writeAdminDbPath(w, path);
    w.str(json);
    send(w);
}

// Check the admin database patch.
// Time O(steps * bytes + frames), space O(bytes).
bool NetClient::adminDbPatch(const net::AdminDbPath& path, const std::string& baseJson,
                             const std::string& editedJson) {
    if (!adminDb_.documentOpen) return false;
    if (baseJson.size() > net::kAdminDbMaxText || editedJson.size() > net::kAdminDbMaxText) {
        return false;
    }
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::Patch);
    w.u8(static_cast<std::uint8_t>(adminDb_.scope));
    w.str(adminDb_.key);
    net::writeAdminDbPath(w, path);
    net::writeAdminDbText(w, baseJson);
    net::writeAdminDbText(w, editedJson);
    send(w);
    return true;
}

// Update the admin database remove.
// Time O(steps * bytes + frames), space O(bytes).
void NetClient::adminDbRemove(const net::AdminDbPath& path) {
    if (!adminDb_.documentOpen) return;
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::Remove);
    w.u8(static_cast<std::uint8_t>(adminDb_.scope));
    w.str(adminDb_.key);
    net::writeAdminDbPath(w, path);
    send(w);
}

// Update the admin database set password.
// Time O(bytes + frames), space O(bytes).
void NetClient::adminDbSetPassword(const std::string& username, const std::string& password) {
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::SetPassword);
    w.str(username);
    w.str(password);
    send(w);
}

// Update the admin database sign out.
// Time O(bytes + frames), space O(bytes).
void NetClient::adminDbSignOut(const std::string& username) {
    ByteWriter w;
    beginAdminDb(w, net::AdminDbOp::SignOut);
    w.str(username);
    send(w);
}

// Handle the admin database message.
// Time O(n^2 + T), space O(n + S) (amortized).
void NetClient::handleAdminDb(ByteReader& reader) {
    AdminDbState& db = adminDb_;
    switch (static_cast<net::AdminDbReply>(reader.u8())) {
        case net::AdminDbReply::Open: {
            const std::string username = reader.str();
            if (!reader.ok()) return;
            db.openRequested = true;
            db.openUsername = username;
            return;
        }
        case net::AdminDbReply::Accounts: {
            const std::string search = reader.str();
            const std::uint32_t offset = reader.u32();
            const std::uint32_t total = reader.u32();
            std::string error = reader.str();
            const std::uint16_t count = reader.u16();
            std::vector<AdminDbAccountRow> rows;
            rows.reserve(count);
            for (std::uint16_t i = 0; i < count; ++i) {
                AdminDbAccountRow row;
                row.username = reader.str();
                row.level = reader.u16();
                row.flags = reader.u8();
                row.note = reader.str();
                rows.push_back(std::move(row));
            }
            if (!reader.ok()) return;
            // An answer to a query the box no longer holds is dropped: typing
            // fires a query per pause, and they need not come back in order.
            if (search != db.listSearch) return;
            if (offset == 0)
                db.accounts.clear();
            else if (offset != db.accounts.size())
                return;
            db.accounts.insert(db.accounts.end(), std::make_move_iterator(rows.begin()),
                               std::make_move_iterator(rows.end()));
            db.listTotal = total;
            db.listError = std::move(error);
            db.listPending = false;
            return;
        }
        case net::AdminDbReply::Tables: {
            const std::uint16_t count = reader.u16();
            std::vector<AdminDbTableRow> tables;
            tables.reserve(count);
            for (std::uint16_t i = 0; i < count; ++i) {
                AdminDbTableRow row;
                row.name = reader.str();
                row.isArray = reader.boolean();
                row.entries = reader.u32();
                tables.push_back(std::move(row));
            }
            if (!reader.ok()) return;
            db.tables = std::move(tables);
            return;
        }
        case net::AdminDbReply::Node: {
            const auto scope = static_cast<net::AdminDbScope>(reader.u8());
            const std::string key = reader.str();
            const net::AdminDbPath path = net::readAdminDbPath(reader);
            const std::uint8_t flags = reader.u8();
            net::AdminDbNode node;
            if (!net::readAdminDbNode(reader, node) || !reader.ok()) return;
            if (!db.documentOpen || scope != db.scope || !sameAdminDbKey(scope, key, db.key)) {
                return;
            }
            db.fetching.erase(std::remove(db.fetching.begin(), db.fetching.end(), path),
                              db.fetching.end());
            if (path.empty()) {
                db.root = std::move(node);
                db.loaded = true;
                // The server's spelling, so later requests and the heading use
                // the name the account was registered with.
                db.key = key;
                db.flags = flags;
            } else if (net::AdminDbNode* target = db.root.find(path)) {
                *target = std::move(node);
            }
            ++db.nodeSeq;
            return;
        }
        case net::AdminDbReply::Result: {
            const bool ok = reader.boolean();
            const auto scope = static_cast<net::AdminDbScope>(reader.u8());
            const std::string key = reader.str();
            const bool gone = reader.boolean();
            const std::string message = reader.str();
            if (!reader.ok()) return;
            db.resultOk = ok;
            db.resultMessage = message;
            ++db.resultSeq;
            // A refused fetch is the only answer a pending row will ever get.
            if (!ok) db.fetching.clear();
            if (gone) {
                ++db.goneSeq;
                if (db.documentOpen && scope == db.scope && sameAdminDbKey(scope, key, db.key)) {
                    adminDbClose();
                }
            }
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// The admin dashboard
// ---------------------------------------------------------------------------

// Start the admin dashboard.
// Time O(bytes), space O(1).
void NetClient::beginAdminDashboard(ByteWriter& w, net::AdminDashboardOp op) {
    beginMessage(w, net::ClientMessage::AdminDashboard);
    w.u8(static_cast<std::uint8_t>(op));
}

// Reset the admin dashboard.
// Time O(1), space O(1).
void NetClient::resetAdminDashboard() {
    const std::uint32_t generation = adminDashboard_.generation + 1;
    adminDashboard_ = AdminDashboardState{};
    adminDashboard_.generation = generation;
}

// Update the admin dashboard players.
// Time O(bytes + players + frames), space O(bytes).
void NetClient::adminDashboardPlayers(const std::string& search, std::uint32_t offset) {
    // A new query replaces the rows at once, as the database editor's list
    // does, so a slow answer never shows one query's rows under another's box.
    AdminDashboardState& d = adminDashboard_;
    if (offset == 0 || search != d.playersSearch) {
        d.players.clear();
        d.playersTotal = 0;
        offset = 0;
    }
    d.playersSearch = search;
    d.playersPending = true;
    d.playersRefused = false;
    ByteWriter w;
    beginAdminDashboard(w, net::AdminDashboardOp::Players);
    w.str(search);
    w.u32(offset);
    send(w);
}

// Update the admin dashboard inventory.
// Time O(stacks + bytes + frames), space O(bytes).
void NetClient::adminDashboardInventory(net::ConnectionId player, const std::string& username,
                                        std::uint32_t offset) {
    AdminDashboardState& d = adminDashboard_;
    if (offset == 0 || player != d.bagOf) {
        d.bag.clear();
        d.bagTotal = 0;
        d.bagUsername.clear();
        offset = 0;
    }
    d.bagOf = player;
    d.bagGone = false;
    d.bagPending = true;
    d.bagRefused = false;
    ByteWriter w;
    beginAdminDashboard(w, net::AdminDashboardOp::Inventory);
    w.u32(player);
    w.str(username);
    w.u32(offset);
    send(w);
}

// Update the admin control.
// Time O(bytes + frames), space O(bytes).
void NetClient::adminControl(net::ConnectionId player, const std::string& username) {
    ByteWriter w;
    beginAdminDashboard(w, net::AdminDashboardOp::Control);
    w.u32(player);
    w.str(username);
    send(w);
}

// Update the admin release.
// Time O(bytes + frames), space O(bytes).
void NetClient::adminRelease() {
    ByteWriter w;
    beginAdminDashboard(w, net::AdminDashboardOp::Release);
    send(w);
}

// Handle the admin dashboard message.
// Time O(stacks + players + rows * bytes), space O(bytes) (amortized).
void NetClient::handleAdminDashboard(ByteReader& reader) {
    AdminDashboardState& d = adminDashboard_;
    switch (static_cast<net::AdminDashboardReply>(reader.u8())) {
        case net::AdminDashboardReply::Players: {
            const std::string search = reader.str();
            const std::uint32_t offset = reader.u32();
            const std::uint32_t total = reader.u32();
            const std::uint16_t count = reader.u16();
            std::vector<net::AdminDashboardPlayer> rows(count);
            for (net::AdminDashboardPlayer& row : rows) {
                if (!net::readAdminDashboardPlayer(reader, row)) return;
            }
            if (!reader.ok()) return;
            // An answer to a query the box no longer holds is dropped: typing
            // fires a query per pause, and they need not come back in order.
            if (search != d.playersSearch) return;
            if (offset == 0)
                d.players.clear();
            else if (offset != d.players.size())
                return;
            d.players.insert(d.players.end(), std::make_move_iterator(rows.begin()),
                             std::make_move_iterator(rows.end()));
            d.playersTotal = total;
            d.playersPending = false;
            return;
        }
        case net::AdminDashboardReply::Inventory: {
            const net::ConnectionId player = reader.u32();
            const std::string username = reader.str();
            const std::uint32_t offset = reader.u32();
            const std::uint32_t total = reader.u32();
            const std::uint16_t count = reader.u16();
            std::vector<net::AdminDashboardStack> stacks(count);
            for (net::AdminDashboardStack& stack : stacks) {
                if (!net::readAdminDashboardStack(reader, stack)) return;
            }
            if (!reader.ok()) return;
            // Only the bag the panel is looking at: a click on another row
            // while a page was on its way changed what it is looking at.
            if (player != d.bagOf) return;
            d.bagPending = false;
            if (username.empty()) {
                d.bagGone = true;
                d.bag.clear();
                d.bagTotal = 0;
                return;
            }
            if (offset == 0)
                d.bag.clear();
            else if (offset != d.bag.size())
                return;
            d.bag.insert(d.bag.end(), stacks.begin(), stacks.end());
            d.bagUsername = username;
            d.bagTotal = total;
            return;
        }
        case net::AdminDashboardReply::Control: {
            AdminDashboardState::Control control;
            control.active = reader.boolean();
            control.connection = reader.u32();
            control.username = reader.str();
            if (!reader.ok()) return;
            d.control = std::move(control);
            return;
        }
        case net::AdminDashboardReply::Result: {
            const bool ok = reader.boolean();
            const std::string message = reader.str();
            if (!reader.ok()) return;
            d.resultOk = ok;
            d.resultMessage = message;
            ++d.resultSeq;
            return;
        }
        case net::AdminDashboardReply::Refused: {
            const auto op = static_cast<net::AdminDashboardOp>(reader.u8());
            const std::string message = reader.str();
            if (!reader.ok()) return;
            // No answer is coming for that request, so nothing may go on
            // waiting for one: a page left "pending" would also keep its Load
            // more row from ever asking again.
            if (op == net::AdminDashboardOp::Players) {
                d.playersPending = false;
                d.playersRefused = true;
            } else if (op == net::AdminDashboardOp::Inventory) {
                d.bagPending = false;
                d.bagRefused = true;
            }
            // And said where the panel says how a request went -- the status
            // line, which is also what lets go of a Control it is waiting on.
            d.resultOk = false;
            d.resultMessage = message;
            ++d.resultSeq;
            return;
        }
    }
}

// Request the admin tools.
// Time O(bytes + nodes * log fields + frames), space O(bytes + depth).
void NetClient::requestAdminTools(const Json& request) {
    ByteWriter message;
    beginMessage(message, net::ClientMessage::AdminTools);
    message.str(request.dump());
    send(message);
}

// Poll the remaining seconds.
// Time O(1), space O(1).
double NetClient::pollRemainingSeconds() const {
    return std::max(0.0, (pollDeadlineMillis_ - renderClockMillis()) / 1000.0);
}

} // namespace flix
