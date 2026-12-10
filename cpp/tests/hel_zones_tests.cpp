#include "test.h"
#include "render_rig.h"

#include "client/render/sprites.h"
#include "client/render/world_renderer.h"
#include "client/ui/draw.h"
#include "client/world_view.h"
#include "server/systems/spawning.h"
#include "shared/game/difficulty.h"
#include "shared/game/map_elements.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <queue>

using namespace flix;

namespace {
struct HelGround {
    Terrain terrain;
    WorldMaps maps;
    Realm realm = Realm::Overworld;
    const MapData* map = nullptr;
    bool loaded = false;
    std::vector<const MapElement*> bands;
    HelGround() {
        std::string error;
        loaded = maps.load(testsupport::dataDir(), &terrain, error);
        bool found = false;
        realm = maps.realmOfId("hel", found);
        loaded = loaded && found;
        map = maps.forRealm(realm);
        if (!map) { loaded = false; return; }
        for (const auto& element : map->elements())
            if (element.isSpawnBand()) bands.push_back(&element);
        std::sort(bands.begin(), bands.end(), [](const auto* a, const auto* b) {
            return a->difficulty < b->difficulty;
        });
    }
};
const HelGround& helGround() { static const HelGround ground; return ground; }
Vec2 centreOfCell(int x, int y) { return {(x + .5) * 256, (y + .5) * 256}; }
}

TEST(hel_zones_progress_from_common_to_ultra_and_keep_super_boss_opportunities) {
    const auto& ground = helGround(); CHECK(ground.loaded);
    CHECK_EQ(ground.bands.size(), std::size_t{7});
    if (ground.bands.size() != 7) return;
    CHECK_EQ(ground.map->width(), 64); CHECK_EQ(ground.map->height(), 64);
    for (std::size_t i = 0; i < 7; ++i) {
        const auto& band = *ground.bands[i];
        CHECK_EQ(dominantTierForDifficulty(band.difficulty), clampRarity(static_cast<int>(i)));
        CHECK_EQ(band.mobDistribution.size(), std::size_t{1});
        if (!band.mobDistribution.empty()) CHECK_EQ(band.mobDistribution.front().name, "hel");
        CHECK(!band.singular);
        CHECK(!isRandomDifficulty(band.difficulty));
        // These are rounded regions, not seven rectangular lanes.
        CHECK(band.polygon.size() > 4);
        CHECK(band.area() < band.bounds.w * band.bounds.h * .95);
        CHECK(band.bounds.w > 10 * 256);
        CHECK(band.bounds.h > 10 * 256);
        if (i < 6) CHECK_NEAR(tierValueForDifficulty(band.difficulty), i, 1e-12);
        if (i > 0) CHECK(band.difficulty > ground.bands[i - 1]->difficulty);
    }
    CHECK_NEAR(ground.bands.back()->difficulty, 100, .001);
    const TierMix upper = tierMixForDifficulty(100);
    CHECK_EQ(upper.lower, Rarity::Ultra); CHECK_EQ(upper.upper, Rarity::Super);
    CHECK(upper.upperChance > 0);
    CHECK(ground.bands.front()->contains(centreOfCell(7, 57)));
    CHECK(ground.bands.back()->contains(centreOfCell(60, 3)));
    for (const auto& art : ground.map->artFiles()) {
        CHECK(art.find("hel_sign_") == std::string::npos);
        CHECK(art.find("hel_progress_arrow") == std::string::npos);
    }
}

