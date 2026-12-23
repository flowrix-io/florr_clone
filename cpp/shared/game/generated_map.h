#pragma once
// The ENDLESS realm: a world no one drew, generated chunk by chunk out of the
// procedural generator (shared/game/worldgen.h) wherever someone goes.
//
// A `maps/maps.json` entry that says `"generated"` instead of `"file"` is one:
//
//     { "generated": "infinite", "seed": "infinite-640" }
//
// The value is the realm's id, as a `.tmj`'s stem would be. Nothing of the
// world travels and nothing of it is baked up front: the server and the
// client each bake the same 48x48-tile chunk out of the seed and the staged
// tileset the moment they need it, and drop it when nobody is near. The
// handshake's content hash covers the manifest's bytes and folds in
// worldgen::kWorldGenVersion, which is what says two programs bake the same
// world.
//
// THE COORDINATES. Unlike every other realm, an endless one is centred on
// (0, 0) -- the generator's origin, so realm tiles and chunks are the
// generator's own numbers -- and runs negative as far as positive. It has no
// edge: kEndlessReachTiles out from the origin (2.7e11 units, about 28 years
// of non-stop walking at a flower's top speed) the same world comes round
// again, joined on without a seam (worldgen::kPeriodCells), and again after
// that. Ground, areas and difficulty all repeat; the one door is in the copy
// round the origin.
//
// Tile, chunk and zone indices stay 32-bit because nothing indexes further
// than one copy and a little past it: a position is taken into the copy round
// the origin (endlessLapOffset), asked about there, and the answer moved back
// (Terrain, sectionAt, sectionsNear). Positions are doubles in the simulation
// and on the wire (ByteWriter::position), exact to a fraction of a unit for
// thousands of copies. Coarser than that and a step is lost in the rounding, so
// nobody is put down that far: past kEndlessSettled an arrival is made at the
// same place in the copy round the origin (endlessSettled), the same ground to
// the last tile. So no coordinate is too far to teleport to.
//
// WHAT A CHUNK HOLDS (bakeChunk):
//
//   - THE GROUND. The generator's cells are read as the CORNERS of the tiles,
//     which is what the tileset's corner Wang sets want: each tile picks its
//     dirt, water, sewage or prism edge piece -- turned by its flip bits --
//     from which of its four corners are wall, so every such wall has the
//     authored rounded edge and collides along it. The circuit board is
//     square-edged, as computer.tmj is: each wall cell is a whole
//     computer_ground_green tile (layer "wall"), or water_computer where the
//     generator laid that pattern in water (layer "computer_water"). A corner pair the tileset has no piece for (two opposite
//     corners) is opened, in a fixed number of passes that read only a few
//     cells around it, so a chunk bakes the same whatever is baked beside it.
//     Before that, the same way, corners are opened wherever the sewers'
//     decks, the board's squares or a river's planks would wall apart two
//     cells the generator joined (joinGround), so every open cell is walked
//     to as the generator promises, never squeezed through a point.
//     A microchip is a prop on the board. The sewers are the exception, built
//     as sewers.tmj is: sewage floor, grate decks over the walkways (a
//     negate_collision layer) and the grate set's railings round them.
//   - THE BRIDGES. Where the generator cut a tunnel through a river of the
//     plains, the desert or the jungle (a bridge corner), the river runs on under it and
//     planks lie over it, as garden.tmj lays them: bridge_r_0 at each bank,
//     bridge_c_0/1 between, turned down for a crossing that runs down, on a
//     topmost negate_collision layer -- so the planks are the walkable,
//     dry way across. A crossing that steps sideways is planked through the
//     step (markBridges).
//   - THE FLOOR, under it, in each biome's own tiles; the Infinite's is the
//     rainbow (rainbow_c_*.svg), its hue turning along the diagonal.
//
// THE SECTIONS (sectionsNear). The biome layout, read on a 4-tile lattice, is
// cut into zones -- the cells of a jittered lattice of seeds about 32 tiles
// apart -- and each biome inside one zone is a section with ONE difficulty, a
// whole number from 0 to 130 read off one smooth field over the whole realm:
// fractal Perlin noise sampled at the zone's seed (zoneDifficulty). So the
// ground rises and falls steadily, about half a tier from zone to zone, in
// hills of hard ground and valleys of easy, and each band is a blend of the
// two tiers either side of its difficulty -- up to about 90% ultra and 10%
// super at the top. The Infinite sits a little harder than the ground beside
// it. Round the door the field eases down to common. Only this realm reads
// the field; drawn maps keep their own bands. Supers here are stock, as a
// prestige twin's are (SpawnZone::supersAreStock). A section is a spawn band
// (a polygon, holes and all) at that difficulty, growing its biome's mob
// group (the Infinite grows every group). A second field of the same kind,
// independent of the first, sets how thick the band's mobs stand: 0.8 to 2
// times the ordinary density, mostly about 1.1, the 2x swarms rare peaks
// (zoneDensity).
// The sections tile the world, so every point is in exactly one; the spawner
// makes bands of the ones near someone and retires them when nobody is.
// Each is an AREA with a name of its own, made from its key in its biome's
// vocabulary ("Verdant Glade", "The Dunes of Korvalen"); the minimap caption
// names the area the flower stands in.
//
// ONE DOOR, on open plain, desert or reef ground nearest the generator's
// origin, where the difficulty field is eased down to common.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <cmath>
#include <cstdint>

