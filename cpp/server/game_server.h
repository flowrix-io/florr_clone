#pragma once
// The authoritative game server: one world, one fixed-rate tick, N clients.
//
// Everything the simulation needs is owned here and passed down. Systems hold
// no global state and no references to each other -- they are given the world
// and whatever read-only services they need, and they communicate through
// components and the command buffer. That is what makes them testable in
// isolation and what keeps the tick order legible in one function.

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "server/account_limits.h"
#include "server/admin_log.h"
#include "server/admin_tiers.h"
#include "server/bot_ai.h"
#include "server/cluster/membership.h"
#include "server/db.h"
#include "server/replication.h"
#include "server/session.h"
#include "server/squads.h"
#include "server/systems/observers.h"
#include "shared/core/world.h"
#include "shared/game/components.h"
#include "shared/game/map_elements.h"
#include "shared/game/skin_likeness.h"
#include "shared/game/spatial.h"
#include "shared/game/terrain.h"
#include "shared/game/trials.h"
#include "shared/game/waves.h"
#include "shared/net/admin_db.h"
#include "shared/net/transport.h"

namespace flix {

class MovementSystem;
class MobAiSystem;
class PetalSystem;
class CombatSystem;
class SpawnSystem;
class ModeSpawner;
class LootSystem;
class NpcSystem;
class DungeonSystem;
struct UniversalParticipant;
struct UniversalDamageLedger;

namespace account_search {
struct Query;
} // namespace account_search

namespace testsupport {
/// The test suite's friend of GameServer; tests/server_harness.h defines it
/// and says what it is for.
struct GameServerPeer;
} // namespace testsupport

/// One loadout slot as the body in a given realm wears it: the account's
/// petal, or the maze's shifted-and-benched version of it. See wornSlot().
struct WornSlot {
    std::uint16_t petalIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
};

/// The dense petal index behind a key an account's bag files a stack under
/// ("petal_rose"), or kInvalidIndex for a key this build has no petal for.
/// Defined in inventory.cpp beside inventoryKey(), which is the one place
/// the two spellings meet; declared here for the other server files that read
/// a bag -- the dashboard's inventory view -- so they do not grow a second.
std::uint16_t petalIndexFromInventoryKey(const std::string& key);

/// The type tag a notification row carries, as the wire enum: the four the
/// browser build stored (super_craft, unique_craft -- eternal's craft, which
/// keeps the old name in the database; eternal_craft is read too --
/// apex_craft, star_code) and the titan forge's
/// universal_craft. Anything else is Generic, which is also
/// what an older notification with no type reads as. The one list of tags
/// there is: the feed reads rows through it, and `/admin notification` refuses
/// a tag it answers Generic for. Defined in notifications.cpp.
net::NotificationKind notificationKind(const std::string& type);

/// Milliseconds since the first call, from a steady clock.
///
/// The simulation's clock: every `nowMillis` a system is handed comes from
/// here, so anything that has to place itself on the same timeline -- an
/// admin-spawned mob's lifetime, a cooldown -- must read it rather than a
/// clock of its own.
double monotonicMillis();

/// The least one pass of a native server loop may take, waiting included.
///
/// A pass normally waits in its sockets' poll until the next tick is due, but
/// several have nothing to wait in -- a shard handing its rows back polls with
/// no timeout, a host between two servers has no socket at all, a gateway and
/// its own simulation wait a millisecond between them, and a poll with no
/// descriptor returns at once -- and a loop over those is a core at 100%
/// doing nothing. One millisecond caps it at a thousand passes a second, and
/// is the most a packet that lands in the rest waits for it.
inline constexpr double kMinPassMillis = 1.0;

/// Sleeps out what is left of kMinPassMillis since `passStartedMillis` (a
/// monotonicMillis() reading). Native only: under Node the loop is a timer
/// and blocking it is what would stop every message from arriving.
void restAfterPass(double passStartedMillis);

/// Hard ceiling on the bot population, whatever the target arithmetic or an
/// admin override says. Named here rather than in game_server.cpp because the
/// console quotes it back in `/admin set_bot_count`'s usage line.
///
/// Twice the browser build's MAX_BOT_COUNT, deliberately: a bot costs this
/// server about 0.02ms of tick, so a hundred of them is around two
/// milliseconds of a thirty-three millisecond budget, and the ceiling exists
/// to stop an operator asking for something absurd rather than to hold a line
/// the machine cannot cross. The DEFAULT population is untouched -- that is
/// kBotTargetTotalPlayers, and this only bounds what `set_bot_count` may ask
/// for.
inline constexpr int kMaxBots = 100;

struct ServerConfig {
    std::uint16_t port = 2096;
    /// How long a dropped player's flower waits in the world for them to come
    /// back (GameServer::parkSession). 0 takes it out at once, as a disconnect
    /// always used to; the test harness runs that way unless a test asks.
    double reconnectGraceMillis = 10000.0;
    /// Empty keeps the deployed server's existing all-interface bind. Local
    /// testing passes 127.0.0.1 so an admin-enabled test database is never
    /// exposed to another machine on the LAN.
    std::string bindHost;
    std::string dataDir = "data";
    std::string databasePath = "inventory.json";
    std::uint64_t worldSeed = 0x464C4F5752495831;
    /// TLS material, used only by the emscripten build. With it the listener
    /// serves https and offers WebTransport alongside WebSocket; without it,
    /// plain http and WebSocket only -- WebTransport is secure-context only
    /// and cannot be offered at all. The native build speaks TCP and ignores
    /// both.
    std::string certPath;
    std::string keyPath;
    /// Directory the emscripten build serves the client from, over the same
    /// port the game itself uses. Empty means the build directory the server
    /// module was loaded from. Unused natively.
    std::string webRoot;
    /// How many bots to keep in the world, or -1 for the usual population
    /// (kBotTargetTotalPlayers minus the humans online). Zero is a world with
    /// no bots in it at all.
    ///
    /// Here for the tests. Bots are spread over every biome a player can join
    /// (botBiomes()), the overworld a test joins into among them, and each is
    /// born in the doors and beginner bands a joining player is put down in
    /// (pickBotSpawn) -- which is what a live server WANTS and what makes
    /// "these two flowers are the only ones in sight" or "this mob lived long
    /// enough to fire" impossible to state. `/admin set_bot_count` is the same
    /// knob at run time; this is the one a harness can set before the first
    /// tick.
    int botCount = -1;
    /// The `/admin db` key to use as is, instead of the one in the key file
    /// beside the database. Empty means the file. Only the offline page sets
    /// it: its server is a browser tab with no file anybody can open, and a
    /// key seeded from its address and secret would differ per install -- and
    /// that machine is the player's own anyway.
    std::string fixedAdminDbKey;
    /// The bcrypt cost new passwords are hashed at, or 0 for the database's
    /// own (crypto::kBcryptDefaultCost). Only the test harness sets it: at the
    /// default, every registration and every password change is a fifth of a
    /// second of CPU, which is the point in production and nothing but a wait
    /// in a test.
    int passwordCost = 0;
    /// Sharding (cpp/docs/ARCHITECTURE.md). Alone is the whole game in one
    /// process. The Gateway holds the accounts and the sockets of clients with
    /// no flower out, and simulates nothing; each Shard dials it, simulates the
    /// biomes it is given, and is dialled by the clients playing there.
    enum class Role : std::uint8_t { Alone, Gateway, Shard };
    Role role = Role::Alone;
    /// A shard: the gateway it dials -- its game port, `port` there, which
    /// takes its servers' links as well as its players -- and a name for logs.
    std::string gatewayHost = "127.0.0.1";
    std::uint16_t gatewayPort = 2096;
    std::string shardName;
    /// What proves either end to the other. Both refuse an empty one.
    std::string clusterSecret;
    /// The gateway: how many servers to wait for before the biomes are first
    /// dealt out. Two at least, since no server is ever given all of them.
    int expectedShards = 2;
    /// The gateway: simulates a share of the biomes itself, as well (ServerHost).
    bool simulates = false;
    /// A shard: the file its copy of the database is kept in, or empty to be
    /// sent none.
    std::string copyPath;
    /// A shard: the gateway's own simulation, in its process (ServerHost).
    bool localShard = false;
    /// Where clients that come through the game's proxy (Cloudflare) reach
    /// this server: its own hostname there. A port of 0 is whichever port the
    /// client already uses (443 behind Cloudflare). With no host, only clients
    /// that dial straight to the ports can be sent to it: a shard is reached at
    /// the address its link comes from on `port`, a gateway at the one its
    /// servers dial. Behind Cloudflare, every server needs one.
    std::string publicHost;
    std::uint16_t publicPort = 0;
    /// A shard: its record of the rows lent to it (cluster/lease_journal.h),
    /// or empty to keep it in memory only.
    std::string leaseJournalPath;
    /// What `/admin cluster` made of this server, and the file that says so.
    /// An empty path is a server no command links: one whose part was given on
    /// its command line, or that has no file to keep it in.
    cluster::Membership membership;
    std::string membershipPath;
    /// The longest one pass of the loop waits on its sockets.
    int maxPollMillis = 5;
    /// Whether the hourly rift rolls (server/waves.cpp): on the hour, by the
    /// wall clock, a one-in-five chance of a rift in a random biome (any
    /// authored map but the Infinite realm or the maze) when no game of waves
    /// is open. Only the test harness turns it off, so that a test which
    /// happens to run across an hour is not handed a rift it never asked for.
    bool hourlyRifts = true;
};

class GameServer : public net::TransportHandler {
public:
    GameServer();
    ~GameServer() override;

    /// Loads content and the database, generates the world, and binds the
    /// port. Returns false with `errorOut` set on any failure -- a server that
    /// cannot load its accounts must not start and silently serve none.
    bool start(const ServerConfig& config, std::string& errorOut);

    /// Runs until stop() is called or a signal is caught.
    void run();

    /// One pass of that loop: service the network, and tick if a tick is due.
    /// Returns false once the server is finished. run() is a loop over this;
    /// the emscripten build cannot own the loop -- blocking the Node event
    /// loop is what would stop every WebSocket message from ever arriving --
    /// and drives this from a timer callback instead.
    bool step();

    /// How long until step() will tick.
    double millisUntilTick() const;

    /// step()'s network half alone, with nothing ticked: every message that
    /// has arrived is handled and whatever that answered leaves now. The
    /// emscripten build calls it the moment bytes land, so a request is not
    /// left waiting out the 60 Hz timer that drives step(). Does nothing once
    /// the server has stopped.
    void serviceArrivals();

    /// Takes every body out of the world as a disconnect would (so XP, a ring
    /// run and a split are settled onto the account), saves the database, then
    /// drops the listener. run() does this on the way out; the emscripten
    /// build calls it when step() first returns false.
    void shutdown();

    /// The flush without the stop: every playing account is written to the
    /// database and the database to disk, and the server carries on. What
    /// the periodic save does on its own timer, and what the `save` console
    /// command and the offline page's unload handler do on demand -- a tab
    /// that is closing has no shutdown() coming, only this. Returns how many
    /// accounts were written.
    std::size_t persistAll();

    /// Makes the account signed in with `sessionToken` a permanent admin, and
    /// tells its live session so. When `requiredUsername` is nonempty, the
    /// resolved account must have that username. The offline build does not
    /// use that optional gate; every local account owns its isolated world.
    ///
    /// Keyed on the token the client was ISSUED, never on a name: the account
    /// the grant lands on is the database's answer for a credential the server
    /// minted (Database::resolveSession), so no string a player chooses -- an
    /// account name, a nameplate -- can aim it. See CLAUDE.md, "Admin rights".
    ///
    /// Deliberately not reachable from a socket: no message carries it and no
    /// chat command calls it.
    bool grantAdmin(const std::string& sessionToken,
                    const std::string& requiredUsername = {});
    /// Offline-build hook: changes only the account identified by the
    /// server-issued session token. The embedded page is its sole caller; no
    /// client message exposes this method in a network build.
    bool setLocalAdmin(const std::string& sessionToken, bool enabled);
    /// Offline-build hook, as setLocalAdmin: puts `count` of petal `petalId`
    /// at `rarity` in the bag of the account the server-issued session token
    /// names. The id need not be content this server has loaded -- the page
    /// gives a petal designed in the skin studio just before it reloads with
    /// that petal added (offline/main.cpp) -- so it is checked for shape only.
    /// No message reaches it.
    bool grantLocalPetal(const std::string& sessionToken, const std::string& petalId,
                         Rarity rarity, int count);

    /// Safe to call from a signal handler: it only stores to an atomic flag,
    /// and the shutdown work itself happens on the main thread.
    void stop() { running_.store(false); }

    /// What a process exiting on this server's own account should exit WITH,
    /// once run() (or the last step()) is done. 0 for an ordinary shutdown --
    /// a signal, a tab closing -- and kRestartExit when the server stopped in
    /// order to be started again.
    ///
    /// The distinction is not cosmetic: a restart has to come back under every
    /// supervisor this is run by, and only a non-zero code does that
    /// everywhere. pm2 with its default autorestart restarts on ANY exit, 0
    /// included -- unless the app lists 0 in stop_exit_codes -- but systemd's
    /// Restart=on-failure (and docker's on-failure policy) restarts only a
    /// non-zero one and reads exit 0 as "this process was meant to end". A
    /// restart that exited 0 would leave such a server down instead of
    /// restarting it -- exactly what `restart` and the last step of `update`
    /// must not do, since nothing else is coming to bring the server back. A
    /// clean shutdown exits 0 for the converse reason: wherever the supervisor
    /// honours it, 0 is the code that means "stay down".
    int exitCode() const { return exitCode_; }

    /// The code a restart exits with. Any non-zero value does the job; 1 is
    /// the one the browser build's memory restart already used.
    static constexpr int kRestartExit = 1;
    /// Stopped to be started again in this process, as the membership file now
    /// says (ServerHost). Never what a process exits with.
    static constexpr int kRelinkExit = 2;

    /// One fixed simulation step. Deliberately does NOT touch the network, so
    /// a test can drive the simulation deterministically without a clock.
    void tick(double nowMillis);

    /// Accepts connections and dispatches whatever has arrived, for up to
    /// `timeoutMillis`. run() interleaves this with tick(); a test drives the
    /// two itself.
    void serviceNetwork(int timeoutMillis);

    /// The sockets serviceNetwork() services. For a test harness that steps
    /// the server itself and needs to see what is still in flight on them.
    net::Listener& listener() { return listener_; }

    World& world() { return world_; }
    /// The account store, for reading. Tests assert against it and the console
    /// reports out of it; nothing outside this class writes to it.
    const Database& database() const { return database_; }
    /// The key `/admin db` asks for as it stands right now: the fixed one, or
    /// what the key file beside the database says (server/admin_db_key.h).
    /// Empty when that file is missing or holds nothing usable, which keeps
    /// the editor shut.
    std::string adminDbKey() const;
    /// That key file, or empty where the key is fixed.
    const std::string& adminDbKeyPath() const { return adminDbKeyPath_; }
    /// The admin log, for the tests.
    const AdminLog& adminLog() const { return adminLog_; }
    /// Whether this server simulates `realm`.
    bool hostsRealm(Realm realm) const { return hosted_.hosts(realm); }
    /// The gateway: the name of the server simulating `biome`, or empty.
    std::string serverOfBiome(const std::string& biome) const;
    /// The gateway: hands `biome` to the server called `server`. False, with
    /// the reason in `why`, when it cannot.
    bool moveBiome(const std::string& biome, const std::string& server, std::string& why);
    /// The gateway: keeps `biomes` ("all" is every one) on the server called
    /// `server` whenever it is up, or with no server named, wherever the
    /// balance puts them. All of them or, with the reason in `why`, none.
    bool assignBiomes(const std::vector<std::string>& biomes, const std::string& server,
                      std::string& why);
    /// The gateway: every server connected, by name.
    std::vector<std::string> serverNames() const;
    /// The gateway: the slot of the server called `name`, or 0.
    int slotOf(const std::string& name) const;
    ServerConfig::Role role() const { return config_.role; }
    /// The gateway: every biome the maps make, and how many rows are on loan.
    std::vector<std::string> biomeNames() const;
    std::size_t leaseCount() const;
    /// A shard: whether the gateway has taken it.
    bool linked() const;
    /// A shard: the slot the gateway gave it, or 0 until it has.
    int shardSlot() const;
    /// The gateway: wants a simulation of its own in this process, for biomes
    /// no server players can reach is fit to have (ServerHost starts it).
    bool wantsLocalSimulation() const;
    /// ServerConfig::maxPollMillis, from now on.
    void setMaxPollMillis(int millis) { config_.maxPollMillis = millis; }
    /// The gateway: the simulation in this same process (ServerHost), whose
    /// clients it hands their sockets over to on its own port; null for none.
    void setLocalSimulation(GameServer* simulation);
    /// The gateway's own simulation: a client's socket the gateway was
    /// holding, which has come to this port with `ticket`, and what it said
    /// after it, in order.
    void takeClient(std::unique_ptr<net::Connection> socket, const std::string& ticket,
                    const std::vector<std::vector<std::byte>>& after);
    const Terrain& terrain() const { return *terrain_; }
    /// Every staged map's annotation layer, and which realm each one is.
    const WorldMaps& worldMaps() const { return worldMaps_; }
    std::size_t playerCount() const;
    /// The biomes the bot population is spread over, by name, in the spawn
    /// picker's order. Public because the claim "evenly, and not into ground
    /// nothing lives on" is one the tests and tools/bot_probe check, and a
    /// checker that rebuilt the rule for itself would stop checking it the
    /// first time the rule changed.
    std::vector<std::string> botBiomeNames() const;

    // net::TransportHandler
    void onConnect(net::Connection& c) override;
    void onMessage(net::Connection& c, ByteReader& reader) override;
    void onDisconnect(net::Connection& c, const std::string& reason) override;

private:
    // -- sharding: the gateway (server/cluster/gateway.cpp) ------------------

