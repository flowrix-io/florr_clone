// The game server. Headless: it draws nothing and opens no window.
//
// Two builds, one program. Natively it owns its loop and listens on a TCP
// port. Under emscripten it runs on Node, listens for WebSocket -- and, when a
// certificate is configured, WebTransport -- sessions, and hands step() to a
// timer, because blocking the Node event loop is exactly what would stop every
// message from ever being delivered.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "server/auto_update.h"
#include "server/cluster/host.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include "server/account_limits.h"
#endif

#ifdef __EMSCRIPTEN__
namespace {
/// The running server, for flix_server_wake. Null before start() and again
/// once shutdown() has run.
flix::ServerHost* g_wasmServer = nullptr;
} // namespace

/// Handles what has just arrived, between two passes of the main loop. Called
/// from JavaScript only, from the hook armWakeOnArrival installs.
/// Get the flix server wake.
/// Time O(1), space O(1).
extern "C" EMSCRIPTEN_KEEPALIVE void flix_server_wake() {
    if (g_wasmServer) g_wasmServer->serviceArrivals();
}

// Public event sockets never create game sessions. Apply the same proxy
// trust rules and IPv6 /64 grouping before admitting one. ccall copies the
// result into a JS string synchronously on the Node event loop.
extern "C" EMSCRIPTEN_KEEPALIVE const char* flix_event_address(
    const char* peer, const char* forwardedFor, const char* realIp, const char* cfConnectingIp) {
    static std::string key;
    key = flix::addressKey(flix::clientAddress(peer, {forwardedFor, realIp, cfConnectingIp}));
    return key.c_str();
}

namespace {
bool g_tickArmed = false;

/// Wake for the next tick or for a pending storage slice between ticks.
///
/// Those passes come every 16 to 17 ms and a tick is due every 33, so whether
/// a tick lands two passes after the last or one, or three, is decided by a
/// millisecond of timer noise: ticks measured 12 to 60 ms apart.
/// Arm the tick timer.
/// Time O(1), space O(1).
void armTickTimer() {
    if (g_tickArmed || !g_wasmServer) return;
    // Never a zero timer: a server with nothing due (one draining, say) would
    // be stepped again at once, over and over. kMinPassMillis, as natively.
    const double wait = std::max(flix::kMinPassMillis, g_wasmServer->millisUntilTick());
    g_tickArmed = true;
    emscripten_async_call(
        // Continue on the next browser frame.
        // Callback time O(1), space O(1).
        [](void*) {
            g_tickArmed = false;
            // False only once the server has been stopped; the main loop's own
            // pass sees the same answer and does the shutting down.
            if (g_wasmServer && g_wasmServer->step()) armTickTimer();
        },
        nullptr, static_cast<int>(std::ceil(wait)));
}
} // namespace
#endif

