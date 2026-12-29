// Chat as players say it: Global and Local lines, the screening every line
// goes through before anybody else sees it, and the backlog a sign-in is sent.
// Slash commands are chat_commands.cpp's.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <deque>
#include <string>

#include "server/chat_moderation.h"
#include "server/game_server_internal.h"
#include "server/text.h"
#include "shared/ecs/components/replication.h"
#include "shared/game/chat_images.h"
#include "shared/game/config.h"

namespace flix {

namespace {

/// How long a line a player said stays theirs for the repeat check: the
/// same line to the same place inside it is refused. Long enough that a line
/// cannot come round again on the rate limit's every-two-seconds beat for a
/// while, short enough that "gg" after one fight and "gg" after the next
/// both go out.
constexpr double kChatRepeatWindowMillis = 30000.0;

// Remember the chat.
// Time O(1), space O(1) (amortized).
void rememberChat(Session& session, std::uint64_t messageId) {
    if (messageId == 0) return;
    session.receivedChat.push_back(messageId);
    if (session.receivedChat.size() > net::kChatLines) session.receivedChat.pop_front();
}

constexpr const char* kBlockedWordNotice =
    "<span style=\"color: #ff8866;\">Your message was not sent: it contains a word that is not "
    "allowed in chat.</span>";

/// True when a chat line names a raid tier as a bare word.
///
/// The reference tests `/\b(super|eternal)\b/i`, and the word boundary is the
/// whole point: "supercell" is not a raid call, and neither is a name that
/// happens to contain the letters. Ultra is deliberately absent -- bots treat
/// an ultra as a mob to fight, not as a rally point.
/// Get the mentions raid tier.
/// Time O(bytes * items), space O(1).
bool mentionsRaidTier(const std::string& text) {
    static const char* const kWords[] = {"super", "eternal", "unique"};
    // Check the word character.
    // Callback time O(1), space O(1).
    const auto wordChar = [](unsigned char c) { return std::isalnum(c) != 0 || c == '_'; };
    for (const char* word : kWords) {
        const std::size_t length = std::char_traits<char>::length(word);
        for (std::size_t at = 0; at + length <= text.size(); ++at) {
            bool match = true;
            for (std::size_t i = 0; i < length && match; ++i) {
                match = std::tolower(static_cast<unsigned char>(text[at + i])) == word[i];
            }
            if (!match) continue;
            if (at > 0 && wordChar(static_cast<unsigned char>(text[at - 1]))) continue;
            if (at + length < text.size() && wordChar(static_cast<unsigned char>(text[at + length]))) {
                continue;
            }
            return true;
        }
    }
    return false;
}

} // namespace

// Get the chat message.
// Time O(bytes), space O(bytes).
ByteWriter chatMessage(net::ChatChannel channel, const std::string& author, const std::string& text,
                       std::uint32_t speakerNetId, std::uint64_t messageId) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Chat));
    w.u8(static_cast<std::uint8_t>(channel));
    w.str(author);
    w.str(text);
    w.u32(speakerNetId);
    w.u64(messageId);
    return w;
}

// Deliver the chat.
// Time O(bytes + frames), space O(bytes).
void GameServer::deliverChat(net::Connection& connection, const ByteWriter& message,
                             std::uint64_t messageId) {
    Session* recipient = sessionFor(connection.id());
    if (recipient == nullptr || !hearsHere(*recipient)) return;
    rememberChat(*recipient, messageId);
    connection.send(message);
}

// Broadcast the chat.
// Time O(lines + bytes + T), space O(bytes + S) (amortized).
void GameServer::broadcastChat(net::ChatChannel channel, const std::string& author,
                               const std::string& text, std::uint32_t speakerNetId) {
    if (shard_) {
        shSendChat(channel, author, text, speakerNetId, {});
        return;
    }
    // The server's notices and the admin banner are never moderation targets.
    const std::uint64_t id = channel == net::ChatChannel::Global ? nextChatId_++ : 0;
    const ByteWriter message = chatMessage(channel, author, text, speakerNetId, id);
    // Only what a player said can be blocked; an admin's banner cannot.
    const std::string authorId =
        channel == net::ChatChannel::Global ? chatAuthorId(author) : std::string();
    // Process each connection.
    // Callback time O(bytes + frames), space O(bytes).
    listener_.each([&](net::Connection& peer) {
        const Session* recipient = authorId.empty() ? nullptr : sessionFor(peer.id());
        if (recipient != nullptr && hasBlocked(recipient->userId, authorId)) return;
        deliverChat(peer, message, id);
    });

    chatHistory_.push_back({channel, author, text, database_.nowMillis(), id});
    while (chatHistory_.size() > net::kChatLines)
        chatHistory_.pop_front();
}

