// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"
#include "client/ui/admin_arena_editor.h"
#include "client/render/sprites.h"
#include "client/render/world_renderer.h"
#include "client/world_view.h"
#include "render_rig.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "shared/core/json.h"
#include "shared/game/admin_arena.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"
#include "shared/game/map_elements.h"
#include "shared/game/terrain.h"
#include "shared/game/tiled_map.h"
#include "test_data.h"

using namespace flix;

// The map reader, against maps it owns.
//
// Every fixture here is written into a temp directory by the test itself, so
// what is checked is the FORMAT rather than whatever the shipped map happens
// to contain today -- a rule the shipped map never exercises (water under a
// castle, a pond on a layer that does not collide, two tilesets fighting over
// a gid) is exactly the rule that breaks silently. The shipped map gets tests
// of its own (the_shipped_map_*), which are about the map, not about the reader.
//
// The rule every collision test here is about: a cell COLLIDES where the SHAPES
// of its tile are, for each layer whose `has_collision` property is set; the
// coarse Tile grid says only whether a cell holds any such shape -- Solid or
// Open. Whether a shape is water is the tileset's `water` tag, and stays with the
// shape. A layer decides which cells can collide; a tile decides where inside
// them, and a tile with no shapes decides nowhere.

namespace {

/// Writes a fixture file into this file's scratch directory (test_data.h) and
/// hands back its path.
/// Write the Tiled map.
/// Time O(bytes + iterations), space O(bytes).
std::string write(const std::string& name, const std::string& text) {
    const std::string path = testsupport::tempDir("flix_tiled_tests") + "/" + name;
    testsupport::writeText(path, text);
    return path;
}

/// One tile's `objectgroup`, as Tiled's Tile Collision Editor writes one: a
/// single rectangle filling the whole tile.
///
/// Every structural tile in the fixture carries one, because a tile with NO
/// shape contributes no collision at all -- which is a rule of its own, and
/// `grass` below is the tile that exercises it.
constexpr const char* kFullTileShape = R"(, "objectgroup": {
   "draworder": "index", "id": 2, "name": "", "opacity": 1, "type": "objectgroup",
   "visible": true, "x": 0, "y": 0,
   "objects": [ { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true,
                  "x": 0, "y": 0, "width": 300, "height": 300 } ] })";

/// The tileset the fixture maps below paint from. Tagged exactly the way
/// maps/tileset.tsj tags its own: a `water` boolean, a `covers_everything`
/// boolean, and per-tile collision shapes. Nothing here says whether a tile
/// blocks, because no tile does -- only where it blocks if its layer collides.
///
/// gid = local id + 1, so: 1 grass, 2 castle, 3 water, 4 bridge, 5 dirt. `grass`
/// is the one tile with NO collision shape.
const std::string kTileset = std::string(R"({
 "columns": 0, "name": "fixture", "tilecount": 5, "tiledversion": "1.10.1",
 "tilewidth": 300, "tileheight": 300, "tilerendersize": "grid",
 "type": "tileset", "version": "1.10",
 "tiles": [
  { "id": 0, "image": "tiles/grass.svg",
    "properties": [ { "name": "covers_everything", "type": "bool", "value": true } ] },
  { "id": 1, "image": "tiles/castle.svg",
    "properties": [ { "name": "covers_everything", "type": "bool", "value": true } ])") +
    kFullTileShape + R"( },
  { "id": 2, "image": "tiles/water.svg",
    "properties": [ { "name": "water", "type": "bool", "value": true } ])" + kFullTileShape +
    R"( },
  { "id": 3, "image": "tiles/bridge.svg")" + kFullTileShape + R"( },
  { "id": 4, "image": "tiles/dirt.svg",
    "properties": [ { "name": "covers_everything", "type": "bool", "value": true } ])" +
    kFullTileShape + R"( }
 ]
})";

/// A SECOND tileset, drawn at 256 like maps/tileset.tsj, whose tiles carry one
/// of each shape kind Tiled can write.
///
/// 256 is the cell size, so these shapes come through 1:1 -- which is what the
/// shipped art does and what the shape kinds are easiest to read against. The
/// case that tells a correct scale from no scale at all is a tile drawn at
/// ANOTHER size, and that is kMixedSizeTileset's 512 tile below.
///
/// gid = local id + 1: 1 whole (a rectangle over the entire 256 tile), 2 half
/// (its left half), 3 turned (a rectangle the author rotated 90 degrees about
/// its own corner), 4 corner (a triangle), 5 round (an ellipse), 6 open (a
/// POLYLINE, which is not an area and must be skipped), 7 bare (no shapes).
constexpr const char* kSmallTileset = R"({
 "columns": 0, "name": "small", "tilecount": 8, "tiledversion": "1.10.1",
 "tilewidth": 256, "tileheight": 256, "tilerendersize": "grid",
 "type": "tileset", "version": "1.10",
 "tiles": [
  { "id": 0, "image": "tiles/whole.svg", "imagewidth": 256, "imageheight": 256,
    "objectgroup": { "type": "objectgroup", "draworder": "index", "id": 2, "name": "",
      "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [
      { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true,
        "x": 0, "y": 0, "width": 256, "height": 256 } ] } },
  { "id": 1, "image": "tiles/half.svg", "imagewidth": 256, "imageheight": 256,
    "objectgroup": { "type": "objectgroup", "draworder": "index", "id": 2, "name": "",
      "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [
      { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true,
        "x": 0, "y": 0, "width": 128, "height": 256 } ] } },
  { "id": 2, "image": "tiles/turned.svg", "imagewidth": 256, "imageheight": 256,
    "objectgroup": { "type": "objectgroup", "draworder": "index", "id": 2, "name": "",
      "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [
      { "id": 1, "name": "", "type": "", "rotation": 90, "visible": true,
        "x": 0, "y": 0, "width": 256, "height": 128 } ] } },
  { "id": 3, "image": "tiles/corner.svg", "imagewidth": 256, "imageheight": 256,
    "objectgroup": { "type": "objectgroup", "draworder": "index", "id": 2, "name": "",
      "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [
      { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true,
        "x": 0, "y": 0, "width": 0, "height": 0,
        "polygon": [ { "x": 0, "y": 0 }, { "x": 256, "y": 256 }, { "x": 0, "y": 256 } ] } ] } },
  { "id": 4, "image": "tiles/round.svg", "imagewidth": 256, "imageheight": 256,
    "objectgroup": { "type": "objectgroup", "draworder": "index", "id": 2, "name": "",
      "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [
      { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true, "ellipse": true,
        "x": 0, "y": 0, "width": 256, "height": 256 } ] } },
  { "id": 5, "image": "tiles/open.svg", "imagewidth": 256, "imageheight": 256,
    "objectgroup": { "type": "objectgroup", "draworder": "index", "id": 2, "name": "",
      "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [
      { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true,
        "x": 0, "y": 0, "width": 0, "height": 0,
        "polyline": [ { "x": 0, "y": 0 }, { "x": 256, "y": 256 } ] } ] } },
  { "id": 6, "image": "tiles/bare.svg", "imagewidth": 256, "imageheight": 256 },
  { "id": 7, "image": "tiles/tilted.svg", "imagewidth": 256, "imageheight": 256,
    "objectgroup": { "type": "objectgroup", "draworder": "index", "id": 2, "name": "",
      "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [
      { "id": 1, "name": "", "type": "", "rotation": 90, "visible": true, "ellipse": true,
        "x": 0, "y": 0, "width": 256, "height": 128 } ] } }
 ]
})";

/// A tileset Tiled writes AFTER somebody drops one larger image into an image
/// collection: the tileset-level tilewidth/tileheight jump to the biggest image
/// (512 here) while every existing tile keeps its own 256-square image and the
/// collision shapes drawn in it. Reading the shape in the TILESET's space would
/// silently halve every authored shape in the game.
constexpr const char* kMixedSizeTileset = R"({
 "columns": 0, "name": "mixed", "tilecount": 2, "tiledversion": "1.10.1",
 "tilewidth": 512, "tileheight": 512, "tilerendersize": "grid",
 "type": "tileset", "version": "1.10",
 "tiles": [
  { "id": 0, "image": "tiles/whole.svg", "imagewidth": 256, "imageheight": 256,
    "objectgroup": { "type": "objectgroup", "draworder": "index", "id": 2, "name": "",
      "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [
      { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true,
        "x": 0, "y": 0, "width": 256, "height": 256 } ] } },
  { "id": 1, "image": "tiles/big.svg", "imagewidth": 512, "imageheight": 512,
    "objectgroup": { "type": "objectgroup", "draworder": "index", "id": 2, "name": "",
      "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [
      { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true,
        "x": 0, "y": 0, "width": 512, "height": 512 } ] } }
 ]
})";

/// A SPRITESHEET tileset: one image for the lot, so a tile has no image of its
/// own and the tileset's tile size is the only space there is to read a shape
/// in.
constexpr const char* kSheetTileset = R"({
 "columns": 2, "name": "sheet", "tilecount": 2, "tiledversion": "1.10.1",
 "tilewidth": 256, "tileheight": 256, "tilerendersize": "grid",
 "image": "tiles/sheet.svg", "imagewidth": 512, "imageheight": 256,
 "type": "tileset", "version": "1.10",
 "tiles": [
  { "id": 0,
    "objectgroup": { "type": "objectgroup", "draworder": "index", "id": 2, "name": "",
      "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [
      { "id": 1, "name": "", "type": "", "rotation": 0, "visible": true,
        "x": 0, "y": 0, "width": 256, "height": 256 } ] } }
 ]
})";