    struct Gateway;
    std::unique_ptr<Gateway> gateway_;
    bool startGateway(std::string& errorOut);
    void gwFlush();
    /// Once per tick: heartbeats, what each server knows of each client,
    /// arrivals that were waiting, and the balance.
    void gwTick(double nowMillis);
    /// The clients asked home and the loans called in before the gateway
    /// stops. True while there is anything still to wait for.
    bool gwDraining();
    void gwLinkOpened(net::Connection&);
    void gwLinkMessage(net::Connection&, ByteReader&);
    void gwLinkClosed(net::ConnectionId, const std::string& reason);
    bool gwHandshake(net::Connection&, ByteReader&, std::uint8_t message);
    void gwSend(int slot, const ByteWriter&);
    void gwReadDistribution();
    void gwWriteDistribution();
    /// The database's copies, kept going (server/cluster/copy.cpp).
    void gwBeginCopy(int slot);
    void gwServiceCopies(double nowMillis, bool everything = false);
    std::string gwCopyState(int slot) const;
    /// The answer to a Hello: whether this build and content are the client's.
    bool writeWelcome(ByteWriter&, std::uint16_t version, std::uint32_t clientContent) const;
    /// The sockets at the gateway's own port.
    void gwDoorOpened(net::Connection&);
    void gwDoorFrame(net::Connection&, ByteReader&);
    void gwDoorClosed(net::Connection&, const std::string& reason);
    /// Where a session's frames go: the client's socket, wherever it is.
    void gwDeliver(net::ConnectionId client, const std::byte* data, std::size_t size);
    /// Sends the client's socket to `slot`'s port, or home to this one for 0.
    void gwRedirect(Session&, int slot);
    /// Where a client is sent to reach the server in `slot`: its proxied
    /// hostname, or its own port for a client that dialled straight. False
    /// when it cannot be reached from where this client is connected.
    bool gwRedirectTarget(const Session&, int slot, std::string& host, std::uint16_t& port);
    /// A client back at this port with the ticket it was sent with.
    void gwAttachHome(net::Connection& socket, Session& greeted, const std::string& ticket);
    /// Hands the sockets that came to this port for its own simulation over to
    /// it. Between polls, never inside one.
    void gwHandOver();
    /// Where the clients that come through the proxy sign in: the domain an
    /// admin gave the gateway, else --public-host.
    void gwOwnAddress(std::string& host, std::uint16_t& port) const;
    /// `/admin shards domain`.
    void runDomainCommand(net::Connection&, const std::vector<std::string>& words);
    /// The domain players who come through the proxy are sent to a server at:
    /// an admin's, else its own --public-host. False for none.
    bool gwDomainOf(int slot, std::string& host, std::uint16_t& port) const;
    /// Whether a server may be given biomes: the players sent to it can get
    /// there. Its domain, if it has one, must not be one found not to reach
    /// it; without one it is reachable only where nobody comes through a
    /// proxy. The gateway's own simulation always is.
    bool gwPlaceable(int slot) const;
    /// Looks at each server's domain: when it changes, and again now and then
    /// (ReachCheck).
    void gwServiceReach(double nowMillis);
    void gwStartReach(int slot, const std::string& host, std::uint16_t port, double nowMillis);
    /// `answered`: 1 it answers, -1 it does not, 0 it cannot be looked at.
    void gwSettleReach(int slot, int answered, const std::string& why, double nowMillis);
    void gwReadDomains();
    void gwWriteDomains();
    /// The session's own connection closed: so does its socket, wherever.
    void gwClientClosed(net::ConnectionId);
    /// Ends a session whose socket is gone.
    void gwDropClient(net::ConnectionId);
    /// The gateway's journal has a server's lease journal up to `seq`.
    void gwNoteTaken(int slot, std::uint64_t seq);
    void gwRecovered(int slot, ByteReader&);
    /// A SquadUpdate or squad invitation `slot` sent the client: where its
    /// squad is.
    void gwNoteSquad(Session&, int slot, std::uint8_t message, std::uint8_t first);
    /// The last of `/admin cluster disconnect`: a server of one, once every
    /// other has gone.
    void gwServiceDisband(double nowMillis);
    void gwServerLost(int slot, const std::string& name);
    /// Whether the frame was another server's business. False means it is
    /// handled here, by the handler a single server would run.
    bool gwRoute(Session&, net::Connection&, net::ClientMessage, ByteReader frame);
    bool gwRouteChat(Session&, net::Connection&, ByteReader frame);
    /// Which server runs an admin command, for a session allowed to run one:
    /// 0 here, -1 every server.
    int gwServerForCommand(Session&, const std::vector<std::string>& words);
    void gwForward(Session&, int slot, ByteReader frame);
    void gwDrainHeld(net::ConnectionId);
    /// Makes sure `slot` knows this client.
    void gwAttach(Session&, int slot);
    void gwJoin(Session&, double viewWidth, double viewHeight);
    /// Takes a waiting flower to its server, if that server can take it now.
    void gwDispatch(Session&);
    void gwArrivalFailed(Session&, const std::string& why);
    /// Everything other servers hold of this client, called in: it has signed
    /// out, or gone.
    void gwRelease(Session&);
    /// Passes on what this side has changed of any row that is out on loan.
    void gwPassEdits();
    void gwTakeRow(const std::string& userId, std::uint32_t lease, int slot, std::uint32_t ack,
                   std::string row);
    void gwLeaseReturned(int slot, ByteReader&);
    void gwTable(int slot, const std::string& key, const std::string& text);
    void gwBuildBiomes();
    int gwSlotOfRealm(Realm) const;
    int gwQuietestSlot() const;
    void gwPlace(double nowMillis);
    void gwHost(std::size_t biome, int slot);
    void gwHandOver(std::size_t biome, int toSlot);
    void gwTellReachable();
    /// Has every server stop to be started again, as this one is about to: an
    /// update on the box is all of theirs.
    void gwRestartServers();
    int gwSquadSlot(Session&);
    /// Opens every guildmate or named player a squad message is about on the
    /// server that will handle it, when they have no body anywhere else.
    void gwAttachForSquad(const std::string& username, int slot);
    void gwBotRaid(const Session&);
    cluster::ClientInfo gwClientInfo(const Session&, int slot) const;
    /// True for a session whose flower another server has.
    static bool playingElsewhere(const Session& s) { return s.elsewhere.slot != 0; }
    void runShardsCommand(Session&, net::Connection&, const std::vector<std::string>& words);
    std::string biomeBreakdownFromServers() const;
    std::string bossTimersFromServers() const;

    // -- linking servers from the game (server/cluster/linking.cpp) ----------

    struct Door;
    struct Probe;
    /// Where other servers dial a server that has a key and is on its own.
    std::unique_ptr<Door> door_;
    /// Finding out whether another server would have this one.
    std::unique_ptr<Probe> probe_;
    void openDoor();
    void doorMessage(net::Connection&, ByteReader&);
    /// A socket of the game's port opened at /link, by a server dialling to
    /// join this one: a dialler of the door, if there is one, and closed
    /// otherwise.
    bool doorTakes(net::Connection&);
    void probeOpened();
    void probeMessage(ByteReader&);
    void probeEnded(std::string why);
    void serviceLinking();
    cluster::Greeting linkGreeting() const;
    /// Writes `membership` down and stops to be started again as it says.
    bool relink(cluster::Membership membership, std::string& errorOut);
    void runClusterCommand(Session&, net::Connection&, const std::vector<std::string>& words);
    /// Has every linked server install the build this one is installing.
    void gwUpdateServers(double restartDelayMillis);

    // -- sharding: a simulation server (server/cluster/shard.cpp) ------------

    struct Shard;
    std::unique_ptr<Shard> shard_;
    /// The realms simulated here: all of them, unless the game is sharded.
    HostedRealms hosted_;
    /// Everything queued, to wherever this process's bytes go.
    void flushNetwork();
    /// Whether this server simulates the map whose boss clock is `biome`'s.
    bool hostsBiome(const std::string& biome) const;
    bool startShard(std::string& errorOut);
    void shService(int timeoutMillis);
    void shFlush();
    void shTick(double nowMillis);
    bool shDraining();
    void shLinkOpened(net::Connection&);
    void shLinkMessage(ByteReader&);
    void shLinkLost(const std::string& reason);
    void shCopyMessage(std::uint8_t message, ByteReader&);
    void shServiceCopy(double nowMillis);
    /// The sockets at this server's own port: clients the gateway sent here.
    void shDoorOpened(net::Connection&);
    void shDoorFrame(net::Connection&, ByteReader&);
    void shDoorClosed(net::Connection&);
    void shAttach(net::Connection& socket, const std::string& ticket);
    /// A frame from a client at this port: carried out here, or asked of the
    /// gateway.
    void shClientFrame(net::ConnectionId client, ByteReader&);
    /// Where a session's frames go: its socket here, or the gateway's to place.
    void shDeliver(net::ConnectionId client, const std::byte* data, std::size_t size);
    /// Closes the client's socket at this port, if it has one, saying nothing.
    void shCloseDoor(Session&);
    /// What the player's socket at this server's door is still holding, or 0
    /// for a session with no socket here.
    std::size_t shDoorBacklogBytes(const Session&) const;
    /// Whether the body stands where the market can be used, as a fence finds.
    bool shAtMarket(Session&);
    /// What a fence tells the gateway about where the body stands: the
    /// cluster::kAtMarket and kAtKillCoins bits.
    std::uint8_t shNpcAccess(Session&);
    /// The rows the lease journal holds that the gateway never took.
    void shRecover(std::uint64_t taken);
    /// Told by the gateway to be a server of one again.
    void shLeave();
    void shSend(const ByteWriter&);
    /// Every row and table changed since the last call, onto the link. Run
    /// before anything else leaves on it.
    void shSendRows();
    void shClient(net::ConnectionId, ByteReader&);
    void shGrant(ByteReader&);
    void shPatch(ByteReader&);
    void shHost(ByteReader&);
    void shRelease(const std::string& biome);
    /// Puts an arriving flower into the world, or sends it back where the
    /// gateway can find it a server.
    void shEnter(Session&, net::Connection&, const cluster::FlowerState&);
    /// Gives a row back: the flower has left, or -- with `onward` -- is on its
    /// way to another server.
    void shReturnLease(Session&, const cluster::FlowerState* onward);
    /// Loans whose flower has left the world since the last look.
    void shReturnIdle();
    /// The flower as another server will need it. Reads only.
    cluster::FlowerState shCapture(Session&, cluster::FlowerState::How);
    /// Carries a flower out to whichever server has `realm`.
    void crossToServer(Session&, Realm, Vec2 position);
    /// A respawn whose door another server has.
    bool respawnElsewhere(Session&);
    /// Empties a realm this server no longer simulates.
    void shClearRealm(Realm);
    std::string shTakeDrops(const std::vector<Realm>&);
    void shPlaceDrops(const std::string&);
    void shHostedChanged();
    void shSendChat(net::ChatChannel, const std::string& author, const std::string& text,
                    std::uint32_t speakerNetId, const std::vector<net::ConnectionId>& recipients);
    void shNotify(const std::string& type, const std::string& message,
                  const std::string& subject);
    void shTitanForged(const Session&, std::uint16_t petalIndex);
    void shUniversalFound(const Session&, std::uint16_t petalIndex);
    void shAskTitanHolder(const Session&, std::uint16_t petalIndex);
    /// A kill earned here by somebody whose row is not on loan here any more.
    void shCreditKill(const std::string& userId, const std::string& mob, Rarity, double stars);
    /// Every drop on this server still reserved for a player who no longer
    /// plays here -- walked to another server, respawned on one, or back on
    /// the title screen -- taken off the ground and sent to the gateway for
    /// their bag. `only`: that session's alone, now; null: everyone's, at most
    /// once a second (`nowMillis` is the tick clock).
    void shBankAbsentLoot(const Session* only, double nowMillis);
    void shTempAdminEnded(net::ConnectionId);
    void shClientClosed(net::ConnectionId);
    void shSquadLeaving(net::ConnectionId, const std::string& toBiome);
    void shSquadArrived(const cluster::SquadState&);
    void restoreBossClock(const std::string& biome, double nowMillis);
    /// Whether a line meant for everyone here goes to this session. On a
    /// server of a sharded game only a flower in the world here hears it: the
    /// rest of the game hears from the gateway.
    bool hearsHere(const Session& s) const { return s.authenticated() && (!shard_ || s.lease != 0); }
    /// `here` to the flowers `isHere` picks out, `elsewhere` to everyone else
    /// signed in, on whatever server they are.
    void announceByPlace(const std::string& here, const std::string& elsewhere,
                         const std::function<bool(const Session&)>& isHere);
    /// Whether this process is the one to tell the session's client about its
    /// account: not a gateway whose client is playing on a server, nor a
    /// server holding no loan for it.
    bool profileIsOurs(const Session& s) const {
        return gateway_ ? s.elsewhere.slot == 0 : !shard_ || s.lease != 0;
    }
    bool ubiquitousRealm(Realm) const;
    /// The bot population as this server's share of the game's.
    int botShareOf(int total) const;
    int botPopulationTarget() const;
    int botOverrideShare() const;
    /// JoinAccepted and what goes with it, for a body just made by a join.
    void welcomeIntoWorld(Session&, net::Connection&);

    /// The test suite's one way past the interface above. A test otherwise
    /// reaches a server only through what is public -- its socket, its world,
    /// the database it reads back -- and this is for the few that must put a
    /// session into a state no message leads to any more: a stage that stopped
    /// saying Playing while its body stood, which a repeated Hello used to
    /// leave. That state is what the second line of defence in onDisconnect,
    /// signOut, leaveWorld, spawnPlayer and endControl is for, and with every
    /// road to it closed, nothing else could tell that code from dead code.
    /// Defined only by the tests, so no shipping build uses it.
    friend struct testsupport::GameServerPeer;

    // -- message handling --------------------------------------------------
    /// The handshake, accepted once per socket: a second Hello closes the
    /// connection rather than resetting the stage under a body.
    void handleHello(Session&, net::Connection&, ByteReader&);

