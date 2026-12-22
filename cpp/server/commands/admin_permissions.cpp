// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/commands/admin_command.h"

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/admin_db_key.h"
#include "server/guilds.h"

namespace flix {
using namespace command;

// Grant temporary admin access.
// Time O(bytes + T), space O(bytes + S) (expected).
void GameServer::AdminCommand::temporaryAdmin() {
    const bool granting = verb == "grant_admin";
    // The console is lent, not given: only a database-flagged admin hands
    // grants out or takes them back, so a grantee cannot extend the loan.
    if (!session.admin) {
        out("Only a full admin can grant or revoke admin access.");
        return;
    }
    if (words.size() != 2 && !(granting && words.size() == 3)) {
        out(granting ? "Usage: grant_admin <username> [tier 1-4]  (default: your own tier, "
                       "or 1 from the owner)"
                     : "Usage: revoke_admin <username>");
        return;
    }
    // Lent at the lender's own tier unless a lower one is named, and never
    // a higher one: a grant must not reach what its lender cannot. The
    // owner lends tier 1 at most: ownership is never lent.
    const int ownTier = server.adminTier(session);
    int tier = std::max(ownTier, kTopAdminTier);
    if (words.size() == 3 && (!parseInteger(words[2], tier) || !validAdminTier(tier))) {
        out(invalidTier(words[2]));
        return;
    }
    if (tier < ownTier) {
        out("You are a tier " + std::to_string(ownTier) + " admin, so you can grant tier " +
            std::to_string(ownTier) + " to " + std::to_string(kBottomAdminTier) + " only.");
        return;
    }
    CommandTarget target;
    if (!server.resolveCommandTarget(words[1], target) || target.session == nullptr) {
        out("Player \"" + words[1] +
            "\" not found. Use list-players to see available "
            "players.");
        return;
    }
    const std::string grantId = std::to_string(target.session->connection);
    net::Connection* peer = server.listener_.find(target.session->connection);
    if (granting) {
        if (target.session->admin) {
            out(target.name + " is already a full admin.");
            return;
        }
        // A banned admin's session holds no standing, so the test above
        // passes them; a grant would be the way round the ban.
        const Account* held = std::as_const(server.database_).findUserById(target.session->userId);
        if (held != nullptr && held->adminBanned) {
            out(target.name + " is banned from admin permissions. unban_admin lifts it.");
            return;
        }
        if (server.tempAdmins_.count(target.session->connection) != 0) {
            out(target.name + " already has a temporary admin grant.");
            return;
        }
        server.tempAdmins_[target.session->connection] = {
            session.username, static_cast<double>(server.database_.nowMillis()), tier};
        if (peer != nullptr) {
            // Resent so the grantee's own client learns it is admin and
            // stops hiding the /admin rows in its command autocomplete.
            server.sendSkinCatalog(*target.session, *peer);
            server.sendSystem(*peer, "<span style=\"color: #ffb74d;\">You have been granted tier " +
                                         std::to_string(tier) +
                                         " admin commands until you respawn. Use /admin "
                                         "&lt;command&gt; or /help.</span>");
        }
        out("Granted temporary admin to " + target.name + " (" + grantId + ") at tier " +
            std::to_string(tier) + " until they respawn.");
        audit("granted temporary tier " + std::to_string(tier) + " admin to " + target.name);
        return;
    }
    if (server.tempAdmins_.count(target.session->connection) == 0) {
        out(target.name + " has no temporary admin grant.");
        return;
    }
    server.revokeTempAdmin(target.session->connection);
    if (peer != nullptr) {
        server.sendSystem(*peer, "<span style=\"color: #ff8866;\">Your temporary admin access has "
                                 "been revoked.</span>");
    }
    out("Revoked temporary admin from " + target.name + " (" + grantId + ").");
}

// Apply an administrative ban.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::adminBan() {
    const bool banning = verb == "ban_admin";
    // A database admin's act, as grant_admin is: a console lent for one
    // life does not reach the standing of the admins who lend them.
    if (!session.admin) {
        out("Only a full admin can ban or unban admins.");
        return;
    }
    if (words.size() != 2) {
        out("Usage: " + verb + " <username>");
        return;
    }
    // By account name, online or not, as mute is: the ban is on the
    // account and outlives the session. Never by nameplate.
    Account* account = server.database_.findUser(words[1]);
    if (account == nullptr) {
        out("No account named \"" + words[1] + "\" exists.");
        return;
    }
    if (!account->admin) {
        out(account->username + " is not a full admin. A temporary grant is taken back with "
                                "revoke_admin.");
        return;
    }
    // Downward only: a higher tier (a smaller number) over a lower one.
    // Nobody reaches their own tier, themselves included, so the owner is
    // banned by nobody, tier 1 only by the owner, and tier 4 bans nobody.
    const int ownTier = server.adminTier(session);
    if (account->adminTier <= ownTier) {
        out("You can only " + std::string(banning ? "ban" : "unban") +
            " admins of a lower tier than your own (" + adminTierLabel(ownTier) + "). " +
            account->username + " is " + adminTierLabel(account->adminTier) + ".");
        return;
    }
    if (account->adminBanned == banning) {
        out(account->username + (banning ? " is already banned from admin permissions."
                                         : " is not banned from admin permissions."));
        return;
    }
    account->adminBanned = banning;
    account->adminBannedAtMillis = banning ? server.database_.nowMillis() : 0;
    account->adminBannedBy = banning ? session.username : std::string();
    server.database_.markDirty();
    // The echo reaches the sender alone, so the log is the one record.
    std::printf("[admin] %s %s %s (tier %d)\n", session.username.c_str(),
                banning ? "banned" : "unbanned", account->username.c_str(), account->adminTier);
    const bool online = server.sessionForUser(account->username) != nullptr;
    server.restateAdminStanding(*account,
                                banning ? "<span style=\"color: #ff8866;\">You have been banned from "
                                          "using admin permissions by a higher-tier admin.</span>"
                                        : "<span style=\"color: #6eff6e;\">Your admin permissions "
                                          "have been restored.</span>");
    const std::string who = account->username + " (tier " + std::to_string(account->adminTier) + ")";
    out((banning ? "Banned " + who + " from admin permissions"
                 : "Unbanned " + who + ": admin permissions restored") +
        (online ? "." : " (offline)."));
}

