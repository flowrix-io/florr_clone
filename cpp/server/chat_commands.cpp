// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"
#include <unordered_set>
#include "server/systems/spawning.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

#include "server/account_search.h"
#include "server/bot_identity.h"
#include "server/chat_moderation.h"
#include "server/guilds.h"
#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "shared/game/constants.h"
#include "shared/game/mute_time.h"

namespace flix {
using namespace command;

namespace {
constexpr const char* kMutedNotice =
    "<span style=\"color: #ff8866;\">You are muted and cannot send chat messages.</span>";
constexpr const char* kUnknownCommand =
    "Unknown command. Available commands: /biome, /level-from-string, /loadout-from-string";
} // namespace

// Send the system.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendSystem(net::Connection& connection, const std::string& text) {
    sendChatTo(connection, net::ChatChannel::System, "System", text);
}

// Check the effective admin.
// Time O(1), space O(1) (expected).
bool GameServer::effectiveAdmin(const Session& session) const {
    return session.admin || tempAdmins_.count(session.connection) != 0;
}

// Get the admin tier.
// Time O(1), space O(1) (expected).
int GameServer::adminTier(const Session& session) const {
    // Permanent permissions take priority over temporary grants.
    if (session.admin) return session.adminTier;
    const auto grant = tempAdmins_.find(session.connection);
    return grant != tempAdmins_.end() ? grant->second.tier : kNotAnAdmin;
}

// Check the admin may.
// Time O(1), space O(1).
bool GameServer::adminMay(const Session& session, AdminPower power) const {
    return adminTierAllows(adminTier(session), power);
}

// Check the speaker muted.
// Time O(bytes + frames), space O(bytes).
bool GameServer::speakerMuted(const Session& session, net::Connection& connection) {
    // The mutable lookup would invalidate the cached account on every message.
    const Account* account = std::as_const(database_).findUser(session.username);
    if (account == nullptr) return false;
    // Every way of talking to another player asks here, so a guest has none.
    if (account->guest) {
        sendSystem(connection, "<span style=\"color: #ff8866;\">Guest accounts cannot chat. Pick a "
                               "username in the Account menu to talk.</span>");
        return true;
    }
    if (!account->muted) return false;
    const std::int64_t now = database_.nowMillis();
    if (account->muteExpired(now)) {
        liftExpiredMute(session.username);
        return false;
    }
    if (account->mutedUntilMillis != 0) {
        sendSystem(connection, "<span style=\"color: #ff8866;\">You are muted and cannot send chat "
                               "messages for another " +
                                   mute_time::label(account->mutedUntilMillis - now) + ".</span>");
        return true;
    }
    sendSystem(connection, kMutedNotice);
    return true;
}

// Clear a timed mute that has run out, and tell its player.
// Time O(sessions * bytes + bytes), space O(bytes).
void GameServer::liftExpiredMute(const std::string& username) {
    const Account* seen = std::as_const(database_).findUser(username);
    if (seen == nullptr || !seen->muteExpired(database_.nowMillis())) return;
    Account* account = database_.findUser(username);
    account->muted = false;
    account->mutedAtMillis = 0;
    account->mutedUntilMillis = 0;
    account->mutedBy.clear();
    database_.markDirty();
    if (Session* holder = sessionForUser(account->username)) {
        if (net::Connection* peer = listener_.find(holder->connection)) {
            sendSystem(*peer, "<span style=\"color: #6eff6e;\">Your mute has ended. You can send "
                              "chat messages again.</span>");
        }
    }
}

// Lift the timed mutes of the players who are on, once a second. Anyone
// offline has theirs lifted the first time it is asked about.
// Time O(sessions * bytes + T), space O(bytes + S).
void GameServer::stepMutes(double nowMillis) {
    if (nowMillis < nextMuteCheckMillis_) return;
    nextMuteCheckMillis_ = nowMillis + 1000.0;
    const std::int64_t now = database_.nowMillis();
    std::vector<std::string> over;
    for (const auto& entry : sessions_) {
        const Session& session = entry.second;
        if (!session.authenticated()) continue;
        const Account* account = std::as_const(database_).findUserById(session.userId);
        if (account != nullptr && account->muteExpired(now)) over.push_back(account->username);
    }
    for (const std::string& name : over)
        liftExpiredMute(name);
}

