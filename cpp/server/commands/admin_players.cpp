// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/commands/admin_command.h"

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/guilds.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/predicates.h"
#include "shared/game/player_flags.h"

namespace flix {
using namespace command;

namespace {
struct SkinName {
    const char* name;
    std::uint32_t bit;
};
constexpr std::array<SkinName, 1> kSkinNames = {{{"Glitch", PlayerRenderGlitch}}};

// Get the skin name list.
// Time O(bytes), space O(bytes).
std::string skinNameList(const char* separator) {
    std::string out;
    for (std::size_t i = 0; i < kSkinNames.size(); ++i) {
        if (i > 0) out += separator;
        out += kSkinNames[i].name;
    }
    return out;
}

} // namespace

// Teleport the selected player.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::teleport() {
    if (words.size() != 4) {
        out("Usage: teleport <username> <x> <y>");
        out("  Examples:");
        out("    teleport Username 5000 3000");
        out("    tp Username 1000 2000  (shorthand)");
        return;
    }
    double x = 0;
    double y = 0;
    if (!parseNumber(words[2], x) || !parseNumber(words[3], y)) {
        out("Invalid coordinates. Usage: teleport <username> <x> <y>");
        return;
    }
    CommandTarget target;
    if (!server.resolveCommandTarget(words[1], target)) {
        out("Player \"" + words[1] +
            "\" not found. Use list-players to see available "
            "players.");
        return;
    }
    // Judged against the realm the target is in, which is where it stays.
    const Realm realm = realmOf(server.world_, target.entity);
    if (!saneCoordinateIn(*server.terrain_, realm, x, y)) {
        out("Coordinates out of range: (" + words[2] + ", " + words[3] + "). " + target.name +
            "'s realm spans " + realmExtentText(*server.terrain_, realm) + ".");
        return;
    }
    server.teleportEntity(target.entity, {x, y});
    const Vec2 at = server.terrain_->settled({x, y}, realm);
    out("Teleported player " + target.name + " (" +
        std::to_string(target.session != nullptr
                           ? static_cast<std::uint64_t>(target.session->connection)
                           : static_cast<std::uint64_t>(target.entity)) +
        ") to (" + words[2] + ", " + words[3] + ")" +
        (at.x == x && at.y == y ? std::string()
                                : ", the same ground as (" + wholeNumber(at.x) + ", " +
                                      wholeNumber(at.y) + "), where they stand"));
}

// Teleport the selected group.
// Time O(n + T), space O(bytes + S).
void GameServer::AdminCommand::teleportGroup() {
    const bool botsOnly = verb == "teleport_bots" || verb == "tpbots";
    const std::string name = botsOnly ? "teleport_bots" : "teleport_all";
    if (words.size() != 3) {
        out("Usage: " + name + " <x> <y>");
        out(botsOnly ? "  Teleports every bot to (x, y); real players are untouched."
                     : "  Teleports every online player and bot to (x, y).");
        out(botsOnly ? "  Example: teleport_bots 1000 2000   (tpbots works too)"
                     : "  Example: teleport_all 1000 2000   (tpall works too)");
        return;
    }
    double x = 0;
    double y = 0;
    if (!parseNumber(words[1], x) || !parseNumber(words[2], y)) {
        out("Invalid coordinates. Usage: " + name + " <x> <y>");
        return;
    }
    if (!std::isfinite(x) || !std::isfinite(y)) {
        out("Invalid coordinates. Usage: " + name + " <x> <y>");
        return;
    }
    // Everyone is judged against their own realm: a flower in the arena
    // and one on a world map do not share a rectangle, so one point can
    // be inside for some and past the edge for others. Those it does not
    // fit are left where they are and counted, rather than the whole
    // command refused for one body that happens to be elsewhere.
    int movedBots = 0;
    int left = 0;
    for (const Bot& bot : server.bots_) {
        if (bot.entity == NULL_ENTITY || !server.world_.isAlive(bot.entity)) continue;
        if (!saneCoordinateIn(*server.terrain_, realmOf(server.world_, bot.entity), x, y)) {
            ++left;
            continue;
        }
        server.teleportEntity(bot.entity, {x, y});
        ++movedBots;
    }
    // Format the left text.
    // Callback time O(bytes), space O(bytes).
    const auto leftText = [&] {
        return left == 0 ? std::string()
                         : " (" + plural(left, "body", "bodies") + " left in place: (" + words[1] +
                               ", " + words[2] + ") is outside their realm)";
    };
    if (botsOnly) {
        if (movedBots == 0 && left > 0) {
            out("Coordinates out of range: (" + words[1] + ", " + words[2] +
                ") is outside every bot's realm.");
            return;
        }
        out("Teleported " + plural(movedBots, "bot", "bots") + " to (" + words[1] + ", " + words[2] +
            ")" + leftText());
        return;
    }
    int moved = 0;
    for (auto& entry : server.sessions_) {
        if (!entry.second.playing()) continue;
        if (!saneCoordinateIn(*server.terrain_, realmOf(server.world_, entry.second.entity), x, y)) {
            ++left;
            continue;
        }
        server.teleportEntity(entry.second.entity, {x, y});
        ++moved;
    }
    if (moved == 0 && movedBots == 0 && left > 0) {
        out("Coordinates out of range: (" + words[1] + ", " + words[2] +
            ") is outside every player's realm.");
        return;
    }
    out("Teleported " + plural(moved, "player", "players") + " and " +
        plural(movedBots, "bot", "bots") + " to (" + words[1] + ", " + words[2] + ")" + leftText());
}

