#pragma once

#include <functional>
#include <string>
#include <vector>

#include "server/game_server.h"

namespace flix {

// One invocation. Handlers share the parsed arguments, permission checks and reply format.
class GameServer::AdminCommand {
  public:
    AdminCommand(GameServer&, Session&, net::Connection&, const std::string&);
    void run();

  private:
    GameServer& server;
    Session& session;
    net::Connection& connection;
    const std::string& command;
    const std::vector<std::string> words;
    const std::string verb;
    const std::string rest;

    void out(const std::string& text);
    void outEach(const std::vector<std::string>& lines);
    bool lacks(AdminPower power);
    void audit(const std::string& what);
    using Preview = std::function<std::string(const CommandAccounts&)>;
    bool targets(std::size_t from, const std::string& action, CommandAccounts&, const Preview&);

    // Events
    void arena();
    void startWaves();
    void stopWaves();
    void control();
    void release();
    void history();
    void createPoll();
    void announce();

    // Accounts
    void shards();
    void cluster();
    void save();
    void listPlayers();
    void listSockets();
    void deleteGuests();
    void wipeIp();
    void changeSignupBlock();
    void skinVotes();
    void clearSkinVotes();
    void listSignupBlocks();
    void listTodayLogins();

    // Population
    void setMaxEnemies();
    void setBotCount();
    void squads();
    void bots();
    void bossStatus();

    // Spawning
    void clearMobs();
    void spawn();
    void universal();
    void triggerSpawn();
    void spawnNpc();
    void clearNpcs();

    // Players
    void teleport();
    void teleportGroup();
    void corrupt();
    void phase();
    void invulnerability();
    void revive();
    void killOrKick();
    void setSkin();

    // Inventory
    void giveXp();
    void givePetals();
    void takePetals();

    // Permissions
    void temporaryAdmin();
    void adminBan();
    void changeAdminTier();
    void rename();
    void databaseEditor();
    void listAdmins();

    // Moderation
    void changeMute();
    void changeModerator();
    void listMods();
    void unmuteAll();
    void muteHistory();

    // Rewards
    void generateCode();
    void listCodes();
    void deleteCode();
    void notification();
    void clearNotifications();

    // Guilds
    void renameGuild();
    void guildList();
    void guildInfo();
    void guildForceJoin();

    // Maintenance
    void fixNpc();
    void restart();
    void backupDb();
    void update();
    void changeMaze();
    void sacrifice();
};

} // namespace flix
