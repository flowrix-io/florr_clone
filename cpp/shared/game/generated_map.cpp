// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/game/generated_map.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <vector>

#include "shared/core/file.h"
#include "shared/game/constants.h"
#include "shared/game/difficulty.h"
#include "shared/game/rarity.h"
#include "shared/game/tiled_map.h"
#include "shared/game/worldgen.h"

namespace flix {
namespace {

using namespace worldgen;

constexpr std::uint32_t kGidFlipH = 0x80000000u;
constexpr std::uint32_t kGidFlipV = 0x40000000u;
constexpr std::uint32_t kGidFlipD = 0x20000000u;

// Corner bits of a tile: which of its corners are wall.
constexpr int kTL = 1, kTR = 2, kBR = 4, kBL = 8;

/// One corner Wang terrain: its edge (two corners), outer corner (one), inner
/// corner (three) and centre (four) tiles, as the tileset's `Everything` Wang
/// set lays them out -- the edge tile walls its LEFT two corners, the outer
/// corner its top-left one, the inner corner all but the top-right.
struct WangTerrain {
    const char* edge;
    const char* outer;
    const char* inner;
    const char* centre;
};

// Every wall but the circuit board's is one of these, so it has the rounded
// edge the author drew. The board is square-edged, as computer.tmj is: its
// traces are whole tiles (bakeChunk).
constexpr int kTerrainCount = 4;
enum TerrainClass : std::uint8_t { kDirt = 0, kWater = 1, kSewage = 2, kPrism = 3, kNone = 255 };
constexpr std::array<WangTerrain, kTerrainCount> kWang{{
    {"dirt_l_0.svg", "dirt_tl_0.svg", "dirt_tri_0.svg", "dirt_c_0.svg"},
    {"water_l_0.svg", "water_tl_0.svg", "water_tri_0.svg", "water_c_0.svg"},
    {"sewage_l_0.svg", "sewage_tl_0.svg", "sewage_tri_0.svg", "sewage_c_0.svg"},
    {"prism_l_0.svg", "prism_tl_0.svg", "prism_tri_0.svg", "prism_c_0.svg"},
}};
constexpr std::array<const char*, kTerrainCount> kWangLayerNames{{"dirt", "water", "sewage", "prism"}};
// Drawn bottom to top: water under the banks, as garden.tmj stacks them.
constexpr std::array<int, kTerrainCount> kWangLayerOrder{{kWater, kSewage, kDirt, kPrism}};

/// For every corner mask, the base tile (0 edge, 1 outer, 2 inner, 3 centre,
/// -1 none) and the flip bits that turn it into that mask. Derived from
/// orientInTile -- the transform the renderer and the collision reader turn a
/// cell by -- rather than tabulated by hand, so the art and the walls agree.
struct WangPick {
    int base = -1;
    std::uint32_t flipBits = 0;
};

/// The corners each of a set's four pieces covers as drawn: the walls' sets
/// all lay them out alike; the sewers' grate set draws its one-corner piece at
/// the top right and its three-corner piece open at the bottom right.
constexpr std::array<int, 4> kWallPieceMasks{{kTL | kBL, kTL, kTL | kBR | kBL, 15}};
constexpr std::array<int, 4> kGratePieceMasks{{kTL | kBL, kTR, kTL | kTR | kBL, 15}};

// Get the wang picks.
// Time O(1), space O(1).
std::array<WangPick, 16> wangPicks(const std::array<int, 4>& kBaseMasks) {
    const std::array<Vec2, 4> corners{{{0, 0}, {kTileSize, 0}, {kTileSize, kTileSize}, {0, kTileSize}}};
    constexpr std::array<int, 4> kCornerBits{{kTL, kTR, kBR, kBL}};
    std::array<WangPick, 16> picks{};
    for (int base = 0; base < 4; ++base) {
        for (int flags = 0; flags < 8; ++flags) {
            int mask = 0;
            for (int c = 0; c < 4; ++c) {
                if (!(kBaseMasks[static_cast<std::size_t>(base)] &
                      kCornerBits[static_cast<std::size_t>(c)]))
                    continue;
                const Vec2 to = orientInTile(corners[static_cast<std::size_t>(c)],
                                             static_cast<std::uint8_t>(flags));
                for (int k = 0; k < 4; ++k) {
                    if (std::abs(to.x - corners[static_cast<std::size_t>(k)].x) < 1.0 &&
                        std::abs(to.y - corners[static_cast<std::size_t>(k)].y) < 1.0) {
                        mask |= kCornerBits[static_cast<std::size_t>(k)];
                    }
                }
            }
            WangPick& pick = picks[static_cast<std::size_t>(mask)];
            if (pick.base >= 0) continue; // the first, least turned, wins
            pick.base = base;
            pick.flipBits = ((flags & kTileFlipHorizontal) ? kGidFlipH : 0u) |
                            ((flags & kTileFlipVertical) ? kGidFlipV : 0u) |
                            ((flags & kTileFlipDiagonal) ? kGidFlipD : 0u);
        }
    }
    return picks;
}

/// Which Wang terrain a wall corner is drawn in.
/// Get the terrain.
/// Time O(1), space O(1).
std::uint8_t terrainOf(bool open, int biome, int kind) {
    if (open) return kNone;
    if (biome == Infinite) return kPrism;
    // The circuit board is drawn square, a tile per cell, on its own layers.
    if (biome == Computer) return kNone;
    if (kind == KindWater) return biome == Sewers ? kSewage : kWater;
    return kDirt;
}

/// How far a chunk's corners reach past it for the passes below: each pass
/// reads a corner or two further, and the passes must settle the chunk's own
/// corners from cells every bake of every neighbour sees alike.
constexpr int kDiagonalPasses = 2;
/// joinGround: one pass over the edges, then these over the corners; each
/// reads and writes within two corners of where it decides.
constexpr int kJoinCornerPasses = 2;
constexpr int kJoinReach = 2 * (1 + kJoinCornerPasses);
/// markBridges reads two corners further on.
constexpr int kBridgeReach = 2;
constexpr int kCornerMargin = kJoinReach + kDiagonalPasses + kBridgeReach;

/// Whether an open generator cell is a bridge corner: a tunnel the generator
/// cut through a river of the plains, the desert or the jungle, which the
/// page draws as planks over the water.
/// Check the bridge cell.
/// Time O(1), space O(1).
bool bridgeCell(int biome, int kind) {
    return kind == KindWater && (biome == Garden || biome == Desert || biome == Jungle);
}

/// Makes the ground join wherever the generator's cells do.
///
/// Almost everywhere a cell is a tile CORNER, and two open corners side by
/// side always leave room to walk between them, which is what the generator's
/// joining counts on. Three kinds of tile break that:
///   - a sewer tile is sewage -- solid -- unless all four of its corners are
///     open and a grate deck covers it;
///   - a circuit-board tile is a whole square, solid when its own (top-left)
///     cell is wall;
///   - a bridge corner is the river, walkable only on a tile planked over
///     (markBridges: three corners open).
/// There, open corners side by side join nothing unless a walkable tile lies
/// along them, and two walkable tiles meeting only at a corner leave a gap no
/// wider than a point: a sewer platform touching a walkway at its corner, a
/// tunnel's elbow (a tunnel is widened to one side only), a one-cell crossing
/// between chunks, a tunnel run in from the next biome, a walkway running into
/// the board, a one-cell tunnel over a river. Each of those cut the world off,
/// or left a flower squeezing through the point where two solid squares touch.
///
/// So, opening corners (the safe direction, as in openDiagonals; a river
/// corner opened is planked over, as the generator's own crossings are):
///   - every pair of open corners side by side gets a tile along it walkable
///     at both, whichever needs fewer corners opened (the lower or right one
///     on a tie);
///   - round an open corner of the sewers or a bridge, tiles walkable at it
///     across the corner from each other get one of the two between them made
///     walkable (the board's own traces meet across corners by design).
/// Each pass reads the corners as they were when it started, as
/// openDiagonals' do, so a corner's fate depends only on cells within reach.
/// Join the ground.
/// Time O(rows * columns + tiles^2 + items), space O(1).
void joinGround(GeneratedCorners& c) {
    const int n = c.side;    // corners a side
    const int tiles = n - 1; // tiles a side
    // Look up the biome.
    // Callback time O(1), space O(1).
    const auto biome = [&](int x, int y) { return c.biome[c.at(x, y)]; };
    // Get the corners.
    // Callback time O(1), space O(1).
    const auto corners = [&](int x, int y) {
        return std::array<std::size_t, 4>{
            {c.at(x, y), c.at(x + 1, y), c.at(x + 1, y + 1), c.at(x, y + 1)}};
    };
    // Check for a bridge at the selected position.
    // Callback time O(1), space O(1).
    const auto bridge = [&](std::size_t i) { return (c.bridge[i] & kBridgeCorner) != 0; };
    // Get the closed.
    // Callback time O(1), space O(1).
    const auto closed = [&](int x, int y) {
        int k = 0;
        for (std::size_t i : corners(x, y))
            k += c.open[i] ? 0 : 1;
        return k;
    };
    // Check whether a bridge spans the cell.
    // Callback time O(1), space O(1).
    const auto bridged = [&](int x, int y) {
        for (std::size_t i : corners(x, y))
            if (c.open[i] && bridge(i)) return true;
        return false;
    };
    // Whether tile (x, y) can be walked on round its open corner i.
    // Check whether the position is walkable.
    // Callback time O(1), space O(1).
    const auto walkableAt = [&](int x, int y, std::size_t i) {
        if (biome(x, y) == Computer) return c.open[c.at(x, y)] != 0;
        if (biome(x, y) == Sewers) return closed(x, y) == 0;
        return !bridge(i) || closed(x, y) <= 1;
    };
    // How many corners open() opens to make tile (x, y) walkable round them
    // all: a bridge is planked over all four, though three would do.
    // Get the cost.
    // Callback time O(1), space O(1).
    const auto cost = [&](int x, int y) {
        if (biome(x, y) == Computer) return c.open[c.at(x, y)] ? 0 : 1;
        if (biome(x, y) == Sewers) return closed(x, y);
        return bridged(x, y) ? closed(x, y) : 0;
    };
    std::vector<std::size_t> opens;
    // Collect open cells in the Computer biome.
    // Callback time O(1), space O(1) (amortized).
    const auto open = [&](int x, int y) {
        if (biome(x, y) == Computer) {
            opens.push_back(c.at(x, y));
            return;
        }
        for (std::size_t i : corners(x, y))
            if (!c.open[i]) opens.push_back(i);
    };
    // Apply the pending change.
    // Callback time O(items), space O(1).
    const auto apply = [&] {
        for (std::size_t i : opens) {
            if (c.open[i]) continue;
            c.open[i] = 1;
            if (bridgeCell(c.biome[i], c.kind[i])) c.bridge[i] |= kBridgeCorner;
        }
        opens.clear();
    };
    // Check whether the point is inside the boundary.
    // Callback time O(1), space O(1).
    const auto inside = [&](int x, int y) { return x >= 0 && y >= 0 && x < tiles && y < tiles; };

    // Along every pair of open corners i, j side by side: tiles a and b lie
    // either side of the pair, b below or right of it.
    // Get the along.
    // Callback time O(1), space O(1).
    const auto along = [&](std::size_t i, std::size_t j, int ax, int ay, int bx, int by) {
        const bool hasA = inside(ax, ay), hasB = inside(bx, by);
        if (!hasA && !hasB) return;
        // Get the walkable.
        // Callback time O(1), space O(1).
        const auto walkable = [&](int x, int y) { return walkableAt(x, y, i) && walkableAt(x, y, j); };
        if ((hasA && walkable(ax, ay)) || (hasB && walkable(bx, by))) return;
        if (hasB && (!hasA || cost(bx, by) <= cost(ax, ay)))
            open(bx, by);
        else
            open(ax, ay);
    };
    for (int y = 0; y < n; ++y) {
        for (int x = 0; x < n; ++x) {
            const std::size_t i = c.at(x, y);
            if (!c.open[i]) continue;
            if (x + 1 < n && c.open[c.at(x + 1, y)]) along(i, c.at(x + 1, y), x, y - 1, x, y);
            if (y + 1 < n && c.open[c.at(x, y + 1)]) along(i, c.at(x, y + 1), x - 1, y, x, y);
        }
    }
    apply();

    // Round every open corner: tiles walkable at it across the corner from
    // each other, with neither between them walkable, get one between them
    // opened (the one needing fewer corners; the upper one on a tie).
    for (int pass = 0; pass < kJoinCornerPasses; ++pass) {
        for (int y = 1; y < tiles; ++y) {
            for (int x = 1; x < tiles; ++x) {
                const std::size_t i = c.at(x, y);
                if (!c.open[i]) continue;
                const bool tl = walkableAt(x - 1, y - 1, i), tr = walkableAt(x, y - 1, i);
                const bool br = walkableAt(x, y, i), bl = walkableAt(x - 1, y, i);
                // The two tiles between, the upper first.
                int ux, uy, lx, ly;
                if (tl && br && !tr && !bl) {
                    ux = x;
                    uy = y - 1;
                    lx = x - 1;
                    ly = y;
                } else if (tr && bl && !tl && !br) {
                    ux = x - 1;
                    uy = y - 1;
                    lx = x;
                    ly = y;
                } else
                    continue;
                if (!bridge(i) && biome(ux, uy) != Sewers && biome(lx, ly) != Sewers) continue;
                if (cost(ux, uy) <= cost(lx, ly))
                    open(ux, uy);
                else
                    open(lx, ly);
            }
        }
        if (opens.empty()) break;
        apply();
    }
}

/// Opens one corner of every tile whose corners hold one Wang terrain on a
/// diagonal only: the tileset has no piece for two opposite corners. Opening
/// is the safe direction -- it can join ground, never cut it. Each pass reads
/// the corners as they were when it started (not as it goes), so a corner's
/// fate depends only on the cells within a pass's reach of it, whichever
/// window it is baked in. A pair still standing after the last pass is drawn
/// as one corner of it.
/// Open the diagonals.
/// Time O(rows * columns + items), space O(rows * columns) (amortized).
void openDiagonals(GeneratedCorners& c) {
    const int size = c.side - 1;
    std::vector<std::size_t> opens;
    // A bridge corner is the river under the planks.
    // Choose terrain for this cell.
    // Callback time O(1), space O(1).
    const auto t = [&](std::size_t i) {
        return terrainOf(c.open[i] != 0 && !(c.bridge[i] & kBridgeCorner), c.biome[i], c.kind[i]);
    };
    for (int pass = 0; pass < kDiagonalPasses; ++pass) {
        opens.clear();
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const std::size_t tl = c.at(x, y), tr = c.at(x + 1, y), br = c.at(x + 1, y + 1),
                                  bl = c.at(x, y + 1);
                const std::uint8_t ta = t(tl), tb = t(tr), td = t(br), te = t(bl);
                for (int terrain = 0; terrain < kTerrainCount; ++terrain) {
                    const bool a = ta == terrain, b = tb == terrain, d = td == terrain,
                               e = te == terrain;
                    if (a && d && !b && !e)
                        opens.push_back(br);
                    else if (b && e && !a && !d)
                        opens.push_back(bl);
                }
            }
        }
        if (opens.empty()) break;
        for (std::size_t i : opens)
            c.open[i] = 1;
    }
}

