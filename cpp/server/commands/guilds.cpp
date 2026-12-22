// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/guilds.h"

namespace flix {
using namespace command;

// Run the guild command.
// Time O(n^2 + T), space O(bytes + S).
void GameServer::runGuildCommand(Session& session, net::Connection& connection, const std::string& verb,
                                 const std::string& argument) {
    // Append the next result.
    // Callback time O(bytes + frames), space O(bytes).
    const auto out = [&](const std::string& text) { sendSystem(connection, text); };
    // Use the same permission checks and actions as the guild panel.
    if (verb == "/guild-create") {
        const std::size_t gap = argument.find_first_of(" \t");
        const std::string tag = argument.substr(0, gap);
        const std::string displayName =
            gap == std::string::npos ? std::string() : trimmed(argument.substr(gap));
        guildCreate(session, connection, tag, displayName);
        return;
    }
    if (verb == "/guild-rename") {
        guildEdit(session, connection, argument, std::nullopt);
        return;
    }
    if (verb == "/guild-description") {
        guildEdit(session, connection, std::nullopt, argument);
        return;
    }
    if (verb == "/guild-invite") {
        guildInvite(session, connection, argument);
        return;
    }
    if (verb == "/guild-kick") {
        guildKick(session, connection, argument);
        return;
    }
    if (verb == "/guild-promote") {
        guildSetOfficer(session, connection, argument, true);
        return;
    }
    if (verb == "/guild-demote") {
        guildSetOfficer(session, connection, argument, false);
        return;
    }
    if (verb == "/guild-accept") {
        handleGuildAccept(session, connection);
        return;
    }
    if (verb == "/guild-decline") {
        handleGuildDecline(session, connection);
        return;
    }
    if (verb == "/guild-leave") {
        handleGuildLeave(session, connection);
        return;
    }
    if (verb == "/guild-squad") {
        handleGuildSquadAll(session, connection);
        return;
    }

    if (verb == "/guild-info") {
        const std::string guildName = guildNameForUser(session.username);
        if (guildName.empty()) {
            out("You are not in a guild.");
            return;
        }
        const Json& guild = database_.storedTable("guilds")[guildName];
        const Json& members = guild["memberUsernames"];
        const std::string leader = lowerCase(guild["leaderUsername"].asString());
        std::string lines;
        for (std::size_t i = 0; i < members.size(); ++i) {
            const std::string member = members[i].asString();
            if (i > 0) lines += "<br/>";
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
        return;
    }

    if (verb == "/guild-list") {
        const Json& guilds = database_.storedTable("guilds");
        if (!guilds.isObject() || guilds.keys().empty()) {
            out("No guilds exist yet.");
            return;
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
        return;
    }

    out("Guild commands: /guild-create &lt;tag&gt; [name], /guild-invite &lt;username&gt;, "
        "/guild-accept, /guild-decline, /guild-leave, /guild-kick &lt;username&gt;, "
        "/guild-rename &lt;name&gt;, /guild-description [text], "
        "/guild-promote &lt;username&gt;, /guild-demote &lt;username&gt;, "
        "/guild-info, /guild-squad, /guild-list");
}

} // namespace flix
