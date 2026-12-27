// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/guilds.h"

namespace flix {
using namespace command;

// Handle the channel command.
// Time O(log fields + members * bytes + T), space O(bytes + members + S) (amortized).
bool GameServer::handleChannelCommand(Session& session, net::Connection& connection,
                                      const std::string& verb, const std::string& argument) {
    // Append the next result.
    // Callback time O(bytes + frames), space O(bytes).
    const auto out = [&](const std::string& text) { sendSystem(connection, text); };

    // Chat shortcuts share the same rate limit as ordinary messages.
    // Check whether the player can send.
    // Callback time O(bytes + frames), space O(bytes).
    const auto canSend = [&]() {
        if (spend(session.chatAllowance)) return true;
        sendNotice(connection, net::NoticeSeverity::Warning, "You are sending messages too quickly.");
        return false;
    };

    if (verb == "/g") {
        if (argument.empty()) return true;
        if (speakerMuted(session, connection)) return true;
        const std::string guildName = guildNameForUser(session.username);
        if (guildName.empty()) {
            out("You are not in a guild.");
            return true;
        }
        if (!canSend()) return true;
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
        if (!canSend()) return true;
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
        if (argument.empty()) return true;
        sayInPublic(session, connection, net::ChatChannel::Local, argument);
        return true;
    }

    if (verb == "/w" || verb == "/whisper") {
        const std::vector<std::string> words = splitWords(argument);
        const std::string message = words.empty() ? std::string() : argumentOf(argument);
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
        if (hasBlocked(target->userId, session.userId)) {
            out("<b>" + escapedMarkup(target->username) + "</b> is not taking messages from you.");
            return true;
        }
        if (hasBlocked(session.userId, target->userId)) {
            out("You have blocked <b>" + escapedMarkup(target->username) + "</b>. Use /unblock first.");
            return true;
        }
        if (!canSend()) return true;
        std::string said = message;
        if (!screenChatLine(session, connection, net::ChatChannel::Whisper, target->username, said)) {
            return true;
        }
        // Both copies share an ID and show the other player's name for replies.
        const std::uint64_t id = nextChatId_++;
        deliverChat(*peer, chatMessage(net::ChatChannel::Whisper, session.username, said, 0, id), id);
        deliverChat(connection,
                    chatMessage(net::ChatChannel::WhisperSent, target->username, said, 0, id), id);
        return true;
    }

    return false;
}

} // namespace flix
