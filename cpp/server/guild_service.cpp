// Guilds as players use them: creating, editing, inviting, joining, leaving
// and kicking, the roster every member is sent, and squads raised from a
// guild. The naming rules are server/guilds.h.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"
#include "shared/ecs/components/replication.h"

#include <algorithm>
#include <unordered_map>

#include "server/guilds.h"
#include "server/text.h"

namespace flix {

namespace {

/// The refusal for a display name validGuildDisplayName turns down.
/// Get the guild display name rule.
/// Time O(bytes), space O(bytes).
std::string guildDisplayNameRule() {
    return "Guild name must be 1-" + std::to_string(kMaxGuildDisplayName) +
           " letters, digits, spaces or punctuation.";
}

/// Takes the member at `at` off the roster.
/// Remove the guild member.
/// Time O(log fields + members), space O(1).
void removeGuildMember(Json& guild, int at) {
    std::vector<Json>& members = guild["memberUsernames"].items();
    members.erase(members.begin() + at);
}

/// Takes `username` off the officer list, if they are on it.
/// Remove the guild officer.
/// Time O(log fields + items * bytes), space O(bytes).
void removeGuildOfficer(Json& guild, const std::string& username) {
    const int at = guildOfficerIndex(guild, username);
    if (at < 0) return;
    std::vector<Json>& officers = guild["officerUsernames"].items();
    officers.erase(officers.begin() + at);
}

/// The line a guildmate is invited into `inviter`'s squad with.
/// Get the guild squad invite line.
/// Time O(bytes), space O(bytes).
std::string guildSquadInviteLine(const std::string& inviter) {
    return "<span style=\"color: #4fc3f7;\">@" + inviter +
           " (guild) invited you to their squad. Use /squad-accept or /squad-decline.</span>";
}

} // namespace

// Get the guild name for user.
// Time O(n^2 + T), space O(bytes + S) (including storedTable() and guildMemberIndex()).
std::string GameServer::guildNameForUser(const std::string& username) const {
    if (username.empty()) return {};
    const Json& guilds = database_.storedTable("guilds");
    if (!guilds.isObject()) return {};
    for (const std::string& key : guilds.keys()) {
        if (guildMemberIndex(guilds[key], username) >= 0) return key;
    }
    return {};
}

// Get the guild.
// Time O(bytes + T), space O(bytes + S) (including guildNameForUser() and sendNotice()).
std::string GameServer::guildOf(const Session& session, net::Connection& connection) {
    std::string name = guildNameForUser(session.username);
    if (name.empty()) sendNotice(connection, net::NoticeSeverity::Warning, "You are not in a guild.");
    return name;
}

// Find the guild led by this player.
// Time O(log fields + bytes + T), space O(bytes + S).
std::string GameServer::guildLedBy(const Session& session, net::Connection& connection,
                                   const char* action) {
    std::string name = guildOf(session, connection);
    if (name.empty()) return name;
    if (!isGuildLeader(database_.storedTable("guilds")[name], session.username)) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   std::string("Only the guild leader can ") + action + ".");
        return {};
    }
    return name;
}
// Find the guild managed by this player.
// Time O(log fields + bytes + T), space O(bytes + S).
std::string GameServer::guildManagedBy(const Session& session, net::Connection& connection,
                                       const char* action) {
    std::string name = guildOf(session, connection);
    if (name.empty()) return name;
    if (!canManageGuild(database_.storedTable("guilds")[name], session.username)) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   std::string("Only the guild leader or an officer can ") + action + ".");
        return {};
    }
    return name;
}

