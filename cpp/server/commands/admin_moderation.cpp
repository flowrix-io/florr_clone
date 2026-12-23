// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/commands/admin_command.h"

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/chat_moderation.h"
#include "shared/game/mute_time.h"

namespace flix {
using namespace command;

// Mute or unmute a player.
// Time O(names + bytes + T), space O(bytes + names + S) (amortized).
void GameServer::AdminCommand::changeMute() {
    const bool muting = verb == "mute";
    if (words.size() < 2) {
        out("Usage: " + verb + " <username> [username...] | <search>");
        return;
    }
    CommandAccounts found;
    if (!targets(1, muting ? "mute them" : "unmute them", found, nullptr)) return;
    // /mod mute's rule and words, one copy of both (setMuted), for each.
    std::vector<std::string> lines;
    int changed = 0;
    for (const std::string& name : found.names) {
        std::string said;
        if (server.setMuted(session, name, muting, said)) ++changed;
        lines.push_back(said);
    }
    if (lines.size() == 1) {
        out(lines[0]);
        return;
    }
    outEach(lines);
    out((muting ? "Muted " : "Unmuted ") + std::to_string(changed) + " of " +
        plural(static_cast<int>(lines.size()), "account", "accounts") + ".");
}

// Ban or unban a player.
// Time O(names * sessions * bytes + T), space O(bytes + names + S) (amortized).
void GameServer::AdminCommand::changeBan() {
    const bool banning = verb == "ban";
    // One account by name: a search that bans by the hundred is a typo away.
    if (words.size() != 2) {
        out("Usage: " + verb + " <username>");
        return;
    }
    std::string said;
    server.setBanned(session, words[1], banning, said);
    out(said);
}

// List the banned accounts.
// Time O(names * bytes + rows * bytes), space O(names + bytes) (amortized).
void GameServer::AdminCommand::listBans() {
    std::vector<std::string> rows;
    for (const std::string& username : server.database_.usernames()) {
        const Account* account = std::as_const(server.database_).findUser(username);
        if (account == nullptr || !account->banned) continue;
        rows.push_back(account->username +
                       (account->bannedBy.empty() ? std::string()
                                                  : " \xE2\x80\x94 by " + account->bannedBy) +
                       (account->bannedAtMillis != 0
                            ? ", " + agoLabel(server.database_.nowMillis() - account->bannedAtMillis)
                            : std::string()));
    }
    if (rows.empty()) {
        out("Nobody is banned.");
        return;
    }
    out("Banned accounts (" + std::to_string(rows.size()) + "):");
    constexpr std::size_t kShown = 40;
    const std::size_t from = rows.size() > kShown ? rows.size() - kShown : 0;
    if (from > 0) out("  ... and " + std::to_string(from) + " more before these");
    for (std::size_t i = from; i < rows.size(); ++i)
        out("  " + rows[i]);
}

// Update moderator access.
// Time O(n^3 + T), space O(bytes + ids + S) (amortized).
void GameServer::AdminCommand::changeModerator() {
    const bool granting = verb == "grant_mod";
    // A database admin's act, as grant_admin is: the flag outlives the
    // session, and a console lent for one life must not hand out standing
    // that outlasts it. Any tier: every tier mutes already.
    if (!session.admin) {
        out("Only a full admin can make or unmake chat moderators.");
        return;
    }
    if (words.size() < 2) {
        out("Usage: " + verb + " <username> [username...] | <search>");
        return;
    }
    // By account name, online or not, as mute is, or by a search. Never
    // by nameplate.
    CommandAccounts found;
    if (!targets(1, granting ? "make them chat moderators" : "take chat moderator from them", found,
                 nullptr)) {
        return;
    }
    std::vector<std::string> lines;
    int changed = 0;
    for (const std::string& userId : found.ids) {
        const Account* seen = std::as_const(server.database_).findUserById(userId);
        if (seen == nullptr) continue;
        if (seen->chatModerator == granting) {
            lines.push_back(seen->username +
                            (granting ? " is already a chat moderator." : " is not a chat moderator."));
            continue;
        }
        Account* account = server.database_.findUserById(userId);
        account->chatModerator = granting;
        account->chatModeratorBy = granting ? session.username : std::string();
        server.database_.markDirty();
        ++changed;
        std::printf("[admin] %s %s %s\n", session.username.c_str(),
                    granting ? "made a chat moderator of" : "took chat moderator from",
                    account->username.c_str());
        bool online = false;
        for (auto& [id, other] : server.sessions_) {
            if (!other.authenticated() || other.userId != account->id) continue;
            online = true;
            net::Connection* peer = server.listener_.find(id);
            if (peer == nullptr) continue;
            // The catalog's leading byte is where the client learns it, and
            // what shows or hides the /mod rows in its autocomplete.
            server.sendSkinCatalog(other, *peer);
            server.sendSystem(
                *peer, granting ? "<span style=\"color: #6eff6e;\">You are now a chat "
                                  "moderator. You can delete messages, mute and unmute "
                                  "players and edit the chat filter. Type /mod to see how.</span>"
                                : "<span style=\"color: #ff8866;\">You are no longer a chat "
                                  "moderator.</span>");
        }
        const std::string standing =
            account->adminActive() ? " (as an admin, they moderate chat already)" : "";
        lines.push_back((granting ? "Made " + account->username + " a chat moderator"
                                  : "Took chat moderator from " + account->username) +
                        standing + (online ? "." : " (offline)."));
    }
    if (lines.size() == 1) {
        out(lines[0]);
        return;
    }
    outEach(lines);
    out((granting
             ? "Made " + std::to_string(changed) + " of " +
                   plural(static_cast<int>(lines.size()), "account", "accounts") + " chat moderators."
             : "Took chat moderator from " + std::to_string(changed) + " of " +
                   plural(static_cast<int>(lines.size()), "account", "accounts") + "."));
}

// List the moderators.
// Time O(strings * bytes + rows * bytes + T), space O(strings + bytes + S) (amortized).
void GameServer::AdminCommand::listMods() {
    std::vector<std::string> rows;
    for (const std::string& username : server.database_.usernames()) {
        const Account* account = std::as_const(server.database_).findUser(username);
        if (account == nullptr || !account->chatModerator) continue;
        rows.push_back(account->username +
                       (account->chatModeratorBy.empty()
                            ? std::string()
                            : " \xE2\x80\x94 made by " + account->chatModeratorBy) +
                       (server.sessionForUser(account->username) != nullptr ? ", online" : ""));
    }
    if (rows.empty()) {
        out("There are no chat moderators. grant_mod <username> makes one.");
        return;
    }
    out("Chat moderators (" + std::to_string(rows.size()) + "):");
    for (const std::string& row : rows)
        out("  " + row);
}

// Remove all active mutes.
// Time O(strings + bytes + T), space O(bytes + S).
void GameServer::AdminCommand::unmuteAll() {
    // Every account, online or not: the flag lives on the account and a
    // mute that survived because its owner was logged out is not lifted.
    int lifted = 0;
    for (const std::string& name : server.database_.usernames()) {
        // Read through the const lookup first: the mutable one drops the
        // row's cached text, and every account would be re-serialised.
        const Account* seen = std::as_const(server.database_).findUser(name);
        if (seen == nullptr || !seen->muted) continue;
        Account* account = server.database_.findUser(name);
        account->muted = false;
        account->mutedAtMillis = 0;
        account->mutedUntilMillis = 0;
        account->mutedBy.clear();
        server.noteMute(*account, session, false, true);
        ++lifted;
        Session* holder = server.sessionForUser(account->username);
        if (holder == nullptr) continue;
        if (net::Connection* peer = server.listener_.find(holder->connection)) {
            server.sendSystem(*peer, "<span style=\"color: #6eff6e;\">You have been unmuted and "
                                     "can send chat messages again.</span>");
        }
    }
    if (lifted == 0) {
        out("Nobody is muted.");
        return;
    }
    server.database_.markDirty();
    out("Unmuted " + plural(lifted, "account", "accounts") + ".");
}

// Show the player's mute history.
// Time O(n^3 + T), space O(n^2 + S) (amortized).
void GameServer::AdminCommand::muteHistory() {
    // Who muted and unmuted whom, and when: tier 1's and the owner's, as
    // a record of what the other tiers and the moderators did. Read off
    // the accounts through the const lookup, so looking writes nothing.
    if (lacks(AdminPower::MuteHistory)) return;
    if (words.size() > 2) {
        out("Usage: mute_history [username]");
        return;
    }
    const std::int64_t now = server.database_.nowMillis();
    // "boss (tier 2)", with the name it goes by now if it has changed.
    // Look up the actor.
    // Callback time O(bytes), space O(bytes).
    const auto actor = [&](const Account::MuteEvent& event) {
        std::string name = event.by.empty() ? std::string("Unknown") : event.by;
        if (!event.byId.empty()) {
            const Account* still = std::as_const(server.database_).findUserById(event.byId);
            if (still != nullptr && still->username != event.by) {
                name += " (now " + still->username + ")";
            }
        }
        std::string standing = event.standing;
        if (event.all) standing += standing.empty() ? "unmute_all" : ", unmute_all";
        return standing.empty() ? name : name + " (" + standing + ")";
    };
    // Read the event time.
    // Callback time O(bytes), space O(bytes).
    const auto when = [&](std::int64_t at) {
        return at != 0 ? utcTimestamp(at) + " (" + agoLabel(now - at) + ")"
                       : std::string("at an unknown time");
    };
    // " for 10m" after a timed mute.
    // Callback time O(1), space O(1).
    const auto span = [](const Account::MuteEvent& event) {
        return event.forMillis != 0 ? " for " + mute_time::label(event.forMillis) : std::string();
    };
    constexpr std::size_t kShown = 30;

    if (words.size() == 2) {
        const Account* account = std::as_const(server.database_).findUser(words[1]);
        if (account == nullptr) {
            out("No account named \"" + words[1] + "\" exists.");
            return;
        }
        const std::vector<Account::MuteEvent>& history = account->muteHistory;
        if (history.empty()) {
            out(account->username + " has never been muted or unmuted" +
                (account->muted
                     ? " since mutes were recorded (muted now" +
                           (account->mutedBy.empty() ? std::string() : " by " + account->mutedBy) + ")."
                     : "."));
            return;
        }
        out("Mute history of " + account->username + " (" +
            (account->muted ? "muted now" : "not muted now") + "), oldest first:");
        const std::size_t from = history.size() > kShown ? history.size() - kShown : 0;
        if (from > 0) out("  ... and " + std::to_string(from) + " earlier");
        for (std::size_t i = from; i < history.size(); ++i) {
            const Account::MuteEvent& event = history[i];
            out("  " + when(event.atMillis) + " \xE2\x80\x94 " +
                (event.muted ? "muted" + span(event) + " by " : std::string("unmuted by ")) +
                actor(event));
        }
        return;
    }

    // No name: the newest across every account, online or not.
    struct Row {
        std::int64_t at;
        std::string text;
    };
    std::vector<Row> rows;
    for (const std::string& name : server.database_.usernames()) {
        const Account* account = std::as_const(server.database_).findUser(name);
        if (account == nullptr) continue;
        for (const Account::MuteEvent& event : account->muteHistory) {
            rows.push_back(
                {event.atMillis, when(event.atMillis) + " \xE2\x80\x94 " + account->username +
                                     (event.muted ? " muted" + span(event) + " by "
                                                  : std::string(" unmuted by ")) +
                                     actor(event)});
        }
    }
    if (rows.empty()) {
        out("No mutes or unmutes have been recorded.");
        return;
    }
    // Compare rows for sorting.
    // Callback time O(1), space O(1).
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.at < b.at; });
    out("Recent mutes and unmutes, oldest first (mute_history <username> for one account):");
    const std::size_t from = rows.size() > kShown ? rows.size() - kShown : 0;
    if (from > 0) out("  ... and " + std::to_string(from) + " earlier");
    for (std::size_t i = from; i < rows.size(); ++i)
        out("  " + rows[i].text);
}

} // namespace flix