/// The box a shape spans, for an assertion about where it landed.
/// Get the bounds.
/// Time O(points), space O(1).
Rect boundsOf(const TiledShape& shape) {
    double minX = shape.points.empty() ? 0.0 : shape.points[0].x;
    double minY = shape.points.empty() ? 0.0 : shape.points[0].y;
    double maxX = minX;
    double maxY = minY;
    for (const Vec2& point : shape.points) {
        minX = std::min(minX, point.x);
        maxX = std::max(maxX, point.x);
        minY = std::min(minY, point.y);
        maxY = std::max(maxY, point.y);
    }
    return {minX, minY, maxX - minX, maxY - minY};
}

/// Doubled signed area of a ring, for the winding assertion.
/// Get the ring area.
/// Time O(points), space O(1).
double ringArea(const TiledShape& shape) {
    double total = 0.0;
    for (std::size_t i = 0; i < shape.points.size(); ++i) {
        const Vec2& a = shape.points[i];
        const Vec2& b = shape.points[(i + 1) % shape.points.size()];
        total += a.x * b.y - b.x * a.y;
    }
    return total;
}

/// A tile layer, as Tiled writes one: `cells` is already a comma-separated
/// list of gids, flip bits and all.
///
/// `collides` writes the `has_collision` property Tiled's layer panel sets,
/// which is the whole of the collision rule. Pass nothing and the layer has no
/// such property at all -- the shape a layer nobody has ticked is saved in,
/// and one that must never block.
/// Get the layer.
/// Time O(bytes), space O(bytes).
std::string layer(const std::string& name, int cols, int rows, const std::string& cells,
                  const char* collides = nullptr) {
    const std::string properties =
        collides == nullptr
            ? std::string()
            : std::string(R"(, "properties": [ { "name": "has_collision", "type": "bool",)"
                          R"( "value": )") + collides + " } ]";
    return std::string(R"({ "type": "tilelayer", "id": 1, "name": ")") + name +
           R"(", "opacity": 1, "visible": true, "x": 0, "y": 0, "width": )" +
           std::to_string(cols) + R"(, "height": )" + std::to_string(rows) + properties +
           R"(, "data": [)" + cells + "] }";
}

/// A whole map around `layers`, which the caller has already assembled.
/// Get the map.
/// Time O(bytes), space O(bytes).
std::string mapOf(int cols, int rows, const std::string& layers,
                  const std::string& tilesets = R"([ { "firstgid": 1, "source": "fixture.tsj" } ])",
                  int tileSize = static_cast<int>(kTileSize)) {
    return std::string(R"({
 "compressionlevel": -1, "infinite": false, "orientation": "orthogonal",
 "renderorder": "right-down", "tiledversion": "1.10.1", "type": "map",
 "version": "1.10", "nextlayerid": 9, "nextobjectid": 9,
 "tilewidth": )") + std::to_string(tileSize) + R"(, "tileheight": )" + std::to_string(tileSize) +
           R"(, "width": )" + std::to_string(cols) + R"(, "height": )" + std::to_string(rows) +
           R"(, "tilesets": )" + tilesets + R"(, "layers": [)" + layers + "] }";
}

/// The three-layer fixture the collision rules are read off.
///
/// 3x3, and shaped like the shipped map: a background layer with NO
/// `has_collision` property at all, and two layers above it that carry it.
///
///   background (does not collide)  grass, a dirt corner, and a DECORATIVE
///                                  pond at (2,0)
///   water      (collides)          a pond down the middle and one cell at (0,2)
///   castle     (collides)          a castle at (0,0), a plain BRIDGE tile at
///                                  (2,1), a castle over the water at (0,2),
///                                  and a FLIPPED castle at (2,2)
///
/// Which resolves to:
///
///   (0,0) castle                    -> wall
///   (1,0) water, colliding layer    -> water
///   (2,0) water, background layer   -> GROUND   (the layer does not collide)
///   (2,1) bridge, colliding layer   -> WALL     (no tile opts out)
///   (0,2) castle over water         -> wall     (the topmost blocker decides)
///   (2,2) flipped castle            -> wall     (the flips are art only)
/// Get three layer map.
/// Time O(bytes), space O(bytes).
std::string threeLayerMap() {
    const std::uint32_t flipped = 2u | 0x80000000u | 0x40000000u | 0x20000000u;
    const std::string background = "1,1,3, 5,1,1, 1,1,1";
    const std::string pond = "0,3,0, 0,3,0, 3,0,0";
    const std::string castle = "2,0,0, 0,0,4, 2,0," + std::to_string(flipped);
    return mapOf(3, 3, layer("background", 3, 3, background) + "," +
                           layer("water", 3, 3, pond, "true") + "," +
                           layer("castle", 3, 3, castle, "true"));
}

// Look up the tile at the given position.
// Time O(1), space O(1).
Tile tileAt(const TiledMap& map, int x, int y) {
    return static_cast<Tile>(map.tiles()[static_cast<std::size_t>(y * map.width() + x)]);
}

// Look up the cell at the given position.
// Time O(1), space O(1).
TiledCell cellAt(const TiledMap& map, std::size_t layerIndex, int x, int y) {
    return map.layers()[layerIndex].cells[static_cast<std::size_t>(y * map.width() + x)];
}

/// The shipped map, straight out of the repository rather than out of a staged
/// data directory: this test is about the file the user authors.
/// Load the shipped map path.
/// Time O(bytes), space O(bytes).
std::string shippedMapPath() { return testsupport::repoMap("garden.tmj"); }

} // namespace

// Check that collision is the layers and the topmost blocker names the kind.
// Time O(tiles + T), space O(S).
TEST(collision_is_the_layers_and_the_topmost_blocker_names_the_kind) {
    std::string error;
    write("fixture.tsj", kTileset);
    TiledMap map;
    CHECK(map.load(write("three_layers.tmj", threeLayerMap()), error));
    CHECK(error.empty());
    CHECK_EQ(map.width(), 3);
    CHECK_EQ(map.height(), 3);
    CHECK_EQ(map.layers().size(), std::size_t(3));
    CHECK(map.tiles().size() == std::size_t(9));

    // The property, off the layer. Absent is not ticked.
    CHECK(!map.layers()[0].collides);
    CHECK(map.layers()[1].collides);
    CHECK(map.layers()[2].collides);

    // Blocked wherever a COLLIDING layer has a tile, and nowhere else.
    CHECK(tileAt(map, 0, 0) == Tile::Solid);     // castle
    CHECK(tileAt(map, 1, 0) == Tile::Solid);     // pond, on a layer that collides
    CHECK(tileAt(map, 2, 0) == Tile::Open);      // the same pond tile, on the background
    CHECK(tileAt(map, 0, 1) == Tile::Open);      // dirt, but only on the background
    CHECK(tileAt(map, 1, 1) == Tile::Solid);
    CHECK(tileAt(map, 2, 1) == Tile::Solid);     // a plain bridge tile: no tile opts out
    CHECK(tileAt(map, 0, 2) == Tile::Solid);     // castle over water
    CHECK(tileAt(map, 1, 2) == Tile::Open);
    CHECK(tileAt(map, 2, 2) == Tile::Solid);

    // Only the two the derivation can produce, ever -- a pond is Solid like a
    // castle, its water being the shape's -- and the counts the load report
    // prints agree with the grid.
    int solid = 0;
    int open = 0;
    for (const std::uint8_t tile : map.tiles()) {
        CHECK(tile == static_cast<std::uint8_t>(Tile::Open) ||
              tile == static_cast<std::uint8_t>(Tile::Solid));
        if (tile == static_cast<std::uint8_t>(Tile::Solid)) ++solid;
        else ++open;
    }
    CHECK_EQ(solid, 6);
    CHECK_EQ(open, 3);
    CHECK_EQ(map.solidCells(), solid);
    CHECK_EQ(map.openCells(), open);

    // The art: one entry per distinct file, in palette order, by bare name.
    const std::vector<std::string> expected = {"grass.svg", "castle.svg", "water.svg",
                                               "bridge.svg", "dirt.svg"};
    CHECK(map.artFiles() == expected);

    // Layers in FILE order, bottom to top, with their names carried.
    CHECK(map.layers()[0].name == "background");
    CHECK(map.layers()[1].name == "water");
    CHECK(map.layers()[2].name == "castle");
    CHECK_EQ(int(cellAt(map, 0, 0, 0).art), 0);    // grass under the castle
    CHECK_EQ(int(cellAt(map, 0, 0, 1).art), 4);    // the dirt corner
    CHECK_EQ(int(cellAt(map, 0, 2, 0).art), 2);    // the decorative pond
    CHECK_EQ(int(cellAt(map, 1, 1, 1).art), 2);    // the pond that collides
    CHECK_EQ(int(cellAt(map, 2, 0, 0).art), 1);    // the castle
    CHECK_EQ(int(cellAt(map, 2, 2, 1).art), 3);    // the bridge

    // An unpainted cell is empty, which is not the same as a tile with no art.
    CHECK_EQ(int(cellAt(map, 1, 0, 0).art), -1);
    CHECK_EQ(int(cellAt(map, 2, 1, 0).art), -1);

    // covers_everything rides on the cell, so the renderer needs no lookup.
    CHECK((cellAt(map, 2, 0, 0).flags & kTileCoversEverything) != 0);   // castle
    CHECK((cellAt(map, 1, 1, 1).flags & kTileCoversEverything) == 0);   // water
    CHECK((cellAt(map, 2, 2, 1).flags & kTileCoversEverything) == 0);   // bridge
}