#include "shared/game/section_key.h"
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "shared/core/json.h"
#include "shared/core/types.h"
#include "shared/game/constants.h"
#include "shared/game/worldgen.h"

namespace flix {

class TiledMap;

struct GeneratedMapSpec {
    std::string id;   ///< the entry's `generated` value; the realm's id
    std::string seed; ///< the generator's seed text
};

/// Reads a manifest entry. False, with the reason, for an entry that is not a
/// generated one or that names no usable id.
/// Parse the generated map entry.
/// Time O(bytes + log fields), space O(bytes).
bool parseGeneratedMapEntry(const Json& entry, GeneratedMapSpec& out, std::string& errorOut);

/// True when a manifest entry is a generated realm rather than a file.
/// Check for a generated map entry.
/// Time O(log fields), space O(1).
inline bool isGeneratedMapEntry(const Json& entry) {
    return entry.isObject() && entry.contains("generated");
}

/// Tiles per side of a chunk: the generator's own chunk, so a realm chunk is
/// exactly one generator chunk.
inline constexpr int kEndlessChunkTiles = 48;
/// Half the period the world repeats at, in tiles and chunks: the copy round
/// the origin is tiles [-kEndlessReachTiles, kEndlessReachTiles).
inline constexpr int kEndlessReachTiles = worldgen::kHalfPeriodCells;
inline constexpr int kEndlessReachChunks = kEndlessReachTiles / kEndlessChunkTiles;
/// The whole period, in tiles and in units.
inline constexpr int kEndlessTiles = worldgen::kPeriodCells;
inline constexpr double kEndlessPeriod = kEndlessTiles * kTileSize;
static_assert(kEndlessChunkTiles == worldgen::kChunk && kEndlessReachTiles < (1 << 30) && kEndlessTiles > 0);

/// The rectangle a repeating realm answers realmBounds() with, each way, in
/// units: 2^52, the last doubles that tell one unit from the next. Nobody gets
/// near it: arrivals are settled (endlessSettled) some five hundred times
/// closer in, and the walk from there is hundreds of thousands of years.
inline constexpr double kEndlessHorizon = 4503599627370496.0;

/// What to take off `at` to bring it into the copy of the world round the
/// origin: a whole number of periods on each axis, (0, 0) for every place in
/// that copy. Exact, and so is taking it off.
/// Time O(1), space O(1).
inline Vec2 endlessLapOffset(Vec2 at) {
    constexpr double half = kEndlessPeriod * 0.5;
    const auto axis = [](double v) {
        if ((v >= -half && v < half) || !std::isfinite(v)) return 0.0;
        return std::floor((v + half) / kEndlessPeriod) * kEndlessPeriod;
    };
    return {axis(at.x), axis(at.y)};
}
/// How far out, each way, a place is still taken as it is written: sixteen
/// copies, where a double holds a thousandth of a unit.
inline constexpr double kEndlessSettled = 16.0 * kEndlessPeriod;
/// Where to put a body sent to `at`: `at` itself, or, past kEndlessSettled on
/// either axis, the same place in the copy round the origin. Exact for every
/// finite number a double holds.
/// Time O(1), space O(1).
inline Vec2 endlessSettled(Vec2 at) {
    if (!std::isfinite(at.x) || !std::isfinite(at.y)) return at;
    if (std::fabs(at.x) <= kEndlessSettled && std::fabs(at.y) <= kEndlessSettled) return at;
    return {std::remainder(at.x, kEndlessPeriod), std::remainder(at.y, kEndlessPeriod)};
}
/// The copy of `at` nearest to `to`: what a map centred on `to` marks it at.
/// Time O(1), space O(1).
inline Vec2 endlessNearest(Vec2 at, Vec2 to) {
    return at - endlessLapOffset(at - to);
}

/// The chunk a tile is in, and the tile's place inside it, for negative
/// tiles too.
/// Get the endless chunk.
/// Time O(1), space O(1).
inline constexpr int endlessChunkOf(int tile) {
    return tile >= 0 ? tile / kEndlessChunkTiles : -((-tile - 1) / kEndlessChunkTiles) - 1;
}
// Get the endless in chunk.
// Time O(1), space O(1).
inline constexpr int endlessInChunk(int tile) {
    return tile - endlessChunkOf(tile) * kEndlessChunkTiles;
}
static_assert(endlessChunkOf(-1) == -1 && endlessInChunk(-1) == kEndlessChunkTiles - 1 &&
              endlessChunkOf(-kEndlessChunkTiles) == -1 && endlessChunkOf(47) == 0);

/// GeneratedCorners::bridge bits. A BRIDGE CORNER is a tunnel the generator
/// cut through a river of the plains or the desert: open, but drawn as the
/// water it crosses, with planks over it (the page's "a bridge over water").
/// The other bits describe the TILE whose top-left corner this is.
inline constexpr std::uint8_t kBridgeCorner = 1;
inline constexpr std::uint8_t kBridgeTile = 2;     ///< planks on this tile
inline constexpr std::uint8_t kBridgeVertical = 4; ///< running top to bottom
inline constexpr std::uint8_t kBridgeStart = 8;    ///< its left (or top) end
inline constexpr std::uint8_t kBridgeEnd = 16;     ///< its right (or bottom) end

/// The ground a chunk is baked from: its 49 x 49 corners, after the opposite
/// diagonals are opened. What bakeChunk paints, exposed for the tests.
struct GeneratedCorners {
    int x0 = 0; ///< the first corner, in generator cells
    int y0 = 0;
    int side = 0;
    std::vector<std::uint8_t> open;   ///< 1 where the corner is open ground
    std::vector<std::uint8_t> biome;  ///< worldgen::Biome
    std::vector<std::uint8_t> kind;   ///< worldgen::Kind, on walls
    std::vector<std::uint8_t> bridge; ///< kBridge* bits

