// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/chat_moderation.h"
#include "server/guilds.h"

namespace flix {
using namespace command;

namespace {
constexpr const char* kSquadCommands =
    "Squad commands: /squad-create [public|private], /squad-invite &lt;username&gt;, "
    "/squad-find-public, /squad-join &lt;squadId&gt;, /squad-public, /squad-private, "
    "/squad-accept, /squad-decline, /squad-leave, /squad-info";
} // namespace

// Run the squad command.
// Time O(items * bytes + members * bytes + T), space O(bytes + S).
void GameServer::runSquadCommand(Session& session, net::Connection& connection, const std::string& sub,
                                 const std::string& argument) {
    // Append the next result.
    // Callback time O(bytes + frames), space O(bytes).
    const auto out = [&](const std::string& text) { sendSystem(connection, text); };
    const SquadMemberId me = squadIdOf(session);
    const auto now = static_cast<std::int64_t>(clockMillis_);

    // Recheck even a previously issued invitation. A hit or a split can
    // happen between the invitation and the reply.
    if (sub == "create" || sub == "invite" || sub == "join" || sub == "accept" ||
        sub == "public" || sub == "private" || sub == "find-public") {
        const std::string refusal = squadRefusal(me, "You are");
        if (!refusal.empty()) {
            if (sub == "accept") squads_.decline(me);
            out(refusal);
            return;
        }
    }

    if (sub == "create") {
        const bool isPublic = lowerCase(argument) == "public";
        Squad* squad = squads_.create(me, isPublic, rng_);
        if (squad == nullptr) {
            out("You are already in a squad.");
            return;
        }
        sendSquadUpdate(connection, squad);
        out(std::string("<span style=\"color: #4fc3f7;\">") + (isPublic ? "public" : "private") +
            " squad created! Use /squad-invite &lt;username&gt; to invite players at levels " +
            squadJoinRange(*squad).label() +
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
        const std::string label = escapedMarkup(squadDisplayName(target)) + " is";
        std::string refusal = squadRefusal(target, label);
        if (!refusal.empty()) {
            out(refusal);
            return;
        }
        Squad* squad = squads_.forMember(me);
        if (squad == nullptr) {
            out("You are not in a squad. Use /squad create first.");
            return;
        }
        if (squad->leader != me) {
            out("Only the squad leader can invite players.");
            return;
        }
        if (!squadAccepts(*squad, target, &refusal, label)) {
            out(refusal);
            return;
        }
        if (target.bot()) {
            // A bot has nobody to answer an invitation, so it joins outright.
            const std::string error = squads_.addBot(squad->id, target);
            if (!error.empty()) {
                out(error);
                return;
            }
            sendSquadSystem(*squad, escapedMarkup(squadDisplayName(target)) + " has joined the squad.");
            broadcastSquadUpdate(*squad);
            return;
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
        const auto open = publicSquadsFor(me);
        if (open.empty()) {
            out("No public squads available in your biome at your level. "
                "Create one with /squad create public.");
            return;
        }
        std::string lines;
        for (const Squad* squad : open) {
            if (!lines.empty()) lines += "<br/>";
            // The chat parser needs a literal dash here.
            lines += squad->id +
                     " \xE2\x80\x94 leader: " + escapedMarkup(squadDisplayName(squad->leader)) + " (" +
                     std::to_string(squad->members.size()) + "/" + std::to_string(kMaxSquadSize) +
                     ") [/squad-join " + squad->id + "]";
        }
        out("<span style=\"color: #4fc3f7;\">Public squads:<br/>" + lines + "</span>");
        return;
    }

    if (sub == "join" && !argument.empty()) {
        std::string refusal;
        const Squad* wanted = squads_.find(argument);
        if (wanted && !squadAccepts(*wanted, me, &refusal)) {
            out(refusal);
            return;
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
        // Either player can change biome or level while the invite is pending.
        std::string refusal;
        const Squad* pending = squads_.pendingInviteSquad(me, now);
        if (pending && !squadAccepts(*pending, me, &refusal)) {
            squads_.decline(me);
            sendSquadUpdate(connection, squads_.forMember(me));
            out(refusal);
            return;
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
            (squad->isPublic ? "public" : "private") + "] [levels " + squadJoinRange(*squad).label() +
            "] (" + std::to_string(squad->members.size()) + "/" + std::to_string(kMaxSquadSize) +
            "):<br/>" + lines + "</span>");
        return;
    }

    out(kSquadCommands);
}

} // namespace flix