// Check that a layer that does not collide never blocks whatever it holds.
// Time O(tiles + bytes + T), space O(bytes + S).
TEST(a_layer_that_does_not_collide_never_blocks_whatever_it_holds) {
    std::string error;
    write("fixture.tsj", kTileset);

    // The same castle-and-water painting twice over: once on a layer with
    // `has_collision` false, once on a layer that has no such property at all.
    // Neither is a wall, and neither cell is water.
    const char* const painting = "2,3,3,2";
    for (const char* collides : {"false", static_cast<const char*>(nullptr)}) {
        TiledMap map;
        CHECK(map.load(write("scenery.tmj", mapOf(2, 2, layer("art", 2, 2, painting, collides))),
                       error));
        CHECK(!map.layers()[0].collides);
        for (const std::uint8_t tile : map.tiles()) {
            CHECK(tile == static_cast<std::uint8_t>(Tile::Open));
        }
        CHECK_EQ(map.solidCells(), 0);
        CHECK_EQ(map.openCells(), 4);
        // ...and the art is still there to draw.
        CHECK_EQ(int(cellAt(map, 0, 0, 0).art), 1);
        CHECK_EQ(int(cellAt(map, 0, 1, 0).art), 2);
    }

    // And the same painting on a layer that DOES collide blocks at every cell,
    // castle and water alike.
    TiledMap walls;
    CHECK(walls.load(write("walls.tmj", mapOf(2, 2, layer("art", 2, 2, painting, "true"))), error));
    CHECK(tileAt(walls, 0, 0) == Tile::Solid);
    CHECK(tileAt(walls, 1, 0) == Tile::Solid);
    CHECK(tileAt(walls, 0, 1) == Tile::Solid);
    CHECK(tileAt(walls, 1, 1) == Tile::Solid);
    CHECK_EQ(walls.openCells(), 0);
}

// Check that an empty cell on a colliding layer is still ground.
// Time O(T), space O(S) (including load() and mapOf()).
TEST(an_empty_cell_on_a_colliding_layer_is_still_ground) {
    std::string error;
    write("fixture.tsj", kTileset);
    TiledMap map;
    // A colliding layer with a hole in it. gid 0 is Tiled's empty cell, and an
    // empty cell paints nothing and blocks nothing however the layer is ticked.
    CHECK(map.load(write("holes.tmj", mapOf(2, 2, layer("castle", 2, 2, "2,0,0,2", "true"))),
                   error));
    CHECK(tileAt(map, 0, 0) == Tile::Solid);
    CHECK(tileAt(map, 1, 0) == Tile::Open);
    CHECK(tileAt(map, 0, 1) == Tile::Open);
    CHECK(tileAt(map, 1, 1) == Tile::Solid);
    CHECK_EQ(int(cellAt(map, 0, 1, 0).art), -1);
}

// Check that flip bits reach the art and turn the collision shapes.
// Time O(T), space O(S) (including load() and threeLayerMap()).
TEST(flip_bits_reach_the_art_and_turn_the_collision_shapes) {
    std::string error;
    write("fixture.tsj", kTileset);
    TiledMap map;
    CHECK(map.load(write("three_layers.tmj", threeLayerMap()), error));

    // One edge tile serves all four rotations, so the bits have to survive to
    // the renderer intact...
    const TiledCell rotated = cellAt(map, 2, 2, 2);
    CHECK_EQ(int(rotated.art), 1);
    CHECK((rotated.flags & kTileFlipHorizontal) != 0);
    CHECK((rotated.flags & kTileFlipVertical) != 0);
    CHECK((rotated.flags & kTileFlipDiagonal) != 0);
    // ...they have to be masked off before the GID is resolved, or the tile
    // would not resolve at all and the cell would not block...
    CHECK(tileAt(map, 2, 2) == Tile::Solid);
    // An unflipped cell of the same tile carries no bits.
    CHECK_EQ(int(cellAt(map, 2, 0, 0).flags & (kTileFlipHorizontal | kTileFlipVertical |
                                               kTileFlipDiagonal)), 0);
}

// Check that a map with no object layers loads.
// Time O(T), space O(S) (including load() and mapOf()).
TEST(a_map_with_no_object_layers_loads) {
    std::string error;
    write("fixture.tsj", kTileset);
    TiledMap map;
    CHECK(map.load(write("art_only.tmj", mapOf(2, 2, layer("base", 2, 2, "0,0,2,0", "true"))),
                   error));
    CHECK(error.empty());
    CHECK(map.elements().size() == 0);
    CHECK(tileAt(map, 0, 1) == Tile::Solid);
    CHECK(tileAt(map, 0, 0) == Tile::Open);
    // A map with no properties of its own is not a map with no properties:
    // it is an empty object, which every default reads through.
    CHECK(map.properties().isObject());
}

// Check that the object layers become elements.
// Time O(bytes + log fields + T), space O(bytes + S).
TEST(the_object_layers_become_elements) {
    std::string error;
    write("fixture.tsj", kTileset);
    const std::string doors = R"({ "id": 1, "name": "", "type": "player_spawn",
        "x": 0, "y": 0, "width": 300, "height": 300, "visible": true, "rotation": 0,
        "properties": [ { "name": "label", "type": "string", "value": "The Garden" },
                        { "name": "order", "type": "int", "value": 3 } ] })";
    const std::string pads = R"({ "id": 2, "name": "gate", "type": "teleporter",
        "x": 300, "y": 0, "width": 300, "height": 300, "visible": true, "rotation": 0,
        "properties": [ { "name": "targetMap", "type": "string", "value": "cave" },
                        { "name": "teleportToX", "type": "float", "value": 12 },
                        { "name": "teleportToY", "type": "float", "value": 34 } ] })";
    const std::string layers =
        layer("base", 2, 2, "1,1,1,1") + "," +
        R"({ "type": "objectgroup", "id": 5, "name": "player_spawns", "draworder": "topdown",
             "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [)" + doors + "] }," +
        R"({ "type": "objectgroup", "id": 6, "name": "teleporters", "draworder": "topdown",
             "opacity": 1, "visible": true, "x": 0, "y": 0, "objects": [)" + pads + "] }";

    TiledMap map;
    CHECK(map.load(write("objects.tmj", mapOf(2, 2, layers)), error));
    CHECK(map.elements().size() == 2);
    const Json& door = map.elements()[0];
    CHECK(door["type"].asString() == "player_spawn");
    CHECK_EQ(door["width"].asDouble(), 300.0);
    CHECK(door["properties"]["label"].asString() == "The Garden");
    CHECK_EQ(door["properties"]["order"].asInt(), 3);
    // An unnamed object carries no spawnId out of here; naming it is MapData's
    // job, off its label.
    CHECK(!door["properties"].contains("spawnId"));

    const Json& pad = map.elements()[1];
    CHECK(pad["type"].asString() == "teleporter");
    CHECK(pad["properties"]["targetMap"].asString() == "cave");
    CHECK_EQ(pad["properties"]["teleportTo"]["x"].asDouble(), 12.0);
    CHECK_EQ(pad["properties"]["teleportTo"]["y"].asDouble(), 34.0);
    // The object's Tiled name is the spawn id when it has one.
    CHECK(pad["properties"]["spawnId"].asString() == "gate");
}

// Check that a map the engine cannot read is refused with a reason.
// Time O(bytes + T), space O(bytes + S).
TEST(a_map_the_engine_cannot_read_is_refused_with_a_reason) {
    write("fixture.tsj", kTileset);
    // Get the refused.
    // Callback time O(bytes + T), space O(S) (including load() and write()).
    const auto refused = [](const std::string& name, const std::string& text) {
        TiledMap map;
        std::string error;
        const bool ok = map.load(write(name, text), error);
        if (ok) std::printf("  %s loaded when it should not have\n", name.c_str());
        CHECK(!ok);
        CHECK(!error.empty());
        return error;
    };

    // Two tilesets fighting over a gid. Tiled resolves such a gid to whichever
    // tileset it finds first, so the editor and the game would disagree.
    refused("overlap.tmj",
            mapOf(2, 2, layer("base", 2, 2, "1,1,1,1"),
                  R"([ { "firstgid": 1, "source": "fixture.tsj" },
                       { "firstgid": 3, "source": "fixture.tsj" } ])"));

    // A compressed layer. Refused rather than supported: a decompressor in the
    // shared library would land in the wasm build too, and the layer format is
    // a per-map setting the author can change.
    refused("compressed.tmj",
            mapOf(2, 2, R"({ "type": "tilelayer", "id": 1, "name": "base", "opacity": 1,
                             "visible": true, "x": 0, "y": 0, "width": 2, "height": 2,
                             "encoding": "base64", "compression": "zlib",
                             "data": "eJxjYGBgYAAAAAQAAQ==" })"));

    // A tile size that is not the game's. One Tiled pixel is one world unit,
    // so every rectangle on such a map would land somewhere else.
    refused("small_tiles.tmj",
            mapOf(2, 2, layer("base", 2, 2, "1,1,1,1"),
                  R"([ { "firstgid": 1, "source": "fixture.tsj" } ])", 32));

    // A gid no tileset defines: a tile painted from a tileset that was later
    // removed, which would otherwise silently become walkable ground.
    refused("stray_gid.tmj", mapOf(2, 2, layer("base", 2, 2, "1,1,1,99")));

    // A layer that holds the wrong number of cells for the map.
    refused("short_layer.tmj", mapOf(2, 2, layer("base", 2, 2, "1,1,1")));

    // A map with no tile layer at all is art-less and collision-less; it is
    // far likelier to be a mistake than a level.
    refused("no_layers.tmj", mapOf(2, 2, ""));

    // An infinite map has no fixed grid to collide with.
    {
        std::string text = mapOf(2, 2, layer("base", 2, 2, "1,1,1,1"));
        const std::string flag = "\"infinite\": false";
        text.replace(text.find(flag), flag.size(), "\"infinite\": true");
        refused("infinite.tmj", text);
    }
}