    /// Everything a closed connection's session is owed: its squad told, its
    /// flower saved and taken out of the world, any temporary admin grant
    /// revoked, and the session and its view erased. onDisconnect's body, and
    /// the only place a session ends.
    void endSession(net::ConnectionId);
    /// Holds where a session's living flower stands, for the next join to put
    /// it back there (Database::setLogoutSpot). Only on one plain server, in
    /// an ordinary shared map: not the ring, the maze, a trial, a dungeon copy.
    void rememberLogoutSpot(const Session&);
    /// True for a map a flower may be put back into where it logged out.
    bool resumableRealm(Realm) const;
    /// A dropped socket whose player is out in the world: instead of ending
    /// the session, keeps it -- flower standing still where it was, its mob
    /// damage and loot claims intact, able to take hits and die -- for
    /// ServerConfig::reconnectGraceMillis. False when the session is not one to hold (not
    /// playing, dead, split, in a trial, the ring or the waves, or a sharded
    /// game), and endSession is the caller's to run.
    bool parkSession(net::ConnectionId);
    /// Ends every held session whose time is up or whose flower has died.
    void reapParkedSessions();
    /// Called once a socket has signed in: if the account has a held session
    /// with a living flower, `session` becomes it and the client is put back
    /// in the world exactly where it was. Ends a held session it cannot take.
    void adoptParkedSession(Session&, net::Connection&);
    /// One `[disconnect]` line for a client connection that closed: who, at
    /// what stage, how long it was up and silent, what was queued, and why.
    void logDisconnect(const net::Connection& connection, const std::string& reason) const;
    /// The second line of defence behind the transport's promise that every
    /// closed socket is reported: ends any session whose connection the
    /// listener no longer holds. Logged, because finding one means a path
    /// through the transport has stopped telling us -- the one that did once
    /// left a flower standing in the world for nobody (see Listener::flush).
    void reapSessionsWithoutSockets();
    /// Closes every connection that has not sent its Hello within
    /// kGreetingMillis of opening. Nothing else ever ends a socket that stays
    /// silent, and each one holds a session, a view and a descriptor.
    void reapUngreeted();
    void handleRegister(Session&, net::Connection&, ByteReader&);
    /// A new guest account (Database::createGuest), on Register's limits and
    /// with Register's welcome.
    void handleRegisterGuest(Session&, net::Connection&);
    /// The address-keyed registration limits Register and RegisterGuest share.
    /// False, with the refusal already sent, when they say no.
    bool spendRegistration(const Session&, net::Connection&, const std::string& addressHash);
    /// Signs the socket in to an account that was made on it just now, and
    /// sends everything an authentication sends -- the tail Register and
    /// RegisterGuest share.
    void beginNewAccount(Session&, net::Connection&, const Account&);
    /// Spends one of the socket's login attempts (Session::loginAttemptsAllowed),
    /// or refuses the request with RateLimited and returns false. Every way in
    /// -- register, guest, login, resume -- is on this one budget.
    bool spendLoginBudget(Session&, net::Connection&);
    /// Makes `session` the account `userId`: out of the world first (see
    /// leaveWorld), every other connection on the account replaced, the admin
    /// flags read from the account and from nothing else, and `token` -- or a
    /// fresh one, when it is empty -- as the session's. The welcome is
    /// welcomeSignedIn's.
    void signInAs(Session&, const std::string& userId, const std::string& username,
                  const std::string& token);
    /// What a socket is sent the moment it is signed in: the AuthResult, then
    /// the streak, the whole Profile, the skin catalogue, the guild and the
    /// chat backlog.
    void welcomeSignedIn(Session&, net::Connection&);
    void handleLogin(Session&, net::Connection&, ByteReader&);
    void handleResume(Session&, net::Connection&, ByteReader&);
    void handleChangePassword(Session&, net::Connection&, ByteReader&);
    /// A guest picks its name, once. Renames the account everywhere the server
    /// files it by name -- the database's rows, the guild records, a pending
    /// guild invitation -- and tells the squad and the guild.
    void handleSetUsername(Session&, net::Connection&, ByteReader&);
    void sendSetUsernameResult(net::Connection&, bool ok, const std::string& username,
                               const std::string& reason);
    /// After Database::renameUser has moved the account `userId` from
    /// `oldName` to `newName`: everything else the server files by name -- the
    /// guild records, a pending guild invitation, the skins it authored --
    /// and every signed-in session of the account and the body it plays,
    /// which are each sent a fresh Profile; the squad and the guild are told.
    /// Shared by a guest naming itself and `/admin rename`.
    void carryAccountRename(const std::string& userId, const std::string& oldName,
                            const std::string& newName);
    /// The Account card's privacy switch: stores whether other players'
    /// `/profile` may read this session's account, and answers with a
    /// Profile, whose account flags say what was stored.
    void handleSetProfileHidden(Session&, net::Connection&, ByteReader&);
    /// The Infinite's checkpoints (shared/game/checkpoints.h, checkpoints.cpp):
    /// list, place, teleport to or remove one, answered with Checkpoints.
    void handleCheckpoint(Session&, net::Connection&, ByteReader&);
    /// This session's checkpoints in the realm its flower stands in, the wait
    /// before its next teleport, and `reason` when a request was refused.
    void sendCheckpoints(Session&, net::Connection&, bool ok, const std::string& reason);
    /// The endless realm's map a living flower of this session stands in, and
    /// where (into `position`); null anywhere else, and for a corpse.
    const MapData* checkpointMap(const Session&, Vec2* position = nullptr) const;
    /// The indices into the record's checkpoints of the ones in realm `map`,
    /// in slot order: what a slot number on the wire means.
    std::vector<std::size_t> checkpointSlots(const Session&, const std::string& map) const;
    /// The Infinite's discovered areas (shared/game/discovery.h,
    /// discovery.cpp): the keys anyone has discovered in the endless realm
    /// the asking flower stands in, inside the zone rectangle asked for,
    /// answered with DiscoveredAreas.
    void handleRequestDiscoveredAreas(Session&, net::Connection&, ByteReader&);
    /// Every kDiscoveryCheckMillis: the area under every flower in an endless
    /// realm this server simulates goes into that realm's set; every
    /// kDiscoveryPersistMillis what is new goes into the database.
    void serviceDiscoveredAreas(double nowMillis);
    /// Reads the `discoveredAreas` table, once, on first use.
    void restoreDiscoveredAreas();
    /// Writes every realm's set whose contents changed since it was last
    /// written into the `discoveredAreas` table. Also run before every save.
    void persistDiscoveredAreas();
    /// Logs the ACCOUNT out, not just this connection: every token it holds is
    /// revoked, and every other connection signed into it is signed out too.
    void handleLogout(Session&);
    /// Takes one connection back to Anonymous: its squad left, its body saved
    /// and removed, its temporary admin dropped, and nothing left that names
    /// the account. Touches no token -- revoking those is the caller's
    /// decision.
    void signOut(Session&);
    /// Called by a login, a registration and a resume once the credential has
    /// checked out, before `incomingUserId`'s state is installed on the socket.
    /// Signing in as ANOTHER account ends what belonged to the old one on this
    /// connection: a temporary admin grant -- lent to a person for one life,
    /// not to a socket -- any flower control, either end of it, and the squad
    /// with any squad invitation pending for it, which are keyed by the
    /// connection and would otherwise pass to the account signing in. Signing
    /// in as the same account again ends nothing here; a sign-in that arrived
    /// from inside the world has already left it by then (leaveWorld), which
    /// ends that life's grant and control with the body.
    void releaseOnAccountChange(Session&, const std::string& incomingUserId);
    /// One account, one live session: signs out and closes every OTHER
    /// connection already holding `userId`, telling each one why. Called by a
    /// login or a resume once the credential has checked out, and before the
    /// account is read back for the incoming connection.
    void replaceOtherSessions(const Session& incoming, const std::string& userId);
    void handleJoin(Session&, net::Connection&, ByteReader&);
    void handleLeave(Session&, net::Connection&);
    /// Takes the session's body out of the world the way LeaveGame does: its
    /// progress saved into the account it belongs to, the body and its kit
    /// removed -- any split and any flower control ending with it -- and a
    /// temporary admin grant, lent for one life, dropped. Nothing for a
    /// session with no body. Keyed on the body rather than on playing(), and
    /// saving only a Playing session's (spawnPlayer says why). handleLeave is
    /// this plus the profile that tells the client where it is now. A login,
    /// a registration or a resume that arrives on a socket still in the world
    /// calls it before the incoming account is installed: the stage drops
    /// back to signed-in there, and a body left standing would belong to no
    /// session's account, bank its pickups into whichever account the socket
    /// had switched to, and be orphaned for good by the next join.
    void leaveWorld(Session&);
    void handleInput(Session&, ByteReader&);
    void handleChat(Session&, net::Connection&, ByteReader&);
    void handleDeleteChat(Session&, net::Connection&, ByteReader&);
    void handleSetLoadout(Session&, net::Connection&, ByteReader&);
    /// A client's digest of the bag and bar it holds, against the server's
    /// own copy: the Profile goes again when they disagree and none has gone
    /// lately enough to still be on its way.
    void handleProfileCheck(Session&, net::Connection&, ByteReader&);
    /// The ProfileDigest of what sendProfile would put in the bag and the bar
    /// for this session right now.
    std::uint32_t profileDigest(Session&);
    void handleSwapLoadout(Session&, net::Connection&, ByteReader&);
    void handleSwapLoadoutRows(Session&, net::Connection&);
    void handleSaveLoadoutPreset(Session&, net::Connection&, ByteReader&);
    void handleLoadLoadoutPreset(Session&, net::Connection&, ByteReader&);
    /// Copies the ring into saved preset `preset` and makes it the account's
    /// active one (PlayerRecord::activeLoadoutPreset). Refusals are the
    /// caller's.
    void storeLoadoutPreset(Session&, int preset);
    /// What loading a preset did to the talent tree saved with it.
    enum class TalentLoad { NoneSaved, Unchanged, Loaded, TooFewPoints, NotHere };
    /// Puts the tree saved with preset `name` back on the account, when one
    /// was saved, it may be changed here, and the level can pay for it.
    TalentLoad loadPresetTalents(Session&, PlayerRecord&, const std::string& name);
    /// True, with the player told why, when the session's body is in the maze,
    /// which locks the loadout for the run -- or in a hosted event whose host
    /// locked it. Every loadout edit asks first.
    bool loadoutLockedInMaze(Session&, net::Connection&);
    /// True, with the player told why, when saved loadouts are closed to the
    /// session: an arena run, or an event with a kit of its own.
    bool presetsClosed(const Session&, net::Connection&);
    /// The record whose ring a loadout edit changes (liveRecord's), with every
    /// slot there to change.
    PlayerRecord& editableLoadout(Session&);
    /// The tail of every edit to the record a session plays on (liveRecord) --
    /// its ring, its talents: saved, worn by every body the session has, and
    /// restated in the client's Profile.
    void recordEdited(Session&, net::Connection&);
    void handleCraft(Session&, net::Connection&, ByteReader&);
    /// A guaranteed craft at an oracle. Refused unless the session's body is
    /// alive and standing at one; see NpcSystem::findService.
    void handleOracleCraft(Session&, net::Connection&, ByteReader&);
    /// One petal for one coin of its tier at a trader. Refused unless the
    /// session's body is alive and standing at one, as the oracle's craft is.
    void handleTrade(Session&, net::Connection&, ByteReader&);
    /// One of a recipe's petals for each it takes, `count` times over, at the
    /// assembler the session's body is standing at -- all at its tier. Found
    /// and refused as the oracle's craft is; all or nothing.
    void handleAssemble(Session&, net::Connection&, ByteReader&);
    void handleAbsorb(Session&, net::Connection&, ByteReader&);
    /// kTitanForgeCost apex petals for one universal at a titan, standing at
    /// one as the oracle's craft is; then takeUniversals for everyone else,
    /// unless the forger is an admin (see tracksUniversals).
    void handleTitanForge(Session&, net::Connection&, ByteReader&);
    /// Who holds `petalIndex` at universal, for the titan to name.
    void handleTitanHolder(Session&, net::Connection&, ByteReader&);
    /// Whether the one-of-each rule sees this account's universals: every
    /// account but a database admin's. An admin's are neither named by the
    /// titan nor taken by another player's forge, and an admin's forge takes
    /// nobody's and is not announced.
    bool tracksUniversals(const std::string& userId) const;
    /// The username of a tracked account holding `petalIndex` at universal,
    /// or empty: the memo while it is fresh, else a sweep of every account.
    std::string universalHolderName(std::uint16_t petalIndex);
    /// Why takeUniversals is sweeping: a titan forge, which refunds, or a
    /// universal picked up off the ground (the champion's crown off an Apex
    /// kill or Universal event), which does not.
    enum class UniversalTaken : std::uint8_t { Forged, Found };
    /// Takes every universal `petalIndex` from every tracked account but
    /// `keeperId`, bag and loadout, refunding kTitanForgeRefund apex for each
    /// when it was Forged, and tells the live ones. Returns how many
    /// universals were taken.
    int takeUniversals(std::uint16_t petalIndex, const std::string& keeperId,
                       UniversalTaken how = UniversalTaken::Forged);
    /// A tracked account has just picked up the universal `petalIndex`: it is
    /// now the one holder, everyone else's is taken without a refund, and the
    /// titan remembers it there. Through the gateway when sharded.
    void claimFoundUniversal(const Session&, std::uint16_t petalIndex);
    void handleRespawn(Session&);
    void handlePing(net::Connection&, ByteReader&);
    void handleUpgradeSkill(Session&, net::Connection&, ByteReader&);
    void handleResetSkills(Session&, net::Connection&);
    void handleBuyPetal(Session&, net::Connection&, ByteReader&);
    /// Spends kKillCoinRollCost kill coins on one random petal (server/shop.cpp).
    void handleRollKillCoins(Session&, net::Connection&);
    /// killCoinsForKill(mobRarity) onto the session's account (or its event
    /// kit), for a kill banked on this server's copy of the row.
    void payKillCoins(Session&, Rarity mobRarity);
    void handleRedeemCode(Session&, net::Connection&, ByteReader&);
    struct HostedPoll {
        std::string id, question, author;
        std::vector<std::string> options;
        std::vector<int> counts;
        std::unordered_map<std::string,int> votes;
        double endsAtMillis = 0;
        bool active = false;
    } poll_;
    std::vector<Json> pollHistory_; // Completed summaries only; deliberately not persisted.
    std::uint64_t pollHistoryRevision_ = 0;
    Json pollSummary(const HostedPoll&) const;
    void sendPollState(Session&, net::Connection&, const std::string& message = {});
    void broadcastPollState(const std::string& voter = {});
    void runPollRequest(Session&, net::Connection&, const Json&);
    void expirePoll();
    void runMarket(Session&,net::Connection&,const Json&);
    /// The shop's Lock button (server/shop.cpp): kind "shop" on the same JSON
    /// channel as the market.
    void runShopLock(Session&, net::Connection&, const Json&);
    /// The store rotation `userId` is shown and may buy from: the one it
    /// locked while the lock holds, the clock's otherwise.
    std::int64_t shopRotationFor(const std::string& userId) const;
    void expireMarketListings();
    void syncCommerceAccount(const std::string&);
    std::vector<int> collectionRanks_;
    double nextMarketGiftCheckMillis_=0,nextMarketExpiryCheckMillis_=0;
    void handleAdminTools(Session&, net::Connection&, ByteReader&);
    void sendAdminTools(Session&, net::Connection&, const std::string&, bool, const std::string&, const Json& = Json::object());
    /// Writes one `/admin` line to the admin log (server/admin_log.h): who,
    /// at what standing, and the command with its secrets blanked. A no-op
    /// on a shard, whose gateway writes it.
    void recordAdminCommand(const Session&, const std::string& command);
    /// One page of the admin log, newest first, for the `/admin history`
    /// menu: `offset` records in, those matching `filter` (a username or any
    /// part of a command, case ignored). `open` tells the client to show it.
    void sendAdminHistory(Session&, net::Connection&, int offset, const std::string& filter,
                          bool open);
    void handlePublishSkin(Session&, net::Connection&, ByteReader&);
    void handleEditSkin(Session&, net::Connection&, ByteReader&);
    void handleEquipSkin(Session&, net::Connection&, ByteReader&);
    void handleDeleteSkin(Session&, net::Connection&, ByteReader&);
    void handleVoteSkin(Session&, net::Connection&, ByteReader&);
    void handleFavoriteSkin(Session&, net::Connection&, ByteReader&);
    void handleBrowseSkins(Session&, net::Connection&, ByteReader&);
    void handleFetchSkins(Session&, net::Connection&, ByteReader&);
    void handleLeaderboard(const Session&, net::Connection&, ByteReader&);
    /// `/profile [name]`: tells `connection` one account's public card -- its
    /// level and counters, the bar it wears and its bag -- as a PlayerProfileView,
    /// or says in chat that no account has that name. An empty `name` is the
    /// asker's own. Works for an account that is offline: it reads the saved
    /// row, so what an online account shows is the row as last written. An
    /// account that hides its card (Account::profileHidden) is shown only to
    /// itself and to an admin; anyone else is told in chat that it is private.
    /// (profile_view.cpp)
    void sendPlayerProfileView(Session&, net::Connection&, const std::string& name);
    void handleNotifications(net::Connection&, ByteReader&);
    void handleUsePetal(Session&, ByteReader&);

    // -- the admin database editor (server/admin_db.cpp) --------------------
    //
    // The panel `/admin db` opens. Every op is refused unless the DATABASE
    // flags the session's account as an admin: a temporary grant reaches the
    // console, not this, because the editor reaches further than the console
    // -- passwords, deletions, any record. The admin flag itself is the one
    // thing it never writes, for anyone (see admin_db.cpp).

    void handleAdminDb(Session&, net::Connection&, ByteReader&);
    /// Tells a client to open the editor, on `username` when one is named.
    void sendAdminDbOpen(net::Connection&, const std::string& username);
    void sendAdminDbResult(net::Connection&, bool ok, net::AdminDbScope, const std::string& key,
                           bool gone, const std::string& message);
    /// One node of an account's document or of a table, or false when the
    /// document or the path no longer exists.
    bool sendAdminDbAccount(net::Connection&, const std::string& username,
                            const net::AdminDbPath&);
    bool sendAdminDbTable(net::Connection&, const std::string& table, const net::AdminDbPath&);
    std::uint8_t adminDbAccountFlags(const Account&) const;
    void adminDbList(net::Connection&, const std::string& search, std::uint32_t offset);
    struct AccountSearchHit {
        const Account* account;
        /// The query is one name word that is this account's username or id.
        bool exact;
        /// What each of the query's terms read, in its order.
        std::vector<double> values;
    };
    /// Every account `query` (server/account_search.h) finds, in the file's
    /// order: the database editor's list, and the console's account commands
    /// given a search. Read through the const database; the pointers last
    /// until the next change to it.
    std::vector<AccountSearchHit> searchAccounts(const account_search::Query& query);
    /// Set, Remove and Patch: one edit of an account or a table.
    void adminDbEdit(Session&, net::Connection&, ByteReader&, net::AdminDbOp);
    void adminDbAccountAction(Session&, net::Connection&, net::AdminDbOp, ByteReader&);
    /// Pushes an edited account onto its live sessions: the body's XP and
    /// level, everything applyAccountToSession copies, and a fresh profile.
    /// See admin_db.cpp for why the body has to be written.
    void adminDbRefreshLive(const std::string& userId);
    /// Signs out every live connection on `userId`, telling each why. Returns
    /// how many there were.
    int adminDbSignOutConnections(const std::string& userId, const std::string& reason);

    // -- the admin dashboard (server/admin_dashboard.cpp) --------------------
    //
    // The panel `/admin gui` and the strip's admin button open: the flowers in
    // the world, one player's bag, flower control, and the console's spawn,
    // give and announce -- which it sends AS console commands, so their answers
    // land in chat where the console's always do. Anyone the console answers
    // may use it (effectiveAdmin), and every request is checked again here:
    // nothing is trusted from the panel being open.
    //
    // Control arrives by two roads, as the guild's operations do: the panel's
    // binary request, and `/admin control` / `/admin release`. Both reach
    // controlFlower and releaseFlower, so the two cannot disagree about who may
    // steer whom.

    void handleAdminDashboard(Session&, net::Connection&, ByteReader&);
    /// One page of the flowers in the world whose account name or nameplate
    /// holds `search`, case-insensitively, in account-name order.
    void sendDashboardPlayers(net::Connection&, const std::string& search, std::uint32_t offset);
    /// One page of `target`'s bag, read from the account's own progress record
    /// -- what `give` writes -- and never from an arena run's scratch kit.
    /// Answered as gone unless `target` still holds `username`, the account
    /// the panel picked it as.
    void sendDashboardInventory(net::Connection&, net::ConnectionId target,
                                const std::string& username, std::uint32_t offset);
    /// How a Control or Release request went, for the panel's status line.
    void sendDashboardResult(net::Connection&, bool ok, const std::string& message);
    /// Tells `controller`'s client whose flower it is steering now, if anybody's.
    void sendControlState(const Session& controller);

    /// Takes `target`'s flower for `admin`, or refuses. Either way `answer` is
    /// the one sentence both roads show; true means control has begun.
    bool controlFlower(Session& admin, Session& target, std::string& answer);
    /// Gives the steered flower back. False, with nothing changed and `answer`
    /// saying so, when there was nothing to release.
    bool releaseFlower(Session& admin, std::string& answer);
    /// Why `admin` may not take `target`'s flower now, or empty when it may.
    std::string controlRefusal(const Session& admin, const Session& target) const;
    /// Why a control already running cannot go on, or empty while it holds.
    std::string controlLapse(const Session& controller) const;
    /// Wires the two sessions together and moves the admin's view onto the
    /// target's flower. Only ever called once controlRefusal has said yes.
    void beginControl(Session& admin, Session& target);
    /// Ends `controller`'s control, both back-references and both bodies: the
    /// one that stops being steered is parked rather than left walking its
    /// last heading. `why`, when not empty, is told to the admin as a System
    /// line. `restate` moves the admin's view back onto their own flower, which
    /// a controller on their way out of the world has no use for.
    void endControl(Session& controller, const std::string& why, bool restate);
    /// Ends whatever control `session` is part of, from either end, through
    /// the back-references -- what every way out of the world calls, and an
    /// account changing on the socket. `leaving` is that the session's own
    /// body is about to go, so its view is not restated onto it.
    void endControlOf(Session&, const std::string& why, bool leaving);
    /// Ends every control that lapsed this tick: either side stopped playing
    /// or died, the two are in different realms, or the controller lost the
    /// standing it took the flower with. Once a tick, next to the splitter
    /// service and before the reaper, so a death ends control before the
    /// corpse is announced.
    void serviceControl();
    void setAdminPhase(Session&, bool enabled);
    void serviceAdminPhase();
    void serviceAdminCursorActions();
    bool hostedArenaPvp_ = false;
    Json hostedArenaTeams_ = Json::object();
    int hostedTeamFor(const Session&) const;
    void applyHostedTeam(Session&);
    Json hostedArenaKit_;
    Json hostedArenaRules_ = Json::object();
    void applyHostedKit(Session&);
    void endHostedKit(Session&);
    void clearHostedGear(Session&);
    void enforceHostedRules(Session&);
    void rebuildHostedRules();
    std::vector<std::uint32_t> hostedArenaAllowed_;
    void runEventSetup(Session&, net::Connection&, const Json&);
    void initHostedArena();
    /// Builds the arena's Tiled map from `layout` (shared/game/admin_arena.h)
    /// and installs it. False, with nothing changed, when the result would
    /// leave nowhere to stand.
    bool installHostedArena(AdminArenaLayout layout, std::string& errorOut);
    void saveHostedArena();
    void refreshHostedArena(bool reset);
    /// Fits every broadphase the tick builds -- grid_, separation's and the
    /// petals' attraction grid -- to the realms terrain_ now holds. Called at
    /// start and whenever a realm changes shape (the hosted arena).
    void sizeBroadphases();
    void runHostedArenaCommand(Session&, net::Connection&, const std::string&);

