// The chat command surface: everything a player can type that begins with '/'.
//
// This build used to have none. handleChat sanitised the line and broadcast
// it, so "/help" reached every player as the literal text "/help" and the
// command table the client offers in its autocomplete answered nothing at all.
//
// Three rules run through the whole file:
//
//  * A slash line is never broadcast. It is answered, refused, or reported
//    unknown. handleChatCommand returning true is what says "dealt with".
//
//  * A command the browser build had says what that build's server said for
//    it, word for word: those System lines were ported from src/server (gone
//    now; read it out of history at d47055a7, as CLAUDE.md describes). That
//    server joined a reply's lines with `<br/>` inside one message. Here the
//    console sends one message per line, the longer listings (/help,
//    /guild-info) still arrive as one message joined with `<br/>`, and the
//    client parses the markup either way (shared/game/markup.cpp). The verbs
//    this build added -- the boss timers, the bot and squad reports,
//    spawn_npc, control, announce, the dashboard and the database editor among
//    them -- have wording of their own.
//
//  * A command this build has no counterpart for is simply not answered, the
//    way the reference leaves an unrecognised admin verb unanswered. It is not
//    told about, apologised for, or listed in /help.

#include "server/game_server.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "server/account_search.h"
#include "server/admin_db_key.h"
#include "server/auto_update.h"
#include "server/bot_identity.h"
#include "server/chat_moderation.h"
#include "server/crypto.h"
#include "server/game_server_internal.h"
#include "server/guilds.h"
#include "server/systems/npcs.h"
#include "server/systems/spawning.h"
#include "server/text.h"
#include "shared/game/prestige.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"
#include "shared/game/player_flags.h"
#include "shared/game/terrain.h"

namespace flix {

namespace {

/// Parses a decimal integer, whole-token. Returns false on anything with
/// trailing rubbish, so `spawn bee rare 10x` is a diagnostic rather than ten,
/// and on anything outside an int, which a narrowing cast would wrap into a
/// different number entirely (4294967297 is 1).
///
/// strtoll rather than stoll, here and in parseNumber: an emscripten build
/// never catches, so the throw stoll makes of "abc" or of a number past a long
/// long would end the program. strtoll reads exactly what stoll reads, and its
/// two failures are the two stoll threw for.
bool parseInteger(const std::string& text, int& out) {
    if (text.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const long long value = std::strtoll(text.c_str(), &end, 10);
    if (end == text.c_str() || errno == ERANGE) return false;
    const std::size_t used = static_cast<std::size_t>(end - text.c_str());
    if (used != text.size()) return false;
    if (value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max()) {
        return false;
    }
    out = static_cast<int>(value);
    return true;
}

bool parseNumber(const std::string& text, double& out) {
    if (text.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || errno == ERANGE) return false;
    const std::size_t used = static_cast<std::size_t>(end - text.c_str());
    if (used != text.size() || !std::isfinite(value)) return false;
    out = value;
    return true;
}

/// A whole-number amount as text, for the star balances and code values that
/// are doubles because the economy outgrew 32 bits (see PlayerProgress::stars)
/// but are always integral. std::to_string would print six decimal zeroes.
std::string wholeNumber(double value) {
    char buffer[40];
    std::snprintf(buffer, sizeof buffer, "%.0f", value);
    return buffer;
}

/// A coordinate has to fit the rectangle of the realm the body is in, and
/// nothing outside it is meaningful: the terrain has no tiles there, and a
/// body parked past the edge is invisible to the spawner's whole
/// neighbourhood pass. Refusing is better than clamping, because a typo'd
/// coordinate should be reported rather than silently turned into a corner.
///
/// THAT realm's rectangle -- a world map's own size, the arena square, the
/// maze -- never the overworld's: the arena and the maze are smaller than the
/// overworld and every other world map may be, so the overworld number would
/// admit a point the realm has no tiles for.
bool saneCoordinateIn(const Terrain& terrain, Realm realm, double x, double y) {
    const Rect bounds = terrain.realmBounds(realm);
    return std::isfinite(x) && std::isfinite(y) && x >= bounds.left() && y >= bounds.top() &&
           x <= bounds.right() && y <= bounds.bottom();
}

/// "0..W x 0..H", the span the refusal above is measured against.
std::string realmExtentText(const Terrain& terrain, Realm realm) {
    const Rect bounds = terrain.realmBounds(realm);
    return std::to_string(static_cast<long long>(bounds.left())) + ".." +
           std::to_string(static_cast<long long>(bounds.right())) + " x " +
           std::to_string(static_cast<long long>(bounds.top())) + ".." +
           std::to_string(static_cast<long long>(bounds.bottom()));
}

Realm realmOf(const World& world, Entity entity) {
    const Transform* transform = world.tryGet<Transform>(entity);
    return transform != nullptr ? transform->realm : Realm::Overworld;
}

/// Rarity by name, strictly -- unlike parseRarity(), which reads unknown text
/// as Common so a hand-edited save degrades instead of failing to load. A
/// typed command wants the typo reported.
bool parseRarityStrict(const std::string& text, Rarity& out) {
    const std::string key = lowerCase(text);
    for (int i = 0; i < kRarityCount; ++i) {
        // Admin commands call eternal "unique", as the database does
        // (kRaritySaveKeys); "eternal", the name players see, works too.
        if (key == kRarityNames[static_cast<std::size_t>(i)] ||
            key == kRaritySaveKeys[static_cast<std::size_t>(i)]) {
            out = static_cast<Rarity>(i);
            return true;
        }
    }
    return false;
}

/// A rarity as admin commands spell it: the database's own key, so eternal
/// reads "unique" here as it does in the save file.
const char* adminRarityName(Rarity rarity) { return raritySaveKey(rarity); }

std::string rarityList() {
    std::string out;
    for (int i = 0; i < kRarityCount; ++i) {
        if (i > 0) out += ", ";
        out += kRaritySaveKeys[static_cast<std::size_t>(i)];
    }
    return out;
}

/// The named cosmetic bits. `set_skin` takes a name from this list, "none",
/// or a raw bitmask, and its usage line is built from it exactly as the
/// reference builds its own.
struct SkinName {
    const char* name;
    std::uint32_t bit;
};
constexpr std::array<SkinName, 1> kSkinNames = {{{"Glitch", PlayerRenderGlitch}}};

std::string skinNameList(const char* separator) {
    std::string out;
    for (std::size_t i = 0; i < kSkinNames.size(); ++i) {
        if (i > 0) out += separator;
        out += kSkinNames[i].name;
    }
    return out;
}

std::string joined(const std::vector<std::string>& words, std::size_t from) {
    std::string out;
    for (std::size_t i = from; i < words.size(); ++i) {
        if (!out.empty()) out += ' ';
        out += words[i];
    }
    return out;
}

/// Everything after the first run of whitespace, trimmed. The argument of a
/// one-argument command, kept whole so a guild name or a notification message
/// may contain spaces.
std::string argumentOf(const std::string& line) {
    const std::size_t space = line.find_first_of(" \t");
    if (space == std::string::npos) return {};
    return trimmed(line.substr(space + 1));
}

/// `30`, `30s`, `5m`, `2h` -- the duration grammar `restart` and `update`
/// share. A bare number is SECONDS, which is what an operator typing
/// `restart 30` means; whitespace between the number and its unit is allowed
/// because the reference's own pattern allows it.
bool parseDurationMillis(const std::string& text, double& out) {
    std::size_t digits = 0;
    while (digits < text.size() && std::isdigit(static_cast<unsigned char>(text[digits]))) {
        ++digits;
    }
    if (digits == 0) return false;
    std::string unit = text.substr(digits);
    while (!unit.empty() && (unit.front() == ' ' || unit.front() == '\t')) unit.erase(0, 1);
    unit = lowerCase(unit);

    double scale = 0;
    if (unit.empty() || unit == "s" || unit == "sec" || unit == "secs") scale = 1000.0;
    else if (unit == "m" || unit == "min" || unit == "mins") scale = 60000.0;
    else if (unit == "h" || unit == "hr" || unit == "hrs") scale = 3600000.0;
    else return false;

    out = std::strtod(text.substr(0, digits).c_str(), nullptr) * scale;
    return true;
}

/// The reference prints byte counts as `(bytes / 1024).toFixed(1)` KB.
std::string kilobytes(std::size_t bytes) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.1f", static_cast<double>(bytes) / 1024.0);
    return buffer;
}

/// The verb: the first word, lower-cased.
std::string verbOf(const std::string& line) {
    const std::vector<std::string> words = splitWords(line);
    return words.empty() ? std::string() : lowerCase(words[0]);
}

std::string plural(int n, const char* singular, const char* many) {
    return std::to_string(n) + " " + (n == 1 ? singular : many);
}

/// "3m ago", "2h 5m ago", "just now" -- the browser build's own wording for
/// the last-active column.
std::string agoLabel(std::int64_t millis) {
    const long minutes = static_cast<long>(millis / 60000);
    if (minutes < 1) return "just now";
    if (minutes < 60) return std::to_string(minutes) + "m ago";
    return std::to_string(minutes / 60) + "h " + std::to_string(minutes % 60) + "m ago";
}

/// What is left on a boss clock: "ready", "12m 3s", or "1h 5m" past an hour.
std::string clockWaitLabel(double leftMillis) {
    if (leftMillis <= 0.0) return "ready";
    const long seconds = static_cast<long>(std::ceil(leftMillis / 1000.0));
    if (seconds < 3600) {
        return std::to_string(seconds / 60) + "m " + std::to_string(seconds % 60) + "s";
    }
    return std::to_string(seconds / 3600) + "h " + std::to_string(seconds % 3600 / 60) + "m";
}

/// The reference prints `new Date(createdAt).toLocaleString()`, which on its
/// servers is the en-US form. Same shape, from the same instant.
std::string localeTimestamp(std::int64_t millis) {
    const std::time_t seconds = static_cast<std::time_t>(millis / 1000);
    std::tm parts{};
    localtime_r(&seconds, &parts);
    char buffer[64];
    if (std::strftime(buffer, sizeof buffer, "%m/%d/%Y, %I:%M:%S %p", &parts) == 0) return {};
    return buffer;
}

/// "2026-11-26 14:03:09 UTC": one instant every admin reads the same, wherever
/// the server and they are.
std::string utcTimestamp(std::int64_t millis) {
    const std::time_t seconds = static_cast<std::time_t>(millis / 1000);
    std::tm parts{};
    gmtime_r(&seconds, &parts);
    char buffer[64];
    if (std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S UTC", &parts) == 0) return {};
    return buffer;
}

/// Eight characters of A-Z0-9, as the browser build minted them, so codes from
/// before and after the port look the same and paste into the same shop field.
///
/// From the token source, not a seeded Rng: a code is a bearer credential for
/// stars, and one seeded from the clock let anybody holding one code work out
/// the seed offline and list the codes minted after it.
std::string mintCode() {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::string code;
    code.reserve(8);
    while (code.size() < 8) {
        std::uint8_t byte = 0;
        crypto::secureRandom().bytes(&byte, 1);
        // 252 is the largest multiple of 36 a byte holds; drawing again above
        // it keeps every character equally likely.
        if (byte < 252) code.push_back(kAlphabet[byte % 36]);
    }
    return code;
}

/// grant_admin's and promote_admin's answer to a tier word that is not 1-4.
/// The owner's rank is not among them, and says where it is set instead.
std::string invalidTier(const std::string& word) {
    return "Invalid tier \"" + word + "\". A tier is a whole number from " +
           std::to_string(kTopAdminTier) + " (everything) to " +
           std::to_string(kBottomAdminTier) +
           ". Server owner is not a tier: it is set only in the database file on the server.";
}

/// The two lines several commands share, spelled once. The mute notice is
/// the reference's own coloured span, and every road a line takes to another
/// player sends it through GameServer::speakerMuted; the unknown-command line
/// names the commands its chat handler names, less the reference's two
/// API-key commands: only the browser server's HTTP API ever honoured those
/// keys, and this server has no such API to hand one to.
constexpr const char* kMutedNotice =
    "<span style=\"color: #ff8866;\">You are muted and cannot send chat messages.</span>";
constexpr const char* kUnknownCommand =
    "Unknown command. Available commands: /biome, /level-from-string, /loadout-from-string";
/// The `/mod` usage lines: the answer to a bare `/mod`, to a verb nothing
/// matches, and to a bare `/mod terms`.
constexpr const char* kModCommands =
    "Moderator commands: /mod mute <username>, /mod unmute <username>, /mod muted (who is "
    "muted), /mod afk <username> (send them an AFK check), /mod terms (the chat filter's "
    "terms). Open chat and select Delete beside a "
    "player message, then Confirm to remove it for everyone who received it.";
constexpr const char* kTermCommands =
    "/mod terms list (every term), /mod terms block <word> [word|start|anywhere], /mod terms "
    "unblock <word>, /mod terms allow <word> (let a word through that holds a blocked one), "
    "/mod terms unallow <word>, /mod terms check <text> (what the filter says of a line)";

/// The squad usage line, which is both the answer to a bare `/squad` and to a
/// subcommand nothing matches.
constexpr const char* kSquadCommands =
    "Squad commands: /squad-create [public|private], /squad-invite &lt;username&gt;, "
    "/squad-find-public, /squad-join &lt;squadId&gt;, /squad-public, /squad-private, "
    "/squad-accept, /squad-decline, /squad-leave, /squad-info";

} // namespace

// ---------------------------------------------------------------------------
// Plumbing
// ---------------------------------------------------------------------------

void GameServer::sendSystem(net::Connection& connection, const std::string& text) {
    sendChatTo(connection, net::ChatChannel::System, "System", text);
}

bool GameServer::effectiveAdmin(const Session& session) const {
    return session.admin || tempAdmins_.count(session.connection) != 0;
}

int GameServer::adminTier(const Session& session) const {
    // The database flag first: a full admin never holds a grant (grant_admin
    // refuses one), so there is no second tier to choose between.
    if (session.admin) return session.adminTier;
    const auto grant = tempAdmins_.find(session.connection);
    return grant != tempAdmins_.end() ? grant->second.tier : kNotAnAdmin;
}

bool GameServer::adminMay(const Session& session, AdminPower power) const {
    return adminTierAllows(adminTier(session), power);
}

bool GameServer::speakerMuted(const Session& session, net::Connection& connection) {
    // Through the const lookup: this only reads the flag, and the mutable one
    // would drop the speaker's cached row on every line they say.
    const Account* account = std::as_const(database_).findUser(session.username);
    if (account == nullptr || !account->muted) return false;
    sendSystem(connection, kMutedNotice);
    return true;
}

bool GameServer::chatModerator(const Session& session) const {
    // By id, off the account: the flag is server-held, and reading it here
    // rather than off a copy taken at login is what makes revoke_mod hold
    // from the next command on.
    if (!session.authenticated()) return false;
    const Account* account = database_.findUserById(session.userId);
    return account != nullptr && account->chatModerator;
}

bool GameServer::chatModerates(const Session& session) const {
    return effectiveAdmin(session) || chatModerator(session);
}

std::string GameServer::muteStanding(const Session& session) const {
    if (!effectiveAdmin(session)) return "chat moderator";
    std::string standing = adminTierLabel(adminTier(session));
    if (!session.admin) {
        const auto grant = tempAdmins_.find(session.connection);
        if (grant != tempAdmins_.end()) standing += ", lent by " + grant->second.grantedBy;
    }
    return standing;
}

void GameServer::noteMute(Account& account, const Session& session, bool muted, bool all) const {
    Account::MuteEvent event;
    event.atMillis = database_.nowMillis();
    event.muted = muted;
    event.by = session.username;
    event.byId = session.userId;
    event.standing = muteStanding(session);
    event.all = all;
    account.noteMute(std::move(event));
}

bool GameServer::setMuted(const Session& session, const std::string& username, bool muting,
                          std::string& said) {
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
    if (seen->muted == muting) {
        said = seen->username + " is already " + (muting ? "muted." : "not muted.");
        return false;
    }
    Account* account = database_.findUser(username);
    account->muted = muting;
    account->mutedAtMillis = muting ? database_.nowMillis() : 0;
    account->mutedBy = muting ? session.username : std::string();
    noteMute(*account, session, muting, false);
    database_.markDirty();
    std::printf("[chat] %s (%s) %s %s\n", session.username.c_str(),
                muteStanding(session).c_str(), muting ? "muted" : "unmuted",
                account->username.c_str());

    Session* holder = sessionForUser(account->username);
    if (holder != nullptr) {
        if (net::Connection* peer = listener_.find(holder->connection)) {
            sendSystem(*peer, muting ? std::string("<span style=\"color: #ff8866;\">You have been "
                                                   "muted by ") +
                                           (admin ? "an admin" : "a moderator") +
                                           " and can no longer send chat messages.</span>"
                                     : "<span style=\"color: #6eff6e;\">You have been unmuted and "
                                       "can send chat messages again.</span>");
        }
    }
    said = std::string(muting ? "Muted " : "Unmuted ") + account->username +
           (holder != nullptr ? "." : " (offline).");
    return true;
}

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
    const bool search = std::any_of(given.begin(), given.end(), [](const std::string& word) {
        return word.find_first_of(":<>=") != std::string::npos;
    });
    const auto add = [&](const Account& account) {
        if (std::find(out.ids.begin(), out.ids.end(), account.id) != out.ids.end()) return;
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
    for (const std::string& word : given) out.search += (out.search.empty() ? "" : " ") + word;
    account_search::Query query;
    if (!account_search::parse(out.search, content(), query, error)) return false;
    for (const AccountSearchHit& hit : searchAccounts(query)) add(*hit.account);
    if (out.ids.empty()) {
        error = "No account matches \"" + out.search + "\". Nothing was changed.";
        return false;
    }
    return true;
}

bool GameServer::grantAdmin(const std::string& sessionToken,
                            const std::string& requiredUsername) {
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
    if (!requiredUsername.empty() &&
        lowerCase(account->username) != lowerCase(requiredUsername)) {
        return false;
    }
    return setLocalAdmin(sessionToken, true);
}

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
                    : " The database editor's key here is " +
                          escapedMarkup(config_.fixedAdminDbKey) + ": /admin db " +
                          escapedMarkup(config_.fixedAdminDbKey) + ".";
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

void GameServer::teleportEntity(Entity entity, Vec2 position, bool playTransition) {
    if (!world_.isAlive(entity)) return;
    if (Transform* transform = world_.tryGet<Transform>(entity)) transform->position = position;
    // Velocity and knockback are properties of where the body WAS going. A
    // flower dropped across the map still carrying the impulse that was
    // pushing it there arrives sliding.
    if (Motion* motion = world_.tryGet<Motion>(entity)) motion->velocity = {0, 0};
    if (Knockback* knockback = world_.tryGet<Knockback>(entity)) *knockback = Knockback{};
    // No position on the wire: the client cuts its interpolation on any jump
    // past kTeleportSnapDistance (600 units) on its own, which every teleport
    // worth the name exceeds. One under that distance is close enough that
    // easing to it looks better than snapping. It does hear that it was
    // teleported, as the reference's playerTeleported told it, for the iris.
    if(playTransition)sendTeleported(entity);
}

// ---------------------------------------------------------------------------
// The '/' dispatch
// ---------------------------------------------------------------------------

bool GameServer::handleChatCommand(Session& session, net::Connection& connection,
                                   const std::string& message) {
    if (message.empty() || message[0] != '/') return false;

    const std::string verb = verbOf(message);
    const std::string argument = argumentOf(message);
    const auto out = [&](const std::string& text) { sendSystem(connection, text); };

    if (verb == "/shop" || verb == "/order") {
        out("Visit Mr. Bee near Garden spawn to open the marketplace and orders.");return true;
    }
    if (verb == "/casino") {
        out("Gambling has been removed.");
        return true;
    }

    // -- channel shorthands ------------------------------------------------

    if (verb == "/g") {
        // An empty `/g` is not answered at all, which is what the reference
        // does with it: there is nothing to say and nothing to send.
        if (argument.empty()) return true;
        if (speakerMuted(session, connection)) return true;
        const std::string guildName = guildNameForUser(session.username);
        if (guildName.empty()) {
            out("You are not in a guild.");
            return true;
        }
        // Billed as a line said to other players, which is what it is: on the
        // command budget alone a guild could be buried at two lines a second.
        if (!spend(session.chatAllowance)) {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "You are sending messages too quickly.");
            return true;
        }
        std::string said = argument;
        if (!screenChatLine(session, connection, net::ChatChannel::Guild, "", said)) return true;
        const Json& guild = database_.storedTable("guilds")[guildName];
        const Json& members = guild["memberUsernames"];
        std::vector<net::ConnectionId> recipients;
        for (std::size_t i = 0; i < members.size(); ++i) {
            if (net::Connection* peer = connectionForUser(members[i].asString())) {
                recipients.push_back(peer->id());
            }
        }
        sendGroupChat(net::ChatChannel::Guild, session.username, said, 0, recipients);
        return true;
    }

    if (verb == "/s") {
        if (argument.empty()) return true;
        if (speakerMuted(session, connection)) return true;
        const Squad* squad = squads_.forMember(squadIdOf(session));
        if (squad == nullptr) {
            out("You are not in a squad.");
            return true;
        }
        // Billed as a guild line is.
        if (!spend(session.chatAllowance)) {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "You are sending messages too quickly.");
            return true;
        }
        std::string said = argument;
        if (!screenChatLine(session, connection, net::ChatChannel::Squad, "", said)) return true;
        std::vector<net::ConnectionId> recipients;
        for (const SquadMemberId& member : squad->members) {
            if (net::Connection* peer = squadConnection(member)) {
                recipients.push_back(peer->id());
            }
        }
        sendGroupChat(net::ChatChannel::Squad, session.username, said, 0, recipients);
        return true;
    }

    if (verb == "/l" || verb == "/local") {
        // Speech, not a question: the public line's own path bills it and
        // checks the mute.
        if (argument.empty()) return true;
        sayInPublic(session, connection, net::ChatChannel::Local, argument);
        return true;
    }

