// The Infinite's fullscreen map: opened by clicking the minimap in an endless
// realm, closed with its close button, Escape or a click outside it.
//
// It draws the AREAS round the flower (GeneratedSection, the named
// biome-in-a-zone the minimap caption shows). The outlines are the client's
// own, baked from the realm's seed exactly as the server cuts its spawn bands
// (GeneratedWorld::zoneSections); the server sends only which areas anyone
// has discovered (shared/game/discovery.h, server/discovery.cpp). Under them
// lies the ground itself, a pixel a tile in the colours of the tiles' art
// (groundColour), painted from the generator's cells as the areas are baked.
// A discovered area is washed in its difficulty's colour -- the minimap's
// spawn band palette -- over that ground, and named; every other one is
// greyed out over it.
//
// The Explore switch in the header is the player's: only while it is on does
// their flower discover the areas it walks into (net::SetExploring). A
// discovery of theirs goes off on the map over the area, the first time the
// map shows it, with the forge's burst for a crafted upgrade.
//
// The world has no edge worth showing, so the map is a window that pans by
// dragging and zooms with the wheel and the + and - buttons, never further
// out than kWorldMapMaxZonesAcross zones: that is what bounds the baking.
// Zones are baked nearest first within a few milliseconds a frame, so a map
// opened somewhere new fills in over a few frames rather than stalling one.
//
// Drawn in blocks of kWorldMapTileZones x kWorldMapTileZones zones, one path
// per colour each, in tiles from the block's corner: the floats stay exact
// however far out the block is (the realm runs to 2.7e11 units), a frame is a
// few dozen fills rather than thousands, and the browser keeps each path
// while it is unchanged.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/app.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "client/app_internal.h"
#include "client/interpolation.h"
#include "client/minimap.h"
#include "client/ui/draw.h"
#include "client/ui/menu_style.h"
#include "client/ui/menu_theme.h"
#include "client/ui/menu_widgets.h"
#include "shared/game/checkpoints.h"
#include "shared/game/constants.h"
#include "shared/game/difficulty.h"
#include "shared/game/discovery.h"
#include "shared/game/generated_map.h"
#include "shared/game/worldgen.h"

namespace flix {

using namespace flix::ui;

namespace {

/// Zones a side of one drawing block.
constexpr int kWorldMapTileZones = 8;
/// A zone's side in world units.
constexpr double kZoneWorld = kSectionZoneTiles * kTileSize;
/// The baking budget per frame while the map is open, in milliseconds: it is
/// a modal over a dimmed world, so it may take half a frame.
constexpr double kWorldMapBakeMillis = 8.0;
/// The budget while it is shut, baking ahead round the flower.
constexpr double kWorldMapPrebakeMillis = 1.5;
/// The zoom the map opens at: this many zones across its longer side.
constexpr double kWorldMapOpenZones = 12.0;
/// The nearest it zooms: this many zones across its shorter side.
constexpr double kWorldMapNearestZones = 1.5;
/// Each + or - press, and each notch of the wheel.
constexpr double kWorldMapZoomStep = 1.25;
/// Zones kept baked past this many: those far from the view are let go.
constexpr std::size_t kWorldMapZoneCache = 3000;
/// How often an open map asks again, for what was discovered meanwhile.
constexpr double kWorldMapRefreshMillis = 4000.0;
/// The soonest it asks again after an answer that did not cover the view.
constexpr double kWorldMapRetryMillis = 250.0;

/// The undiscovered areas, hiding the ground; and the discovered ones' wash of
/// their tier's colour, light enough for the ground to read through it.
constexpr std::uint32_t kUndiscoveredFill = 0x7A7D84u;
/// What is not loaded yet: zones not baked, and areas whose zone no answer
/// has covered, so whether they are discovered is not known.
constexpr std::uint32_t kNotLoadedFill = 0x000000u;
constexpr double kUndiscoveredAlpha = 1.0;
constexpr double kDiscoveredAlpha = 0.45;
/// The ground pictures kept past those on the map: a block's is 256 KB.
constexpr std::size_t kWorldMapGroundCache = 64;
/// A discovery's celebration: the forge's burst for a crafted upgrade (five
/// times florr's grains for the tier, mostly rising, at any angle --
/// menu_crafting.cpp's kBurstMultiplier and kBurst), and the area's outline
/// glowing in the tier's colour for a moment after.
constexpr int kDiscoveryBurstMultiplier = 5;
constexpr SlotBurstShape kDiscoveryBurst{200.0, 0.0, kTau};
constexpr double kDiscoveryGlowMillis = 1800.0;
constexpr double kDiscoveryShownMillis = 2500.0;
constexpr std::size_t kMaxDiscoveryCelebrations = 16;
/// The minimap caption's pop when its area is discovered.
constexpr double kCaptionPopMillis = 700.0;
constexpr double kCaptionPopScale = 0.35;

constexpr double kExploreChipW = 132.0;
constexpr double kExploreChipH = 30.0;
constexpr std::uint32_t kExploreOn = kContinue;

constexpr double kWorldMapMargin = 24.0;
constexpr double kWorldMapHeader = 56.0;
constexpr double kWorldMapFooter = 40.0;
constexpr double kWorldMapButton = 34.0;

// Get the zone key.
// Time O(1), space O(1).
std::uint64_t zoneKey(int i, int j) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(i)) << 32) |
           static_cast<std::uint32_t>(j);
}

// Get the floor div integer.
// Time O(1), space O(1).
int floorDivInt(int a, int b) {
    return a / b - ((a % b != 0) && ((a < 0) != (b < 0)) ? 1 : 0);
}

/// Where the map is centred to show `at`: in the copy of the world round the
/// origin, whichever the flower is in, so its zones have 32-bit indices.
/// Time O(1), space O(1).
Vec2 mapPlace(Vec2 at) {
    return at - endlessLapOffset(at);
}

// Get the zone of world.
// Time O(1), space O(1).
int zoneOfWorld(double at) {
    return static_cast<int>(std::clamp(std::floor(at / kZoneWorld), -1e9, 1e9));
}