    // The wave survival mode (server/waves.cpp, shared/game/waves.h).
    void runStartWavesCommand(Session&, net::Connection&, const std::vector<std::string>& args);
    void runStopWavesCommand(Session&, net::Connection&);
    /// Opens the rift at `at` in `realm`, tells everyone, and logs `by`.
    void openRift(WaveBiome, int startWave, Realm realm, Vec2 at, const std::string& by);
    /// On the hour by the wall clock, rolls the hourly rift; see ServerConfig::hourlyRifts.
    void stepHourlyRift();
    /// Opens a rift at wave 1 in the common zone of a biome drawn from
    /// hourlyRiftRealms(), with that biome's waves. False, and nothing opened,
    /// when none of them has such ground.
    bool openHourlyRift();
    /// The maps an hourly rift may open on: every authored map with spawn
    /// bands that this process hosts -- not the Infinite realm, not the maze,
    /// not a prestige twin, a dungeon copy or the trial room.
    std::vector<Realm> hourlyRiftRealms() const;
    /// The waves a rift on `realm` sends: its map's biome's, or the garden's
    /// for a map with no wave table of its own.
    WaveBiome waveBiomeOfRealm(Realm) const;
    /// Where a rift on `realm` is, as the announcement names it.
    std::string riftPlaceLabel(Realm) const;
    void stepWaves(double nowMillis);
    void stepRiftPortal(double nowMillis, double dt);
    void stopChargingRift();
    void enterWaves(Session&, double nowMillis);
    void leaveWaves(Session&, double nowMillis);
    void standUpWaveFlower(Session&, double nowMillis);
    void reviveWaveFlowers(double nowMillis);
    void spawnWaveMob(const WaveMob&, double nowMillis);
    void startNextWave(double nowMillis);
    void stepWaveClock(double nowMillis);
    void spectateWaves(double nowMillis);
    void surveyWaves(double nowMillis);
    void clearWaveRealm();
    void closeWaves();
    void sendRiftState(net::Connection&);
    void broadcastRiftState();
    void sendWaveState(Session&);
    /// The one game of waves and its rift.
    struct WaveRun {
        struct Group {
            std::uint16_t mobIndex = 0;
            std::uint8_t rarity = 0;
            std::uint16_t count = 0;
        };
        WavePhase phase = WavePhase::Idle;
        WaveBiome biome = WaveBiome::Garden;
        int startWave = 1;
        int wave = 1;
        double timer = 0.0;
        double redTimer = 0.0;
        bool red = false;
        WaveSpawner spawner;
        /// The spawner's output for one step, kept to save the allocation.
        std::vector<WaveMob> due;
        double stepCarryMillis = 0.0;
        double lastTickMillis = -1.0;
        double nextSurveyMillis = 0.0;
        /// Every body on the disc at the last survey, plus what has spawned since.
        int mobs = 0;
        /// What those bodies cover, the same way.
        double bodyArea = 0.0;
        bool spawnedSinceSurvey = false;
        std::vector<Group> groups;
        bool riftOpen = false;
        Realm riftRealm = Realm::Overworld;
        Vec2 riftPosition;
    };
    WaveRun waves_;
    struct TrialRun;
    void startTrial(Session&, int floor);
    void stepTrials(double nowMillis);
    void stepTrial(TrialRun&, double nowMillis);
    void prepareTrialChamber(TrialRun&, double nowMillis, bool playTransition);
    void spawnTrialChamber(TrialRun&, double nowMillis);
    /// One mob of a wave the server stopped under, put back where it stood
    /// with the health it had: an offset from kWavesCentre and a fraction.
    struct TrialMobSpot {
        Vec2 offset;
        double health = 1.0;
    };
    /// Spawns the chamber's next wave. `resume`, when given, is the part of
    /// that wave still standing when a run was parked: those mobs only, at
    /// their spots, instead of the whole wave on its ring.
    void spawnTrialWave(TrialRun&, double nowMillis,
                        const std::vector<TrialMobSpot>* resume = nullptr);
    /// A restart or an update would otherwise end every trial in progress.
    /// Called first thing in shutdown(): each run still being played is
    /// written onto its owner's account (`trialRun`) -- floor, chamber, wave,
    /// the chamber clock, deaths, the run's stars, the flower's spot and
    /// health and every mob still standing -- and the next start of that
    /// floor picks it up from exactly there (startTrial).
    void parkTrialRuns();
    void saveTrialChamber(Session&, TrialRun&, int stars);
    bool leaveTrial(Session&);
    void finishTrial(TrialRun&, bool success, const std::string& reason);
    void abandonTrial(Session&);
    void clearTrialMobs(TrialRun&);
    void sendTrialProgress(Session&, net::Connection* = nullptr);
    /// Every achievement's progress, claim and worn name style, read off the
    /// account's record (net::ServerMessage::Achievements). Read only.
    /// achievements.cpp.
    void sendAchievements(Session&, net::Connection&);
    /// Records a complete, unclaimed achievement's claim, which unlocks its
    /// name style, and wears that style if the account wears none.
    void handleClaimAchievement(Session&, net::Connection&, ByteReader&);
    /// Wears a claimed achievement's name style, or takes it off.
    void handleSetNameStyle(Session&, net::Connection&, ByteReader&);
    /// Puts the account's worn name style on every body the session plays.
    void applyNameStyle(Session&, std::uint8_t worn);
    void sendTrialState(Session&, const TrialRun&);
    void handleClaimTrialReward(Session&, net::Connection&, ByteReader&);
    void handleStartTrialChamber(Session&, ByteReader&);
    int unlockedTrialFloor(Session&);
    bool trialGroundsUnlocked(Session&);
    void stepTrialSecretDiscovery();
    struct TrialRun {
        TrialPhase phase = TrialPhase::Idle;
        net::ConnectionId owner = 0;
        int floor = 0;
        int chamber = 1;
        int stars = 0;
        int chamberStars = 0;
        int deaths = 0;
        bool deathCounted = false;
        bool awaitingWave = false;
        int wave = 0;
        int waveCount = 1;
        /// The chamber's mobs down so far, every wave counted, for the gauge.
        int killed = 0;
        double chamberStartedMillis = 0.0;
        double reviveAtMillis = 0.0;
        double nextWaveAtMillis = 0.0;
        double nextStateMillis = 0.0;
        std::array<std::vector<std::uint16_t>, kTrialChambersPerFloor> roster;
        WaveBiome biome = WaveBiome::Garden;
        TrialBuffKind buff = kTrialActiveBuff;
        Realm realm = Realm::Overworld;
    };
    std::array<TrialRun, kTrialRealmCount> trials_{};
    /// The wall-clock hour (Unix milliseconds / one hour) the hourly rift last
    /// rolled for. -1 until the first tick, which records the hour the server
    /// came up in without rolling: a restart is not the top of an hour.
    std::int64_t riftHour_ = -1;
    bool transferHostedArena(Session&, bool entering);

    void serviceAdminCursor();
    /// The body `session`'s snapshot stream is built around: the steered
    /// flower's active half while it controls one, else its own. Reads only.
    Entity viewpointOf(const Session&) const;
    /// Restates a client's whole view around viewpointOf(): the RealmChange
    /// that clears what it holds and snaps its camera, with the server-side
    /// view reset in the same breath. See switchSplitHalf for why a moved
    /// self flag needs both halves of that.
    void restateView(Session&);
    /// The steered flower's active half just changed under its controller --
    /// a splitter switch, or the steered half dying with the other still up.
    /// Control follows the active half, so the admin's view is restated onto
    /// it exactly as the target's own client's is.
    void followControlledHalf(Session& target);

    // -- the splitter ------------------------------------------------------
    //
    // One connection, two flowers. The petal is not used from a chord the way
    // the browser build used it (U + the slot number): it is CLICKED on the
    // loadout bar, and it does two different things depending on the state of
    // the slot. Equipping it splits the flower at once, for nothing; clicking
    // the loaded petal afterwards hands control to the other half and spends
    // the slot, so a switch costs a reload.
    //
    // The bookkeeping lives on the Session (`entity` is the active half,
    // `splitOther` the parked one) rather than in a table keyed by entity,
    // because every "act on my flower" path already reads session.entity and
    // therefore follows a switch without knowing one happened.

    /// Splits, merges, switches on a death, and keeps the parked half parked.
    /// Called once a tick, between the systems and the reaper: a half that
    /// died this tick has to stop being part of the session BEFORE the reaper
    /// meets it, or its owner is sent a death card for a body they are not
    /// steering.
    void serviceSplitters(double nowMillis);
    /// Cuts `session`'s flower in two. False when it could not be done at all
    /// -- no body, no world to build a second one in, or a PVP run, whose
    /// score and bag are settled through the session and could not survive a
    /// half dying under it.
    bool splitSession(Session&);
    /// Ends the split, destroying the parked half. `armReload` puts the
    /// splitter slot on its cooldown, which is what stops a half that just
    /// died from being replaced on the very next tick.
    void endSplit(Session&, double nowMillis, bool armReload);
    /// Hands control to the parked half and spends the splitter slot on both.
    void switchSplitHalf(Session&, double nowMillis);
    /// Stops a body where it stands: no input, no velocity, no knockback.
    /// Only the ACTIVE half is written by handleInput, so without this the
    /// parked one replays the last heading it was given and walks away.
    void parkBody(Entity);
    /// Which active slot holds a splitter, or -1. Reloading or not: a slot
    /// serving its cooldown is still equipped, and the split outlives it.
    int splitterSlotOf(Entity body) const;
    /// Puts the splitter slot on its reload on BOTH halves, so the bar reads
    /// the same whichever body is being steered.
    void armSplitterReload(const Session&, double nowMillis);
    /// Copies the account-scoped progress the halves must agree about -- XP,
    /// level, stars -- from whichever body has the most onto the other.
    /// Whichever half a kill was credited to, the account keeps it.
    void syncSplitProgress(const Session&);
    /// Both bodies this session owns, active half first; the second is
    /// NULL_ENTITY unless it is split.
    std::array<Entity, 2> bodiesOf(const Session&) const;
    /// The line refusing a squad door to a split flower, or empty. `whoLabel`
    /// is how it names them ("You are", "bob is"), exactly as the biome
    /// refusal beside it does.
    std::string splitSquadRefusal(SquadMemberId, const std::string& whoLabel) const;

    /// Appends one row to the global notification feed.
    ///
    /// The three things that write to it -- a rare craft (a titan's forge
    /// included), a redeemed star code and the admin `notification` command --
    /// are the three the browser build had, and they all come through here so
    /// that the row shape, the id format and the history cap cannot drift apart
    /// between them.
    ///
    /// `subject` is the content id the notice is about, which the panel draws
    /// as its icon: the petal of a craft, the mob of a universal spawn. Empty
    /// for a notice about neither.
    void addNotification(const std::string& type, const std::string& message,
                         const std::string& subject = {});
    /// The global line and the feed row a super/eternal/apex craft produces,
    /// and a universal forged at a titan. Silent for every tier below, which
    /// is where the reference draws the line too -- an ultra is crafted often
    /// enough to be noise.
    void announceRareCraft(const Session&, std::uint16_t petalIndex, Rarity made,
                           std::int64_t count = 1);
    /// The NPC offering `service` that the session's living body is standing
    /// at -- of `tier`, when one is given -- or NULL_ENTITY once `refuse` has
    /// been handed why not: no body to stand with, or none in reach. `npc`
    /// names it in those lines: "an oracle", "the titan".
    Entity serviceAtHand(const Session&, NpcService service, const std::string& npc,
                         const std::function<void(const std::string&)>& refuse,
                         std::optional<Rarity> tier = std::nullopt);
    /// How long `userId` has left to wait for the oracle, 0 when it may craft.
    /// A lapsed wait is forgotten on the way.
    double oracleWaitMillis(const std::string& userId);
    /// The same for the trader: 0 when `userId` may trade.
    double traderWaitMillis(const std::string& userId);
    /// Distinguishes two notifications written in the same millisecond. The id
    /// is only ever compared -- a client keys its read marks on it -- so a
    /// counter does the reference's nine random characters' whole job.
    std::uint64_t notificationSequence_ = 0;

    // -- guilds ------------------------------------------------------------
    //
    // Storage is the database's own `guilds` table, in the browser build's
    // shape: an object keyed by the upper-cased five-character name, each
    // value carrying {name, leaderUsername, memberUsernames, createdAt}, plus
    // the optional displayName and description server/guilds.h describes. Held
    // as JSON in the shape existing database files carry, rather than mirrored
    // into a typed cache: a second copy is a second thing to keep true.
    void handleGuildCreate(Session&, net::Connection&, ByteReader&);
    void handleGuildEdit(Session&, net::Connection&, ByteReader&);
    void handleGuildInvite(Session&, net::Connection&, ByteReader&);
    void handleGuildAccept(Session&, net::Connection&);
    void handleGuildDecline(Session&, net::Connection&);
    void handleGuildKick(Session&, net::Connection&, ByteReader&);
    void handleGuildLeave(Session&, net::Connection&);
    void handleGuildSquadAll(Session&, net::Connection&);
    void handleGuildInviteToSquad(Session&, net::Connection&, ByteReader&);
    void handleGuildSetOfficer(Session&, net::Connection&, ByteReader&);

    // The argument-taking cores behind the four guild messages that carry one.
    //
    // Split out because the same operations arrive by two roads: the guild
    // panel's binary messages, and the `/guild-create`-style chat commands the
    // reference also accepts. A second implementation of "may this player
    // invite?" would be a second answer to it.
    void guildCreate(Session&, net::Connection&, const std::string& tag,
                     const std::string& displayName);
    /// Replaces whichever of the two is given. Leader only. `/guild-rename`
    /// and `/guild-description` each pass one; the panel's GuildEdit both.
    void guildEdit(Session&, net::Connection&, const std::optional<std::string>& displayName,
                   const std::optional<std::string>& description);
    void guildInvite(Session&, net::Connection&, const std::string& target);
    void guildKick(Session&, net::Connection&, const std::string& target);
    void guildInviteToSquad(Session&, net::Connection&, const std::string& target);
    /// Leader only. Makes `target` an officer, or takes it away.
    void guildSetOfficer(Session&, net::Connection&, const std::string& target, bool officer);

    // -- squads ------------------------------------------------------------
    //
    // The roster itself is server/squads.h; what lives here is everything that
    // needs the world or a socket -- naming a member, telling one, and keeping
    // the loot ranking's table of who fights together up to date.

    /// How this session is named inside a squad. A connection, not an entity:
    /// a body is destroyed and rebuilt on every death, and a party that lost
    /// its members each time somebody died would not be a party.
    static SquadMemberId squadIdOf(const Session& session) {
        return SquadMemberId::ofSession(session.connection);
    }
    /// The account name a member answers to. A bot has no account, so it
    /// answers to its nameplate -- which is what `/squad-invite` matches on.
    std::string squadAccountName(SquadMemberId);
    /// What this member's flower is labelled, which is what the squad's own
    /// announcements name it by.
    std::string squadDisplayName(SquadMemberId);
    /// The body a member owns right now -- a player's active half, a bot's
    /// one body -- or NULL_ENTITY for a member without one.
    Entity squadEntityOf(SquadMemberId) const;
    net::Connection* squadConnection(SquadMemberId);

    /// The roster as this client should see it. A null squad is the browser's
    /// `squadUpdate null` and carries nothing after its flag.
    void sendSquadUpdate(net::Connection&, const Squad*);
    /// Raises the invite card on `connection`'s client: `inviter` asked them
    /// into a squad, and the invite stands for kSquadInviteMillis.
    void sendSquadInvite(net::Connection&, const std::string& inviter);
    /// Sends the roster to every human in it. Called after every membership,
    /// leadership or visibility change -- and after a member spawns or
    /// despawns, because the wire ids in it belong to bodies.
    void broadcastSquadUpdate(const Squad&);
    /// The squad's own notice, on its channel with no author, to every human
    /// member.
    void sendSquadSystem(const Squad&, const std::string& text);
    /// The same for a guild record: to every member signed in.
    void sendGuildSystem(const Json& guild, const std::string& text);
    /// Resolves an invite target: a signed-in player first, then a bot by
    /// nameplate, exactly as the reference resolves it.
    bool resolveSquadTarget(const std::string& name, SquadMemberId& out);
    /// Takes this session out of its squad and tells everyone concerned.
    void departSquad(Session&, net::Connection*, const std::string& leaverName);
    /// Drops a bot out of whatever squad it was in, on its way out of the
    /// world. A squad holding a destroyed body would rank a corpse for loot.
    void removeBotFromSquad(Entity body);
    /// Tells the squad a member just left (`departure`) who went, and who
    /// leads it now if that changed, and restates its roster.
    void tellSquadOfDeparture(const SquadRoster::Departure& departure, const std::string& leaverName);
    /// Rebuilds the loot ranking's table of who fights together. Once a tick
    /// rather than on membership change: a member's BODY changes on every
    /// death, so a table cached against the roster goes stale without the
    /// roster ever moving.
    void rebuildSquadIndex();
    /// Account-stable participation in a controlled Universal encounter.
    UniversalParticipant universalParticipant(SquadMemberId member);
    std::vector<UniversalParticipant> universalRoster(const Squad& squad);
    void refreshUniversalSquad(const Squad& squad);
    void refreshUniversalParticipation(UniversalDamageLedger& ledger);
    void creditUniversalDamage(Entity victim, Entity credited, double applied);
    std::vector<Entity> universalRecipients(Entity corpse);
    /// The caller's squad, creating a private one if they have none. Four
    /// copies of this create-then-announce dance lived across the reference's
    /// own squad commands.
    Squad* squadOrCreate(Session&, net::Connection&);
    /// Every squadmate's body, for the replicator: a squad member is streamed
    /// however far away they are, which is what makes the party HUD and the
    /// pink minimap dots work across the map.
    void collectSquadBodies(const Session&, std::vector<Entity>& out);

    /// The biome a member counts as being in.
    ///
    /// A squad may not span biomes, so every join has to be able to say where
    /// somebody IS -- including somebody who has no body just now. A member
    /// with one answers with its realm's biome; one sitting on the title
    /// screen or on a death card answers with the biome the door they PICKED
    /// is about to put them in, because that is where they will be standing
    /// by the time the squad matters. Empty when neither is known -- no body
    /// and no door of their own -- which is treated as "no objection" rather
    /// than as a biome of its own. The default door is not an answer: it is
    /// what the picker opens on, and reading it as one put every lobby in the
    /// garden.
    std::string squadMemberBiome(SquadMemberId) const;
    /// The biome a squad is in: its leader's, falling back to the first member
    /// that has one. Empty when nobody in it does.
    std::string squadBiome(const Squad&) const;
    /// Whether `who` may sit in `squad`: they are in its biome, or one of
    /// the two cannot be placed at all, which is no reason to refuse.
    bool squadAcceptsBiome(const Squad&, SquadMemberId who) const;
    /// The line refusing them, or empty when squadAcceptsBiome() says yes --
    /// `whoLabel` is how it names them ("You are", "bob is").
    std::string squadBiomeRefusal(const Squad&, SquadMemberId who,
                                  const std::string& whoLabel) const;
    /// Takes a member out of their squad when they have just arrived in a
    /// biome the rest of it is not in. Called from the two places a flower
    /// changes realm: a fresh body, and a pad.
    void enforceSquadBiome(SquadMemberId);

