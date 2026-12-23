#pragma once
// The tile world.
//
// One grid of Tile per world realm, 256 units a tile; constants.h owns the
// tile size, the map file owns the dimensions. Terrain answers three questions
// and nothing else: what is at a point, where does a circle end up once it is
// out of the walls, and is there a clear straight line between two points.
//
// Every accessor is TOTAL: a read outside the grid answers Tile::Solid. That is
// what closes the world -- no system special-cases the map edge, it is simply
// wall all the way out -- and it means resolveCircle keeps a body inside the
// map without a single bounds check of its own.
//
// A CELL IS THE SHAPES ITS TILE CARRIES, not its square. The author draws
// collision in Tiled's Tile Collision Editor, per tile, and a cell contributes
// those shapes turned by its flip bits and scaled onto the cell -- so a body
// walks up to the edge the art draws and stops there. Terrain keeps two views
// of that, and the difference between them matters at every call site:
//
//   the COARSE grid   one Tile per cell: does this cell hold ANY blocking
//                     shape -- Open or Solid, nothing more. What the bots'
//                     flow field walks, what spawn placement rejects
//                     conservatively, what the minimap falls back to, and the
//                     only thing that travels over the wire.
//   the SHAPES        the exact geometry, per realm, beside the grid. What
//                     blocked(), resolveWall(), resolveCircle(), the segment
//                     tests, hasLineOfSight() and inWater() answer from.
//
// A realm with no shape store -- a grid a test wrote with setTile(), a client
// whose data directory has no map for the realm it is in -- falls back to the
// whole 256-unit square of every Solid cell, which is conservative: it blocks a
// little more than the art does, never less. Such a cell is never water: water
// is a kind of SHAPE (the tileset's `water` tag), and a cell with no shapes has
// none to be.
//
// A layer may also REMOVE collision: `negate_collision` cancels, where it has
// a tile, what the layers below it contributed (tiled_map.h). That is a
// bridge, and it is RESOLVED WHEN THE STORE IS BUILT -- the cancelled shapes
// are never filed -- so both views above answer it without knowing it
// happened, and a decked cell is Open in the coarse grid, empty in the shape
// store and dry to inWater(). The one case that survives into a query is a
// negating tile whose shapes cover only PART of its cell, which is the one
// thing this cannot resolve away and the one the load report warns about; see
// ShapeGrid::Ref::negates.
//
// What a cell LOOKS like is not here at all: the artwork is the map file's
// layers (tiled_map.h), which the client reads for itself.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "shared/core/types.h"
#include "shared/net/bytebuffer.h"
#include "shared/game/admin_arena.h"
#include "shared/game/constants.h"
#include "shared/game/realm.h"
#include "shared/game/trials.h"

namespace flix {

class TiledMap;
class GeneratedWorld;

/// The character of one of the nine sections: what it is called, and the
/// colour of its ground. The maze paints its floor in the ground of the
/// section it borrows (world_renderer_terrain.cpp); /biome names the sections.
struct Biome {
    const char* name;
    std::uint32_t ground; ///< 0xRRGGBB
};

/// Row-major, matching sectionAt(): top-left is 0, centre is 4.
inline constexpr std::array<Biome, kSectionCount> kBiomes = {{
    {"Garden", 0x1EA761u},
    {"Desert", 0xD9CFA4u},
    {"Hel", 0x8F0606u},
    {"Ocean", 0x2F9E62u},
    {"Ant Hell", 0xA8784Fu},
    {"Jungle", 0x15A12Fu},
    {"Sewers", 0x6B4A18u},
    {"Computer", 0x0F3D2Au},
    {"Unknown", 0x1A1730u},
}};

/// The biome of a section index, or a neutral one for -1 (outside the map),
/// so a renderer that walks past the edge still has something to paint.
/// Get the biome.
/// Time O(1), space O(1).
inline const Biome& biomeOf(int section) {
    static const Biome kOutside{"Void", 0x14171Cu};
    if (section < 0 || section >= kSectionCount) return kOutside;
    return kBiomes[static_cast<std::size_t>(section)];
}

// ---------------------------------------------------------------------------
// Maze
// ---------------------------------------------------------------------------
//
// A second world in its own coordinate space (Realm::Maze), that the daily
// maze mode plays in. Nothing here touches Terrain's grid: the maze is a
// corridor lattice of 1000-unit cells whose every corridor/void junction is
// rounded by a quarter-circle fillet, and its walls are resolved by their own
// circle solver. Every Terrain query takes the realm it is asked about and
// dispatches here for the maze, so no caller has to know the maze exists.
//
// The reference parks the maze at (200000, 200000) inside the one world
// space; here it starts at (0, 0) in a space of its own. See realm.h.
//
// The layouts are authored, not generated. The day number only picks WHICH of
// the three is active, so a client told nothing but the day builds the same
// walls the server did, and no wall data ever goes over the wire.

inline constexpr double kMazeOriginX = 0.0;
inline constexpr double kMazeOriginY = 0.0;

/// World units per grid cell, and therefore the corner fillet radius too.
inline constexpr double kMazeCellSize = 1000.0;

/// Difficulty bands by corridor depth, shallowest first: the zone index a cell
/// carries is an index into the rarity ladder (0 = common .. 5 = mythic).
inline constexpr int kMazeZoneCount = 6;

enum class MazeBiome : std::uint8_t { Garden = 0, Desert = 1, Ocean = 2 };

/// Which map section each maze biome borrows its ground colours from, so the
/// renderer paints a maze the way it paints that biome's overworld.
inline constexpr std::array<int, 3> kMazeBiomeSections = {{0, 1, 3}};

/// Which MOB GROUP each maze biome is stocked from: a garden maze is full of
/// garden mobs. Names rather than section indices, because what lives where is
/// mobs.json's business now -- see MobGroup in config.h. A group the content
/// does not define leaves that maze empty, which is visible, rather than
/// quietly full of whatever happened to be nearby.
inline constexpr std::array<const char*, 3> kMazeBiomeGroups = {{"garden", "desert", "ocean"}};

/// One day's maze: the corner-coded cell grid, its difficulty zones, and the
/// two places the mode needs to put things (the entrance, and the boss rooms).
///
/// Cell values carry their own geometry, exactly as the reference's do:
///   0        solid void
///   1        plain floor
///   4..7     floor with a CONVEX rounded corner (bit0 = top, bit1 = left)
///   12..15   void with a CONCAVE rounded corner (bit3 set, bit0/bit1 as above)
/// The same value drives collision and rendering, so what is drawn is what is
/// collided with.
class Maze {
  public:
    // Initialize the maze.
    // Time O(cells), space O(cells).
    explicit Maze(std::int64_t dayNumber = 0) { setDay(dayNumber); }

    /// Rebuilds for a UTC day number. Cheap enough to call per join; the day
    /// only selects one of three authored templates.
    /// Generate the maze for the chosen day.
    /// Time O(cells), space O(cells) (including zone generation).
    void setDay(std::int64_t dayNumber);

    // Get the day.
    // Time O(1), space O(1).
    std::int64_t day() const { return day_; }
    // Look up the biome.
    // Time O(1), space O(1).
    MazeBiome biome() const { return biome_; }
    // Get the grid dim.
    // Time O(1), space O(1).
    int gridDim() const { return gridDim_; }
    // Get the world size.
    // Time O(1), space O(1).
    double worldSize() const { return gridDim_ * kMazeCellSize; }

