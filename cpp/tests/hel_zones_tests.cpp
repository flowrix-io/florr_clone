// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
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
#include <vector>

using namespace flix;

namespace {
struct HelGround {
    Terrain terrain;
    WorldMaps maps;
    Realm realm = Realm::Overworld;
    const MapData* map = nullptr;
    bool loaded = false;
    std::vector<const MapElement*> bands;
    // Initialize the Hel ground.
    // Time O(elements + bands log bands + T), space O(log bands + S) (amortized).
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
        // Compare bands by difficulty.
        // Callback time O(1), space O(1).
        std::sort(bands.begin(), bands.end(), [](const auto* a, const auto* b) {
            return a->difficulty < b->difficulty;
        });
    }
};
// Get the Hel ground.
// Time O(T), space O(S) (including HelGround()).
const HelGround& helGround() { static const HelGround ground; return ground; }
// Find the center of the cell.
// Time O(1), space O(1).
Vec2 centreOfCell(int x, int y) { return {(x + .5) * 256, (y + .5) * 256}; }
}

namespace {
/// The ring map's size, in tiles, and the tier a band stands for.
/// Get the Hel size.
/// Time O(T), space O(S) (including helGround()).
int helSize() { return helGround().map != nullptr ? helGround().map->width() : 0; }
// Get the band tier.
// Time O(1), space O(1).
int bandTier(const MapElement& band) { return rarityIndex(dominantTierForDifficulty(band.difficulty)); }
}

// Check that Hel zones progress from common to ultra and keep super boss opportunities.
// Time O(bands + files * bytes + T), space O(S).
TEST(hel_zones_progress_from_common_to_ultra_and_keep_super_boss_opportunities) {
    // Hel is seven rings round an ultra pit: common outermost, each ring a
    // tier harder, every ring cut into wedge-shaped bands.
    const auto& ground = helGround(); CHECK(ground.loaded);
    if (ground.bands.empty()) return;
    CHECK_EQ(helSize(), 214); CHECK_EQ(ground.map->height(), 214);
    std::array<int, 7> perTier{};
    for (const MapElement* band : ground.bands) {
        const int tier = bandTier(*band);
        CHECK(tier >= 0 && tier < 7);
        if (tier >= 0 && tier < 7) ++perTier[static_cast<std::size_t>(tier)];
        CHECK_EQ(band->mobDistribution.size(), std::size_t{1});
        if (!band->mobDistribution.empty()) CHECK_EQ(band->mobDistribution.front().name, "hel");
        CHECK(!band->singular);
        CHECK(!isRandomDifficulty(band->difficulty));
        CHECK(band->polygon.size() > 4);
    }
    for (int tier = 0; tier < 6; ++tier) CHECK_EQ(perTier[static_cast<std::size_t>(tier)], 12);
    CHECK_EQ(perTier[6], 1);
    CHECK_NEAR(ground.bands.back()->difficulty, 100, .001);
    const TierMix upper = tierMixForDifficulty(100);
    CHECK_EQ(upper.lower, Rarity::Ultra); CHECK_EQ(upper.upper, Rarity::Super);
    CHECK(upper.upperChance > 0);
    // The pit is the middle of the map; the arrival door is on common ground.
    const double middle = helSize() * 256.0 * 0.5;
    CHECK(ground.bands.back()->contains({middle, middle}));
    const auto* door = ground.map->playerSpawn("hel");
    CHECK(door != nullptr);
    if (door != nullptr) CHECK_EQ(bandTier(*ground.bands.front()), 0);
    for (const auto& art : ground.map->artFiles()) {
        CHECK(art.find("hel_sign_") == std::string::npos);
        CHECK(art.find("hel_progress_arrow") == std::string::npos);
    }
}

