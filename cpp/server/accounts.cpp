// Signing in and out: registration (guests included), login, resuming a saved
// session, password and username changes, logout, and the one-session rule.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <cstdio>
#include <utility>
#include <vector>

#include "server/collection_ranks.h"
#include "server/game_server_internal.h"
#include "server/guilds.h"
#include "server/text.h"
#include "shared/game/daily_reward.h"
#include "shared/game/skin_format.h"

namespace flix {

namespace {

/// Every petal copy the account holds, by ladder rung: the bag, plus the worn
/// loadout -- which, live, is out of the bag (playerTree puts it back only when
/// the row is written). What the daily petal's odds are read from. Read only.
/// Get the daily reward totals.
/// Time O(n^2), space O(bytes).
DailyRewardTotals dailyRewardTotals(const PlayerRecord& record) {
    DailyRewardTotals totals{};
    constexpr char kPetalPrefix[] = "petal_";
    for (int i = 0; i < kLadderRarityCount; ++i) {
        const Json& bucket = record.inventory[std::string(raritySaveKey(static_cast<Rarity>(i)))];
        if (!bucket.isObject()) continue;
        for (const std::string& key : bucket.keys()) {
            if (key.rfind(kPetalPrefix, 0) != 0) continue;
            totals[static_cast<std::size_t>(i)] += PlayerRecord::stackCount(bucket[key]);
        }
    }
    for (const std::optional<StoredItem>& slot : record.loadout) {
        if (!slot || slot->petalType.empty()) continue;
        const int tier = rarityIndex(slot->rarity);
        if (tier < kLadderRarityCount) totals[static_cast<std::size_t>(tier)] += 1;
    }
    return totals;
}

/// The wire's answer for each way createUser refuses. Every refusal used to go
/// out as UsernameTaken, which the client reads as "that account exists, log
/// in instead" -- so a name the format rules refused sent an auto-login rig
/// off to sign in to an account that was never made.
/// Get the refusal status.
/// Time O(1), space O(1).
net::AuthStatus refusalStatus(CreateStatus status) {
    switch (status) {
        case CreateStatus::UsernameInvalid:
            return net::AuthStatus::UsernameInvalid;
        case CreateStatus::UsernameTaken:
            return net::AuthStatus::UsernameTaken;
        case CreateStatus::PasswordInvalid:
            return net::AuthStatus::PasswordInvalid;
        // "Made" with no account to show for it is no account either.
        case CreateStatus::Ok:
        case CreateStatus::ServerError:
            break;
    }
    return net::AuthStatus::ServerError;
}

} // namespace

// Send the authentication result.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendAuthResult(net::Connection& connection, net::AuthStatus status,
                                const std::string& token, const std::string& username,
                                const std::string& reason) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::AuthResult));
    w.u8(static_cast<std::uint8_t>(status));
    w.str(token);
    w.str(username);
    w.str(reason);
    connection.send(w);
}

// Spend the login budget.
// Time O(bytes + frames), space O(bytes).
bool GameServer::spendLoginBudget(Session& session, net::Connection& connection) {
    if (spend(session.loginAttemptsAllowed)) return true;
    sendAuthResult(connection, net::AuthStatus::RateLimited, "", "",
                   "Too many attempts. Wait a moment.");
    return false;
}

// Join the game as the selected player.
// Time O(bytes + items + T), space O(bytes + S).
void GameServer::signInAs(Session& session, const std::string& userId, const std::string& username,
                          const std::string& token) {
    // A socket still in the world leaves it first, its body saved into the
    // account it belonged to -- this one again, or another (see leaveWorld).
    leaveWorld(session);
    // As leaveWorld does, when the world is on other servers -- and with no
    // flower out, the socket belongs back at the gateway's own port.
    if (gateway_) {
        gwRedirect(session, 0);
        gwRelease(session);
    }
    releaseOnAccountChange(session, userId);
    replaceOtherSessions(session, userId, token);
    if (session.userId != userId) {
        session.receivedChat.clear();
        session.checkpoint = {};
    }
    session.userId = userId;
    session.username = username;
    session.petalSpinFraction = 1.0;
    // Assigned whether or not the lookup lands, and never left as it was: a
    // flag left on this socket by whoever was signed in on it before must not
    // ride along -- not even into an account that socket has just made.
    const Account* account = std::as_const(database_).findUserById(userId);
    session.admin = account != nullptr && account->adminActive();
    session.adminTier = account != nullptr ? account->adminTier : kTopAdminTier;
    session.token = token.empty() ? database_.createSession(userId, username) : token;
    session.stage = SessionStage::Authenticated;
}