    /// Centre of the entrance room, where a player joining the maze appears.
    /// Spawn the test entity.
    /// Time O(1), space O(1).
    Vec2 spawn() const { return spawn_; }

    /// Centres of the deepest rooms, where the mode places its bosses.
    /// Get the boss spots.
    /// Time O(1), space O(1).
    const std::vector<Vec2>& bossSpots() const { return bossSpots_; }

    /// True when a maze-space point lies inside the maze's square at all.
    /// Check whether the maze contains the requested value.
    /// Time O(1), space O(1).
    bool contains(Vec2 p) const {
        const double span = worldSize();
        return p.x >= kMazeOriginX && p.x < kMazeOriginX + span && p.y >= kMazeOriginY &&
               p.y < kMazeOriginY + span;
    }

    /// Cell value at grid coordinates; outside the grid reads as solid void.
    /// Get the cell value.
    /// Time O(1), space O(1).
    std::uint8_t cellValue(int gx, int gy) const;
    /// Raw corner-coded grid and zone bands, row-major over gridDim() squared.
    /// The renderer and the population target read them whole.
    /// Get the values.
    /// Time O(1), space O(1).
    const std::vector<std::uint8_t>& values() const { return values_; }
    // Get the zones.
    // Time O(1), space O(1).
    const std::vector<std::uint8_t>& zones() const { return zones_; }
    /// Difficulty band of a cell, or -1 for void.
    /// Get the zone of cell.
    /// Time O(1), space O(1).
    int zoneOfCell(int gx, int gy) const;
    /// Plain floor cells, the walkable area the maze's population is sized to.
    /// Get the number of floor cells.
    /// Time O(values), space O(1).
    int floorCellCount() const;

    /// True when the point is inside solid maze wall, fillets included.
    /// Check the blocks point.
    /// Time O(1), space O(1).
    bool blocksPoint(Vec2 p) const;

    /// True when the point stands on walkable floor (plain or convex corner).
    /// Check whether the point lies on the maze floor.
    /// Time O(1), space O(1).
    bool isFloor(Vec2 p) const;

    /// Line of sight through the maze: true when the segment crosses wall.
    /// Get the blocks line.
    /// Time O(steps), space O(1).
    bool blocksLine(Vec2 a, Vec2 b) const;

    /// Pushes a circle out of the maze walls, sliding along flat faces and
    /// radially around the corner fillets. Iterated, like the tile resolver,
    /// so a corner settles instead of oscillating between its two faces.
    /// Resolve the circle.
    /// Time O(1), space O(1).
    Vec2 resolveCircle(Vec2 position, double radius, bool* collided = nullptr) const;

    /// The centre of the nearest plain floor cell to `p`, searched outward
    /// ring by ring; the entrance when the grid has none. What a body the
    /// resolver cannot free -- one placed deep inside the wall mass -- is
    /// rescued to, the way the tile map rescues to its nearest open tile.
    /// Find the nearest open maze cell.
    /// Time O(radius^3), space O(1) (each ring scans its entire square).
    Vec2 nearestFloor(Vec2 p) const;

  private:
    /// One push-out pass. False when the circle is already clear.
    /// Resolve the once.
    /// Time O(1), space O(1).
    bool resolveOnce(Vec2 position, double radius, Vec2& out) const;
    // Check the cell blocks point.
    // Time O(1), space O(1).
    bool cellBlocksPoint(int gx, int gy, Vec2 world) const;

    std::int64_t day_ = 0;
    MazeBiome biome_ = MazeBiome::Garden;
    int gridDim_ = 0;
    std::vector<std::uint8_t> values_;
    std::vector<std::uint8_t> zones_;
    Vec2 spawn_;
    std::vector<Vec2> bossSpots_;
};

/// The canvas start angle of a rounded-corner cell's quarter-circle fillet,
/// keyed by its corner code's (top, left) bits -- the mapping rrolf's
/// RenderArena.c uses and the TypeScript build's maze-render.ts copied. The
/// arc runs a quarter turn on from here, round the shared corner vertex. One
/// copy, because the world renderer (walls) and the minimap (floors) must
/// bend every corner the same way.
/// Calculate the maze fillet start angle.
/// Time O(1), space O(1).
inline double mazeFilletStartAngle(int cellValue) {
    const int left = (cellValue >> 1) & 1;
    const int top = cellValue & 1;
    if (top == 0 && left == 1) return kPi * 0.5;
    if (top == 1 && left == 1) return kPi;
    if (top == 1 && left == 0) return kPi * 1.5;
    return 0.0;
}

/// The one maze the process is playing today.
///
/// A single shared instance rather than a member of anything, because the
/// reference is a module-level singleton and every part of the game -- wall
/// resolution deep inside Terrain, line of sight, spawning -- asks it the same
/// question about the same day. Built for the current UTC day on first use;
/// the server overrides the day at boot and tells clients which one it picked.
/// Get the current maze.
/// Time O(1), space O(1) (after first use).
const Maze& activeMaze();
// Switch to the maze for the given day.
// Time O(cells), space O(cells) (constant if the day is unchanged).
void setActiveMazeDay(std::int64_t dayNumber);

/// UTC day number, i.e. whole days since the epoch.
/// Get current maze day.
/// Time O(1), space O(1).
std::int64_t currentMazeDay();

// ---------------------------------------------------------------------------
// Authored collision shapes
// ---------------------------------------------------------------------------

/// One collision polygon, in CELL-LOCAL world units: (0,0) is its cell's
/// top-left corner, the cell is kTileSize across, y is down.
///
/// Closed, wound so its signed area is positive, and already turned by its
/// cell's flip bits and scaled from the tileset's tile size onto the cell --
/// see TiledShape. CONCAVE RINGS ARE NORMAL: the authored dirt edges are, and
/// every test here works on them.
///
/// The bounding box is carried rather than recomputed because it is the reject
/// that keeps a query down to a couple of edge tests: a scan of nine cells with
/// two 14-sided rings each is 250 edges if you test them all and a handful if
/// you look at the boxes first.
struct CollisionShape {
    std::vector<Vec2> points;
    Rect bounds;
    /// True when the ring IS its bounding box -- an axis-aligned rectangle,
    /// which 29 of the shipped tileset's 40 shapes are, the whole-cell fallback
    /// included. Containment is then the box test the reject has already done,
    /// so the ring is never walked; it is the reason a point test against a
    /// map floored with plain dirt costs about what the old array read cost.
    /// Every one of the eight orientations takes an axis-aligned rectangle to
    /// another one, so this survives the transform.
    bool rectangle = false;
};

/// The shapes ONE (tile, orientation) pair contributes to a cell.
///
/// Built once per pair the map actually paints on a colliding layer -- at most
/// eight per tile in the tileset, and 86 for the shipped garden -- and shared
/// by every cell that paints it. That is the whole performance story: a
/// polygon is transformed once at load, and a query adds a cell origin to a
/// point rather than rebuilding a ring.
struct CollisionShapeSet {
    std::vector<CollisionShape> shapes;
    Rect bounds; ///< the union of the shapes' boxes, cell-local
};

// ---------------------------------------------------------------------------
// Terrain
// ---------------------------------------------------------------------------

class Terrain {
  public:
    /// What the admin arena's map is built from (shared/game/admin_arena.h):
    /// set by the server, carried by writeMapGrid, rebuilt by the client.
    AdminArenaLayout adminArena;
    /// How far the waves disc reaches now: it grows with each wave. Set by the
    /// server's game of waves, and by the client from its WaveState.
    double wavesRadius = kWavesStartRadius;
    // Get the trial radii.
    // Callback time O(1), space O(1).
    std::array<double, kTrialRealmCount> trialRadii = [] {
        std::array<double, kTrialRealmCount> radii{};
        radii.fill(kTrialArenaRadius);
        return radii;
    }();
    /// The disc of a disc realm (isDiscRealm): the arena's ring, or the waves'
    /// disc as big as it is now.
    /// Render a disc.
    /// Time O(1), space O(1).
    RealmDisc disc(Realm realm) const {
        if (realm == kWavesRealm) return RealmDisc{kWavesCentre, wavesRadius};
        if (isTrialRealm(realm)) {
            return RealmDisc{kWavesCentre,
                             trialRadii[static_cast<std::size_t>(trialRealmIndex(realm))]};
        }
        return RealmDisc{kArenaCentre, kArenaRadius};
    }