// Get the guild roster message.
// Time O(n^2 + T), space O(bytes + S) (expected).
ByteWriter GameServer::guildRosterMessage(const Json& guild) {
    const Json& members = guild["memberUsernames"];

    // Everyone signed in, by lower-cased name, once per message rather than
    // once per member: sessionForUser is a walk of every session, and a full
    // guild asked it two hundred times.
    std::unordered_map<std::string, const Session*> signedIn;
    for (const auto& [id, session] : sessions_) {
        if (session.authenticated()) signedIn[lowerCase(session.username)] = &session;
    }

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::GuildUpdate));
    w.boolean(true);
    w.str(guild["name"].asString());
    w.str(guildDisplayName(guild));
    w.str(guild["description"].asString());
    w.str(guild["leaderUsername"].asString());
    w.u16(static_cast<std::uint16_t>(members.size()));
    for (std::size_t i = 0; i < members.size(); ++i) {
        const std::string member = members[i].asString();
        const auto found = signedIn.find(lowerCase(member));
        const Session* session = found != signedIn.end() ? found->second : nullptr;
        w.str(member);
        w.boolean(session != nullptr);
        w.str(session != nullptr ? guildLocation(*session) : std::string());
        w.u8(isGuildOfficer(guild, member) ? 1 : 0);
    }
    return w;
}

// Get the guild location.
// Time O(T), space O(S) (including biomeLabel() and biomeOfRealm()).
std::string GameServer::guildLocation(const Session& session) const {
    if (playingElsewhere(session)) return biomeLabel(biomeOfRealm(session.elsewhere.state.realm));
    return biomeLabel(biomeOfEntity(session.entity));
}

// Process the guild presence.
// Time O(n^2 + T), space O(bytes + strings + S) (expected, amortized).
void GameServer::serviceGuildPresence(double nowMillis) {
    // Once a second: a roster that names the biome a member is in is allowed
    // to be a second behind them, and a walk of every session every tick to
    // find out nobody moved is not worth having.
    constexpr double kIntervalMillis = 1000.0;
    if (nowMillis < nextGuildPresenceMillis_) return;
    nextGuildPresenceMillis_ = nowMillis + kIntervalMillis;

    std::unordered_map<std::string, std::string> now;
    for (const auto& [id, session] : sessions_) {
        if (!session.authenticated() || session.username.empty()) continue;
        now[lowerCase(session.username)] = guildLocation(session);
    }

    std::vector<std::string> moved;
    for (const auto& [name, location] : now) {
        const auto was = guildPresence_.find(name);
        if (was == guildPresence_.end() || was->second != location) moved.push_back(name);
    }
    for (const auto& [name, location] : guildPresence_) {
        if (now.find(name) == now.end()) moved.push_back(name);
    }
    guildPresence_ = std::move(now);
    if (moved.empty()) return;

    tellFriendsOf(moved);

    // One roster per guild however many of its members moved.
    std::vector<std::string> guildNames;
    for (const std::string& name : moved) {
        const std::string guild = guildNameForUser(name);
        if (guild.empty()) continue;
        if (std::find(guildNames.begin(), guildNames.end(), guild) == guildNames.end()) {
            guildNames.push_back(guild);
        }
    }
    const Json& guilds = database_.storedTable("guilds");
    for (const std::string& guild : guildNames)
        broadcastGuildRoster(guilds[guild]);
}

// Send the no guild.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendNoGuild(net::Connection& connection) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::GuildUpdate));
    w.boolean(false);
    connection.send(w);
}

// Broadcast the guild roster.
// Time O(log fields + members * bytes + T), space O(bytes + S).
void GameServer::broadcastGuildRoster(const Json& guild) {
    // Addressed member by member -- the roster is only sent to people in the
    // guild, and there is no room concept here to address them as a group --
    // but built once, since it says the same thing to every one of them.
    const Json& members = guild["memberUsernames"];
    if (members.size() == 0) return;
    const ByteWriter message = guildRosterMessage(guild);
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (net::Connection* peer = connectionForUser(members[i].asString())) {
            peer->send(message);
        }
    }
}

