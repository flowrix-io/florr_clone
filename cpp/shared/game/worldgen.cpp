// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/game/worldgen.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>

// A line-for-line port of the GENERATOR section of worldgen.html. Integer
// arithmetic is done in uint32/int32 exactly where the page does it through
// Math.imul, `| 0` and `>>> 0`, and every floating-point expression is the
// page's in the page's order, so the two produce the same cells. Where the page
// relies on a JavaScript rounding rule (Math.round, Math.floor of a quotient,
// `>>` on a negative number) the rule is spelled out here.
//
// JavaScript never fuses a multiply and an add, so neither may this file: a
// fused a + b * c rounds once where the page rounds twice, and a push that
// lands a hair either side of a half then rounds to a different cell.
#pragma STDC FP_CONTRACT OFF

namespace flix::worldgen {
namespace {

constexpr int N = kChunk * kChunk;

// ---------------------------------------------------------------------------
// Arithmetic the page gets from JavaScript
// ---------------------------------------------------------------------------

/// Math.floor(a / b) for integers, b > 0.
/// Divide and round toward negative infinity.
/// Time O(1), space O(1).
inline int floorDiv(int a, int b) {
    const int q = a / b;
    return (a % b != 0 && (a < 0) != (b < 0)) ? q - 1 : q;
}

/// The page's mod(): always in [0, n).
/// Get the mod.
/// Time O(1), space O(1).
inline int mod(int a, int n) {
    return ((a % n) + n) % n;
}

/// Math.round: half way rounds toward +infinity.
/// Get the JS round.
/// Time O(1), space O(1).
inline int jsRound(double v) {
    return static_cast<int>(std::floor(v + 0.5));
}

} // namespace

// ---------------------------------------------------------------------------
// Hashing
// ---------------------------------------------------------------------------

// Hash the bytes of a string.
// Time O(bytes), space O(1).
std::uint32_t stringHash(const std::string& text) {
    std::uint32_t h = 2166136261u;
    for (unsigned char c : text) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

// Hash a pair of coordinates.
// Time O(1), space O(1).
std::uint32_t hash2(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    std::uint32_t h = seed ^ (static_cast<std::uint32_t>(x) * 0x27d4eb2du);
    h = (h ^ (h >> 15)) * 0x85ebca6bu;
    h ^= static_cast<std::uint32_t>(y) * 0x165667b1u;
    h = (h ^ (h >> 13)) * 0xc2b2ae35u;
    h ^= h >> 16;
    return h;
}

// Generate a repeatable random value for a point.
// Time O(1), space O(1).
double rand2(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    return static_cast<double>(hash2(x, y, seed)) / 4294967296.0;
}

namespace {

// Value noise at cell (x, y), -1..1: a random value at each point of a lattice
// of `scale` cells, blended across the square with smoothstep.
// Get the smooth noise.
// Time O(1), space O(1).
double smoothNoise(double cellX, double cellY, int scale, std::uint32_t seed) {
    const double x = cellX / scale, y = cellY / scale;
    const double fx = std::floor(x), fy = std::floor(y);
    const double tx = x - fx, ty = y - fy;
    const double u = tx * tx * (3 - 2 * tx), v = ty * ty * (3 - 2 * ty);
    const int X = wrapLattice(static_cast<int>(fx), scale), X1 = wrapLattice(X + 1, scale);
    const int Y = wrapLattice(static_cast<int>(fy), scale), Y1 = wrapLattice(Y + 1, scale);
    const double a = rand2(X, Y, seed), b = rand2(X1, Y, seed);
    const double c = rand2(X, Y1, seed), d = rand2(X1, Y1, seed);
    const double top = a + (b - a) * u, bottom = c + (d - c) * u;
    return 2 * (top + (bottom - top) * v) - 1;
}

} // namespace

namespace {

using Grid = std::vector<std::uint8_t>;

// ---------------------------------------------------------------------------
// Cellular automata
// ---------------------------------------------------------------------------

// Life-like rule over the 8 neighbours: an open cell becomes wall with at least
// `birth` wall neighbours, a wall stays with at least `survive`. Rim cells keep
// their values; the halo absorbs them.
// Run a smoothing pass on the binary grid.
// Time O(iterations * cells), space O(cells) (one grid per pass, at most 16 states).
Grid stepBinary(Grid a, int w, int h, int birth, int survive, int iters) {
    Grid b(static_cast<std::size_t>(w) * h);
    for (int it = 0; it < iters; ++it) {
        b = a;
        for (int y = 1; y < h - 1; ++y) {
            for (int x = 1; x < w - 1; ++x) {
                const int i = y * w + x;
                const int n = a[i - w - 1] + a[i - w] + a[i - w + 1] + a[i - 1] + a[i + 1] +
                              a[i + w - 1] + a[i + w] + a[i + w + 1];
                b[i] = a[i] ? (n >= survive ? 1 : 0) : (n >= birth ? 1 : 0);
            }
        }
        std::swap(a, b);
    }
    return a;
}

// Multi-state majority rule: each cell takes the most common state in its 3x3
// block, keeping its own on a tie.
// Smooth the grid using each cell's neighbors.
// Time O(iterations * cells), space O(cells) (one grid per pass, at most 16 states).
Grid stepMajority(Grid a, int w, int h, int K, int iters) {
    Grid b(static_cast<std::size_t>(w) * h);
    std::array<std::uint8_t, 16> cnt{};
    for (int it = 0; it < iters; ++it) {
        b = a;
        for (int y = 1; y < h - 1; ++y) {
            for (int x = 1; x < w - 1; ++x) {
                const int i = y * w + x;
                // A cell agreeing with four or more of its neighbours holds
                // five of the nine: no other state can outnumber it. Most
                // cells do, so the full count below is the rare case.
                const std::uint8_t c = a[i];
                const int same = (a[i - w - 1] == c) + (a[i - w] == c) + (a[i - w + 1] == c) +
                                 (a[i - 1] == c) + (a[i + 1] == c) + (a[i + w - 1] == c) +
                                 (a[i + w] == c) + (a[i + w + 1] == c);
                if (same >= 4) continue; // b[i] is already a[i]
                cnt.fill(0);
                cnt[a[i - w - 1]]++;
                cnt[a[i - w]]++;
                cnt[a[i - w + 1]]++;
                cnt[a[i - 1]]++;
                cnt[a[i]]++;
                cnt[a[i + 1]]++;
                cnt[a[i + w - 1]]++;
                cnt[a[i + w]]++;
                cnt[a[i + w + 1]]++;
                int best = a[i];
                int bc = cnt[best];
                for (int s = 0; s < K; ++s) {
                    if (cnt[s] > bc) {
                        best = s;
                        bc = cnt[s];
                    }
                }
                b[i] = static_cast<std::uint8_t>(best);
            }
        }
        std::swap(a, b);
    }
    return a;
}

/// One level of a pyramid (the page's spec entries, resolved).
struct LevelSpec {
    int scale = 1;
    int iters = -1;    ///< -1: the pyramid kind's default
    double p = 0.0;    ///< binary, top level: chance of wall
    double flip = 0.0; ///< chance a cell is re-rolled on the way down
    int birth = 5;
    int survive = 4;
    bool square = false; ///< no jitter: keep the lattice's straight edges
};

struct Level {
    int scale = 1;
    int iters = 0;
    std::uint32_t jitter = 0;
    double p = 0.0;
    double flip = 0.0;
    std::uint32_t refineSeed = 0;
    int birth = 5;
    int survive = 4;
};

struct Pyramid {
    bool multi = false;
    std::uint32_t s = 0;
    int K = 2;
    std::vector<double> weights;
    double total = 0.0;
    std::vector<Level> levels;

    // Choose a cell state from the weighted options.
    // Time O(items), space O(1).
    int pick(double r) const {
        double acc = 0.0;
        for (int i = 0; i < K; ++i) {
            acc += weights[static_cast<std::size_t>(i)] / total;
            if (r < acc) return i;
        }
        return K - 1;
    }

    // Initialize the terrain pyramid.
    // Time O(items), space O(1).
    std::uint8_t init(int X, int Y) const {
        if (multi) return static_cast<std::uint8_t>(pick(rand2(X, Y, s)));
        return rand2(X, Y, s) < levels[0].p ? 1 : 0;
    }

    // Get the refine.
    // Time O(items), space O(1).
    std::uint8_t refine(const Level& L, std::uint8_t v, int X, int Y) const {
        if (!(L.flip > 0.0)) return v;
        if (multi) {
            const std::uint32_t hh = hash2(X, Y, L.refineSeed);
            return (hh & 0xffffu) / 65536.0 < L.flip
                       ? static_cast<std::uint8_t>(pick((hh >> 16) / 65536.0))
                       : v;
        }
        return rand2(X, Y, L.refineSeed) < L.flip ? static_cast<std::uint8_t>(v ^ 1) : v;
    }

    // Smooth one level of the terrain grid.
    // Time O(iterations * cells), space O(cells) (one grid per pass, at most 16 states).
    Grid step(const Level& L, Grid g, int w, int h, int n) const {
        if (multi) return stepMajority(std::move(g), w, h, K, n);
        return stepBinary(std::move(g), w, h, L.birth, L.survive, n);
    }
};

// Set up the terrain generation levels.
// Time O(levels + weights), space O(levels + weights).
Pyramid makePyramid(std::uint32_t s, bool multi, std::vector<double> weights,
                    const std::vector<LevelSpec>& spec) {
    Pyramid P;
    P.multi = multi;
    P.s = s;
    if (multi) {
        P.K = static_cast<int>(weights.size());
        P.weights = std::move(weights);
        for (double w : P.weights)
            P.total += w;
    }
    for (std::size_t i = 0; i < spec.size(); ++i) {
        const LevelSpec& L = spec[i];
        assert(kPeriodUnit % L.scale == 0 && "the world's period must hold whole lattice squares");
        Level out;
        out.scale = L.scale;
        out.iters = L.iters >= 0 ? L.iters : (multi ? 1 : 2);
        // (s + i * 104729) | 1 and (s + i * 7919) | 0, in the page's int32.
        out.jitter = L.square ? 0u : ((s + static_cast<std::uint32_t>(i) * 104729u) | 1u);
        out.p = L.p;
        out.flip = L.flip;
        out.refineSeed = s + static_cast<std::uint32_t>(i) * 7919u;
        out.birth = L.birth;
        out.survive = L.survive;
        P.levels.push_back(out);
    }
    return P;
}

// Values of pyramid level i over the rect [X0, X0+W) x [Y0, Y0+H), in that
// level's own lattice coordinates.
// Generate terrain for the requested area.
// Time O(cells * passes), space O(cells) (cells include borders at every level).
Grid field(const Pyramid& P, int i, int X0, int Y0, int W, int H) {
    const Level& L = P.levels[static_cast<std::size_t>(i)];
    const int halo = L.iters;
    const int ex = X0 - halo, ey = Y0 - halo, ew = W + 2 * halo, eh = H + 2 * halo;
    Grid g(static_cast<std::size_t>(ew) * eh);
    if (i == 0) {
        for (int y = 0; y < eh; ++y) {
            const int hy = wrapLattice(ey + y, L.scale);
            for (int x = 0; x < ew; ++x)
                g[static_cast<std::size_t>(y) * ew + x] = P.init(wrapLattice(ex + x, L.scale), hy);
        }
    } else {
        // Upsample from the coarser level. With jitter, each cell reads the
        // parent cell under a point nudged by up to half a parent cell, so
        // borders come out ragged and the smoothing below turns them organic.
        const int r = P.levels[static_cast<std::size_t>(i - 1)].scale / L.scale;
        const int j = L.jitter ? r / 2 : 0;
        const int px0 = floorDiv(ex - j, r), py0 = floorDiv(ey - j, r);
        const int pw = floorDiv(ex + ew - 1 + j, r) - px0 + 1;
        const int ph = floorDiv(ey + eh - 1 + j, r) - py0 + 1;
        const Grid p = field(P, i - 1, px0, py0, pw, ph);
        for (int y = 0; y < eh; ++y) {
            const int Y = ey + y, hy = wrapLattice(Y, L.scale);
            for (int x = 0; x < ew; ++x) {
                const int X = ex + x, hx = wrapLattice(X, L.scale);
                int sx = X, sy = Y;
                if (j) {
                    const std::uint32_t hh = hash2(hx, hy, L.jitter);
                    sx += (static_cast<int>((hh & 3u) % 3u) - 1) * j;
                    sy += (static_cast<int>(((hh >> 2) & 3u) % 3u) - 1) * j;
                }
                const std::uint8_t v =
                    p[static_cast<std::size_t>(floorDiv(sy, r) - py0) * pw + (floorDiv(sx, r) - px0)];
                g[static_cast<std::size_t>(y) * ew + x] = P.refine(L, v, hx, hy);
            }
        }
    }
    if (L.iters) g = P.step(L, std::move(g), ew, eh, L.iters);
    if (!halo) return g;
    Grid out(static_cast<std::size_t>(W) * H);
    for (int y = 0; y < H; ++y) {
        std::copy_n(g.begin() + static_cast<std::ptrdiff_t>((y + halo) * ew + halo), W,
                    out.begin() + static_cast<std::ptrdiff_t>(y * W));
    }
    return out;
}

// A whole pyramid sampled over a rect of world cells (the last level has scale 1).
// Sample the generated terrain.
// Time O(cells * passes), space O(cells) (cells include borders at every level).
Grid sample(const Pyramid& P, int wx0, int wy0, int w, int h) {
    return field(P, static_cast<int>(P.levels.size()) - 1, wx0, wy0, w, h);
}

// Distance (in steps over 8 neighbours) from each cell to the nearest cell
// whose value differs from one of its 4 neighbours. Exact for cells at least
// maxD + 1 inside the grid; capped at maxD + 1.
// Measure each cell's distance from a region boundary.
// Time O(cells), space O(cells) (each cell enters the frontier at most once).
Grid edgeDistance(const Grid& F, int w, int h, int maxD) {
    Grid d(static_cast<std::size_t>(w) * h, static_cast<std::uint8_t>(maxD + 1));
    std::vector<int> frontier;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int i = y * w + x;
            const std::uint8_t v = F[i];
            if ((x > 0 && F[i - 1] != v) || (x < w - 1 && F[i + 1] != v) || (y > 0 && F[i - w] != v) ||
                (y < h - 1 && F[i + w] != v)) {
                d[i] = 0;
                frontier.push_back(i);
            }
        }
    }
    for (int k = 1; k <= maxD && !frontier.empty(); ++k) {
        std::vector<int> next;
        for (int i : frontier) {
            const int x = i % w, y = i / w;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nx = x + dx, ny = y + dy;
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                    const int j = ny * w + nx;
                    if (d[j] > k) {
                        d[j] = static_cast<std::uint8_t>(k);
                        next.push_back(j);
                    }
                }
            }
        }
        frontier = std::move(next);
    }
    return d;
}