    /// Segments the reference's sight test cuts the ray into. Every call site
    /// there goes through the four-argument form, so it is always this.
    static constexpr int kLineOfSightSamples = 20;

    /// How far every blocking tile is grown for the centre-path test below.
    /// A path that only grazes the shared corner of a diagonal wall seam does
    /// cross it, and the graze can be sub-pixel, so the tiles are inflated
    /// rather than the test loosened.
    static constexpr double kCenterPathInflation = 0.5;

    /// A fresh Terrain is all Open: legal, walkable, and useless as a map.
    /// Systems can run against one, which is what tests want.
    ///
    /// The overworld grid starts at the historical size (kTilesPerAxis square)
    /// so a harness that never loads a map gets the world it always did. Every
    /// other world realm starts EMPTY, which reads as solid everywhere: a
    /// realm nobody staged a map for is not somewhere a body can be.
    /// Initialize the terrain.
    /// Time O(1), space O(1).
    Terrain();

    /// Loads a map's collision: the authored SHAPES, and the coarse grid over
    /// them. A map is a Tiled `.tmj` and nothing else; both are DERIVED from
    /// the layers the author painted, by the rule in shared/game/tiled_map.h --
    /// a tile layer whose `has_collision` property is set contributes the
    /// collision shapes of every tile it paints, a layer whose
    /// `negate_collision` property is set takes away what the layers below it
    /// contributed, no other layer contributes anything, and a tile carrying
    /// no shapes contributes nothing anywhere (except on a negating layer,
    /// where it decks its whole cell -- see tiled_map.h for why).
    ///
    /// Prints what that rule resolved to -- which layers collide, which negate
    /// and how many cells each of them cleared, the coarse cell counts, how
    /// many distinct shape sets it built, and a WARNING for any cell on a
    /// colliding layer whose tile has no shapes, for a layer carrying both
    /// properties, for a negating layer that cancelled nothing, and for a
    /// negating tile that covers only part of its cell -- once per
    /// map, because a tick box in the layer panel and a shape nobody drew are
    /// both invisible until somebody walks through a wall, or fails to walk
    /// over a bridge.
    ///
    /// `realm` says WHICH world this map is. Every world realm carries its own
    /// grid with its own dimensions, so a second map need not be the size of
    /// the first -- a corridor level is a hundred tiles across and would
    /// otherwise have to be drawn inside a 200-square sheet of wall.
    ///
    /// WorldMaps::load calls it once per realm the manifest names.
    /// Load terrain from a Tiled map.
    /// Time O(T), space O(S) (including load() and loadTiledMap()).
    bool loadTiledMap(const std::string& path, std::string& errorOut, Realm realm = Realm::Overworld);
    /// The same, from a map already read. WorldMaps::load reads each file once
    /// and hands it to this and to MapData::loadTiled both; `path` only names
    /// the map in errors and in the load report.
    /// Load terrain from a Tiled map.
    /// Time O(layers * bytes + tiles * bytes + T), space O(bytes + S).
    bool loadTiledMap(const TiledMap& map, const std::string& path, std::string& errorOut,
                      Realm realm = Realm::Overworld);

    /// Installs ONE REALM'S AUTHORED SHAPES from a map already read, leaving
    /// the coarse grid exactly as it is.
    ///
    /// THIS IS WHAT THE CLIENT CALLS. A client is handed the coarse grid over
    /// the wire (readMapGrid) and stages the map file itself, so it can build
    /// the same shapes the server did and draw exactly the geometry the server
    /// collides with (the minimap's collision rings); it runs no collision of
    /// its own. The handshake's content hash covers the map's bytes AND its
    /// tileset's -- the shapes are in the tileset -- so the two are known to
    /// be the same geometry, not merely the same map.
    ///
    /// Refuses a map whose dimensions do not match the grid already installed
    /// for the realm, because shapes indexed at the wrong width are a world
    /// sheared diagonally. A refusal leaves the realm on whole-cell collision
    /// from the grid, which is conservative and still playable.
    /// Set the collision shapes.
    /// Time O(T), space O(S) (including buildShapeGrid()).
    bool setCollisionShapes(const TiledMap& map, Realm realm = Realm::Overworld);

    /// setCollisionShapes() straight off a `.tmj` path, for a caller that has
    /// not already read the file.
    /// Load the collision shapes.
    /// Time O(bytes + T), space O(bytes + S) (including load() and setCollisionShapes()).
    bool loadCollisionShapes(const std::string& path, std::string& errorOut,
                             Realm realm = Realm::Overworld);

    /// True when a realm has authored shapes, i.e. when its collision is exact
    /// rather than whole-cell.
    /// Check for the collision shapes.
    /// Time O(1), space O(1).
    bool hasCollisionShapes(Realm realm = Realm::Overworld) const;

    /// How many distinct (tile, orientation) shape sets a realm's store holds,
    /// and how many cells reference at least one. What the load report prints,
    /// and what a test asserts the sharing on.
    /// Get the number of collision shape sets.
    /// Time O(1), space O(1).
    int collisionShapeSetCount(Realm realm = Realm::Overworld) const;
    // Get the number of collision shape cells.
    // Time O(1), space O(1).
    int collisionShapeCellCount(Realm realm = Realm::Overworld) const;

    /// How many cells a `negate_collision` layer actually took collision away
    /// from when the store was built -- a deck over open ground clears nothing
    /// and counts for nothing here. The 14 bridge cells of the shipped garden.
    /// Get the number of collision decked cells.
    /// Time O(1), space O(1).
    int collisionDeckedCellCount(Realm realm = Realm::Overworld) const;

    /// One ring of a cell's authored collision, as a query sees it.
    ///
    /// `points` is the ring in the CELL-LOCAL units of the cell that owns the
    /// geometry, and `origin` is where those units are measured from in world
    /// space: a vertex is points[i] + origin whatever cell the ring was filed
    /// under. `ownCell` is false in the one case where those two cells differ
    /// -- a shape drawn past its tile's edge is filed in every cell it reaches
    /// (see ShapeGrid) -- so a caller that walks the whole grid can draw each
    /// ring once instead of once per cell it touches.
    ///
    /// The pointer is into the realm's shape store: it is valid until that
    /// realm's shapes are replaced or dropped, which is the same lifetime the
    /// collision queries themselves run inside.
    struct CellCollisionRing {
        const std::vector<Vec2>* points = nullptr;
        Vec2 origin{0.0, 0.0};
        std::uint8_t layer = 0;
        bool water = false;
        bool ownCell = true;
    };

