// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/game/terrain.h"

#include "shared/game/generated_map.h"
#include "shared/game/admin_arena.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>

#include "shared/game/content_report.h"
#include "shared/game/tiled_map.h"

namespace flix {
namespace {

constexpr int kAxis = kTilesPerAxis;
constexpr int kTotalTiles = kAxis * kAxis;

// ---------------------------------------------------------------------------
// Collision geometry
// ---------------------------------------------------------------------------
//
// A cell blocks where its tile's authored SHAPES are, and a cell with no shapes
// blocks over its whole 256-unit square if its coarse Tile says so. Both are
// the same code here: the fallback is a four-point ring, so there is one set of
// polygon routines and no second path to keep honest.
//
// Everything below works in ONE CELL'S LOCAL SPACE -- (0,0) at the cell's
// top-left corner -- because that is how a shape is stored. A query subtracts
// the cell origin from its point once and adds it back to the answer, instead of
// translating fourteen polygon vertices.

constexpr double kWallResolveEpsilon = 0.01;

/// The four corners of a whole cell, wound positive, for the fallback.
/// Get the whole cell ring.
/// Time O(1), space O(1).
std::array<Vec2, 4> wholeCellRing() {
    return {Vec2{0.0, 0.0}, Vec2{kTileSize, 0.0}, Vec2{kTileSize, kTileSize}, Vec2{0.0, kTileSize}};
}

/// A ring, as every routine here takes one: a pointer and a count, so a stored
/// CollisionShape and a stack-built cell square are the same thing to them.
struct Ring {
    const Vec2* points = nullptr;
    std::size_t count = 0;
    // Access an element by index.
    // Time O(1), space O(1).
    const Vec2& operator[](std::size_t i) const { return points[i]; }
};

/// Is the point inside the ring? Crossing (even-odd) test.
///
/// A point exactly on an edge is either answer, and deliberately not special-
/// cased: every caller that cares is already asking about a circle of some
/// radius, and the one that is not (a sample of hasLineOfSight) is allowed a
/// pixel of slop by construction.
/// Check whether a point lies inside the polygon.
/// Time O(vertices), space O(1).
bool pointInRing(const Ring& ring, Vec2 p) {
    bool inside = false;
    for (std::size_t i = 0, j = ring.count - 1; i < ring.count; j = i++) {
        const Vec2& a = ring[i];
        const Vec2& b = ring[j];
        if ((a.y > p.y) == (b.y > p.y)) continue;
        const double t = (p.y - a.y) / (b.y - a.y);
        if (p.x < a.x + t * (b.x - a.x)) inside = !inside;
    }
    return inside;
}

/// The closest point of a ring's BOUNDARY to `p`.
struct NearestOnRing {
    Vec2 at;
    double distSq = 0.0;
    std::size_t edge = 0;
    /// The closest point fell strictly inside the edge, not on a vertex. A
    /// face hit, in other words, which is what the push-out prefers.
    bool interior = false;
};

// Find the closest point on the polygon boundary.
// Time O(vertices), space O(1).
NearestOnRing nearestOnRing(const Ring& ring, Vec2 p) {
    NearestOnRing best;
    best.distSq = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < ring.count; ++i) {
        const Vec2& a = ring[i];
        const Vec2& b = ring[(i + 1) % ring.count];
        const Vec2 d = b - a;
        const double lengthSq = d.lengthSq();
        double t = 0.0;
        if (lengthSq > 0.0) t = clamp(((p - a).x * d.x + (p - a).y * d.y) / lengthSq, 0.0, 1.0);
        const Vec2 at = a + d * t;
        const double d2 = distanceSq(at, p);
        const bool interior = t > 0.0 && t < 1.0;
        // A tie between a face and a vertex goes to the face, so a circle
        // resting exactly on a corner of one edge is still pushed off the face.
        if (d2 < best.distSq || (d2 == best.distSq && interior && !best.interior)) {
            best.at = at;
            best.distSq = d2;
            best.edge = i;
            best.interior = interior;
        }
    }
    return best;
}

/// The unit outward normal of one edge. Only needed for a centre sitting
/// exactly ON the boundary, where there is no direction to push along; every
/// other case has one. Rings are wound so their signed area is positive, which
/// is what makes (dy, -dx) point out.
/// Find the outward normal of an edge.
/// Time O(1), space O(1).
Vec2 outwardNormal(const Ring& ring, std::size_t edge) {
    const Vec2& a = ring[edge];
    const Vec2& b = ring[(edge + 1) % ring.count];
    const Vec2 d = b - a;
    const double length = d.length();
    if (!(length > 0.0)) return {1.0, 0.0};
    return {d.y / length, -d.x / length};
}

/// Where one ring pushes a circle to, and whether the push came off a face.
/// Empty when the circle is clear of the ring.
///
/// THE CONTRACT, which is the same one the whole-cell rectangle always had:
/// the result stands exactly radius + kWallResolveEpsilon clear of the closest
/// point of the ring. A centre inside the ring leaves along the shortest way
/// out; a centre outside it is pushed back the way it came. Against a rectangle
/// this is arithmetically identical to the least-penetration ejection this file
/// used to write out by hand, face by face.
struct RingPush {
    Vec2 position;
    bool flat = false;
};

// Move the circle outside the polygon.
// Time O(vertices), space O(1).
std::optional<RingPush> pushOutOfRing(const Ring& ring, Vec2 p, double radius) {
    if (ring.count < 3) return std::nullopt;
    const NearestOnRing near = nearestOnRing(ring, p);
    const bool inside = pointInRing(ring, p);
    // Touching is not overlapping: the same strict test the rectangle used, so
    // a body resting against a wall is not pushed again every tick.
    if (!inside && near.distSq >= radius * radius) return std::nullopt;

    const double reach = radius + kWallResolveEpsilon;
    const double distance = std::sqrt(near.distSq);
    Vec2 direction;
    if (distance > 1e-12) {
        const Vec2 away = inside ? near.at - p : p - near.at;
        direction = away / distance;
    } else {
        // Dead on the boundary. Nothing in the geometry says which way is out,
        // so the edge's own normal does.
        direction = outwardNormal(ring, near.edge);
    }
    RingPush push;
    push.position = near.at + direction * reach;
    push.flat = inside || near.interior;
    return push;
}

/// Do two segments touch at all? Orientation signs, with the collinear and
/// endpoint-touching cases counted as touching.
/// Check whether the line segments cross.
/// Time O(1), space O(1).
bool segmentsIntersect(Vec2 a, Vec2 b, Vec2 c, Vec2 d) {
    // Get the cross.
    // Callback time O(1), space O(1).
    const auto cross = [](Vec2 o, Vec2 u, Vec2 v) {
        return (u.x - o.x) * (v.y - o.y) - (u.y - o.y) * (v.x - o.x);
    };
    // Respond to the segment event.
    // Callback time O(1), space O(1).
    const auto onSegment = [](Vec2 u, Vec2 v, Vec2 q) {
        return std::min(u.x, v.x) <= q.x && q.x <= std::max(u.x, v.x) && std::min(u.y, v.y) <= q.y &&
               q.y <= std::max(u.y, v.y);
    };
    const double d1 = cross(a, b, c);
    const double d2 = cross(a, b, d);
    const double d3 = cross(c, d, a);
    const double d4 = cross(c, d, b);
    if (((d1 > 0.0) != (d2 > 0.0)) && ((d3 > 0.0) != (d4 > 0.0)) && d1 != 0.0 && d2 != 0.0 &&
        d3 != 0.0 && d4 != 0.0) {
        return true;
    }
    if (d1 == 0.0 && onSegment(a, b, c)) return true;
    if (d2 == 0.0 && onSegment(a, b, d)) return true;
    if (d3 == 0.0 && onSegment(c, d, a)) return true;
    if (d4 == 0.0 && onSegment(c, d, b)) return true;
    return false;
}

// Compute the squared distance from a point to a line segment.
// Time O(1), space O(1).
double pointSegmentDistSq(Vec2 p, Vec2 a, Vec2 b) {
    const Vec2 d = b - a;
    const double lengthSq = d.lengthSq();
    double t = 0.0;
    if (lengthSq > 0.0) t = clamp(((p - a).x * d.x + (p - a).y * d.y) / lengthSq, 0.0, 1.0);
    return distanceSq(a + d * t, p);
}

/// The squared distance between two segments that do NOT cross -- which is the
/// only case it is called in, so the four endpoint-to-segment distances are the
/// whole answer.
/// Compute the squared distance between line segments.
/// Time O(1), space O(1).
double segmentDistSq(Vec2 a, Vec2 b, Vec2 c, Vec2 d) {
    return std::min(std::min(pointSegmentDistSq(a, c, d), pointSegmentDistSq(b, c, d)),
                    std::min(pointSegmentDistSq(c, a, b), pointSegmentDistSq(d, a, b)));
}

/// Does the segment come within `eps` of the ring, inside included?
///
/// `eps` grows the shape by a DISC of that radius: the region tested is every
/// point within `eps` of the ring, which is the Minkowski sum with a circle.
/// The whole-cell version this replaced grew an axis-aligned rectangle by `eps`
/// on each side, so at a CORNER it reached eps*sqrt(2) where this reaches eps
/// -- i.e. the new test is very slightly TIGHTER diagonally off a corner, not
/// looser. Deliberate, and the only honest choice now that a shape may be a
/// turned polygon, where "grow the rectangle" is not defined: distance to the
/// shape is the same question whichever way the shape is turned, and a body
/// that clears a corner by more than the inflation has not touched it. eps is
/// kCenterPathInflation, a half unit against a 256-unit cell.
/// Test the line segment against the polygon.
/// Time O(vertices), space O(1).
bool ringTouchesSegment(const Ring& ring, Vec2 a, Vec2 b, double eps) {
    if (ring.count < 3) return false;
    if (pointInRing(ring, a) || pointInRing(ring, b)) return true;
    const double epsSq = eps * eps;
    for (std::size_t i = 0; i < ring.count; ++i) {
        const Vec2& e0 = ring[i];
        const Vec2& e1 = ring[(i + 1) % ring.count];
        if (segmentsIntersect(a, b, e0, e1)) return true;
        if (eps > 0.0 && segmentDistSq(a, b, e0, e1) <= epsSq) return true;
    }
    return false;
}

/// The box a ring's own points span, for the reject.
/// Find the bounding box of the polygon.
/// Time O(vertices), space O(1).
Rect ringBounds(const std::vector<Vec2>& points) {
    double minX = points.empty() ? 0.0 : points[0].x;
    double minY = points.empty() ? 0.0 : points[0].y;
    double maxX = minX;
    double maxY = minY;
    for (const Vec2& point : points) {
        minX = std::min(minX, point.x);
        maxX = std::max(maxX, point.x);
        minY = std::min(minY, point.y);
        maxY = std::max(maxY, point.y);
    }
    return {minX, minY, maxX - minX, maxY - minY};
}

/// Is this ring exactly its own bounding box? Four points, each on a corner of
/// it, and no two on the same one. See CollisionShape::rectangle.
/// Check the ring is its box.
/// Time O(vertices), space O(1).
bool ringIsItsBox(const std::vector<Vec2>& points, const Rect& bounds) {
    if (points.size() != 4) return false;
    if (!(bounds.w > 0.0) || !(bounds.h > 0.0)) return false;
    int seen = 0;
    for (const Vec2& p : points) {
        const bool left = p.x == bounds.left();
        const bool right = p.x == bounds.right();
        const bool top = p.y == bounds.top();
        const bool bottom = p.y == bounds.bottom();
        if (!(left || right) || !(top || bottom)) return false;
        seen |= 1 << ((right ? 1 : 0) | (bottom ? 2 : 0));
    }
    return seen == 0b1111;
}

// Enclose both rectangles in one box.
// Time O(1), space O(1).
Rect unionRect(const Rect& a, const Rect& b) {
    const double left = std::min(a.left(), b.left());
    const double top = std::min(a.top(), b.top());
    return {left, top, std::max(a.right(), b.right()) - left, std::max(a.bottom(), b.bottom()) - top};
}

// Check whether the rectangles overlap.
// Time O(1), space O(1).
bool rectOverlaps(const Rect& r, double left, double top, double right, double bottom) {
    return r.left() <= right && r.right() >= left && r.top() <= bottom && r.bottom() >= top;
}

/// Rect::contains is half-open, which would reject a point sitting exactly on a
/// shape's right or bottom edge. Every box here is a REJECT, so it has to be
/// inclusive on all four sides: a point the box drops is a point the ring is
/// never asked about.
/// Check whether one rectangle contains the other.
/// Time O(1), space O(1).
bool rectHolds(const Rect& r, Vec2 p) {
    return p.x >= r.left() && p.x <= r.right() && p.y >= r.top() && p.y <= r.bottom();
}

} // namespace

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

// Initialize the terrain.
// Time O(1), space O(1).
Terrain::Terrain() {
    // Only the overworld starts with a grid. Every other realm is empty until
    // a map is staged into it, and an empty grid reads as solid everywhere --
    // which is exactly what a realm nobody authored should be.
    Grid& world = grid(Realm::Overworld);
    world.cols = kAxis;
    world.rows = kAxis;
    world.tiles.assign(static_cast<std::size_t>(kTotalTiles), static_cast<std::uint8_t>(Tile::Open));
    world.spawnTile = index(world, kAxis / 2, kAxis / 2);
}

// Check whether the realm has a map.
// Time O(1), space O(1).
bool Terrain::hasMap(Realm realm) const {
    return !grid(realm).tiles.empty() || isEndless(realm);
}