/// The colour a tile of the ground is drawn in on the map: the main colour of
/// the art the generated realm paints it with (GeneratedWorld::bakeChunk's
/// palette, maps/tiles/*.svg). Floors by biome; walls by what they are made
/// of; a tunnel cut through water is the bridge's planks where the realm
/// lays them and floor elsewhere.
/// Get the ground colour.
/// Time O(1), space O(1).
std::uint32_t groundColour(const GeneratedWorld::Ground& g, int tx, int ty) {
    using namespace worldgen;
    // rainbow_c_0.svg .. rainbow_c_11.svg, turning along the diagonal as
    // bakeChunk lays them.
    static constexpr std::array<std::uint32_t, 12> kRainbow = {
        0xEF8780u, 0xEFBF80u, 0xE8EF80u, 0xB1EF80u, 0x80EF87u, 0x80EFBFu,
        0x80E8EFu, 0x80B1EFu, 0x8780EFu, 0xBF80EFu, 0xEF80E8u, 0xEF80B1u,
    };
    // Look up the floor.
    // Callback time O(1), space O(1).
    const auto floorOf = [&](int biome) -> std::uint32_t {
        switch (biome) {
            case Garden:
                return 0x1EA761u; // grass_c_*.svg
            case Desert:
                return 0xEADBB8u; // desert_c_*.svg
            case Ocean:
                return 0x88B0C9u; // ocean_c_*.svg
            case Computer:
                return 0x161616u; // computer_ground_black.svg
            case AntHell:
            case FireAntHell:
            case Termite:
                return 0x8F5E3Eu; // dirt2_c_*.svg
            case Sewers:
                return 0x3A3A3Au; // grate_c_0.svg, the walkway
            case Infinite:
                return kRainbow[static_cast<std::size_t>(((tx + ty) % 12 + 12) % 12)];
            case Jungle:
                return 0x3AA049u; // grass2_c_*.svg
            default:
                return 0x1EA761u;
        }
    };
    if (g.cell == Wall) {
        if (g.kind == KindChip) return 0x1F2A35u; // microchip.svg
        if (g.kind == KindWater) {
            if (g.biome == Sewers) return 0x666633u;   // sewage_c_0.svg
            if (g.biome == Computer) return 0x00A8D4u; // water_computer.svg
            return 0x3F91CCu;                          // water_c_0.svg
        }
        if (g.biome == Computer) return 0x1FB81Fu; // computer_ground_green.svg
        if (g.biome == Infinite) return 0xF1EDFCu; // prism_c_0.svg
        return 0x4F3422u;                          // dirt_c_0.svg
    }
    if (g.cell == Tunnel && g.kind == KindWater && g.biome != Sewers && g.biome != Computer)
        return 0x6E4B1Au; // bridge_c_*.svg
    return floorOf(g.biome);
}

// Get the tier fill.
// Time O(1), space O(1).
std::uint32_t tierFill(const GeneratedSection& section) {
    const int tier = std::clamp(section.tier, 0, kLadderRarityCount - 1);
    return kMinimapSpawnColors[static_cast<std::size_t>(tier)];
}

/// Whether `at` is inside the section's outline, even-odd: the bridges that
/// join its holes to it are walked out and back and cancel.
/// Check the section holds.
/// Time O(items), space O(1).
bool sectionHolds(const GeneratedSection& section, Vec2 at) {
    if (!section.bounds.contains(at)) return false;
    bool inside = false;
    const std::vector<Vec2>& p = section.polygon;
    for (std::size_t i = 0, j = p.size() - 1; i < p.size(); j = i++) {
        if ((p[i].y > at.y) != (p[j].y > at.y) &&
            at.x < (p[j].x - p[i].x) * (at.y - p[i].y) / (p[j].y - p[i].y) + p[i].x) {
            inside = !inside;
        }
    }
    return inside;
}

/// The section's outline as loops, without the bridges between them: a
/// stroke along a bridge would draw a line across the area. The polygon is
/// its first loop closed on its first point, then each further loop closed
/// on its own first point followed by that first point again (zoneSections).
/// Update each outline loop.
/// Time O(iterations^2), space O(1).
template <typename Fn>
void eachOutlineLoop(const std::vector<Vec2>& polygon, Fn&& loop) {
    if (polygon.empty()) return;
    // Check whether both entries match.
    // Callback time O(1), space O(1).
    const auto same = [](Vec2 a, Vec2 b) { return a.x == b.x && a.y == b.y; };
    const Vec2 first = polygon.front();
    bool firstLoop = true;
    std::size_t i = 0;
    while (i < polygon.size()) {
        const std::size_t start = i;
        std::size_t k = i + 1;
        while (k < polygon.size() && !same(polygon[k], polygon[start]))
            ++k;
        if (k >= polygon.size()) return; // a loop that never closes: nothing to draw
        loop(start, k);                  // [start, k]: k repeats the loop's head
        i = k + 1;
        // After every loop but the first, the bridge back to its head.
        if (!firstLoop && i < polygon.size() && same(polygon[i], first)) ++i;
        firstLoop = false;
    }
}

} // namespace

// Get the minimap rectangle.
// Time O(1), space O(1).
Rect App::minimapRect() const {
    return Rect{window_.width() - kMinimapSize - kMinimapPadding, kMinimapPadding, kMinimapSize,
                kMinimapSize};
}

// Check whether the world map is available.
// Time O(1), space O(1).
bool App::worldMapAvailable() const {
    if (screen_ != Screen::Playing) return false;
    return checkpointsShown();
}

// Lay out the world map.
// Time O(1), space O(1).
App::WorldMapLayout App::worldMapLayout() const {
    WorldMapLayout layout;
    const double w = std::max(320.0, window_.width() - kWorldMapMargin * 2.0);
    const double h = std::max(280.0, window_.height() - kWorldMapMargin * 2.0);
    layout.panel = Rect{window_.width() * 0.5 - w * 0.5, window_.height() * 0.5 - h * 0.5, w, h};
    const double inset = kMenuBorder + 12.0;
    layout.map =
        Rect{layout.panel.x + inset, layout.panel.y + kWorldMapHeader, layout.panel.w - inset * 2.0,
             layout.panel.h - kWorldMapHeader - kWorldMapFooter - kMenuBorder};
    const double bx = layout.map.right() - 10.0 - kWorldMapButton;
    layout.zoomIn = Rect{bx, layout.map.y + 10.0, kWorldMapButton, kWorldMapButton};
    layout.zoomOut = Rect{bx, layout.zoomIn.bottom() + 6.0, kWorldMapButton, kWorldMapButton};
    layout.recentre = Rect{bx, layout.zoomOut.bottom() + 6.0, kWorldMapButton, kWorldMapButton};
    layout.explore =
        Rect{layout.panel.x + inset, layout.panel.y + (kWorldMapHeader - kExploreChipH) * 0.5,
             kExploreChipW, kExploreChipH};
    return layout;
}

