// Friends as players use them: asking, answering, starring, unfriending, and
// the block list, all of it chat commands the friends menu sends too. The
// table and who may read it are described in game_server.h.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/game_server.h"

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "server/achievements.h"
#include "server/game_server_internal.h"
#include "server/text.h"
#include "shared/game/config.h"
#include "shared/game/name_styles.h"

namespace flix {

namespace {

constexpr const char* kFriendsTable = "friends";
constexpr const char* kFriendsKey = "friends";
constexpr const char* kStarredKey = "starred";
constexpr const char* kBlockedKey = "blocked";
/// Who is waiting on this account's answer.
constexpr const char* kAskedKey = "asked";

constexpr std::size_t kMaxFriends = 100;
constexpr std::size_t kMaxBlocked = 200;
/// Unanswered requests one account can be holding.
constexpr std::size_t kMaxAsked = 50;

// Check for an ID in the list.
// Time O(entries * bytes), space O(1).
bool holds(const Json& list, const std::string& id) {
    if (!list.isArray()) return false;
    for (const Json& entry : list.items()) {
        if (entry.isString() && entry.stringRef() == id) return true;
    }
    return false;
}

// Add an ID to the list.
// Time O(entries * bytes), space O(bytes) (amortized).
void put(Json& row, const char* key, const std::string& id) {
    if (!holds(row[key], id)) row[key].push(Json(id));
}

// Remove an ID from the list.
// Time O(entries * bytes), space O(1).
void take(Json& row, const char* key, const std::string& id) {
    if (!row.contains(key) || !row[key].isArray()) return;
    std::vector<Json>& items = row[key].items();
    items.erase(std::remove_if(items.begin(), items.end(),
                               // Check the entry against the requested ID.
                               // Callback time O(bytes), space O(1).
                               [&](const Json& entry) { return entry.asString() == id; }),
                items.end());
}

} // namespace

// Check for a block.
// Time O(bytes * (log fields + entries)), space O(1).
bool GameServer::hasBlocked(const std::string& userId, const std::string& otherId) const {
    if (userId.empty() || otherId.empty()) return false;
    return holds(database_.storedTable(kFriendsTable)[userId][kBlockedKey], otherId);
}

// Check for a starred friend.
// Time O(bytes * (log fields + entries)), space O(1).
bool GameServer::hasStarred(const std::string& userId, const std::string& otherId) const {
    if (userId.empty() || otherId.empty()) return false;
    const Json& row = database_.storedTable(kFriendsTable)[userId];
    return holds(row[kStarredKey], otherId) && holds(row[kFriendsKey], otherId);
}

// Get the author ID.
// Time O(bytes), space O(bytes) (expected).
std::string GameServer::chatAuthorId(const std::string& author) const {
    if (author.empty()) return {};
    const Account* account = database_.findUser(author);
    return account != nullptr ? account->id : std::string();
}

// Build the friends message.
// Time O(entries * bytes + T), space O(bytes + S).
ByteWriter GameServer::friendsMessage(const std::string& userId) const {
    std::unordered_map<std::string, const Session*> signedIn;
    for (const auto& [id, session] : sessions_) {
        if (session.authenticated()) signedIn[session.userId] = &session;
    }

    const Json& row = database_.storedTable(kFriendsTable)[userId];
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::FriendsUpdate));
    for (const char* key : {kFriendsKey, kAskedKey, kBlockedKey}) {
        const bool friends = key == kFriendsKey;
        std::uint16_t count = 0;
        const std::size_t countAt = w.reserveU16();
        if (row[key].isArray()) {
            for (const Json& entry : row[key].items()) {
                // An account deleted since is simply not listed.
                const Account* account = database_.findUserById(entry.asString());
                if (account == nullptr) continue;
                const auto found = signedIn.find(account->id);
                // Only a friend's comings and goings are this account's to see.
                const Session* session = friends && found != signedIn.end() ? found->second : nullptr;
                std::uint8_t flags = session != nullptr ? net::kFriendOnline : 0;
                if (friends && holds(row[kStarredKey], account->id)) flags |= net::kFriendStarred;

                // Its flower as the account last wore it, body or no body.
                const PlayerRecord* record = database_.findProgress(account->id);
                std::uint16_t equipFlags = EquipNone;
                if (record != nullptr) {
                    for (std::size_t i = 0; i < static_cast<std::size_t>(kLoadoutActiveSlots); ++i) {
                        const WornSlot worn = wornSlot(*record, i, Realm::Overworld);
                        if (worn.petalIndex < content().petalCount())
                            equipFlags |= content().petal(worn.petalIndex).equipFlags;
                    }
                }
                w.str(account->username);
                w.u8(flags);
                w.u8(record != nullptr ? wornNameStyle(*record) : kNoNameStyle);
                w.str(record != nullptr ? record->equippedSkinId : std::string());
                w.u16(equipFlags);
                w.str(session != nullptr ? guildLocation(*session) : std::string());
                ++count;
            }
        }
        w.patchU16(countAt, count);
    }
    return w;
}