// Corrupt the admin command.
// Time O(bytes + T), space O(bytes + S) (including out() and resolveCommandTarget()).
void GameServer::AdminCommand::corrupt() {
    if (words.size() < 2 || words.size() > 3) {
        out("Usage: corrupt <username> [on|off|toggle]  (default: toggle)");
        return;
    }
    const std::string mode = words.size() == 3 ? lowerCase(words[2]) : "toggle";
    if (mode != "on" && mode != "off" && mode != "toggle") {
        out("Unknown mode \"" + mode + "\". Use on, off or toggle.");
        return;
    }
    CommandTarget target;
    PlayerVisuals* visuals = nullptr;
    if (server.resolveCommandTarget(words[1], target)) {
        visuals = server.world_.tryGet<PlayerVisuals>(target.entity);
    }
    if (visuals == nullptr) {
        out("Player \"" + words[1] +
            "\" not found. Use list-players to see available "
            "players.");
        return;
    }
    // Setting the flag is the whole operation: combat resolves corruption
    // on the live flower every hit, and replication folds it into the face
    // flags, so a ring strung before this still turns hostile.
    visuals->corrupted = mode == "toggle" ? !visuals->corrupted : mode == "on";
    // The harmless opening belongs to the corruption, so it goes with it.
    if (!visuals->corrupted) visuals->corruptionHarmless = false;
    out((visuals->corrupted ? std::string("Corrupted ") : std::string("Cleansed ")) + target.name +
        " (" +
        std::to_string(target.session != nullptr
                           ? static_cast<std::uint64_t>(target.session->connection)
                           : static_cast<std::uint64_t>(target.entity)) +
        ")");
}

// Change the player's phase.
// Time O(bytes + T), space O(bytes + S) (including out() and setAdminPhase()).
void GameServer::AdminCommand::phase() {
    const std::string mode = words.size() == 2 ? lowerCase(words[1]) : "toggle";
    if (words.size() > 2 || (mode != "on" && mode != "off" && mode != "toggle")) {
        out("Usage: phase [on|off|toggle]");
        return;
    }
    const auto* input = session.playing() ? server.world_.tryGet<PlayerInput>(session.entity) : nullptr;
    if (!input || server.world_.has<Dead>(session.entity)) {
        out("Join the world with a living flower before using phase.");
        return;
    }
    const bool enabled = mode == "toggle" ? !input->adminPhase : mode == "on";
    server.setAdminPhase(session, enabled);
    out(enabled ? "Phase enabled: you can pass through walls. Use /admin phase to turn it off."
                : "Phase disabled: normal wall collision restored.");
}

