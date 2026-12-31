// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/chat_moderation.h"
#include "server/guilds.h"
#include "shared/game/mute_time.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/player.h"

namespace flix {
using namespace command;

namespace {
constexpr const char* kModCommands =
    "Moderator commands: /mod mute <username> [10s|10m|1h] (no time = until unmuted), /mod unmute <username>, /mod muted (who is "
    "muted), /mod afk <username> (send them an AFK check), /mod invis (go invisible; again to come back), /mod sac (summon a sacrifice that runs away), /mod terms (the chat filter's terms). Open chat and select Delete beside a "
    "player message, then Confirm to remove it for everyone who received it.";
constexpr const char* kTermCommands =
    "/mod terms list (every term), /mod terms block <word> [word|start|anywhere], /mod terms "
    "unblock <word>, /mod terms allow <word> (let a word through that holds a blocked one), "
    "/mod terms unallow <word>, /mod terms check <text> (what the filter says of a line)";
} // namespace

// Run the mod command.
// Time O(strings * bytes + rows * bytes + T), space O(bytes + strings + S) (amortized).
void GameServer::runModCommand(Session& session, net::Connection& connection,
                               const std::string& command) {
    // Escaped, as the admin console's answers are: they quote what was typed.
    // Append the next result.
    // Callback time O(bytes + frames), space O(bytes).
    const auto out = [&](const std::string& text) { sendSystem(connection, escapedMarkup(text)); };
    const std::vector<std::string> words = splitWords(command);
    const std::string verb = words.empty() ? std::string() : lowerCase(words[0]);

    if (verb == "mute" || verb == "unmute") {
        const bool muting = verb == "mute";
        if (words.size() != 2 && !(muting && words.size() == 3)) {
            out(muting ? "Usage: /mod mute <username> [time], like 10s, 10m, 1h or 1d. No time mutes "
                         "them until they are unmuted."
                       : "Usage: /mod unmute <username>");
            return;
        }
        std::int64_t forMillis = 0;
        if (words.size() == 3 && !mute_time::parse(words[2], forMillis)) {
            out("\"" + words[2] + "\" is not a time. Use a number and s, m, h or d: 10s, 10m, 1h, "
                "1h30m (365d at most).");
            return;
        }
        std::string said;
        setMuted(session, words[1], muting, said, forMillis);
        out(said);
        return;
    }

    if (verb == "muted") {
        // Every account, online or not, as unmute_all walks them: a mute is on
        // the account and outlives the session.
        const std::int64_t now = database_.nowMillis();
        std::vector<std::string> rows;
        for (const std::string& name : database_.usernames()) {
            const Account* account = std::as_const(database_).findUser(name);
            if (account == nullptr || !account->muted || account->muteExpired(now)) continue;
            rows.push_back(
                account->username +
                (account->mutedBy.empty() ? std::string() : " \xE2\x80\x94 by " + account->mutedBy) +
                (account->mutedAtMillis != 0 ? ", " + agoLabel(now - account->mutedAtMillis)
                                             : std::string()) +
                (account->mutedUntilMillis != 0
                     ? ", " + mute_time::label(account->mutedUntilMillis - now) + " left"
                     : std::string()));
        }
        if (rows.empty()) {
            out("Nobody is muted.");
            return;
        }
        // The newest last, where the eye lands, and few enough to read.
        constexpr std::size_t kShown = 40;
        out("Muted accounts (" + std::to_string(rows.size()) + "):");
        const std::size_t from = rows.size() > kShown ? rows.size() - kShown : 0;
        if (from > 0) out("  ... and " + std::to_string(from) + " more before these");
        for (std::size_t i = from; i < rows.size(); ++i)
            out("  " + rows[i]);
        return;
    }

    if (verb == "sac") {
        if (words.size() != 1) {
            out("Usage: /mod sac");
        } else if (effectiveAdmin(session)) {
            // An admin's is the console's own, and goes in the admin log as it does.
            runAdminCommand(session, connection, "sac_here");
        } else {
            out(laySacrificeHere(session));
        }
        return;
    }

    if (verb == "invis" || verb == "invisible") {
        if (words.size() != 1) {
            out("Usage: /mod invis - turns invisibility on, and off again");
            return;
        }
        if (!session.playing() || !world_.isAlive(session.entity) || world_.has<Dead>(session.entity)) {
            out("You have no living flower. Join the game first.");
            return;
        }
        session.modInvisible = !session.modInvisible;
        applyModInvisible(session);
        out(session.modInvisible
                ? "You are invisible. Players cannot see you; moderators and admins see you faded. "
                  "Your petals are off, you move twice as fast, and mobs pass through and ignore you. "
                  "Type /mod invis again to come back."
                : "You are visible again.");
        return;
    }

    if (verb == "terms") {
        runChatTermsCommand(session, connection, words, argumentOf(trimmed(command)));
        return;
    }

    out(kModCommands);
}

// Put the session's "/mod invis" onto its bodies.
// Time O(1), space O(1).
void GameServer::applyModInvisible(Session& session) {
    // Staff only: a moderator who lost the role while invisible comes back.
    if (session.modInvisible && !chatModerates(session)) session.modInvisible = false;
    for (const Entity body : {session.entity, session.splitOther}) {
        if (body == NULL_ENTITY || !world_.isAlive(body) || !world_.has<PlayerTag>(body)) continue;
        Afflictions* afflictions = world_.tryGet<Afflictions>(body);
        if (afflictions == nullptr) {
            if (!session.modInvisible) continue;
            afflictions = &world_.ensure<Afflictions>(body);
        }
        afflictions->modInvisible = session.modInvisible;
    }
}

// Run the chat terms command.
// Time O(items * bytes + T), space O(bytes + items + S) (amortized).
void GameServer::runChatTermsCommand(Session& session, net::Connection& connection,
                                     const std::vector<std::string>& words, const std::string& rest) {
    // Append the next result.
    // Callback time O(bytes + frames), space O(bytes).
    const auto out = [&](const std::string& text) { sendSystem(connection, escapedMarkup(text)); };
    const std::string sub = words.size() >= 2 ? lowerCase(words[1]) : std::string();
    const ChatTerms& terms = database_.chatTerms();
    // Get the listed.
    // Callback time O(names * bytes), space O(bytes).
    const auto listed = [](const std::vector<std::string>& names) {
        std::string line;
        for (const std::string& name : names)
            line += (line.empty() ? "" : ", ") + name;
        return line;
    };

    if (sub.empty()) {
        // What this server changed, which is what a moderator coming back to
        // the filter wants to know first; the whole list is one word away.
        const ChatTermEdits edits = database_.chatTermEdits();
        out("The chat filter blocks " +
            plural(static_cast<int>(terms.blocked.size()), "term", "terms") + " and allows " +
            plural(static_cast<int>(terms.allowed.size()), "word", "words") + " that hold one.");
        if (edits.empty()) {
            out("It runs the built-in lists: nothing has been changed here.");
        } else {
            std::vector<std::string> added;
            for (const ChatTerm& term : edits.blocked) {
                added.push_back(term.word + " (" + termFitName(term.fit) + ")");
            }
            if (!added.empty()) out("Blocked here: " + listed(added));
            if (!edits.unblocked.empty())
                out("Built-in terms switched off: " + listed(edits.unblocked));
            if (!edits.allowed.empty()) out("Allowed here: " + listed(edits.allowed));
            if (!edits.unallowed.empty()) {
                out("Built-in allowed words switched off: " + listed(edits.unallowed));
            }
        }
        out(kTermCommands);
        return;
    }

    if (sub == "list") {
        for (const TermFit fit : {TermFit::Anywhere, TermFit::Start, TermFit::Word}) {
            std::vector<std::string> names;
            for (const ChatTerm& term : terms.blocked) {
                if (term.fit == fit) names.push_back(term.word);
            }
            if (names.empty()) continue;
            std::string label = termFitLabel(fit);
            if (fit == TermFit::Word) label += " or its plural";
            out("Blocked " + label + " (" + std::to_string(names.size()) + "): " + listed(names));
        }
        std::vector<std::string> allowed;
        for (const ChatTerm& term : terms.allowed)
            allowed.push_back(term.word);
        out("Allowed (" + std::to_string(allowed.size()) +
            "): " + (allowed.empty() ? std::string("none") : listed(allowed)));
        return;
    }

    if (sub == "check") {
        const std::string line = argumentOf(rest);
        if (line.empty()) {
            out("Usage: /mod terms check <text>");
            return;
        }
        // The word check a chat line gets (screenChatLine), on the line as
        // typed here; a name gets more readings (blockedWordInName).
        const std::string word = blockedWordIn(line, terms);
        const std::string name = blockedWordInName(line, terms);
        if (!word.empty()) {
            out("Blocked in chat: it reads as \"" + word + "\".");
        } else if (!name.empty()) {
            out("Passes in chat, but is blocked as a name: it reads as \"" + name + "\".");
        } else {
            out("Passes: the filter finds no blocked term in it.");
        }
        return;
    }

    const bool blocking = sub == "block", unblocking = sub == "unblock";
    const bool allowing = sub == "allow", unallowing = sub == "unallow";
    if (!blocking && !unblocking && !allowing && !unallowing) {
        out(kTermCommands);
        return;
    }
    if (words.size() < 3 || words.size() > (blocking ? 4u : 3u)) {
        out(blocking ? "Usage: /mod terms block <word> [word|start|anywhere]  (default: a new "
                       "term is a whole word, or its plural)"
                     : "Usage: /mod terms " + sub + " <word>");
        return;
    }
    const std::string word = lowerCase(words[2]);
    std::string reason;
    if (!ChatTermEdits::validTerm(word, reason)) {
        out(reason);
        return;
    }
    TermFit fit = TermFit::Word;
    if (words.size() == 4 && !parseTermFit(words[3], fit)) {
        out("\"" + words[3] +
            "\" is not a fit. word = the whole word or its plural (ass, asses; "
            "not class), start = the start of a word (cunt, cunts; not Scunthorpe), anywhere = "
            "anywhere inside a word (fuck in motherfucking).");
        return;
    }
    ChatTermEdits edits = database_.chatTermEdits();
    std::string said;
    const bool changed = blocking     ? edits.block(word, words.size() == 4 ? &fit : nullptr, said)
                         : unblocking ? edits.unblock(word, said)
                         : allowing   ? edits.allow(word, said)
                                      : edits.unallow(word, said);
    if (changed) {
        database_.setChatTermEdits(edits);
        // The log is the record of who changed the filter: the reply reaches
        // the one who typed it.
        std::printf("[chat] %s (%s) edited the chat filter: %s\n", session.username.c_str(),
                    effectiveAdmin(session) ? adminTierLabel(adminTier(session)).c_str()
                                            : "chat moderator",
                    said.c_str());
    }
    out(said);
}

} // namespace flix
