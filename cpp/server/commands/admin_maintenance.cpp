// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/commands/admin_command.h"
#include "shared/ecs/components/drop.h"
#include "shared/ecs/components/effect.h"
#include "shared/ecs/components/petal.h"
#include "shared/ecs/components/projectile.h"
#include "server/systems/npcs.h"

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/auto_update.h"

namespace flix {
using namespace command;

// Repair an NPC.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::fixNpc() {
    if (lacks(AdminPower::SpawnMobs)) return;
    if (!rest.empty()) {
        out("Usage: /admin fixnpc");
        return;
    }
    const auto removed = server.npcs_->reset(server.world_, *server.terrain_, server.worldMaps_,
                                             content(), server.clockMillis_);
    out("NPCs reset: removed " + std::to_string(removed) +
        "; respawned all configured map NPCs. Admin-spawned extras removed.");
    audit("reset and respawned map NPCs");
}

// Schedule a server restart.
// Time O(n^3 + T), space O(bytes + strings * maps + S) (amortized).
void GameServer::AdminCommand::restart() {
    const std::string arg = lowerCase(rest);
    double duration = 0;
    if (!arg.empty() && arg != "status" && arg != "cancel" && arg != "abort" &&
        !parseDurationMillis(arg, duration)) {
        if (lacks(AdminPower::SpawnMobs)) return;
        // Get the normalized.
        // Callback time O(bytes + items), space O(bytes).
        const auto normalized = [](std::string name) {
            name = lowerCase(name);
            std::replace(name.begin(), name.end(), '-', '_');
            return name;
        };
        std::vector<std::string> available;
        for (const auto& map : server.worldMaps_.maps()) {
            const std::string name = normalized(map.biome());
            if (std::find(available.begin(), available.end(), name) == available.end())
                available.push_back(name);
        }
        std::string names;
        for (const auto& name : available)
            names += (names.empty() ? "" : ", ") + name;
        if (arg == "list") {
            out("Biomes: " + names);
            return;
        }
        std::string targets = arg;
        std::replace(targets.begin(), targets.end(), ',', ' ');
        const auto requested = splitWords(targets);
        if (requested.empty()) {
            out("Usage: restart <biome> [biome ...]. Biomes: " + names);
            return;
        }
        std::vector<Realm> realms;
        // Resolve the entire request before removing anything: one typo
        // must not restart the valid biomes preceding it.
        for (const auto& word : requested) {
            const std::string name = normalized(word);
            bool found = false;
            for (const auto& map : server.worldMaps_.maps()) {
                if (normalized(map.biome()) != name && normalized(map.id()) != name) continue;
                found = true;
                if (std::find(realms.begin(), realms.end(), map.realm()) == realms.end())
                    realms.push_back(map.realm());
            }
            if (!found) {
                out("Unknown biome: " + word + ". Biomes: " + names);
                return;
            }
        }
        std::array<bool, kMaxRealms> selectedRealms{};
        for (const Realm realm : realms)
            selectedRealms[static_cast<std::size_t>(realm)] = true;
        std::vector<Entity> removed;
        Query<Transform> entities{server.world_};
        // Collect matching entities.
        // Callback time O(1), space O(1) (amortized).
        entities.each([&](Entity e, Transform& transform) {
            const auto realm = static_cast<std::size_t>(transform.realm);
            if (realm >= selectedRealms.size() || !selectedRealms[realm] ||
                server.world_.has<PlayerTag>(e) || server.world_.has<Pet>(e))
                return;
            bool clear = server.world_.has<MobTag>(e) || server.world_.has<NpcTag>(e) ||
                         server.world_.has<DropTag>(e) || server.world_.has<ProjectileTag>(e) ||
                         server.world_.has<GroundEffect>(e);
            if (const auto* petal = server.world_.tryGet<PetalInstance>(e)) {
                clear = clear || ((server.world_.has<MobTag>(petal->owner) ||
                                   server.world_.has<NpcTag>(petal->owner)) &&
                                  !server.world_.has<Pet>(petal->owner));
            }
            if (clear) removed.push_back(e);
        });
        // No death records: resets never award XP, drops or kill credit.
        for (const Entity e : removed)
            server.world_.destroy(e);
        server.npcs_->placeMissing(server.world_, *server.terrain_, content(), server.clockMillis_);
        out("Restarted biome(s): " + targets + " (" + std::to_string(removed.size()) +
            " world entities cleared; players, inventories and boss cooldowns preserved).");
        audit("restarted biome(s): " + targets);
        return;
    }
    if (arg.empty()) {
        out(server.scheduleRestart(60000.0, "admin")
                ? "Restart scheduled in 60 seconds. Use \"restart cancel\" to abort."
                : "Cannot schedule: a restart is already firing.");
        return;
    }
    if (arg == "status") {
        double remaining = 0;
        std::string reason;
        if (!server.scheduledRestartInfo(remaining, reason)) {
            out("No restart scheduled.");
            return;
        }
        const long minutes = static_cast<long>(remaining / 60000.0);
        const long seconds = static_cast<long>(std::fmod(remaining, 60000.0) / 1000.0);
        out("Restart scheduled in " + std::to_string(minutes) + "m " + std::to_string(seconds) +
            "s (reason: " + reason + ").");
        return;
    }
    if (arg == "cancel" || arg == "abort") {
        out(server.cancelScheduledRestart() ? "Pending restart cancelled."
                                            : "No pending restart to cancel.");
        return;
    }
    double millis = 0;
    if (!parseDurationMillis(arg, millis)) {
        out("Usage: restart [<seconds>|<N>(s|m|h)|cancel|status]");
        return;
    }
    if (!server.scheduleRestart(millis, "admin")) {
        out("Cannot schedule: a restart is already firing.");
        return;
    }
    out("Restart scheduled in " + std::to_string(std::lround(millis / 1000.0)) +
        "s. Use \"restart cancel\" to abort.");
}

