// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/commands/admin_command.h"
#include <unordered_set>

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/account_search.h"
#include "server/guilds.h"

namespace flix {
using namespace command;

// Handle the shards command.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::shards() {
    if (words.size() > 1 && lacks(AdminPower::UpdateServer)) return;
    server.runShardsCommand(session, connection, words);
    if (words.size() > 1) audit("ran " + command);
}

// Manage the server cluster.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::cluster() {
    if (lacks(AdminPower::UpdateServer)) return;
    server.runClusterCommand(session, connection, words);
    if (words.size() > 1) audit("ran " + words[0] + " " + words[1]);
}

// Save the current game state.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::save() {
    if (words.size() >= 2) {
        CommandTarget target;
        if (!server.resolveCommandTarget(words[1], target) || target.session == nullptr) {
            out("Player " + words[1] + " not found");
            return;
        }
        server.persistPlayer(*target.session);
        out("Saved player " + target.name + " (" + std::to_string(target.session->connection) + ")");
        return;
    }
    // A manual save must reach disk before a restart.
    const std::size_t saved = server.persistAll();
    out("Saved " + std::to_string(saved) + " player(s)");
}

// List the players.
// Time O(n^2 + T), space O(n + S) (including out()).
void GameServer::AdminCommand::listPlayers() {
    std::vector<std::string> rows;
    for (auto& entry : server.sessions_) {
        const Session& other = entry.second;
        if (!other.playing() && !playingElsewhere(other)) continue;
        const PlayerProgress* progress = server.world_.tryGet<PlayerProgress>(other.entity);
        rows.push_back(
            "Player ID: " + std::to_string(entry.first) + ", Username: " + other.username +
            ", Nickname: " + other.nameplate() + ", Level: " +
            std::to_string(progress != nullptr ? progress->level : other.elsewhere.state.level));
    }
    // Include bots so the list matches the teleport commands. Bots have no account.
    for (const Bot& bot : server.bots_) {
        if (bot.entity == NULL_ENTITY || !server.world_.isAlive(bot.entity)) continue;
        const PlayerProgress* progress = server.world_.tryGet<PlayerProgress>(bot.entity);
        rows.push_back("Player ID: " + std::to_string(bot.entity) + ", Username: Unknown, Nickname: " +
                       (bot.name.empty() ? std::string("(unnamed)") : bot.name) +
                       ", Level: " + std::to_string(progress != nullptr ? progress->level : 0));
    }
    if (rows.empty()) {
        out("No players online");
        return;
    }
    out("Players (" + std::to_string(rows.size()) + "):");
    for (const std::string& row : rows)
        out(row);
}

// List the sockets.
// Time O(sessions * bytes + T), space O(bytes + S) (including out()).
void GameServer::AdminCommand::listSockets() {
    if (server.sessions_.empty()) {
        out("No sockets connected");
        return;
    }
    out("Sockets (" + std::to_string(server.sessions_.size()) + "):");
    for (auto& entry : server.sessions_)
        out("Socket ID: " + std::to_string(entry.first));
}

// Delete the guests.
// Time O(n^2 + T), space O(strings + bytes + S) (amortized).
void GameServer::AdminCommand::deleteGuests() {
    // Only guests that never played: a guest who levelled up is a player
    // whose account happens to be named like a guest.
    std::vector<std::string> doomed;
    for (const std::string& username : server.database_.usernames()) {
        // Guest names start with User and end with eight digits.
        if (username.size() != 12 || username.rfind("User", 0) != 0) continue;
        bool digits = true;
        for (std::size_t i = 4; i < username.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(username[i]))) digits = false;
        }
        if (!digits) continue;
        // The const lookup: this walk only reads, and the mutable one
        // drops each row's cached text, which re-serialises every account
        // on the next save (Database::Table).
        const Account* account = std::as_const(server.database_).findUser(username);
        if (account == nullptr) continue;
        // The name is only a pattern -- registration does not refuse one
        // shaped like a guest's -- so the one account it must never take
        // is an admin's, whatever it is called.
        if (account->admin) continue;
        const PlayerRecord* record = server.database_.findProgress(account->id);
        if (record != nullptr && !Database::isStarterProgress(*record)) continue;
        // Never delete an account that is logged in right now: the session
        // holding it would go on writing progress to a record that no
        // longer exists.
        if (server.sessionForUser(username) != nullptr) continue;
        doomed.push_back(username);
    }
    for (const std::string& username : doomed)
        server.database_.eraseUser(username);
    // A swept account's votes go with its row, so the skins' counts are
    // recounted from the rows that are left.
    if (!doomed.empty()) server.skinTalliesStale_ = true;
    out("Deleted " + std::to_string(doomed.size()) + " guest account(s) and their player data.");
}

