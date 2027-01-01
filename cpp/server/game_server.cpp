// GameServer's core: start-up, the fixed-rate tick and the order the systems
// run in, the reaper, replication and the tick's own timing.
//
// The class is split across these files by area:
//   game_server.cpp      this file
//   connections.cpp      sessions, the handshake, and the switch that bills
//                        each client message and hands it to its handler
//   accounts.cpp         register, guest, login, resume, password, username,
//                        logout, the one-session rule
//   profile.cpp          the Profile, its deltas and the ProfileCheck digest
//   players.cpp          join, leave, input, respawn; building, saving and
//                        removing a flower's body
//   realms.cpp           realm changes, biomes, spawn doors, the arena run,
//                        the maze
//   chat.cpp             Global and Local chat, screening, the backlog
//   chat_commands.cpp    slash commands, with handlers and help in commands/
//   loadout.cpp          equipping, swapping and saved presets
//   crafting.cpp         crafting, and the oracle, trader, assembler and titan
//   rewards.cpp          banking pickups and kills; boss and rare-find lines
//   talents.cpp          buying and resetting talents
//   shop.cpp             the star shop and star codes
//   skins.cpp            the custom skin catalogue, votes and favourites
//   leaderboard.cpp      the leaderboard
//   notifications.cpp    the global notification feed
//   guild_service.cpp    guilds, their rosters, squads raised from a guild
//   squad_service.cpp    squads in the world: bodies, names, biomes
//   restart.cpp          scheduled restarts and the self-update
//   admin_cursor.cpp     the admin Cursor: phase, grab, drag, kill, teleport
//   admin_dashboard.cpp, admin_db.cpp, admin_tools.cpp, admin_arena.cpp,
//   polls.cpp, market.cpp
//                        the admin panels, hosted events, polls, the market
//   bot_ai.cpp           the bots
//   splitter.cpp, sacrifice.cpp, waves.cpp
//                        the splitter, the sacrifice petal, waves mode
//   cluster/             sharding: the gateway, the servers it deals biomes to,
//                        and the link between them
//   inventory.cpp        the bag and the worn ring as the database keeps them
// and game_server_internal.h holds the helpers more than one of them uses.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/ecs/components/universal.h"
#include "shared/game/afk_check.h"
#include "shared/ecs/components/replication.h"
#include "server/text.h"
#include <cctype>
#include "server/game_server.h"
#include "server/universal_dash.h"
#include "shared/game/universal_phase.h"
#include "shared/game/universal_laser.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "shared/core/process_stats.h"
#include "server/admin_db_key.h"
#include "server/cluster/gateway.h"
#include "server/cluster/linking.h"
#include "server/cluster/shard.h"
#include "server/collection_ranks.h"
#include "server/systems/combat.h"
#include "server/systems/dungeons.h"
#include "server/systems/loot.h"
#include "server/systems/mob_ai.h"
#include "server/systems/mode_spawning.h"
#include "server/systems/movement.h"
#include "server/systems/npcs.h"
#include "server/systems/petals.h"
#include "server/systems/spawning.h"
#include "server/game_server_internal.h"
#include "shared/game/config.h"
#include "shared/game/content_report.h"

namespace flix {

namespace {

/// How often account progress is written back from the live entity.
constexpr double kPersistIntervalMillis = 30000.0;
/// How soon after a failed or journal-forced save the next one is tried.
constexpr double kUrgentSaveRetryMillis = 2000.0;
/// Also let a running save or initial copy use gaps between ticks. Give the
/// network time between slices and keep the last part of each frame clear.
constexpr double kSaveSliceMillis = 2.0;
constexpr double kStorageRestMillis = 5.0;
constexpr double kStorageGuardMillis = 8.0;

/// Ceiling on one simulation step, as a multiple of the nominal one. A long
/// stall must not be paid back as a single giant integration step that walks
/// every flower through a wall.
constexpr double kMaxDeltaSeconds = net::kTickSeconds * 3.0;

/// Low-pass factor on the step, ~a ten-tick time constant.
constexpr double kDeltaSmoothing = 0.1;

/// A tick this long gets its phase split logged. Three nominal ticks: a
/// healthy tick is a few milliseconds, and one this long is a visible hitch.
constexpr double kSlowTickLogMillis = net::kTickMillis * 3.0;

/// The rest every tick is followed by before the next may start, however late
/// that one is: at least kMinTickRestMillis, and a third of what the tick
/// itself took. An on-time tick never notices -- the next is due a whole
/// kTickMillis after this one began -- but a world too heavy to tick in
/// kTickMillis used to tick back to back, one core at 100% for as long as it
/// stayed that heavy, starving everything else on a one-vCPU host (the
/// shell, the proxy, pm2, the save). With the rest a tick has the core three
/// quarters of the time at most; the game runs slower instead, which it
/// already does once a tick overruns.
constexpr double kMinTickRestMillis = 2.0;
constexpr double kTickRestShare = 1.0 / 3.0;
/// The most a connection may still be holding -- queued here plus what the
/// socket has not taken -- and be sent another snapshot. A couple of busy
/// snapshots: past it the player is already behind, and more only queue.
constexpr std::size_t kSnapshotBacklogBytes = 48u * 1024u;
/// The most pickup cues kept for one backed-up client (heldPickupCues_). Far
/// more than any burst of loot. It is only a bound on a connection that never
/// catches up, and the hard backlog cap ends one of those first.
constexpr std::size_t kMaxHeldPickupCues = 4096;

/// "Legendary Soldier Ant": the killer's tier and its display name.
///
/// The name, not the config id: the browser client built this from the id, so
/// `baby_ant` read "Common Baby_ant", but ids are for commands and internals
/// and never shown to a player. A player killer reads "Common Player", as it
/// did there. An empty string means
/// the killer is unknown, which is what leaves the client on its own fallback
/// wording.
/// Format the killer label.
/// Time O(bytes), space O(bytes).
std::string killerLabel(const World& world, Entity killer) {
    if (killer == NULL_ENTITY || !world.isAlive(killer)) return {};
    if (world.has<PlayerTag>(killer)) return "Common Player";
    const MobType* type = world.tryGet<MobType>(killer);
    if (type == nullptr) return {};
    const std::string& name = content().mob(type->configIndex).name;
    if (name.empty()) return {};
    return std::string(rarityLabel(type->rarity)) + " " + name;
}

/// Refills the broadphase with every body as it stands now.
///
/// Every body but the projectiles, which combat files in a broadphase of its
/// own (CombatSystem::fileShots): nothing else that asks this grid wants a
/// shot, and a flower on a full loadout of gas would otherwise put a thousand
/// of them into every aggro scan and pickup query around it.
///
/// Nor an intangible mob: what nothing may touch is simply not in the grid
/// anything touches through, so no contact, petal, aura, strike, pet or bot
/// ever finds it to ask. Nor an UNSEEN mob (observers.h), for the same
/// reason: nobody sees it, so nothing collides with it this tick.
/// Index bodies for collision queries.
/// Time O(entities + cellRefs + T), space O(cellRefs + entities) (including visibility checks).
void fileBodies(World& world, SpatialGrid& grid, const std::vector<ViewBox>& views) {
    grid.clear();
    Query<Transform, Body> bodies{world};
    bodies.without<ProjectileTag, Intangible>();
    // Add the body to the spatial grid.
    // Callback time O(views + cells + newSlots), space O(S) (including mobSimulated() and insert()).
    bodies.each([&](Entity e, Transform& transform, Body& body) {
        if (world.has<MobTag>(e) &&
            !mobSimulated(world, e, transform.position, body.radius, transform.realm, views)) {
            return;
        }
        grid.insert(e, transform.realm, transform.position, body.radius);
    });
}

} // namespace

// Read the clock in milliseconds.
// Time O(1), space O(1).
double monotonicMillis() {
    using clock = std::chrono::steady_clock;
    static const clock::time_point start = clock::now();
    return std::chrono::duration<double, std::milli>(clock::now() - start).count();
}

// Update the rest after pass.
// Time O(1), space O(1).
void restAfterPass(double passStartedMillis) {
#ifdef __EMSCRIPTEN__
    (void)passStartedMillis;
#else
    const double left = kMinPassMillis - (monotonicMillis() - passStartedMillis);
    if (left > 0) std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(left));
#endif
}

// Initialize the game server.
// Time O(realms + rows), space O(rows) (initial grid sizing).
GameServer::GameServer() = default;

// Release the server's resources.
// Time O(ownedItems + T), space O(S) (including shutdown).
GameServer::~GameServer() = default;

std::uint16_t GameServer::webhookMask() const {
    if (shard_) return shard_->welcomed ? shard_->webhookMask : 0;
    return config_.webhookMask ? config_.webhookMask() : 0;
}

void GameServer::publishWebhook(const std::string& type, const std::string& data) {
    if (shard_) {
        // As with a rare craft announcement, send the inventory change first.
        if (type == "craft.result") shSendRows();
        ByteWriter w;
        w.u8(static_cast<std::uint8_t>(cluster::ToGateway::Webhook));
        w.str(type);
        w.blob(data);
        shSend(w);
    } else if (config_.publishWebhook && (type != "craft.result" || database_.flushJournal())) {
        config_.publishWebhook(type, data);
    }
}

// Get the admin database key.
// Time O(bytes), space O(bytes).
std::string GameServer::adminDbKey() const {
    if (!config_.fixedAdminDbKey.empty()) return config_.fixedAdminDbKey;
    std::string key;
    std::string error;
    return admin_db::readKeyFile(adminDbKeyPath_, key, error) ? key : std::string();
}