// Send the guild state.
// Time O(log fields + T), space O(S).
void GameServer::sendGuildState(const Session& session, net::Connection& connection) {
    const std::string name = guildNameForUser(session.username);
    if (name.empty()) {
        sendNoGuild(connection);
        return;
    }
    // Every member is told, not just this one: somebody logging in changes the
    // online column of every roster that lists them.
    broadcastGuildRoster(database_.storedTable("guilds")[name]);
}

// Send the guild system.
// Time O(log fields + members * bytes + T), space O(bytes + S).
// Including connectionForUser() and sendChatTo().
void GameServer::sendGuildSystem(const Json& guild, const std::string& text) {
    // The squad's notice, for a guild: on its own channel, with no author.
    const Json& members = guild["memberUsernames"];
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (net::Connection* peer = connectionForUser(members[i].asString())) {
            sendChatTo(*peer, net::ChatChannel::Guild, "", text);
        }
    }
}

// Handle the request for creation of a guild.
// Time O(T), space O(S) (including guildCreate()).
void GameServer::handleGuildCreate(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string tag = reader.str();
    const std::string displayName = reader.str();
    if (!reader.ok() || !session.authenticated()) return;
    guildCreate(session, connection, tag, displayName);
}

// Update the guild create.
// Time O(bytes + log fields + T), space O(bytes + S).
void GameServer::guildCreate(Session& session, net::Connection& connection, const std::string& raw,
                             const std::string& rawDisplayName) {
    if (!session.authenticated()) return;

    const std::string name = normalizeGuildName(raw);
    if (name.empty()) {
        sendNotice(connection, net::NoticeSeverity::Warning, "Guild tag cannot be empty.");
        return;
    }
    if (!validGuildName(name)) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "Guild tag must be exactly 5 alphanumeric characters (A–Z, 0–9).");
        return;
    }
    // No display name is the tag: the card always has something to say.
    const std::string displayName = trimmed(rawDisplayName).empty() ? name : trimmed(rawDisplayName);
    if (!validGuildDisplayName(displayName)) {
        sendNotice(connection, net::NoticeSeverity::Warning, guildDisplayNameRule());
        return;
    }
    if (!guildNameForUser(session.username).empty()) {
        sendNotice(connection, net::NoticeSeverity::Warning, "You are already in a guild.");
        return;
    }

    Json& guilds = database_.rawTable("guilds");
    if (guilds.contains(name)) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "A guild named \"" + name + "\" already exists.");
        return;
    }

    Json guild = Json::object();
    guild["name"] = name;
    guild["displayName"] = displayName;
    guild["description"] = std::string();
    guild["leaderUsername"] = session.username;
    Json members = Json::array();
    members.push(session.username);
    guild["memberUsernames"] = std::move(members);
    guild["createdAt"] = static_cast<double>(database_.nowMillis());
    guilds[name] = std::move(guild);
    database_.markDirty();

    sendNotice(connection, net::NoticeSeverity::Good,
               "Guild \"" + escapedMarkup(displayName) + "\" [" + name + "] created.");
    broadcastGuildRoster(guilds[name]);
}

// Handle the request for a guild update.
// Time O(T), space O(S) (including guildEdit()).
void GameServer::handleGuildEdit(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string displayName = reader.str();
    const std::string description = reader.str();
    if (!reader.ok() || !session.authenticated()) return;
    guildEdit(session, connection, displayName, description);
}