// Change a player's admin tier.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::changeAdminTier() {
    // ban_admin's rules, in both directions: a full admin moves an admin
    // of a lower tier, up to their own tier and no further, or down to the
    // bottom. So nobody moves themselves, a peer or anyone above them, and
    // nobody hands out a tier they do not hold. The owner moves tier 1
    // admins, and promotes to tier 1 at most: ownership is not a tier.
    const bool raising = verb == "promote_admin";
    const std::string doing = raising ? "promote" : "demote";
    if (!session.admin) {
        out("Only a full admin can " + doing + " admins.");
        return;
    }
    if (words.size() != 2 && words.size() != 3) {
        out("Usage: " + verb + " <username> [tier]  (default: one tier " + (raising ? "up" : "down") +
            ")");
        return;
    }
    // Moves an admin, never makes or unmakes one: who holds the flag is
    // still decided on the server's own machine (admin_db.cpp).
    Account* account = server.database_.findUser(words[1]);
    if (account == nullptr) {
        out("No account named \"" + words[1] + "\" exists.");
        return;
    }
    if (!account->admin) {
        out(account->username + " is not a full admin. A temporary grant's tier is chosen "
                                "with grant_admin.");
        return;
    }
    const int ownTier = server.adminTier(session);
    const int from = account->adminTier;
    if (from <= ownTier) {
        out("You can only " + doing + " admins of a lower tier than your own (" +
            adminTierLabel(ownTier) + "). " + account->username + " is " + adminTierLabel(from) + ".");
        return;
    }
    if (!raising && from == kBottomAdminTier && words.size() == 2) {
        out(account->username + " is already tier " + std::to_string(kBottomAdminTier) +
            ", the bottom tier.");
        return;
    }
    // And the top, for the owner's one step up from tier 1: that step would
    // land on the owner's rank, which is not a tier anyone is promoted to.
    if (raising && from == kTopAdminTier && words.size() == 2) {
        out(account->username + " is already tier " + std::to_string(kTopAdminTier) +
            ", the top tier. Server owner is set only in the database file on the server.");
        return;
    }
    int to = raising ? from - 1 : from + 1;
    if (words.size() == 3 && (!parseInteger(words[2], to) || !validAdminTier(to))) {
        out(invalidTier(words[2]));
        return;
    }
    if (raising && to < ownTier) {
        out("You can promote up to your own tier (tier " + std::to_string(ownTier) + ") only.");
        return;
    }
    if (raising ? to >= from : to <= from) {
        out(account->username + " is already tier " + std::to_string(from) + "; " + verb + " only " +
            (raising ? "raises" : "lowers") + " a tier.");
        return;
    }
    // A ban is lifted first, by whoever may: raised while barred, the
    // admin could land on a tier the banner can no longer reach. Lowered,
    // they stay in reach, so a demotion does not wait for it.
    if (raising && account->adminBanned) {
        out(account->username + " is banned from admin permissions. unban_admin lifts it "
                                "first.");
        return;
    }
    account->adminTier = to;
    server.database_.markDirty();
    std::printf("[admin] %s %s %s from tier %d to tier %d\n", session.username.c_str(),
                raising ? "promoted" : "demoted", account->username.c_str(), from, to);
    const bool online = server.sessionForUser(account->username) != nullptr;
    server.restateAdminStanding(*account, std::string("<span style=\"color: ") +
                                              (raising ? "#6eff6e" : "#ff8866") + ";\">You have been " +
                                              (raising ? "promoted" : "demoted") + " to tier " +
                                              std::to_string(to) + " admin.</span>");
    out(std::string(raising ? "Promoted " : "Demoted ") + account->username + " from tier " +
        std::to_string(from) + " to tier " + std::to_string(to) + (online ? "." : " (offline)."));
}