/// Marks the tiles a bridge's planks lie on: three or four corners open, one
/// of them a bridge corner. Three, because a crossing that steps a row sideways
/// leaves the tiles at the step only three: without them the planks would stop
/// short and leave the river to swim. The river beside the run says which way it
/// goes -- water above and below, across; water left and right, down -- and
/// a tile with no planked neighbour along the run is an end. Read from the
/// corners with their margin, so a run's ends and turn come out the same in
/// both chunks a bridge crosses into.
/// Mark the bridges.
/// Time O(items^2), space O(1).
void markBridges(GeneratedCorners& c) {
    const int n = c.side;
    // Check whether the point is inside.
    // Callback time O(1), space O(1).
    const auto in = [&](int x, int y) { return x >= 0 && y >= 0 && x < n && y < n; };
    // Check for planks at this position.
    // Callback time O(1), space O(1).
    const auto planked = [&](int x, int y) {
        if (!in(x, y) || !in(x + 1, y + 1)) return false;
        const std::array<std::size_t, 4> k{
            {c.at(x, y), c.at(x + 1, y), c.at(x + 1, y + 1), c.at(x, y + 1)}};
        bool bridge = false;
        int open = 0;
        for (std::size_t i : k) {
            if (!c.open[i]) continue;
            ++open;
            if (c.bridge[i] & kBridgeCorner) bridge = true;
        }
        return bridge && open >= 3;
    };
    // Check for a river at this position.
    // Callback time O(1), space O(1).
    const auto river = [&](int x, int y) {
        if (!in(x, y)) return false;
        const std::size_t i = c.at(x, y);
        return !c.open[i] && terrainOf(false, c.biome[i], c.kind[i]) == kWater;
    };
    std::vector<std::uint8_t> tiles(static_cast<std::size_t>(n) * n, 0);
    for (int y = 0; y + 1 < n; ++y)
        for (int x = 0; x + 1 < n; ++x)
            if (planked(x, y)) tiles[c.at(x, y)] = 1;
    // Check for a tile.
    // Callback time O(1), space O(1).
    const auto isTile = [&](int x, int y) { return in(x, y) && tiles[c.at(x, y)] != 0; };
    for (int y = 0; y + 1 < n; ++y) {
        for (int x = 0; x + 1 < n; ++x) {
            if (!isTile(x, y)) continue;
            const bool across =
                river(x, y - 1) || river(x + 1, y - 1) || river(x, y + 2) || river(x + 1, y + 2);
            const bool down =
                river(x - 1, y) || river(x - 1, y + 1) || river(x + 2, y) || river(x + 2, y + 1);
            const bool vertical = down && !across;
            std::uint8_t f = kBridgeTile;
            // An end has nothing planked past it, nor to either side: a tile
            // the run turns or steps at is a middle.
            if (vertical) {
                f |= kBridgeVertical;
                const bool side = isTile(x - 1, y) || isTile(x + 1, y);
                if (!isTile(x, y - 1) && !side) f |= kBridgeStart;
                if (!isTile(x, y + 1) && !side) f |= kBridgeEnd;
            } else {
                const bool side = isTile(x, y - 1) || isTile(x, y + 1);
                if (!isTile(x - 1, y) && !side) f |= kBridgeStart;
                if (!isTile(x + 1, y) && !side) f |= kBridgeEnd;
            }
            c.bridge[c.at(x, y)] |= f;
        }
    }
}

