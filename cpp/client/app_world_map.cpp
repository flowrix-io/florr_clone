// The Infinite's fullscreen map: opened by clicking the minimap in an endless
// realm, closed with its close button, Escape or a click outside it.
//
// It draws the AREAS round the flower (GeneratedSection, the named
// biome-in-a-zone the minimap caption shows). The outlines are the client's
// own, baked from the realm's seed exactly as the server cuts its spawn bands
// (GeneratedWorld::zoneSections); the server sends only which areas anyone
// has discovered (shared/game/discovery.h, server/discovery.cpp). A
// discovered area is filled in its difficulty's colour -- the minimap's spawn
// band palette -- and named; every other one is greyed out.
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

namespace flix {

using namespace flix::ui;

namespace {

/// Zones a side of one drawing block.
constexpr int kWorldMapTileZones = 8;
/// A zone's side in world units.
constexpr double kZoneWorld = kSectionZoneTiles * kTileSize;
/// The baking budget per frame, in milliseconds.
constexpr double kWorldMapBakeMillis = 4.0;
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
constexpr double kWorldMapRetryMillis = 1000.0;

/// The inset's ground where no area is baked yet, the undiscovered areas, and
/// the outlines over both.
constexpr std::uint32_t kUndiscoveredFill = 0x7A7D84u;
constexpr double kDiscoveredAlpha = 0.9;

constexpr double kWorldMapMargin = 24.0;
constexpr double kWorldMapHeader = 56.0;
constexpr double kWorldMapFooter = 40.0;
constexpr double kWorldMapButton = 34.0;

std::uint64_t zoneKey(int i, int j) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(i)) << 32) | static_cast<std::uint32_t>(j);
}

int floorDivInt(int a, int b) { return a / b - ((a % b != 0) && ((a < 0) != (b < 0)) ? 1 : 0); }

int zoneOfWorld(double at) {
    return static_cast<int>(std::clamp(std::floor(at / kZoneWorld), -1e9, 1e9));
}

std::uint32_t tierFill(const GeneratedSection& section) {
    const int tier = std::clamp(section.tier, 0, kLadderRarityCount - 1);
    return kMinimapSpawnColors[static_cast<std::size_t>(tier)];
}

/// Whether `at` is inside the section's outline, even-odd: the bridges that
/// join its holes to it are walked out and back and cancel.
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
template <typename Fn>
void eachOutlineLoop(const std::vector<Vec2>& polygon, Fn&& loop) {
    if (polygon.empty()) return;
    const auto same = [](Vec2 a, Vec2 b) { return a.x == b.x && a.y == b.y; };
    const Vec2 first = polygon.front();
    bool firstLoop = true;
    std::size_t i = 0;
    while (i < polygon.size()) {
        const std::size_t start = i;
        std::size_t k = i + 1;
        while (k < polygon.size() && !same(polygon[k], polygon[start])) ++k;
        if (k >= polygon.size()) return;   // a loop that never closes: nothing to draw
        loop(start, k);                    // [start, k]: k repeats the loop's head
        i = k + 1;
        // After every loop but the first, the bridge back to its head.
        if (!firstLoop && i < polygon.size() && same(polygon[i], first)) ++i;
        firstLoop = false;
    }
}

} // namespace

Rect App::minimapRect() const {
    return Rect{window_.width() - kMinimapSize - kMinimapPadding, kMinimapPadding, kMinimapSize, kMinimapSize};
}

bool App::worldMapAvailable() const {
    if (screen_ != Screen::Playing) return false;
    return checkpointsShown();
}