    /// The authored rings filed under one cell, appended to `out` (cleared
    /// first) in LAYER ORDER, bottom first -- the same refs, in the same
    /// order, that blocked() and resolveWall() walk for that cell. There is no
    /// second copy of the geometry anywhere: this hands back the store.
    ///
    /// EMPTY for a cell with no authored shapes, including one whose coarse
    /// Tile blocks. That is not an omission: a shape-less blocking cell is
    /// collided with as its whole 256-unit square (see the cell tests below),
    /// and a caller that draws geometry has to draw that square itself rather
    /// than be handed a ring the store does not hold.
    ///
    /// For DRAWING and for inspection. Nothing in the collision path calls it:
    /// the queries walk the refs in place, and an out-parameter vector has no
    /// business in a per-tick test.
    /// Look up the collision rings at the given position.
    /// Time O(items * shapes + T), space O(items * shapes + S) (including cellShapes()).
    void collisionRingsAt(int tx, int ty, Realm realm, std::vector<CellCollisionRing>& out) const;

    /// The furthest any of a realm's shapes reaches outside the cell it was
    /// painted in, in world units. Zero for a tileset whose shapes were all
    /// drawn inside their tiles; the load report says it when it is not,
    /// because a vertex nudged past a tile edge is invisible in Tiled.
    /// Get the collision overhang units.
    /// Time O(1), space O(1).
    double collisionOverhangUnits(Realm realm = Realm::Overworld) const;

    /// Drops a realm's shapes, putting it back on whole-cell collision.
    /// Clear the collision shapes.
    /// Time O(1), space O(1).
    void clearCollisionShapes(Realm realm);

    /// Replaces one realm's grid with an authoritative network copy.
    ///
    /// The dimensions travel WITH the tiles: a client is told the shape of the
    /// map it is being dropped into, because a grid interpreted at the wrong
    /// width is a world sheared diagonally.
    ///
    /// Keeps the realm's authored shapes when the dimensions match and DROPS
    /// them when they do not: a store indexed at the old width describes a
    /// different map. So a client may install the wire grid and its own shapes
    /// in either order.
    /// Set the tiles.
    /// Time O(items + T), space O(items + S).
    bool setTiles(const std::vector<std::uint8_t>& tiles, int cols, int rows,
                  Realm realm = Realm::Overworld);

    /// True when a realm has a grid installed. The arena and the maze never
    /// do -- they answer for themselves -- so this asks only about maps.
    /// Check whether the realm has a map.
    /// Time O(1), space O(1).
    bool hasMap(Realm realm) const;

    // -- reads --------------------------------------------------------------

    /// Off the grid -- and every tile of a realm with no map -- reads as Solid,
    /// which is what keeps a body inside a map whatever its dimensions are.
    /// Look up the tile at the requested position.
    /// Time O(T), space O(S) (including endlessTile()).
    Tile atTile(int tx, int ty, Realm realm = Realm::Overworld) const {
        const Grid& g = grid(realm);
        if (!g.contains(tx, ty)) return Tile::Solid;
        // An endless realm's grid has its dimensions and no tiles: its chunks do.
        if (g.tiles.empty()) return endlessTile(tx, ty, realm);
        return static_cast<Tile>(
            g.tiles[static_cast<std::size_t>(ty) * static_cast<std::size_t>(g.cols) +
                    static_cast<std::size_t>(tx)]);
    }

    // Look up an entry by index.
    // Time O(T), space O(S) (including atTile()).
    Tile at(Vec2 p, Realm realm = Realm::Overworld) const {
        p -= lapOffset(p, realm);
        return atTile(toTileCoord(p.x), toTileCoord(p.y), realm);
    }

    /// A realm's grid dimensions, in tiles. Zero for the arena, the maze and
    /// any realm no map was staged for.
    /// Get the tile columns.
    /// Time O(1), space O(1).
    int tileCols(Realm realm = Realm::Overworld) const { return grid(realm).cols; }
    // Get the tile rows.
    // Time O(1), space O(1).
    int tileRows(Realm realm = Realm::Overworld) const { return grid(realm).rows; }
    /// The first tile on each axis: 0 for every realm but an endless one, whose
    /// tiles run as far negative as positive (shared/game/generated_map.h). One
    /// that repeats has no first tile: every index there is reads as ground.
    /// Get the tile minimum x.
    /// Time O(1), space O(1).
    int tileMinX(Realm realm = Realm::Overworld) const {
        return grid(realm).repeats ? -kTileCoordLimit : grid(realm).x0;
    }
    // Get the tile minimum y.
    // Time O(1), space O(1).
    int tileMinY(Realm realm = Realm::Overworld) const {
        return grid(realm).repeats ? -kTileCoordLimit : grid(realm).y0;
    }
    /// The last tile on each axis.
    /// Get the tile maximum x.
    /// Time O(1), space O(1).
    int tileMaxX(Realm realm = Realm::Overworld) const {
        return grid(realm).repeats ? kTileCoordLimit : grid(realm).x0 + grid(realm).cols - 1;
    }
    // Get the tile maximum y.
    // Time O(1), space O(1).
    int tileMaxY(Realm realm = Realm::Overworld) const {
        return grid(realm).repeats ? kTileCoordLimit : grid(realm).y0 + grid(realm).rows - 1;
    }

    /// Whether a point is inside something solid, in the given realm.
    ///
    /// Overworld: a blocking shape. Maze: wall, fillets included -- the
    /// reference's wander probe saw open ground there because its wall grid
    /// simply had no entry, and the maze here answers for itself instead.
    /// Arena: outside the ring, which is the arena's one wall.
    /// EXACT against the authored shapes: a point is blocked when it is inside
    /// one of them, not when its cell holds one. Falls back to the cell's
    /// coarse Tile where a realm has no shapes.
    /// Check whether the terrain blocks this position.
    /// Time O(T), space O(S) (including blockingLayerAt()).
    bool blocked(Vec2 p, Realm realm) const;

    /// Water slows; only a tile map has any. Exact too: the point must be
    /// inside a water-tagged SHAPE, and the topmost shape containing it decides,
    /// so a bridge tile drawn over a pond is not water -- neither when the
    /// bridge is a blocking layer above it nor when it is a `negate_collision`
    /// deck, which leaves nothing there to be water at all.
    /// Check whether the point lies in water.
    /// Time O(T), space O(S) (including blockingLayerAt()).
    bool inWater(Vec2 p, Realm realm) const;

    // -- realm geometry -------------------------------------------------------

    /// The size of the rectangle a realm's coordinates span.
    ///
    /// A member rather than a static now: the arena and the maze are fixed
    /// shapes the class can answer for on its own, but a world map's extent is
    /// whatever the file said, so the answer belongs to the loaded Terrain.
    /// Measured from realmBounds()'s corner, which is (0, 0) for every realm
    /// but an endless one.
    /// Measure the width and height of a realm.
    /// Time O(1), space O(1).
    Vec2 realmExtent(Realm realm) const;