// Find the welcome signed in the selected area.
// Time O(T), space O(S) (including sendAuthResult() and sendDailyStreak()).
void GameServer::welcomeSignedIn(Session& session, net::Connection& connection) {
    sendAuthResult(connection, net::AuthStatus::Ok, session.token, session.username, "");
    sendDailyStreak(session, connection);
    sendFullProfile(session, connection);
    sendSkinCatalog(session, connection);
    sendGuildState(session, connection);
    sendFriendsState(session, connection);
    sendChatHistory(session, connection);
    sendTrialProgress(session, &connection);
    sendAchievements(session, connection);
    // The maze the server is playing, which the title screen's picker colours
    // its Maze button by. The server picked it at boot (plus any admin
    // change), so the client's own clock can disagree.
    sendMazeInfo(connection);
    // Last: a player whose socket dropped a moment ago goes straight back into
    // the flower that has been waiting for them.
    adoptParkedSession(session, connection);
}

// Create a player account.
// Time O(T), space O(S) (including spendLoginBudget() and accountAddressHash()).
void GameServer::handleRegister(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string username = reader.str();
    const std::string password = reader.str();
    if (!reader.ok()) return;

    if (!spendLoginBudget(session, connection)) return;

    // An admin's block on every kind of account (`/admin block_signups`),
    // first, so a blocked address is not coached through the name rules only
    // to be refused at the end, and spends none of its buckets.
    const std::string addressHash = database_.accountAddressHash(addressKey(session.clientAddress));
    if (database_.signupsBlocked(addressHash)) {
        sendAuthResult(connection, net::AuthStatus::RateLimited, "", "",
                       "New accounts cannot be made from this network. Log in instead.");
        return;
    }

    // The database's own rules -- the one copy, which createUser applies again
    // below -- so this answer and that one cannot disagree.
    std::string reason;
    if (!Database::validUsername(username, reason, database_.chatTerms())) {
        sendAuthResult(connection, net::AuthStatus::UsernameInvalid, "", "", reason);
        return;
    }
    if (!Database::validPassword(password, reason)) {
        sendAuthResult(connection, net::AuthStatus::PasswordInvalid, "", "", reason);
        return;
    }

    // Below the format checks, so mistyping a password does not cost one of the
    // three accounts an address gets: those checks are pure string work and are
    // already bounded by the per-session budget above. Above the bcrypt hash and
    // the database write, which are the work an unlimited registration endpoint
    // hands an attacker.
    if (!spendRegistration(session, connection, addressHash)) return;

    const CreateResult result = database_.createUser(username, password, addressHash);
    if (!result.ok() || !result.account) {
        sendAuthResult(connection, refusalStatus(result.status), "", "", result.reason);
        return;
    }
    beginNewAccount(session, connection, *result.account);
}