// Install the terrain for a realm.
// Time O(tiles), space O(1).
bool Terrain::install(Realm realm, std::vector<std::uint8_t> tiles, int cols, int rows) {
    if (cols <= 0 || rows <= 0 || cols > kMaxTilesPerAxis || rows > kMaxTilesPerAxis) return false;
    if (tiles.size() != static_cast<std::size_t>(cols) * static_cast<std::size_t>(rows)) return false;
    for (const std::uint8_t tile : tiles) {
        if (tile > static_cast<std::uint8_t>(Tile::Solid)) return false;
    }
    Grid& g = grid(realm);
    // Shapes are indexed by the grid's width, so a grid of a different shape
    // describes a different map and the store cannot survive it. The same
    // dimensions keep it, which is what lets a client install the wire grid and
    // its own shapes in either order.
    if (g.cols != cols || g.rows != rows) clearCollisionShapes(realm);
    g.cols = cols;
    g.rows = rows;
    g.tiles = std::move(tiles);
    g.spawnTile = clamp(g.spawnTile, 0, static_cast<int>(g.tiles.size()) - 1);
    return true;
}

// Find the spawn point for a realm.
// Time O(1), space O(1).
Vec2 Terrain::spawnPoint(Realm realm) const {
    if (const auto& world = endlessWorld(realm)) return world->door();
    const Grid& g = grid(realm);
    if (g.cols <= 0 || g.rows <= 0) return {0.0, 0.0};
    return tileCenter(g.spawnTile % g.cols, g.spawnTile / g.cols);
}

// Change one terrain tile.
// Time O(1), space O(1).
void Terrain::setTile(int tx, int ty, Tile t, Realm realm) {
    Grid& g = grid(realm);
    if (!g.contains(tx, ty) || g.tiles.empty()) return;
    g.tiles[static_cast<std::size_t>(index(g, tx, ty))] = static_cast<std::uint8_t>(t);
    // A direct write says what the CELL is, and there is no shape for it to
    // say it in: the authored shapes come from a tile in a tileset, and this
    // caller has none. So a write onto a realm with authored shapes drops them
    // and the realm falls back to whole-cell collision -- which is exactly what
    // "this cell is now wall" can be made to mean, and is conservative. Only a
    // test or a future editor ever writes into a loaded map.
    clearCollisionShapes(realm);
}

// Fill the terrain grid.
// Time O(tiles), space O(1).
void Terrain::fill(Tile t, Realm realm) {
    Grid& g = grid(realm);
    std::fill(g.tiles.begin(), g.tiles.end(), static_cast<std::uint8_t>(t));
    clearCollisionShapes(realm); // see setTile
}

// Compress runs of matching tiles.
// Time O(tiles), space O(tiles).
std::vector<std::uint8_t> encodeTileRle(const std::vector<std::uint8_t>& tiles) {
    std::vector<std::uint8_t> out;
    std::size_t at = 0;
    while (at < tiles.size()) {
        const std::uint8_t tile = tiles[at];
        std::size_t run = 1;
        while (at + run < tiles.size() && tiles[at + run] == tile)
            ++run;
        at += run;
        // Long runs are split at the widest a single header can carry, which
        // is 127 + 65535. A grid of one tile encodes in five bytes per chunk.
        while (run > 0) {
            const std::size_t chunk = std::min<std::size_t>(run, 127 + 0xFFFF);
            run -= chunk;
            if (chunk <= 127) {
                out.push_back(static_cast<std::uint8_t>(chunk << 1));
            } else {
                const std::size_t extra = chunk - 127;
                out.push_back(static_cast<std::uint8_t>((127u << 1) | 1u));
                out.push_back(static_cast<std::uint8_t>((extra >> 8) & 0xFFu));
                out.push_back(static_cast<std::uint8_t>(extra & 0xFFu));
            }
            out.push_back(tile);
        }
    }
    return out;
}

// Expand tile runs into a grid.
// Time O(tiles), space O(tiles).
bool decodeTileRle(const std::uint8_t* data, std::size_t size, std::size_t expected,
                   std::vector<std::uint8_t>& out, std::string& errorOut, std::uint8_t maxValue) {
    out.clear();
    out.reserve(expected);
    std::size_t at = 0;
    while (at < size) {
        const std::uint8_t header = data[at++];
        std::size_t count = header >> 1;
        if (header & 1u) {
            if (at + 2 > size) {
                errorOut = "the tile stream has a truncated extended run";
                return false;
            }
            count += (static_cast<std::size_t>(data[at]) << 8) | static_cast<std::size_t>(data[at + 1]);
            at += 2;
        }
        if (at >= size || count == 0 || out.size() + count > expected) {
            errorOut = "the tile stream contains an invalid run";
            return false;
        }
        const std::uint8_t tile = data[at++];
        if (tile > maxValue) {
            errorOut = "the tile stream contains a value past " + std::to_string(maxValue);
            return false;
        }
        out.insert(out.end(), count, tile);
    }
    if (out.size() != expected) {
        errorOut = "the tile stream decoded to " + std::to_string(out.size()) + " tiles; expected " +
                   std::to_string(expected);
        return false;
    }
    return true;
}

// Write the terrain grid to the packet.
// Time O(bytes + tiles), space O(bytes + tiles).
void writeMapGrid(ByteWriter& out, const Terrain& terrain, Realm realm) {
    // A generated realm -- the arena, the maze -- has no grid to send, and
    // says so with an empty one rather than by being a different message. So
    // does an ENDLESS realm: its grid is the world's chunks, which the client
    // bakes for itself from the same seed (shared/game/generated_map.h).
    if (terrain.isEndless(realm)) {
        out.u8(static_cast<std::uint8_t>(realm));
        out.u16(0);
        out.u16(0);
        out.u32(0);
        return;
    }
    const std::vector<std::uint8_t> tiles(terrain.tiles(realm),
                                          terrain.tiles(realm) + terrain.tileCount(realm));
    const std::vector<std::uint8_t> packed = encodeTileRle(tiles);
    out.u8(static_cast<std::uint8_t>(realm));
    out.u16(static_cast<std::uint16_t>(terrain.tileCols(realm)));
    out.u16(static_cast<std::uint16_t>(terrain.tileRows(realm)));
    out.u32(static_cast<std::uint32_t>(packed.size()));
    out.raw(packed.data(), packed.size());
    if (realm == kAdminArenaRealm) {
        // The arena's map is built, not staged: what it is built from follows
        // its grid (shared/game/admin_arena.h).
        const AdminArenaLayout& arena = terrain.adminArena;
        out.u8(arena.floor);
        out.u8(arena.wall);
        out.str(arena.base);
        const std::vector<std::uint8_t> edits = encodeTileRle(arena.edits);
        out.u32(static_cast<std::uint32_t>(edits.size()));
        out.raw(edits.data(), edits.size());
    }
}

// Read the terrain grid from the packet.
// Time O(items + bytes + T), space O(bytes + items + S) (including decodeTileRle() and setTiles()).
bool readMapGrid(ByteReader& in, Terrain& terrain, Realm& realmOut, std::string& errorOut) {
    const Realm realm = realmFromByte(in.u8());
    const int cols = in.u16();
    const int rows = in.u16();
    const std::uint32_t byteCount = in.u32();
    if (!in.ok()) {
        errorOut = "the map grid header is truncated";
        return false;
    }
    // The arena and the maze have no grid: they are generated, and the client
    // builds them from the same constants and day number the server did. The
    // payload for one is an empty grid, and there is nothing to install.
    if (!hasTileMap(realm)) {
        if (cols != 0 || rows != 0 || byteCount != 0) {
            errorOut = "a generated realm arrived with a tile grid";
            return false;
        }
        realmOut = realm;
        return true;
    }
    // An endless realm's grid is not sent: the client bakes its chunks from
    // the seed (NetClient::installLocalCollision). Nothing to install here.
    if (cols == 0 && rows == 0 && byteCount == 0) {
        // Whatever grid the realm held before is not this one.
        terrain.setEndlessWorld(realm, nullptr);
        realmOut = realm;
        return true;
    }
    // Bounded before anything is allocated: these numbers came off a socket,
    // and a corrupt header must cost a refused message rather than a gigabyte.
    if (cols <= 0 || rows <= 0 || cols > kMaxTilesPerAxis || rows > kMaxTilesPerAxis) {
        errorOut = "the map grid is " + std::to_string(cols) + "x" + std::to_string(rows) +
                   ", which is not a size a map can be";
        return false;
    }
    const std::size_t expected = static_cast<std::size_t>(cols) * static_cast<std::size_t>(rows);

    // Bounded before the read, for the same reason the dimensions are: the
    // byte count came off the same socket.
    if (byteCount > expected * 4 + 16) {
        errorOut = "the map grid claims more encoded bytes than a grid that size can hold";
        return false;
    }
    std::vector<std::uint8_t> packed;
    packed.reserve(byteCount);
    for (std::uint32_t i = 0; i < byteCount; ++i)
        packed.push_back(in.u8());
    if (!in.ok()) {
        errorOut = "the map grid's tile stream is truncated";
        return false;
    }
    std::vector<std::uint8_t> tiles;
    if (!decodeTileRle(packed.data(), packed.size(), expected, tiles, errorOut)) return false;

    if (!terrain.setTiles(tiles, cols, rows, realm)) {
        errorOut = "the map grid could not be installed";
        return false;
    }
    if (realm == kAdminArenaRealm) {
        AdminArenaLayout arena;
        arena.cols = cols;
        arena.rows = rows;
        arena.floor = in.u8();
        arena.wall = in.u8();
        arena.base = in.str();
        const std::uint32_t editBytes = in.u32();
        if (!in.ok() || editBytes > expected * 4 + 16) {
            errorOut = "the hosted arena's layout is truncated";
            return false;
        }
        std::vector<std::uint8_t> edits;
        edits.reserve(editBytes);
        for (std::uint32_t i = 0; i < editBytes; ++i)
            edits.push_back(in.u8());
        if (!in.ok() || !decodeTileRle(edits.data(), edits.size(), expected, arena.edits, errorOut,
                                       kAdminArenaEditMax)) {
            if (errorOut.empty()) errorOut = "the hosted arena's edit grid is truncated";
            return false;
        }
        if (!arena.valid()) {
            errorOut = "invalid hosted arena layout";
            return false;
        }
        terrain.adminArena = std::move(arena);
    }
    realmOut = realm;
    return true;
}

// Load terrain from a Tiled map.
// Time O(T), space O(S) (including load() and loadTiledMap()).
bool Terrain::loadTiledMap(const std::string& path, std::string& errorOut, Realm realm) {
    TiledMap map;
    if (!map.load(path, errorOut)) return false;
    return loadTiledMap(map, path, errorOut, realm);
}