namespace {

/// The zoom's bounds for a map inset of `map`: never more than
/// kWorldMapMaxZonesAcross zones across either side, never fewer than
/// kWorldMapNearestZones across the shorter.
/// Get the world map scale bounds.
/// Time O(1), space O(1).
void worldMapScaleBounds(const Rect& map, double& lo, double& hi) {
    lo = std::max(map.w, map.h) / (kWorldMapMaxZonesAcross * kZoneWorld);
    hi = std::max(lo, std::min(map.w, map.h) / (kWorldMapNearestZones * kZoneWorld));
}

/// The scale the map opens at on an inset of `map`.
/// Get the world map open scale.
/// Time O(1), space O(1).
double worldMapOpenScale(const Rect& map) {
    double lo = 0.0, hi = 0.0;
    worldMapScaleBounds(map, lo, hi);
    return std::clamp(std::max(map.w, map.h) / (kWorldMapOpenZones * kZoneWorld), lo, hi);
}

/// The zones the map draws for an inset of `map` centred on `centre` at
/// `scale`: those in view and a zone round them, as drawWorldMap bakes.
/// Update the world map zones in view.
/// Time O(1), space O(1).
void worldMapZonesInView(const Rect& map, Vec2 centre, double scale, int& zx0, int& zy0, int& zx1,
                         int& zy1) {
    const Vec2 middle{map.x + map.w * 0.5, map.y + map.h * 0.5};
    // Convert to world coordinates.
    // Callback time O(1), space O(1).
    const auto toWorld = [&](Vec2 screen) { return centre + (screen - middle) * (1.0 / scale); };
    const Vec2 topLeft = toWorld({map.x, map.y});
    const Vec2 bottomRight = toWorld({map.right(), map.bottom()});
    zx0 = zoneOfWorld(topLeft.x) - 1;
    zy0 = zoneOfWorld(topLeft.y) - 1;
    zx1 = zoneOfWorld(bottomRight.x) + 1;
    zy1 = zoneOfWorld(bottomRight.y) + 1;
}

} // namespace

// Open the world map.
// Time O(1), space O(1).
void App::openWorldMap() {
    worldMapOpen_ = true;
    worldMapDragging_ = false;
    worldMapCentre_ = mapPlace(net_.view().selfDrawnPosition());
    const WorldMapLayout layout = worldMapLayout();
    worldMapScale_ = worldMapOpenScale(layout.map);
    // Asked at once, for whatever was found since the map was last open.
    worldMapAskedAt_ = -1e9;
}

// Update the world map.
// Time O(n), space O(bytes).
bool App::updateWorldMap() {
    if (worldMapHoldsPointer_ && !window_.mouseDown(MouseButton::Left)) worldMapHoldsPointer_ = false;
    if (!worldMapAvailable()) {
        worldMapOpen_ = false;
        worldMapDragging_ = false;
        return false;
    }
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    // --world-map: once, on the way in.
    if (config_.autoWorldMap && !worldMapOpen_ && net_.selfPlaced()) {
        config_.autoWorldMap = false;
        openWorldMap();
        return true;
    }
    if (!worldMapOpen_) {
        // A press on the minimap opens it, unless a panel or the tutorial
        // over the corner has the press.
        if (!window_.mousePressed(MouseButton::Left) || !hit(minimapRect(), mouse)) return false;
        if (menus_.capturesMouse(mouse) || tutorial_.capturesMouse(mouse)) return false;
        openWorldMap();
        return true;
    }

    const WorldMapLayout layout = worldMapLayout();
    // The chat line takes Escape for itself while it is open.
    if (!chatOpen_ && window_.keyPressed(Key::Escape)) {
        worldMapOpen_ = false;
        worldMapDragging_ = false;
        return true;
    }
    double lo = 0.0, hi = 0.0;
    worldMapScaleBounds(layout.map, lo, hi);
    const Vec2 middle{layout.map.x + layout.map.w * 0.5, layout.map.y + layout.map.h * 0.5};
    // Update the zoom about.
    // Callback time O(1), space O(1).
    const auto zoomAbout = [&](double factor, Vec2 screen) {
        // The world point under `screen` stays under it.
        const Vec2 world = worldMapCentre_ + (screen - middle) * (1.0 / worldMapScale_);
        worldMapScale_ = std::clamp(worldMapScale_ * factor, lo, hi);
        worldMapCentre_ = world - (screen - middle) * (1.0 / worldMapScale_);
    };
    // A window resized under the map moves the bounds.
    worldMapScale_ = std::clamp(worldMapScale_, lo, hi);

    if (window_.mousePressed(MouseButton::Left)) {
        if (hit(closeButtonHit(layout.panel, window_), mouse) || !hit(layout.panel, mouse)) {
            worldMapOpen_ = false;
            worldMapDragging_ = false;
            worldMapHoldsPointer_ = true;
            return true;
        }
        if (hit(layout.explore, mouse)) {
            // Saved at once, as a favourite star is: a deliberate choice.
            menus_.settings().exploreInfinite = !menus_.settings().exploreInfinite;
            menus_.settings().save(settingsPath());
        } else if (hit(layout.zoomIn, mouse)) {
            zoomAbout(kWorldMapZoomStep, middle);
        } else if (hit(layout.zoomOut, mouse)) {
            zoomAbout(1.0 / kWorldMapZoomStep, middle);
        } else if (hit(layout.recentre, mouse)) {
            worldMapCentre_ = mapPlace(net_.view().selfDrawnPosition());
        } else if (hit(layout.map, mouse)) {
            worldMapDragging_ = true;
            worldMapDragFrom_ = mouse;
            worldMapDragCentre_ = worldMapCentre_;
        }
    }
    if (worldMapDragging_) {
        if (window_.mouseDown(MouseButton::Left)) {
            worldMapCentre_ =
                worldMapDragCentre_ - (mouse - worldMapDragFrom_) * (1.0 / worldMapScale_);
        } else {
            worldMapDragging_ = false;
        }
    }
    const double wheel = window_.wheelDelta();
    if (wheel != 0.0 && hit(layout.map, mouse))
        zoomAbout(std::pow(kWorldMapZoomStep, std::clamp(wheel, -4.0, 4.0)), mouse);

    // The map goes on past where the world comes round, as the world does. A
    // view dragged whole copies away is brought back to the same place in the
    // first one, long before its zones run out of numbers; not at the join
    // itself, where every zone on screen would be baked again.
    if (!worldMapDragging_ && std::max(std::fabs(worldMapCentre_.x), std::fabs(worldMapCentre_.y)) >
                                  kEndlessPeriod * 2.0) {
        worldMapCentre_ = mapPlace(worldMapCentre_);
    }
    return true;
}

