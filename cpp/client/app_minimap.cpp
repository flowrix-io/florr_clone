// The top-right corner: the world map, the maze map, and the arena's
// scoreboard where neither of those applies.
//
// One box, three fillings, because the three realms answer "where am I"
// differently. The overworld and the maze each have a map to fit into the
// box (client/minimap.h does the fitting); the arena has no geography worth
// drawing, so the reference puts the live scoreboard in the same corner
// instead.
//
// Both maps bake their static layer. The overworld's is the map's whole
// collision geometry -- thousands of paths, rescanned every frame if it were
// not cached -- and the maze's is the whole maze; what is left per frame is
// the dots. The bake keys are what to watch when either one changes: the
// realm and grid size for the world map, the day for the maze, and the pixel
// density for both, because a bitmap baked for a 1x display and shown on a
// Retina one is the single blocky rectangle on an otherwise crisp screen.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/app.h"

#include <algorithm>
#include <limits>
#include <array>
#include <cmath>
#include <cstdio>
#include <utility>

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
#include "shared/game/generated_map.h"
#include "shared/game/terrain.h"

namespace flix {

using namespace flix::ui;

namespace {

/// Depth-band tints over the maze corridors, common through mythic, in the
/// game's rarity palette at the alpha the browser build uses (maze-render.ts).
constexpr std::array<std::uint32_t, kMazeZoneCount> kMazeZoneTints = {
    0x7EEF6Du, 0xFFE65Du, 0x4D52E3u, 0x861FDEu, 0x1FDBDEu, 0xDE1F65u,
};
constexpr double kMazeZoneTintAlpha = 0.30;

// Format the maze biome label.
// Time O(1), space O(1).
const char* mazeBiomeLabel(MazeBiome biome) {
    switch (biome) {
        case MazeBiome::Garden:
            return "Garden";
        case MazeBiome::Desert:
            return "Desert";
        case MazeBiome::Ocean:
            return "Ocean";
    }
    return "Maze";
}

/// Chunks across an endless realm's minimap window, the flower's own in the
/// middle. Small enough that baking it as the flower crosses into the next
/// chunk is no hitch.
constexpr int kEndlessMinimapChunks = 3;

/// The endless realm's minimap window round `me`, a place in the copy of the
/// world round the origin: its first chunk. False in a realm that is not
/// endless.
/// Check the endless minimap window.
/// Time O(1), space O(1).
bool endlessMinimapWindow(const WorldMaps& maps, Realm realm, Vec2 me, int& cx, int& cy) {
    const MapData* map = maps.forRealm(realm);
    if (map == nullptr || map->endless() == nullptr) return false;
    const double chunkWorld = kEndlessChunkTiles * kTileSize;
    // Find the chunk containing the position.
    // Callback time O(1), space O(1).
    const auto chunkOf = [&](double at) {
        return static_cast<int>(std::clamp(std::floor(at / chunkWorld), -1e9, 1e9));
    };
    cx = chunkOf(me.x) - kEndlessMinimapChunks / 2;
    cy = chunkOf(me.y) - kEndlessMinimapChunks / 2;
    return true;
}

/// Chunks across the part of an endless realm the corner SHOWS: one less than
/// the bake, so a view centred on the flower always lies inside the baked
/// window (the flower is somewhere in the bake's middle chunk).
constexpr double kEndlessMinimapShownChunks = kEndlessMinimapChunks - 1;

/// The box's fit: the whole realm, or -- in an endless realm -- a window that
/// follows the flower, which sits in the middle of the box and the map slides
/// under it continuously rather than jumping a chunk at a time.
/// Find the minimap fit.
/// Time O(1), space O(1).
MinimapFit minimapFitFor(const Terrain& terrain, const WorldMaps& maps, Realm realm, Vec2 me) {
    int cx = 0, cy = 0;
    if (!endlessMinimapWindow(maps, realm, me, cx, cy))
        return minimapFit(terrain.realmExtent(realm), kMinimapSize);
    const double chunkWorld = kEndlessChunkTiles * kTileSize;
    const double shown = kEndlessMinimapShownChunks * chunkWorld;
    MinimapFit fit;
    fit.scale = kMinimapSize / shown;
    const double bakeLeft = cx * chunkWorld, bakeTop = cy * chunkWorld;
    const double slack = (kEndlessMinimapChunks - kEndlessMinimapShownChunks) * chunkWorld;
    const double left = std::clamp(me.x - shown * 0.5, bakeLeft, bakeLeft + slack);
    const double top = std::clamp(me.y - shown * 0.5, bakeTop, bakeTop + slack);
    fit.offsetX = -left * fit.scale;
    fit.offsetY = -top * fit.scale;
    return fit;
}

} // namespace

// Get the minimap static.
// Time O(T), space O(S) (including bakeMinimap()).
const Canvas* App::minimapStatic(bool rarityGlow) {
    // ALT is NOT part of the key. The reference keys its bake cache on it
    // (minimap.ts:216) and so rebakes on every press and every release, and
    // this bake is the whole map's collision geometry -- tens of thousands of
    // points -- so doing the same made each ALT flip a visible hitch. Both
    // variants are baked together below and ALT only chooses between them.
    // uiScale is the first key. See minimapDensity_: the bake is a bitmap and
    // has to be rasterised at the density it will be shown at. The realm and
    // the grid's dimensions are the rest of it -- together they say WHICH MAP
    // this is, which is what the bake draws now that it draws all of one: a
    // teleport to another realm and the wire grid landing after the join both
    // change the picture and neither changes anything else in the key.
    const Realm realm = net_.view().realm();
    const Terrain& terrain = net_.terrain();
    const double density = window_.uiScale();
    const int cols = terrain.tileCols(realm);
    const int rows = terrain.tileRows(realm);
    if (minimapStatic_ && minimapStaticGlow_ && minimapRealm_ == realm && minimapCols_ == cols &&
        minimapRows_ == rows && minimapDensity_ == density) {
        return rarityGlow ? minimapStaticGlow_.get() : minimapStatic_.get();
    }
    bakeMinimap(false, 0, 0, 0, minimapStatic_, minimapStaticGlow_);
    minimapRealm_ = realm;
    minimapCols_ = cols;
    minimapRows_ = rows;
    minimapDensity_ = density;
    return rarityGlow ? minimapStaticGlow_.get() : minimapStatic_.get();
}

// Get the endless minimap chunk.
// Time O(items + T), space O(S) (including bakeMinimap()).
const Canvas* App::endlessMinimapChunk(int cx, int cy, bool rarityGlow, bool mayBake) {
    const Realm realm = net_.view().realm();
    const double density = window_.uiScale();
    if (endlessMinimapRealm_ != realm || endlessMinimapDensity_ != density) {
        endlessMinimap_.clear();
        endlessMinimapRealm_ = realm;
        endlessMinimapDensity_ = density;
    }
    const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) |
                              static_cast<std::uint32_t>(cy);
    auto found = endlessMinimap_.find(key);
    if (found == endlessMinimap_.end()) {
        if (!mayBake || endlessMinimapBakedFrame_ == minimapFrame_) return nullptr;
        endlessMinimapBakedFrame_ = minimapFrame_;
        EndlessMinimapChunk chunk;
        bakeMinimap(true, cx, cy, 1, chunk.plain, chunk.glow);
        found = endlessMinimap_.emplace(key, std::move(chunk)).first;
    }
    return rarityGlow ? found->second.glow.get() : found->second.plain.get();
}