TEST(hel_zones_every_open_cell_has_one_band_and_is_reachable_from_common) {
    const auto& ground = helGround(); CHECK(ground.loaded);
    std::array<bool, 4096> open{}, visited{};
    std::array<int, 4096> owners; owners.fill(-1);
    std::array<int, 7> counts{};
    int openCount = 0;
    for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
        const Vec2 p = centreOfCell(x, y);
        if (ground.terrain.blocked(p, ground.realm)) continue;
        open[y * 64 + x] = true; ++openCount;
        int covering = 0;
        for (std::size_t i = 0; i < ground.bands.size(); ++i) if (ground.bands[i]->contains(p)) {
            ++covering; owners[y * 64 + x] = static_cast<int>(i);
            if (i < counts.size()) ++counts[i];
        }
        CHECK_EQ(covering, 1);
    }
    CHECK(openCount >= 3200);
    std::queue<int> todo; todo.push(57 * 64 + 7); visited[todo.front()] = true;
    int reached = 0;
    while (!todo.empty()) {
        const int cell = todo.front(); todo.pop(); ++reached;
        const int x = cell % 64, y = cell / 64;
        for (auto [dx, dy] : {std::pair{1,0}, {-1,0}, {0,1}, {0,-1}}) {
            const int nx = x + dx, ny = y + dy;
            if (nx < 0 || nx >= 64 || ny < 0 || ny >= 64) continue;
            const int next = ny * 64 + nx;
            if (!open[next] || visited[next]) continue;
            if (ground.terrain.segmentBlocked(centreOfCell(x,y), centreOfCell(nx,ny), ground.realm)) continue;
            visited[next] = true; todo.push(next);
        }
    }
    CHECK_EQ(reached, openCount);
    // Only the dirt wall round the map blocks movement: every blocked cell
    // joins the map's edge through blocked cells, so no divider or island
    // stands inside.
    std::array<bool, 4096> rim{};
    for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
        const int cell = y * 64 + x;
        if (open[cell] || (x != 0 && y != 0 && x != 63 && y != 63)) continue;
        rim[cell] = true; todo.push(cell);
    }
    while (!todo.empty()) {
        const int cell = todo.front(); todo.pop();
        for (auto [dx, dy] : {std::pair{1,0}, {-1,0}, {0,1}, {0,-1}}) {
            const int nx = cell % 64 + dx, ny = cell / 64 + dy;
            if (nx < 0 || nx >= 64 || ny < 0 || ny >= 64) continue;
            const int next = ny * 64 + nx;
            if (open[next] || rim[next]) continue;
            rim[next] = true; todo.push(next);
        }
    }
    for (int cell = 0; cell < 4096; ++cell) CHECK(open[cell] || rim[cell]);
    // Each rarity is a connected patch, and crossing a boundary never skips
    // from easy ground straight into a much harder rarity.
    for (int tier = 0; tier < 7; ++tier) {
        CHECK(counts[tier] > 100);
        visited.fill(false);
        const auto first = std::find(owners.begin(), owners.end(), tier);
        if (first == owners.end()) continue;
        todo.push(static_cast<int>(first - owners.begin())); visited[todo.front()] = true;
        reached = 0;
        while (!todo.empty()) {
            const int cell = todo.front(); todo.pop(); ++reached;
            for (auto [dx, dy] : {std::pair{1,0}, {-1,0}, {0,1}, {0,-1}}) {
                const int nx = cell % 64 + dx, ny = cell / 64 + dy;
                if (nx < 0 || nx >= 64 || ny < 0 || ny >= 64) continue;
                const int next = ny * 64 + nx;
                if (!open[next]) continue;
                CHECK(std::abs(owners[next] - tier) <= 1);
                if (owners[next] != tier || visited[next]) continue;
                visited[next] = true; todo.push(next);
            }
        }
        CHECK_EQ(reached, counts[tier]);
    }
}

TEST(hel_zones_all_arrivals_use_the_preserved_hel_door_on_common_ground) {
    const auto& ground = helGround(); CHECK(ground.loaded);
    CHECK_EQ(ground.map->playerSpawns().size(), std::size_t{1});
    CHECK(ground.map->playerSpawn("hel") != nullptr);
    if (ground.bands.empty()) return;
    Rng rng{1701};
    for (int i = 0; i < 200; ++i) {
        Vec2 at;
        CHECK(ground.map->spawnAt("hel", rng, ground.terrain, at));
        CHECK(ground.bands.front()->contains(at));
        CHECK(!ground.terrain.blocked(at, ground.realm));
        at = ground.map->defaultSpawn(rng, ground.terrain);
        CHECK(ground.bands.front()->contains(at));
    }
}

TEST(hel_zones_real_map_renders_without_signs_or_internal_walls) {
    const auto& ground = helGround(); CHECK(ground.loaded);
    std::string error; CHECK(loadContent(testsupport::dataDir(), error));
    CHECK(testsupport::fontsReady());
    SpriteCache sprites; CHECK(sprites.build(content(), testsupport::dataDir()));
    WorldRenderer renderer; renderer.setContent(&content()); renderer.setSprites(&sprites);
    renderer.setWorldMaps(&ground.maps); renderer.setTerrainCache(false);
    WorldView view; view.setRealm(ground.realm);
    Canvas sheet = Canvas::createVirtual(1280, 1280);
    Camera camera; camera.setViewport(1280, 1280); camera.userZoom = 1180.0 / 16384;
    camera.snapTo({8192,8192});
    renderer.draw(sheet, view, camera, centreOfCell(7,57), 0);
    for (const auto& warning : sprites.warnings()) {
        // Other shipped sprites may already warn; Hel adds no new art.
        std::printf("  Hel overview sprite warning: %s\n", warning.c_str());
        CHECK(warning.find("hel_sign_") == std::string::npos);
    }
    if (const char* out = std::getenv("FLIX_HEL_VISUAL_DIR")) {
        sheet.savePPM(std::string(out) + "/hel-zones-overview.ppm");
        // A separate diagnostic makes invisible spawn polygons reviewable.
        // These colours and labels are never painted into the game's map.
        Canvas zones = Canvas::createVirtual(1280, 1280);
        constexpr std::array<std::uint32_t, 7> colours = {
            0x7eef6du, 0xffe65du, 0x4d82e6u, 0x861fdau, 0xde1f1fu, 0x1fdbdau, 0xff2b75u};
        for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
            const Vec2 p = centreOfCell(x,y);
            if (ground.terrain.blocked(p, ground.realm)) continue;
            for (std::size_t i = 0; i < ground.bands.size(); ++i) if (ground.bands[i]->contains(p)) {
                ui::setFill(zones, colours[i]); zones.fillRect(x * 20, y * 20, 20, 20);
            }
        }
        ui::setFill(zones, 0xFFFFFFu); zones.fillCircle(150, 1150, 6);
        zones.savePPM(std::string(out) + "/hel-zones-diagnostic.ppm");
    }
}