// Toggle invulnerability.
// Time O(bytes + frames), space O(bytes).
void GameServer::AdminCommand::invulnerability() {
    if (words.size() > 2) {
        out("Usage: god [on|off|toggle]  (default: toggle)");
        return;
    }
    const std::string mode = words.size() == 2 ? lowerCase(words[1]) : "toggle";
    if (mode != "on" && mode != "off" && mode != "toggle") {
        out("Unknown mode \"" + mode + "\". Use on, off or toggle.");
        return;
    }
    Health* health = session.playing() && !server.world_.has<Dead>(session.entity)
                         ? server.world_.tryGet<Health>(session.entity)
                         : nullptr;
    if (health == nullptr) {
        out("You have no living flower to make invulnerable. Join the game first.");
        return;
    }
    // Respawn protection that never ends. Every hit in the game asks
    // canHit() first, so a deadline at infinity refuses all of them --
    // poison, sponge repayments and PvP included -- and replication shows
    // the same pale invulnerable health bar the respawn window does.
    //
    // It belongs to the BODY: a new flower (leaving to the title screen
    // and joining again) starts mortal, the way a temporary admin grant
    // ends on respawn.
    const bool on = mode == "toggle" ? !std::isinf(health->invulnerableUntilMillis) : mode == "on";
    const double until = on ? std::numeric_limits<double>::infinity() : 0.0;
    // Both halves of a split flower: protecting only the steered one would
    // leave the parked half to die and hand control back across it.
    for (const Entity body : {session.entity, session.splitOther}) {
        if (Health* bodyHealth = server.world_.tryGet<Health>(body)) {
            bodyHealth->invulnerableUntilMillis = until;
        }
    }
    out(on ? "You are now invulnerable. Use god off to undo it." : "You are no longer invulnerable.");
}

// Revive the selected player.
// Time O(sessions + bytes + T), space O(bytes + S).
void GameServer::AdminCommand::revive() {
    if (words.size() != 2) {
        out("Usage: revive <username|all>");
        return;
    }
    // Check whether the player has been revived.
    // Callback time O(n), space O(bytes).
    const auto revive = [&](Session& target) {
        if (!target.playing() || !server.world_.has<Dead>(target.entity)) return false;
        server.standUpWaveFlower(target, server.clockMillis_);
        const int slot = trialRealmIndex(target.trialRealm);
        if (slot >= 0) {
            TrialRun& trial = server.trials_[static_cast<std::size_t>(slot)];
            if (trial.owner == target.connection) {
                trial.deathCounted = false;
                trial.reviveAtMillis = 0.0;
            }
        }
        return true;
    };
    if (lowerCase(words[1]) == "all") {
        int revived = 0;
        for (auto& entry : server.sessions_) {
            if (revive(entry.second)) ++revived;
        }
        const std::string count = plural(revived, "player", "players");
        audit("revived " + count);
        out("Revived " + count + ".");
        return;
    }
    Session* target = server.sessionForUser(words[1]);
    if (target == nullptr || !target->playing()) {
        out("Player \"" + words[1] + "\" is not in the world.");
        return;
    }
    if (!revive(*target)) {
        out(target->username + "'s flower is not dead.");
        return;
    }
    audit("revived " + target->username);
    out("Revived " + target->username + ".");
}

