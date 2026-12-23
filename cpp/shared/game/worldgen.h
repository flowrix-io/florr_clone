#pragma once
// The procedural world: an endless grid of cells, every one a function of a
// seed and its own coordinates, made CHUNK x CHUNK at a time.
//
// A port of the viewer the generator was designed in (worldgen.html at the
// repository root), cell for cell: the same seed gives the same world in the
// page and in the game, which is what makes the page a map of the realm.
// Change one and change the other, and bump kWorldGenVersion, which the
// handshake's content hash folds in (a client and a server that generate a
// different world from the same manifest must not shake hands).
//
// All of it is cellular automata, run as a pyramid: a coarse lattice is seeded
// at random and smoothed, then each level is upsampled onto a finer lattice, a
// few cells are flipped at random, and it is smoothed again. Big smooth shapes
// come from the coarse levels, organic edges from the fine ones. Each level is
// computed over the chunk plus a halo as wide as its iteration count, which is
// exactly what the automaton needs to give a chunk's cells the same values its
// neighbours would compute for them.
//
//   - Biomes: a multi-state majority automaton lays out the regions; another
//     splits the ant regions into the three kinds of nest.
//   - Terrain: every biome runs its own automata, modelled on its map in
//     maps/.
//   - Connectivity: inside each chunk every open region is joined up with the
//     cheapest tunnels (tiny sealed pockets are filled instead), so a chunk is
//     one open region, and crossings are cut between chunks so that every open
//     cell of the endless world is reachable from every other.
//
// The game bakes a square window of this into a Tiled map
// (shared/game/generated_map.h); nothing here knows about tiles or realms.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace flix::worldgen {

/// Bump whenever a change here, or in generated_map.cpp, changes what a seed
/// produces. Folded into the content hash (ContentRegistry), so a client
/// built with one generator cannot join a server running another.
inline constexpr int kWorldGenVersion = 13; // The world repeats every kPeriodCells.

inline constexpr int kChunk = 48;

/// THE WORLD REPEATS. Cell (x + kPeriodCells, y) is cell (x, y), and the same
/// down the other axis, with nothing at the join: every random draw is made at
/// a lattice point wrapped into one period (wrapLattice), so the automata and
/// the noise run straight across it. For that the period is a whole number of
/// every lattice anything is drawn on -- 16128 = 2^8 x 3^2 x 7 cells is the
/// least that is -- and half of it is too, so the first copy is centred on the
/// origin. It is about as long as 32-bit cell indices leave room for.
inline constexpr int kPeriodUnit = 16128;
inline constexpr int kHalfPeriodCells = kPeriodUnit * 66000;
inline constexpr int kPeriodCells = 2 * kHalfPeriodCells;
static_assert(kPeriodUnit % kChunk == 0 && (kPeriodUnit / kChunk) % 3 == 0);

/// Lattice coordinate `v` of a lattice of `scale`-cell squares, in the copy of
/// the world round the origin: in [-half, half), half a period either way.
/// Time O(1), space O(1).
inline constexpr int wrapLattice(std::int64_t v, int scale) {
    const std::int64_t half = kHalfPeriodCells / scale;
    if (v >= -half && v < half) return static_cast<int>(v);
    const std::int64_t period = 2 * half;
    const std::int64_t m = (v + half) % period;
    return static_cast<int>((m < 0 ? m + period : m) - half);
}
static_assert(wrapLattice(kHalfPeriodCells, 1) == -kHalfPeriodCells &&
              wrapLattice(-kHalfPeriodCells / 48 - 1, 48) == kHalfPeriodCells / 48 - 1);

/// Cell values. Everything but Wall is open.
enum Cell : std::uint8_t {
    Floor = 0,
    Wall = 1,
    Tunnel = 2, ///< wall cut away to join regions up
};

/// What a wall is made of.
enum Kind : std::uint8_t {
    KindWall = 0,
    KindWater = 1,
    KindChip = 2, ///< a sealed pocket of the computer, filled with a chip
};