// Check that water art painted only where it cannot block is reported.
// Time O(bytes + T), space O(bytes + S).
TEST(water_art_painted_only_where_it_cannot_block_is_reported) {
    // Since a layer decides blocking, a tile can no longer contradict itself.
    // What it can still do is sit on the wrong layer: a pond painted on the
    // background is a river in the editor and walkable grass in the game.
    std::string error;
    write("fixture.tsj", kTileset);
    TiledMap stranded;
    CHECK(stranded.load(write("stranded.tmj",
                              mapOf(2, 2, layer("background", 2, 2, "3,3,1,1") + "," +
                                              layer("castle", 2, 2, "0,0,0,2", "true"))),
                        error));
    const std::vector<std::string> bad = stranded.strandedWaterTiles();
    CHECK(bad.size() == 1);
    if (!bad.empty()) CHECK(bad[0] == "water.svg");
    // The map still loads; the layer rule wins, and those cells are ground.
    CHECK(tileAt(stranded, 0, 0) == Tile::Open);

    // The three-layer fixture paints the same water tile on a layer that DOES
    // collide as well, so it is not stranded and nothing is reported.
    TiledMap healthy;
    CHECK(healthy.load(write("three_layers.tmj", threeLayerMap()), error));
    CHECK(healthy.strandedWaterTiles().empty());

    // Nor is a water tile the map simply never paints: a tileset is shared
    // between maps, and a map is not wrong for leaving part of one unused.
    TiledMap unused;
    CHECK(unused.load(write("unused.tmj", mapOf(2, 2, layer("castle", 2, 2, "2,2,2,2", "true"))),
                      error));
    CHECK(unused.strandedWaterTiles().empty());
}

// Check that the derived grid reaches a client through terrain and the wire.
// Time O(T), space O(S) (including threeLayerMap() and loadTiledMap()).
TEST(the_derived_grid_reaches_a_client_through_terrain_and_the_wire) {
    write("fixture.tsj", kTileset);
    const std::string path = write("three_layers.tmj", threeLayerMap());

    Terrain server;
    std::string error;
    const Realm realm = worldRealm(1);
    CHECK(server.loadTiledMap(path, error, realm));
    CHECK(error.empty());
    CHECK_EQ(server.tileCols(realm), 3);
    CHECK_EQ(server.tileRows(realm), 3);
    CHECK(server.atTile(0, 0, realm) == Tile::Solid);
    CHECK(server.atTile(1, 0, realm) == Tile::Solid);   // the pond: its water is its shape's
    CHECK(server.atTile(2, 0, realm) == Tile::Open);
    CHECK(server.blocked(Terrain::tileCenter(0, 0), realm));
    CHECK(!server.blocked(Terrain::tileCenter(2, 0), realm));
    CHECK(server.inWater(Terrain::tileCenter(1, 1), realm));

    ByteWriter w;
    writeMapGrid(w, server, realm);
    Terrain client;
    Realm got = Realm::Overworld;
    ByteReader r(w.data(), w.size());
    CHECK(readMapGrid(r, client, got, error));
    CHECK(got == realm);
    for (int ty = 0; ty < 3; ++ty) {
        for (int tx = 0; tx < 3; ++tx) {
            CHECK(client.atTile(tx, ty, realm) == server.atTile(tx, ty, realm));
        }
    }
}

// Check that the shipped map loads.
// Time O(n^2 + T), space O(bytes + S).
TEST(the_shipped_map_loads) {
    // The reader's tests above are about the format. This one is about
    // maps/garden.tmj: that the file the user authors in Tiled is one this
    // engine reads, with the layers they ticked doing the blocking.
    TiledMap map;
    std::string error;
    if (!map.load(shippedMapPath(), error)) {
        std::printf("  %s\n", error.c_str());
        CHECK(false);
        return;
    }
    // The map's SIZE is not pinned: the author resizes the canvas in Tiled as
    // the map is drawn, and a test that wrote the number down would fail every
    // time they did. What is pinned is the shape the engine needs -- a square
    // canvas big enough to be a world, with a full grid behind it.
    const int side = map.width();
    CHECK(side >= 32);
    CHECK_EQ(map.height(), side);
    CHECK(map.tiles().size() == std::size_t(side) * std::size_t(side));
    CHECK(!map.artFiles().empty());
    CHECK(map.strandedWaterTiles().empty());

    // The layers the author ticked, and the ones they did not. Named rather
    // than counted: which layers are walls is the single most load-bearing
    // decision in the file, and a change to it should have to be made here
    // too rather than quietly rearranging the world.
    std::string collides;
    std::string scenery;
    for (const TiledLayer& l : map.layers()) {
        CHECK(l.cells.size() == std::size_t(side) * std::size_t(side));
        std::string& list = l.collides ? collides : scenery;
        if (!list.empty()) list += ",";
        list += l.name;
    }
    if (collides != "water,dirt,castle") {
        std::printf("  garden.tmj collides from [%s], scenery [%s]\n", collides.c_str(),
                    scenery.c_str());
    }
    CHECK(collides == "water,dirt,castle");
    // The bottom layer is the backdrop, and it must never block: it paints
    // every cell, walls included, so a reader that took collision off the
    // TILES would make the whole map solid.
    CHECK(map.layers()[0].name == "background");
    CHECK(!map.layers()[0].collides);
    CHECK(!scenery.empty());

    CHECK_EQ(map.solidCells() + map.openCells(), side * side);
    if (map.solidCells() == 0 || map.openCells() == 0) {
        std::printf("  garden.tmj derived %d solid, %d open cells\n", map.solidCells(),
                    map.openCells());
    }
    CHECK(map.solidCells() > 0);
    CHECK(map.openCells() > 0);
    // And a river: water-tagged tiles painted where they collide. The coarse
    // grid cannot say so -- water is a kind of shape, not of cell.
    int riverCells = 0;
    for (const TiledLayer& layer : map.layers()) {
        if (!layer.collides) continue;
        for (const TiledCell& cell : layer.cells) {
            if (cell.type >= 0 && map.palette()[static_cast<std::size_t>(cell.type)].water) {
                ++riverCells;
            }
        }
    }
    CHECK(riverCells > 0);

    // THE DOOR HAS TO HAVE SOMEWHERE TO STAND. Roughly half of this map is
    // solid by design, and the one rectangle that must not be is the one the
    // spawn picker drops a player into: a door entirely inside wall is a map
    // nobody can join, and it would otherwise only show up in play.
    MapData data;
    data.setId("garden");
    CHECK(data.loadTiled(shippedMapPath(), error));
    CHECK(data.playerSpawns().size() == std::size_t(1));
    if (!data.playerSpawns().empty()) {
        const MapElement& door = *data.playerSpawns()[0];
        // It has no `spawnId` and no Tiled name, so the id it is picked by
        // comes from its label -- and it has to resolve, or the map has
        // nowhere to join.
        CHECK(!door.spawnId.empty());
        CHECK(data.playerSpawn(door.spawnId) != nullptr);

        const int x0 = static_cast<int>(door.bounds.left() / kTileSize);
        const int y0 = static_cast<int>(door.bounds.top() / kTileSize);
        const int x1 = static_cast<int>((door.bounds.right() - 1.0) / kTileSize);
        const int y1 = static_cast<int>((door.bounds.bottom() - 1.0) / kTileSize);
        int open = 0;
        for (int ty = y0; ty <= y1; ++ty) {
            for (int tx = x0; tx <= x1; ++tx) {
                if (tx < 0 || ty < 0 || tx >= map.width() || ty >= map.height()) continue;
                if (!tileBlocks(static_cast<Tile>(
                        map.tiles()[static_cast<std::size_t>(ty * map.width() + tx)]))) {
                    ++open;
                }
            }
        }
        if (open == 0) {
            std::printf("  garden.tmj: the door \"%s\" at (%.0f,%.0f)-(%.0f,%.0f) is solid "
                        "in every one of its %d cells; nobody can spawn there\n",
                        door.spawnId.c_str(), door.bounds.left(), door.bounds.top(),
                        door.bounds.right(), door.bounds.bottom(),
                        (x1 - x0 + 1) * (y1 - y0 + 1));
        }
        CHECK(open > 0);
    }
    // Both defaults fall out of the map id when the file says nothing.
    CHECK(data.biome() == "garden");
    CHECK(data.defaultMobGroup() == "garden");
}

// ---------------------------------------------------------------------------
// The per-tile collision shapes
// ---------------------------------------------------------------------------

