// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/commands/admin_command.h"

#include <string_view>
#include <unordered_map>

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"

namespace flix {
using namespace command;

// Run an administrator command.
// Time O(commandBytes + T), space O(commandBytes + S) (including the selected handler).
void GameServer::runAdminCommand(Session& session, net::Connection& connection,
                                 const std::string& command) {
    AdminCommand(*this, session, connection, command).run();
}

// Initialize the admin command.
// Time O(bytes^2), space O(bytes).
GameServer::AdminCommand::AdminCommand(GameServer& game, Session& sender, net::Connection& peer,
                                       const std::string& input)
    : server(game), session(sender), connection(peer), command(input), words(splitWords(input)),
      verb(words.empty() ? "" : lowerCase(words.front())), rest(argumentOf(trimmed(input))) {
}

// Dispatch the administrator command.
// Time O(commandBytes + T), space O(commandBytes + S) (including the selected handler).
void GameServer::AdminCommand::run() {
    if (words.empty()) return;

    // Never echo database keys. Reading history must not add entries to that history.
    out("[ADMIN] " + session.username + " executed: " + adminCommandForLog(command));
    if (verb != "history") server.recordAdminCommand(session, command);

    using Handler = void (AdminCommand::*)();
    static const std::unordered_map<std::string_view, Handler> routes = {
        {"arena", &AdminCommand::arena},
        {"start_waves", &AdminCommand::startWaves},
        {"stop_waves", &AdminCommand::stopWaves},
        {"control", &AdminCommand::control},
        {"release", &AdminCommand::release},
        {"history", &AdminCommand::history},
        {"createpoll", &AdminCommand::createPoll},
        {"announce", &AdminCommand::announce},

        {"shards", &AdminCommand::shards},
        {"cluster", &AdminCommand::cluster},
        {"save", &AdminCommand::save},
        {"list-players", &AdminCommand::listPlayers},
        {"list-sockets", &AdminCommand::listSockets},
        {"delete_guests", &AdminCommand::deleteGuests},
        {"wipe_ip", &AdminCommand::wipeIp},
        {"block_guests", &AdminCommand::changeSignupBlock},
        {"unblock_guests", &AdminCommand::changeSignupBlock},
        {"block_signups", &AdminCommand::changeSignupBlock},
        {"unblock_signups", &AdminCommand::changeSignupBlock},
        {"skin_votes", &AdminCommand::skinVotes},
        {"clear_skin_votes", &AdminCommand::clearSkinVotes},
        {"list_guest_blocks", &AdminCommand::listSignupBlocks},
        {"list_signup_blocks", &AdminCommand::listSignupBlocks},
        {"list_today_logins", &AdminCommand::listTodayLogins},
        {"list_active", &AdminCommand::listTodayLogins},

        {"set_max_enemies", &AdminCommand::setMaxEnemies},
        {"set_bot_count", &AdminCommand::setBotCount},
        {"squads", &AdminCommand::squads},
        {"bots", &AdminCommand::bots},
        {"apex", &AdminCommand::bossStatus},
        {"trials", &AdminCommand::bossStatus},

        {"killall", &AdminCommand::clearMobs},
        {"kill_all", &AdminCommand::clearMobs},
        {"clear_mobs", &AdminCommand::clearMobs},
        {"spawn", &AdminCommand::spawn},
        {"universal", &AdminCommand::universal},
        {"triggerspawn", &AdminCommand::triggerSpawn},
        {"trigger_spawn", &AdminCommand::triggerSpawn},
        {"trigger-spawn", &AdminCommand::triggerSpawn},
        {"spawn_npc", &AdminCommand::spawnNpc},
        {"clear_npcs", &AdminCommand::clearNpcs},

        {"teleport", &AdminCommand::teleport},
        {"tp", &AdminCommand::teleport},
        {"teleport_all", &AdminCommand::teleportGroup},
        {"tpall", &AdminCommand::teleportGroup},
        {"teleport_bots", &AdminCommand::teleportGroup},
        {"tpbots", &AdminCommand::teleportGroup},
        {"corrupt", &AdminCommand::corrupt},
        {"phase", &AdminCommand::phase},
        {"god", &AdminCommand::invulnerability},
        {"invulnerable", &AdminCommand::invulnerability},
        {"revive", &AdminCommand::revive},
        {"kill", &AdminCommand::killOrKick},
        {"kick", &AdminCommand::killOrKick},
        {"set_skin", &AdminCommand::setSkin},

        {"give_xp", &AdminCommand::giveXp},
        {"givexp", &AdminCommand::giveXp},
        {"alt", &AdminCommand::alt},
        {"give", &AdminCommand::givePetals},
        {"take", &AdminCommand::takePetals},

        {"grant_admin", &AdminCommand::temporaryAdmin},
        {"revoke_admin", &AdminCommand::temporaryAdmin},
        {"ban_admin", &AdminCommand::adminBan},
        {"unban_admin", &AdminCommand::adminBan},
        {"promote_admin", &AdminCommand::changeAdminTier},
        {"demote_admin", &AdminCommand::changeAdminTier},
        {"rename", &AdminCommand::rename},
        {"change_username", &AdminCommand::rename},
        {"set_username", &AdminCommand::rename},
        {"db", &AdminCommand::databaseEditor},
        {"database", &AdminCommand::databaseEditor},
        {"db_editor", &AdminCommand::databaseEditor},
        {"list_admins", &AdminCommand::listAdmins},

        {"mute", &AdminCommand::changeMute},
        {"unmute", &AdminCommand::changeMute},
        {"ban", &AdminCommand::changeBan},
        {"unban", &AdminCommand::changeBan},
        {"list_bans", &AdminCommand::listBans},
        {"grant_mod", &AdminCommand::changeModerator},
        {"revoke_mod", &AdminCommand::changeModerator},
        {"list_mods", &AdminCommand::listMods},
        {"unmute_all", &AdminCommand::unmuteAll},
        {"mute_history", &AdminCommand::muteHistory},
        {"mutelog", &AdminCommand::muteHistory},

        {"generate_code", &AdminCommand::generateCode},
        {"gen_code", &AdminCommand::generateCode},
        {"list_codes", &AdminCommand::listCodes},
        {"delete_code", &AdminCommand::deleteCode},
        {"notification", &AdminCommand::notification},
        {"notify", &AdminCommand::notification},
        {"clear_notifications", &AdminCommand::clearNotifications},
        {"clear_notifs", &AdminCommand::clearNotifications},

        {"guild", &AdminCommand::renameGuild},
        {"guild_list", &AdminCommand::guildList},
        {"list_guilds", &AdminCommand::guildList},
        {"guild_info", &AdminCommand::guildInfo},
        {"guild_force_join", &AdminCommand::guildForceJoin},
        {"guild_force", &AdminCommand::guildForceJoin},

        {"fixnpc", &AdminCommand::fixNpc},
        {"restart", &AdminCommand::restart},
        {"backup_db", &AdminCommand::backupDb},
        {"db_backup", &AdminCommand::backupDb},
        {"update", &AdminCommand::update},
        {"change-maze", &AdminCommand::changeMaze},
        {"change_maze", &AdminCommand::changeMaze},
        {"sacrifice", &AdminCommand::sacrifice},
        {"spawn_sacrifice", &AdminCommand::sacrifice},
        {"spawn-sacrifice", &AdminCommand::sacrifice},
        {"sac_here", &AdminCommand::sacrificeHere},
    };

    const auto route = routes.find(verb);
    if (route != routes.end()) (this->*route->second)();
}

// Send a reply to the administrator.
// Time O(bytes + frames), space O(bytes).
void GameServer::AdminCommand::out(const std::string& text) {
    // Command arguments often contain angle brackets. Display them literally.
    server.sendSystem(connection, escapedMarkup(text));
}

// Check whether the caller lacks the required privileges.
// Time O(bytes + frames), space O(bytes).
bool GameServer::AdminCommand::lacks(AdminPower power) {
    if (server.adminMay(session, power)) return false;
    out(adminTierRefusal(server.adminTier(session), power));
    return true;
}

// Show the admin audit log.
// Time O(bytes), space O(bytes) (expected).
void GameServer::AdminCommand::audit(const std::string& what) {
    std::string standing = "tier " + std::to_string(server.adminTier(session));
    if (!session.admin) {
        const auto grant = server.tempAdmins_.find(session.connection);
        if (grant != server.tempAdmins_.end()) standing += ", lent by " + grant->second.grantedBy;
    }
    std::printf("[admin] %s (%s) %s\n", session.username.c_str(), standing.c_str(), what.c_str());
}

// For bulk edits, show who will be affected and wait for --confirm.
// Resolve the command's targets.
// Time O(items * bytes + T), space O(bytes + S).
bool GameServer::AdminCommand::targets(std::size_t from, const std::string& action,
                                       CommandAccounts& found, const Preview& detail) {
    std::string error;
    if (!server.commandAccounts(words, from, found, error)) {
        out(error);
        return false;
    }
    if (found.search.empty() || found.confirmed) return true;
    constexpr std::size_t kShown = 20;
    const std::size_t count = found.names.size();
    std::string who;
    for (std::size_t i = 0; i < count && i < kShown; ++i) {
        who += (i == 0 ? "" : ", ") + found.names[i];
    }
    if (count > kShown) who += ", and " + std::to_string(count - kShown) + " more";
    out("\"" + found.search + "\" finds " + plural(static_cast<int>(count), "account", "accounts") +
        ": " + who + ".");
    if (detail) {
        if (const std::string line = detail(found); !line.empty()) out(line);
    }
    out("Nothing was changed. To " + action +
        (count == 1 ? "" : " (all " + std::to_string(count) + ")") + ", send: /admin " + words[0] +
        " " + found.search + " --confirm");
    return false;
}

// Send the command output one line at a time.
// Time O(lines + bytes + T), space O(bytes + S) (including out()).
void GameServer::AdminCommand::outEach(const std::vector<std::string>& lines) {
    constexpr std::size_t kShown = 10;
    for (std::size_t i = 0; i < lines.size() && i < kShown; ++i)
        out(lines[i]);
    if (lines.size() > kShown) {
        out("... and " + std::to_string(lines.size() - kShown) + " more.");
    }
}

} // namespace flix