// Cache the minimap background.
// Time O(tiles + vertices + T), space O(pixels + S) (including drawing the terrain).
void App::bakeMinimap(bool endless, int windowX, int windowY, int chunks,
                      std::unique_ptr<Canvas>& plainOut, std::unique_ptr<Canvas>& glowOut) {
    const Realm realm = net_.view().realm();
    const Terrain& terrain = net_.terrain();
    const double density = window_.uiScale();
    const Vec2 extent = terrain.realmExtent(realm);
    // The whole realm into the box; or an endless window at the scale the
    // box shows it (kEndlessMinimapShownChunks across), its own size.
    MinimapFit fit = minimapFit(extent, kMinimapSize);
    double box = kMinimapSize;
    if (endless) {
        const double chunkWorld = kEndlessChunkTiles * kTileSize;
        fit.scale = kMinimapSize / (kEndlessMinimapShownChunks * chunkWorld);
        fit.offsetX = -windowX * chunkWorld * fit.scale;
        fit.offsetY = -windowY * chunkWorld * fit.scale;
        box = chunks * chunkWorld * fit.scale;
    }
    // Convert the value to box.
    // Callback time O(1), space O(1).
    const auto toBox = [&](Vec2 world) { return fit.toBox(world); };

    const int bakeSide = std::max(1, static_cast<int>(std::lround(box * density)));
    // Create a new bake.
    // Callback time O(1), space O(1).
    const auto newBake = [&]() {
        auto bake = std::make_unique<Canvas>(Canvas::createVirtual(bakeSide, bakeSide));
        // Everything below is written in design units, exactly as it was when
        // the bake was always kMinimapSize pixels square. This one line is
        // what buys it the display's real resolution.
        bake->scale(static_cast<float>(density), static_cast<float>(density));
        return bake;
    };

    // The annotations of the map the flower is actually standing on. The arena
    // and the maze have none, which is correct: neither is an authored map, so
    // there are no bands and no pads to draw.
    const MapData* annotations = worldMaps_.forRealm(realm);

    // What lies UNDER the walls: the paper, the letterbox, and -- in the ALT
    // variant -- the spawn bands. Painted once per variant; the walls are
    // then laid over each from the one layer below.
    // Render the ground.
    // Callback time O(n^2 + T), space O(S) (including sectionsNear()).
    const auto paintGround = [&](Canvas& map, bool bands) {
        // The map's own rectangle, in the barely-translucent paper the corner has
        // always been drawn on, and the letterbox bars either side of it in solid
        // black. Beyond the map's edge is void and reads as void: paper out there
        // would show an open room the world draws black and the terrain treats as
        // solid. A square map has no bars; a map that is not square has exactly
        // one pair of them.
        // An endless realm's window is all ground, box to box.
        const double mapLeft = endless ? 0.0 : fit.offsetX;
        const double mapTop = endless ? 0.0 : fit.offsetY;
        const double mapWidth = endless ? box : extent.x * fit.scale;
        const double mapHeight = endless ? box : extent.y * fit.scale;
        setFill(map, kPaper, kOverlayPlateAlpha);
        map.fillRect(static_cast<float>(mapLeft), static_cast<float>(mapTop),
                     static_cast<float>(mapWidth), static_cast<float>(mapHeight));
        setFill(map, 0x000000u);
        if (mapLeft > 0.0) {
            const double right = mapLeft + mapWidth;
            map.fillRect(0, 0, static_cast<float>(mapLeft), static_cast<float>(box));
            map.fillRect(static_cast<float>(right), 0, static_cast<float>(std::max(0.0, box - right)),
                         static_cast<float>(box));
        }
        if (mapTop > 0.0) {
            const double bottom = mapTop + mapHeight;
            map.fillRect(0, 0, static_cast<float>(box), static_cast<float>(mapTop));
            map.fillRect(0, static_cast<float>(bottom), static_cast<float>(box),
                         static_cast<float>(std::max(0.0, box - bottom)));
        }

        // Spawn bands, under the walls, only while ALT is held. Their own palette,
        // not kRarityColors: MINIMAP_SPAWN_COLORS (minimap.ts:11-22) gives eternal a
        // violet and apex a cyan where the item tiers are white and magenta.
        // An endless realm's bands are its sections, which the world knows
        // and the map does not: every one round the window, in its rarity.
        if (bands && endless) {
            const double side = chunks * kEndlessChunkTiles * kTileSize;
            const Vec2 middle{(windowX * kEndlessChunkTiles) * kTileSize + side * 0.5,
                              (windowY * kEndlessChunkTiles) * kTileSize + side * 0.5};
            for (const GeneratedSection& section : annotations->endless()->sectionsNear(middle, side)) {
                const Rarity tier = dominantTierForDifficulty(section.difficulty);
                setFill(map, kMinimapSpawnColors[static_cast<std::size_t>(rarityIndex(tier))], 0.4);
                map.beginPath();
                for (std::size_t i = 0; i < section.polygon.size(); ++i) {
                    const Vec2 point = toBox(section.polygon[i]);
                    if (i == 0)
                        map.moveTo(static_cast<float>(point.x), static_cast<float>(point.y));
                    else
                        map.lineTo(static_cast<float>(point.x), static_cast<float>(point.y));
                }
                map.closePath();
                map.fill();
            }
        }
        if (bands && annotations != nullptr && !endless) {
            for (const MapElement& element : annotations->elements()) {
                // Difficulty BANDS only. A spawn object with no difficulty is a
                // mob region -- a whole area, or a whole map, saying what lives
                // there -- and painting it as a difficulty-zero band washes the
                // entire minimap in the common colour with the real common bands
                // lost in it. The world renderer's rarity glow makes the same
                // distinction.
                if (!element.isSpawnBand()) continue;
                // A SINGULAR band is not ground either. It is drawn over the whole
                // range its one mob may turn up in, so painting it would tint a
                // district in that mob's tier and hide every real band under it --
                // and it would promise a district's worth of ultras where there is
                // exactly one. See MapElement::singular.
                if (element.singular) continue;
                // The whole map is in the box, so a band is only culled when it
                // lies off the MAP -- which an authored one never does.
                const Vec2 topLeft = toBox({element.bounds.x, element.bounds.y});
                const double w = element.bounds.w * fit.scale;
                const double h = element.bounds.h * fit.scale;
                if (topLeft.x + w <= 0 || topLeft.x >= box || topLeft.y + h <= 0 || topLeft.y >= box) {
                    continue;
                }
                // The band's DIFFICULTY decides the colour, through the one curve
                // the spawner rolls against: a band reads as the tier a player
                // will actually meet in it, and a band between two tiers takes the
                // one it mostly produces. See shared/game/difficulty.h.
                const Rarity tier = dominantTierForDifficulty(element.difficulty);
                setFill(map, kMinimapSpawnColors[static_cast<std::size_t>(rarityIndex(tier))], 0.4);
                // The zone's outline, so the minimap shows the band the spawner
                // actually uses rather than the box around it. The bounding box
                // above is still what culls: it is a superset of the outline.
                if (element.polygon.size() >= 3) {
                    map.beginPath();
                    for (std::size_t i = 0; i < element.polygon.size(); ++i) {
                        const Vec2 point = toBox(element.polygon[i]);
                        const float px = static_cast<float>(point.x);
                        const float py = static_cast<float>(point.y);
                        if (i == 0)
                            map.moveTo(px, py);
                        else
                            map.lineTo(px, py);
                    }
                    map.closePath();
                    map.fill();
                    continue;
                }
                map.fillRect(static_cast<float>(topLeft.x), static_cast<float>(topLeft.y),
                             static_cast<float>(w), static_cast<float>(h));
            }
        }
    };

    // The walls: THE COLLISION GEOMETRY ITSELF, ring by ring.
    //
    // Not the coarse grid. A cell is Wall there when ANY shape blocks ANYWHERE
    // in it, so filling its square paints walls that are not there -- a third
    // of the shipped garden's solid cells are only partly solid -- and it
    // paints shut every passage narrower than the cell it runs through. With
    // the whole map in 200 units a cell is under two pixels, so no per-cell
    // shading would save it either. The authored rings are exact, the
    // rasteriser anti-aliases them for free, and a gap appears on the minimap
    // because the geometry genuinely has one.
    //
    // eachMinimapSolid() is what decides WHICH solids and in what order: every
    // ring once, whatever cells it is filed under, bottom layer first. See
    // minimap.h.
    //
    // ONE PATH PER RUN, not a fill per ring. Two rings that share an edge each
    // cover about half of the pixels along it, and half painted over half is
    // three quarters, not solid: filled one at a time, a wall mass comes out
    // hatched with pale seams along every tile boundary -- which is exactly the
    // "there is a tunnel there" the minimap must not invent. A nonzero fill of
    // equally wound contours is precisely their union, and its coverage is
    // computed over the union, so a batched path has seams nowhere and the true
    // edges everywhere. (The rasteriser's own stroker leans on the same
    // identity; see strokeOutline in third_party/cpp_canvas.) So the run is
    // broken only where the COLOUR changes going up the layer stack, which on
    // every map shipped here is once: water, then everything above it. A wall
    // layer and a castle layer above it are one fill and one silhouette.
    //
    // Walls are one black silhouette whatever kind of wall they are -- castle,
    // dirt, a boulder -- because the shape is what a player reads a minimap
    // for. WATER is the exception: it blocks like a wall but it is the one
    // kind of shape the map format still distinguishes, and a river drawn in
    // the same black as a castle turns a recognisable coastline into a blob.
    // The tileset's `water` tag exists for this and for the slow -- it never
    // decides whether a shape blocks, only what kind of blocker it is, and it
    // lives on the shape, never on the coarse cell.
    //
    // It is a few thousand short contours, and it happens ONCE per bake: this
    // whole layer is cached and only the key above rebuilds it. It goes on a
    // transparent layer of its own, with the teleporters over it, so the two
    // variants can share the one rasterisation instead of filling it twice.
    auto wallLayer = newBake();
    Canvas& walls = *wallLayer;
    Path2D run;
    bool runWater = false;
    // Fill the run.
    // Callback time O(1), space O(1).
    const auto fillRun = [&]() {
        if (run.empty()) return;
        setFill(walls, runWater ? 0x4169E1u : 0x000000u);
        walls.fill(run);
        run.clear();
    };
    const int windowTiles = chunks * kEndlessChunkTiles;
    eachMinimapSolid(
        terrain, realm,
        // Render the current terrain shape.
        // Callback time O(items), space O(1).
        [&](const MinimapSolid& solid) {
            if (!run.empty() && solid.water != runWater) fillRun();
            runWater = solid.water;
            if (solid.ring == nullptr) {
                // The whole-cell fallback: a blocking cell the map has no shapes
                // for, whose collision IS its square. See eachMinimapSolid().
                const Vec2 corner = toBox(solid.origin);
                const float side = static_cast<float>(kTileSize * fit.scale);
                run.rect(static_cast<float>(corner.x), static_cast<float>(corner.y), side, side);
                return;
            }
            // No closePath() after the ring. A fill closes every subpath on its
            // own, in the browser and in the software rasteriser alike, so it adds
            // nothing to the picture -- but Chrome's closePath costs time in
            // proportion to the whole path built so far, and ten thousand of them
            // in one run made this bake quadratic: a full second of frozen frame
            // (at 4x CPU throttle) on the first frame of every game, measured
            // 2026-10-03.
            const std::vector<Vec2>& ring = *solid.ring;
            for (std::size_t i = 0; i < ring.size(); ++i) {
                const Vec2 point = toBox(ring[i] + solid.origin);
                if (i == 0)
                    run.moveTo(static_cast<float>(point.x), static_cast<float>(point.y));
                else
                    run.lineTo(static_cast<float>(point.x), static_cast<float>(point.y));
            }
        },
        endless ? windowX * kEndlessChunkTiles : 0, endless ? windowY * kEndlessChunkTiles : 0,
        endless ? windowTiles : -1, endless ? windowTiles : -1);
    // Fake walls: a `minimap_solid` layer's tiles, painted as the wall they
    // look like in the world -- their own shapes, turned as the cell turns
    // them -- so a secret passage does not show up here as an open channel.
    // Wall black, on top of everything above, which is the colour a solid
    // there would have had. See kLayerMinimapSolidProperty.
    if (annotations != nullptr) {
        const int mapCols = annotations->width();
        const int mapRows = annotations->height();
        for (const TiledLayer& layer : annotations->layers()) {
            if (!layer.minimapSolid) continue;
            for (int ty = 0; ty < mapRows; ++ty) {
                for (int tx = 0; tx < mapCols; ++tx) {
                    const std::size_t index =
                        static_cast<std::size_t>(ty) * static_cast<std::size_t>(mapCols) +
                        static_cast<std::size_t>(tx);
                    if (index >= layer.cells.size() || layer.cells[index].type < 0) continue;
                    const TiledCell& cell = layer.cells[index];
                    if (runWater) fillRun();
                    runWater = false;
                    const Vec2 origin{tx * kTileSize, ty * kTileSize};
                    for (const TiledShape& shape :
                         orientTileShapes(annotations->tileShapes(cell.type), cell.flags)) {
                        for (std::size_t i = 0; i < shape.points.size(); ++i) {
                            const Vec2 point = toBox(shape.points[i] + origin);
                            if (i == 0)
                                run.moveTo(static_cast<float>(point.x), static_cast<float>(point.y));
                            else
                                run.lineTo(static_cast<float>(point.x), static_cast<float>(point.y));
                        }
                    }
                }
            }
        }
    }
    fillRun();

    static const std::vector<MapElement> kNoElements;
    for (const MapElement& element : annotations != nullptr ? annotations->elements() : kNoElements) {
        const bool pad = element.kind == MapElementKind::Teleporter;
        const bool npc = element.kind == MapElementKind::Npc;
        if (!pad && !npc) continue;
        // An area's NPC stands somewhere in it that the server picks: there
        // is no one spot to mark, and its middle would be a lie.
        if (npc && element.npcRoams()) continue;
        const Vec2 dot = toBox(element.centre());
        // Strictly inside, as the reference's test is: a zero-sized teleporter
        // sitting on the box's own edge is a dot the browser does not draw,
        // and a tolerance here would paint a clipped one it never shows.
        if (dot.x <= 0 || dot.x >= box || dot.y <= 0 || dot.y >= box) continue;
        // Teleporters are green. NPCs use their mob colour, with a larger
        // gold marker for market hosts and Hel so players can find the service,
        // and a larger one for the Bounty Keeper.
        std::uint32_t color = 0x00FF00u;
        float radius = 3.0f;
        if (npc) {
            const std::uint16_t mob = content().mobIndex(element.npcId);
            if (mob == kInvalidIndex) continue;
            // Moving market hosts are drawn from live replicated positions below.
            if (content().mob(mob).npc.service == NpcService::Market) continue;
            color = static_cast<std::uint32_t>(content().mob(mob).colorRgba >> 8);
            radius = 4.0f;
            if (content().mob(mob).npc.service == NpcService::Market || element.npcId == "hel_casino") {
                color = 0xFFD700u;
                radius = 5.0f;
            }
            // The Bounty Keeper, in its own copper, as large as those: the one
            // place kill coins are spent has to be easy to find.
            if (content().mob(mob).npc.service == NpcService::KillCoins) radius = 5.0f;
        }
        setFill(walls, color);
        walls.fillCircle(static_cast<float>(dot.x), static_cast<float>(dot.y), radius);
        setStroke(walls, kInk);
        walls.setLineWidth(1.0f);
        walls.strokeCircle(static_cast<float>(dot.x), static_cast<float>(dot.y), radius);
    }

    // The two bakes the corner shows: the ground, then the wall layer laid
    // over it pixel for pixel. The blit is in raw pixels (identity transform,
    // the source's own size), so the walls land exactly where they were
    // rasterised rather than being resampled through the design scale.
    // Compose the minimap background from terrain and overlays.
    // Callback time O(T), space O(S).
    const auto compose = [&](bool bands) {
        auto bake = newBake();
        paintGround(*bake, bands);
        bake->save();
        bake->resetTransform();
        bake->drawCanvas(walls, 0, 0);
        bake->restore();
        return bake;
    };
    plainOut = compose(false);
    glowOut = compose(true);
}