    // Look up an entry by index.
    // Time O(1), space O(1).
    std::size_t at(int x, int y) const { return static_cast<std::size_t>(y) * side + x; }
};

/// One section: a biome inside one zone, and the band it is.
struct GeneratedSection {
    /// Stable across bakes: the zone and the biome; never 0. Every copy of the
    /// section the repeating world holds has the same one -- the same name,
    /// difficulty and discovery -- and `lap` says which copy this is.
    std::uint64_t key = 0;
    Vec2 lap; ///< whole periods from the copy round the origin
    int biome = 0;         ///< worldgen::Biome
    int tier = 0;          ///< rarityIndex of the tier its difficulty mostly spawns
    double difficulty = 0; ///< difficultyForTierValue(tier)
    /// How thick its mobs stand: a multiplier on the ordinary density, 0.8
    /// to 2, read off the realm's second smooth field (zoneDensity). Mostly
    /// about 1.1; 2 only on the rare peaks.
    double density = 1.0;
    std::string name;          ///< the area's own name, made from its key ("Verdant Glade")
    std::string mobs;          ///< the band's `mobs` distribution
    bool noRareMobs = false;   ///< worldgen::BiomeInfo::noRareMobs
    std::vector<Vec2> polygon; ///< realm coordinates; holes joined by bridges
    Rect bounds;
    /// Where its name goes on a map: the middle of the section's own block
    /// nearest the middle of all of them, so it is always inside the
    /// section, whatever its shape.
    Vec2 label;
};

/// The side of a section ZONE, in tiles: zone (i, j)'s lattice cell is tiles
/// [i * 32, i * 32 + 32) on each axis, and its sections lie within that cell
/// and a block (4 tiles) round it. What a map culls zones by.
inline constexpr int kSectionZoneTiles = 32;

/// A least-recently-used cache by 64-bit key.
template <typename T>
class GeneratedLru {
  public:
    // Find the matching entry in the generated lru.
    // Time O(1), space O(1).
    T* find(std::uint64_t key) {
        const auto it = map_.find(key);
        if (it == map_.end()) return nullptr;
        order_.splice(order_.begin(), order_, it->second.second);
        return &it->second.first;
    }
    // Get the peek.
    // Time O(1), space O(1).
    const T* peek(std::uint64_t key) const {
        const auto it = map_.find(key);
        return it == map_.end() ? nullptr : &it->second.first;
    }
    // Store the generated value in the cache.
    // Time O(1), space O(1) (amortized).
    T& put(std::uint64_t key, T value) {
        if (T* had = find(key)) return *had = std::move(value);
        order_.push_front(key);
        return map_.emplace(key, std::make_pair(std::move(value), order_.begin())).first->second.first;
    }
    // Strip whitespace from both ends.
    // Time O(iterations), space O(1).
    void trim(std::size_t keep) {
        while (order_.size() > keep) {
            map_.erase(order_.back());
            order_.pop_back();
        }
    }
    // Get the size of the generated lru.
    // Time O(1), space O(1).
    std::size_t size() const { return map_.size(); }

