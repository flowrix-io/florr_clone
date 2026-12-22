// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"
#include "server/text.h"
#include "shared/ecs/components/effect.h"
#include "shared/ecs/components/petal.h"
#include "shared/ecs/components/projectile.h"
#include "shared/game/admin_arena.h"
#include "shared/game/config.h"
#include "shared/game/hosted_teams.h"
#include "shared/game/tiled_map.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <sstream>

namespace flix {
namespace {
// Check the bounded integer.
// Time O(1), space O(1).
bool boundedInt(const std::string& text, int& value, int lo, int hi) {
    const auto r = std::from_chars(text.data(), text.data() + text.size(), value);
    return r.ec == std::errc{} && r.ptr == text.data() + text.size() && value >= lo && value <= hi;
}

// Check the fits arena.
// Time O(1), space O(1).
bool fitsArena(const MapData& map) {
    return map.width() >= kAdminArenaMinSize && map.width() <= kAdminArenaMaxSize &&
           map.height() >= kAdminArenaMinSize && map.height() <= kAdminArenaMaxSize;
}

// Reset the layout.
// Time O(rows), space O(rows).
void resetLayout(AdminArenaLayout& layout, int cols, int rows) {
    layout.base.clear();
    layout.cols = cols;
    layout.rows = rows;
    layout.edits.assign(std::size_t(cols) * rows, std::uint8_t(AdminArenaEdit::Keep));
}

// Use the base map.
// Time O(bytes + rows), space O(bytes + rows).
void useBaseMap(AdminArenaLayout& layout, const MapData& map) {
    resetLayout(layout, map.width(), map.height());
    layout.base = map.id();
    const int theme = adminArenaTheme(map.biome());
    if (theme >= 0) layout.floor = static_cast<std::uint8_t>(theme);
}

// Get the default layout.
// Time O(maps + T), space O(S) (including useBaseMap() and resetLayout()).
AdminArenaLayout defaultLayout(const WorldMaps& maps) {
    AdminArenaLayout layout;
    // Prefer Hel if it fits. Map packs without a suitable base get a blank arena.
    const MapData* first = nullptr;
    for (const auto& map : maps.maps()) {
        if (!fitsArena(map)) continue;
        if (map.id() == "hel") {
            useBaseMap(layout, map);
            return layout;
        }
        if (!first && !map.prestige()) first = &map;
    }
    if (first)
        useBaseMap(layout, *first);
    else
        resetLayout(layout, 16, 16);
    return layout;
}

} // namespace

// Existing pets, ring petals and projectiles carry copies of their owner's
// Faction. Update those copies when an event changes PvP rules or realms.
// Synchronize the kit PvP.
// Time O(sides), space O(1).
void GameServer::syncKitPvp(Entity player, bool enabled) {
    Query<Faction> sides{world_};
    // Process each side.
    // Callback time O(1), space O(1).
    sides.each([&](Entity e, Faction& side) {
        Entity owner = e;
        for (int hop = 0; hop < 8 && owner != NULL_ENTITY; ++hop) {
            if (owner == player) {
                side.friendlyFireEnabled = enabled;
                return;
            }
            if (const auto* petal = world_.tryGet<PetalInstance>(owner))
                owner = petal->owner;
            else if (const auto* pet = world_.tryGet<Pet>(owner))
                owner = pet->owner;
            else if (const auto* shot = world_.tryGet<Projectile>(owner))
                owner = shot->creditTo != NULL_ENTITY ? shot->creditTo : shot->owner;
            else if (const auto* effect = world_.tryGet<GroundEffect>(owner))
                owner = effect->owner;
            else
                return;
        }
    });
}

// Install the hosted arena.
// Time O(n^2 + T), space O(S).
bool GameServer::installHostedArena(AdminArenaLayout layout, std::string& errorOut) {
    if (!layout.valid()) {
        errorOut = "Invalid arena layout.";
        return false;
    }
    // The boundary is the arena's own; an edit never reaches it.
    for (int y = 0; y < layout.rows; ++y)
        for (int x = 0; x < layout.cols; ++x)
            if (!x || !y || x == layout.cols - 1 || y == layout.rows - 1)
                layout.edits[std::size_t(y) * layout.cols + x] = 0;
    TiledMap map;
    std::string path;
    if (!buildAdminArenaMap(layout, worldMaps_, map, path, errorOut)) return false;
    if (std::find(map.tiles().begin(), map.tiles().end(), std::uint8_t(Tile::Open)) ==
        map.tiles().end()) {
        errorOut = "At least one open tile must remain.";
        return false;
    }
    if (!terrain_->loadTiledMap(map, path, errorOut, kAdminArenaRealm)) return false;
    terrain_->adminArena = std::move(layout);
    return true;
}

// Initialize the hosted arena.
// Time O(n + T), space O(bytes + nodes + S) (amortized).
void GameServer::initHostedArena() {
    const Json& saved = database_.storedTable("adminArena");
    AdminArenaLayout layout;
    // Read the saved arena dimensions.
    // Callback time O(log fields + bytes), space O(bytes).
    const auto size = [&](const char* key) {
        const double value = saved[key].asDouble(0);
        return value >= kAdminArenaMinSize && value <= kAdminArenaMaxSize && std::floor(value) == value
                   ? static_cast<int>(value)
                   : 0;
    };
    layout.cols = size("cols");
    layout.rows = size("rows");
    layout.base = saved["base"].asString();
    const int floor = adminArenaTheme(saved["floor"].asString("hel"));
    const int wall = adminArenaTheme(saved["wall"].asString("garden"));
    layout.floor = static_cast<std::uint8_t>(floor < 0 ? 1 : floor);
    layout.wall = static_cast<std::uint8_t>(wall < 0 ? 0 : wall);
    const std::size_t cells = std::size_t(layout.cols) * std::size_t(layout.rows);
    if (saved["edits"].isString()) {
        adminArenaEditsFromText(saved["edits"].asString(), cells, layout.edits);
    } else if (saved["tiles"].isArray() && saved["tiles"].size() == cells) {
        // A record from before the arena was a Tiled map: a bare wall/open
        // grid. Its walls become wall tiles on a plain floor.
        layout.base.clear();
        for (const auto& tile : saved["tiles"].items())
            layout.edits.push_back(
                std::uint8_t(tile.asInt() == 1 ? AdminArenaEdit::Wall : AdminArenaEdit::Keep));
    }
    std::string error;
    if (!installHostedArena(layout, error)) {
        if (saved.isObject() && saved.size() > 0)
            std::fprintf(stderr, "[admin-arena] saved layout not used (%s); using the default\n",
                         error.c_str());
        AdminArenaLayout fallback = defaultLayout(worldMaps_);
        if (!installHostedArena(fallback, error)) {
            std::fprintf(stderr, "[admin-arena] default layout failed (%s); using a plain floor\n",
                         error.c_str());
            resetLayout(fallback, 16, 16);
            installHostedArena(fallback, error);
        }
    }
    hostedArenaPvp_ = saved["pvp"].asBool(false);
    hostedArenaTeams_ = saved["teams"].isObject() ? saved["teams"] : Json::object();
    hostedArenaKit_ = saved["kit"];
    hostedArenaRules_ = saved["rules"].isObject() ? saved["rules"] : Json::object();
    rebuildHostedRules();
}

// Save the hosted arena.
// Time O(log fields + bytes + items), space O(bytes).
void GameServer::saveHostedArena() {
    Json record = Json::object();
    const AdminArenaLayout& layout = terrain_->adminArena;
    record["base"] = layout.base;
    record["cols"] = layout.cols;
    record["rows"] = layout.rows;
    record["floor"] = kAdminArenaThemes[layout.floor].name;
    record["wall"] = kAdminArenaThemes[layout.wall].name;
    record["edits"] = adminArenaEditsToText(layout.edits);
    record["pvp"] = hostedArenaPvp_;
    record["teams"] = hostedArenaTeams_;
    record["kit"] = hostedArenaKit_;
    record["rules"] = hostedArenaRules_;
    database_.rawTable("adminArena") = std::move(record);
    database_.markDirty();
}

// Refresh the hosted arena.
// Time O(entities + sessions + T), space O(S).
void GameServer::refreshHostedArena(bool reset) {
    sizeBroadphases();
    if (reset) {
        std::vector<Entity> remove;
        Query<Transform> entities{world_};
        // Read the edit at this position in the arena layout.
        // Callback time O(1), space O(1) (amortized).
        entities.each([&](Entity e, Transform& at) {
            if (at.realm != kAdminArenaRealm || world_.has<PlayerTag>(e) || world_.has<Pet>(e) ||
                world_.has<PetalInstance>(e))
                return;
            remove.push_back(e);
        });
        for (Entity e : remove)
            destroyBody(e);
    }
    for (auto& entry : sessions_) {
        Session& player = entry.second;
        if (!player.playing() || player.realm != kAdminArenaRealm) continue;
        for (Entity e : bodiesOf(player)) {
            if (auto* at = world_.tryGet<Transform>(e)) {
                const auto* body = world_.tryGet<Body>(e);
                teleportEntity(e,
                               terrain_->resolveCircle(at->position,
                                                       body ? body->radius : kPlayerBaseRadius,
                                                       kAdminArenaRealm),
                               false);
            }
            syncKitPvp(e, hostedArenaPvp_);
        }
        applyHostedTeam(player);
        sendRealmChange(player, world_.get<Transform>(player.entity).position, true);
    }
    saveHostedArena();
}

// Transfer the hosted arena.
// Time O(bytes + T), space O(bytes + S).
bool GameServer::transferHostedArena(Session& player, bool entering) {
    if (!player.playing() || !world_.isAlive(player.entity)) return false;
    if (entering && player.realm == kAdminArenaRealm) return false;
    if (!entering && player.realm != kAdminArenaRealm) return false;
    const auto before = world_.get<Transform>(player.entity);
    if (entering) {
        player.adminArenaHasReturn = true;
        player.adminArenaReturnRealm = player.realm;
        player.adminArenaReturnPosition = before.position;
        player.adminArenaReturnChoice = player.spawnChoice;
    }
    persistPlayer(player);
    if (player.arena) endArenaRun(player);
    endControlOf(player, "joined a hosted game", false);
    endSplit(player, clockMillis_, false);
    Realm destination = entering                     ? kAdminArenaRealm
                        : player.adminArenaHasReturn ? player.adminArenaReturnRealm
                                                     : Realm::Overworld;
    Vec2 point = entering                     ? terrain_->spawnPoint(destination)
                 : player.adminArenaHasReturn ? player.adminArenaReturnPosition
                                              : terrain_->spawnPoint(destination);
    point = terrain_->findOpenSpawn(rng_, point, entering ? kTileSize : 0.0, destination);
    player.adminArenaAdmitted = entering;
    if (entering)
        applyHostedKit(player);
    else
        endHostedKit(player);
    player.spawnChoice = entering                     ? kAdminArenaSpawnChoice
                         : player.adminArenaHasReturn ? player.adminArenaReturnChoice
                                                      : std::string();
    if (!entering) player.adminArenaHasReturn = false;
    if (destination == Realm::Arena) player.arena = startArenaRun(database_.progress(player.userId));
    // Back into the Custom mode: onto its own record again.
    if (destination == kCustomRealm && !player.userId.empty()) {
        player.arena = takeCustomRun(player);
        player.customRun = true;
    }
    moveEntityToRealm(player.entity, destination, point);
    if (!player.playing()) {
        // Gone to the server that has that ground, which dresses it there.
        if (auto* peer = listener_.find(player.connection)) {
            sendSystem(*peer, entering ? "An admin brought you into a hosted game."
                                       : "The host returned you from the arena.");
        }
        return true;
    }
    const PlayerRecord& account = liveRecord(player);
    auto& progress = world_.get<PlayerProgress>(player.entity);
    progress.totalXp = destination == Realm::Maze ? account.mazeTotalXp : account.totalXp;
    progress.level = levelFromTotalXp(progress.totalXp).level;
    applyAccountToSession(player);
    applyHostedTeam(player);
    syncKitPvp(player.entity, destination == Realm::Arena || destination == kCustomRealm ||
                                  (destination == kAdminArenaRealm && hostedArenaPvp_));
    if (auto* peer = listener_.find(player.connection)) {
        sendProfile(player, *peer);
        sendSystem(*peer, entering ? "An admin brought you into a hosted game."
                                   : "The host returned you from the arena.");
    }
    return true;
}

// Run the hosted arena command.
// Time O(n^2 + T), space O(items + bytes + S) (amortized).
void GameServer::runHostedArenaCommand(Session& admin, net::Connection& connection,
                                       const std::string& args) {
    // Append the next result.
    // Callback time O(bytes + frames), space O(bytes).
    const auto out = [&](const std::string& s) { sendSystem(connection, escapedMarkup(s)); };
    std::istringstream input(args);
    std::vector<std::string> w;
    for (std::string part; input >> part;)
        w.push_back(lowerCase(part));
    if (w.empty() || w[0] == "help" || w[0] == "status") {
        const AdminArenaLayout& layout = terrain_->adminArena;
        out("Admin Arena: " + std::to_string(layout.cols) + "x" + std::to_string(layout.rows) +
            (layout.base.empty() ? std::string(" plain floor") : " " + layout.base + " layout") +
            ", floor " + kAdminArenaThemes[layout.floor].name + ", walls " +
            kAdminArenaThemes[layout.wall].name + (hostedArenaPvp_ ? ", PvP on." : ", PvP off."));
        out("arena bring|return <all|username>; arena map <map-id>; arena empty <width> [height] (tiles, 4-128)");
        out("arena wall|floor <garden|hel|desert|computer|jungle>; arena build <x> <y> <width> <height> <wall|open>; arena pvp <on|off>");
        return;
    }
    if (!admin.admin) {
        out("Only full admins may configure or move players into hosted games.");
        return;
    }
    std::printf("[admin-arena] %s: %s\n", admin.username.c_str(), args.c_str());
    if ((w[0] == "bring" || w[0] == "return") && w.size() == 2) {
        const bool entering = w[0] == "bring";
        int moved = 0;
        if (w[1] == "all") {
            for (auto& entry : sessions_)
                if (transferHostedArena(entry.second, entering)) ++moved;
        } else if (Session* target = sessionForUser(w[1]))
            moved = transferHostedArena(*target, entering) ? 1 : 0;
        out("Moved " + std::to_string(moved) + " players " +
            (entering ? "into the arena." : "back from the arena."));
        return;
    }
    if (w[0] == "map" && w.size() == 2) {
        const MapData* source = nullptr;
        for (const auto& map : worldMaps_.maps())
            if (map.id() == w[1]) source = &map;
        if (!source || !fitsArena(*source)) {
            out("Unknown or oversized map. Use a staged map ID such as hel, garden or desert (max 128 tiles per axis).");
            return;
        }
        AdminArenaLayout layout = terrain_->adminArena;
        useBaseMap(layout, *source);
        std::string error;
        if (!installHostedArena(std::move(layout), error)) {
            out("Could not use " + w[1] + ": " + error);
            return;
        }
        refreshHostedArena(true);
        out("Hosted arena now uses " + w[1] + " layout. No ambient mobs or map NPCs are copied.");
        return;
    }
    if (w[0] == "empty" && (w.size() == 2 || w.size() == 3)) {
        int cols = 0, rows = 0;
        if (!boundedInt(w[1], cols, kAdminArenaMinSize, kAdminArenaMaxSize) ||
            (w.size() == 3 && !boundedInt(w[2], rows, kAdminArenaMinSize, kAdminArenaMaxSize))) {
            out("Size must be 4-128 tiles per axis.");
            return;
        }
        if (w.size() == 2) rows = cols;
        AdminArenaLayout layout = terrain_->adminArena;
        resetLayout(layout, cols, rows);
        std::string error;
        if (!installHostedArena(std::move(layout), error)) {
            out("Could not create the arena: " + error);
            return;
        }
        refreshHostedArena(true);
        out("Created an empty hosted arena with boundary walls.");
        return;
    }
    if ((w[0] == "wall" || w[0] == "floor") && w.size() == 2) {
        const int theme = adminArenaTheme(w[1]);
        if (theme < 0) {
            out("Theme: garden, hel, desert, computer or jungle.");
            return;
        }
        AdminArenaLayout layout = terrain_->adminArena;
        (w[0] == "wall" ? layout.wall : layout.floor) = static_cast<std::uint8_t>(theme);
        std::string error;
        if (!installHostedArena(std::move(layout), error)) {
            out("Could not change the theme: " + error);
            return;
        }
        refreshHostedArena(false);
        out("Hosted arena theme updated.");
        return;
    }
    if (w[0] == "pvp" && w.size() == 2 && (w[1] == "on" || w[1] == "off")) {
        hostedArenaPvp_ = w[1] == "on";
        for (auto& [id, s] : sessions_)
            if (s.playing() && s.realm == kAdminArenaRealm)
                for (Entity e : bodiesOf(s))
                    syncKitPvp(e, hostedArenaPvp_);
        saveHostedArena();
        out("Hosted arena PvP " + w[1] + ".");
        return;
    }
    if (w[0] == "build" && w.size() == 6) {
        int x = 0, y = 0, width = 0, height = 0;
        const int cols = terrain_->tileCols(kAdminArenaRealm),
                  rows = terrain_->tileRows(kAdminArenaRealm);
        if (!boundedInt(w[1], x, 1, cols - 2) || !boundedInt(w[2], y, 1, rows - 2) ||
            !boundedInt(w[3], width, 1, cols - 2) || !boundedInt(w[4], height, 1, rows - 2) ||
            x + width > cols - 1 || y + height > rows - 1 || (w[5] != "wall" && w[5] != "open")) {
            out("Use interior tile coordinates: arena build x y width height wall|open. Boundary walls are protected.");
            return;
        }
        AdminArenaLayout layout = terrain_->adminArena;
        for (int row = y; row < y + height; ++row)
            for (int col = x; col < x + width; ++col)
                layout.edits[std::size_t(row) * cols + col] =
                    std::uint8_t(w[5] == "wall" ? AdminArenaEdit::Wall : AdminArenaEdit::Open);
        std::string error;
        if (!installHostedArena(std::move(layout), error)) {
            out(error);
            return;
        }
        refreshHostedArena(false);
        out("Hosted arena tiles updated.");
        return;
    }
    out("Invalid arena command. Use /admin arena help.");
}
} // namespace flix
