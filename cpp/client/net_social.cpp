// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "client/afk_view.h"
#include "client/net_client.h"

#include <algorithm>
#include <utility>

#include "shared/game/markup.h"
#include "shared/core/text.h"

namespace flix {

// Send a chat message.
// Time O(bytes + frames), space O(bytes).
void NetClient::sendChat(const std::string& text) {
    if (text.empty()) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::Chat);
    w.str(text);
    send(w);
}

// Delete the chat.
// Time O(bytes + frames), space O(bytes).
void NetClient::deleteChat(std::uint64_t messageId) {
    if (messageId == 0) return;
    ByteWriter w;
    beginMessage(w, net::ClientMessage::DeleteChat);
    w.u64(messageId);
    send(w);
}

// Request creation of a guild.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestGuildCreate(const std::string& tag, const std::string& displayName) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildCreate);
    w.str(tag);
    w.str(displayName);
    send(w);
}

// Request a guild update.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestGuildEdit(const std::string& displayName, const std::string& description) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildEdit);
    w.str(displayName);
    w.str(description);
    send(w);
}

// Request a guild invitation.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestGuildInvite(const std::string& username) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildInvite);
    w.str(username);
    send(w);
}

// Request acceptance of a guild invitation.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestGuildAccept() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildAccept);
    send(w);
}

// Request a declined guild invitation.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestGuildDecline() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildDecline);
    send(w);
}

// Request removal of a guild member.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestGuildKick(const std::string& username) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildKick);
    w.str(username);
    send(w);
}

// Request departure from a guild.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestGuildLeave() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildLeave);
    send(w);
}

// Request squad invitations for the guild.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestGuildSquadAll() {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildSquadAll);
    send(w);
}

// Request a guild officer change.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestGuildSetOfficer(const std::string& username, bool officer) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildSetOfficer);
    w.str(username);
    w.u8(officer ? 1 : 0);
    send(w);
}

// Request a squad invitation for a guild member.
// Time O(bytes + frames), space O(bytes).
void NetClient::requestGuildInviteToSquad(const std::string& username) {
    ByteWriter w;
    beginMessage(w, net::ClientMessage::GuildInviteToSquad);
    w.str(username);
    send(w);
}

// Handle the request for the notifications.
// Time O(items * bytes), space O(items + bytes) (amortized).
void NetClient::handleNotifications(ByteReader& reader) {
    const bool more = reader.boolean();
    const std::uint16_t count = reader.u16();
    std::vector<NotificationEntry> page;
    page.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i) {
        NotificationEntry entry;
        entry.id = reader.str();
        entry.kind = static_cast<net::NotificationKind>(reader.u8());
        entry.subject = reader.u16();
        entry.message = reader.str();
        entry.timestampMillis = reader.f64();
        page.push_back(std::move(entry));
    }
    if (!reader.ok()) return;

    // Append older pages. Refreshing from the top replaces the whole feed.
    if (notificationsPaging_) {
        notifications_.insert(notifications_.end(), page.begin(), page.end());
    } else {
        notifications_ = std::move(page);
    }
    notificationsMore_ = more;
    notificationsPending_ = false;
    ++notificationsRevision_;
}

// Handle the squad update message.
// Time O(members + items * bytes), space O(bytes + members) (amortized).
void NetClient::handleSquadUpdate(ByteReader& reader) {
    SquadState next;
    next.inSquad = reader.boolean();
    if (next.inSquad) {
        next.id = reader.str();
        next.isPublic = reader.boolean();
        const std::uint8_t count = reader.u8();
        next.members.reserve(count);
        for (std::uint8_t i = 0; i < count; ++i) {
            SquadState::Member member;
            member.account = reader.str();
            member.name = reader.str();
            member.netId = reader.u32();
            const std::uint8_t flags = reader.u8();
            member.leader = (flags & 1u) != 0;
            member.bot = (flags & 2u) != 0;
            next.members.push_back(std::move(member));
        }
    }
    if (!reader.ok()) return;
    // A roster update also dismisses an invitation canceled by the server.
    squadInvite_ = SquadInvite{};
    squad_ = std::move(next);
}

// Handle the squad invite received message.
// Time O(bytes), space O(bytes).
void NetClient::handleSquadInviteReceived(ByteReader& reader) {
    SquadInvite invite;
    invite.fromUsername = reader.str();
    const std::uint32_t lifetimeMillis = reader.u32();
    if (!reader.ok()) return;
    invite.waiting = true;
    invite.expiresAtMillis = wallClockMillis() + static_cast<std::int64_t>(lifetimeMillis);
    squadInvite_ = std::move(invite);
}