// Render the minimap.
// Time O(n^2 + T), space O(bytes + S) (expected).
void App::drawMinimap(Canvas& canvas) {
    // The corner belongs to whichever realm the flower is in: the maze draws
    // its own layout there, and the arena -- which has no map worth showing --
    // puts its scoreboard there instead, as the reference does.
    // ALT does two things here: it reveals the other players' dots, and it
    // picks the bake with the spawn bands under the walls.
    const bool altHeld = window_.keyDown(Key::LeftAlt) || window_.keyDown(Key::RightAlt);
    if (isTrialRealm(net_.view().realm())) return;
    switch (net_.view().realm()) {
        case Realm::Maze:
            drawMazeMinimap(canvas, altHeld);
            return;
        case Realm::Arena:
            drawArenaLeaderboard(canvas);
            return;
        case kWavesRealm:
        case kCustomRealm:
            // A disc small enough to read without one; flooooio has none.
            return;
        case Realm::Overworld:
            break;
    }
    // A map that hides its minimap (florr's `minimap: false`) gets nothing in
    // the corner at all: the pyramid's maze is to be found, not read.
    if (const MapData* map = worldMaps_.forRealm(net_.view().realm())) {
        if (!map->showsMinimap()) return;
    }

    const double x = canvas.width() - kMinimapSize - kMinimapPadding;
    const double y = kMinimapPadding;

    // THE WHOLE MAP, fitted into the box. There is no zoom and no scrolling --
    // the reference's scroll and zoom entry points are both no-ops -- and
    // there is no longer a window onto the map either: one map is in play at a
    // time, it says how big it is, and all of it belongs in the corner. A map
    // that is not square letterboxes rather than stretching; see minimap.h.
    const Realm realm = net_.view().realm();
    // An endless realm's corner is drawn in the copy of the world round the
    // origin, whichever one the flower is in; every place marked on it is moved
    // by the same `lap`.
    const MapData* mapHere = worldMaps_.forRealm(realm);
    const Vec2 self = net_.view().selfDrawnPosition();
    const Vec2 lap =
        mapHere != nullptr && mapHere->endless() != nullptr ? endlessLapOffset(self) : Vec2{};
    const Vec2 me = self - lap;
    const MinimapFit fit = minimapFitFor(net_.terrain(), worldMaps_, realm, me);

    int windowX = 0, windowY = 0;
    if (endlessMinimapWindow(worldMaps_, realm, me, windowX, windowY)) {
        // An endless realm, a chunk at a time (endlessMinimapChunk). First the
        // one bake this frame may make: the nearest chunk to the flower not
        // baked yet, out to two chunks away -- so the ones it is walking
        // toward are ready before the box reaches them.
        ++minimapFrame_;
        const double chunkWorld = kEndlessChunkTiles * kTileSize;
        // Find the chunk containing the position.
        // Callback time O(1), space O(1).
        const auto chunkOf = [&](double at) {
            return static_cast<int>(std::clamp(std::floor(at / chunkWorld), -2e9, 2e9));
        };
        const int pcx = chunkOf(me.x), pcy = chunkOf(me.y);
        constexpr int kAhead = 2;
        for (int ring = 0; ring <= kAhead; ++ring) {
            bool baked = false;
            for (int dy = -ring; dy <= ring && !baked; ++dy) {
                for (int dx = -ring; dx <= ring && !baked; ++dx) {
                    if (std::max(std::abs(dx), std::abs(dy)) != ring) continue;
                    const std::size_t before = endlessMinimap_.size();
                    endlessMinimapChunk(pcx + dx, pcy + dy, false, true);
                    baked = endlessMinimap_.size() != before;
                }
            }
            if (baked) break;
        }
        // Then what the box shows, each chunk on whole device pixels: one
        // grid snapped once, so neighbours meet edge to edge with no seam and
        // no resampling, however the window slides.
        const double density = window_.uiScale() > 0.0 ? window_.uiScale() : 1.0;
        const double side = chunkWorld * fit.scale;
        const double left = -fit.offsetX / fit.scale, top = -fit.offsetY / fit.scale;
        const double span = kMinimapSize / fit.scale;
        // Snap the coordinate to a physical pixel.
        // Callback time O(1), space O(1).
        const auto snap = [&](double v) { return std::round(v * density) / density; };
        canvas.save();
        canvas.beginPath();
        canvas.rect(static_cast<float>(x), static_cast<float>(y), static_cast<float>(kMinimapSize),
                    static_cast<float>(kMinimapSize));
        canvas.clip();
        for (int cy = chunkOf(top); cy <= chunkOf(top + span); ++cy) {
            for (int cx = chunkOf(left); cx <= chunkOf(left + span); ++cx) {
                const Canvas* chunk = endlessMinimapChunk(cx, cy, altHeld, false);
                if (chunk == nullptr) continue;
                const double x0 = snap(x + fit.offsetX + cx * side);
                const double y0 = snap(y + fit.offsetY + cy * side);
                const double x1 = snap(x + fit.offsetX + (cx + 1) * side);
                const double y1 = snap(y + fit.offsetY + (cy + 1) * side);
                canvas.drawCanvas(*chunk, static_cast<float>(x0), static_cast<float>(y0),
                                  static_cast<float>(x1 - x0), static_cast<float>(y1 - y0));
            }
        }
        canvas.restore();
        // Chunks the flower has walked well away from are let go.
        for (auto it = endlessMinimap_.begin(); it != endlessMinimap_.end();) {
            const int cx = static_cast<int>(static_cast<std::int32_t>(it->first >> 32));
            const int cy = static_cast<int>(static_cast<std::int32_t>(it->first & 0xFFFFFFFFu));
            if (std::abs(cx - pcx) > kAhead + 2 || std::abs(cy - pcy) > kAhead + 2) {
                it = endlessMinimap_.erase(it);
            } else {
                ++it;
            }
        }
    } else if (const Canvas* baked = minimapStatic(altHeld)) {
        // Sized explicitly rather than left to drawCanvas's two-argument form:
        // that one takes the source's PIXEL size as its user-space extent,
        // which would draw a bake rasterised for a Retina display at twice
        // the size the minimap is meant to be.
        canvas.drawCanvas(*baked, static_cast<float>(x), static_cast<float>(y),
                          static_cast<float>(kMinimapSize), static_cast<float>(kMinimapSize));
    }

    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(x), static_cast<float>(y), static_cast<float>(kMinimapSize),
                static_cast<float>(kMinimapSize));
    canvas.clip();
    // Draw a dot.
    // Callback time O(1), space O(1).
    const auto dot = [&](Vec2 world, double radius, std::uint32_t fill, bool outlined) {
        const Vec2 box = fit.toBox(world - lap);
        const double dx = x + box.x;
        const double dy = y + box.y;
        // Strictly inside, as the reference tests it: a body outside the map's
        // own rectangle -- in the letterbox bar, or off the map altogether --
        // is not on this map and gets no dot.
        if (dx <= x || dx >= x + kMinimapSize || dy <= y || dy >= y + kMinimapSize) return;
        setFill(canvas, fill);
        canvas.fillCircle(static_cast<float>(dx), static_cast<float>(dy), static_cast<float>(radius));
        if (!outlined) return;
        setStroke(canvas, kInk);
        canvas.setLineWidth(1.0f);
        canvas.strokeCircle(static_cast<float>(dx), static_cast<float>(dy), static_cast<float>(radius));
    };
    for (const auto& entry : net_.view().entities()) {
        const RemoteEntity& entity = entry.second;
        if (entity.kind == net::EntityKind::Npc && entity.typeIndex < content().mobCount() &&
            content().mob(entity.typeIndex).npc.service == NpcService::Market)
            dot(entity.position, 5.0, 0xFFD700u, true);
    }
    // Squadmates are on the map whether or not ALT is held -- that is the whole
    // point of a party -- and in pink with an outline, so they stand out from
    // the crowd ALT brings up rather than joining it.
    const SquadState& squad = net_.squad();
    for (const auto& entry : net_.view().entities()) {
        const RemoteEntity& entity = entry.second;
        if (entity.kind != net::EntityKind::Player || entity.isSelf()) continue;
        const bool squadmate = squad.contains(entry.first);
        // Guildmates ride the map like squadmates do, in orange; a player
        // who is both shows pink.
        const bool guildmate = !squadmate && net_.isGuildmate(entry.first);
        if (!squadmate && !guildmate && !altHeld) continue;
        if (squadmate)
            dot(entity.position, 4.0, 0xFF69B4u, true);
        else if (guildmate)
            dot(entity.position, 4.0, 0xFFA726u, true);
        else
            dot(entity.position, 4.0, kInk, false);
    }
    // An open rift, because the chat line says only that one has opened.
    if (net_.rift().open && net_.rift().realm == realm) {
        dot(net_.rift().position, 5.0, 0x000000u, false);
    }
    // The Infinite's checkpoints, in the dropdown's pink, where the window
    // reaches them.
    if (checkpointsShown() && net_.checkpoints().known) {
        for (const CheckpointState::Entry& entry : net_.checkpoints().entries)
            dot(entry.position, 4.0, kCheckpointsSkin.fill, true);
    }
    // Self last, so the yellow dot is never hidden under someone standing on it.
    dot(self, 3.0, kMinimapSelfColor, true);

    // The camera's own rectangle, inside the clip, with hitboxes on. The
    // reference strokes it from cameraX/cameraY, which are the world-space TOP
    // LEFT of the view (core.ts:418-424), so it is visibleWorld() here and not
    // the camera centre. A whole map in 200 units makes it small, which is
    // exactly what it is: the view is a hundredth of this map.
    if (menus_.settings().render.hitboxes) {
        const Rect view = camera_.visibleWorld();
        const Vec2 corner = fit.toBox(Vec2{view.x, view.y} - lap);
        setStroke(canvas, kInk);
        canvas.setLineWidth(2.0f);
        canvas.beginPath();
        canvas.rect(static_cast<float>(x + corner.x), static_cast<float>(y + corner.y),
                    static_cast<float>(view.w * fit.scale), static_cast<float>(view.h * fit.scale));
        canvas.stroke();
    }
    canvas.restore();

    canvas.save();
    setStroke(canvas, 0xFFD700u);
    canvas.setLineWidth(2.0f);
    canvas.setLineJoin("miter");
    canvas.beginPath();
    canvas.rect(static_cast<float>(x), static_cast<float>(y), static_cast<float>(kMinimapSize),
                static_cast<float>(kMinimapSize));
    canvas.stroke();
    canvas.restore();

    // In the Infinite the corner opens the fullscreen map (app_world_map.cpp):
    // said on a plate along its foot while the pointer is over it.
    if (worldMapAvailable() && !worldMapOpen_ &&
        hit(minimapRect(), {window_.mouseX(), window_.mouseY()})) {
        const double plateH = 22.0;
        setFill(canvas, kInk, 0.55);
        canvas.fillRect(static_cast<float>(x), static_cast<float>(y + kMinimapSize - plateH),
                        static_cast<float>(kMinimapSize), static_cast<float>(plateH));
        TextStyle hint;
        hint.size = 12.0;
        hint.align = Align::Centre;
        text(canvas, "Click to open the map", x + kMinimapSize * 0.5, y + kMinimapSize - plateH * 0.5,
             hint);
    }

    // The caption names the MAP, because the map is what the corner shows.
    // It used to name the biome of the section under the flower, which is what
    // the reference captioned a one-ninth-of-the-world minimap with; there are
    // several maps now and each is drawn whole, so its own name is the label
    // that means something.
    //
    // A client whose annotations did not load -- worldMaps_.load() failing is
    // a warning, not a refusal to start -- has no name for the map and gets NO
    // caption. The old fallback was the biome of the ground under the flower,
    // which is biomeOf(sectionAt(p)): the fixed 20000-unit nine-square grid of
    // a world that no longer exists. On a 38400-unit map it renamed the corner
    // as the player walked past x = 20000, which is the section jump this
    // minimap was rewritten to be rid of -- better no label than one that
    // moves.
    const MapData* named = worldMaps_.forRealm(realm);
    if (named != nullptr) {
        TextStyle caption;
        caption.size = 14.0;
        caption.align = Align::Centre;
        caption.baseline = Baseline::Alphabetic;
        // Title-cased, because both can be a file stem: a map with no
        // displayName is captioned with its id ("123_example" ->
        // "123 Example"), and a displayName written lower case ("garden")
        // still reads as a name.
        std::string captionText =
            titleCaseId(named->displayName().empty() ? named->id() : named->displayName());
        // An endless realm is many areas, each named by the world: the one
        // the flower stands in. Those are written as names already ("The
        // Dunes of Korvalen") and are left as they are.
        GeneratedWorld* endless = named->endless();
        if (endless != nullptr) {
            const GeneratedSection area = endless->sectionAt(net_.view().selfDrawnPosition());
            if (!area.name.empty()) captionText = area.name;
        }
        const Vec2 captionAt{x + kMinimapSize * 0.5, y + kMinimapSize + 18.0};
        // An area this flower has just discovered: the caption pops, with the
        // forge's burst for a crafted upgrade round it (app_world_map.cpp,
        // celebrateDiscoveries).
        const double pop = endless != nullptr ? captionPop() : 1.0;
        const Vec2 middle{captionAt.x, captionAt.y - caption.size * 0.35};
        canvas.save();
        if (pop != 1.0) {
            canvas.translate(static_cast<float>(middle.x), static_cast<float>(middle.y));
            canvas.scale(static_cast<float>(pop), static_cast<float>(pop));
            canvas.translate(static_cast<float>(-middle.x), static_cast<float>(-middle.y));
        }
        text(canvas, captionText, captionAt.x, captionAt.y, caption);
        canvas.restore();
        if (endless != nullptr) drawCaptionCelebration(canvas, middle);
    }
    drawCheckpoints(canvas);
}