constexpr std::array<BiomeInfo, kBiomeCount> kBiomes{{
    {"garden", "Plains", "garden", 12, 2, false},
    {"desert", "Desert", "desert", 16, 2, false},
    {"ocean", "Ocean", "ocean", 12, 2, false},
    {"computer", "Computer", "computer", 10, 1, false},
    {"ant_hell", "Ant Hell", "ant_hell", 10, 2, false},
    {"fire_ant_hell", "Fire Ant Hell", "fire_ant_hell", 6, 3, false},
    {"termite", "Termite Mound", "termite_ant_hell", 6, 2, false},
    {"sewers", "Sewers", "sewers", 8, 3, false},
    {"infinite", "Infinite",
     "garden 1 desert 1 ocean 1 computer 1 jungle 1 ant_hell 1 fire_ant_hell 1 "
     "termite_ant_hell 1 sewers 1 hel 1 pyramid 1",
     8, 2, true},
    {"jungle", "Jungle", "jungle", 12, 2, false},
}};

/// How broad, as a radius in cells, a cut through a biome's dirt is: from
/// `min` where it pinches to `max` where it swells. 0 where a tunnel is a
/// tunnel: the nests are burrows, the sewers and the board are built square.
struct PathRadius {
    double min;
    double max;
};
constexpr std::array<PathRadius, kBiomeCount> kPathRadius{{
    {2, 4},     // garden.tmj's paths run six to ten cells wide
    {2.5, 4.5}, // the desert's corridors are broader still
    {1.5, 3},   // the ocean's trenches
    {0, 0},     // computer
    {0, 0},     // ant hell
    {0, 0},     // fire ant hell
    {0, 0},     // termite mound
    {0, 0},     // sewers
    {2, 4},     // the Infinite's prism plains
    {1.5, 2.5}, // the jungle's paths are narrow, between its thickets
}};