    // -- chat commands -----------------------------------------------------
    //
    // Implemented in server/chat_commands.cpp. A chat line beginning with '/'
    // never reaches the global channel: it is answered, refused, or reported
    // unknown, which is the difference between a command surface and a player
    // typing "/help" at everyone.

    /// True when `message` was a command -- handled, refused or unknown -- and
    /// must not be broadcast. False means an ordinary chat line.
    bool handleChatCommand(Session&, net::Connection&, const std::string& message);

    /// One `/squad ...` line, already split into its subcommand and first
    /// argument. Both spellings the reference accepts -- `/squad invite x` and
    /// `/squad-invite x` -- are rewritten into this one shape before they get
    /// here, so the two cannot drift apart.
    void runSquadCommand(Session&, net::Connection&, const std::string& sub,
                         const std::string& argument);

    /// One `/admin` (or `/cmd`) body, already stripped of its prefix. The
    /// caller has checked that this session may run it.
    void runAdminCommand(Session&, net::Connection&, const std::string& command);
    /// `/mod`: what a chat moderator does -- mute, unmute, the muted list and
    /// the chat filter's terms. Admins reach it too (chatModerates).
    void runModCommand(Session&, net::Connection&, const std::string& command);
    /// `/mod terms ...`, for runModCommand.
    void runChatTermsCommand(Session&, net::Connection&, const std::vector<std::string>& words,
                             const std::string& rest);

    /// One System line to one connection. Console output is one line per
    /// message rather than one message with embedded newlines, where the
    /// browser build joined its lines with `<br/>`; the client parses that
    /// markup as well (shared/game/markup.cpp), so a reply may be either, and
    /// /help and /guild-info are one message joined with `<br/>`.
    void sendSystem(net::Connection&, const std::string& text);

    // -- scheduled restart -------------------------------------------------
    //
    // The console's `restart`, and the last step of `update`. A restart IS a
    // process exit: pm2, systemd or docker is what actually brings the server
    // back up. Players are warned on the way down, which is the whole reason
    // it is scheduled rather than immediate.

    struct ScheduledRestart {
        bool pending = false;
        /// Past the point of cancelling: the last word has been said and the
        /// process is on its way out.
        bool firing = false;
        double atMillis = 0;
        std::string reason;
        /// How many of the warning marks have already been announced. Starts
        /// past the ones a short delay skips entirely.
        std::size_t warningsSaid = 0;
        /// When the process actually stops, a second after the final notice,
        /// so it reaches the sockets before they close.
        double stopAtMillis = 0;
    };
    ScheduledRestart restart_;

    /// Schedules a restart in `delayMillis`, replacing any pending one.
    /// False when one is already firing, which cannot be called off.
    bool scheduleRestart(double delayMillis, const std::string& reason);
    bool cancelScheduledRestart();
    /// Remaining time and reason; false when nothing is scheduled.
    bool scheduledRestartInfo(double& remainingMillis, std::string& reason) const;
    /// Says the warnings that have come due and fires the restart at its
    /// moment. Called once a tick, ABOVE the idle gate: a server with nobody
    /// on it is exactly the one a restart is usually waiting for.
    void serviceScheduledRestart(double nowMillis);

    /// Forwards a running install's progress to whoever asked for it, and
    /// schedules the restart a finished one has earned. Called once a tick,
    /// beside the restart service and for the same reason.
    void serviceAutoUpdate();
    /// Who asked for the running install. A connection, not a session: the
    /// answer follows the socket, and a socket that has gone is simply not
    /// written to.
    net::ConnectionId updateRequester_ = 0;
    /// How long after a successful install its restart is scheduled for.
    double updateRestartDelayMillis_ = 60000;

    /// Rotates the maze the server is playing. Returns the line the console
    /// prints, which is the reference's own answer for each case.
    std::string adminChangeMaze(const std::string& argument);
    /// Tells one client, or every playing one, which maze the server is on.
    void sendMazeInfo(net::Connection&);
    void broadcastMazeInfo();
    /// How far the active maze has been pushed from the real UTC day by
    /// `change-maze`. Reported back so an operator can see they are off it.
    std::int64_t mazeDayOffset_ = 0;

    /// Whether this session may run admin commands: a database admin, or the
    /// holder of a temporary grant. `session.admin` alone is the database flag
    /// (less a ban) and deliberately does not move when a grant is made.
    bool effectiveAdmin(const Session&) const;
    /// The tier this session's console runs at (server/admin_tiers.h): the
    /// account's own for a database admin (kOwnerAdminTier for the server
    /// owner), the grant's for a temporary one, or kNotAnAdmin for anyone else.
    int adminTier(const Session&) const;
    /// Whether this session's console holds `power`. False for a non-admin.
    bool adminMay(const Session&, AdminPower) const;
    /// Whether this session's account is a chat moderator (Account::
    /// chatModerator), read off the account each time so a grant or a revoke
    /// holds from the next command on.
    bool chatModerator(const Session&) const;
    /// Whether this session may run `/mod`: a chat moderator, or anyone who
    /// holds the admin console, whose `mute` it already is.
    bool chatModerates(const Session&) const;
    /// Mutes or unmutes the account `username` for `session`, by account name
    /// and online or not, and says how it went in `said`. One rule for the
    /// console's `mute` and `/mod mute`: never yourself, never an active full
    /// admin, and a moderator who holds no admin console reaches neither
    /// another moderator nor one of them.
    /// True when the account's flag changed.
    bool setMuted(const Session& session, const std::string& username, bool muting,
                  std::string& said);
    /// The accounts a console account command (clear_skin_votes, mute,
    /// grant_mod, block_guests, ...) was given in `words[from...]`: usernames,
    /// each an account exactly, or -- once any word holds a search's `:`, `<`,
    /// `>` or `=` -- the database editor's search over all of them
    /// (server/account_search.h). `--confirm` is taken out wherever it is.
    struct CommandAccounts {
        /// In the order named, or the file's order for a search; no repeats.
        std::vector<std::string> ids;
        std::vector<std::string> names;
        /// The search as typed, without `--confirm`; empty when named.
        std::string search;
        bool confirmed = false;
    };
    /// False, with a sentence in `error`, for a name no account has, a search
    /// that does not parse, or a search that finds nobody.
    bool commandAccounts(const std::vector<std::string>& words, std::size_t from,
                         CommandAccounts& out, std::string& error);
    /// What `session` mutes and unmutes as, for the server log and the
    /// account's mute history: "the server owner", "tier 2", "tier 3, lent by
    /// X" for a temporary grant, or "chat moderator".
    std::string muteStanding(const Session& session) const;
    /// Puts one mute or unmute by `session` on `account`'s mute history.
    void noteMute(Account& account, const Session& session, bool muted, bool all) const;

    /// What an admin command's `<player>` argument resolved to.
    ///
    /// Bots resolve as well as people -- teleporting them is half of what the
    /// command exists for -- so the session is optional and the entity is not.
    struct CommandTarget {
        Entity entity = NULL_ENTITY;
        Session* session = nullptr;   ///< null for a bot
        /// For output: the account name, or a bot's nameplate, since a bot
        /// owns no account. Never a person's nameplate, so a confirmation
        /// names who was actually acted on.
        std::string name;
    };
    /// Matches a playing person by ACCOUNT name, or a bot by its nameplate,
    /// case-insensitively. A person's nameplate never resolves: it is
    /// whatever their client typed on the title screen, unique to nobody, so
    /// a flower wearing an absent player's name would otherwise receive the
    /// grant, the give or the control meant for them. Accounts that are not
    /// playing do not resolve here; the commands that work offline (give,
    /// mute) fall back to the database by account name themselves.
    bool resolveCommandTarget(const std::string& identifier, CommandTarget& out);

    /// Moves a body within its realm, its velocity and knockback cleared so it
    /// does not arrive sliding. Its position needs no message: the client cuts
    /// its interpolation by itself on any jump past kTeleportSnapDistance
    /// (client/interpolation.h, 600 units), which every teleport worth the
    /// name exceeds, and eases across a shorter one. Its client is told it was
    /// teleported, for the iris (sendTeleported).
    void teleportEntity(Entity, Vec2, bool playTransition = true);

    /// Drops a temporary admin grant, if this connection holds one. A grant is
    /// lent for one life, as the reference lends it, and to a person rather
    /// than a socket, so every way that life or that person ends calls this:
    /// a respawn (handleRespawn); leaving the world, to the title screen or by
    /// a re-auth from inside it (leaveWorld); the socket closing
    /// (onDisconnect); a sign-out of any kind -- Log Out, a session replaced by
    /// a newer sign-in, the database editor's sign-out (all signOut); a sign-in
    /// as another account on the same socket (releaseOnAccountChange); and
    /// `/admin revoke_admin`.
    void revokeTempAdmin(net::ConnectionId);

    /// Puts `account`'s admin standing (Account::adminActive) and tier on every
    /// session signed into it, after `/admin ban_admin`, `unban_admin`,
    /// `promote_admin` or `demote_admin` moved them, and tells each one
    /// `notice`. Standing lost ends any control it was steering with, and a
    /// tier that may no longer use the database editor locks it again.
    void restateAdminStanding(const Account&, const std::string& notice);

    void sendAuthResult(net::Connection&, net::AuthStatus, const std::string& token,
                        const std::string& username, const std::string& reason);
    /// The Account panel's change-password reply. `token` is the replacement
    /// session, empty on a refusal.
    void sendChangePasswordResult(net::Connection&, bool ok, const std::string& token,
                                  const std::string& reason);
    /// Brings the client up to date after the account changed: a ProfileDelta
    /// of what changed since it was last told (Session::profileShadow), or the
    /// whole Profile when that would be no larger or nothing has been told.
    void sendProfile(Session&, net::Connection&);
    /// sendProfile to the session's own connection, when it still has one.
    void sendProfile(Session&);
    /// The whole Profile, whatever the client was told before: the sign-in's,
    /// and the repair for a client that holds something it was never sent.
    void sendFullProfile(Session&, net::Connection&);
    /// Everything a Profile says about the session's account right now, in
    /// the pieces sendProfile diffs and writeFullProfile writes.
    struct ProfileParts;
    void gatherProfile(Session&, ProfileParts&);
    /// The Profile of `parts`, which it remembers as what the client holds.
    void writeFullProfile(Session&, net::Connection&, ProfileParts&);
    /// A ProfileDelta to every session a kill or a pickup marked profileDue
    /// since the last snapshot. Called on snapshot ticks only.
    void sendDueProfiles();
    /// What the session's stacksDue and killsDue name, as they stand now.
    void sendProfileDelta(Session&, net::Connection&);
    /// Forgets what was owed: called by both senders once they have sent.
    void clearProfileDue(Session&);
    /// The answer to a request the record cannot cover. The client offered
    /// petals it was showing and the server's copy does not have, so what it
    /// shows is wrong -- edited, or a Profile behind -- and the real one goes
    /// back at once rather than at the next ProfileCheck.
    void resyncProfile(Session&, net::Connection&);
    /// Claims today's daily-login reward and tells the client, so the title
    /// screen's streak card has something to count down. Called BEFORE
    /// sendProfile: the claim credits stars to the record, and a profile built
    /// first would arrive one day's reward short.
    void sendDailyStreak(Session&, net::Connection&);
    void sendNotice(net::Connection&, net::NoticeSeverity, const std::string& text);
    /// The live "who is damaging this mob" panel: tells one player's client the
    /// top damage shares on the mob it last hit. Called once per snapshot for
    /// each playing session; sends at most every 250 ms, and a clear when the
    /// fight ends.
    void sendMobDamageBoard(Session&, net::Connection&, double nowMillis);
    /// The shop's own reply channel. A refused purchase or code is a modal on
    /// the shop card in the reference, not a line in the chat, so it cannot
    /// travel as a Notice.
    /// `petalIndex` and `rarity` name what a kill-coin roll landed on.
    void sendShopResult(net::Connection&, net::ShopResultKind, bool ok, double stars,
                        const std::string& message, std::uint16_t petalIndex = kNoPetal,
                        Rarity rarity = Rarity::Common);
    /// `speakerNetId` is the flower that said it, which is what lets every
    /// client float the line over that body as well as printing it. Zero --
    /// the default -- is the server talking in its own voice, and draws no
    /// bubble over anybody.
    void broadcastChat(net::ChatChannel, const std::string& author, const std::string& text,
                       std::uint32_t speakerNetId = 0);
    /// One message id for all recipients of a Local, Squad or Guild line.
    void sendGroupChat(net::ChatChannel, const std::string& author, const std::string& text,
                       std::uint32_t speakerNetId, const std::vector<net::ConnectionId>& recipients);
    void deliverChat(net::Connection&, const ByteWriter&, std::uint64_t messageId);
    /// One chat line to one connection, under a chosen author -- a channel's
    /// own notice, unsigned, or a line said to a group -- which a Notice,
    /// whose author is always System, cannot express.
    void sendChatTo(net::Connection&, net::ChatChannel, const std::string& author,
                    const std::string& text);
    /// A player's line said in public: to everyone on Global, or on Local to
    /// the players whose screens hold the speaker's flower. Billed to the chat
    /// allowance and barred by a mute, as anything said to another player is.
    void sayInPublic(Session&, net::Connection&, net::ChatChannel, const std::string& text);
    /// True, with the speaker told so, when the session's account is muted.
    /// Every road a line takes to another player asks this first -- Global and
    /// Local through sayInPublic, a guild or squad line, a whisper -- so the
    /// mute is one rule and its notice one sentence (server/chat_commands.cpp).
    bool speakerMuted(const Session&, net::Connection&);
    /// Readies a line a player is about to say to others on `channel` --
    /// `to` is the recipient of a whisper, empty otherwise. Cuts every picture
    /// not served by a listed image host, telling them what went and why, and
    /// refuses the line outright if it draws a blocked word or is spam
    /// (server/chat_moderation.h). False, with the speaker told why, when the
    /// line is not to go out.
    bool screenChatLine(Session&, net::Connection& speaker, net::ChatChannel channel,
                        const std::string& to, std::string& text);
    /// A Local line, to every player in the speaker's realm whose viewport has
    /// the speaker's flower on it, the speaker included.
    void sendLocalChat(const Session& speaker, const std::string& text,
                       std::uint32_t speakerNetId);
    /// The backlog broadcastChat keeps, as one ChatHistory message. Sent once
    /// per authentication, which is the moment broadcastChat starts including
    /// this connection -- so the backlog and the live stream meet exactly.
    void sendChatHistory(Session&, net::Connection&);

    /// The guild `username` belongs to, or an empty string. Searched rather
    /// than indexed: membership lives on the guild, not on the account, and a
    /// derived index would be a second thing to keep true.
    std::string guildNameForUser(const std::string& username) const;
    /// Takes `username` off `guildName`'s roster and officer list, as leaving
    /// does: the last member out disbands it, and a leader's going hands it to
    /// the first officer, else the first member. The guild is told `line`.
    /// Used for an account that is going away for good, too (`wipe_ip`): the
    /// roster names members, and a name freed by a deletion must not hand its
    /// next owner a seat, or the leadership, in somebody's guild.
    void removeFromGuild(const std::string& guildName, const std::string& username,
                         const std::string& line);
    /// The guild the session's account is in, or "" once the player has been
    /// told they are in none.
    std::string guildOf(const Session&, net::Connection&);
    /// The guild the session's account leads, or "" once the player has been
    /// told they are in none, or that only the leader may `action` ("kick
    /// players").
    std::string guildLedBy(const Session&, net::Connection&, const char* action);
    /// As guildLedBy, but the leader or an officer will do.
    std::string guildManagedBy(const Session&, net::Connection&, const char* action);
    Session* sessionForUser(const std::string& username);
    net::Connection* connectionForUser(const std::string& username);
    /// One roster message: the guild as it stands, each member flagged online
    /// and placed. Built once per broadcast and sent to every member, since
    /// what it says is the same for all of them.
    ByteWriter guildRosterMessage(const Json& guild);
    /// Where an online member is, for the roster's location column: the biome
    /// their body stands in, or empty when they have no body.
    std::string guildLocation(const Session&) const;
    /// Re-sends the roster of every guild whose members' presence changed since
    /// the last call: somebody connected, disconnected, or walked into another
    /// biome. Polled rather than hooked, because a body changes biome in a
    /// dozen places and a disconnect in several, and none of them should have
    /// to know a guild is watching.
    void serviceGuildPresence(double nowMillis);
    /// Once per snapshot pass: which bodies belong to which guild, and the tag
    /// each body's plate carries (PlayerVisuals::guildTag).
    void refreshGuildBodies();
    /// The viewer's online guildmates' bodies (never its own), for the
    /// replicator's alwaysVisible list and the minimap.
    void collectGuildBodies(const Session&, std::vector<Entity>& out) const;
    /// Sends GuildMapUpdate when the set of guildmate ids changed.
    void syncGuildMap(Session&, net::Connection&, const std::vector<Entity>& bodies);
    /// The biome boss clocks live in the database's `bossClocks` table as
    /// wall-clock ready times, so a restart neither resets a cooldown nor
    /// re-deals one. restoreBossClocks hands the spawner what the table holds,
    /// once, on the first tick (the first time this run's clock is known);
    /// persistBossClocks writes back whatever moved since it last looked --
    /// a scatter, an upgrade, a console spawn charging a clock. While an eternal
    /// or apex stands in a biome its clock is written as of the moment that
    /// boss spent it, so a restart that takes the boss away unkilled hands the
    /// cooldown back and the clock comes up ready. An open apex window
    /// (kApexOverdueMinMillis) is kept beside them, as `apexDueAt`.
    void restoreBossClocks(double nowMillis);
    void persistBossClocks();
    /// database_.save() behind a fresh look at which bosses stand, so the
    /// boss clocks reach the disk exactly as they are. The whole save in one
    /// call: persistAll (shutdown, the `save` command, the offline page's
    /// unload) comes through here.
    void saveDatabase();
    /// The periodic save's way in: the same boss-clock look, then a save the
    /// ticks carry out a slice at a time (Database::beginBackgroundSave).
    /// True when one is running.
    bool startBackgroundSave();

    // --- Universal events (server/universal_spawn.cpp) ---------------------
    /// The gateway (or a standalone server) alone owns the global 72-hour
    /// wall-clock reservation. Simulation shards only execute its request.
    std::string adminUniversal(Session&, const std::string& arguments);
    void completeUniversalSpawn(const std::string& request, bool placed, int slot);
    void gwUniversalSpawnResult(int slot, ByteReader&);
    void shUniversalSpawn(ByteReader&);
    /// Per authenticated gateway-link generation: interleaved bypasses must
    /// not evict the result of another request that is still in flight.
    std::unordered_map<std::string, bool> universalSpawnResults_;
    void serviceUniversalPetalRings(double nowMillis);