// Send the friends.
// Time O(entries * bytes + sessions + T), space O(bytes + S).
void GameServer::sendFriends(const std::string& userId) {
    std::optional<ByteWriter> message;
    for (const auto& [id, session] : sessions_) {
        if (!session.authenticated() || session.userId != userId) continue;
        net::Connection* peer = listener_.find(id);
        if (peer == nullptr) continue;
        if (!message) message = friendsMessage(userId);
        peer->send(*message);
    }
}

// Send the friends state.
// Time O(entries * bytes + T), space O(bytes + S).
void GameServer::sendFriendsState(const Session& session, net::Connection& connection) {
    connection.send(friendsMessage(session.userId));
    // Told now, and noted as seen: somebody here for less than the presence
    // poll's second would otherwise be left online on their friends' lists.
    guildPresence_[lowerCase(session.username)] = guildLocation(session);
    tellFriendsOf({session.username});
}

// Tell the friends.
// Time O(names * entries + T), space O(entries * bytes + S).
void GameServer::tellFriendsOf(const std::vector<std::string>& names) {
    const Json& table = database_.storedTable(kFriendsTable);
    std::unordered_set<std::string> toTell;
    for (const std::string& name : names) {
        const Account* account = std::as_const(database_).findUser(name);
        if (account == nullptr) continue;
        const Json& friends = table[account->id][kFriendsKey];
        if (!friends.isArray()) continue;
        for (const Json& id : friends.items())
            toTell.insert(id.asString());
    }
    // Only the ones here to be told, whom the walk below finds: a friends
    // message is built for nobody who is not signed in.
    for (const std::string& id : toTell)
        sendFriends(id);
}