// ---------------------------------------------------------------------------
// The Infinite's checkpoints, under the minimap
// ---------------------------------------------------------------------------

namespace {

constexpr double kCheckpointsToggleTop = 28.0; ///< below the box, clear of the caption
constexpr double kCheckpointsToggleH = 26.0;
constexpr double kCheckpointsGap = 6.0;
constexpr double kCheckpointsPad = 10.0;
constexpr double kCheckpointsHereH = 22.0;
constexpr double kCheckpointsRowH = 40.0;
constexpr double kCheckpointsRowGap = 6.0;
constexpr double kCheckpointsPlaceH = 28.0;
constexpr double kCheckpointsStatusH = 24.0;
constexpr double kCheckpointsGoW = 46.0;
constexpr double kCheckpointsButtonH = 24.0;
/// Go and Place checkpoint here: gardn's blue, like every continue button.
constexpr std::uint32_t kCheckpointsGo = kContinue;
constexpr std::uint32_t kCheckpointsRefused = 0xFF9A9Au;

/// Whether a checkpoint may go down where the flower stands, as the server
/// will judge it (shared/game/checkpoints.h), and why not.
struct PlaceCheck {
    bool ok = false;
    std::string why;
};

// Place the check.
// Time O(entries + bytes), space O(bytes).
PlaceCheck placeCheck(const CheckpointState& state, const GeneratedSection& here) {
    if (!state.known) return {false, "Loading..."};
    if (static_cast<int>(state.entries.size()) >= kMaxCheckpoints)
        return {false, "All " + std::to_string(kMaxCheckpoints) + " checkpoints used"};
    if (here.key == 0) return {false, "No checkpoint can go here"};
    if (here.difficulty >= kCheckpointDifficultyLimit)
        return {false, "Difficulty must be under " +
                           std::to_string(static_cast<int>(kCheckpointDifficultyLimit))};
    for (const CheckpointState::Entry& entry : state.entries)
        if (entry.section == here.key) return {false, "Already one in this area"};
    return {true, {}};
}

} // namespace

