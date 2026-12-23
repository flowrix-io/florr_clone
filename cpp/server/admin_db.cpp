// The admin database editor: the server half of the panel that `/admin db`
// opens.
//
// Who may use it is the DATABASE flag, `session.admin`, at a tier that may give
// petals (server/admin_tiers.h), since the editor writes any bag. The
// console's temporary grants are lent for one life (see grant_admin), and this
// panel reaches further than the console does -- it resets passwords and
// rewrites any record -- so a loan does not extend to it. Every op
// re-checks it; nothing is trusted from the panel being open. The flag is not
// enough on its own, either: `/admin db` asks for a key that only the server's
// machine can tell you (server/admin_db_key.h), and every op checks that THIS
// connection, signed in as THIS account, typed it.
//
// Two kinds of document can be edited:
//
//  * An ACCOUNT: its row in `users` and its record in `players`, side by side
//    as {"account": ..., "progress": ...}. An edit is applied to the row's JSON
//    and the row is then re-read through the database's own parse, so what is
//    left in memory is exactly what the next load would see. The identity
//    fields -- id, username, password -- are not editable: the first two key
//    the indices the whole database is looked up through, and a password is
//    set through its own action, which hashes it and revokes the sessions.
//    Nor are `admin`, `adminTier` and `owner`, for anyone, on any account:
//    who holds the keys to the server is a security decision, and one
//    compromised or careless admin session must not be able to mint more
//    admins, raise its own tier, or lock the others out from a panel. The
//    flag and the owner are set on the server's own machine, not from inside
//    the game, and a tier moves in game only through promote_admin and
//    demote_admin. Nor is an admin ban (`adminBanned...`): those commands and
//    ban_admin hold tiers and bans to the tier order, which the editor would
//    step round. Nor is the mute history (`muteHistory`), which is not even
//    shown: it is tier 1's to read, and a record anyone could rewrite would
//    say nothing. And an admin's password is not set here either
//    (Database::setPassword).
//
//  * One of the unmodelled top-level TABLES (codes, guilds, notifications,
//    customSkins, ...), edited as the raw JSON it already is. Every handler
//    that uses those reads the table live, so an edit takes effect at once.
//
// A player who is online is the awkward case, because the live body -- not the
// record -- is the authority for XP and stars between saves (see
// applyAccountToEntity). So an edit FLUSHES the body into the record first,
// edits the record, then pushes the record back onto the body and re-sends the
// profile: without the flush the next autosave would write the body's figure
// back over the edit, and without the push the edit would not show until the
// player respawned.
//
// The panel's text view saves a whole value at once -- the progress record
// filed under the account's id, say -- and it saves it as a PATCH: the text as
// it was opened and as the admin left it. Only what differs between those two
// is applied, and to the record as it stands after the flush, so a record
// typed over for a minute does not put back the petals its player picked up
// during that minute.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/admin_db.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <unordered_set>
#include <utility>

#include "server/account_search.h"
#include "server/game_server.h"
#include "server/text.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"