// Create a guest account.
// Time O(bytes + T), space O(bytes + S).
void GameServer::handleRegisterGuest(Session& session, net::Connection& connection) {
    // A guest IS an account -- a row in the file, a starter kit, a name on the
    // leaderboard -- so it is held to everything Register is, the per-socket
    // budget and the address limits both. Making guests cheaper than accounts
    // would only move the nine thousand spam accounts to this door.
    if (!spendLoginBudget(session, connection)) return;
    const std::string addressHash = database_.accountAddressHash(addressKey(session.clientAddress));
    // An admin's block (`/admin block_guests`, or `/admin block_signups`,
    // which bars named accounts too), before the limits so a blocked address
    // does not also spend their buckets. The client falls back to its login
    // form on any guest refusal.
    if (database_.guestCreationBlocked(addressHash) || database_.signupsBlocked(addressHash)) {
        sendAuthResult(connection, net::AuthStatus::RateLimited, "", "",
                       "Guest accounts cannot be made from this network. Log in instead.");
        return;
    }
    if (!spendRegistration(session, connection, addressHash)) return;

    const CreateResult result = database_.createGuest(addressHash);
    if (!result.ok() || !result.account) {
        sendAuthResult(connection, net::AuthStatus::ServerError, "", "",
                       result.reason.empty() ? "Could not make a guest account." : result.reason);
        return;
    }
    beginNewAccount(session, connection, *result.account);
}

// Spend the registration.
// Time O(bytes + T), space O(S).
bool GameServer::spendRegistration(const Session& session, net::Connection& connection,
                                   const std::string& addressHash) {
    // The session budget each caller spends first bounds one SOCKET; it does
    // not bound one client, which can hang up and dial again for a fresh
    // allowance. These limits are keyed on the address instead, and outlive
    // any one connection -- and the address's standing, which sizes them, is
    // read from the accounts it made, so they outlive a restart too.
    const std::string address = addressKey(session.clientAddress);
    const LimitVerdict verdict = accountLimits_.spendRegistration(
        address,
        // Check whether registration is allowed.
        // Callback time O(T), space O(1) (including creatorStanding()).
        [&] {
            const Database::CreatorStanding made =
                database_.creatorStanding(addressHash, kIdleWindowMillis, kStandingWindowMillis);
            return AddressStanding{made.idleToday, made.played};
        },
        monotonicMillis());
    if (verdict.allowed) return true;
    // The moment an address goes to the penalty box is always worth a line;
    // the refusals around it are throttled, so a flood is not also a log flood.
    if (verdict.newlyBlocked) {
        std::printf("[ABUSE] %s kept asking after being refused; no new accounts from it for "
                    "%d minutes\n",
                    address.c_str(), static_cast<int>(kBlockMillis / 60000));
    }
    const std::string line = accountLimits_.refusalLogLine(address, verdict.scope, monotonicMillis());
    if (!line.empty()) std::printf("%s\n", line.c_str());
    sendAuthResult(connection, net::AuthStatus::RateLimited, "", "", verdict.message);
    return false;
}

// Start new account.
// Time O(bytes + T), space O(bytes + S).
void GameServer::beginNewAccount(Session& session, net::Connection& connection,
                                 const Account& account) {
    // Copied: signing in saves the socket's old body, and `account` is a row
    // of the table that save writes to.
    signInAs(session, std::string(account.id), std::string(account.username), {});
    grantStarterKit(database_.progress(session.userId));
    database_.markDirty();
    welcomeSignedIn(session, connection);
}

// Sign in a player.
// Time O(bytes + T), space O(bytes + S).
void GameServer::handleLogin(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string username = reader.str();
    const std::string password = reader.str();
    if (!reader.ok()) return;

    if (!spendLoginBudget(session, connection)) return;
    // Same reasoning as handleRegister: a reconnect resets the session budget,
    // and every attempt costs this server a bcrypt verify.
    const std::string address = addressKey(session.clientAddress);
    const LimitVerdict verdict = accountLimits_.spendLoginAttempt(address, monotonicMillis());
    if (!verdict.allowed) {
        sendAuthResult(connection, net::AuthStatus::RateLimited, "", "", verdict.message);
        return;
    }

    if (!database_.verifyPassword(username, password)) {
        // Deliberately the same answer for a wrong password and an unknown
        // account: distinguishing them tells an attacker which names exist.
        sendAuthResult(connection, net::AuthStatus::BadCredentials, "", "",
                       "Invalid username or password");
        return;
    }

    const Account* account = database_.findUser(username);
    if (!account) {
        sendAuthResult(connection, net::AuthStatus::ServerError, "", "", "Account could not be read.");
        return;
    }
    // A player who signed in is not what the limit is for.
    accountLimits_.refundLoginAttempt(address);
    // Said only to somebody who has the password.
    if (account->banned) {
        sendAuthResult(connection, net::AuthStatus::BadCredentials, "", "", kBannedReason);
        return;
    }

    signInAs(session, std::string(account->id), std::string(account->username), {});
    welcomeSignedIn(session, connection);
}