// Back up the database.
// Time O(items * bytes + T), space O(bytes + S).
void GameServer::AdminCommand::backupDb() {
    const std::string arg = lowerCase(rest);
    if (arg == "list") {
        const std::vector<Database::BackupInfo> backups = server.database_.listBackups();
        if (backups.empty()) {
            out("No database backups yet. Run \"backup_db\" to create one.");
            return;
        }
        out("Database backups (" + std::to_string(backups.size()) + ", newest first):");
        for (const Database::BackupInfo& backup : backups) {
            out("  " + backup.file + " \xE2\x80\x94 " + kilobytes(backup.bytes) + " KB \xE2\x80\x94 " +
                localeTimestamp(backup.modifiedMillis));
        }
        out("To restore: copy a backup over inventory.json (in dist/) and restart the "
            "server.");
        // The directory is shared with whatever wrote snapshots there
        // before this server, so what pruning will and will not touch is
        // said where an operator reads the list (see Database::backup).
        out("Only this server's own snapshots (*" + std::string(Database::kSnapshotSuffix) +
            ") are pruned, to the newest " + std::to_string(Database::kMaxDatabaseBackups) +
            "; any other file listed here is never deleted.");
        return;
    }
    if (!arg.empty()) {
        out("Usage: backup_db [list]");
        return;
    }
    Database::BackupInfo backup;
    std::string error;
    if (!server.database_.backup("manual-" + session.username, backup, error)) {
        out("Database backup FAILED: " + error);
        return;
    }
    out("Database backed up to " + backup.file + " (" + kilobytes(backup.bytes) + " KB)");
}