namespace flix {

// ---------------------------------------------------------------------------
// Path edits
// ---------------------------------------------------------------------------

namespace admin_db {

namespace {

/// An array step: a plain decimal, no sign and no leading zero, so "01" and
/// "1" cannot both name the same element.
/// Parse the index.
/// Time O(bytes), space O(1).
bool parseIndex(const std::string& step, std::size_t& out) {
    if (step.empty() || step.size() > 9) return false;
    if (step.size() > 1 && step[0] == '0') return false;
    for (const char c : step) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    out = static_cast<std::size_t>(std::stoul(step));
    return true;
}

/// The first `steps` steps of `path`, walked mutably. Never inserts: the
/// inserting operator[] is only reached for a key that is already there.
/// Follow the requested path through the database.
/// Time O(steps * keyBytes * log fields + T), space O(bytes + S) (including path decoding).
Json* walk(Json& root, const net::AdminDbPath& path, std::size_t steps, std::string& error) {
    Json* node = &root;
    for (std::size_t i = 0; i < steps; ++i) {
        const std::string& step = path[i];
        if (node->isObject() && node->contains(step)) {
            node = &(*node)[step];
        } else if (node->isArray()) {
            std::size_t index = 0;
            if (!parseIndex(step, index) || index >= node->size()) {
                error = "There is no element " + step + " in " +
                        describePath(net::AdminDbPath(path.begin(), path.begin() + i)) + ".";
                return nullptr;
            }
            node = &node->items()[index];
        } else {
            error = "\"" + describePath(net::AdminDbPath(path.begin(), path.begin() + i + 1)) +
                    "\" does not exist any more.";
            return nullptr;
        }
    }
    return node;
}

} // namespace

// Look up the node at the given position.
// Time O(items * log fields + items * bytes), space O(1).
const Json* nodeAt(const Json& root, const net::AdminDbPath& path) {
    const Json* node = &root;
    for (const std::string& step : path) {
        if (node->isObject()) {
            if (!node->contains(step)) return nullptr;
            node = &(*node)[step];
        } else if (node->isArray()) {
            std::size_t index = 0;
            if (!parseIndex(step, index) || index >= node->size()) return nullptr;
            node = &(*node)[index];
        } else {
            return nullptr;
        }
    }
    return node;
}

// Look up the set at the given position.
// Time O(steps * keyBytes * log fields + T), space O(bytes + S) (including row updates).
bool setAt(Json& root, const net::AdminDbPath& path, Json value, std::string& error) {
    if (path.empty()) {
        error = "Pick a field to change.";
        return false;
    }
    Json* parent = walk(root, path, path.size() - 1, error);
    if (parent == nullptr) return false;
    const std::string& last = path.back();
    if (parent->isObject()) {
        if (last.empty()) {
            error = "A field needs a name.";
            return false;
        }
        (*parent)[last] = std::move(value);
        return true;
    }
    if (parent->isArray()) {
        if (last == "-") {
            parent->push(std::move(value));
            return true;
        }
        std::size_t index = 0;
        if (!parseIndex(last, index) || index >= parent->size()) {
            error = "There is no element " + last + " to replace.";
            return false;
        }
        parent->items()[index] = std::move(value);
        return true;
    }
    error = "\"" + describePath(net::AdminDbPath(path.begin(), path.end() - 1)) +
            "\" holds a single value, not fields.";
    return false;
}

// Look up the remove at the given position.
// Time O(n + T), space O(bytes + S).
bool removeAt(Json& root, const net::AdminDbPath& path, std::string& error) {
    if (path.empty()) {
        error = "Pick a field to delete.";
        return false;
    }
    Json* parent = walk(root, path, path.size() - 1, error);
    if (parent == nullptr) return false;
    const std::string& last = path.back();
    if (parent->isObject() && parent->contains(last)) {
        parent->erase(last);
        return true;
    }
    std::size_t index = 0;
    if (parent->isArray() && parseIndex(last, index) && index < parent->size()) {
        parent->items().erase(parent->items().begin() + static_cast<std::ptrdiff_t>(index));
        return true;
    }
    error = "\"" + describePath(path) + "\" does not exist any more.";
    return false;
}

// Describe the path.
// Time O(items * bytes), space O(bytes).
std::string describePath(const net::AdminDbPath& path) {
    std::string out;
    for (const std::string& step : path) {
        if (!out.empty()) out += '.';
        out += step;
    }
    return out.empty() ? std::string("(root)") : out;
}

namespace {

// Append the changes to the output.
// Time O(nodes + bytes + T), space O(depth + bytes + S) (including nested values).
void diffInto(const Json& base, const Json& edited, net::AdminDbPath& path, std::vector<Change>& out) {
    if (base.isObject() && edited.isObject()) {
        for (const std::string& key : base.keys()) {
            path.push_back(key);
            if (!edited.contains(key))
                out.push_back({path, true, Json()});
            else
                diffInto(base[key], edited[key], path, out);
            path.pop_back();
        }
        for (const std::string& key : edited.keys()) {
            if (base.contains(key)) continue;
            path.push_back(key);
            out.push_back({path, false, edited[key]});
            path.pop_back();
        }
        return;
    }
    if (base.dump() != edited.dump()) out.push_back({path, false, edited});
}

} // namespace

// Get the diff.
// Time O(T), space O(S) (including diffInto()).
std::vector<Change> diff(const Json& base, const Json& edited) {
    std::vector<Change> out;
    net::AdminDbPath path;
    diffInto(base, edited, path, out);
    return out;
}

// Look up the patch at the given position.
// Time O(bytes + changes * nodes + T), space O(bytes + nodes + S).
bool patchAt(Json& root, const net::AdminDbPath& path, const std::vector<Change>& changes,
             std::string& error) {
    const Json* target = nodeAt(root, path);
    if (target == nullptr) {
        error = "\"" + describePath(path) + "\" does not exist any more.";
        return false;
    }
    // Worked on a copy and written back whole, so a change refused halfway
    // through leaves nothing of the ones before it behind.
    Json updated = *target;
    for (const Change& change : changes) {
        if (change.path.empty()) {
            updated = change.value;
        } else if (change.remove) {
            if (nodeAt(updated, change.path) == nullptr) continue;
            if (!removeAt(updated, change.path, error)) return false;
        } else if (!setAt(updated, change.path, change.value, error)) {
            return false;
        }
    }
    if (path.empty()) {
        root = std::move(updated);
        return true;
    }
    return setAt(root, path, std::move(updated), error);
}

} // namespace admin_db

// ---------------------------------------------------------------------------
// The handlers
// ---------------------------------------------------------------------------

namespace {

using net::AdminDbOp;
using net::AdminDbPath;
using net::AdminDbReply;
using net::AdminDbScope;

/// A value as the log prints it: compact, and cut short. The log is for
/// finding out who changed what, not for restoring it -- the backups are.
/// Log the value.
/// Time O(bytes + nodes * log fields), space O(bytes + depth).
std::string logValue(const Json& value) {
    std::string text = value.dump();
    constexpr std::size_t kMax = 160;
    if (text.size() > kMax) text = text.substr(0, kMax) + "...";
    return text;
}

// Start the reply.
// Time O(1), space O(1).
ByteWriter beginReply(AdminDbReply kind) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::AdminDb));
    w.u8(static_cast<std::uint8_t>(kind));
    return w;
}