// Send the group chat.
// Time O(recipients + T), space O(S).
void GameServer::sendGroupChat(net::ChatChannel channel, const std::string& author,
                               const std::string& text, std::uint32_t speakerNetId,
                               const std::vector<net::ConnectionId>& recipients) {
    // The shard knows who heard the line, but the gateway owns their sessions
    // even after they travel to another shard. Issue and track ids there.
    if (shard_) {
        shSendChat(channel, author, text, speakerNetId, recipients);
        return;
    }
    const std::uint64_t id = nextChatId_++;
    const ByteWriter message = chatMessage(channel, author, text, speakerNetId, id);
    const std::string authorId = chatAuthorId(author);
    for (net::ConnectionId recipient : recipients) {
        const Session* session = authorId.empty() ? nullptr : sessionFor(recipient);
        if (session != nullptr && hasBlocked(session->userId, authorId)) continue;
        if (net::Connection* peer = listener_.find(recipient)) deliverChat(*peer, message, id);
    }
}

// Send the chat history.
// Time O(entries * bytes + frames), space O(bytes).
void GameServer::sendChatHistory(Session& session, net::Connection& connection) {
    // Reauthenticating the same account on the same socket keeps its transcript.
    if (!session.receivedChat.empty()) return;
    static_assert(net::kChatLines <= 0xFF, "the line count is a u8");
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::ChatHistory));
    std::vector<const ChatHistoryLine*> shown;
    for (const ChatHistoryLine& line : chatHistory_) {
        if (line.channel == net::ChatChannel::Global &&
            hasBlocked(session.userId, chatAuthorId(line.author))) {
            continue;
        }
        shown.push_back(&line);
    }
    w.u8(static_cast<std::uint8_t>(shown.size()));
    for (const ChatHistoryLine* entry : shown) {
        const ChatHistoryLine& line = *entry;
        w.u8(static_cast<std::uint8_t>(line.channel));
        w.str(line.author);
        w.str(line.text);
        w.f64(static_cast<double>(line.sentAtMillis));
        w.u64(line.messageId);
        rememberChat(session, line.messageId);
    }
    connection.send(w);
}

// Choose the destination for the send chat.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendChatTo(net::Connection& connection, net::ChatChannel channel,
                            const std::string& author, const std::string& text) {
    // Server notices have neither a bubble nor a delete action.
    connection.send(chatMessage(channel, author, text, 0));
}

// Handle a request to delete a chat.
// Time O(n^2 + T), space O(S).
void GameServer::handleDeleteChat(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::uint64_t id = reader.u64();
    if (!reader.ok() || reader.remaining() != 0 || id == 0 || !session.authenticated() ||
        !chatModerates(session))
        return;

    // Check delivery as well as standing: guessing a whisper's id or joining
    // a squad later must not confer access to its earlier messages.
    const auto& received = session.receivedChat;
    if (std::find(received.begin(), received.end(), id) == received.end()) {
        sendSystem(connection, "That message is no longer available.");
        return;
    }
    const auto entry = std::find_if(chatHistory_.begin(), chatHistory_.end(),
                                    // Check the entry against the requested message ID.
                                    // Callback time O(1), space O(1).
                                    [id](const ChatHistoryLine& line) { return line.messageId == id; });
    if (entry != chatHistory_.end()) chatHistory_.erase(entry);

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::ChatDeleted));
    w.u64(id);
    for (auto& [client, recipient] : sessions_) {
        auto& ids = recipient.receivedChat;
        const auto found = std::find(ids.begin(), ids.end(), id);
        if (found == ids.end()) continue;
        ids.erase(found);
        if (net::Connection* peer = listener_.find(client)) peer->send(w);
    }
    std::printf("[chat] %s deleted message %llu\n", session.username.c_str(),
                static_cast<unsigned long long>(id));
}