namespace {

#ifndef __EMSCRIPTEN__
flix::ServerHost* g_server = nullptr;

// Respond to a shutdown signal.
// Time O(1), space O(1).
void onSignal(int) {
    // Only an atomic flag is stored here; flushing the database and telling
    // clients happens on the main thread, where it is safe to do.
    if (g_server) g_server->stop();
}
#endif

/// An environment variable, or empty. Node's under emscripten, whose own
/// environment is made up.
/// Get the environment value.
/// Time O(bytes), space O(bytes).
std::string environmentValue(const char* name) {
#ifdef __EMSCRIPTEN__
    char value[512] = {0};
    // clang-format off
    EM_ASM({ stringToUTF8(process.env[UTF8ToString($0)] || "", $1, $2); }, name, value,
           static_cast<int>(sizeof value));
    // clang-format on
    return value;
#else
    const char* value = std::getenv(name);
    return value != nullptr ? value : "";
#endif
}

/// The last line the process prints, and the code it leaves behind. A restart
/// exits non-zero deliberately, because that is the one code every supervisor
/// restarts on. pm2's default autorestart would bring the process back after
/// any exit, but systemd's Restart=on-failure -- and pm2 with 0 in its
/// stop_exit_codes -- read exit 0 as "this one was meant to end" and leave the
/// server down, so the exit that is supposed to be followed by a start must
/// not look like a clean shutdown (GameServer::exitCode).
/// Report the exit.
/// Time O(1), space O(1).
int reportExit(int code) {
    if (code == 0) {
        std::printf("shut down cleanly\n");
    } else {
        std::printf("stopped for restart; exiting with code %d so the supervisor starts us "
                    "again\n",
                    code);
    }
    return code;
}

// Report the start.
// Time O(1), space O(1).
void reportStart(flix::ServerHost& host, const flix::ServerConfig& config) {
    switch (host.server()->role()) {
        case flix::ServerConfig::Role::Shard:
            std::printf("serving a gateway's game\n");
            break;
        case flix::ServerConfig::Role::Gateway:
            std::printf("listening on port %u, as a cluster's gateway\n",
                        static_cast<unsigned>(config.port));
            break;
        case flix::ServerConfig::Role::Alone:
            std::printf("listening on port %u\n", static_cast<unsigned>(config.port));
            break;
    }
}

// Promote the copy.
// Time O(bytes + T), space O(S) (including promote()).
bool promoteCopy(const flix::ServerConfig& config) {
    std::string note;
    if (!flix::cluster::promote(config.databasePath, note)) {
        std::fprintf(stderr, "could not promote: %s\n", note.c_str());
        return false;
    }
    std::printf("[cluster] this server is the gateway now; %s\n", note.c_str());
    return true;
}

// Unlink the server.
// Time O(n^2), space O(bytes + depth).
bool unlinkServer(const flix::ServerConfig& config) {
    std::string note;
    if (!flix::cluster::unlink(config.databasePath, note)) {
        std::fprintf(stderr, "could not unlink: %s\n", note.c_str());
        return false;
    }
    std::printf("[cluster] this server is on its own again\n");
    return true;
}

// Print command-line help.
// Time O(bytes), space O(1).
void usage(const char* program) {
    std::printf("usage: %s [options]\n"
                "  --port <number>    listen port (default 2096)\n"
                "  --host <address>   bind address (default: all interfaces)\n"
                "  --data <dir>       the staged content: mobs.json, petals.json,\n"
                "                     mob_drops.json and the maps (default data)\n"
                "  --db <path>        account database (default inventory.json)\n"
                "  --seed <number>    simulation random seed\n"
                "\n"
                "sharding (cpp/docs/ARCHITECTURE.md):\n"
                "  (with no --role, as `/admin cluster` left it: see <db>.cluster)\n"
                "  --promote          make this linked server the gateway, out of its copy of\n"
                "                     the database: for a gateway that is not coming back\n"
                "  --unlink           make this linked server a server of one, its own\n"
                "                     database back: for one whose gateway is gone\n"
                "  --role <role>      alone, gateway or shard, whatever was linked\n"
                "  --cluster-secret <text>\n"
                "                     what proves the servers to each other; or put it in\n"
                "                     FLIX_CLUSTER_SECRET, where `ps` does not show it\n"

                "  --shards <n>       gateway: how many servers to wait for before dealing the\n"
                "                     biomes out (default and least 2)\n"
                "  --gateway <host[:port]|wss://domain>\n"
                "                     shard: a direct game address (default 127.0.0.1:2096)\n"
                "                     or a public domain (wss on 443, Node build).\n"
                "                     Explicit ws:// and wss:// select the transport.\n"
                "  --shard-name <n>   shard: what logs and /admin shards call it\n"
                "  --copy <path>      shard: where to keep its copy of the database\n"
                "  --public-host <host[:port]>\n"
                "                     the hostname players who come through the game's\n"
                "                     proxy (Cloudflare) reach this server at, e.g. a\n"
                "                     proxied DNS name or tunnel for this machine. The\n"
                "                     gateway relays no client's traffic and never sends\n"
                "                     such a player to a server's own port, so behind\n"
                "                     Cloudflare every shard needs a domain. Usually set\n"
                "                     on the gateway instead, which wins: /admin shards\n"
                "                     domain <server> <host>\n"
                "  --public-port <n>  public port (default 443)\n"
                "  --lease-journal <path>\n"
                "                     shard: where it records the rows lent to it before\n"
                "                     its players see them (default <copy>.leases)\n"
                "  --simulate         gateway: simulate a share of the biomes as well, its\n"
                "                     players on the gateway's own port. Started anyway\n"
                "                     when a server's domain does not reach it\n"
#ifdef __EMSCRIPTEN__
                "  --cert <path>      TLS certificate. Without it, cert.crt then\n"
                "                     dev-cert.crt are looked for in the working\n"
                "                     directory; https also enables WebTransport\n"
                "  --key <path>       private key for --cert\n"
                "  --web-root <dir>   directory the client is served from (default:\n"
                "                     the build directory this module is in)\n"
#endif
                ,
                program);
}

#ifdef __EMSCRIPTEN__
/// Mounts the real directory holding `databasePath` over the same path in the
/// virtual filesystem, so the accounts file the server reads and writes is an
/// ordinary file on disk. Called before start(), which loads it. Rewrites
/// `databasePath` to the absolute path it resolved to.
///
/// The resolving is the point. Node`s working directory and the emscripten
/// filesystem`s are not the same place: the latter is always `/`, so a
/// relative --db -- and the default is the bare `inventory.json` that
/// `pm2 start server.js` gets -- names a file in memory that has nothing to do
/// with the one on disk of the same name. The server then loads no accounts,
/// saves to nowhere, and says nothing about either, which is how a database
/// comes to look wiped while sitting intact beside the process that is
/// ignoring it.
/// Mount the database directory.
/// Time O(pathBytes), space O(pathBytes).
bool mountDatabaseDirectory(std::string& databasePath, std::string& errorOut) {
    // The caller owns the buffer, as in shared/net/web_channel.cpp: a path or
    // a failure message, and neither is worth exporting malloc for.
    char answer[1024] = {0};
    // clang-format off
    const int failed = EM_ASM_INT({
        const path = require("path");
        const fs = require("fs");
        const file = path.resolve(UTF8ToString($0));
        const directory = path.dirname(file);
        try {
            // The directory, not the file: --db may name one that does not
            // exist yet, which is an ordinary first run.
            fs.mkdirSync(directory, { recursive: true });
            FS.mkdirTree(directory);
            // Mounted already: a shard's lease journal beside its copy.
            if (!FS.isMountpoint(FS.lookupPath(directory, { follow: true }).node)) {
                FS.mount(NODEFS, { root: directory }, directory);
            }
        } catch (e) {
            stringToUTF8(directory + ": " + e, $1, $2);
            return 1;
        }
        stringToUTF8(file, $1, $2);
        return 0;
    }, databasePath.c_str(), answer, static_cast<int>(sizeof answer));
    // clang-format on

    if (failed) {
        errorOut = "the database directory cannot be reached from the host "
                   "filesystem (" +
                   std::string(answer) + ")";
        return false;
    }
    databasePath = answer;
    return true;
}

/// Mounts the directory the database's backups go in, for the same reason as
/// the database's own, and by the same rule the writer uses
/// (Database::backupDirectoryFor): one level ABOVE the database's directory,
/// so it is not under that mount -- `/home/ubuntu/db_backups` beside
/// `/home/ubuntu/dist`. Left to MEMFS, every snapshot `backup_db` and
/// `update` took said it was saved to a real path and vanished at the next
/// restart, the one `update` takes it for included. Already inside the
/// database's directory -- a database one level below the root, whose backups
/// stay beside it -- it is the host's with no second mount.
///
/// Not fatal: a server without backups still serves its players. But nothing
/// relies on this having worked. Database::backup asks Node whether each
/// snapshot is really on the host's disk and refuses it when not, so a failed
/// mount is a refused `backup_db` and an aborted `update`, said in so many
/// words, and never a phantom. The mount is tried once, here, so the refusals
/// last until a restart finds the directory reachable: putting it right on
/// the host while the server runs mounts nothing.
/// Mount the backup directory.
/// Time O(pathBytes), space O(pathBytes).
void mountBackupDirectory(const std::string& databasePath) {
    const std::string backups = flix::Database::backupDirectoryFor(databasePath);
    const std::size_t slash = databasePath.find_last_of('/');
    const std::string directory =
        slash == std::string::npos ? std::string() : databasePath.substr(0, slash);
    if (!directory.empty() && backups.compare(0, directory.size() + 1, directory + "/") == 0) {
        return;
    }
    char answer[1024] = {0};
    // clang-format off
    const int failed = EM_ASM_INT({
        const fs = require("fs");
        const directory = UTF8ToString($0);
        try {
            fs.mkdirSync(directory, { recursive: true });
            FS.mkdirTree(directory);
            FS.mount(NODEFS, { root: directory }, directory);
        } catch (e) {
            stringToUTF8(directory + ": " + e, $1, $2);
            return 1;
        }
        return 0;
    }, backups.c_str(), answer, static_cast<int>(sizeof answer));
    // clang-format on
    if (failed) {
        std::fprintf(stderr,
                     "[db] the backup directory cannot be reached from the host filesystem "
                     "(%s); backup_db and update will refuse until the server is restarted "
                     "with it reachable\n",
                     answer);
    }
}

/// Has Node hand SIGINT and SIGTERM to this module instead of dying of them.
///
/// They are what `pm2 stop`, `pm2 restart` and a Ctrl-C send, and the native
/// build catches both with std::signal (onSignal, above). Under Node a C
/// signal handler is never called, and a process with no listener for one of
/// these is simply killed by it -- so the server never reached shutdown(), and
/// whatever its players had done since the last periodic save, up to half a
/// minute of it, went down with the process. The listener only NOTES the
/// signal, the way shared/net/web_channel.cpp's socket callbacks only note what
/// arrived: the main loop reads it on its next pass and makes the same stop()
/// the native handler makes, so the final save is written by the ordinary way
/// out.
// clang-format off
// Register handlers for server shutdown.
// Time O(1), space O(1).
EM_JS(void, flix_catch_stop_signals, (), {
    Module.flixStopSignal = "";
    const note = (name) => {
        if (!Module.flixStopSignal) Module.flixStopSignal = name;
    };
    process.on("SIGINT", () => note("SIGINT"));
    process.on("SIGTERM", () => note("SIGTERM"));
});
// clang-format on

/// Whether one of those signals has arrived since the listeners went in.
// clang-format off
// Check whether the host requested shutdown.
// Time O(1), space O(1).
EM_JS(int, flix_stop_signalled, (), { return Module.flixStopSignal ? 1 : 0; });
// clang-format on

/// Has bytes landing on any socket run flix_server_wake, so what arrived is
/// answered at once rather than at the main loop's next pass. That loop is a
/// 60 Hz timer under Node, and waiting it out was up to 17 ms of every round
/// trip -- a ping, a login, a craft. Once per turn of the event loop however
/// many sockets spoke in it: setImmediate runs after Node has dispatched all
/// the I/O it found, which is also what keeps the wake outside any callback
/// that is itself inside the module. Off again with 0.
// clang-format off
// Wake the server when a packet arrives.
// Time O(1), space O(1).
EM_JS(void, flix_wake_on_arrival, (int on), {
    const net = Module.flixNet;
    if (!net) return;
    if (!on) { net.onDelivered = null; return; }
    let pending = false;
    net.onDelivered = () => {
        if (pending) return;
        pending = true;
        setImmediate(() => {
            pending = false;
            _flix_server_wake();
        });
    };
});
// clang-format on
#endif

} // namespace