/// The account row as the editor shows it: everything but the password hash,
/// which is no use to read and is set through its own action, and the mute
/// history, which is tier 1's and the owner's to read (`/admin mute_history`)
/// while the editor opens at tier 2.
/// Get the account document.
/// Time O(log fields + T), space O(S).
Json accountDocument(const Account& account, const PlayerRecord* record) {
    Json shown = accountRecordJson(account);
    shown.erase("password");
    shown.erase("muteHistory");
    Json doc = Json::object();
    doc["account"] = std::move(shown);
    doc["progress"] = record != nullptr ? playerRecordJson(*record) : Json::object();
    net::orderAdminDbInventory(doc, {});
    return doc;
}

/// Why the account row's `field` cannot be changed from the editor, or empty
/// when it can. See the top of this file for each.
/// Get the locked field reason.
/// Time O(bytes), space O(1).
std::string lockedFieldReason(const std::string& field) {
    if (field == "password") {
        return "Use Set password: a password is stored hashed, never as typed.";
    }
    if (field == "id") {
        return "\"id\" is what the database files the account under; it cannot be changed "
               "here.";
    }
    if (field == "username") {
        return "The username is what the database files the account under; it cannot be "
               "changed here. Use /admin rename, which moves everything filed under it.";
    }
    if (field == "admin" || field == "adminTier" || field == "owner" ||
        field.rfind("adminBanned", 0) == 0) {
        return "The admin flag, tier, owner and ban cannot be changed from the editor, for "
               "security. Use promote_admin, demote_admin, ban_admin and unban_admin.";
    }
    if (field == "banned" || field == "bannedAt" || field == "bannedBy") {
        return "A ban cannot be changed from the editor. Use /admin ban and /admin unban, which "
               "also sign the player out.";
    }
    if (field == "muteHistory") {
        return "The mute history is a record of who muted and unmuted the account; it cannot "
               "be changed here. Tier 1 admins read it with mute_history.";
    }
    return {};
}

} // namespace

// Send the admin database open.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendAdminDbOpen(net::Connection& connection, const std::string& username) {
    ByteWriter w = beginReply(AdminDbReply::Open);
    w.str(username);
    connection.send(w);
}

// Send the admin database result.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendAdminDbResult(net::Connection& connection, bool ok, net::AdminDbScope scope,
                                   const std::string& key, bool gone, const std::string& message) {
    ByteWriter w = beginReply(AdminDbReply::Result);
    w.boolean(ok);
    w.u8(static_cast<std::uint8_t>(scope));
    w.str(key);
    w.boolean(gone);
    w.str(message);
    connection.send(w);
}

// Get the admin database account flags.
// Time O(sessions * bytes), space O(1).
std::uint8_t GameServer::adminDbAccountFlags(const Account& account) const {
    std::uint8_t flags = 0;
    if (account.admin) flags |= net::AdminDbIsAdmin;
    if (account.muted) flags |= net::AdminDbMuted;
    for (const auto& entry : sessions_) {
        if (entry.second.authenticated() && entry.second.userId == account.id) {
            flags |= net::AdminDbOnline;
            break;
        }
    }
    return flags;
}

// Send the admin database account.
// Time O(sessions * bytes + T), space O(bytes + S).
bool GameServer::sendAdminDbAccount(net::Connection& connection, const std::string& username,
                                    const net::AdminDbPath& path) {
    const Account* account = std::as_const(database_).findUser(username);
    if (account == nullptr) return false;
    // A player in the world is ahead of their record by whatever they have
    // earned since the last autosave. Flushed first, so the editor shows what
    // the player has rather than what they had half a minute ago.
    for (auto& entry : sessions_) {
        const Session& other = entry.second;
        if (other.playing() && other.userId == account->id) persistPlayer(other);
    }
    const Json doc = accountDocument(*account, database_.findProgress(account->id));
    const Json* node = admin_db::nodeAt(doc, path);
    if (node == nullptr) return false;

    ByteWriter w = beginReply(AdminDbReply::Node);
    w.u8(static_cast<std::uint8_t>(AdminDbScope::Account));
    w.str(account->username);
    net::writeAdminDbPath(w, path);
    w.u8(adminDbAccountFlags(*account));
    net::writeAdminDbNode(w, *node);
    connection.send(w);
    return true;
}

// Send the admin database table.
// Time O(bytes + names + T), space O(bytes + S).
bool GameServer::sendAdminDbTable(net::Connection& connection, const std::string& table,
                                  const net::AdminDbPath& path) {
    const std::vector<std::string> names = database_.storedTableNames();
    if (std::find(names.begin(), names.end(), table) == names.end()) return false;
    const Json* node = admin_db::nodeAt(database_.storedTable(table), path);
    if (node == nullptr) return false;

    ByteWriter w = beginReply(AdminDbReply::Node);
    w.u8(static_cast<std::uint8_t>(AdminDbScope::Table));
    w.str(table);
    net::writeAdminDbPath(w, path);
    w.u8(0);
    net::writeAdminDbNode(w, *node);
    connection.send(w);
    return true;
}