// Check the chat moderator.
// Time O(bytes), space O(1).
bool GameServer::chatModerator(const Session& session) const {
    // Look up permissions for each command so revocations take effect immediately.
    const Account* account = database_.findUserById(session.userId);
    return account != nullptr && account->chatModerator;
}

// Check the chat moderates.
// Time O(bytes), space O(1).
bool GameServer::chatModerates(const Session& session) const {
    return effectiveAdmin(session) || chatModerator(session);
}

// Get the mute standing.
// Time O(bytes), space O(bytes) (expected).
std::string GameServer::muteStanding(const Session& session) const {
    if (!effectiveAdmin(session)) return "chat moderator";
    std::string standing = adminTierLabel(adminTier(session));
    if (!session.admin) {
        const auto grant = tempAdmins_.find(session.connection);
        if (grant != tempAdmins_.end()) standing += ", lent by " + grant->second.grantedBy;
    }
    return standing;
}

// Note the mute.
// Time O(bytes + entries), space O(bytes).
void GameServer::noteMute(Account& account, const Session& session, bool muted, bool all,
                          std::int64_t forMillis) const {
    Account::MuteEvent event;
    event.atMillis = database_.nowMillis();
    event.muted = muted;
    event.by = session.username;
    event.byId = session.userId;
    event.standing = muteStanding(session);
    event.all = all;
    event.forMillis = forMillis;
    account.noteMute(std::move(event));
}

// Set the muted.
// Time O(bytes + T), space O(bytes + S).
bool GameServer::setMuted(const Session& session, const std::string& username, bool muting,
                          std::string& said, std::int64_t forMillis) {
    // A mute that ran out while its player was away is no mute.
    liftExpiredMute(username);
    const bool admin = effectiveAdmin(session);
    // Straight to the account, so an offline player can be muted too: the
    // flag is persisted and outlives the session. By account name alone: a
    // nameplate is not a name anyone owns (see resolveCommandTarget). Read
    // first: the mutable lookup drops the row's cached text, which a refusal
    // has no reason to.
    const Account* seen = std::as_const(database_).findUser(username);
    if (seen == nullptr) {
        said = "No account named \"" + username + "\" exists." +
               (admin ? " Use list-players to see online players." : "");
        return false;
    }
    // Muting a full admin is refused, so a temporary grantee cannot silence
    // the admin who lent them the console, nor a moderator the admins. A
    // banned admin holds no admin standing, this immunity included.
    if (muting && seen->adminActive()) {
        said = seen->username + " is a full admin and cannot be muted.";
        return false;
    }
    if (!admin) {
        // A moderator acts on players. Their own mute is another moderator's
        // or an admin's to lift, and moderators answer to the admins, not to
        // each other.
        if (seen->id == session.userId) {
            said = muting ? "You cannot mute yourself." : "You cannot unmute yourself.";
            return false;
        }
        if (seen->chatModerator) {
            said = seen->username + " is a chat moderator. Only an admin can " +
                   (muting ? "mute" : "unmute") + " a moderator.";
            return false;
        }
    }
    // A mute given again with a time, or a timed one given again without,
    // replaces the one that stands.
    const bool retimed = muting && seen->muted && (forMillis != 0 || seen->mutedUntilMillis != 0);
    if (seen->muted == muting && !retimed) {
        said = seen->username + " is already " + (muting ? "muted." : "not muted.");
        return false;
    }
    Account* account = database_.findUser(username);
    account->muted = muting;
    account->mutedAtMillis = muting ? database_.nowMillis() : 0;
    account->mutedBy = muting ? session.username : std::string();
    account->mutedUntilMillis = muting && forMillis != 0 ? account->mutedAtMillis + forMillis : 0;
    noteMute(*account, session, muting, false, muting ? forMillis : 0);
    database_.markDirty();
    const std::string span =
        muting && forMillis != 0 ? " for " + mute_time::label(forMillis) : std::string();
    std::printf("[chat] %s (%s) %s %s%s\n", session.username.c_str(), muteStanding(session).c_str(),
                muting ? "muted" : "unmuted", account->username.c_str(), span.c_str());

    Session* holder = sessionForUser(account->username);
    if (holder != nullptr) {
        if (net::Connection* peer = listener_.find(holder->connection)) {
            sendSystem(*peer, muting ? std::string("<span style=\"color: #ff8866;\">You have been "
                                                   "muted by ") +
                                           (admin ? "an admin" : "a moderator") +
                                           (span.empty()
                                                ? std::string(" and can no longer send chat messages.")
                                                : span + ". You cannot send chat messages until then.") +
                                           "</span>"
                                     : "<span style=\"color: #6eff6e;\">You have been unmuted and "
                                       "can send chat messages again.</span>");
        }
    }
    said = std::string(muting ? "Muted " : "Unmuted ") + account->username + span +
           (holder != nullptr ? "." : " (offline).");
    return true;
}