// Update the guild edit.
// Time O(log fields + bytes + T), space O(bytes + S).
void GameServer::guildEdit(Session& session, net::Connection& connection,
                           const std::optional<std::string>& rawDisplayName,
                           const std::optional<std::string>& rawDescription) {
    if (!session.authenticated()) return;

    const std::string guildName = guildManagedBy(session, connection, "edit the guild");
    if (guildName.empty()) return;
    Json& guild = database_.rawTable("guilds")[guildName];
    const bool isLeader = isGuildLeader(guild, session.username);

    // Both checked before either is written, so a refusal changes nothing.
    std::string displayName;
    if (rawDisplayName) {
        displayName = trimmed(*rawDisplayName);
        if (!validGuildDisplayName(displayName)) {
            sendNotice(connection, net::NoticeSeverity::Warning, guildDisplayNameRule());
            return;
        }
        // The panel sends an officer's unchanged name along with the new
        // description; only an actual rename is leader-only.
        if (!isLeader && displayName != guildDisplayName(guild)) {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "Only the guild leader can rename the guild.");
            return;
        }
    }
    std::string description;
    if (rawDescription) {
        description = trimmed(*rawDescription);
        if (!validGuildDescription(description)) {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "Guild description must be at most " + std::to_string(kMaxGuildDescription) +
                           " letters, digits, spaces or punctuation.");
            return;
        }
    }

    const Json& stored = guild;
    const bool renamed = rawDisplayName && displayName != guildDisplayName(stored);
    const bool redescribed = rawDescription && description != stored["description"].asString();
    if (!renamed && !redescribed) return;
    if (renamed) guild["displayName"] = displayName;
    if (redescribed) guild["description"] = description;
    database_.markDirty();

    sendNotice(connection, net::NoticeSeverity::Good, "Guild updated.");
    broadcastGuildRoster(guild);
}

// Handle the request for a guild invitation.
// Time O(T), space O(S) (including guildInvite()).
void GameServer::handleGuildInvite(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string raw = reader.str();
    if (!reader.ok() || !session.authenticated()) return;
    guildInvite(session, connection, raw);
}

// Update the guild invite.
// Time O(log fields + bytes + T), space O(bytes + S) (expected).
void GameServer::guildInvite(Session& session, net::Connection& connection, const std::string& raw) {
    if (!session.authenticated()) return;

    const std::string guildName = guildManagedBy(session, connection, "invite players");
    if (guildName.empty()) return;
    const Json& guild = database_.storedTable("guilds")[guildName];
    if (guild["memberUsernames"].size() >= kMaxGuildSize) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "Guild is full (max " + std::to_string(kMaxGuildSize) + " members).");
        return;
    }

    const std::string target = trimmed(raw);
    if (target.empty()) {
        sendNotice(connection, net::NoticeSeverity::Warning, "Please provide a username to invite.");
        return;
    }
    if (database_.findUser(target) == nullptr) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "No player named \"" + target + "\" exists.");
        return;
    }
    if (lowerCase(target) == lowerCase(session.username)) {
        sendNotice(connection, net::NoticeSeverity::Warning, "You cannot invite yourself.");
        return;
    }
    if (!guildNameForUser(target).empty()) {
        sendNotice(connection, net::NoticeSeverity::Warning, target + " is already in a guild.");
        return;
    }

    const std::string key = lowerCase(target);
    const std::int64_t now = database_.nowMillis();
    const auto existing = guildInvites_.find(key);
    if (existing != guildInvites_.end() && existing->second.expiresAtMillis > now) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   target + " already has a pending guild invite.");
        return;
    }

    guildInvites_[key] = {guildName, now + kGuildInviteMillis};
    sendNotice(connection, net::NoticeSeverity::Good, "Guild invite sent to " + target + ".");

    if (net::Connection* peer = connectionForUser(target)) {
        ByteWriter w;
        w.u8(static_cast<std::uint8_t>(net::ServerMessage::GuildInviteReceived));
        w.str(guildName);
        w.str(session.username);
        w.str(guildDisplayName(guild));
        peer->send(w);
        sendNotice(*peer, net::NoticeSeverity::Info,
                   "@" + session.username + " has invited you to guild \"" +
                       escapedMarkup(guildDisplayName(guild)) + "\" [" + guildName +
                       "]. Use /guild-accept or /guild-decline.");
    }
}