// Handle the admin database message.
// Time O(names * bytes + T), space O(bytes + S).
void GameServer::handleAdminDb(Session& session, net::Connection& connection, ByteReader& reader) {
    // Not a word to anyone else, as `/admin` answers a stranger: an editor
    // that said "you are not allowed" would be confirming it exists.
    // The key, too: typed this connection, by the account signed in now.
    // The tier as `/admin db` asks it: the editor writes any bag, so a tier
    // that may not give petals may not use it.
    if (!session.authenticated() || !session.admin) return;
    if (!adminMay(session, AdminPower::GivePetals)) return;
    if (session.adminDbUnlockedFor.empty() || session.adminDbUnlockedFor != session.userId) return;

    const auto op = static_cast<AdminDbOp>(reader.u8());
    switch (op) {
        case AdminDbOp::List: {
            const std::string search = reader.str();
            const std::uint32_t offset = reader.u32();
            if (!reader.ok()) return;
            adminDbList(connection, search, offset);
            return;
        }
        case AdminDbOp::Tables: {
            ByteWriter w = beginReply(AdminDbReply::Tables);
            const std::vector<std::string> names = database_.storedTableNames();
            w.u16(static_cast<std::uint16_t>(std::min<std::size_t>(names.size(), 0xFFFF)));
            for (std::size_t i = 0; i < names.size() && i < 0xFFFF; ++i) {
                const Json& table = database_.storedTable(names[i]);
                w.str(names[i]);
                w.boolean(table.isArray());
                w.u32(static_cast<std::uint32_t>(table.size()));
            }
            connection.send(w);
            return;
        }
        case AdminDbOp::Fetch: {
            const auto scope = static_cast<AdminDbScope>(reader.u8());
            const std::string key = reader.str();
            const AdminDbPath path = net::readAdminDbPath(reader);
            if (!reader.ok()) return;
            const bool sent = scope == AdminDbScope::Account ? sendAdminDbAccount(connection, key, path)
                                                             : sendAdminDbTable(connection, key, path);
            if (!sent) {
                // The document, or the part of it that was asked for, went
                // away between the panel drawing it and asking for it.
                const bool gone = path.empty();
                const std::string what = scope == AdminDbScope::Account ? "account" : "table";
                sendAdminDbResult(connection, false, scope, key, gone,
                                  gone ? "There is no " + what + " \"" + key + "\"."
                                       : "\"" + admin_db::describePath(path) + "\" no longer exists.");
            }
            return;
        }
        case AdminDbOp::Set:
        case AdminDbOp::Remove:
        case AdminDbOp::Patch:
            adminDbEdit(session, connection, reader, op);
            return;
        case AdminDbOp::SetPassword:
        case AdminDbOp::SignOut:
            adminDbAccountAction(session, connection, op, reader);
            return;
    }
}

// Search the accounts.
// Time O(n + T), space O(strings + S) (amortized).
std::vector<GameServer::AccountSearchHit>
GameServer::searchAccounts(const account_search::Query& query) {
    const bool readsLevel =
        // Check the entry against the requested field.
        // Callback time O(1), space O(1).
        std::any_of(query.terms.begin(), query.terms.end(), [](const account_search::Term& t) {
            return t.field == account_search::Field::Level;
        });
    if (readsLevel) {
        // A player's XP lives on the body until a save, as opening the
        // account knows; the inventory and loadout are written as they change.
        for (const auto& entry : sessions_) {
            if (entry.second.authenticated()) persistPlayer(entry.second);
        }
    }
    std::vector<AccountSearchHit> hits;
    // Read through the CONST database: the mutable lookups drop each row's
    // cached save text (Database::Table), and a search across every account
    // would otherwise make the next autosave re-serialise all of them.
    const Database& db = database_;
    // The clock lastActiveAt is stamped by, which "active<7d" counts back on.
    const std::int64_t now = db.nowMillis();
    for (const std::string& name : db.usernames()) {
        const Account* account = db.findUser(name);
        if (account == nullptr || !account_search::namesMatch(query, *account)) continue;
        std::vector<double> values;
        const account_search::Subject subject{account, db.findProgress(account->id), now};
        if (!account_search::termsMatch(query, subject, values)) continue;
        hits.push_back({account, account_search::exactMatch(query, *account), std::move(values)});
    }
    return hits;
}