App::WorldMapLayout App::worldMapLayout() const {
    WorldMapLayout layout;
    const double w = std::max(320.0, window_.width() - kWorldMapMargin * 2.0);
    const double h = std::max(280.0, window_.height() - kWorldMapMargin * 2.0);
    layout.panel = Rect{window_.width() * 0.5 - w * 0.5, window_.height() * 0.5 - h * 0.5, w, h};
    const double inset = kMenuBorder + 12.0;
    layout.map = Rect{layout.panel.x + inset, layout.panel.y + kWorldMapHeader, layout.panel.w - inset * 2.0,
                      layout.panel.h - kWorldMapHeader - kWorldMapFooter - kMenuBorder};
    const double bx = layout.map.right() - 10.0 - kWorldMapButton;
    layout.zoomIn = Rect{bx, layout.map.y + 10.0, kWorldMapButton, kWorldMapButton};
    layout.zoomOut = Rect{bx, layout.zoomIn.bottom() + 6.0, kWorldMapButton, kWorldMapButton};
    layout.recentre = Rect{bx, layout.zoomOut.bottom() + 6.0, kWorldMapButton, kWorldMapButton};
    return layout;
}

namespace {

/// The zoom's bounds for a map inset of `map`: never more than
/// kWorldMapMaxZonesAcross zones across either side, never fewer than
/// kWorldMapNearestZones across the shorter.
void worldMapScaleBounds(const Rect& map, double& lo, double& hi) {
    lo = std::max(map.w, map.h) / (kWorldMapMaxZonesAcross * kZoneWorld);
    hi = std::max(lo, std::min(map.w, map.h) / (kWorldMapNearestZones * kZoneWorld));
}

} // namespace

void App::openWorldMap() {
    worldMapOpen_ = true;
    worldMapDragging_ = false;
    worldMapCentre_ = net_.view().selfDrawnPosition();
    const WorldMapLayout layout = worldMapLayout();
    double lo = 0.0, hi = 0.0;
    worldMapScaleBounds(layout.map, lo, hi);
    worldMapScale_ = std::clamp(std::max(layout.map.w, layout.map.h) / (kWorldMapOpenZones * kZoneWorld), lo, hi);
    // Asked at once, for whatever was found since the map was last open.
    worldMapAskedAt_ = -1e9;
}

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
        if (hit(layout.zoomIn, mouse)) {
            zoomAbout(kWorldMapZoomStep, middle);
        } else if (hit(layout.zoomOut, mouse)) {
            zoomAbout(1.0 / kWorldMapZoomStep, middle);
        } else if (hit(layout.recentre, mouse)) {
            worldMapCentre_ = net_.view().selfDrawnPosition();
        } else if (hit(layout.map, mouse)) {
            worldMapDragging_ = true;
            worldMapDragFrom_ = mouse;
            worldMapDragCentre_ = worldMapCentre_;
        }
    }
    if (worldMapDragging_) {
        if (window_.mouseDown(MouseButton::Left)) {
            worldMapCentre_ = worldMapDragCentre_ - (mouse - worldMapDragFrom_) * (1.0 / worldMapScale_);
        } else {
            worldMapDragging_ = false;
        }
    }
    const double wheel = window_.wheelDelta();
    if (wheel != 0.0 && hit(layout.map, mouse)) zoomAbout(std::pow(kWorldMapZoomStep, std::clamp(wheel, -4.0, 4.0)), mouse);

    // Kept on the realm: the view never wanders past the world's edge.
    const double reach = kEndlessReachTiles * kTileSize;
    worldMapCentre_.x = std::clamp(worldMapCentre_.x, -reach, reach);
    worldMapCentre_.y = std::clamp(worldMapCentre_.y, -reach, reach);
    return true;
}