// Check that a tile with no collision shape blocks nothing even on a colliding layer.
// Time O(bytes + T), space O(bytes + S).
TEST(a_tile_with_no_collision_shape_blocks_nothing_even_on_a_colliding_layer) {
    // Tiled's own semantic, and the one the whole rewrite turns on: a colliding
    // layer contributes the SHAPES of what it paints, so a tile nobody drew a
    // shape on contributes nothing wherever it is painted. That is how an
    // author paints a walkable footpath onto the dirt layer -- and also how a
    // map looks solid in the editor and is walkable in the game, so the cells it
    // happens in are counted and the tiles named.
    std::string error;
    write("fixture.tsj", kTileset);
    TiledMap map;
    // `grass` is the fixture's one unshaped tile, painted here on a layer that
    // very much does collide.
    CHECK(map.load(write("unshaped.tmj", mapOf(2, 2, layer("walls", 2, 2, "1,1,2,1", "true"))),
                   error));
    CHECK_EQ(map.solidCells(), 1);           // only the castle, which has a shape
    CHECK_EQ(map.openCells(), 3);
    CHECK(tileAt(map, 0, 0) == Tile::Open);
    CHECK(tileAt(map, 0, 1) == Tile::Solid);
    CHECK_EQ(map.unshapedBlockingCells(), 3);
    const std::vector<std::string> named = map.unshapedBlockingTiles();
    CHECK(named.size() == 1);
    if (!named.empty()) CHECK(named[0] == "grass.svg");
    // The art is still painted; it is collision the tile has nothing to say
    // about.
    CHECK_EQ(int(cellAt(map, 0, 0, 0).art), 0);

    // And a map whose colliding layers only ever paint shaped tiles reports
    // nothing, which is the state a finished map is in.
    TiledMap clean;
    CHECK(clean.load(write("three_layers.tmj", threeLayerMap()), error));
    CHECK_EQ(clean.unshapedBlockingCells(), 0);
    CHECK(clean.unshapedBlockingTiles().empty());
    CHECK_EQ(clean.shapedBlockingCells(), clean.solidCells());

    // And it counts CELLS, not (cell, layer) pairs. The shipped map has three
    // colliding layers, so an author who brushed one shapeless tile across the
    // same ten cells of two of them used to be told twenty cells of their map
    // were walkable when ten were -- a number that cannot be compared with the
    // map's size, which is the only thing the warning is for.
    TiledMap twice;
    const std::string both =
        layer("walls", 2, 2, "1,1,1,1", "true") + ",\n" + layer("more", 2, 2, "1,1,1,1", "true");
    CHECK(twice.load(write("unshaped_twice.tmj", mapOf(2, 2, both)), error));
    CHECK_EQ(twice.unshapedBlockingCells(), 4);
    CHECK_EQ(twice.openCells(), 4);
}

// Check that a tiles shapes are scaled from the tilesets tile size onto the cell.
// Time O(bytes + T), space O(bytes + S).
TEST(a_tiles_shapes_are_scaled_from_the_tilesets_tile_size_onto_the_cell) {
    // The tileset draws at 256 and so do the map's cells, so every shape comes
    // through 1:1. Neither number is written down in the engine -- both come out
    // of the files -- and this is the fixture that says a shape lands on the
    // cell PROPORTIONALLY. A tile drawn at another size is the case that would
    // catch a hardcoded scale, and that is the 512 tile in the test below.
    std::string error;
    write("small.tsj", kSmallTileset);
    TiledMap map;
    CHECK(map.load(write("scaled.tmj",
                         mapOf(2, 1, layer("walls", 2, 1, "1,2", "true"),
                               R"([ { "firstgid": 1, "source": "small.tsj" } ])")),
                   error));
    CHECK(error.empty());

    // A rectangle over the WHOLE 256 tile covers the whole cell, corner to
    // corner -- not part of it with a walkable strip left over.
    const std::vector<TiledShape>& whole = map.palette()[0].shapes;
    CHECK(whole.size() == 1);
    if (whole.size() == 1) {
        const Rect box = boundsOf(whole[0]);
        CHECK_NEAR(box.left(), 0.0, 1e-9);
        CHECK_NEAR(box.top(), 0.0, 1e-9);
        CHECK_NEAR(box.right(), kTileSize, 1e-9);
        CHECK_NEAR(box.bottom(), kTileSize, 1e-9);
        CHECK(whole[0].points.size() == 4);
        // Wound positive, so an edge's (dy, -dx) points out of the shape.
        CHECK(ringArea(whole[0]) > 0.0);
    }

    // Half the tile is half the cell, on the axis it was drawn on.
    const std::vector<TiledShape>& half = map.palette()[1].shapes;
    CHECK(half.size() == 1);
    if (half.size() == 1) {
        const Rect box = boundsOf(half[0]);
        CHECK_NEAR(box.right(), kTileSize * 0.5, 1e-9);
        CHECK_NEAR(box.bottom(), kTileSize, 1e-9);
    }
}

// Check that every shape kind Tiled can write arrives except the open one.
// Time O(bytes + T), space O(bytes + S).
TEST(every_shape_kind_tiled_can_write_arrives_except_the_open_one) {
    std::string error;
    write("small.tsj", kSmallTileset);
    TiledMap map;
    CHECK(map.load(write("kinds.tmj",
                         mapOf(2, 1, layer("walls", 2, 1, "1,4", "true"),
                               R"([ { "firstgid": 1, "source": "small.tsj" } ])")),
                   error));

    // A rotated rectangle turns about its own top-left corner, which is where
    // Tiled anchors an object's transform. Rotated 90 degrees, a 256x128
    // rectangle at the origin sweeps into x in [-128, 0] -- outside its tile,
    // which is legal: a shape is filed in every cell it reaches (shapeReach),
    // so it collides there and the coarse grid says so too.
    const std::vector<TiledShape>& turned = map.palette()[2].shapes;
    CHECK(turned.size() == 1);
    if (turned.size() == 1) {
        const Rect box = boundsOf(turned[0]);
        CHECK_NEAR(box.left(), -kTileSize * 0.5, 1e-6);
        CHECK_NEAR(box.right(), 0.0, 1e-6);
        CHECK_NEAR(box.top(), 0.0, 1e-6);
        CHECK_NEAR(box.bottom(), kTileSize, 1e-6);
    }

    // A polygon arrives as itself, its points made absolute and scaled.
    const std::vector<TiledShape>& corner = map.palette()[3].shapes;
    CHECK(corner.size() == 1);
    if (corner.size() == 1) {
        CHECK(corner[0].points.size() == 3);
        CHECK(ringArea(corner[0]) > 0.0);
        const Rect box = boundsOf(corner[0]);
        CHECK_NEAR(box.right(), kTileSize, 1e-9);
        CHECK_NEAR(box.bottom(), kTileSize, 1e-9);
    }

    // An ellipse is polygonised: enough points that the ring never falls far
    // inside the curve, and a box that is still the ellipse's own.
    const std::vector<TiledShape>& round = map.palette()[4].shapes;
    CHECK(round.size() == 1);
    if (round.size() == 1) {
        CHECK(round[0].points.size() >= 8);
        CHECK(ringArea(round[0]) > 0.0);
        const Rect box = boundsOf(round[0]);
        CHECK_NEAR(box.left(), 0.0, 1.0);
        CHECK_NEAR(box.right(), kTileSize, 1.0);
    }

    // A ROTATED ellipse turns exactly as a rotated rectangle does, about the
    // top-left of its bounding box: a 256x128 ellipse lying along x, turned 90
    // degrees, stands along y and leaves its tile to the left. It used to come
    // out unturned -- collision lying along x where the art stands along y,
    // with no warning -- because the ellipse branch was the one kind that never
    // read `rotation`.
    const std::vector<TiledShape>& tilted = map.palette()[7].shapes;
    CHECK(tilted.size() == 1);
    if (tilted.size() == 1) {
        const Rect box = boundsOf(tilted[0]);
        CHECK_NEAR(box.left(), -kTileSize * 0.5, 1.0);
        CHECK_NEAR(box.right(), 0.0, 1.0);
        CHECK_NEAR(box.top(), 0.0, 1.0);
        CHECK_NEAR(box.bottom(), kTileSize, 1.0);
        // And it is genuinely the turned ellipse, not the turned box: an
        // ellipse fills pi/4 of its bounding rectangle. (ringArea is the
        // DOUBLED signed area, as the winding check above uses it.)
        CHECK_NEAR(0.5 * ringArea(tilted[0]) / (box.w * box.h), kPi * 0.25, 0.01);
    }

    // A POLYLINE is an open path. There is no inside to it, so it is skipped
    // with a warning rather than closed on the author's behalf.
    CHECK(map.palette()[5].shapes.empty());
    // And a tile the author never drew on has none, which is not an error.
    CHECK(map.palette()[6].shapes.empty());
}

// Check that a shape is read in its own tiles image not the tilesets display grid.
// Time O(bytes + T), space O(bytes + S).
TEST(a_shape_is_read_in_its_own_tiles_image_not_the_tilesets_display_grid) {
    // maps/tileset.tsj is an IMAGE COLLECTION ("columns": 0), and for one of
    // those Tiled's tileset-level tilewidth/tileheight is only the display
    // grid: it is the largest image in the collection, and Tiled rewrites it
    // the moment a bigger tile is dropped in. The Tile Collision Editor draws
    // in the tile's own image regardless.
    //
    // So this tileset -- a 256 tile and a 512 tile, tileset size 512, which is
    // exactly what Tiled writes after that drop -- must put BOTH tiles' whole
    // shapes over the whole cell. Reading the tileset's number first halved
    // every authored shape in the game and changed not one line of the load
    // report.
    std::string error;
    write("mixed.tsj", kMixedSizeTileset);
    TiledMap map;
    CHECK(map.load(write("mixed.tmj",
                         mapOf(2, 1, layer("walls", 2, 1, "1,2", "true"),
                               R"([ { "firstgid": 1, "source": "mixed.tsj" } ])")),
                   error));
    for (int tile = 0; tile < 2; ++tile) {
        const std::vector<TiledShape>& shapes = map.palette()[static_cast<std::size_t>(tile)].shapes;
        CHECK(shapes.size() == 1);
        if (shapes.size() != 1) continue;
        const Rect box = boundsOf(shapes[0]);
        CHECK_NEAR(box.left(), 0.0, 1e-9);
        CHECK_NEAR(box.top(), 0.0, 1e-9);
        CHECK_NEAR(box.right(), kTileSize, 1e-9);
        CHECK_NEAR(box.bottom(), kTileSize, 1e-9);
    }

    // And a SPRITESHEET tileset still works, which is the case the tileset's
    // own tile size is the fallback for: its tiles have no image of their own.
    write("sheet.tsj", kSheetTileset);
    TiledMap sheet;
    CHECK(sheet.load(write("sheet.tmj",
                           mapOf(1, 1, layer("walls", 1, 1, "1", "true"),
                                 R"([ { "firstgid": 1, "source": "sheet.tsj" } ])")),
                     error));
    const std::vector<TiledShape>& only = sheet.palette()[0].shapes;
    CHECK(only.size() == 1);
    if (only.size() == 1) {
        const Rect box = boundsOf(only[0]);
        CHECK_NEAR(box.right(), kTileSize, 1e-9);
        CHECK_NEAR(box.bottom(), kTileSize, 1e-9);
    }
}