// Update the admin database list.
// Time O(n^3 + T), space O(n + S) (expected, amortized).
void GameServer::adminDbList(net::Connection& connection, const std::string& search,
                             std::uint32_t offset) {
    // An unreadable search lists nobody and says why, rather than falling
    // back to a name search for "rose>=1O" that finds nobody and says nothing.
    account_search::Query query;
    std::string queryError;
    const bool parsed = account_search::parse(trimmed(search), content(), query, queryError);

    std::unordered_set<std::string> online;
    for (const auto& entry : sessions_) {
        if (entry.second.authenticated()) online.insert(entry.second.userId);
    }

    struct Row {
        const Account* account;
        bool exact;
        bool online;
        /// One per query term, in the query's order.
        std::vector<double> values;
    };
    std::vector<Row> rows;
    if (parsed) {
        for (AccountSearchHit& hit : searchAccounts(query)) {
            rows.push_back(
                {hit.account, hit.exact, online.count(hit.account->id) != 0, std::move(hit.values)});
        }
    }
    const Database& db = database_;
    // The exact name first, then by the first count the search asked about --
    // most first, or fewest for a "<" -- then whoever is on now, then the most
    // recently active. The file is thousands of accounts deep and most are
    // throwaway registrations; the order puts the people an admin is looking
    // for first.
    const bool fewestFirst =
        !query.terms.empty() && (query.terms[0].compare == account_search::Compare::Less ||
                                 query.terms[0].compare == account_search::Compare::AtMost);
    // Compare rows by exact and values.
    // Callback time O(bytes), space O(1).
    std::sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) {
        if (a.exact != b.exact) return a.exact;
        if (!a.values.empty() && a.values[0] != b.values[0]) {
            return fewestFirst ? a.values[0] < b.values[0] : a.values[0] > b.values[0];
        }
        if (a.online != b.online) return a.online;
        if (a.account->lastActiveAtMillis != b.account->lastActiveAtMillis) {
            return a.account->lastActiveAtMillis > b.account->lastActiveAtMillis;
        }
        return a.account->username < b.account->username;
    });

    const std::size_t total = rows.size();
    const std::size_t first = std::min<std::size_t>(offset, total);
    const std::size_t count = std::min<std::size_t>(net::kAdminDbPageSize, total - first);

    ByteWriter w = beginReply(AdminDbReply::Accounts);
    w.str(search);
    w.u32(static_cast<std::uint32_t>(first));
    w.u32(static_cast<std::uint32_t>(total));
    w.str(queryError);
    w.u16(static_cast<std::uint16_t>(count));
    for (std::size_t i = first; i < first + count; ++i) {
        const Account& account = *rows[i].account;
        const PlayerRecord* record = db.findProgress(account.id);
        w.str(account.username);
        w.u16(static_cast<std::uint16_t>(
            levelFromTotalXp(record != nullptr ? record->totalXp : 0.0).level));
        w.u8(adminDbAccountFlags(account));
        // What the row was found by, so a list of "rose>=10" reads how many.
        // One count is named by the search box above it; several need names.
        std::string note;
        for (std::size_t t = 0; t < query.terms.size(); ++t) {
            const std::string text =
                account_search::valueText(query.terms[t], rows[i].values[t], &account);
            if (text.empty()) continue;
            if (!note.empty()) note += ", ";
            if (query.terms.size() > 1) note += query.terms[t].label + " ";
            note += text;
        }
        w.str(note);
    }
    connection.send(w);
}