/// The outline of a set of lattice cells, as closed loops of lattice corners:
/// every loop wound the same way round its inside, so a hole comes out wound
/// the other way.
/// Trace the loops.
/// Time O(n^2 + T), space O(edges * items) (including take()).
std::vector<std::vector<std::array<int, 2>>> traceLoops(const std::vector<std::uint8_t>& mask, int w,
                                                        int h) {
    // Check whether the point is inside.
    // Callback time O(1), space O(1).
    const auto in = [&](int x, int y) {
        return x >= 0 && y >= 0 && x < w && y < h && mask[static_cast<std::size_t>(y) * w + x];
    };
    // Directed boundary edges, keyed by their start corner. Directions: 0 +x,
    // 1 +y, 2 -x, 3 -y (y down), so the inside is always on the right.
    const int cw = w + 1;
    // At most two filled cells can leave an edge at a corner. Preserve
    // insertion order when two cells touch diagonally.
    struct Corner {
        std::array<std::uint8_t, 2> directions{};
        std::uint8_t size = 0;

        // Take the corner.
        // Time O(items), space O(1).
        bool take(int direction) {
            for (int i = 0; i < size; ++i) {
                if (directions[i] == direction) {
                    directions[i] = directions[--size];
                    return true;
                }
            }
            return false;
        }
    };
    std::vector<Corner> out(static_cast<std::size_t>(cw) * (h + 1));
    // Add the next entry.
    // Callback time O(1), space O(1).
    const auto add = [&](int x, int y, int dir) {
        Corner& corner = out[static_cast<std::size_t>(y) * cw + x];
        corner.directions[corner.size++] = static_cast<std::uint8_t>(dir);
    };
    int edges = 0;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (!in(x, y)) continue;
            if (!in(x, y - 1)) {
                add(x, y, 0);
                ++edges;
            }
            if (!in(x + 1, y)) {
                add(x + 1, y, 1);
                ++edges;
            }
            if (!in(x, y + 1)) {
                add(x + 1, y + 1, 2);
                ++edges;
            }
            if (!in(x - 1, y)) {
                add(x, y + 1, 3);
                ++edges;
            }
        }
    }
    constexpr std::array<int, 4> dx{{1, 0, -1, 0}};
    constexpr std::array<int, 4> dy{{0, 1, 0, -1}};
    std::vector<std::vector<std::array<int, 2>>> loops;
    std::size_t scan = 0;
    while (edges > 0) {
        // The first corner, in reading order, with an edge left starts a loop.
        while (!out[scan].size)
            ++scan;
        const int sx = static_cast<int>(scan % cw), sy = static_cast<int>(scan / cw);
        int x = sx, y = sy;
        int dir = out[scan].directions[0];
        out[scan].take(dir);
        --edges;
        std::vector<std::array<int, 2>> loop;
        loop.push_back({x, y});
        for (;;) {
            x += dx[static_cast<std::size_t>(dir)];
            y += dy[static_cast<std::size_t>(dir)];
            if (x == sx && y == sy) break;
            Corner& next = out[static_cast<std::size_t>(y) * cw + x];
            // At a corner two cells only touch at, keep turning right: the
            // inside stays on one side whichever loop the corner is put in.
            int pick = -1;
            for (int turn : {1, 0, 3}) {
                const int want = (dir + turn) % 4;
                if (next.take(want)) {
                    pick = want;
                    break;
                }
            }
            if (pick < 0) break; // cannot happen on a closed boundary
            --edges;
            if (pick != dir) loop.push_back({x, y});
            dir = pick;
        }
        loops.push_back(std::move(loop));
    }
    return loops;
}

// ---------------------------------------------------------------------------
// The document
// ---------------------------------------------------------------------------

// Encode the data as Base64.
// Time O(items + bytes), space O(bytes + items) (amortized).
std::string base64(const std::vector<std::uint32_t>& gids) {
    static const char* kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<std::uint8_t> bytes;
    bytes.reserve(gids.size() * 4);
    for (std::uint32_t g : gids) {
        bytes.push_back(static_cast<std::uint8_t>(g));
        bytes.push_back(static_cast<std::uint8_t>(g >> 8));
        bytes.push_back(static_cast<std::uint8_t>(g >> 16));
        bytes.push_back(static_cast<std::uint8_t>(g >> 24));
    }
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::uint32_t n =
            (static_cast<std::uint32_t>(bytes[i]) << 16) |
            (i + 1 < bytes.size() ? static_cast<std::uint32_t>(bytes[i + 1]) << 8 : 0u) |
            (i + 2 < bytes.size() ? static_cast<std::uint32_t>(bytes[i + 2]) : 0u);
        out.push_back(kAlphabet[(n >> 18) & 63]);
        out.push_back(kAlphabet[(n >> 12) & 63]);
        out.push_back(i + 1 < bytes.size() ? kAlphabet[(n >> 6) & 63] : '=');
        out.push_back(i + 2 < bytes.size() ? kAlphabet[n & 63] : '=');
    }
    return out;
}

// Get the property.
// Time O(log fields + bytes), space O(bytes).
Json property(const char* name, const char* type, Json value) {
    Json p = Json::object();
    p["name"] = name;
    p["type"] = type;
    p["value"] = std::move(value);
    return p;
}

// Get the tile layer.
// Time O(log fields + bytes + items), space O(bytes + items).
Json tileLayer(int id, const char* name, bool collides, const std::vector<std::uint32_t>& gids,
               int size, bool negates = false) {
    Json layer = Json::object();
    layer["id"] = id;
    layer["name"] = name;
    layer["type"] = "tilelayer";
    layer["width"] = size;
    layer["height"] = size;
    layer["x"] = 0;
    layer["y"] = 0;
    layer["opacity"] = 1;
    layer["visible"] = true;
    Json properties = Json::array();
    properties.push(property(kLayerCollisionProperty, "bool", collides));
    if (negates) properties.push(property(kLayerNegateProperty, "bool", true));
    layer["properties"] = std::move(properties);
    layer["encoding"] = "base64";
    layer["data"] = base64(gids);
    return layer;
}

/// Floor art per biome: the variants a tile picks among.
struct FloorArt {
    std::array<const char*, 5> variants;
    int count;
};
constexpr std::array<FloorArt, kBiomeCount> kFloors{{
    {{"grass_c_0.svg", "grass_c_1.svg", "grass_c_2.svg", "grass_c_3.svg"}, 4},
    {{"desert_c_0.svg", "desert_c_1.svg", "desert_c_2.svg", "desert_c_3.svg", "desert_c_4.svg"}, 5},
    {{"ocean_c_1.svg", "ocean_c_2.svg", "ocean_c_3.svg"}, 3},
    {{"computer_ground_black.svg"}, 1},
    {{"dirt2_c_0.svg", "dirt2_c_1.svg"}, 2},
    {{"dirt2_c_0.svg", "dirt2_c_1.svg"}, 2}, // ant_hell.tmj's ground, as the Ant Hell's
    {{"dirt2_c_0.svg", "dirt2_c_1.svg"}, 2}, // termite_mound.tmj's ground
    {{"sewage_c_0.svg"}, 1},
    {{"rainbow_c_0.svg"}, 1}, // the Infinite's turns through kRainbowTiles
    {{"grass2_c_0.svg", "grass2_c_1.svg", "grass2_c_2.svg", "grass2_c_3.svg"}, 4}, // jungle.tmj's
}};
constexpr int kRainbowTiles = 12;

// ---------------------------------------------------------------------------
// The sections
// ---------------------------------------------------------------------------

constexpr int kBlock = 4; // tiles per section-lattice block
constexpr int kZone = 8;  // blocks between zone seeds (32 tiles)
/// How far a block can be from its zone's lattice cell, in blocks: a block
/// joins one of the nine seeds round the lattice cell its nudged point is in,
/// and the nudge is under a block, so a zone's blocks lie within a lattice
/// cell and a block of its own.
constexpr int kZoneReach = kZone + 2;
static_assert(kZone * kBlock == kSectionZoneTiles, "generated_map.h names the zone's side");

// ---- Difficulty -------------------------------------------------------------
//
// A section's difficulty is read off one smooth field laid over the whole
// realm -- fractal Perlin noise, sampled at its zone's seed -- so it rises and
// falls gradually from zone to zone, hills of hard ground and valleys of easy,
// rather than every zone rolling a rarity of its own beside its neighbour's.
// It is a whole number from 0 (all common) to kEndlessTopDifficulty, so a
// section is a blend of the two tiers either side of it (difficulty.h) rather
// than one tier: about 90% ultra and 10% super at the top (the spawner leans
// toward ultra, spawnTierWeight). Only the endless
// realm's sections read it; drawn maps keep the difficulties they were drawn
// with.

/// The hardest a section of the endless realm gets.
constexpr double kEndlessTopDifficulty = 130.0;
/// The field's broadest swell, in zones from hill to hill (about 256 tiles):
/// the ground changes about half a tier a zone, so a flower walking a few
/// zones on finds the rarities round it moving.
constexpr int kDifficultyWavelengthZones = 8;
/// Octaves of detail over it, each half the size and kDifficultyGain the
/// height. A gain under a half keeps the detail from steepening the slopes:
/// an octave's slope is its height times its frequency.
constexpr int kDifficultyOctaves = 3;
constexpr double kDifficultyGain = 0.35;
/// How sharply the field's -1..1 is stretched over 0..top: the octaves' sum
/// gathers round the middle, so it is spread out until both ends are reached
/// over a fair share of the ground.
constexpr double kDifficultyContrast = 2.3;
/// The rainbow Infinite sits this much harder than the ground beside it
/// (still no harder than the top).
constexpr double kInfiniteDifficultyBonus = 15.0;
/// Round the door the field is eased down to nothing: common within the
/// first of these (in zones), its own value from the second on.
constexpr double kDoorCalmZones = 1.5;
constexpr double kDoorRampZones = 8.0;

// ---- Mob density -------------------------------------------------------------
//
// A second field, its own noise, says how thick a section's mobs stand: a
// multiplier on kTargetMobDensity (server/systems/spawning.h) from
// kMinMobDensity to kMaxMobDensity. The noise is stretched by
// kDensityContrast over 0..1 and then squared, so the field's middle is
// 1.1x and most of the realm is near it (on the shipped seed: median 1.1x,
// two thirds at 1.2x or under) and the swarms are the tops of the field's
// high hills -- about 6% of sections at 1.5x or more, about one in a thousand
// at 1.9x or more. Its
// hills are smaller than the difficulty's and independent of them, so a
// swarm can be on easy ground or hard.