// Ban an account from the game, or lift its ban.
// Time O(sessions * bytes + T), space O(bytes + S).
bool GameServer::setBanned(const Session& session, const std::string& username, bool banning,
                           std::string& said) {
    // Read off the session each time, whatever the client that sent this
    // believes. A full admin's act, as ban_admin and grant_mod are: a console
    // lent for one life must not lock an account out for good.
    if (!session.admin) {
        said = "Only a full admin can ban or unban players.";
        return false;
    }
    const Account* seen = std::as_const(database_).findUser(username);
    if (seen == nullptr) {
        said = "No account named \"" + username + "\" exists.";
        return false;
    }
    if (seen->id == session.userId) {
        said = "You cannot ban yourself.";
        return false;
    }
    // Downward only, as ban_admin is.
    if (seen->admin && seen->adminTier <= adminTier(session)) {
        said = seen->username + " is " + adminTierLabel(seen->adminTier) +
               ". You can only ban admins of a lower tier than your own.";
        return false;
    }
    if (seen->banned == banning) {
        said = seen->username + (banning ? " is already banned." : " is not banned.");
        return false;
    }
    Account* account = database_.findUser(username);
    account->banned = banning;
    account->bannedAtMillis = banning ? database_.nowMillis() : 0;
    account->bannedBy = banning ? session.username : std::string();
    database_.markDirty();
    const std::string name = account->username;
    const std::string userId = account->id;
    std::printf("[admin] %s (%s) %s %s\n", session.username.c_str(),
                adminTierLabel(adminTier(session)).c_str(), banning ? "banned" : "unbanned",
                name.c_str());
    bool online = false;
    if (banning) {
        // Every way in it holds, then every socket signed into it: as a
        // logout does (handleLogout), which saves the flower first.
        database_.revokeSessionsForUser(name);
        for (auto& [id, other] : sessions_) {
            if (!other.authenticated() || other.userId != userId) continue;
            online = true;
            signOut(other);
            if (net::Connection* peer = listener_.find(id)) {
                sendAuthResult(*peer, net::AuthStatus::SessionExpired, "", "", kBannedReason);
            }
        }
    }
    // Not lost to a crash before the next persist.
    database_.maybeSave(monotonicMillis());
    said = std::string(banning ? "Banned " : "Unbanned ") + name +
           (banning && !online ? " (offline)." : ".");
    return true;
}

// Check the command accounts.
// Time O(n^2 + T), space O(bytes + words + S) (amortized).
bool GameServer::commandAccounts(const std::vector<std::string>& words, std::size_t from,
                                 CommandAccounts& out, std::string& error) {
    out = CommandAccounts{};
    std::vector<std::string> given;
    for (std::size_t i = from; i < words.size(); ++i) {
        if (lowerCase(words[i]) == "--confirm") {
            out.confirmed = true;
        } else {
            given.push_back(words[i]);
        }
    }
    // A username is letters, digits and underscores, so a word with any of
    // these can only be a search's: the whole line is one, as the database
    // editor's box would read it. Plain words stay exact names -- a typo in
    // one must not become "every name holding it".
    // Check whether the entry contains a search operator.
    // Callback time O(bytes), space O(1).
    const bool search = std::any_of(given.begin(), given.end(), [](const std::string& word) {
        return word.find_first_of(":<>=") != std::string::npos;
    });
    std::unordered_set<std::string> seen;
    // Add the next entry.
    // Callback time O(bytes), space O(1) (expected, amortized).
    const auto add = [&](const Account& account) {
        if (!seen.insert(account.id).second) return;
        out.ids.push_back(account.id);
        out.names.push_back(account.username);
    };
    if (!search) {
        for (const std::string& name : given) {
            const Account* account = std::as_const(database_).findUser(name);
            if (account == nullptr) {
                error = "No account named \"" + name + "\" exists. Nothing was changed.";
                return false;
            }
            add(*account);
        }
        return true;
    }
    for (const std::string& word : given)
        out.search += (out.search.empty() ? "" : " ") + word;
    account_search::Query query;
    if (!account_search::parse(out.search, content(), query, error)) return false;
    for (const AccountSearchHit& hit : searchAccounts(query))
        add(*hit.account);
    if (out.ids.empty()) {
        error = "No account matches \"" + out.search + "\". Nothing was changed.";
        return false;
    }
    return true;
}