enum Biome : std::uint8_t {
    Garden = 0,
    Desert,
    Ocean,
    Computer,
    AntHell,
    FireAntHell,
    Termite,
    Sewers,
    /// The rainbow biome: open prism plains between stone pillars, every mob
    /// group there is, a little harder than the ground round it.
    Infinite,
    /// jungle.tmj's ground: dense dirt thickets and the odd pool on darker
    /// grass, in small rare patches inside the plains. After the Infinite so
    /// every biome before it keeps its number.
    Jungle,
    kBiomeCount,
};

struct BiomeInfo {
    const char* id;
    const char* name;
    /// The mob distribution its bands grow (maps/README.md "Mob groups").
    const char* mobs;
    /// Sealed pockets smaller than this are filled rather than joined.
    int minPocket;
    /// How wide a tunnel cut through it is.
    int tunnel;
    /// Its bands leave out every group's rare finds: a member weighted under
    /// kRareGroupWeight (server/systems/spawning.h) in its own group -- C++,
    /// C--, the shiny ladybug, ... -- and the stand-ins (the square, the
    /// magician, the folder). The Infinite: it rolls every group there is, and
    /// a rare find in every group at once is not rare.
    bool noRareMobs;
};
// Get the biome info.
// Time O(1), space O(1).
const BiomeInfo& biomeInfo(int biome);

/// One generated chunk: kChunk x kChunk cells, row-major.
struct Chunk {
    int cx = 0;
    int cy = 0;
    std::vector<std::uint8_t> cells; ///< Cell
    std::vector<std::uint8_t> biome; ///< Biome
    std::vector<std::uint8_t> kind;  ///< Kind; meaningful on walls
};

/// A rectangle of the world, row-major, as the chunks say.
struct Region {
    int x0 = 0;
    int y0 = 0;
    int w = 0;
    int h = 0;
    std::vector<std::uint8_t> cells;
    std::vector<std::uint8_t> biome;
    std::vector<std::uint8_t> kind;
};

class Generator {
  public:
    // Initialize the generator.
    // Time O(1), space O(1).
    explicit Generator(const std::string& seed);
    // Release resources held by the generator.
    // Time O(1), space O(1).
    ~Generator();
    Generator(const Generator&) = delete;
    Generator& operator=(const Generator&) = delete;

    /// The chunk at chunk coordinates (cx, cy). Not cached: a chunk is a pure
    /// function of the seed and its coordinates, wrapped into one period.
    /// Get the chunk.
    /// Time O(T), space O(S) (including generateChunk()).
    Chunk chunk(int cx, int cy) const;

    // Section discovery needs the biome of each tile before players get
    // close enough to need walls, crossings or tunnels.
    // Get the chunk biomes.
    // Time O(n^2), space O(bytes + cells).
    std::vector<std::uint8_t> chunkBiomes(int cx, int cy) const;

    /// Every cell of [x0, x0+w) x [y0, y0+h), generated chunk by chunk.
    /// Get the region.
    /// Time O(n^2 + T), space O(cells + items + S) (including chunk()).
    Region region(int x0, int y0, int w, int h) const;

    /// The seed's own hash of `k`: an independent stream for each purpose.
    /// Look up the terrain subdivision.
    /// Time O(1), space O(1).
    std::uint32_t sub(std::uint32_t k) const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// The generator's hashing, exposed for the map baker's own deterministic
/// choices (tile variants, section rarities). Bit-for-bit the page's.
/// Hash the bytes of a string.
/// Time O(bytes), space O(1).
std::uint32_t stringHash(const std::string& text);
// Hash a pair of coordinates.
// Time O(1), space O(1).
std::uint32_t hash2(std::int32_t x, std::int32_t y, std::uint32_t seed);
// Generate a repeatable random value for a point.
// Time O(1), space O(1).
double rand2(std::int32_t x, std::int32_t y, std::uint32_t seed);

} // namespace flix::worldgen