// Update the admin database edit.
// Time O(n^2 + T), space O(bytes + changes + S) (amortized).
void GameServer::adminDbEdit(Session& session, net::Connection& connection, ByteReader& reader,
                             net::AdminDbOp op) {
    const bool remove = op == AdminDbOp::Remove;
    const bool patch = op == AdminDbOp::Patch;
    const auto scope = static_cast<AdminDbScope>(reader.u8());
    const std::string key = reader.str();
    const AdminDbPath path = net::readAdminDbPath(reader);
    std::string baseText;
    std::string valueText;
    if (patch) {
        baseText = net::readAdminDbText(reader);
        valueText = net::readAdminDbText(reader);
    } else if (!remove) {
        valueText = reader.str();
    }
    if (!reader.ok()) return;
    if (scope != AdminDbScope::Account && scope != AdminDbScope::Table) return;

    // Reject the request with an explanation.
    // Callback time O(bytes + frames), space O(bytes).
    const auto refuse = [&](const std::string& why) {
        sendAdminDbResult(connection, false, scope, key, false, why);
    };

    Json value;
    if (!remove) {
        std::string error;
        if (!Json::parse(valueText, value, error)) {
            refuse("That is not valid JSON: " + error);
            return;
        }
    }
    // A patch is the difference between the text the panel opened and the
    // text it saved, applied below to the value as it is now.
    std::vector<admin_db::Change> changes;
    if (patch) {
        Json base;
        std::string error;
        if (!Json::parse(baseText, base, error)) {
            refuse("The text the editor opened could not be read: " + error);
            return;
        }
        changes = admin_db::diff(base, value);
        if (changes.empty()) {
            sendAdminDbResult(connection, true, scope, key, false,
                              "Nothing to save: the text holds what it was opened with.");
            return;
        }
    }
    // Apply the pending change.
    // Callback time O(nodes + T), space O(nodes + S).
    const auto apply = [&](Json& doc, const AdminDbPath& at, std::string& error) {
        if (remove) return admin_db::removeAt(doc, at, error);
        if (patch) return admin_db::patchAt(doc, at, changes, error);
        return admin_db::setAt(doc, at, value, error);
    };
    const std::string where = admin_db::describePath(path);
    const std::string verb = remove ? "deleted" : patch ? "patched" : "set";
    const std::string counted =
        std::to_string(changes.size()) + (changes.size() == 1 ? " change" : " changes");
    std::string logged;
    if (patch) {
        std::string named;
        for (const admin_db::Change& change : changes) {
            named += named.empty() ? "" : ", ";
            named +=
                change.path.empty() ? std::string("all of it") : admin_db::describePath(change.path);
        }
        if (named.size() > 160) named = named.substr(0, 160) + "...";
        logged = " (" + counted + ": " + named + ")";
    } else if (!remove) {
        logged = " = " + logValue(value);
    }

    // -- a table -------------------------------------------------------------
    if (scope == AdminDbScope::Table) {
        const std::vector<std::string> names = database_.storedTableNames();
        if (std::find(names.begin(), names.end(), key) == names.end()) {
            sendAdminDbResult(connection, false, scope, key, true,
                              "There is no table \"" + key + "\".");
            return;
        }
        if (path.empty()) {
            refuse("A whole table cannot be replaced from here. Edit its entries.");
            return;
        }
        // The array-shaped table through the array accessor: the other one
        // coerces to an object and would replace the notification feed with {}.
        Json& table = database_.storedTable(key).isArray() ? database_.rawArrayTable(key)
                                                           : database_.rawTable(key);
        std::string error;
        if (!apply(table, path, error)) {
            refuse(error);
            return;
        }
        database_.markDirty();
        std::printf("[ADMIN-DB] %s %s %s.%s%s\n", session.username.c_str(), verb.c_str(), key.c_str(),
                    where.c_str(), logged.c_str());

        // The edited entry's parent, so the row and its siblings are current
        // -- an append or a delete renumbers an array's tail.
        sendAdminDbTable(connection, key, AdminDbPath(path.begin(), path.end() - 1));
        // The chat filter reads its terms out of this table once, when it is
        // written; an edit here is a write like /mod terms is.
        if (key == "chatTerms") database_.reloadChatTerms();
        // A guild roster is pushed to its members whenever it changes; an edit
        // here is a change like any other.
        if (key == "guilds") {
            if (const Json* guild = admin_db::nodeAt(table, AdminDbPath{path.front()})) {
                if (guild->isObject()) broadcastGuildRoster(*guild);
            }
        }
        sendAdminDbResult(connection, true, scope, key, false,
                          remove  ? "Deleted " + key + "." + where + "."
                          : patch ? "Saved " + counted + " to " + key + "." + where + "."
                                  : "Saved " + key + "." + where + ".");
        return;
    }

    // -- an account ----------------------------------------------------------
    Account* account = database_.findUser(key);
    if (account == nullptr) {
        sendAdminDbResult(connection, false, scope, key, true, "There is no account \"" + key + "\".");
        return;
    }
    const std::string username = account->username;
    const std::string userId = account->id;
    // Downward only, as ban_admin and promote_admin are: another admin's
    // record is editable only from a higher tier than theirs. The locked
    // fields kept the tier itself out of reach, but not the rest -- a tier 2
    // could wipe the owner's progress or set the mute the mute command refuses.
    if (userId != session.userId && account->admin && account->adminTier <= adminTier(session)) {
        refuse(username + " is " + adminTierLabel(account->adminTier) +
               ". You can only edit admins of a lower tier than your own.");
        return;
    }
    // One field at least, but for a patch, which may take a whole half: the
    // text view opens on the progress record or the account row entire.
    if (path.size() < (patch ? 1u : 2u) || (path[0] != "account" && path[0] != "progress")) {
        refuse("Pick a field inside the account or its progress.");
        return;
    }
    const AdminDbPath inner(path.begin() + 1, path.end());
    const bool accountRow = path[0] == "account";
    // Either half whole is read back through a parse that makes an empty
    // record of anything but an object: a stray `[]` would wipe it.
    if (inner.empty() && !value.isObject()) {
        refuse("The " + path[0] + " is one JSON object, so the text must be one: { ... }.");
        return;
    }
    if (accountRow && !inner.empty()) {
        const std::string why = lockedFieldReason(inner.front());
        if (!why.empty()) {
            refuse(why);
            return;
        }
    }

    for (auto& entry : sessions_) {
        const Session& other = entry.second;
        if (other.playing() && other.userId == userId) persistPlayer(other);
    }

    std::string error;
    Json before;
    Json after;
    if (accountRow) {
        Json row = accountRecordJson(*account);
        before = row;
        if (!apply(row, inner, error)) {
            refuse(error);
            return;
        }
        // A patch on the whole row names its fields one level down, where the
        // check above does not look; and nothing else may reach them either.
        for (const Json* side : {&before, &row}) {
            for (const std::string& field : side->keys()) {
                const std::string why = lockedFieldReason(field);
                if (!why.empty() &&
                    std::as_const(before)[field].dump() != std::as_const(row)[field].dump()) {
                    refuse(why);
                    return;
                }
            }
        }
        Account updated = parseAccountRecord(row, username);
        // Whatever the JSON says now, these stay what they were: the checks
        // above refused a path to them, and this is the belt to those braces.
        updated.id = account->id;
        updated.username = account->username;
        updated.passwordHash = account->passwordHash;
        updated.admin = account->admin;
        updated.adminTier = account->adminTier;
        updated.adminBanned = account->adminBanned;
        updated.adminBannedAtMillis = account->adminBannedAtMillis;
        updated.adminBannedBy = account->adminBannedBy;
        updated.muteHistory = account->muteHistory;
        updated.banned = account->banned;
        updated.bannedAtMillis = account->bannedAtMillis;
        updated.bannedBy = account->bannedBy;
        *account = std::move(updated);
        after = accountRecordJson(*account);
    } else {
        PlayerRecord& record = database_.progress(userId);
        Json row = playerRecordJson(record);
        before = row;
        if (!apply(row, inner, error)) {
            refuse(error);
            return;
        }
        net::orderAdminDbInventory(row, {"progress"});
        record = parsePlayerRecord(row);
        after = playerRecordJson(record);
    }
    database_.markDirty();
    std::printf("[ADMIN-DB] %s %s %s:%s%s\n", session.username.c_str(), verb.c_str(), username.c_str(),
                where.c_str(), logged.c_str());

    adminDbRefreshLive(userId);
    sendAdminDbAccount(connection, username, {});

    // Saying what was STORED, not what was asked for. The parse a load runs
    // drops what it does not understand and derives what it can -- `tp` is
    // worked out from the level, `muted: "yes"` is not a true -- and an editor
    // that answered "saved" to those would be lying about the database.
    if (patch) {
        // A change counts as stored if it landed as typed, or if it moved the
        // field at all -- a value set back to its default reads back absent.
        // One that left the field as it was did nothing.
        // Check whether both entries match.
        // Callback time O(bytes + nodes * log fields), space O(depth + bytes).
        const auto same = [](const Json* a, const Json* b) {
            return a == nullptr || b == nullptr ? a == b : a->dump() == b->dump();
        };
        std::vector<std::string> ignored;
        for (const admin_db::Change& change : changes) {
            AdminDbPath full = inner;
            full.insert(full.end(), change.path.begin(), change.path.end());
            const Json* landed = admin_db::nodeAt(after, full);
            const Json* wanted = change.remove ? nullptr : &change.value;
            if (!same(landed, wanted) && same(landed, admin_db::nodeAt(before, full))) {
                ignored.push_back(admin_db::describePath(full));
            }
        }
        std::string message;
        if (ignored.empty()) {
            message = "Saved " + counted + " to " + where + " on " + username + ".";
        } else {
            std::string names;
            for (std::size_t i = 0; i < ignored.size() && i < 3; ++i) {
                names += (i == 0 ? "" : ", ") + ignored[i];
            }
            if (ignored.size() > 3) names += " and " + std::to_string(ignored.size() - 3) + " more";
            const std::string why =
                " (the server works it out for itself, or does not accept that value): " + names + ".";
            message = ignored.size() == changes.size()
                          ? "Not saved" + why
                          : "Saved " + std::to_string(changes.size() - ignored.size()) + " of " +
                                counted + " to " + where + " on " + username + ". Not saved" + why;
        }
        sendAdminDbResult(connection, ignored.empty(), scope, key, false, message);
        return;
    }
    std::string message;
    bool stored = true;
    const Json* landed = admin_db::nodeAt(after, inner);
    const Json* was = admin_db::nodeAt(before, inner);
    if (before.dump() == after.dump()) {
        if (!remove && was != nullptr && was->dump() == value.dump()) {
            message = where + " already was " + logValue(value) + ".";
        } else {
            stored = false;
            message = remove ? "Not deleted: the server works " + where + " out for itself."
                             : "Not saved: the server works " + where +
                                   " out for itself, or does not accept " + logValue(value) + " there.";
        }
    } else if (remove) {
        message = landed == nullptr
                      ? "Deleted " + where + " from " + username + "."
                      : "Reset " + where + " on " + username + " to " + logValue(*landed) + ".";
    } else if (landed == nullptr) {
        // Defaults are left out of the file -- stars at 0, muted at false --
        // so a value set back to its default reads back as absent.
        message = "Saved " + where + " on " + username + " (stored as its default, so left out).";
    } else if (landed->dump() != value.dump()) {
        message = "Saved " + where + " on " + username + " as " + logValue(*landed) + ".";
    } else {
        message = "Saved " + where + " on " + username + ".";
    }
    sendAdminDbResult(connection, stored, scope, key, false, message);
}