// Remove records for the selected IP address.
// Time O(n^2 + T), space O(n + S) (expected, amortized).
void GameServer::AdminCommand::wipeIp() {
    // The owner's rank is the database's `"owner": true` and nothing
    // else: no tier reaches it and no grant lends it (admin_tiers.h).
    if (server.adminTier(session) != kOwnerAdminTier) {
        out("Only the server owner can wipe an ip hash's accounts.");
        return;
    }
    const bool confirmed = words.size() == 3 && lowerCase(words[2]) == "--confirm";
    if (words.size() < 2 || words.size() > 3 || (words.size() == 3 && !confirmed)) {
        out("Usage: wipe_ip <ip hash|username> [--confirm]");
        return;
    }
    // An address hash as accounts carry it (createdFromHash, 24 hex
    // digits), or an account standing for the hash it was made from, as
    // block_signups reads one: admins see names, not hashes.
    std::string hash = lowerCase(words[1]);
    // Check whether the entry matches.
    // Callback time O(1), space O(1).
    const bool looksLikeHash = hash.size() == 24 && std::all_of(hash.begin(), hash.end(), [](char c) {
                                   return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                               });
    if (!looksLikeHash) {
        const Account* named = std::as_const(server.database_).findUser(words[1]);
        if (named == nullptr) {
            out("No account named " + words[1] + ", and that is not an ip hash.");
            return;
        }
        if (named->createdFromHash.empty()) {
            out(named->username + " has no recorded ip hash.");
            return;
        }
        hash = named->createdFromHash;
    }

    // Every account, not the creator index: the editor can restamp an
    // account's createdFromHash, and what the file says now is what this
    // deletes by. Names and ids, never row pointers: the deletes below
    // move the table.
    struct Doomed {
        std::string username;
        std::string id;
    };
    std::vector<Doomed> doomed;
    std::vector<std::string> admins;
    int online = 0;
    for (const std::string& name : server.database_.usernames()) {
        const Account* account = std::as_const(server.database_).findUser(name);
        if (account == nullptr || account->createdFromHash != hash) continue;
        // The flag, banned or not: an admin ban leaves the account an
        // admin's, and the owner's rank is read only beside the flag.
        if (account->admin || account->adminTier == kOwnerAdminTier) {
            admins.push_back(account->username + " (" + adminTierLabel(account->adminTier) + ")");
        }
        if (server.sessionForUser(account->username) != nullptr) ++online;
        doomed.push_back({account->username, account->id});
    }
    if (doomed.empty()) {
        out("No accounts were made from ip hash " + hash + ".");
        return;
    }
    const std::string count = plural(static_cast<int>(doomed.size()), "account", "accounts");
    if (!admins.empty()) {
        std::string who;
        for (const std::string& name : admins)
            who += (who.empty() ? "" : ", ") + name;
        out("Refused: ip hash " + hash + " made " + count + ", and " +
            plural(static_cast<int>(admins.size()), "is an admin account", "are admin accounts") +
            ": " + who + ". Nothing was deleted.");
        return;
    }
    if (!confirmed) {
        constexpr std::size_t kShown = 20;
        std::string who;
        for (std::size_t i = 0; i < doomed.size() && i < kShown; ++i) {
            who += (i == 0 ? "" : ", ") + doomed[i].username;
        }
        if (doomed.size() > kShown) {
            who += ", and " + std::to_string(doomed.size() - kShown) + " more";
        }
        out("Ip hash " + hash + " made " + count + ": " + who + "." +
            (online > 0 ? " " + std::to_string(online) + " of them online now." : ""));
        out("Nothing was deleted. To delete " +
            (doomed.size() == 1 ? std::string("it") : "all " + std::to_string(doomed.size())) +
            " and their player data for good, send: /admin wipe_ip " + hash + " --confirm");
        return;
    }

    // Off the server first: signing out saves a live body into the row,
    // which must happen before the row goes, not after.
    int signedOut = 0;
    for (const Doomed& gone : doomed) {
        signedOut +=
            server.adminDbSignOutConnections(gone.id, "This account was deleted by the server owner.");
    }
    // What names or ids them outside their own rows. A guild seat and a
    // pending guild invite are by name, and a name freed here can be
    // registered again by anyone.
    for (const Doomed& gone : doomed) {
        const std::string guildName = server.guildNameForUser(gone.username);
        if (!guildName.empty()) {
            server.removeFromGuild(guildName, gone.username,
                                   gone.username + " is no longer in the guild.");
        }
        server.guildInvites_.erase(lowerCase(gone.username));
    }
    // Remove escrow that would otherwise have no owner.
    std::unordered_set<std::string> ownerIds;
    for (const auto& gone : doomed)
        ownerIds.insert(gone.id);
    std::vector<std::string> listings;
    {
        const Json& market = server.database_.storedTable("petalMarket");
        if (market.isObject()) {
            for (const std::string& id : market.keys()) {
                const std::string owner = market[id]["owner"].asString();
                if (ownerIds.count(owner)) listings.push_back(id);
            }
        }
    }
    if (!listings.empty()) {
        Json& market = server.database_.rawTable("petalMarket");
        for (const std::string& id : listings)
            market.erase(id);
        server.database_.markDirty();
    }
    int deleted = 0;
    for (const Doomed& gone : doomed)
        deleted += server.database_.eraseUser(gone.username) ? 1 : 0;
    // Their skin votes went with their rows (as delete_guests says).
    server.skinTalliesStale_ = true;
    // Soon, not at the next periodic save: a deletion this size is one the
    // owner meant, and a crash must not bring the accounts back.
    server.database_.maybeSave(monotonicMillis());
    std::string who;
    for (const Doomed& gone : doomed)
        who += (who.empty() ? "" : ", ") + gone.username;
    audit("wiped ip hash " + hash + ": deleted " + std::to_string(deleted) + " account(s) (" + who +
          ")");
    out("Deleted " + plural(deleted, "account", "accounts") + " made from ip hash " + hash +
        ", and their player data. Signed out " + plural(signedOut, "connection", "connections") +
        (listings.empty()
             ? std::string()
             : ", and took " +
                   plural(static_cast<int>(listings.size()), "market entry", "market entries") +
                   " off the market") +
        ".");
}