// Start the game server.
// Time O(contentBytes + T), space O(contentBytes + S) (including map and database setup).
bool GameServer::start(const ServerConfig& config, std::string& errorOut) {
    config_ = config;
    // The configured bot population, if the caller named one. Same field
    // `/admin set_bot_count` writes, so the two cannot disagree.
    botCountOverride_ = config.botCount;

    if (!loadContent(config.dataDir, errorOut)) return false;
    for (const std::string& warning : content().warnings()) {
        contentWarning("[content] %s\n", warning.c_str());
    }

    // A database that exists but will not parse is fatal at startup. Coming up
    // with an empty one would serve every returning player a blank account and,
    // worse, save that over the file they still had.
    // A server of a sharded game has no database to load: its rows are lent.
    const bool shard = config.role == ServerConfig::Role::Shard;
    if (shard)
        database_.openReplica();
    else if (!database_.load(config.databasePath, errorOut))
        return false;
    if (database_.journalLinesReplayed() > 0) {
        std::printf("[db] journal: replayed %d change batch(es) written after the last save\n",
                    database_.journalLinesReplayed());
    }
    if (!database_.journalNote().empty()) {
        std::fprintf(stderr, "[db] %s\n", database_.journalNote().c_str());
    }
    std::fflush(stdout);
    // The journal is written before ANY byte leaves for a client, so nothing a
    // player has been shown -- a drop, a craft, a level, a new account -- can
    // be lost to this process dying, however it dies. See Database's journal.
    // Prepare pending changes before saving.
    // Callback time O(T), space O(S) (including gwPassEdits() and flushJournal()).
    listener_.beforeWrite = [this] {
        if (gateway_) gwPassEdits();
        database_.flushJournal();
    };
    if (config.passwordCost > 0) database_.setPasswordCost(config.passwordCost);
    if (!shard) foldLookAlikeSkins();
    // The Custom mode's petals and mobs. A shard holds no catalogue, and the gateway
    // refuses the mode, so neither has any.
    if (!shard && config.role != ServerConfig::Role::Gateway) loadCreationDesigns();

    // Kept in a file beside the database, never anywhere a client can reach:
    // reading it is what proves an admin also has the machine. A first start
    // writes one; after that the file is the operator's, and only they change
    // it. Its key is not printed here -- the log is read by more than the
    // file is.
    if (shard) {
        // No accounts here to edit: the editor is the gateway's.
        adminDbKeyPath_.clear();
    } else if (!config.fixedAdminDbKey.empty()) {
        adminDbKeyPath_.clear();
        std::printf("[admin] database editor key: %s (fixed)\n", config.fixedAdminDbKey.c_str());
    } else {
        adminDbKeyPath_ = admin_db::keyFileFor(config.databasePath);
        std::string key;
        std::string keyError;
        if (!admin_db::keyFileExists(adminDbKeyPath_)) {
            const std::string address = admin_db::privateAddress();
            if (admin_db::createKeyFile(adminDbKeyPath_,
                                        admin_db::deriveKey(database_.serverSecret(), address),
                                        keyError)) {
                std::printf("[admin] wrote a new database editor key to %s (from %s)\n",
                            adminDbKeyPath_.c_str(),
                            address.empty() ? "no network address" : address.c_str());
            } else {
                std::fprintf(stderr, "[admin] %s\n", keyError.c_str());
            }
        }
        if (admin_db::readKeyFile(adminDbKeyPath_, key, keyError)) {
            std::printf("[admin] database editor key: in %s\n", adminDbKeyPath_.c_str());
        } else {
            std::fprintf(stderr, "[admin] database editor locked: %s\n", keyError.c_str());
        }
    }

    // The admin log, beside the database for the key file's reason. A shard
    // runs only what its gateway forwards, and the gateway has logged it.
    if (!shard) {
        std::string note;
        const bool opened = adminLog_.open(AdminLog::fileFor(config.databasePath), note);
        if (!note.empty()) std::fprintf(stderr, "[admin] log: %s\n", note.c_str());
        if (opened) {
            std::printf("[admin] log: %zu command(s) in %s\n", adminLog_.entries().size(),
                        adminLog_.path().c_str());
        }
    }

    rng_.reseed(config.worldSeed);
    // Derived from the same seed, so a world is still reproducible end to end,
    // but a stream of its own -- see botRng_.
    botRng_.reseed(config.worldSeed ^ 0x80757331B07B07ull);
    sacrificeRng_.reseed(config.worldSeed ^ 0x5AC21F1CEull);
    killCoinRng_.reseed(
        config.worldSeed ^ 0xC0175ull ^
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
        static_cast<std::uint64_t>(std::chrono::system_clock::now().time_since_epoch().count()));
    terrain_ = std::make_unique<Terrain>();
    // Every map the data directory stages, in manifest order: each one gets a
    // realm, a tile grid inside `terrain_` and an annotation layer inside
    // `worldMaps_`. A map that will not load IS fatal -- a teleporter aimed at
    // a missing map would drop players into a realm of solid wall -- while an
    // annotation layer that will not load is only reported.
    if (!worldMaps_.load(config.dataDir, terrain_.get(), errorOut, MapArt::Discard)) return false;
    #if DEBUG
    for (const std::string& warning : worldMaps_.warnings()) {
        contentWarning("[map] %s\n", warning.c_str());
    }
    #endif
    initHostedArena();
    expireMarketListings();
    if (config.role == ServerConfig::Role::Gateway && !startGateway(errorOut)) return false;
    if (shard && !startShard(errorOut)) return false;

    movement_ = std::make_unique<MovementSystem>();
    // The AI caches queries against one world and wanders from its own
    // stream, so it takes both at construction rather than per call.
    mobAi_ = std::make_unique<MobAiSystem>(world_, config.worldSeed ^ 0x9E3779B9ull);
    petals_ = std::make_unique<PetalSystem>();
    // The broadphases were built before the maps were: their layers are sized
    // to the default world until they are told what shape each realm really is.
    sizeBroadphases();
    combat_ = std::make_unique<CombatSystem>();
    // Respond to the phase event.
    // Callback time O(1), space O(1).
    combat_->onPhase = [this](const char* name) { markTickPhase(name); };
    spawning_ = std::make_unique<SpawnSystem>();
    spawning_->onSpawn = [this](std::uint16_t mob, Rarity rarity, Realm realm) {
        static_assert(kRarityCount <= 14, "webhook mask has two non-mob bits");
        if (isTrialRealm(realm) || realm == kAdminArenaRealm || realm == kCustomRealm ||
            !(webhookMask() & (kWebhookMob << rarityIndex(rarity)))) return;
        Json data = Json::object();
        data["mob"] = content().mob(mob).id;
        data["rarity"] = rarityName(rarity);
        data["biome"] = biomeOfRealm(realm);
        publishWebhook("mob.spawn", data.dump());
    };
    petals_->customSpawns = &spawning_->customSpawns;
    mobAi_->customSpawns = &spawning_->customSpawns;
    spawning_->seedBossClocks(config.worldSeed ^ 0xB055C10C5ull);
    modes_ = std::make_unique<ModeSpawner>();
    dungeons_ = std::make_unique<DungeonSystem>();
    loot_ = std::make_unique<LootSystem>();
    if (!loot_->loadTables(content(), config.dataDir + "/mob_drops.json", errorOut)) return false;
    killCoinPool_ = buildKillCoinPool(loot_->dropTables());
    // The NPCs the maps ask for, resolved against the content once. A site
    // that names nothing placeable is reported rather than fatal: the map
    // still plays, it is only missing whoever was meant to stand there.
    npcs_ = std::make_unique<NpcSystem>();
    npcs_->seed(config.worldSeed ^ 0x0DAC1E5EEDull);
    {
        std::vector<std::string> npcWarnings;
        npcs_->loadSites(worldMaps_, content(), npcWarnings);
#if DEBUG
        for (const std::string& warning : npcWarnings) {
            contentWarning("[map] %s\n", warning.c_str());
        }
#endif
    }
    // The Custom mode's own titan, in the middle of its square: no map file
    // draws that ground, so no map can put one there. Its forge is the
    // mode's, apart from the main game's (GameServer::handleTitanForge).
    if (worldMaps_.customWorld()) {
        const std::uint16_t titan = content().mobIndex(kCustomTitanMobId);
        if (titan != kInvalidIndex && content().mob(titan).npc.present) {
            NpcSystem::Site site;
            site.realm = kCustomRealm;
            site.mobIndex = titan;
            site.rarity = Rarity::Universal;
            // Its own stream: placing it moves no roll the world makes.
            Rng placing(config.worldSeed ^ 0x717A2C057011ull);
            site.position = terrain_->findOpenSpawn(placing, Vec2{0.0, 0.0},
                                                    NpcSystem::npcRadius(content(), titan, site.rarity),
                                                    kCustomRealm);
            npcs_->addFixedSite(site);
        }
    }

    // Wire ids are unique across the whole server, so the id space belongs
    // here rather than to any one system. A system left unwired still
    // simulates -- its entities are simply not replicated, which is what a
    // headless test wants and what this must not be in production.
    // Assign the next network ID.
    // Callback time O(1), space O(1).
    petals_->allocateNetId = [this] { return netIds_.next(); };
    // Assign the next network ID.
    // Callback time O(1), space O(1).
    mobAi_->allocateNetId = [this] { return netIds_.next(); };
    spawning_->netIds = &netIds_;
    spawning_->hosted = &hosted_;
    npcs_->hosted = &hosted_;
    loot_->netIds = &netIds_;
    npcs_->netIds = &netIds_;
    // One table, two readers: what a corpse pays XP for and what it reserves
    // its drops for must be the same answer. rebuildSquadIndex() refreshes it
    // once a tick; the pointer never moves.
    loot_->squads = &squadIndex_;
    combat_->squads = &squadIndex_;
    // Record damage dealt to the Universal.
    // Callback time O(T), space O(S) (including creditUniversalDamage()).
    combat_->onUniversalDamage = [this](Entity victim, Entity credited, double applied) {
        creditUniversalDamage(victim, credited, applied);
    };
    // Count damage to mobs toward the weekly board.
    // Callback time O(1), space O(1) (amortized).
    combat_->onPlayerDamage = [this](Entity victim, Entity credited, double applied) {
        creditWeeklyDamage(victim, credited, applied);
    };
    // Choose who receives the Universal drop.
    // Callback time O(T), space O(S) (including universalRecipients()).
    loot_->universalRecipients = [this](Entity corpse) { return universalRecipients(corpse); };
    loot_->restoreDungeonKeyProgress(dungeonKeyProgress(database_.storedTable(kDungeonKeyProgressTable)));
    // Journal each qualifying kill, including the return to zero on payout.
    loot_->onDungeonKeyProgress = [this](int kills) {
        database_.rawTable(kDungeonKeyProgressTable)["local"] = kills;
        database_.markDirty();
    };
    // Find the owner of a removed body.
    // Callback time O(sessions * bytes), space O(1).
    loot_->ownerOfGoneBody = [this](Entity body) -> net::ConnectionId {
        const Session* session = creditedSession(body);
        return session != nullptr ? session->connection : 0;
    };
    // Check whether a flower's player is a moderator and no admin.
    // Callback time O(sessions * bytes), space O(1).
    loot_->playerIsModerator = [this](Entity body) {
        const Session* session = creditedSession(body);
        return session != nullptr && chatModerator(*session) && !effectiveAdmin(*session);
    };
    // Tell whoever grabbed a fake sacrifice.
    // Callback time O(bytes + T), space O(bytes + S).
    loot_->onDecoyTouched = [this](Entity body) {
        const Session* session = sessionForEntity(body);
        if (session == nullptr) return;
        if (net::Connection* connection = listener_.find(session->connection)) {
            sendNotice(*connection, net::NoticeSeverity::Warning, "That sacrifice was a fake!");
        }
    };
    // On a server of a sharded game, a flower that walked to another server
    // (or is between lives, its row gone home) is still playing: a mob it
    // hurt that dies here after it left pays its share. shBankAbsentLoot
    // sends the Eternal+ drops to its bag. One server alone keeps the
    // reference's gate -- the body is still in the world wherever it went.
    // Check whether a removed body still earns credit.
    // Callback time O(sessions * bytes), space O(1).
    loot_->creditsGoneBody = [this](Entity body) {
        if (!shard_) return false;
        const Session* session = creditedSession(body);
        return session != nullptr && !session->userId.empty() && session->lease == 0 &&
               !session->playing();
    };
    // A looter who is down when the mob falls gets Eternal+ drops in their bag
    // (bankPickups finds them through creditedSession). A body still in the
    // world is dying this tick and its session still owns it. A gone body on
    // a server of a sharded game is left to shBankAbsentLoot, which knows
    // whether this server may write that account's row. The ring's loot is
    // the run's, and a run (or a hosted kit) ends with the body that was in
    // it: a gone body's share there stays on the ground.
    // Check whether to bank drops for a fallen player.
    // Callback time O(sessions * bytes), space O(1).
    loot_->banksDownedBody = [this](Entity body, Realm realm) {
        if (world_.isAlive(body)) return true;
        if (shard_ || realm == Realm::Arena || realm == kAdminArenaRealm) return false;
        const Session* session = creditedSession(body);
        return session != nullptr && !session->userId.empty();
    };
    // The crown's roll is the account's: a bot, a run in the arena or a hosted
    // kit has no account bag for the one crown to be in, and a flower already
    // holding it would roll for nothing (bankPickups gives no second one).
    // Check eligibility for the Universal crown.
    // Callback time O(bytes + T), space O(bytes + S).
    loot_->mayFindUniversalCrown = [this](Entity body) {
        const Session* session = creditedSession(body);
        if (session == nullptr || !session->authenticated() || session->userId.empty()) {
            return false;
        }
        if (session->arena || session->eventKit) return false;
        const PlayerRecord* record = database_.findProgress(session->userId);
        return record == nullptr ||
               !holdsUniversal(*record, content().petalIndex(kChampionCrownPetalId));
    };

    // The annotation layer is a read-only service, so the systems that need it
    // hold a pointer rather than being handed it per call. Left null they fall
    // back to behaviour with no map at all, which is what every unit test gets.
    // In production that would silently cost the spawn rectangles, the biome
    // tiers and every teleporter on the map, so it is wired here, once.
    spawning_->worldMaps = &worldMaps_;
    mobAi_->worldMaps = &worldMaps_;
    movement_->worldMaps = &worldMaps_;
    // A pad leads to another map, which is a realm change: a new tile grid on
    // the wire and a cleared view on the client. Only the connection layer can
    // do that, so the movement pass reports the jump and this carries it out.
    // Respond to the teleport event.
    // Callback time O(T), space O(S) (including moveEntityToRealm()).
    movement_->onTeleport = [this](Entity entity, Realm realm, Vec2 position) {
        // A dungeon copy's own pad leads back out beside the nest it was
        // entered through, wherever the pad's targetMap points: eight copies
        // of one map share one pad, and each belongs to a different nest.
        if (const Transform* at = world_.tryGet<Transform>(entity)) {
            const Body* body = world_.tryGet<Body>(entity);
            dungeons_->exitFor(at->realm, rng_, body != nullptr ? body->radius : 25.0, realm, position);
        }
        moveEntityToRealm(entity, realm, position);
    };
    movement_->onDungeonPortal = [this](Entity player, Entity portal) {
        dungeons_->enter(world_, *terrain_, content(), *spawning_, rng_, clockMillis_, player, portal);
    };
    dungeons_->worldMaps = &worldMaps_;
    combat_->worldMaps = &worldMaps_;
    // Get the realm rarity.
    // Callback time O(1), space O(1).
    combat_->realmRarity = [this](Realm realm, Rarity& out) { return dungeons_->rarityOf(realm, out); };
    // Move to realm.
    // Callback time O(T), space O(S) (including moveEntityToRealm()).
    dungeons_->moveToRealm = [this](Entity entity, Realm realm, Vec2 position) {
        moveEntityToRealm(entity, realm, position);
    };
    // Check whether this entry is allowed.
    // Callback time O(bots), space O(1).
    dungeons_->admits = [this](Entity entity) { return botForEntity(entity) == nullptr; };
    // Bots exist to populate the OVERWORLD, and their controller is written
    // against it: its flow field, its ray casts and its broadphase queries
    // all read that one map. A bot carried through a pad would steer around
    // walls it is not standing among, so pads simply do not take bots.
    // Check the takes teleporters.
    // Callback time O(bots), space O(1).
    movement_->takesTeleporters = [this](Entity entity) { return botForEntity(entity) == nullptr; };
    loot_->terrain = terrain_.get();
    // Auto-collect Eternal+ drops when the kill happens out of view.
    loot_->creditOffScreen = true;
    combat_->terrain = terrain_.get();

    // A revived flower has to be un-announced to its own client, and only the
    // connection layer can do that.
    // Restore the player after revival.
    // Callback time O(n), space O(bytes).
    petals_->onPlayerRevived = [this](Entity revived, Entity reviver) {
        onPlayerRevived(revived, reviver);
    };
    // A glitch compass with no Square to find points at the luckiest band,
    // which only the spawner knows.
    // Get the luckiest band.
    // Callback time O(zones * viewers), space O(1).
    petals_->luckiestBand = [this](Realm realm, Vec2 from, Vec2& out) {
        return spawning_->luckiestBandCentre(realm, from, out);
    };

    // The maze is a daily-seeded region of the world with its own walls. Its
    // geometry is a pure function of the day number, so the server picks the
    // day once at boot; every collision query inside the region then answers
    // against the same maze for the whole session.
    setActiveMazeDay(currentMazeDay());

    listener_.certPath = config.certPath;
    // Another server may dial it to join (`/admin cluster connect`), as a
    // WebSocket at /link.
    listener_.webSockets = true;
    listener_.keyPath = config.keyPath;
    listener_.webRoot = config.webRoot;
    listener_.bindHost = config.bindHost;
    // In a sharded game the port is a door the sessions' sockets come in by,
    // and the sessions are adopted (Gateway::door, Shard::Door).
    if (!shard && !gateway_ && !listener_.start(config.port, errorOut)) return false;

    // Seeded before the first tick can set it: a message may be serviced ahead
    // of the first tick, and a deadline stamped from a zero clock is one that
    // has already passed.
    clockMillis_ = monotonicMillis();
    // The maps' NPCs are part of the maps, so they stand from boot rather than
    // from whenever the first player happens to arrive.
    npcs_->placeMissing(world_, *terrain_, content(), clockMillis_);
    if (config.role == ServerConfig::Role::Alone && !config.membershipPath.empty()) openDoor();
    running_ = true;
    return true;
}