// Load terrain from a Tiled map.
// Time O(layers * bytes + tiles * bytes + T), space O(bytes + S).
bool Terrain::loadTiledMap(const TiledMap& map, const std::string& path, std::string& errorOut,
                           Realm realm) {
    // Dimensions come from the FILE. What is still refused is a map bigger
    // than the engine will hold -- see kMaxTilesPerAxis -- because past that
    // the grid stops fitting on the wire and the DDA's step bound stops being
    // long enough to cross it.
    if (map.width() <= 0 || map.height() <= 0 || map.width() > kMaxTilesPerAxis ||
        map.height() > kMaxTilesPerAxis) {
        errorOut = path + " is " + std::to_string(map.width()) + "x" + std::to_string(map.height()) +
                   " tiles; a map must be between 1 and " + std::to_string(kMaxTilesPerAxis) +
                   " tiles on each axis";
        return false;
    }
    // The grid is DERIVED, not painted, and the SHAPES beside it are what a
    // body actually collides with: tiled_map.h folds every colliding layer of
    // the map down to one Tile per cell for the coarse view, and this class
    // keeps the authored shapes per realm for the exact one. Only the grid ever
    // goes on the wire; the artwork and the shapes stay in the map file, which
    // the client reads for itself.
    if (!setTiles(map.tiles(), map.width(), map.height(), realm)) {
        errorOut = "could not install the tile grid from " + path;
        return false;
    }
    // The dimensions just came from this same map, so this cannot fail; the
    // check is here because a silent fallback to whole-cell collision is
    // exactly the sort of thing that would be found months later on a slope.
    if (!setCollisionShapes(map, realm)) {
        errorOut = "could not install the collision shapes from " + path;
        return false;
    }

    // WHAT THE COLLISION RULE RESOLVED TO, once per map, at load.
    //
    // A LAYER decides which cells can collide and the TILE's shapes decide
    // where inside them (shared/game/tiled_map.h). Both halves are invisible in
    // the editor -- a tick box in the layer panel, and a shape drawn on a tile
    // in a different window -- so an author who ticks the wrong box, or paints a
    // tile they never drew a shape on, should read it here rather than discover
    // it by walking through a castle.
    std::string collides;
    std::string negates;
    std::string scenery;
    for (const TiledLayer& layer : map.layers()) {
        std::string& list = layer.negates ? negates : layer.collides ? collides : scenery;
        if (!list.empty()) list += ", ";
        list += layer.name;
        // A negating layer is only worth ticking if it took something away, so
        // the count travels with the name: an author who ticks the box reads
        // here whether it did anything. `cleared` counts only cells this layer
        // actually opened, so a deck over dry land reads "0 of 14" rather than
        // claiming a success it did not have; a deck tile that covers part of
        // its cell is counted apart, because it only cancels the point tests.
        if (layer.negates) {
            list += " (" + std::to_string(layer.clearedCells) + " of " +
                    std::to_string(layer.paintedCells) + " cells cleared";
            if (layer.partialDeckCells > 0) {
                list += ", " + std::to_string(layer.partialDeckCells) + " partial";
            }
            list += ")";
        }
    }
    contentNote("[map] %s: collision from %s; negated by %s; scenery %s; %d solid, %d open "
                "cells; %d shape sets over %d shaped cells, %d cells decked over\n",
                path.c_str(), collides.empty() ? "no layer" : collides.c_str(),
                negates.empty() ? "no layer" : negates.c_str(),
                scenery.empty() ? "(none)" : scenery.c_str(), map.solidCells(), map.openCells(),
                collisionShapeSetCount(realm), collisionShapeCellCount(realm),
                collisionDeckedCellCount(realm));
    for (const TiledLayer& layer : map.layers()) {
        // The two properties are opposites, so a layer with both says nothing
        // coherent. Negation wins -- said out loud, because the alternative is
        // an author whose wall layer quietly stopped being one.
        if (layer.conflicting) {
            contentWarning("[map] WARNING %s: layer \"%s\" has both \"%s\" and \"%s\" set; they "
                           "are opposites, so negation wins and that layer blocks nothing of its "
                           "own; untick one of them\n",
                           path.c_str(), layer.name.c_str(), kLayerCollisionProperty,
                           kLayerNegateProperty);
        }
        // A deck under the river it meant to deck. The layers are a stack and
        // negation only reaches DOWN, so a negating layer that cancels nothing
        // is nearly always in the wrong place in the layer panel.
        if (layer.negates && layer.paintedCells > 0 && layer.clearedCells == 0 &&
            layer.partialDeckCells == 0) {
            contentWarning("[map] WARNING %s: layer \"%s\" has \"%s\" set but cancels no "
                           "collision in any of its %d painted cells; negation only reaches the "
                           "layers BELOW it, so check it is not under what it means to cancel\n",
                           path.c_str(), layer.name.c_str(), kLayerNegateProperty, layer.paintedCells);
        }
        // A DECK TILE THAT COVERS PART OF ITS CELL is the half-supported case,
        // and the one place this rule is not resolved at load: cancelling half
        // a cell would mean subtracting one authored ring from another. What
        // such a tile actually does is cancel the POINT tests over its own
        // shape; the coarse grid keeps the cell blocked, so the minimap, the
        // flow field, spawn placement, the wire and the swept tests all still
        // see the blocker, and a body may be unable to reach the plank at all.
        // Said out loud with the count, because the author's fix is one click:
        // give the deck tile a whole-tile shape, or none.
        if (layer.negates && layer.partialDeckCells > 0) {
            contentWarning("[map] WARNING %s: layer \"%s\" negates, but in %d of its %d painted "
                           "cells the tile carries collision shapes that cover only PART of the "
                           "cell; those cancel the point tests over that shape and nothing else "
                           "-- the coarse grid, the minimap and the swept tests still see the "
                           "blocker, and a body may not be able to stand there. Give the deck "
                           "tile a whole-tile shape, or no shape at all\n",
                           path.c_str(), layer.name.c_str(), layer.partialDeckCells,
                           layer.paintedCells);
        }
    }
    // A shape that leaves its tile still collides -- it is filed in every cell
    // it reaches into -- but it is nearly always a slip of the mouse in Tiled's
    // Tile Collision Editor rather than a decision, and nothing in the editor
    // shows it. Reported, with the distance, so it can be put back.
    if (collisionOverhangUnits(realm) > 0.0) {
        contentWarning("[map] %s: a collision shape reaches %.3f world units outside its own tile; "
                       "it still blocks, in every cell it reaches, but check it was meant\n",
                       path.c_str(), collisionOverhangUnits(realm));
    }
    // A cell on a colliding layer whose tile carries no shape blocks NOTHING.
    // Legal -- a walkable footpath painted onto the dirt layer is exactly this
    // -- and the one way a map can look solid in the editor and be walkable in
    // the game, so it is a warning with the tiles named.
    if (map.unshapedBlockingCells() > 0) {
        std::string names;
        for (const std::string& name : map.unshapedBlockingTiles()) {
            if (!names.empty()) names += ", ";
            names += name;
        }
        contentWarning("[map] WARNING %s: %d cells on a colliding layer use a tile with no "
                       "collision shape and so block nothing (%s); draw shapes on them in Tiled's "
                       "Tile Collision Editor, or move them to a layer that does not collide\n",
                       path.c_str(), map.unshapedBlockingCells(), names.c_str());
    }
    // A map nobody ticked a box on is walkable everywhere, boundary wall
    // included. Legal, and almost certainly not meant.
    if (collides.empty()) {
        contentWarning("[map] %s: no layer has \"%s\" set, so nothing on it blocks\n", path.c_str(),
                       kLayerCollisionProperty);
    }
    // Water art painted only where it cannot block: the editor shows a river
    // and the game gives you grass. Reported, not corrected -- the layer rule
    // wins, and the map needs the tiles moved onto a colliding layer.
    for (const std::string& name : map.strandedWaterTiles()) {
        contentWarning("[map] %s: tile \"%s\" is tagged water but is painted only on "
                       "layers that do not collide; those cells are plain ground\n",
                       path.c_str(), name.c_str());
    }
    return true;
}

// ---------------------------------------------------------------------------
// The authored collision shapes
// ---------------------------------------------------------------------------

// Check for the collision shapes.
// Time O(1), space O(1).
bool Terrain::hasCollisionShapes(Realm realm) const {
    return !shapeGrid(realm).empty();
}

// Get the number of collision shape sets.
// Time O(1), space O(1).
int Terrain::collisionShapeSetCount(Realm realm) const {
    return static_cast<int>(shapeGrid(realm).sets.size());
}

// Get the number of collision shape cells.
// Time O(1), space O(1).
int Terrain::collisionShapeCellCount(Realm realm) const {
    return shapeGrid(realm).cellsWithShapes;
}

// Get the number of collision decked cells.
// Time O(1), space O(1).
int Terrain::collisionDeckedCellCount(Realm realm) const {
    return shapeGrid(realm).deckedCells;
}

// Get the collision overhang units.
// Time O(1), space O(1).
double Terrain::collisionOverhangUnits(Realm realm) const {
    return shapeGrid(realm).overhangUnits;
}

// Look up the collision rings at the given position.
// Time O(items * shapes + T), space O(items * shapes + S) (including cellShapes()).
void Terrain::collisionRingsAt(int tx, int ty, Realm realm, std::vector<CellCollisionRing>& out) const {
    out.clear();
    const Grid& g = grid(realm);
    if (!g.contains(tx, ty)) return;
    // The same guard the queries use: a shape store built for other
    // dimensions describes another map, so the realm is on whole-cell
    // collision and has no rings to hand back.
    const CellShapes shapes = cellShapes(tx, ty, realm);
    if (shapes.store == nullptr) return;
    const ShapeGrid& store = *shapes.store;
    const std::size_t cell = shapes.cell;
    const std::uint32_t from = store.firstRef[cell];
    const std::uint32_t to = store.firstRef[cell + 1];
    out.reserve(to - from);
    for (std::uint32_t i = from; i < to; ++i) {
        const ShapeGrid::Ref& ref = store.refs[i];
        // A negating ref is a hole, not a solid: it is not a ring anything
        // draws or walks into. Its whole effect is on the refs below it, and
        // callers here want the collision that SURVIVED it.
        if (ref.negates) continue;
        // Where the ring's own cell is: the queries subtract this shift from
        // the point, so the geometry is offset by it. See ShapeGrid::Ref.
        const Vec2 origin{(tx + ref.dx) * kTileSize, (ty + ref.dy) * kTileSize};
        for (const CollisionShape& shape : store.sets[ref.set].shapes) {
            CellCollisionRing ring;
            ring.points = &shape.points;
            ring.origin = origin;
            ring.layer = ref.layer;
            ring.water = ref.water;
            ring.ownCell = ref.dx == 0 && ref.dy == 0;
            out.push_back(ring);
        }
    }
}

// Clear the collision shapes.
// Time O(1), space O(1).
void Terrain::clearCollisionShapes(Realm realm) {
    ShapeGrid& store = shapeGrid(realm);
    if (store.cols == 0 && store.rows == 0 && store.refs.empty() && store.sets.empty()) return;
    store = ShapeGrid();
}

// Set the collision shapes.
// Time O(T), space O(S) (including buildShapeGrid()).
bool Terrain::setCollisionShapes(const TiledMap& map, Realm realm) {
    if (!hasTileMap(realm)) return false;
    const Grid& g = grid(realm);
    // The store is indexed by the grid's dimensions, so it has to BE the same
    // map. A mismatch leaves whole-cell collision in place rather than
    // installing geometry for somewhere else.
    if (map.width() <= 0 || map.height() <= 0) return false;
    if (g.cols != map.width() || g.rows != map.height()) return false;
    ShapeGrid store;
    buildShapeGrid(map, store);
    shapeGrid(realm) = std::move(store);
    return true;
}

// Index the collision shapes by cell.
// Time O(n^2 + T), space O(items + S).
void Terrain::buildShapeGrid(const TiledMap& map, ShapeGrid& store) {
    const std::size_t cellCount =
        static_cast<std::size_t>(map.width()) * static_cast<std::size_t>(map.height());
    store = ShapeGrid();
    store.cols = map.width();
    store.rows = map.height();

    // One set per (tile, orientation) the map actually paints on a colliding
    // layer, built the first time that pair is seen: at most eight per tile in
    // the tileset, and 86 for the shipped garden. Every cell painted with that
    // pair then shares one already-transformed ring.
    std::unordered_map<std::uint64_t, std::uint32_t> setOfPair;
    // The cells each set reaches, in step with store.sets. Almost always the
    // owning cell alone; see ShapeReach.
    std::vector<ShapeReach> reachOfSet;
    // Set the value for this entry.
    // Callback time O(shapes * points + flags * vertices), space O(shapes + points) (expected, amortized).
    const auto setFor = [&](const TiledCell& cell, const TiledTileType& type) -> std::uint32_t {
        const std::uint8_t flags = cell.flags & 7u;
        const std::uint64_t key =
            (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cell.type)) << 3) | flags;
        const auto found = setOfPair.find(key);
        if (found != setOfPair.end()) return found->second;
        CollisionShapeSet built;
        bool first = true;
        for (const TiledShape& turned : orientTileShapes(type.shapes, flags)) {
            CollisionShape shape;
            shape.points = turned.points;
            shape.bounds = ringBounds(shape.points);
            shape.rectangle = ringIsItsBox(shape.points, shape.bounds);
            built.bounds = first ? shape.bounds : unionRect(built.bounds, shape.bounds);
            first = false;
            built.shapes.push_back(std::move(shape));
        }
        const std::uint32_t at = static_cast<std::uint32_t>(store.sets.size());
        reachOfSet.push_back(shapeReach(built.bounds));
        store.sets.push_back(std::move(built));
        setOfPair.emplace(key, at);
        return at;
    };

    // A layer's number, as a ref carries it. One byte, and it is only ever
    // compared: a map with more than 255 layers has its deepest ones share a
    // number rather than wrapping round to the bottom of the stack.
    // Get the layer number.
    // Callback time O(1), space O(1).
    const auto layerNumber = [](std::size_t index) {
        return static_cast<std::uint8_t>(std::min<std::size_t>(index, 255));
    };

    // NEGATION IS RESOLVED HERE, ONCE, WHEN THE STORE IS BUILT.
    //
    // `deckedBelow[cell]` is the highest layer that decks that cell over
    // completely -- a `negate_collision` layer whose tile there covers the
    // whole cell, which is a tile with no shapes at all (what a bridge deck
    // is; tiled_map.h says why an unshaped NEGATING tile means the whole cell
    // where an unshaped BLOCKING one means nothing) or one whose own shapes
    // cover the cell, which is the same deck drawn out. tileDecksWholeCell()
    // is the one place those two are recognised, and the coarse grid in
    // TiledMap::load asks it the same question, so the two views cannot drift.
    // Every contribution from a lower layer is then simply never filed, so
    // nothing downstream -- not a query, not the minimap, not collisionRingsAt
    // -- has a second rule to keep in step with the first, and a map with no
    // decks builds exactly the store it always did.
    //
    // A negating tile whose shapes cover only PART of its cell cannot be
    // resolved away like that: it cancels part of a cell, and subtracting one
    // authored ring from another is a polygon boolean this does not want to
    // be. Such a tile is filed as a NEGATING REF instead -- it is geometry,
    // and it lives in the same store as the geometry it cancels -- and only
    // the point tests read it. It is a half-supported authoring case and the
    // load report warns about it by name. See ShapeGrid::Ref::negates.
    std::vector<std::int16_t> deckedBelow(cellCount, -1);
    {
        std::size_t layerIndex = 0;
        for (const TiledLayer& layer : map.layers()) {
            const std::uint8_t thisLayer = layerNumber(layerIndex++);
            if (!layer.negates) continue;
            for (std::size_t i = 0; i < cellCount && i < layer.cells.size(); ++i) {
                const TiledCell& cell = layer.cells[i];
                if (cell.type < 0) continue;
                const std::size_t typeIndex = static_cast<std::size_t>(cell.type);
                if (typeIndex >= map.palette().size()) continue;
                // Partial deck; see above. It goes in as a negating ref below.
                if (!tileDecksWholeCell(map.palette()[typeIndex].shapes, cell.flags)) continue;
                deckedBelow[i] = static_cast<std::int16_t>(thisLayer);
            }
        }
    }

    // Two passes over the layers: count the refs per cell, then fill them. The
    // second pass runs bottom layer first, so a cell's refs come out in LAYER
    // ORDER and the last one to contain a point is the topmost -- which is what
    // decides whether that point is water or wall. Two cells of ONE layer can
    // both reach a third through an overhang; they carry the same layer number,
    // so which of them names the kind is unspecified, exactly as it is for two
    // shapes of one tile.
    //
    // `visit` is handed the cell the ref goes IN and the offset back to the
    // cell that owns the geometry, which is (0, 0) for every shape drawn inside
    // its tile.
    std::vector<std::uint32_t> counts(cellCount + 1, 0);
    // Cells a deck actually took something away from, for the load report.
    // Marked rather than counted, because eachContributingCell runs twice and
    // both passes reach the same cells.
    std::vector<std::uint8_t> cleared(cellCount, 0);
    // Update each contributing cell.
    // Callback time O(layers * cells * offsets + T), space O(S) (including callbacks).
    const auto eachContributingCell = [&](const auto& visit) {
        std::size_t layerIndex = 0;
        for (const TiledLayer& layer : map.layers()) {
            const std::uint8_t thisLayer = layerNumber(layerIndex++);
            if (!layer.collides && !layer.negates) continue;
            const bool negating = layer.negates;
            for (std::size_t i = 0; i < cellCount && i < layer.cells.size(); ++i) {
                const TiledCell& cell = layer.cells[i];
                if (cell.type < 0) continue;
                const std::size_t typeIndex = static_cast<std::size_t>(cell.type);
                if (typeIndex >= map.palette().size()) continue;
                const TiledTileType& type = map.palette()[typeIndex];
                // A blocking tile with no shapes contributes nothing (see
                // tiled_map.h), and a negating tile that decks its WHOLE cell
                // -- no shapes, or shapes covering the cell -- was folded into
                // deckedBelow above. Either way there is no ring to file here;
                // filing the whole-cell deck's own rectangle as a negating ref
                // as well would leave two rules describing one cell.
                if (type.shapes.empty()) continue;
                if (negating && tileDecksWholeCell(type.shapes, cell.flags)) continue;
                const std::uint32_t set = setFor(cell, type);
                const ShapeReach& reach = reachOfSet[set];
                // A deck above this layer cancels what it puts in THAT cell --
                // the cell the ref would be filed in, which for an overhang is
                // not the cell the tile was painted in.
                // Index the entry in this group.
                // Callback time O(T), space O(S).
                const auto fileIn = [&](std::size_t at, int dx, int dy) {
                    if (deckedBelow[at] > static_cast<std::int16_t>(thisLayer)) {
                        cleared[at] = 1;
                        return;
                    }
                    visit(at, set, type, thisLayer, dx, dy, negating);
                };
                if (reach.ownCellOnly()) {
                    fileIn(i, 0, 0);
                    continue;
                }
                const int tx = static_cast<int>(i % static_cast<std::size_t>(store.cols));
                const int ty = static_cast<int>(i / static_cast<std::size_t>(store.cols));
                for (int dy = reach.dyMin; dy <= reach.dyMax; ++dy) {
                    for (int dx = reach.dxMin; dx <= reach.dxMax; ++dx) {
                        const int nx = tx + dx;
                        const int ny = ty + dy;
                        if (nx < 0 || ny < 0 || nx >= store.cols || ny >= store.rows) continue;
                        fileIn(static_cast<std::size_t>(ny) * static_cast<std::size_t>(store.cols) +
                                   static_cast<std::size_t>(nx),
                               -dx, -dy);
                    }
                }
            }
        }
    };
    // Process each contributing cell.
    // Callback time O(1), space O(1).
    eachContributingCell([&](std::size_t i, std::uint32_t, const TiledTileType&, std::uint8_t, int, int,
                             bool) { ++counts[i]; });
    store.firstRef.assign(cellCount + 1, 0);
    std::uint32_t total = 0;
    for (std::size_t i = 0; i < cellCount; ++i) {
        store.firstRef[i] = total;
        if (counts[i] != 0) ++store.cellsWithShapes;
        total += counts[i];
    }
    store.firstRef[cellCount] = total;
    store.refs.assign(total, ShapeGrid::Ref());
    std::vector<std::uint32_t> cursor(store.firstRef.begin(), store.firstRef.end() - 1);
    // Process each contributing cell.
    // Callback time O(1), space O(1).
    eachContributingCell([&](std::size_t i, std::uint32_t set, const TiledTileType& type,
                             std::uint8_t layerIndex, int dx, int dy, bool negates) {
        ShapeGrid::Ref ref;
        ref.set = set;
        ref.dx = static_cast<std::int16_t>(dx);
        ref.dy = static_cast<std::int16_t>(dy);
        ref.layer = layerIndex;
        ref.water = type.water && !negates;
        ref.negates = negates;
        store.negating = store.negating || negates;
        store.refs[cursor[i]++] = ref;
    });
    for (std::size_t i = 0; i < cellCount; ++i) {
        if (cleared[i] != 0) ++store.deckedCells;
    }

    // How far any shape reaches outside its own cell, in world units. Zero for
    // every shape drawn inside its tile. Nothing in a query uses it -- the refs
    // above already reach every cell a shape touches -- but an author who
    // nudged a vertex a fraction of a unit past a tile edge cannot see that in
    // Tiled, so the load report says it.
    double overhang = 0.0;
    for (const CollisionShapeSet& set : store.sets) {
        if (set.shapes.empty()) continue;
        overhang = std::max(overhang, -set.bounds.left());
        overhang = std::max(overhang, -set.bounds.top());
        overhang = std::max(overhang, set.bounds.right() - kTileSize);
        overhang = std::max(overhang, set.bounds.bottom() - kTileSize);
    }
    store.overhangUnits = std::max(0.0, overhang);
}