constexpr int kSewerGrid = 12;
constexpr int kRing = 8; // how far each chunk looks into its neighbours

// Whether coordinate g is within the 3-cell band of a sewer grid line.
// Check whether the cell belongs to a sewer line.
// Time O(1), space O(1).
inline bool onSewerLine(int g) {
    return std::abs(mod(g + 1, kSewerGrid) - 1) <= 1;
}

// The draw of cell (x, y)'s square of a lattice of sx x sy cells.
// Time O(1), space O(1).
inline double latticeRand(int x, int sx, int y, int sy, std::uint32_t seed) {
    return rand2(wrapLattice(floorDiv(x, sx), sx), wrapLattice(floorDiv(y, sy), sy), seed);
}

struct Terrain {
    Grid wall;
    Grid kind; // empty when the biome has only one kind
};

} // namespace

// Get the biome info.
// Time O(1), space O(1).
const BiomeInfo& biomeInfo(int biome) {
    return kBiomes[static_cast<std::size_t>(std::clamp(biome, 0, static_cast<int>(kBiomeCount) - 1))];
}

// ---------------------------------------------------------------------------
// The world
// ---------------------------------------------------------------------------

struct Generator::Impl {
    std::uint32_t seed = 0;

    // Look up the terrain subdivision.
    // Time O(1), space O(1).
    std::uint32_t sub(std::uint32_t k) const {
        return hash2(static_cast<std::int32_t>(k), 0x51ed, seed);
    }

    // Get the binary.
    // Time O(levels + weights), space O(levels + weights).
    Pyramid binary(std::uint32_t k, const std::vector<LevelSpec>& spec) const {
        return makePyramid(sub(k), false, {}, spec);
    }
    // Get the multi.
    // Time O(levels + weights), space O(levels + weights).
    Pyramid multi(std::uint32_t k, std::vector<double> weights,
                  const std::vector<LevelSpec>& spec) const {
        return makePyramid(sub(k), true, std::move(weights), spec);
    }

    // ---- Biome layout ----
    // Garden, Desert, Ocean, Computer, Ant Hell (any of the three kinds),
    // Sewers, Infinite. The Jungle is not one of them: it grows in small
    // patches inside the plains (jungleLevels).
    static constexpr std::array<std::uint8_t, 7> kMacro{
        {Garden, Desert, Ocean, Computer, AntHell, Sewers, Infinite}};
    Pyramid biomeLevels, antLevels, jungleLevels;
    Pyramid gardenWalls, waterLevels, desertWalls, oasisLevels;
    Pyramid jungleWalls, swampLevels;
    Pyramid oceanContour, oceanBands, oceanBasins;
    Pyramid districtLevels;
    Pyramid antChambers, fireCracks, termiteCells;
    Pyramid sewerDirt;
    Pyramid prismWalls;
    std::uint32_t segSeedH = 0, segSeedV = 0, deckSeed = 0, fireWiden = 0;
    std::uint32_t crossHash = 0, costSeed = 0, circuitWater = 0;
    std::uint32_t warpSeedX = 0, warpSeedY = 0, pathSeed = 0;