constexpr double kMinMobDensity = 0.8;
constexpr double kMaxMobDensity = 2.0;
/// The field's broadest swell, in zones from hill to hill (about 192 tiles).
constexpr int kDensityWavelengthZones = 6;
/// The -1..1 field is stretched by this over 0..1 before it is squared: kept
/// low so the very top is a summit few hills reach. The square puts the
/// middle at 1.1x and saves the top for the peaks.
constexpr double kDensityContrast = 1.5;

// The world's period holds a whole number of every octave's lattice squares.
static_assert(kPeriodUnit % (kDifficultyWavelengthZones * kSectionZoneTiles) == 0 &&
              kPeriodUnit % (kDensityWavelengthZones * kSectionZoneTiles) == 0 &&
              (kDensityWavelengthZones * kSectionZoneTiles) % (1 << (kDifficultyOctaves - 1)) == 0);

/// Perlin gradient noise at (x, y), about -0.7..0.7: a gradient at each
/// point of a lattice of `scale`-tile squares, wrapped at the world's period, one of eight directions by its hash, blended with the
/// quintic fade. Arithmetic only, so client and server read the same field.
/// Get the perlin.
/// Time O(1), space O(1).
double perlin(double x, double y, int scale, std::uint32_t seed) {
    static constexpr double kD = 0.70710678118654752;
    static constexpr std::array<std::array<double, 2>, 8> kGradients{
        {{{1, 0}}, {{-1, 0}}, {{0, 1}}, {{0, -1}}, {{kD, kD}}, {{-kD, kD}}, {{kD, -kD}}, {{-kD, -kD}}}};
    const double fx = std::floor(x), fy = std::floor(y);
    const int ix = static_cast<int>(fx), iy = static_cast<int>(fy);
    const double dx = x - fx, dy = y - fy;
    // Draw a dot.
    // Callback time O(1), space O(1).
    const auto dot = [&](int cx, int cy) {
        const auto& g = kGradients[hash2(wrapLattice(ix + cx, scale), wrapLattice(iy + cy, scale), seed) & 7u];
        return g[0] * (dx - cx) + g[1] * (dy - cy);
    };
    // Smooth the transition between noise samples.
    // Callback time O(1), space O(1).
    const auto fade = [](double t) { return t * t * t * (t * (t * 6.0 - 15.0) + 10.0); };
    const double u = fade(dx), v = fade(dy);
    const double top = dot(0, 0) + u * (dot(1, 0) - dot(0, 0));
    const double bottom = dot(0, 1) + u * (dot(1, 1) - dot(0, 1));
    return top + v * (bottom - top);
}

/// Fractal (fBm) Perlin noise at (x, y), normalised to about -1..1. `scale` is
/// the tiles one unit of x and y stands for.
/// Get the fractal noise.
/// Time O(1), space O(1).
double fractalNoise(double x, double y, int scale, std::uint32_t seed) {
    double sum = 0.0, amplitude = 1.0, total = 0.0, frequency = 1.0;
    for (int octave = 0; octave < kDifficultyOctaves; ++octave) {
        sum += amplitude * perlin(x * frequency, y * frequency, scale >> octave, hash2(octave, 0x0c7a, seed));
        total += amplitude;
        amplitude *= kDifficultyGain;
        frequency *= 2.0;
    }
    return sum / (total * 0.7);
}

// ---- Area names -------------------------------------------------------------
//
// Every section is an AREA with a name of its own, made from its key: the same
// name wherever and whenever it is baked, on every client. A place word in its
// biome's own vocabulary, so the name says where you are, put together with a
// descriptive word or an invented proper name in one of a few patterns:
// "Verdant Glade", "Coradell Reef", "The Dunes of Korvalen", "Thessa's
// Mainframe", "The Molten Furnace".

struct AreaWords {
    std::array<const char*, 8> places;
    std::array<const char*, 6> describing;
};
constexpr std::array<AreaWords, kBiomeCount> kAreaWords{{
    {{{"Plains", "Fields", "Garden", "Greens", "Grassland", "Hollow", "Downs", "Meadow"}},
     {{"Verdant", "Blooming", "Sunlit", "Mossy", "Clover", "Dewy"}}},
    {{{"Dunes", "Sands", "Wastes", "Flats", "Barrens", "Expanse", "Mesa", "Oasis"}},
     {{"Scorched", "Shifting", "Golden", "Sunbaked", "Dusty", "Endless"}}},
    {{{"Reef", "Shallows", "Lagoon", "Shoals", "Deeps", "Strait", "Atoll", "Coast"}},
     {{"Sunken", "Coral", "Tidal", "Brackish", "Misty", "Azure"}}},
    {{{"Mainframe", "Circuit", "Grid", "Array", "Network", "Core", "Motherboard", "Datastream"}},
     {{"Binary", "Glitched", "Humming", "Overclocked", "Static", "Encrypted"}}},
    {{{"Burrows", "Tunnels", "Colony", "Warrens", "Nest", "Chambers", "Hive", "Depths"}},
     {{"Crawling", "Winding", "Teeming", "Earthen", "Shadowed", "Burrowed"}}},
    {{{"Embers", "Furnace", "Cinders", "Crucible", "Kiln", "Forge", "Hearth", "Ashes"}},
     {{"Burning", "Smoldering", "Molten", "Blazing", "Ashen", "Seared"}}},
    {{{"Mound", "Spires", "Galleries", "Earthworks", "Towers", "Hives", "Combs", "Pillars"}},
     {{"Gnawed", "Hollowed", "Crumbling", "Towering", "Riddled", "Sunbaked"}}},
    {{{"Drains", "Culverts", "Sluice", "Outflow", "Cisterns", "Gutters", "Pipes", "Channels"}},
     {{"Murky", "Rusted", "Dripping", "Foul", "Echoing", "Slimy"}}},
    {{{"Prism", "Spectrum", "Expanse", "Aurora", "Kaleidoscope", "Radiance", "Horizon", "Refraction"}},
     {{"Shimmering", "Radiant", "Iridescent", "Boundless", "Chromatic", "Dazzling"}}},
    {{{"Jungle", "Thicket", "Canopy", "Wilds", "Tangle", "Undergrowth", "Bayou", "Rainforest"}},
     {{"Overgrown", "Tangled", "Humid", "Steaming", "Emerald", "Untamed"}}},
}};
/// Said of any biome, beside its own words.
constexpr std::array<const char*, 8> kAnyDescribing{
    {"Whispering", "Forgotten", "Hidden", "Silent", "Lost", "Ancient", "Wandering", "Distant"}};
// A proper name alternates consonants and vowels so it can be said aloud: every
// start ends in a vowel, every join is consonant-vowel, every end begins with a
// consonant ("Thessa", "Kelwyn", "Halidor").
constexpr std::array<const char*, 32> kNameStarts{
    {"A",   "E",  "O",  "Ma", "Ja", "Ca",  "Li", "Lu", "Be",  "Bra", "Cha",
     "Cla", "Co", "Da", "De", "Ga", "Gre", "Ha", "He", "Jo",  "Ju",  "Ka",
     "Ke",  "Mi", "Na", "No", "Ro", "Sa",  "Se", "Ta", "The", "Vi"}};
constexpr std::array<const char*, 8> kNameJoins{{"li", "ri", "na", "la", "le", "ni", "ti", "mi"}};
constexpr std::array<const char*, 20> kNameEnds{{"na",  "la",  "ra",  "ssa", "ny",  "ly",  "ry",
                                                 "lie", "rie", "nah", "len", "ran", "wen", "son",
                                                 "ton", "rin", "lyn", "van", "dor", "lwyn"}};
constexpr std::array<const char*, 32> kLocationNameStarts{
    {"Ma", "Ka", "Sa", "Ta", "Na", "Ra", "Am", "An", "Ar", "Da", "Di", "Fa", "Ha", "Hi", "In", "Ja",
     "Ji", "Ke", "Ki", "La", "Le", "Lu", "Me", "Mi", "Mo", "Ni", "No", "Om", "Pa", "Re", "Ro", "Su"}};
constexpr std::array<const char*, 32> kLocationNameJoins{
    {"ri", "na", "la", "ra",  "mi", "ni", "ta", "ka", "sa", "ya", "va", "da", "ma", "no", "ro", "to",
     "ki", "si", "zi", "sha", "li", "di", "ha", "ja", "ku", "mu", "nu", "ru", "su", "te", "ti", "vi"}};
constexpr std::array<const char*, 32> kLocationNameEnds{
    {"a",  "o",  "i",  "ra", "na", "la", "ta", "ka", "ya", "ma", "sa", "ri", "ni", "li", "ki", "mi",
     "ro", "to", "no", "lo", "ko", "do", "an", "in", "en", "ar", "ir", "al", "el", "im", "am", "os"}};