// Check whether the checkpoints are shown.
// Time O(1), space O(1).
bool App::checkpointsShown() const {
    if (hudHidden_ || net_.status() != NetClient::Status::Playing) return false;
    const MapData* map = worldMaps_.forRealm(net_.view().realm());
    return map != nullptr && map->endless() != nullptr && map->showsMinimap();
}

// Lay out the checkpoints.
// Time O(1), space O(1).
App::CheckpointsLayout App::checkpointsLayout() const {
    CheckpointsLayout layout;
    const double x = window_.width() - kMinimapSize - kMinimapPadding;
    const double y = kMinimapPadding + kMinimapSize + kCheckpointsToggleTop;
    layout.toggle = Rect{x, y, kMinimapSize, kCheckpointsToggleH};
    const double panelH = kCheckpointsPad * 2.0 + kCheckpointsHereH +
                          kMaxCheckpoints * (kCheckpointsRowH + kCheckpointsRowGap) +
                          kCheckpointsPlaceH + kCheckpointsStatusH;
    layout.panel = Rect{x, layout.toggle.bottom() + kCheckpointsGap, kMinimapSize, panelH};
    // A wide phone screen is short enough for the attack button to reach up
    // over the card there. It stands left of the minimap instead, from the
    // top. Asked of the setting, not of whether the controls are up this
    // frame, so a menu opening does not move the card.
    if (touchControlsWanted() && mobile_.reaches(layout.panel)) {
        layout.panel.x = x - kCheckpointsGap - layout.panel.w;
        layout.panel.y = kMinimapPadding;
    }
    const double inner = layout.panel.x + kCheckpointsPad;
    const double innerW = layout.panel.w - kCheckpointsPad * 2.0;
    double rowY = layout.panel.y + kCheckpointsPad + kCheckpointsHereH;
    for (std::size_t i = 0; i < layout.rows.size(); ++i) {
        layout.rows[i] = Rect{inner, rowY, innerW, kCheckpointsRowH};
        const double buttonY = rowY + (kCheckpointsRowH - kCheckpointsButtonH) * 0.5;
        layout.remove[i] = Rect{inner + innerW - 6.0 - kCheckpointsButtonH, buttonY,
                                kCheckpointsButtonH, kCheckpointsButtonH};
        layout.go[i] = Rect{layout.remove[i].x - 6.0 - kCheckpointsGoW, buttonY, kCheckpointsGoW,
                            kCheckpointsButtonH};
        rowY += kCheckpointsRowH + kCheckpointsRowGap;
    }
    layout.place = Rect{inner, rowY, innerW, kCheckpointsPlaceH};
    return layout;
}