// Resume a saved session.
// Time O(bytes + T), space O(bytes + S).
void GameServer::handleResume(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string token = reader.str();
    if (!reader.ok()) return;

    // On the login budget like every other way in. A token cannot be guessed,
    // but each resume is answered with the whole welcome -- Profile, skin
    // catalogue, guild, chat backlog -- and unbudgeted, one socket replaying
    // its own token could ask for that as fast as it could send.
    if (!spendLoginBudget(session, connection)) return;

    const Database::Session* record = database_.resolveSession(token);
    if (!record) {
        sendAuthResult(connection, net::AuthStatus::SessionExpired, "", "", "Please log in again.");
        return;
    }
    if (const Account* account = std::as_const(database_).findUserById(record->userId);
        account != nullptr && account->banned) {
        sendAuthResult(connection, net::AuthStatus::SessionExpired, "", "", kBannedReason);
        return;
    }

    // Copied out before the other sessions are signed out: that saves their
    // bodies into the database, and `record` points into it.
    signInAs(session, std::string(record->userId), std::string(record->username), token);
    welcomeSignedIn(session, connection);
}

// Send the change password result.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendChangePasswordResult(net::Connection& connection, bool ok,
                                          const std::string& token, const std::string& reason) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::ChangePasswordResult));
    w.boolean(ok);
    w.str(token);
    w.str(reason);
    connection.send(w);
}

// Handle the request for a password change.
// Time O(bytes + T), space O(bytes + S).
void GameServer::handleChangePassword(Session& session, net::Connection& connection,
                                      ByteReader& reader) {
    const std::string current = reader.str();
    const std::string next = reader.str();
    if (!reader.ok()) return;

    // WHOSE password this is comes from the session and from nowhere else. A
    // username on the wire would make this an endpoint for changing another
    // account's password, and an anonymous socket has no account to name.
    if (!session.authenticated() || session.username.empty()) {
        sendChangePasswordResult(connection, false, "", "You are not signed in.");
        return;
    }

    // An admin account's password is never changed in game (setPassword says
    // why, and refuses it again), so it is refused before a bcrypt verify or
    // an attempt from the budget is spent finding that out. On the account's
    // flag, not the session's: a banned admin is locked all the same.
    if (const Account* own = std::as_const(database_).findUserById(session.userId);
        own != nullptr && own->admin) {
        sendChangePasswordResult(connection, false, "", Database::kAdminPasswordLocked);
        return;
    }

    // Held to the login budgets, both of them: this costs a bcrypt verify and
    // then a bcrypt hash, so it is strictly dearer than a login, and a wrong
    // `current` is a password guess like any other -- against an account whose
    // socket may have been left open on a shared machine. The per-session
    // budget bounds this connection; the per-address one outlives a reconnect.
    if (!spend(session.loginAttemptsAllowed)) {
        sendChangePasswordResult(connection, false, "", "Too many attempts. Wait a moment.");
        return;
    }
    const std::string address = addressKey(session.clientAddress);
    const LimitVerdict verdict = accountLimits_.spendLoginAttempt(address, monotonicMillis());
    if (!verdict.allowed) {
        sendChangePasswordResult(connection, false, "", verdict.message);
        return;
    }

    // An account whose owner was never told its password -- a guest's random
    // one -- has no current password to produce, so the session is the proof:
    // the token that opened it is the only credential the account has ever
    // had. Every other account proves itself again, because a socket left open
    // on a shared machine is exactly who must not be able to lock its owner out.
    const Account* account = std::as_const(database_).findUserById(session.userId);
    const bool proven = account != nullptr && !account->passwordChosen;
    if (!proven && !database_.verifyPassword(session.username, current)) {
        sendChangePasswordResult(connection, false, "", "Your current password is not correct.");
        return;
    }
    // Producing the current password is proof of the account, not a guess at
    // it, so it does not spend from the budget -- the same reason a successful
    // login refunds its attempt.
    accountLimits_.refundLoginAttempt(address);

    if (!proven && current == next) {
        // Refused rather than quietly accepted: the sessions below would be
        // revoked and the token reissued for a change that did not happen, so
        // the player would be signed out elsewhere for nothing.
        sendChangePasswordResult(connection, false, "", "That is already your password.");
        return;
    }

    std::string reason;
    if (!database_.setPassword(session.username, next, reason)) {
        sendChangePasswordResult(connection, false, "", reason);
        return;
    }

    // Every token the account had dies with the old password. That is most of
    // what changing one is for: a session somebody else is holding would
    // otherwise outlive it by up to thirty days, and a stolen token is the
    // case a player changes their password over. This connection's own token
    // is among them, so it is replaced in the same breath -- the socket stays
    // authenticated either way, because the stage is in memory rather than in
    // the token, but the client has to be holding a live one to resume with.
    database_.revokeSessionsForUser(session.username);
    session.token = database_.createSession(session.userId, session.username);

    // Rate-limited rather than immediate, and not left to the thirty-second
    // persist either: a player who changes a password and closes the game must
    // not find the old one still working, and a whole-file write per request
    // would be a stall anyone could ask for.
    database_.maybeSave(monotonicMillis());

    sendChangePasswordResult(connection, true, session.token, "");
    // The Account panel draws its form from the Profile's flags, and an account
    // that just chose its first password has a different form now.
    if (proven) sendProfile(session, connection);
}