    // --- the sacrifice (server/sacrifice.cpp) -------------------------------
    /// Puts one Apex Sacrifice on the ground somewhere in Hel whenever its
    /// clock runs out, then deals the next wait: anywhere from nothing to
    /// kSacrificeSpawnMaxGapMillis. The clock lives in the database's
    /// `sacrificeSpawn` table on the wall clock, so a restart neither skips a
    /// spawn nor re-deals the wait. One on the ground at a time: a clock that
    /// runs out while the last one is still lying there just deals again.
    void serviceSacrificeSpawn(double nowMillis);
    /// Whether Hel's sacrifice is lying on the ground right now.
    bool sacrificeLying() const;
    /// Hel's name as the sacrifice lines say it.
    std::string sacrificeMapLabel(Realm hel) const;
    /// Lays one Apex Sacrifice at a random point of Hel's bands, silently --
    /// nothing in chat. The drop, or NULL_ENTITY with no Hel, no petal or no room.
    /// Does not check for one already lying there; the caller does.
    Entity placeSacrifice();
    /// The console's `sacrifice`: placeSacrifice now, the clock untouched, or
    /// where the one already lying is. The answer for the console.
    std::string adminPlaceSacrifice();
    /// "A <tier> <mob> has been summoned[ somewhere]!", per recipient: no
    /// "somewhere" for a player standing in the summon's own biome.
    void announceSacrificeSummon(Entity mob, Realm realm);
    /// A flower that has just died: if a sacrifice is on its active bar, the
    /// best of them is spent and a ritual laid where it fell (SacrificeRitual),
    /// which summons a mob of that ground once its pentagram is drawn. On
    /// ground that turns it away the petal stays, and the player is told why.
    void offerSacrifice(Session& session, Entity corpse);
    /// Answers every ritual whose pentagram is complete with its mob, and takes
    /// away every ritual whose mob is dead.
    void serviceSacrificeRituals(double nowMillis);
    /// Every ritual's grey star, from the moment it is laid until its mob is
    /// dead, kills each summon inside it and reloads the petal that hatched
    /// it, and reloads each egg on a ring that reaches into it.
    void sweepSacrificeStars(const std::vector<Entity>& rituals, double nowMillis);
    /// Flags a summoned mob, its body and its ring net::SpawnSacrificed.
    void markSacrificed(Entity mob);
    /// The no-guild answer, which is the browser's `guildUpdate null`.
    void sendNoGuild(net::Connection&);
    /// Sends `guild` to every one of its members who is connected.
    void broadcastGuildRoster(const Json& guild);
    /// Tells this connection about its own guild, or that it has none. Sent
    /// once per authentication, and after every change that could alter it.
    void sendGuildState(const Session&, net::Connection&);
    /// This client's standing, the skin its account is wearing (the id, and
    /// the skin itself), and its votes and favourites. Sent once per
    /// authentication, beside the profile, and again when the standing
    /// changes. The rest of the catalogue is paged in by the Browse tab
    /// (handleBrowseSkins) and fetched by id for flowers the client sees
    /// (handleFetchSkins): sent whole, it outgrew a frame.
    void sendSkinCatalog(Session&, net::Connection&);
    /// A published skin's sampled look (skin_likeness.h), sampled again only
    /// when the shapes filed under its id change -- `/admin db` can edit a
    /// catalog row in place, so the id alone does not say the picture is the
    /// one that was sampled.
    const SkinLook& catalogSkinLook(const CustomSkin&);
    /// The oldest published entry of `kind` that `look` is similar to
    /// (skinsLookSimilar), if there is one, leaving out `exceptId` -- an edit
    /// is not a copy of the skin it edits. A petal design is never a copy of
    /// a skin, nor a skin of a mob: each kind is its own catalogue.
    std::optional<CustomSkin> findSimilarSkin(const SkinLook& look, SkinKind kind,
                                              const std::string& exceptId = {});
    /// Why `look` may not go into the catalogue as `me`'s `kind`, or "" when
    /// it may: it is the starter flower (a Skin only), or it is similar to an
    /// entry of that kind already there other than `exceptId`. `verb` ends the
    /// sentence ("publishing", "saving").
    std::string skinLookRefusal(const SkinLook& look, SkinKind kind, const std::string& me,
                                const std::string& exceptId, const char* verb);
    /// Folds every published skin that looks like an older one, or like the
    /// studio's starter flower, into it: the copy leaves the catalog and every
    /// account wearing it is put in the original instead (in the plain flower,
    /// for the starter). Run once at start, before anybody can be wearing
    /// anything. It erases rows, so it takes the narrow test (skinsLookAlike),
    /// never the wider one publishes are refused on: a similar skin somebody
    /// already has stays. Widening this test deletes skins on the next restart.
    void foldLookAlikeSkins();
    /// How many accounts like and dislike skin `id`, from the votes on every
    /// account's row. Counted again from scratch only after something other
    /// than handleVoteSkin rewrote rows (skinTalliesStale_). One per account,
    /// never per address: players at one school share an address, and a
    /// bomber on a VPN has a new one for every account.
    struct SkinTally {
        std::uint32_t likes = 0;
        std::uint32_t dislikes = 0;
    };
    SkinTally skinTally(const std::string& id);
    /// What an account must have to vote on a skin at all: this level, and
    /// an account this old (accounts that predate createdAt are). A bar a
    /// dislike-bomber has to clear again on every account it makes. Checked
    /// when a vote is cast, never at the count, so a vote that was counted
    /// stays counted.
    static constexpr int kSkinVoteMinLevel = 15;
    static constexpr std::int64_t kSkinVoteMinAccountAgeMillis = 24LL * 60 * 60 * 1000;
    /// Why `userId` may not vote on skins yet, or "" when it may.
    std::string skinVoteRefusal(const std::string& userId) const;
    /// `/admin skin_votes`: who voted on skin `query` (an id or a name), each
    /// with what gives a throwaway account away -- its level, its age, and
    /// how much of its voting is dislikes -- newest accounts first, so a
    /// batch made together sits together. Never by address: see SkinTally.
    std::vector<std::string> describeSkinVotes(const std::string& query);
    /// `/admin clear_skin_votes`: takes every skin vote off the accounts in
    /// `userIds` and moves the counts. How many votes went.
    int clearSkinVotes(const std::vector<std::string>& userIds);
    /// Moves skin `id`'s tally for one account going from `before` to
    /// `after`. The tallies must be fresh (skinTally) and the row not yet
    /// counted with `after`.
    void moveSkinVote(const std::string& id, SkinVote before, SkinVote after);
    /// SkinVotes: skin `id`'s counts, to every signed-in client.
    void broadcastSkinTally(const std::string& id);
    /// Puts skin's tally (skinTally) on it, for the wire.
    void fillTally(CustomSkin& skin);
    /// A new or edited skin, to every signed-in client: SkinPublished replaces
    /// whatever copy a client held.
    void broadcastSkin(const CustomSkin& skin);
    /// Takes every account's vote on, and favourite of, the skins in `ids`
    /// off its row -- the skins are gone, and a dead favourite would still
    /// count against the account's kMaxFavoriteSkins.
    void forgetSkinOpinions(const std::unordered_set<std::string>& ids);
    /// SkinOpinion: where this session's account stands on skin `id`.
    void sendSkinOpinion(const Session&, net::Connection&, const std::string& id);
    /// One prebuilt message to every logged-in connection. A published or
    /// deleted skin changes what EVERY screen must be able to draw, not just
    /// the author's.
    void broadcastToAuthenticated(const ByteWriter& message);
    /// Memory and tick-time for the client debug menu's graphs, once a second.
    /// Skipped entirely while nobody is logged in, exactly as the browser
    /// server's own interval is: an idle server should send nothing.
    void broadcastDebugStats();

    // -- lifecycle ---------------------------------------------------------
    Entity spawnPlayer(Session&);
    /// Assembles one player body in `realm` at `position` and writes the
    /// account onto it. Everything spawnPlayer does EXCEPT choosing where to
    /// stand, settling the session's realm and starting an arena run -- which
    /// is exactly the part a splitter's second body must not repeat.
    Entity createPlayerBody(Session&, Realm, Vec2 position);
    void despawnPlayer(Session&, bool persist);
    /// Rewrites every mob's damage ledger so `from`'s rows are `to`'s
    /// (Bounty::handOver). Called when one person goes on in another body: a
    /// respawn, or a splitter half coming off.
    void handOverCredit(Entity from, Entity to);
    /// Queues a player body's destruction together with everything it put
    /// into the world: its petals AND the pets its eggs hatched. Every path
    /// that takes a body away goes through here -- a pet left behind keeps a
    /// dangling owner and wanders for good.
    void destroyBody(Entity body);
    /// Which realm this session's next body belongs in, from its spawn choice.
    Realm spawnRealmFor(const Session&) const;
    // Hel utility petals use the same account row that travels with a lease.
    double helConfinementRemaining(const Session&) const;
    void serviceHelPetals(double nowMillis);
    /// Rolls a Disguise petal's look onto the flowers that put one on, and
    /// takes it off the ones that took it off. Before the mob AI, which reads
    /// it. See server/disguise.cpp.
    void serviceDisguises();
    void activateHelCorruption(Session&);
    void updateReusableCorruption(double nowMillis);
    void restoreHelCorruption(Session&, Entity);
    void clearHelCorruption(Session&);
    bool placeDarkMark(Entity petal, Entity target, double nowMillis);
    bool completeDarkMark(Entity owner, Entity target);
    struct PlacedDarkMark {
        Entity petal = NULL_ENTITY;
        Entity owner = NULL_ENTITY;
        Entity target = NULL_ENTITY;
        Realm realm = Realm::Overworld;
        double activatesAtMillis = 0;
    };
    std::vector<PlacedDarkMark> darkMarks_;
    /// The door the session's spawn choice names, or null for the default and
    /// for the two realms that have no map. A door a map marks `pickable:
    /// false` only resolves for an admin session: everyone else reaches one
    /// through a pad.
    const SpawnChoice* chosenDoor(const Session&) const;
    /// Tells a client which map its body is standing on now: the arrival
    /// point and the realm's whole tile grid. Resets the server-side view so
    /// everything in reach is restated from first sight.
    void sendRealmChange(Session&, Vec2, bool preserveView = false);
    /// Tells the client steering `entity` that it was just teleported
    /// (ServerMessage::Teleported), which is what plays the iris over the
    /// jump. Nothing for a bot, or for the parked half of a split: the client
    /// is not looking through that one.
    void sendTeleported(Entity entity);
    /// The account state a session's body plays with: the arena run's scratch
    /// record while there is one (see Session::arena), else the real account.
    /// Every inventory and loadout handler goes through here, which is what
    /// keeps a run in the ring from ever touching what the player owns.
    PlayerRecord& liveRecord(Session&);
    /// liveRecord for reading: the same record, but taken without marking the
    /// account's row changed -- a row marked changed is rewritten into the
    /// database journal before the next send, so a read on a timer (the
    /// profile digest every two seconds) must come through here.
    const PlayerRecord& viewRecord(const Session&) const;
    /// Builds the scratch account an arena run plays on: the fixed starter
    /// ring, nothing in the bag, no talents, the real level.
    std::unique_ptr<PlayerRecord> startArenaRun(const PlayerRecord& account) const;
    /// Ends an arena run: a quarter of what was looted in the ring reaches the
    /// real account and the scratch record is dropped.
    void endArenaRun(Session&);
    /// A flower died in the ring: its score and its whole arena bag go to the
    /// flower that killed it, if that was another arena player.
    void settleArenaDeath(Session& victim, Entity killer);

    // --- The Custom mode (server/custom_mode.cpp) -------------------------
    /// The account's Custom-mode record, taken out of customRuns_ (a fresh
    /// starter one the first time since the restart) for `session.arena`.
    std::unique_ptr<PlayerRecord> takeCustomRun(const Session&);
    /// Puts the session's Custom-mode record back into customRuns_.
    void stashCustomRun(Session&);
    /// Where a flower arrives in the Custom mode: open ground somewhere on
    /// the square, never one fixed door.
    Vec2 customSpawnPoint();
    /// Whether `session` hears the Custom mode's news -- its apexes spawning
    /// and falling, and what they drop: a flower playing there, or a signed-in
    /// player on the title screen with it picked (Session::titlePick).
    bool hearsCustomNews(const Session& session) const;
    /// `line` to everyone hearsCustomNews picks out, and nobody else.
    void announceToCustom(const std::string& line);
    /// A flower died in the Custom mode: the three highest-rarity petals it
    /// holds there, bag and ring, Basic excepted, fall where it died for
    /// anybody to take.
    void settleCustomDeath(Session& victim);
    /// The Custom mode's universals, apart from the main game's: one of each
    /// petal there too, but among the mode's records (every flower in it,
    /// and customRuns_), never an account's. A forge or a find there takes
    /// it from every other run, as takeUniversals does from accounts, and an
    /// admin's is outside the rule as there (tracksUniversals).
    int takeCustomUniversals(std::uint16_t petalIndex, const std::string& keeperId,
                             UniversalTaken how);
    /// Who holds `petalIndex` at universal in the Custom mode, for its titan
    /// to name; empty when nobody does.
    std::string customUniversalHolderName(std::uint16_t petalIndex) const;
    /// Every kCustomPetalDropIntervalMillis while a flower is in the Custom
    /// mode: one Petal design, of a tier from common to apex, on open ground
    /// somewhere on the square, for whoever gets there first.
    void runCustomPetalDrops(double nowMillis);
    /// Registers (or updates) a Petal design as a runtime petal type, or a
    /// Mob design as a runtime mob type. False for a Skin, or a design that
    /// would not parse -- why, in `problemOut` when given; true with what the
    /// loader warned about there (a key it ignored, an id it could not link),
    /// or "" for nothing.
    bool putCreationDesign(const CustomSkin& skin, std::string* problemOut = nullptr);
    /// Every Petal and Mob design in the catalogue, petals first, each oldest
    /// first: run at startup.
    void loadCreationDesigns();
    /// Tells every client about one design's index: its whole record, or
    /// (skin null) only that it is retired. `kind` is net::kCreationDesign*.
    void broadcastCreationDesign(std::uint8_t kind, std::uint16_t index, const CustomSkin* skin);
    /// Every design, to one connection.
    void sendCreationDesigns(net::Connection&);
    /// The design `skinId` is gone: no more of it spawn or drop.
    void retireCreationDesign(const std::string& skinId);
    /// Copies the live entity's progress back onto the account record. Called
    /// on leave, on death, and at the end of every tick the figures moved in
    /// (syncLiveProgress) -- so the database journal holds them before the
    /// snapshot showing them is sent, and a crash costs nobody anything.
    void persistPlayer(const Session&);
    /// persistPlayer for every playing session whose live XP or stars moved
    /// away from its record. Once per tick, before the tick's sends.
    void syncLiveProgress();
    /// Takes the session's body out of the world for good -- a disconnect, a
    /// sign-out -- saved first if it is the one the session is playing.
    void dropBody(Session&);
    /// Writes the account's stats, tree and loadout onto a body that already
    /// exists. Deliberately NOT a spawn: it must not heal, protect or reload
    /// anything, because it also runs on every loadout edit and talent
    /// purchase, including one sent from the death screen.
    void applyAccountToEntity(const PlayerRecord&, Entity);
    /// The same, onto EVERY body this session owns.
    ///
    /// The four handlers that change what the account is -- a loadout edit, a
    /// swap, a talent purchase, a reset -- go through here rather than writing
    /// session.entity, because a splitter gives one account two bodies. An
    /// edit that reached only the steered half would leave the other one
    /// wearing the previous ring until it was switched to, which is the shape
    /// the browser build's per-body loadout clone turned into a duplication
    /// bug (see src/server/connection/inventory.ts's splitState block).
    void applyAccountToSession(Session&);
    /// Credits the mob kills from this tick to every player who earned loot
    /// rights on the corpse: the gallery ledger, and the stars a mythic-or-
    /// better kill is worth.
    void bankKills();
    /// The farming boost (server/farming_boost.h): movement, boss fights, decay.
    void stepFarmingBoost(double nowMillis);
    /// The AFK check (shared/game/afk_check.h): who is due one, who ran out
    /// of time.
    void stepAfkChecks(double nowMillis);
    /// "/afkcheck <id> <points>": true when `text` was an answer (handled).
    bool handleAfkAnswer(Session& session, net::Connection& connection, const std::string& text);
    /// "/mod afk <username>": a moderator sends that player an AFK check now.
    /// True when `text` was that command (handled).
    bool handleModAfk(Session& session, net::Connection& connection, const std::string& text);
    /// Opens an AFK check for `session` on `peer`.
    void openAfkCheck(Session& session, net::Connection& peer, double nowMillis);
    /// One player's AFK check, by connection.
    struct AfkWatch {
        double playedMillis = 0;      ///< time in the world since the last check
        double dueAfterMillis = 0;    ///< played time the next check is due at
        double lastSeenMillis = 0;
        std::uint32_t id = 0;         ///< nonzero while a check is open
        std::vector<int> path;
        double sentMillis = 0;
        double deadlineMillis = 0;
    };
    std::unordered_map<net::ConnectionId, AfkWatch> afkWatch_;
    std::uint32_t nextAfkId_ = 1;
    /// Broadcasts the "has been defeated by" line a super, eternal or apex kill
    /// earns, credited to the top damage dealer on the corpse. `ranked` is the
    /// same damage-sorted ledger bankKills() paid the bounty out of; with no
    /// player to credit the line is just "has been defeated!". A summon (Pet)
    /// is never announced.
    void announceBossDefeat(Entity mob, const MobType&,
                            const std::vector<Bounty::Share>& ranked);
    /// Whether a dying mob counts as a BOSS for chat: super or above, and not
    /// one whose spawn went unannounced -- a prestige twin's super, a wave's
    /// below eternal, a QuietBoss -- nor a summon or a centipede's bead.
    /// announceBossDefeat and reportBossDamage both ask it.
    bool diedAsBoss(Entity mob, const MobType&) const;
    /// Tells everyone who landed damage on a dying super or apex, privately,
    /// how much: "You dealt 55m damage to the Super Ladybug." Read straight
    /// off the corpse's Bounty ledger, so it reaches every contributor --
    /// whether or not they earned loot, whoever landed the last blow.
    void reportBossDamage(Entity mob, const MobType&);
    /// Broadcasts "An Apex <petal> has been collected by @handle [Flower]!"
    /// for a ground pickup at apex or above, the player credited exactly as a
    /// boss kill credits them. Anything below apex is silent. The champion's
    /// crown has its own line, "The Champion's Crown has been taken by ...",
    /// and only at universal, the one there is.
    void announceRarePickup(const Session&, std::uint16_t petalIndex, Rarity rarity);
    /// The world half of a yggdrasil revival has already happened when this is
    /// called; the SESSION half is here -- a body whose death was announced
    /// needs that announcement retracted, or its next death is silent, and the
    /// client that was told the body died has to be told it stood back up or
    /// it keeps the death card over a flower it will not steer.
    void onPlayerRevived(Entity revived, Entity reviver);