// Check that all eight orientations put a shape where the art is.
// Time O(bytes + T), space O(bytes + S).
TEST(all_eight_orientations_put_a_shape_where_the_art_is) {
    // The flip bits turn a cell's collision by the SAME matrix they turn its
    // art by (orientInTile), so the wall is where the picture is. Checked
    // against Tiled's own definition of the composition -- anti-diagonal first,
    // then horizontal, then vertical -- worked out here by hand rather than read
    // back out of the function under test.
    const double side = kTileSize;
    struct Case { std::uint8_t flags; Vec2 in; Vec2 out; const char* what; };
    const Vec2 topLeft{10.0, 20.0};
    const Case cases[] = {
        {0, topLeft, {10.0, 20.0}, "as drawn"},
        {kTileFlipHorizontal, topLeft, {side - 10.0, 20.0}, "mirrored"},
        {kTileFlipVertical, topLeft, {10.0, side - 20.0}, "flipped"},
        {static_cast<std::uint8_t>(kTileFlipHorizontal | kTileFlipVertical), topLeft,
         {side - 10.0, side - 20.0}, "half turn"},
        {kTileFlipDiagonal, topLeft, {20.0, 10.0}, "transposed"},
        {static_cast<std::uint8_t>(kTileFlipDiagonal | kTileFlipHorizontal), topLeft,
         {side - 20.0, 10.0}, "quarter turn clockwise"},
        {static_cast<std::uint8_t>(kTileFlipDiagonal | kTileFlipVertical), topLeft,
         {20.0, side - 10.0}, "quarter turn anticlockwise"},
        {static_cast<std::uint8_t>(kTileFlipDiagonal | kTileFlipHorizontal | kTileFlipVertical),
         topLeft, {side - 20.0, side - 10.0}, "anti-transposed"},
    };
    for (const Case& c : cases) {
        const Vec2 got = orientInTile(c.in, c.flags, side);
        if (std::abs(got.x - c.out.x) > 1e-9 || std::abs(got.y - c.out.y) > 1e-9) {
            std::printf("  %s (flags %d): (%.1f,%.1f) -> (%.1f,%.1f), expected (%.1f,%.1f)\n",
                        c.what, int(c.flags), c.in.x, c.in.y, got.x, got.y, c.out.x, c.out.y);
        }
        CHECK_NEAR(got.x, c.out.x, 1e-9);
        CHECK_NEAR(got.y, c.out.y, 1e-9);
    }
    // None of the eight is the same map as any other, which is what makes one
    // Wang tile serve four rotations and is the property a transposed row would
    // quietly break.
    for (std::size_t i = 0; i < 8; ++i) {
        for (std::size_t j = i + 1; j < 8; ++j) {
            const Vec2 a = orientInTile({7.0, 13.0}, static_cast<std::uint8_t>(i), side);
            const Vec2 b = orientInTile({7.0, 13.0}, static_cast<std::uint8_t>(j), side);
            CHECK(std::abs(a.x - b.x) > 1e-9 || std::abs(a.y - b.y) > 1e-9);
        }
    }

    // And a whole shape goes through the same transform, coming out wound
    // positive again even where the flip mirrored it.
    std::string error;
    write("small.tsj", kSmallTileset);
    TiledMap map;
    CHECK(map.load(write("turns.tmj",
                         mapOf(1, 1, layer("walls", 1, 1, "2", "true"),
                               R"([ { "firstgid": 1, "source": "small.tsj" } ])")),
                   error));
    const std::vector<TiledShape>& half = map.palette()[1].shapes;   // the LEFT half
    CHECK(half.size() == 1);
    if (half.size() != 1) return;
    for (std::uint8_t flags = 0; flags < 8; ++flags) {
        const std::vector<TiledShape> turned = orientTileShapes(half, flags);
        CHECK(turned.size() == 1);
        if (turned.size() != 1) continue;
        CHECK(ringArea(turned[0]) > 0.0);
        const Rect box = boundsOf(turned[0]);
        // The left half becomes the left, right, top or bottom half, and
        // nothing else: a half tile has no eight distinct images, only four.
        const bool vertical = std::abs(box.right() - box.left() - kTileSize * 0.5) < 1e-9;
        if (vertical) {
            CHECK_NEAR(box.bottom() - box.top(), kTileSize, 1e-9);
        } else {
            CHECK_NEAR(box.right() - box.left(), kTileSize, 1e-9);
            CHECK_NEAR(box.bottom() - box.top(), kTileSize * 0.5, 1e-9);
        }
    }
}

// Check that the shipped map collides with authored shapes everywhere.
// Time O(tiles * shapes + tiles * bytes + T), space O(bytes + S).
TEST(the_shipped_map_collides_with_authored_shapes_everywhere) {
    // About maps/garden.tmj rather than about the reader: every cell the author
    // painted on a colliding layer uses a tile they drew a shape on. A cell that
    // did not would be a hole in a castle wall nobody could see in the editor,
    // so it is worth one assertion on the shipped file.
    TiledMap map;
    std::string error;
    if (!map.load(shippedMapPath(), error)) {
        std::printf("  %s\n", error.c_str());
        CHECK(false);
        return;
    }
    if (map.unshapedBlockingCells() != 0) {
        std::string names;
        for (const std::string& name : map.unshapedBlockingTiles()) names += " " + name;
        std::printf("  garden.tmj: %d cells on a colliding layer have no collision shape (%s)\n",
                    map.unshapedBlockingCells(), names.c_str());
    }
    CHECK_EQ(map.unshapedBlockingCells(), 0);
    CHECK(map.unshapedBlockingTiles().empty());
    // Every shaped cell is a Solid cell and the other way about, which is
    // what makes the coarse grid a faithful summary of the shapes.
    CHECK_EQ(map.shapedBlockingCells(), map.solidCells());
    CHECK(map.shapedBlockingCells() > 1000);

    // The structural tiles are shaped and the scenery is not -- and the shapes
    // are NOT their whole tile, which is the entire point of authoring them: a
    // castle edge blocks part of its cell.
    int shaped = 0;
    bool sawPartialTile = false;
    for (const TiledTileType& tile : map.palette()) {
        if (tile.shapes.empty()) continue;
        ++shaped;
        for (const TiledShape& shape : tile.shapes) {
            CHECK(shape.points.size() >= 3);
            const Rect box = boundsOf(shape);
            CHECK(box.w > 0.0);
            CHECK(box.h > 0.0);
            if (box.w < kTileSize - 1.0 || box.h < kTileSize - 1.0) sawPartialTile = true;
        }
    }
    CHECK(shaped > 20);
    CHECK(sawPartialTile);
}

// Past a map's edge the frame is left black: the boundary wall is not
// repeated out there (dropped to keep the antennae zoom smooth) unless the
// player turns Dynamic Skybox on -- see the next test.
// Check that outside the map is black.
// Time O(T), space O(S) (including loadContent() and dataDir()).
TEST(outside_the_map_is_black) {
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    CHECK(maps.load(testsupport::dataDir(), &terrain, error));
    SpriteCache sprites;
    sprites.build(content(), testsupport::dataDir());
    WorldRenderer renderer;
    renderer.setSprites(&sprites);
    renderer.setWorldMaps(&maps);
    WorldView view;
    view.setRealm(Realm::Overworld);
    // The camera sits on the map's corner, so the frame's top-left quarter is
    // past the edge and its bottom-right quarter is on the map.
    const Camera camera = testsupport::frameCamera(256, {0, 0});
    Canvas canvas = Canvas::createVirtual(256, 256);
    renderer.draw(canvas, view, camera, {0, 0}, 0);
    const auto pixels = canvas.getImageData(0, 0, 256, 256);
    CHECK(pixels.size() == 256u * 256u * 4u);
    if (pixels.size() != 256u * 256u * 4u) return;
    CHECK(pixels[0] == 0 && pixels[1] == 0 && pixels[2] == 0);
    CHECK_EQ(pixels[3], std::uint8_t(255));
    const std::size_t last = pixels.size() - 4;
    CHECK(pixels[last] + pixels[last + 1] + pixels[last + 2] > 0);
}

