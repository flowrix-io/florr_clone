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
    // Initialize the admin command.
    // Time O(bytes^2), space O(bytes).
    AdminCommand(GameServer&, Session&, net::Connection&, const std::string&);
    // Dispatch the administrator command.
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

    // Send a reply to the administrator.
    // Time O(bytes + frames), space O(bytes).
    void out(const std::string& text);
    // Send the command output one line at a time.
    // Time O(lines + bytes + T), space O(bytes + S) (including out()).
    void outEach(const std::vector<std::string>& lines);
    // Check whether the caller lacks the required privileges.
    // Time O(bytes + frames), space O(bytes).
    bool lacks(AdminPower power);
    // Show the admin audit log.
    // Time O(bytes), space O(bytes) (expected).
    void audit(const std::string& what);
    using Preview = std::function<std::string(const CommandAccounts&)>;
    // Resolve the command's targets.
    // Time O(items * bytes + T), space O(bytes + S).
    bool targets(std::size_t from, const std::string& action, CommandAccounts&, const Preview&);

    // Events
    // Manage the arena.
    // Time O(T), space O(S) (including lacks() and runHostedArenaCommand()).
    void arena();
    // Start the waves.
    // Time O(bytes + T), space O(bytes + S) (including lacks() and runStartWavesCommand()).
    void startWaves();
    // Stop the waves.
    // Time O(T), space O(S) (including lacks() and runStopWavesCommand()).
    void stopWaves();
    // Take control of a target.
    // Time O(bytes + T), space O(bytes + S).
    void control();
    // Give up control of the target.
    // Time O(T), space O(S) (including releaseFlower() and out()).
    void release();
    // Show recent admin activity.
    // Time O(T), space O(S) (including out() and sendAdminHistory()).
    void history();
    // Create the poll.
    // Time O(log fields + T), space O(S) (including out() and sendAdminTools()).
    void createPoll();
    // Broadcast an announcement.
    // Time O(bytes + T), space O(bytes + S).
    void announce();

    // Accounts
    // Handle the shards command.
    // Time O(bytes + T), space O(bytes + S).
    void shards();
    // Manage the server cluster.
    // Time O(bytes + T), space O(bytes + S).
    void cluster();
    // Save the current game state.
    // Time O(bytes + T), space O(bytes + S).
    void save();
    // List the players.
    // Time O(n^2 + T), space O(n + S) (including out()).
    void listPlayers();
    // List the sockets.
    // Time O(sessions * bytes + T), space O(bytes + S) (including out()).
    void listSockets();
    // Delete the guests.
    // Time O(n^2 + T), space O(strings + bytes + S) (amortized).
    void deleteGuests();
    // Remove records for the selected IP address.
    // Time O(n^2 + T), space O(n + S) (expected, amortized).
    void wipeIp();
    // Change the sign-up restrictions.
    // Time O(n + T), space O(bytes + S).
    void changeSignupBlock();
    // Show the votes on a skin.
    // Time O(strings + T), space O(S).
    void skinVotes();
    // Clear the skin votes.
    // Time O(names * bytes + T), space O(bytes + S).
    void clearSkinVotes();
    // List the signup blocks.
    // Time O(blocks * bytes + T), space O(bytes + S).
    void listSignupBlocks();
    // List today's logins.
    // Time O(n^2 + T), space O(n + S) (amortized).
    void listTodayLogins();

    // Population
    // Set the enemy limit.
    // Time O(bytes + frames), space O(bytes).
    void setMaxEnemies();
    // Set the bot count.
    // Time O(bytes + frames), space O(bytes).
    void setBotCount();
    // List the active squads.
    // Time O(n^3 + T), space O(bytes + S).
    void squads();
    // Manage the server's bots.
    // Time O(bots + biomes * bytes + T), space O(bytes + S).
    void bots();
    // Report the current boss status.
    // Time O(n^2 + T), space O(bytes + sessions + S) (amortized).
    void bossStatus();

    // Spawning
    // Clear the mobs.
    // Time O(mobs + bytes + T), space O(bytes + S).
    void clearMobs();
    // Spawn the requested mob.
    // Time O(items * bytes + words * bytes + T), space O(bytes + words + S) (amortized).
    void spawn();
    // Manage Universal spawns.
    // Time O(bytes + T), space O(bytes + S).
    void universal();
    // Trigger the spawn.
    // Time O(words * bytes + T), space O(bytes + S).
    void triggerSpawn();
    // Spawn an NPC.
    // Time O(items * bytes + words * bytes + T), space O(bytes + S).
    void spawnNpc();
    // Clear the NPCs.
    // Time O(n^2), space O(bytes).
    void clearNpcs();

    // Players
    // Teleport the selected player.
    // Time O(bytes + T), space O(bytes + S).
    void teleport();
    // Teleport the selected group.
    // Time O(n + T), space O(bytes + S).
    void teleportGroup();
    // Corrupt the admin command.
    // Time O(bytes + T), space O(bytes + S) (including out() and resolveCommandTarget()).
    void corrupt();
    // Change the player's phase.
    // Time O(bytes + T), space O(bytes + S) (including out() and setAdminPhase()).
    void phase();
    // Toggle invulnerability.
    // Time O(bytes + frames), space O(bytes).
    void invulnerability();
    // Revive the selected player.
    // Time O(sessions + bytes + T), space O(bytes + S).
    void revive();
    // Kill or kick the selected player.
    // Time O(sessions + bytes + T), space O(bytes + S).
    void killOrKick();
    // Set the skin.
    // Time O(bytes + T), space O(bytes + S).
    void setSkin();

    // Inventory
    // Give the XP.
    // Time O(bytes + T), space O(bytes + S).
    void giveXp();
    // Replace overworld XP and possessions with the randomized level-289 kit.
    void alt();
    // Give the petals.
    // Time O(n^3 + T), space O(bytes + S).
    void givePetals();
    // Take the petals.
    // Time O(items * bytes + T), space O(bytes + S).
    void takePetals();

    // Permissions
    // Grant temporary admin access.
    // Time O(bytes + T), space O(bytes + S) (expected).
    void temporaryAdmin();
    // Apply an administrative ban.
    // Time O(bytes + T), space O(bytes + S).
    void adminBan();
    // Change a player's admin tier.
    // Time O(bytes + T), space O(bytes + S).
    void changeAdminTier();
    // Rename the selected player.
    // Time O(sessions * bytes + T), space O(bytes + S).
    void rename();
    // Open the database editor.
    // Time O(bytes + frames), space O(bytes).
    void databaseEditor();
    // List the admins.
    // Time O(items * bytes + strings * bytes + T), space O(bytes + strings + S) (amortized).
    void listAdmins();

    // Moderation
    // Mute or unmute a player.
    // Time O(names + bytes + T), space O(bytes + names + S) (amortized).
    void changeMute();
    // Ban or unban a player.
    // Time O(names * sessions * bytes + T), space O(bytes + names + S) (amortized).
    void changeBan();
    // List the banned accounts.
    // Time O(names * bytes + rows * bytes), space O(names + bytes) (amortized).
    void listBans();
    // Update moderator access.
    // Time O(n^3 + T), space O(bytes + ids + S) (amortized).
    void changeModerator();
    // List the moderators.
    // Time O(strings * bytes + rows * bytes + T), space O(strings + bytes + S) (amortized).
    void listMods();
    // Remove all active mutes.
    // Time O(strings + bytes + T), space O(bytes + S).
    void unmuteAll();
    // Show the player's mute history.
    // Time O(n^3 + T), space O(n^2 + S) (amortized).
    void muteHistory();

    // Rewards
    // Generate the code.
    // Time O(bytes + log fields + T), space O(bytes + S).
    void generateCode();
    // List the codes.
    // Time O(n^2 + T), space O(bytes + S).
    void listCodes();
    // Delete the code.
    // Time O(n^2), space O(bytes).
    void deleteCode();
    // Send a notification.
    // Time O(bytes + T), space O(bytes + S).
    void notification();
    // Clear the notifications.
    // Time O(n), space O(bytes).
    void clearNotifications();

    // Guilds
    // Rename the guild.
    // Time O(n^2 + T), space O(bytes + nodes + S).
    void renameGuild();
    // List the guilds.
    // Time O(n^2 + T), space O(bytes + S).
    void guildList();
    // Show details about a guild.
    // Time O(log fields + members * bytes + T), space O(bytes + S).
    void guildInfo();
    // Add a player to a guild.
    // Time O(n^2 + T), space O(bytes + nodes + S).
    void guildForceJoin();

    // Maintenance
    // Repair an NPC.
    // Time O(bytes + T), space O(bytes + S).
    void fixNpc();
    // Schedule a server restart.
    // Time O(n^3 + T), space O(bytes + strings * maps + S) (amortized).
    void restart();
    // Back up the database.
    // Time O(items * bytes + T), space O(bytes + S).
    void backupDb();
    // Start a server update.
    // Time O(bytes + T), space O(bytes + S).
    void update();
    // Change the maze.
    // Time O(T), space O(S) (including out() and adminChangeMaze()).
    void changeMaze();
    // Handle the sacrifice command.
    // Time O(T), space O(S) (including lacks() and out()).
    void sacrifice();
    // Handle the sacrifice here command.
    // Time O(T), space O(S) (including laySacrificeHere() and out()).
    void sacrificeHere();
};

} // namespace flix