// Send the set username result.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendSetUsernameResult(net::Connection& connection, bool ok,
                                       const std::string& username, const std::string& reason) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::SetUsernameResult));
    w.boolean(ok);
    w.str(username);
    w.str(reason);
    connection.send(w);
}

// Change the player's name.
// Time O(bytes + T), space O(bytes + S).
void GameServer::handleSetUsername(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string requested = trimmed(reader.str());
    if (!reader.ok()) return;

    // WHOSE name this is comes from the session, as a password change's does.
    if (!session.authenticated() || session.userId.empty()) {
        sendSetUsernameResult(connection, false, "", "You are not signed in.");
        return;
    }
    // On the login budget: every refusal says whether a name is free, and a
    // free loop of these is a free walk of the user table.
    if (!spend(session.loginAttemptsAllowed)) {
        sendSetUsernameResult(connection, false, "", "Too many attempts. Wait a moment.");
        return;
    }
    // A guest names itself once, and only a guest: the flag is the server's,
    // set when it made the account and cleared by the rename below, so
    // neither a registered account nor a guest that already chose can ask
    // again, whatever its name looks like.
    const Account* account = std::as_const(database_).findUserById(session.userId);
    if (account == nullptr || !account->guest) {
        sendSetUsernameResult(connection, false, "",
                              "Only a guest account can set its username, and only once.");
        return;
    }

    const std::string oldName = account->username;
    std::string reason;
    if (!database_.renameUser(session.userId, requested, reason)) {
        sendSetUsernameResult(connection, false, "", reason);
        return;
    }
    const std::string newName = database_.findUserById(session.userId)->username;
    std::printf("[ACCOUNT] guest %s is now %s\n", oldName.c_str(), newName.c_str());
    sendSetUsernameResult(connection, true, newName, "");
    carryAccountRename(session.userId, oldName, newName);
}