// Start the game server.
// Time O(setup + ticks * tickCost), space O(state) (over the session).
int main(int argc, char** argv) {
    // Line-buffer stdout. It is fully buffered by default whenever it is not a
    // terminal, which is every way the server is actually run -- under pm2, in
    // a redirect, in a CI log -- so the map summary and "listening on port"
    // sat in a 4KB buffer until the process exited. A server whose start-up
    // report only appears once it has stopped is a server nobody can check.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    flix::ServerConfig config;
    bool pinned = false;
    bool promote = false;
    bool unlink = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        // Read the next value.
        // Callback time O(bytes), space O(1).
        const auto next = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--port")
            config.port = static_cast<std::uint16_t>(std::atoi(next("--port")));
        else if (arg == "--host")
            config.bindHost = next("--host");
        else if (arg == "--data")
            config.dataDir = next("--data");
        else if (arg == "--db")
            config.databasePath = next("--db");
        else if (arg == "--seed")
            config.worldSeed = std::strtoull(next("--seed"), nullptr, 10);
        else if (arg == "--cert")
            config.certPath = next("--cert");
        else if (arg == "--key")
            config.keyPath = next("--key");
        else if (arg == "--web-root")
            config.webRoot = next("--web-root");
        else if (arg == "--role") {
            const std::string role = next("--role");
            pinned = true;
            if (role == "gateway")
                config.role = flix::ServerConfig::Role::Gateway;
            else if (role == "shard")
                config.role = flix::ServerConfig::Role::Shard;
            else if (role != "alone") {
                std::fprintf(stderr, "--role is alone, gateway or shard\n");
                return 2;
            }
        } else if (arg == "--cluster-secret")
            config.clusterSecret = next("--cluster-secret");
        else if (arg == "--cluster-port" || arg == "--cluster-host") {
            // The servers link on the game's own port now: there is no other.
            const std::string flag = arg;
            next(flag.c_str());
            std::fprintf(stderr, "%s is gone: servers dial the gateway's game port (--port)\n",
                         flag.c_str());
        } else if (arg == "--shards")
            config.expectedShards = std::atoi(next("--shards"));
        else if (arg == "--shard-name")
            config.shardName = next("--shard-name");
        else if (arg == "--copy")
            config.copyPath = next("--copy");
        else if (arg == "--simulate")
            config.simulates = true;
        else if (arg == "--simulation-port" || arg == "--simulation-public-host") {
            // The gateway's own simulation takes its players on the gateway's port.
            const std::string flag = arg;
            next(flag.c_str());
            std::fprintf(stderr,
                         "%s is gone: the gateway's own simulation takes its players on --port\n",
                         flag.c_str());
        } else if (arg == "--public-host") {
            const std::string flag = arg;
            std::string host = next(flag.c_str());
            std::uint16_t port = 0;
            // host:port, or a bare host (an IPv6 one in brackets for a port).
            const std::size_t colon = host.rfind(':');
            const bool bareIpv6 = host.find(':') != colon && host.front() != '[';
            if (colon != std::string::npos && !bareIpv6 && host.find(']', colon) == std::string::npos) {
                const int parsed = std::atoi(host.c_str() + colon + 1);
                if (parsed <= 0 || parsed > 65535) {
                    std::fprintf(stderr, "%s is host[:port], not %s\n", flag.c_str(), host.c_str());
                    return 1;
                }
                port = static_cast<std::uint16_t>(parsed);
                host.erase(colon);
            }
            config.publicHost = host;
            if (port != 0) config.publicPort = port;
        } else if (arg == "--public-port")
            config.publicPort = static_cast<std::uint16_t>(std::atoi(next("--public-port")));
        else if (arg == "--lease-journal")
            config.leaseJournalPath = next("--lease-journal");
        else if (arg == "--promote")
            promote = true;
        else if (arg == "--unlink")
            unlink = true;
        else if (arg == "--gateway") {
            const std::string where = next("--gateway");
            if (!flix::cluster::parseGateway(where, config.gatewayHost, config.gatewayPort,
                                             config.gatewaySecure)) {
                std::fprintf(stderr, "--gateway expects host[:port] or a WebSocket URL at /link\n");
                return 2;
            }
        } else if (arg == "--help" || arg == "-h") {
            usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
            usage(argv[0]);
            return 2;
        }
    }

    if ((promote || unlink) && (pinned || (promote && unlink))) {
        std::fprintf(
            stderr, "--promote or --unlink is for a server linked by /admin cluster, with no --role\n");
        return 2;
    }
    if (config.role != flix::ServerConfig::Role::Alone && config.clusterSecret.empty()) {
        config.clusterSecret = environmentValue("FLIX_CLUSTER_SECRET");
        if (config.clusterSecret.empty()) {
            std::fprintf(stderr, "a sharded game needs --cluster-secret or FLIX_CLUSTER_SECRET\n");
            return 2;
        }
    }