// Get the area name.
// Time O(bytes), space O(bytes).
std::string areaName(int biome, std::uint64_t key, std::uint32_t seed) {
    // A fresh draw per choice, all from the key.
    std::uint32_t h =
        hash2(static_cast<std::int32_t>(static_cast<std::uint32_t>(key)),
              static_cast<std::int32_t>(static_cast<std::uint32_t>(key >> 32)), seed ^ 0xa4ea5u);
    // Render the selected item.
    // Callback time O(1), space O(1).
    const auto draw = [&](std::size_t n) {
        h = hash2(static_cast<std::int32_t>(h), 0x7a3e, seed);
        return static_cast<std::size_t>(h % n);
    };
    const AreaWords& words =
        kAreaWords[static_cast<std::size_t>(std::clamp(biome, 0, kBiomeCount - 1))];
    const std::string place = words.places[draw(words.places.size())];
    // Get the describing.
    // Callback time O(bytes), space O(bytes).
    const auto describing = [&]() -> std::string {
        // Two in three of the biome's own, else one said of anywhere.
        return draw(3) < 2 ? words.describing[draw(words.describing.size())]
                           : kAnyDescribing[draw(kAnyDescribing.size())];
    };
    // Get the proper.
    // Callback time O(bytes), space O(bytes).
    const auto proper = [&]() {
        std::string name = kNameStarts[draw(kNameStarts.size())];
        if (draw(2) == 0) name += kNameJoins[draw(kNameJoins.size())];
        name += kNameEnds[draw(kNameEnds.size())];
        return name;
    };
    // Get the country.
    // Callback time O(bytes), space O(bytes).
    const auto country = [&]() {
        std::string name = kLocationNameStarts[draw(kLocationNameStarts.size())];
        name += kLocationNameJoins[draw(kLocationNameJoins.size())];
        name += kLocationNameEnds[draw(kLocationNameEnds.size())];
        return name;
    };
    // Each word drawn in its own statement: the operands of a + are evaluated
    // in no set order, and every draw moves h, so a compiler that took the
    // right-hand word first would name the area differently (worldgen.html
    // draws them left to right).
    switch (draw(8)) {
        case 0:
        case 1:
        case 2: { // Verdant Plains (Marika)
            const std::string first = describing();
            return first + " " + place + " (" + country() + ")";
        }
        case 3:
        case 4:
            return country() + " " + place; // Marika Plains
        case 5:
            return "The " + place + " of " + country(); // The Dunes of Korvalen
        case 6:
            return proper() + "'s " + place; // Thessa's Mainframe
        case 7: {                            // Kelwyn Molten Furnace
            const std::string first = proper();
            return first + " " + describing() + " " + place;
        }
        default:
            return "The " + describing() + " " + place; // The Molten Furnace
    }
}

// Get the floor div.
// Time O(1), space O(1).
int floorDiv(int a, int b) {
    return a / b - ((a % b != 0) && ((a < 0) != (b < 0)) ? 1 : 0);
}

// Get the pair key.
// Time O(1), space O(1).
std::uint64_t pairKey(int x, int y) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) |
           static_cast<std::uint32_t>(y);
}

/// Realm coordinates of generator corner (gx, gy). The realm's (0, 0) is the
/// generator's: tiles and chunks are the same numbers in both.
/// Get the realm of corner.
/// Time O(1), space O(1).
Vec2 realmOfCorner(double gx, double gy) {
    return {gx * kTileSize, gy * kTileSize};
}

} // namespace

struct GeneratedWorld::Palette {
    std::unordered_map<std::string, std::uint32_t> gidByArt;
    std::array<std::array<std::uint32_t, 4>, kTerrainCount> wang{};
    std::array<std::vector<std::uint32_t>, kBiomeCount> floors;
    std::uint32_t chip = 0;
    /// The circuit board, as computer.tmj draws it: a green trace and a
    /// water trace, each a whole square tile.
    std::uint32_t board = 0, boardWater = 0;
    std::array<WangPick, 16> picks{};
    /// The sewers, as sewers.tmj builds them: sewage over the whole floor,
    /// colliding; a grate deck over it wherever all four corners are walkway,
    /// cancelling it; and the railings round the decks, picked from the
    /// tileset's corner Wang set of grates.
    std::uint32_t sewage = 0;
    std::array<std::uint32_t, 4> grate{}; // edge, one corner, three corners, deck
    std::array<WangPick, 16> gratePicks{};
    /// A bridge's planks: its end piece and its two middles (garden.tmj).
    std::uint32_t bridgeEnd = 0;
    std::array<std::uint32_t, 2> bridgeMiddle{};

    // Get the gid.
    // Time O(bytes), space O(bytes) (expected).
    std::uint32_t gid(const std::string& art, std::string& missing) const {
        const auto it = gidByArt.find(art);
        if (it != gidByArt.end()) return it->second;
        if (missing.empty()) missing = art;
        return 0;
    }
};

// Parse the generated map entry.
// Time O(bytes + log fields), space O(bytes).
bool parseGeneratedMapEntry(const Json& entry, GeneratedMapSpec& out, std::string& errorOut) {
    if (!isGeneratedMapEntry(entry)) {
        errorOut = "not a generated map entry";
        return false;
    }
    out.id = entry["generated"].asString();
    out.seed = entry["seed"].asString();
    if (out.id.empty() || out.id.find_first_of("/\\.:#@") != std::string::npos) {
        errorOut = "a generated realm needs a plain id (\"generated\": \"<id>\")";
        return false;
    }
    return true;
}

// Initialize the generated world.
// Time O(1), space O(1).
GeneratedWorld::GeneratedWorld() = default;
// Release resources held by the generated world.
// Time O(1), space O(1).
GeneratedWorld::~GeneratedWorld() = default;

// Create a world from the generation settings.
// Time O(n^2 + T), space O(bytes + S) (expected).
std::shared_ptr<GeneratedWorld> GeneratedWorld::create(const GeneratedMapSpec& spec,
                                                       const std::string& dataDir,
                                                       std::string& errorOut) {
    std::shared_ptr<GeneratedWorld> world(new GeneratedWorld());
    world->spec_ = spec;
    world->dataDir_ = dataDir;
    world->gen_ = std::make_unique<Generator>(spec.seed);
    world->variantSeed_ = world->gen_->sub(300);
    world->raritySeed_ = world->gen_->sub(301);
    world->zoneSeed_ = world->gen_->sub(302);
    world->zoneJitter_ = world->gen_->sub(303);
    world->difficultySeed_ = world->gen_->sub(304);
    world->densitySeed_ = world->gen_->sub(305);

    // ---- The tileset: read once, embedded in every chunk ----
    const std::string tilesetPath = dataDir + "/tileset.tsj";
    Json tileset;
    std::string parseError;
    if (!Json::parseFile(tilesetPath, tileset, parseError)) {
        errorOut = "generated realm " + spec.id + ": could not read " + tilesetPath + ": " + parseError;
        return nullptr;
    }
    auto palette = std::make_unique<Palette>();
    for (const Json& tile : tileset["tiles"].items()) {
        palette->gidByArt[fileNameOf(tile["image"].asString())] =
            static_cast<std::uint32_t>(1 + tile["id"].asInt());
    }
    std::string missing;
    for (int t = 0; t < kTerrainCount; ++t) {
        const WangTerrain& w = kWang[static_cast<std::size_t>(t)];
        palette->wang[static_cast<std::size_t>(t)] = {
            palette->gid(w.edge, missing), palette->gid(w.outer, missing),
            palette->gid(w.inner, missing), palette->gid(w.centre, missing)};
    }
    for (int b = 0; b < kBiomeCount; ++b) {
        auto& floor = palette->floors[static_cast<std::size_t>(b)];
        if (b == Infinite) {
            for (int k = 0; k < kRainbowTiles; ++k)
                floor.push_back(palette->gid("rainbow_c_" + std::to_string(k) + ".svg", missing));
            continue;
        }
        const FloorArt& f = kFloors[static_cast<std::size_t>(b)];
        for (int k = 0; k < f.count; ++k)
            floor.push_back(palette->gid(f.variants[static_cast<std::size_t>(k)], missing));
    }
    palette->sewage = palette->gid("sewage_c_0.svg", missing);
    palette->grate = {palette->gid("grate_l_0.svg", missing), palette->gid("grate_tr_0.svg", missing),
                      palette->gid("grate_tli_0.svg", missing), palette->gid("grate_c_0.svg", missing)};
    palette->gratePicks = wangPicks(kGratePieceMasks);
    palette->bridgeEnd = palette->gid("bridge_r_0.svg", missing);
    palette->bridgeMiddle = {palette->gid("bridge_c_0.svg", missing),
                             palette->gid("bridge_c_1.svg", missing)};
    palette->chip = palette->gid("microchip.svg", missing);
    palette->board = palette->gid("computer_ground_green.svg", missing);
    palette->boardWater = palette->gid("water_computer.svg", missing);
    palette->picks = wangPicks(kWallPieceMasks);
    if (!missing.empty()) {
        errorOut = "generated realm " + spec.id + ": tileset.tsj has no tile " + missing;
        return nullptr;
    }
    world->palette_ = std::move(palette);
    tileset["firstgid"] = 1;
    world->tilesetRef_ = std::move(tileset);

    // ---- The door ----
    // The roomy open ground -- a corner with open ground all round it -- of a
    // plain, a desert or a reef nearest the generator's origin; never inside
    // a nest, a board, the sewers or the Infinite.
    // Check for enough open space.
    // Callback time O(T), space O(S) (including cell()).
    const auto roomy = [&](int x, int y) {
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx)
                if (world->cell(x + dx, y + dy).cell == Wall) return false;
        return true;
    };
    constexpr int kDoorSearch = 600;
    bool found = false;
    int doorX = 0, doorY = 0;
    for (int radius = 0; radius < kDoorSearch && !found; ++radius) {
        double best = 1e18;
        for (int y = -radius; y <= radius; ++y) {
            for (int x = -radius; x <= radius; ++x) {
                if (std::max(std::abs(x), std::abs(y)) != radius) continue;
                const int b = world->cell(x, y).biome;
                if (b != Garden && b != Desert && b != Ocean) continue;
                if (!roomy(x, y)) continue;
                const double d = std::hypot(x, y);
                if (d < best) {
                    best = d;
                    doorX = x;
                    doorY = y;
                    found = true;
                }
            }
        }
    }
    if (!found) {
        errorOut = "generated realm " + spec.id +
                   ": the seed leaves no open plain, desert or reef within " +
                   std::to_string(kDoorSearch) + " cells of its origin (try another seed)";
        return nullptr;
    }
    world->door_ = realmOfCorner(doorX, doorY);
    world->zoneOf(floorDiv(doorX, kBlock), floorDiv(doorY, kBlock), world->doorZoneI_,
                  world->doorZoneJ_);
    return world;
}