    /// The rectangle itself. An endless realm's ground has none -- it repeats
    /// for ever -- so its rectangle is every place a position can say:
    /// kEndlessHorizon each way from (0, 0) (shared/game/generated_map.h). Its
    /// realmExtent() is one copy of it. Not what decides where somebody may be
    /// sent there: anywhere is (settled).
    /// Get the bounds of a realm.
    /// Time O(1), space O(1).
    Rect realmBounds(Realm realm) const;

    /// True when the realm's ground repeats for ever, so no place is outside.
    /// Time O(1), space O(1).
    bool repeats(Realm realm) const;
    /// Where a body sent to `p` is put down: `p`, except very far out in a
    /// repeating realm, where it is the same place in a nearer copy
    /// (endlessSettled).
    /// Time O(1), space O(1).
    Vec2 settled(Vec2 p, Realm realm) const;

    /// The longer axis of realmExtent(). What the broadphase sizes a square
    /// layer to.
    /// Get the longest side of a realm.
    /// Time O(1), space O(1).
    double realmSize(Realm realm) const;

    /// Keeps a body of `radius` inside its realm: the map rectangle, the
    /// arena ring, or the maze square. The reference's PVP clamp
    /// (src/server/playerState.ts:1989) is the arena case.
    /// Keep a body within the realm.
    /// Time O(1), space O(1).
    Vec2 clampInside(Vec2 p, double radius, Realm realm) const;

    /// Where a camera following `target` is centred: on the target, always. It
    /// does not stop at a side of the map, nor sit in the middle of a map
    /// narrower than the screen, whatever the zoom.
    ///
    /// Both sides ask this. The client draws from it, and the server streams,
    /// spawns and aims around the same box.
    Vec2 cameraCentre(Vec2 target, Vec2 viewport, Realm realm) const;

    /// True when a point has left its realm's playable area altogether. What
    /// the loot system asks about a drop the resolver could not save.
    /// Check whether the terrain is outside.
    /// Time O(T), space O(S) (including blocked()).
    bool outside(Vec2 p, Realm realm) const;

    /// Which of the nine sections a point is in, or -1 outside the map.
    ///
    /// The section grid is a fixed nine-square of names and ground colours:
    /// which colour the maze's ground borrows, plus the overworld-only /biome
    /// census and whether a boss announcement says it spawned "somewhere".
    /// What lives where is a mob group's business (MobGroup, config.h), not a
    /// corner of the map's.
    /// Look up the section at the given position.
    /// Time O(1), space O(1).
    int sectionAt(Vec2 p) const { return flix::sectionAt(p); }
    // Get the section of tile.
    // Time O(1), space O(1).
    int sectionOfTile(int tx, int ty) const { return flix::sectionAt(tileCenter(tx, ty)); }

    /// A realm's fallback standing point, for a caller with nowhere better to
    /// go: the open cell nearest the map's middle (the middle itself when every
    /// cell holds a shape). Players are placed by the map's doors; see
    /// setTiles().
    /// Find the spawn point for a realm.
    /// Time O(1), space O(1).
    Vec2 spawnPoint(Realm realm = Realm::Overworld) const;

    // -- collision ----------------------------------------------------------

    /// What one wall resolution did, field for field with the reference's
    /// resolveEntityWallCollisions return value.
    struct WallResolution {
        Vec2 position;           ///< the corrected centre
        bool collided = false;   ///< at least one pass had to push
        bool unresolved = false; ///< four passes ended still overlapping
    };

    /// The reference's resolveEntityWallCollisions, exactly: four push-out
    /// passes and one residual check, and nothing else. A centre the passes
    /// cannot untangle is REPORTED, never relocated.
    ///
    /// The push is against the authored SHAPES. For each one the circle
    /// overlaps: the closest point on the ring is found; a centre inside the
    /// ring is ejected along the shortest way out, a centre outside it but
    /// within the radius is pushed back along the outward normal, and either
    /// way it ends up exactly radius + epsilon clear of that closest point.
    /// Against a full-cell rectangle that is arithmetically the same
    /// least-penetration ejection this function has always done.
    ///
    /// This is the entry point a movement step has to use, because `unresolved`
    /// is the signal the reference refuses on: accepting a still-overlapping
    /// result lets per-tile least-penetration ejection flip to a tile's far
    /// face and ratchet the body through the wall over a few ticks.
    /// resolveCircle() below cannot report it -- by the time it returns, it has
    /// already moved the body somewhere the caller did not ask for.
    ///
    /// Inside the maze `unresolved` is always false, as it is in the reference:
    /// the maze resolver's result type has no such field, so a caller that
    /// refuses unresolved output never refuses a maze wall.
    /// Resolve the wall.
    /// Time O(T), space O(S) (including findCollision()).
    WallResolution resolveWall(Vec2 position, double radius, Realm realm) const;

    /// Pushes a circle out of every solid tile it overlaps and returns the
    /// corrected centre, RESCUING a centre the four passes could not untangle
    /// by ejecting it to the nearest open tile.
    ///
    /// That rescue is not in the reference, and it is why this is the wrong
    /// call for movement -- see resolveWall() above. It exists for the callers
    /// that are PLACING a body rather than moving one (spawners, drops, admin
    /// teleports): they hand over a point that may be deep inside geometry and
    /// need a usable one back, where a movement step needs the truth.
    ///
    /// Robust by construction rather than by contract: absurd radii are
    /// clamped and non-finite input is replaced rather than propagated. Bad
    /// input upstream costs the caller a shove, never the tick.
    /// Resolve the circle.
    /// Time O(T), space O(S) (including resolveWall() and nearestFloor()).
    Vec2 resolveCircle(Vec2 position, double radius, Realm realm) const;

    /// True when the segment crosses any blocking SHAPE. A DDA walk over the
    /// cells, testing the shapes of each: no allocation, and bounded even for
    /// nonsense endpoints.
    ///
    /// This is the EXACT swept test, and it is not interchangeable with
    /// hasLineOfSight() below -- the reference's sight test samples, and a
    /// sparse sample steps over a wall an exact walk stops at. Use this only
    /// where the question really is "does this segment touch solid".
    /// Check whether the segment is blocked.
    /// Time O(T), space O(S) (including blocksLine()).
    bool segmentBlocked(Vec2 a, Vec2 b, Realm realm) const;

    /// True when the straight path between two entity CENTRES touches any
    /// blocking shape, every shape grown by `eps` first.
    ///
    /// Neither a swept body test nor a sight test: this is the containment
    /// guard the reference's movement step runs on the resolver's own output.
    /// A push-out is free to choose a tile's far face, and committing one that
    /// carries the centre across solid is how a body ends up on the other side
    /// of a wall in a single tick; asking whether the centre's path crossed
    /// anything is what catches it.
    ///
    /// Off-grid tiles are air here, exactly as in the reference's scan, so a
    /// path outside the map crosses nothing. A tile question, so it is asked
    /// of the overworld only: the maze and the arena have no tiles.
    /// Check the segment touches blocking tile.
    /// Time O(rows * columns + T), space O(S) (including cellTouchesSegment()).
    bool segmentTouchesBlockingTile(Vec2 a, Vec2 b, double eps = kCenterPathInflation,
                                    Realm realm = Realm::Overworld) const;

