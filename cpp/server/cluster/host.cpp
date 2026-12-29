// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/cluster/host.h"

#include <algorithm>
#include <cstdio>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "server/crypto.h"

namespace flix {

using cluster::Membership;

namespace {

/// How long a server that stopped to become another waits for its ports.
constexpr double kRelinkPatienceMillis = 15000.0;
constexpr double kRelinkRetryMillis = 250.0;

} // namespace

// Start the server host.
// Time O(T), space O(S) (including boot()).
bool ServerHost::start(const ServerConfig& config, bool pinned, std::string& errorOut) {
    base_ = config;
    pinned_ = pinned;
    return boot(errorOut);
}

// Start the test session.
// Time O(bytes + T), space O(bytes + S).
bool ServerHost::boot(std::string& errorOut) {
    ServerConfig config = base_;
    if (!pinned_) {
        config.membershipPath = cluster::membershipPathFor(config.databasePath);
        std::string note;
        config.membership = Membership::load(config.membershipPath, note);
        if (!note.empty()) std::fprintf(stderr, "[cluster] %s\n", note.c_str());
        Membership& m = config.membership;
        if (m.id.empty()) m.id = crypto::secureRandom().hex(8);
        if (m.name.empty()) m.name = "server-" + m.id.substr(0, 4);
        if (m.role == Membership::Role::Gateway) {
            config.role = ServerConfig::Role::Gateway;
            config.clusterSecret = m.key;
            config.expectedShards = 2;
            config.simulates = true;
        } else if (m.role == Membership::Role::Shard) {
            if (m.oldLinkPort) {
                // Linked when servers dialled a port of their own: the gateway
                // takes them on its game port now, which is this server's own
                // in any cluster set up the usual way. `/admin cluster connect`
                // again, on its own, if not.
                std::printf(
                    "[cluster] this server dialled the gateway at %s:%u, a port of its own; servers "
                    "link on the game's port now, so it dials %s:%u\n",
                    m.gatewayHost.c_str(), static_cast<unsigned>(m.gatewayPort), m.gatewayHost.c_str(),
                    static_cast<unsigned>(config.port));
                m.gatewayPort = config.port;
                m.oldLinkPort = false;
                std::string error;
                if (!m.save(config.membershipPath, error))
                    std::fprintf(stderr, "[cluster] %s\n", error.c_str());
            }
            config.role = ServerConfig::Role::Shard;
            config.clusterSecret = m.key;
            config.gatewayHost = m.gatewayHost;
            config.gatewayPort = m.gatewayPort;
            config.gatewaySecure = m.gatewaySecure;
            config.shardName = m.name;
            config.copyPath = cluster::copyPathFor(config.databasePath);
            config.leaseJournalPath = config.databasePath + ".leases";
        }
    }
    const bool simulates = config.simulates && config.role == ServerConfig::Role::Gateway;
    if (simulates) config.maxPollMillis = 1;
#ifdef __EMSCRIPTEN__
    if (config.role != ServerConfig::Role::Shard) {
        config.webhookMask = [] {
            return EM_ASM_INT({ return Module.flixWebhooks ? Module.flixWebhooks.mask : 0; });
        };
        config.publishWebhook = [](const std::string& type, const std::string& data) {
            EM_ASM({
                if (Module.flixWebhooks)
                    Module.flixWebhooks.publish(UTF8ToString($0), UTF8ToString($1));
            }, type.c_str(), data.c_str());
        };
    }
#endif

    auto server = std::make_unique<GameServer>();
    if (!server->start(config, errorOut)) return false;
    gatewayConfig_ = config;
    std::unique_ptr<GameServer> simulation;
    if (simulates && !startSimulation(simulation, errorOut)) return false;
    server_ = std::move(server);
    simulation_ = std::move(simulation);
    if (simulation_) server_->setLocalSimulation(simulation_.get());
#ifdef __EMSCRIPTEN__
    // Only the server that owns the global feed accepts push subscriptions.
    // A cluster role can change without restarting the Node process.
    EM_ASM({
        Module.flixPush = $1 ? null : Module.createWebPush(UTF8ToString($0));
        if (Module.flixWebhooks) Module.flixWebhooks.close();
        Module.flixWebhooks = $1 ? null : Module.createWebhooks(UTF8ToString($0));
    }, config.databasePath.c_str(), config.role == ServerConfig::Role::Shard);
#endif
    // Told to stop while there was nothing running to be told.
    if (stopping_) server_->stop();
    return true;
}

// Start the simulation.
// Time O(bytes + T), space O(bytes + S) (including start()).
bool ServerHost::startSimulation(std::unique_ptr<GameServer>& simulation, std::string& errorOut) {
    const ServerConfig& config = gatewayConfig_;
    {
        ServerConfig own = config;
        own.role = ServerConfig::Role::Shard;
        own.localShard = true;
        // This process's own game port, which takes its servers' links too.
        own.gatewayHost =
            config.bindHost.empty() || config.bindHost == "0.0.0.0" || config.bindHost == "::"
                ? "127.0.0.1"
                : config.bindHost;
        own.gatewayPort = config.port;
        own.gatewaySecure = false;
        own.shardName = config.membership.name.empty() ? "main" : config.membership.name;
        own.membership = Membership{};
        own.membershipPath.clear();
        own.copyPath.clear();
        // No port of its own: its clients come back to the gateway's, the
        // one its proxied hostname reaches, and the gateway hands it their
        // sockets in this process (setLocalSimulation). Nothing it is sent
        // is relayed.
        own.publicHost.clear();
        own.publicPort = 0;
        own.leaseJournalPath =
            config.databasePath.empty() ? std::string() : config.databasePath + ".simulation.leases";
        // Both wait in their sockets; one after the other, so neither for long.
        own.maxPollMillis = 0;
        own.worldSeed = config.worldSeed ^ 0x5171;
        simulation = std::make_unique<GameServer>();
        if (!simulation->start(own, errorOut)) {
            simulation.reset();
            return false;
        }
    }
    return true;
}

// Restart the server host.
// Time O(T), space O(S) (including shutdown() and setLocalSimulation()).
bool ServerHost::restart(std::string& errorOut) {
    if (server_) {
        server_->shutdown();
        if (simulation_) simulation_->shutdown();
        // The database's last save is in its destructor, and the next server
        // reads the file: gone before anything starts.
        server_->setLocalSimulation(nullptr);
        simulation_.reset();
        server_.reset();
    }
    return boot(errorOut);
}

// Advance the server host by one step.
// Time O(bytes + T), space O(S).
bool ServerHost::step() {
    if (!server_) {
        const double now = monotonicMillis();
        if (stopping_) return false;
        if (now < nextRetryMillis_) return true;
        std::string error;
        if (boot(error)) {
            retryUntilMillis_ = -1;
            return true;
        }
        if (now < retryUntilMillis_) {
            nextRetryMillis_ = now + kRelinkRetryMillis;
            return true;
        }
        std::fprintf(stderr, "[cluster] could not start again: %s\n", error.c_str());
        exitCode_ = GameServer::kRestartExit;
        return false;
    }

    if (server_->step()) {
        if (!simulation_ && server_->wantsLocalSimulation() &&
            monotonicMillis() >= nextSimulationMillis_) {
            // A server it would have given biomes to cannot be reached by the
            // players who would be sent there: they are simulated here, in a
            // simulation of this process's own, started for it.
            std::string error;
            std::unique_ptr<GameServer> simulation;
            if (startSimulation(simulation, error)) {
                std::printf(
                    "[cluster] simulating here as well, for the biomes no reachable server has\n");
                server_->setMaxPollMillis(1);
                simulation_ = std::move(simulation);
                server_->setLocalSimulation(simulation_.get());
            } else {
                std::fprintf(stderr, "[cluster] could not start this server's own simulation: %s\n",
                             error.c_str());
                nextSimulationMillis_ = monotonicMillis() + 30000.0;
            }
        }
        if (simulation_ && !simulation_->step()) {
            // Told to stop, or refused: never for good while the gateway is up.
            std::fprintf(stderr, "[cluster] this server's own simulation stopped\n");
            server_->setLocalSimulation(nullptr);
            simulation_.reset();
            exitCode_ = GameServer::kRestartExit;
            server_->stop();
        }
        return true;
    }
    if (!relinking() || stopping_) {
        if (exitCode_ == 0 && !relinking()) exitCode_ = server_->exitCode();
        server_->shutdown();
        if (simulation_) simulation_->shutdown();
        return false;
    }
    std::string error;
    if (!restart(error)) {
        const double now = monotonicMillis();
        retryUntilMillis_ = now + kRelinkPatienceMillis;
        nextRetryMillis_ = now + kRelinkRetryMillis;
    }
    return true;
}

// Run the server host.
// Time O(items + T), space O(S) (including step()).
void ServerHost::run() {
    for (;;) {
        const double passStarted = monotonicMillis();
        if (!step()) return;
        restAfterPass(passStarted);
    }
}

// Stop the server host.
// Time O(1), space O(1).
void ServerHost::stop() {
    // From a signal handler: flags only.
    stopping_ = true;
    if (server_) server_->stop();
}

// Get the time in milliseconds until tick.
// Time O(1), space O(1).
double ServerHost::millisUntilTick() const {
    double wait = server_ ? server_->millisUntilTick() : kRelinkRetryMillis;
    if (simulation_) wait = std::min(wait, simulation_->millisUntilTick());
    return wait;
}

// Process the arrivals.
// Time O(arrivals + T), space O(S) (including connection setup).
void ServerHost::serviceArrivals() {
    if (server_) server_->serviceArrivals();
    if (simulation_) simulation_->serviceArrivals();
}

// Process the network.
// Time O(connections + bytes + T), space O(buffers + S) (including callbacks).
void ServerHost::serviceNetwork(int timeoutMillis) {
    if (server_) server_->serviceNetwork(timeoutMillis);
    if (simulation_) simulation_->serviceNetwork(timeoutMillis);
}

// Advance the server host by one tick.
// Time O(T), space O(S) (including tick() and serviceNetwork()).
void ServerHost::tick(double nowMillis) {
    if (simulation_) simulation_->tick(nowMillis);
    if (simulation_) simulation_->serviceNetwork(0);
    if (server_) server_->tick(nowMillis);
}

} // namespace flix