// ---------------------------------------------------------------------------
// Cells
// ---------------------------------------------------------------------------

// Get the gen chunk.
// Time O(T), space O(S) (including chunk()).
const Chunk& GeneratedWorld::genChunk(int gcx, int gcy) {
    gcx = wrapLattice(gcx, kChunk);
    gcy = wrapLattice(gcy, kChunk);
    const std::uint64_t key = pairKey(gcx, gcy);
    if (auto* had = genChunks_.find(key)) return **had;
    return *genChunks_.put(key, std::make_shared<const Chunk>(gen_->chunk(gcx, gcy)));
}

// Get the cell.
// Time O(T), space O(S) (including genChunk()).
GeneratedWorld::Cell GeneratedWorld::cell(int gx, int gy) {
    const int gcx = floorDiv(gx, kChunk), gcy = floorDiv(gy, kChunk);
    const Chunk& c = genChunk(gcx, gcy);
    const std::size_t i = static_cast<std::size_t>(gy - gcy * kChunk) * kChunk +
                          static_cast<std::size_t>(gx - gcx * kChunk);
    return Cell{c.cells[i], c.biome[i], c.kind[i]};
}

// Build the ground.
// Time O(chunks + cells + T), space O(cells + S) (including chunk generation).
void GeneratedWorld::ground(int x0, int y0, int w, int h, std::vector<Ground>& out) {
    out.assign(static_cast<std::size_t>(std::max(0, w)) * static_cast<std::size_t>(std::max(0, h)),
               Ground{});
    if (w <= 0 || h <= 0) return;
    // A generator chunk at a time, rather than a cache lookup a tile.
    const int gcx0 = floorDiv(x0, kChunk), gcx1 = floorDiv(x0 + w - 1, kChunk);
    const int gcy0 = floorDiv(y0, kChunk), gcy1 = floorDiv(y0 + h - 1, kChunk);
    for (int gcy = gcy0; gcy <= gcy1; ++gcy) {
        for (int gcx = gcx0; gcx <= gcx1; ++gcx) {
            const Chunk& c = genChunk(gcx, gcy);
            const int ax = std::max(x0, gcx * kChunk), bx = std::min(x0 + w, (gcx + 1) * kChunk);
            const int ay = std::max(y0, gcy * kChunk), by = std::min(y0 + h, (gcy + 1) * kChunk);
            for (int y = ay; y < by; ++y) {
                for (int x = ax; x < bx; ++x) {
                    const std::size_t from = static_cast<std::size_t>(y - gcy * kChunk) * kChunk +
                                             static_cast<std::size_t>(x - gcx * kChunk);
                    Ground& g = out[static_cast<std::size_t>(y - y0) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(x - x0)];
                    g.cell = c.cells[from];
                    g.biome = c.biome[from];
                    g.kind = c.kind[from];
                }
            }
        }
    }
}