// Handle the guild update message.
// Time O(members + items * bytes), space O(bytes + members) (amortized).
void NetClient::handleGuildUpdate(ByteReader& reader) {
    GuildState next;
    next.joined = reader.boolean();
    if (next.joined) {
        next.tag = reader.str();
        next.name = reader.str();
        next.description = reader.str();
        next.leader = reader.str();
        const std::uint16_t count = reader.u16();
        next.members.reserve(count);
        for (std::uint16_t i = 0; i < count; ++i) {
            GuildState::Member member;
            member.name = reader.str();
            member.online = reader.boolean();
            member.location = reader.str();
            member.officer = reader.u8() != 0;
            next.members.push_back(std::move(member));
        }
    }
    if (!reader.ok()) return;
    guild_ = std::move(next);
    // Joining answers whatever invitation was outstanding, exactly as
    // applyGuildUpdate drops `pendingInvite` when it is handed a guild.
    if (guild_.joined) guildInvite_ = {};
}

// Handle the guild map update message.
// Time O(items + ids), space O(ids + items) (amortized).
void NetClient::handleGuildMapUpdate(ByteReader& reader) {
    const std::uint16_t count = reader.u16();
    std::vector<std::uint32_t> ids;
    ids.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i)
        ids.push_back(reader.u32());
    if (!reader.ok()) return;
    guildmateIds_ = std::move(ids);
}

// Handle the friends update message.
// Time O(entries * bytes + lines * blocked), space O(entries * bytes).
void NetClient::handleFriendsUpdate(ByteReader& reader) {
    FriendsState next;
    for (std::vector<FriendsState::Entry>* list : {&next.friends, &next.requests, &next.blocked}) {
        const std::uint16_t count = reader.u16();
        for (std::uint16_t i = 0; i < count && reader.ok(); ++i) {
            FriendsState::Entry entry;
            entry.name = reader.str();
            const std::uint8_t flags = reader.u8();
            entry.online = (flags & net::kFriendOnline) != 0;
            entry.starred = (flags & net::kFriendStarred) != 0;
            entry.nameStyle = reader.u8();
            entry.skinId = reader.str();
            entry.equipFlags = reader.u16();
            entry.location = reader.str();
            list->push_back(std::move(entry));
        }
    }
    if (!reader.ok()) return;
    friends_ = std::move(next);
    if (friends_.blocked.empty()) return;

    // What somebody blocked said already goes with them, bubbles and all. The
    // server sends no more of it.
    chat_.erase(std::remove_if(chat_.begin(), chat_.end(),
                               // Check whether the line's author is blocked.
                               // Callback time O(blocked * bytes), space O(1).
                               [&](const ChatLine& line) {
                                   if (line.channel == net::ChatChannel::System ||
                                       line.channel == net::ChatChannel::Admin ||
                                       line.author.empty()) {
                                       return false;
                                   }
                                   for (const FriendsState::Entry& entry : friends_.blocked) {
                                       if (entry.name != line.author) continue;
                                       chatBubbles_.remove(line.messageId);
                                       return true;
                                   }
                                   return false;
                               }),
                chat_.end());
}

// Handle the guild invite received message.
// Time O(bytes), space O(bytes).
void NetClient::handleGuildInviteReceived(ByteReader& reader) {
    GuildInvite invite;
    invite.guildName = reader.str();
    invite.fromUsername = reader.str();
    invite.displayName = reader.str();
    if (!reader.ok()) return;
    invite.waiting = true;
    invite.justArrived = true;
    guildInvite_ = std::move(invite);
}

// Push the chat.
// Time O(bytes + items + T), space O(bytes + S) (amortized).
void NetClient::pushChat(net::ChatChannel channel, std::string author, std::string text,
                         std::uint32_t speakerNetId, std::uint64_t messageId) {
    ChatLine line;
    line.channel = channel;
    line.author = std::move(author);
    line.text = std::move(text);
    line.speakerNetId = speakerNetId;
    line.messageId = messageId;
    line.wallClockMillis = wallClockMillis();

    // Only what somebody in the world said floats over the world: a System
    // announcement or a squad's private line has no body to sit over.
    //
    // Flattened through the same parser the transcript styles itself with, so
    // the bubble says what the transcript says. A bubble is one pill of one
    // colour, so the styling is dropped rather than honoured -- but a line
    // whose tags were left in it would show them as literal angle brackets.
    if (channel == net::ChatChannel::Global || channel == net::ChatChannel::Local) {
        std::string spoken = markupPlainText(line.text);
        // A bubble is one pill on one row; a hard break inside it would
        // otherwise draw as a missing glyph in the middle of the line.
        std::replace(spoken.begin(), spoken.end(), '\n', ' ');
        chatBubbles_.add(speakerNetId, std::move(spoken), messageId);
    }

    // Both copies of a whisper name the other party, so whichever way the
    // last one went, its author is who a reply goes to.
    if ((channel == net::ChatChannel::Whisper || channel == net::ChatChannel::WhisperSent) &&
        !line.author.empty()) {
        whisperPartner_ = line.author;
    }

    chat_.push_back(std::move(line));
    ++chatSeq_;
    trimChat();
}