// Check the over checkpoints.
// Time O(1), space O(1).
bool App::overCheckpoints(Vec2 pointer) const {
    if (!checkpointsShown()) return false;
    const CheckpointsLayout layout = checkpointsLayout();
    return hit(layout.toggle, pointer) || (checkpointsOpen_ && hit(layout.panel, pointer));
}

// Update the checkpoints.
// Time O(rows + T), space O(S).
bool App::updateCheckpoints() {
    if (!checkpointsShown()) {
        // Out of the realm, or the HUD put away: asked afresh on the way back.
        checkpointsOpen_ = false;
        checkpointsAsked_ = false;
        checkpointsAwaitTeleport_ = false;
        return false;
    }
    CheckpointState& state = net_.checkpoints();
    if (!checkpointsAsked_) {
        checkpointsAsked_ = true;
        net_.requestCheckpoint(CheckpointOp::List);
    }
    // A teleport that went through closes the card; a refused one leaves it
    // up with the reason on it.
    if (checkpointsAwaitTeleport_ && state.revision != checkpointsAwaitRevision_) {
        checkpointsAwaitTeleport_ = false;
        if (state.reason.empty()) checkpointsOpen_ = false;
    } else if (checkpointsAwaitTeleport_ && renderClockMillis() - checkpointsAwaitSince_ > 3000.0) {
        checkpointsAwaitTeleport_ = false;
    }

    if (!window_.mousePressed(MouseButton::Left)) return false;
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    if (!overCheckpoints(mouse)) return false;
    // A panel or the tutorial over the dropdown has the press.
    if (menus_.capturesMouse(mouse) || tutorial_.capturesMouse(mouse)) return false;
    const CheckpointsLayout layout = checkpointsLayout();
    if (hit(layout.toggle, mouse)) {
        checkpointsOpen_ = !checkpointsOpen_;
        // Fresh on every opening: the cooldown and the list as the server has them.
        if (checkpointsOpen_) {
            state.reason.clear();
            net_.requestCheckpoint(CheckpointOp::List);
        }
        return true;
    }
    for (std::size_t i = 0; i < state.entries.size() && i < layout.rows.size(); ++i) {
        if (hit(layout.go[i], mouse)) {
            if (renderClockMillis() >= state.readyAtMillis && !checkpointsAwaitTeleport_) {
                checkpointsAwaitTeleport_ = true;
                checkpointsAwaitRevision_ = state.revision;
                checkpointsAwaitSince_ = renderClockMillis();
                net_.requestCheckpoint(CheckpointOp::Teleport, static_cast<int>(i));
            }
            return true;
        }
        if (hit(layout.remove[i], mouse)) {
            net_.requestCheckpoint(CheckpointOp::Remove, static_cast<int>(i));
            return true;
        }
    }
    if (hit(layout.place, mouse)) {
        const MapData* map = worldMaps_.forRealm(net_.view().realm());
        const GeneratedSection here = map->endless()->sectionAt(net_.view().selfDrawnPosition());
        if (placeCheck(state, here).ok) net_.requestCheckpoint(CheckpointOp::Place);
    }
    return true;
}