void App::bakeWorldMapZones(int zx0, int zy0, int zx1, int zy1) {
    const MapData* map = worldMaps_.forRealm(net_.view().realm());
    if (map == nullptr || map->endless() == nullptr) return;
    if (worldMapZonesOf_ != map->id()) {
        worldMapZones_.clear();
        worldMapTiles_.clear();
        worldMapZonesOf_ = map->id();
    }
    const int cx = (zx0 + zx1) / 2, cy = (zy0 + zy1) / 2;
    std::vector<std::pair<int, std::pair<int, int>>> missing;
    for (int j = zy0; j <= zy1; ++j) {
        for (int i = zx0; i <= zx1; ++i) {
            if (worldMapZones_.count(zoneKey(i, j)) != 0) continue;
            missing.push_back({(i - cx) * (i - cx) + (j - cy) * (j - cy), {i, j}});
        }
    }
    if (missing.empty()) return;
    std::sort(missing.begin(), missing.end());
    const auto started = std::chrono::steady_clock::now();
    GeneratedWorld& world = *map->endless();
    for (const auto& zone : missing) {
        const int i = zone.second.first, j = zone.second.second;
        worldMapZones_.emplace(zoneKey(i, j), world.zoneSections(i, j));
        const double spent =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        if (spent >= kWorldMapBakeMillis) break;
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
    const auto toScreen = [&](Vec2 world) { return middle + (world - worldMapCentre_) * scale; };
    const auto toWorld = [&](Vec2 screen) { return worldMapCentre_ + (screen - middle) * (1.0 / scale); };

    canvas.save();
    // The world behind is dimmed, as every modal card dims it.
    setFill(canvas, kInk, 0.5);
    canvas.fillRect(0, 0, static_cast<float>(canvas.width()), static_cast<float>(canvas.height()));
    panelCard(canvas, panel, skin);
    panelTitle(canvas, panel, "Infinite Map");

    // The zones in view, and a zone round them: an area can stand a block
    // outside its zone's lattice cell.
    const Vec2 topLeft = toWorld({map.x, map.y});
    const Vec2 bottomRight = toWorld({map.right(), map.bottom()});
    const int zx0 = zoneOfWorld(topLeft.x) - 1, zy0 = zoneOfWorld(topLeft.y) - 1;
    const int zx1 = zoneOfWorld(bottomRight.x) + 1, zy1 = zoneOfWorld(bottomRight.y) + 1;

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

    bakeWorldMapZones(zx0, zy0, zx1, zy1);

    // The inset: the frame's shade where nothing is baked yet.
    fillRound(canvas, map, kMenuRadius, skin.border);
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
    std::vector<const WorldMapTile*> drawn;
    for (int ty = ty0; ty <= ty1; ++ty) {
        for (int tx = tx0; tx <= tx1; ++tx) {
            WorldMapTile& tile = worldMapTiles_[zoneKey(tx, ty)];
            int baked = 0;
            for (int j = 0; j < kWorldMapTileZones; ++j)
                for (int i = 0; i < kWorldMapTileZones; ++i)
                    baked += static_cast<int>(
                        worldMapZones_.count(zoneKey(tx * kWorldMapTileZones + i, ty * kWorldMapTileZones + j)));
            const Vec2 origin{tx * kWorldMapTileZones * kZoneWorld, ty * kWorldMapTileZones * kZoneWorld};
            if (tile.zonesBaked != baked || tile.discoveredSeen != discovered.keys.size()) {
                tile.zonesBaked = baked;
                tile.discoveredSeen = discovered.keys.size();
                tile.fills.clear();
                tile.outlines.clear();
                tile.labels.clear();
                const auto local = [&](Vec2 world) {
                    return Vec2{(world.x - origin.x) / kTileSize, (world.y - origin.y) / kTileSize};
                };
                const auto pathFor = [&](std::uint32_t colour) -> Path2D& {
                    for (auto& fill : tile.fills)
                        if (fill.first == colour) return fill.second;
                    tile.fills.emplace_back(colour, Path2D{});
                    return tile.fills.back().second;
                };
                for (int j = 0; j < kWorldMapTileZones; ++j) {
                    for (int i = 0; i < kWorldMapTileZones; ++i) {
                        const auto found =
                            worldMapZones_.find(zoneKey(tx * kWorldMapTileZones + i, ty * kWorldMapTileZones + j));
                        if (found == worldMapZones_.end()) continue;
                        for (const GeneratedSection& section : found->second) {
                            if (section.polygon.size() < 3) continue;
                            const bool known = discovered.keys.count(section.key) != 0;
                            Path2D& fill = pathFor(known ? tierFill(section) : kUndiscoveredFill);
                            for (std::size_t k = 0; k < section.polygon.size(); ++k) {
                                const Vec2 p = local(section.polygon[k]);
                                if (k == 0) fill.moveTo(static_cast<float>(p.x), static_cast<float>(p.y));
                                else fill.lineTo(static_cast<float>(p.x), static_cast<float>(p.y));
                            }
                            eachOutlineLoop(section.polygon, [&](std::size_t from, std::size_t to) {
                                for (std::size_t k = from; k <= to; ++k) {
                                    const Vec2 p = local(section.polygon[k]);
                                    if (k == from) tile.outlines.moveTo(static_cast<float>(p.x), static_cast<float>(p.y));
                                    else tile.outlines.lineTo(static_cast<float>(p.x), static_cast<float>(p.y));
                                }
                            });
                            if (known) tile.labels.push_back({section.label, section.name, section.tier});
                        }
                    }
                }
            }
            const Vec2 at = toScreen(origin);
            canvas.save();
            canvas.translate(static_cast<float>(at.x), static_cast<float>(at.y));
            canvas.scale(pixelsPerTile, pixelsPerTile);
            for (const auto& fill : tile.fills) {
                setFill(canvas, fill.first, fill.first == kUndiscoveredFill ? 1.0 : kDiscoveredAlpha);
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
    const auto dot = [&](Vec2 world, double radius, std::uint32_t fill) {
        const Vec2 at = toScreen(world);
        if (at.x < map.x - radius || at.x > map.right() + radius || at.y < map.y - radius ||
            at.y > map.bottom() + radius) {
            return;
        }
        setFill(canvas, fill);
        canvas.fillCircle(static_cast<float>(at.x), static_cast<float>(at.y), static_cast<float>(radius));
        setStroke(canvas, kInk);
        canvas.setLineWidth(1.5f);
        canvas.strokeCircle(static_cast<float>(at.x), static_cast<float>(at.y), static_cast<float>(radius));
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
        if (squad.contains(entry.first)) dot(entity.position, 5.0, 0xFF69B4u);
        else if (net_.isGuildmate(entry.first)) dot(entity.position, 5.0, 0xFFA726u);
    }
    dot(net_.view().selfDrawnPosition(), 7.0, 0x0000FFu);

    // What is under the pointer, in a tag beside it.
    const bool overButtons = hit(layout.zoomIn, mouse) || hit(layout.zoomOut, mouse) || hit(layout.recentre, mouse);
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
                known ? under->name + "  -  Difficulty " + std::to_string(static_cast<int>(under->difficulty)) + " (" +
                            rarityLabel(static_cast<Rarity>(std::clamp(under->tier, 0, kLadderRarityCount - 1))) + ")"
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
    canvas.restore();   // the inset's clip

    // The zoom and recentre buttons, in the inset's corner.
    ButtonStyle control;
    control.fill = skin.fill;
    control.outlineWidth = 3.0;
    control.textSize = 20.0;
    const bool pressed = window_.mouseDown(MouseButton::Left);
    const auto mapButton = [&](const Rect& r, const std::string& label, double size) {
        control.textSize = size;
        const bool over = hit(r, mouse);
        button(canvas, r, label, over, over && pressed, control);
    };
    mapButton(layout.zoomIn, "+", 20.0);
    mapButton(layout.zoomOut, "-", 20.0);
    mapButton(layout.recentre, "Me", 12.0);

    // The footer: how much of the world anyone has seen, the legend, and the
    // controls.
    TextStyle footer = labelStyle(13.0, kPaper);
    footer.align = Align::Left;
    const double footerY = map.bottom() + kWorldMapFooter * 0.5;
    double x = map.x;
    const std::string count = discovered.known
                                  ? std::to_string(discovered.total) +
                                        (discovered.total == 1 ? " area" : " areas") + " discovered by all players"
                                  : std::string("Loading discovered areas...");
    text(canvas, count, x, footerY, footer);
    x += textWidth(canvas, count, footer.size) + 24.0;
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
    if (x + 200.0 < map.right()) text(canvas, "Drag to move, scroll to zoom", map.right(), footerY, hint);

    panelClose(canvas, closeButtonRect(panel), hit(closeButtonHit(panel, window_), mouse));
    canvas.restore();
}

} // namespace flix