// Run the server loop.
// Time O(ticks * tickCost + networkWork), space O(peakState) (over the session).
void GameServer::run() {
    nextTickMillis_ = monotonicMillis();
    clockMillis_ = nextTickMillis_;
    for (;;) {
        const double passStarted = monotonicMillis();
        if (!step()) break;
        restAfterPass(passStarted);
    }
    shutdown();
}

// Shut down the server and save progress.
// Time O(sessions + T), space O(sessions + S) (including persistence).
void GameServer::shutdown() {
    // Everybody in the world leaves it the way a disconnect would have them
    // leave -- XP onto the account, a ring run banked, a split merged -- since
    // a restart is exactly everybody disconnecting at once, and the listener
    // stopping below tells nobody's onDisconnect. Then one save of all of it.
    // A trial in progress is parked on its account first, while its flower
    // and its mobs still stand, so the next start picks it up from there.
    parkTrialRuns();
    for (auto& entry : sessions_) {
        if (entry.second.entity != NULL_ENTITY) dropBody(entry.second);
    }
    persistAll();
    if (gateway_) {
        // The copies' last word: what the stop itself wrote.
        database_.flushJournal();
        gwServiceCopies(monotonicMillis(), true);
        gwFlush();
    }
    listener_.stop();
    if (gateway_) gateway_->door.stop();
    if (shard_) {
        // What the stop itself banked -- every body dropped above -- into the
        // lease journal and onto the link before the link goes: closing the
        // journal does not write rows nobody handed it.
        shSendRows();
        shFlush();
        shard_->dialer.disconnect();
        if (shard_->door) shard_->door->listener.stop();
        shard_->journal.close();
    }
}

// Flush the network.
// Time O(T), space O(S) (including shFlush() and gwFlush()).
void GameServer::flushNetwork() {
    if (shard_) {
        shFlush();
        return;
    }
    if (gateway_) gwFlush();
    listener_.flush();
}

// Check the hosts biome.
// Time O(maps * bytes), space O(1).
bool GameServer::hostsBiome(const std::string& biome) const {
    if (hosted_.all) return true;
    for (const MapData& map : worldMaps_.maps()) {
        if (!map.prestige() && map.biome() == biome && hosted_.hosts(map.realm())) return true;
    }
    return false;
}

// Synchronize the live progress.
// Time O(sessions + T), space O(1) (including persistPlayer() and findProgress()).
void GameServer::syncLiveProgress() {
    // XP and stars are paid onto the live body (the HUD has to see them this
    // tick); the record used to catch up only every thirty seconds, on death
    // and on leave, which is the window a crash took with it. Brought across
    // every tick instead, only where they actually moved: the row it touches
    // is written to the journal before the snapshot showing the gain goes out.
    for (const auto& entry : sessions_) {
        const Session& session = entry.second;
        if (session.eventKit || session.userId.empty() || !session.playing()) continue;
        if (!world_.isAlive(session.entity)) continue;
        // Two numbers onto a record in memory: nothing for the journal.
        if (session.customRun) {
            persistPlayer(session);
            continue;
        }
        const PlayerProgress* live = world_.tryGet<PlayerProgress>(session.entity);
        if (live == nullptr) continue;
        if (const PlayerRecord* record = database_.findProgress(session.userId)) {
            const double stored = session.realm == Realm::Maze ? record->mazeTotalXp : record->totalXp;
            if (stored == live->totalXp && record->stars == live->stars) continue;
        }
        persistPlayer(session);
    }
}

// Save all active players.
// Time O(sessions + T), space O(S) (including record conversion).
std::size_t GameServer::persistAll() {
    std::size_t saved = 0;
    for (const auto& entry : sessions_) {
        if (!entry.second.playing()) continue;
        persistPlayer(entry.second);
        ++saved;
    }
    saveDatabase();
    return saved;
}

// Start the background save.
// Time O(T), space O(S) (including noteStandingBosses() and persistBossClocks()).
bool GameServer::startBackgroundSave() {
    // Same as saveDatabase: the boss clocks as they stand go in with it.
    if (bossClocksRestored_) {
        spawning_->noteStandingBosses(world_, commands_);
        persistBossClocks();
    }
    persistDiscoveredAreas();
    return database_.backgroundSaveRunning() || database_.beginBackgroundSave();
}

// Save the game database.
// Time O(rows + bytes + T), space O(largestRow + S) (including row serialization).
void GameServer::saveDatabase() {
    // Which bosses stand NOW, not as of the last population pass: the file is
    // what a restart -- a crash included -- comes back to, so a boss placed or
    // killed in the last half second has to be on the right side of it.
    if (bossClocksRestored_) {
        spawning_->noteStandingBosses(world_, commands_);
        persistBossClocks();
    }
    persistDiscoveredAreas();
    database_.save();
}