// Load the collision shapes.
// Time O(bytes + T), space O(bytes + S) (including load() and setCollisionShapes()).
bool Terrain::loadCollisionShapes(const std::string& path, std::string& errorOut, Realm realm) {
    TiledMap map;
    if (!map.load(path, errorOut)) return false;
    if (!setCollisionShapes(map, realm)) {
        errorOut = path + " is " + std::to_string(map.width()) + "x" + std::to_string(map.height()) +
                   " cells, but realm " + std::to_string(realmIndex(realm)) + " holds a " +
                   std::to_string(tileCols(realm)) + "x" + std::to_string(tileRows(realm)) +
                   " grid; its collision stays whole-cell";
        return false;
    }
    return true;
}

// Set the tiles.
// Time O(items + T), space O(items + S).
bool Terrain::setTiles(const std::vector<std::uint8_t>& tiles, int cols, int rows, Realm realm) {
    if (!install(realm, tiles, cols, rows)) return false;
    Grid& g = grid(realm);
    // The nearest open tile to the middle: only ever a fallback for a caller
    // with nowhere better to go.
    g.spawnTile = index(g, cols / 2, rows / 2);
    if (!tileBlocks(atTile(g.spawnTile % g.cols, g.spawnTile / g.cols, realm))) return true;
    // A map whose middle is solid is perfectly legal -- a cave level starts
    // inside rock, and now that a cell blocks where its SHAPES are, an authored
    // map's middle cell is solid far more often than it used to be. Take the
    // nearest open tile instead of refusing the map. For any realm: this
    // fallback used to be reserved for the non-overworld realms, which refused
    // every small overworld map whose centre cell happened to be painted.
    int tx = 0;
    int ty = 0;
    if (nearestOpenTile(tileCenter(g.cols / 2, g.rows / 2), tx, ty, realm)) {
        g.spawnTile = index(g, tx, ty);
        return true;
    }
    // No open CELL anywhere, which no longer means there is nowhere to stand:
    // a cell counts as blocking when it holds any shape at all, and a map whose
    // every cell holds one -- a small map floored entirely with dirt edges -- is
    // mostly walkable. So the map loads, with the middle as the last-resort
    // spawn; the doors on its object layers are what actually place a player.
    contentWarning("[map] every cell of this %dx%d grid holds a blocking shape; spawnPoint() "
                   "falls back to the middle of it\n",
                   cols, rows);
    return true;
}

// ---------------------------------------------------------------------------
// Endless realms
// ---------------------------------------------------------------------------

namespace {
// Get the endless key.
// Time O(1), space O(1).
std::uint64_t endlessKey(int cx, int cy) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) |
           static_cast<std::uint32_t>(cy);
}
} // namespace

// Set the endless world.
// Time O(1), space O(1).
void Terrain::setEndlessWorld(Realm realm, std::shared_ptr<GeneratedWorld> world, int reachTiles) {
    Endless& e = endless_[realmIndex(realm)];
    e = Endless();
    e.world = std::move(world);
    Grid& g = grid(realm);
    clearCollisionShapes(realm);
    g = Grid();
    if (e.world) {
        // The dimensions of the ground, with no tiles behind them: atTile()
        // and the shape lookups ask the chunks instead. A bounded realm's are
        // its square; past them is outside, and solid. The rest are one copy
        // of a ground that repeats.
        const int reach =
            reachTiles > 0 ? std::min(reachTiles, kEndlessReachTiles) : kEndlessReachTiles;
        g.cols = 2 * reach;
        g.rows = 2 * reach;
        g.x0 = -reach;
        g.y0 = -reach;
        g.repeats = reachTiles <= 0;
    }
}

// Get the offset of the realm copy a point is in.
// Time O(1), space O(1).
Vec2 Terrain::lapOffset(Vec2 p, Realm realm) const {
    return grid(realm).repeats ? endlessLapOffset(p) : Vec2{};
}

// Check whether the terrain is endless.
// Time O(1), space O(1).
bool Terrain::isEndless(Realm realm) const {
    return endless_[realmIndex(realm)].world != nullptr;
}

// Get the endless world.
// Time O(1), space O(1).
const std::shared_ptr<GeneratedWorld>& Terrain::endlessWorld(Realm realm) const {
    return endless_[realmIndex(realm)].world;
}

// Get the endless chunk.
// Time O(bytes + T), space O(S) (including bakeChunk() and buildShapeGrid()).
const Terrain::EndlessChunk* Terrain::endlessChunk(Realm realm, int tx, int ty) const {
    Endless& e = endless_[realmIndex(realm)];
    if (!e.world || !grid(realm).contains(tx, ty)) return nullptr;
    const int cx = worldgen::wrapLattice(endlessChunkOf(tx), kEndlessChunkTiles);
    const int cy = worldgen::wrapLattice(endlessChunkOf(ty), kEndlessChunkTiles);
    const std::uint64_t key = endlessKey(cx, cy);
    if (key == e.lastKey && e.last != nullptr) {
        e.last->usedPass = e.pass;
        return e.last;
    }
    auto it = e.chunks.find(key);
    if (it == e.chunks.end()) {
        // Not streamed in yet -- a query far from everyone, or the tick that
        // moved a body into it. Baked now: the answer has to be the world's.
        //
        // Only the grid and the shapes are kept, about a tenth of the whole
        // TiledMap (its layers, art and per-tile palette). So the map is not
        // left in the world's cache: one the renderer already baked is read
        // from it, anything else is baked here and dropped. On the server,
        // which has no renderer, a cached map per resident chunk was most of
        // the endless realm's memory.
        auto chunk = std::make_unique<EndlessChunk>();
        std::shared_ptr<const TiledMap> cached = e.world->bakedChunk(cx, cy);
        TiledMap fresh;
        const TiledMap* map = cached.get();
        if (map == nullptr) {
            std::string error;
            if (e.world->bakeChunk(cx, cy, fresh, error)) {
                map = &fresh;
            } else {
                std::fprintf(stderr, "[map] %s\n", error.c_str());
            }
        }
        if (map && map->width() == kEndlessChunkTiles && map->height() == kEndlessChunkTiles) {
            chunk->grid.cols = map->width();
            chunk->grid.rows = map->height();
            chunk->grid.tiles = map->tiles();
            buildShapeGrid(*map, chunk->shapes);
        }
        it = e.chunks.emplace(key, std::move(chunk)).first;
        ++e.bakes;
    }
    e.lastKey = key;
    e.last = it->second.get();
    e.last->usedPass = e.pass;
    return e.last;
}

// Get the endless tile.
// Time O(T), space O(S) (including endlessChunk()).
Tile Terrain::endlessTile(int tx, int ty, Realm realm) const {
    const EndlessChunk* chunk = endlessChunk(realm, tx, ty);
    if (chunk == nullptr || chunk->grid.tiles.empty()) return Tile::Solid;
    const std::size_t i = static_cast<std::size_t>(endlessInChunk(ty)) * kEndlessChunkTiles +
                          static_cast<std::size_t>(endlessInChunk(tx));
    return static_cast<Tile>(chunk->grid.tiles[i]);
}

// Get the cell shapes.
// Time O(T), space O(S) (including endlessChunk()).
Terrain::CellShapes Terrain::cellShapes(int tx, int ty, Realm realm) const {
    CellShapes out;
    if (endless_[realmIndex(realm)].world) {
        const EndlessChunk* chunk = endlessChunk(realm, tx, ty);
        if (chunk == nullptr || chunk->shapes.firstRef.empty()) return out;
        out.store = &chunk->shapes;
        out.cell = static_cast<std::size_t>(endlessInChunk(ty)) * kEndlessChunkTiles +
                   static_cast<std::size_t>(endlessInChunk(tx));
        return out;
    }
    const Grid& g = grid(realm);
    const ShapeGrid& store = shapeGrid(realm);
    if (store.cols != g.cols || store.rows != g.rows || store.firstRef.empty()) return out;
    out.store = &store;
    out.cell = static_cast<std::size_t>(index(g, tx, ty));
    return out;
}