    /// Every mob body in `realm`, as the discs a spawn point has to clear. One
    /// realm's, because a spawn is judged crowded by what stands on ITS map,
    /// not by a mob at the same numbers on another. Rebuilt per call: a spawn
    /// is rare and the alternative is a cache that has to be kept true.
    void collectSpawnBlockers(Realm realm, std::vector<MobDisc>& out) const;

    /// Drains the spawner's boss queue into chat. Worded per recipient: a
    /// player standing in the boss's own section is told it spawned, everyone
    /// else that it spawned "somewhere".
    void announceBossSpawns();

    Session* sessionFor(net::ConnectionId id);
    Session* sessionForEntity(Entity e);
    /// Whose damage a ledger row is: sessionForEntity, or the session whose
    /// LAST body this was while it has not made the next one (Session::
    /// lastBody). For crediting a kill only -- nothing else may treat a
    /// destroyed body as somebody's.
    Session* creditedSession(Entity body);

    /// The biome a realm belongs to.
    ///
    /// One realm is one map, and a map states its biome (defaulting to its own
    /// id), so this is the map's answer -- not the per-door `biome` the title
    /// screen files its buttons under, which is a property of a BUTTON and
    /// says nothing about where a body standing on the map is. The two
    /// generated realms answer with their own picker ids, so the ring and the
    /// maze are each a biome of their own.
    ///
    /// This is the unit a squad may not span and the unit bots are spread
    /// evenly over. Empty for a realm no map was staged for.
    std::string biomeOfRealm(Realm) const;
    /// What the spawn picker calls a biome -- the label on its door, so a
    /// refusal says "Desert" where the button says "Desert". Falls back to the
    /// raw id for a biome with no pickable door.
    std::string biomeLabel(const std::string& biome) const;
    /// Every staged map realm a typed biome name means: its biome id
    /// (biomeOfRealm, `prestige_` included), a map id, or its door's label,
    /// case and `-`/`_`/space alike. Empty for anything else -- the generated
    /// realms (arena, maze, waves, trials) have no bands to spawn from.
    std::vector<Realm> realmsOfBiome(const std::string& name) const;
    /// The biome the body of `entity` is standing in, or empty.
    std::string biomeOfEntity(Entity) const;

    /// Moves a body -- and its whole kit -- into another realm, and tells its
    /// client which map it is now standing on.
    ///
    /// This is what a teleporter does, and it is deliberately NOT
    /// teleportEntity(): that one moves a body inside its own realm and needs
    /// no position on the wire because the client's own snap-distance rule
    /// covers it. Crossing realms changes which grid is under the body, which
    /// nothing on the client can infer. A pad whose target is the realm the
    /// body is already in takes the short path: same grid, nothing to resend.
    /// Either way the client is told it was teleported (sendTeleported).
    void moveEntityToRealm(Entity, Realm, Vec2 position);

    // -- bots --------------------------------------------------------------
    //
    // A world with one flower in it is not the game the reference serves: it
    // tops the population up to ~23 with server-owned flowers that fight,
    // wander and die like anyone else. They are ordinary player entities with
    // no Session behind them, which is what makes every system -- combat,
    // loot eligibility, replication, the death reaper -- treat them as players
    // without knowing they exist.
    struct Bot {
        Entity entity = NULL_ENTITY;
        std::string name;
        /// This bot's own identity, separate from its name: its persona, its
        /// strafe direction, its slot in a raid ring and which patch of ground
        /// it gravitates to. A bot has no id string here, so it is given a
        /// number at creation and keeps it across every death -- two bots that
        /// happen to share a NAME still play differently.
        std::uint32_t id = 0;
        /// The realm this bot lives in, mirrored off its body.
        ///
        /// Bots are spread evenly over the biomes, so "the overworld" is no
        /// longer an answer the controller may assume: every terrain
        /// question, every broadphase query and every index below is asked
        /// about THIS realm. A bot never changes realm -- it is rebuilt in
        /// the one it was assigned, life after life -- so this is settled at
        /// birth and only re-read to keep it honest.
        Realm realm = Realm::Overworld;
        /// Wall-clock at which a dead bot's body is replaced. A corpse that
        /// respawns instantly reads as a flower that never died.
        double respawnAtMillis = 0;
        /// Whether this body's death has already been put on the wire. A bot
        /// corpse LINGERS -- bots revive each other -- so the reaper meets it
        /// on every tick until it is replaced, and the kill event must be sent
        /// exactly once. Cleared when the body comes back up, or a yggdrasil
        /// revival would leave the next death silent.
        bool deathAnnounced = false;
        BotAiState ai;
    };

    void maintainBots(double nowMillis);
    void stepBots(double nowMillis);
    /// Builds one bot body: every component a flower needs, plus the level and
    /// loadout the NAME seeds -- so a bot called "m28" is the same build every
    /// time it appears, exactly as it is in the reference.
    Entity createBotBody(const std::string& name, Realm realm, Vec2 spawn);
    void destroyBot(Bot& bot);
    /// How removable a bot is; higher goes first. Squared distance to the
    /// nearest human, so an unwatched bot on the far side of the map is
    /// retired before one a player is standing next to. Only ever compared
    /// BETWEEN BOTS OF ONE BIOME: every biome is empty of humans most of the
    /// time, so ranking across them would retire whole biomes first and undo
    /// the spread the spawn balance just built.
    double cullScore(const Bot& bot) const;
    /// Where a bot appears, in `realm`. Collects the mob bodies a candidate
    /// must be clear of, which is a walk over every mob in the world -- so a
    /// caller placing SEVERAL bots must collect once and use the overload
    /// below, or a large `set_bot_count` pays that walk per bot and lands as
    /// a tick spike.
    Vec2 pickBotSpawn(Realm realm);
    Vec2 pickBotSpawn(Realm realm, const std::vector<MobDisc>& blockers);

    /// The biomes bots are spread over, each as the realms it owns.
    ///
    /// Every biome a PLAYER can join from the title screen AND could live in,
    /// and only those. A bot standing somewhere no door leads is a bot in a
    /// place the game does not offer; a bot posted to ground nothing can
    /// survive on is a corpse on a three-second timer. See realmHoldsBots().
    /// Cached -- the maps do not change while the server runs.
    struct BotBiome {
        std::string name;
        std::vector<Realm> realms;
    };
    const std::vector<BotBiome>& botBiomes() const;
    /// Whether a realm has ground a standing population could live on: one
    /// spawn band that is neither dangerous nor a single creature's range.
    /// What keeps the bots out of Hel, by what its map SAYS rather than by
    /// its name.
    bool realmHoldsBots(Realm) const;
    /// Which realm the next bot is born in: a realm of whichever biome holds
    /// the fewest bots right now, so the population stays level across the
    /// map however bots die, respawn and are culled. Overworld when no biome
    /// has a door at all, which is every in-memory test world.
    Realm pickBotRealm();
    /// Which entry of botBiomes() a realm belongs to, or botBiomes().size()
    /// for a realm no listed biome owns -- the arena, the maze, and every
    /// map with no door into it.
    std::size_t botBiomeBucket(Realm) const;
    /// How many bots belong to each entry of botBiomes(), plus a last bucket
    /// for the ones that belong to no listed biome. Counted by the realm the
    /// bot was ASSIGNED, so a bot waiting on a respawn still holds its seat.
    void countBotsPerBiome(std::vector<int>& out) const;
    /// The roster entry owning this body, or null. How the reaper tells a bot
    /// apart from a flower whose connection went away: neither has a session.
    Bot* botForEntity(Entity);

    // -- bot AI ------------------------------------------------------------
    //
    // All of this is server/bot_ai.cpp, whose header explains the shape: one
    // sensing pass per tick, then an activity machine that holds whatever it
    // chose for at least a dwell period. server/bot_ai.h carries the tuning.

    /// One bot's decision for this tick, written into its PlayerInput.
    void stepOneBot(Bot&, double nowMillis);

    /// Everything one bot can see this tick, gathered in ONE broadphase query
    /// so that the decision and the steering cannot disagree about what is in
    /// the world -- which is exactly how the old controller ended up walking
    /// bots through mobs its targeting had filtered out.
    struct BotSenses {
        Vec2 at;
        double bodyRadius = kPlayerBaseRadius;
        double healthRatio = 1.0;
        /// The distance at which this bot's petals connect, at full attack
        /// extension. The whole combat controller is built on it.
        double reach = 0;

        /// The best thing to fight, already through the notice ranges, the
        /// leash and the stickiness bonus.
        Entity target = NULL_ENTITY;
        double targetDist = 0;
        double targetRadius = 0;
        bool targetIsBoss = false;

        /// A mob close enough that carrying on would walk into it. Always
        /// worth engaging, whatever the bot thought it was doing -- it is
        /// scored so far above everything else that it becomes `target`, which
        /// is why nothing below needs its distance.
        Entity blocker = NULL_ENTITY;

        /// The nearest mob actively hunting this bot, and the nearest drop.
        Entity threat = NULL_ENTITY;
        Entity pickup = NULL_ENTITY;

        /// How many live mobs were in sense range at all. What tells a bot its
        /// patch has gone barren and it is time to move on.
        int mobsInRange = 0;
    };
    void botSense(Bot&, double nowMillis, BotSenses& out);

    /// Picks and maintains the patch of ground a bot works.
    ///
    /// Bots are company, so a patch is chosen in a band a human is standing in
    /// -- far enough out not to crowd them, and spread over the band, which is
    /// stocked whole whoever stands in it (systems/spawning.h). With nobody on
    /// the bot's map it falls back to a spawn band suited to the bot's gear,
    /// so a joining player arrives into a world that already looks inhabited.
    void botUpdateHome(Bot&, double nowMillis, const BotSenses&);
    bool botPickHuntingGround(const Bot&, Vec2& out);

    /// The activities. Each one writes the bot's input and nothing else.
    void botFight(Bot&, const BotSenses&, double nowMillis);
    void botHunt(Bot&, const BotSenses&, double nowMillis);
    void botLoot(Bot&, const BotSenses&, double nowMillis);
    void botRetreat(Bot&, const BotSenses&, double nowMillis);
    void botTravel(Bot&, const BotSenses&, double nowMillis, Vec2 goal);
    void botRoam(Bot&, const BotSenses&, double nowMillis);
    void botRevive(Bot&, const BotSenses&, double nowMillis, Entity downed);

    /// Moves a bot into a new activity, resetting whatever the old one owned.
    void botEnter(Bot&, BotActivity, double nowMillis);

    /// Per-tick indexes, built once for the whole pass rather than per bot.
    void rebuildBotBossIndex(double nowMillis);
    /// A coarse count of where the mobs are standing, one grid per realm.
    ///
    /// A bot sees kBotSenseRadius and no further, so left to itself it picks
    /// somewhere to work by geometry and finds out whether anything lives
    /// there by walking to it. Measured, that is most of the population
    /// wandering most of the time. This is the part a player has that a bot
    /// does not -- a sense of where the action is -- and it is one pass over
    /// the mobs per tick rather than a query per bot.
    ///
    /// One grid per realm that has a bot in it, and none for the rest: a
    /// single grid would have every biome's mobs voting on where a bot in one
    /// of them should work.
    void rebuildBotMobHeat();
    int botMobHeatAt(Realm, Vec2) const;
    void computeBotRaidSlots(double nowMillis);
    void updateBotSquads(double nowMillis);
    /// Tells the bot controller that a boss has just appeared.
    ///
    /// The other half of announceBossSpawns: the same event that puts a line
    /// in everybody's chat also reaches the bots, and it reaches them from the
    /// SPAWNER rather than from whatever the per-tick index happened to
    /// notice, so a boss from any path at all -- a band stocking itself, a
    /// nest, the arena, an operator's console -- is one the bots know about
    /// and know the age of. Without it a boss is only ever discovered by the
    /// index sweep, which cannot tell a mob that spawned this tick from one
    /// that has been standing there since the server came up.
    void noteBossSighting(Entity boss, double nowMillis);
    /// Bots call fresh super/eternal/apex sightings out in chat, which (for a
    /// super or eternal) is also what rallies the population onto one. Spawn alerts are worked through first,
    /// oldest first, so what the bots shout about is what actually just
    /// happened.
    void announceNewBosses(double nowMillis);
    /// Rallies every bot onto the best boss in the world (eternal over super,
    /// then most recently seen, then closest to a human). Returns whether one
    /// was found; the chat handler answers the player either way.
    bool triggerBotRaid(double nowMillis);
    /// The rally point bots IN `realm` are currently pulled toward, if any. A
    /// rally is one boss in one biome; the bots working the others carry on.
    bool activeForcedRaidAnchor(double nowMillis, Realm realm, Vec2& out);
    /// The nearest boss within rally range of this bot, preferring eternals.
    bool botNearestBoss(const Bot&, Vec2& out, double& distOut);
    /// The one rule the three raid picks above share: among the live supers
    /// and eternals in botBosses_ -- apex never rallies anybody -- an eternal
    /// beats every super, then the most recently seen wins, then, when
    /// `humanTieBreak`, the one closest to a human. `realm` keeps only that
    /// realm's bosses, and `within` only those inside kBotBossRallyRange of a
    /// point. NULL_ENTITY when nothing qualifies.
    Entity bestRaidBoss(std::optional<Realm> realm, std::optional<Vec2> within,
                        bool humanTieBreak) const;

    // -- bot movement primitives -------------------------------------------

    /// Writes the finished heading into the bot's input: separation from other
    /// bots, repulsion from the mobs it is NOT engaging, the turn-rate limit,
    /// and the petal state.
    ///
    /// `avoidStrength` is how hard the mob repulsion pushes, which differs by
    /// what the bot is doing -- see kBotAvoidStrengthTravel/Fight.
    void botDrive(Bot&, Vec2 direction, double speedMultiplier, double avoidStrength,
                  double agility = 1.0, Entity engaging = NULL_ENTITY);
    /// Stands still. Petal state is left to the caller's last request.
    void botHold(Bot&);
    /// Extends or retracts the ring, with a hold so it cannot flicker.
    void botSetPetals(Bot&, bool out, double nowMillis, bool defending = false);

    /// The reference's sampled raycast. Deliberately not the terrain's exact
    /// swept test: this one steers through the diagonal seams and narrow gaps
    /// the exact one refuses, which is where bots are willing to walk.
    bool botRayHitsWall(Realm, Vec2 from, Vec2 to) const;
    /// Rotates a heading to the first probe offset with no wall in it.
    Vec2 botSteerAroundWalls(Realm, Vec2 from, Vec2 direction,
                             double probeDistance = kTileSize * 1.2) const;
    /// A steering bias away from every nearby mob except the one being fought.
    Vec2 botAvoidMobs(Realm, Vec2 at, Entity except, Vec2 heading,
                      double sidePreference = 1.0);
    /// Watches for the one unambiguous fault: a bot asking to move and not
    /// moving. Returns true while an escape manoeuvre is running.
    bool botHandleStuck(Bot&, double nowMillis);

    /// Follows a cached A* path toward `goal`, recomputing when it goes stale
    /// and smoothing it against line of sight. False when there is no usable
    /// path, which is the caller's cue to steer directly.
    bool botFollowPath(Bot&, double nowMillis, Vec2 goal, double speedMultiplier,
                       double avoidStrength, Entity engaging = NULL_ENTITY);
    bool botFindPath(Realm, Vec2 start, Vec2 goal, std::vector<Vec2>& out);
    /// Fills `scratch`'s walk grid for `realm`: see BotPathScratch::open.
    void botBuildWalkGrid(Realm, BotPathScratch& scratch) const;
    void botClearPath(BotAiState&);
    int botStrafeDirection(Bot&, double nowMillis);

    /// The closest downed bot worth diverting to revive, or NULL_ENTITY.
    Entity botFindReviveTarget(const Bot&, double nowMillis) const;
    bool botHasNearbyBuddy(const Bot&, double range) const;

    // -- bot loadout swaps -------------------------------------------------

    void botEquipPowder(Bot&);
    void botUnequipPowder(Bot&);
    void botEquipYggdrasil(Bot&);
    void botUnequipYggdrasil(Bot&);

    // -- bot reach ---------------------------------------------------------

    /// The farthest a petal edge can be from this bot's centre, plus the
    /// standoff buffer. Derived from the ring's own geometry rather than
    /// copied from it: a hand copy that drifts does not fail, it just parks
    /// the bot outside the range its petals actually reach.
    double botPetalReach(const Bot&, double ringGap) const;
    /// Highest petal rarity across the bot's active row, which is what decides
    /// the ground it wants to farm.
    int botMaxRarityIndex(const Bot&) const;
    /// The best tier anything on this map actually spawns at.
    ///
    /// A bot's standards are relative to its gear, and a bot geared past
    /// everything the world contains would otherwise have standards no mob can
    /// meet and walk past the lot. Resolved once from the maps' bands; the
    /// staged set does not change while the server is up.
    int botMapTierCeiling() const;
    mutable int botMapCeiling_ = -1;

    // -- tick phases -------------------------------------------------------
    void runSystems(double nowMillis, double dt);
    /// Bakes the endless realms' ground ahead of the flowers in them.
    void streamEndlessTerrain();

    /// Moves what the loot system handed out into the owning accounts.
    void bankPickups();
    void replicate(double nowMillis);
    void reapDead();

    ServerConfig config_;
    std::atomic<bool> running_{false};
    /// Written once, on the way out, by whatever asked the server to stop.
    /// See exitCode().
    int exitCode_ = 0;

    World world_;
    CommandBuffer commands_{world_};
    std::unique_ptr<Terrain> terrain_;
    /// Every staged map: where a joining player may be put down, what lives on
    /// each stretch of ground, and which pad leads to which other map. The
    /// realm an entity is in is the index into this.
    WorldMaps worldMaps_;
    SpatialGrid grid_;
    Rng rng_;
    /// The bots' OWN stream, separate from the world's.
    ///
    /// A controller that draws from rng_ decides what every other system rolls
    /// as well: change how often a bot pauses and the arena's crowd lands
    /// somewhere else, a drop table comes up differently, and a test that
    /// pinned any of it fails for a reason that has nothing to do with what
    /// changed. Bots are the most-tuned thing on the server, so they get their
    /// own stream and the world's rolls stop moving underneath them.
    Rng botRng_;

    Database database_;
    /// Registration and login limits, keyed on the peer address rather than on
    /// the session -- a session is a socket, and a socket is free. See
    /// server/account_limits.h.
    AccountLimiter accountLimits_;
    net::Listener listener_;