// Restore the boss clocks.
// Time O(n^3), space O(bytes) (amortized).
void GameServer::restoreBossClocks(double nowMillis) {
    bossClocksRestored_ = true;
    const Json& table = database_.storedTable("bossClocks");
    if (!table.isObject()) return;
    // Stored on the wall clock, which is the only one two runs share; this
    // run's clock is whatever tick() is handed. A ready time further out than
    // a whole cooldown can only be a wall clock that has since been set back,
    // or a cooldown that has since been shortened, and is pulled in to one
    // cooldown (an apex's longest) rather than left to wait it out.
    const double offset = nowMillis - static_cast<double>(database_.nowMillis());
    for (const std::string& biome : table.keys()) {
        const Json& entry = table[biome];
        if (!entry["uniqueReadyAt"].isNumber() || !entry["apexReadyAt"].isNumber()) continue;
        const double eternal = std::min(entry["uniqueReadyAt"].asDouble() + offset,
                                        nowMillis + kEternalSpawnCooldownMillis);
        const double apex =
            std::min(entry["apexReadyAt"].asDouble() + offset, nowMillis + kApexSpawnCooldownMaxMillis);
        // Absent while no window was open, and held to one window likewise.
        // One that ran out while the server was down is due at once: never
        // below 1, because zero means no window and this run's clock may be
        // younger than the downtime.
        const double due = entry["apexDueAt"].isNumber()
                               ? std::max(1.0, std::min(entry["apexDueAt"].asDouble() + offset,
                                                        nowMillis + kApexOverdueMaxMillis))
                               : 0.0;
        const auto pending = content().mobIndex(entry["pendingEndlessApex"].asString());
        spawning_->restoreBossClock(biome, eternal, apex, due, pending);
        savedBossClocks_.push_back(SavedBossClock{biome, eternal, apex, due, pending});
    }
}

// Persist the boss clocks.
// Time O(clocks * maps + T), space O(clocks + S) (including database updates).
void GameServer::persistBossClocks() {
    const double offset = static_cast<double>(database_.nowMillis()) - clockMillis_;
    for (const SpawnSystem::BiomeBossClock& clock : spawning_->bossClocks()) {
        if (!clock.scattered || !hostsBiome(clock.biome)) continue;
        // A boss still standing is one a restart would take away unkilled, so
        // the cooldown it started is handed back: its clock is saved a whole
        // cooldown earlier, which the next run reads as ready. An apex's is
        // its LONGEST cooldown, since what it drew is not kept and anything
        // less could still read as cooling. Once the boss dies the real ready
        // time goes back in.
        const double eternal = clock.eternalStanding
                                   ? clock.eternalReadyMillis - kEternalSpawnCooldownMillis
                                   : clock.eternalReadyMillis;
        const double apex = clock.apexStanding ? clock.apexReadyMillis - kApexSpawnCooldownMaxMillis
                                               : clock.apexReadyMillis;
        SavedBossClock* saved = nullptr;
        for (SavedBossClock& candidate : savedBossClocks_) {
            if (candidate.biome == clock.biome) saved = &candidate;
        }
        if (saved != nullptr && saved->eternalReadyMillis == eternal &&
            saved->apexReadyMillis == apex && saved->apexDueMillis == clock.apexDueMillis &&
            saved->pendingEndlessApex == clock.pendingEndlessApex) {
            continue;
        }
        if (saved == nullptr) {
            savedBossClocks_.push_back(SavedBossClock{clock.biome});
            saved = &savedBossClocks_.back();
        }
        saved->eternalReadyMillis = eternal;
        saved->apexReadyMillis = apex;
        saved->apexDueMillis = clock.apexDueMillis;
        saved->pendingEndlessApex = clock.pendingEndlessApex;
        Json entry = Json::object();
        entry["uniqueReadyAt"] = std::round(eternal + offset);
        entry["apexReadyAt"] = std::round(apex + offset);
        if (clock.apexDueMillis > 0) entry["apexDueAt"] = std::round(clock.apexDueMillis + offset);
        if (clock.pendingEndlessApex != kInvalidIndex)
            entry["pendingEndlessApex"] = content().mob(clock.pendingEndlessApex).id;
        database_.rawTable("bossClocks")[clock.biome] = std::move(entry);
        database_.markDirty();
    }
}

bool GameServer::storageWorkPending() const {
    return database_.backgroundSaveRunning() || (gateway_ && gateway_->snapshotPending) ||
           (shard_ && shard_->copyWhole && shard_->copy && shard_->copy->backgroundSaveRunning());
}

void GameServer::advanceBackgroundSave(double nowMillis) {
    if (database_.serviceBackgroundSave(kSaveSliceMillis) == Database::SaveProgress::Failed) {
        std::fprintf(stderr, "[db] save failed (%s); the journal still has everything, retrying\n",
                     database_.backgroundSaveError().c_str());
        nextUrgentSaveMillis_ = nowMillis + kUrgentSaveRetryMillis;
    }
}

// Let Node wake for a storage slice only while one can fit ahead of a tick.
// Time O(1), space O(1).
double GameServer::millisUntilTick() const {
    const double now = monotonicMillis();
    if (running_.load() && storageWorkPending() &&
        std::max(now, nextStorageMillis_) + kStorageGuardMillis < nextTickMillis_) {
        return std::max(0.0, nextStorageMillis_ - now);
    }
    return std::max(0.0, nextTickMillis_ - now);
}

// Process network traffic and run the next tick if due.
// Time O(networkWork + tickCost), space O(peakState) (at most one tick).
bool GameServer::step() {
    if (!running_.load()) {
        // A sharded game stops in step: the gateway once the rows it lent are
        // home, a server once it has sent them.
        if (gateway_ && gwDraining()) {
            serviceNetwork(1);
            flushNetwork();
            return true;
        }
        return shard_ && shDraining();
    }

    const double now = monotonicMillis();

    // Sleep in the network poll rather than in a bare sleep, so a packet
    // arriving mid-frame is picked up immediately instead of waiting out
    // the remainder of the tick.
    const int waitMillis = static_cast<int>(std::max(0.0, nextTickMillis_ - now));
    serviceNetwork(std::min(waitMillis, config_.maxPollMillis));
    // What the handlers just answered -- a Pong, an AuthResult, a CraftResult
    // -- leaves now, not at the next drain. Under Node that drain is the next
    // step, a whole 60 Hz timer away, or the end of a tick: on loopback it was
    // half of every round trip (median 21 ms without this flush, 10 with it).
    flushNetwork();

    const double tickNow = monotonicMillis();
    if (tickNow >= nextTickMillis_) {
        // Real elapsed time, clamped, then low-pass filtered -- see
        // smoothedDeltaSeconds_. Sampled before the tick so a slow tick
        // shows up in the NEXT step's delta, exactly as the reference's
        // performance.now() sample at the top of its interval does.
        double raw =
            lastTickWallMillis_ > 0 ? (tickNow - lastTickWallMillis_) / 1000.0 : net::kTickSeconds;
        const double wallMillis = raw * 1000.0;
        lastTickWallMillis_ = tickNow;
        if (raw > kMaxDeltaSeconds) raw = kMaxDeltaSeconds;
        smoothedDeltaSeconds_ += (raw - smoothedDeltaSeconds_) * kDeltaSmoothing;
        motionLeadMillis_ += smoothedDeltaSeconds_ * 1000.0 - wallMillis;

        // The REAL clock, not the scheduled slot. Every absolute deadline
        // in the world -- poison, slows, reloads, hit cooldowns, despawn --
        // is compared against this, so handing over a nominal time that
        // lags wall clock makes all of them fire late and then jump.
        const double tickStarted = monotonicMillis();
        tick(tickNow);
        const double tookMillis = monotonicMillis() - tickStarted;
        debugTickAccumMillis_ += tookMillis;
        if (tookMillis > debugTickMaxMillis_) debugTickMaxMillis_ = tookMillis;
        ++debugTickSamples_;
        foldTickPhases(tookMillis);
        if (shard_) shard_->tickMillis += (tookMillis - shard_->tickMillis) * 0.05;
        if (tookMillis >= kSlowTickLogMillis && tookMillis > slowTickWorstMillis_) {
            slowTickWorstMillis_ = tookMillis;
            slowTickLine_ = describeTickPhases(tookMillis);
        }

        nextTickMillis_ += net::kTickMillis;
        nextStorageMillis_ = monotonicMillis() + kStorageRestMillis;
        // A timer never queues up the fires it missed: a tick that overran
        // makes the next one land as soon as it may, it does not run twice to
        // catch up. Replaying would advance the fixed-step mob half once per
        // replay while the dt-scaled half, which has just had its delta reset
        // to almost nothing, stood still. "As soon as it may" is after the
        // rest (kMinTickRestMillis), spent waiting in the sockets.
        const double rested =
            monotonicMillis() + std::max(kMinTickRestMillis, tookMillis * kTickRestShare);
        if (nextTickMillis_ < rested) nextTickMillis_ = rested;

        if (tickNow >= nextDebugStatsMillis_) {
            broadcastDebugStats();
            nextDebugStatsMillis_ = tickNow + 1000.0;
            if (tickNow >= nextTickReportMillis_) {
                // The first window, start-up and all, is dropped unreported.
                reportTickPhases(nextTickReportMillis_ > 0);
                nextTickReportMillis_ = tickNow + kTickReportMillis;
            }
            if (!slowTickLine_.empty()) {
                std::printf("%s\n", slowTickLine_.c_str());
                std::fflush(stdout);
                slowTickLine_.clear();
            }
            if (skippedSnapshots_ > 0 && tickNow >= nextSkipLogMillis_) {
                std::printf("[net] %llu snapshots held back from connections behind on their "
                            "download\n",
                            static_cast<unsigned long long>(skippedSnapshots_));
                std::fflush(stdout);
                skippedSnapshots_ = 0;
                nextSkipLogMillis_ = tickNow + 60000.0;
            }
            slowTickWorstMillis_ = 0;
        }
    } else if (tickNow >= nextStorageMillis_ && tickNow + kStorageGuardMillis < nextTickMillis_ &&
               storageWorkPending()) {
        // One task per gap, after player traffic. Ticks still guarantee
        // progress if the world is busy enough to leave no gaps.
        if (database_.backgroundSaveRunning()) {
            advanceBackgroundSave(tickNow);
        } else if (gateway_ && gateway_->snapshotPending) {
            gwServiceCopies(tickNow);
            gateway_->door.flush();
        } else if (shard_) {
            shServiceCopy(tickNow);
            shard_->dialer.flush();
        }
        nextStorageMillis_ = monotonicMillis() + kStorageRestMillis;
    }

    return running_.load() || gateway_ || shard_;
}

// Process network traffic.
// Time O(connections + bytes + T), space O(buffers + S) (including message handlers).
void GameServer::serviceNetwork(int timeoutMillis) {
    if (shard_) {
        // The one socket there is.
        shService(timeoutMillis);
        return;
    }
    if (gateway_) {
        // The game's port, clients and links alike: a short wait, so that a
        // server's word for a client is never left sitting behind it.
        gateway_->door.poll(gateway_->doorHandler, std::min(timeoutMillis, 1));
        gwHandOver();
        // The sessions: only a close to report, they have no sockets.
        listener_.poll(*this, 0);
        gateway_->door.poll(gateway_->doorHandler, 0);
        gwHandOver();
        return;
    }
    listener_.poll(*this, timeoutMillis);
}

// Process the arrivals.
// Time O(T), space O(S) (including serviceNetwork() and flushNetwork()).
void GameServer::serviceArrivals() {
    if (!running_.load()) return;
    serviceNetwork(0);
    flushNetwork();
}

// Count connected players.
// Time O(sessions), space O(1).
std::size_t GameServer::playerCount() const {
    std::size_t n = 0;
    for (const auto& entry : sessions_) {
        if (entry.second.playing()) ++n;
    }
    return n;
}