// Check that Hel zones every open cell has one band and is reachable from common.
// Time O(n^3 + T), space O(iterations + S) (amortized).
TEST(hel_zones_every_open_cell_has_one_band_and_is_reachable_from_common) {
    const auto& ground = helGround(); CHECK(ground.loaded);
    const int n = helSize();
    if (n <= 0) return;
    std::vector<bool> open(static_cast<std::size_t>(n * n), false), visited(open.size(), false);
    std::vector<int> tierOf(open.size(), -1);
    int openCount = 0;
    for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) {
        const Vec2 p = centreOfCell(x, y);
        if (ground.terrain.blocked(p, ground.realm)) continue;
        const std::size_t cell = static_cast<std::size_t>(y * n + x);
        open[cell] = true; ++openCount;
        int covering = 0;
        for (const MapElement* band : ground.bands) if (band->contains(p)) {
            ++covering; tierOf[cell] = bandTier(*band);
        }
        CHECK_EQ(covering, 1);
    }
    CHECK(openCount > n * n / 3);
    // Every open cell is walkable to from the arrival door, and a step from
    // one cell to the next never skips a tier: rings meet only at their gates.
    Rng rng{1701};
    Vec2 arrival;
    CHECK(ground.map->spawnAt("hel", rng, ground.terrain, arrival));
    const int sx = static_cast<int>(arrival.x / 256.0), sy = static_cast<int>(arrival.y / 256.0);
    std::queue<int> todo;
    if (sx >= 0 && sx < n && sy >= 0 && sy < n && open[static_cast<std::size_t>(sy * n + sx)]) {
        todo.push(sy * n + sx); visited[static_cast<std::size_t>(sy * n + sx)] = true;
    }
    int reached = 0;
    while (!todo.empty()) {
        const int cell = todo.front(); todo.pop(); ++reached;
        const int x = cell % n, y = cell / n;
        for (auto [dx, dy] : {std::pair{1,0}, {-1,0}, {0,1}, {0,-1}}) {
            const int nx = x + dx, ny = y + dy;
            if (nx < 0 || nx >= n || ny < 0 || ny >= n) continue;
            const std::size_t next = static_cast<std::size_t>(ny * n + nx);
            if (!open[next]) continue;
            CHECK(std::abs(tierOf[next] - tierOf[static_cast<std::size_t>(cell)]) <= 1);
            if (visited[next]) continue;
            if (ground.terrain.segmentBlocked(centreOfCell(x,y), centreOfCell(nx,ny), ground.realm)) continue;
            visited[next] = true; todo.push(static_cast<int>(next));
        }
    }
    CHECK_EQ(reached, openCount);
}

// Check that Hel zones all arrivals use the preserved Hel door on common ground.
// Time O(T), space O(S) (including helGround() and playerSpawn()).
TEST(hel_zones_all_arrivals_use_the_preserved_hel_door_on_common_ground) {
    const auto& ground = helGround(); CHECK(ground.loaded);
    CHECK_EQ(ground.map->playerSpawns().size(), std::size_t{1});
    CHECK(ground.map->playerSpawn("hel") != nullptr);
    if (ground.bands.empty()) return;
    Rng rng{1701};
    for (int i = 0; i < 200; ++i) {
        Vec2 at;
        // Common ground: one of the outer ring's bands, whichever it is.
        // Respond to the common event.
        // Callback time O(bands * vertices), space O(1).
        const auto onCommon = [&](Vec2 p) {
            // Check whether the entry matches.
            // Callback time O(vertices), space O(1).
            return std::any_of(ground.bands.begin(), ground.bands.end(), [&](const MapElement* band) {
                return bandTier(*band) == 0 && band->contains(p);
            });
        };
        CHECK(ground.map->spawnAt("hel", rng, ground.terrain, at));
        CHECK(onCommon(at));
        CHECK(!ground.terrain.blocked(at, ground.realm));
        at = ground.map->defaultSpawn(rng, ground.terrain);
        CHECK(onCommon(at));
    }
}

// Check that Hel zones real map renders without signs.
// Time O(n^3 + T), space O(bytes + S).
TEST(hel_zones_real_map_renders_without_signs) {
    const auto& ground = helGround(); CHECK(ground.loaded);
    std::string error; CHECK(loadContent(testsupport::dataDir(), error));
    CHECK(testsupport::fontsReady());
    SpriteCache sprites; CHECK(sprites.build(content(), testsupport::dataDir()));
    WorldRenderer renderer; renderer.setContent(&content()); renderer.setSprites(&sprites);
    renderer.setWorldMaps(&ground.maps); renderer.setTerrainCache(false);
    WorldView view; view.setRealm(ground.realm);
    const int n = helSize();
    const double world = n * 256.0;
    Canvas sheet = Canvas::createVirtual(1280, 1280);
    Camera camera; camera.setViewport(1280, 1280); camera.userZoom = 1180.0 / world;
    camera.snapTo({world * 0.5, world * 0.5});
    renderer.draw(sheet, view, camera, {world * 0.5, world * 0.5}, 0);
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
        const float px = 1280.0f / static_cast<float>(n);
        for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) {
            const Vec2 p = centreOfCell(x,y);
            if (ground.terrain.blocked(p, ground.realm)) continue;
            for (const MapElement* band : ground.bands) if (band->contains(p)) {
                ui::setFill(zones, colours[static_cast<std::size_t>(bandTier(*band))]);
                zones.fillRect(x * px, y * px, px, px);
            }
        }
        ui::setFill(zones, 0xFFFFFFu); zones.fillCircle(150, 1150, 6);
        zones.savePPM(std::string(out) + "/hel-zones-diagnostic.ppm");
    }
}