// Carry the account rename.
// Time O(n^2 + T), space O(n + S) (expected, amortized).
void GameServer::carryAccountRename(const std::string& userId, const std::string& oldName,
                                    const std::string& newName) {
    // The guild records name their members, and their leader, by account.
    const std::string oldKey = lowerCase(oldName);
    const std::string guildName = guildNameForUser(oldName);
    if (!guildName.empty()) {
        Json& guild = database_.rawTable("guilds")[guildName];
        if (isGuildLeader(guild, oldName)) {
            guild["leaderUsername"] = newName;
        }
        Json members = guild["memberUsernames"];
        Json renamed = Json::array();
        for (const Json& member : members.items()) {
            renamed.push(lowerCase(member.asString()) == oldKey ? Json(newName) : member);
        }
        guild["memberUsernames"] = std::move(renamed);
        database_.markDirty();
    }
    // An invitation is addressed to the name it was sent to.
    if (auto invite = guildInvites_.find(oldKey); invite != guildInvites_.end()) {
        guildInvites_[lowerCase(newName)] = invite->second;
        guildInvites_.erase(oldKey);
    }
    // A skin's author is a name, and authorship is what lets its author edit
    // and delete it -- so a skin left on the old name would belong to whoever
    // registers that name next. Read through storedTable first, so a player
    // who authored nothing costs the catalogue no rewrite.
    std::vector<std::string> authored;
    {
        const Json& catalog = database_.storedTable("customSkins");
        for (const std::string& id : catalog.keys()) {
            if (lowerCase(catalog[id]["author"].asString()) == oldKey) authored.push_back(id);
        }
    }
    if (!authored.empty()) {
        Json& catalog = database_.rawTable("customSkins");
        for (const std::string& id : authored)
            catalog[id]["author"] = newName;
        database_.markDirty();
        const Json& stored = database_.storedTable("customSkins");
        for (const std::string& id : authored) {
            CustomSkin skin = skinFromJson(stored[id]);
            fillTally(skin);
            broadcastSkin(skin);
        }
    }
    // The titan's memo of who holds what is a list of names; one of them may
    // be this one. Forgotten whole -- it is a cache, refilled on the next ask.
    universalHolders_.clear();

    // Every connection signed in to the account, and the body it plays: the
    // handle over the flower is the account's name, and so is the nameplate
    // when no flower name was typed. Viewers that already hold the flower
    // keep the name they were sent until it next enters their view.
    for (auto& [id, session] : sessions_) {
        if (!session.authenticated() || session.userId != userId) continue;
        session.username = newName;
        if (session.playing() && world_.isAlive(session.entity)) {
            if (PlayerAccount* body = world_.tryGet<PlayerAccount>(session.entity)) {
                body->handle = newName;
                body->username = session.nameplate();
            }
        }
        if (net::Connection* peer = listener_.find(session.connection)) {
            sendProfile(session, *peer);
        }
        if (const Squad* squad = squads_.forMember(squadIdOf(session))) {
            broadcastSquadUpdate(*squad);
        }
    }

    // Soon, not at the next periodic persist: the old name is free from this
    // moment, and a crash that brought it back would hand the player a name
    // somebody else may have taken in the meantime.
    database_.maybeSave(monotonicMillis());

    if (!guildName.empty()) {
        broadcastGuildRoster(std::as_const(database_).storedTable("guilds")[guildName]);
    }
}

// Change profile visibility.
// Time O(T), space O(S) (including findUserById() and sendProfile()).
void GameServer::handleSetProfileHidden(Session& session, net::Connection& connection,
                                        ByteReader& reader) {
    const bool hidden = reader.u8() != 0;
    if (!reader.ok()) return;
    // WHOSE card this is comes from the session, as a password change's does.
    if (!session.authenticated() || session.userId.empty()) return;
    const Account* stored = std::as_const(database_).findUserById(session.userId);
    if (stored == nullptr) return;
    // The mutable accessor marks the row for the journal, so it is taken only
    // when the value changes: a request for what is already stored writes
    // nothing.
    if (stored->profileHidden != hidden) {
        if (Account* account = database_.findUserById(session.userId)) {
            account->profileHidden = hidden;
        }
    }
    // Always answered, so a client whose request crossed another of its own
    // on the wire settles on what is actually stored.
    sendProfile(session, connection);
}