// Size the collision grids for each realm.
// Time O(realms + rows), space O(rows).
void GameServer::sizeBroadphases() {
    grid_.sizeToRealms(*terrain_);
    // Their own grids, not grid_'s: each is rebuilt at a different point in
    // the tick (see the systems). An unsized one is never WRONG -- a query
    // only gets a superset -- but a biome left one cell wide hands every
    // neighbour query the whole biome, which is what made separation and
    // petal attraction most of the tick under a bot crowd.
    if (movement_) movement_->sizeToRealms(*terrain_);
    if (petals_) petals_->sizeToRealms(*terrain_);
}

// Mark the tick phase.
// Time O(1), space O(1).
void GameServer::markTickPhase(const char* name) {
    if (tickPhaseCount_ < tickPhases_.size()) {
        tickPhases_[tickPhaseCount_++] = TickPhase{name, monotonicMillis()};
    }
}

// Describe the tick phases.
// Time O(items * bytes), space O(bytes).
std::string GameServer::describeTickPhases(double tookMillis) const {
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "[tick] slow tick %.1f ms:", tookMillis);
    std::string line = buffer;
    double from = tickStartedMillis_;
    bool any = false;
    for (std::size_t i = 0; i < tickPhaseCount_; ++i) {
        const double took = tickPhases_[i].endedMillis - from;
        from = tickPhases_[i].endedMillis;
        // The phases that cost nothing are most of them, and listing them
        // buries the one that did.
        if (took < 1.0) continue;
        std::snprintf(buffer, sizeof buffer, "%s %s %.1f", any ? "," : "", tickPhases_[i].name, took);
        line += buffer;
        if (combat_ && std::strcmp(tickPhases_[i].name, "combat: projectiles") == 0) {
            std::snprintf(buffer, sizeof buffer, " (%zu shots, %llu candidates)",
                          combat_->projectileCount(),
                          static_cast<unsigned long long>(combat_->projectileCandidates()));
            line += buffer;
        }
        any = true;
    }
    if (!any) line += " no phase over 1 ms";
    return line;
}

// Combine the tick phases.
// Time O(n^2), space O(1).
void GameServer::foldTickPhases(double tookMillis) {
    // Add the next entry.
    // Callback time O(1), space O(1).
    const auto add = [](TickPhaseTotal& total, double took) {
        total.totalMillis += took;
        if (took > total.maxMillis) total.maxMillis = took;
        ++total.runs;
    };
    // Combine the next value with the result.
    // Callback time O(n^2), space O(1) (amortized).
    const auto fold = [&](std::vector<TickPhaseTotal>& totals, TickPhaseTotal& other) {
        // Where the next phase not seen before goes: straight after the one
        // this tick ran before it.
        std::size_t insertAt = 0;
        double from = tickStartedMillis_;
        for (std::size_t i = 0; i < tickPhaseCount_; ++i) {
            const TickPhase& phase = tickPhases_[i];
            std::size_t at = 0;
            while (at < totals.size() && totals[at].name != phase.name &&
                   std::strcmp(totals[at].name, phase.name) != 0) {
                ++at;
            }
            if (at == totals.size()) {
                at = insertAt;
                totals.insert(totals.begin() + static_cast<std::ptrdiff_t>(at),
                              TickPhaseTotal{phase.name});
            }
            add(totals[at], phase.endedMillis - from);
            from = phase.endedMillis;
            insertAt = at + 1;
        }
        add(other, std::max(0.0, tookMillis - (from - tickStartedMillis_)));
    };
    fold(tickPhaseTotals_, tickOtherTotal_);
    fold(tickReportTotals_, tickReportOther_);
    tickReportMillis_ += tookMillis;
    tickReportMaxMillis_ = std::max(tickReportMaxMillis_, tookMillis);
    ++tickReportTicks_;
}

// Report the tick phases.
// Time O(n^2), space O(bytes).
void GameServer::reportTickPhases(bool print) {
    if (print && tickReportTicks_ > 0) {
        const double ticks = static_cast<double>(tickReportTicks_);
        char buffer[160];
        std::snprintf(buffer, sizeof buffer, "[tick] last %.0f min: %d ticks, %.2f ms mean, %.1f max;",
                      kTickReportMillis / 60000.0, tickReportTicks_, tickReportMillis_ / ticks,
                      tickReportMaxMillis_);
        std::string line = buffer;
        // Per tick over every tick, so the phases add up to the mean above;
        // the ones too cheap to matter are left out.
        bool first = true;
        // Store the next value.
        // Callback time O(bytes), space O(bytes).
        const auto put = [&](const TickPhaseTotal& phase) {
            const double mean = phase.totalMillis / ticks;
            if (mean < 0.05) return;
            std::snprintf(buffer, sizeof buffer, "%s %s %.2f", first ? "" : ",", phase.name, mean);
            line += buffer;
            first = false;
        };
        for (const TickPhaseTotal& phase : tickReportTotals_)
            put(phase);
        put(tickReportOther_);
        std::size_t mobs = Query<MobTag>{world_}.count();
        std::size_t petals = Query<PetalInstance>{world_}.count();
        std::size_t shots = Query<ProjectileTag>{world_}.count();
        std::size_t flowers = Query<PlayerTag>{world_}.count();
        std::snprintf(buffer, sizeof buffer,
                      "; now %zu players, %zu flowers, %zu mobs, %zu petals, %zu shots, %zu "
                      "entities, %zu bodies filed",
                      playerCount(), flowers, mobs, petals, shots, world_.size(), grid_.size());
        line += buffer;
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
    }
    for (TickPhaseTotal& phase : tickReportTotals_)
        phase = TickPhaseTotal{phase.name};
    tickReportOther_ = TickPhaseTotal{tickReportOther_.name};
    tickReportMillis_ = 0;
    tickReportMaxMillis_ = 0;
    tickReportTicks_ = 0;
}

// Advance the simulation by one tick.
// Time O(entities + T), space O(entities + S) (including simulation phases).
void GameServer::tick(double nowMillis) {
    ++tick_;
    clockMillis_ = nowMillis;
    expirePoll();
    if (nowMillis >= nextMarketExpiryCheckMillis_) {
        nextMarketExpiryCheckMillis_ = nowMillis + 1000;
        expireMarketListings();
    }
    // Above the idle gate: a muted player waiting on the title screen can chat.
    stepMutes(nowMillis);
    // Here for the same reason: a check left open goes with its player, even
    // when they were the last one in the world.
    stepAfkChecks(nowMillis);
    flushWeeklyBoard(nowMillis);
    tickPhaseCount_ = 0;
    if (!bossClocksRestored_) restoreBossClocks(nowMillis);
    tickStartedMillis_ = monotonicMillis();

    // First, so a session whose socket is gone is not counted as a player,
    // simulated or saved by anything below. Above the idle gate because such a
    // session is exactly what keeps a server from ever going idle.
    if (nowMillis >= nextSocketAuditMillis_) {
        nextSocketAuditMillis_ = nowMillis + 1000.0;
        reapSessionsWithoutSockets();
        reapUngreeted();
        reapParkedSessions();
    }

    for (auto& entry : sessions_)
        refillAllowances(entry.second, nowMillis);

    // Invitations lapse on the server's own clock rather than on a timer per
    // invite, which is a timer that has to be cancelled when its target
    // disconnects. The ranking table is rebuilt beside it because a member's
    // BODY changes on every death: cached against the roster it would go stale
    // without the roster ever moving.
    squads_.expire(static_cast<std::int64_t>(nowMillis));
    enforceSquadLevelLimits();
    rebuildSquadIndex();

    // Above the idle gate on purpose: a server with nobody left on it is
    // exactly the one a scheduled restart is usually waiting for, and an
    // install that finished while the last player left still has a restart to
    // schedule.
    serviceAutoUpdate();
    serviceScheduledRestart(nowMillis);
    // Above the idle gate too: a member logging out of the title screen
    // changes every guildmate's roster whether or not anybody is playing.
    serviceGuildPresence(nowMillis);
    if (gateway_) gwTick(nowMillis);
    if (shard_) shTick(nowMillis);
    if (door_ || probe_) serviceLinking();
    markTickPhase("sessions");

    // Housekeeping, ABOVE the idle gate: an account registered by somebody
    // sitting on the title screen is dirty in memory and would otherwise wait
    // for the next player to actually join before it reached the disk.
    //
    // The save itself is spread over the ticks that follow (see
    // Database::beginBackgroundSave): written in one go it was a tick of a few
    // hundred milliseconds on prod every thirty seconds.
    bool saveBegan = false;
    if (nowMillis >= nextPersistMillis_) {
        nextPersistMillis_ = nowMillis + kPersistIntervalMillis;
        nextUrgentSaveMillis_ = nowMillis + kUrgentSaveRetryMillis;
        database_.pruneExpiredSessions();
        syncLiveProgress();
        saveBegan = startBackgroundSave();
    } else if (database_.wantsSaveNow() && nowMillis >= nextUrgentSaveMillis_ &&
               !database_.backgroundSaveRunning()) {
        // The journal is full, or cannot be written: a snapshot now, rather
        // than in up to thirty seconds, is what takes over from it. Spaced
        // out, because a disk refusing writes refuses the next one too.
        nextUrgentSaveMillis_ = nowMillis + kUrgentSaveRetryMillis;
        saveBegan = startBackgroundSave();
        if (!saveBegan) {
            // Not even begun -- the disk will not take the new journal. The
            // whole save at once is the last thing left to try.
            saveDatabase();
            if (database_.wantsSaveNow()) {
                std::fprintf(stderr, "[db] journal unavailable and the save failed; retrying\n");
            }
        }
    }
    // Not on the tick that began it, which has paid for the beginning.
    if (!saveBegan) advanceBackgroundSave(nowMillis);
    database_.syncJournal(static_cast<std::int64_t>(nowMillis));
    markTickPhase("persist");

    // Bot population is maintained on every tick, INCLUDING the idle ones the
    // gate below returns out of -- that is where the reference calls it, and
    // it is what lets an empty server retire its bots after the grace period
    // rather than leaving them simulating for nobody.
    maintainBots(nowMillis);
    markTickPhase("bot population");

    // Player-authored spawns keep a real-time deadline even when the last
    // player leaves. Reclaim them before the world goes idle or combat runs.
    spawning_->customSpawns.beginTick(world_, nowMillis);

    // Nobody in the world means nothing to simulate. The reference returns out
    // of its tick here and the whole world freezes: mobs stop wandering, nests
    // stop firing, lifetimes stop burning down and the unseen-despawn census
    // never runs. Without this gate an idle server quietly empties itself of
    // every mob it had and the first player back arrives on a bare map.
    //
    // The command buffer is still flushed: a disconnect between ticks queues a
    // destroy, and leaving it queued would keep the departed body in the world
    // and in every query until somebody joined.
    if (playerCount() == 0) {
        events_.clear();
        commands_.flush();
        flushNetwork();
        // Changes nobody is told about still belong on disk: a pruned session,
        // a guest account made from the title screen with nothing yet sent.
        database_.flushJournal();
        return;
    }

    runSystems(nowMillis, smoothedDeltaSeconds_);
    persistBossClocks();
    serviceDiscoveredAreas(nowMillis);
    serviceSacrificeSpawn(nowMillis);
    serviceSacrificeRituals(nowMillis);
    serviceSacrificeRunners(nowMillis, smoothedDeltaSeconds_);

    // BEFORE the reaper. A splitter gives one connection two bodies, and a
    // half that died this tick has to stop being part of the session before
    // the reaper meets it -- otherwise its owner is shown a death card for a
    // flower they are no longer steering. It is also where the split follows
    // the loadout: equipping the petal splits, taking it off merges.
    serviceSplitters(nowMillis);
    markTickPhase("splitters");

    // After the splitters, which may have moved a controlled flower onto its
    // other half, and before the reaper for the splitters' own reason: a death
    // this tick ends the control first, so the admin's view is back on their
    // own flower before either corpse is announced.
    serviceControl();
    markTickPhase("control");

    reapDead();
    commands_.flush();
    markTickPhase("reap");

    // At the tick rate (net::kSnapshotsPerSecond) every tick is described, with
    // no deadline of its own for a tick's jitter to miss. Below it the wire
    // would run on its own clock; nothing about WHAT happens changes, as
    // one-shot events are queued for the frame either way.
    if (net::kSnapshotsPerSecond >= net::kTicksPerSecond || nowMillis >= nextSnapshotMillis_) {
        // Stepped from the deadline, not from now, so the send rate does not
        // slew with tick jitter; resynced when it falls a whole interval behind
        // rather than firing a burst of catch-up frames.
        nextSnapshotMillis_ += net::kSnapshotMillis;
        if (nextSnapshotMillis_ < nowMillis) nextSnapshotMillis_ = nowMillis + net::kSnapshotMillis;
        sendDueProfiles();
        markTickPhase("profiles");
        replicate(nowMillis);
        markTickPhase("replicate");
        // One-shot events ride inside the snapshot here, where the reference
        // has its own per-tick outbox, so they are BANKED across the ticks that
        // send nothing rather than dropped: a hit that landed on a simulation
        // tick with no snapshot must still produce its number.
        events_.clear();
    }
    // Before the flush below, which writes the journal on its way out: the
    // XP the snapshot just told everybody about goes with it.
    syncLiveProgress();
    markTickPhase("progress");
    // What the listener's beforeWrite would do on the first socket it writes
    // to, done here so the profile tells the journal and the sockets apart.
    // Same order: on disk before any byte leaves.
    database_.flushJournal();
    markTickPhase("journal");
    flushNetwork();
    // Whatever changed this tick with nothing sent about it: see above.
    database_.flushJournal();
    markTickPhase("send");
}