  private:
    std::unordered_map<std::uint64_t, std::pair<T, std::list<std::uint64_t>::iterator>> map_;
    std::list<std::uint64_t> order_; // most recent first
};

/// One endless realm's world. Bakes on demand and keeps what it baked until
/// trimmed; single-threaded, as the server's tick and the client's frame are.
class GeneratedWorld {
  public:
    /// Reads the tileset from `dataDir` and finds the door. Null, with the
    /// reason, when the tileset lacks a tile the world paints with or the seed
    /// leaves no open ground near its origin.
    /// Create a world from the generation settings.
    /// Time O(n^2 + T), space O(bytes + S) (expected).
    static std::shared_ptr<GeneratedWorld> create(const GeneratedMapSpec& spec,
                                                  const std::string& dataDir, std::string& errorOut);
    // Release resources held by the generated world.
    // Time O(1), space O(1).
    ~GeneratedWorld();
    GeneratedWorld(const GeneratedWorld&) = delete;
    GeneratedWorld& operator=(const GeneratedWorld&) = delete;

    // Get the spec.
    // Time O(1), space O(1).
    const GeneratedMapSpec& spec() const { return spec_; }

    /// The realm chunk (cx, cy) -- tiles [cx*48, cx*48+48) on each axis -- as a
    /// loaded 48x48 Tiled map. Baked on first ask; a chunk a whole period away
    /// is the same map.
    /// Get the chunk.
    /// Time O(bytes + T), space O(S) (including bakeChunk()).
    std::shared_ptr<const TiledMap> chunk(int cx, int cy);
    /// The chunk only if it is already baked.
    /// Get the baked chunk.
    /// Time O(1), space O(1).
    std::shared_ptr<const TiledMap> bakedChunk(int cx, int cy) const;
    /// The bake of one chunk, without the cache: what chunk() keeps.
    /// Cache the chunk.
    /// Time O(n + T), space O(nodes + bytes + S).
    bool bakeChunk(int cx, int cy, TiledMap& out, std::string& errorOut);

    /// The door: where a flower walking in stands, in realm coordinates.
    /// Look up the door.
    /// Time O(1), space O(1).
    Vec2 door() const { return door_; }

    /// Every section whose zone seed lies within `radius` of `at` (realm
    /// coordinates), whole -- a section is never cut at the radius.
    /// Get the sections.
    /// Time O(chunks + sections + T), space O(sections + S) (including section generation).
    std::vector<GeneratedSection> sectionsNear(Vec2 at, double radius);
    /// The section holding `at`; key 0 for a place that is not a number.
    /// Look up the section at the given position.
    /// Time O(sections + T), space O(S).
    GeneratedSection sectionAt(Vec2 at);
    /// Every section of zone (i, j) (see kSectionZoneTiles), whole, wherever
    /// (i, j) is: past the period, the zone's copy there. The
    /// reference is good until the next call that bakes or trims.
    /// Get the zone sections.
    /// Time O(n^2 + T), space O(bytes + S) (amortized).
    const std::vector<GeneratedSection>& zoneSections(int i, int j);