// Render the checkpoints.
// Time O(bytes + T), space O(bytes + S).
void App::drawCheckpoints(Canvas& canvas) {
    if (!checkpointsShown()) return;
    const CheckpointsLayout layout = checkpointsLayout();
    const CheckpointState& state = net_.checkpoints();
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    const PanelSkin& skin = kCheckpointsSkin;

    canvas.save();
    // The game's own buttons (ui::button), as the spawn picker draws the
    // Infinite's: its pink, its outline, its hover and press.
    const bool pressed = window_.mouseDown(MouseButton::Left);
    ButtonStyle toggleStyle;
    toggleStyle.fill = skin.fill;
    toggleStyle.outlineWidth = 4.0;
    toggleStyle.textSize = 14.0;
    const std::string count = state.known ? "  " + std::to_string(state.entries.size()) + "/" +
                                                std::to_string(kMaxCheckpoints)
                                          : "";
    const bool overToggle = hit(layout.toggle, mouse);
    button(canvas, layout.toggle, "Checkpoints" + count, overToggle, overToggle && pressed,
           toggleStyle);
    // The dropdown's arrow, drawn rather than typed (the face has no
    // triangle): down while shut, up while open.
    {
        const double cx = layout.toggle.right() - 14.0;
        const double cy = layout.toggle.y + layout.toggle.h * 0.5;
        const double half = 5.0;
        const double dir = checkpointsOpen_ ? -1.0 : 1.0;
        setFill(canvas, kPaper);
        setStroke(canvas, kInk);
        canvas.setLineWidth(1.5f);
        canvas.beginPath();
        canvas.moveTo(static_cast<float>(cx - half), static_cast<float>(cy - dir * half * 0.5));
        canvas.lineTo(static_cast<float>(cx + half), static_cast<float>(cy - dir * half * 0.5));
        canvas.lineTo(static_cast<float>(cx), static_cast<float>(cy + dir * half * 0.6));
        canvas.closePath();
        canvas.stroke();
        canvas.fill();
    }
    if (!checkpointsOpen_) {
        canvas.restore();
        return;
    }

    const Rect& panel = layout.panel;
    panelCard(canvas, panel, skin, 4.0);
    const MapData* map = worldMaps_.forRealm(net_.view().realm());
    const GeneratedSection here = map->endless()->sectionAt(net_.view().selfDrawnPosition());
    const double inner = panel.x + kCheckpointsPad;
    const double innerW = panel.w - kCheckpointsPad * 2.0;

    // Where the flower stands, and how hard it is: what decides whether a
    // checkpoint can go down here.
    TextStyle hereStyle = labelStyle(12.0, kPaper);
    hereStyle.align = Align::Left;
    const std::string hereText = "Here: " + (here.name.empty() ? std::string("?") : here.name) + " (" +
                                 std::to_string(static_cast<int>(here.difficulty)) + ")";
    text(canvas, ellipsize(hereText, hereStyle.size, innerW), inner,
         panel.y + kCheckpointsPad + kCheckpointsHereH * 0.5 - 2.0, hereStyle);

    const double now = renderClockMillis();
    const double wait = std::max(0.0, state.readyAtMillis - now);
    for (std::size_t i = 0; i < layout.rows.size(); ++i) {
        const Rect& row = layout.rows[i];
        fillRound(canvas, row, kMenuRadius, skin.border);
        if (i >= state.entries.size()) {
            TextStyle empty = labelStyle(12.0, 0xD8E8E8u);
            empty.align = Align::Left;
            text(canvas, "Slot " + std::to_string(i + 1) + ": empty", row.x + 8.0, row.y + row.h * 0.5,
                 empty);
            continue;
        }
        const CheckpointState::Entry& entry = state.entries[i];
        TextStyle name = labelStyle(13.0, kPaper);
        name.align = Align::Left;
        const double textW = layout.go[i].x - row.x - 12.0;
        text(canvas,
             ellipsize(entry.name.empty() ? "Checkpoint " + std::to_string(i + 1) : entry.name,
                       name.size, textW),
             row.x + 8.0, row.y + 13.0, name);
        TextStyle detail = labelStyle(11.0, 0xD8E8E8u);
        detail.align = Align::Left;
        text(canvas, "Difficulty " + std::to_string(entry.difficulty), row.x + 8.0, row.y + 29.0,
             detail);

        ButtonStyle go;
        go.fill = kCheckpointsGo;
        go.outlineWidth = 3.0;
        go.textSize = 12.0;
        go.enabled = wait <= 0.0 && !checkpointsAwaitTeleport_;
        const std::string goLabel =
            wait > 0.0 ? std::to_string(static_cast<int>(std::ceil(wait / 1000.0))) + "s" : "Go";
        const bool overGo = go.enabled && hit(layout.go[i], mouse);
        button(canvas, layout.go[i], goLabel, overGo, overGo && pressed, go);

        ButtonStyle remove;
        remove.fill = kCloseFace;
        remove.outlineWidth = 3.0;
        const bool overRemove = hit(layout.remove[i], mouse);
        button(canvas, layout.remove[i], "", overRemove, overRemove && pressed, remove);
        closeCross(canvas, layout.remove[i], layout.remove[i].w * 0.2, 2.5, true);
    }

    const PlaceCheck check = placeCheck(state, here);
    ButtonStyle place;
    place.fill = kCheckpointsGo;
    place.outlineWidth = 4.0;
    place.textSize = 13.0;
    place.enabled = check.ok;
    const bool overPlace = check.ok && hit(layout.place, mouse);
    button(canvas, layout.place, "Place checkpoint here", overPlace, overPlace && pressed, place);

    // The last refusal, else why Place is off, else the teleport's wait.
    std::string status;
    std::uint32_t statusFill = kPaper;
    if (!state.reason.empty()) {
        status = state.reason;
        statusFill = kCheckpointsRefused;
    } else if (!check.ok) {
        status = check.why;
    } else if (wait > 0.0) {
        status =
            "Teleport ready in " + std::to_string(static_cast<int>(std::ceil(wait / 1000.0))) + "s";
    } else {
        status = "Teleport ready";
    }
    TextStyle statusStyle = labelStyle(11.0, statusFill);
    statusStyle.align = Align::Centre;
    text(canvas, ellipsize(status, statusStyle.size, innerW), panel.x + panel.w * 0.5,
         layout.place.bottom() + kCheckpointsStatusH * 0.5 + 1.0, statusStyle);
    canvas.restore();
}