// Prepare the world map cache.
// Time O(T), space O(S) (including bakeWorldMapZones()).
void App::prebakeWorldMap() {
    if (worldMapOpen_ || !worldMapAvailable() || !net_.selfPlaced()) return;
    const WorldMapLayout layout = worldMapLayout();
    int zx0 = 0, zy0 = 0, zx1 = 0, zy1 = 0;
    worldMapZonesInView(layout.map, mapPlace(net_.view().selfDrawnPosition()),
                        worldMapOpenScale(layout.map), zx0, zy0, zx1, zy1);
    bakeWorldMapZones(zx0, zy0, zx1, zy1, kWorldMapPrebakeMillis);
}

// Note the world map answers.
// Time O(items^2), space O(1) (expected).
void App::noteWorldMapAnswers() {
    const DiscoveredAreasState& discovered = net_.discoveredAreas();
    int* noted = worldMapAnsweredRect_;
    if (!discovered.known) {
        // Reset with the realm: nothing is known again.
        if (!worldMapAnswered_.empty()) {
            worldMapAnswered_.clear();
            ++worldMapAnsweredGeneration_;
        }
        noted[0] = 0, noted[1] = 0, noted[2] = -1, noted[3] = -1;
        return;
    }
    if (discovered.x0 == noted[0] && discovered.y0 == noted[1] && discovered.x1 == noted[2] &&
        discovered.y1 == noted[3]) {
        return;
    }
    noted[0] = discovered.x0, noted[1] = discovered.y0, noted[2] = discovered.x1,
    noted[3] = discovered.y1;
    if (discovered.x1 < discovered.x0 || discovered.y1 < discovered.y0) return;
    // Bounded by the query's own cap; the set is let go once it grows large.
    if (worldMapAnswered_.size() > 200000) worldMapAnswered_.clear();
    const int x1 = std::min(discovered.x1, discovered.x0 + kDiscoveryQueryMaxZones - 1);
    const int y1 = std::min(discovered.y1, discovered.y0 + kDiscoveryQueryMaxZones - 1);
    for (int j = discovered.y0; j <= y1; ++j)
        for (int i = discovered.x0; i <= x1; ++i)
            worldMapAnswered_.insert(zoneKey(i, j));
    ++worldMapAnsweredGeneration_;
}

// Cache the zone outlines for the world map.
// Time O(n^2 + T), space O(n^2 + S) (expected, amortized).
void App::bakeWorldMapZones(int zx0, int zy0, int zx1, int zy1, double budgetMillis) {
    const MapData* map = worldMaps_.forRealm(net_.view().realm());
    if (map == nullptr || map->endless() == nullptr) return;
    if (worldMapZonesOf_ != map->id()) {
        worldMapZones_.clear();
        worldMapTiles_.clear();
        worldMapGround_.clear();
        worldMapAnswered_.clear();
        ++worldMapAnsweredGeneration_;
        worldMapAnsweredRect_[0] = 0, worldMapAnsweredRect_[1] = 0;
        worldMapAnsweredRect_[2] = -1, worldMapAnsweredRect_[3] = -1;
        worldMapZonesOf_ = map->id();
    }
    // Check the ground painted.
    // Callback time O(1), space O(1) (expected).
    const auto groundPainted = [&](int i, int j) {
        const int tx = floorDivInt(i, kWorldMapTileZones), ty = floorDivInt(j, kWorldMapTileZones);
        const auto found = worldMapGround_.find(zoneKey(tx, ty));
        if (found == worldMapGround_.end()) return false;
        const int bit =
            (i - tx * kWorldMapTileZones) + (j - ty * kWorldMapTileZones) * kWorldMapTileZones;
        return ((found->second.painted >> bit) & 1u) != 0;
    };
    const int cx = (zx0 + zx1) / 2, cy = (zy0 + zy1) / 2;
    std::vector<std::pair<int, std::pair<int, int>>> missing;
    for (int j = zy0; j <= zy1; ++j) {
        for (int i = zx0; i <= zx1; ++i) {
            if (worldMapZones_.count(zoneKey(i, j)) != 0 && groundPainted(i, j)) continue;
            missing.push_back({(i - cx) * (i - cx) + (j - cy) * (j - cy), {i, j}});
        }
    }
    if (missing.empty()) return;
    std::sort(missing.begin(), missing.end());
    const auto started = std::chrono::steady_clock::now();
    GeneratedWorld& world = *map->endless();
    for (const auto& zone : missing) {
        const int i = zone.second.first, j = zone.second.second;
        // The areas, then the ground under them: the areas read the same
        // generator chunks, so the ground finds them still cached.
        if (worldMapZones_.count(zoneKey(i, j)) == 0)
            worldMapZones_.emplace(zoneKey(i, j), world.zoneSections(i, j));
        if (!groundPainted(i, j)) paintWorldMapGround(i, j);
        const double spent =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
                .count();
        if (spent >= budgetMillis) break;
    }
    // Let go of zones far from the view once too many are kept.
    if (worldMapZones_.size() > kWorldMapZoneCache) {
        const int margin = kWorldMapMaxZonesAcross;
        for (auto it = worldMapZones_.begin(); it != worldMapZones_.end();) {
            const int i = static_cast<int>(static_cast<std::int32_t>(it->first >> 32));
            const int j = static_cast<int>(static_cast<std::int32_t>(it->first & 0xffffffffu));
            if (i < zx0 - margin || i > zx1 + margin || j < zy0 - margin || j > zy1 + margin) {
                it = worldMapZones_.erase(it);
            } else {
                ++it;
            }
        }
        worldMapTiles_.clear();
    }
}

