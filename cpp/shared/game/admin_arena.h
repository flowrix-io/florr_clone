#pragma once
// The admin-hosted arena (kAdminArenaRealm) and the Tiled map it is.
//
// The arena is an ordinary Tiled map, built at run time rather than read off
// disk: the staged map it copies (its tile layers, art and authored collision
// shapes exactly as maps/README.md describes them), or a plain floor, with the
// host's edits laid over the top. Server and client build it with the same
// function from the same inputs -- the base map's id, the size, the two themes
// and the edit grid, which are all that travels (writeMapGrid) and all that is
// saved (the `adminArena` table) -- and the base map and its tileset are staged
// files the handshake's content hash already covers. So the arena draws and
// collides exactly like the map it was copied from, and an edit is a tile on a
// layer, never a hand-drawn square.
//
// The built document has, bottom to top:
//   arena_floor   scenery: the floor theme's tile on every cell, under
//                 everything, so a cell the base leaves bare is still floor;
//   <base layers> every TILE layer of the base map, in its order, with each
//                 colliding layer emptied on the cells the host opened. The
//                 base's object layers (doors, bands, NPCs, pads) and its map
//                 properties are not copied: a hosted game spawns nothing;
//   arena_walls   has_collision: the wall theme's tile on every cell the host
//                 walled, and on every boundary cell the base left open.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "shared/core/json.h"

namespace flix {

class TiledMap;
class WorldMaps;

/// A theme is a pair of tiles out of maps/tileset.tsj, named by their art. The
/// wall tile must carry a whole-cell collision shape -- a wall layer blocks
/// with its tiles' shapes, and an unshaped tile blocks nothing
/// (admin_arena_wall_themes_are_solid_tiles).
struct AdminArenaTheme {
    const char* name;
    const char* floor;
    const char* wall;
    std::uint32_t color;
};
inline constexpr std::array<AdminArenaTheme, 5> kAdminArenaThemes{
    {{"garden", "grass_c_0.svg", "castle_c_0.svg", 0x1EA761u},
     {"hel", "hel_c_0.svg", "dirt_c_0.svg", 0x8F0606u},
     {"desert", "desert_c_0.svg", "dirt_c_0.svg", 0xD9CFA4u},
     {"computer", "computer_ground_black.svg", "computer_ground_green.svg", 0x0F3D2Au},
     {"jungle", "grass2_c_0.svg", "dirt_c_0.svg", 0x15A12Fu}}};
// Get the admin arena theme.
// Time O(bytes), space O(1).
inline int adminArenaTheme(const std::string& name) {
    for (std::size_t i = 0; i < kAdminArenaThemes.size(); ++i)
        if (name == kAdminArenaThemes[i].name) return static_cast<int>(i);
    return -1;
}
inline constexpr int kAdminArenaMaxSize = 128;
inline constexpr int kAdminArenaMinSize = 4;

/// What the host did to one cell, over whatever the base map has there.
enum class AdminArenaEdit : std::uint8_t {
    Keep = 0, ///< the base map's cell, as authored
    Wall = 1, ///< a wall-theme tile on the arena_walls layer
    Open = 2, ///< every colliding base layer emptied here
};
inline constexpr std::uint8_t kAdminArenaEditMax = static_cast<std::uint8_t>(AdminArenaEdit::Open);

/// Everything the arena map is built from. Small on purpose: this, not the
/// map, is what is saved and what goes on the wire.
struct AdminArenaLayout {
    std::string base; ///< staged map id, or empty for a plain floor
    int cols = 0;
    int rows = 0;
    std::uint8_t floor = 1; ///< index into kAdminArenaThemes
    std::uint8_t wall = 0;
    std::vector<std::uint8_t> edits; ///< cols*rows AdminArenaEdit, row-major

    // Check whether the admin arena layout is valid.
    // Time O(1), space O(1).
    bool valid() const {
        return cols >= kAdminArenaMinSize && rows >= kAdminArenaMinSize && cols <= kAdminArenaMaxSize &&
               rows <= kAdminArenaMaxSize && floor < kAdminArenaThemes.size() &&
               wall < kAdminArenaThemes.size() &&
               edits.size() == static_cast<std::size_t>(cols) * static_cast<std::size_t>(rows);
    }
};

/// The id the built map carries, and the stem of the path it pretends to live
/// at (beside the staged maps, so the base's tileset references resolve).
inline constexpr const char* kAdminArenaMapId = "admin_arena";

/// Builds the arena's Tiled document and loads it into `out`. `pathOut` is the
/// path it was loaded as. False, with the reason, for a layout that is not
/// valid(), a base that is not staged or is another size, or a theme tile the
/// tileset lacks; the caller then has no arena map and keeps the coarse grid.
/// Build the admin arena map.
/// Time O(n^2 + T), space O(bytes + nodes + S).
bool buildAdminArenaMap(const AdminArenaLayout& layout, const WorldMaps& maps, TiledMap& out,
                        std::string& pathOut, std::string& errorOut);

/// The edit grid as saved in the `adminArena` table: one digit per cell.
/// Serialize the admin arena edits as text.
/// Time O(items + bytes), space O(bytes) (amortized).
std::string adminArenaEditsToText(const std::vector<std::uint8_t>& edits);
// Read the admin arena edits from text.
// Time O(bytes + items), space O(items + bytes) (amortized).
bool adminArenaEditsFromText(const std::string& text, std::size_t expected,
                             std::vector<std::uint8_t>& out);

} // namespace flix