// Start a server update.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::update() {
    // Every form of it, status included: the tier is "does not touch the
    // update", not "may watch one".
    if (lacks(AdminPower::UpdateServer)) return;
    const std::string arg = lowerCase(rest);
    if (arg == "status") {
        out(autoupdate::inProgress() ? "Update in progress. " + autoupdate::lastStatus()
                                     : autoupdate::lastStatus());
        double remaining = 0;
        std::string reason;
        if (server.scheduledRestartInfo(remaining, reason) && reason == "update") {
            out("Post-update restart in " +
                std::to_string(static_cast<long>(std::ceil(remaining / 1000.0))) + "s.");
        }
        return;
    }
    if (arg == "cancel" || arg == "abort") {
        if (autoupdate::inProgress()) {
            out("Update is mid-install and cannot be cancelled (it only takes a few "
                "seconds).");
            return;
        }
        double remaining = 0;
        std::string reason;
        if (server.scheduledRestartInfo(remaining, reason) && reason == "update" &&
            server.cancelScheduledRestart()) {
            out("Post-update restart cancelled. The new build is already on disk and will "
                "load on the next restart.");
        } else {
            out("No pending post-update restart to cancel.");
        }
        return;
    }
    if (arg == "help" || arg == "?") {
        out("Usage: update [now|<N>(s|m|h)|status|cancel]");
        out("  Backs up the database FIRST (aborts if that fails), downloads the latest");
        out("  build (dist/) from the GitHub repo, installs it over the running server");
        out("  (inventory.json is never touched), then restarts. Default restart delay");
        out("  is 60s so players get warned.");
        return;
    }

    double delayMillis = 60000.0;
    if (arg == "now") {
        delayMillis = 0;
    } else if (!arg.empty() && !parseDurationMillis(arg, delayMillis)) {
        out("Usage: update [now|<N>(s|m|h)|status|cancel]");
        return;
    }
    if (!autoupdate::supported()) {
        out(autoupdate::lastStatus());
        return;
    }
    if (autoupdate::inProgress()) {
        out("An update is already in progress. Use \"update status\" to check on it.");
        return;
    }

    // Step one is the server's own, not the installer's: the backup has to
    // succeed before a single file is touched, and a failure here aborts
    // with the running build untouched.
    out("[UPDATE] Step 1/4: backing up database (required before updating)...");
    Database::BackupInfo backup;
    std::string error;
    if (!server.database_.backup("pre-update", backup, error)) {
        out("[UPDATE] FAILED: Database backup FAILED - update aborted, nothing was "
            "changed. (" +
            error + ")");
        return;
    }
    out("[UPDATE] Database backed up to " + backup.file + " (" + kilobytes(backup.bytes) + " KB)");

    server.updateRestartDelayMillis_ = delayMillis;
    // The progress lines follow the SOCKET, not the session: the answer is
    // for whoever is still on the other end of it when each step lands.
    server.updateRequester_ = session.connection;
    if (!autoupdate::start(autoupdate::defaultUrl())) {
        out("An update is already in progress. Use \"update status\" to check on it.");
    } else if (server.gateway_) {
        // Linked servers are on boxes of their own, and one left on the
        // old build could not join again.
        server.gwUpdateServers(delayMillis);
    }
}

// Change the maze.
// Time O(T), space O(S) (including out() and adminChangeMaze()).
void GameServer::AdminCommand::changeMaze() {
    out(server.adminChangeMaze(rest));
}

// Handle the sacrifice command.
// Time O(T), space O(S) (including lacks() and out()).
void GameServer::AdminCommand::sacrifice() {
    // An Apex petal on the ground is an Apex petal in whichever bag walks
    // over it first, the caller's included: a gift, and gated as one.
    if (lacks(AdminPower::GivePetals)) return;
    out(server.adminPlaceSacrifice());
}

// Handle the sacrifice here command.
// Time O(T), space O(S) (including laySacrificeHere() and out()).
void GameServer::AdminCommand::sacrificeHere() {
    // Every tier's, unlike `sacrifice`: it has to be caught.
    out(server.laySacrificeHere(session));
}

} // namespace flix