    /// The reference's sight test, sample for sample: endpoints closer than
    /// ten units always see each other, and otherwise 21 evenly spaced points
    /// are tested and nothing between them is. Sampling is what mob targeting
    /// and the wander probe ask, so its blind spots are part of the behaviour
    /// -- a mob that can shoot across the corner of a wall does so because the
    /// samples fell either side of it, and matching that is the point.
    ///
    /// Outside the grid reads as AIR here, not as wall: the reference's grid
    /// simply has no entry there, so a ray leaving the map is never blocked by
    /// having left it.
    /// Check for the line of sight.
    /// Time O(samples + T), space O(S) (including blocksLine() and blockingLayerAt()).
    bool hasLineOfSight(Vec2 a, Vec2 b, Realm realm, int sampleCount = kLineOfSightSamples) const;

    /// A walkable point within `radius` of `around`. Falls back to the nearest
    /// open tile, so it always returns something a body can stand in.
    /// Find the open spawn.
    /// Time O(T), space O(S) (including blocked() and resolveCircle()).
    Vec2 findOpenSpawn(Rng& rng, Vec2 around, double radius, Realm realm) const;

    /// The nearest tile a body can stand in, searched outward from `p`. False
    /// when everything within the search bound is solid. The tile is given in
    /// the copy of a repeating world round the origin; nearestOpenPoint() is
    /// the middle of it where `p` is.
    /// Find the closest walkable tile.
    /// Time O(tiles), space O(tiles).
    bool nearestOpenTile(Vec2 p, int& outTx, int& outTy, Realm realm = Realm::Overworld) const;
    // Find the middle of the closest walkable tile.
    // Time O(tiles), space O(tiles).
    bool nearestOpenPoint(Vec2 p, Vec2& out, Realm realm) const;

    // -- endless realms -----------------------------------------------------
    //
    // An ENDLESS realm (shared/game/generated_map.h) has no grid of its own:
    // it is held as 48x48-tile chunks its world bakes
    // when they are first asked about, and it repeats every kEndlessTiles: each
    // query is answered in the copy round (0, 0) and moved back (lapOffset). Every query above answers it exactly as
    // it answers a map -- each cell's own authored shapes -- through the chunk
    // the cell is in. A chunk nobody has streamed in is baked on the spot;
    // streamChunks() is what keeps that off the hot path and memory bounded.

    /// How many streaming passes (ticks) a chunk nobody is near stays resident
    /// after the last query that read it: about five seconds. Whatever keeps
    /// thinking out there -- a boss, which lives wherever it stands, or a band
    /// waiting out its sleep grace after its flower teleported away -- reads
    /// its chunk every tick, and evicting by distance alone baked that chunk
    /// again on every one of them.
    static constexpr std::uint64_t kEndlessIdlePasses = 150;

    /// Makes `realm` endless, its chunks baked by `world`; null makes it an
    /// empty realm again. Drops whatever grid or chunks it held. `reachTiles`
    /// bounds it to a square that many tiles each way from (0, 0) -- the
    /// Custom mode's (kCustomReachTiles) -- and 0, the default, is the whole
    /// endless realm, which has no bound.
    /// Set the endless world.
    /// Time O(1), space O(1).
    void setEndlessWorld(Realm realm, std::shared_ptr<GeneratedWorld> world, int reachTiles = 0);
    // Check whether the terrain is endless.
    // Time O(1), space O(1).
    bool isEndless(Realm realm) const;
    // Get the endless world.
    // Time O(1), space O(1).
    const std::shared_ptr<GeneratedWorld>& endlessWorld(Realm realm) const;

    /// One streaming pass, called once a tick: forgets the resident chunks
    /// further than `keepChunks` (on either axis) from every point in
    /// `around` that no query has touched for kEndlessIdlePasses passes, then
    /// bakes up to `budget` of the missing ones within `radiusChunks` of the
    /// points, nearest first. Returns how many it baked. Nothing for a realm
    /// that is not endless.
    /// Load nearby terrain chunks and drop distant ones.
    /// Time O(observers * resident + requests log requests + T), space O(requests + newChunks + S).
    /// Including chunk generation.
    int streamChunks(Realm realm, const std::vector<Vec2>& around, int radiusChunks, int keepChunks,
                     int budget);
    // Get the number of resident chunks.
    // Time O(1), space O(1).
    int residentChunkCount(Realm realm) const;
    /// How many chunks this realm has baked since it was made endless.
    /// Get the number of endless bakes.
    /// Time O(1), space O(1).
    std::uint64_t endlessBakeCount(Realm realm) const;

    // -- statistics ---------------------------------------------------------

    /// Open tile count, for tests and map statistics.
    /// Open the tile count.
    /// Time O(tiles), space O(1).
    int openTileCount(Realm realm = Realm::Overworld) const;

    // -- authoring ----------------------------------------------------------
    //
    // Direct writes, for tests and for any future map editor. They do not
    // re-verify connectivity: a caller that walls off a region owns the
    // consequences.

    // Change one terrain tile.
    // Time O(1), space O(1).
    void setTile(int tx, int ty, Tile t, Realm realm = Realm::Overworld);
    // Fill the terrain grid.
    // Time O(tiles), space O(1).
    void fill(Tile t, Realm realm = Realm::Overworld);

    // -- grid geometry ------------------------------------------------------

    /// Tile index for a world coordinate. Clamped before the cast: a runaway
    /// coordinate (1e30 from a bad teleport) would otherwise be undefined
    /// behaviour here and an unbounded loop in every caller that walks tiles.
    /// Convert the value to tile coord.
    /// Time O(1), space O(1).
    static int toTileCoord(double world) {
        const double t = std::floor(world / kTileSize);
        // Written as a failed > test so NaN takes this branch too.
        if (!(t > -kTileCoordLimit)) return -kTileCoordLimit;
        if (t > kTileCoordLimit) return kTileCoordLimit;
        return static_cast<int>(t);
    }

    // Get the tile center.
    // Time O(1), space O(1).
    static Vec2 tileCenter(int tx, int ty) { return {(tx + 0.5) * kTileSize, (ty + 0.5) * kTileSize}; }

    // Get the tile rectangle.
    // Time O(1), space O(1).
    static Rect tileRect(int tx, int ty) {
        return {tx * kTileSize, ty * kTileSize, kTileSize, kTileSize};
    }

    /// Raw row-major grid, one byte per tile, for the renderer and for the
    /// wire. `tileCols`/`tileRows` above say how to read it.
    /// Get the tiles.
    /// Time O(1), space O(1).
    const std::uint8_t* tiles(Realm realm = Realm::Overworld) const { return grid(realm).tiles.data(); }
    // Get the tile count.
    // Time O(1), space O(1).
    std::size_t tileCount(Realm realm = Realm::Overworld) const { return grid(realm).tiles.size(); }

  private:
    // Wide enough for one copy of an endless realm (shared/game/generated_map.h)
    // and nine million tiles past it either way, further than any query looks.
    static constexpr int kTileCoordLimit = 1 << 30;

    /// Beyond four tiles a circle spans more geometry than a push-out can
    /// meaningfully resolve, and the scan cost grows quadratically. Nothing in
    /// the game is this big; the clamp exists so nothing can be.
    static constexpr double kMaxResolveRadius = kTileSize * 4.0;

    /// Overlaps against several tiles fight each other, so the push is
    /// iterated. Four passes settles every concave corner the grid can make;
    /// the cap is what makes a wedge the circle cannot fit into terminate.
    static constexpr int kResolvePasses = 4;