// Change the sign-up restrictions.
// Time O(n + T), space O(bytes + S).
void GameServer::AdminCommand::changeSignupBlock() {
    if (lacks(AdminPower::BlockGuests)) return;
    const bool blocking = verb == "block_guests" || verb == "block_signups";
    const bool everyKind = verb == "block_signups" || verb == "unblock_signups";
    if (words.size() < 2) {
        out("Usage: " + verb + " <ip hash|username> [username...] | <search>");
        return;
    }
    // Apply the requested change to each account.
    // Callback time O(T), space O(S) (including blockSignups() and unblockSignups()).
    const auto act = [&](const std::string& hash) {
        if (everyKind) {
            return blocking ? server.database_.blockSignups(hash, session.username)
                            : server.database_.unblockSignups(hash);
        }
        return blocking ? server.database_.blockGuestCreation(hash, session.username)
                        : server.database_.unblockGuestCreation(hash);
    };
    const std::string madeWhat = everyKind ? "accounts" : "guests";
    // Update the act on one.
    // Callback time O(bytes + T), space O(bytes + S).
    const auto actOnOne = [&](const std::string& hash) {
        const bool changed = act(hash);
        if (changed) {
            audit(std::string(blocking ? "blocked" : "unblocked") + " ip hash " + hash +
                  " from making " + madeWhat);
        }
        if (blocking) {
            out(changed ? (everyKind ? "No accounts of any kind can be made from ip hash "
                                     : "Guest accounts can no longer be made from ip hash ") +
                              hash + "."
                        : "Ip hash " + hash + " is already blocked from making " + madeWhat + ".");
        } else {
            out(changed ? "Ip hash " + hash + " may make " +
                              (everyKind ? "accounts" : "guest accounts") + " again."
                        : "Ip hash " + hash + " was not blocked" +
                              (everyKind ? " from making accounts." : "."));
        }
    };
    // An address hash as accounts carry it (createdFromHash, 24 hex
    // digits) ...
    const std::string& first = words[1];
    const bool looksLikeHash =
        // Check whether the entry matches.
        // Callback time O(1), space O(1).
        words.size() == 2 && first.size() == 24 && std::all_of(first.begin(), first.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
    if (looksLikeHash) {
        actOnOne(first);
        return;
    }
    // ... or accounts, by name or by a search, each standing for the hash
    // it was made from: admins see names, not hashes.
    // Look up the hashes.
    // Callback time O(ids * bytes), space O(ids) (expected, amortized).
    const auto hashesOf = [&](const CommandAccounts& f) {
        std::vector<std::string> hashes;
        std::unordered_set<std::string> seen;
        for (const std::string& id : f.ids) {
            const Account* account = std::as_const(server.database_).findUserById(id);
            if (account == nullptr || account->createdFromHash.empty()) continue;
            if (seen.insert(account->createdFromHash).second) {
                hashes.push_back(account->createdFromHash);
            }
        }
        return hashes;
    };
    CommandAccounts found;
    if (!targets(1, blocking ? "block their ip hashes" : "unblock their ip hashes", found,
                 // Explain where the account was created.
                 // Callback time O(ids * bytes), space O(bytes + ids).
                 [&](const CommandAccounts& f) {
                     return "They were made from " +
                            plural(static_cast<int>(hashesOf(f).size()), "ip hash", "ip hashes") + ".";
                 })) {
        return;
    }
    const std::vector<std::string> hashes = hashesOf(found);
    if (hashes.empty()) {
        out(found.names.size() == 1 ? found.names[0] + " has no recorded ip hash."
                                    : "None of those accounts has a recorded ip hash.");
        return;
    }
    if (hashes.size() == 1) {
        actOnOne(hashes[0]);
        return;
    }
    int changed = 0;
    for (const std::string& hash : hashes)
        changed += act(hash) ? 1 : 0;
    if (changed > 0) {
        audit(std::string(blocking ? "blocked " : "unblocked ") +
              plural(changed, "ip hash", "ip hashes") + " from making " + madeWhat);
    }
    const int unchanged = static_cast<int>(hashes.size()) - changed;
    out((blocking ? "Blocked " : "Unblocked ") + plural(changed, "ip hash", "ip hashes") + " from " +
        plural(static_cast<int>(found.ids.size()), "account", "accounts") +
        (everyKind ? " from making accounts of any kind" : std::string()) +
        (unchanged == 0 ? std::string(".")
                        : "; " + std::to_string(unchanged) +
                              (blocking ? " already were." : " were not blocked.")));
}

// Show the votes on a skin.
// Time O(strings + T), space O(S).
void GameServer::AdminCommand::skinVotes() {
    if (lacks(AdminPower::SkinVotes)) return;
    if (rest.empty()) {
        out("Usage: skin_votes <skin id|skin name>");
        return;
    }
    for (const std::string& line : server.describeSkinVotes(rest))
        out(line);
}

// Clear the skin votes.
// Time O(names * bytes + T), space O(bytes + S).
void GameServer::AdminCommand::clearSkinVotes() {
    if (lacks(AdminPower::SkinVotes)) return;
    if (words.size() < 2) {
        out("Usage: clear_skin_votes <username> [username...] | <search>");
        return;
    }
    // By account, several at a time as skin_votes lists them, or by a
    // search (is:guest created<1d). Never by address on its own say: a
    // whole school shares one and a VPN changes it, so a createdfromhash:
    // search shows who it would take before it takes anything.
    CommandAccounts found;
    // Count the votes linked to the account.
    // Callback time O(ids * bytes), space O(bytes).
    if (!targets(1, "clear their skin votes", found, [&](const CommandAccounts& f) {
            int votes = 0;
            for (const std::string& id : f.ids) {
                const PlayerRecord* row = std::as_const(server.database_).findProgress(id);
                if (row != nullptr) votes += static_cast<int>(row->skinVotes.size());
            }
            return "They hold " + plural(votes, "skin vote", "skin votes") + ".";
        })) {
        return;
    }
    const int cleared = server.clearSkinVotes(found.ids);
    std::string who;
    for (const std::string& name : found.names)
        who += (who.empty() ? "" : ", ") + name;
    audit("cleared " + std::to_string(cleared) + " skin vote(s) from " +
          (found.search.empty() ? who : "\"" + found.search + "\" (" + who + ")"));
    out("Took " + std::to_string(cleared) + " skin vote(s) off " + std::to_string(found.ids.size()) +
        " account(s).");
}

// List the signup blocks.
// Time O(blocks * bytes + T), space O(bytes + S).
void GameServer::AdminCommand::listSignupBlocks() {
    if (lacks(AdminPower::BlockGuests)) return;
    const bool everyKind = verb == "list_signup_blocks";
    const std::vector<Database::AddressBlock> blocks =
        everyKind ? server.database_.signupBlocks() : server.database_.guestBlocks();
    const std::string madeWhat = everyKind ? "accounts" : "guests";
    if (blocks.empty()) {
        out("No ip hashes are blocked from making " + madeWhat + ".");
        return;
    }
    const std::int64_t now = server.database_.nowMillis();
    out("Blocked from making " + madeWhat + " (" + std::to_string(blocks.size()) + "):");
    for (const Database::AddressBlock& block : blocks) {
        out("  " + block.hash + " \xE2\x80\x94 by " +
            (block.by.empty() ? std::string("Unknown") : block.by) +
            (block.atMillis != 0 ? ", " + agoLabel(now - block.atMillis) : std::string()));
    }
}

// List today's logins.
// Time O(n^2 + T), space O(n + S) (amortized).
void GameServer::AdminCommand::listTodayLogins() {
    const std::int64_t now = server.database_.nowMillis();
    const std::int64_t dayAgo = now - 24LL * 60 * 60 * 1000;
    std::vector<std::pair<std::string, std::int64_t>> active;
    for (const std::string& username : server.database_.usernames()) {
        // Read-only, so the const lookup, as in delete_guests above.
        const Account* account = std::as_const(server.database_).findUser(username);
        if (account == nullptr || account->lastActiveAtMillis < dayAgo) continue;
        active.emplace_back(account->username, account->lastActiveAtMillis);
    }
    if (active.empty()) {
        out("No accounts active in the last 24 hours.");
        return;
    }
    std::sort(active.begin(), active.end(),
              // Compare entries by value.
              // Callback time O(1), space O(1).
              [](const auto& a, const auto& b) { return a.second > b.second; });
    out("Accounts active in last 24 hours (" + std::to_string(active.size()) + "):");
    for (const auto& [username, stamp] : active) {
        out("  " + username + " \xE2\x80\x94 " + agoLabel(now - stamp));
    }
}

} // namespace flix