// Keep terrain around active players loaded.
// Time O(players + T), space O(players + S) (including chunk generation).
void GameServer::streamEndlessTerrain() {
    // An endless realm's ground is baked a chunk at a time around the flowers
    // in it (shared/game/generated_map.h). A chunk a query needs is baked on
    // the spot whatever happens here; this bakes the ring AHEAD of everyone a
    // couple of chunks a tick, so walking never waits on one, and forgets the
    // ones nobody is near.
    constexpr int kStreamRadiusChunks = 3; // what the bands round a flower can reach
    constexpr int kKeepChunks = 5;
    constexpr int kBakesPerTick = 2;
    for (int r = 0; r < kMaxRealms; ++r) {
        const Realm realm = static_cast<Realm>(r);
        if (!terrain_->isEndless(realm)) continue;
        endlessAround_.clear();
        for (const RealmPoint& p : activePlayers_)
            if (p.realm == realm) endlessAround_.push_back(p.position);
        terrain_->streamChunks(realm, endlessAround_, kStreamRadiusChunks, kKeepChunks, kBakesPerTick);
    }
}

// Run the gameplay systems for this tick.
// Time O(entities + T), space O(entities + S) (including simulation phases).
void GameServer::lockCameras() {
    Query<PlayerTag, Transform, PlayerLocation> flowers{world_};
    flowers.each([&](Entity, PlayerTag&, Transform& transform, PlayerLocation& location) {
        location.viewOffset =
            terrain_->cameraCentre(transform.position, location.viewport, transform.realm) -
            transform.position;
    });
}

void GameServer::runSystems(double nowMillis, double dt) {
    // Order matters and is the tick's whole contract:
    //   bot intent -> players -> petals -> mob intent/movement -> projectiles
    //   -> combat -> spawning -> loot.
    // The TypeScript server closed the player movement window and ran the
    // player's petal pipeline before moveEnemies(), then advanced projectiles
    // after the mobs, and this keeps that order.
    //
    // `dt` is the smoothed real step and drives the dt-SCALED half: flowers,
    // petals, combat's timed effects (afflictions, ground fields) and the
    // drops' lifetimes. The mob half is a FIXED per-call step, as it was in
    // the TypeScript server (src/server.ts:1321 handed moveEnemies a hard
    // 1/30), and projectile FLIGHT moves with it -- MovementSystem's world
    // phase steps the mobs and then the shots. So the mob AI, that phase and
    // the spawner are given net::kTickSeconds explicitly below rather than the
    // tick's delta.

    // Bots decide before anything moves, which is where the reference samples
    // input: their decisions are made against the world as this tick found it
    // and are consumed by the very next stage, not one tick later.
    stepBots(nowMillis);
    markTickPhase("bot ai");

    // Modifiers before movement, as the reference schedules them (its
    // playerModifiers system sits in Phase.Input, ahead of playerMovement).
    // Folded only inside the petal phase below, a speed or size petal would not
    // reach movement until the tick after it was equipped.
    for (auto& entry : sessions_) {
        activateHelCorruption(entry.second);
        useDungeonKeys(entry.second, nowMillis);
    }
    petals_->foldModifiers(world_, content(), nowMillis);

    serviceAdminPhase();
    movement_->runPlayerPhase(world_, *terrain_, nowMillis, dt);
    stepTrialSecretDiscovery();
    updateReusableCorruption(nowMillis);
    markTickPhase("players");
    petals_->run(world_, content(), nowMillis, dt, commands_, terrain_.get(), &events_);
    serviceHelPetals(nowMillis);
    serviceDisguises();
    markTickPhase("petals");

    // Mob targeting must see the flowers' newly committed positions. Refresh
    // both the LOD list and broadphase after player movement instead of asking
    // AI to make this tick's decision from last tick's coordinates.
    //
    // Two lists, because two questions are being asked. EVERY flower is an
    // observer for the mob LOD and for the spawner's wake-up pass, bots
    // included: a bot fighting a mob is something worth simulating properly,
    // and a bot standing in a band is something that band has to be awake for.
    // A bot in that list can no longer inflate anything -- a band holds the
    // population its own area buys whether anyone is there or not, and being
    // looked at only decides how much of it is currently an entity.
    //
    // The HUMAN list is what the arena and the maze are filled for: those are
    // generated realms with no bands, ModeSpawner stocks each one whole while
    // somebody is in it, and a bot has no business keeping one populated.
    lockCameras();
    collectViewBoxes(world_, replicator_.viewportReach, observerViews_);
    movement_->observerReach = replicator_.viewportReach;
    activePlayers_.clear();
    Query<PlayerTag, Transform> players{world_};
    // Collect matching players.
    // Callback time O(1), space O(1) (amortized).
    players.each([&](Entity, PlayerTag&, Transform& transform) {
        activePlayers_.push_back({transform.position, transform.realm});
    });
    humanPlayers_.clear();
    humanLaps_.clear();
    for (const auto& entry : sessions_) {
        if (!entry.second.playing()) continue;
        if (const Transform* transform = world_.tryGet<Transform>(entry.second.entity)) {
            humanPlayers_.push_back({transform->position, transform->realm});
            const PlayerInput* input = world_.tryGet<PlayerInput>(entry.second.entity);
            if (input == nullptr || !afkForSpawns(*input)) {
                humanLaps_.push_back({transform->position, transform->realm});
            }
        }
    }
    serviceUniversalPetalRings(nowMillis);
    fileBodies(world_, grid_, observerViews_);
    markTickPhase("broadphase");
    streamEndlessTerrain();
    markTickPhase("endless terrain");

    // The reference server resolves flower bodies and the petal ring inside
    // the player pipeline, before moveEnemies(). Keep that temporal boundary:
    // a mob cannot escape a petal it was already touching by moving first.
    combat_->beginTick(world_, nowMillis, dt, events_);
    petals_->applySelfDamage(world_, *combat_, nowMillis);
    combat_->runContactPhase(world_, grid_, content(), nowMillis);
    serviceUniversalPetalRings(nowMillis);
    markTickPhase("contact");

    mobAi_->run(world_, *terrain_, grid_, observerViews_, nowMillis, net::kTickSeconds, commands_);
    markTickPhase("mob ai");
    runUniversalDashes(world_, content(), nowMillis, rng_);
    movement_->runWorldPhase(world_, *terrain_, nowMillis, net::kTickSeconds);
    markTickPhase("mob movement");
    serviceAdminCursorActions();
    serviceAdminCursor();
    // After the bodies have moved, as gardn places its segments: whatever
    // pushed a bead this tick swings the chain rather than being undone.
    mobAi_->placeChains(world_, *terrain_, observerViews_);
    // AFTER the mobs have moved, for the reason a flower's ring is placed
    // after its own movement: a seat is a rigid offset from the body, and a
    // ring carried before the body moves trails it by a tick.
    mobAi_->tickPetalRings(world_, commands_, nowMillis);
    petals_->placeBrambles(world_);

    // Combat exact-tests current transforms, but its candidate set comes from
    // this grid. Rebuild after mob/projectile flight so a cell crossing cannot
    // make a real overlap invisible for one tick.
    fileBodies(world_, grid_, observerViews_);
    markTickPhase("regrid");
    combat_->runWorldPhase(world_, grid_, content(), nowMillis, dt);
    serviceUniversalPetalRings(nowMillis);
    // A summoning shot -- the spaceship's -- is only SEEN landing by combat;
    // the summon is the ring's, made once combat has stopped walking the world.
    petals_->landShots(world_, content(), combat_->shotLandings(), terrain_.get());
    markTickPhase("combat: shot landings");
    // So is a C++ a yin yang landed on; the C-- it becomes is the spawner's.
    for (const MobConversion& conversion : combat_->conversions()) {
        spawning_->convertMob(world_, *terrain_, content(), conversion.mob, conversion.into, nowMillis,
                              rng_);
    }
    // And a mob a divider landed on. The petal breaks only if the mob came
    // apart, and then whatever else it touched this tick stays whole.
    for (const MobDivision& division : combat_->divisions()) {
        if (!world_.isAlive(division.petal)) continue;
        if (spawning_->divideMob(world_, *terrain_, content(), division.mob, division.pieces, nowMillis,
                                 rng_)) {
            petals_->breakSlot(world_, content(), division.owner, division.slot, nowMillis, events_);
        }
    }
    markTickPhase("combat: conversions");
    spawning_->run(world_, *terrain_, content(), activePlayers_, rng_, nowMillis, net::kTickSeconds,
                   commands_);
    // What this tick's dead leave behind -- a tomb's mummy, its opened shell
    // -- read while combat's corpses are still in the world.
    {
        std::vector<Entity> deadMobs;
        for (const CombatSystem::DeathRecord& death : combat_->deaths()) {
            if (!death.wasPlayer) deadMobs.push_back(death.entity);
        }
        spawning_->answerDeaths(world_, *terrain_, content(), deadMobs, rng_, nowMillis,
                                net::kTickSeconds, commands_);
    }
    markTickPhase("spawning");
    // After combat, so a dungeon cleared this tick drops its nest this tick,
    // and before loot, so the nest's drops are rolled in the same pass.
    dungeons_->run(world_, *terrain_, content(), *spawning_, *combat_, rng_, nowMillis, commands_);
    // The arena and the maze are filled whole rather than by viewport, and only
    // while someone is in them.
    modes_->run(world_, *terrain_, content(), *spawning_, grid_, humanPlayers_, humanLaps_, rng_,
                nowMillis);
    runCustomPetalDrops(nowMillis);
    // Every flower, bots included, is somebody an NPC can turn to look at.
    npcs_->run(world_, *terrain_, content(), activePlayers_, nowMillis);
    if (nowMillis >= nextMarketGiftCheckMillis_) {
        nextMarketGiftCheckMillis_ = nowMillis + 1000;
        for (const auto& site : npcs_->marketGiftSites(world_, nowMillis))
            loot_->spawnPublicMobLoot(world_, content(), rng_, content().mobIndex("bee"), Rarity::Ultra,
                                      site.position, site.realm);
    }
    markTickPhase("modes+npcs");
    loot_->run(world_, grid_, content(), rng_, nowMillis, dt, commands_, events_);
    markTickPhase("loot");

    // A pickup is a world event; owning it is an account fact. The loot system
    // deliberately knows nothing about the database, so the hand-off is here.
    bankPickups();
    // And what is lying here for somebody who has gone to another server.
    if (shard_) shBankAbsentLoot(nullptr, nowMillis);
    // Same reasoning for kills: combat marks the corpse, the account keeps the
    // tally. Runs before the reaper, while MobType is still readable.
    bankKills();
    stepFarmingBoost(nowMillis);
    // After every death of the tick is in, the dungeons' and the Undead's
    // included: each mob a flower or its pet killed is a totem stack.
    petals_->creditKills(world_, *combat_, nowMillis);

    // The spawner has no view of the socket list, so it queues the bosses it
    // admitted rather than announcing them.
    announceBossSpawns();
    markTickPhase("banking");
    stepTrials(nowMillis);
    stepWaves(nowMillis);
    markTickPhase("waves+trials");
}