// Get the corners.
// Time O(rows * columns + items + T), space O(items + S).
GeneratedCorners GeneratedWorld::corners(int cx, int cy) {
    GeneratedCorners c;
    // Generator coordinates of the chunk's first tile, less the margin the
    // diagonal passes read. In the copy round the origin, whichever was asked
    // for: they pick the tiles' variants too.
    cx = wrapLattice(cx, kChunk);
    cy = wrapLattice(cy, kChunk);
    const int gx0 = cx * kEndlessChunkTiles;
    const int gy0 = cy * kEndlessChunkTiles;
    c.side = kEndlessChunkTiles + 1 + 2 * kCornerMargin;
    c.x0 = gx0 - kCornerMargin;
    c.y0 = gy0 - kCornerMargin;
    const std::size_t n = static_cast<std::size_t>(c.side) * c.side;
    c.open.resize(n);
    c.biome.resize(n);
    c.kind.resize(n);
    c.bridge.assign(n, 0);
    for (int y = 0; y < c.side; ++y) {
        for (int x = 0; x < c.side; ++x) {
            const Cell at = cell(c.x0 + x, c.y0 + y);
            const std::size_t i = c.at(x, y);
            c.open[i] = at.cell != Wall ? 1 : 0;
            c.biome[i] = at.biome;
            c.kind[i] = at.kind;
            // The page draws a tunnel through water as planks in the two
            // biomes it gives a bridge colour, and as floor everywhere else.
            if (at.cell == Tunnel && bridgeCell(at.biome, at.kind)) c.bridge[i] = kBridgeCorner;
        }
    }
    joinGround(c);
    openDiagonals(c);
    markBridges(c);
    // Trim the margin: what is left is exactly the chunk's own 49 x 49.
    GeneratedCorners out;
    out.side = kEndlessChunkTiles + 1;
    out.x0 = gx0;
    out.y0 = gy0;
    const std::size_t m = static_cast<std::size_t>(out.side) * out.side;
    out.open.resize(m);
    out.biome.resize(m);
    out.kind.resize(m);
    out.bridge.resize(m);
    for (int y = 0; y < out.side; ++y) {
        for (int x = 0; x < out.side; ++x) {
            const std::size_t from = c.at(x + kCornerMargin, y + kCornerMargin), to = out.at(x, y);
            out.open[to] = c.open[from];
            out.biome[to] = c.biome[from];
            out.kind[to] = c.kind[from];
            out.bridge[to] = c.bridge[from];
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Chunks
// ---------------------------------------------------------------------------

// Cache the chunk.
// Time O(n + T), space O(nodes + bytes + S).
bool GeneratedWorld::bakeChunk(int cx, int cy, TiledMap& out, std::string& errorOut) {
    const int size = kEndlessChunkTiles;
    const GeneratedCorners c = corners(cx, cy);
    const Palette& p = *palette_;
    const std::size_t tiles = static_cast<std::size_t>(size) * size;
    std::vector<std::uint32_t> floor(tiles, 0), chips(tiles, 0), board(tiles, 0), boardWater(tiles, 0);
    std::vector<std::uint32_t> sewage(tiles, 0), decks(tiles, 0), rails(tiles, 0), bridges(tiles, 0);
    std::array<std::vector<std::uint32_t>, kTerrainCount> wang;
    for (auto& layer : wang)
        layer.assign(tiles, 0);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const std::size_t t = static_cast<std::size_t>(y) * size + x;
            const std::size_t tl = c.at(x, y);
            // The biome a TILE belongs to: its top-left corner's.
            const int b = c.biome[tl];
            const std::vector<std::uint32_t>& variants = p.floors[static_cast<std::size_t>(b)];
            const int gx = c.x0 + x, gy = c.y0 + y;
            // The rainbow turns along the diagonal (each tile spans two steps
            // of hue corner to corner, so neighbours meet in one colour); the
            // other floors scatter their variants.
            floor[t] = b == Infinite ? variants[static_cast<std::size_t>(
                                           ((gx + gy) % kRainbowTiles + kRainbowTiles) % kRainbowTiles)]
                                     : variants[hash2(gx, gy, variantSeed_) % variants.size()];
            const std::array<std::size_t, 4> corner{
                {tl, c.at(x + 1, y), c.at(x + 1, y + 1), c.at(x, y + 1)}};
            constexpr std::array<int, 4> kBits{{kTL, kTR, kBR, kBL}};
            if (b == Sewers) {
                // Sewage under everything, walked on only where a deck covers
                // it; a walkway is its open corners, whatever biome they are
                // in, so one running out of the sewers carries on to its end.
                floor[t] = 0;
                sewage[t] = p.sewage;
                int walk = 0;
                for (int k = 0; k < 4; ++k)
                    if (c.open[corner[static_cast<std::size_t>(k)]])
                        walk |= kBits[static_cast<std::size_t>(k)];
                if (walk == (kTL | kBR)) walk = kTL;
                if (walk == (kTR | kBL)) walk = kTR;
                if (walk == 15) {
                    decks[t] = p.grate[3];
                } else if (walk != 0) {
                    const WangPick& pick = p.gratePicks[static_cast<std::size_t>(walk)];
                    if (pick.base >= 0)
                        rails[t] = p.grate[static_cast<std::size_t>(pick.base)] | pick.flipBits;
                }
            }
            // Planks, as garden.tmj lays them: an end piece on each bank and
            // the two middles between, turned for a bridge running down.
            if (c.bridge[tl] & kBridgeTile) {
                const std::uint8_t f = c.bridge[tl];
                const std::uint32_t roll = hash2(gx, gy, variantSeed_ ^ 0xb21d6e5u);
                const bool vertical = (f & kBridgeVertical) != 0;
                std::uint32_t gid;
                if (f & kBridgeStart) {
                    gid = p.bridgeEnd;
                } else if (f & kBridgeEnd) {
                    gid = p.bridgeEnd | (vertical ? kGidFlipV : kGidFlipH);
                } else {
                    gid = p.bridgeMiddle[roll & 1u] |
                          ((roll & 2u) ? (vertical ? kGidFlipV : kGidFlipH) : 0u);
                }
                // A turn across the run is the same piece the other way up.
                if (roll & 4u) gid ^= vertical ? kGidFlipH : kGidFlipV;
                if (vertical) gid |= kGidFlipD;
                bridges[t] = gid;
            }
            // The board's walls are square, each on the tile whose top-left
            // corner it is: a chip, a water trace or a green one.
            if (!c.open[tl] && b == Computer) {
                if (c.kind[tl] == KindChip)
                    chips[t] = p.chip;
                else if (c.kind[tl] == KindWater)
                    boardWater[t] = p.boardWater;
                else
                    board[t] = p.board;
            }

            for (int terrain = 0; terrain < kTerrainCount; ++terrain) {
                // A sewer tile's sewage is its floor, above.
                if (b == Sewers && terrain == kSewage) continue;
                int mask = 0;
                for (int k = 0; k < 4; ++k) {
                    const std::size_t i = corner[static_cast<std::size_t>(k)];
                    // Under a bridge the river runs on.
                    const bool open = c.open[i] != 0 && !(c.bridge[i] & kBridgeCorner);
                    if (terrainOf(open, c.biome[i], c.kind[i]) == terrain)
                        mask |= kBits[static_cast<std::size_t>(k)];
                }
                if (mask == 0) continue;
                // A diagonal pair the passes left standing: draw one corner.
                if (mask == (kTL | kBR)) mask = kTL;
                if (mask == (kTR | kBL)) mask = kTR;
                const WangPick& pick = p.picks[static_cast<std::size_t>(mask)];
                if (pick.base < 0) continue;
                wang[static_cast<std::size_t>(terrain)][t] =
                    p.wang[static_cast<std::size_t>(terrain)][static_cast<std::size_t>(pick.base)] |
                    pick.flipBits;
            }
        }
    }

    Json doc = Json::object();
    doc["type"] = "map";
    doc["orientation"] = "orthogonal";
    doc["renderorder"] = "right-down";
    doc["infinite"] = false;
    doc["tilewidth"] = static_cast<int>(kTileSize);
    doc["tileheight"] = static_cast<int>(kTileSize);
    doc["width"] = size;
    doc["height"] = size;
    Json tilesets = Json::array();
    tilesets.push(tilesetRef_);
    doc["tilesets"] = std::move(tilesets);
    Json layers = Json::array();
    int nextLayer = 1;
    layers.push(tileLayer(nextLayer++, "background", false, floor, size));
    layers.push(tileLayer(nextLayer++, "sewage_floor", true, sewage, size));
    layers.push(tileLayer(nextLayer++, "grate_bg", false, decks, size, true));
    layers.push(tileLayer(nextLayer++, "grate", true, rails, size));
    for (int terrain : kWangLayerOrder) {
        layers.push(tileLayer(nextLayer++, kWangLayerNames[static_cast<std::size_t>(terrain)], true,
                              wang[static_cast<std::size_t>(terrain)], size));
    }
    // computer.tmj's own layer names.
    layers.push(tileLayer(nextLayer++, "wall", true, board, size));
    layers.push(tileLayer(nextLayer++, "computer_water", true, boardWater, size));
    layers.push(tileLayer(nextLayer++, "microchip", true, chips, size));
    // Topmost: negation reaches down, and the bridge cancels the river.
    layers.push(tileLayer(nextLayer++, "bridge", false, bridges, size, true));
    doc["layers"] = std::move(layers);
    doc["nextlayerid"] = nextLayer;
    doc["nextobjectid"] = 1;
    const std::string path =
        dataDir_ + "/" + spec_.id + "@" + std::to_string(cx) + "," + std::to_string(cy) + ".tmj";
    return out.load(doc, path, errorOut);
}

// Get the chunk.
// Time O(bytes + T), space O(S) (including bakeChunk()).
std::shared_ptr<const TiledMap> GeneratedWorld::chunk(int cx, int cy) {
    cx = wrapLattice(cx, kChunk);
    cy = wrapLattice(cy, kChunk);
    const std::uint64_t key = pairKey(cx, cy);
    if (auto* had = baked_.find(key)) return *had;
    auto map = std::make_shared<TiledMap>();
    std::string error;
    if (!bakeChunk(cx, cy, *map, error)) {
        // Cannot happen with a tileset create() accepted; an empty chunk reads
        // as wall rather than taking the process down.
        std::fprintf(stderr, "[map] %s\n", error.c_str());
        map = std::make_shared<TiledMap>();
    }
    return baked_.put(key, std::move(map));
}

// Get the baked chunk.
// Time O(1), space O(1).
std::shared_ptr<const TiledMap> GeneratedWorld::bakedChunk(int cx, int cy) const {
    const auto* had = baked_.peek(pairKey(wrapLattice(cx, kChunk), wrapLattice(cy, kChunk)));
    return had ? *had : nullptr;
}

// Strip whitespace from both ends.
// Time O(iterations), space O(1).
void GeneratedWorld::trim(std::size_t keepChunks) {
    baked_.trim(keepChunks);
    // Generator chunks are a third the size of a baked one and every baked
    // chunk reads nine; sections are read in zones of a few chunks.
    genChunks_.trim(keepChunks * 4 + 64);
    zones_.trim(keepChunks * 2 + 32);
    blockBiomes_.trim(keepChunks * 4 + 64);
}

// ---------------------------------------------------------------------------
// Sections
// ---------------------------------------------------------------------------

namespace {

static_assert(kChunk % kBlock == 0);
constexpr int kBlocksPerSide = kChunk / kBlock;

// Each block votes once. max_element picks the first biome when votes tie.
// Get the majority biomes.
// Time O(rows * columns), space O(1) (amortized).
std::vector<std::uint8_t> majorityBiomes(const std::vector<std::uint8_t>& tiles) {
    std::vector<std::uint8_t> result;
    result.reserve(kBlocksPerSide * kBlocksPerSide);
    for (int by = 0; by < kChunk; by += kBlock) {
        for (int bx = 0; bx < kChunk; bx += kBlock) {
            std::array<int, kBiomeCount> votes{};
            for (int y = by; y < by + kBlock; ++y) {
                for (int x = bx; x < bx + kBlock; ++x)
                    ++votes[tiles[y * kChunk + x]];
            }
            const auto best = std::max_element(votes.begin(), votes.end());
            result.push_back(static_cast<std::uint8_t>(best - votes.begin()));
        }
    }
    return result;
}

} // namespace

// Block the biome.
// Time O(n^2), space O(bytes + cells).
int GeneratedWorld::blockBiome(int bx, int by) {
    const int cx = floorDiv(bx, kBlocksPerSide);
    const int cy = floorDiv(by, kBlocksPerSide);
    const auto key = pairKey(wrapLattice(cx, kChunk), wrapLattice(cy, kChunk));
    const auto x = bx - cx * kBlocksPerSide;
    const auto y = by - cy * kBlocksPerSide;
    const auto at = static_cast<std::size_t>(y * kBlocksPerSide + x);
    if (const auto* blocks = blockBiomes_.find(key)) return (*blocks)[at];

    const auto* chunk = genChunks_.find(key);
    auto blocks = chunk ? majorityBiomes((*chunk)->biome) : majorityBiomes(gen_->chunkBiomes(cx, cy));
    return blockBiomes_.put(key, std::move(blocks))[at];
}

// Get the zone seed.
// Time O(1), space O(1).
Vec2 GeneratedWorld::zoneSeed(int i, int j) const {
    const int hi = wrapLattice(i, kSectionZoneTiles), hj = wrapLattice(j, kSectionZoneTiles);
    return {(i + 0.15 + 0.7 * rand2(hi, hj, zoneSeed_)) * kZone,
            (j + 0.15 + 0.7 * rand2(hj, hi, zoneSeed_ ^ 0x9e3779b9u)) * kZone};
}

// Get the zone.
// Time O(items^2), space O(1).
void GeneratedWorld::zoneOf(int bx, int by, int& outI, int& outJ) const {
    // Worked out in the copy round the origin, so a block and its copies fall
    // to the same zone to the last bit, and moved back by whole zones.
    const int hx = wrapLattice(bx, kBlock), hy = wrapLattice(by, kBlock);
    const int zonesX = (bx - hx) / kZone, zonesY = (by - hy) / kZone;
    bx = hx;
    by = hy;
    // From a point nudged up to most of a block, so the borders come out
    // ragged rather than ruled.
    const double px = bx + 0.5 + (rand2(bx, by, zoneJitter_) - 0.5) * 1.6;
    const double py = by + 0.5 + (rand2(by, bx, zoneJitter_) - 0.5) * 1.6;
    const int ci = static_cast<int>(std::floor(px / kZone));
    const int cj = static_cast<int>(std::floor(py / kZone));
    double best = 1e18;
    outI = ci;
    outJ = cj;
    for (int j = cj - 1; j <= cj + 1; ++j) {
        for (int i = ci - 1; i <= ci + 1; ++i) {
            const Vec2 s = zoneSeed(i, j);
            const double d = (s.x - px) * (s.x - px) + (s.y - py) * (s.y - py);
            if (d < best) {
                best = d;
                outI = i;
                outJ = j;
            }
        }
    }
    outI += zonesX;
    outJ += zonesY;
}

// Get the zone difficulty.
// Time O(1), space O(1).
double GeneratedWorld::zoneDifficulty(int zi, int zj, int biome) const {
    // In zones, from the zone's seed.
    const Vec2 seed = zoneSeed(zi, zj);
    const double x = seed.x / kZone, y = seed.y / kZone;
    const double noise =
        fractalNoise(x / kDifficultyWavelengthZones, y / kDifficultyWavelengthZones,
                     kDifficultyWavelengthZones * kSectionZoneTiles, difficultySeed_);
    double d = kEndlessTopDifficulty * std::clamp(0.5 + 0.5 * kDifficultyContrast * noise, 0.0, 1.0);
    if (biome == Infinite) d = std::min(kEndlessTopDifficulty, d + kInfiniteDifficultyBonus);
    // Eased in round the door: smoothstep from the calm to the ramp's end.
    const Vec2 door = zoneSeed(doorZoneI_, doorZoneJ_);
    const double away = std::hypot(seed.x - door.x, seed.y - door.y) / kZone;
    const double t = std::clamp((away - kDoorCalmZones) / (kDoorRampZones - kDoorCalmZones), 0.0, 1.0);
    d *= t * t * (3.0 - 2.0 * t);
    return std::round(d);
}

// Get the zone density.
// Time O(1), space O(1).
double GeneratedWorld::zoneDensity(int zi, int zj) const {
    const Vec2 seed = zoneSeed(zi, zj);
    const double x = seed.x / kZone, y = seed.y / kZone;
    const double noise =
        fractalNoise(x / kDensityWavelengthZones, y / kDensityWavelengthZones,
                     kDensityWavelengthZones * kSectionZoneTiles, densitySeed_);
    const double t = std::clamp(0.5 + 0.5 * kDensityContrast * noise, 0.0, 1.0);
    const double d = kMinMobDensity + (kMaxMobDensity - kMinMobDensity) * (t * t);
    // To the hundredth, as the page shows it.
    return std::round(d * 100.0) / 100.0;
}

namespace {

// Move a section by whole periods of the world.
// Time O(vertices), space O(1).
void shiftSection(GeneratedSection& section, Vec2 offset) {
    section.lap += offset * (1.0 / kEndlessPeriod);
    for (Vec2& p : section.polygon)
        p += offset;
    section.bounds.x += offset.x;
    section.bounds.y += offset.y;
    section.label += offset;
}

} // namespace

// Get the zone sections.
// Time O(n^2 + T), space O(bytes + S) (amortized).
const std::vector<GeneratedSection>& GeneratedWorld::zoneSections(int zi, int zj) {
    const std::uint64_t zoneKey = pairKey(zi, zj);
    if (const auto* had = zones_.find(zoneKey)) return *had;
    // Past the period: the zone round the origin it is a copy of, moved.
    const int hi = wrapLattice(zi, kSectionZoneTiles), hj = wrapLattice(zj, kSectionZoneTiles);
    if (hi != zi || hj != zj) {
        const Vec2 offset{(static_cast<double>(zi) - hi) * kSectionZoneTiles * kTileSize,
                          (static_cast<double>(zj) - hj) * kSectionZoneTiles * kTileSize};
        std::vector<GeneratedSection> copy = zoneSections(hi, hj);
        for (GeneratedSection& section : copy)
            shiftSection(section, offset);
        return zones_.put(zoneKey, std::move(copy));
    }

    // The zone's blocks, by biome, in a window round its lattice cell.
    const int bx0 = zi * kZone - kZoneReach, by0 = zj * kZone - kZoneReach;
    const int w = kZone + 2 * kZoneReach, h = w;
    std::array<std::vector<std::uint8_t>, kBiomeCount> masks;
    std::array<int, kBiomeCount> count{};
    std::array<double, kBiomeCount> sumX{}, sumY{};
    std::array<int, kBiomeCount> minX, minY, maxX, maxY;
    minX.fill(w);
    minY.fill(h);
    maxX.fill(-1);
    maxY.fill(-1);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int i = 0, j = 0;
            zoneOf(bx0 + x, by0 + y, i, j);
            if (i != zi || j != zj) continue;
            const int b = blockBiome(bx0 + x, by0 + y);
            const std::size_t k = static_cast<std::size_t>(b);
            auto& mask = masks[k];
            if (mask.empty()) mask.assign(static_cast<std::size_t>(w) * h, 0);
            mask[static_cast<std::size_t>(y) * w + x] = 1;
            ++count[k];
            sumX[k] += x + 0.5;
            sumY[k] += y + 0.5;
            minX[k] = std::min(minX[k], x);
            minY[k] = std::min(minY[k], y);
            maxX[k] = std::max(maxX[k], x);
            maxY[k] = std::max(maxY[k], y);
        }
    }

    std::vector<GeneratedSection> sections;
    const double density = zoneDensity(zi, zj);
    const bool doorZone = zi == doorZoneI_ && zj == doorZoneJ_;
    for (int b = 0; b < kBiomeCount; ++b) {
        const std::size_t k = static_cast<std::size_t>(b);
        if (count[k] == 0) continue;
        GeneratedSection s;
        s.key = sectionKey(zi, zj, b);
        s.biome = b;

        // Its difficulty, off the field at its zone's seed -- the same
        // wherever and whenever it is baked. The door's own zone is named for
        // the beginning, and the field round it eases to common.
        s.name = doorZone && b != Infinite ? "Infinite Beginnings" : areaName(b, s.key, raritySeed_);
        s.difficulty = zoneDifficulty(zi, zj, b);
        s.tier = rarityIndex(dominantTierForDifficulty(s.difficulty));
        s.density = density;
        s.mobs = biomeInfo(b).mobs;
        s.noRareMobs = biomeInfo(b).noRareMobs;

        // The outline: every loop in one ring, each joined to the first by a
        // bridge walked out and back, so an even-odd test sees the bridges
        // cancel and a hole (another section inside this one) stays a hole.
        const int x0 = minX[k], y0 = minY[k];
        const int mw = maxX[k] - x0 + 1, mh = maxY[k] - y0 + 1;
        std::vector<std::uint8_t> mask(static_cast<std::size_t>(mw) * mh, 0);
        for (int y = 0; y < mh; ++y)
            for (int x = 0; x < mw; ++x)
                mask[static_cast<std::size_t>(y) * mw + x] =
                    masks[k][static_cast<std::size_t>(y0 + y) * w + x0 + x];
        const auto loops = traceLoops(mask, mw, mh);
        if (loops.empty()) continue;
        // Find the point at these coordinates.
        // Callback time O(1), space O(1) (amortized).
        const auto point = [&](const std::array<int, 2>& at) {
            s.polygon.push_back(realmOfCorner(static_cast<double>(bx0 + x0 + at[0]) * kBlock,
                                              static_cast<double>(by0 + y0 + at[1]) * kBlock));
        };
        for (const auto& at : loops[0])
            point(at);
        point(loops[0][0]);
        for (std::size_t l = 1; l < loops.size(); ++l) {
            for (const auto& at : loops[l])
                point(at);
            point(loops[l][0]);
            point(loops[0][0]);
        }
        const Vec2 lo = realmOfCorner(static_cast<double>(bx0 + x0) * kBlock,
                                      static_cast<double>(by0 + y0) * kBlock);
        s.bounds = {lo.x, lo.y, mw * kBlock * kTileSize, mh * kBlock * kTileSize};
        // Keep the same order of operations for ties at half-block boundaries.
        const double meanX = (sumX[k] - x0 * count[k]) / count[k];
        const double meanY = (sumY[k] - y0 * count[k]) / count[k];
        double nearest = 1e18;
        for (int y = 0; y < mh; ++y) {
            for (int x = 0; x < mw; ++x) {
                if (mask[static_cast<std::size_t>(y) * mw + x] == 0) continue;
                const double d =
                    (x + 0.5 - meanX) * (x + 0.5 - meanX) + (y + 0.5 - meanY) * (y + 0.5 - meanY);
                if (d >= nearest) continue;
                nearest = d;
                s.label = realmOfCorner((bx0 + x0 + x + 0.5) * kBlock, (by0 + y0 + y + 0.5) * kBlock);
            }
        }
        sections.push_back(std::move(s));
    }
    return zones_.put(zoneKey, std::move(sections));
}