// Check that dynamic skybox carries the boundary wall past the edge.
// Time O(pixels + T), space O(S).
TEST(dynamic_skybox_carries_the_boundary_wall_past_the_edge) {
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    CHECK(maps.load(testsupport::dataDir(), &terrain, error));
    SpriteCache sprites;
    sprites.build(content(), testsupport::dataDir());
    WorldRenderer renderer;
    renderer.setSprites(&sprites);
    renderer.setWorldMaps(&maps);
    renderer.options.dynamicSkybox = true;
    WorldView view;
    view.setRealm(Realm::Overworld);
    // Wholly past the map's top-left corner: nothing of the map itself is in
    // the frame, so anything not black is the repeated wall.
    const Vec2 outside{-512, -512};
    Canvas canvas = Canvas::createVirtual(64, 64);
    renderer.draw(canvas, view, testsupport::frameCamera(64, outside), outside, 0);
    const auto pixels = canvas.getImageData(0, 0, 64, 64);
    CHECK_EQ(pixels.size(), 64u * 64u * 4u);
    int lit = 0;
    for (std::size_t p = 0; p + 3 < pixels.size(); p += 4) {
        if (pixels[p] + pixels[p + 1] + pixels[p + 2] > 0) ++lit;
    }
    CHECK(lit > 64 * 64 / 2);
}

// Check that outside every biome and instance is opaque black on every side.
// Time O(maps * pixels + T), space O(S).
TEST(outside_every_biome_and_instance_is_opaque_black_on_every_side) {
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    CHECK(maps.load(testsupport::dataDir(), &terrain, error));
    SpriteCache sprites;
    sprites.build(content(), testsupport::dataDir());
    WorldRenderer renderer;
    renderer.setSprites(&sprites);
    renderer.setWorldMaps(&maps);
    for (std::size_t i = 0; i < maps.maps().size(); ++i) {
        const auto& map = maps.maps()[i];
        // An endless map has no outside to look at.
        if (map.endless() != nullptr) continue;
        const double width = map.width() * kTileSize, height = map.height() * kTileSize;
        WorldView view;
        view.setRealm(worldRealm(static_cast<int>(i)));
        // Completely outside: catches returns before the in-bounds tile loop,
        // on all four strips and at opposite corners.
        for (const Vec2 center : {Vec2{-512, height/2}, Vec2{width+512, height/2},
                                 Vec2{width/2, -512}, Vec2{width/2, height+512},
                                 Vec2{-512, -512}, Vec2{width+512, height+512}}) {
            Canvas canvas = Canvas::createVirtual(32, 32);
            renderer.draw(canvas, view, testsupport::frameCamera(32, center), center, 0);
            const auto pixels = canvas.getImageData(0, 0, 32, 32);
            CHECK_EQ(pixels.size(), 32u * 32u * 4u);
            for (std::size_t p = 0; p + 3 < pixels.size(); p += 4) {
                CHECK_EQ(pixels[p] + pixels[p+1] + pixels[p+2], 0);
                CHECK_EQ(pixels[p+3], std::uint8_t(255));
            }
        }
    }
}

// Check that outside the admin arena is black and its floor stops at the edge.
// Time O(T), space O(S) (including setTiles() and setRealm()).
TEST(outside_the_admin_arena_is_black_and_its_floor_stops_at_the_edge) {
    Terrain terrain;
    CHECK(terrain.setTiles(std::vector<std::uint8_t>(16 * 16, static_cast<std::uint8_t>(Tile::Open)),
                           16, 16, kAdminArenaRealm));
    WorldRenderer renderer;
    renderer.setTerrain(&terrain);
    WorldView view;
    view.setRealm(kAdminArenaRealm);
    const Camera camera = testsupport::frameCamera(256, {0, 0});
    Canvas canvas = Canvas::createVirtual(256, 256);
    renderer.draw(canvas, view, camera, {0, 0}, 0);
    const auto pixels = canvas.getImageData(0, 0, 256, 256);
    CHECK(pixels.size() == 256u * 256u * 4u);
    if (pixels.size() != 256u * 256u * 4u) return;
    CHECK(pixels[0] == 0 && pixels[1] == 0 && pixels[2] == 0);
    CHECK_EQ(pixels[3], std::uint8_t(255));
    // No sprites here, so the map shows its floor colour.
    const std::uint32_t floor = kAdminArenaThemes[terrain.adminArena.floor].color;
    const std::size_t last = pixels.size() - 4;
    CHECK_EQ(pixels[last], static_cast<std::uint8_t>(floor >> 16));
    CHECK_EQ(pixels[last + 1], static_cast<std::uint8_t>(floor >> 8));
    CHECK_EQ(pixels[last + 2], static_cast<std::uint8_t>(floor));
}

// Check that hosted arena renderer uses live grid and floor theme.
// Time O(T), space O(S) (including setTiles() and setRealm()).
TEST(hosted_arena_renderer_uses_live_grid_and_floor_theme) {
    Terrain terrain;
    std::vector<std::uint8_t> cells(64,std::uint8_t(Tile::Open));
    cells[3*8+3]=std::uint8_t(Tile::Solid);
    CHECK(terrain.setTiles(cells,8,8,kAdminArenaRealm));
    WorldRenderer renderer; renderer.setTerrain(&terrain);
    WorldView view; view.setRealm(kAdminArenaRealm);
    // Take a sample.
    // Callback time O(T), space O(S) (including draw()).
    const auto sample=[&](Vec2 at){
        Canvas canvas=Canvas::createVirtual(128,128);
        const Camera camera=testsupport::frameCamera(128,at);
        renderer.draw(canvas,view,camera,at,0);
        return canvas.getImageData(64,64,1,1);
    };
    const auto wall=sample({3.5*kTileSize,3.5*kTileSize});
    const auto floor=sample({2.5*kTileSize,2.5*kTileSize});
    CHECK(wall.size()==4 && floor.size()==4);
    if(wall.size()==4 && floor.size()==4){
        CHECK_EQ(wall[0],std::uint8_t(0x55));
        CHECK_EQ(floor[0],std::uint8_t(0x8F));
        CHECK_EQ(floor[1],std::uint8_t(0x06));
    }
    terrain.adminArena.floor=0;
    const auto garden=sample({2.5*kTileSize,2.5*kTileSize});
    CHECK(garden.size()==4);
    if(garden.size()==4) CHECK_EQ(garden[1],std::uint8_t(0xA7));
}

// Check that arena editor drag is direction independent and protects border.
// Time O(1), space O(1).
TEST(arena_editor_drag_is_direction_independent_and_protects_border) {
    const auto forward = ui::arenaPaintRect({2,3},{7,8},12,10);
    const auto reverse = ui::arenaPaintRect({7,8},{2,3},12,10);
    CHECK(forward.has_value()); CHECK(reverse.has_value());
    CHECK_EQ(forward->x,reverse->x); CHECK_EQ(forward->y,reverse->y);
    CHECK_EQ(forward->width,6); CHECK_EQ(forward->height,6);
    CHECK_EQ(forward->width,reverse->width); CHECK_EQ(forward->height,reverse->height);
    const auto escaped = ui::arenaPaintRect({3,4},{1e30,-1e30},12,10);
    CHECK_EQ(escaped->x,3); CHECK_EQ(escaped->y,1);
    CHECK_EQ(escaped->width,8); CHECK_EQ(escaped->height,4);
    const auto tap = ui::arenaPaintRect({3,4},{3,4},12,10);
    CHECK_EQ(tap->width,1); CHECK_EQ(tap->height,1);
    CHECK(!ui::arenaPaintRect({1,1},{2,2},0,0));
}

// ---------------------------------------------------------------------------
// The admin arena is a Tiled map (shared/game/admin_arena.h)
// ---------------------------------------------------------------------------

namespace {
// Lay out the arena.
// Time O(bytes + rows), space O(bytes + rows).
AdminArenaLayout arenaLayout(const std::string& base, int cols, int rows) {
    AdminArenaLayout layout;
    layout.base = base;
    layout.cols = cols;
    layout.rows = rows;
    layout.edits.assign(std::size_t(cols) * rows, std::uint8_t(AdminArenaEdit::Keep));
    return layout;
}
} // namespace

// Check that admin arena wall themes are solid tiles.
// Time O(T), space O(S) (including loadContent() and dataDir()).
TEST(admin_arena_wall_themes_are_solid_tiles) {
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    CHECK(maps.load(testsupport::dataDir(), &terrain, error));
    for (std::size_t theme = 0; theme < kAdminArenaThemes.size(); ++theme) {
        AdminArenaLayout layout = arenaLayout("", 8, 8);
        layout.floor = layout.wall = static_cast<std::uint8_t>(theme);
        layout.edits[3 * 8 + 3] = std::uint8_t(AdminArenaEdit::Wall);
        TiledMap map;
        std::string path;
        CHECK(buildAdminArenaMap(layout, maps, map, path, error));
        if (map.tiles().size() != 64u) continue;
        // The painted wall and the whole boundary block; the rest is floor.
        CHECK_EQ(map.tiles()[3 * 8 + 3], std::uint8_t(Tile::Solid));
        CHECK_EQ(map.tiles()[0], std::uint8_t(Tile::Solid));
        CHECK_EQ(map.tiles()[2 * 8 + 2], std::uint8_t(Tile::Open));
        CHECK_EQ(map.unshapedBlockingCells(), 0);
        CHECK(terrain.setTiles(map.tiles(), 8, 8, kAdminArenaRealm));
        CHECK(terrain.setCollisionShapes(map, kAdminArenaRealm));
        CHECK(terrain.blocked({3.5 * kTileSize, 3.5 * kTileSize}, kAdminArenaRealm));
        CHECK(!terrain.blocked({2.5 * kTileSize, 2.5 * kTileSize}, kAdminArenaRealm));
    }
}