// Update the admin database refresh live.
// Time O(sessions * bytes + T), space O(S).
void GameServer::adminDbRefreshLive(const std::string& userId) {
    // The edit may have rewritten the row's skinVotes, which the skins'
    // counts are derived from.
    skinTalliesStale_ = true;
    for (auto& entry : sessions_) {
        Session& other = entry.second;
        if (!other.authenticated() || other.userId != userId) continue;
        net::Connection* peer = listener_.find(entry.first);

        if (other.playing()) {
            const PlayerRecord& record = database_.progress(userId);
            // A run in the ring plays on a scratch copy that carries the
            // account's XP and stars; without these the run's copy would put
            // the old figures back at the next save.
            if (other.arena && !other.customRun) {
                other.arena->totalXp = record.totalXp;
                other.arena->stars = record.stars;
            }
            // XP is seeded onto a body once, when it is built, and is the
            // body's from then on -- so an edit has to be written onto it.
            // The record was flushed from the body before the edit, so this
            // loses nothing the player earned.
            const double trackXp = other.realm == Realm::Maze ? record.mazeTotalXp : record.totalXp;
            for (const Entity body : bodiesOf(other)) {
                if (body == NULL_ENTITY || !world_.isAlive(body)) continue;
                if (PlayerProgress* progress = world_.tryGet<PlayerProgress>(body)) {
                    progress->totalXp = trackXp;
                    progress->level = levelFromTotalXp(trackXp).level;
                }
            }
            applyAccountToSession(other);
        }
        if (peer != nullptr) sendProfile(other, *peer);
    }
}