    // Initialize the impl.
    // Time O(bytes + levels + weights), space O(levels + weights).
    explicit Impl(const std::string& text) : seed(stringHash(text)) {
        biomeLevels = multi(1, {1, 1, 1, 1, 1, 1, 0.6},
                            {{128, 1},
                             {64, 1, 0, 0.1},
                             {32, 2, 0, 0.08},
                             {16, 1, 0, 0.06},
                             {8, 1, 0, 0.05},
                             {4, 1, 0, 0.04},
                             {2, 1, 0, 0.03},
                             {1, 2, 0, 0.02}});
        antLevels = multi(2, {1, 1, 1},
                          {{64, 1},
                           {32, 1, 0, 0.1},
                           {16, 2, 0, 0.08},
                           {8, 2, 0, 0.06},
                           {4, 2, 0, 0.04},
                           {2, 2, 0, 0.03},
                           {1, 2, 0, 0.02}});

        // Where the plains turn to jungle: small, rare patches -- about one
        // plain in twenty, some 15 cells across (the odd one up to 40), so a
        // little under 1% of the world -- read through the same warp as the
        // layout so a patch's edge meanders with it.
        jungleLevels = binary(102, {{16, 0, 0.16}, {8, 1}, {4, 1}, {2, 1}, {1, 1}});

        // garden.tmj: a little over half wall, in winding banks of dirt and
        // water that break the meadows up into paths and glades -- about as
        // far from a wall as garden.tmj's ground is, rather than wide open
        // plains.
        gardenWalls = binary(10, {{3, 2, 0.51}, {1, 3, 0, 0.04}});
        waterLevels = binary(
            11, {{32, 1, 0.4}, {16, 2, 0, 0.05}, {8, 2, 0, 0.04}, {4, 2, 0, 0.03}, {2, 2}, {1, 2}});
        // desert.tmj: fewer, much larger rooms joined by broad corridors.
        desertWalls = binary(20, {{8, 2, 0.52}, {4, 2, 0, 0.02}, {2, 2}, {1, 3}});
        oasisLevels =
            binary(21, {{32, 1, 0.3}, {16, 2, 0, 0.04}, {8, 2, 0, 0.03}, {4, 2}, {2, 2}, {1, 2}});
        // jungle.tmj: dirt thickets grown a cell at a time, so the paths
        // between them wind and branch rather than open into glades, and
        // the odd bank of them a pool.
        jungleWalls = binary(100, {{1, 3, 0.5}});
        swampLevels = binary(101, {{16, 1, 0.3}, {8, 2, 0, 0.04}, {4, 2, 0, 0.03}, {2, 2}, {1, 2}});
        // ocean.tmj: a reef cut by long winding trenches.
        oceanContour = binary(30, {{8, 2, 0.5}, {4, 2, 0, 0.03}, {2, 2}, {1, 2}});
        oceanBands =
            binary(31, {{32, 1, 0.4}, {16, 2, 0, 0.05}, {8, 2, 0, 0.04}, {4, 2}, {2, 1}, {1, 1}});
        oceanBasins = binary(32, {{16, 1, 0.38}, {8, 2, 0, 0.04}, {4, 2, 0, 0.03}, {2, 2}, {1, 2}});
        // computer.tmj: a circuit board of square districts.
        {
            LevelSpec a{16, 1};
            a.square = true;
            LevelSpec b{8, 1, 0, 0.3};
            b.square = true;
            LevelSpec c{4, 1, 0, 0.15};
            c.square = true;
            LevelSpec d{1, 0};
            d.square = true;
            districtLevels = multi(40, {1.3, 1, 1, 0.6, 1}, {a, b, c, d});
        }
        // ant_hell.tmj's three nests.
        antChambers = binary(50, {{8, 1, 0.57}, {4, 2, 0, 0.03}, {2, 2}, {1, 3}});
        fireCracks = multi(51, {1, 1, 1, 1, 1, 1, 1, 1},
                           {{32, 1},
                            {16, 1, 0, 0.2},
                            {8, 1, 0, 0.15},
                            {4, 1, 0, 0.1},
                            {2, 1, 0, 0.06},
                            {1, 1, 0, 0.04}});
        termiteCells = binary(52, {{2, 2, 0.64}, {1, 3}});
        fireWiden = sub(53);
        // sewers.tmj.
        sewerDirt = binary(81, {{8, 2, 0.42}, {4, 2, 0, 0.04}, {2, 2}, {1, 2}});
        segSeedH = sub(83);
        segSeedV = sub(84);
        deckSeed = sub(85);
        // The Infinite: wide open prism plains, scattered with round stone
        // pillars and the odd long ridge.
        prismWalls = binary(90, {{8, 2, 0.4}, {4, 2, 0, 0.05}, {2, 2, 0, 0.02}, {1, 2}});
        crossHash = sub(60);
        circuitWater = sub(41);
        costSeed = sub(65);
        pathSeed = sub(66);
        warpSeedX = sub(7);
        warpSeedY = sub(8);
    }

    // ---- Terrain: each biome's own automata ----

    // Get the terrain.
    // Time O(T), space O(S) (including bankTerrain() and oceanTerrain()).
    Terrain terrain(int b, int x0, int y0, int w, int h) const {
        switch (b) {
            case Garden:
                return bankTerrain(gardenWalls, waterLevels, x0, y0, w, h);
            case Desert:
                return bankTerrain(desertWalls, oasisLevels, x0, y0, w, h);
            case Ocean:
                return oceanTerrain(x0, y0, w, h);
            case Computer:
                return computerTerrain(x0, y0, w, h);
            case AntHell:
                return {sample(antChambers, x0, y0, w, h), {}};
            case FireAntHell:
                return fireTerrain(x0, y0, w, h);
            case Termite:
                return {sample(termiteCells, x0, y0, w, h), {}};
            case Sewers:
                return sewerTerrain(x0, y0, w, h);
            case Infinite:
                return {sample(prismWalls, x0, y0, w, h), {}};
            case Jungle:
                return bankTerrain(jungleWalls, swampLevels, x0, y0, w, h);
            default:
                return {Grid(static_cast<std::size_t>(w) * h, 0), {}};
        }
    }

    // Bank the terrain.
    // Time O(items + cells * passes), space O(cells).
    Terrain bankTerrain(const Pyramid& walls, const Pyramid& water, int x0, int y0, int w,
                        int h) const {
        Terrain t;
        const Grid wet = sample(water, x0, y0, w, h);
        t.wall = sample(walls, x0, y0, w, h);
        t.kind.resize(wet.size());
        for (std::size_t i = 0; i < wet.size(); ++i)
            t.kind[i] = wet[i] ? KindWater : KindWall;
        return t;
    }