// Grant the admin.
// Time O(bytes + T), space O(bytes + S).
bool GameServer::grantAdmin(const std::string& sessionToken, const std::string& requiredUsername) {
    // Which account this is, the database says, from a credential the server
    // issued: the token the page's own client holds. Never a name, which is a
    // string a player chose and anyone can type.
    if (sessionToken.empty()) return false;
    const Database::Session* record = database_.resolveSession(sessionToken);
    if (record == nullptr) return false;
    // Copied out: `record` points into the session table.
    const std::string userId = record->userId;
    Account* account = database_.findUserById(userId);
    if (account == nullptr) return false;
    if (!requiredUsername.empty() && lowerCase(account->username) != lowerCase(requiredUsername)) {
        return false;
    }
    return setLocalAdmin(sessionToken, true);
}

// Set the local admin.
// Time O(sessions * bytes + T), space O(bytes + S).
bool GameServer::setLocalAdmin(const std::string& sessionToken, bool enabled) {
    // This is an in-process hook for the single-file offline build, not a wire
    // handler. The credential was issued by this server and identifies the
    // current account; no username, nameplate or client-supplied target can
    // aim the change at somebody else.
    if (sessionToken.empty()) return false;
    const Database::Session* record = database_.resolveSession(sessionToken);
    if (record == nullptr) return false;
    const std::string userId = record->userId;
    Account* account = database_.findUserById(userId);
    if (account == nullptr) return false;

    if (enabled) {
        account->admin = true;
        account->adminTier = std::min(account->adminTier, kTopAdminTier);
        account->adminBanned = false;
        account->adminBannedAtMillis = 0;
        account->adminBannedBy.clear();
    } else {
        account->admin = false;
    }
    // In memory until the next periodic save, or sooner when the page goes
    // away and its pagehide handler flushes the embedded database to browser
    // storage.
    database_.markDirty();

    // The session carries its own copy of the flag, taken at login: without
    // this the toggle would not be real until the player logged in again. Every
    // connection signed into the account, by its id -- one account has one
    // live session (replaceOtherSessions), so this is that one.
    for (auto& [id, session] : sessions_) {
        if (!session.authenticated() || session.userId != userId) continue;
        session.admin = enabled;
        session.adminTier = account->adminTier;
        if (!enabled) {
            if (session.controlling != 0) {
                endControl(session, "Control ended: local admin access was disabled.", true);
            }
            session.adminDbUnlockedFor.clear();
        }
        net::Connection* connection = listener_.find(id);
        if (connection == nullptr) continue;
        // The same resend a temporary grant does, and for the same reason: the
        // catalog's leading flag is where the client learns its standing, and
        // it is what un-hides the /admin rows in the command autocomplete.
        sendSkinCatalog(session, *connection);
        // With the database editor's key, where the key is a fixed one -- the
        // offline page's, the one caller of this, and the one place a player
        // has no file to read it out of. `/admin db` says it too; the key in a
        // server's file is never said (see the editor's branch of the console).
        if (enabled) {
            const std::string editor =
                config_.fixedAdminDbKey.empty()
                    ? std::string()
                    : " The database editor's key here is " + escapedMarkup(config_.fixedAdminDbKey) +
                          ": /admin db " + escapedMarkup(config_.fixedAdminDbKey) + ".";
            sendSystem(*connection, "<span style=\"color: #ffb74d;\">Admin enabled for this "
                                    "local account. Use /admin &lt;command&gt; or /help." +
                                        editor + "</span>");
        } else {
            sendSystem(*connection, "<span style=\"color: #ffb74d;\">Admin disabled for this "
                                    "local account.</span>");
        }
    }
    return true;
}