    /// A DDA long enough to cross the widest map twice. Past that the segment
    /// is nonsense and reporting it blocked is the conservative answer.
    ///
    /// Sized off the LARGEST grid a map may have rather than off the one being
    /// walked, so the bound is a constant and the loop needs no per-call
    /// arithmetic; a small map simply reaches its far edge long before it.
    static constexpr int kMaxSegmentSteps = 2 * kMaxTilesPerAxis + 8;

    static constexpr int kNearestOpenSearchTiles = 24;

    /// One realm's authored collision shapes, beside its coarse grid.
    ///
    /// Cell -> shapes goes through `firstRef`, a prefix table of cols*rows + 1
    /// offsets into `refs`: the refs of cell i are refs[firstRef[i]] up to
    /// firstRef[i + 1], in LAYER ORDER, bottom first. A cell with no blocking
    /// shape has no refs, which is one subtraction to find out -- the same cost
    /// as the Tile read it replaces.
    ///
    /// A shape is listed in EVERY cell it touches, not only the one its tile
    /// was painted in (shapeReach). Tiled lets an author drag a collision shape
    /// past the tile's edge, and a turn can sweep one clean into the next cell;
    /// fanning the ref out at build time is what lets every query ask ONE cell
    /// and be right. The alternative -- scanning a ring of neighbours in case
    /// some shape overhangs -- cost a measured 2-4x on blocked(), resolveWall()
    /// and the sight test for a shipped map whose worst overhang is 0.39 units,
    /// because a whole 256-unit ring is the smallest ring there is.
    struct ShapeGrid {
        /// One layer's contribution to one cell: which shape set, which layer
        /// it came from (bottom is 0, so the largest wins a kind dispute),
        /// whether that tile is water-tagged, and WHERE THE SHAPE'S OWN CELL IS
        /// relative to the cell this ref is filed under.
        ///
        /// `dx`/`dy` are zero for all but a shape that leaves its tile, and
        /// they are what the shape's points are measured from: a ref's geometry
        /// lives in the coordinates of cell (tx + dx, ty + dy).
        struct Ref {
            std::uint32_t set = 0;
            std::int16_t dx = 0;
            std::int16_t dy = 0;
            std::uint8_t layer = 0;
            bool water = false;
            /// This ref REMOVES collision rather than adding it: it is the
            /// geometry of a `negate_collision` tile, and a blocking ref at a
            /// LOWER layer does not count anywhere inside it.
            ///
            /// Only ever set for a negating tile whose own shapes cover PART
            /// of its cell. Every WHOLE-cell deck -- a negating tile with no
            /// shapes, which is the ordinary bridge, and one whose shapes
            /// cover the cell (tileDecksWholeCell) -- is resolved at load
            /// instead: the refs it cancels are never filed, so no query pays
            /// for it and no consumer can disagree. See setCollisionShapes.
            ///
            /// A PARTIAL deck is the one half-supported authoring case, and
            /// the load report warns about it by name. It reaches the POINT
            /// tests -- blocked(), inWater(), resolveWall()/resolveCircle()
            /// through cellLayerAt, hasLineOfSight -- and NOTHING ELSE: the
            /// coarse Tile grid keeps the cell blocked, so the minimap, the
            /// bots' flow field, spawn placement, the wire and the swept
            /// segment tests all still see the geometry underneath, and a body
            /// whose radius overlaps the un-negated part cannot necessarily
            /// reach the plank. Cancelling half a cell properly means
            /// subtracting one authored ring from another, which nothing here
            /// does; the author's fix is to give the deck tile a whole-tile
            /// shape or no shape at all.
            bool negates = false;
        };
        int cols = 0;
        int rows = 0;
        std::vector<CollisionShapeSet> sets;
        std::vector<Ref> refs;
        std::vector<std::uint32_t> firstRef;
        int cellsWithShapes = 0;
        /// Cells a `negate_collision` layer actually took collision away
        /// from: cells where a deck above dropped a lower layer's refs when
        /// the store was built. What the load report prints. A deck painted
        /// over open ground clears nothing and is counted nowhere, which is
        /// the point of the warning the report prints beside this.
        int deckedCells = 0;
        /// True when any ref in this store negates. False for every map that
        /// has no partially-decked cell -- which is every shipped map -- and
        /// it is what keeps the negation pre-pass out of the query path there.
        bool negating = false;
        /// The furthest any shape reaches outside its own cell, in world units.
        /// Reported at load so an author who nudged a vertex past a tile edge
        /// can see it; nothing in a query reads it, because the fan-out above
        /// already put the shape in every cell it touches.
        double overhangUnits = 0.0;
        // Check whether the shape grid is empty.
        // Time O(1), space O(1).
        bool empty() const { return cols <= 0 || rows <= 0 || refs.empty(); }
    };

    /// One world realm's tile grid.
    ///
    /// `cols`/`rows` are the map's own dimensions, so two realms may be
    /// different shapes. An EMPTY grid (both zero) is a realm nothing was
    /// staged for: every read off it is Solid, so no body can be there and no
    /// query has to special-case it.
    struct Grid {
        int cols = 0;
        int rows = 0;
        /// The first tile on each axis: negative for an endless realm only.
        int x0 = 0;
        int y0 = 0;
        /// An endless realm with no bound: cols x rows from (x0, y0) is one
        /// copy of a ground that goes on for ever.
        bool repeats = false;
        // Check whether the grid contains the requested value.
        // Time O(1), space O(1).
        bool contains(int tx, int ty) const {
            return repeats ||
                   (static_cast<std::int64_t>(tx) - x0 >= 0 &&
                    static_cast<std::int64_t>(tx) - x0 < cols &&
                    static_cast<std::int64_t>(ty) - y0 >= 0 && static_cast<std::int64_t>(ty) - y0 < rows);
        }
        std::vector<std::uint8_t> tiles;
        /// Where spawnPoint() stands, as a tile index: the open cell nearest
        /// the middle of the map.
        int spawnTile = 0;
    };

    // Look up the terrain grid for a realm.
    // Time O(1), space O(1).
    Grid& grid(Realm realm) { return grids_[realmIndex(realm)]; }
    // Look up the terrain grid for a realm.
    // Time O(1), space O(1).
    const Grid& grid(Realm realm) const { return grids_[realmIndex(realm)]; }

    /// What to take off `p` for its tile to have an index: whole copies of a
    /// repeating realm, nothing anywhere else.
    /// Time O(1), space O(1).
    Vec2 lapOffset(Vec2 p, Realm realm) const;

    // Get the shape grid.
    // Time O(1), space O(1).
    ShapeGrid& shapeGrid(Realm realm) { return shapes_[realmIndex(realm)]; }
    // Get the shape grid.
    // Time O(1), space O(1).
    const ShapeGrid& shapeGrid(Realm realm) const { return shapes_[realmIndex(realm)]; }

    // -- the exact tests, one cell at a time --------------------------------
    //
    // Each takes the cell it is asked about and answers from that cell's
    // authored shapes, falling back to the whole 256-unit square when the cell
    // has none but its coarse Tile is Solid. That fallback is what keeps a grid
    // a test wrote with setTile(), and a client with no map file, working.
    //
    // The callers pass IN-GRID cells only; what a point off the grid is (wall
    // for gameplay, air for the sight test) is the caller's rule, not a cell's.