// Handle the request for acceptance of a guild invitation.
// Time O(bytes + log fields + T), space O(bytes + S) (expected).
void GameServer::handleGuildAccept(Session& session, net::Connection& connection) {
    if (!session.authenticated()) return;
    const std::string key = lowerCase(session.username);
    const auto invite = guildInvites_.find(key);
    if (invite == guildInvites_.end()) {
        sendNotice(connection, net::NoticeSeverity::Warning, "You have no pending guild invite.");
        return;
    }
    // Every failure below drops the invitation: an invite that cannot be taken
    // up is spent, or a player refused by a full guild would keep a banner they
    // can never clear.
    const std::string guildName = invite->second.guildName;
    if (invite->second.expiresAtMillis < database_.nowMillis()) {
        guildInvites_.erase(invite);
        sendNotice(connection, net::NoticeSeverity::Warning, "Guild invite has expired.");
        return;
    }

    Json& guilds = database_.rawTable("guilds");
    if (!guilds.contains(guildName)) {
        guildInvites_.erase(invite);
        sendNotice(connection, net::NoticeSeverity::Warning, "Guild no longer exists.");
        return;
    }
    Json& guild = guilds[guildName];
    if (guild["memberUsernames"].size() >= kMaxGuildSize) {
        guildInvites_.erase(invite);
        sendNotice(connection, net::NoticeSeverity::Warning, "Guild is full.");
        return;
    }
    if (!guildNameForUser(session.username).empty()) {
        guildInvites_.erase(invite);
        sendNotice(connection, net::NoticeSeverity::Warning, "You are already in a guild.");
        return;
    }

    guild["memberUsernames"].push(session.username);
    guildInvites_.erase(invite);
    database_.markDirty();

    sendGuildSystem(guild, session.username + " has joined the guild.");
    broadcastGuildRoster(guild);
}

// Handle the request for a declined guild invitation.
// Time O(bytes + frames), space O(bytes) (expected).
void GameServer::handleGuildDecline(Session& session, net::Connection& connection) {
    if (!session.authenticated()) return;
    guildInvites_.erase(lowerCase(session.username));
    sendNotice(connection, net::NoticeSeverity::Info, "Guild invite declined.");
}

// Handle the request for departure from a guild.
// Time O(bytes + T), space O(bytes + S).
void GameServer::handleGuildLeave(Session& session, net::Connection& connection) {
    if (!session.authenticated()) return;
    const std::string guildName = guildOf(session, connection);
    if (guildName.empty()) return;

    // The client is told it has no guild before anything else, so the panel
    // flips to the no-guild view on the same frame the confirmation lands.
    sendNoGuild(connection);
    sendNotice(connection, net::NoticeSeverity::Info, "You have left the guild.");
    removeFromGuild(guildName, session.username, session.username + " has left the guild.");
}

// Remove from guild.
// Time O(log fields + bytes + T), space O(bytes + S).
void GameServer::removeFromGuild(const std::string& guildName, const std::string& username,
                                 const std::string& line) {
    Json& guilds = database_.rawTable("guilds");
    Json& guild = guilds[guildName];
    const int at = guildMemberIndex(guild, username);
    if (at >= 0) removeGuildMember(guild, at);
    removeGuildOfficer(guild, username);

    if (guild["memberUsernames"].size() == 0) {
        // The last member out disbands it rather than leaving an empty guild
        // holding a five-character name nobody else can claim.
        guilds.erase(guildName);
        database_.markDirty();
        return;
    }

    std::string promoted;
    if (isGuildLeader(guild, username)) {
        // The first officer inherits the guild if there is one; otherwise
        // the first member does, as before.
        const Json& readOnly = guild;
        const Json& officers = readOnly["officerUsernames"];
        promoted = officers.size() > 0 ? officers[std::size_t{0}].asString()
                                       : guild["memberUsernames"][std::size_t{0}].asString();
        guild["leaderUsername"] = promoted;
        removeGuildOfficer(guild, promoted);
    }
    database_.markDirty();

    sendGuildSystem(guild, line);
    if (!promoted.empty()) sendGuildSystem(guild, promoted + " is now the guild leader.");
    broadcastGuildRoster(guild);
}