// Route a chat message.
// Time O(T), space O(S) (including sanitizeChat() and sendNotice()).
void GameServer::handleChat(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::string raw = reader.str();
    if (!reader.ok() || !session.authenticated()) return;
    const std::string text = sanitizeChat(raw);
    if (text.empty()) return;

    // A leading slash is a command, and a command is answered rather than
    // said. This has to come BEFORE the mute check: a muted player is barred
    // from talking to other players, not from asking the server questions
    // about their own account.
    //
    // It also spends a DIFFERENT budget. The chat allowance exists to stop one
    // player flooding everyone else, and a command's output goes back to its
    // sender alone -- billed to the chat bucket, four commands emptied it and
    // the console became one command every two seconds.
    // An AFK check's answer: the client sends it, nobody types it, and it is
    // never said or billed as a command.
    if (handleAfkAnswer(session, connection, text)) return;
    if (!text.empty() && text[0] == '/') {
        if (!spend(session.commandAllowance)) {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "You are sending commands too quickly.");
            return;
        }
        // "/mod afk <username>": here rather than in the moderator console.
        if (handleModAfk(session, connection, text)) return;
        if (handleChatCommand(session, connection, text)) return;
    }

    // A line with no slash is said to everyone. Local is "/l", which the
    // command dispatch hands back to sayInPublic.
    sayInPublic(session, connection, net::ChatChannel::Global, text);
}

// Update the say in public.
// Time O(bytes + T), space O(bytes + S).
void GameServer::sayInPublic(Session& session, net::Connection& connection, net::ChatChannel channel,
                             const std::string& text) {
    // The body the line is said FROM, so every client can float it over that
    // flower. Zero while the speaker is on the title screen or dead -- there
    // is nothing in the world to anchor a bubble to then, and a Global line
    // is still printed in the transcript.
    std::uint32_t speakerNetId = 0;
    if (session.playing()) {
        if (const NetId* id = world_.tryGet<NetId>(session.entity)) speakerNetId = id->value;
    } else if (playingElsewhere(session)) {
        speakerNetId = session.elsewhere.state.netId;
    }
    // Local is measured from the flower, and there is none to measure from.
    // Refused before anything is billed: nothing was said.
    if (channel == net::ChatChannel::Local && speakerNetId == 0) {
        sendSystem(connection, "Local chat reaches the players who can see you, and you are "
                               "not in the world. Switch to Global to be heard from here.");
        return;
    }

    if (!spend(session.chatAllowance)) {
        sendNotice(connection, net::NoticeSeverity::Warning, "You are sending messages too quickly.");
        return;
    }

    // Everything from here reaches other players, which is exactly what a
    // mute blocks.
    if (speakerMuted(session, connection)) return;

    std::string said = text;
    if (!screenChatLine(session, connection, channel, "", said)) return;

    if (channel == net::ChatChannel::Local) {
        sendLocalChat(session, said, speakerNetId);
    } else {
        broadcastChat(net::ChatChannel::Global, session.username, said, speakerNetId);
        // Only the accepted player line. History, bot calls and private
        // channels have separate paths and must never become webhook events.
        if (webhookMask() & kWebhookChat) {
            Json data = Json::object();
            data["channel"] = "global";
            data["author"] = session.username;
            data["text"] = said;
            publishWebhook("chat.message", data.dump());
        }
    }

    // Somebody saying "super" or "eternal" (or "unique", its old name) rallies every bot onto the best boss
    // in the world, exactly as the reference's chat handler does. Only those
    // two words: an ultra is a high-tier mob to fight, never a raid to call.
    // No-ops when no qualifying boss exists.
    if (mentionsRaidTier(said)) {
        if (gateway_)
            gwBotRaid(session);
        else
            triggerBotRaid(clockMillis_);
    }
}