    // Get the ocean terrain.
    // Time O(height * width + cells * passes), space O(cells).
    Terrain oceanTerrain(int x0, int y0, int w, int h) const {
        const int P = 16, W = w + 2 * P, H = h + 2 * P;
        const Grid F = sample(oceanContour, x0 - P, y0 - P, W, H);
        const Grid d = edgeDistance(F, W, H, P - 1);
        const Grid bands = sample(oceanBands, x0, y0, w, h);
        const Grid basin = sample(oceanBasins, x0, y0, w, h);
        Terrain t;
        t.wall.resize(static_cast<std::size_t>(w) * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const int i = y * w + x;
                const int dd = d[static_cast<std::size_t>(y + P) * W + x + P];
                const bool trench = dd <= 2 || (bands[i] && dd <= 14 && dd % 6 <= 1);
                t.wall[i] = trench || basin[i] ? 0 : 1;
            }
        }
        return t;
    }

    // Get the computer terrain.
    // Time O(height * width + cells * passes), space O(cells).
    Terrain computerTerrain(int x0, int y0, int w, int h) const {
        const int P = 10, W = w + 2 * P, H = h + 2 * P;
        const Grid D = sample(districtLevels, x0 - P, y0 - P, W, H);
        const Grid d = edgeDistance(D, W, H, P - 1);
        Terrain t;
        t.wall.resize(static_cast<std::size_t>(w) * h);
        t.kind.assign(static_cast<std::size_t>(w) * h, KindWall);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const int j = (y + P) * W + x + P;
                const int s = D[j], dd = d[j];
                const int gx = x0 + x, gy = y0 + y;
                int v;
                if (D[j + 1] != s || D[j + W] != s)
                    v = 1; // outline trace
                else if (dd < 2)
                    v = 0; // lane inside it
                else if (s == 1)
                    v = mod(gy, 2) == 0 ? 1 : 0; // horizontal bus
                else if (s == 2)
                    v = mod(gx, 2) == 0 ? 1 : 0; // vertical bus
                else if (s == 3)
                    v = mod(gx, 2) + mod(gy, 2) == 0 ? 1 : 0; // pads
                else if (s == 4)
                    v = dd <= 6 && dd % 2 == 0 ? 1 : 0; // nested outlines
                else
                    v = 0;
                t.wall[static_cast<std::size_t>(y) * w + x] = static_cast<std::uint8_t>(v);
                // A bus or a nest, in water where its block says so
                // (computer.tmj's water_computer traces).
                if (v && (s == 1 || s == 2 || s == 4) && D[j + 1] == s && D[j + W] == s &&
                    latticeRand(gx, s == 1 ? 256 : 64, gy, s == 2 ? 256 : 64, circuitWater) < 0.35) {
                    t.kind[static_cast<std::size_t>(y) * w + x] = KindWater;
                }
            }
        }
        return t;
    }

    // Fire the terrain.
    // Time O(n^2), space O(cells).
    Terrain fireTerrain(int x0, int y0, int w, int h) const {
        const int P = 2, W = w + 2 * P, H = h + 2 * P;
        const Grid S = sample(fireCracks, x0 - P, y0 - P, W, H);
        // A crack where two regions meet, on both sides of the line, unless
        // both regions are among the quiet states.
        Grid crack(static_cast<std::size_t>(W) * H, 0);
        for (int y = 1; y < H - 1; ++y) {
            for (int x = 1; x < W - 1; ++x) {
                const int j = y * W + x, s = S[j];
                // Check whether the neighboring terrain types differ.
                // Callback time O(1), space O(1).
                const auto to = [&](int t) { return t != s && (s < 5 || t < 5); };
                crack[j] = to(S[j - 1]) || to(S[j + 1]) || to(S[j - W]) || to(S[j + W]) ? 1 : 0;
            }
        }
        // Widen along about half of their length, in 4-cell blocks.
        Terrain t;
        t.wall.resize(static_cast<std::size_t>(w) * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const int j = (y + P) * W + x + P;
                const bool near = crack[j - 1] || crack[j + 1] || crack[j - W] || crack[j + W];
                const bool open = crack[j] || (near && latticeRand(x0 + x, 4, y0 + y, 4, fireWiden) < 0.5);
                t.wall[static_cast<std::size_t>(y) * w + x] = open ? 0 : 1;
            }
        }
        return t;
    }

    // Segments m0 .. m0+n-1 of sewer grid line `line`: 1 where a walkway runs.
    // Get the segments.
    // Time O(items + bytes), space O(bytes).
    Grid segments(int line, int m0, int n, std::uint32_t segSeed) const {
        const int halo = 2, len = n + 2 * halo;
        Grid a(static_cast<std::size_t>(len));
        const int hashLine = wrapLattice(line, kSewerGrid);
        for (int i = 0; i < len; ++i)
            a[i] = rand2(hashLine, wrapLattice(m0 - halo + i, kSewerGrid), segSeed) < 0.42 ? 1 : 0;
        for (int it = 0; it < halo; ++it) {
            Grid b = a;
            for (int i = 1; i < len - 1; ++i)
                b[i] = a[i - 1] + a[i] + a[i + 1] >= 2 ? 1 : 0;
            a = std::move(b);
        }
        return Grid(a.begin() + halo, a.begin() + halo + n);
    }

    // sewers.tmj: sewage everywhere, crossed by straight grate walkways three
    // cells wide on the lines of a 12-cell grid, with clumps of dirt in the
    // sewage and the odd big grate platform.
    // Get the sewer terrain.
    // Time O(height * width + T), space O(S).
    Terrain sewerTerrain(int x0, int y0, int w, int h) const {
        const int S = kSewerGrid;
        const int m0x = floorDiv(x0 - 1, S), nx = floorDiv(x0 + w, S) - m0x + 1;
        const int m0y = floorDiv(y0 - 1, S), ny = floorDiv(y0 + h, S) - m0y + 1;
        std::map<int, Grid> rows, cols;
        // Process one row.
        // Callback time O(log rows + items + bytes), space O(bytes).
        const auto row = [&](int k) -> const Grid& {
            auto it = rows.find(k);
            if (it == rows.end()) it = rows.emplace(k, segments(k, m0x, nx, segSeedH)).first;
            return it->second;
        };
        // Get the column.
        // Callback time O(log columns + items + bytes), space O(bytes).
        const auto col = [&](int k) -> const Grid& {
            auto it = cols.find(k);
            if (it == cols.end()) it = cols.emplace(k, segments(k, m0y, ny, segSeedV)).first;
            return it->second;
        };
        const Grid dirt = sample(sewerDirt, x0, y0, w, h);
        Terrain t;
        t.wall.resize(static_cast<std::size_t>(w) * h);
        t.kind.resize(static_cast<std::size_t>(w) * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const int wx = x0 + x, wy = y0 + y, j = y * w + x;
                const int ky = jsRound(static_cast<double>(wy) / S);
                const int kx = jsRound(static_cast<double>(wx) / S);
                bool walkway = false;
                if (std::abs(wy - ky * S) <= 1) {
                    const Grid& r = row(ky);
                    walkway = r[static_cast<std::size_t>(floorDiv(wx - 1, S) - m0x)] == 1 ||
                              r[static_cast<std::size_t>(floorDiv(wx + 1, S) - m0x)] == 1;
                }
                if (!walkway && std::abs(wx - kx * S) <= 1) {
                    const Grid& c = col(kx);
                    walkway = c[static_cast<std::size_t>(floorDiv(wy - 1, S) - m0y)] == 1 ||
                              c[static_cast<std::size_t>(floorDiv(wy + 1, S) - m0y)] == 1;
                }
                const bool deck = latticeRand(wx, 2 * S, wy, 2 * S, deckSeed) < 0.05;
                t.wall[j] = walkway || deck ? 0 : 1;
                t.kind[j] = dirt[j] ? KindWall : KindWater;
            }
        }
        return t;
    }

    struct Raw {
        Grid biome, wall, kind;
    };

    // ---- Meandering borders ----
    // The majority automaton settles the biome layout's borders into straight
    // lines and clean diagonals. So every cell reads the layout at a point
    // pushed aside by a smooth field -- a broad swell and a finer ripple, up
    // to kWarp cells in all -- and the borders wander.
    static constexpr int kWarp = 32;
    static constexpr int kClean = 2;
    // Get the warp.
    // Time O(1), space O(1).
    static double warp(int x, int y, std::uint32_t s) {
        return 24 * smoothNoise(x, y, 96, s) + 8 * smoothNoise(x, y, 32, s ^ 0x5bd1e995u);
    }

    // Warp the borders, then smooth the isolated cells left by rounding.
    // Lay out the biome.
    // Time O(n^2), space O(cells).
    Grid biomeLayout(int x0, int y0, int w, int h) const {
        const int ew = w + 2 * kClean, eh = h + 2 * kClean;
        const int P = kWarp + kClean, pw = w + 2 * P, ph = h + 2 * P;
        const Grid macro = sample(biomeLevels, x0 - P, y0 - P, pw, ph);
        const std::size_t en = static_cast<std::size_t>(ew) * eh;
        std::vector<std::int32_t> from(en);
        Grid warped(en);
        bool anyAnt = false, anyGarden = false;
        for (int y = 0; y < eh; ++y) {
            for (int x = 0; x < ew; ++x) {
                const int gx = wrapLattice(x0 - kClean + x, 1), gy = wrapLattice(y0 - kClean + y, 1);
                const int k = (y + kWarp + jsRound(warp(gx, gy, warpSeedY))) * pw +
                              (x + kWarp + jsRound(warp(gx, gy, warpSeedX)));
                const std::size_t e = static_cast<std::size_t>(y) * ew + x;
                from[e] = k;
                warped[e] = macro[static_cast<std::size_t>(k)];
                if (kMacro[warped[e]] == AntHell) anyAnt = true;
                if (kMacro[warped[e]] == Garden) anyGarden = true;
            }
        }
        warped = stepMajority(std::move(warped), ew, eh, static_cast<int>(kMacro.size()), kClean);
        Grid jungle;
        if (anyGarden) {
            const Grid patches = sample(jungleLevels, x0 - P, y0 - P, pw, ph);
            jungle.resize(en);
            for (std::size_t i = 0; i < en; ++i)
                jungle[i] = patches[static_cast<std::size_t>(from[i])];
            jungle = stepMajority(std::move(jungle), ew, eh, 2, kClean);
        }
        Grid ant;
        if (anyAnt) {
            const Grid nests = sample(antLevels, x0 - P, y0 - P, pw, ph);
            ant.resize(en);
            for (std::size_t i = 0; i < en; ++i)
                ant[i] = nests[static_cast<std::size_t>(from[i])];
            ant = stepMajority(std::move(ant), ew, eh, 3, kClean);
        }
        Grid biomes(static_cast<std::size_t>(w) * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const std::size_t k = static_cast<std::size_t>(y + kClean) * ew + x + kClean;
                std::uint8_t b = kMacro[warped[k]];
                if (b == AntHell)
                    b = static_cast<std::uint8_t>(AntHell + ant[k]);
                else if (b == Garden && jungle[k])
                    b = Jungle;
                biomes[static_cast<std::size_t>(y) * w + x] = b;
            }
        }
        return biomes;
    }

    // Generate terrain only for biomes that occur in this rectangle.
    // Get the raw.
    // Time O(items + height + T), space O(S) (including biomeLayout() and terrain()).
    Raw raw(int x0, int y0, int w, int h) const {
        Raw r;
        r.biome = biomeLayout(x0, y0, w, h);
        const auto n = r.biome.size();
        std::array<bool, kBiomeCount> present{};
        for (auto b : r.biome)
            present[b] = true;
        r.wall.assign(n, 0);
        r.kind.assign(n, 0);
        for (int b = 0; b < kBiomeCount; ++b) {
            if (!present[static_cast<std::size_t>(b)]) continue;
            const Terrain t = terrain(b, x0, y0, w, h);
            for (std::size_t i = 0; i < n; ++i) {
                if (r.biome[i] != b) continue;
                r.wall[i] = t.wall[i];
                if (!t.kind.empty()) r.kind[i] = t.kind[i];
            }
        }
        return r;
    }

    // ---- Crossings: where neighbouring chunks are sure to meet ----

    // Get the crossing.
    // Time O(iterations), space O(1).
    template <typename At>
    int crossing(const At& at, int cx, int cy, bool vertical) const {
        // The two chunks a border is between name it alike, over the join too.
        cx = wrapLattice(cx, kChunk);
        cy = wrapLattice(cy, kChunk);
        for (int k = 0; k < kChunk; ++k)
            if (!at(-1, k) && !at(0, k)) return -1;
        const bool required = vertical ? mod(cy, 3) == 0 : true;
        if (!required) return -1;
        // Cut where the wall across the border is thinnest.
        int best = -1;
        double bestScore = std::numeric_limits<double>::infinity();
        const std::uint32_t h =
            crossHash ^ static_cast<std::uint32_t>(vertical ? cy : static_cast<std::int32_t>(cx * 31));
        for (int k = 2; k < kChunk - 2; ++k) {
            int near = 0, far = 0;
            while (near < kRing && at(-1 - near, k))
                ++near;
            while (far < kRing && at(far, k))
                ++far;
            const double score = near + far + rand2(k, vertical ? cx : cy, h) * 0.5;
            if (score < bestScore) {
                bestScore = score;
                best = k;
            }
        }
        return best;
    }

    // ---- Joining every region of a chunk ----

    struct Scratch {
        std::vector<std::int32_t> comp = std::vector<std::int32_t>(N);
        std::vector<std::int32_t> stack = std::vector<std::int32_t>(N);
        std::vector<double> dist = std::vector<double>(N);
        std::vector<std::int32_t> parent = std::vector<std::int32_t>(N);
        std::vector<std::int32_t> heapI = std::vector<std::int32_t>(N * 8);
        std::vector<double> heapD = std::vector<double>(N * 8);
    };

    struct Components {
        int count = 0;
        std::vector<int> sizes;
        std::vector<bool> touchesBorder;
    };

    // Get the label components.
    // Time O(iterations + items), space O(1) (amortized).
    static Components labelComponents(const Grid& cells, Scratch& s) {
        std::fill(s.comp.begin(), s.comp.end(), -1);
        Components out;
        for (int i = 0; i < N; ++i) {
            if (cells[i] == Wall || s.comp[i] != -1) continue;
            const int id = static_cast<int>(out.sizes.size());
            int sp = 0, size = 0;
            bool border = false;
            s.stack[sp++] = i;
            s.comp[i] = id;
            while (sp) {
                const int j = s.stack[--sp];
                ++size;
                const int x = j % kChunk, y = j / kChunk;
                if (x == 0 || y == 0 || x == kChunk - 1 || y == kChunk - 1) border = true;
                if (x > 0 && cells[j - 1] != Wall && s.comp[j - 1] == -1) {
                    s.comp[j - 1] = id;
                    s.stack[sp++] = j - 1;
                }
                if (x < kChunk - 1 && cells[j + 1] != Wall && s.comp[j + 1] == -1) {
                    s.comp[j + 1] = id;
                    s.stack[sp++] = j + 1;
                }
                if (y > 0 && cells[j - kChunk] != Wall && s.comp[j - kChunk] == -1) {
                    s.comp[j - kChunk] = id;
                    s.stack[sp++] = j - kChunk;
                }
                if (y < kChunk - 1 && cells[j + kChunk] != Wall && s.comp[j + kChunk] == -1) {
                    s.comp[j + kChunk] = id;
                    s.stack[sp++] = j + kChunk;
                }
            }
            out.sizes.push_back(size);
            out.touchesBorder.push_back(border);
        }
        out.count = static_cast<int>(out.sizes.size());
        return out;
    }

    // Build the carve.
    // Time O(1), space O(1).
    static void carve(Grid& cells, int i) {
        if (cells[i] == Wall) cells[i] = Tunnel;
    }

    // Cuts a tunnel along a path as a smooth band rather than a staircase of
    // square turns: the cells' centres are averaged over kSmooth steps each
    // way (fewer near the ends, so the ends stay on the cells they join), and
    // every wall cell within the biome's half tunnel width of that curve --
    // never less than a cell -- is opened. The curve moves at most a cell a
    // step and is stamped every quarter step, and a disc of radius 1 holds a
    // 4-connected set of cell centres, so the band is unbroken end to end.
    //
    // Through the dirt of an open biome (kPathRadius) a two-cell trench reads
    // as dug, not grown, so there the band is a path as broad as the ground's
    // own, swelling and narrowing along its length with a smooth noise of the
    // world position (so a cut meets its neighbour's at a crossing at the same
    // width). Water is cut at the tunnel width still: it is planked over, and
    // a bridge is narrow.
    static constexpr int kSmooth = 3;
    // Round the cut.
    // Time O(n^3), space O(1).
    void roundCut(Grid& cells, const Grid& biome, const Grid& kind, const std::vector<int>& path,
                  int cx, int cy) const {
        const int n = static_cast<int>(path.size());
        std::vector<double> qx(static_cast<std::size_t>(n)), qy(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            const int w = std::min({kSmooth, i, n - 1 - i});
            double sx = 0, sy = 0;
            for (int k = i - w; k <= i + w; ++k) {
                sx += path[static_cast<std::size_t>(k)] % kChunk;
                sy += path[static_cast<std::size_t>(k)] / kChunk;
            }
            qx[static_cast<std::size_t>(i)] = sx / (2 * w + 1);
            qy[static_cast<std::size_t>(i)] = sy / (2 * w + 1);
        }
        // Stamp the biome at the rounded coordinates.
        // Callback time O(rows * columns), space O(1).
        const auto stamp = [&](double x, double y) {
            const int b = biome[jsRound(y) * kChunk + jsRound(x)];
            const double r = std::max(1.0, kBiomes[b].tunnel / 2.0);
            const PathRadius& pr = kPathRadius[b];
            double rp = 0;
            if (pr.max > 0) {
                const double v =
                    0.5 + 0.5 * smoothNoise(cx * kChunk + x, cy * kChunk + y, 7, pathSeed);
                rp = pr.min + (pr.max - pr.min) * v;
            }
            const double reach = std::max(r, rp);
            const int x0 = std::max(0, static_cast<int>(std::ceil(x - reach)));
            const int x1 = std::min(kChunk - 1, static_cast<int>(std::floor(x + reach)));
            const int y0 = std::max(0, static_cast<int>(std::ceil(y - reach)));
            const int y1 = std::min(kChunk - 1, static_cast<int>(std::floor(y + reach)));
            for (int py = y0; py <= y1; ++py) {
                for (int px = x0; px <= x1; ++px) {
                    const int i = py * kChunk + px;
                    const double d2 = (px - x) * (px - x) + (py - y) * (py - y);
                    if (d2 <= r * r ||
                        (d2 <= rp * rp && kind[i] != KindWater && kPathRadius[biome[i]].max > 0)) {
                        carve(cells, i);
                    }
                }
            }
        };
        for (int i = 0; i + 1 < n; ++i) {
            const double ax = qx[static_cast<std::size_t>(i)], ay = qy[static_cast<std::size_t>(i)];
            const double bx = qx[static_cast<std::size_t>(i) + 1],
                         by = qy[static_cast<std::size_t>(i) + 1];
            for (int st = 0; st < 4; ++st) {
                const double t = st * 0.25;
                stamp(ax + (bx - ax) * t, ay + (by - ay) * t);
            }
        }
        if (n > 0) stamp(qx[static_cast<std::size_t>(n) - 1], qy[static_cast<std::size_t>(n) - 1]);
    }

    // Join every open region of the chunk into one. cost[i]: what cutting
    // through wall cell i costs.
    // Connect the chunk.
    // Time O(n^3 + T), space O(items) (amortized).
    void connectChunk(Grid& cells, const Grid& biome, Grid& kind, const std::vector<double>& cost,
                      int cx, int cy, Scratch& s) const {
        for (int pass = 0; pass < 4; ++pass) {
            const Components c = labelComponents(cells, s);
            if (c.count <= 1) return;

            // The largest region that reaches the border is the root.
            int root = -1;
            for (int k = 0; k < c.count; ++k) {
                if (c.touchesBorder[k] && (root < 0 || c.sizes[k] > c.sizes[root])) root = k;
            }
            if (root < 0) root = 0;

            // Pockets sealed inside the chunk and too small to matter are filled
            // (in Computer they become chips). Pockets on the border may run on
            // into the next chunk, so those are always joined instead.
            if (pass == 0) {
                std::vector<std::int8_t> fill(static_cast<std::size_t>(c.count), -1);
                bool others = false;
                for (int i = 0; i < N; ++i) {
                    const int k = s.comp[i];
                    if (k < 0 || k == root) continue;
                    if (fill[k] < 0) {
                        fill[k] =
                            !c.touchesBorder[k] && c.sizes[k] < kBiomes[biome[i]].minPocket ? 1 : 0;
                    }
                    if (fill[k]) {
                        cells[i] = Wall;
                        kind[i] = biome[i] == Computer ? KindChip : kind[i];
                        s.comp[i] = -1;
                    } else {
                        others = true;
                    }
                }
                if (!others) return;
            }

            // Dijkstra out of the root region: open ground is free, wall costs
            // cost[i].
            std::fill(s.dist.begin(), s.dist.end(), std::numeric_limits<double>::infinity());
            std::fill(s.parent.begin(), s.parent.end(), -1);
            int size = 0;
            std::int32_t* heapI = s.heapI.data();
            double* heapD = s.heapD.data();
            // Append the entry.
            // Callback time O(iterations), space O(1).
            const auto push = [&](int i, double d) {
                int k = size++;
                while (k > 0) {
                    const int p = (k - 1) >> 1;
                    if (heapD[p] <= d) break;
                    heapD[k] = heapD[p];
                    heapI[k] = heapI[p];
                    k = p;
                }
                heapD[k] = d;
                heapI[k] = i;
            };
            // Get the pop.
            // Callback time O(items), space O(1).
            const auto pop = [&]() {
                const int top = heapI[0];
                const double lastD = heapD[--size];
                const int lastI = heapI[size];
                int k = 0;
                for (;;) {
                    int ch = 2 * k + 1;
                    if (ch >= size) break;
                    if (ch + 1 < size && heapD[ch + 1] < heapD[ch]) ++ch;
                    if (heapD[ch] >= lastD) break;
                    heapD[k] = heapD[ch];
                    heapI[k] = heapI[ch];
                    k = ch;
                }
                heapD[k] = lastD;
                heapI[k] = lastI;
                return top;
            };
            for (int i = 0; i < N; ++i) {
                if (s.comp[i] == root) {
                    s.dist[i] = 0;
                    push(i, 0);
                }
            }
            while (size) {
                const double dj = heapD[0];
                const int j = pop();
                if (dj > s.dist[j]) continue;
                const int x = j % kChunk, y = j / kChunk;
                for (int k = 0; k < 4; ++k) {
                    int n;
                    if (k == 0) {
                        if (x == 0) continue;
                        n = j - 1;
                    } else if (k == 1) {
                        if (x == kChunk - 1) continue;
                        n = j + 1;
                    } else if (k == 2) {
                        if (y == 0) continue;
                        n = j - kChunk;
                    } else {
                        if (y == kChunk - 1) continue;
                        n = j + kChunk;
                    }
                    const double nd = dj + (cells[n] == Wall ? cost[n] : 0);
                    if (nd < s.dist[n]) {
                        s.dist[n] = nd;
                        s.parent[n] = j;
                        push(n, nd);
                    }
                }
            }

            std::vector<int> best(static_cast<std::size_t>(c.count), -1);
            for (int i = 0; i < N; ++i) {
                const int k = s.comp[i];
                if (k < 0 || k == root) continue;
                if (best[k] < 0 || s.dist[i] < s.dist[best[k]]) best[k] = i;
            }
            std::vector<int> path;
            for (int k = 0; k < c.count; ++k) {
                // The cheapest path back to the root, from its far end.
                path.clear();
                for (int j = best[k]; j >= 0; j = s.parent[j])
                    path.push_back(j);
                // Through the sewers or the board it is cut square, as they
                // are built; anywhere else, as a winding band.
                bool square = false;
                for (const int j : path)
                    if (cells[j] == Wall && (biome[j] == Sewers || biome[j] == Computer)) square = true;
                if (!square) {
                    roundCut(cells, biome, kind, path, cx, cy);
                    continue;
                }
                int j = best[k];
                while (j >= 0) {
                    const int p = s.parent[j];
                    if (cells[j] == Wall) {
                        carve(cells, j);
                        const int width = kBiomes[biome[j]].tunnel;
                        const int x = j % kChunk, y = j / kChunk;
                        const bool horizontal = std::abs(p - j) == 1;
                        if (p >= 0 && biome[j] == Sewers &&
                            onSewerLine(horizontal ? cy * kChunk + y : cx * kChunk + x)) {
                            // Along a sewer grid line: open the line's whole
                            // cross-section, so the cut is a straight walkway.
                            const int g = horizontal ? cy * kChunk + y : cx * kChunk + x;
                            const int line = jsRound(static_cast<double>(g) / kSewerGrid) * kSewerGrid;
                            for (int a = line - 1; a <= line + 1; ++a) {
                                const int l = a - (horizontal ? cy : cx) * kChunk;
                                if (l < 0 || l >= kChunk) continue;
                                carve(cells, horizontal ? l * kChunk + x : y * kChunk + l);
                            }
                        } else if (p >= 0 && width > 1) {
                            // Widen to the biome's tunnel width, across the
                            // direction of travel.
                            for (int w = 1; w < width; ++w) {
                                if (horizontal) {
                                    if (y + w < kChunk) carve(cells, j + w * kChunk);
                                } else if (x + w < kChunk)
                                    carve(cells, j + w);
                            }
                        }
                    }
                    j = p;
                }
            }
        }
    }

    // ---- Chunks ----

    // Generate the chunk.
    // Time O(T), space O(S) (including crossing() and connectChunk()).
    Chunk generateChunk(int cx, int cy) const {
        // The raw automata over the chunk plus a ring around it, so the
        // crossings can see into the neighbours.
        const int E = kChunk + 2 * kRing;
        const Raw r = raw(cx * kChunk - kRing, cy * kChunk - kRing, E, E);
        // Check for a wall at this position.
        // Callback time O(1), space O(1).
        const auto wallAt = [&](int x, int y) {
            return r.wall[static_cast<std::size_t>(y + kRing) * E + x + kRing];
        };

        Chunk c;
        c.cx = cx;
        c.cy = cy;
        c.cells.resize(N);
        c.biome.resize(N);
        c.kind.resize(N);
        std::vector<double> cost(N);
        for (int y = 0; y < kChunk; ++y) {
            for (int x = 0; x < kChunk; ++x) {
                const int i = y * kChunk + x;
                const std::size_t j = static_cast<std::size_t>(y + kRing) * E + x + kRing;
                c.cells[i] = r.wall[j] ? Wall : Floor;
                c.biome[i] = r.biome[j];
                c.kind[i] = r.kind[j];
                // Rolling costs make tunnels wind along their valleys rather
                // than run straight and turn square. Sewers never bend: off the
                // walkway grid a tunnel is all but forbidden. Hugging the chunk
                // edge costs extra so tunnels do not trace it.
                const int gx = cx * kChunk + x, gy = cy * kChunk + y;
                const int edge = std::min({x, y, kChunk - 1 - x, kChunk - 1 - y});
                double shape;
                if (c.biome[i] == Sewers) {
                    shape = onSewerLine(gx) || onSewerLine(gy) ? 0 : 60;
                } else {
                    const double v = 0.5 + 0.5 * smoothNoise(gx, gy, 4, costSeed);
                    shape = 12 * v * v;
                }
                cost[i] = 1 + shape + (edge < 3 ? 3 - edge : 0);
            }
        }

        // Cut the crossings this chunk is responsible for (its side of them).
        // Check for a wall across the right edge.
        // Callback time O(1), space O(1).
        const int east = crossing([&](int d, int k) { return wallAt(kChunk + d, k); }, cx, cy, true);
        // Check for a wall across the left edge.
        // Callback time O(1), space O(1).
        const int west = crossing([&](int d, int k) { return wallAt(-1 - d, k); }, cx - 1, cy, true);
        // Check for a wall across the bottom edge.
        // Callback time O(1), space O(1).
        const int south = crossing([&](int d, int k) { return wallAt(k, kChunk + d); }, cx, cy, false);
        // Check for a wall across the top edge.
        // Callback time O(1), space O(1).
        const int north = crossing([&](int d, int k) { return wallAt(k, -1 - d); }, cx, cy - 1, false);
        // Cut a passage through the wall.
        // Callback time O(1), space O(1).
        const auto cut = [&](int k, int index) {
            if (k >= 0 && c.cells[index] == Wall) c.cells[index] = Tunnel;
        };
        if (east >= 0) cut(east, east * kChunk + kChunk - 1);
        if (west >= 0) cut(west, west * kChunk);
        if (south >= 0) cut(south, (kChunk - 1) * kChunk + south);
        if (north >= 0) cut(north, north);

        Scratch scratch;
        connectChunk(c.cells, c.biome, c.kind, cost, cx, cy, scratch);
        return c;
    }
};