// Grant the local petal.
// Time O(bytes + T), space O(bytes + S).
bool GameServer::grantLocalPetal(const std::string& sessionToken, const std::string& petalId,
                                 Rarity rarity, int count) {
    // The same gate as setLocalAdmin: the account is the database's answer for
    // a credential this server minted, never a name.
    if (sessionToken.empty() || petalId.empty() || count < 1) return false;
    // An id, not a phrase: what creationId() makes, and nothing that could
    // read as another item type's prefix.
    for (const char c : petalId) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    const Database::Session* record = database_.resolveSession(sessionToken);
    if (record == nullptr) return false;
    const std::string userId = record->userId;
    if (database_.findUserById(userId) == nullptr) return false;
    database_.addItem(userId, rarity, "petal_" + petalId, std::min(count, kMaxStackCount));
    database_.markDirty();
    return true;
}

// Revoke the temporary admin.
// Time O(T), space O(S) (including shTempAdminEnded() and endControl()).
void GameServer::revokeTempAdmin(net::ConnectionId id) {
    if (tempAdmins_.erase(id) == 0) return;
    Session* session = sessionFor(id);
    // The grant is the gateway's, and so is telling its holder.
    if (shard_) {
        shTempAdminEnded(id);
        if (session != nullptr && session->controlling != 0) {
            endControl(*session, "Control ended: your temporary admin access ended.", true);
        }
        return;
    }
    if (session == nullptr) return;
    // A flower steered on the strength of the grant goes back to its player
    // with it, now rather than at the next tick's check: the grant is what the
    // control was lent on. Only control the grantee HOLDS -- being steered by
    // somebody else has nothing to do with their own console.
    if (session->controlling != 0) {
        endControl(*session, "Control ended: your temporary admin access ended.", true);
    }
    // The client learns its admin standing from the skin catalog's leading
    // flag, and that flag is what un-hides the admin rows in its command
    // autocomplete. Resending it is how a revoked console disappears from the
    // grantee's screen rather than lingering until their next login.
    if (net::Connection* connection = listener_.find(id)) sendSkinCatalog(*session, *connection);
}

// Restate the admin standing.
// Time O(sessions * bytes + T), space O(S).
void GameServer::restateAdminStanding(const Account& account, const std::string& notice) {
    // Every connection signed into the account, by its id, as grantAdmin
    // walks them.
    for (auto& [id, session] : sessions_) {
        if (!session.authenticated() || session.userId != account.id) continue;
        session.admin = account.adminActive();
        session.adminTier = account.adminTier;
        // As a revoked grant does: control was taken on the standing that is
        // gone.
        if (!session.admin && session.controlling != 0) {
            endControl(session, "Control ended: your admin permissions were banned.", true);
        }
        // And the editor's key was typed by an admin who could use the editor,
        // which a ban or a demotion past tier 2 says this one cannot now: every
        // op re-checks, and an unban or promotion asks for the key again.
        if (!adminMay(session, AdminPower::GivePetals)) session.adminDbUnlockedFor.clear();
        net::Connection* connection = listener_.find(id);
        if (connection == nullptr) continue;
        // The catalog's leading flag is the client's standing: it closes the
        // admin panels and hides the /admin rows, or brings them back.
        sendSkinCatalog(session, *connection);
        sendSystem(*connection, notice);
    }
}

// Resolve the command target.
// Time O(sessions * bytes + bots * bytes), space O(bytes).
bool GameServer::resolveCommandTarget(const std::string& identifier, CommandTarget& out) {
    const std::string key = lowerCase(trimmed(identifier));
    if (key.empty()) return false;

    // Account name first: it is the spelling an admin types, it is unique, and
    // the server holds it -- no client chooses it.
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (!session.playing()) continue;
        if (lowerCase(session.username) != key) continue;
        out = {session.entity, &session, session.username};
        return true;
    }
    // On the gateway of a sharded game everybody in the world is on some
    // server; a command run here reaches the session and the account.
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (!playingElsewhere(session) || lowerCase(session.username) != key) continue;
        out = {NULL_ENTITY, &session, session.username};
        return true;
    }

    // Then a bot, by nameplate: bots own no account, so the name is all there
    // is to type, and teleporting them is half of what the console is for.
    // Bots ONLY. A person's nameplate is any twenty printable bytes their
    // client sent, and anyone may wear anyone's: matched here, a flower named
    // after a player who is offline or on the title screen would take the
    // grant, the give or the control meant for that player. resolveSquadTarget
    // draws the same line.
    for (const Bot& bot : bots_) {
        if (bot.entity == NULL_ENTITY || !world_.isAlive(bot.entity)) continue;
        if (lowerCase(bot.name) != key) continue;
        out = {bot.entity, nullptr, bot.name};
        return true;
    }
    return false;
}