// Get the sections.
// Time O(chunks + sections + T), space O(sections + S) (including section generation).
std::vector<GeneratedSection> GeneratedWorld::sectionsNear(Vec2 at, double radius) {
    std::vector<GeneratedSection> out;
    const Vec2 lap = endlessLapOffset(at);
    at -= lap;
    const double blockWorld = kBlock * kTileSize;
    // In generator blocks.
    const double bx = at.x / blockWorld;
    const double by = at.y / blockWorld;
    const double r = radius / blockWorld;
    const int i0 = static_cast<int>(std::floor((bx - r) / kZone)) - 1;
    const int i1 = static_cast<int>(std::floor((bx + r) / kZone)) + 1;
    const int j0 = static_cast<int>(std::floor((by - r) / kZone)) - 1;
    const int j1 = static_cast<int>(std::floor((by + r) / kZone)) + 1;
    for (int j = j0; j <= j1; ++j) {
        for (int i = i0; i <= i1; ++i) {
            const Vec2 s = zoneSeed(i, j);
            if ((s.x - bx) * (s.x - bx) + (s.y - by) * (s.y - by) > r * r) continue;
            for (const GeneratedSection& section : zoneSections(i, j)) {
                out.push_back(section);
                if (lap.x != 0.0 || lap.y != 0.0) shiftSection(out.back(), lap);
            }
        }
    }
    return out;
}

// Look up the section at the given position.
// Time O(sections + T), space O(S).
GeneratedSection GeneratedWorld::sectionAt(Vec2 at) {
    if (!std::isfinite(at.x) || !std::isfinite(at.y)) return {};
    const Vec2 lap = endlessLapOffset(at);
    at -= lap;
    const double blockWorld = kBlock * kTileSize;
    const int bx = static_cast<int>(std::floor(at.x / blockWorld));
    const int by = static_cast<int>(std::floor(at.y / blockWorld));
    int i = 0, j = 0;
    zoneOf(bx, by, i, j);
    const int biome = blockBiome(bx, by);
    for (const GeneratedSection& s : zoneSections(i, j)) {
        if (s.biome != biome) continue;
        GeneratedSection found = s;
        if (lap.x != 0.0 || lap.y != 0.0) shiftSection(found, lap);
        return found;
    }
    return {};
}

} // namespace flix