#ifdef __EMSCRIPTEN__
    const bool shard = config.role == flix::ServerConfig::Role::Shard;
    // The embedded content is in memory and read-only, which is right for it.
    // The database is neither: it has to survive a restart, so the directory
    // it lives in is the real filesystem, mounted at the path the config
    // already names -- and so is the one its backups go in, which is not
    // under it. Everything else stays in MEMFS.
    std::string error;
    // Fatal, where it used to be a warning. Every account on this server is in
    // that one file; starting without it would serve an empty world and then
    // persist nothing, and both halves of that are silent.
    if (!shard && !mountDatabaseDirectory(config.databasePath, error)) {
        std::fprintf(stderr, "could not start: %s\n", error.c_str());
        return 1;
    }
    if (!shard) mountBackupDirectory(config.databasePath);
    // A shard has no database but the copy it is sent, where it keeps one.
    if (shard && !config.copyPath.empty() && !mountDatabaseDirectory(config.copyPath, error)) {
        std::fprintf(stderr, "could not start: %s\n", error.c_str());
        return 1;
    }
    // Beside the copy, which is on the real disk; one named on its own is put
    // on it too.
    if (shard && !config.leaseJournalPath.empty() &&
        !mountDatabaseDirectory(config.leaseJournalPath, error)) {
        std::fprintf(stderr, "could not start: %s\n", error.c_str());
        return 1;
    }
    if (shard && config.leaseJournalPath.empty() && !config.copyPath.empty()) {
        config.leaseJournalPath = config.copyPath + ".leases";
    }
    if (shard && config.leaseJournalPath.empty()) {
        std::fprintf(stderr, "[cluster] no --lease-journal or --copy: what this server's players are "
                             "shown and the gateway has not yet taken dies with this process\n");
    }
    if (promote && !promoteCopy(config)) return 1;
    if (unlink && !unlinkServer(config)) return 1;

    // The client an update held back for this build (server/auto_update.h),
    // in place before the listener can serve the old one.
    flix::autoupdate::installPendingClient();

    // Leaked deliberately: main() returns as soon as the timer is armed and
    // the server has to outlive it. Node exiting is this process's exit.
    auto* server = new flix::ServerHost();
    if (!server->start(config, pinned, error)) {
        std::fprintf(stderr, "could not start: %s\n", error.c_str());
        return 1;
    }
    reportStart(*server, config);
    // Once the server is up, and before its first pass: a signal before this
    // point has nothing to save, and may end the process the way it always
    // has.
    flix_catch_stop_signals();
    g_wasmServer = server;
    // A shard's one socket is dialled here, so there is a socket layer for the
    // hook below to be put on.
    server->serviceArrivals();
    flix_wake_on_arrival(1);
    emscripten_set_main_loop_arg(
        // Run one browser frame.
        // Callback time O(1), space O(1).
        [](void* handle) {
            auto* running = static_cast<flix::ServerHost*>(handle);
            // A signal becomes the stop() onSignal makes natively, here on the
            // loop's own turn; the step below then returns false and the
            // shutdown is the ordinary one, exit code 0 included. A scheduled
            // restart reaches the same place having set its own code first.
            if (flix_stop_signalled()) running->stop();
            if (running->step()) {
                armTickTimer();
                return;
            }
            flix_wake_on_arrival(0);
            g_wasmServer = nullptr;
            emscripten_cancel_main_loop();
            const int code = reportExit(running->exitCode());
            // Node's own exit is this process's exit, reached directly for
            // either code. Cancelling the loop only lets Node run out of work,
            // and that is right for neither: a Node that runs out of work exits
            // 0 -- the one code a restart may not leave behind, because 0 is
            // what tells systemd's on-failure policy, or pm2 with 0 in its
            // stop_exit_codes, to leave the server down -- and nothing promises
            // that it runs out promptly once the listener has closed. After a
            // signal that matters, because the listeners above mean the signal
            // no longer ends the process by itself. It is reached directly
            // rather than through emscripten_force_exit(): with EXIT_RUNTIME
            // off that call still exits with the right code, but warns on the
            // way out that it cannot shut the runtime down, and a line reading
            // "cannot actually shut down" in the log of every restart is a
            // false alarm an operator would have to learn to ignore. Nothing is
            // left to tear down in any case -- shutdown() above has already
            // flushed every account and the database.
            // clang-format off
            EM_ASM({ process.exit($0); }, code);
            // clang-format on
        },
        server,
        // 0 lets the runtime pick; on Node that is a timer well above the
        // rate the simulation ticks at, and step() ticks only when one is due.
        0, 0);
    return 0;
#else
    flix::ServerHost server;
    std::string error;
    if (config.role == flix::ServerConfig::Role::Shard && config.leaseJournalPath.empty() &&
        !config.copyPath.empty()) {
        config.leaseJournalPath = config.copyPath + ".leases";
    }
    if (promote && !promoteCopy(config)) return 1;
    if (unlink && !unlinkServer(config)) return 1;
    if (!server.start(config, pinned, error)) {
        std::fprintf(stderr, "could not start: %s\n", error.c_str());
        return 1;
    }

    // A write to a closed socket must not take the process down; the transport
    // reports the failure and drops that one connection instead.
    std::signal(SIGPIPE, SIG_IGN);

    g_server = &server;
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    reportStart(server, config);
    server.run();
    return reportExit(server.exitCode());
#endif
}