// Teleport the entity.
// Time O(n), space O(bytes).
void GameServer::teleportEntity(Entity entity, Vec2 position, bool playTransition) {
    if (!world_.isAlive(entity)) return;
    if (Transform* transform = world_.tryGet<Transform>(entity))
        transform->position = terrain_->settled(position, transform->realm);
    // Cancel the old impulse so the player lands without sliding.
    if (Motion* motion = world_.tryGet<Motion>(entity)) motion->velocity = {0, 0};
    if (Knockback* knockback = world_.tryGet<Knockback>(entity)) *knockback = Knockback{};
    // The normal snapshot carries the new position. This message triggers the iris effect.
    if (playTransition) sendTeleported(entity);
}

// Run a command entered in chat.
// Time O(messageBytes + T), space O(messageBytes + S) (including the selected handler).
bool GameServer::handleChatCommand(Session& session, net::Connection& connection,
                                   const std::string& message) {
    // A slash command must never reach public chat, even if we don't recognize it.
    if (message.empty() || message[0] != '/') return false;

    const std::string verb = verbOf(message);
    const std::string argument = argumentOf(message);
    // Append the next result.
    // Callback time O(bytes + frames), space O(bytes).
    const auto out = [&](const std::string& text) { sendSystem(connection, text); };

    if (verb == "/shop" || verb == "/order") {
        out("Visit Mr. Bee near Garden spawn to open the marketplace and orders.");
        return true;
    }
    if (verb == "/casino") {
        out("Gambling has been removed.");
        return true;
    }
    if (verb == "/rot-speed") {
        constexpr const char* usage =
            "Use /rot-speed &lt;value&gt; from 0 (0.75 rad/s) to 1 (2.5 rad/s).";
        double fraction = 0;
        if (!argument.empty() &&
            (!parseNumber(argument, fraction) || !setPetalSpinFraction(session, fraction))) {
            out(usage);
            return true;
        }
        char reply[64];
        std::snprintf(reply, sizeof reply, "Base petal rotation speed is %g rad/s.",
                      basePetalSpinRate(session.petalSpinFraction));
        out(argument.empty() ? std::string(reply) + " " + usage : reply);
        return true;
    }

    if (handleChannelCommand(session, connection, verb, argument)) return true;
    if (handleFriendCommand(session, connection, verb, argument)) return true;

    // Accept both /squad invite and /squad-invite.
    if (verb == "/squad" || verb.rfind("/squad-", 0) == 0) {
        const std::vector<std::string> words = splitWords(message);
        std::string sub;
        std::size_t firstArgument = 1;
        if (verb == "/squad") {
            sub = words.size() > 1 ? lowerCase(words[1]) : std::string();
            firstArgument = 2;
        } else {
            sub = verb.substr(std::string("/squad-").size());
        }
        runSquadCommand(session, connection, sub,
                        words.size() > firstArgument ? words[firstArgument] : std::string());
        return true;
    }

    if (verb == "/admin" || verb == "/cmd") {
        if (!effectiveAdmin(session)) {
            // Explain the restriction to banned admins without exposing the console to players.
            const Account* own = std::as_const(database_).findUserById(session.userId);
            if (own != nullptr && own->admin && own->adminBanned) {
                out("You are banned from using admin permissions.");
                return true;
            }
            // The one thing in the console that is a moderator's too.
            if (lowerCase(trimmed(argument)) == "sac_here" && chatModerator(session)) {
                out(laySacrificeHere(session));
                return true;
            }
            // Keep the console hidden from ordinary accounts.
            out("Command does not exist.");
            return true;
        }
        if (argument.empty()) {
            out(kUnknownCommand);
            return true;
        }
        runAdminCommand(session, connection, argument);
        return true;
    }

    if (verb == "/mod") {
        if (!chatModerates(session)) {
            out("Command does not exist.");
            return true;
        }
        runModCommand(session, connection, argument);
        return true;
    }

    if (verb.rfind("/guild", 0) == 0) {
        runGuildCommand(session, connection, verb, argument);
        return true;
    }
    if (!handleInfoCommand(session, connection, verb, argument)) out(kUnknownCommand);
    return true;
}

} // namespace flix