// Remove dead entities from the world.
// Time O(entities + T), space O(entities + S) (including removal handlers).
void GameServer::reapDead() {
    // Death is a component, not a destroy, so everything later in the SAME tick
    // still sees the entity -- a mob that dies during combat must still be
    // there for the loot system to read its contributor list. The actual
    // destroy happens here, once, at the end.
    Query<Dead> dead{world_};
    std::vector<Entity> doomed;
    dead.collect(doomed);
    for (const Entity e : doomed) {
        const bool isPlayer = world_.has<PlayerTag>(e);
        Session* session = isPlayer ? sessionForEntity(e) : nullptr;
        // A bot has no session, so the roster is what tells a bot's body apart
        // from a flower whose connection simply went away.
        Bot* bot = isPlayer && session == nullptr ? botForEntity(e) : nullptr;

        // A player's corpse KEEPS its Dead tag, which is what puts the dead
        // face and the dead state on the wire and what makes every system step
        // over the body. That means this loop meets the same corpse on every
        // later tick, so everything below has to happen exactly once.
        if (isPlayer) {
            if (session == nullptr && bot == nullptr) {
                // Nobody is watching through this body and nothing owns it. It
                // leaves no corpse and no death notice, and its ring goes with
                // it: a petal outliving its owner orbits a point in space
                // forever. So do its pets: a splitter half killed in combat is
                // reaped on the tick it died, AFTER the ring pass, so the pass
                // that recalls a downed flower's summons never sees it down.
                destroyBody(e);
                continue;
            }
            if (session != nullptr ? session->deathReported : bot->deathAnnounced) continue;
        }

        // A fired petal became its shot (PetalInstance::launched): no death
        // for the client to fade out on the ring.
        const PetalInstance* fired = world_.tryGet<PetalInstance>(e);
        if (world_.has<NetId>(e) && (fired == nullptr || !fired->launched)) {
            const Transform* transform = world_.tryGet<Transform>(e);
            events_.killed(world_.get<NetId>(e).value, transform ? transform->position : Vec2{},
                           transform ? transform->realm : Realm::Overworld);
        }

        if (isPlayer) {
            if (session != nullptr) {
                session->deathReported = true;
                // Record the actual death before a corpse can move or be removed by Continue.
                const Transform& fallen = world_.get<Transform>(e);
                session->checkpoint.origin = RealmPoint{fallen.position, fallen.realm};
                clearHelCorruption(*session);
                // In the ring a death hands the run over to the killer before
                // anything is written down.
                if (session->arena) settleArenaDeath(*session, world_.get<Dead>(e).killer);
                offerSacrifice(*session, e);
                persistPlayer(*session);
                if (net::Connection* connection = listener_.find(session->connection)) {
                    ByteWriter w;
                    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Died));
                    w.str(killerLabel(world_, world_.get<Dead>(e).killer));
                    w.u32(0);
                    w.u32(tick_);
                    connection->send(w);
                }
            } else {
                // A bot leaves a corpse too, which is not tidiness: bots carry
                // yggdrasil for each other and actively path to each other's
                // bodies, and a body destroyed on the tick it died is one
                // nothing can ever revive. maintainBots owns the replacement
                // and takes this body away when it builds the new one.
                bot->deathAnnounced = true;
            }
            if (Health* health = world_.tryGet<Health>(e)) {
                health->current = 0;
            }
            // A corpse lies where it fell, at whatever angle it fell at. The
            // roll is the server's so every client sees the same body.
            if (Transform* transform = world_.tryGet<Transform>(e)) {
                transform->angle = rng_.angle();
            }
            continue;
        }
        commands_.destroy(e);
    }
}

// Send each player a snapshot of their surroundings.
// Time O(entities + viewers * snapshotCost), space O(entities + tracked + packets).
void GameServer::replicate(double nowMillis) {
    Replicator::Frame frame;
    frame.tick = tick_;
    frame.snapshotIndex = ++snapshotIndex_;
    frame.nowMillis = nowMillis;
    frame.motionLeadMillis = motionLeadMillis_;
    frame.events = &events_;

    // Reused across recipients rather than allocated per session: it is at
    // most three entities and almost always none.
    std::vector<Entity> squadBodies;
    std::vector<Entity> guildMapBodies;
    // Every client's gather reads one listing of the world, taken here: no
    // build changes the world, so it holds for the whole loop.
    refreshGuildBodies();
    // Before the listing, so a moderator's new body after a respawn is never
    // listed as visible, not even for one snapshot.
    for (auto& entry : sessions_) applyModInvisible(entry.second);
    BoardResults boards;
    replicator_.beginPass(world_, nowMillis);
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (!session.playing()) continue;
        net::Connection* connection = listener_.find(session.connection);
        if (!connection) continue;
        // A connection still holding what it was sent is not handed more. Sent
        // anyway, every snapshot waits behind the ones before it: a player on
        // a slow line sees -- and steers -- a world seconds old, and the queue
        // only grows until the backlog cap drops them. Skipped, the view is
        // untouched, so the next snapshot that does go is a delta against the
        // last one that went and carries everything this one would have.
        // On a shard the session is an adopted connection that hands each
        // frame straight on to the player's socket at this server's door, so
        // the backlog that counts is that socket's.
        std::size_t backlog = connection->backlogBytes();
        if (shard_) backlog += shDoorBacklogBytes(session);
        if (backlog > kSnapshotBacklogBytes) {
            ++skippedSnapshots_;
            // Not the pickups, though. The rest of this tick's events are
            // cosmetic and are cleared after this pass. But a pickup cue is how
            // the client learns an item went into its bag: lose it and the item
            // never shows in "Collected this run", and the drop just vanishes
            // from the next snapshot as if it had expired. So the client's own
            // cues wait for the next snapshot it is sent. That is when a busy
            // fight (an apex, ten copies of every drop) backs a connection up.
            if (const NetId* self = world_.tryGet<NetId>(viewpointOf(session))) {
                std::vector<WireEvent>* held = nullptr;
                for (const WireEvent& event : events_.events()) {
                    if (event.kind != net::EventKind::PickedUp || event.otherNetId != self->value) {
                        continue;
                    }
                    if (held == nullptr) held = &heldPickupCues_[session.connection];
                    if (held->size() < kMaxHeldPickupCues) held->push_back(event);
                }
            }
            continue;
        }

        // Revalidate even when a modified client stops reporting its window.
        // Removing camera equipment must revoke the previously granted view.
        if (PlayerLocation* own = world_.tryGet<PlayerLocation>(session.entity)) {
            own->viewport =
                claimableViewport(world_, session.entity, content(), own->viewport.x, own->viewport.y);
        }

        collectSquadBodies(session, squadBodies);
        collectGuildBodies(session, guildMapBodies);
        syncGuildMap(session, *connection, guildMapBodies);
        // Guildmates are streamed from any distance, exactly as squadmates are.
        for (const Entity body : guildMapBodies) {
            if (std::find(squadBodies.begin(), squadBodies.end(), body) == squadBodies.end()) {
                squadBodies.push_back(body);
            }
        }
        if (const auto* viewer = world_.tryGet<Transform>(viewpointOf(session))) {
            Query<UniversalBoss, Transform, Body> bosses{world_};
            // Collect matching bosses.
            // Callback time O(1), space O(1) (amortized).
            bosses.each([&](Entity e, UniversalBoss& boss, Transform& at, Body& body) {
                if (at.realm != viewer->realm || !isStanding(world_, e)) return;
                const double gap = distance(at.position, viewer->position);
                bool visible = false;
                if (const auto* type = world_.tryGet<MobType>(e)) {
                    const auto& config = content().mob(type->configIndex);
                    if (universalUsesLasers(config, boss.phase))
                        visible |=
                            gap <= universalLaserShape(body.radius, config.visualScale).outer + 1200.0;
                }
                if (visible) squadBodies.push_back(e);
            });
        }
        frame.alwaysVisible = squadBodies.empty() ? nullptr : &squadBodies;
        frame.seesModInvisible = chatModerates(session) || effectiveAdmin(session);

        // Built around the flower this client is WATCHING, which is another
        // player's while an admin steers it -- and culled to the window this
        // client reported, which is its own body's claim, not that flower's:
        // the steered player's own stream keeps the box their screen asked
        // for. Nothing here decides whether the control still holds;
        // serviceControl did, this tick, and every way out of it since has
        // ended it on the spot.
        const Entity viewpoint = viewpointOf(session);
        frame.viewport.reset();
        if (viewpoint != session.entity) {
            if (const PlayerLocation* own = world_.tryGet<PlayerLocation>(session.entity)) {
                frame.viewport = own->viewport;
            }
        }
        // Worked out here rather than read off the body: a teleport this tick
        // may have put it on another map since lockCameras ran.
        frame.viewOffset = Vec2{};
        if (const Transform* at = world_.tryGet<Transform>(viewpoint)) {
            Vec2 drawn{kViewportWidth, kViewportHeight};
            if (frame.viewport) {
                drawn = *frame.viewport;
            } else if (const PlayerLocation* location = world_.tryGet<PlayerLocation>(viewpoint)) {
                drawn = location->viewport;
            }
            frame.viewOffset = terrain_->cameraCentre(at->position, drawn, at->realm) - at->position;
        }

        const auto held = heldPickupCues_.find(session.connection);
        frame.heldEvents = held != heldPickupCues_.end() ? &held->second : nullptr;
        scratch_.clear();
        replicator_.build(world_, viewpoint, views_[session.connection], frame, scratch_);
        frame.heldEvents = nullptr;
        if (!scratch_.empty()) {
            connection->send(scratch_);
            if (held != heldPickupCues_.end()) heldPickupCues_.erase(held);
        }
        sendMobDamageBoard(session, *connection, nowMillis, boards);
    }
    replicator_.endPass();
}