// Handle the request for removal of a guild member.
// Time O(T), space O(S) (including guildKick()).
void GameServer::handleGuildKick(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string raw = reader.str();
    if (!reader.ok() || !session.authenticated()) return;
    guildKick(session, connection, raw);
}

// Update the guild kick.
// Time O(bytes + log fields + T), space O(bytes + S).
void GameServer::guildKick(Session& session, net::Connection& connection, const std::string& raw) {
    if (!session.authenticated()) return;

    const std::string guildName = guildLedBy(session, connection, "kick players");
    if (guildName.empty()) return;
    const std::string target = trimmed(raw);
    if (lowerCase(target) == lowerCase(session.username)) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "You cannot kick yourself. Use /guild-leave instead.");
        return;
    }
    const int at = guildMemberIndex(database_.storedTable("guilds")[guildName], target);
    if (at < 0) {
        sendNotice(connection, net::NoticeSeverity::Warning, target + " is not in your guild.");
        return;
    }

    // The stored spelling, not what the leader typed: the kicked player's own
    // messages read back the name their account carries.
    Json& guild = database_.rawTable("guilds")[guildName];
    const std::string member = guild["memberUsernames"][static_cast<std::size_t>(at)].asString();
    removeGuildMember(guild, at);
    removeGuildOfficer(guild, member);
    database_.markDirty();

    sendGuildSystem(guild, member + " was kicked from the guild by " + session.username + ".");
    if (net::Connection* peer = connectionForUser(member)) {
        sendNoGuild(*peer);
        sendNotice(*peer, net::NoticeSeverity::Bad,
                   "You were kicked from guild \"" + guildName + "\".");
    }
    broadcastGuildRoster(guild);
}

// Handle the request for a guild officer change.
// Time O(T), space O(S) (including guildSetOfficer()).
void GameServer::handleGuildSetOfficer(Session& session, net::Connection& connection,
                                       ByteReader& reader) {
    const std::string raw = reader.str();
    const bool officer = reader.u8() != 0;
    if (!reader.ok() || !session.authenticated()) return;
    guildSetOfficer(session, connection, raw, officer);
}

// Update the guild set officer.
// Time O(log fields + bytes + T), space O(bytes + S).
void GameServer::guildSetOfficer(Session& session, net::Connection& connection, const std::string& raw,
                                 bool officer) {
    if (!session.authenticated()) return;

    const std::string guildName =
        guildLedBy(session, connection, officer ? "promote members" : "demote officers");
    if (guildName.empty()) return;
    Json& guild = database_.rawTable("guilds")[guildName];

    const std::string target = trimmed(raw);
    const int at = guildMemberIndex(guild, target);
    if (at < 0) {
        sendNotice(connection, net::NoticeSeverity::Warning, target + " is not in your guild.");
        return;
    }
    // The stored spelling, as a kick uses.
    const std::string member = guild["memberUsernames"][static_cast<std::size_t>(at)].asString();
    if (isGuildLeader(guild, member)) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "The guild leader cannot be made an officer.");
        return;
    }
    const bool already = isGuildOfficer(guild, member);
    if (officer == already) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   member + (officer ? " is already an officer." : " is not an officer."));
        return;
    }
    if (officer) {
        if (guild["officerUsernames"].size() >= kMaxGuildOfficers) {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "A guild can have at most " + std::to_string(kMaxGuildOfficers) + " officers.");
            return;
        }
        guild["officerUsernames"].push(member);
    } else {
        removeGuildOfficer(guild, member);
    }
    database_.markDirty();

    sendGuildSystem(guild, officer ? member + " was promoted to officer by " + session.username + "."
                                   : member + " is no longer an officer.");
    broadcastGuildRoster(guild);
}