// Handle the friend command.
// Time O(entries * bytes + T), space O(bytes + S).
bool GameServer::handleFriendCommand(Session& session, net::Connection& connection,
                                     const std::string& verb, const std::string& argument) {
    // What the menu sends as it opens, for how everyone looks now. Not a
    // command anybody types, so it says nothing.
    if (verb == "/friend-refresh") {
        connection.send(friendsMessage(session.userId));
        return true;
    }
    const bool isFriendVerb = verb == "/friend" || verb == "/friend-add" || verb == "/friend-accept" ||
                              verb == "/friend-decline" || verb == "/friend-star" ||
                              verb == "/unfriend" || verb == "/friend-remove";
    const bool isList = verb == "/friend-list" || verb == "/friends" || verb == "/block-list";
    if (!isFriendVerb && !isList && verb != "/block" && verb != "/unblock") return false;

    // Append the next result.
    // Callback time O(bytes + frames), space O(bytes).
    const auto out = [&](const std::string& text) { sendSystem(connection, text); };
    const std::string& me = session.userId;
    const Database& accounts = database_;

    if (isList) {
        const bool blocks = verb == "/block-list";
        const Json& row = accounts.storedTable(kFriendsTable)[me];
        const Json& list = row[blocks ? kBlockedKey : kFriendsKey];
        std::string names;
        int count = 0;
        for (const Json& id : list.items()) {
            const Account* account = accounts.findUserById(id.asString());
            if (account == nullptr) continue;
            if (count++ > 0) names += ", ";
            names += escapedMarkup(account->username);
            if (!blocks && sessionForUser(account->username) != nullptr) names += " (online)";
        }
        if (count == 0) {
            out(blocks ? "You have not blocked anyone."
                       : "You have no friends added yet. Use /friend &lt;username&gt;.");
        } else {
            out((blocks ? "Blocked (" : "Friends (") + std::to_string(count) + "): " + names);
        }
        return true;
    }

    const std::string name = trimmed(argument);
    if (name.empty()) {
        out("Usage: " + verb + " &lt;username&gt;");
        return true;
    }
    const Account* found = accounts.findUser(name);
    if (found == nullptr) {
        out("No player named <b>" + escapedMarkup(name.substr(0, 24)) + "</b>.");
        return true;
    }
    if (found->id == me) {
        out("You cannot do that to yourself.");
        return true;
    }
    const std::string them = found->id;
    const std::string theirName = found->username;
    const std::string shown = "<b>" + escapedMarkup(theirName) + "</b>";
    // Read before anything is written: rawTable makes the save write the whole
    // table again, which a refused command has no call to.
    const Json& mine = accounts.storedTable(kFriendsTable)[me];
    const Json& theirs = accounts.storedTable(kFriendsTable)[them];
    const bool friends = holds(mine[kFriendsKey], them);
    const bool blocked = holds(mine[kBlockedKey], them);
    const bool askedMe = holds(mine[kAskedKey], them);
    const bool askedThem = holds(theirs[kAskedKey], me);
    // Tell the other player.
    // Callback time O(sessions * bytes + frames), space O(bytes).
    const auto tellThem = [&](const std::string& text) {
        if (net::Connection* peer = connectionForUser(theirName)) sendSystem(*peer, text);
    };
    // Save a change to both rows and show it to both players.
    // Callback time O(T), space O(S).
    const auto changed = [&] {
        database_.markDirty();
        sendFriends(me);
        sendFriends(them);
    };
    const std::string myShown = "<b>" + escapedMarkup(session.username) + "</b>";

    if (verb == "/friend" || verb == "/friend-add" || verb == "/friend-accept") {
        if (friends) {
            out(shown + " is already your friend.");
            return true;
        }
        if (blocked) {
            out("You have blocked " + shown + ". Use /unblock first.");
            return true;
        }
        if (!askedMe && verb == "/friend-accept") {
            out(shown + " has not sent you a friend request.");
            return true;
        }
        if (mine[kFriendsKey].size() >= kMaxFriends) {
            out("Your friends list is full (" + std::to_string(kMaxFriends) + ").");
            return true;
        }
        // Asked both ways is agreed both ways.
        if (askedMe) {
            if (theirs[kFriendsKey].size() >= kMaxFriends) {
                out(shown + "'s friends list is full.");
                return true;
            }
            Json& table = database_.rawTable(kFriendsTable);
            for (const auto& [one, other] : {std::pair(me, them), std::pair(them, me)}) {
                Json& row = table[one];
                take(row, kAskedKey, other);
                put(row, kFriendsKey, other);
            }
            changed();
            out("You and " + shown + " are now friends.");
            tellThem(myShown + " accepted your friend request.");
            return true;
        }
        if (askedThem) {
            out("You already sent " + shown + " a friend request.");
            return true;
        }
        // A block is not announced: the request looks sent, and goes nowhere.
        if (!holds(theirs[kBlockedKey], me)) {
            if (theirs[kAskedKey].size() >= kMaxAsked) {
                out(shown + " has too many friend requests waiting.");
                return true;
            }
            put(database_.rawTable(kFriendsTable)[them], kAskedKey, me);
            changed();
            tellThem("<span style=\"color: #4fc3f7;\">" + myShown +
                     " wants to be your friend. Open the friends menu, or use /friend-accept " +
                     escapedMarkup(session.username) + ".</span>");
        }
        out("Friend request sent to " + shown + ".");
        return true;
    }

    if (verb == "/friend-decline") {
        if (!askedMe) {
            out(shown + " has not sent you a friend request.");
            return true;
        }
        take(database_.rawTable(kFriendsTable)[me], kAskedKey, them);
        changed();
        out("Declined " + shown + "'s friend request.");
        return true;
    }

    if (verb == "/friend-star") {
        if (!friends) {
            out(shown + " is not your friend.");
            return true;
        }
        const bool starred = holds(mine[kStarredKey], them);
        Json& row = database_.rawTable(kFriendsTable)[me];
        if (starred)
            take(row, kStarredKey, them);
        else
            put(row, kStarredKey, them);
        database_.markDirty();
        sendFriends(me);
        out(starred ? "Unstarred " + shown + "."
                    : "Starred " + shown + ". They can see your profile even while it is private.");
        return true;
    }

    if (verb == "/unfriend" || verb == "/friend-remove") {
        // Also takes back a request that was not answered.
        if (!friends && !askedThem) {
            out(shown + " is not your friend.");
            return true;
        }
        Json& table = database_.rawTable(kFriendsTable);
        for (const auto& [one, other] : {std::pair(me, them), std::pair(them, me)}) {
            Json& row = table[one];
            take(row, kFriendsKey, other);
            take(row, kStarredKey, other);
        }
        take(table[them], kAskedKey, me);
        changed();
        out(friends ? "Removed " + shown + " from your friends."
                    : "Took back your friend request to " + shown + ".");
        return true;
    }

    if (verb == "/block") {
        if (blocked) {
            out("You have already blocked " + shown + ".");
            return true;
        }
        if (mine[kBlockedKey].size() >= kMaxBlocked) {
            out("Your block list is full (" + std::to_string(kMaxBlocked) + ").");
            return true;
        }
        Json& table = database_.rawTable(kFriendsTable);
        for (const auto& [one, other] : {std::pair(me, them), std::pair(them, me)}) {
            Json& row = table[one];
            take(row, kFriendsKey, other);
            take(row, kStarredKey, other);
            take(row, kAskedKey, other);
        }
        put(table[me], kBlockedKey, them);
        changed();
        out("Blocked " + shown + ". You will not see their messages.");
        return true;
    }

    // /unblock
    if (!blocked) {
        out("You have not blocked " + shown + ".");
        return true;
    }
    take(database_.rawTable(kFriendsTable)[me], kBlockedKey, them);
    database_.markDirty();
    sendFriends(me);
    out("Unblocked " + shown + ".");
    return true;
}

} // namespace flix