// Initialize the generator.
// Time O(1), space O(1).
Generator::Generator(const std::string& seed) : impl_(std::make_unique<Impl>(seed)) {
}
// Release resources held by the generator.
// Time O(1), space O(1).
Generator::~Generator() = default;

// Look up the terrain subdivision.
// Time O(1), space O(1).
std::uint32_t Generator::sub(std::uint32_t k) const {
    return impl_->sub(k);
}

// Get the chunk.
// Time O(T), space O(S) (including generateChunk()).
Chunk Generator::chunk(int cx, int cy) const {
    Chunk c = impl_->generateChunk(wrapLattice(cx, kChunk), wrapLattice(cy, kChunk));
    c.cx = cx;
    c.cy = cy;
    return c;
}

// Get the chunk biomes.
// Time O(n^2), space O(bytes + cells).
std::vector<std::uint8_t> Generator::chunkBiomes(int cx, int cy) const {
    // Use the same halo as generateChunk so a border tile sees the same neighbours.
    constexpr int side = kChunk + 2 * kRing;
    cx = wrapLattice(cx, kChunk);
    cy = wrapLattice(cy, kChunk);
    const auto layout = impl_->biomeLayout(cx * kChunk - kRing, cy * kChunk - kRing, side, side);
    Grid result(N);
    for (int y = 0; y < kChunk; ++y) {
        const auto start = layout.begin() + (y + kRing) * side + kRing;
        std::copy_n(start, kChunk, result.begin() + y * kChunk);
    }
    return result;
}