// Load nearby terrain chunks and drop distant ones.
// Time O(observers * resident + requests log requests + T), space O(requests + newChunks + S).
// Including chunk generation.
int Terrain::streamChunks(Realm realm, const std::vector<Vec2>& points, int radiusChunks,
                          int keepChunks, int budget) {
    Endless& e = endless_[realmIndex(realm)];
    if (!e.world) return 0;
    std::vector<Vec2> around = points;
    for (Vec2& p : around)
        p -= lapOffset(p, realm);
    // The chunks between two on one axis, the short way round the world.
    // Callback time O(1), space O(1).
    const auto apart = [](int a, int b) {
        return std::abs(worldgen::wrapLattice(static_cast<std::int64_t>(a) - b, kEndlessChunkTiles));
    };
    // Find the chunk containing the position.
    // Callback time O(1), space O(1).
    const auto chunkOf = [](double world) {
        return static_cast<int>(clamp(std::floor(world / (kEndlessChunkTiles * kTileSize)), -1e9, 1e9));
    };
    const Grid& g = grid(realm);
    const int chunkLo = endlessChunkOf(g.x0);
    const int chunkHi = endlessChunkOf(g.x0 + g.cols - 1);
    ++e.pass;
    // Forget what nobody is near and nothing has read lately. Whatever is
    // baked again later bakes the same.
    if (!e.chunks.empty()) {
        for (auto it = e.chunks.begin(); it != e.chunks.end();) {
            if (e.pass - it->second->usedPass <= kEndlessIdlePasses) {
                ++it;
                continue;
            }
            const int cx = static_cast<int>(static_cast<std::uint32_t>(it->first >> 32));
            const int cy = static_cast<int>(static_cast<std::uint32_t>(it->first));
            bool near = false;
            for (const Vec2& p : around) {
                if (apart(chunkOf(p.x), cx) <= keepChunks && apart(chunkOf(p.y), cy) <= keepChunks) {
                    near = true;
                    break;
                }
            }
            it = near ? std::next(it) : e.chunks.erase(it);
        }
        e.lastKey = ~0ull;
        e.last = nullptr;
    }
    // Bake what is missing, nearest first, up to the budget.
    struct Want {
        int cx, cy, d;
    };
    std::vector<Want> want;
    for (const Vec2& p : around) {
        const int pcx = chunkOf(p.x), pcy = chunkOf(p.y);
        for (int cy = pcy - radiusChunks; cy <= pcy + radiusChunks; ++cy) {
            for (int cx = pcx - radiusChunks; cx <= pcx + radiusChunks; ++cx) {
                // A bounded realm's (the Custom mode's) chunks past its edge
                // hold nothing anybody can reach.
                if (!g.repeats && (cx < chunkLo || cx > chunkHi || cy < chunkLo || cy > chunkHi)) continue;
                const int hx = worldgen::wrapLattice(cx, kEndlessChunkTiles);
                const int hy = worldgen::wrapLattice(cy, kEndlessChunkTiles);
                if (e.chunks.count(endlessKey(hx, hy))) continue;
                want.push_back({hx, hy, std::max(std::abs(cx - pcx), std::abs(cy - pcy))});
            }
        }
    }
    // Compare want by cy and cx.
    // Callback time O(1), space O(1).
    std::sort(want.begin(), want.end(), [](const Want& a, const Want& b) {
        return a.d != b.d ? a.d < b.d : (a.cy != b.cy ? a.cy < b.cy : a.cx < b.cx);
    });
    int baked = 0;
    for (const Want& w : want) {
        if (baked >= budget) break;
        if (e.chunks.count(endlessKey(w.cx, w.cy))) continue;
        endlessChunk(realm, w.cx * kEndlessChunkTiles, w.cy * kEndlessChunkTiles);
        ++baked;
    }
    // The world's own caches follow what is resident, with room to spare.
    e.world->trim(e.chunks.size() + 16);
    return baked;
}

// Get the number of resident chunks.
// Time O(1), space O(1).
int Terrain::residentChunkCount(Realm realm) const {
    return static_cast<int>(endless_[realmIndex(realm)].chunks.size());
}

// Get the number of endless bakes.
// Time O(1), space O(1).
std::uint64_t Terrain::endlessBakeCount(Realm realm) const {
    return endless_[realmIndex(realm)].bakes;
}

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------