    /// Guild invitations waiting on an answer, keyed by the lower-cased
    /// invitee. In memory only and one deep per player, exactly as the
    /// reference's `pendingGuildInvites` is: an invitation is a conversation,
    /// not a record.
    struct PendingGuildInvite {
        std::string guildName;
        std::int64_t expiresAtMillis = 0;
    };
    std::unordered_map<std::string, PendingGuildInvite> guildInvites_;
    /// What serviceGuildPresence last saw: every authenticated account, keyed
    /// by lower-cased username, mapped to its guildLocation().
    std::unordered_map<std::string, std::string> guildPresence_;
    double nextGuildPresenceMillis_ = 0;
    /// Rebuilt by refreshGuildBodies each snapshot pass.
    std::unordered_map<std::string, std::vector<Entity>> guildBodies_;
    std::unordered_map<std::string, std::string> guildOfUser_;

    SquadRoster squads_;
    /// The flattened form the loot and XP rules read, rebuilt each tick.
    SquadEntityIndex squadIndex_;

    /// Admin consoles lent to players who are not database admins.
    ///
    /// Keyed by connection and held in memory only: a grant is for one life,
    /// so there is nothing here worth surviving a restart. See
    /// revokeTempAdmin() for every way one ends.
    struct TempAdminGrant {
        std::string grantedBy;
        double grantedAtMillis = 0;
        /// Chosen by whoever lent it, at their own tier or below.
        int tier = kTopAdminTier;
    };
    std::unordered_map<net::ConnectionId, TempAdminGrant> tempAdmins_;
    /// Where the `/admin db` key is kept, read again on every attempt so an
    /// edit to it needs no restart. Empty where the key is fixed.
    std::string adminDbKeyPath_;
    /// Every `/admin` command run here, kept in `admin_log.bin` beside the
    /// database. Not opened on a shard.
    AdminLog adminLog_;

    /// `/admin set_bot_count`'s override, or -1 for the default formula.
    /// Negative rather than optional because -1 is already what "no override"
    /// means everywhere this is read.
    int botCountOverride_ = -1;

    std::unordered_map<net::ConnectionId, Session> sessions_;
    std::unordered_map<net::ConnectionId, ClientView> views_;
    /// Each backed-up client's own pickup cues from the snapshots it was not
    /// sent, carried to the next one that goes (Replicator::Frame::heldEvents).
    std::unordered_map<net::ConnectionId, std::vector<WireEvent>> heldPickupCues_;

    /// catalogSkinLook's memo, by skin id. Memory only: a look is cheap to
    /// sample once and a catalog's worth of them is too slow to sample on
    /// every publish.
    struct CachedSkinLook {
        std::uint64_t shapesHash = 0;
        SkinLook look;
    };
    std::unordered_map<std::string, CachedSkinLook> skinLooks_;
    /// Every account's Custom-mode record that is not on a body right now,
    /// by user id. Memory only: the Custom mode's progress is wiped by a
    /// restart, by design.
    std::unordered_map<std::string, std::unique_ptr<PlayerRecord>> customRuns_;
    /// When runCustomPetalDrops places its next petal; 0 while nobody is in
    /// the mode, so the clock starts afresh with the first flower in.
    double nextCustomPetalDropMillis_ = 0.0;
    /// skinTally's counts, by skin id. Kept in step by handleVoteSkin; set
    /// stale by whatever rewrites account rows wholesale -- the start, the
    /// guest sweep, the admin editor -- and recounted on the next read.
    std::unordered_map<std::string, SkinTally> skinTallies_;
    bool skinTalliesStale_ = true;

    NetIdAllocator netIds_;
    Replicator replicator_;
    EventQueue events_;

    std::unique_ptr<MovementSystem> movement_;
    std::unique_ptr<MobAiSystem> mobAi_;
    std::unique_ptr<PetalSystem> petals_;
    std::unique_ptr<CombatSystem> combat_;
    std::unique_ptr<SpawnSystem> spawning_;
    /// The arena's crowd and the maze's corridors, populated whole.
    std::unique_ptr<ModeSpawner> modes_;
    /// The nests a flower walks into, and the private copies they lead to.
    std::unique_ptr<DungeonSystem> dungeons_;
    std::unique_ptr<LootSystem> loot_;
    /// The friendly NPCs the maps place, and who each one is looking at.
    std::unique_ptr<NpcSystem> npcs_;
    /// When each account may next buy from an oracle, on clockMillis_, keyed
    /// by userId. Server memory ONLY -- never written to the database -- so a
    /// restart forgets every wait, which is what makes the half hour easy to
    /// test past. Keyed by account rather than connection, so a relog does not.
    std::unordered_map<std::string, double> oracleReadyAt_;
    /// When each account may next trade, the same way: memory only, by userId.
    std::unordered_map<std::string, double> traderReadyAt_;
    /// When each account may next teleport to a checkpoint, the same way.
    std::unordered_map<std::string, double> checkpointReadyAt_;
    /// Who holds each petal at universal, as last found or forged, and when
    /// (clockMillis_). See kTitanHolderMemoMillis.
    struct HolderMemo {
        std::string username;
        double atMillis = 0;
    };
    std::unordered_map<std::uint16_t, HolderMemo> universalHolders_;

    /// Positions of every live flower, bots included, each with the realm it
    /// stands in, rebuilt each tick: what the band spawner wakes and sleeps
    /// records for, and what the NPCs turn to look at.
    std::vector<RealmPoint> activePlayers_;
    std::vector<Vec2> endlessAround_;
    /// Every flower's streamed box, bots included, rebuilt each tick. A mob
    /// none of them reaches is unseen: it does not think, move, separate or
    /// enter the broadphase (observers.h).
    std::vector<ViewBox> observerViews_;
    /// Writes every flower's PlayerLocation::viewOffset: where its client's
    /// camera stands once it has locked at a side of the map.
    void lockCameras();
    /// The same, restricted to real connections: what ModeSpawner fills the
    /// arena and the maze for, which a bot has no business keeping populated.
    /// The band spawner and the NPCs take activePlayers_, bots
    /// included (see runSystems).
    std::vector<RealmPoint> humanPlayers_;
    /// humanPlayers_ less the AFK flowers (kAfkMillis): the ones ModeSpawner
    /// keeps its spawns clear of.
    std::vector<RealmPoint> humanLaps_;

    std::vector<Bot> bots_;
    /// The biomes bots are spread over, resolved from the staged maps once.
    mutable std::vector<BotBiome> botBiomes_;
    mutable bool botBiomesReady_ = false;
    /// Scratch for the population balance, so picking a birthplace allocates
    /// nothing on a maintenance pass.
    mutable std::vector<int> botBiomeCounts_;
    /// Where the humans are standing, collected once per bot pass. Bots leave
    /// the mobs around a real player alone (kBotPlayerClaimRadius), and asking
    /// the session table per candidate mob per bot per tick would be a walk
    /// over it a few thousand times a second. With realms: a human in the
    /// desert claims nothing from a bot in the garden.
    std::vector<RealmPoint> botHumanSpots_;
    /// The heat grid rebuildBotMobHeat() fills, in kBotHeatCellSize cells --
    /// one per realm that has a bot in it, empty for the rest.
    struct BotHeatGrid {
        std::vector<std::uint16_t> cells;
        int cols = 0;
        int rows = 0;
    };
    std::vector<BotHeatGrid> botMobHeat_;
    /// Broadphase scratch for the bot controller, reused so a per-tick scan
    /// over two dozen bots does not allocate two dozen times.
    std::vector<Entity> botCandidates_;
    /// A second one, for the queries that run from INSIDE a decision that is
    /// still holding results from the first (mob avoidance runs while the
    /// combat controller holds its target's row).
    std::vector<Entity> botAvoidCandidates_;
    /// The world's boss-tier mobs, collected once per bot pass. A boss draws
    /// bots in from four thousand units away and asking the broadphase for that
    /// radius once per bot would query most of the map two dozen times a tick.
    std::vector<Entity> botBosses_;
    /// When each live boss was first seen, which is what "most recently
    /// spawned" means to a raid picker. The reference reads a spawn timestamp
    /// off the mob; nothing here carries one, and first sight is within a tick
    /// of the spawn because this pass runs every tick.
    std::unordered_map<Entity, double> botBossFirstSeen_;
    /// Bosses that have already been called out, so one is not announced twice.
    std::unordered_map<Entity, bool> botAnnouncedBosses_;
    /// Scratch for one callout pass: the alerts, then the standing index.
    std::vector<Entity> botCalloutQueue_;
    /// Bosses the spawner reported this tick or recently, oldest first.
    ///
    /// Small and bounded: a callout is on a minute-long cooldown, so this is a
    /// short queue of what to shout about next, not a log. Entries are dropped
    /// when the boss dies before its turn comes round.
    std::vector<Entity> botBossAlerts_;
    /// Suppresses a burst of callouts for the bosses that were already alive
    /// when the first pass ran.
    bool botBossAnnounceReady_ = false;
    double botNextBossAnnounceMillis_ = 0;

    /// The chat-triggered rally: every bot converges on this point regardless
    /// of distance until it lapses or its boss dies.
    struct BotForcedRaid {
        bool active = false;
        Vec2 at;
        /// Which biome's bots are being called. A rally is one boss standing
        /// in one map, and the bots in the others cannot walk to it: without
        /// this they march to the same COORDINATES in their own realm, which
        /// is a crowd of flowers standing on an empty field.
        Realm realm = Realm::Overworld;
        double untilMillis = 0;
    };
    BotForcedRaid botForcedRaid_;

    /// The angular slot each raider owns around its rally point, so a raid
    /// spreads around a boss instead of stacking on one side of it, and how
    /// wide the crowd it belongs to should stand. Rebuilt once per pass rather
    /// than per bot.
    ///
    /// The width is sized off the RAIDER COUNT: twenty flowers rallying into a
    /// circle a few body-widths across spend the whole fight shoving each
    /// other, and the shoving is what reads as a crowd of bots vibrating.
    struct BotRaidSlot {
        double angle = 0;
        double crowdRadius = kBotRaidRingMin;
    };
    std::unordered_map<Entity, BotRaidSlot> botRaidSlots_;

    /// A* scratch per realm. The tables are indexed by tile, so they are
    /// sized to one map's grid; sharing one across realms of different
    /// dimensions would reallocate and clear it on every search that crossed
    /// a biome boundary.
    std::vector<BotPathScratch> botPath_;
    /// How many A* recomputes are left this tick. A whole raid replanning
    /// together would otherwise spike the frame.
    int botPathBudget_ = 0;
    /// Wall-clock of the last tick with a human in the world. Bots outlive an
    /// empty server by a grace period so a quick reconnect does not land in a
    /// world that was just emptied.
    double lastHumanSeenMillis_ = 0;
    double nextBotMaintainMillis_ = 0;
    double nextBotJitterMillis_ = 0;
    int botCountJitter_ = 0;

    /// When the next fixed step is due, in the monotonic clock. A member
    /// rather than a local in run(), because the loop is no longer
    /// necessarily this object's.
    double nextTickMillis_ = 0;
    /// Simulation delta, low-pass filtered over the real elapsed time between
    /// ticks and clamped to three nominal steps.
    ///
    /// Driving the dt-scaled half off a constant 1/30 makes a flower's real
    /// speed scale with however fast the server is actually ticking, so it
    /// crawls under load; feeding the raw sample straight in makes each tick
    /// advance an uneven amount and the flower stutters. The filter keeps the
    /// speed honest and the motion smooth, and the clamp keeps a long stall
    /// from producing one giant step.
    ///
    /// Only step() writes it, so a test driving tick() by hand still gets an
    /// exactly fixed step.
    double smoothedDeltaSeconds_ = net::kTickSeconds;
    double lastTickWallMillis_ = 0;

    /// How far the time the world has been MOVED by (the smoothed deltas) runs
    /// ahead of the wall clock. Snapshots are stamped with the first: a tick
    /// that lands late moves everything by the smoothed step and not by its
    /// lateness, so stamped with the wall clock a steady walk is played back
    /// slow across a long gap and fast across the short one after it.
    double motionLeadMillis_ = 0;

    /// How long tick() itself took, drained once a second into a DebugStats
    /// broadcast. The mean says what the server costs at rest; the worst
    /// single tick of the window is the one that shows up as a stutter, and
    /// averaging it away would hide exactly the thing the graph is for.
    double debugTickAccumMillis_ = 0;
    double debugTickMaxMillis_ = 0;
    int debugTickSamples_ = 0;
    /// Snapshots replicate() held back from a connection still draining the
    /// last ones, since the stats line last printed.
    std::uint64_t skippedSnapshots_ = 0;
    /// Printed at most once a minute, so a crowd on slow lines is a line in
    /// the log rather than the log.
    double nextSkipLogMillis_ = 0.0;
    double nextDebugStatsMillis_ = 0;

    /// Where the current tick's time went: tick() stamps the end of each of
    /// its phases here. A tick past kSlowTickLogMillis turns the stamps into
    /// one log line naming the phases that cost something, so a spike on a
    /// live server says what it was without a profiler attached. Only the
    /// worst slow tick of each second is printed -- an overloaded server
    /// would otherwise write thirty lines a second to a small disk.
    struct TickPhase {
        const char* name;
        double endedMillis;
    };
    void markTickPhase(const char* name);
    std::string describeTickPhases(double tookMillis) const;
    /// Room for every stamp tick() makes (23 today) with some to spare: a stamp
    /// past the end is dropped, and its time is reported as `other`.
    std::array<TickPhase, 48> tickPhases_{};
    std::size_t tickPhaseCount_ = 0;
    double tickStartedMillis_ = 0;
    double slowTickWorstMillis_ = 0;
    std::string slowTickLine_;

    /// The same stamps summed over the DebugStats window, for the debug
    /// panel's Server tab: what each phase cost in total, its worst single
    /// tick, and how many ticks it ran in (the idle gate and the snapshot
    /// cadence skip some). foldTickPhases adds one tick after step() has timed
    /// it; broadcastDebugStats sends the window and zeroes it.
    ///
    /// Entries are kept, zeroed, from one window to the next, and each new one
    /// is inserted after the phase that ran before it, so the list stays in
    /// the order tick() runs its phases whatever the first tick happened to
    /// skip -- the panel's rows do not reshuffle. `other` is the part of the
    /// tick no stamp covers: the work above tickStartedMillis_ and anything
    /// after the last stamp.
    struct TickPhaseTotal {
        const char* name = "";
        double totalMillis = 0;
        double maxMillis = 0;
        int runs = 0;
    };
    void foldTickPhases(double tookMillis);
    std::vector<TickPhaseTotal> tickPhaseTotals_;
    TickPhaseTotal tickOtherTotal_{"other"};

    /// The same stamps over a few minutes, for one line in the log
    /// (reportTickPhases): what each phase costs a tick on average, and what
    /// the world held while it did. A production box's log is where its tick
    /// can be read without anyone having the debug panel open, and the slow
    /// tick lines only ever show the outliers.
    static constexpr double kTickReportMillis = 300000.0;
    std::vector<TickPhaseTotal> tickReportTotals_;
    TickPhaseTotal tickReportOther_{"other"};
    double tickReportMillis_ = 0;
    double tickReportMaxMillis_ = 0;
    int tickReportTicks_ = 0;
    double nextTickReportMillis_ = 0;
    /// Logs the window when `print`, and starts the next one either way.
    void reportTickPhases(bool print);

    /// When the next snapshot is due, should net::kSnapshotsPerSecond ever be
    /// set below the tick rate: the per-recipient encode/cull/delta pass is
    /// the most expensive thing in the tick that nothing simulated depends on.
    double nextSnapshotMillis_ = 0;
    /// Counts snapshots actually sent, which is what the far-band update
    /// cadence is staggered against (Replicator::farSnapshotStride).
    std::uint32_t snapshotIndex_ = 0;

    /// The clock every deadline this class owns is measured against: the
    /// `nowMillis` the last tick was given.
    ///
    /// NOT monotonicMillis() directly. tick() is handed its time by the caller
    /// -- run() passes the monotonic clock, a test passes a synthetic one --
    /// and a squad invite stamped from one clock while the expiry sweep reads
    /// the other is an invite that never lapses, or one that lapses at once.
    double clockMillis_ = 0;

    std::uint32_t tick_ = 0;
    double nextPersistMillis_ = 0;
    /// When a save the journal asked for (Database::wantsSaveNow) may next
    /// be tried.
    double nextUrgentSaveMillis_ = 0;
    /// When reapSessionsWithoutSockets next runs; once a second is plenty for
    /// a check that should never find anything.
    double nextSocketAuditMillis_ = 0;

    /// The boss clocks as persistBossClocks last wrote them, on clockMillis_,
    /// so an unchanged clock costs a compare rather than a table write.
    struct SavedBossClock {
        std::string biome;
        double eternalReadyMillis = 0;
        double apexReadyMillis = 0;
        double apexDueMillis = 0;
    };
    std::vector<SavedBossClock> savedBossClocks_;
    bool bossClocksRestored_ = false;
    /// The Infinite's discovered areas, by endless realm map id: every
    /// GeneratedSection key anyone has stood in. `dirty` until the set is
    /// next written into the `discoveredAreas` table.
    struct DiscoveredAreas {
        std::unordered_set<std::uint64_t> keys;
        bool dirty = false;
    };
    std::unordered_map<std::string, DiscoveredAreas> discoveredAreas_;
    bool discoveredAreasRestored_ = false;
    double nextDiscoveryCheckMillis_ = 0;
    double nextDiscoveryPersistMillis_ = 0;
    /// When Hel's next sacrifice appears, on clockMillis_; negative until the
    /// first tick reads or deals it. The second figure is what was last
    /// written to the database, so an unchanged clock costs a compare.
    double sacrificeReadyMillis_ = -1.0;
    double savedSacrificeReadyMillis_ = -1.0;
    /// The sacrifice lying on the ground, if one is.
    Entity sacrificeDrop_ = NULL_ENTITY;
    /// The sacrifice clock's and placement's own stream, so dealing a wait
    /// never moves what rng_ hands every other spawn.
    Rng sacrificeRng_;
    /// Kill-coin rolls' own stream, seeded off the clock as well as the world
    /// seed: a roll must not be predictable from the server's config, and it
    /// must not move what rng_ hands every other system.
    Rng killCoinRng_;
    ByteWriter scratch_;

    /// One line broadcastChat sent, kept for sendChatHistory.
    struct ChatHistoryLine {
        net::ChatChannel channel = net::ChatChannel::Global;
        std::string author;
        std::string text;
        std::int64_t sentAtMillis = 0;   ///< Unix time, Database::nowMillis
        std::uint64_t messageId = 0;
    };
    /// The last lines said to everyone, oldest first. Only broadcastChat
    /// feeds it: a squad or guild line, or a reply to one player's command,
    /// was never everybody's to replay. Memory only -- a restart starts the
    /// room over, as it does for the players in it.
    std::deque<ChatHistoryLine> chatHistory_;
    /// Issued by the standalone server or the gateway, across all channels.
    std::uint64_t nextChatId_ = 1;
};

} // namespace flix