// Render the world map ground.
// Time O(T), space O(S) (including ground()).
void App::paintWorldMapGround(int i, int j) {
    const MapData* map = worldMaps_.forRealm(net_.view().realm());
    if (map == nullptr || map->endless() == nullptr) return;
    constexpr int kZone = kSectionZoneTiles;
    constexpr int kSide = kWorldMapTileZones * kZone;
    const int tx = floorDivInt(i, kWorldMapTileZones), ty = floorDivInt(j, kWorldMapTileZones);
    WorldMapGround& ground = worldMapGround_[zoneKey(tx, ty)];
    if (!ground.picture) {
        ground.picture = std::make_unique<Canvas>(Canvas::createVirtual(kSide, kSide));
        ground.painted = 0;
    }
    thread_local std::vector<GeneratedWorld::Ground> cells;
    thread_local std::vector<std::uint8_t> rgba;
    const int x0 = worldgen::wrapLattice(i, kZone) * kZone, y0 = worldgen::wrapLattice(j, kZone) * kZone;
    map->endless()->ground(x0, y0, kZone, kZone, cells);
    rgba.resize(static_cast<std::size_t>(kZone) * kZone * 4);
    for (int y = 0; y < kZone; ++y) {
        for (int x = 0; x < kZone; ++x) {
            const std::size_t k = static_cast<std::size_t>(y) * kZone + static_cast<std::size_t>(x);
            const std::uint32_t c = groundColour(cells[k], x0 + x, y0 + y);
            rgba[k * 4 + 0] = static_cast<std::uint8_t>((c >> 16) & 0xffu);
            rgba[k * 4 + 1] = static_cast<std::uint8_t>((c >> 8) & 0xffu);
            rgba[k * 4 + 2] = static_cast<std::uint8_t>(c & 0xffu);
            rgba[k * 4 + 3] = 0xffu;
        }
    }
    const int li = i - tx * kWorldMapTileZones, lj = j - ty * kWorldMapTileZones;
    ground.picture->putImageData(rgba, kZone, kZone, li * kZone, lj * kZone);
    ground.painted |= std::uint64_t{1} << (li + lj * kWorldMapTileZones);
}

// Update the celebrate discoveries.
// Time O(n^2 + T), space O(S) (amortized).
void App::celebrateDiscoveries() {
    const std::vector<std::uint64_t> fresh = net_.takeFreshDiscoveries();
    if (fresh.empty()) return;
    const MapData* map = worldMaps_.forRealm(net_.view().realm());
    GeneratedWorld* world = map != nullptr ? map->endless() : nullptr;
    for (const std::uint64_t key : fresh) {
        // The area's tier, for the grains' colour: the one under the flower,
        // nearly always, or else read off its zone.
        int tier = 0;
        if (world != nullptr) {
            const GeneratedSection here = world->sectionAt(net_.view().selfDrawnPosition());
            if (here.key == key) {
                tier = here.tier;
            } else {
                int i = 0, j = 0;
                sectionKeyZone(key, i, j);
                for (const GeneratedSection& section : world->zoneSections(i, j))
                    if (section.key == key) tier = section.tier;
            }
        }
        const Rarity rarity = static_cast<Rarity>(std::clamp(tier, 0, kLadderRarityCount - 1));
        captionFx_.burst({0.0, 0.0}, rarity, kDiscoveryBurstMultiplier * slotBurstGrains(rarity),
                         kDiscoveryBurst);
        captionPopAt_ = renderClockMillis();
        if (worldMapCelebrations_.size() >= kMaxDiscoveryCelebrations)
            worldMapCelebrations_.erase(worldMapCelebrations_.begin());
        DiscoveryCelebration celebration;
        celebration.key = key;
        worldMapCelebrations_.push_back(std::move(celebration));
    }
}

// Render the caption celebration.
// Time O(items), space O(1).
void App::drawCaptionCelebration(Canvas& canvas, Vec2 centre) {
    const double now = renderClockMillis();
    const double dtMs = captionFxClock_ < 0.0 ? 0.0 : std::clamp(now - captionFxClock_, 0.0, 100.0);
    captionFxClock_ = now;
    canvas.save();
    canvas.translate(static_cast<float>(centre.x), static_cast<float>(centre.y));
    captionFx_.drawGrains(canvas, dtMs);
    canvas.restore();
}

// Get the caption pop.
// Time O(1), space O(1).
double App::captionPop() const {
    const double since = renderClockMillis() - captionPopAt_;
    if (since < 0.0 || since >= kCaptionPopMillis) return 1.0;
    return 1.0 + kCaptionPopScale * std::sin(kPi * since / kCaptionPopMillis);
}