// Open the tile count.
// Time O(tiles), space O(1).
int Terrain::openTileCount(Realm realm) const {
    const Grid& g = grid(realm);
    int n = 0;
    for (std::size_t i = 0; i < g.tiles.size(); ++i) {
        if (passableIndex(g, static_cast<int>(i))) ++n;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Collision
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// The exact tests, one cell at a time
// ---------------------------------------------------------------------------
//
// Each of the three below is asked about ONE IN-GRID CELL and answers from that
// cell's authored shapes, or -- when the cell has none -- from its coarse Tile
// over the whole 256-unit square. Which of the two is in play is a property of
// the cell, not of the map: a map may perfectly well have shapes on some cells
// and none on others, and mixing them is only ever conservative.

// Look up the cell layer at the given position.
// Time O(items * shapes + T), space O(S).
int Terrain::cellLayerAt(int tx, int ty, Vec2 p, Realm realm, bool& water) const {
    const CellShapes shapes = cellShapes(tx, ty, realm);
    const Vec2 base{p.x - tx * kTileSize, p.y - ty * kTileSize};
    int best = -1;
    // The topmost NEGATING shape containing the point, or -1. A blocking layer
    // below it is decked over there and does not count. Nearly always -1 and
    // usually not even looked for: a whole-cell deck was resolved when the
    // store was built, so only a partially-decked cell carries such a ref.
    int negated = -1;
    if (shapes.store != nullptr) {
        const ShapeGrid& store = *shapes.store;
        const std::size_t cell = shapes.cell;
        const std::uint32_t from = store.firstRef[cell];
        const std::uint32_t to = store.firstRef[cell + 1];
        for (std::uint32_t i = from; i < to; ++i) {
            const ShapeGrid::Ref& ref = store.refs[i];
            const CollisionShapeSet& set = store.sets[ref.set];
            // A ref's geometry is in ITS OWN cell's coordinates, which is this
            // cell for all but an overhanging shape. See ShapeGrid::Ref.
            const Vec2 local = ref.dx == 0 && ref.dy == 0
                                   ? base
                                   : Vec2{base.x - ref.dx * kTileSize, base.y - ref.dy * kTileSize};
            if (!rectHolds(set.bounds, local)) continue;
            for (const CollisionShape& shape : set.shapes) {
                if (!rectHolds(shape.bounds, local)) continue;
                // An axis-aligned rectangle IS its box, so the reject just
                // above was the containment test.
                if (!shape.rectangle &&
                    !pointInRing(Ring{shape.points.data(), shape.points.size()}, local)) {
                    continue;
                }
                // Refs are in layer order, so this is a running maximum; the
                // topmost shape containing the point names the KIND.
                if (ref.negates) {
                    negated = std::max(negated, static_cast<int>(ref.layer));
                } else if (static_cast<int>(ref.layer) >= best) {
                    best = static_cast<int>(ref.layer);
                    water = ref.water;
                }
                break;
            }
        }
        // The cell HAS authored shapes: they are the whole answer, including
        // when the point is in none of them.
        //
        // A blocker survives only if it is ABOVE every deck containing the
        // point; one below it is cancelled, and a cancelled cell is GROUND --
        // not wall, and not water either, so a flower on a bridge over a river
        // is on planks (see inWater()).
        if (from != to) {
            if (best > negated) return best;
            water = false;
            return -1;
        }
    }
    // The whole-cell fallback answers for THIS CELL'S 256-unit square, and only
    // for points in it. Its two siblings below get that for free -- they test a
    // segment or a circle against the square itself, which IS the containment
    // test -- and this one has to say so. No caller violates it today, but one
    // did: a neighbourhood scan that handed each cell around a point the point
    // in the middle turned one shape-less blocking cell (a client's wire grid, a
    // test's setTile) into a solid 3x3 of open ground.
    if (base.x < 0.0 || base.y < 0.0 || base.x > kTileSize || base.y > kTileSize) return -1;
    // A cell with no shapes has no kind to be: it is never water.
    if (!tileBlocks(atTile(tx, ty, realm))) return -1;
    water = false;
    return 0;
}

// Check the cell touches segment.
// Time O(items * shapes + T), space O(S).
bool Terrain::cellTouchesSegment(int tx, int ty, Vec2 a, Vec2 b, double eps, Realm realm) const {
    const CellShapes shapes = cellShapes(tx, ty, realm);
    const Vec2 origin{tx * kTileSize, ty * kTileSize};
    const Vec2 localA = a - origin;
    const Vec2 localB = b - origin;
    const double left = std::min(localA.x, localB.x) - eps;
    const double right = std::max(localA.x, localB.x) + eps;
    const double top = std::min(localA.y, localB.y) - eps;
    const double bottom = std::max(localA.y, localB.y) + eps;
    if (shapes.store != nullptr) {
        const ShapeGrid& store = *shapes.store;
        const std::size_t cell = shapes.cell;
        const std::uint32_t from = store.firstRef[cell];
        const std::uint32_t to = store.firstRef[cell + 1];
        for (std::uint32_t i = from; i < to; ++i) {
            const ShapeGrid::Ref& ref = store.refs[i];
            // A PARTIAL deck does not open a swept path. Whether a segment
            // crossed a ring tells you nothing about WHERE it crossed it, so
            // subtracting a hole from the answer would need the two clipped
            // against each other; this reports the un-decked geometry instead,
            // which blocks a little more than the art does and never less.
            // A whole-cell deck needs none of that -- what it cancels is not
            // in the store at all (setCollisionShapes) -- and that is every
            // deck any shipped map has.
            if (ref.negates) continue;
            const CollisionShapeSet& set = store.sets[ref.set];
            // Into the owning cell's coordinates; see ShapeGrid::Ref.
            const Vec2 shift{ref.dx * kTileSize, ref.dy * kTileSize};
            const Vec2 refA{localA.x - shift.x, localA.y - shift.y};
            const Vec2 refB{localB.x - shift.x, localB.y - shift.y};
            if (!rectOverlaps(set.bounds, left - shift.x, top - shift.y, right - shift.x,
                              bottom - shift.y)) {
                continue;
            }
            for (const CollisionShape& shape : set.shapes) {
                if (!rectOverlaps(shape.bounds, left - shift.x, top - shift.y, right - shift.x,
                                  bottom - shift.y)) {
                    continue;
                }
                if (ringTouchesSegment(Ring{shape.points.data(), shape.points.size()}, refA, refB,
                                       eps)) {
                    return true;
                }
            }
        }
        if (from != to) return false;
    }
    if (!tileBlocks(atTile(tx, ty, realm))) return false;
    const std::array<Vec2, 4> square = wholeCellRing();
    return ringTouchesSegment(Ring{square.data(), square.size()}, localA, localB, eps);
}

// Check the cell push circle.
// Time O(items * shapes + T), space O(S).
bool Terrain::cellPushCircle(int tx, int ty, Vec2 p, double radius, Realm realm, Vec2& pushed,
                             bool& flat) const {
    const CellShapes shapes = cellShapes(tx, ty, realm);
    const Vec2 origin{tx * kTileSize, ty * kTileSize};
    const Vec2 local = p - origin;
    const double reach = radius;
    std::optional<RingPush> corner;
    if (shapes.store != nullptr) {
        const ShapeGrid& store = *shapes.store;
        const std::size_t cell = shapes.cell;
        const std::uint32_t from = store.firstRef[cell];
        const std::uint32_t to = store.firstRef[cell + 1];
        // WHICH DECK THE BODY IS STANDING ON. A partial deck is a hole in the
        // geometry below it, and what decides whether this body is in that
        // hole is where its CENTRE is -- a flower whose middle is on the
        // planks is not shoved by the river under them. Refs are in layer
        // order bottom-first and a deck cancels what is BELOW it, so the decks
        // above a given ref are not known until the list has been walked once;
        // hence a pre-pass, skipped outright for a store with no partial deck
        // in it, which is every shipped map.
        int decked = -1;
        if (store.negating) {
            for (std::uint32_t i = from; i < to; ++i) {
                const ShapeGrid::Ref& ref = store.refs[i];
                if (!ref.negates || static_cast<int>(ref.layer) <= decked) continue;
                const CollisionShapeSet& set = store.sets[ref.set];
                const Vec2 refLocal{local.x - ref.dx * kTileSize, local.y - ref.dy * kTileSize};
                if (!rectHolds(set.bounds, refLocal)) continue;
                for (const CollisionShape& shape : set.shapes) {
                    if (!rectHolds(shape.bounds, refLocal)) continue;
                    if (!shape.rectangle &&
                        !pointInRing(Ring{shape.points.data(), shape.points.size()}, refLocal)) {
                        continue;
                    }
                    decked = static_cast<int>(ref.layer);
                    break;
                }
            }
        }
        for (std::uint32_t i = from; i < to; ++i) {
            const ShapeGrid::Ref& ref = store.refs[i];
            if (ref.negates || static_cast<int>(ref.layer) < decked) continue;
            const CollisionShapeSet& set = store.sets[ref.set];
            // Into the owning cell's coordinates, and back out again for the
            // answer; see ShapeGrid::Ref.
            const Vec2 shift{ref.dx * kTileSize, ref.dy * kTileSize};
            const Vec2 refLocal{local.x - shift.x, local.y - shift.y};
            if (!rectOverlaps(set.bounds, refLocal.x - reach, refLocal.y - reach, refLocal.x + reach,
                              refLocal.y + reach)) {
                continue;
            }
            for (const CollisionShape& shape : set.shapes) {
                if (!rectOverlaps(shape.bounds, refLocal.x - reach, refLocal.y - reach,
                                  refLocal.x + reach, refLocal.y + reach)) {
                    continue;
                }
                const std::optional<RingPush> push =
                    pushOutOfRing(Ring{shape.points.data(), shape.points.size()}, refLocal, radius);
                if (!push) continue;
                // A face hit ends the search; a corner hit is only taken if no
                // face hit turns up. See findCollision.
                if (push->flat) {
                    pushed = push->position + origin + shift;
                    flat = true;
                    return true;
                }
                if (!corner) corner = RingPush{push->position + shift, push->flat};
            }
        }
        if (from != to) {
            if (!corner) return false;
            pushed = corner->position + origin;
            flat = false;
            return true;
        }
    }
    if (!tileBlocks(atTile(tx, ty, realm))) return false;
    const std::array<Vec2, 4> square = wholeCellRing();
    const std::optional<RingPush> push =
        pushOutOfRing(Ring{square.data(), square.size()}, local, radius);
    if (!push) return false;
    pushed = push->position + origin;
    flat = push->flat;
    return true;
}

// Look up the blocking layer at the given position.
// Time O(T), space O(S) (including cellLayerAt()).
int Terrain::blockingLayerAt(Vec2 p, Realm realm, bool& water, bool outsideBlocks) const {
    water = false;
    const Grid& g = grid(realm);
    const int tx = toTileCoord(p.x);
    const int ty = toTileCoord(p.y);
    if (!g.contains(tx, ty)) {
        // Off the grid. Wall everywhere for gameplay -- which is what closes the
        // world without a single caller bounds-checking -- and air for the
        // sight test, whose reference simply has no grid entry out there.
        return outsideBlocks ? 0 : -1;
    }
    // ONE cell. A shape that leaves its tile is filed in every cell it touches
    // (ShapeGrid), so the cell a point is in is the only cell that can hold
    // geometry containing it.
    return cellLayerAt(tx, ty, p, realm, water);
}

// Find the collision.
// Time O(items^2 + T), space O(S) (including cellPushCircle()).
std::optional<Terrain::ShapeCollision> Terrain::findCollision(Vec2 position, double radius,
                                                              Realm realm) const {
    const double reach = radius + kCollisionScanBuffer;
    const int minX = std::max(tileMinX(realm), toTileCoord(position.x - reach));
    const int maxX = std::min(tileMaxX(realm), toTileCoord(position.x + reach));
    const int minY = std::max(tileMinY(realm), toTileCoord(position.y - reach));
    const int maxY = std::min(tileMaxY(realm), toTileCoord(position.y + reach));
    std::optional<ShapeCollision> corner;
    for (int tileY = minY; tileY <= maxY; ++tileY) {
        for (int tileX = minX; tileX <= maxX; ++tileX) {
            Vec2 pushed;
            bool flat = false;
            if (!cellPushCircle(tileX, tileY, position, radius, realm, pushed, flat)) continue;
            // Prefer a face hit over the seam between two cells of one wall, so
            // a body sliding along it is pushed straight off the face.
            if (flat) return ShapeCollision{pushed, true};
            if (!corner) corner = ShapeCollision{pushed, false};
        }
    }
    return corner;
}

// Find the closest walkable tile.
// Time O(tiles), space O(tiles).
bool Terrain::nearestOpenTile(Vec2 p, int& outTx, int& outTy, Realm realm) const {
    p -= lapOffset(p, realm);
    const int px = toTileCoord(p.x);
    const int py = toTileCoord(p.y);
    for (int ring = 0; ring <= kNearestOpenSearchTiles; ++ring) {
        bool found = false;
        double best = 0;
        for (int dy = -ring; dy <= ring; ++dy) {
            for (int dx = -ring; dx <= ring; ++dx) {
                // Only the ring itself; the interior was searched already.
                if (std::abs(dx) != ring && std::abs(dy) != ring) continue;
                const int tx = px + dx;
                const int ty = py + dy;
                if (tileBlocks(atTile(tx, ty, realm))) continue;
                const double d2 = distanceSq(tileCenter(tx, ty), p);
                if (!found || d2 < best) {
                    found = true;
                    best = d2;
                    outTx = tx;
                    outTy = ty;
                }
            }
        }
        if (found) return true;
    }
    return false;
}

// Find the middle of the closest walkable tile.
// Time O(tiles), space O(tiles).
bool Terrain::nearestOpenPoint(Vec2 p, Vec2& out, Realm realm) const {
    int tx = 0, ty = 0;
    if (!nearestOpenTile(p, tx, ty, realm)) return false;
    out = tileCenter(tx, ty) + lapOffset(p, realm);
    return true;
}

// Resolve the wall.
// Time O(T), space O(S) (including findCollision()).
Terrain::WallResolution Terrain::resolveWall(Vec2 position, double radius, Realm realm) const {
    WallResolution result;

    // Garbage in must not become an unbounded loop or a NaN out. A teleport
    // bug upstream costs the body a shove, never the tick.
    if (!std::isfinite(position.x) || !std::isfinite(position.y)) {
        position = realm == Realm::Arena  ? kArenaSpawn
                   : realm == kWavesRealm ? kWavesCentre
                   : realm == Realm::Maze ? activeMaze().spawn()
                                          : spawnPoint(realm);
    }
    if (!std::isfinite(radius) || radius < 0.0) radius = 0.0;
    radius = std::min(radius, kMaxResolveRadius);

    // The maze and the arena are worlds of their own with their own walls,
    // and the tile grid has nothing to say about either. Each answers for
    // itself, closure included: a body is kept inside its realm's square or
    // ring here, never dragged towards the tile map's edge.
    if (realm == Realm::Maze) {
        const Maze& maze = activeMaze();
        result.position = maze.resolveCircle(position, radius, &result.collided);
        const Vec2 closed = clampInside(result.position, radius, realm);
        if (closed.x != result.position.x || closed.y != result.position.y) result.collided = true;
        result.position = closed;
        // Deep inside the wall mass no face is within one push. Reported, as
        // the tile resolver reports its own failure; resolveCircle rescues.
        result.unresolved = maze.blocksPoint(result.position);
        return result;
    }
    if (isDiscRealm(realm)) {
        result.position = clampInside(position, radius, realm);
        result.collided = result.position.x != position.x || result.position.y != position.y;
        return result;
    }

    // Bound the scan before any tile arithmetic: a coordinate of 1e30 makes
    // the tile loop below run for the rest of the universe. The bound is this
    // realm's own rectangle, so a small map's scan stays small.
    const Rect bounds = realmBounds(realm);
    position.x = clamp(position.x, bounds.left() - kTileSize, bounds.right() + kTileSize);
    position.y = clamp(position.y, bounds.top() - kTileSize, bounds.bottom() + kTileSize);
    // Solved in the copy of a repeating realm that has tile indices.
    const Vec2 lap = lapOffset(position, realm);
    position -= lap;

    // This is the same four-pass collision solver used by
    // resolveEntityWallCollisions() in constants.ts, now against the SHAPES the
    // author drew on each blocking cell's tile rather than against the cell's
    // square: a body stops where the art stops, which on a diagonal edge is
    // most of a cell away from where the square would have stopped it.
    bool cleared = true;
    for (int pass = 0; pass < kResolvePasses; ++pass) {
        const std::optional<ShapeCollision> hit = findCollision(position, radius, realm);
        if (!hit) {
            cleared = true;
            break;
        }
        position = hit->position;
        result.collided = true;
        cleared = false;
    }

    // All four passes pushed, so the last push was never re-checked. This one
    // extra check -- reached only on deep multi-tile overlap, never on
    // ordinary wall contact -- is what decides whether the body actually came
    // out clear, and it is the only thing `unresolved` says.
    if (!cleared) cleared = !findCollision(position, radius, realm);

    result.position = position + lap;
    result.unresolved = !cleared;
    return result;
}

// Resolve the circle.
// Time O(T), space O(S) (including resolveWall() and nearestFloor()).
Vec2 Terrain::resolveCircle(Vec2 position, double radius, Realm realm) const {
    if (!std::isfinite(radius) || radius < 0.0) radius = 0.0;
    radius = std::min(radius, kMaxResolveRadius);

    const WallResolution wall = resolveWall(position, radius, realm);
    position = wall.position;
    // The maze and the arena answer for themselves, rescue and closure
    // included; everything below is tile arithmetic.
    if (realm == Realm::Maze && wall.unresolved) return activeMaze().nearestFloor(position);
    if (!hasTileMap(realm)) return position;

    // Spawners and admin teleports can place a centre deep inside several
    // blocking shapes. TypeScript's per-movement caller refuses an unresolved
    // four-pass result, but these non-movement callers need a usable point.
    // Fall back only when the exact solver is still embedded; ordinary contact
    // and sliding keep the TypeScript result above.
    if (wall.unresolved) {
        const Vec2 lap = lapOffset(position, realm);
        position -= lap;
        int tx = 0;
        int ty = 0;
        if (!nearestOpenTile(position, tx, ty, realm))
            position = spawnPoint(realm);
        else {
            const Rect open = tileRect(tx, ty);
            const double inset = std::min(radius + kWallResolveEpsilon, kTileSize * 0.49);
            position.x = clamp(position.x, open.left() + inset, open.right() - inset);
            position.y = clamp(position.y, open.top() + inset, open.bottom() - inset);
        }
        for (int pass = 0; pass < kResolvePasses; ++pass) {
            const std::optional<ShapeCollision> hit = findCollision(position, radius, realm);
            if (!hit) break;
            position = hit->position;
        }
        position += lap;
    }

    // Last-resort closure. The out-of-bounds-is-wall rule already keeps a body
    // inside; this makes it true even when the push-out could not converge.
    return clampInside(position, radius, realm);
}

// Check whether the terrain blocks this position.
// Time O(T), space O(S) (including blockingLayerAt()).
bool Terrain::blocked(Vec2 p, Realm realm) const {
    if (realm == Realm::Maze) return activeMaze().blocksPoint(p);
    if (isDiscRealm(realm)) {
        const RealmDisc ring = disc(realm);
        return distanceSq(p, ring.centre) > ring.radius * ring.radius;
    }
    bool water = false;
    return blockingLayerAt(p - lapOffset(p, realm), realm, water) >= 0;
}

// Check whether the point lies in water.
// Time O(T), space O(S) (including blockingLayerAt()).
bool Terrain::inWater(Vec2 p, Realm realm) const {
    if (!hasTileMap(realm)) return false;
    bool water = false;
    // The TOPMOST shape containing the point names the kind, so a bridge drawn
    // over a pond is a bridge. Off the grid is wall, and wall is not water.
    return blockingLayerAt(p - lapOffset(p, realm), realm, water) >= 0 && water;
}

// Measure the width and height of a realm.
// Time O(1), space O(1).
Vec2 Terrain::realmExtent(Realm realm) const {
    if (realm == Realm::Maze) {
        const double side = activeMaze().worldSize();
        return {side, side};
    }
    if (realm == Realm::Arena) return {kArenaWorldSize, kArenaWorldSize};
    if (realm == kWavesRealm || isTrialRealm(realm)) return {kWavesWorldSize, kWavesWorldSize};
    const Grid& g = grid(realm);
    // A realm with no map staged still has to answer with something finite --
    // a clamp against zero would collapse every coordinate onto the origin.
    if (g.cols <= 0 || g.rows <= 0) return {kWorldSize, kWorldSize};
    return {g.cols * kTileSize, g.rows * kTileSize};
}

// Get the bounds of a realm.
// Time O(1), space O(1).
Rect Terrain::realmBounds(Realm realm) const {
    const Vec2 extent = realmExtent(realm);
    if (!isEndless(realm)) return {0.0, 0.0, extent.x, extent.y};
    const Grid& g = grid(realm);
    if (g.repeats) return {-kEndlessHorizon, -kEndlessHorizon, 2 * kEndlessHorizon, 2 * kEndlessHorizon};
    return {g.x0 * kTileSize, g.y0 * kTileSize, extent.x, extent.y};
}

// Check whether a realm's ground repeats for ever.
// Time O(1), space O(1).
bool Terrain::repeats(Realm realm) const {
    return isEndless(realm) && grid(realm).repeats;
}

// Find where a body sent to a place is put down.
// Time O(1), space O(1).
Vec2 Terrain::settled(Vec2 p, Realm realm) const {
    return repeats(realm) ? endlessSettled(p) : p;
}

// Get the longest side of a realm.
// Time O(1), space O(1).
Vec2 Terrain::cameraCentre(Vec2 target, Vec2, Realm) const {
    return target;
}

double Terrain::realmSize(Realm realm) const {
    const Vec2 extent = realmExtent(realm);
    return std::max(extent.x, extent.y);
}

// Keep a body within the realm.
// Time O(1), space O(1).
Vec2 Terrain::clampInside(Vec2 p, double radius, Realm realm) const {
    if (!std::isfinite(radius) || radius < 0.0) radius = 0.0;
    if (isDiscRealm(realm)) {
        // Radially, onto the ring's inside face: the reference's PVP clamp
        // (src/server/playerState.ts:1989-1996) with the body's own radius
        // where it wrote PLAYER_SIZE / 2.
        const RealmDisc ring = disc(realm);
        const double maxR = std::max(0.0, ring.radius - radius);
        const Vec2 offset = p - ring.centre;
        const double distSq = offset.lengthSq();
        if (!std::isfinite(distSq)) return ring.centre;
        if (distSq <= maxR * maxR) return p;
        const double dist = std::sqrt(distSq);
        return ring.centre + offset * (maxR / dist);
    }
    // Per axis, because a map need not be square: clamping both axes against
    // the longer one would let a body walk off the short end of a corridor
    // level and stand in the void beside it.
    const Rect bounds = realmBounds(realm);
    const double marginX = std::min(radius, bounds.w * 0.25);
    const double marginY = std::min(radius, bounds.h * 0.25);
    return {clamp(p.x, bounds.left() + marginX, bounds.right() - marginX),
            clamp(p.y, bounds.top() + marginY, bounds.bottom() - marginY)};
}

// Check whether the terrain is outside.
// Time O(T), space O(S) (including blocked()).
bool Terrain::outside(Vec2 p, Realm realm) const {
    if (isDiscRealm(realm)) return blocked(p, realm);
    const Rect bounds = realmBounds(realm);
    return !(p.x >= bounds.left() && p.x < bounds.right() && p.y >= bounds.top() &&
             p.y < bounds.bottom());
}

// Check whether the segment is blocked.
// Time O(T), space O(S) (including blocksLine()).
bool Terrain::segmentBlocked(Vec2 a, Vec2 b, Realm realm) const {
    if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(b.x) || !std::isfinite(b.y)) {
        return true;
    }
    if (realm == Realm::Maze) return activeMaze().blocksLine(a, b);
    if (isDiscRealm(realm)) return false; // open floor, edge to edge
    const Vec2 lap = lapOffset(a, realm);
    a -= lap;
    b -= lap;

    // The DDA visits every cell the segment passes through and asks each for
    // the shapes filed in it. A cell it does not visit cannot hold geometry the
    // segment touches: a shape that leaves its tile is filed in every cell it
    // reaches into (ShapeGrid), so "filed in" is not "painted in".
    // Check whether the path crosses the boundary.
    // Callback time O(T), space O(S) (including cellTouchesSegment()).
    const auto crosses = [&](int cx, int cy) {
        if (!grid(realm).contains(cx, cy)) return true;
        return cellTouchesSegment(cx, cy, a, b, 0.0, realm);
    };

    int tx = toTileCoord(a.x);
    int ty = toTileCoord(a.y);
    if (crosses(tx, ty)) return true;

    const int endTx = toTileCoord(b.x);
    const int endTy = toTileCoord(b.y);
    if (tx == endTx && ty == endTy) return false;

    const double dx = b.x - a.x;
    const double dy = b.y - a.y;
    const int stepX = dx > 0 ? 1 : (dx < 0 ? -1 : 0);
    const int stepY = dy > 0 ? 1 : (dy < 0 ? -1 : 0);

    // Amanatides-Woo: tMax is the ray parameter at the next grid line on each
    // axis, tDelta the parameter cost of a whole tile. An axis with no motion
    // gets an infinite tMax and is simply never chosen.
    const double kInf = std::numeric_limits<double>::infinity();
    double tMaxX = kInf, tMaxY = kInf, tDeltaX = kInf, tDeltaY = kInf;
    if (stepX != 0) {
        const double boundary = (stepX > 0 ? (tx + 1) : tx) * kTileSize;
        tMaxX = (boundary - a.x) / dx;
        tDeltaX = kTileSize / std::fabs(dx);
    }
    if (stepY != 0) {
        const double boundary = (stepY > 0 ? (ty + 1) : ty) * kTileSize;
        tMaxY = (boundary - a.y) / dy;
        tDeltaY = kTileSize / std::fabs(dy);
    }

    for (int step = 0; step < kMaxSegmentSteps; ++step) {
        if (tMaxX < tMaxY) {
            if (tMaxX > 1.0) return false; // the segment ended first
            tx += stepX;
            tMaxX += tDeltaX;
        } else {
            if (tMaxY > 1.0) return false;
            ty += stepY;
            tMaxY += tDeltaY;
        }
        if (crosses(tx, ty)) return true;
        if (tx == endTx && ty == endTy) return false;
    }
    // Longer than twice the map: nonsense input, and unseeable is the safe
    // answer for every caller (line of sight, "can I walk straight there").
    return true;
}

// Check the segment touches blocking tile.
// Time O(rows * columns + T), space O(S) (including cellTouchesSegment()).
bool Terrain::segmentTouchesBlockingTile(Vec2 a, Vec2 b, double eps, Realm realm) const {
    // Nonsense endpoints clip to an empty tile range in the reference, which
    // reports no crossing. Refusing a step on garbage input would be worse
    // than letting it through: the guard exists to stop a body moving where it
    // could not have walked, not to stop it moving at all.
    if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(b.x) || !std::isfinite(b.y)) {
        return false;
    }
    if (!std::isfinite(eps) || eps < 0.0) eps = 0.0;
    const Vec2 lap = lapOffset(a, realm);
    a -= lap;
    b -= lap;

    // Clamped to the grid, as the reference clamps its scan: tiles outside it
    // are air, so skipping them changes nothing and keeps the loop small. No
    // widening for an overhanging shape -- it is filed in every cell it reaches
    // into, so the box the segment covers is the box to ask.
    const int minTx = std::max(tileMinX(realm), toTileCoord(std::min(a.x, b.x) - eps));
    const int maxTx = std::min(tileMaxX(realm), toTileCoord(std::max(a.x, b.x) + eps));
    const int minTy = std::max(tileMinY(realm), toTileCoord(std::min(a.y, b.y) - eps));
    const int maxTy = std::min(tileMaxY(realm), toTileCoord(std::max(a.y, b.y) + eps));

    for (int ty = minTy; ty <= maxTy; ++ty) {
        for (int tx = minTx; tx <= maxTx; ++tx) {
            if (cellTouchesSegment(tx, ty, a, b, eps, realm)) return true;
        }
    }
    return false;
}