// Add the system message.
// Time O(bytes + T), space O(bytes + S) (including pushChat()).
void NetClient::addSystemMessage(const std::string& text) {
    pushChat(net::ChatChannel::System, "System", text);
}

// Add the local chat.
// Time O(bytes + T), space O(bytes + S) (including pushChat()).
void NetClient::addLocalChat(const std::string& author, const std::string& text,
                             net::ChatChannel channel) {
    pushChat(channel, author, text);
}

// Add the incoming message to chat.
// Time O(bytes + T), space O(bytes + S) (including pushChat() and markupPlainText()).
void NetClient::handleChat(ByteReader& reader) {
    const auto channel = static_cast<net::ChatChannel>(reader.u8());
    std::string author = reader.str();
    std::string text = reader.str();
    const std::uint32_t speakerNetId = reader.u32();
    const std::uint64_t messageId = reader.u64();
    if (!reader.ok()) return;
    pushChat(channel, std::move(author), std::move(text), speakerNetId, messageId);
    // Live lines only: a backlog replays what was said before this client
    // was here (handleChatHistory), and a banner for it would be news a
    // minute old.
    if (channel == net::ChatChannel::Admin) {
        adminAnnouncement_.author = chat_.back().author;
        adminAnnouncement_.text = markupPlainText(chat_.back().text);
        ++adminAnnouncement_.sequence;
    }
}

// Handle the chat deleted message.
// Time O(items), space O(1).
void NetClient::handleChatDeleted(ByteReader& reader) {
    const std::uint64_t id = reader.u64();
    if (!reader.ok() || id == 0) return;
    chatBubbles_.remove(id);
    chat_.erase(std::remove_if(chat_.begin(), chat_.end(),
                               // Identify expired chat.
                               // Callback time O(1), space O(1).
                               [id](const ChatLine& line) { return line.messageId == id; }),
                chat_.end());
}

// Handle the chat history message.
// Time O(items * bytes), space O(items + bytes) (amortized).
void NetClient::handleChatHistory(ByteReader& reader) {
    const std::uint8_t count = reader.u8();
    std::vector<ChatLine> backlog;
    backlog.reserve(count);
    for (std::uint8_t i = 0; i < count; ++i) {
        ChatLine line;
        line.channel = static_cast<net::ChatChannel>(reader.u8());
        line.author = reader.str();
        line.text = reader.str();
        // Stamped with when it was SAID. No bubble and no speaker: whoever
        // said it may have left, and a net id from then may be somebody else
        // now.
        line.wallClockMillis = static_cast<std::int64_t>(reader.f64());
        line.messageId = reader.u64();
        backlog.push_back(std::move(line));
    }
    if (!reader.ok()) return;
    if (chatBackfilled_) return;
    chatBackfilled_ = true;

    // At the top, so chatSeq_ is left alone: it counts lines landing at the
    // BOTTOM, which is what a reader scrolled back through the box is held
    // still against, and nothing landed there.
    chat_.insert(chat_.begin(), std::make_move_iterator(backlog.begin()),
                 std::make_move_iterator(backlog.end()));
    trimChat();
}

// Trim the chat.
// Time O(items + bytes), space O(items).
void NetClient::trimChat() {
    if (chat_.size() <= kMaxChatLines) return;
    // Newest first, counting each kind: a line is kept while its kind is
    // under its cap. Only old lines go, so chatSeq_ -- which counts lines
    // landing at the bottom -- means what it did.
    std::size_t supers = 0, others = 0;
    std::vector<bool> keep(chat_.size(), false);
    for (std::size_t i = chat_.size(); i-- > 0;) {
        std::size_t& count = isSuperBossLine(chat_[i]) ? supers : others;
        if (count < kMaxChatLines) {
            ++count;
            keep[i] = true;
        }
    }
    std::size_t out = 0;
    for (std::size_t i = 0; i < chat_.size(); ++i) {
        if (!keep[i]) continue;
        if (out != i) chat_[out] = std::move(chat_[i]);
        ++out;
    }
    chat_.resize(out);
}

// Handle the notice message.
// Time O(T), space O(S) (including consume() and addSystemMessage()).
void NetClient::handleNotice(ByteReader& reader) {
    const auto severity = static_cast<net::NoticeSeverity>(reader.u8());
    std::string text = reader.str();
    if (!reader.ok()) return;
    // A refused join arrives as a notice. Let the lobby show the reason.
    if (severity == net::NoticeSeverity::Bad) joinPending_ = false;
    if (boost_.consume(text)) return;
    if (afk_view::take(text)) return;   // the AFK check's prompt
    addSystemMessage(text);
}

} // namespace flix
