// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/commands/admin_command.h"

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/guilds.h"

namespace flix {
using namespace command;

// Manage the arena.
// Time O(T), space O(S) (including lacks() and runHostedArenaCommand()).
void GameServer::AdminCommand::arena() {
    if (lacks(AdminPower::SpawnMobs)) return;
    server.runHostedArenaCommand(session, connection, rest);
}

// Start the waves.
// Time O(bytes + T), space O(bytes + S) (including lacks() and runStartWavesCommand()).
void GameServer::AdminCommand::startWaves() {
    if (lacks(AdminPower::ManageWaves)) return;
    server.runStartWavesCommand(session, connection,
                                std::vector<std::string>(words.begin() + 1, words.end()));
}

// Stop the waves.
// Time O(T), space O(S) (including lacks() and runStopWavesCommand()).
void GameServer::AdminCommand::stopWaves() {
    if (lacks(AdminPower::ManageWaves)) return;
    server.runStopWavesCommand(session, connection);
}

// Take control of a target.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::control() {
    if (words.size() != 2) {
        out("Usage: control <username>  (steer another player's flower; release to stop)");
        return;
    }
    // By account name, or a bot by its nameplate -- the console's one
    // rule for naming somebody (resolveCommandTarget).
    CommandTarget target;
    if (!server.resolveCommandTarget(words[1], target)) {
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
    server.controlFlower(session, *target.session, answer);
    out(answer);
}

// Give up control of the target.
// Time O(T), space O(S) (including releaseFlower() and out()).
void GameServer::AdminCommand::release() {
    std::string answer;
    server.releaseFlower(session, answer);
    out(answer);
}

// Show recent admin activity.
// Time O(T), space O(S) (including out() and sendAdminHistory()).
void GameServer::AdminCommand::history() {
    // The database flag, as the poll results are: a console lent for one
    // life is not shown what every other admin has done with theirs.
    if (!session.admin) {
        out("Only a full admin can read the admin log.");
        return;
    }
    // Anything after the verb is the menu's starting filter.
    server.sendAdminHistory(session, connection, 0, rest, true);
}

// Create the poll.
// Time O(log fields + T), space O(S) (including out() and sendAdminTools()).
void GameServer::AdminCommand::createPoll() {
    if (!session.admin) {
        out("Only full admins can create polls.");
        return;
    }
    Json data = Json::object();
    data["open"] = true;
    server.sendAdminTools(session, connection, "poll_creator", true,
                          "Create a timed poll for all online players.", data);
}

// Broadcast an announcement.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::announce() {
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
    if (!blockedWordIn(said, server.database_.chatTerms()).empty()) {
        out("Announcement not sent: it contains a word that is not allowed in chat.");
        return;
    }
    // Billed as a line said to other players, which is what it is, the
    // way a whisper is: the command budget alone would let one admin
    // bury everyone in banners.
    if (!spend(session.chatAllowance)) {
        server.sendNotice(connection, net::NoticeSeverity::Warning,
                          "You are sending messages too quickly.");
        return;
    }
    if (!claimChatCooldown(session, server.clockMillis_)) {
        server.sendNotice(connection, net::NoticeSeverity::Warning,
                          "You are sending messages too quickly. Wait 0.5 seconds between messages.");
        return;
    }
    // The echo above reaches the sender alone, so the log is the one
    // record of who said what to everyone.
    std::printf("[admin] %s announced: %s\n", session.username.c_str(), rest.c_str());
    // Signed with the account's own name, which the server holds and no
    // client chooses.
    server.broadcastChat(net::ChatChannel::Admin, session.username, said, 0);
}

} // namespace flix