// Check for the line of sight.
// Time O(samples + T), space O(S) (including blocksLine() and blockingLayerAt()).
bool Terrain::hasLineOfSight(Vec2 a, Vec2 b, Realm realm, int sampleCount) const {
    const double dx = b.x - a.x;
    const double dy = b.y - a.y;
    const double distance = std::sqrt(dx * dx + dy * dy);

    // Anything this close sees itself, whatever it is standing in. The order
    // matters: the reference answers the short ray before it even asks which
    // world the endpoints are in.
    if (distance < 10.0) return true;

    if (realm == Realm::Maze) return !activeMaze().blocksLine(a, b);
    if (isDiscRealm(realm)) return true;
    a -= lapOffset(a, realm);

    const int samples = std::max(1, sampleCount);
    for (int i = 0; i <= samples; ++i) {
        const double t = static_cast<double>(i) / samples;
        const Vec2 sample{a.x + dx * t, a.y + dy * t};
        // Outside the grid is AIR, not wall -- the reference's grid has no
        // entry out there, so leaving the map does not by itself break sight.
        // Each sample is a POINT against the shapes: a sample inside the notch
        // of a concave edge sees through it, which is what the art shows.
        bool water = false;
        if (blockingLayerAt(sample, realm, water, /*outsideBlocks=*/false) >= 0) return false;
    }
    return true;
}

// Find the open spawn.
// Time O(T), space O(S) (including blocked() and resolveCircle()).
Vec2 Terrain::findOpenSpawn(Rng& rng, Vec2 around, double radius, Realm realm) const {
    if (isDiscRealm(realm)) {
        if (!std::isfinite(around.x) || !std::isfinite(around.y)) {
            around = realm == Realm::Arena ? kArenaSpawn : kWavesCentre;
        }
        radius = std::isfinite(radius) ? clamp(radius, 0.0, disc(realm).radius) : 0.0;
        return clampInside(around + rng.insideCircle(radius), kPlayerBaseRadius, realm);
    }
    if (realm == Realm::Maze) {
        const Maze& maze = activeMaze();
        if (!std::isfinite(around.x) || !std::isfinite(around.y)) around = maze.spawn();
        radius = std::isfinite(radius) ? clamp(radius, 0.0, maze.worldSize()) : 0.0;
        for (int attempt = 0; attempt < 24; ++attempt) {
            const Vec2 p = around + rng.insideCircle(radius);
            if (!maze.isFloor(p)) continue;
            if (distanceSq(maze.resolveCircle(p, kPlayerBaseRadius), p) < 1.0) return p;
        }
        // Nothing open nearby: the nearest floor the resolver can reach from
        // the request, or failing that the entrance, which is always floor.
        const Vec2 pushed = maze.resolveCircle(around, kPlayerBaseRadius);
        return maze.isFloor(pushed) ? pushed : maze.spawn();
    }

    if (!std::isfinite(around.x) || !std::isfinite(around.y)) around = spawnPoint(realm);
    radius = std::isfinite(radius) ? clamp(radius, 0.0, realmSize(realm)) : 0.0;

    for (int attempt = 0; attempt < 24; ++attempt) {
        const Vec2 p = around + rng.insideCircle(radius);
        // The exact shapes, not the coarse tile: a cell whose tile carries any
        // shape is Wall in the coarse grid, so asking it would throw away the
        // open part of every edge and rail cell and send the search to the
        // nearest shapeless tile instead -- off a walkway built of them.
        if (blocked(p, realm)) continue;
        // Reject pockets a body would immediately be squeezed out of: landing
        // in a one-tile gap between boulders reads as spawning inside a wall.
        if (distanceSq(resolveCircle(p, kPlayerBaseRadius, realm), p) < 1.0) return p;
    }

    Vec2 c;
    if (nearestOpenPoint(around, c, realm)) {
        // Jitter inside the tile so repeated fallbacks do not stack every mob
        // on one point.
        const double j = kTileSize * 0.25;
        return {c.x + rng.range(-j, j), c.y + rng.range(-j, j)};
    }
    return spawnPoint(realm);
}

// ---------------------------------------------------------------------------
// Maze
// ---------------------------------------------------------------------------

namespace {

/// The authored layouts, one per daily biome, at CORRIDOR resolution: each
/// character becomes a 2x2 block of cells, which is what leaves room for the
/// corner fillets. '#' is void; every other letter is corridor and names the
/// difficulty band it belongs to. 'S' is the entrance, 'B' a boss room.
constexpr int kMazeTemplateDim = 22;
constexpr const char* kMazeTemplates[3][kMazeTemplateDim] = {
    // garden
    {
        "######################", "#mmm#mmmm#lll##llllee#", "#m#m#m##m#m#l##l##l#e#",
        "#m#m#m##m#m#l##l##l#e#", "#m#m#mB#m#m#llll##l#e#", "#m#m####m######l##l#e#",
        "#m#mmmmmm######l##l#e#", "#m#############m####e#", "#m#####cccuuuu#mmB##e#",
        "#l#####c##u##u######e#", "#ll##Scc##u##u######e#", "##ll######u##rrrrrree#",
        "###l######u##r###e##e#", "###ll#rrrrr##r###e##e#", "#l##l#r###r##r###e#ee#",
        "#l##l#r###rrrr###e####", "#ll#e#r#rrr##r#eeeeee#", "#l##e#r######r#e####e#",
        "#l##e#r######r#e##l#e#", "#eeeeeeeeeeeer#e##e#e#", "###############eeeeee#",
        "######################",
    },
    // desert
    {
        "######################", "#Bmmmm#mmmmmBmmm#mll##", "#mmmm##m#######mmm#ll#",
        "#mmmm##m############l#", "#mmmm##l##S##l######l#", "#mmmmmll##c##lll####l#",
        "#mmm###l##c####l#elll#", "#mm####l##c####l#e####", "#m#####l##c####eeee###",
        "#######l##cc###eeeee##", "#######l##c###eeeeeee#", "#eeeelll#cc##eeeeeeee#",
        "#e#e###l##c##eeeeeeee#", "#e#####ll#c##eeeeeeee#", "#e###e##l#u##e#eeee#e#",
        "#eerrre#e#uu#e##ere#e#", "#e##r#e#e#u##e###r##e#", "#e##r#e#e#u##l##rr##e#",
        "#e##r#eee#u####rr###l#", "#e##r#####u###rr###ll#", "#e##rrrruuuuurr###lll#",
        "######################",
    },
    // ocean
    {
        "######################", "#####mmmmmm######Bmm##", "#####m####mmm######m##",
        "###llm######m######m##", "###l#m######m#mlllmm##", "#lll#m##mmm#m#m#l##m##",
        "#l###mmmm#B#mmm#l##m##", "#ll#########m###l##m##", "##l#############l##mm#",
        "##le############l#####", "###e##cccScccc##l#####", "###e##c######c##llll##",
        "###e##c######c###l####", "###e##c##u###c###eeee#", "#eee##ccccu##cc#####e#",
        "#e#######u####c#u##ee#", "#e###r###u####uuuu#e##", "#e#rrrr##u######u##ee#",
        "#r#r#r###u#uuu######e#", "#r#r#u#uuuuu#u#rrr#rr#", "#rrr#uuu#####rrr#rrr##",
        "######################",
    },
};

/// Difficulty band a template character names, or -1 for anything the grid
/// does not understand. An unknown character is treated as void rather than
/// rejected: a bad hand-edit must not take the server down on the day the
/// rotation reaches that biome.
/// Get the maze zone of character.
/// Time O(1), space O(1).
int mazeZoneOfChar(char c) {
    switch (c) {
        case 'c':
            return 0;
        case 'u':
            return 1;
        case 'r':
            return 2;
        case 'e':
            return 3;
        case 'l':
            return 4;
        case 'm':
            return 5;
        case 'S':
            return 0; // the entrance room is common
        case 'B':
            return 5; // boss rooms are the deepest band
        default:
            return -1;
    }
}

// Get the maze cell center.
// Time O(1), space O(1).
Vec2 mazeCellCenter(int tx, int ty) {
    return {kMazeOriginX + (tx * 2 + 1) * kMazeCellSize, kMazeOriginY + (ty * 2 + 1) * kMazeCellSize};
}

} // namespace

// Generate the maze for the chosen day.
// Time O(cells), space O(cells) (including zone generation).
void Maze::setDay(std::int64_t dayNumber) {
    day_ = dayNumber;
    const int pick = static_cast<int>(((dayNumber % 3) + 3) % 3);
    biome_ = static_cast<MazeBiome>(pick);
    const char* const* rows = kMazeTemplates[pick];

    const int d = kMazeTemplateDim;
    gridDim_ = d * 2;

    // Pass one: the corridor lattice, its bands, the entrance and the bosses.
    std::vector<std::uint8_t> walkable(static_cast<std::size_t>(d) * d, 0);
    std::vector<std::uint8_t> bands(static_cast<std::size_t>(d) * d, 255);
    int spawnX = -1;
    int spawnY = -1;
    std::vector<int> bossCells;
    for (int y = 0; y < d; ++y) {
        for (int x = 0; x < d; ++x) {
            const char c = rows[y][x];
            const int zone = mazeZoneOfChar(c);
            if (zone < 0) continue;
            walkable[static_cast<std::size_t>(y) * d + x] = 1;
            bands[static_cast<std::size_t>(y) * d + x] = static_cast<std::uint8_t>(zone);
            if (c == 'S' && spawnX < 0) {
                spawnX = x;
                spawnY = y;
            }
            if (c == 'B') bossCells.push_back(y * d + x);
        }
    }
    if (spawnX < 0) {
        // No entrance authored: the first walkable cell, which client and
        // server agree on just as readily as an authored one would.
        for (int i = 0; i < d * d && spawnX < 0; ++i) {
            if (walkable[static_cast<std::size_t>(i)]) {
                spawnX = i % d;
                spawnY = i / d;
            }
        }
    }

    // Pass two: expand each corridor cell to a 2x2 block and code the corners.
    // A floor cell rounds CONVEX where two voids meet it diagonally; a void
    // cell rounds CONCAVE where two corridors do. Both codes name the shared
    // vertex the fillet is centred on, which is what lets one number drive
    // collision and rendering alike.
    const int dim = gridDim_;
    values_.assign(static_cast<std::size_t>(dim) * dim, 0);
    zones_.assign(static_cast<std::size_t>(dim) * dim, 255);
    // Look up the tile.
    // Callback time O(1), space O(1).
    const auto tileAt = [&](int x, int y, int a, int b) -> int {
        const int nx = x + a;
        const int ny = y + b;
        if (nx < 0 || ny < 0 || nx >= d || ny >= d) return 0;
        return walkable[static_cast<std::size_t>(ny) * d + nx];
    };
    // Set the grid.
    // Callback time O(1), space O(1).
    const auto setGrid = [&](int gx, int gy, int v) {
        values_[static_cast<std::size_t>(gy) * dim + gx] = static_cast<std::uint8_t>(v);
    };
    for (int y = 0; y < d; ++y) {
        for (int x = 0; x < d; ++x) {
            const bool walk = walkable[static_cast<std::size_t>(y) * d + x] != 0;
            const std::uint8_t zone = bands[static_cast<std::size_t>(y) * d + x];
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    zones_[static_cast<std::size_t>(y * 2 + sy) * dim + (x * 2 + sx)] = zone;
                }
            }
            const int top = tileAt(x, y, 0, -1);
            const int bottom = tileAt(x, y, 0, 1);
            const int left = tileAt(x, y, -1, 0);
            const int right = tileAt(x, y, 1, 0);
            if (walk) {
                if (top == 0) {
                    setGrid(x * 2, y * 2, left == 0 ? 7 : 1);
                    setGrid(x * 2 + 1, y * 2, right == 0 ? 5 : 1);
                } else {
                    setGrid(x * 2, y * 2, 1);
                    setGrid(x * 2 + 1, y * 2, 1);
                }
                if (bottom == 0) {
                    setGrid(x * 2, y * 2 + 1, left == 0 ? 6 : 1);
                    setGrid(x * 2 + 1, y * 2 + 1, right == 0 ? 4 : 1);
                } else {
                    setGrid(x * 2, y * 2 + 1, 1);
                    setGrid(x * 2 + 1, y * 2 + 1, 1);
                }
            } else {
                if (top) {
                    setGrid(x * 2, y * 2, (left && tileAt(x, y, -1, -1)) ? 15 : 0);
                    setGrid(x * 2 + 1, y * 2, (right && tileAt(x, y, 1, -1)) ? 13 : 0);
                } else {
                    setGrid(x * 2, y * 2, 0);
                    setGrid(x * 2 + 1, y * 2, 0);
                }
                if (bottom) {
                    setGrid(x * 2, y * 2 + 1, (left && tileAt(x, y, -1, 1)) ? 14 : 0);
                    setGrid(x * 2 + 1, y * 2 + 1, (right && tileAt(x, y, 1, 1)) ? 12 : 0);
                } else {
                    setGrid(x * 2, y * 2 + 1, 0);
                    setGrid(x * 2 + 1, y * 2 + 1, 0);
                }
            }
        }
    }

    spawn_ = spawnX < 0 ? Vec2{kMazeOriginX, kMazeOriginY} : mazeCellCenter(spawnX, spawnY);
    bossSpots_.clear();
    bossSpots_.reserve(bossCells.size());
    for (int idx : bossCells)
        bossSpots_.push_back(mazeCellCenter(idx % d, idx / d));
}