// Change whether other players' `/profile` shows this account's saved builds.
// Time O(T), space O(S) (including findUserById() and sendProfile()).
void GameServer::handleSetProfileShowsBuilds(Session& session, net::Connection& connection,
                                             ByteReader& reader) {
    const bool shown = reader.u8() != 0;
    if (!reader.ok()) return;
    if (!session.authenticated() || session.userId.empty()) return;
    const Account* stored = std::as_const(database_).findUserById(session.userId);
    if (stored == nullptr) return;
    // As SetProfileHidden: the mutable accessor (which journals the row) only
    // when the value changes, and always answered with what is stored.
    if (stored->profileShowsBuilds != shown) {
        if (Account* account = database_.findUserById(session.userId)) {
            account->profileShowsBuilds = shown;
        }
    }
    sendProfile(session, connection);
}

// End the player's session.
// Time O(sessions * bytes + T), space O(bytes + S).
void GameServer::handleLogout(Session& session) {
    // An anonymous socket has no account to log out of.
    if (!session.authenticated()) return;
    const std::string userId = session.userId;

    // Every token the account holds, not only this connection's. A logout
    // that left the others alive would leave a copy on a shared machine, or
    // one somebody lifted, good for up to thirty more days -- and "log out"
    // is the button a player reaches for in exactly that situation.
    database_.revokeSessionsForUser(session.username);
    signOut(session);

    // The tokens were only half of it: a connection that already resumed one
    // is authenticated in memory, not by the token, and would play on as the
    // account until it dropped. Each is signed out here and told so with the
    // answer a dead token gets, which is the one its client already knows
    // means "back to the login form".
    for (auto& [id, other] : sessions_) {
        if (id == session.connection || !other.authenticated() || other.userId != userId) continue;
        signOut(other);
        if (net::Connection* connection = listener_.find(id)) {
            sendAuthResult(*connection, net::AuthStatus::SessionExpired, "", "",
                           "This account was logged out elsewhere.");
        }
    }

    // Same reason as a password change: a revocation still waiting for the
    // thirty-second persist is undone by a crash inside that window.
    database_.maybeSave(monotonicMillis());
}

// Replace other sessions.
// Time O(sessions * bytes + T), space O(bytes + S).
void GameServer::replaceOtherSessions(const Session& incoming, const std::string& userId,
                                      const std::string& resumeToken) {
    // Two live connections on one account are two bodies playing one record:
    // each carries its own XP and stars and the later save wins, and one
    // person farming with several flowers at once is the multiboxing this
    // rule exists to stop. The NEWER sign-in wins, rather than the first
    // being defended: the player at the new tab is the one at the keyboard,
    // and a crashed tab whose socket has not timed out yet must not lock its
    // own owner out.
    //
    // No exemption for loopback. The browser server spared a pair of local
    // tabs, but everything nginx proxies arrives from loopback too, and the
    // peer this transport records carries no forwarding header to tell the
    // two apart -- an exemption here would switch the rule off in production.
    for (auto& [id, other] : sessions_) {
        if (id == incoming.connection || !other.authenticated() || other.userId != userId) continue;
        // A held session is not a second live connection: the sign-in that is
        // running takes it over (adoptParkedSession) once it is welcomed.
        if (other.parkedUntilMillis > 0) continue;
        net::Connection* connection = listener_.find(id);
        std::printf("[SESSION] %s signed in on connection %u; closing connection %u\n",
                    other.username.c_str(), static_cast<unsigned>(incoming.connection),
                    static_cast<unsigned>(id));

        // A browser can resume before the proxy reports the old socket's
        // close. Park the same session now so welcomeSignedIn can adopt its
        // flower just as if the close had arrived first. A separate login
        // still saves and removes the old body before reading the account.
        if (resumeToken.empty() || other.token != resumeToken || !parkSession(id)) {
            departSquad(other, nullptr, squadDisplayName(squadIdOf(other)));
            signOut(other);
        }

        if (connection) {
            ByteWriter w;
            w.u8(static_cast<std::uint8_t>(net::ServerMessage::SessionReplaced));
            w.str("You logged in from another tab or device.");
            connection->send(w);
            // Gracefully: the reason has to reach the client before the socket
            // goes, or all it sees is a drop -- which it would redial.
            connection->closeGracefully();
        }
    }
}

