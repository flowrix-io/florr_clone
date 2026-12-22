// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/commands/admin_command.h"

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/guilds.h"

namespace flix {
using namespace command;

// Rename the guild.
// Time O(n^2 + T), space O(bytes + nodes + S).
void GameServer::AdminCommand::renameGuild() {
    if (words.size() < 2 || lowerCase(words[1]) != "rename") return;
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
    const Json& stored = server.database_.storedTable("guilds");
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
    Json& guilds = server.database_.rawTable("guilds");
    guilds.set(next, std::move(renamed));
    guilds.erase(previous);
    for (auto& entry : server.guildInvites_) {
        if (entry.second.guildName == previous) entry.second.guildName = next;
    }
    server.database_.markDirty();
    server.refreshGuildBodies();
    server.broadcastGuildRoster(server.database_.storedTable("guilds")[next]);
    audit("renamed guild [" + previous + "] to [" + next + "]");
    out("Renamed guild [" + previous + "] to [" + next + "].");
}

// List the guilds.
// Time O(n^2 + T), space O(bytes + S).
void GameServer::AdminCommand::guildList() {
    const Json& guilds = server.database_.storedTable("guilds");
    if (!guilds.isObject() || guilds.keys().empty()) {
        out("No guilds exist.");
        return;
    }
    out("Guilds (" + std::to_string(guilds.keys().size()) + "):");
    for (const std::string& key : guilds.keys()) {
        const Json& guild = guilds[key];
        out("  [" + key + "] " + guildDisplayName(guild) + " \xE2\x80\x94 " +
            std::to_string(guild["memberUsernames"].size()) + "/" + std::to_string(kMaxGuildSize) +
            " \xE2\x80\x94 leader @" + guild["leaderUsername"].asString());
    }
}

// Show details about a guild.
// Time O(log fields + members * bytes + T), space O(bytes + S).
void GameServer::AdminCommand::guildInfo() {
    const std::string name = normalizeGuildName(rest);
    const Json& guilds = server.database_.storedTable("guilds");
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
        guild["leaderUsername"].asString() + " \xE2\x80\x94 " + std::to_string(members.size()) + "/" +
        std::to_string(kMaxGuildSize));
    if (!guild["description"].asString().empty()) {
        out("Description: " + guild["description"].asString());
    }
    std::string list;
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (i > 0) list += ", ";
        list += members[i].asString();
    }
    out("Members: " + list);
}

// Add a player to a guild.
// Time O(n^2 + T), space O(bytes + nodes + S).
void GameServer::AdminCommand::guildForceJoin() {
    // Guild names can contain spaces. Read the username from the end.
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

    Json& guilds = server.database_.rawTable("guilds");
    if (!guilds.contains(guildName)) {
        out("Guild \"" + guildName + "\" not found.");
        return;
    }
    if (guilds[guildName]["memberUsernames"].size() >= kMaxGuildSize) {
        out("Guild is full.");
        return;
    }
    const std::string canonical = server.database_.canonicalUsername(targetUser);
    if (canonical.empty()) {
        out("No player named \"" + targetUser + "\" exists.");
        return;
    }

    // Leaving the previous guild is part of joining: membership is stored
    // on the guild, so a player left in two member arrays IS in two guilds
    // and guildNameForUser would answer with whichever it walked first.
    const std::string previous = server.guildNameForUser(canonical);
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
        server.broadcastGuildRoster(guilds[previous]);
    }
    guilds[guildName]["memberUsernames"].push(Json(canonical));
    server.database_.markDirty();

    out("Force-joined " + canonical + " into guild \"" + guildName + "\".");

    server.sendGuildSystem(guilds[guildName], canonical + " was added to the guild by an admin.");
    if (net::Connection* peer = server.connectionForUser(canonical)) {
        server.sendSystem(*peer, "<span style=\"color: #ffb74d;\">You were added to guild \"" +
                                     guildName + "\" by an admin.</span>");
    }
    server.broadcastGuildRoster(guilds[guildName]);
}

} // namespace flix