// ---------------------------------------------------------------------------
// The maze, and the arena's scoreboard
// ---------------------------------------------------------------------------

// Get the maze minimap static.
// Time O(items^2), space O(1).
const Canvas* App::mazeMinimapStatic() {
    const Maze& maze = activeMaze();
    const double density = window_.uiScale();
    if (mazeMinimapStatic_ && mazeMinimapDay_ == maze.day() && mazeMinimapDensity_ == density) {
        return mazeMinimapStatic_.get();
    }
    const int dim = maze.gridDim();
    if (dim <= 0) return nullptr;

    const int bakeSide = std::max(1, static_cast<int>(std::lround(kMinimapSize * density)));
    auto baked = std::make_unique<Canvas>(Canvas::createVirtual(bakeSide, bakeSide));
    Canvas& map = *baked;
    map.scale(static_cast<float>(density), static_cast<float>(density));
    const double s = kMinimapSize / dim; // design units per maze cell

    // Dark backdrop: the walls.
    setFill(map, 0x141419u, kOverlayPlateAlpha);
    map.fillRect(0, 0, static_cast<float>(kMinimapSize), static_cast<float>(kMinimapSize));

    // Walkable shapes in white, corner cells with the same fillet geometry
    // the world view draws -- the complement of the wall shape: a quarter-disc
    // around the corner vertex for a convex floor corner, the carved curved
    // triangle for a concave wall cell.
    setFill(map, 0xFFFFFFu, 0.92);
    for (int gy = 0; gy < dim; ++gy) {
        for (int gx = 0; gx < dim; ++gx) {
            const int v = maze.cellValue(gx, gy);
            if (v == 0) continue;
            const double x0 = gx * s;
            const double y0 = gy * s;
            map.beginPath();
            if (v == 1) {
                map.rect(static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(s + 0.5),
                         static_cast<float>(s + 0.5));
                map.fill();
                continue;
            }
            const int left = (v >> 1) & 1;
            const int top = v & 1;
            const int concave = (v >> 3) & 1;
            const double cx = x0 + left * s;
            const double cy = y0 + top * s;
            const double sx = concave ? x0 + (1 - left) * s : cx;
            const double sy = concave ? y0 + (1 - top) * s : cy;
            const double a0 = mazeFilletStartAngle(v);
            map.moveTo(static_cast<float>(sx), static_cast<float>(sy));
            map.arc(static_cast<float>(cx), static_cast<float>(cy), static_cast<float>(s),
                    static_cast<float>(a0), static_cast<float>(a0 + kPi * 0.5), false);
            map.fill();
        }
    }

    // Depth-zone tint over the corridors; walls carry none.
    for (int gy = 0; gy < dim; ++gy) {
        for (int gx = 0; gx < dim; ++gx) {
            const int v = maze.cellValue(gx, gy);
            if (v == 0 || (v >= 12 && v <= 15)) continue;
            const int zone = maze.zoneOfCell(gx, gy);
            if (zone < 0 || zone >= kMazeZoneCount) continue;
            setFill(map, kMazeZoneTints[static_cast<std::size_t>(zone)], kMazeZoneTintAlpha);
            map.fillRect(static_cast<float>(gx * s), static_cast<float>(gy * s),
                         static_cast<float>(s + 0.5), static_cast<float>(s + 0.5));
        }
    }

    mazeMinimapStatic_ = std::move(baked);
    mazeMinimapDay_ = maze.day();
    mazeMinimapDensity_ = density;
    return mazeMinimapStatic_.get();
}

// Render the maze minimap.
// Time O(entities + bytes + T), space O(bytes + S).
void App::drawMazeMinimap(Canvas& canvas, bool altHeld) {
    const Maze& maze = activeMaze();
    const double x = canvas.width() - kMinimapSize - kMinimapPadding;
    const double y = kMinimapPadding;
    const double size = maze.worldSize();
    if (!(size > 0.0)) return;
    const double scale = kMinimapSize / size;

    if (const Canvas* baked = mazeMinimapStatic()) {
        canvas.drawCanvas(*baked, static_cast<float>(x), static_cast<float>(y),
                          static_cast<float>(kMinimapSize), static_cast<float>(kMinimapSize));
    }

    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(x), static_cast<float>(y), static_cast<float>(kMinimapSize),
                static_cast<float>(kMinimapSize));
    canvas.clip();
    // Player dots under the same rules as the world map: self always,
    // squadmates always, everyone else only while ALT is held.
    // Draw a dot.
    // Callback time O(1), space O(1).
    const auto dot = [&](Vec2 world, double radius, std::uint32_t fill, bool outlined) {
        const double dx = x + (world.x - kMazeOriginX) * scale;
        const double dy = y + (world.y - kMazeOriginY) * scale;
        setFill(canvas, fill);
        canvas.fillCircle(static_cast<float>(dx), static_cast<float>(dy), static_cast<float>(radius));
        if (!outlined) return;
        setStroke(canvas, kInk);
        canvas.setLineWidth(1.0f);
        canvas.strokeCircle(static_cast<float>(dx), static_cast<float>(dy), static_cast<float>(radius));
    };
    const SquadState& squad = net_.squad();
    for (const auto& entry : net_.view().entities()) {
        const RemoteEntity& entity = entry.second;
        if (entity.kind != net::EntityKind::Player || entity.isSelf()) continue;
        const bool squadmate = squad.contains(entry.first);
        const bool guildmate = !squadmate && net_.isGuildmate(entry.first);
        if (!squadmate && !guildmate && !altHeld) continue;
        if (squadmate)
            dot(entity.position, 4.0, 0xFF69B4u, true);
        else if (guildmate)
            dot(entity.position, 4.0, 0xFFA726u, true);
        else
            dot(entity.position, 4.0, kInk, false);
    }
    dot(net_.view().selfDrawnPosition(), 3.0, kMinimapSelfColor, true);
    canvas.restore();

    canvas.save();
    setStroke(canvas, 0xFFD700u);
    canvas.setLineWidth(2.0f);
    canvas.setLineJoin("miter");
    canvas.beginPath();
    canvas.rect(static_cast<float>(x), static_cast<float>(y), static_cast<float>(kMinimapSize),
                static_cast<float>(kMinimapSize));
    canvas.stroke();
    canvas.restore();

    TextStyle caption;
    caption.size = 14.0;
    caption.align = Align::Centre;
    caption.baseline = Baseline::Alphabetic;
    text(canvas, std::string("Maze \xE2\x80\x94 ") + mazeBiomeLabel(maze.biome()),
         x + kMinimapSize * 0.5, y + kMinimapSize + 18.0, caption);
}

} // namespace flix