    /// A chunk's corners, as bakeChunk reads them (realm chunk coordinates).
    /// Get the corners.
    /// Time O(rows * columns + items + T), space O(items + S).
    GeneratedCorners corners(int cx, int cy);

    /// The ground of tiles [x0, x0 + w) x [y0, y0 + h), row-major, one entry a
    /// tile: the generator's cell at its top-left corner -- whether it is open,
    /// its biome and what its wall is made of (worldgen::Cell, Biome, Kind).
    /// What a map's overview is painted from: no art, no corners, just the
    /// generator's own chunks, which the sections read anyway.
    struct Ground {
        std::uint8_t cell = 0;  ///< worldgen::Cell
        std::uint8_t biome = 0; ///< worldgen::Biome
        std::uint8_t kind = 0;  ///< worldgen::Kind; meaningful on walls
    };
    // Build the ground.
    // Time O(chunks + cells + T), space O(cells + S) (including chunk generation).
    void ground(int x0, int y0, int w, int h, std::vector<Ground>& out);

    /// Forgets all but the `keepChunks` most recently used baked chunks (and a
    /// proportionate share of the generator's chunks and the sections).
    /// Strip whitespace from both ends.
    /// Time O(iterations), space O(1).
    void trim(std::size_t keepChunks);
    // Get the number of baked chunks.
    // Time O(1), space O(1).
    std::size_t bakedChunkCount() const { return baked_.size(); }

  private:
    // Initialize the generated world.
    // Time O(1), space O(1).
    GeneratedWorld();
    struct Palette;
    struct Cell {
        std::uint8_t cell = 0;
        std::uint8_t biome = 0;
        std::uint8_t kind = 0;
    };
    /// One generator cell, generator coordinates.
    /// Get the cell.
    /// Time O(T), space O(S) (including genChunk()).
    Cell cell(int gx, int gy);
    // Get the gen chunk.
    // Time O(T), space O(S) (including chunk()).
    const worldgen::Chunk& genChunk(int gcx, int gcy);
    /// The majority biome of section-lattice block (bx, by), generator blocks.
    /// Block the biome.
    /// Time O(n^2), space O(bytes + cells).
    int blockBiome(int bx, int by);
    /// The zone seed (i, j) block (bx, by) belongs to.
    /// Get the zone.
    /// Time O(items^2), space O(1).
    void zoneOf(int bx, int by, int& i, int& j) const;
    /// Seed (i, j)'s position, in blocks.
    /// Get the zone seed.
    /// Time O(1), space O(1).
    Vec2 zoneSeed(int i, int j) const;
    /// The difficulty of biome `biome`'s section of zone (i, j): the realm's
    /// smooth field at the zone's seed, eased in round the door.
    /// Get the zone difficulty.
    /// Time O(1), space O(1).
    double zoneDifficulty(int i, int j, int biome) const;
    /// The mob density of zone (i, j)'s sections: a second, independent
    /// Perlin field at the zone's seed, 0.8 to 2, the top rare.
    /// Get the zone density.
    /// Time O(1), space O(1).
    double zoneDensity(int i, int j) const;

    GeneratedMapSpec spec_;
    std::string dataDir_;
    std::unique_ptr<worldgen::Generator> gen_;
    std::unique_ptr<Palette> palette_;
    Json tilesetRef_; ///< the tileset, embedded in every chunk's document
    Vec2 door_;
    int doorZoneI_ = 0, doorZoneJ_ = 0;
    std::uint32_t variantSeed_ = 0, zoneSeed_ = 0, zoneJitter_ = 0, raritySeed_ = 0,
                  difficultySeed_ = 0;
    std::uint32_t densitySeed_ = 0;

    GeneratedLru<std::shared_ptr<const TiledMap>> baked_;
    GeneratedLru<std::shared_ptr<const worldgen::Chunk>> genChunks_;
    GeneratedLru<std::vector<GeneratedSection>> zones_;
    GeneratedLru<std::vector<std::uint8_t>> blockBiomes_;
};

} // namespace flix