// Rename the selected player.
// Time O(sessions * bytes + T), space O(bytes + S).
void GameServer::AdminCommand::rename() {
    // Tier 1 and the owner (server/admin_tiers.h). By account name, online
    // or not, as mute is: the name is the account's, not the session's.
    if (lacks(AdminPower::RenameAccounts)) return;
    if (words.size() != 3) {
        out("Usage: " + verb + " <username> <new username>");
        return;
    }
    const Account* account = std::as_const(server.database_).findUser(words[1]);
    if (account == nullptr) {
        out("No account named \"" + words[1] + "\" exists.");
        return;
    }
    const std::string userId = account->id;
    const std::string oldName = account->username;
    const std::string& requested = words[2];
    if (requested == oldName) {
        out(oldName + " is already named that.");
        return;
    }
    // Another admin only from above, as ban_admin and kill reach them:
    // a rename is a way to make one admin read as somebody else. The
    // tier is the account's for a database admin, or a temporary grant's
    // on the session holding it. Renaming yourself is always yours.
    if (userId != session.userId) {
        int theirTier = kNotAnAdmin;
        if (account->admin) {
            theirTier = account->adminTier;
        } else if (const Session* holder = server.sessionForUser(oldName)) {
            theirTier = server.adminTier(*holder);
        }
        if (account->admin && !session.admin) {
            out(oldName + " is a full admin. Only a full admin can rename one.");
            return;
        }
        const int ownTier = server.adminTier(session);
        if (theirTier != kNotAnAdmin && theirTier <= ownTier) {
            out("You can only rename admins of a lower tier than your own (" + adminTierLabel(ownTier) +
                "). " + oldName + " is " + adminTierLabel(theirTier) + ".");
            return;
        }
    }
    // Every rule a player's own pick is held to -- shape, the chat filter,
    // the guest names, a name another account holds in any case -- and a
    // guest stays a guest, free to pick its own name once still.
    std::string reason;
    if (!server.database_.renameUser(userId, requested, reason, /*keepGuest=*/true)) {
        out("Could not rename " + oldName + ": " + reason);
        return;
    }
    const std::string newName = std::as_const(server.database_).findUserById(userId)->username;
    audit("renamed the account " + oldName + " to " + newName + " (" + userId + ")");
    // Before carryAccountRename moves the session onto the new name.
    const bool online = server.sessionForUser(oldName) != nullptr;
    server.carryAccountRename(userId, oldName, newName);
    if (userId != session.userId) {
        for (auto& [id, peerSession] : server.sessions_) {
            if (!peerSession.authenticated() || peerSession.userId != userId) continue;
            if (net::Connection* peer = server.listener_.find(peerSession.connection)) {
                server.sendSystem(*peer, "<span style=\"color: #ffcc66;\">An admin changed your "
                                         "username to " +
                                             escapedMarkup(newName) + ".</span>");
            }
        }
    }
    out("Renamed " + oldName + " to " + newName + (online ? "." : " (offline)."));
}