// Get the screen chat line.
// Time O(iterations + sessions * bytes + T), space O(bytes + S) (amortized).
bool GameServer::screenChatLine(Session& session, net::Connection& speaker, net::ChatChannel channel,
                                const std::string& to, std::string& text) {
    // Everyone, admins included, for all of it: the client refuses any other
    // host whoever posted it, so letting one through here would only send a
    // picture nobody can see -- and a full admin's line reaches the same
    // players a guest's does.
    ChatImageFilter filtered = filterChatImages(text);
    if (filtered.removed != 0) {
        sendSystem(speaker,
                   "<span style=\"color: #ff8866;\">" +
                       std::string(filtered.removed == 1 ? "Your image was" : "Your images were") +
                       " removed: images must come from a known image host (" + chatImageHostSummary() +
                       ").</span>");
        text = std::move(filtered.text);
    }
    // A line that was only the pictures is not sent as an empty one, and
    // neither is one of markup that draws nothing -- not even a notice, any
    // more than an empty line gets one.
    if (chatLineDrawsNothing(text)) return false;

    // One line, one row. A <br> -- which sanitizeChat's newline stripping
    // never sees -- started a row with nothing in front of it, and a colour
    // span then made that row a System line or an admin's announcement, which
    // the chat backlog replayed to everyone who signed in after.
    if (chatLineBreaksRows(text)) {
        sendSystem(speaker, "<span style=\"color: #ff8866;\">Your message was not sent: a chat "
                            "line cannot contain line breaks.</span>");
        return false;
    }

    // Before the word check, which reads letters in stored order: a browser
    // draws "\u202Ekcuf" as a word that check never sees.
    if (chatLineReversesText(text)) {
        sendSystem(speaker, "<span style=\"color: #ff8866;\">Your message was not sent: it "
                            "contains invisible characters that reverse text.</span>");
        return false;
    }

    // Refused, not starred: nothing of it reaches anyone. The word goes in
    // the log, which is how an admin tells a false match from a real one;
    // the speaker is not shown it.
    const std::string word = blockedWordIn(text, database_.chatTerms());
    if (!word.empty()) {
        std::printf("[chat] refused a line from %s (\"%s\"): %s\n", session.username.c_str(),
                    word.c_str(), text.c_str());
        sendSystem(speaker, kBlockedWordNotice);
        return false;
    }

    if (chatLineFloods(text)) {
        sendSystem(speaker, "<span style=\"color: #ff8866;\">Your message was not sent: it is "
                            "mostly the same thing over and over.</span>");
        return false;
    }

    // The same line to the same place again within the window. Where it went
    // is part of it: whispering "hi" to two players is not saying it twice.
    std::deque<Session::SaidLine>& recent = session.recentLines;
    while (!recent.empty() && clockMillis_ - recent.front().atMillis > kChatRepeatWindowMillis) {
        recent.pop_front();
    }
    const std::string key =
        std::to_string(static_cast<int>(channel)) + ' ' + lowerCase(to) + '\n' + chatRepeatKey(text);
    for (const Session::SaidLine& said : recent) {
        if (said.key != key) continue;
        sendSystem(speaker, "<span style=\"color: #ff8866;\">Your message was not sent: you "
                            "said that a moment ago.</span>");
        return false;
    }
    if (!claimChatCooldown(session, clockMillis_)) {
        sendNotice(speaker, net::NoticeSeverity::Warning,
                   "You are sending messages too quickly. Wait 0.5 seconds between messages.");
        return false;
    }
    recent.push_back({key, clockMillis_});
    return true;
}

// Send the local chat.
// Time O(sessions + T), space O(sessions + S) (including sendGroupChat()).
void GameServer::sendLocalChat(const Session& speaker, const std::string& text,
                               std::uint32_t speakerNetId) {
    const Transform* from = world_.tryGet<Transform>(speaker.entity);
    if (from == nullptr) return;
    // Seen at all is enough, not seen whole: a flower half off the edge of a
    // screen is still one its player can see talking.
    const Body* body = world_.tryGet<Body>(speaker.entity);
    const double margin = body != nullptr ? body->radius : 0.0;

    std::vector<net::ConnectionId> recipients;
    for (const auto& [id, listener] : sessions_) {
        if (!listener.authenticated() || !listener.playing()) continue;
        // The speaker hears themselves whatever their own box says.
        if (&listener != &speaker) {
            // From the flower the listener is WATCHING, which for an admin
            // steering another player's is that one: the line is heard where
            // its bubble can be seen.
            const Transform* at = world_.tryGet<Transform>(viewpointOf(listener));
            if (at == nullptr || at->realm != from->realm) continue;
            // The listener's own screen, as the client reported it, centred
            // where its camera is on the body it watches from -- the box replication streams
            // and the speech bubble is drawn inside.
            Vec2 viewport{kViewportWidth, kViewportHeight};
            if (const PlayerLocation* location = world_.tryGet<PlayerLocation>(listener.entity)) {
                viewport = location->viewport;
            }
            const Vec2 centre = terrain_->cameraCentre(at->position, viewport, at->realm);
            const double dx = std::abs(from->position.x - centre.x);
            const double dy = std::abs(from->position.y - centre.y);
            if (dx > viewport.x * 0.5 + margin || dy > viewport.y * 0.5 + margin) continue;
        }
        recipients.push_back(id);
    }
    sendGroupChat(net::ChatChannel::Local, speaker.username, text, speakerNetId, recipients);
}

} // namespace flix