// Broadcast the debug stats.
// Time O(sessions + items + T), space O(S).
void GameServer::broadcastDebugStats() {
    // Drained whether or not anyone is listening, so a window that spanned an
    // empty server does not pour its samples into the first client to join.
    const double avgMillis = debugTickSamples_ > 0 ? debugTickAccumMillis_ / debugTickSamples_ : 0.0;
    const double maxMillis = debugTickMaxMillis_;
    const int ticks = debugTickSamples_;
    debugTickAccumMillis_ = 0;
    debugTickMaxMillis_ = 0;
    debugTickSamples_ = 0;

    bool anyone = false;
    for (const auto& entry : sessions_) {
        if (entry.second.authenticated()) {
            anyone = true;
            break;
        }
    }

    ByteWriter w;
    if (anyone) {
        w.u8(static_cast<std::uint8_t>(net::ServerMessage::DebugStats));
        w.f64(static_cast<double>(residentBytes()));
        w.f64(static_cast<double>(heapBytes()));
        w.f32(static_cast<float>(avgMillis));
        w.f32(static_cast<float>(maxMillis));
        w.u16(static_cast<std::uint16_t>(std::min(ticks, 0xFFFF)));
        // Only the phases that ran this window: an idle server stops at the
        // idle gate, and rows of zeroes would say the work was free rather
        // than that it never happened.
        std::uint8_t ran = 0;
        for (const TickPhaseTotal& phase : tickPhaseTotals_)
            ran += phase.runs > 0 ? 1 : 0;
        if (tickOtherTotal_.runs > 0) ++ran;
        w.u8(ran);
        // Store the next value.
        // Callback time O(bytes), space O(bytes).
        const auto put = [&w](const TickPhaseTotal& phase) {
            if (phase.runs <= 0) return;
            w.str(phase.name);
            w.f32(static_cast<float>(phase.totalMillis));
            w.f32(static_cast<float>(phase.maxMillis));
            w.u16(static_cast<std::uint16_t>(std::min(phase.runs, 0xFFFF)));
        };
        for (const TickPhaseTotal& phase : tickPhaseTotals_)
            put(phase);
        put(tickOtherTotal_);
    }
    for (TickPhaseTotal& phase : tickPhaseTotals_)
        phase = TickPhaseTotal{phase.name};
    tickOtherTotal_ = TickPhaseTotal{tickOtherTotal_.name};
    if (!anyone) return;
    // Process each connection.
    // Callback time O(bytes + frames), space O(bytes).
    listener_.each([&](net::Connection& connection) {
        // A client whose flower is on another server hears of that one.
        const Session* session = sessionFor(connection.id());
        if (session && hearsHere(*session) && !playingElsewhere(*session)) connection.send(w);
    });
}

} // namespace flix

namespace flix {

// -- AFK check (shared/game/afk_check.h) ---------------------------------------

namespace {
/// Every this much played time a coin is tossed for a check, whatever the
/// player is doing, and at no other time.
constexpr double kAfkMarkMillis = 30.0 * 60.0 * 1000.0;
constexpr double kAfkMarkChance = 0.5;
/// Somebody gone this long starts over.
constexpr double kAfkForgetMillis = 60.0 * 60.0 * 1000.0;
}  // namespace

void GameServer::stepAfkChecks(double nowMillis) {
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (session.connection == 0 || session.userId.empty()) continue;
        net::Connection* peer = listener_.find(session.connection);
        const bool here = session.playing() && peer != nullptr;
        const auto known = afkWatch_.find(session.userId);
        if (!here) {
            if (known == afkWatch_.end() || known->second.connection != session.connection) continue;
            // Off the field with a check open: it is asked again on the way
            // back in, so dying or leaving does not get out of it.
            AfkWatch& watch = known->second;
            if (watch.id != 0) {
                watch.id = 0;
                watch.owed = true;
                if (peer != nullptr) {
                    sendNotice(*peer, net::NoticeSeverity::Info,
                               std::string(afk_check::kTag) + "done");
                }
            }
            continue;
        }
        AfkWatch& watch = known != afkWatch_.end() ? known->second : afkWatch_[session.userId];
        if (watch.connection != session.connection) {
            // Back on a new connection, whose client has no card up.
            watch.connection = session.connection;
            if (watch.id != 0) {
                watch.id = 0;
                watch.owed = true;
            }
            watch.lastSeenMillis = 0;
        }
        // Capped, so time spent off the field does not count.
        if (watch.lastSeenMillis > 0) {
            watch.playedMillis += std::clamp(nowMillis - watch.lastSeenMillis, 0.0, 1000.0);
        }
        watch.lastSeenMillis = nowMillis;

        if (watch.id != 0 && nowMillis >= watch.deadlineMillis) {
            // Out of time: back to the title screen, as an admin's kick.
            watch.id = 0;
            leaveWorld(session);
            ByteWriter w;
            w.u8(static_cast<std::uint8_t>(net::ServerMessage::LeftWorld));
            peer->send(w);
            sendProfile(session, *peer);
            sendNotice(*peer, net::NoticeSeverity::Info, std::string(afk_check::kTag) + "done");
            sendNotice(*peer, net::NoticeSeverity::Warning,
                       "You were sent back to the title screen for failing the AFK check.");
            continue;
        }
        bool ask = watch.owed;
        if (watch.playedMillis >= kAfkMarkMillis) {
            // At the mark, either way the next one is thirty minutes off.
            watch.playedMillis -= kAfkMarkMillis;
            ask = ask || rng_.range(0.0, 1.0) < kAfkMarkChance;
        }
        if (ask && watch.id == 0) openAfkCheck(session, *peer, nowMillis);
    }
    // Forget the players who have been gone a while.
    for (auto it = afkWatch_.begin(); it != afkWatch_.end();) {
        it = nowMillis - it->second.lastSeenMillis > kAfkForgetMillis ? afkWatch_.erase(it)
                                                                     : std::next(it);
    }
}

void GameServer::openAfkCheck(Session& session, net::Connection& peer, double nowMillis) {
    AfkWatch& watch = afkWatch_[session.userId];
    watch.connection = session.connection;
    watch.lastSeenMillis = nowMillis;
    watch.owed = false;
    watch.shown = false;
    watch.id = nextAfkId_++;
    if (nextAfkId_ == 0) nextAfkId_ = 1;
    watch.path = afk_check::makePath([&](int n) {
        return static_cast<int>(rng_.next() % static_cast<std::uint64_t>(n));
    });
    watch.sentMillis = nowMillis;
    // Until the client says the card is on the screen; see handleAfkAnswer.
    watch.deadlineMillis = nowMillis + afk_check::kUnseenSeconds * 1000.0;
    sendNotice(peer, net::NoticeSeverity::Info,
               std::string(afk_check::kTag) + std::to_string(watch.id) + ":" +
                   afk_check::encodePath(watch.path) + ":" +
                   std::to_string(static_cast<int>(afk_check::kAnswerSeconds)));
}

bool GameServer::handleModAfk(Session& session, net::Connection& connection,
                              const std::string& text) {
    // "/mod afk <name>", any case. Anyone else's "/mod ..." goes on to the
    // moderator console as before, which also says it is not there to a
    // player who is not a moderator.
    std::string lower = text;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const std::string verb = "/mod afk";
    if (lower.compare(0, verb.size(), verb) != 0 ||
        (lower.size() > verb.size() && lower[verb.size()] != ' ')) {
        return false;
    }
    if (!chatModerates(session)) return false;
    std::string name = text.substr(verb.size());
    name.erase(0, name.find_first_not_of(' '));
    name.erase(name.find_last_not_of(' ') + 1);
    if (name.empty() || name.find(' ') != std::string::npos) {
        sendSystem(connection, "Usage: /mod afk &lt;username&gt; - sends that player an AFK check");
        return true;
    }
    std::string wanted = name;
    for (char& c : wanted) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    Session* target = nullptr;
    for (auto& entry : sessions_) {
        std::string user = entry.second.username;
        for (char& c : user) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (user == wanted && entry.second.connection != 0) target = &entry.second;
    }
    const std::string shown = escapedMarkup(name);
    net::Connection* peer = target != nullptr ? listener_.find(target->connection) : nullptr;
    if (target == nullptr || peer == nullptr) {
        sendSystem(connection, "Player \"" + shown + "\" is not online.");
        return true;
    }
    if (!target->playing()) {
        sendSystem(connection, escapedMarkup(target->username) +
                                   " is not in the world right now, so there is nothing to check.");
        return true;
    }
    if (const auto open = afkWatch_.find(target->userId);
        open != afkWatch_.end() && open->second.id != 0) {
        sendSystem(connection, escapedMarkup(target->username) + " already has an AFK check open.");
        return true;
    }
    openAfkCheck(*target, *peer, clockMillis_);
    sendSystem(connection, "Sent an AFK check to " + escapedMarkup(target->username) +
                               ". They have " +
                               std::to_string(static_cast<int>(afk_check::kAnswerSeconds)) +
                               " seconds to finish it.");
    return true;
}

bool GameServer::handleAfkAnswer(Session& session, net::Connection& connection,
                                 const std::string& text) {
    const std::string verb = std::string(afk_check::kAnswerVerb) + " ";
    if (text.compare(0, verb.size(), verb) != 0) return false;
    auto found = afkWatch_.find(session.userId);
    if (found == afkWatch_.end() || found->second.id == 0) {
        // Nothing is open any more, so neither should the card be.
        sendNotice(connection, net::NoticeSeverity::Info, std::string(afk_check::kTag) + "done");
        return true;
    }
    AfkWatch& watch = found->second;
    const std::string rest = text.substr(verb.size());
    const std::size_t space = rest.find(' ');
    if (space == std::string::npos) return true;
    const std::string id = rest.substr(0, space);
    if (rest.compare(space + 1, std::string::npos, afk_check::kShownWord) == 0) {
        // The countdown the player is reading starts now, so this one does too.
        if (id == std::to_string(watch.id) && !watch.shown) {
            watch.shown = true;
            watch.deadlineMillis =
                clockMillis_ + (afk_check::kAnswerSeconds + afk_check::kGraceSeconds) * 1000.0;
        }
        return true;
    }
    const std::vector<afk_check::Point> points = afk_check::decodePoints(rest.substr(space + 1));
    const bool inTime = clockMillis_ - watch.sentMillis >= afk_check::kFastestMillis;
    if (id == std::to_string(watch.id) && inTime && afk_check::judge(watch.path, points)) {
        watch.id = 0;
        sendNotice(connection, net::NoticeSeverity::Info, std::string(afk_check::kTag) + "done");
        sendNotice(connection, net::NoticeSeverity::Good, "AFK check passed.");
    } else {
        sendNotice(connection, net::NoticeSeverity::Info, std::string(afk_check::kTag) + "retry");
    }
    return true;
}

}  // namespace flix