// End the current session.
// Time O(items + T), space O(S).
void GameServer::signOut(Session& session) {
    // The squad first, while the session still has the name the squad knows
    // it by: a squad is keyed by connection, and an anonymous socket left in
    // one would be handed to whoever signs in on it next, as a disconnect
    // never would. Callers that already departed (replaceOtherSessions, the
    // database editor's sign-out) make this a no-op.
    departSquad(session, listener_.find(session.connection), squadDisplayName(squadIdOf(session)));
    // A body in the world belongs to the account that is going away, so it
    // comes off first -- and with its progress saved, because a logout is a
    // deliberate exit, not a drop. Left alone it would be an orphan: a flower
    // nobody can steer and no account can persist. Taking it off is also what
    // ends any flower control this connection is part of, from either end:
    // control needs a body on both sides, and despawnPlayer lets go of it
    // through the back-references.
    dropBody(session);
    if (gateway_) {
        gwRedirect(session, 0);
        gwRelease(session);
    }
    revokeTempAdmin(session.connection);
    session.token.clear();
    session.receivedChat.clear();
    session.userId.clear();
    session.checkpoint = {};
    // Both of these gate later messages -- `admin` unlocks the console
    // commands, `username` is who the chat and the guild take this connection
    // for -- so an anonymous session must not keep either.
    session.username.clear();
    session.admin = false;
    session.adminTier = kTopAdminTier;
    session.adminArenaAdmitted = false;
    session.adminArenaHasReturn = false;
    session.adminArenaReturnChoice.clear();
    session.displayName.clear();
    // The client forgets the account with it, so the next Profile is whole.
    session.profileShadow = Session::ProfileShadow{};
    // Last: despawnPlayer() puts the stage back to Authenticated, and this is
    // what the socket actually is now.
    session.stage = SessionStage::Anonymous;
}

// Send the daily streak.
// Time O(bytes + T), space O(bytes + S).
void GameServer::sendDailyStreak(Session& session, net::Connection& connection) {
    const DailyStreakResult streak = database_.processDailyStreak(session.userId);

    // The day's petal, on the one login that claims the day and never on a
    // reconnect. Counted before it is granted: the odds are what the account
    // held when it logged in. Granted before the message goes, so the journal
    // has it before the client is told (Database::flushJournal).
    DailyRewardPetal petal;
    if (streak.newDay) {
        if (const PlayerRecord* record = database_.findProgress(session.userId)) {
            petal = rollDailyRewardPetal(dailyRewardTotals(*record), streak.streak, session.userId,
                                         streak.day, dailyRewardPool(content(), loot_->dropTables()));
        }
        if (petal.given()) {
            database_.addItem(session.userId, petal.rarity,
                              "petal_" + content().petal(petal.petalIndex).id, 1);
        }
    }

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::DailyStreak));
    w.u16(static_cast<std::uint16_t>(std::max(0, streak.streak)));
    w.boolean(streak.newDay);
    w.u16(static_cast<std::uint16_t>(std::max(0, streak.starsAwarded)));
    w.i64(streak.nextClaimAtMillis);
    w.i64(streak.streakExpiresAtMillis);
    // By id, not index: an index means nothing to a client on other content.
    w.str(petal.given() ? content().petal(petal.petalIndex).id : std::string());
    w.u8(static_cast<std::uint8_t>(petal.rarity));
    connection.send(w);
}

} // namespace flix