// Get the admin database sign out connections.
// Time O(sessions * bytes + T), space O(S).
int GameServer::adminDbSignOutConnections(const std::string& userId, const std::string& reason) {
    int signedOut = 0;
    for (auto& [id, other] : sessions_) {
        if (!other.authenticated() || other.userId != userId) continue;
        net::Connection* peer = listener_.find(id);
        // What replaceOtherSessions does on the way out: the squad is told
        // while the session still has a name, and the body is saved first.
        departSquad(other, nullptr, squadDisplayName(squadIdOf(other)));
        signOut(other);
        if (peer != nullptr) {
            // The answer a dead token gets, which the client already reads as
            // "back to the login form".
            sendAuthResult(*peer, net::AuthStatus::SessionExpired, "", "", reason);
        }
        ++signedOut;
    }
    return signedOut;
}

// Update the admin database account action.
// Time O(bytes + T), space O(bytes + S).
void GameServer::adminDbAccountAction(Session& session, net::Connection& connection, net::AdminDbOp op,
                                      ByteReader& reader) {
    const std::string key = reader.str();
    const std::string password = op == AdminDbOp::SetPassword ? reader.str() : std::string();
    if (!reader.ok()) return;
    const AdminDbScope scope = AdminDbScope::Account;

    const Account* account = std::as_const(database_).findUser(key);
    if (account == nullptr) {
        sendAdminDbResult(connection, false, scope, key, true, "There is no account \"" + key + "\".");
        return;
    }
    const std::string username = account->username;
    const std::string userId = account->id;
    const bool self = userId == session.userId;
    // Reject the request with an explanation.
    // Callback time O(bytes + frames), space O(bytes).
    const auto refuse = [&](const std::string& why) {
        sendAdminDbResult(connection, false, scope, username, false, why);
    };

    if (op == AdminDbOp::SetPassword) {
        // Any admin's, at any tier, the editor's own user included
        // (Database::setPassword says why, and refuses it again).
        if (account->admin) {
            refuse(std::string(Database::kAdminPasswordLocked) + " Not even from the editor.");
            return;
        }
        if (self) {
            refuse("Change your own password from Settings: it asks for the current one.");
            return;
        }
        std::string reason;
        if (!database_.setPassword(username, password, reason)) {
            refuse(reason);
            return;
        }
        // A reset is as often a recovery as a favour, so whoever was holding
        // the account goes: every saved login, and every live connection.
        const int revoked = database_.revokeSessionsForUser(username);
        const int kicked = adminDbSignOutConnections(userId, "Your password was changed by an admin.");
        database_.maybeSave(monotonicMillis());
        std::printf("[ADMIN-DB] %s set the password of %s\n", session.username.c_str(),
                    username.c_str());
        sendAdminDbAccount(connection, username, {});
        sendAdminDbResult(connection, true, scope, username, false,
                          "New password set for " + username + ". Signed out " +
                              std::to_string(kicked) + " connection(s) and " + std::to_string(revoked) +
                              " saved login(s).");
        return;
    }

    if (op == AdminDbOp::SignOut) {
        if (self) {
            refuse("Use Log Out in Settings to sign yourself out.");
            return;
        }
        // Downward only, as an edit is: signed out over and over, the owner
        // could be kept off their own server from tier 2.
        if (account->admin && account->adminTier <= adminTier(session)) {
            refuse(username + " is " + adminTierLabel(account->adminTier) +
                   ". You can only sign out admins of a lower tier than your own.");
            return;
        }
        const int revoked = database_.revokeSessionsForUser(username);
        const int kicked = adminDbSignOutConnections(userId, "An admin signed this account out.");
        database_.maybeSave(monotonicMillis());
        std::printf("[ADMIN-DB] %s signed out %s\n", session.username.c_str(), username.c_str());
        sendAdminDbAccount(connection, username, {});
        sendAdminDbResult(connection, true, scope, username, false,
                          "Signed out " + std::to_string(kicked) + " connection(s) and " +
                              std::to_string(revoked) + " saved login(s) of " + username + ".");
        return;
    }
}

} // namespace flix