// Get the cell value.
// Time O(1), space O(1).
std::uint8_t Maze::cellValue(int gx, int gy) const {
    if (gx < 0 || gy < 0 || gx >= gridDim_ || gy >= gridDim_) return 0;
    return values_[static_cast<std::size_t>(gy) * gridDim_ + gx];
}

// Check the cell blocks point.
// Time O(1), space O(1).
bool Maze::cellBlocksPoint(int gx, int gy, Vec2 world) const {
    const int value = cellValue(gx, gy);
    if (value == 0) return true;
    if (value == 1) return false;
    // The fillet is a circle of one whole cell centred on the vertex the code
    // names. A convex floor corner keeps the point INSIDE that circle; a
    // concave void corner keeps it outside.
    const double cornerX = kMazeOriginX + (gx + ((value >> 1) & 1)) * kMazeCellSize;
    const double cornerY = kMazeOriginY + (gy + (value & 1)) * kMazeCellSize;
    const double dx = world.x - cornerX;
    const double dy = world.y - cornerY;
    const bool withinArc = dx * dx + dy * dy <= kMazeCellSize * kMazeCellSize;
    return value >= 12 ? withinArc : !withinArc;
}

// Get the zone of cell.
// Time O(1), space O(1).
int Maze::zoneOfCell(int gx, int gy) const {
    if (gx < 0 || gy < 0 || gx >= gridDim_ || gy >= gridDim_) return -1;
    const std::uint8_t zone = zones_[static_cast<std::size_t>(gy) * gridDim_ + gx];
    return zone == 255 ? -1 : static_cast<int>(zone);
}

// Get the number of floor cells.
// Time O(values), space O(1).
int Maze::floorCellCount() const {
    int count = 0;
    for (const std::uint8_t v : values_) {
        if (v == 1 || (v >= 4 && v <= 7)) ++count;
    }
    return count;
}

// Check the blocks point.
// Time O(1), space O(1).
bool Maze::blocksPoint(Vec2 p) const {
    if (!contains(p)) return false;
    const int gx = static_cast<int>(std::floor((p.x - kMazeOriginX) / kMazeCellSize));
    const int gy = static_cast<int>(std::floor((p.y - kMazeOriginY) / kMazeCellSize));
    return cellBlocksPoint(gx, gy, p);
}

// Check whether the point lies on the maze floor.
// Time O(1), space O(1).
bool Maze::isFloor(Vec2 p) const {
    if (!contains(p)) return false;
    const int gx = static_cast<int>(std::floor((p.x - kMazeOriginX) / kMazeCellSize));
    const int gy = static_cast<int>(std::floor((p.y - kMazeOriginY) / kMazeCellSize));
    const int v = cellValue(gx, gy);
    return v == 1 || (v >= 4 && v <= 7);
}

// Get the blocks line.
// Time O(steps), space O(1).
bool Maze::blocksLine(Vec2 a, Vec2 b) const {
    if (!contains(a) && !contains(b)) return false;
    // A degenerate endpoint would make the step count NaN or astronomical and
    // spin this loop; no legitimate sight line spans anywhere near that far.
    if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(b.x) || !std::isfinite(b.y)) {
        return false;
    }
    const double dx = b.x - a.x;
    const double dy = b.y - a.y;
    const double dist = std::sqrt(dx * dx + dy * dy);
    const int steps = static_cast<int>(clamp(std::ceil(dist / (kMazeCellSize / 3.0)), 1.0, 1024.0));
    for (int i = 0; i <= steps; ++i) {
        const double t = static_cast<double>(i) / steps;
        if (blocksPoint({a.x + dx * t, a.y + dy * t})) return true;
    }
    return false;
}

// Resolve the once.
// Time O(1), space O(1).
bool Maze::resolveOnce(Vec2 position, double radius, Vec2& out) const {
    const double g = kMazeCellSize;
    const double u = position.x - kMazeOriginX;
    const double v = position.y - kMazeOriginY;
    const int cx = static_cast<int>(std::floor(u / g));
    const int cy = static_cast<int>(std::floor(v / g));

    // Get the val.
    // Callback time O(1), space O(1).
    const auto val = [&](int a, int b) { return static_cast<int>(cellValue(cx + a, cy + b)); };

    // Push out around a corner vertex given in maze-local units. A convex
    // floor corner holds the centre within (g - r) of the vertex; a concave
    // void corner holds it beyond (g + r).
    // Check the curve check.
    // Callback time O(1), space O(1).
    const auto curveCheck = [&](double ox, double oy, int inverse, Vec2& hit) {
        double dx = u - ox;
        double dy = v - oy;
        double d = std::sqrt(dx * dx + dy * dy);
        // A convex corner collides once the centre has strayed OUTSIDE its
        // arc, a concave one once it has strayed inside. Both are written as
        // plain comparisons, so a NaN distance reads as clear and no push is
        // invented for a body that has no position to speak of.
        const double target = inverse == 0 ? g - radius : g + radius;
        const bool overlapping = inverse == 0 ? d > target : d < target;
        if (!overlapping) return false;
        if (d == 0.0) {
            dx = 1.0;
            dy = 0.0;
            d = 1.0;
        }
        const double s = target / d;
        hit = {kMazeOriginX + ox + dx * s, kMazeOriginY + oy + dy * s};
        return true;
    };

    struct Corner {
        double ox, oy;
        int inverse;
    };
    // Look up the corner.
    // Callback time O(1), space O(1).
    const auto cornerOf = [&](int tile, int baseX, int baseY) {
        const int left = (tile >> 1) & 1;
        const int top = tile & 1;
        return Corner{(baseX + left) * g, (baseY + top) * g, (tile >> 3) & 1};
    };

    const int tile0 = val(0, 0);
    if (tile0 != 1) {
        if (tile0 == 0) {
            // The centre is inside solid void. Movement never puts it there,
            // but an instantaneous shove -- mob contact, petal knockback --
            // is applied after wall resolution and can. Answering "no
            // collision" would let the body noclip the whole lattice, so it
            // is pushed out through the nearest walkable face and the outer
            // iteration finishes the job.
            const double lx = u - cx * g;
            const double ly = v - cy * g;
            // Check for a floor cell.
            // Callback time O(1), space O(1).
            const auto isFloorCell = [&](int a, int b) {
                const int t = val(a, b);
                return t == 1 || (t >= 4 && t <= 7);
            };
            bool found = false;
            double bestDepth = 0.0;
            Vec2 best;
            // Evaluate this candidate.
            // Callback time O(1), space O(1).
            const auto consider = [&](double depth, Vec2 q) {
                if (!found || depth < bestDepth) {
                    found = true;
                    bestDepth = depth;
                    best = q;
                }
            };
            if (isFloorCell(-1, 0)) consider(lx, {kMazeOriginX + cx * g - radius, position.y});
            if (isFloorCell(1, 0)) consider(g - lx, {kMazeOriginX + (cx + 1) * g + radius, position.y});
            if (isFloorCell(0, -1)) consider(ly, {position.x, kMazeOriginY + cy * g - radius});
            if (isFloorCell(0, 1)) consider(g - ly, {position.x, kMazeOriginY + (cy + 1) * g + radius});
            // Not found only deep inside the wall mass, which one knock cannot
            // reach.
            if (found) out = best;
            return found;
        }
        const Corner c = cornerOf(tile0, cx, cy);
        if (curveCheck(c.ox, c.oy, c.inverse, out)) return true;
    }
    if (val(-1, 0) != 1 && u - cx * g < radius) {
        const int tile = val(-1, 0);
        if (tile == 0) {
            out = {kMazeOriginX + cx * g + radius, position.y};
            return true;
        }
        const Corner c = cornerOf(tile, cx - 1, cy);
        if (curveCheck(c.ox, c.oy, c.inverse, out)) return true;
    }
    if (val(0, -1) != 1 && v - cy * g < radius) {
        const int tile = val(0, -1);
        if (tile == 0) {
            out = {position.x, kMazeOriginY + cy * g + radius};
            return true;
        }
        const Corner c = cornerOf(tile, cx, cy - 1);
        if (curveCheck(c.ox, c.oy, c.inverse, out)) return true;
    }
    if (val(1, 0) != 1 && (cx + 1) * g - u < radius) {
        const int tile = val(1, 0);
        if (tile == 0) {
            out = {kMazeOriginX + (cx + 1) * g - radius, position.y};
            return true;
        }
        const Corner c = cornerOf(tile, cx + 1, cy);
        if (curveCheck(c.ox, c.oy, c.inverse, out)) return true;
    }
    if (val(0, 1) != 1 && (cy + 1) * g - v < radius) {
        const int tile = val(0, 1);
        if (tile == 0) {
            out = {position.x, kMazeOriginY + (cy + 1) * g - radius};
            return true;
        }
        const Corner c = cornerOf(tile, cx, cy + 1);
        if (curveCheck(c.ox, c.oy, c.inverse, out)) return true;
    }
    return false;
}

// Find the nearest open maze cell.
// Time O(radius^3), space O(1) (each ring scans its entire square).
Vec2 Maze::nearestFloor(Vec2 p) const {
    if (gridDim_ <= 0) return spawn_;
    const int cx =
        clamp(static_cast<int>(std::floor((p.x - kMazeOriginX) / kMazeCellSize)), 0, gridDim_ - 1);
    const int cy =
        clamp(static_cast<int>(std::floor((p.y - kMazeOriginY) / kMazeCellSize)), 0, gridDim_ - 1);
    for (int ring = 0; ring < gridDim_; ++ring) {
        Vec2 best;
        double bestDistSq = -1.0;
        for (int gy = cy - ring; gy <= cy + ring; ++gy) {
            for (int gx = cx - ring; gx <= cx + ring; ++gx) {
                if (std::abs(gx - cx) != ring && std::abs(gy - cy) != ring) continue;
                if (cellValue(gx, gy) != 1) continue;
                const Vec2 centre{kMazeOriginX + (gx + 0.5) * kMazeCellSize,
                                  kMazeOriginY + (gy + 0.5) * kMazeCellSize};
                const double d = distanceSq(centre, p);
                if (bestDistSq < 0.0 || d < bestDistSq) {
                    bestDistSq = d;
                    best = centre;
                }
            }
        }
        if (bestDistSq >= 0.0) return best;
    }
    return spawn_;
}

// Resolve the circle.
// Time O(1), space O(1).
Vec2 Maze::resolveCircle(Vec2 position, double radius, bool* collided) const {
    bool hitAny = false;
    for (int pass = 0; pass < 4; ++pass) {
        Vec2 pushed;
        if (!resolveOnce(position, radius, pushed)) break;
        position = pushed;
        hitAny = true;
    }
    if (collided) *collided = hitAny;
    return position;
}

namespace {

/// The mutable half of the shared maze. Private so that everything outside
/// this file can read today's maze but only setActiveMazeDay() can change it.
/// Access the current maze for editing.
/// Time O(1), space O(1) (after first use).
Maze& mutableActiveMaze() {
    static Maze maze(currentMazeDay());
    return maze;
}

} // namespace

// Get current maze day.
// Time O(1), space O(1).
std::int64_t currentMazeDay() {
    using namespace std::chrono;
    const auto epochMillis =
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    return static_cast<std::int64_t>(epochMillis / 86400000);
}

// Get the current maze.
// Time O(1), space O(1) (after first use).
const Maze& activeMaze() {
    return mutableActiveMaze();
}

// Switch to the maze for the given day.
// Time O(cells), space O(cells) (constant if the day is unchanged).
void setActiveMazeDay(std::int64_t dayNumber) {
    if (mutableActiveMaze().day() != dayNumber) mutableActiveMaze().setDay(dayNumber);
}

} // namespace flix
