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
            sendSquadSystem(*squad, escapedMarkup(squadDisplayName(target)) + " has joined the squad.");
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
                                  // Choose which open to remove.
                                  // Callback time O(T), space O(S) (including squadAcceptsBiome()).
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
            (squad->isPublic ? "public" : "private") + "] (" + std::to_string(squad->members.size()) +
            "/" + std::to_string(kMaxSquadSize) + "):<br/>" + lines + "</span>");
        return;
    }

    out(kSquadCommands);
}

} // namespace flix
