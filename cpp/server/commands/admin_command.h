#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <functional>
#include <string>
#include <vector>

#include "server/game_server.h"

namespace flix {

// One invocation. Handlers share the parsed arguments, permission checks and reply format.
class GameServer::AdminCommand {
  public:
    // Time O(bytes^2), space O(bytes).
    AdminCommand(GameServer&, Session&, net::Connection&, const std::string&);
    // Time O(commandBytes + T), space O(commandBytes + S) (including the selected handler).
    void run();

  private:
    GameServer& server;
    Session& session;
    net::Connection& connection;
    const std::string& command;
    const std::vector<std::string> words;
    const std::string verb;
    const std::string rest;

    // Time O(bytes + frames), space O(bytes).
    void out(const std::string& text);
    // Time O(lines + bytes + T), space O(bytes + S) (including out()).
    void outEach(const std::vector<std::string>& lines);
    // Time O(bytes + frames), space O(bytes).
    bool lacks(AdminPower power);
    // Time O(bytes), space O(bytes) (expected).
    void audit(const std::string& what);
    using Preview = std::function<std::string(const CommandAccounts&)>;
    // Time O(items * bytes + T), space O(bytes + S).
    bool targets(std::size_t from, const std::string& action, CommandAccounts&, const Preview&);

    // Events
    // Time O(T), space O(S) (including lacks() and runHostedArenaCommand()).
    void arena();
    // Time O(bytes + T), space O(bytes + S) (including lacks() and runStartWavesCommand()).
    void startWaves();
    // Time O(T), space O(S) (including lacks() and runStopWavesCommand()).
    void stopWaves();
    // Time O(bytes + T), space O(bytes + S).
    void control();
    // Time O(T), space O(S) (including releaseFlower() and out()).
    void release();
    // Time O(T), space O(S) (including out() and sendAdminHistory()).
    void history();
    // Time O(log fields + T), space O(S) (including out() and sendAdminTools()).
    void createPoll();
    // Time O(bytes + T), space O(bytes + S).
    void announce();

    // Accounts
    // Time O(bytes + T), space O(bytes + S).
    void shards();
    // Time O(bytes + T), space O(bytes + S).
    void cluster();
    // Time O(bytes + T), space O(bytes + S).
    void save();
    // Time O(n^2 + T), space O(n + S) (including out()).
    void listPlayers();
    // Time O(sessions * bytes + T), space O(bytes + S) (including out()).
    void listSockets();
    // Time O(n^2 + T), space O(strings + bytes + S) (amortized).
    void deleteGuests();
    // Time O(n^2 + T), space O(n + S) (expected, amortized).
    void wipeIp();
    // Time O(n + T), space O(bytes + S).
    void changeSignupBlock();
    // Time O(strings + T), space O(S).
    void skinVotes();
    // Time O(names * bytes + T), space O(bytes + S).
    void clearSkinVotes();
    // Time O(blocks * bytes + T), space O(bytes + S).
    void listSignupBlocks();
    // Time O(n^2 + T), space O(n + S) (amortized).
    void listTodayLogins();

    // Population
    // Time O(bytes + frames), space O(bytes).
    void setMaxEnemies();
    // Time O(bytes + frames), space O(bytes).
    void setBotCount();
    // Time O(n^3 + T), space O(bytes + S).
    void squads();
    // Time O(bots + biomes * bytes + T), space O(bytes + S).
    void bots();
    // Time O(n^2 + T), space O(bytes + sessions + S) (amortized).
    void bossStatus();

    // Spawning
    // Time O(mobs + bytes + T), space O(bytes + S).
    void clearMobs();
    // Time O(items * bytes + words * bytes + T), space O(bytes + words + S) (amortized).
    void spawn();
    // Time O(bytes + T), space O(bytes + S).
    void universal();
    // Time O(words * bytes + T), space O(bytes + S).
    void triggerSpawn();
    // Time O(items * bytes + words * bytes + T), space O(bytes + S).
    void spawnNpc();
    // Time O(n^2), space O(bytes).
    void clearNpcs();

    // Players
    // Time O(bytes + T), space O(bytes + S).
    void teleport();
    // Time O(n + T), space O(bytes + S).
    void teleportGroup();
    // Time O(bytes + T), space O(bytes + S) (including out() and resolveCommandTarget()).
    void corrupt();
    // Time O(bytes + T), space O(bytes + S) (including out() and setAdminPhase()).
    void phase();
    // Time O(bytes + frames), space O(bytes).
    void invulnerability();
    // Time O(sessions + bytes + T), space O(bytes + S).
    void revive();
    // Time O(sessions + bytes + T), space O(bytes + S).
    void killOrKick();
    // Time O(bytes + T), space O(bytes + S).
    void setSkin();

    // Inventory
    // Time O(bytes + T), space O(bytes + S).
    void giveXp();
    // Time O(n^3 + T), space O(bytes + S).
    void givePetals();
    // Time O(items * bytes + T), space O(bytes + S).
    void takePetals();

    // Permissions
    // Time O(bytes + T), space O(bytes + S) (expected).
    void temporaryAdmin();
    // Time O(bytes + T), space O(bytes + S).
    void adminBan();
    // Time O(bytes + T), space O(bytes + S).
    void changeAdminTier();
    // Time O(sessions * bytes + T), space O(bytes + S).
    void rename();
    // Time O(bytes + frames), space O(bytes).
    void databaseEditor();
    // Time O(items * bytes + strings * bytes + T), space O(bytes + strings + S) (amortized).
    void listAdmins();

    // Moderation
    // Time O(names + bytes + T), space O(bytes + names + S) (amortized).
    void changeMute();
    // Time O(n^3 + T), space O(bytes + ids + S) (amortized).
    void changeModerator();
    // Time O(strings * bytes + rows * bytes + T), space O(strings + bytes + S) (amortized).
    void listMods();
    // Time O(strings + bytes + T), space O(bytes + S).
    void unmuteAll();
    // Time O(n^3 + T), space O(n^2 + S) (amortized).
    void muteHistory();

    // Rewards
    // Time O(bytes + log fields + T), space O(bytes + S).
    void generateCode();
    // Time O(n^2 + T), space O(bytes + S).
    void listCodes();
    // Time O(n^2), space O(bytes).
    void deleteCode();
    // Time O(bytes + T), space O(bytes + S).
    void notification();
    // Time O(n), space O(bytes).
    void clearNotifications();

    // Guilds
    // Time O(n^2 + T), space O(bytes + nodes + S).
    void renameGuild();
    // Time O(n^2 + T), space O(bytes + S).
    void guildList();
    // Time O(log fields + members * bytes + T), space O(bytes + S).
    void guildInfo();
    // Time O(n^2 + T), space O(bytes + nodes + S).
    void guildForceJoin();

    // Maintenance
    // Time O(bytes + T), space O(bytes + S).
    void fixNpc();
    // Time O(n^3 + T), space O(bytes + strings * maps + S) (amortized).
    void restart();
    // Time O(items * bytes + T), space O(bytes + S).
    void backupDb();
    // Time O(bytes + T), space O(bytes + S).
    void update();
    // Time O(T), space O(S) (including out() and adminChangeMaze()).
    void changeMaze();
    // Time O(T), space O(S) (including lacks() and out()).
    void sacrifice();
};

} // namespace flix