// Check that admin arena copies a staged map layers art and shapes.
// Time O(height * width + items + T), space O(items + S).
TEST(admin_arena_copies_a_staged_map_layers_art_and_shapes) {
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    CHECK(maps.load(testsupport::dataDir(), &terrain, error));
    bool found = false;
    const Realm garden = maps.realmOfId("garden", found);
    CHECK(found);
    if (!found) return;
    const MapData& source = *maps.forRealm(garden);
    TiledMap map;
    std::string path;
    CHECK(buildAdminArenaMap(arenaLayout("garden", source.width(), source.height()), maps, map, path, error));
    CHECK_EQ(map.width(), source.width());
    CHECK_EQ(map.layers().size(), source.layers().size() + 2);
    const auto* tiles = terrain.tiles(garden);
    const std::vector<std::uint8_t> baseTiles(tiles, tiles + terrain.tileCount(garden));

    // The arena seals exits along the outer wall, including the Trial Grounds passage.
    auto expected = baseTiles;
    int sealed = 0;
    for (int y = 0; y < source.height(); ++y) {
        for (int x = 0; x < source.width(); ++x) {
            if (x > 0 && y > 0 && x < source.width() - 1 && y < source.height() - 1) continue;
            auto& tile = expected[y * source.width() + x];
            if (tile == std::uint8_t(Tile::Open)) {
                tile = std::uint8_t(Tile::Solid);
                ++sealed;
            }
        }
    }
    CHECK(map.tiles() == expected);
    CHECK(terrain.loadTiledMap(map, path, error, kAdminArenaRealm));
    CHECK_EQ(terrain.collisionShapeCellCount(kAdminArenaRealm),
             terrain.collisionShapeCellCount(garden) + sealed);
    CHECK_EQ(terrain.collisionShapeSetCount(kAdminArenaRealm), terrain.collisionShapeSetCount(garden));
    for (int i = 0; i < 400; ++i) {
        const Vec2 p{(i % 20 + 0.37) * kTileSize * 3.1, (i / 20 + 0.61) * kTileSize * 3.1};
        CHECK_EQ(terrain.blocked(p, kAdminArenaRealm), terrain.blocked(p, garden));
    }

    // An opened cell loses Garden's collision there; a walled cell gains a wall.
    int solid = -1, open = -1;
    for (int i = 0; i < source.width() * source.height() && (solid < 0 || open < 0); ++i) {
        const int x = i % source.width(), y = i / source.width();
        if (x < 2 || y < 2 || x >= source.width() - 2 || y >= source.height() - 2) continue;
        if (baseTiles[i] == std::uint8_t(Tile::Solid) && solid < 0) solid = i;
        if (baseTiles[i] == std::uint8_t(Tile::Open) && open < 0) open = i;
    }
    CHECK(solid >= 0 && open >= 0);
    if (solid < 0 || open < 0) return;
    AdminArenaLayout edited = arenaLayout("garden", source.width(), source.height());
    edited.edits[solid] = std::uint8_t(AdminArenaEdit::Open);
    edited.edits[open] = std::uint8_t(AdminArenaEdit::Wall);
    TiledMap changed;
    CHECK(buildAdminArenaMap(edited, maps, changed, path, error));
    if (changed.tiles().size() != baseTiles.size()) return;
    CHECK_EQ(changed.tiles()[solid], std::uint8_t(Tile::Open));
    CHECK_EQ(changed.tiles()[open], std::uint8_t(Tile::Solid));
}

// Check that admin arena refuses a base of another size or unstaged.
// Time O(bytes + T), space O(bytes + S).
TEST(admin_arena_refuses_a_base_of_another_size_or_unstaged) {
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    CHECK(maps.load(testsupport::dataDir(), &terrain, error));
    TiledMap map;
    std::string path;
    CHECK(!buildAdminArenaMap(arenaLayout("garden", 12, 12), maps, map, path, error));
    CHECK(!buildAdminArenaMap(arenaLayout("no_such_map", 12, 12), maps, map, path, error));
    std::vector<std::uint8_t> edits;
    CHECK(adminArenaEditsFromText("0120", 4, edits));
    CHECK_EQ(adminArenaEditsToText(edits), std::string("0120"));
    CHECK(!adminArenaEditsFromText("0130", 4, edits));
    CHECK(!adminArenaEditsFromText("012", 4, edits));
}

// Check that admin arena on a staged layout draws exactly like that map.
// Time O(items + bytes + T), space O(bytes + S).
TEST(admin_arena_on_a_staged_layout_draws_exactly_like_that_map) {
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    CHECK(maps.load(testsupport::dataDir(), &terrain, error));
    bool found = false;
    const Realm garden = maps.realmOfId("garden", found);
    CHECK(found);
    if (!found) return;
    const MapData& base = *maps.forRealm(Realm::Overworld);
    TiledMap built;
    std::string path;
    CHECK(buildAdminArenaMap(arenaLayout("garden", base.width(), base.height()), maps, built, path, error));
    CHECK(terrain.loadTiledMap(built, path, error, kAdminArenaRealm));
    MapData arena;
    arena.setId(kAdminArenaMapId);
    CHECK(arena.loadTiled(built, path, error, kAdminArenaRealm));
    const std::uint32_t revision = 1;
    SpriteCache sprites;
    sprites.build(content(), testsupport::dataDir());
    WorldRenderer renderer;
    renderer.setSprites(&sprites);
    renderer.setTerrain(&terrain);
    renderer.setWorldMaps(&maps);
    renderer.setAdminArenaMap(&arena, &revision);
    // Render the next frame.
    // Callback time O(T), space O(S) (including setRealm() and draw()).
    const auto frame = [&](Realm realm, Vec2 at) {
        WorldView view;
        view.setRealm(realm);
        const Camera camera = testsupport::frameCamera(256, at);
        Canvas canvas = Canvas::createVirtual(256, 256);
        renderer.draw(canvas, view, camera, at, 0);
        return canvas.getImageData(0, 0, 256, 256);
    };
    // A curved wall edge, open floor and the corner: the arena is Garden.
    for (const Vec2 at : {Vec2{3.5 * kTileSize, 2.5 * kTileSize}, Vec2{32 * kTileSize, 32 * kTileSize},
                          Vec2{1.5 * kTileSize, 1.5 * kTileSize}}) {
        const auto want = frame(garden, at);
        const auto got = frame(kAdminArenaRealm, at);
        CHECK(want.size() == got.size());
        CHECK(want == got);
        // And not two empty frames agreeing: Garden's art is on screen.
        int lit = 0;
        for (std::size_t i = 0; i + 3 < got.size(); i += 4) lit += (got[i] > 40 || got[i + 1] > 40 || got[i + 2] > 40);
        CHECK(lit > 256 * 256 / 4);
    }
}

// Check that admin arena keeps its terrain chunks from frame to frame.
// Time O(bytes + T), space O(bytes + S).
TEST(admin_arena_keeps_its_terrain_chunks_from_frame_to_frame) {
    // The arena is drawn through the chunk cache like any map. Each frame
    // used to empty that cache before drawing, so every frame baked a few
    // chunks, threw them away and painted the rest straight: dearer than a
    // map with no cache at all. Its chunks now pile up until the screen is
    // covered, and the picture is the straight one.
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    CHECK(maps.load(testsupport::dataDir(), &terrain, error));
    const MapData& base = *maps.forRealm(Realm::Overworld);
    TiledMap built;
    std::string path;
    CHECK(buildAdminArenaMap(arenaLayout("garden", base.width(), base.height()), maps, built, path, error));
    CHECK(terrain.loadTiledMap(built, path, error, kAdminArenaRealm));
    MapData arena;
    arena.setId(kAdminArenaMapId);
    CHECK(arena.loadTiled(built, path, error, kAdminArenaRealm));
    const std::uint32_t revision = 1;
    SpriteCache sprites;
    sprites.build(content(), testsupport::dataDir());
    // Get the renderer.
    // Callback time O(1), space O(1).
    const auto renderer = [&](bool cached) {
        auto made = std::make_unique<WorldRenderer>();
        made->setSprites(&sprites);
        made->setTerrain(&terrain);
        made->setWorldMaps(&maps);
        made->setAdminArenaMap(&arena, &revision);
        made->setTerrainCache(cached);
        return made;
    };
    const Vec2 at{32 * kTileSize, 32 * kTileSize};
    constexpr int kSide = 1024;
    // Render the next frame.
    // Callback time O(T), space O(S) (including setRealm() and draw()).
    const auto frame = [&](WorldRenderer& drawer) {
        WorldView view;
        view.setRealm(kAdminArenaRealm);
        Camera camera = testsupport::frameCamera(kSide, at);
        camera.userZoom = 0.25;
        camera.snapTo(at);
        Canvas canvas = Canvas::createVirtual(kSide, kSide);
        drawer.draw(canvas, view, camera, at, 0);
        return canvas.getImageData(0, 0, kSide, kSide);
    };
    const auto cached = renderer(true);
    frame(*cached);
    std::size_t first = 0, bytes = 0;
    cached->terrainCacheStats(first, bytes);
    CHECK(first > 0);
    std::vector<std::uint8_t> last;
    for (int i = 0; i < 40; ++i) last = frame(*cached);
    std::size_t chunks = 0;
    cached->terrainCacheStats(chunks, bytes);
    CHECK(chunks > first);
    const auto straight = renderer(false);
    CHECK(testsupport::differingPixels(frame(*straight), last, 1) == 0);
}