// Open the database editor.
// Time O(bytes + frames), space O(bytes).
void GameServer::AdminCommand::databaseEditor() {
    // The database flag, as grant_admin checks it: the editor resets
    // passwords and rewrites any record, which a console lent for one life
    // must not reach.
    if (!session.admin) {
        out("Only a full admin can open the database editor.");
        return;
    }
    // And a tier that may give petals: the editor writes any bag, which
    // would be the way round `give` for every tier that may not.
    if (!server.adminMay(session, AdminPower::GivePetals)) {
        out("Tier " + std::to_string(server.adminTier(session)) +
            " admins cannot open the database editor: it can write any player's petals "
            "(tiers 1-" +
            std::to_string(lowestTierWith(AdminPower::GivePetals)) + " only).");
        return;
    }
    // And the key, which only the server's machine knows (it is in a file
    // beside the database): an admin account alone is not the database.
    // See server/admin_db_key.h.
    //
    // Except where the key is FIXED, which only the offline page makes it:
    // the same string in every copy of the page, written in its source --
    // public by construction -- and that page has no file anybody opens.
    // So it is said right here, in the answers that ask for it. The key in
    // a server's file is never said: being able to read that machine's
    // files is the whole of what it proves.
    const std::string fixedKey = server.config_.fixedAdminDbKey;
    const std::string whereTheKeyIs = fixedKey.empty()
                                          ? std::string(" The key is in ") + admin_db::kKeyFileName +
                                                ", beside the database on the server."
                                          : " This server's key is fixed: " + fixedKey + ".";
    if (words.size() < 2) {
        out("Usage: db <key> [username]." + whereTheKeyIs);
        return;
    }
    // Read again on every attempt, so a key changed in the file is the key
    // from the next attempt on, with no restart.
    std::string key = fixedKey;
    if (key.empty()) {
        std::string error;
        if (!admin_db::readKeyFile(server.adminDbKeyPath_, key, error)) {
            std::printf("[admin] database editor locked: %s\n", error.c_str());
            out(std::string("The database editor is locked: ") + admin_db::kKeyFileName +
                " on the server is missing or unusable. The server log says why.");
            return;
        }
    }
    if (!admin_db::keyMatches(words[1], key)) {
        std::printf("[admin] wrong database editor key from %s\n", session.username.c_str());
        out("Wrong database editor key." + (fixedKey.empty() ? std::string() : whereTheKeyIs));
        return;
    }
    session.adminDbUnlockedFor = session.userId;
    server.sendAdminDbOpen(connection, words.size() >= 3 ? words[2] : std::string());
    out(words.size() >= 3 ? "Opened the database editor on " + words[2] + "."
                          : std::string("Opened the database editor."));
}

// List the admins.
// Time O(items * bytes + strings * bytes + T), space O(bytes + strings + S) (amortized).
void GameServer::AdminCommand::listAdmins() {
    // Temporary grants, and banned admins. Permanent admins in good
    // standing are a database flag, not a thing with a lifetime, and
    // listing them here would read as if they were about to expire.
    const double now = static_cast<double>(server.database_.nowMillis());
    if (server.tempAdmins_.empty()) {
        out("No temporary admin grants are active.");
    } else {
        out("Temporary admins (" + std::to_string(server.tempAdmins_.size()) + "):");
        for (const auto& [id, grant] : server.tempAdmins_) {
            const Session* holder = server.sessionFor(id);
            const std::string name = holder != nullptr ? holder->username : "Unknown";
            out(name + " (" + std::to_string(id) + ") \xE2\x80\x94 tier " + std::to_string(grant.tier) +
                ", granted by " + grant.grantedBy + ", " +
                std::to_string(static_cast<long>((now - grant.grantedAtMillis) / 1000)) + "s ago");
        }
    }
    std::vector<std::string> banned;
    for (const std::string& username : server.database_.usernames()) {
        // The const lookup, as delete_guests reads.
        const Account* account = std::as_const(server.database_).findUser(username);
        if (account == nullptr || !account->admin || !account->adminBanned) continue;
        banned.push_back(
            account->username + " \xE2\x80\x94 " + adminTierLabel(account->adminTier) + ", banned by " +
            (account->adminBannedBy.empty() ? std::string("Unknown") : account->adminBannedBy) +
            (account->adminBannedAtMillis != 0
                 ? ", " + agoLabel(static_cast<std::int64_t>(now) - account->adminBannedAtMillis)
                 : std::string()));
    }
    if (!banned.empty()) {
        out("Banned admins (" + std::to_string(banned.size()) + "):");
        for (const std::string& row : banned)
            out("  " + row);
    }
}

} // namespace flix