// Render the world map.
// Time O(tiles + sections + vertices + T), space O(tiles + S) (including cache misses and drawing).
void App::drawWorldMap(Canvas& canvas) {
    const MapData* endlessMap = worldMaps_.forRealm(net_.view().realm());
    if (endlessMap == nullptr || endlessMap->endless() == nullptr) return;
    const WorldMapLayout layout = worldMapLayout();
    const Rect& panel = layout.panel;
    const Rect& map = layout.map;
    const PanelSkin& skin = kWorldMapSkin;
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    const double scale = worldMapScale_ > 0.0 ? worldMapScale_ : 1e-3;
    const Vec2 middle{map.x + map.w * 0.5, map.y + map.h * 0.5};
    // Convert to screen coordinates.
    // Callback time O(1), space O(1).
    const auto toScreen = [&](Vec2 world) { return middle + (world - worldMapCentre_) * scale; };
    // Convert to world coordinates.
    // Callback time O(1), space O(1).
    const auto toWorld = [&](Vec2 screen) {
        return worldMapCentre_ + (screen - middle) * (1.0 / scale);
    };

    canvas.save();
    // The world behind is dimmed, as every modal card dims it.
    setFill(canvas, kInk, 0.5);
    canvas.fillRect(0, 0, static_cast<float>(canvas.width()), static_cast<float>(canvas.height()));
    panelCard(canvas, panel, skin);
    panelTitle(canvas, panel, "Infinite Map");

    // The zones in view, and a zone round them: an area can stand a block
    // outside its zone's lattice cell.
    int zx0 = 0, zy0 = 0, zx1 = 0, zy1 = 0;
    worldMapZonesInView(map, worldMapCentre_, scale, zx0, zy0, zx1, zy1);

    // Which of them anyone has discovered: asked for with a margin, so a
    // drag does not ask again at every step.
    const DiscoveredAreasState& discovered = net_.discoveredAreas();
    const double now = renderClockMillis();
    const bool covered = discovered.covers(zx0, zy0, zx1, zy1);
    if ((!covered && now - worldMapAskedAt_ >= kWorldMapRetryMillis) ||
        now - worldMapAskedAt_ >= kWorldMapRefreshMillis) {
        worldMapAskedAt_ = now;
        const int spanX = zx1 - zx0 + 1, spanY = zy1 - zy0 + 1;
        const int padX = std::max(0, std::min(spanX / 2, (kDiscoveryQueryMaxZones - spanX) / 2));
        const int padY = std::max(0, std::min(spanY / 2, (kDiscoveryQueryMaxZones - spanY) / 2));
        net_.requestDiscoveredAreas(zx0 - padX, zy0 - padY, zx1 + padX, zy1 + padY);
    }

    bakeWorldMapZones(zx0, zy0, zx1, zy1, kWorldMapBakeMillis);
    noteWorldMapAnswers();

    // The inset: black where nothing is baked yet.
    fillRound(canvas, map, kMenuRadius, kNotLoadedFill);
    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(map.x), static_cast<float>(map.y), static_cast<float>(map.w),
                static_cast<float>(map.h));
    canvas.clip();

    // The blocks in view, each rebuilt when a zone of it was baked or the
    // discovered set grew since it was last built.
    const int tx0 = floorDivInt(zx0, kWorldMapTileZones), tx1 = floorDivInt(zx1, kWorldMapTileZones);
    const int ty0 = floorDivInt(zy0, kWorldMapTileZones), ty1 = floorDivInt(zy1, kWorldMapTileZones);
    if (worldMapTiles_.size() > 512) worldMapTiles_.clear();
    const float pixelsPerTile = static_cast<float>(scale * kTileSize);
    ++worldMapFrame_;

    // The ground first, every block of it: an area reaches a block past its
    // zone, so a block's areas lie over its neighbours' ground too.
    constexpr float kGroundSide = static_cast<float>(kWorldMapTileZones * kSectionZoneTiles);
    for (int ty = ty0; ty <= ty1; ++ty) {
        for (int tx = tx0; tx <= tx1; ++tx) {
            const auto found = worldMapGround_.find(zoneKey(tx, ty));
            if (found == worldMapGround_.end() || !found->second.picture) continue;
            found->second.drawnOn = worldMapFrame_;
            const Vec2 at =
                toScreen({tx * kWorldMapTileZones * kZoneWorld, ty * kWorldMapTileZones * kZoneWorld});
            canvas.save();
            canvas.translate(static_cast<float>(at.x), static_cast<float>(at.y));
            canvas.scale(pixelsPerTile, pixelsPerTile);
            // A tile a pixel: kept square however near the map is zoomed.
            canvas.setImageSmoothingEnabled(false);
            canvas.drawCanvas(*found->second.picture, 0.0f, 0.0f, kGroundSide, kGroundSide);
            canvas.restore();
        }
    }
    // Only so many pictures are kept: the ones off the map go first.
    if (worldMapGround_.size() > kWorldMapGroundCache) {
        for (auto it = worldMapGround_.begin(); it != worldMapGround_.end();)
            it = it->second.drawnOn == worldMapFrame_ ? std::next(it) : worldMapGround_.erase(it);
    }
    std::vector<const WorldMapTile*> drawn;
    for (int ty = ty0; ty <= ty1; ++ty) {
        for (int tx = tx0; tx <= tx1; ++tx) {
            WorldMapTile& tile = worldMapTiles_[zoneKey(tx, ty)];
            int baked = 0;
            for (int j = 0; j < kWorldMapTileZones; ++j)
                for (int i = 0; i < kWorldMapTileZones; ++i)
                    baked += static_cast<int>(worldMapZones_.count(
                        zoneKey(tx * kWorldMapTileZones + i, ty * kWorldMapTileZones + j)));
            const Vec2 origin{tx * kWorldMapTileZones * kZoneWorld,
                              ty * kWorldMapTileZones * kZoneWorld};
            if (tile.zonesBaked != baked || tile.discoveredSeen != discovered.keys.size() ||
                tile.answeredSeen != worldMapAnsweredGeneration_) {
                tile.zonesBaked = baked;
                tile.discoveredSeen = discovered.keys.size();
                tile.answeredSeen = worldMapAnsweredGeneration_;
                tile.fills.clear();
                tile.outlines.clear();
                tile.labels.clear();
                // Get the local.
                // Callback time O(1), space O(1).
                const auto local = [&](Vec2 world) {
                    return Vec2{(world.x - origin.x) / kTileSize, (world.y - origin.y) / kTileSize};
                };
                // Get the path to the requested file.
                // Callback time O(items), space O(1) (amortized).
                const auto pathFor = [&](std::uint32_t colour) -> Path2D& {
                    for (auto& fill : tile.fills)
                        if (fill.first == colour) return fill.second;
                    tile.fills.emplace_back(colour, Path2D{});
                    return tile.fills.back().second;
                };
                for (int j = 0; j < kWorldMapTileZones; ++j) {
                    for (int i = 0; i < kWorldMapTileZones; ++i) {
                        const auto found = worldMapZones_.find(
                            zoneKey(tx * kWorldMapTileZones + i, ty * kWorldMapTileZones + j));
                        if (found == worldMapZones_.end()) continue;
                        // Not yet answered for: an area found already is
                        // shown, the rest are black until the answer comes.
                        const bool answered = worldMapAnswered_.count(found->first) != 0;
                        for (const GeneratedSection& section : found->second) {
                            if (section.polygon.size() < 3) continue;
                            const bool known = discovered.keys.count(section.key) != 0;
                            Path2D& fill = pathFor(known      ? tierFill(section)
                                                   : answered ? kUndiscoveredFill
                                                              : kNotLoadedFill);
                            for (std::size_t k = 0; k < section.polygon.size(); ++k) {
                                const Vec2 p = local(section.polygon[k]);
                                if (k == 0)
                                    fill.moveTo(static_cast<float>(p.x), static_cast<float>(p.y));
                                else
                                    fill.lineTo(static_cast<float>(p.x), static_cast<float>(p.y));
                            }
                            // Process each outline loop.
                            // Callback time O(items), space O(1).
                            eachOutlineLoop(section.polygon, [&](std::size_t from, std::size_t to) {
                                for (std::size_t k = from; k <= to; ++k) {
                                    const Vec2 p = local(section.polygon[k]);
                                    if (k == from)
                                        tile.outlines.moveTo(static_cast<float>(p.x),
                                                             static_cast<float>(p.y));
                                    else
                                        tile.outlines.lineTo(static_cast<float>(p.x),
                                                             static_cast<float>(p.y));
                                }
                            });
                            if (known)
                                tile.labels.push_back({section.label, section.name, section.tier});
                        }
                    }
                }
            }
            const Vec2 at = toScreen(origin);
            canvas.save();
            canvas.translate(static_cast<float>(at.x), static_cast<float>(at.y));
            canvas.scale(pixelsPerTile, pixelsPerTile);
            for (const auto& fill : tile.fills) {
                setFill(canvas, fill.first,
                        fill.first == kUndiscoveredFill || fill.first == kNotLoadedFill
                            ? kUndiscoveredAlpha
                            : kDiscoveredAlpha);
                canvas.fill(fill.second, "evenodd");
            }
            setStroke(canvas, kInk, 0.35);
            canvas.setLineWidth(1.0f / pixelsPerTile);
            canvas.setLineJoin("round");
            canvas.stroke(tile.outlines);
            canvas.restore();
            drawn.push_back(&tile);
        }
    }

    // This flower's discoveries: the forge's burst over the area the first
    // time the map shows it, and its outline glowing in the tier's colour.
    {
        const double fxNow = renderClockMillis();
        const double dtMs =
            worldMapFxClock_ < 0.0 ? 0.0 : std::clamp(fxNow - worldMapFxClock_, 0.0, 100.0);
        worldMapFxClock_ = fxNow;
        // Look up the section.
        // Callback time O(items), space O(1) (expected).
        const auto sectionOf = [&](std::uint64_t key) -> const GeneratedSection* {
            int i = 0, j = 0;
            sectionKeyZone(key, i, j);
            // The copy of the zone nearest the view.
            const int midI = zoneOfWorld(worldMapCentre_.x), midJ = zoneOfWorld(worldMapCentre_.y);
            i = midI + worldgen::wrapLattice(static_cast<std::int64_t>(i) - midI, kSectionZoneTiles);
            j = midJ + worldgen::wrapLattice(static_cast<std::int64_t>(j) - midJ, kSectionZoneTiles);
            const auto found = worldMapZones_.find(zoneKey(i, j));
            if (found == worldMapZones_.end()) return nullptr;
            for (const GeneratedSection& section : found->second)
                if (section.key == key) return &section;
            return nullptr;
        };
        for (DiscoveryCelebration& c : worldMapCelebrations_) {
            const GeneratedSection* section = sectionOf(c.key);
            if (!c.burst) {
                // Not baked yet, or off the map: it waits for the map to show it.
                if (section == nullptr) continue;
                const Vec2 at = toScreen(section->label);
                if (!hit(map, at)) continue;
                const Rarity rarity =
                    static_cast<Rarity>(std::clamp(section->tier, 0, kLadderRarityCount - 1));
                c.burst = true;
                c.burstAt = fxNow;
                c.label = section->label;
                c.fx.burst({0.0, 0.0}, rarity, kDiscoveryBurstMultiplier * slotBurstGrains(rarity),
                           kDiscoveryBurst);
            }
            const double since = fxNow - c.burstAt;
            if (section != nullptr && since < kDiscoveryGlowMillis && section->polygon.size() >= 3) {
                const double glow = 1.0 - since / kDiscoveryGlowMillis;
                const Rarity rarity =
                    static_cast<Rarity>(std::clamp(section->tier, 0, kLadderRarityCount - 1));
                canvas.save();
                canvas.beginPath();
                // Process each outline loop.
                // Callback time O(items), space O(1).
                eachOutlineLoop(section->polygon, [&](std::size_t from, std::size_t to) {
                    for (std::size_t k = from; k <= to; ++k) {
                        const Vec2 p = toScreen(section->polygon[k]);
                        if (k == from)
                            canvas.moveTo(static_cast<float>(p.x), static_cast<float>(p.y));
                        else
                            canvas.lineTo(static_cast<float>(p.x), static_cast<float>(p.y));
                    }
                });
                setStroke(canvas, rarityColor(rarity), glow);
                canvas.setLineWidth(static_cast<float>(2.0 + 3.0 * glow));
                canvas.setLineJoin("round");
                canvas.stroke();
                canvas.restore();
            }
            const Vec2 at = toScreen(c.label);
            canvas.save();
            canvas.translate(static_cast<float>(at.x), static_cast<float>(at.y));
            c.fx.drawGrains(canvas, dtMs);
            canvas.restore();
        }
        worldMapCelebrations_.erase(
            std::remove_if(worldMapCelebrations_.begin(), worldMapCelebrations_.end(),
                           // Choose which world map celebrations to remove.
                           // Callback time O(1), space O(1).
                           [&](const DiscoveryCelebration& c) {
                               return c.burst && fxNow - c.burstAt > kDiscoveryShownMillis;
                           }),
            worldMapCelebrations_.end());
    }

    // The names of the discovered areas, once a zone is wide enough on screen
    // to hold one.
    const double zoneOnScreen = kZoneWorld * scale;
    if (zoneOnScreen >= 70.0) {
        TextStyle name = labelStyle(std::clamp(zoneOnScreen / 12.0, 11.0, 16.0), kPaper);
        name.align = Align::Centre;
        // A name that would run into one already written is left out: the
        // tag under the pointer still says it.
        std::vector<Rect> taken;
        for (const WorldMapTile* tile : drawn) {
            for (const WorldMapTile::Label& label : tile->labels) {
                const Vec2 at = toScreen(label.at);
                if (at.x < map.x - 100.0 || at.x > map.right() + 100.0 || at.y < map.y - 20.0 ||
                    at.y > map.bottom() + 20.0) {
                    continue;
                }
                const std::string shown = ellipsize(label.name, name.size, zoneOnScreen * 0.9);
                const double w = textWidth(canvas, shown, name.size) + 6.0;
                const Rect box{at.x - w * 0.5, at.y - name.size * 0.7, w, name.size * 1.4};
                bool clear = true;
                for (const Rect& other : taken) {
                    if (box.x < other.right() && other.x < box.right() && box.y < other.bottom() &&
                        other.y < box.bottom()) {
                        clear = false;
                        break;
                    }
                }
                if (!clear) continue;
                taken.push_back(box);
                text(canvas, shown, at.x, at.y, name);
            }
        }
    }

    // The markers: the door, the checkpoints, the squad and guild, and the
    // flower itself on top.
    // Draw a dot.
    // Callback time O(1), space O(1).
    const auto dot = [&](Vec2 world, double radius, std::uint32_t fill) {
        const Vec2 at = toScreen(endlessNearest(world, worldMapCentre_));
        if (at.x < map.x - radius || at.x > map.right() + radius || at.y < map.y - radius ||
            at.y > map.bottom() + radius) {
            return;
        }
        setFill(canvas, fill);
        canvas.fillCircle(static_cast<float>(at.x), static_cast<float>(at.y),
                          static_cast<float>(radius));
        setStroke(canvas, kInk);
        canvas.setLineWidth(1.5f);
        canvas.strokeCircle(static_cast<float>(at.x), static_cast<float>(at.y),
                            static_cast<float>(radius));
    };
    dot(endlessMap->endless()->door(), 6.0, 0x00FF00u);
    if (net_.checkpoints().known) {
        for (const CheckpointState::Entry& entry : net_.checkpoints().entries)
            dot(entry.position, 6.0, kCheckpointsSkin.fill);
    }
    const SquadState& squad = net_.squad();
    for (const auto& entry : net_.view().entities()) {
        const RemoteEntity& entity = entry.second;
        if (entity.kind != net::EntityKind::Player || entity.isSelf()) continue;
        if (squad.contains(entry.first))
            dot(entity.position, 5.0, 0xFF69B4u);
        else if (net_.isGuildmate(entry.first))
            dot(entity.position, 5.0, 0xFFA726u);
    }
    dot(net_.view().selfDrawnPosition(), 7.0, kMinimapSelfColor);

    // What is under the pointer, in a tag beside it.
    const bool overButtons =
        hit(layout.zoomIn, mouse) || hit(layout.zoomOut, mouse) || hit(layout.recentre, mouse);
    if (hit(map, mouse) && !overButtons && !worldMapDragging_) {
        const Vec2 world = toWorld(mouse);
        const int zi = zoneOfWorld(world.x), zj = zoneOfWorld(world.y);
        const GeneratedSection* under = nullptr;
        for (int j = zj - 1; j <= zj + 1 && under == nullptr; ++j) {
            for (int i = zi - 1; i <= zi + 1 && under == nullptr; ++i) {
                const auto found = worldMapZones_.find(zoneKey(i, j));
                if (found == worldMapZones_.end()) continue;
                for (const GeneratedSection& section : found->second) {
                    if (sectionHolds(section, world)) {
                        under = &section;
                        break;
                    }
                }
            }
        }
        if (under != nullptr) {
            const bool known = discovered.keys.count(under->key) != 0;
            const std::string label =
                known ? under->name + "  -  Difficulty " +
                            std::to_string(static_cast<int>(under->difficulty)) + " (" +
                            rarityLabel(static_cast<Rarity>(
                                std::clamp(under->tier, 0, kLadderRarityCount - 1))) +
                            ")"
                      : std::string("Undiscovered area");
            TextStyle tagText = labelStyle(13.0, kPaper);
            tagText.align = Align::Left;
            const double tagW = textWidth(canvas, label, tagText.size) + 16.0;
            const double tagH = 24.0;
            double tagX = mouse.x + 14.0, tagY = mouse.y + 14.0;
            if (tagX + tagW > map.right()) tagX = mouse.x - 14.0 - tagW;
            if (tagY + tagH > map.bottom()) tagY = mouse.y - 14.0 - tagH;
            const Rect tag{tagX, tagY, tagW, tagH};
            fillRound(canvas, tag, kMenuRadius, skin.border);
            text(canvas, label, tag.x + 8.0, tag.y + tag.h * 0.5, tagText);
        }
    }
    canvas.restore(); // the inset's clip

    // The zoom and recentre buttons, in the inset's corner.
    ButtonStyle control;
    control.fill = skin.fill;
    control.outlineWidth = 3.0;
    control.textSize = 20.0;
    const bool pressed = window_.mouseDown(MouseButton::Left);
    // Update the map button.
    // Callback time O(bytes + pixels), space O(bytes + pixels).
    const auto mapButton = [&](const Rect& r, const std::string& label, double size) {
        control.textSize = size;
        const bool over = hit(r, mouse);
        button(canvas, r, label, over, over && pressed, control);
    };
    // The Explore switch: green while this flower is discovering for
    // everybody, the frame's shade while it is not.
    {
        const bool exploring = menus_.settings().exploreInfinite;
        ChipStyle style;
        style.fill = exploring ? kExploreOn : skin.border;
        style.textSize = 14.0;
        const bool over = hit(layout.explore, mouse);
        chip(canvas, layout.explore, exploring ? "Exploring: On" : "Exploring: Off", over, style);
        if (over) {
            const std::string tip = exploring
                                        ? "The areas you walk into are discovered for everybody's map"
                                        : "Turn on to discover the areas you walk into";
            TextStyle tipText = labelStyle(13.0, kPaper);
            tipText.align = Align::Left;
            const double tipW = textWidth(canvas, tip, tipText.size) + 16.0;
            const Rect tag{layout.explore.x, layout.explore.bottom() + 6.0, tipW, 24.0};
            fillRound(canvas, tag, kMenuRadius, skin.border);
            text(canvas, tip, tag.x + 8.0, tag.y + tag.h * 0.5, tipText);
        }
    }

    mapButton(layout.zoomIn, "+", 20.0);
    mapButton(layout.zoomOut, "-", 20.0);
    mapButton(layout.recentre, "Me", 12.0);

    // The footer: how much of the world anyone has seen, the legend, and the
    // controls.
    TextStyle footer = labelStyle(13.0, kPaper);
    footer.align = Align::Left;
    const double footerY = map.bottom() + kWorldMapFooter * 0.5;
    double x = map.x;
    const std::string count = discovered.known ? std::to_string(discovered.total) +
                                                     (discovered.total == 1 ? " area" : " areas") +
                                                     " discovered by all players"
                                               : std::string("Loading discovered areas...");
    text(canvas, count, x, footerY, footer);
    x += textWidth(canvas, count, footer.size) + 24.0;
    // Build the swatch.
    // Callback time O(bytes + pixels), space O(bytes + pixels).
    const auto swatch = [&](std::uint32_t colour, const std::string& label) {
        const Rect box{x, footerY - 7.0, 14.0, 14.0};
        fillRound(canvas, box, 3.0, colour);
        strokeRound(canvas, box, 3.0, kInk, 1.0);
        text(canvas, label, box.right() + 6.0, footerY, footer);
        x = box.right() + 6.0 + textWidth(canvas, label, footer.size) + 18.0;
    };
    if (x + 360.0 < map.right()) {
        swatch(kMinimapSpawnColors[0], "Discovered (by difficulty)");
        swatch(kUndiscoveredFill, "Undiscovered");
    }
    TextStyle hint = footer;
    hint.align = Align::Right;
    hint.size = 12.0;
    if (x + 200.0 < map.right())
        text(canvas, "Drag to move, scroll to zoom", map.right(), footerY, hint);

    panelClose(canvas, closeButtonRect(panel), hit(closeButtonHit(panel, window_), mouse));
    canvas.restore();
}

} // namespace flix