// Get the region.
// Time O(n^2 + T), space O(cells + items + S) (including chunk()).
Region Generator::region(int x0, int y0, int w, int h) const {
    Region out;
    out.x0 = x0;
    out.y0 = y0;
    out.w = w;
    out.h = h;
    const std::size_t n = static_cast<std::size_t>(w) * h;
    out.cells.resize(n);
    out.biome.resize(n);
    out.kind.resize(n);
    const int cx0 = floorDiv(x0, kChunk), cx1 = floorDiv(x0 + w - 1, kChunk);
    const int cy0 = floorDiv(y0, kChunk), cy1 = floorDiv(y0 + h - 1, kChunk);
    for (int cy = cy0; cy <= cy1; ++cy) {
        for (int cx = cx0; cx <= cx1; ++cx) {
            const Chunk c = chunk(cx, cy);
            for (int ly = 0; ly < kChunk; ++ly) {
                const int y = cy * kChunk + ly - y0;
                if (y < 0 || y >= h) continue;
                for (int lx = 0; lx < kChunk; ++lx) {
                    const int x = cx * kChunk + lx - x0;
                    if (x < 0 || x >= w) continue;
                    const std::size_t i = static_cast<std::size_t>(ly) * kChunk + lx;
                    const std::size_t o = static_cast<std::size_t>(y) * w + x;
                    out.cells[o] = c.cells[i];
                    out.biome[o] = c.biome[i];
                    out.kind[o] = c.kind[i];
                }
            }
        }
    }
    return out;
}

} // namespace flix::worldgen