    /// The topmost colliding layer whose shape contains `p`, or -1 when nothing
    /// there does; `water` is that layer's kind. A layer cancelled at `p` by a
    /// negating shape above it does not count (ShapeGrid::Ref::negates).
    /// Look up the cell layer at the given position.
    /// Time O(items * shapes + T), space O(S).
    int cellLayerAt(int tx, int ty, Vec2 p, Realm realm, bool& water) const;

    /// True when the segment touches any of the cell's shapes, each grown by
    /// `eps`.
    /// Check the cell touches segment.
    /// Time O(items * shapes + T), space O(S).
    bool cellTouchesSegment(int tx, int ty, Vec2 a, Vec2 b, double eps, Realm realm) const;

    /// Where this cell's shapes push a circle to, and whether the push came off
    /// a face rather than a corner. False when the circle is clear of the cell.
    /// Check the cell push circle.
    /// Time O(items * shapes + T), space O(S).
    bool cellPushCircle(int tx, int ty, Vec2 p, double radius, Realm realm, Vec2& pushed,
                        bool& flat) const;

    /// The topmost layer whose shape contains `p`, over every cell that could
    /// reach it, or -1. `outsideBlocks` is what a point off the grid means:
    /// Wall for every gameplay query, which is what closes the world, and AIR
    /// for hasLineOfSight(), whose reference has no grid entry out there.
    /// Look up the blocking layer at the given position.
    /// Time O(T), space O(S) (including cellLayerAt()).
    int blockingLayerAt(Vec2 p, Realm realm, bool& water, bool outsideBlocks = true) const;

    /// The cell whose geometry the next push-out pass should act on, and where
    /// it puts the centre. A face hit wins over a corner hit, so a body sliding
    /// along a wall is pushed straight off the face it is touching and never
    /// off the seam between two cells of it.
    struct ShapeCollision {
        Vec2 position;
        bool flat = false;
    };
    // Find the collision.
    // Time O(items^2 + T), space O(S) (including cellPushCircle()).
    std::optional<ShapeCollision> findCollision(Vec2 position, double radius, Realm realm) const;

    // Look up the index in the terrain.
    // Time O(1), space O(1).
    int index(const Grid& g, int tx, int ty) const { return ty * g.cols + tx; }

    /// The shape store answering for cell (tx, ty), and the cell's index in
    /// it; a null store when the cell is on whole-cell collision.
    struct CellShapes {
        const ShapeGrid* store = nullptr;
        std::size_t cell = 0;
    };
    // Get the cell shapes.
    // Time O(T), space O(S) (including endlessChunk()).
    CellShapes cellShapes(int tx, int ty, Realm realm) const;

    /// Files `map`'s authored shapes into `store`, sized to the map.
    /// Index the collision shapes by cell.
    /// Time O(n^2 + T), space O(items + S).
    static void buildShapeGrid(const TiledMap& map, ShapeGrid& store);

    /// One chunk of an endless realm: a map's grid and shape store, 48 square.
    struct EndlessChunk {
        Grid grid;
        ShapeGrid shapes;
        /// The streaming pass of the last query that read this chunk.
        std::uint64_t usedPass = 0;
    };
    struct Endless {
        std::shared_ptr<GeneratedWorld> world;
        std::unordered_map<std::uint64_t, std::unique_ptr<EndlessChunk>> chunks;
        /// The chunk the last lookup found: nearly every run of queries is
        /// about one place.
        std::uint64_t lastKey = ~0ull;
        EndlessChunk* last = nullptr;
        /// streamChunks() calls so far, the clock usedPass is read against.
        std::uint64_t pass = 0;
        /// Chunks baked, streamed or on the spot.
        std::uint64_t bakes = 0;
    };
    /// The chunk holding tile (tx, ty), baked if it was not; null off the realm.
    /// Get the endless chunk.
    /// Time O(bytes + T), space O(S) (including bakeChunk() and buildShapeGrid()).
    const EndlessChunk* endlessChunk(Realm realm, int tx, int ty) const;
    // Get the endless tile.
    // Time O(T), space O(S) (including endlessChunk()).
    Tile endlessTile(int tx, int ty, Realm realm) const;
    // Get the passable index.
    // Time O(1), space O(1).
    bool passableIndex(const Grid& g, int i) const {
        return !tileBlocks(static_cast<Tile>(g.tiles[static_cast<std::size_t>(i)]));
    }

    /// Installs a grid of `cols` x `rows`, rejecting a shape the engine cannot
    /// hold or a tile it has no Tile for. Shared by every loader and by the
    /// wire.
    /// Install the terrain for a realm.
    /// Time O(tiles), space O(1).
    bool install(Realm realm, std::vector<std::uint8_t> tiles, int cols, int rows);

    /// One grid per realm. The arena's and the maze's slots stay empty: those
    /// two realms are geometry, not tiles, and every query dispatches to them
    /// before it ever looks in here.
    std::array<Grid, kMaxRealms> grids_;
    /// One shape store per realm, empty until a map is loaded into it. The
    /// maze and the arena never have one -- they are geometry of their own.
    std::array<ShapeGrid, kMaxRealms> shapes_;
    /// Per realm: its chunks, when it is endless. Mutable because a query is
    /// what bakes a chunk nobody streamed in.
    mutable std::array<Endless, kMaxRealms> endless_;
};

// ---------------------------------------------------------------------------
// The tile run-length encoding
// ---------------------------------------------------------------------------
//
// The format a tile grid travels over the wire in.
//
// A run is a header byte, an optional two-byte extension, then the value:
//
//   header = (count << 1) | extended     count 0..127
//   if extended: count += (hi << 8) | lo
//   value
//
// A raw grid is a byte per tile, which for a 512-square map is a quarter of a
// megabyte -- far past the socket's backpressure ceiling. Maps are
// overwhelmingly long runs of the same tile, so this costs a few hundred bytes
// instead.

/// Encodes a row-major grid. Never fails: every byte value encodes.
/// Compress runs of matching tiles.
/// Time O(tiles), space O(tiles).
std::vector<std::uint8_t> encodeTileRle(const std::vector<std::uint8_t>& tiles);

/// Decodes one, refusing a stream that does not yield exactly `expected`
/// values or that carries a value past `maxValue` -- by default, one the
/// engine has no Tile for.
/// Expand tile runs into a grid.
/// Time O(tiles), space O(tiles).
bool decodeTileRle(const std::uint8_t* data, std::size_t size, std::size_t expected,
                   std::vector<std::uint8_t>& out, std::string& errorOut,
                   std::uint8_t maxValue = static_cast<std::uint8_t>(Tile::Solid));

/// Writes one realm's grid in the wire's MapGrid shape (net/protocol.h).
/// Write the terrain grid to the packet.
/// Time O(bytes + tiles), space O(bytes + tiles).
void writeMapGrid(ByteWriter& out, const Terrain& terrain, Realm realm);

/// Reads one back and installs it. `realmOut` is the realm it named; false
/// means the payload was malformed and nothing was installed.
/// Read the terrain grid from the packet.
/// Time O(items + bytes + T), space O(bytes + items + S) (including decodeTileRle() and setTiles()).
bool readMapGrid(ByteReader& in, Terrain& terrain, Realm& realmOut, std::string& errorOut);

} // namespace flix