// Handle the request for squad invitations for the guild.
// Time O(log fields + members * bytes + T), space O(bytes + S).
void GameServer::handleGuildSquadAll(Session& session, net::Connection& connection) {
    if (!session.authenticated()) return;
    const std::string guildName = guildOf(session, connection);
    if (guildName.empty()) return;
    // Before squadOrCreate, which would otherwise mint a squad for a flower
    // that is about to be told it may not have one.
    const std::string refusal = squadRefusal(squadIdOf(session), "You are");
    if (!refusal.empty()) {
        sendNotice(connection, net::NoticeSeverity::Warning, refusal);
        return;
    }
    Squad* squad = squadOrCreate(session, connection);
    if (squad == nullptr || !(squad->leader == squadIdOf(session))) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "Only your squad leader can invite guildmates into the squad.");
        return;
    }

    const Json& members = database_.storedTable("guilds")[guildName]["memberUsernames"];
    const auto now = static_cast<std::int64_t>(clockMillis_);
    int invited = 0;
    for (std::size_t i = 0; i < members.size(); ++i) {
        const std::string member = members[i].asString();
        if (lowerCase(member) == lowerCase(session.username)) continue;
        // +1 for the invitation already in flight this iteration: an invite is
        // a claim on a seat, and the reference stops one short for it.
        if (squad->members.size() + 1 >= kMaxSquadSize) break;
        Session* target = sessionForUser(member);
        if (target == nullptr) continue;
        // A guildmate farming another biome is not someone this squad can
        // take, so they are passed over rather than sent an invitation they
        // would be refused on.
        if (!squadAcceptsBiome(*squad, squadIdOf(*target))) continue;
        if (!squadRefusal(squadIdOf(*target), member + " is").empty()) continue;
        if (!squads_.invite(squadIdOf(session), squadIdOf(*target), now).empty()) {
            continue;
        }
        ++invited;
        if (net::Connection* peer = listener_.find(target->connection)) {
            sendSystem(*peer, guildSquadInviteLine(session.username));
            sendSquadInvite(*peer, session.username);
        }
    }
    if (invited == 0) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   "No online guildmates available to invite (or squad is full).");
        return;
    }
    sendNotice(connection, net::NoticeSeverity::Good,
               "Sent squad invites to " + std::to_string(invited) + " online guildmate(s).");
}

// Handle the request for a squad invitation for a guild member.
// Time O(T), space O(S) (including guildInviteToSquad()).
void GameServer::handleGuildInviteToSquad(Session& session, net::Connection& connection,
                                          ByteReader& reader) {
    const std::string raw = reader.str();
    if (!reader.ok() || !session.authenticated()) return;
    guildInviteToSquad(session, connection, raw);
}

// Update the guild invite to squad.
// Time O(bytes + log fields + T), space O(bytes + S).
void GameServer::guildInviteToSquad(Session& session, net::Connection& connection,
                                    const std::string& raw) {
    if (!session.authenticated()) return;

    const std::string target = trimmed(raw);
    const std::string guildName = guildNameForUser(session.username);
    if (guildName.empty() || guildMemberIndex(database_.storedTable("guilds")[guildName], target) < 0) {
        sendNotice(connection, net::NoticeSeverity::Warning, target + " is not in your guild.");
        return;
    }
    Session* peerSession = sessionForUser(target);
    if (peerSession == nullptr) {
        sendNotice(connection, net::NoticeSeverity::Warning, target + " is offline.");
        return;
    }
    std::string refusal = squadRefusal(squadIdOf(session), "You are");
    if (refusal.empty()) refusal = squadRefusal(squadIdOf(*peerSession), target + " is");
    if (!refusal.empty()) {
        sendNotice(connection, net::NoticeSeverity::Warning, refusal);
        return;
    }
    Squad* squad = squadOrCreate(session, connection);
    if (squad == nullptr) {
        sendNotice(connection, net::NoticeSeverity::Warning, "Failed to create a squad.");
        return;
    }
    const std::string wrongBiome = squadBiomeRefusal(*squad, squadIdOf(*peerSession), target + " is");
    if (!wrongBiome.empty()) {
        sendNotice(connection, net::NoticeSeverity::Warning, wrongBiome);
        return;
    }
    const std::string error = squads_.invite(squadIdOf(session), squadIdOf(*peerSession),
                                             static_cast<std::int64_t>(clockMillis_));
    if (!error.empty()) {
        sendNotice(connection, net::NoticeSeverity::Warning, error);
        return;
    }
    sendNotice(connection, net::NoticeSeverity::Good, "Squad invite sent to " + target + ".");
    if (net::Connection* peer = listener_.find(peerSession->connection)) {
        sendSystem(*peer, guildSquadInviteLine(session.username));
        sendSquadInvite(*peer, session.username);
    }
}