// Kill or kick the selected player.
// Time O(sessions + bytes + T), space O(bytes + S).
void GameServer::AdminCommand::killOrKick() {
    const bool kicking = verb == "kick";
    if (words.size() != 2) {
        out(kicking ? "Usage: kick <username>  (sends them back to the title screen)"
                    : "Usage: kill <username|all>  (kills their flower; they respawn as usual)");
        return;
    }
    // Drop the bodies.
    // Callback time O(connections + bytes + frames), space O(bytes).
    const auto dropBodies = [&](const std::array<Entity, 2>& bodies, Session* player) {
        bool felled = false;
        for (const Entity body : bodies) {
            if (!isStanding(server.world_, body)) continue;
            if (Health* health = server.world_.tryGet<Health>(body)) health->current = 0;
            server.world_.add<Dead>(body);
            felled = true;
        }
        if (felled && player != nullptr) {
            if (net::Connection* peer = server.listener_.find(player->connection)) {
                server.sendNotice(*peer, net::NoticeSeverity::Bad, "An admin killed your flower.");
            }
        }
        return felled;
    };
    if (!kicking && lowerCase(words[1]) == "all") {
        int killed = 0;
        for (auto& entry : server.sessions_) {
            Session& player = entry.second;
            if (!player.playing()) continue;
            if (&player != &session && server.effectiveAdmin(player) &&
                ((!session.admin && player.admin) ||
                 server.adminTier(player) <= server.adminTier(session))) {
                continue;
            }
            if (dropBodies(server.bodiesOf(player), &player)) ++killed;
        }
        const std::string count = plural(killed, "player", "players");
        audit("killed " + count);
        out("Killed " + count + ".");
        return;
    }
    CommandTarget target;
    if (!server.resolveCommandTarget(words[1], target)) {
        out("Player \"" + words[1] +
            "\" not found. Use list-players to see available "
            "players.");
        return;
    }
    Session* victim = target.session;
    if (victim == nullptr && kicking) {
        out(target.name + " is a bot, and only a player can be kicked. Use kill instead.");
        return;
    }
    if (victim != nullptr && victim != &session && server.effectiveAdmin(*victim)) {
        if (!session.admin && victim->admin) {
            out(victim->username + " is a full admin and cannot be " +
                (kicking ? "kicked." : "killed."));
            return;
        }
        const int ownTier = server.adminTier(session);
        const int theirTier = server.adminTier(*victim);
        if (theirTier <= ownTier) {
            out("You can only " + verb + " admins of a lower tier than your own (" +
                adminTierLabel(ownTier) + "). " + victim->username + " is " +
                adminTierLabel(theirTier) + ".");
            return;
        }
    }
    // Resolved, but its body is on another server: the gateway sends
    // these to the target's server (gwServerForCommand), so this is only
    // a flower between servers.
    if (victim != nullptr && !victim->playing()) {
        out(victim->username + " is not in the world right now. Try again in a moment.");
        return;
    }

    if (kicking) {
        server.leaveWorld(*victim);
        if (net::Connection* peer = server.listener_.find(victim->connection)) {
            ByteWriter w;
            w.u8(static_cast<std::uint8_t>(net::ServerMessage::LeftWorld));
            peer->send(w);
            // The answer a LeaveGame gets, which the client expects next.
            server.sendProfile(*victim, *peer);
            server.sendNotice(*peer, net::NoticeSeverity::Warning,
                              "An admin sent you back to the title screen.");
        }
        audit("kicked " + victim->username + " to the title screen");
        out("Kicked " + victim->username + " to the title screen.");
        return;
    }

    // Both halves of a split flower, or the player would simply carry on
    // in the half left standing. Health straight to zero, past god mode
    // and respawn protection alike: that is what the command is for.
    const std::array<Entity, 2> bodies = victim != nullptr
                                             ? server.bodiesOf(*victim)
                                             : std::array<Entity, 2>{target.entity, NULL_ENTITY};
    if (!dropBodies(bodies, victim)) {
        out(target.name + "'s flower is already dead.");
        return;
    }
    audit("killed " + target.name);
    out("Killed " + target.name + ".");
}

// Set the skin.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::setSkin() {
    if (words.size() != 3) {
        out("Usage: set_skin <username> <" + skinNameList("|") + "|none|bitmask>");
        return;
    }
    // A skin name, "none", or a raw bitmask -- the three spellings the
    // reference accepts, resolved in the same order.
    int flags = -1;
    const std::string wanted = lowerCase(words[2]);
    if (wanted == "none") {
        flags = 0;
    } else {
        for (const SkinName& skin : kSkinNames) {
            if (wanted == lowerCase(skin.name)) flags = static_cast<int>(skin.bit);
        }
    }
    if (flags < 0 && (!parseInteger(words[2], flags) || flags < 0)) {
        out("Unknown skin \"" + words[2] + "\". Available: " + skinNameList(", ") +
            ", none, or a numeric bitmask.");
        return;
    }
    CommandTarget target;
    if (!server.resolveCommandTarget(words[1], target) || target.session == nullptr) {
        out("Player \"" + words[1] +
            "\" not found. Use list-players to see available "
            "players.");
        return;
    }
    if (PlayerVisuals* visuals = server.world_.tryGet<PlayerVisuals>(target.entity)) {
        visuals->renderFlags = static_cast<std::uint32_t>(flags);
    }
    // Persisted immediately: a skin is account content, and waiting for
    // the periodic save would lose it to a restart.
    server.database_.progress(target.session->userId).renderFlags = static_cast<std::uint32_t>(flags);
    server.database_.markDirty();
    out("Set " + target.name + "'s renderFlags to " + std::to_string(flags) +
        (flags == 0 ? " (default flower)" : ""));
}

} // namespace flix