    if (verb == "/w" || verb == "/whisper") {
        const std::vector<std::string> words = splitWords(argument);
        const std::string message =
            words.empty() ? std::string() : argumentOf(argument);
        if (words.empty() || message.empty()) {
            out("Usage: /w &lt;player&gt; &lt;message&gt;");
            return true;
        }
        if (speakerMuted(session, connection)) return true;
        const Session* target = sessionForUser(words[0]);
        net::Connection* peer = target != nullptr ? listener_.find(target->connection) : nullptr;
        if (peer == nullptr) {
            out("No player named " + words[0] + " is online.");
            return true;
        }
        if (target == &session) {
            out("You cannot whisper to yourself.");
            return true;
        }
        // Billed as a line said to another player, which is what it is: the
        // command budget alone would let one player bury another in whispers.
        if (!spend(session.chatAllowance)) {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "You are sending messages too quickly.");
            return true;
        }
        // Each side's copy names the OTHER party, so either one can answer by
        // whispering to whoever their latest line names. The name is the
        // account's own spelling, not what was typed.
        std::string said = message;
        if (!screenChatLine(session, connection, net::ChatChannel::Whisper, target->username, said)) {
            return true;
        }
        const std::uint64_t id = nextChatId_++;
        deliverChat(*peer, chatMessage(net::ChatChannel::Whisper, session.username, said, 0, id), id);
        deliverChat(connection,
                    chatMessage(net::ChatChannel::WhisperSent, target->username, said, 0, id), id);
        return true;
    }

    // -- squads ------------------------------------------------------------
    //
    // The reference accepts both spellings of every one of these -- `/squad
    // invite bob` and `/squad-invite bob` -- by rewriting the hyphen form into
    // the space form before it parses. Same here, so there is ONE parser and
    // the two spellings cannot answer differently.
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
        runSquadCommand(session, connection,
                        sub, words.size() > firstArgument ? words[firstArgument] : std::string());
        return true;
    }

    // -- the admin console -------------------------------------------------

    if (verb == "/admin" || verb == "/cmd") {
        if (!effectiveAdmin(session)) {
            // A banned admin already knows the console is there, so they are
            // told why it does not answer.
            const Account* own = std::as_const(database_).findUserById(session.userId);
            if (own != nullptr && own->admin && own->adminBanned) {
                out("You are banned from using admin permissions.");
                return true;
            }
            // The browser build denies the command's EXISTENCE rather than the
            // permission, and so does this: telling a stranger that a console
            // is there is half of finding a way into it.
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

    // -- chat moderation ---------------------------------------------------
    //
    // A chat moderator's whole console, which admins reach too. Denied the
    // way /admin is, by saying it is not there.
    if (verb == "/mod") {
        if (!chatModerates(session)) {
            out("Command does not exist.");
            return true;
        }
        runModCommand(session, connection, argument);
        return true;
    }

    // -- guilds ------------------------------------------------------------
    //
    // Routed into the same cores the guild panel's binary messages use, so the
    // two roads cannot disagree about who may do what.

    if (verb == "/guild-create") {
        // The tag first, then everything after it as the display name, so
        // `/guild-create ALPHA Alpha Squad` names the guild in one go
        // and the old one-word form still makes a guild named after its tag.
        const std::size_t gap = argument.find_first_of(" \t");
        const std::string tag = argument.substr(0, gap);
        const std::string displayName =
            gap == std::string::npos ? std::string() : trimmed(argument.substr(gap));
        guildCreate(session, connection, tag, displayName);
        return true;
    }
    if (verb == "/guild-rename") {
        guildEdit(session, connection, argument, std::nullopt);
        return true;
    }
    if (verb == "/guild-description") {
        // A bare `/guild-description` clears it.
        guildEdit(session, connection, std::nullopt, argument);
        return true;
    }
    if (verb == "/guild-invite") { guildInvite(session, connection, argument); return true; }
    if (verb == "/guild-kick")   { guildKick(session, connection, argument); return true; }
    if (verb == "/guild-promote") { guildSetOfficer(session, connection, argument, true); return true; }
    if (verb == "/guild-demote")  { guildSetOfficer(session, connection, argument, false); return true; }
    if (verb == "/guild-accept") { handleGuildAccept(session, connection); return true; }
    if (verb == "/guild-decline"){ handleGuildDecline(session, connection); return true; }
    if (verb == "/guild-leave")  { handleGuildLeave(session, connection); return true; }
    if (verb == "/guild-squad")  { handleGuildSquadAll(session, connection); return true; }

    if (verb == "/guild-info") {
        const std::string guildName = guildNameForUser(session.username);
        if (guildName.empty()) {
            out("You are not in a guild.");
            return true;
        }
        const Json& guild = database_.storedTable("guilds")[guildName];
        const Json& members = guild["memberUsernames"];
        const std::string leader = lowerCase(guild["leaderUsername"].asString());
        std::string lines;
        for (std::size_t i = 0; i < members.size(); ++i) {
            const std::string member = members[i].asString();
            if (i > 0) lines += "<br/>";
            // A green dot for an online member, grey for one who is not --
            // with U+2022 where the reference writes U+25CF, which is the one
            // character in any of these lines this client's font cannot draw.
            lines += sessionForUser(member) != nullptr
                         ? "<span style=\"color: #6eff6e;\">&#8226;</span>"
                         : "<span style=\"color: #888;\">&#8226;</span>";
            lines += " @" + member;
            if (lowerCase(member) == leader) {
                lines += " <span style=\"color: #ffd54f;\">(Leader)</span>";
            } else if (isGuildOfficer(guild, member)) {
                lines += " <span style=\"color: #b39ddb;\">(Officer)</span>";
            }
        }
        const std::string description = guild["description"].asString();
        out("<span style=\"color: #ffb74d;\">Guild \"" + escapedMarkup(guildDisplayName(guild)) +
            "\" [" + guildName + "] (" + std::to_string(members.size()) + "/" +
            std::to_string(kMaxGuildSize) + "):<br/>" +
            (description.empty() ? std::string() : escapedMarkup(description) + "<br/>") + lines +
            "</span>");
        return true;
    }

    if (verb == "/guild-list") {
        const Json& guilds = database_.storedTable("guilds");
        if (!guilds.isObject() || guilds.keys().empty()) {
            out("No guilds exist yet.");
            return true;
        }
        std::string lines;
        for (const std::string& key : guilds.keys()) {
            const Json& guild = guilds[key];
            if (!lines.empty()) lines += "<br/>";
            lines += "[" + key + "] " + escapedMarkup(guildDisplayName(guild)) + " \xE2\x80\x94 " +
                     std::to_string(guild["memberUsernames"].size()) + "/" +
                     std::to_string(kMaxGuildSize) + " \xE2\x80\x94 leader @" +
                     guild["leaderUsername"].asString();
        }
        out("<span style=\"color: #ffb74d;\">Guilds:<br/>" + lines + "</span>");
        return true;
    }

    // Any other /guild-* line: the reference normalises it to `/guild <word>`,
    // matches no subcommand, and answers with the list of the ones it has.
    if (verb.rfind("/guild", 0) == 0) {
        out("Guild commands: /guild-create &lt;tag&gt; [name], /guild-invite &lt;username&gt;, "
            "/guild-accept, /guild-decline, /guild-leave, /guild-kick &lt;username&gt;, "
            "/guild-rename &lt;name&gt;, /guild-description [text], "
            "/guild-promote &lt;username&gt;, /guild-demote &lt;username&gt;, "
            "/guild-info, /guild-squad, /guild-list");
        return true;
    }

    // -- account and world questions ---------------------------------------

    if (verb == "/biome") {
        if (gateway_) {
            out(biomeBreakdownFromServers());
            return true;
        }
        // Every flower counts, bots included: the question is where the world
        // is busy, and a biome full of bots is a biome full of fights.
        //
        // By the MAP a flower stands on. Each biome is its own map now, in a
        // realm of its own; this used to cut the first map into the old
        // overworld's nine sections and count only flowers in that realm, so
        // everyone in any other biome was missed and the answer was wrong or
        // "nobody". A prestige twin is its own entry ("Prestige Desert"), as
        // biomeLabel names it everywhere else.
        //
        // One person, one count: a splitter's parked half is a whole body of
        // its own, and counting it would put a split flower in twice.
        std::vector<Entity> parkedHalves;
        for (const auto& entry : sessions_) {
            if (entry.second.splitOther != NULL_ENTITY) parkedHalves.push_back(entry.second.splitOther);
        }
        std::vector<std::pair<std::string, int>> counts;
        int total = 0;
        Query<PlayerTag, Transform> flowers{world_};
        flowers.each([&](Entity entity, PlayerTag&, Transform&) {
            if (world_.has<Dead>(entity)) return;
            if (std::find(parkedHalves.begin(), parkedHalves.end(), entity) != parkedHalves.end()) {
                return;
            }
            const std::string biome = biomeOfEntity(entity);
            if (biome.empty()) return;
            const std::string label = biomeLabel(biome);
            if (label.empty()) return;
            auto it = std::find_if(counts.begin(), counts.end(),
                                   [&](const auto& entry) { return entry.first == label; });
            if (it == counts.end()) {
                counts.emplace_back(label, 1);
            } else {
                ++it->second;
            }
            ++total;
        });
        if (total == 0) {
            out("No players are currently in any biome.");
            return true;
        }
        // Busiest first, ties by name so the order does not shuffle between
        // asks.
        std::sort(counts.begin(), counts.end(), [](const auto& a, const auto& b) {
            if (a.second != b.second) return a.second > b.second;
            return a.first < b.first;
        });
        std::string breakdown;
        for (const auto& [label, count] : counts) {
            if (!breakdown.empty()) breakdown += "<br/>";
            breakdown += escapedMarkup(label) + ": " + std::to_string(count);
        }
        out(std::string("<span style=\"color: #4fc3f7;\">Most populated biome: <b>") +
            escapedMarkup(counts.front().first) + "</b> (" +
            plural(counts.front().second, "player", "players") + ")</span><br/>" + breakdown);
        return true;
    }

    if (verb == "/profile") {
        // The asker's own card without a name; anyone's, online or not, with one.
        sendPlayerProfileView(session, connection, argument);
        return true;
    }

    if (verb == "/players-online") {
        // People, not bodies: every signed-in connection, in a world or on the
        // title screen. A bot has no session, and a split flower is one
        // session however many halves it walks around as.
        // In the game is anyone with a body in a world, dead or alive; the rest
        // are signed in and on the title screen. Sharded, this is the gateway
        // answering (chat is its), and it holds no bodies: a flower in the
        // world is one on a server, `elsewhere.slot`.
        int inGame = 0;
        int onTitle = 0;
        for (const auto& entry : sessions_) {
            const Session& session = entry.second;
            if (session.playing() || session.elsewhere.slot != 0) ++inGame;
            else if (session.authenticated()) ++onTitle;
        }
        out(std::string("<span style=\"color: #4fc3f7;\">Players online: <b>") +
            std::to_string(inGame + onTitle) + "</b> (in game: <b>" + std::to_string(inGame) +
            "</b>, on title screen: <b>" + std::to_string(onTitle) + "</b>)</span>");
        return true;
    }

    if (verb == "/boss-timers") {
        if (gateway_) {
            out(bossTimersFromServers());
            return true;
        }
        // A wild eternal or apex is a super its biome's clock upgraded, so
        // "when is the next eternal" is a question about these clocks.
        // "ready" means the next super spawned there rolls for the upgrade;
        // until then an admin's `spawn` refuses that tier there as well.
        const auto& clocks = spawning_->bossClocks();
        std::string lines;
        for (const SpawnSystem::BiomeBossClock& clock : clocks) {
            if (!clock.scattered) continue;
            if (!lines.empty()) lines += "<br/>";
            lines += escapedMarkup(biomeLabel(clock.biome)) + ": eternal " +
                     clockWaitLabel(clock.eternalReadyMillis - clockMillis_) + ", apex " +
                     clockWaitLabel(clock.apexReadyMillis - clockMillis_);
        }
        if (lines.empty()) {
            out("No biome clocks yet (the spawner has not run).");
            return true;
        }
        out("<span style=\"color: #ffb74d;\">Boss cooldowns:</span><br/>" + lines);
        return true;
    }

    if (verb == "/level-from-string" || verb == "/loadout-from-string") {
        if (argument.empty()) {
            out("Usage: " + verb + " &lt;name&gt;");
            return true;
        }
        const BotIdentity identity = botIdentityForName(argument, kLoadoutActiveSlots);
        if (verb == "/level-from-string") {
            out("\"" + argument + "\" would be level " + std::to_string(identity.level) + ".");
            return true;
        }
        std::string lines;
        for (std::size_t i = 0; i < identity.slots.size(); ++i) {
            const BotIdentity::Slot& slot = identity.slots[i];
            const std::string petal = slot.petalIndex == kInvalidIndex
                                          ? std::string("(none)")
                                          : content().petal(slot.petalIndex).id;
            if (i > 0) lines += "<br/>";
            lines += "Slot " + std::to_string(i + 1) + ": " + rarityName(slot.rarity) + " " + petal;
        }
        out("\"" + argument + "\" loadout:<br/>" + lines);
        return true;
    }

    if (verb == "/help") {
        // One message, laid out with the reference's own markup: the client
        // parses this subset, so the listing arrives looking the way it looks
        // in the browser rather than as a wall of tags.
        std::string help = "<b>Available commands:</b><br/>";
        help += "/biome - Show the most populated biome <br/>";
        help += "/boss-timers - Show each biome's eternal/apex cooldown <br/>";
        help += "/players-online - Show how many players are online <br/>";
        help += "/profile [username] - Show a player's level, stats, loadout and inventory <br/>";
        help += "/level-from-string &lt;name&gt; - Show what level a bot named &lt;name&gt; would "
                "roll <br/>";
        help += "/loadout-from-string &lt;name&gt; - Show the loadout a bot named &lt;name&gt; "
                "would roll <br/>";
        help += "<br/><b>Squad commands (groups of " + std::to_string(kMaxSquadSize) +
                ", share loot as one instance):</b><br/>";
        help += "/squad-create [public|private] - Create a new squad (defaults to private)<br/>";
        help += "/squad-invite &lt;username&gt; - Invite a player to your squad<br/>";
        help += "/squad-find-public - List joinable public squads<br/>";
        help += "/squad-join &lt;squadId&gt; - Join a public squad<br/>";
        help += "/squad-public / /squad-private - Toggle your squad's visibility (leader "
                "only)<br/>";
        help += "/squad-accept / /squad-decline - Respond to an invite<br/>";
        help += "/squad-leave - Leave your squad<br/>";
        help += "/squad-info - Show squad members<br/>";
        help += "/s &lt;message&gt; - Send a message to your squad<br/>";
        help += "<br/><b>Guild commands (up to " + std::to_string(kMaxGuildSize) +
                " members, persistent):</b><br/>";
        help += "/guild-create &lt;tag&gt; [name] - Create a new guild (5-char alphanumeric "
                "tag, optional display name)<br/>";
        help += "/guild-invite &lt;username&gt; - Invite a player (leader or officer)<br/>";
        help += "/guild-accept / /guild-decline - Respond to a guild invite<br/>";
        help += "/guild-leave - Leave your guild<br/>";
        help += "/guild-kick &lt;username&gt; - Kick a member (leader only)<br/>";
        help += "/guild-rename &lt;name&gt; - Rename the guild (leader only)<br/>";
        help += "/guild-description [text] - Set or clear the description (leader or officer)<br/>";
        help += "/guild-promote &lt;username&gt; - Make a member an officer (leader only)<br/>";
        help += "/guild-demote &lt;username&gt; - Remove an officer (leader only)<br/>";
        help += "/guild-info - Show guild info<br/>";
        help += "/guild-squad - Invite online guildmates into a squad<br/>";
        help += "/guild-list - List all guilds<br/>";
        help += "/guild-menu - Toggle guild menu panel (client, also \"G\" key)<br/>";
        help += "/g &lt;message&gt; - Send a message to your guild<br/>";
        help += "<br/>Chat supports HTML tags: <b>bold</b>, <i>italic</i>, <u>underline</u>, "
                "<span style=\"color: red\">colored text</span>, <blink>blinking text</blink>";
        if (chatModerates(session)) {
            help += "<br/><br/><b>Moderator commands" +
                    std::string(effectiveAdmin(session) ? " (admins have them too)" : "") +
                    ":</b><br/>";
            help += "Open chat and select Delete beside a player message, then Confirm.<br/>";
            help += "/mod mute &lt;username&gt; - Bar a player from chat until unmuted (not admins"
                    + std::string(effectiveAdmin(session) ? "" : " or other moderators") +
                    ")<br/>";
            help += "/mod unmute &lt;username&gt; - Let a muted player chat again<br/>";
            help += "/mod muted - List muted accounts<br/>";
            help += "/mod afk &lt;username&gt; - Send a player an AFK check (60s to finish it)<br/>";
            help += "/mod terms - The chat filter: what was changed here, and how to change it<br/>";
            help += "/mod terms list - Every term the filter blocks, and the words it allows<br/>";
            help += "/mod terms block &lt;word&gt; [word|start|anywhere] - Block a term (default: "
                    "the whole word or its plural)<br/>";
            help += "/mod terms unblock &lt;word&gt; - Stop blocking a term, built-in ones "
                    "included<br/>";
            help += "/mod terms allow &lt;word&gt; - Let through a word that holds a blocked term "
                    "(snigger)<br/>";
            help += "/mod terms unallow &lt;word&gt; - Stop allowing a word<br/>";
            help += "/mod terms check &lt;text&gt; - What the filter says of a line";
        }
        if (effectiveAdmin(session)) {
            // The reference leaves its own angle brackets unescaped here, which
            // its sanitiser then eats along with the rest of the line. Escaped,
            // so the same words survive to the screen.
            help += "<br/><br/><b>Admin commands:</b><br/>";
            help += "/admin &lt;command&gt; - Execute server command<br/>";
            help += "/cmd &lt;command&gt; - Execute server command (alternative)<br/>";
            // There is no lookup by id: a player is named by account, and a
            // bot -- which has none -- by the name over its flower.
            help += "A &lt;username&gt; is an account name, or a bot's name.<br/>";
            // The account commands' other way in (commandAccounts).
            help += "An &lt;accounts&gt; is one or more usernames, or a database editor search "
                    "(is:guest created&lt;1d, level&lt;5 active&gt;30d, username:alt): a search "
                    "lists who it finds, and acts when sent again with --confirm.<br/>";
            // The tiers in one line (server/admin_tiers.h), so the "(tiers
            // 1-3)" marks in the listing below read without a key.
            help += (adminTier(session) == kOwnerAdminTier
                         ? std::string("You are the server owner.")
                         : "You are a tier " + std::to_string(adminTier(session)) + " admin.") +
                    " Tier 1 can do everything; tier 2 cannot update the server or manage "
                    "wave rooms; tier 3 also cannot give petals except to themselves; tier 4 "
                    "also cannot spawn mobs. The server owner is tier 1 that can also manage "
                    "tier 1 admins.<br/>";
            // One server command a line, as the player commands above are: the
            // list used to be a single comma-separated paragraph.
            help += "<br/><b>Server commands (after /admin or /cmd):</b>";
            const auto command = [&](const std::string& line) { help += "<br/>" + line; };
            command("save - Save the database now");
            command("list-players, list-sockets - Who is connected");
            command("set_max_enemies");
            command("set_bot_count &lt;0-" + std::to_string(kMaxBots) +
                    "|default&gt; - Set the bot population");
            command("bots - What the bot population is doing");
            command("squads - Who the loot rule pools");
            command("apex (or trials) - Apex mobs alive, and who is in the Trial Grounds");
            command("spawn &lt;mobType&gt; &lt;rarity&gt; [x] [y] [amount] [stack|unstack] - "
                    "Spawn mobs (tiers 1-3)");
            command("triggerspawn [biome] [rarity] - Make a biome spawn its own mob of that "
                    "rarity in one of its bands now; default your biome and apex (tiers 1-3)");
            command("universal status|list|spawn [mob|random] - Universal event in an Ultra zone; shared 72-hour cooldown (tiers 1-3)");
            command("universal here [mob|random] - Spawn at your current location; shared cooldown (tiers 1-3)");
            command("universal bypass [here] [mob|random] - Spawn a Universal without changing the normal cooldown (tiers 1-3)");
            command("spawn_npc &lt;mobType&gt; [rarity] [players|hostile|neutral] - Any mob, as "
                    "an NPC where you stand (tiers 1-3)");
            command("arena - Hosted games: bring/return/map/empty/build/wall/floor/pvp");
            command("start_waves [garden|desert|ocean|jungle|computer|hel|sewers|pyramid] "
                    "[starting wave] - Open a rift to the wave survival mode (tier 1 only)");
            command("stop_waves - Close it and bring everyone back (tier 1 only)");
            command("clear_npcs");
            command("killall - Kill all wild mobs");
            command("teleport &lt;username&gt; &lt;x&gt; &lt;y&gt;");
            command("teleport_all &lt;x&gt; &lt;y&gt; - Move every player and bot");
            command("teleport_bots &lt;x&gt; &lt;y&gt; - Move every bot only");
            command("give &lt;username&gt; &lt;itemType&gt; &lt;rarity&gt; [amount] - Give "
                    "petals (tiers 1-2; tiers 3-4 to themselves only)");
            command("give all &lt;rarity&gt; &lt;amount&gt; [username] [--exclude &lt;petal&gt; "
                    "...] - Every petal (same give permissions)");
            command("give_xp &lt;amount&gt; [username] - (same give permissions)");
            command("take &lt;username&gt; &lt;petal&gt; &lt;rarity|all&gt; [amount|all] - Take "
                    "petals, from the bag then the bar (tiers 1-2)");
            command("set_skin &lt;username&gt; &lt;skin|none&gt;");
            command("corrupt &lt;username&gt; [on|off|toggle] - Corrupted flowers fight players "
                    "anywhere, not just in PVP");
            command("god [on|off|toggle] - Make yourself invulnerable");
            command("kill &lt;username&gt; - Kill a player's flower (or a bot); they respawn "
                    "as usual");
            command("kill all - Kill every eligible player in the world");
            command("revive &lt;username|all&gt; - Revive fallen players where they are");
            command("kick &lt;username&gt; - Send a player back to the title screen");
            command("phase [on|off|toggle] - Pass through walls");
            command("control &lt;username&gt; - Steer another player's flower with your own "
                    "controls");
            command("release - Give it back");
            command("announce &lt;message&gt; - A banner for every player (full admins only)");
            command("gui - Open the admin dashboard");
            command("grant_admin &lt;username&gt; [tier] - Lend the admin console until they "
                    "respawn, at your own tier or below");
            command("revoke_admin &lt;username&gt;");
            command("list_admins - Temporary grants and banned admins");
            command("ban_admin &lt;username&gt; - Bar a lower-tier admin from every admin power "
                    "until unbanned");
            command("unban_admin &lt;username&gt;");
            command("promote_admin &lt;username&gt; [tier] - Raise a lower-tier admin, up to "
                    "your own tier (default one tier up)");
            command("demote_admin &lt;username&gt; [tier] - Lower a lower-tier admin (default "
                    "one tier down)");
            command("rename &lt;username&gt; &lt;new username&gt; - Change any account's "
                    "username; another admin's only from a higher tier (tier 1 only)");
            command("mute &lt;accounts&gt; - Bar accounts from chat, persists across sessions");
            command("unmute &lt;accounts&gt;");
            command("unmute_all - Lift every mute");
            command("mute_history [username] - Who muted and unmuted an account, and when; "
                    "without a name, the newest on every account (tier 1 only)");
            command("grant_mod &lt;accounts&gt; - Let moderators delete messages, mute and unmute "
                    "players and edit the chat filter (full admins only)");
            command("revoke_mod &lt;accounts&gt;");
            command("list_mods");
            command("notification &lt;type&gt; &lt;message&gt;");
            command("clear_notifications");
            command("delete_guests");
            if (adminTier(session) == kOwnerAdminTier) {
                command("wipe_ip &lt;ip hash|username&gt; [--confirm] - Delete every account made "
                        "from that address; refused if any of them is an admin (owner only)");
            }
            command("block_guests &lt;ip hash|accounts&gt; - No new guest accounts from that "
                    "address; an account means the hash it was made from (tier 1 only)");
            command("unblock_guests &lt;ip hash|accounts&gt;");
            command("list_guest_blocks");
            command("block_signups &lt;ip hash|accounts&gt; - No new accounts of any kind, "
                    "registered or guest, from that address (tier 1 only)");
            command("unblock_signups &lt;ip hash|accounts&gt;");
            command("list_signup_blocks");
            command("skin_votes &lt;skin id|skin name&gt; - Who liked and disliked a skin, with "
                    "each account's level and age, newest first (tier 1 only)");
            command("clear_skin_votes &lt;accounts&gt; - Take every skin vote off those "
                    "accounts (tier 1 only)");
            command("list_today_logins");
            command("guild_list");
            command("guild_info &lt;guild name&gt;");
            command("guild_force_join &lt;guild name&gt; &lt;username&gt;");
            if (adminMay(session, AdminPower::RenameGuilds)) {
                command("guild rename &lt;old tag&gt; &lt;new tag&gt; - Change a guild tag (owner and tier 1)");
            }
            command("fixnpc");
            if (gateway_) {
                command("shards - Which server simulates which biome, and how busy each is");
                command("shards move &lt;biome&gt; &lt;server&gt; - Hand a biome to another server "
                        "(tier 1 only)");
            }
            command("restart [&lt;biome&gt; ...|&lt;N&gt;(s|m|h)|cancel|status|list]");
            command("backup_db [list]");
            command("db [username] - Open the database editor (full admins only, tiers 1-2)");
            command("update [now|&lt;N&gt;(s|m|h)|status|cancel] - Backs up DB first, then "
                    "installs latest build + restarts (tier 1 only)");
            command("change-maze [next|garden|desert|ocean|&lt;dayNumber&gt;]");
            command("sacrifice - Lay Hel's Apex Sacrifice now (tiers 1-2)");
            command("generate_code &lt;stars&gt; [maxUses] - Make a star code (tiers 1-2)");
            command("list_codes, delete_code &lt;code&gt; - Star codes (tiers 1-2)");
        }
        out(help);
        return true;
    }

    out(kUnknownCommand);
    return true;
}

// ---------------------------------------------------------------------------
// Chat moderation
// ---------------------------------------------------------------------------

void GameServer::runModCommand(Session& session, net::Connection& connection,
                               const std::string& command) {
    // Escaped, as the admin console's answers are: they quote what was typed.
    const auto out = [&](const std::string& text) { sendSystem(connection, escapedMarkup(text)); };
    const std::vector<std::string> words = splitWords(command);
    const std::string verb = words.empty() ? std::string() : lowerCase(words[0]);

    if (verb == "mute" || verb == "unmute") {
        if (words.size() != 2) {
            out("Usage: /mod " + verb + " <username>");
            return;
        }
        std::string said;
        setMuted(session, words[1], verb == "mute", said);
        out(said);
        return;
    }

    if (verb == "muted") {
        // Every account, online or not, as unmute_all walks them: a mute is on
        // the account and outlives the session.
        const std::int64_t now = database_.nowMillis();
        std::vector<std::string> rows;
        for (const std::string& name : database_.usernames()) {
            const Account* account = std::as_const(database_).findUser(name);
            if (account == nullptr || !account->muted) continue;
            rows.push_back(account->username +
                           (account->mutedBy.empty() ? std::string()
                                                     : " \xE2\x80\x94 by " + account->mutedBy) +
                           (account->mutedAtMillis != 0
                                ? ", " + agoLabel(now - account->mutedAtMillis)
                                : std::string()));
        }
        if (rows.empty()) {
            out("Nobody is muted.");
            return;
        }
        // The newest last, where the eye lands, and few enough to read.
        constexpr std::size_t kShown = 40;
        out("Muted accounts (" + std::to_string(rows.size()) + "):");
        const std::size_t from = rows.size() > kShown ? rows.size() - kShown : 0;
        if (from > 0) out("  ... and " + std::to_string(from) + " more before these");
        for (std::size_t i = from; i < rows.size(); ++i) out("  " + rows[i]);
        return;
    }

    if (verb == "terms") {
        runChatTermsCommand(session, connection, words, argumentOf(trimmed(command)));
        return;
    }

    out(kModCommands);
}

void GameServer::runChatTermsCommand(Session& session, net::Connection& connection,
                                     const std::vector<std::string>& words,
                                     const std::string& rest) {
    const auto out = [&](const std::string& text) { sendSystem(connection, escapedMarkup(text)); };
    const std::string sub = words.size() >= 2 ? lowerCase(words[1]) : std::string();
    const ChatTerms& terms = database_.chatTerms();
    const auto listed = [](const std::vector<std::string>& names) {
        std::string line;
        for (const std::string& name : names) line += (line.empty() ? "" : ", ") + name;
        return line;
    };

    if (sub.empty()) {
        // What this server changed, which is what a moderator coming back to
        // the filter wants to know first; the whole list is one word away.
        const ChatTermEdits edits = database_.chatTermEdits();
        out("The chat filter blocks " + plural(static_cast<int>(terms.blocked.size()), "term", "terms") +
            " and allows " + plural(static_cast<int>(terms.allowed.size()), "word", "words") +
            " that hold one.");
        if (edits.empty()) {
            out("It runs the built-in lists: nothing has been changed here.");
        } else {
            std::vector<std::string> added;
            for (const ChatTerm& term : edits.blocked) {
                added.push_back(term.word + " (" + termFitName(term.fit) + ")");
            }
            if (!added.empty()) out("Blocked here: " + listed(added));
            if (!edits.unblocked.empty()) out("Built-in terms switched off: " + listed(edits.unblocked));
            if (!edits.allowed.empty()) out("Allowed here: " + listed(edits.allowed));
            if (!edits.unallowed.empty()) {
                out("Built-in allowed words switched off: " + listed(edits.unallowed));
            }
        }
        out(kTermCommands);
        return;
    }

    if (sub == "list") {
        for (const TermFit fit : {TermFit::Anywhere, TermFit::Start, TermFit::Word}) {
            std::vector<std::string> names;
            for (const ChatTerm& term : terms.blocked) {
                if (term.fit == fit) names.push_back(term.word);
            }
            if (names.empty()) continue;
            std::string label = termFitLabel(fit);
            if (fit == TermFit::Word) label += " or its plural";
            out("Blocked " + label + " (" + std::to_string(names.size()) + "): " + listed(names));
        }
        std::vector<std::string> allowed;
        for (const ChatTerm& term : terms.allowed) allowed.push_back(term.word);
        out("Allowed (" + std::to_string(allowed.size()) + "): " +
            (allowed.empty() ? std::string("none") : listed(allowed)));
        return;
    }

    if (sub == "check") {
        const std::string line = argumentOf(rest);
        if (line.empty()) {
            out("Usage: /mod terms check <text>");
            return;
        }
        // The word check a chat line gets (screenChatLine), on the line as
        // typed here; a name gets more readings (blockedWordInName).
        const std::string word = blockedWordIn(line, terms);
        const std::string name = blockedWordInName(line, terms);
        if (!word.empty()) {
            out("Blocked in chat: it reads as \"" + word + "\".");
        } else if (!name.empty()) {
            out("Passes in chat, but is blocked as a name: it reads as \"" + name + "\".");
        } else {
            out("Passes: the filter finds no blocked term in it.");
        }
        return;
    }

    const bool blocking = sub == "block", unblocking = sub == "unblock";
    const bool allowing = sub == "allow", unallowing = sub == "unallow";
    if (!blocking && !unblocking && !allowing && !unallowing) {
        out(kTermCommands);
        return;
    }
    if (words.size() < 3 || words.size() > (blocking ? 4u : 3u)) {
        out(blocking ? "Usage: /mod terms block <word> [word|start|anywhere]  (default: a new "
                       "term is a whole word, or its plural)"
                     : "Usage: /mod terms " + sub + " <word>");
        return;
    }
    const std::string word = lowerCase(words[2]);
    std::string reason;
    if (!ChatTermEdits::validTerm(word, reason)) {
        out(reason);
        return;
    }
    TermFit fit = TermFit::Word;
    if (words.size() == 4 && !parseTermFit(words[3], fit)) {
        out("\"" + words[3] + "\" is not a fit. word = the whole word or its plural (ass, asses; "
            "not class), start = the start of a word (cunt, cunts; not Scunthorpe), anywhere = "
            "anywhere inside a word (fuck in motherfucking).");
        return;
    }
    ChatTermEdits edits = database_.chatTermEdits();
    std::string said;
    const bool changed = blocking     ? edits.block(word, words.size() == 4 ? &fit : nullptr, said)
                         : unblocking ? edits.unblock(word, said)
                         : allowing   ? edits.allow(word, said)
                                      : edits.unallow(word, said);
    if (changed) {
        database_.setChatTermEdits(edits);
        // The log is the record of who changed the filter: the reply reaches
        // the one who typed it.
        std::printf("[chat] %s (%s) edited the chat filter: %s\n", session.username.c_str(),
                    effectiveAdmin(session) ? adminTierLabel(adminTier(session)).c_str()
                                            : "chat moderator",
                    said.c_str());
    }
    out(said);
}

// ---------------------------------------------------------------------------
// Squads
// ---------------------------------------------------------------------------

void GameServer::runSquadCommand(Session& session, net::Connection& connection,
                                 const std::string& sub, const std::string& argument) {
    const auto out = [&](const std::string& text) { sendSystem(connection, text); };
    const SquadMemberId me = squadIdOf(session);
    const auto now = static_cast<std::int64_t>(clockMillis_);

    if (sub == "create") {
        // A split flower already has a squad -- itself -- and may not open one
        // for anybody else. Refused here as well as at every door in, because
        // a public squad nobody can join is only a puzzle.
        const std::string whileSplit = splitSquadRefusal(me, "You are");
        if (!whileSplit.empty()) {
            out(whileSplit);
            return;
        }
        const bool isPublic = lowerCase(argument) == "public";
        Squad* squad = squads_.create(me, isPublic, rng_);
        if (squad == nullptr) {
            out("You are already in a squad.");
            return;
        }
        sendSquadUpdate(connection, squad);
        out(std::string("<span style=\"color: #4fc3f7;\">") + (isPublic ? "public" : "private") +
            " squad created! Use /squad-invite &lt;username&gt; to invite players" +
            (isPublic ? ", or wait for others to join via /squad-find-public" : "") + ".</span>");
        return;
    }

    if (sub == "invite" && !argument.empty()) {
        SquadMemberId target;
        if (!resolveSquadTarget(argument, target)) {
            out("Player \"" + argument + "\" not found.");
            return;
        }
        if (target == me) {
            out("You cannot invite yourself.");
            return;
        }
        const std::string splitRefusal =
            splitSquadRefusal(me, "You are") +
            splitSquadRefusal(target, escapedMarkup(squadDisplayName(target)) + " is");
        if (!splitRefusal.empty()) {
            out(splitRefusal);
            return;
        }
        if (target.bot()) {
            // A bot has nobody to answer an invitation, so it joins outright.
            // That is also the ONLY way a squad ever gets one, which is why the
            // leader test is repeated here rather than left to invite().
            Squad* squad = squads_.forMember(me);
            if (squad == nullptr) {
                out("You are not in a squad. Use /squad create first.");
                return;
            }
            if (!(squad->leader == me)) {
                out("Only the squad leader can invite players.");
                return;
            }
            const std::string wrongBiome =
                squadBiomeRefusal(*squad, target, escapedMarkup(squadDisplayName(target)) + " is");
            if (!wrongBiome.empty()) {
                out(wrongBiome);
                return;
            }
            const std::string error = squads_.addBot(squad->id, target);
            if (!error.empty()) {
                out(error);
                return;
            }
            sendSquadSystem(*squad,
                            escapedMarkup(squadDisplayName(target)) + " has joined the squad.");
            broadcastSquadUpdate(*squad);
            return;
        }
        // Checked against the squad the inviter is ALREADY in, and again when
        // the invitation is accepted: thirty seconds is long enough for either
        // of them to have respawned into another biome.
        if (const Squad* mine = squads_.forMember(me)) {
            const std::string wrongBiome =
                squadBiomeRefusal(*mine, target, squadAccountName(target) + " is");
            if (!wrongBiome.empty()) {
                out(wrongBiome);
                return;
            }
        }
        const std::string error = squads_.invite(me, target, now);
        if (!error.empty()) {
            out(error);
            return;
        }
        out("<span style=\"color: #4fc3f7;\">Invite sent to " + argument + ".</span>");
        if (net::Connection* peer = squadConnection(target)) {
            sendSystem(*peer, "<span style=\"color: #4fc3f7;\">@" + session.username +
                                  " has invited you to their squad. Use /squad accept or "
                                  "/squad decline.</span>");
            sendSquadInvite(*peer, session.username);
        }
        return;
    }

    if (sub == "find-public") {
        std::vector<const Squad*> open = squads_.publicSquads();
        // Only the ones in this player's own biome. A listing is a list of
        // things to type `/squad-join` at, and a squad they would be refused
        // is not one of them.
        open.erase(std::remove_if(open.begin(), open.end(),
                                  [&](const Squad* squad) { return !squadAcceptsBiome(*squad, me); }),
                   open.end());
        // Same rule as the biome filter beside it: a listing is a list of
        // things to type `/squad-join` at, and every one of them is refused
        // while this flower is two flowers.
        if (!splitSquadRefusal(me, "You are").empty()) open.clear();
        if (open.empty()) {
            out("No public squads available in your biome. Create one with /squad create "
                "public.");
            return;
        }
        std::string lines;
        for (const Squad* squad : open) {
            if (!lines.empty()) lines += "<br/>";
            // An em dash as bytes, where the reference writes `&mdash;`: the
            // client's entity table carries only the handful the server
            // actually needs, and one more name in it is one more thing to
            // keep true.
            lines += squad->id + " \xE2\x80\x94 leader: " +
                     escapedMarkup(squadDisplayName(squad->leader)) + " (" +
                     std::to_string(squad->members.size()) + "/" +
                     std::to_string(kMaxSquadSize) + ") [/squad-join " + squad->id + "]";
        }
        out("<span style=\"color: #4fc3f7;\">Public squads:<br/>" + lines + "</span>");
        return;
    }

    if (sub == "join" && !argument.empty()) {
        const std::string whileSplit = splitSquadRefusal(me, "You are");
        if (!whileSplit.empty()) {
            out(whileSplit);
            return;
        }
        if (const Squad* wanted = squads_.find(argument)) {
            const std::string wrongBiome = squadBiomeRefusal(*wanted, me, "You are");
            if (!wrongBiome.empty()) {
                out(wrongBiome);
                return;
            }
        }
        const std::string error = squads_.joinPublic(argument, me);
        if (!error.empty()) {
            out(error);
            return;
        }
        Squad* squad = squads_.find(argument);
        if (squad == nullptr) return;
        sendSquadSystem(*squad, escapedMarkup(squadDisplayName(me)) + " has joined the squad.");
        broadcastSquadUpdate(*squad);
        return;
    }

    if (sub == "public" || sub == "private") {
        // The squad a split flower is in is the one the split made for it.
        // Opening it would put the one door bots walk through back in the
        // wall the other refusals just built.
        const std::string whileSplit = splitSquadRefusal(me, "You are");
        if (!whileSplit.empty()) {
            out(whileSplit);
            return;
        }
        Squad* squad = nullptr;
        const std::string error = squads_.setVisibility(me, sub == "public", &squad);
        if (!error.empty()) {
            out(error);
            return;
        }
        sendSquadSystem(*squad, "Squad is now " + sub + ".");
        broadcastSquadUpdate(*squad);
        return;
    }

    if (sub == "accept") {
        // Checked before the biome is, and for the same reason it is checked
        // again at all: an invitation lives thirty seconds, and a flower can
        // have equipped a splitter in that time.
        const std::string whileSplit = splitSquadRefusal(me, "You are");
        if (!whileSplit.empty()) {
            squads_.decline(me);
            out(whileSplit);
            return;
        }
        // Re-checked here, not only at the invitation: an invite lives for
        // thirty seconds, and either end of it can have respawned into
        // another biome in that time.
        if (const Squad* pending = squads_.pendingInviteSquad(me, now)) {
            const std::string wrongBiome = squadBiomeRefusal(*pending, me, "You are");
            if (!wrongBiome.empty()) {
                squads_.decline(me);
                out(wrongBiome);
                return;
            }
        }
        std::string squadId;
        const std::string error = squads_.accept(me, now, squadId);
        if (!error.empty()) {
            out(error);
            return;
        }
        Squad* squad = squads_.find(squadId);
        if (squad == nullptr) return;
        sendSquadSystem(*squad, escapedMarkup(squadDisplayName(me)) + " has joined the squad.");
        broadcastSquadUpdate(*squad);
        return;
    }

    if (sub == "decline") {
        squads_.decline(me);
        out("Squad invite declined.");
        return;
    }

    if (sub == "leave") {
        if (squads_.forMember(me) == nullptr) {
            out("You are not in a squad.");
            return;
        }
        departSquad(session, &connection, squadDisplayName(me));
        out("You have left the squad.");
        return;
    }

    if (sub == "info") {
        const Squad* squad = squads_.forMember(me);
        if (squad == nullptr) {
            out("You are not in a squad.");
            return;
        }
        std::string lines;
        for (const SquadMemberId& member : squad->members) {
            if (!lines.empty()) lines += "<br/>";
            lines += "@" + escapedMarkup(squadAccountName(member)) + " [" +
                     escapedMarkup(squadDisplayName(member)) + "]";
            if (squad->leader == member) lines += " (Leader)";
        }
        out("<span style=\"color: #4fc3f7;\">Squad " + squad->id + " [" +
            (squad->isPublic ? "public" : "private") + "] (" +
            std::to_string(squad->members.size()) + "/" + std::to_string(kMaxSquadSize) +
            "):<br/>" + lines + "</span>");
        return;
    }

    out(kSquadCommands);
}

// ---------------------------------------------------------------------------
// The admin console
// ---------------------------------------------------------------------------

void GameServer::runAdminCommand(Session& session, net::Connection& connection,
                                 const std::string& command) {
    // Escaped: the console's own output is plain text, and an unescaped
    // "<x>" in a usage line would be read as a tag and swallow the rest of
    // it (which is what it does in the browser).
    const auto out = [&](const std::string& text) { sendSystem(connection, escapedMarkup(text)); };

    const std::vector<std::string> words = splitWords(command);
    if (words.empty()) return;
    const std::string verb = lowerCase(words[0]);
    const std::string rest = argumentOf(trimmed(command));

    // The database editor's key is blanked out of the echo, and a cluster's:
    // the line sits in the chat log for anyone looking over the admin's
    // shoulder. The admin log stores the same blanked line.
    const std::string shown = adminCommandForLog(command);
    out("[ADMIN] " + session.username + " executed: " + shown);
    // Browsing the log is not written to it: every page of it would be.
    if (verb != "history") recordAdminCommand(session, command);

    // The tier's powers (server/admin_tiers.h), asked before a verb reads its
    // arguments: a usage line for a command this tier cannot run would only
    // read as an invitation to type it again.
    const auto lacks = [&](AdminPower power) {
        if (adminMay(session, power)) return false;
        out(adminTierRefusal(adminTier(session), power));
        return true;
    };

    // A server-log line for everything that puts petals, stars or powers into
    // an account. These write straight to the record, and before this they
    // left nothing behind but the reply on the admin's own screen -- so petals
    // that turned up in the file could not be told from a dupe. The standing
    // is in the line, a temporary grant's lender with it.
    const auto audit = [&](const std::string& what) {
        std::string standing = "tier " + std::to_string(adminTier(session));
        if (!session.admin) {
            const auto grant = tempAdmins_.find(session.connection);
            if (grant != tempAdmins_.end()) standing += ", lent by " + grant->second.grantedBy;
        }
        std::printf("[admin] %s (%s) %s\n", session.username.c_str(), standing.c_str(),
                    what.c_str());
    };

    // The accounts an account command acts on, from words[from] on: usernames,
    // or a search as the database editor reads it (commandAccounts). A search
    // can find thousands, so it is shown first -- who, and `detail` of them --
    // and acts only when sent again with --confirm. False when the command is
    // not to go on; it has said why.
    const auto targets = [&](std::size_t from, const std::string& action, CommandAccounts& found,
                             const std::function<std::string(const CommandAccounts&)>& detail) {
        std::string error;
        if (!commandAccounts(words, from, found, error)) {
            out(error);
            return false;
        }
        if (found.search.empty() || found.confirmed) return true;
        constexpr std::size_t kShown = 20;
        const std::size_t count = found.names.size();
        std::string who;
        for (std::size_t i = 0; i < count && i < kShown; ++i) {
            who += (i == 0 ? "" : ", ") + found.names[i];
        }
        if (count > kShown) who += ", and " + std::to_string(count - kShown) + " more";
        out("\"" + found.search + "\" finds " +
            plural(static_cast<int>(count), "account", "accounts") + ": " + who + ".");
        if (detail) {
            if (const std::string line = detail(found); !line.empty()) out(line);
        }
        out("Nothing was changed. To " + action + (count == 1 ? "" : " (all " +
            std::to_string(count) + ")") + ", send: /admin " + words[0] + " " + found.search +
            " --confirm");
        return false;
    };
    // How several accounts' answers are shown: each, up to a screenful, and
    // then how many more there were.
    const auto outEach = [&](const std::vector<std::string>& lines) {
        constexpr std::size_t kShown = 10;
        for (std::size_t i = 0; i < lines.size() && i < kShown; ++i) out(lines[i]);
        if (lines.size() > kShown) {
            out("... and " + std::to_string(lines.size() - kShown) + " more.");
        }
    };

    // -- flower control and announcements ----------------------------------
    //
    // The admin dashboard's other road (server/admin_dashboard.cpp). Its panel
    // asks for control by connection in a binary request; these verbs ask by
    // name, and both land in controlFlower and releaseFlower, so the console
    // and the panel cannot disagree about who may steer whom. The panel
    // announces through this verb itself, so its refusals land in chat the way
    // every console answer does.

    if (verb == "arena") {
        if (lacks(AdminPower::SpawnMobs)) return;
        runHostedArenaCommand(session, connection, rest);
        return;
    }

    // Wave rooms are tier 1's and the owner's alone (admin_tiers.h), both
    // ways: a tier that cannot open a rift cannot close one either.
    if (verb == "start_waves") {
        if (lacks(AdminPower::ManageWaves)) return;
        runStartWavesCommand(session, connection,
                             std::vector<std::string>(words.begin() + 1, words.end()));
        return;
    }
    if (verb == "stop_waves") {
        if (lacks(AdminPower::ManageWaves)) return;
        runStopWavesCommand(session, connection);
        return;
    }

    if (verb == "control") {
        if (words.size() != 2) {
            out("Usage: control <username>  (steer another player's flower; release to stop)");
            return;
        }
        // By account name, or a bot by its nameplate -- the console's one
        // rule for naming somebody (resolveCommandTarget).
        CommandTarget target;
        if (!resolveCommandTarget(words[1], target)) {
            out("No player named " + words[1] + " is in the world.");
            return;
        }
        if (target.session == nullptr) {
            // Control is two sessions, one steering the other's input, and a
            // bot has no session for its input to come from.
            out(target.name + " is a bot, and only a player's flower can be controlled.");
            return;
        }
        std::string answer;
        controlFlower(session, *target.session, answer);
        out(answer);
        return;
    }

    if (verb == "release") {
        std::string answer;
        releaseFlower(session, answer);
        out(answer);
        return;
    }

    if (verb == "history") {
        // The database flag, as the poll results are: a console lent for one
        // life is not shown what every other admin has done with theirs.
        if (!session.admin) {
            out("Only a full admin can read the admin log.");
            return;
        }
        // Anything after the verb is the menu's starting filter.
        sendAdminHistory(session, connection, 0, rest, true);
        return;
    }
    if (verb == "createpoll") {
        if (!session.admin) { out("Only full admins can create polls."); return; }
        Json data=Json::object();data["open"]=true;
        sendAdminTools(session,connection,"poll_creator",true,"Create a timed poll for all online players.",data);
        return;
    }
    if (verb == "announce") {
        // The database flag, as grant_admin and the editor check it, and not
        // the console: the Admin channel is the one line every connected
        // client raises a banner for, so it is the server's own voice, and a
        // grant lent for one life does not lend that. Nothing about the
        // sender's NAME enters into it.
        if (!session.admin) {
            out("Only a full admin can send announcements.");
            return;
        }
        if (rest.empty()) {
            out("Write a message after announce.");
            return;
        }
        if (rest.size() > net::kMaxAnnouncementBytes) {
            out("Announcements can contain up to " + std::to_string(net::kMaxAnnouncementBytes) +
                " bytes.");
            return;
        }
        // The word check alone: a banner is a full admin's deliberate act,
        // not a line in a stream, so the spam checks have nothing to say
        // about it -- and the rate limit below still bounds a burst.
        const std::string said = escapedMarkup(rest);
        if (chatLineReversesText(said)) {
            out("Announcement not sent: it contains invisible characters that reverse text.");
            return;
        }
        if (!blockedWordIn(said, database_.chatTerms()).empty()) {
            out("Announcement not sent: it contains a word that is not allowed in chat.");
            return;
        }
        // Billed as a line said to other players, which is what it is, the
        // way a whisper is: the command budget alone would let one admin
        // bury everyone in banners.
        if (!spend(session.chatAllowance)) {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "You are sending messages too quickly.");
            return;
        }
        if (!claimChatCooldown(session, clockMillis_)) {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "You are sending messages too quickly. Wait 0.5 seconds between messages.");
            return;
        }
        // The echo above reaches the sender alone, so the log is the one
        // record of who said what to everyone.
        std::printf("[admin] %s announced: %s\n", session.username.c_str(), rest.c_str());
        // Signed with the account's own name, which the server holds and no
        // client chooses.
        broadcastChat(net::ChatChannel::Admin, session.username, said, 0);
        return;
    }

    // -- accounts and sessions ---------------------------------------------

    if (verb == "shards") {
        if (words.size() > 1 && lacks(AdminPower::UpdateServer)) return;
        runShardsCommand(session, connection, words);
        if (words.size() > 1) audit("ran " + command);
        return;
    }

    if (verb == "cluster") {
        if (lacks(AdminPower::UpdateServer)) return;
        runClusterCommand(session, connection, words);
        if (words.size() > 1) audit("ran " + words[0] + " " + words[1]);
        return;
    }

    if (verb == "save") {
        if (words.size() >= 2) {
            CommandTarget target;
            if (!resolveCommandTarget(words[1], target) || target.session == nullptr) {
                out("Player " + words[1] + " not found");
                return;
            }
            persistPlayer(*target.session);
            out("Saved player " + target.name + " (" +
                std::to_string(target.session->connection) + ")");
            return;
        }
        // Straight to disk rather than waiting out the rate limiter: an
        // operator typing `save` is usually about to restart something.
        const std::size_t saved = persistAll();
        out("Saved " + std::to_string(saved) + " player(s)");
        return;
    }

    if (verb == "list-players") {
        std::vector<std::string> rows;
        for (auto& entry : sessions_) {
            const Session& other = entry.second;
            if (!other.playing() && !playingElsewhere(other)) continue;
            const PlayerProgress* progress = world_.tryGet<PlayerProgress>(other.entity);
            rows.push_back("Player ID: " + std::to_string(entry.first) + ", Username: " +
                           other.username + ", Nickname: " + other.nameplate() + ", Level: " +
                           std::to_string(progress != nullptr ? progress->level
                                                              : other.elsewhere.state.level));
        }
        // Bots are players to every system in the world; hiding them here
        // would make the count disagree with what the console can teleport.
        // They own no socket, so the reference reads their username as
        // "Unknown" and this does the same.
        for (const Bot& bot : bots_) {
            if (bot.entity == NULL_ENTITY || !world_.isAlive(bot.entity)) continue;
            const PlayerProgress* progress = world_.tryGet<PlayerProgress>(bot.entity);
            rows.push_back("Player ID: " + std::to_string(bot.entity) +
                           ", Username: Unknown, Nickname: " +
                           (bot.name.empty() ? std::string("(unnamed)") : bot.name) + ", Level: " +
                           std::to_string(progress != nullptr ? progress->level : 0));
        }
        if (rows.empty()) {
            out("No players online");
            return;
        }
        out("Players (" + std::to_string(rows.size()) + "):");
        for (const std::string& row : rows) out(row);
        return;
    }

    if (verb == "list-sockets") {
        if (sessions_.empty()) {
            out("No sockets connected");
            return;
        }
        out("Sockets (" + std::to_string(sessions_.size()) + "):");
        for (auto& entry : sessions_) out("Socket ID: " + std::to_string(entry.first));
        return;
    }

    if (verb == "delete_guests") {
        // Only guests that never played: a guest who levelled up is a player
        // whose account happens to be named like a guest.
        std::vector<std::string> doomed;
        for (const std::string& username : database_.usernames()) {
            // The browser build's pattern: "User" followed by exactly eight
            // digits.
            if (username.size() != 12 || username.rfind("User", 0) != 0) continue;
            bool digits = true;
            for (std::size_t i = 4; i < username.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(username[i]))) digits = false;
            }
            if (!digits) continue;
            // The const lookup: this walk only reads, and the mutable one
            // drops each row's cached text, which re-serialises every account
            // on the next save (Database::Table).
            const Account* account = std::as_const(database_).findUser(username);
            if (account == nullptr) continue;
            // The name is only a pattern -- registration does not refuse one
            // shaped like a guest's -- so the one account it must never take
            // is an admin's, whatever it is called.
            if (account->admin) continue;
            const PlayerRecord* record = database_.findProgress(account->id);
            if (record != nullptr && !Database::isStarterProgress(*record)) continue;
            // Never delete an account that is logged in right now: the session
            // holding it would go on writing progress to a record that no
            // longer exists.
            if (sessionForUser(username) != nullptr) continue;
            doomed.push_back(username);
        }
        for (const std::string& username : doomed) database_.eraseUser(username);
        // A swept account's votes go with its row, so the skins' counts are
        // recounted from the rows that are left.
        if (!doomed.empty()) skinTalliesStale_ = true;
        out("Deleted " + std::to_string(doomed.size()) +
            " guest account(s) and their player data.");
        return;
    }

    // Every account one address made, gone for good: the owner's alone, and
    // refused whole if any of them is an admin's. A spammer's alts come from
    // one place; so can a school, which is why it lists before it deletes.
    if (verb == "wipe_ip") {
        // The owner's rank is the database's `"owner": true` and nothing
        // else: no tier reaches it and no grant lends it (admin_tiers.h).
        if (adminTier(session) != kOwnerAdminTier) {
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
        const bool looksLikeHash =
            hash.size() == 24 && std::all_of(hash.begin(), hash.end(), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            });
        if (!looksLikeHash) {
            const Account* named = std::as_const(database_).findUser(words[1]);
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
        for (const std::string& name : database_.usernames()) {
            const Account* account = std::as_const(database_).findUser(name);
            if (account == nullptr || account->createdFromHash != hash) continue;
            // The flag, banned or not: an admin ban leaves the account an
            // admin's, and the owner's rank is read only beside the flag.
            if (account->admin || account->adminTier == kOwnerAdminTier) {
                admins.push_back(account->username + " (" + adminTierLabel(account->adminTier) +
                                 ")");
            }
            if (sessionForUser(account->username) != nullptr) ++online;
            doomed.push_back({account->username, account->id});
        }
        if (doomed.empty()) {
            out("No accounts were made from ip hash " + hash + ".");
            return;
        }
        const std::string count = plural(static_cast<int>(doomed.size()), "account", "accounts");
        if (!admins.empty()) {
            std::string who;
            for (const std::string& name : admins) who += (who.empty() ? "" : ", ") + name;
            out("Refused: ip hash " + hash + " made " + count + ", and " +
                plural(static_cast<int>(admins.size()), "is an admin account",
                       "are admin accounts") +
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
            signedOut += adminDbSignOutConnections(
                gone.id, "This account was deleted by the server owner.");
        }
        // What names or ids them outside their own rows. A guild seat and a
        // pending guild invite are by name, and a name freed here can be
        // registered again by anyone.
        for (const Doomed& gone : doomed) {
            const std::string guildName = guildNameForUser(gone.username);
            if (!guildName.empty()) {
                removeFromGuild(guildName, gone.username,
                                gone.username + " is no longer in the guild.");
            }
            guildInvites_.erase(lowerCase(gone.username));
        }
        // Market listings and orders hold their escrow for an owner id that
        // will resolve to nobody: left, they would sit on the board for good
        // as entries nobody can take.
        std::vector<std::string> listings;
        {
            const Json& market = database_.storedTable("petalMarket");
            if (market.isObject()) {
                for (const std::string& id : market.keys()) {
                    const std::string owner = market[id]["owner"].asString();
                    for (const Doomed& gone : doomed) {
                        if (gone.id == owner) {
                            listings.push_back(id);
                            break;
                        }
                    }
                }
            }
        }
        if (!listings.empty()) {
            Json& market = database_.rawTable("petalMarket");
            for (const std::string& id : listings) market.erase(id);
            database_.markDirty();
        }
        int deleted = 0;
        for (const Doomed& gone : doomed) deleted += database_.eraseUser(gone.username) ? 1 : 0;
        // Their skin votes went with their rows (as delete_guests says).
        skinTalliesStale_ = true;
        // Soon, not at the next periodic save: a deletion this size is one the
        // owner meant, and a crash must not bring the accounts back.
        database_.maybeSave(monotonicMillis());
        std::string who;
        for (const Doomed& gone : doomed) who += (who.empty() ? "" : ", ") + gone.username;
        audit("wiped ip hash " + hash + ": deleted " + std::to_string(deleted) + " account(s) (" +
              who + ")");
        out("Deleted " + plural(deleted, "account", "accounts") + " made from ip hash " + hash +
            ", and their player data. Signed out " +
            plural(signedOut, "connection", "connections") +
            (listings.empty() ? std::string()
                              : ", and took " + plural(static_cast<int>(listings.size()),
                                                       "market entry", "market entries") +
                                    " off the market") +
            ".");
        return;
    }

    // block_guests bars an address from making guests; block_signups from
    // making any account at all, Register and guests both. Two tables, so
    // lifting one leaves the other as it was.
    if (verb == "block_guests" || verb == "unblock_guests" || verb == "block_signups" ||
        verb == "unblock_signups") {
        if (lacks(AdminPower::BlockGuests)) return;
        const bool blocking = verb == "block_guests" || verb == "block_signups";
        const bool everyKind = verb == "block_signups" || verb == "unblock_signups";
        if (words.size() < 2) {
            out("Usage: " + verb + " <ip hash|username> [username...] | <search>");
            return;
        }
        const auto act = [&](const std::string& hash) {
            if (everyKind) {
                return blocking ? database_.blockSignups(hash, session.username)
                                : database_.unblockSignups(hash);
            }
            return blocking ? database_.blockGuestCreation(hash, session.username)
                            : database_.unblockGuestCreation(hash);
        };
        const std::string madeWhat = everyKind ? "accounts" : "guests";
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
                            : "Ip hash " + hash + " is already blocked from making " + madeWhat +
                                  ".");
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
            words.size() == 2 && first.size() == 24 &&
            std::all_of(first.begin(), first.end(), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            });
        if (looksLikeHash) {
            actOnOne(first);
            return;
        }
        // ... or accounts, by name or by a search, each standing for the hash
        // it was made from: admins see names, not hashes.
        const auto hashesOf = [&](const CommandAccounts& f) {
            std::vector<std::string> hashes;
            for (const std::string& id : f.ids) {
                const Account* account = std::as_const(database_).findUserById(id);
                if (account == nullptr || account->createdFromHash.empty()) continue;
                if (std::find(hashes.begin(), hashes.end(), account->createdFromHash) ==
                    hashes.end()) {
                    hashes.push_back(account->createdFromHash);
                }
            }
            return hashes;
        };
        CommandAccounts found;
        if (!targets(1, blocking ? "block their ip hashes" : "unblock their ip hashes", found,
                     [&](const CommandAccounts& f) {
                         return "They were made from " +
                                plural(static_cast<int>(hashesOf(f).size()), "ip hash",
                                       "ip hashes") + ".";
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
        for (const std::string& hash : hashes) changed += act(hash) ? 1 : 0;
        if (changed > 0) {
            audit(std::string(blocking ? "blocked " : "unblocked ") +
                  plural(changed, "ip hash", "ip hashes") + " from making " + madeWhat);
        }
        const int unchanged = static_cast<int>(hashes.size()) - changed;
        out((blocking ? "Blocked " : "Unblocked ") +
            plural(changed, "ip hash", "ip hashes") + " from " +
            plural(static_cast<int>(found.ids.size()), "account", "accounts") +
            (everyKind ? " from making accounts of any kind" : std::string()) +
            (unchanged == 0 ? std::string(".")
                            : "; " + std::to_string(unchanged) +
                                  (blocking ? " already were." : " were not blocked.")));
        return;
    }

    if (verb == "skin_votes") {
        if (lacks(AdminPower::SkinVotes)) return;
        if (rest.empty()) {
            out("Usage: skin_votes <skin id|skin name>");
            return;
        }
        for (const std::string& line : describeSkinVotes(rest)) out(line);
        return;
    }

    if (verb == "clear_skin_votes") {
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
        if (!targets(1, "clear their skin votes", found, [&](const CommandAccounts& f) {
                int votes = 0;
                for (const std::string& id : f.ids) {
                    const PlayerRecord* row = std::as_const(database_).findProgress(id);
                    if (row != nullptr) votes += static_cast<int>(row->skinVotes.size());
                }
                return "They hold " + plural(votes, "skin vote", "skin votes") + ".";
            })) {
            return;
        }
        const int cleared = clearSkinVotes(found.ids);
        std::string who;
        for (const std::string& name : found.names) who += (who.empty() ? "" : ", ") + name;
        audit("cleared " + std::to_string(cleared) + " skin vote(s) from " +
              (found.search.empty() ? who : "\"" + found.search + "\" (" + who + ")"));
        out("Took " + std::to_string(cleared) + " skin vote(s) off " +
            std::to_string(found.ids.size()) + " account(s).");
        return;
    }

    if (verb == "list_guest_blocks" || verb == "list_signup_blocks") {
        if (lacks(AdminPower::BlockGuests)) return;
        const bool everyKind = verb == "list_signup_blocks";
        const std::vector<Database::AddressBlock> blocks =
            everyKind ? database_.signupBlocks() : database_.guestBlocks();
        const std::string madeWhat = everyKind ? "accounts" : "guests";
        if (blocks.empty()) {
            out("No ip hashes are blocked from making " + madeWhat + ".");
            return;
        }
        const std::int64_t now = database_.nowMillis();
        out("Blocked from making " + madeWhat + " (" + std::to_string(blocks.size()) + "):");
        for (const Database::AddressBlock& block : blocks) {
            out("  " + block.hash + " \xE2\x80\x94 by " +
                (block.by.empty() ? std::string("Unknown") : block.by) +
                (block.atMillis != 0 ? ", " + agoLabel(now - block.atMillis) : std::string()));
        }
        return;
    }

    if (verb == "list_today_logins" || verb == "list_active") {
        const std::int64_t now = database_.nowMillis();
        const std::int64_t dayAgo = now - 24LL * 60 * 60 * 1000;
        std::vector<std::pair<std::string, std::int64_t>> active;
        for (const std::string& username : database_.usernames()) {
            // Read-only, so the const lookup, as in delete_guests above.
            const Account* account = std::as_const(database_).findUser(username);
            if (account == nullptr || account->lastActiveAtMillis < dayAgo) continue;
            active.emplace_back(account->username, account->lastActiveAtMillis);
        }
        if (active.empty()) {
            out("No accounts active in the last 24 hours.");
            return;
        }
        std::sort(active.begin(), active.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        out("Accounts active in last 24 hours (" + std::to_string(active.size()) + "):");
        for (const auto& [username, stamp] : active) {
            out("  " + username + " \xE2\x80\x94 " + agoLabel(now - stamp));
        }
        return;
    }

    // -- population knobs --------------------------------------------------

    if (verb == "set_max_enemies") {
        int count = 0;
        if (words.size() < 2 || !parseInteger(words[1], count) || count < 0) {
            out("Invalid enemy count. Please provide a valid number.");
            return;
        }
        spawning_->mobCap = count;
        // Lowering the cap does not cull: every path that creates an entity
        // tests it, so the simulated population drains through the ordinary
        // despawn rather than a few hundred mobs vanishing in front of whoever
        // is fighting them.
        //
        // And it is the SIMULATED population, not the map's. The bands hold
        // what their area buys whatever this is set to; the rest of it is
        // asleep and costs nothing. An operator turning this down is asking
        // for less of the world to be awake at once, which is the knob they
        // actually want when a box is struggling.
        out("Max enemies set to " + std::to_string(count) + " (simulated at once; the map holds " +
            std::to_string(spawning_->census().latent + spawning_->census().mobs) +
            " mobs, " + std::to_string(spawning_->census().latent) + " of them asleep)");
        return;
    }

    if (verb == "set_bot_count") {
        if (words.size() >= 2 && lowerCase(words[1]) == "default") {
            botCountOverride_ = -1;
            nextBotMaintainMillis_ = 0;
            out("Bot count override cleared (using default formula, was " +
                plural(static_cast<int>(bots_.size()), "bot", "bots") + ").");
            return;
        }
        int requested = 0;
        if (words.size() < 2 || !parseInteger(words[1], requested) || requested < 0) {
            out("Usage: set_bot_count <0-" + std::to_string(kMaxBots) +
                "|default> \xE2\x80\x94 current override: " +
                (botCountOverride_ < 0 ? std::string("default")
                                       : std::to_string(botCountOverride_)));
            return;
        }
        // Over the cap CLAMPS and applies. The browser build reported the
        // clamp and then returned without applying anything, so
        // `set_bot_count 100` said it had capped and did nothing at all.
        const int applied = std::min(requested, kMaxBots);
        botCountOverride_ = applied;
        // Due on the very next tick rather than up to a maintain interval
        // later: an operator watching the count should see it move now.
        nextBotMaintainMillis_ = 0;
        std::string reply = "Bot count target set to " + std::to_string(applied);
        if (applied != requested) {
            reply += " (requested " + std::to_string(requested) + ", capped at " +
                     std::to_string(kMaxBots) + ")";
        }
        // What the world held when the command ran, so the operator can see
        // the change rather than only being told what was asked for. Phrased
        // as the PREVIOUS count: the population is corrected on the next tick,
        // so quoting it as "currently" would name a number that is already
        // wrong by the time the line is read.
        reply += " (was " + plural(static_cast<int>(bots_.size()), "bot", "bots") + ").";
        out(reply);
        return;
    }

    if (verb == "squads") {
        // What the REWARD RULE sees, which is the question a report of
        // "squad loot is not working" is actually asking. The party bar is
        // drawn from the roster; loot and XP are ranked off the per-tick
        // index, and the two can legitimately disagree -- a member with no
        // body, a bot, a squad of one. Printing both side by side is what
        // tells an operator which of those it is.
        if (squads_.empty()) {
            out("No squads.");
            return;
        }
        for (const auto& entry : squads_.all()) {
            const Squad& squad = entry.second;
            std::string line = squad.id + (squad.isPublic ? " [public]" : " [private]") + ":";
            int inWorld = 0;       // members with a body, bots included
            int bodiless = 0;
            bool pooled = false;
            for (const SquadMemberId& member : squad.members) {
                const Entity body = squadEntityOf(member);
                line += " " + escapedMarkup(squadDisplayName(member)) + "(";
                if (body == NULL_ENTITY) {
                    ++bodiless;
                    line += "no body";
                } else {
                    ++inWorld;
                    if (member.bot()) line += "bot, ";
                    const std::string biome = biomeOfEntity(body);
                    line += biome.empty() ? "?" : biomeLabel(biome);
                    if (squadIndex_.membersOf(body) != nullptr) {
                        pooled = true;
                        // A bot pools its damage in but is never handed a
                        // free share, so it is not "shares" either way.
                        line += member.bot() ? ", pools" : ", shares";
                    } else {
                        line += ", ALONE";
                    }
                }
                line += ")";
            }
            out(line);
            // The VERDICT, and when it is no, the reason -- which is the
            // whole point of the command. "It says ALONE" is not something
            // anybody should have to bring back here to have interpreted.
            if (pooled) {
                out("  -> pooled: loot and XP are shared across this squad "
                    "(bots pool their damage in but are paid nothing they did not earn)");
            } else if (inWorld >= 2) {
                out("  -> NOT pooled, and it should be. This is a bug; say so.");
            } else {
                std::string why = "  -> not pooled: a squad needs two members in the world "
                                  "at once";
                if (bodiless > 0) {
                    why += "; " + plural(bodiless, "member has", "members have") +
                           " no body right now (title screen)";
                }
                out(why + ".");
            }
        }
        return;
    }

    if (verb == "bots") {
        // What the population is DOING, not how big it is. A field of bots
        // that all report "roam" is a field of bots with nothing to fight,
        // which is a fact about the map's mob supply rather than about the
        // controller -- and it is otherwise invisible from inside the game.
        std::array<int, 7> tally{};
        int alive = 0;
        int dead = 0;
        for (const Bot& bot : bots_) {
            if (bot.entity == NULL_ENTITY || !world_.isAlive(bot.entity)) { ++dead; continue; }
            if (world_.has<Dead>(bot.entity)) { ++dead; continue; }
            ++alive;
            const auto slot = static_cast<std::size_t>(bot.ai.activity);
            if (slot < tally.size()) ++tally[slot];
        }
        std::string line = plural(alive, "bot", "bots") + " alive";
        if (dead > 0) line += ", " + std::to_string(dead) + " down";
        line += ":";
        for (std::size_t i = 0; i < tally.size(); ++i) {
            if (tally[i] == 0) continue;
            line += " " + std::to_string(tally[i]) + " " +
                    botActivityName(static_cast<BotActivity>(i));
        }
        if (alive == 0) line = "No bots.";
        out(line);
        // And WHERE they are. The population is spread evenly over the
        // biomes, and "evenly" is a claim an operator should be able to hold
        // to the light rather than take on trust.
        std::vector<int> perBiome;
        countBotsPerBiome(perBiome);
        std::string spread;
        for (std::size_t i = 0; i < botBiomes().size(); ++i) {
            if (!spread.empty()) spread += ", ";
            spread += biomeLabel(botBiomes()[i].name) + " " + std::to_string(perBiome[i]);
        }
        if (!perBiome.empty() && perBiome.back() > 0) {
            spread += (spread.empty() ? "" : ", ") + std::string("elsewhere ") +
                      std::to_string(perBiome.back());
        }
        if (!spread.empty()) out("By biome: " + spread);
        return;
    }

    if (verb == "apex" || verb == "trials") {
        // Two questions an operator asks together: is a boss of the top tier
        // loose somewhere, and who is in the Trial Grounds right now. Both
        // walk only what this server simulates; reading changes nothing.
        constexpr std::size_t kShown = 30;
        const auto placeOf = [&](Realm realm) {
            const std::string biome = biomeOfRealm(realm);
            return biome.empty() ? "realm " + std::to_string(realmIndex(realm))
                                 : biomeLabel(biome);
        };

        // -- apex mobs: wild, summoned by the console or laid by an event,
        // but not a pet (a flower's apex summon), not a trial chamber's (those
        // are counted under their run below) and one row for a whole chain.
        std::vector<std::string> apexRows;
        int inChambers = 0;
        Query<MobTag, Transform, MobType> mobs{world_};
        mobs.without<Pet>();
        mobs.each([&](Entity entity, MobTag&, Transform& at, MobType& type) {
            if (rarityIndex(type.rarity) < rarityIndex(Rarity::Apex)) return;
            if (world_.has<Dead>(entity)) return;
            if (const BodySegment* segment = world_.tryGet<BodySegment>(entity);
                segment != nullptr && !segment->head) {
                return;
            }
            if (world_.has<TrialMob>(entity)) {
                ++inChambers;
                return;
            }
            std::string row = std::string(rarityLabel(type.rarity)) + " " +
                              content().mob(type.configIndex).name + " - " + placeOf(at.realm) +
                              " (" + std::to_string(std::lround(at.position.x)) + ", " +
                              std::to_string(std::lround(at.position.y)) + ")";
            if (const Health* health = world_.tryGet<Health>(entity); health && health->max > 0) {
                row += ", " +
                       std::to_string(std::lround(100.0 * std::max(0.0, health->current) /
                                                  health->max)) +
                       "% health";
            }
            apexRows.push_back(std::move(row));
        });
        if (apexRows.empty()) {
            out("No apex mobs alive.");
        } else {
            out("Apex mobs alive (" + std::to_string(apexRows.size()) + "):");
            for (std::size_t i = 0; i < apexRows.size() && i < kShown; ++i) {
                out("  " + apexRows[i]);
            }
            if (apexRows.size() > kShown) {
                out("  ... and " + std::to_string(apexRows.size() - kShown) + " more");
            }
        }
        if (inChambers > 0) {
            out("  (plus " + std::to_string(inChambers) + " apex in Trial Grounds chambers)");
        }

        // -- the Trial Grounds: every account on a run, with where its run is
        // when this server holds it.
        const auto phaseName = [](TrialPhase phase) {
            switch (phase) {
                case TrialPhase::Idle: return "idle";
                case TrialPhase::Active: return "fighting";
                case TrialPhase::Intermission: return "between waves";
                case TrialPhase::Preparing: return "waiting to start";
                case TrialPhase::Complete: return "floor complete";
                case TrialPhase::Failed: return "failed";
            }
            return "?";
        };
        std::vector<std::string> trialRows;
        for (const auto& entry : sessions_) {
            const Session& other = entry.second;
            if (!other.inTrial()) continue;
            const TrialRun* run = nullptr;
            for (const TrialRun& trial : trials_) {
                if (trial.phase != TrialPhase::Idle && trial.owner == entry.first) run = &trial;
            }
            std::string row = other.username;
            if (other.nameplate() != other.username) row += " (" + other.nameplate() + ")";
            if (run != nullptr) {
                row += " - floor " + std::to_string(run->floor) + " (" +
                       rarityLabel(trialRarity(run->floor)) + "), chamber " +
                       std::to_string(run->chamber) + "/" +
                       std::to_string(kTrialChambersPerFloor);
                if (run->phase == TrialPhase::Active || run->phase == TrialPhase::Intermission) {
                    row += ", wave " + std::to_string(run->wave) + "/" +
                           std::to_string(run->waveCount);
                }
                row += ", " + std::string(phaseName(run->phase)) + ", " +
                       plural(run->stars, "star", "stars");
                if (run->deaths > 0) row += ", " + plural(run->deaths, "death", "deaths");
                if (run->chamberStartedMillis > 0 && run->phase == TrialPhase::Active) {
                    row += ", " +
                           std::to_string(std::lround(
                               (clockMillis_ - run->chamberStartedMillis) / 1000.0)) +
                           "s in";
                }
            } else {
                // Picked a floor and not yet in it here, or playing it on
                // another server of a sharded game.
                if (other.trialFloor > 0) row += " - floor " + std::to_string(other.trialFloor);
                row += playingElsewhere(other) ? " (on a linked server)" : " (joining)";
            }
            trialRows.push_back(std::move(row));
        }
        if (trialRows.empty()) {
            out("Nobody is in the Trial Grounds.");
        } else {
            out("In the Trial Grounds (" + std::to_string(trialRows.size()) + "):");
            for (const std::string& row : trialRows) out("  " + row);
        }
        if (gateway_ || shard_) {
            out("Apex mobs are this server's only: each linked server simulates its own "
                "biomes.");
        }
        return;
    }

    if (verb == "killall" || verb == "kill_all" || verb == "clear_mobs") {
        int removed = 0;
        Query<MobTag> mobs{world_};
        mobs.without<Pet>();
        mobs.each([&](Entity entity, MobTag&) {
            if (world_.has<TrialMob>(entity)) return;
            // Removed outright rather than killed, so there is no death for
            // bankKills() to announce -- each boss gets its line here instead,
            // with nobody to credit.
            if (const MobType* type = world_.tryGet<MobType>(entity)) {
                announceBossDefeat(entity, *type, {});
            }
            commands_.destroy(entity);
            ++removed;
        });
        out("Killed " + plural(removed, "mob", "mobs") + " (pets left intact)");
        return;
    }

    if (verb == "spawn") {
        if (lacks(AdminPower::SpawnMobs)) return;
        // Grammar, everything after <mob> <rarity> optional:
        //   spawn <mob> <rarity>                          -> 1 on you
        //   spawn <mob> <rarity> <amount> [stack|unstack] -> N on you
        //   spawn <mob> <rarity> <x> <y>                  -> 1 at (x,y)
        //   spawn <mob> <rarity> <x> <y> <amount> [stack] -> N at (x,y)
        const auto isStackWord = [](const std::string& s) {
            const std::string k = lowerCase(s);
            return k == "stack" || k == "stacked";
        };
        const auto isUnstackWord = [](const std::string& s) {
            const std::string k = lowerCase(s);
            return k == "unstack" || k == "unstacked" || k == "nostack";
        };
        const auto isStackFlag = [&](const std::string& s) {
            return isStackWord(s) || isUnstackWord(s);
        };

        if (words.size() < 3) {
            std::string mobTypes;
            for (std::size_t i = 0; i < content().mobCount(); ++i) {
                if (!mobTypes.empty()) mobTypes += ", ";
                mobTypes += content().mob(static_cast<std::uint16_t>(i)).id;
            }
            out("Usage: spawn <mobType> <rarity> [x] [y] [amount] [stack|unstack]");
            out("  No x/y spawns on you (or randomly if run from the server console).");
            out("  amount: how many to spawn (default 1, max 500). stack piles them on");
            out("  one spot; the default (unstacked) spreads them via mob collision.");
            out("  Optional: size=<multiplier> speed=<multiplier> invisible=true|false.");
            out("  Examples:");
            out("    spawn bee rare");
            out("    spawn bee rare 10                (10 bees, spread apart)");
            out("    spawn bee rare 10 stack          (10 bees in a pile)");
            out("    spawn bee legendary 1000 2000    (1 bee at 1000,2000)");
            out("    spawn bee legendary 1000 2000 5  (5 bees at 1000,2000)");
            out("Available mob types: " + mobTypes);
            // Every name parseRarityStrict takes. Apex is the top of the mob
            // ladder; universal is a petal tier and spawns as apex
            // (SpawnSystem::spawnMobAt clamps it), so it is named as that.
            out("Valid rarities: common, uncommon, rare, epic, legendary, mythic, ultra, super, "
                "unique, apex (universal spawns as apex)");
            return;
        }

        MobSpawnOptions options;
        std::vector<std::string> args(words.begin(), words.begin() + 3);
        for (std::size_t i = 3; i < words.size(); ++i) {
            const std::string& word = words[i];
            const std::size_t equals = word.find('=');
            if (equals == std::string::npos) {
                args.push_back(word);
                continue;
            }
            const std::string key = lowerCase(word.substr(0, equals));
            const std::string value = word.substr(equals + 1);
            if (key == "size" || key == "speed") {
                double& scale = key == "size" ? options.sizeScale : options.speedScale;
                if (!parseNumber(value, scale) || scale < 0.0) {
                    out("Invalid " + key + " multiplier. Enter a finite number of zero or more.");
                    return;
                }
            } else if (key == "invisible") {
                const std::string flag = lowerCase(value);
                if (flag != "true" && flag != "false") {
                    out("Invalid invisible value. Enter true or false.");
                    return;
                }
                options.invisible = flag == "true";
            } else {
                out("Unknown spawn option \"" + key + "\".");
                return;
            }
        }

        // A bad mob type or rarity is a console diagnostic and nothing else,
        // exactly as it is in the reference: its spawnMob logs the two lines
        // and returns, and the chat still gets the "Spawned" acknowledgement.
        const std::uint16_t mobIndex = content().mobIndex(words[1]);
        Rarity rarity = Rarity::Common;
        const bool knownRarity = parseRarityStrict(words[2], rarity);
        if (mobIndex == kInvalidIndex) std::printf("Invalid mob type: %s\n", words[1].c_str());
        if (!knownRarity) std::printf("Invalid rarity: %s\n", words[2].c_str());

        // Coordinates are present only when BOTH slots 3 and 4 parse as
        // numbers. `spawn bee rare 10 stack` has a stack word in slot 4, so
        // slot 3 there is an amount, not an x.
        // Into the realm the admin is standing in: a spawn typed from inside
        // the maze lands in the maze, in maze coordinates -- so an explicit
        // point is judged against THAT realm's rectangle, not the overworld's.
        Realm spawnRealm = Realm::Overworld;
        if (session.playing()) {
            if (const Transform* mine = world_.tryGet<Transform>(session.entity)) {
                spawnRealm = mine->realm;
            }
        }
        double x = 0;
        double y = 0;
        bool hasCoords = false;
        std::size_t amountAt = 3;
        if (args.size() >= 5 && !isStackFlag(args[4]) && parseNumber(args[3], x) &&
            parseNumber(args[4], y)) {
            if (!saneCoordinateIn(*terrain_, spawnRealm, x, y)) {
                out("Coordinates out of range: (" + args[3] + ", " + args[4] +
                    "). Your realm spans " + realmExtentText(*terrain_, spawnRealm) + ".");
                return;
            }
            hasCoords = true;
            amountAt = 5;
        }

        int count = 1;
        bool stack = false;
        std::size_t stackAt = amountAt + 1;
        if (amountAt < args.size() && !isStackFlag(args[amountAt])) {
            if (!parseInteger(args[amountAt], count) || count < 1) {
                out("Invalid amount \"" + args[amountAt] +
                    "\". Amount must be a positive whole number.");
                return;
            }
        } else {
            stackAt = amountAt;
        }
        if (stackAt < args.size()) {
            if (isStackWord(args[stackAt])) {
                stack = true;
            } else if (!isUnstackWord(args[stackAt])) {
                out("Unknown option \"" + args[stackAt] + "\". Expected \"stack\" or \"unstack\".");
                return;
            }
        }
        // Clamped silently, as the reference clamps it inside spawnMob.
        constexpr int kMaxSpawnBatch = 500;
        count = std::min(count, kMaxSpawnBatch);

        // With no explicit coordinates the mobs land on whoever ran the
        // command, and on a random legal point when that player has no body --
        // a console command run from the title screen still has to put the mob
        // somewhere the world will accept.
        std::string where = hasCoords ? " at (" + args[3] + ", " + args[4] + ")" : std::string();
        bool placed = hasCoords;
        if (!placed && session.playing() && world_.isAlive(session.entity)) {
            if (const Transform* transform = world_.tryGet<Transform>(session.entity)) {
                x = transform->position.x;
                y = transform->position.y;
                where = " at your location";
                placed = true;
            }
        }
        if (!placed) {
            // In the realm the mob is being spawned into, which for a session
            // with no body is the overworld, exactly as `spawnRealm` above is.
            const Vec2 point = pickBotSpawn(spawnRealm);
            x = point.x;
            y = point.y;
            where = " at a random location";
        }

        if (mobIndex != kInvalidIndex && knownRarity) {
            // The console is held to the biome's boss clocks like every other
            // path: while one is cooling down, spawnMob refuses its tier
            // outright. Asked here only so the operator is told why nothing
            // appeared -- at the tier the mob would really stand at, its own
            // floor included.
            const Rarity standing = clampLadderRarity(
                std::max(rarityIndex(rarity), rarityIndex(content().mob(mobIndex).minRarity)));
            if (barredFromPrestige(standing) && spawning_->prestigeRealm(spawnRealm)) {
                out(std::string("Refused: no ") + adminRarityName(standing) +
                    " can stand in a prestige biome");
                return;
            }
            const double cooling =
                spawning_->bossCooldownLeft(standing, spawnRealm, clockMillis_);
            if (cooling > 0.0) {
                const std::string biome = biomeOfRealm(spawnRealm);
                out(std::string("Refused: ") + (biome.empty() ? "this biome" : biomeLabel(biome)) +
                    "'s " + adminRarityName(standing) + " clock is cooling down (ready in " +
                    clockWaitLabel(cooling) + "; see /boss-timers)");
                return;
            }
            bool placedAny = false;
            for (int i = 0; i < count; ++i) {
                Vec2 at{x, y};
                if (!stack && count > 1) {
                    // A ring rather than a pile: spawnMob pushes a point out of
                    // the terrain but does nothing about mobs standing on each
                    // other, so unstacked has to mean actually apart.
                    const double angle = rng_.angle();
                    const double radius = rng_.range(0.0, 40.0 + 8.0 * static_cast<double>(i));
                    at = {x + std::cos(angle) * radius, y + std::sin(angle) * radius};
                }
                // The SIMULATION's clock, not the wall clock. Every timestamp
                // on a mob -- when it last saw a player, when it next decides,
                // when its nest is next due -- is compared against the
                // nowMillis the tick was handed, and a mob stamped from
                // somewhere else is a mob whose grace period has already
                // expired. In the server the two agree; in any harness driving
                // tick() on a clock of its own they do not, and an operator's
                // spawn was being recycled by the very next census.
                if (spawning_->spawnMob(world_, *terrain_, content(), mobIndex, rarity, at,
                                        spawnRealm, clockMillis_, rng_, true, std::nullopt,
                                        options) != NULL_ENTITY) {
                    placedAny = true;
                }
            }
            // An admin's eternal or apex spends the biome's clock just as a
            // wild one does, so the next one there -- wild or typed -- waits a
            // full cooldown. Charged once, after the whole batch: charging on
            // the first would have spawnMob refuse the rest of `amount`, and
            // the extras of a batch are the population pass's to cull anyway.
            if (placedAny) {
                spawning_->chargeBossClock(standing, spawnRealm, clockMillis_);
                persistBossClocks();
            }
        }
        out("Spawned " + (count > 1 ? std::to_string(count) + "x " : std::string()) + words[2] +
            " " + words[1] + where +
            (count > 1 ? (stack ? ", stacked" : ", unstacked") : ""));
        return;
    }

    if (verb == "universal") {
        if (lacks(AdminPower::SpawnMobs)) return;
        const std::string answer = adminUniversal(session, lowerCase(trimmed(rest)));
        if (!answer.empty()) out(answer);
        return;
    }

    if (verb == "triggerspawn" || verb == "trigger_spawn" || verb == "trigger-spawn") {
        if (lacks(AdminPower::SpawnMobs)) return;
        // A biome's own spawn, made to happen now: the mob its bands would
        // grow at that tier, somewhere in one of them (SpawnSystem::
        // triggerSpawn). `spawn` puts a mob of your choosing where you say;
        // this is the natural one, and an eternal or apex is the biome's boss
        // for the next cooldown. The biome and the tier in either order, both
        // optional: the biome you stand in, and its apex.
        Rarity rarity = Rarity::Apex;
        bool rarityGiven = false;
        std::string biomeName;
        for (std::size_t i = 1; i < words.size(); ++i) {
            Rarity parsed = Rarity::Common;
            if (!rarityGiven && parseRarityStrict(words[i], parsed)) {
                rarity = parsed;
                rarityGiven = true;
                continue;
            }
            if (!biomeName.empty()) biomeName += " ";
            biomeName += words[i];
        }
        // Biome names: every staged map's, once each, in map order.
        const auto biomeList = [&] {
            std::vector<std::string> names;
            for (int i = 0; i < worldMaps_.count(); ++i) {
                const std::string name = biomeOfRealm(worldRealm(i));
                if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end()) {
                    names.push_back(name);
                }
            }
            std::string text;
            for (const std::string& name : names) text += (text.empty() ? "" : ", ") + name;
            return text;
        };

        std::vector<Realm> realms;
        if (biomeName.empty()) {
            if (session.playing() && world_.isAlive(session.entity)) {
                realms = realmsOfBiome(biomeOfRealm(realmOf(world_, session.entity)));
            }
            if (realms.empty()) {
                out("Usage: triggerspawn [biome] [rarity]");
                out("  Spawns the mob that biome's bands grow at that rarity, in one of its bands,");
                out("  now. Default: the biome you stand in, and apex. An eternal or apex ignores");
                out("  a cooling clock, then restarts it as a wild one would.");
                out("Biomes: " + biomeList());
                return;
            }
        } else {
            realms = realmsOfBiome(biomeName);
            if (realms.empty()) {
                out("Unknown biome \"" + biomeName + "\". Biomes: " + biomeList());
                return;
            }
        }

        const std::string label = biomeLabel(biomeOfRealm(realms.front()));
        using Outcome = SpawnSystem::TriggeredSpawn::Outcome;
        const SpawnSystem::TriggeredSpawn spawned = spawning_->triggerSpawn(
            world_, *terrain_, content(), realms, rarity, rng_, clockMillis_);
        switch (spawned.outcome) {
        case Outcome::Placed:
            if (spawned.rarity == Rarity::Eternal || spawned.rarity == Rarity::Apex) {
                persistBossClocks();
            }
            out(std::string("Spawned ") + adminRarityName(spawned.rarity) + " " +
                content().mob(spawned.mobIndex).id + " in " + label + " at (" +
                std::to_string(static_cast<long long>(spawned.at.x)) + ", " +
                std::to_string(static_cast<long long>(spawned.at.y)) + ")");
            return;
        case Outcome::NoBand:
            out(label + " has no spawn bands on this server.");
            return;
        case Outcome::BossStanding:
            out(std::string("Refused: ") + label + " already has a wild " +
                adminRarityName(rarity) + " standing (a second would be despawned)");
            return;
        case Outcome::Prestige:
            out(std::string("Refused: no ") + adminRarityName(rarity) +
                " can stand in a prestige biome");
            return;
        case Outcome::NoRoom:
            out("No room: every spot tried in " + label +
                "'s bands was walled in, crowded or too close to a flower. Try again.");
            return;
        }
        return;
    }

    if (verb == "spawn_npc") {
        // A mob all the same, and `hostile` stands it on the mobs' side.
        if (lacks(AdminPower::SpawnMobs)) return;
        // The NPC half of a creature `spawn` makes an enemy of: the same
        // mobs.json entry, standing still (or cruising, if it flies like a
        // bee) with a pool that never moves, where the admin is standing. ANY
        // mob: one with an `npc` block stands on the side it names and offers
        // its service, one without stands as an empty block would have it, on
        // the players' side offering nothing -- and a side typed after the
        // name overrides either, which is how any creature becomes a dummy to
        // test a build on. For the places a map cannot put one -- the maze and
        // the arena are generated -- and for trying an NPC out before drawing
        // it into a map. Not persisted: the maps are where a permanent one
        // belongs.
        if (words.size() < 2) {
            std::string npcTypes;
            for (std::size_t i = 0; i < content().mobCount(); ++i) {
                const MobConfig& mob = content().mob(static_cast<std::uint16_t>(i));
                if (!mob.npc.present) continue;
                if (!npcTypes.empty()) npcTypes += ", ";
                npcTypes += mob.id;
            }
            out("Usage: spawn_npc <mobType> [rarity] [players|hostile|neutral]");
            out("  Places any mob as an NPC where you stand. `spawn` makes it a wild enemy.");
            out("  The side defaults to the mob's `npc` block, else players (can't be hit).");
            out("Mobs with an `npc` block: " +
                (npcTypes.empty() ? std::string("none") : npcTypes));
            return;
        }
        const std::uint16_t mobIndex = content().mobIndex(words[1]);
        if (mobIndex == kInvalidIndex) {
            out("Unknown mob type \"" + words[1] + "\".");
            return;
        }
        // The tier and the side, in either order: each word is one or the
        // other, and a word that is neither is a typo worth saying so about.
        Rarity rarity = Rarity::Common;
        std::optional<Team> side;
        for (std::size_t i = 2; i < words.size(); ++i) {
            const std::string& word = words[i];
            if (word == "players") side = Team::Players;
            else if (word == "hostile") side = Team::Hostiles;
            else if (word == "neutral") side = Team::Neutral;
            else if (!parseRarityStrict(word, rarity)) {
                out("\"" + word + "\" is neither a rarity nor a side (players, hostile, neutral).");
                return;
            }
        }
        const Transform* mine = session.playing() && world_.isAlive(session.entity)
                                    ? world_.tryGet<Transform>(session.entity)
                                    : nullptr;
        if (mine == nullptr) {
            out("spawn_npc puts the NPC where you are standing; join a game first.");
            return;
        }
        // Copied out: the spawn's create relocates rows under the pointer.
        const Vec2 at = mine->position;
        const Realm realm = mine->realm;
        const Entity npc = npcs_->spawnNpc(world_, *terrain_, content(), mobIndex, rarity, at,
                                           realm, clockMillis_, side);
        // Read back rather than echoed: the mob's own floor may have raised
        // the tier, and the side may have come from its `npc` block.
        const Rarity placed = world_.isAlive(npc) ? world_.get<Npc>(npc).rarity : rarity;
        const Team team = world_.isAlive(npc) ? world_.get<Faction>(npc).team : Team::Players;
        const char* sideName = team == Team::Players  ? "players'"
                             : team == Team::Hostiles ? "hostile"
                                                      : "neutral";
        out("Placed a " + std::string(adminRarityName(placed)) + " " + words[1] + " NPC (" +
            sideName + " side) at your location");
        return;
    }

    if (verb == "clear_npcs") {
        // Every NPC, map-placed or not. The map's own are back on the next
        // tick -- they are part of the map -- so what this really clears is
        // whatever spawn_npc put down.
        int removed = 0;
        Query<NpcTag> npcs{world_};
        npcs.each([&](Entity entity, NpcTag&) {
            // As a flower's body goes: a titan's ring and anything it summoned
            // go with it, rather than orbiting nothing.
            destroyBody(entity);
            ++removed;
        });
        out("Removed " + plural(removed, "NPC", "NPCs") +
            " (the ones the maps place come straight back)");
        return;
    }

    // -- teleports ---------------------------------------------------------

    if (verb == "teleport" || verb == "tp") {
        if (words.size() != 4) {
            out("Usage: teleport <username> <x> <y>");
            out("  Examples:");
            out("    teleport Username 5000 3000");
            out("    tp Username 1000 2000  (shorthand)");
            return;
        }
        double x = 0;
        double y = 0;
        if (!parseNumber(words[2], x) || !parseNumber(words[3], y)) {
            out("Invalid coordinates. Usage: teleport <username> <x> <y>");
            return;
        }
        CommandTarget target;
        if (!resolveCommandTarget(words[1], target)) {
            out("Player \"" + words[1] + "\" not found. Use list-players to see available "
                "players.");
            return;
        }
        // Judged against the realm the target is in, which is where it stays.
        const Realm realm = realmOf(world_, target.entity);
        if (!saneCoordinateIn(*terrain_, realm, x, y)) {
            out("Coordinates out of range: (" + words[2] + ", " + words[3] + "). " +
                target.name + "'s realm spans " + realmExtentText(*terrain_, realm) + ".");
            return;
        }
        teleportEntity(target.entity, {x, y});
        out("Teleported player " + target.name + " (" +
            std::to_string(target.session != nullptr
                               ? static_cast<std::uint64_t>(target.session->connection)
                               : static_cast<std::uint64_t>(target.entity)) +
            ") to (" + words[2] + ", " + words[3] + ")");
        return;
    }

    if (verb == "teleport_all" || verb == "tpall" || verb == "teleport_bots" || verb == "tpbots") {
        const bool botsOnly = verb == "teleport_bots" || verb == "tpbots";
        const std::string name = botsOnly ? "teleport_bots" : "teleport_all";
        if (words.size() != 3) {
            out("Usage: " + name + " <x> <y>");
            out(botsOnly ? "  Teleports every bot to (x, y); real players are untouched."
                         : "  Teleports every online player and bot to (x, y).");
            out(botsOnly ? "  Example: teleport_bots 1000 2000   (tpbots works too)"
                         : "  Example: teleport_all 1000 2000   (tpall works too)");
            return;
        }
        double x = 0;
        double y = 0;
        if (!parseNumber(words[1], x) || !parseNumber(words[2], y)) {
            out("Invalid coordinates. Usage: " + name + " <x> <y>");
            return;
        }
        if (!std::isfinite(x) || !std::isfinite(y)) {
            out("Invalid coordinates. Usage: " + name + " <x> <y>");
            return;
        }
        // Everyone is judged against their own realm: a flower in the arena
        // and one on a world map do not share a rectangle, so one point can
        // be inside for some and past the edge for others. Those it does not
        // fit are left where they are and counted, rather than the whole
        // command refused for one body that happens to be elsewhere.
        int movedBots = 0;
        int left = 0;
        for (const Bot& bot : bots_) {
            if (bot.entity == NULL_ENTITY || !world_.isAlive(bot.entity)) continue;
            if (!saneCoordinateIn(*terrain_, realmOf(world_, bot.entity), x, y)) {
                ++left;
                continue;
            }
            teleportEntity(bot.entity, {x, y});
            ++movedBots;
        }
        const auto leftText = [&] {
            return left == 0 ? std::string()
                             : " (" + plural(left, "body", "bodies") + " left in place: (" +
                                   words[1] + ", " + words[2] + ") is outside their realm)";
        };
        if (botsOnly) {
            if (movedBots == 0 && left > 0) {
                out("Coordinates out of range: (" + words[1] + ", " + words[2] +
                    ") is outside every bot's realm.");
                return;
            }
            out("Teleported " + plural(movedBots, "bot", "bots") + " to (" + words[1] + ", " +
                words[2] + ")" + leftText());
            return;
        }
        int moved = 0;
        for (auto& entry : sessions_) {
            if (!entry.second.playing()) continue;
            if (!saneCoordinateIn(*terrain_, realmOf(world_, entry.second.entity), x, y)) {
                ++left;
                continue;
            }
            teleportEntity(entry.second.entity, {x, y});
            ++moved;
        }
        if (moved == 0 && movedBots == 0 && left > 0) {
            out("Coordinates out of range: (" + words[1] + ", " + words[2] +
                ") is outside every player's realm.");
            return;
        }
        out("Teleported " + plural(moved, "player", "players") + " and " +
            plural(movedBots, "bot", "bots") + " to (" + words[1] + ", " + words[2] + ")" +
            leftText());
        return;
    }

    // -- player state ------------------------------------------------------

    if (verb == "corrupt") {
        if (words.size() < 2 || words.size() > 3) {
            out("Usage: corrupt <username> [on|off|toggle]  (default: toggle)");
            return;
        }
        const std::string mode = words.size() == 3 ? lowerCase(words[2]) : "toggle";
        if (mode != "on" && mode != "off" && mode != "toggle") {
            out("Unknown mode \"" + mode + "\". Use on, off or toggle.");
            return;
        }
        CommandTarget target;
        PlayerVisuals* visuals = nullptr;
        if (resolveCommandTarget(words[1], target)) {
            visuals = world_.tryGet<PlayerVisuals>(target.entity);
        }
        if (visuals == nullptr) {
            out("Player \"" + words[1] + "\" not found. Use list-players to see available "
                "players.");
            return;
        }
        // Setting the flag is the whole operation: combat resolves corruption
        // on the live flower every hit, and replication folds it into the face
        // flags, so a ring strung before this still turns hostile.
        visuals->corrupted = mode == "toggle" ? !visuals->corrupted : mode == "on";
        // The harmless opening belongs to the corruption, so it goes with it.
        if (!visuals->corrupted) visuals->corruptionHarmless = false;
        out((visuals->corrupted ? std::string("Corrupted ") : std::string("Cleansed ")) +
            target.name + " (" +
            std::to_string(target.session != nullptr
                               ? static_cast<std::uint64_t>(target.session->connection)
                               : static_cast<std::uint64_t>(target.entity)) +
            ")");
        return;
    }

    if (verb == "phase") {
        const std::string mode = words.size() == 2 ? lowerCase(words[1]) : "toggle";
        if (words.size() > 2 || (mode != "on" && mode != "off" && mode != "toggle")) {
            out("Usage: phase [on|off|toggle]");
            return;
        }
        const auto* input = session.playing() ? world_.tryGet<PlayerInput>(session.entity) : nullptr;
        if (!input || world_.has<Dead>(session.entity)) {
            out("Join the world with a living flower before using phase.");
            return;
        }
        const bool enabled = mode == "toggle" ? !input->adminPhase : mode == "on";
        setAdminPhase(session, enabled);
        out(enabled ? "Phase enabled: you can pass through walls. Use /admin phase to turn it off."
                    : "Phase disabled: normal wall collision restored.");
        return;
    }

    if (verb == "god" || verb == "invulnerable") {
        if (words.size() > 2) {
            out("Usage: god [on|off|toggle]  (default: toggle)");
            return;
        }
        const std::string mode = words.size() == 2 ? lowerCase(words[1]) : "toggle";
        if (mode != "on" && mode != "off" && mode != "toggle") {
            out("Unknown mode \"" + mode + "\". Use on, off or toggle.");
            return;
        }
        Health* health = session.playing() && !world_.has<Dead>(session.entity)
                             ? world_.tryGet<Health>(session.entity)
                             : nullptr;
        if (health == nullptr) {
            out("You have no living flower to make invulnerable. Join the game first.");
            return;
        }
        // Respawn protection that never ends. Every hit in the game asks
        // canHit() first, so a deadline at infinity refuses all of them --
        // poison, sponge repayments and PvP included -- and replication shows
        // the same pale invulnerable health bar the respawn window does.
        //
        // It belongs to the BODY: a new flower (leaving to the title screen
        // and joining again) starts mortal, the way a temporary admin grant
        // ends on respawn.
        const bool on = mode == "toggle" ? !std::isinf(health->invulnerableUntilMillis)
                                         : mode == "on";
        const double until = on ? std::numeric_limits<double>::infinity() : 0.0;
        // Both halves of a split flower: protecting only the steered one would
        // leave the parked half to die and hand control back across it.
        for (const Entity body : {session.entity, session.splitOther}) {
            if (Health* bodyHealth = world_.tryGet<Health>(body)) {
                bodyHealth->invulnerableUntilMillis = until;
            }
        }
        out(on ? "You are now invulnerable. Use god off to undo it."
               : "You are no longer invulnerable.");
        return;
    }

    // -- kill and kick -----------------------------------------------------
    //
    // kill drops a flower where it stands -- the ordinary corpse, death card
    // and respawn, as the admin cursor's removal does, with no killer
    // credited -- and kick takes it out of the world altogether, its client
    // sent back to the title screen the way a talent reset in a prestige
    // biome sends one (LeftWorld). Neither reaches an admin of the caller's
    // own tier or above, ban_admin's rule, nor a full admin from a grant,
    // mute's: a console lent for one life cannot throw its lender out.

    if (verb == "revive") {
        if (words.size() != 2) {
            out("Usage: revive <username|all>");
            return;
        }
        const auto revive = [&](Session& target) {
            if (!target.playing() || !world_.has<Dead>(target.entity)) return false;
            standUpWaveFlower(target, clockMillis_);
            const int slot = trialRealmIndex(target.trialRealm);
            if (slot >= 0) {
                TrialRun& trial = trials_[static_cast<std::size_t>(slot)];
                if (trial.owner == target.connection) {
                    trial.deathCounted = false;
                    trial.reviveAtMillis = 0.0;
                }
            }
            return true;
        };
        if (lowerCase(words[1]) == "all") {
            int revived = 0;
            for (auto& entry : sessions_) {
                if (revive(entry.second)) ++revived;
            }
            const std::string count = plural(revived, "player", "players");
            audit("revived " + count);
            out("Revived " + count + ".");
            return;
        }
        Session* target = sessionForUser(words[1]);
        if (target == nullptr || !target->playing()) {
            out("Player \"" + words[1] + "\" is not in the world.");
            return;
        }
        if (!revive(*target)) {
            out(target->username + "'s flower is not dead.");
            return;
        }
        audit("revived " + target->username);
        out("Revived " + target->username + ".");
        return;
    }

    if (verb == "kill" || verb == "kick") {
        const bool kicking = verb == "kick";
        if (words.size() != 2) {
            out(kicking ? "Usage: kick <username>  (sends them back to the title screen)"
                        : "Usage: kill <username|all>  (kills their flower; they respawn as usual)");
            return;
        }
        const auto dropBodies = [&](const std::array<Entity, 2>& bodies, Session* player) {
            bool felled = false;
            for (const Entity body : bodies) {
                if (!isStanding(world_, body)) continue;
                if (Health* health = world_.tryGet<Health>(body)) health->current = 0;
                world_.add<Dead>(body);
                felled = true;
            }
            if (felled && player != nullptr) {
                if (net::Connection* peer = listener_.find(player->connection)) {
                    sendNotice(*peer, net::NoticeSeverity::Bad, "An admin killed your flower.");
                }
            }
            return felled;
        };
        if (!kicking && lowerCase(words[1]) == "all") {
            int killed = 0;
            for (auto& entry : sessions_) {
                Session& player = entry.second;
                if (!player.playing()) continue;
                if (&player != &session && effectiveAdmin(player) &&
                    ((!session.admin && player.admin) || adminTier(player) <= adminTier(session))) {
                    continue;
                }
                if (dropBodies(bodiesOf(player), &player)) ++killed;
            }
            const std::string count = plural(killed, "player", "players");
            audit("killed " + count);
            out("Killed " + count + ".");
            return;
        }
        CommandTarget target;
        if (!resolveCommandTarget(words[1], target)) {
            out("Player \"" + words[1] + "\" not found. Use list-players to see available "
                "players.");
            return;
        }
        Session* victim = target.session;
        if (victim == nullptr && kicking) {
            out(target.name + " is a bot, and only a player can be kicked. Use kill instead.");
            return;
        }
        if (victim != nullptr && victim != &session && effectiveAdmin(*victim)) {
            if (!session.admin && victim->admin) {
                out(victim->username + " is a full admin and cannot be " +
                    (kicking ? "kicked." : "killed."));
                return;
            }
            const int ownTier = adminTier(session);
            const int theirTier = adminTier(*victim);
            if (theirTier <= ownTier) {
                out("You can only " + verb + " admins of a lower tier than your own (" +
                    adminTierLabel(ownTier) + "). " + victim->username + " is " +
                    adminTierLabel(theirTier) + ".");
                return;
            }
        }
        // Resolved, but its body is on another server: the gateway sends
        // these to the target's server (gwServerForCommand), so this is only
        // a flower between servers.
        if (victim != nullptr && !victim->playing()) {
            out(victim->username + " is not in the world right now. Try again in a moment.");
            return;
        }

        if (kicking) {
            leaveWorld(*victim);
            if (net::Connection* peer = listener_.find(victim->connection)) {
                ByteWriter w;
                w.u8(static_cast<std::uint8_t>(net::ServerMessage::LeftWorld));
                peer->send(w);
                // The answer a LeaveGame gets, which the client expects next.
                sendProfile(*victim, *peer);
                sendNotice(*peer, net::NoticeSeverity::Warning,
                           "An admin sent you back to the title screen.");
            }
            audit("kicked " + victim->username + " to the title screen");
            out("Kicked " + victim->username + " to the title screen.");
            return;
        }

        // Both halves of a split flower, or the player would simply carry on
        // in the half left standing. Health straight to zero, past god mode
        // and respawn protection alike: that is what the command is for.
        const std::array<Entity, 2> bodies =
            victim != nullptr ? bodiesOf(*victim) : std::array<Entity, 2>{target.entity, NULL_ENTITY};
        if (!dropBodies(bodies, victim)) {
            out(target.name + "'s flower is already dead.");
            return;
        }
        audit("killed " + target.name);
        out("Killed " + target.name + ".");
        return;
    }

    if (verb == "set_skin") {
        if (words.size() != 3) {
            out("Usage: set_skin <username> <" + skinNameList("|") + "|none|bitmask>");
            return;
        }
        // A skin name, "none", or a raw bitmask -- the three spellings the
        // reference accepts, resolved in the same order.
        int flags = -1;
        const std::string wanted = lowerCase(words[2]);
        if (wanted == "none") {
            flags = 0;
        } else {
            for (const SkinName& skin : kSkinNames) {
                if (wanted == lowerCase(skin.name)) flags = static_cast<int>(skin.bit);
            }
        }
        if (flags < 0 && (!parseInteger(words[2], flags) || flags < 0)) {
            out("Unknown skin \"" + words[2] + "\". Available: " + skinNameList(", ") +
                ", none, or a numeric bitmask.");
            return;
        }
        CommandTarget target;
        if (!resolveCommandTarget(words[1], target) || target.session == nullptr) {
            out("Player \"" + words[1] + "\" not found. Use list-players to see available "
                "players.");
            return;
        }
        if (PlayerVisuals* visuals = world_.tryGet<PlayerVisuals>(target.entity)) {
            visuals->renderFlags = static_cast<std::uint32_t>(flags);
        }
        // Persisted immediately: a skin is account content, and waiting for
        // the periodic save would lose it to a restart.
        database_.progress(target.session->userId).renderFlags = static_cast<std::uint32_t>(flags);
        database_.markDirty();
        out("Set " + target.name + "'s renderFlags to " + std::to_string(flags) +
            (flags == 0 ? " (default flower)" : ""));
        return;
    }

    if (verb == "give_xp" || verb == "givexp") {
        // Reuse the existing give permission, including full lower-tier
        // admins' self-only exception; no additional rank or privilege.
        const bool toAnyone = adminMay(session, AdminPower::GivePetals);
        if (!toAnyone && !session.admin) {
            out("Temporary admins at this tier cannot give XP.");
            return;
        }
        double amount = 0;
        if (words.size() < 2 || words.size() > 3 || !parseNumber(words[1], amount) ||
            amount == 0 || std::floor(amount) != amount) {
            out("Usage: give_xp <signed whole XP amount> [username] (default: yourself)");
            return;
        }
        Session* target = words.size() == 2 ? &session : sessionForUser(words[2]);
        const Account* account = target ? database_.findUserById(target->userId)
                                       : database_.findUser(words[2]);
        if (!toAnyone && (!account || account->id != session.userId)) {
            out("Admins at this tier can give XP only to themselves.");
            return;
        }
        if (!account) { out("Player not found."); return; }
        // Removing progress follows the database editor's existing rank rule.
        if (amount < 0 && account->id != session.userId && account->admin &&
            account->adminTier <= adminTier(session)) {
            out("Only a higher-ranked admin can remove XP from another admin.");
            return;
        }
        if (target && (target->arena || target->eventKit || target->elsewhere.state.arena ||
                       target->elsewhere.state.eventKit)) {
            out("XP cannot be granted during an arena run. Leave the arena first.");
            return;
        }
        const bool maze = target && (target->playingIn(Realm::Maze) ||
                                     (playingElsewhere(*target) &&
                                      target->elsewhere.state.realm == Realm::Maze));
        PlayerRecord& record = database_.progress(account->id);
        const PlayerProgress* live = target && target->playing()
            ? world_.tryGet<PlayerProgress>(target->entity) : nullptr;
        const double before = live ? live->totalXp : maze ? record.mazeTotalXp : record.totalXp;
        const double after = std::max(0.0, before + amount);
        if (!std::isfinite(before) || before < 0 || !std::isfinite(after) || after == before) {
            out("XP grant refused: invalid balance, overflow, or amount too small for this total.");
            return;
        }
        // Bank earned XP first, then use the editor's existing refresh path
        // to update both split bodies, levels, stats and the online profile.
        if (target) persistPlayer(*target);
        (maze ? record.mazeTotalXp : record.totalXp) = after;
        database_.markDirty();
        adminDbRefreshLive(account->id);
        out("Gave " + words[1] + (maze ? " maze XP to " : " XP to ") + account->username +
            ". Level: " + std::to_string(levelFromTotalXp(after).level) + ".");
        audit("gave " + words[1] + (maze ? " maze XP to " : " XP to ") + account->username);
        return;
    }

    if (verb == "give") {
        // A tier that may give petals gives them to anyone. A database admin
        // of a lower tier gives them to their own account only -- "own" by
        // the session's account id, never by a name. A temporary grant below
        // the giving tiers gives nothing at all: otherwise a tier 3 admin
        // could hand petals to anyone by lending them the console.
        const bool toAnyone = adminMay(session, AdminPower::GivePetals);
        const std::string givingTiers =
            "tiers 1-" + std::to_string(lowestTierWith(AdminPower::GivePetals));
        if (!toAnyone && !session.admin) {
            out("A temporary tier " + std::to_string(adminTier(session)) +
                " admin cannot give petals (" + givingTiers + " only).");
            return;
        }
        // Asked before "not found", so a refused tier learns nothing of which
        // offline accounts exist.
        const auto refusedFor = [&](const std::string& userId) {
            if (toAnyone || (!userId.empty() && userId == session.userId)) return false;
            out("Tier " + std::to_string(adminTier(session)) +
                " admins can give petals only to themselves (" + givingTiers +
                " give to anyone).");
            return true;
        };
        if (words.size() >= 2 && lowerCase(words[1]) == "all") {
            Rarity rarity = Rarity::Common;
            int amount = 0;
            if (words.size() < 4 || !parseRarityStrict(lowerCase(words[2]), rarity) ||
                !parseInteger(words[3], amount) || amount < 1 || amount > kMaxStackCount) {
                out("Usage: give all <rarity> <amount> [username] [--exclude <petal> ...] (1 to " +
                    std::to_string(kMaxStackCount) + ")");
                return;
            }
            std::size_t next = 4;
            const bool self = next == words.size() || words[next] == "--exclude";
            const std::string username = self ? std::string() : words[next++];
            std::vector<bool> excluded(content().petalCount(), false);
            std::string excludedNames;
            if (next < words.size()) {
                if (words[next++] != "--exclude" || next == words.size()) {
                    out("Usage: give all <rarity> <amount> [username] [--exclude <petal> ...]");
                    return;
                }
                for (; next < words.size(); ++next) {
                    // Accept space-separated IDs and comma-separated lists.
                    std::size_t begin = 0;
                    do {
                        const std::size_t comma = words[next].find(',', begin);
                        const std::string name = lowerCase(words[next].substr(begin, comma - begin));
                        const std::uint16_t index = content().petalIndex(name);
                        if (name.empty() || index == kInvalidIndex) {
                            out("Unknown excluded petal \"" + name + "\". Nothing was given.");
                            return;
                        }
                        if (!excluded[index]) {
                            excluded[index] = true;
                            excludedNames += (excludedNames.empty() ? "" : ", ") + name;
                        }
                        if (comma == std::string::npos) break;
                        begin = comma + 1;
                    } while (true);
                }
            }
            CommandTarget target;
            target.session = !self ? sessionForUser(username) : nullptr;
            const bool online = target.session != nullptr;
            const Account* offline = !self && !online ? database_.findUser(username) : nullptr;
            const std::string userId = self ? session.userId
                : online ? target.session->userId : offline != nullptr ? offline->id : std::string();
            if (refusedFor(userId)) return;
            if (userId.empty()) {
                out("Player \"" + username + "\" not found.");
                return;
            }
            PlayerRecord& record = database_.progress(userId);
            // The files' petals: a petal design is the Custom mode's alone.
            for (std::size_t i = 0; i < content().filePetalCount(); ++i) {
                if (excluded[i]) continue;
                record.addItem(rarity, "petal_" + content().petal(i).id, amount);
            }
            database_.markDirty();
            // One profile for the whole batch, rather than one per petal.
            if (self) sendProfile(session, connection);
            else if (online) sendProfile(*target.session);
            out("Gave " + std::to_string(amount) + "x every " + adminRarityName(rarity) +
                " petal" + (excludedNames.empty() ? std::string() : " except " + excludedNames) +
                " to " + (self ? std::string("yourself") : username) + ".");
            audit("gave " + std::to_string(amount) + "x every " + adminRarityName(rarity) + " petal" +
                  (excludedNames.empty() ? std::string() : " except " + excludedNames) + " to " +
                  (self ? session.username : database_.canonicalUsername(username)));
            return;
        }
        if (words.size() < 4 || words.size() > 5) {
            out("Usage: give <username> <itemType> <rarity> [amount]");
            out("       give all <rarity> <amount> [username] [--exclude <petal> ...]");
            out("  amount: how many to give (default 1).");
            out("  Works for online players and offline accounts alike, by account name");
            out("  \xE2\x80\x94 offline gives are saved directly to the account.");
            out("  Examples:");
            out("    give Username basic rare");
            out("    give Username rose legendary 5");
            out("  Item types:");
            out("    Petals: any petal type (e.g., basic, rose, stinger)");
            out("  Valid rarities: " + rarityList());
            return;
        }
        int amount = 1;
        if (words.size() == 5 && (!parseInteger(words[4], amount) || amount < 1)) {
            out("Invalid amount \"" + words[4] + "\". Amount must be a whole number from 1 to " +
                std::to_string(kMaxStackCount) + ".");
            return;
        }
        const std::string itemType = lowerCase(words[2]);
        const std::string rarityText = lowerCase(words[3]);
        Rarity rarity = Rarity::Common;
        if (!parseRarityStrict(rarityText, rarity)) {
            out("Invalid rarity. Valid rarities: " + rarityList());
            return;
        }
        // A skin-studio petal design lives only in the Custom mode's records,
        // never an account's bag: it is no item type here.
        const std::uint16_t petalIndex =
            isCustomPetalId(itemType) ? kInvalidIndex : content().petalIndex(itemType);
        if (petalIndex == kInvalidIndex) {
            out("Petal type \"" + itemType + "\" does not exist or does not have rarity \"" +
                rarityText + "\"");
            return;
        }

        // Online by account name, otherwise straight into the persisted
        // account: a give that only worked for people currently logged in is
        // half a command, and the live inventory is rebuilt from the record on
        // the next connection anyway.
        CommandTarget target;
        target.session = sessionForUser(words[1]);
        const bool online = target.session != nullptr;
        if (online) target.name = target.session->username;
        const std::string userId =
            online ? target.session->userId
                   : [&] {
                         const Account* account = database_.findUser(words[1]);
                         return account != nullptr ? account->id : std::string();
                     }();
        if (refusedFor(userId)) return;
        if (userId.empty()) {
            out("Player \"" + words[1] + "\" not found. Use list-players to see online players, "
                "or double-check the username for offline accounts.");
            return;
        }

        PlayerRecord& record = database_.progress(userId);
        record.addItem(rarity, "petal_" + content().petal(petalIndex).id, amount);
        database_.markDirty();
        if (online) sendProfile(*target.session);
        const std::string amountLabel = amount > 1 ? std::to_string(amount) + "x " : std::string();
        out("Gave " + amountLabel + adminRarityName(rarity) + " " + itemType + " petal to " +
            (online ? target.name + " (" + std::to_string(target.session->connection) + ")"
                    : database_.canonicalUsername(words[1]) + " (offline)"));
        audit("gave " + std::to_string(amount) + "x " + adminRarityName(rarity) + " " + itemType + " to " +
              (online ? target.name : database_.canonicalUsername(words[1]) + " (offline)"));
        return;
    }

    if (verb == "take") {
        // The reverse of give, under the same power: tiers that may give to
        // anyone may take from anyone. Taking from another admin follows the
        // database editor's rank rule, as removing XP does. The bag is
        // emptied first, then worn copies are taken off the bar.
        if (words.size() < 4 || words.size() > 5) {
            out("Usage: take <username> <petal> <rarity|all> [amount|all]");
            out("  amount: how many to take (default 1); \"all\" takes every copy.");
            out("  Takes from the bag first, then from equipped slots.");
            out("  Examples: take Username rose legendary 5   take Username mjolnir all all");
            out("  Valid rarities: " + rarityList());
            return;
        }
        if (!adminMay(session, AdminPower::GivePetals)) {
            out("Tier " + std::to_string(adminTier(session)) + " admins cannot take petals (tiers 1-" +
                std::to_string(lowestTierWith(AdminPower::GivePetals)) + " only).");
            return;
        }
        const std::string itemType = lowerCase(words[2]);
        // A skin-studio petal design lives only in the Custom mode's records,
        // never an account's bag: it is no item type here.
        const std::uint16_t petalIndex =
            isCustomPetalId(itemType) ? kInvalidIndex : content().petalIndex(itemType);
        if (petalIndex == kInvalidIndex) {
            out("Petal type \"" + itemType + "\" does not exist.");
            return;
        }
        const std::string rarityText = lowerCase(words[3]);
        const bool everyRarity = rarityText == "all";
        Rarity only = Rarity::Common;
        if (!everyRarity && !parseRarityStrict(rarityText, only)) {
            out("Invalid rarity. Valid rarities: " + rarityList() + ", or all");
            return;
        }
        const bool takeAll = words.size() == 5 && lowerCase(words[4]) == "all";
        int amount = 1;
        if (words.size() == 5 && !takeAll && (!parseInteger(words[4], amount) || amount < 1)) {
            out("Invalid amount \"" + words[4] + "\". Use a whole number from 1, or all.");
            return;
        }
        Session* online = sessionForUser(words[1]);
        const Account* account = online ? database_.findUserById(online->userId)
                                        : database_.findUser(words[1]);
        if (!account) {
            out("Player \"" + words[1] + "\" not found.");
            return;
        }
        if (account->id != session.userId && account->admin &&
            account->adminTier <= adminTier(session)) {
            out("Only a higher-ranked admin can take petals from another admin.");
            return;
        }
        const std::string key = "petal_" + content().petal(petalIndex).id;
        PlayerRecord& record = database_.progress(account->id);
        std::int64_t taken = 0;
        std::string detail;
        for (int tier = 0; tier < kRarityCount; ++tier) {
            const Rarity rarity = static_cast<Rarity>(tier);
            if (!everyRarity && rarity != only) continue;
            int left = takeAll ? std::numeric_limits<int>::max() : amount;
            int here = 0;
            const int inBag = std::min(left, record.itemCount(rarity, key));
            if (inBag > 0) {
                record.addItem(rarity, key, -inBag);
                left -= inBag;
                here += inBag;
            }
            // Then off the bar, the secondary row before the active one.
            for (std::size_t slot = record.loadout.size(); slot-- > 0 && left > 0;) {
                std::optional<StoredItem>& worn = record.loadout[slot];
                if (!worn || worn->petalType != content().petal(petalIndex).id ||
                    worn->rarity != rarity) {
                    continue;
                }
                worn.reset();
                --left;
                ++here;
            }
            if (here > 0) {
                taken += here;
                detail += (detail.empty() ? "" : ", ") + std::to_string(here) + "x " +
                          adminRarityName(rarity);
            }
        }
        if (taken == 0) {
            out(account->username + " has no " + itemType +
                (everyRarity ? std::string() : std::string(" at ") + adminRarityName(only)) + " to take.");
            return;
        }
        database_.markDirty();
        // Rebuilds the live flower's petals from the edited bar and sends the
        // profile, as the database editor does after a loadout edit.
        adminDbRefreshLive(account->id);
        out("Took " + detail + " " + itemType + " from " + account->username +
            (online ? std::string() : " (offline)") + ".");
        audit("took " + detail + " " + itemType + " from " + account->username);
        return;
    }

    // -- moderation --------------------------------------------------------

    if (verb == "grant_admin" || verb == "revoke_admin") {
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
        const int ownTier = adminTier(session);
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
        if (!resolveCommandTarget(words[1], target) || target.session == nullptr) {
            out("Player \"" + words[1] + "\" not found. Use list-players to see available "
                "players.");
            return;
        }
        const std::string grantId = std::to_string(target.session->connection);
        net::Connection* peer = listener_.find(target.session->connection);
        if (granting) {
            if (target.session->admin) {
                out(target.name + " is already a full admin.");
                return;
            }
            // A banned admin's session holds no standing, so the test above
            // passes them; a grant would be the way round the ban.
            const Account* held = std::as_const(database_).findUserById(target.session->userId);
            if (held != nullptr && held->adminBanned) {
                out(target.name + " is banned from admin permissions. unban_admin lifts it.");
                return;
            }
            if (tempAdmins_.count(target.session->connection) != 0) {
                out(target.name + " already has a temporary admin grant.");
                return;
            }
            tempAdmins_[target.session->connection] = {
                session.username, static_cast<double>(database_.nowMillis()), tier};
            if (peer != nullptr) {
                // Resent so the grantee's own client learns it is admin and
                // stops hiding the /admin rows in its command autocomplete.
                sendSkinCatalog(*target.session, *peer);
                sendSystem(*peer, "<span style=\"color: #ffb74d;\">You have been granted tier " +
                                      std::to_string(tier) +
                                      " admin commands until you respawn. Use /admin "
                                      "&lt;command&gt; or /help.</span>");
            }
            out("Granted temporary admin to " + target.name + " (" + grantId + ") at tier " +
                std::to_string(tier) + " until they respawn.");
            audit("granted temporary tier " + std::to_string(tier) + " admin to " + target.name);
            return;
        }
        if (tempAdmins_.count(target.session->connection) == 0) {
            out(target.name + " has no temporary admin grant.");
            return;
        }
        revokeTempAdmin(target.session->connection);
        if (peer != nullptr) {
            sendSystem(*peer, "<span style=\"color: #ff8866;\">Your temporary admin access has "
                              "been revoked.</span>");
        }
        out("Revoked temporary admin from " + target.name + " (" + grantId + ").");
        return;
    }

    if (verb == "ban_admin" || verb == "unban_admin") {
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
        Account* account = database_.findUser(words[1]);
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
        const int ownTier = adminTier(session);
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
        account->adminBannedAtMillis = banning ? database_.nowMillis() : 0;
        account->adminBannedBy = banning ? session.username : std::string();
        database_.markDirty();
        // The echo reaches the sender alone, so the log is the one record.
        std::printf("[admin] %s %s %s (tier %d)\n", session.username.c_str(),
                    banning ? "banned" : "unbanned", account->username.c_str(), account->adminTier);
        const bool online = sessionForUser(account->username) != nullptr;
        restateAdminStanding(*account,
                             banning ? "<span style=\"color: #ff8866;\">You have been banned from "
                                       "using admin permissions by a higher-tier admin.</span>"
                                     : "<span style=\"color: #6eff6e;\">Your admin permissions "
                                       "have been restored.</span>");
        const std::string who =
            account->username + " (tier " + std::to_string(account->adminTier) + ")";
        out((banning ? "Banned " + who + " from admin permissions"
                     : "Unbanned " + who + ": admin permissions restored") +
            (online ? "." : " (offline)."));
        return;
    }

    if (verb == "promote_admin" || verb == "demote_admin") {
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
            out("Usage: " + verb + " <username> [tier]  (default: one tier " +
                (raising ? "up" : "down") + ")");
            return;
        }
        // Moves an admin, never makes or unmakes one: who holds the flag is
        // still decided on the server's own machine (admin_db.cpp).
        Account* account = database_.findUser(words[1]);
        if (account == nullptr) {
            out("No account named \"" + words[1] + "\" exists.");
            return;
        }
        if (!account->admin) {
            out(account->username + " is not a full admin. A temporary grant's tier is chosen "
                                    "with grant_admin.");
            return;
        }
        const int ownTier = adminTier(session);
        const int from = account->adminTier;
        if (from <= ownTier) {
            out("You can only " + doing + " admins of a lower tier than your own (" +
                adminTierLabel(ownTier) + "). " + account->username + " is " +
                adminTierLabel(from) + ".");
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
            out("You can promote up to your own tier (tier " + std::to_string(ownTier) +
                ") only.");
            return;
        }
        if (raising ? to >= from : to <= from) {
            out(account->username + " is already tier " + std::to_string(from) + "; " + verb +
                " only " + (raising ? "raises" : "lowers") + " a tier.");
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
        database_.markDirty();
        std::printf("[admin] %s %s %s from tier %d to tier %d\n", session.username.c_str(),
                    raising ? "promoted" : "demoted", account->username.c_str(), from, to);
        const bool online = sessionForUser(account->username) != nullptr;
        restateAdminStanding(*account, std::string("<span style=\"color: ") +
                                           (raising ? "#6eff6e" : "#ff8866") +
                                           ";\">You have been " +
                                           (raising ? "promoted" : "demoted") + " to tier " +
                                           std::to_string(to) + " admin.</span>");
        out(std::string(raising ? "Promoted " : "Demoted ") + account->username + " from tier " +
            std::to_string(from) + " to tier " + std::to_string(to) +
            (online ? "." : " (offline)."));
        return;
    }

    if (verb == "rename" || verb == "change_username" || verb == "set_username") {
        // Tier 1 and the owner (server/admin_tiers.h). By account name, online
        // or not, as mute is: the name is the account's, not the session's.
        if (lacks(AdminPower::RenameAccounts)) return;
        if (words.size() != 3) {
            out("Usage: " + verb + " <username> <new username>");
            return;
        }
        const Account* account = std::as_const(database_).findUser(words[1]);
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
            } else if (const Session* holder = sessionForUser(oldName)) {
                theirTier = adminTier(*holder);
            }
            if (account->admin && !session.admin) {
                out(oldName + " is a full admin. Only a full admin can rename one.");
                return;
            }
            const int ownTier = adminTier(session);
            if (theirTier != kNotAnAdmin && theirTier <= ownTier) {
                out("You can only rename admins of a lower tier than your own (" +
                    adminTierLabel(ownTier) + "). " + oldName + " is " +
                    adminTierLabel(theirTier) + ".");
                return;
            }
        }
        // Every rule a player's own pick is held to -- shape, the chat filter,
        // the guest names, a name another account holds in any case -- and a
        // guest stays a guest, free to pick its own name once still.
        std::string reason;
        if (!database_.renameUser(userId, requested, reason, /*keepGuest=*/true)) {
            out("Could not rename " + oldName + ": " + reason);
            return;
        }
        const std::string newName = std::as_const(database_).findUserById(userId)->username;
        audit("renamed the account " + oldName + " to " + newName + " (" + userId + ")");
        // Before carryAccountRename moves the session onto the new name.
        const bool online = sessionForUser(oldName) != nullptr;
        carryAccountRename(userId, oldName, newName);
        if (userId != session.userId) {
            for (auto& [id, peerSession] : sessions_) {
                if (!peerSession.authenticated() || peerSession.userId != userId) continue;
                if (net::Connection* peer = listener_.find(peerSession.connection)) {
                    sendSystem(*peer, "<span style=\"color: #ffcc66;\">An admin changed your "
                                      "username to " + escapedMarkup(newName) + ".</span>");
                }
            }
        }
        out("Renamed " + oldName + " to " + newName + (online ? "." : " (offline)."));
        return;
    }

    if (verb == "db" || verb == "database" || verb == "db_editor") {
        // The database flag, as grant_admin checks it: the editor resets
        // passwords and rewrites any record, which a console lent for one life
        // must not reach.
        if (!session.admin) {
            out("Only a full admin can open the database editor.");
            return;
        }
        // And a tier that may give petals: the editor writes any bag, which
        // would be the way round `give` for every tier that may not.
        if (!adminMay(session, AdminPower::GivePetals)) {
            out("Tier " + std::to_string(adminTier(session)) +
                " admins cannot open the database editor: it can write any player's petals "
                "(tiers 1-" + std::to_string(lowestTierWith(AdminPower::GivePetals)) + " only).");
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
        const std::string fixedKey = config_.fixedAdminDbKey;
        const std::string whereTheKeyIs =
            fixedKey.empty()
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
            if (!admin_db::readKeyFile(adminDbKeyPath_, key, error)) {
                std::printf("[admin] database editor locked: %s\n", error.c_str());
                out(std::string("The database editor is locked: ") + admin_db::kKeyFileName +
                    " on the server is missing or unusable. The server log says why.");
                return;
            }
        }
        if (!admin_db::keyMatches(words[1], key)) {
            std::printf("[admin] wrong database editor key from %s\n", session.username.c_str());
            out("Wrong database editor key." +
                (fixedKey.empty() ? std::string() : whereTheKeyIs));
            return;
        }
        session.adminDbUnlockedFor = session.userId;
        sendAdminDbOpen(connection, words.size() >= 3 ? words[2] : std::string());
        out(words.size() >= 3 ? "Opened the database editor on " + words[2] + "."
                              : std::string("Opened the database editor."));
        return;
    }

    if (verb == "list_admins") {
        // Temporary grants, and banned admins. Permanent admins in good
        // standing are a database flag, not a thing with a lifetime, and
        // listing them here would read as if they were about to expire.
        const double now = static_cast<double>(database_.nowMillis());
        if (tempAdmins_.empty()) {
            out("No temporary admin grants are active.");
        } else {
            out("Temporary admins (" + std::to_string(tempAdmins_.size()) + "):");
            for (const auto& [id, grant] : tempAdmins_) {
                const Session* holder = sessionFor(id);
                const std::string name = holder != nullptr ? holder->username : "Unknown";
                out(name + " (" + std::to_string(id) + ") \xE2\x80\x94 tier " +
                    std::to_string(grant.tier) + ", granted by " + grant.grantedBy + ", " +
                    std::to_string(static_cast<long>((now - grant.grantedAtMillis) / 1000)) +
                    "s ago");
            }
        }
        std::vector<std::string> banned;
        for (const std::string& username : database_.usernames()) {
            // The const lookup, as delete_guests reads.
            const Account* account = std::as_const(database_).findUser(username);
            if (account == nullptr || !account->admin || !account->adminBanned) continue;
            banned.push_back(account->username + " \xE2\x80\x94 " +
                             adminTierLabel(account->adminTier) + ", banned by " +
                             (account->adminBannedBy.empty() ? std::string("Unknown")
                                                             : account->adminBannedBy) +
                             (account->adminBannedAtMillis != 0
                                  ? ", " + agoLabel(static_cast<std::int64_t>(now) -
                                                    account->adminBannedAtMillis)
                                  : std::string()));
        }
        if (!banned.empty()) {
            out("Banned admins (" + std::to_string(banned.size()) + "):");
            for (const std::string& row : banned) out("  " + row);
        }
        return;
    }

    if (verb == "mute" || verb == "unmute") {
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
            if (setMuted(session, name, muting, said)) ++changed;
            lines.push_back(said);
        }
        if (lines.size() == 1) {
            out(lines[0]);
            return;
        }
        outEach(lines);
        out((muting ? "Muted " : "Unmuted ") + std::to_string(changed) + " of " +
            plural(static_cast<int>(lines.size()), "account", "accounts") + ".");
        return;
    }

    if (verb == "grant_mod" || verb == "revoke_mod") {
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
        if (!targets(1, granting ? "make them chat moderators" : "take chat moderator from them",
                     found, nullptr)) {
            return;
        }
        std::vector<std::string> lines;
        int changed = 0;
        for (const std::string& userId : found.ids) {
            const Account* seen = std::as_const(database_).findUserById(userId);
            if (seen == nullptr) continue;
            if (seen->chatModerator == granting) {
                lines.push_back(seen->username + (granting ? " is already a chat moderator."
                                                           : " is not a chat moderator."));
                continue;
            }
            Account* account = database_.findUserById(userId);
            account->chatModerator = granting;
            account->chatModeratorBy = granting ? session.username : std::string();
            database_.markDirty();
            ++changed;
            std::printf("[admin] %s %s %s\n", session.username.c_str(),
                        granting ? "made a chat moderator of" : "took chat moderator from",
                        account->username.c_str());
            bool online = false;
            for (auto& [id, other] : sessions_) {
                if (!other.authenticated() || other.userId != account->id) continue;
                online = true;
                net::Connection* peer = listener_.find(id);
                if (peer == nullptr) continue;
                // The catalog's leading byte is where the client learns it, and
                // what shows or hides the /mod rows in its autocomplete.
                sendSkinCatalog(other, *peer);
                sendSystem(*peer, granting
                                      ? "<span style=\"color: #6eff6e;\">You are now a chat "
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
        out((granting ? "Made " + std::to_string(changed) + " of " +
                            plural(static_cast<int>(lines.size()), "account", "accounts") +
                            " chat moderators."
                      : "Took chat moderator from " + std::to_string(changed) + " of " +
                            plural(static_cast<int>(lines.size()), "account", "accounts") + "."));
        return;
    }

    if (verb == "list_mods") {
        std::vector<std::string> rows;
        for (const std::string& username : database_.usernames()) {
            const Account* account = std::as_const(database_).findUser(username);
            if (account == nullptr || !account->chatModerator) continue;
            rows.push_back(account->username +
                           (account->chatModeratorBy.empty()
                                ? std::string()
                                : " \xE2\x80\x94 made by " + account->chatModeratorBy) +
                           (sessionForUser(account->username) != nullptr ? ", online" : ""));
        }
        if (rows.empty()) {
            out("There are no chat moderators. grant_mod <username> makes one.");
            return;
        }
        out("Chat moderators (" + std::to_string(rows.size()) + "):");
        for (const std::string& row : rows) out("  " + row);
        return;
    }

    if (verb == "unmute_all") {
        // Every account, online or not: the flag lives on the account and a
        // mute that survived because its owner was logged out is not lifted.
        int lifted = 0;
        for (const std::string& name : database_.usernames()) {
            // Read through the const lookup first: the mutable one drops the
            // row's cached text, and every account would be re-serialised.
            const Account* seen = std::as_const(database_).findUser(name);
            if (seen == nullptr || !seen->muted) continue;
            Account* account = database_.findUser(name);
            account->muted = false;
            account->mutedAtMillis = 0;
            account->mutedBy.clear();
            noteMute(*account, session, false, true);
            ++lifted;
            Session* holder = sessionForUser(account->username);
            if (holder == nullptr) continue;
            if (net::Connection* peer = listener_.find(holder->connection)) {
                sendSystem(*peer, "<span style=\"color: #6eff6e;\">You have been unmuted and "
                                  "can send chat messages again.</span>");
            }
        }
        if (lifted == 0) {
            out("Nobody is muted.");
            return;
        }
        database_.markDirty();
        out("Unmuted " + plural(lifted, "account", "accounts") + ".");
        return;
    }

    if (verb == "mute_history" || verb == "mutelog") {
        // Who muted and unmuted whom, and when: tier 1's and the owner's, as
        // a record of what the other tiers and the moderators did. Read off
        // the accounts through the const lookup, so looking writes nothing.
        if (lacks(AdminPower::MuteHistory)) return;
        if (words.size() > 2) {
            out("Usage: mute_history [username]");
            return;
        }
        const std::int64_t now = database_.nowMillis();
        // "boss (tier 2)", with the name it goes by now if it has changed.
        const auto actor = [&](const Account::MuteEvent& event) {
            std::string name = event.by.empty() ? std::string("Unknown") : event.by;
            if (!event.byId.empty()) {
                const Account* still = std::as_const(database_).findUserById(event.byId);
                if (still != nullptr && still->username != event.by) {
                    name += " (now " + still->username + ")";
                }
            }
            std::string standing = event.standing;
            if (event.all) standing += standing.empty() ? "unmute_all" : ", unmute_all";
            return standing.empty() ? name : name + " (" + standing + ")";
        };
        const auto when = [&](std::int64_t at) {
            return at != 0 ? utcTimestamp(at) + " (" + agoLabel(now - at) + ")"
                           : std::string("at an unknown time");
        };
        constexpr std::size_t kShown = 30;

        if (words.size() == 2) {
            const Account* account = std::as_const(database_).findUser(words[1]);
            if (account == nullptr) {
                out("No account named \"" + words[1] + "\" exists.");
                return;
            }
            const std::vector<Account::MuteEvent>& history = account->muteHistory;
            if (history.empty()) {
                out(account->username + " has never been muted or unmuted" +
                    (account->muted ? " since mutes were recorded (muted now" +
                                          (account->mutedBy.empty()
                                               ? std::string()
                                               : " by " + account->mutedBy) +
                                          ")."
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
                    (event.muted ? "muted by " : "unmuted by ") + actor(event));
            }
            return;
        }

        // No name: the newest across every account, online or not.
        struct Row {
            std::int64_t at;
            std::string text;
        };
        std::vector<Row> rows;
        for (const std::string& name : database_.usernames()) {
            const Account* account = std::as_const(database_).findUser(name);
            if (account == nullptr) continue;
            for (const Account::MuteEvent& event : account->muteHistory) {
                rows.push_back({event.atMillis, when(event.atMillis) + " \xE2\x80\x94 " +
                                                    account->username +
                                                    (event.muted ? " muted by " : " unmuted by ") +
                                                    actor(event)});
            }
        }
        if (rows.empty()) {
            out("No mutes or unmutes have been recorded.");
            return;
        }
        std::stable_sort(rows.begin(), rows.end(),
                         [](const Row& a, const Row& b) { return a.at < b.at; });
        out("Recent mutes and unmutes, oldest first (mute_history <username> for one account):");
        const std::size_t from = rows.size() > kShown ? rows.size() - kShown : 0;
        if (from > 0) out("  ... and " + std::to_string(from) + " earlier");
        for (std::size_t i = from; i < rows.size(); ++i) out("  " + rows[i].text);
        return;
    }

    // -- star codes --------------------------------------------------------

    // Every code verb is a giving tier's. A code is stars, and stars are
    // petals at the shop -- one minted unlimited by a tier that may not give
    // was a `give` to everyone it was passed to. Listing them is the same:
    // a live code read off the list redeems on any account.
    if (verb == "generate_code" || verb == "gen_code") {
        if (lacks(AdminPower::GivePetals)) return;
        if (words.size() < 2) {
            out("Usage: generate_code <stars> [maxUses]");
            out("  Default maxUses is 1. Use 0 for unlimited.");
            out("  Examples:");
            out("    generate_code 100  (single use)");
            out("    generate_code 500 10  (max 10 uses)");
            out("    generate_code 1000 0  (unlimited uses)");
            out("    gen_code 1000  (shorthand, single use)");
            return;
        }
        // parseNumber, not parseInteger: the codes the reference mints are
        // JS numbers, and a 32-bit parse turns a ten-billion-star code into
        // whatever the wrap lands on.
        double stars = 0;
        if (!parseNumber(words[1], stars) || !(stars >= 1.0)) {
            out("Invalid stars amount. Usage: generate_code <stars> [maxUses]");
            out("  Default maxUses is 1. Use 0 for unlimited.");
            return;
        }
        // A maxUses that does not parse leaves the default of 1 standing, as
        // it does in the reference; only a valid 0 means unlimited.
        int maxUses = 1;
        if (words.size() >= 3) {
            int requested = 0;
            if (parseInteger(words[2], requested) && requested >= 0) maxUses = requested;
        }

        Json& codes = database_.rawTable("codes");
        std::string code;
        for (int attempt = 0; attempt < 100; ++attempt) {
            code = mintCode();
            if (!codes.contains(code)) break;
            code.clear();
        }
        if (code.empty()) {
            out("Failed to generate unique code after 100 attempts");
            return;
        }

        stars = std::floor(stars);

        Json entry = Json::object();
        entry["code"] = code;
        entry["stars"] = stars;
        // Absent rather than zero for unlimited, which is the shape the
        // browser build wrote and handleRedeemCode already reads: it treats a
        // maxUses of 0 as no limit, and an absent key reads as 0.
        if (maxUses > 0) entry["maxUses"] = maxUses;
        entry["uses"] = 0;
        entry["usedBy"] = Json::array();
        entry["createdBy"] = session.username;
        entry["createdAt"] = static_cast<double>(database_.nowMillis());
        codes[code] = std::move(entry);
        database_.markDirty();

        out("[CODE GENERATED]");
        out("Code: " + code);
        out("Stars: " + wholeNumber(stars));
        out(maxUses > 0 ? "Max Uses: " + std::to_string(maxUses) : "Max Uses: Unlimited");
        out("Created by: " + session.username);
        out("Players can redeem this code in the shop!");
        // Not the code itself: it is a bearer credential for stars, and the
        // log is read by more than its holder. The table keeps createdBy.
        audit("generated a star code worth " + wholeNumber(stars) + " stars, " +
              (maxUses > 0 ? std::to_string(maxUses) + " use(s)" : std::string("unlimited uses")));
        return;
    }

    if (verb == "list_codes") {
        if (lacks(AdminPower::GivePetals)) return;
        const Json& codes = database_.storedTable("codes");
        if (!codes.isObject() || codes.keys().empty()) {
            out("No codes have been generated.");
            return;
        }
        out("[GENERATED CODES] (" + std::to_string(codes.keys().size()) + " total)");
        for (const std::string& code : codes.keys()) {
            const Json& entry = codes[code];
            const int maxUses = entry["maxUses"].asInt(0);
            out("Code: " + code);
            out("  Stars: " + wholeNumber(entry["stars"].asDouble(0)));
            out("  Uses: " + std::to_string(entry["uses"].asInt(0)) +
                (maxUses > 0 ? "/" + std::to_string(maxUses) : std::string(" (unlimited)")));
            out("  Created by: " + entry["createdBy"].asString("Unknown"));
            const std::int64_t createdAt = static_cast<std::int64_t>(entry["createdAt"].asDouble(0));
            if (createdAt > 0) out("  Created: " + localeTimestamp(createdAt));
        }
        return;
    }

    if (verb == "delete_code") {
        if (lacks(AdminPower::GivePetals)) return;
        if (words.size() != 2) {
            out("Usage: delete_code <code>");
            return;
        }
        std::string code = words[1];
        for (char& c : code) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        Json& codes = database_.rawTable("codes");
        if (!codes.contains(code)) {
            out("Code " + code + " not found.");
            return;
        }
        codes.erase(code);
        database_.markDirty();
        out("Code " + code + " has been deleted.");
        return;
    }

    // -- notifications -----------------------------------------------------

    if (verb == "notification" || verb == "notify") {
        const std::string type = words.size() >= 2 ? lowerCase(words[1]) : std::string();
        const std::string text = words.size() >= 3 ? joined(words, 2) : std::string();
        if (text.empty()) {
            out("Usage: notification <type> <message>");
            out("  Or: notify <type> <message> (shorthand)");
            out("  Valid types: super_craft, unique_craft, apex_craft, star_code, universal_craft");
            out("  Examples:");
            out("    notification star_code Special event starting now!");
            out("    notify unique_craft New eternal petal discovered!");
            return;
        }
        // The feed's own list of tags (notificationKind), so a tag the console
        // accepts is always one the feed can tell apart from Generic.
        if (notificationKind(type) == net::NotificationKind::Generic) {
            out("Invalid notification type. Valid types: super_craft, unique_craft, apex_craft, "
                "star_code, universal_craft");
            return;
        }
        // The same writer a rare craft and a redeemed code go through, so a
        // hand-written notice cannot end up shaped differently from an earned
        // one.
        addNotification(type, text);
        out("Notification created: " + text);
        return;
    }

    if (verb == "clear_notifications" || verb == "clear_notifs") {
        Json& feed = database_.rawArrayTable("notifications");
        const std::size_t count = feed.size();
        feed = Json::array();
        database_.markDirty();
        out("Cleared " + std::to_string(count) + " notification(s)");
        return;
    }

    // -- guilds ------------------------------------------------------------

    if (verb == "guild" && words.size() >= 2 && lowerCase(words[1]) == "rename") {
        if (lacks(AdminPower::RenameGuilds)) return;
        if (words.size() != 4) {
            out("Usage: guild rename <old tag> <new tag>");
            return;
        }
        const std::string previous = normalizeGuildName(words[2]);
        const std::string next = normalizeGuildName(words[3]);
        if (!validGuildName(next, 3)) {
            out("A guild tag must have 3 to 5 letters or digits.");
            return;
        }
        const Json& stored = database_.storedTable("guilds");
        if (!stored[previous].isObject()) {
            out("Guild [" + previous + "] not found.");
            return;
        }
        if (stored.contains(next)) {
            out("Guild [" + next + "] already exists.");
            return;
        }
        Json renamed = stored[previous];
        const std::string displayName = guildDisplayName(renamed);
        renamed["displayName"] = displayName.empty() ? previous : displayName;
        renamed["name"] = next;
        Json& guilds = database_.rawTable("guilds");
        guilds.set(next, std::move(renamed));
        guilds.erase(previous);
        for (auto& entry : guildInvites_) {
            if (entry.second.guildName == previous) entry.second.guildName = next;
        }
        database_.markDirty();
        refreshGuildBodies();
        broadcastGuildRoster(database_.storedTable("guilds")[next]);
        audit("renamed guild [" + previous + "] to [" + next + "]");
        out("Renamed guild [" + previous + "] to [" + next + "].");
        return;
    }

    if (verb == "guild_list" || verb == "list_guilds") {
        const Json& guilds = database_.storedTable("guilds");
        if (!guilds.isObject() || guilds.keys().empty()) {
            out("No guilds exist.");
            return;
        }
        out("Guilds (" + std::to_string(guilds.keys().size()) + "):");
        for (const std::string& key : guilds.keys()) {
            const Json& guild = guilds[key];
            out("  [" + key + "] " + guildDisplayName(guild) + " \xE2\x80\x94 " +
                std::to_string(guild["memberUsernames"].size()) + "/" +
                std::to_string(kMaxGuildSize) + " \xE2\x80\x94 leader @" +
                guild["leaderUsername"].asString());
        }
        return;
    }

    if (verb == "guild_info") {
        const std::string name = normalizeGuildName(rest);
        const Json& guilds = database_.storedTable("guilds");
        if (name.empty()) {
            out("Usage: guild_info <guild name>");
            return;
        }
        if (!guilds.isObject() || !guilds.contains(name)) {
            out("Guild \"" + name + "\" not found.");
            return;
        }
        const Json& guild = guilds[name];
        const Json& members = guild["memberUsernames"];
        out("[" + name + "] " + guildDisplayName(guild) + " \xE2\x80\x94 leader @" +
            guild["leaderUsername"].asString() + " \xE2\x80\x94 " +
            std::to_string(members.size()) + "/" + std::to_string(kMaxGuildSize));
        if (!guild["description"].asString().empty()) {
            out("Description: " + guild["description"].asString());
        }
        std::string list;
        for (std::size_t i = 0; i < members.size(); ++i) {
            if (i > 0) list += ", ";
            list += members[i].asString();
        }
        out("Members: " + list);
        return;
    }

    if (verb == "guild_force_join" || verb == "guild_force") {
        // The guild name may contain spaces in the browser build, so the LAST
        // token is the username and everything between is the name.
        if (words.size() < 3) {
            out("Usage: guild_force_join <guild name> <username>");
            return;
        }
        const std::string targetUser = words.back();
        std::string guildName;
        for (std::size_t i = 1; i + 1 < words.size(); ++i) {
            if (!guildName.empty()) guildName += ' ';
            guildName += words[i];
        }
        guildName = normalizeGuildName(guildName);

        Json& guilds = database_.rawTable("guilds");
        if (!guilds.contains(guildName)) {
            out("Guild \"" + guildName + "\" not found.");
            return;
        }
        if (guilds[guildName]["memberUsernames"].size() >= kMaxGuildSize) {
            out("Guild is full.");
            return;
        }
        const std::string canonical = database_.canonicalUsername(targetUser);
        if (canonical.empty()) {
            out("No player named \"" + targetUser + "\" exists.");
            return;
        }

        // Leaving the previous guild is part of joining: membership is stored
        // on the guild, so a player left in two member arrays IS in two guilds
        // and guildNameForUser would answer with whichever it walked first.
        const std::string previous = guildNameForUser(canonical);
        if (previous == guildName) {
            out(canonical + " is already in this guild.");
            return;
        }
        if (!previous.empty()) {
            Json& old = guilds[previous];
            const int index = guildMemberIndex(old, canonical);
            if (index >= 0) {
                Json kept = Json::array();
                const Json& members = old["memberUsernames"];
                for (std::size_t i = 0; i < members.size(); ++i) {
                    if (static_cast<int>(i) != index) kept.push(members[i]);
                }
                old["memberUsernames"] = std::move(kept);
            }
            broadcastGuildRoster(guilds[previous]);
        }
        guilds[guildName]["memberUsernames"].push(Json(canonical));
        database_.markDirty();

        out("Force-joined " + canonical + " into guild \"" + guildName + "\".");

        sendGuildSystem(guilds[guildName], canonical + " was added to the guild by an admin.");
        if (net::Connection* peer = connectionForUser(canonical)) {
            sendSystem(*peer, "<span style=\"color: #ffb74d;\">You were added to guild \"" +
                                  guildName + "\" by an admin.</span>");
        }
        broadcastGuildRoster(guilds[guildName]);
        return;
    }

    // -- the process itself ------------------------------------------------
    //
    // A restart IS a process exit: pm2, systemd or docker is what brings the
    // server back. Players get the reference's warnings on the way down, which
    // is the whole reason it is scheduled rather than done.

    if (verb == "fixnpc") {
        if (lacks(AdminPower::SpawnMobs)) return;
        if (!rest.empty()) { out("Usage: /admin fixnpc"); return; }
        const auto removed = npcs_->reset(world_, *terrain_, worldMaps_, content(), clockMillis_);
        out("NPCs reset: removed " + std::to_string(removed) +
            "; respawned all configured map NPCs. Admin-spawned extras removed.");
        audit("reset and respawned map NPCs");
        return;
    }

    if (verb == "restart") {
        const std::string arg = lowerCase(rest);
        double duration = 0;
        if (!arg.empty() && arg != "status" && arg != "cancel" && arg != "abort" &&
            !parseDurationMillis(arg, duration)) {
            if (lacks(AdminPower::SpawnMobs)) return;
            const auto normalized = [](std::string name) {
                name = lowerCase(name);
                std::replace(name.begin(), name.end(), '-', '_');
                return name;
            };
            std::vector<std::string> available;
            for (const auto& map : worldMaps_.maps()) {
                const std::string name = normalized(map.biome());
                if (std::find(available.begin(), available.end(), name) == available.end()) available.push_back(name);
            }
            std::string names;
            for (const auto& name : available) names += (names.empty() ? "" : ", ") + name;
            if (arg == "list") { out("Biomes: " + names); return; }
            std::string targets = arg;
            std::replace(targets.begin(), targets.end(), ',', ' ');
            const auto requested = splitWords(targets);
            if (requested.empty()) { out("Usage: restart <biome> [biome ...]. Biomes: " + names); return; }
            std::vector<Realm> realms;
            // Resolve the entire request before removing anything: one typo
            // must not restart the valid biomes preceding it.
            for (const auto& word : requested) {
                const std::string name = normalized(word);
                bool found = false;
                for (const auto& map : worldMaps_.maps()) {
                    if (normalized(map.biome()) != name && normalized(map.id()) != name) continue;
                    found = true;
                    if (std::find(realms.begin(), realms.end(), map.realm()) == realms.end()) realms.push_back(map.realm());
                }
                if (!found) { out("Unknown biome: " + word + ". Biomes: " + names); return; }
            }
            std::array<bool, kMaxRealms> selectedRealms{};
            for (const Realm realm : realms) selectedRealms[static_cast<std::size_t>(realm)] = true;
            std::vector<Entity> removed;
            Query<Transform> entities{world_};
            entities.each([&](Entity e, Transform& transform) {
                const auto realm = static_cast<std::size_t>(transform.realm);
                if (realm >= selectedRealms.size() || !selectedRealms[realm] ||
                    world_.has<PlayerTag>(e) || world_.has<Pet>(e)) return;
                bool clear = world_.has<MobTag>(e) || world_.has<NpcTag>(e) ||
                             world_.has<DropTag>(e) || world_.has<ProjectileTag>(e) || world_.has<GroundEffect>(e);
                if (const auto* petal = world_.tryGet<PetalInstance>(e)) {
                    clear = clear || ((world_.has<MobTag>(petal->owner) || world_.has<NpcTag>(petal->owner)) && !world_.has<Pet>(petal->owner));
                }
                if (clear) removed.push_back(e);
            });
            // No death records: resets never award XP, drops or kill credit.
            for (const Entity e : removed) world_.destroy(e);
            npcs_->placeMissing(world_, *terrain_, content(), clockMillis_);
            out("Restarted biome(s): " + targets + " (" + std::to_string(removed.size()) +
                " world entities cleared; players, inventories and boss cooldowns preserved).");
            audit("restarted biome(s): " + targets);
            return;
        }
        if (arg.empty()) {
            out(scheduleRestart(60000.0, "admin")
                    ? "Restart scheduled in 60 seconds. Use \"restart cancel\" to abort."
                    : "Cannot schedule: a restart is already firing.");
            return;
        }
        if (arg == "status") {
            double remaining = 0;
            std::string reason;
            if (!scheduledRestartInfo(remaining, reason)) {
                out("No restart scheduled.");
                return;
            }
            const long minutes = static_cast<long>(remaining / 60000.0);
            const long seconds = static_cast<long>(std::fmod(remaining, 60000.0) / 1000.0);
            out("Restart scheduled in " + std::to_string(minutes) + "m " +
                std::to_string(seconds) + "s (reason: " + reason + ").");
            return;
        }
        if (arg == "cancel" || arg == "abort") {
            out(cancelScheduledRestart() ? "Pending restart cancelled."
                                         : "No pending restart to cancel.");
            return;
        }
        double millis = 0;
        if (!parseDurationMillis(arg, millis)) {
            out("Usage: restart [<seconds>|<N>(s|m|h)|cancel|status]");
            return;
        }
        if (!scheduleRestart(millis, "admin")) {
            out("Cannot schedule: a restart is already firing.");
            return;
        }
        out("Restart scheduled in " + std::to_string(std::lround(millis / 1000.0)) +
            "s. Use \"restart cancel\" to abort.");
        return;
    }

    if (verb == "backup_db" || verb == "db_backup") {
        const std::string arg = lowerCase(rest);
        if (arg == "list") {
            const std::vector<Database::BackupInfo> backups = database_.listBackups();
            if (backups.empty()) {
                out("No database backups yet. Run \"backup_db\" to create one.");
                return;
            }
            out("Database backups (" + std::to_string(backups.size()) + ", newest first):");
            for (const Database::BackupInfo& backup : backups) {
                out("  " + backup.file + " \xE2\x80\x94 " + kilobytes(backup.bytes) +
                    " KB \xE2\x80\x94 " + localeTimestamp(backup.modifiedMillis));
            }
            out("To restore: copy a backup over inventory.json (in dist/) and restart the "
                "server.");
            // The directory is shared with whatever wrote snapshots there
            // before this server, so what pruning will and will not touch is
            // said where an operator reads the list (see Database::backup).
            out("Only this server's own snapshots (*" + std::string(Database::kSnapshotSuffix) +
                ") are pruned, to the newest " + std::to_string(Database::kMaxDatabaseBackups) +
                "; any other file listed here is never deleted.");
            return;
        }
        if (!arg.empty()) {
            out("Usage: backup_db [list]");
            return;
        }
        Database::BackupInfo backup;
        std::string error;
        if (!database_.backup("manual-" + session.username, backup, error)) {
            out("Database backup FAILED: " + error);
            return;
        }
        out("Database backed up to " + backup.file + " (" + kilobytes(backup.bytes) + " KB)");
        return;
    }

    if (verb == "update") {
        // Every form of it, status included: the tier is "does not touch the
        // update", not "may watch one".
        if (lacks(AdminPower::UpdateServer)) return;
        const std::string arg = lowerCase(rest);
        if (arg == "status") {
            out(autoupdate::inProgress() ? "Update in progress. " + autoupdate::lastStatus()
                                         : autoupdate::lastStatus());
            double remaining = 0;
            std::string reason;
            if (scheduledRestartInfo(remaining, reason) && reason == "update") {
                out("Post-update restart in " +
                    std::to_string(static_cast<long>(std::ceil(remaining / 1000.0))) + "s.");
            }
            return;
        }
        if (arg == "cancel" || arg == "abort") {
            if (autoupdate::inProgress()) {
                out("Update is mid-install and cannot be cancelled (it only takes a few "
                    "seconds).");
                return;
            }
            double remaining = 0;
            std::string reason;
            if (scheduledRestartInfo(remaining, reason) && reason == "update" &&
                cancelScheduledRestart()) {
                out("Post-update restart cancelled. The new build is already on disk and will "
                    "load on the next restart.");
            } else {
                out("No pending post-update restart to cancel.");
            }
            return;
        }
        if (arg == "help" || arg == "?") {
            out("Usage: update [now|<N>(s|m|h)|status|cancel]");
            out("  Backs up the database FIRST (aborts if that fails), downloads the latest");
            out("  build (dist/) from the GitHub repo, installs it over the running server");
            out("  (inventory.json is never touched), then restarts. Default restart delay");
            out("  is 60s so players get warned.");
            return;
        }

        double delayMillis = 60000.0;
        if (arg == "now") {
            delayMillis = 0;
        } else if (!arg.empty() && !parseDurationMillis(arg, delayMillis)) {
            out("Usage: update [now|<N>(s|m|h)|status|cancel]");
            return;
        }
        if (!autoupdate::supported()) {
            out(autoupdate::lastStatus());
            return;
        }
        if (autoupdate::inProgress()) {
            out("An update is already in progress. Use \"update status\" to check on it.");
            return;
        }

        // Step one is the server's own, not the installer's: the backup has to
        // succeed before a single file is touched, and a failure here aborts
        // with the running build untouched.
        out("[UPDATE] Step 1/4: backing up database (required before updating)...");
        Database::BackupInfo backup;
        std::string error;
        if (!database_.backup("pre-update", backup, error)) {
            out("[UPDATE] FAILED: Database backup FAILED - update aborted, nothing was "
                "changed. (" + error + ")");
            return;
        }
        out("[UPDATE] Database backed up to " + backup.file + " (" + kilobytes(backup.bytes) +
            " KB)");

        updateRestartDelayMillis_ = delayMillis;
        // The progress lines follow the SOCKET, not the session: the answer is
        // for whoever is still on the other end of it when each step lands.
        updateRequester_ = session.connection;
        if (!autoupdate::start(autoupdate::defaultUrl())) {
            out("An update is already in progress. Use \"update status\" to check on it.");
        } else if (gateway_) {
            // Linked servers are on boxes of their own, and one left on the
            // old build could not join again.
            gwUpdateServers(delayMillis);
        }
        return;
    }

    if (verb == "change-maze" || verb == "change_maze") {
        out(adminChangeMaze(rest));
        return;
    }

    if (verb == "sacrifice" || verb == "spawn_sacrifice" || verb == "spawn-sacrifice") {
        // An Apex petal on the ground is an Apex petal in whichever bag walks
        // over it first, the caller's included: a gift, and gated as one.
        if (lacks(AdminPower::GivePetals)) return;
        out(adminPlaceSacrifice());
        return;
    }

    // An unrecognised verb is not answered. The reference's command chain
    // simply falls off its last `else if`, and the only thing the operator
    // sees is the "[ADMIN] ... executed" echo above.
}

} // namespace flix