// Refresh the guild bodies.
// Time O(members + T), space O(S) (including session and guild lookups).
void GameServer::refreshGuildBodies() {
    guildBodies_.clear();
    guildOfUser_.clear();
    const Json& guilds = database_.storedTable("guilds");

    // Everyone with a body, once per pass, rather than a walk of every
    // session per guild.
    std::unordered_map<std::string, const Session*> playing;
    for (const auto& [id, session] : sessions_) {
        if (session.playing() && !session.username.empty()) {
            playing[lowerCase(session.username)] = &session;
        }
    }
    if (playing.empty()) return;

    for (const std::string& key : guilds.keys()) {
        const Json& members = guilds[key]["memberUsernames"];
        std::vector<Entity> bodies;
        for (std::size_t i = 0; i < members.size(); ++i) {
            const std::string lower = lowerCase(members[i].asString());
            const auto found = playing.find(lower);
            if (found == playing.end()) continue;
            guildOfUser_[lower] = key;
            bodies.push_back(found->second->entity);
        }
        if (!bodies.empty()) guildBodies_[key] = std::move(bodies);
    }

    // The tag under each nameplate. Every body is written, not only a member's:
    // leaving, a kick and a disband all have to take the tag off again.
    static const std::string kNoTag;
    for (const auto& [lower, session] : playing) {
        const auto guild = guildOfUser_.find(lower);
        const std::string& tag = guild != guildOfUser_.end() ? guild->second : kNoTag;
        for (const Entity body : {session->entity, session->splitOther}) {
            if (body == NULL_ENTITY || !world_.isAlive(body)) continue;
            PlayerVisuals* visuals = world_.tryGet<PlayerVisuals>(body);
            if (visuals != nullptr && visuals->guildTag != tag) visuals->guildTag = tag;
        }
    }
}

// Collect the guild bodies.
// Time O(bodies + bytes), space O(bytes + bodies) (expected, amortized).
void GameServer::collectGuildBodies(const Session& session, std::vector<Entity>& out) const {
    out.clear();
    const auto key = guildOfUser_.find(lowerCase(session.username));
    if (key == guildOfUser_.end()) return;
    const auto bodies = guildBodies_.find(key->second);
    if (bodies == guildBodies_.end()) return;
    for (const Entity body : bodies->second) {
        if (body != session.entity) out.push_back(body);
    }
}

// Synchronize the guild map.
// Time O(n log n), space O(bodies + log ids + bytes) (amortized).
void GameServer::syncGuildMap(Session& session, net::Connection& connection,
                              const std::vector<Entity>& bodies) {
    std::vector<std::uint32_t> ids;
    ids.reserve(bodies.size());
    for (const Entity body : bodies) {
        if (const NetId* id = world_.tryGet<NetId>(body)) ids.push_back(id->value);
    }
    std::sort(ids.begin(), ids.end());
    // Only when the set changed: a respawn or a join, not every snapshot.
    if (ids == session.guildMapIds) return;
    session.guildMapIds = ids;

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::GuildMapUpdate));
    w.u16(static_cast<std::uint16_t>(ids.size()));
    for (const std::uint32_t id : ids)
        w.u32(id);
    connection.send(w);
}

} // namespace flix
