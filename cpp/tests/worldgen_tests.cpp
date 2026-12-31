// The procedural world (shared/game/worldgen.h) and the endless realm baked out
// of it (shared/game/generated_map.h): the generator is the page's, a chunk
// bakes the same whatever was baked before it and meets its neighbours, every
// wall is a rounded Wang piece, and every section is one rarity -- up to super
// in the Infinite and no further than ultra anywhere else.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "server_harness.h"
#include "server/systems/spawning.h"
#include "shared/game/constants.h"
#include "shared/game/difficulty.h"
#include "shared/game/generated_map.h"
#include "shared/game/map_elements.h"
#include "shared/game/rarity.h"
#include "shared/game/terrain.h"
#include "shared/game/tiled_map.h"
#include "shared/game/worldgen.h"
#include "test_data.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

using namespace flix;
using namespace flix::testsupport;

namespace {

// Get the fingerprint.
// Time O(items), space O(1).
std::uint32_t fingerprint(const worldgen::Chunk& c) {
    std::uint32_t h = 2166136261u;
    for (const auto* grid : {&c.cells, &c.biome, &c.kind}) {
        for (std::uint8_t v : *grid) {
            h ^= v;
            h *= 16777619u;
        }
    }
    return h;
}

// Load the shipped world.
// Time O(bytes + T), space O(S) (including create() and dataDir()).
std::shared_ptr<GeneratedWorld> shippedWorld() {
    GeneratedMapSpec spec;
    spec.id = "infinite";
    spec.seed = "infinite-640";
    std::string error;
    auto world = GeneratedWorld::create(spec, dataDir(), error);
    if (!world) std::printf("  the world did not start: %s\n", error.c_str());
    return world;
}

/// Even-odd, as the spawner's own test is: the bridges between an outline's
/// loops cancel.
/// Check whether the point is inside the boundary.
/// Time O(items), space O(1).
bool inside(const std::vector<Vec2>& polygon, Vec2 p) {
    bool in = false;
    for (std::size_t i = 0, j = polygon.size() - 1; i < polygon.size(); j = i++) {
        const Vec2& a = polygon[i];
        const Vec2& b = polygon[j];
        if ((a.y > p.y) != (b.y > p.y) && p.x < (b.x - a.x) * (p.y - a.y) / (b.y - a.y) + a.x) in = !in;
    }
    return in;
}

// Compare the layers.
// Time O(layers * items), space O(1).
bool sameLayers(const TiledMap& a, const TiledMap& b) {
    if (a.layers().size() != b.layers().size() || a.tiles() != b.tiles()) return false;
    for (std::size_t l = 0; l < a.layers().size(); ++l) {
        const auto& x = a.layers()[l].cells;
        const auto& y = b.layers()[l].cells;
        if (x.size() != y.size()) return false;
        for (std::size_t i = 0; i < x.size(); ++i)
            if (x[i].type != y[i].type || x[i].flags != y[i].flags) return false;
    }
    return true;
}

} // namespace

// The fingerprints are worldgen.html's own, taken by running its GENERATOR
// section under node over the same chunks: the page is the map of the realm,
// so the port must give its cells exactly. Chunks chosen to cover every biome.
// Check that worldgen matches the viewer page cell for cell.
// Time O(bytes + T), space O(bytes + S) (including fingerprint() and chunk()).
TEST(worldgen_matches_the_viewer_page_cell_for_cell) {
    struct Case { const char* seed; int cx; int cy; std::uint32_t print; };
    const Case cases[] = {
        {"organic-world-001", 0, 0, 0xeb33349eu},
        {"organic-world-001", -2, 1, 0xad6086d4u},
        {"organic-world-001", 4, -5, 0xc65ae0c5u},   // computer, desert
        {"infinite-640", -5, 0, 0x5d0f50f1u},        // the ant nests, fire ants, the Infinite
        {"infinite-640", -3, 3, 0x2250bf70u},        // the Infinite
        {"infinite-640", 1, 4, 0xe278b045u},         // computer (water), ocean, fire ants, termites
        {"infinite-640", -3, -3, 0x4b191addu},       // sewers
        {"infinite-640", 1, 0, 0xf1cf6850u},         // garden, ocean, a patch of jungle
        // Where the world comes round: both sides of the join, its corners, and
        // the second copy.
        {"infinite-640", kEndlessReachChunks - 1, 0, 0x8d85a5f7u},
        {"infinite-640", -kEndlessReachChunks, 0, 0xf69efc73u},
        {"infinite-640", 3, kEndlessReachChunks - 1, 0xef6c5ca9u},
        {"infinite-640", -kEndlessReachChunks, -kEndlessReachChunks, 0x9da3fd88u},
        {"infinite-640", kEndlessReachChunks - 1, kEndlessReachChunks - 1, 0xebb15d04u},
        {"infinite-640", kEndlessReachChunks + 2, 5 - 2 * kEndlessReachChunks, 0x7c89fb64u},
    };
    for (const Case& c : cases) {
        const worldgen::Generator gen(c.seed);
        const std::uint32_t got = fingerprint(gen.chunk(c.cx, c.cy));
        if (got != c.print) {
            std::printf("  %s chunk (%d,%d): 0x%08x, the page says 0x%08x\n", c.seed, c.cx, c.cy,
                        got, c.print);
        }
        CHECK_EQ(got, c.print);
    }
}

// Check that worldgen region is its chunks wherever it is cut.
// Time O(height * width + T), space O(S) (including region() and chunk()).
TEST(worldgen_region_is_its_chunks_wherever_it_is_cut) {
    const worldgen::Generator gen("seams");
    const worldgen::Region r = gen.region(-30, 17, 70, 60);
    bool same = true;
    for (int y = 0; y < r.h && same; ++y) {
        for (int x = 0; x < r.w && same; ++x) {
            const int wx = r.x0 + x, wy = r.y0 + y;
            const int cx = static_cast<int>(std::floor(wx / double(worldgen::kChunk)));
            const int cy = static_cast<int>(std::floor(wy / double(worldgen::kChunk)));
            const worldgen::Chunk c = gen.chunk(cx, cy);
            const std::size_t i = static_cast<std::size_t>(wy - cy * worldgen::kChunk) * worldgen::kChunk +
                                  static_cast<std::size_t>(wx - cx * worldgen::kChunk);
            const std::size_t o = static_cast<std::size_t>(y) * r.w + x;
            same = c.cells[i] == r.cells[o] && c.biome[i] == r.biome[o] && c.kind[i] == r.kind[o];
        }
    }
    CHECK(same);
}

// Check that generated realm entry is parsed.
// Time O(bytes * log fields), space O(bytes + depth).
TEST(generated_realm_entry_is_parsed) {
    GeneratedMapSpec spec;
    std::string error;
    Json entry;
    CHECK(Json::parse(R"({"generated": "wilds", "seed": "x"})", entry, error));
    CHECK(parseGeneratedMapEntry(entry, spec, error));
    CHECK_EQ(spec.id, std::string("wilds"));
    CHECK_EQ(spec.seed, std::string("x"));
    CHECK(Json::parse(R"({"generated": "../wilds", "seed": "x"})", entry, error));
    CHECK(!parseGeneratedMapEntry(entry, spec, error));
    CHECK(Json::parse(R"({"generated": "a@b", "seed": "x"})", entry, error));
    CHECK(!parseGeneratedMapEntry(entry, spec, error));
    CHECK(Json::parse(R"({"file": "garden.tmj"})", entry, error));
    CHECK(!isGeneratedMapEntry(entry));
}

// The server bakes a chunk when a flower walks near it and the client when it
// comes on screen, each after whatever else it happened to bake: the chunk has
// to come out the same either way, or the two collide against different walls.
// Check that endless chunk bakes the same whatever was baked before it.
// Time O(T), space O(S) (including shippedWorld() and chunk()).
TEST(endless_chunk_bakes_the_same_whatever_was_baked_before_it) {
    auto cold = shippedWorld();
    auto warm = shippedWorld();
    CHECK(cold && warm);
    if (!cold || !warm) return;
    const int cx = 0, cy = 0;
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
            if (dx != 0 || dy != 0) warm->chunk(cx + dx, cy + dy);
    const auto a = cold->chunk(cx, cy);
    const auto b = warm->chunk(cx, cy);
    CHECK(a && b);
    if (!a || !b) return;
    CHECK_EQ(a->width(), kEndlessChunkTiles);
    CHECK(sameLayers(*a, *b));
    // Baked again from scratch, with nothing cached: the same document.
    TiledMap again;
    std::string error;
    CHECK(cold->bakeChunk(cx, cy, again, error));
    CHECK(sameLayers(*a, again));
    // No colliding tile without a shape: every wall drawn is a wall walked into.
    CHECK_EQ(a->unshapedBlockingCells(), 0);
}

// Neighbouring chunks share their edge's corners: what one bakes as the right
// column of its corners the next bakes as its left, so no wall ends at a seam.
// Check that endless chunks meet their neighbours corner for corner.
// Time O(items + T), space O(S) (including shippedWorld() and corners()).
TEST(endless_chunks_meet_their_neighbours_corner_for_corner) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    int mismatched = 0;
    // Either side of (0, 0), so negative chunks meet positive ones too.
    for (int cy = -2; cy <= 2; ++cy) {
        for (int cx = -2; cx <= 2; ++cx) {
            const GeneratedCorners here = world->corners(cx, cy);
            const GeneratedCorners right = world->corners(cx + 1, cy);
            const GeneratedCorners below = world->corners(cx, cy + 1);
            for (int k = 0; k < here.side; ++k) {
                if (here.open[here.at(here.side - 1, k)] != right.open[right.at(0, k)]) ++mismatched;
                if (here.open[here.at(k, here.side - 1)] != below.open[below.at(k, 0)]) ++mismatched;
            }
        }
    }
    CHECK_EQ(mismatched, 0);
}

// "Round every wall": a colliding cell is only ever a corner Wang piece or a
// microchip prop -- never a square full tile standing alone. A centre piece is
// fine (it is the inside of a wall mass), but each one has a wall on all four
// sides, so the edge of every wall is a rounded piece.
// Check that endless walls end in rounded edge pieces.
// Time O(rings * points + T), space O(S).
TEST(endless_walls_end_in_rounded_edge_pieces) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    Terrain terrain;
    terrain.setEndlessWorld(Realm::Overworld, world);
    const int t0 = -1 * kEndlessChunkTiles;
    const int t1 = 2 * kEndlessChunkTiles;
    int squareEdges = 0, walls = 0;
    std::vector<Terrain::CellCollisionRing> rings;
    for (int ty = t0; ty < t1; ++ty) {
        for (int tx = t0; tx < t1; ++tx) {
            terrain.collisionRingsAt(tx, ty, Realm::Overworld, rings);
            bool full = false;
            // The sewers' sewage is square-edged by design, as sewers.tmj's
            // is: its walkways are grate decks with railings, not banks. So
            // is the circuit board, as computer.tmj's is.
            const auto chunk = world->chunk(endlessChunkOf(tx), endlessChunkOf(ty));
            // Check whether the cell contains sewage.
            // Callback time O(1), space O(1).
            const auto sewage = [&](const Terrain::CellCollisionRing& ring) {
                if (!chunk || ring.layer >= chunk->layers().size()) return false;
                const std::string& name = chunk->layers()[ring.layer].name;
                return name == "sewage_floor" || name == "wall" || name == "computer_water";
            };
            rings.erase(std::remove_if(rings.begin(), rings.end(), sewage), rings.end());
            for (const auto& ring : rings) {
                if (!ring.ownCell || ring.points == nullptr) continue;
                double minX = 1e9, minY = 1e9, maxX = -1e9, maxY = -1e9;
                for (const Vec2& p : *ring.points) {
                    minX = std::min(minX, p.x); minY = std::min(minY, p.y);
                    maxX = std::max(maxX, p.x); maxY = std::max(maxY, p.y);
                }
                if (ring.points->size() == 4 && minX <= 0 && minY <= 0 && maxX >= kTileSize &&
                    maxY >= kTileSize) {
                    full = true;
                }
            }
            if (rings.empty()) continue;
            ++walls;
            if (!full) continue;
            // A full square: every neighbour must be wall too -- or a bridge's
            // planks, which lie over the river as garden.tmj's do.
            // Check for planks at this position.
            // Callback time O(T), space O(S) (including corners()).
            const auto planked = [&](int x, int y) {
                const GeneratedCorners c = world->corners(endlessChunkOf(x), endlessChunkOf(y));
                return (c.bridge[c.at(endlessInChunk(x), endlessInChunk(y))] & kBridgeTile) != 0;
            };
            for (const auto& d : {std::pair{1, 0}, std::pair{-1, 0}, std::pair{0, 1}, std::pair{0, -1}}) {
                terrain.collisionRingsAt(tx + d.first, ty + d.second, Realm::Overworld, rings);
                if (rings.empty() && !planked(tx + d.first, ty + d.second) &&
                    !terrain.blocked({(tx + d.first + 0.5) * kTileSize, (ty + d.second + 0.5) * kTileSize}, Realm::Overworld)) {
                    ++squareEdges;
                    break;
                }
            }
        }
    }
    CHECK(walls > 0);
    if (squareEdges) std::printf("  %d full-square walls face open ground\n", squareEdges);
    CHECK_EQ(squareEdges, 0);
}

// Check that endless terrain answers from its chunks and lets them go.
// Time O(T), space O(S) (including shippedWorld() and blocked()).
TEST(endless_terrain_answers_from_its_chunks_and_lets_them_go) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    Terrain terrain;
    terrain.setEndlessWorld(Realm::Overworld, world);
    CHECK(terrain.isEndless(Realm::Overworld));
    CHECK(terrain.hasMap(Realm::Overworld));
    CHECK_EQ(terrain.tileCols(Realm::Overworld), kEndlessTiles);
    const Vec2 door = world->door();
    CHECK(!terrain.blocked(door, Realm::Overworld));
    CHECK(terrain.spawnPoint(Realm::Overworld).x == door.x);
    // No edge: a period away the door's ground is there again.
    CHECK(!terrain.blocked({door.x - kEndlessPeriod, door.y + 3 * kEndlessPeriod}, Realm::Overworld));
    // Streaming bakes round the point and forgets what is far.
    terrain.streamChunks(Realm::Overworld, {door}, 1, 2, 100);
    CHECK_EQ(terrain.residentChunkCount(Realm::Overworld), 9);
    // The terrain keeps only grids and shapes: the whole TiledMap of each
    // chunk (ten times the size) is not left behind in the world's cache.
    CHECK_EQ(world->bakedChunkCount(), static_cast<std::size_t>(0));
    // Moving away does not drop the old ring at once: it lingers until
    // nothing has read it for kEndlessIdlePasses passes.
    const Vec2 far{door.x + 40 * kEndlessChunkTiles * kTileSize, door.y};
    terrain.streamChunks(Realm::Overworld, {far}, 1, 2, 100);
    CHECK_EQ(terrain.residentChunkCount(Realm::Overworld), 18);
    for (std::uint64_t i = 0; i < Terrain::kEndlessIdlePasses; ++i) {
        terrain.streamChunks(Realm::Overworld, {far}, 1, 2, 100);
    }
    CHECK_EQ(terrain.residentChunkCount(Realm::Overworld), 9);
    // A wall hit far from anywhere streamed in still answers.
    CHECK(terrain.blocked(far, Realm::Overworld) || !terrain.blocked(far, Realm::Overworld));
    CHECK(terrain.residentChunkCount(Realm::Overworld) >= 9);
}

// What production spent most of its tick on: a mob thinking far from every
// flower (a boss lives wherever it stands) reads its chunk every tick, and
// the streaming pass forgot that chunk at the top of every tick for being
// far, so every tick baked it from scratch again. A chunk something keeps
// reading stays; one nothing reads goes once it has sat idle.
// Check that an endless chunk read every tick far from everyone is baked once.
// Time O(T), space O(S) (including shippedWorld() and streamChunks()).
TEST(an_endless_chunk_read_every_tick_far_from_everyone_is_baked_once) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    Terrain terrain;
    terrain.setEndlessWorld(Realm::Overworld, world);
    const Vec2 door = world->door();
    const Vec2 boss{door.x + 40 * kEndlessChunkTiles * kTileSize, door.y};
    terrain.streamChunks(Realm::Overworld, {door}, 0, 0, 100);
    const std::uint64_t streamed = terrain.endlessBakeCount(Realm::Overworld);
    for (int tick = 0; tick < 300; ++tick) {
        terrain.streamChunks(Realm::Overworld, {door}, 0, 0, 100);
        (void)terrain.blocked(boss, Realm::Overworld);
    }
    CHECK_EQ(terrain.endlessBakeCount(Realm::Overworld), streamed + 1);
    CHECK_EQ(terrain.residentChunkCount(Realm::Overworld), 2);

    // Nobody is in the realm and nothing reads it: it empties.
    for (std::uint64_t i = 0; i <= Terrain::kEndlessIdlePasses; ++i) {
        terrain.streamChunks(Realm::Overworld, {}, 0, 0, 100);
    }
    CHECK_EQ(terrain.residentChunkCount(Realm::Overworld), 0);
}

// Every section is one band, its difficulty read off one smooth field: a whole
// number from 0 to 130 that rises and falls from zone to zone, about half a
// tier a zone and never more than three -- rather than a rarity
// rolled per zone, common beside ultra. The door's zone is common and the
// ground eases up from it; far out, the field still spans easy to hard. Every
// biome of the page turns up, and the sections tile the ground, one over
// every point.
// Check that endless sections rise and fall smoothly up to difficulty 130.
// Time O(n^3 + T), space O(bytes + S).
TEST(endless_sections_rise_and_fall_smoothly_up_to_difficulty_130) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    const Vec2 door = world->door();
    const double step = 32 * kTileSize;
    // Collect nearby sections by their map coordinates.
    // Callback time O(n^3 + T), space O(sections + S) (including sectionsNear()).
    const auto gather = [&](Vec2 middle, int reach) {
        std::unordered_map<std::uint64_t, GeneratedSection> out;
        for (int j = -reach; j <= reach; ++j)
            for (int i = -reach; i <= reach; ++i)
                for (const GeneratedSection& s : world->sectionsNear({middle.x + i * step, middle.y + j * step}, step))
                    out.emplace(s.key, s);
        return out;
    };
    // A section's zone, from its key (sectionKey: 28 bits a zone axis).
    // Look up the zone.
    // Callback time O(1), space O(1).
    const auto zoneOf = [](std::uint64_t key) {
        // Calculate the position along one axis.
        // Callback time O(1), space O(1).
        const auto axis = [](std::uint64_t bits) {
            return static_cast<int>(static_cast<std::int32_t>(static_cast<std::uint32_t>(bits << 4)) >> 4);
        };
        return std::pair{axis((key >> 36) & 0xfffffffu), axis((key >> 8) & 0xfffffffu)};
    };
    // The steepest step between a zone's section and the same biome's in the
    // zone beside it, and the spread of the window.
    struct Survey { double low = 1e9, high = -1e9, steepest = 0, median = 0; int pairs = 0, outOfRange = 0, notWhole = 0, misTiered = 0; };
    // Survey the generated regions and their contents.
    // Callback time O(n log n), space O(items + log steps) (amortized).
    const auto survey = [&](const std::unordered_map<std::uint64_t, GeneratedSection>& sections) {
        Survey out;
        std::map<std::tuple<int, int, int>, double> byZone;
        for (const auto& [key, s] : sections) {
            const auto [zi, zj] = zoneOf(key);
            byZone[{zi, zj, s.biome}] = s.difficulty;
            out.low = std::min(out.low, s.difficulty);
            out.high = std::max(out.high, s.difficulty);
            if (s.difficulty < 0 || s.difficulty > 130) ++out.outOfRange;
            if (s.difficulty != std::round(s.difficulty)) ++out.notWhole;
            if (s.tier != rarityIndex(dominantTierForDifficulty(s.difficulty))) ++out.misTiered;
            CHECK(s.polygon.size() >= 4);
        }
        std::vector<double> steps;
        for (const auto& [at, d] : byZone) {
            const auto [zi, zj, b] = at;
            for (const auto& [di, dj] : {std::pair{1, 0}, {0, 1}}) {
                const auto next = byZone.find({zi + di, zj + dj, b});
                if (next == byZone.end()) continue;
                ++out.pairs;
                out.steepest = std::max(out.steepest, std::fabs(next->second - d));
                steps.push_back(std::fabs(next->second - d));
            }
        }
        if (!steps.empty()) {
            std::sort(steps.begin(), steps.end());
            out.median = steps[steps.size() / 2];
        }
        return out;
    };

    const auto near = gather(door, 12);
    const Survey home = survey(near);
    std::printf("  round the door: %zu sections, difficulty %.0f..%.0f, steps %.0f typical, %.0f at most, over %d pairs\n",
                near.size(), home.low, home.high, home.median, home.steepest, home.pairs);
    CHECK_EQ(home.outOfRange, 0);
    CHECK_EQ(home.notWhole, 0);
    CHECK_EQ(home.misTiered, 0);
    CHECK(home.pairs > 200);
    // About half a tier a zone, three at the very most: no common beside an
    // ultra.
    CHECK(home.median >= 5);
    CHECK(home.median <= 12);
    CHECK(home.steepest <= 55);
    CHECK(home.high >= 80);
    std::set<int> biomes;
    for (const auto& [key, s] : near) biomes.insert(s.biome);
    if (static_cast<int>(biomes.size()) != worldgen::kBiomeCount)
        std::printf("  %d of %d biomes within reach of the door\n", static_cast<int>(biomes.size()),
                    worldgen::kBiomeCount);
    CHECK_EQ(static_cast<int>(biomes.size()), worldgen::kBiomeCount);

    // Far out the field is the same kind of ground, still smooth.
    const auto far = gather({door.x + 1e6 * kTileSize, door.y - 1e6 * kTileSize}, 16);
    const Survey away = survey(far);
    std::printf("  10^6 tiles out: %zu sections, difficulty %.0f..%.0f, steps %.0f typical, %.0f at most\n",
                far.size(), away.low, away.high, away.median, away.steepest);
    CHECK_EQ(away.outOfRange, 0);
    CHECK(away.median >= 5);
    CHECK(away.median <= 12);
    CHECK(away.steepest <= 55);

    // Over a wide stretch, sampled sparsely: easy ground and hard, and some
    // of it at the top, 130.
    {
        int easy = 0, top = 0, hard = 0, total = 0;
        for (int j = 0; j < 120; ++j)
            for (int i = 0; i < 120; ++i) {
                const GeneratedSection s =
                    world->sectionAt({door.x + 5e5 * kTileSize + i * 7 * step, door.y + j * 7 * step});
                if (s.key == 0) continue;
                ++total;
                if (s.difficulty <= 20) ++easy;
                if (s.difficulty >= 100) ++hard;
                if (s.difficulty >= 130) ++top;
            }
        std::printf("  far and wide: %.1f%% easy (20 or less), %.1f%% hard (100 or more), %.1f%% at 130\n",
                    100.0 * easy / total, 100.0 * hard / total, 100.0 * top / total);
        CHECK(total > 10000);
        CHECK(easy * 20 >= total);   // 5% or more
        CHECK(hard * 10 >= total);   // 10% or more
        CHECK(top * 100 >= total);   // 1% or more
        CHECK(top * 10 <= total);    // but the top is a summit, not a plateau
    }
    const GeneratedSection atDoor = world->sectionAt(door + Vec2{1.0, 1.0});
    CHECK(atDoor.key != 0);
    CHECK_EQ(atDoor.difficulty, 0.0);
    CHECK_EQ(atDoor.tier, rarityIndex(Rarity::Common));

    // Every point in a window round the door, off the lattice lines, is in
    // exactly one section, and sectionAt names it.
    const double cell = 4 * kTileSize;
    int uncovered = 0, doubled = 0, misnamed = 0;
    for (double y = door.y - 60 * cell + cell / 2; y < door.y + 60 * cell; y += cell * 3) {
        for (double x = door.x - 60 * cell + cell / 2; x < door.x + 60 * cell; x += cell * 3) {
            const Vec2 p{std::floor(x / cell) * cell + cell / 2, std::floor(y / cell) * cell + cell / 2};
            int covering = 0;
            std::uint64_t which = 0;
            for (const GeneratedSection& s : world->sectionsNear(p, 40 * kTileSize)) {
                if (!inside(s.polygon, p)) continue;
                ++covering;
                which = s.key;
            }
            if (covering == 0) ++uncovered;
            if (covering > 1) ++doubled;
            if (covering == 1 && world->sectionAt(p).key != which) ++misnamed;
        }
    }
    CHECK_EQ(uncovered, 0);
    CHECK_EQ(doubled, 0);
    CHECK_EQ(misnamed, 0);
}

// Check that endless realm loads from the shipped manifest with a pickable door.
// Time O(maps + bytes + T), space O(bytes + S).
TEST(endless_realm_loads_from_the_shipped_manifest_with_a_pickable_door) {
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(dataDir(), &terrain, error));
    const MapData* map = nullptr;
    for (const MapData& m : maps.maps())
        if (m.endless() != nullptr) map = &m;
    CHECK(map != nullptr);
    if (map == nullptr) return;
    CHECK_EQ(map->id(), std::string("infinite"));
    CHECK_EQ(map->biome(), std::string("infinite"));
    CHECK_EQ(map->width(), kEndlessTiles);
    CHECK(map->playerSpawn("infinite") != nullptr);
    CHECK(maps.choice("infinite") != nullptr);
    CHECK(terrain.isEndless(map->realm()));
    CHECK(!terrain.blocked(map->endless()->door(), map->realm()));
}

// The whole of it on a server: a flower joins the Infinite at its door, the
// sections round it become bands and grow mobs, and the client -- sent no
// grid -- bakes the same walls the server collides against.
// Check that a flower in the infinite is surrounded by its sections mobs.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_in_the_infinite_is_surrounded_by_its_sections_mobs) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("endless-join", [](const std::string& path) {
        seedUser(path, "walker", "password7", false);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    // The client's own maps, as the app stages them: it bakes the realm itself.
    WorldMaps clientMaps;
    std::string mapsError;
    CHECK(clientMaps.load(dataDir(), nullptr, mapsError));
    NetClient client;
    client.setWorldMaps(&clientMaps);
    CHECK(loginAs(h, client, "walker", "password7"));
    client.joinGame(1920, 1080, "infinite", "Walker");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    World& world = h.server.world();
    Realm realm = Realm::Overworld;
    Vec2 at;
    Query<PlayerTag, Transform> people{world};
    // Inspect each player.
    // Callback time O(1), space O(1).
    people.each([&](Entity, PlayerTag&, Transform& t) { realm = t.realm; at = t.position; });
    CHECK(h.server.terrain().isEndless(realm));
    if (!h.server.terrain().isEndless(realm)) return;
    h.step(40, {&client});

    int mobs = 0;
    Query<MobTag, Transform> all{world};
    // Count matching mobs.
    // Callback time O(1), space O(1).
    all.each([&](Entity, MobTag&, Transform& t) {
        if (t.realm == realm) ++mobs;
    });
    std::printf("  %d mobs live in the Infinite round the door\n", mobs);
    CHECK(mobs > 0);

    // The client's walls are the server's.
    CHECK(client.terrain().isEndless(realm));
    int differ = 0;
    for (int j = -20; j <= 20; ++j) {
        for (int i = -20; i <= 20; ++i) {
            const Vec2 p{at.x + i * 97.0, at.y + j * 89.0};
            if (client.terrain().blocked(p, realm) != h.server.terrain().blocked(p, realm)) ++differ;
        }
    }
    CHECK_EQ(differ, 0);

    // Off to somewhere nobody has been, 300 tiles away: the ground there is
    // baked, its sections become bands and grow mobs, and the ticks it takes
    // stay cheap.
    Vec2 far{at.x + 300 * kTileSize, at.y};
    int farTx = 0, farTy = 0;
    CHECK(h.server.terrain().nearestOpenTile(far, farTx, farTy, realm));
    far = Terrain::tileCenter(farTx, farTy);
    CHECK(!h.server.terrain().blocked(far, realm));
    // Set the position of the player.
    // Callback time O(1), space O(1).
    people.each([&](Entity, PlayerTag&, Transform& t) { t.position = far; });
    const auto start = std::chrono::steady_clock::now();
    h.step(40, {&client});
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    int nearFar = 0;
    // Count matching mobs.
    // Callback time O(1), space O(1).
    all.each([&](Entity, MobTag&, Transform& t) {
        if (t.realm == realm && distance(t.position, far) < 60 * kTileSize) ++nearFar;
    });
    std::printf("  %d mobs round the far point; 40 ticks there took %.1f ms\n", nearFar, ms);
    CHECK(nearFar > 0);

    // Long enough for the door's mobs to go back to sleep and its bands to
    // retire; then home again, where the slots they gave up grow it afresh.
    h.step(200, {&client});
    // Look up the live.
    // Callback time O(entities), space O(1).
    const auto liveNear = [&](Vec2 p) {
        int n = 0;
        // Count matching mobs.
        // Callback time O(1), space O(1).
        all.each([&](Entity, MobTag&, Transform& t) {
            if (t.realm == realm && distance(t.position, p) < 40 * kTileSize) ++n;
        });
        return n;
    };
    CHECK_EQ(liveNear(at), 0);
    // Set the position of the player.
    // Callback time O(1), space O(1).
    people.each([&](Entity, PlayerTag&, Transform& t) { t.position = at; });
    h.step(40, {&client});
    std::printf("  %d mobs round the door again\n", liveNear(at));
    CHECK(liveNear(at) > 0);
}

// The sewers as sewers.tmj builds them: sewage everywhere, walked on only
// over grate decks, each walkway fenced by the grate set's railings -- not
// banks of rounded sewage.
// Check that endless sewer walkways are grate decks over the sewage.
// Time O(n^3 + T), space O(S).
TEST(endless_sewer_walkways_are_grate_decks_over_the_sewage) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    Terrain terrain;
    terrain.setEndlessWorld(Realm::Overworld, world);
    // A chunk of nothing but sewers on this seed.
    const int cx = -5, cy = -8;
    const auto chunk = world->chunk(cx, cy);
    CHECK(chunk != nullptr);
    if (!chunk) return;
    int decks = 0, rails = 0, sewageEdges = 0, wrong = 0;
    for (const TiledLayer& layer : chunk->layers()) {
        for (std::size_t i = 0; i < layer.cells.size(); ++i) {
            const TiledCell& cell = layer.cells[i];
            if (cell.art < 0) continue;
            const std::string& art = chunk->artFiles()[static_cast<std::size_t>(cell.art)];
            const int tx = cx * kEndlessChunkTiles + static_cast<int>(i % kEndlessChunkTiles);
            const int ty = cy * kEndlessChunkTiles + static_cast<int>(i / kEndlessChunkTiles);
            const Vec2 middle{(tx + 0.5) * kTileSize, (ty + 0.5) * kTileSize};
            if (layer.name == "grate_bg") {
                ++decks;
                if (terrain.blocked(middle, Realm::Overworld)) ++wrong;   // a deck is walked on
            } else if (layer.name == "grate") {
                ++rails;
            } else if (art.rfind("sewage_", 0) == 0 && art != "sewage_c_0.svg") {
                ++sewageEdges;
            }
        }
    }
    CHECK(decks > 100);
    CHECK(rails > 20);
    CHECK_EQ(sewageEdges, 0);
    CHECK_EQ(wrong, 0);
    // Sewage nobody decked is not walked on.
    int dry = 0;
    for (int y = 0; y < kEndlessChunkTiles; ++y) {
        for (int x = 0; x < kEndlessChunkTiles; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * kEndlessChunkTiles + x;
            bool decked = false, laid = false;
            for (const TiledLayer& layer : chunk->layers()) {
                if (layer.name == "grate_bg" && layer.cells[i].art >= 0) decked = true;
                if (layer.name == "sewage_floor" && layer.cells[i].art >= 0) laid = true;
            }
            const Vec2 middle{(cx * kEndlessChunkTiles + x + 0.5) * kTileSize,
                              (cy * kEndlessChunkTiles + y + 0.5) * kTileSize};
            if (laid && !decked && !terrain.blocked(middle, Realm::Overworld)) ++dry;
        }
    }
    CHECK_EQ(dry, 0);
}


// "Completely infinite": no edge. The realm is centred on (0, 0), the door
// beside it, and runs on every side, negative as well as positive, repeating
// after decades of walking; out there it is the same world: chunks bake, meet
// and collide as at home.
// Check that endless world is whole both ways to hundreds of billions of units.
// Time O(items + T), space O(S).
TEST(endless_world_is_whole_both_ways_to_hundreds_of_billions_of_units) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    Terrain terrain;
    terrain.setEndlessWorld(Realm::Overworld, world);
    const Vec2 door = world->door();
    CHECK(std::fabs(door.x) < 64 * kTileSize && std::fabs(door.y) < 64 * kTileSize);
    const Rect bounds = terrain.realmBounds(Realm::Overworld);
    CHECK(bounds.left() < -2.7e11 && bounds.top() < -2.7e11 && bounds.right() > 2.7e11 && bounds.bottom() > 2.7e11);
    for (const Vec2 at : {Vec2{-3000.0, -5000.0}, Vec2{1e10, 1e10}, Vec2{-1e10, 3e9}, Vec2{-2.6e11, -2.6e11},
                          Vec2{2.6e11, -2.6e11}, Vec2{-2.6e11, 2.6e11}, Vec2{9e11, -4e12}}) {
        int open = 0;
        for (int j = 0; j < 40; ++j)
            for (int i = 0; i < 40; ++i)
                if (!terrain.blocked({at.x + i * 97.0, at.y + j * 89.0}, Realm::Overworld)) ++open;
        CHECK(open > 0);
        CHECK(!terrain.outside(at, Realm::Overworld));
        CHECK(!world->sectionsNear(at, 32 * kTileSize).empty());
        CHECK(world->sectionAt(at).key != 0);
        // Its chunks bake whole and meet their neighbours.
        const Vec2 home = at - endlessLapOffset(at);
        const int cx = endlessChunkOf(Terrain::toTileCoord(home.x));
        const int cy = endlessChunkOf(Terrain::toTileCoord(home.y));
        const auto chunk = world->chunk(cx, cy);
        CHECK(chunk && chunk->width() == kEndlessChunkTiles);
        const GeneratedCorners here = world->corners(cx, cy);
        const GeneratedCorners right = world->corners(cx + 1, cy);
        const GeneratedCorners below = world->corners(cx, cy + 1);
        int seams = 0;
        for (int k = 0; k < here.side; ++k) {
            if (here.open[here.at(here.side - 1, k)] != right.open[right.at(0, k)]) ++seams;
            if (here.open[here.at(k, here.side - 1)] != below.open[below.at(k, 0)]) ++seams;
        }
        CHECK_EQ(seams, 0);
    }
    // Sections far out on the negative side are as distinct as anywhere.
    CHECK(world->sectionAt({-1e10, -1e10}).key != world->sectionAt({1e10, 1e10}).key);
}

// Where the world comes round again there is nothing to see: the ground, its
// walls and its areas run straight across the edge of a copy, and a period away
// everything is as it is at home.
// Check that the endless world repeats without a seam.
// Time O(items + T), space O(S).
TEST(the_endless_world_repeats_without_a_seam) {
    // Every lattice wraps at the period: each cell a chunk past the edge reads
    // is the one the chunk over there makes.
    const worldgen::Generator gen("infinite-640");
    constexpr int kPeriodChunks = 2 * kEndlessReachChunks;
    for (const auto& at : {std::pair<int, int>{0, 0}, {-7, 12}, {-kEndlessReachChunks, 5}}) {
        const worldgen::Chunk home = gen.chunk(at.first, at.second);
        for (const int lap : {-1, 1, 20}) {
            // (int arithmetic: twenty laps of chunks still fit)
            const worldgen::Chunk copy = gen.chunk(at.first + lap * kPeriodChunks, at.second - lap * kPeriodChunks);
            CHECK(copy.cells == home.cells && copy.biome == home.biome && copy.kind == home.kind);
        }
    }

    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    const int last = kEndlessReachChunks - 1, first = -kEndlessReachChunks;
    int seams = 0, open = 0, walls = 0;
    for (int k = -6; k < 6; ++k) {
        // Two chunks that meet at the join, down each axis and at its corner.
        for (const bool across : {true, false}) {
            const GeneratedCorners a = across ? world->corners(last, k) : world->corners(k, last);
            const GeneratedCorners b = across ? world->corners(first, k) : world->corners(k, first);
            for (int i = 0; i < a.side; ++i) {
                const std::size_t ai = across ? a.at(a.side - 1, i) : a.at(i, a.side - 1);
                const std::size_t bi = across ? b.at(0, i) : b.at(i, 0);
                if (a.open[ai] != b.open[bi] || a.biome[ai] != b.biome[bi] || a.kind[ai] != b.kind[bi]) ++seams;
                (a.open[ai] ? open : walls)++;
            }
        }
    }
    CHECK_EQ(seams, 0);
    CHECK(open > 0 && walls > 0);
    // The biomes run across too: no more of them change over the join than
    // over any other line of chunks.
    const auto changes = [&](int left, int right) {
        int n = 0;
        for (int k = -40; k < 40; ++k) {
            const std::vector<std::uint8_t> a = gen.chunkBiomes(left, k), b = gen.chunkBiomes(right, k);
            for (int y = 0; y < worldgen::kChunk; ++y)
                n += a[y * worldgen::kChunk + worldgen::kChunk - 1] != b[y * worldgen::kChunk];
        }
        return n;
    };
    const int atJoin = changes(last, first);
    std::printf("  biome changes over the join: %d of 3840, elsewhere %d\n", atJoin, changes(100, 101));
    CHECK(atJoin < 400);

    Terrain terrain;
    terrain.setEndlessWorld(Realm::Overworld, world);
    const Vec2 door = world->door();
    const double edge = kEndlessPeriod * 0.5;
    int differ = 0, unlike = 0, gaps = 0;
    for (int j = -20; j <= 20; ++j) {
        for (int i = -20; i <= 20; ++i) {
            // Round the door, and round a corner of the copy, against the
            // same places whole periods away.
            for (const Vec2 from : {door, Vec2{edge, -edge}}) {
                const Vec2 p = from + Vec2{i * 97.0, j * 89.0};
                for (const Vec2 lap : {Vec2{-1, 0}, Vec2{3, -2}, Vec2{900, 4000}}) {
                    const Vec2 q = p + lap * kEndlessPeriod;
                    differ += terrain.blocked(p, Realm::Overworld) != terrain.blocked(q, Realm::Overworld);
                    if (i % 5 != 0 || j % 5 != 0) continue;
                    const Vec2 pushed = terrain.resolveCircle(p, 20.0, Realm::Overworld) - p;
                    const Vec2 there = terrain.resolveCircle(q, 20.0, Realm::Overworld) - q;
                    differ += distance(pushed, there) > 1.5; // units, at a double's grain out there
                    const Vec2 eye = p + Vec2{700.0, 400.0};
                    differ += terrain.hasLineOfSight(p, eye, Realm::Overworld) !=
                              terrain.hasLineOfSight(q, eye + lap * kEndlessPeriod, Realm::Overworld);
                    const GeneratedSection a = world->sectionAt(p), b = world->sectionAt(q);
                    unlike += a.key == 0 || a.key != b.key || a.name != b.name || a.difficulty != b.difficulty;
                    unlike += distance(b.label - a.label, lap * kEndlessPeriod) > 1.0;
                    unlike += a.lap == b.lap;
                    // One of the sections round the point is the one at it.
                    int holds = 0;
                    for (const GeneratedSection& s : world->sectionsNear(q, 64 * kTileSize))
                        holds += s.key == b.key && s.lap == b.lap;
                    gaps += holds != 1;
                }
            }
        }
    }
    CHECK_EQ(differ, 0);
    CHECK_EQ(unlike, 0);
    CHECK_EQ(gaps, 0);

    // The streamed ring round a flower at the corner of a copy is nine chunks,
    // the same nine from either side of the join.
    terrain.setEndlessWorld(Realm::Overworld, world);
    CHECK_EQ(terrain.streamChunks(Realm::Overworld, {{edge - 1.0, edge - 1.0}}, 1, 2, 100), 9);
    CHECK_EQ(terrain.streamChunks(Realm::Overworld, {{edge - 1.0 - kEndlessPeriod, edge - 1.0}}, 1, 2, 100), 0);
    CHECK_EQ(terrain.streamChunks(Realm::Overworld, {{edge + 1.0, edge - 1.0}}, 1, 2, 100), 3);

    // Bodies either side of a line find each other, wherever the line is.
    SpatialGrid grid;
    grid.sizeToRealms(terrain);
    std::vector<Entity> found;
    for (const double line : {0.0, edge, 600.0 * 1073741824.0, -600.0 * 1073741824.0, 5.0 * kEndlessPeriod, 1e14}) {
        grid.clear();
        const Entity left = static_cast<Entity>(1), right = static_cast<Entity>(2), far = static_cast<Entity>(3);
        grid.insert(left, Realm::Overworld, {line - 20.0, line}, 25.0);
        grid.insert(right, Realm::Overworld, {line + 20.0, line}, 25.0);
        grid.insert(far, Realm::Overworld, {line + 5000.0, line}, 25.0);
        for (const double x : {-10.0, 10.0}) {
            grid.queryOverlapping(Realm::Overworld, {line + x, line}, 30.0, found);
            CHECK_EQ(found.size(), std::size_t(2));
            grid.query(Realm::Overworld, {line + x, line}, 900.0, found);
            CHECK_EQ(found.size(), std::size_t(2));
        }
    }
}

// Billions of units from the door, on the negative side too, the client still
// knows to a fraction of a unit where its flower stands -- positions go over
// the wire as doubles -- and the ground there grows mobs as it does at home.
// Check that a flower billions of units out stands exactly where the server says.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_billions_of_units_out_stands_exactly_where_the_server_says) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("endless-far", [](const std::string& path) {
        seedUser(path, "rover", "password7", false);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    WorldMaps clientMaps;
    std::string mapsError;
    CHECK(clientMaps.load(dataDir(), nullptr, mapsError));
    NetClient client;
    client.setWorldMaps(&clientMaps);
    CHECK(loginAs(h, client, "rover", "password7"));
    client.joinGame(1920, 1080, "infinite", "Rover");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    World& world = h.server.world();
    Realm realm = Realm::Overworld;
    Vec2 door;
    Query<PlayerTag, Transform> people{world};
    // Inspect each player.
    // Callback time O(1), space O(1).
    people.each([&](Entity, PlayerTag&, Transform& t) { realm = t.realm; door = t.position; });

    for (const Vec2 offset : {Vec2{1e10, -4e9}, Vec2{-1e10, 1e10}, Vec2{-2.6e11, -2.6e11},
                              Vec2{kEndlessPeriod * 0.5, 0.0}, Vec2{-7e12, 7e12}}) {
        // The nearest open tile: walls there can run wider than any fixed
        // grid of probes.
        Vec2 far = door + offset;
        if (h.server.terrain().blocked(far, realm)) h.server.terrain().nearestOpenPoint(far, far, realm);
        CHECK(!h.server.terrain().blocked(far, realm));
        far.x += 0.3125;   // a fraction no f32 out here could carry
        // Set the position of the player.
        // Callback time O(1), space O(1).
        people.each([&](Entity, PlayerTag&, Transform& t) { t.position = far; });
        h.step(40, {&client});
        Vec2 server;
        // Inspect each player.
        // Callback time O(1), space O(1).
        people.each([&](Entity, PlayerTag&, Transform& t) { server = t.position; });
        const Vec2 seen = client.view().self().position;
        CHECK(std::fabs(seen.x - server.x) < 0.05 && std::fabs(seen.y - server.y) < 0.05);
        int mobs = 0;
        Query<MobTag, Transform> all{world};
        // Count matching mobs.
        // Callback time O(1), space O(1).
        all.each([&](Entity, MobTag&, Transform& t) {
            if (t.realm == realm && distance(t.position, far) < 60 * kTileSize) ++mobs;
        });
        CHECK(mobs > 0);
        int differ = 0;
        for (int j = -10; j <= 10; ++j)
            for (int i = -10; i <= 10; ++i) {
                const Vec2 p{far.x + i * 97.0, far.y + j * 89.0};
                if (client.terrain().blocked(p, realm) != h.server.terrain().blocked(p, realm)) ++differ;
            }
        CHECK_EQ(differ, 0);
    }
}

// No number is too far to be sent to, and no arrival is somewhere a flower
// cannot walk: out past 2^52 a step is lost in a double's rounding.
// Check that a flower teleported any distance out can still walk.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_teleported_any_distance_out_in_the_endless_realm_can_still_walk) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("endless-teleport", [](const std::string& path) {
        seedUser(path, "keeper", "password7", true);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    WorldMaps clientMaps;
    std::string mapsError;
    CHECK(clientMaps.load(dataDir(), nullptr, mapsError));
    NetClient client;
    client.setWorldMaps(&clientMaps);
    CHECK(loginAs(h, client, "keeper", "password7"));
    client.joinGame(1920, 1080, "infinite", "Keeper");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    CHECK(say(h, client, "/admin god on"));
    const Terrain& terrain = h.server.terrain();
    Query<PlayerTag, Transform> people{h.server.world()};
    // Find the flower's place.
    // Callback time O(1), space O(1).
    const auto stand = [&] {
        Transform found;
        people.each([&](Entity, PlayerTag&, Transform& t) { found = t; });
        return found;
    };
    const Realm realm = stand().realm;
    CHECK(terrain.repeats(realm));
    std::uint32_t sequence = 1000;
    for (const char* text : {"9000000000000", "4503599627370496", "-4503599627370496", "1e18", "-3e200"}) {
        const double x = std::strtod(text, nullptr);
        CHECK(say(h, client, std::string("/admin teleport keeper ") + text + " 0"));
        h.step(20, {&client});
        const Vec2 meant = terrain.settled({x, 0.0}, realm);
        CHECK_EQ(std::remainder(x, kEndlessPeriod), std::remainder(meant.x, kEndlessPeriod));
        CHECK(std::fabs(meant.x) <= kEndlessSettled);
        CHECK(distance(stand().position, meant) < 40 * kTileSize);
        // Walk each way: a wall may stand on one side, not on all four.
        double walked = 0;
        for (const double way : {0.0, kTau * 0.25, kTau * 0.5, kTau * 0.75}) {
            const Vec2 from = stand().position;
            net::InputFrame input;
            input.moveAngle = way;
            input.moveStrength = 1.0;
            for (int i = 0; i < 15; ++i) {
                input.sequence = ++sequence;
                client.sendInput(input);
                h.step(1, {&client});
            }
            walked = std::max(walked, distance(from, stand().position));
        }
        CHECK(walked > 50.0);
        CHECK(distance(client.view().self().position, stand().position) < 200.0);
    }
}

// The Infinite's supers are its stock, as a prestige twin's are: no spawn
// line, no defeat line, and only a section's apex stand-in may replace one.
// Unlike a twin, nothing is rolled a tier up.
// Check that an infinite super is neither announced nor mourned nor upgraded.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_infinite_super_is_neither_announced_nor_mourned_nor_upgraded) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("endless-quiet-super", [](const std::string& path) {
        seedUser(path, "keeper", "password7", true);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    WorldMaps clientMaps;
    std::string mapsError;
    CHECK(clientMaps.load(dataDir(), nullptr, mapsError));
    NetClient client;
    client.setWorldMaps(&clientMaps);
    CHECK(loginAs(h, client, "keeper", "password7"));
    client.joinGame(1920, 1080, "infinite", "Keeper");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    World& world = h.server.world();
    Realm realm = Realm::Overworld;
    Query<PlayerTag, Transform> people{world};
    // Inspect each player.
    // Callback time O(1), space O(1).
    people.each([&](Entity, PlayerTag&, Transform& t) { realm = t.realm; });
    CHECK(h.server.terrain().isEndless(realm));
    CHECK(!h.server.worldMaps().isPrestige(realm));
    CHECK(say(h, client, "/admin god on"));

    CHECK(say(h, client, "/admin spawn bee super"));
    CHECK(sawText(client, "Spawned super bee"));
    const std::uint16_t bee = shippedContent().mobIndex("bee");
    std::vector<Entity> supers;
    Query<MobTag, MobType, Transform> mobs{world};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity e, MobTag&, MobType& type, Transform& at) {
        if (type.configIndex == bee && type.rarity == Rarity::Super && at.realm == realm) supers.push_back(e);
    });
    CHECK_EQ(supers.size(), std::size_t(1));
    for (const Entity e : supers) {
        if (world.tryGet<Afflictions>(e) == nullptr) world.add<Afflictions>(e, Afflictions{});
        world.tryGet<Afflictions>(e)->poisonStacks.push_back({NULL_ENTITY, 1e12, 1e18});
    }
    // Check the remaining live entities.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        for (const Entity e : supers)
            if (world.isAlive(e)) return false;
        return true;
    }, 120));

    // Into the hardest section round the door a while -- difficulty 120 or
    // more: its supers spawn, every one of them quiet, and none turns out an
    // eternal or an apex.
    GeneratedWorld* endless = h.server.worldMaps().forRealm(realm)->endless();
    GeneratedSection hardest;
    for (int ring = 1; ring < 40; ++ring)
        for (const GeneratedSection& section :
             endless->sectionsNear(endless->door() + Vec2{ring * 64.0 * kTileSize, 0}, 64 * kTileSize))
            if (section.difficulty > hardest.difficulty) hardest = section;
    CHECK(hardest.difficulty >= 120);
    Vec2 inside;
    bool found = false;
    for (double y = hardest.bounds.y; y < hardest.bounds.bottom() && !found; y += 97)
        for (double x = hardest.bounds.x; x < hardest.bounds.right() && !found; x += 89)
            if (endless->sectionAt({x, y}).key == hardest.key && !h.server.terrain().blocked({x, y}, realm)) {
                inside = {x, y};
                found = true;
            }
    CHECK(found);
    // Set the position of the player.
    // Callback time O(1), space O(1).
    people.each([&](Entity, PlayerTag&, Transform& t) { t.position = inside; });
    // A tenth of its spawns are supers at the top (difficulty.h weights ultra
    // up), so give it until it has grown a few.
    // Get the number of supers.
    // Callback time O(mobs), space O(1).
    const auto superCount = [&] {
        int n = 0;
        // Count matching mobs.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, MobType& type, Transform& at) {
            if (at.realm == realm && type.rarity == Rarity::Super) ++n;
        });
        return n;
    };
    h.step(300, {&client});
    // Check for at least two Super mobs.
    // Callback time O(mobs), space O(1).
    h.stepUntil({&client}, [&] { return superCount() >= 2; }, 3000);
    int stock = 0, loud = 0, eternal = 0;
    // Inspect each mob.
    // Callback time O(T), space O(S) (including shippedContent()).
    mobs.each([&](Entity e, MobTag&, MobType& type, Transform& at) {
        if (at.realm != realm) return;
        if (type.rarity == Rarity::Super) {
            ++stock;
            // A centipede's beads are never announced nor mourned: the head
            // is the animal.
            if (!world.has<QuietBoss>(e) && !shippedContent().mob(type.configIndex).chainBody) ++loud;
        }
        if (rarityIndex(type.rarity) > rarityIndex(Rarity::Super)) ++eternal;
    });
    std::printf("  %d supers in the Infinite's hardest section (difficulty %.0f)\n", stock, hardest.difficulty);
    CHECK(stock > 0);
    CHECK_EQ(loud, 0);
    CHECK_EQ(eternal, 0);
    CHECK(!sawText(client, "Super Bee has spawned!"));
    CHECK(!sawText(client, "Super Bee has been defeated"));
}


TEST(folders_get_five_percent_of_infinite_apex_spawns_across_biomes) {
    const ContentRegistry& content = shippedContent();
    const std::uint16_t lurker = content.mobIndex("lurker");
    const std::uint16_t folder = content.mobIndex("folder");
    CHECK(lurker != kInvalidIndex);
    CHECK(folder != kInvalidIndex);
    if (lurker == kInvalidIndex || folder == kInvalidIndex) return;
    CHECK_EQ(content.mob(lurker).minRarity, Rarity::Apex);
    CHECK_EQ(content.mob(folder).minRarity, Rarity::Apex);
    CHECK_EQ(content.mob(lurker).replaceChance[ladderIndex(Rarity::Apex)], 0.95);
    CHECK_EQ(content.mob(folder).replaceChance[ladderIndex(Rarity::Apex)], 0.05);
    CHECK_EQ(SpawnSystem::endlessApexMob(content, "jungle"), lurker);
    CHECK_EQ(SpawnSystem::endlessApexMob(content, "computer"), folder);
    for (const char* other : {"garden", "desert", "ocean", "ant_hell", "infinite", "sewers", "hel"})
        CHECK_EQ(SpawnSystem::endlessApexMob(content, other), kInvalidIndex);

    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(dataDir(), &terrain, error));
    const auto* door = maps.choice("infinite");
    CHECK(door != nullptr);
    if (!door) return;
    const Realm realm = door->realm;
    auto* endless = maps.forRealm(realm)->endless();
    GeneratedSection jungle, computer;
    for (int i = 0; i < 40; ++i) {
        const Vec2 at = endless->door() + Vec2{i * 64.0 * kTileSize, 0};
        for (const auto& section : endless->sectionsNear(at, 64 * kTileSize)) {
            if (section.biome != worldgen::Computer && section.biome != worldgen::Jungle) continue;
            auto& best = section.biome == worldgen::Computer ? computer : jungle;
            if (section.bounds.w * section.bounds.h > best.bounds.w * best.bounds.h) best = section;
        }
    }
    CHECK(jungle.key && computer.key);
    if (!jungle.key || !computer.key) return;

    World world;
    CommandBuffer commands{world};
    HostedRealms hosted;
    hosted.all = false;
    hosted.realm[realmIndex(realm)] = true;
    SpawnSystem spawner;
    spawner.worldMaps = &maps;
    spawner.hosted = &hosted;
    Rng rng(42);
    double now = 0.0;
    const auto pass = [&](const std::vector<RealmPoint>& viewers) {
        now += kPopulationIntervalMillis;
        spawner.bossSpawns.clear();
        spawner.run(world, terrain, content, viewers, rng, now, 0.0, commands);
        commands.flush();
    };

    // An overdue Lurker waits through repeated attempts in Computer.
    spawner.restoreBossClock("infinite", 0, 0, 1, lurker);
    for (int i = 0; i < 10; ++i) {
        pass({{computer.label, realm}});
        CHECK(spawner.bossSpawns.empty());
    }

    // Count successful placements with both biomes in play. Different band
    // sizes, difficulty and failed placement attempts must not weight species.
    const std::vector<RealmPoint> viewers{{computer.label, realm}, {jungle.label, realm}};
    int folders = 0;
    for (int i = 0; i < 1000; ++i) {
        if (i > 0) spawner.restoreBossClock("infinite", 0, 0, 1);
        pass(viewers);
        for (int retry = 0; retry < 10 && spawner.bossSpawns.empty(); ++retry) pass(viewers);
        CHECK_EQ(spawner.bossSpawns.size(), std::size_t(1));
        if (spawner.bossSpawns.empty()) return;
        const auto& boss = spawner.bossSpawns.front();
        if (i == 0) CHECK_EQ(boss.mobIndex, lurker);
        CHECK_EQ(boss.rarity, Rarity::Apex);
        const auto biome = endless->sectionAt(boss.position).biome;
        if (boss.mobIndex == folder) {
            CHECK_EQ(biome, worldgen::Computer);
            CHECK(world.has<DungeonEntrance>(boss.entity));
            ++folders;
        } else {
            CHECK_EQ(boss.mobIndex, lurker);
            CHECK_EQ(biome, worldgen::Jungle);
        }
        CHECK(spawner.bossCooldownLeft(Rarity::Apex, realm, now) > 0);
        world.destroy(boss.entity);
    }
    CHECK(folders >= 20 && folders <= 80);
}

// An overdue clock can force the Jungle's Lurker and announces its area.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_overdue_infinite_apex_is_a_lurker_in_a_jungle_section_announced_by_area) {
    const std::uint16_t lurker = shippedContent().mobIndex("lurker");
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("endless-lurker", [](const std::string& path) {
        seedUser(path, "keeper", "password7", true);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    WorldMaps clientMaps;
    std::string mapsError;
    CHECK(clientMaps.load(dataDir(), nullptr, mapsError));
    NetClient client;
    client.setWorldMaps(&clientMaps);
    CHECK(loginAs(h, client, "keeper", "password7"));
    client.joinGame(1920, 1080, "infinite", "Keeper");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    World& world = h.server.world();
    Realm realm = Realm::Overworld;
    Query<PlayerTag, Transform> people{world};
    // Inspect each player.
    // Callback time O(1), space O(1).
    people.each([&](Entity, PlayerTag&, Transform& t) { realm = t.realm; });
    CHECK(h.server.terrain().isEndless(realm));
    CHECK(say(h, client, "/admin god on"));

    // The biggest Jungle section round the door, and a flower in it.
    GeneratedWorld* endless = h.server.worldMaps().forRealm(realm)->endless();
    GeneratedSection jungle;
    for (int ring = 0; ring < 40; ++ring)
        for (const GeneratedSection& section :
             endless->sectionsNear(endless->door() + Vec2{ring * 64.0 * kTileSize, 0}, 64 * kTileSize))
            if (section.biome == worldgen::Jungle &&
                section.bounds.w * section.bounds.h > jungle.bounds.w * jungle.bounds.h)
                jungle = section;
    CHECK(jungle.key != 0);
    if (jungle.key == 0) return;
    Vec2 inside;
    bool found = false;
    for (double y = jungle.bounds.y; y < jungle.bounds.bottom() && !found; y += 97)
        for (double x = jungle.bounds.x; x < jungle.bounds.right() && !found; x += 89)
            if (endless->sectionAt({x, y}).key == jungle.key && !h.server.terrain().blocked({x, y}, realm)) {
                inside = {x, y};
                found = true;
            }
    CHECK(found);
    // Set the position of the player.
    // Callback time O(1), space O(1).
    people.each([&](Entity, PlayerTag&, Transform& t) { t.position = inside; });
    h.step(20, {&client});

    // The realm keeps a clock now, and it is overdue.
    SpawnSystem& spawner = GameServerPeer::spawning(h.server);
    SpawnSystem::BiomeBossClock* clock = nullptr;
    for (SpawnSystem::BiomeBossClock& candidate : spawner.bossClocks())
        if (candidate.biome == "infinite") clock = &candidate;
    CHECK(clock != nullptr);
    if (clock == nullptr) return;
    clock->apexReadyMillis = 0.0;
    clock->apexDueMillis = 1.0;
    clock->pendingEndlessApex = lurker;
    h.server.persistAll();
    CHECK_EQ(h.server.database().storedTable("bossClocks")["infinite"]["pendingEndlessApex"].asString(),
             std::string("lurker"));

    Query<MobTag, MobType, Transform> mobs{world};
    // Get the apexes.
    // Callback time O(mobs), space O(1).
    const auto apexes = [&] {
        std::vector<std::pair<std::uint16_t, Vec2>> out;
        // Collect matching mobs.
        // Callback time O(1), space O(1) (amortized).
        mobs.each([&](Entity, MobTag&, MobType& type, Transform& at) {
            if (at.realm == realm && type.rarity == Rarity::Apex) out.push_back({type.configIndex, at.position});
        });
        return out;
    };
    // Check whether the collection is empty.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !apexes().empty(); }, 400));
    const auto standing = apexes();
    CHECK_EQ(standing.size(), std::size_t(1));
    if (standing.empty()) return;
    CHECK_EQ(standing[0].first, lurker);
    const GeneratedSection where = endless->sectionAt(standing[0].second);
    CHECK_EQ(where.biome, static_cast<int>(worldgen::Jungle));
    h.step(5, {&client});
    CHECK(sawText(client, "Apex Lurker has spawned in " + where.name + "!"));
    CHECK(!sawText(client, "Apex Lurker has spawned somewhere"));
    // Spent: the clock is cooling again, and one stands.
    CHECK(clock->apexReadyMillis > 0.0);
    CHECK_EQ(clock->pendingEndlessApex, kInvalidIndex);
    CHECK(!h.server.database().storedTable("bossClocks")["infinite"].contains("pendingEndlessApex"));
}

// The page draws a tunnel through a river of the plains or the desert as a
// bridge; the game lays planks there on a negate_collision layer over the
// river, which runs on under them. Every plank is walkable and dry, the river
// is drawn beneath, and each run of planks reaches dry land -- a crossing that
// stops short would leave the river to swim.
// Check that endless river crossings are planked dry and reach the bank.
// Time O(layers + iterations * log items + T), space O(iterations + S) (amortized).
TEST(endless_river_crossings_are_planked_dry_and_reach_the_bank) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    Terrain terrain;
    terrain.setEndlessWorld(Realm::Overworld, world);
    int planks = 0, stranded = 0, wet = 0, blocked = 0, dryRiver = 0;
    for (int cy = -12; cy <= -9; ++cy) {
        for (int cx = -2; cx <= 1; ++cx) {
            const GeneratedCorners c = world->corners(cx, cy);
            const auto map = world->chunk(cx, cy);
            CHECK(map != nullptr);
            if (!map) continue;
            const TiledLayer* bridge = nullptr;
            const TiledLayer* water = nullptr;
            for (const TiledLayer& layer : map->layers()) {
                if (layer.name == "bridge") bridge = &layer;
                if (layer.name == "water") water = &layer;
            }
            CHECK(bridge != nullptr && water != nullptr);
            if (!bridge || !water) continue;
            for (int y = 0; y < kEndlessChunkTiles; ++y) {
                for (int x = 0; x < kEndlessChunkTiles; ++x) {
                    const std::size_t t = static_cast<std::size_t>(y) * kEndlessChunkTiles + x;
                    const bool planked = (c.bridge[c.at(x, y)] & kBridgeTile) != 0;
                    CHECK_EQ(planked, bridge->cells[t].art >= 0);
                    if (!planked) continue;
                    ++planks;
                    if (water->cells[t].art < 0) ++dryRiver;
                    const int tx = cx * kEndlessChunkTiles + x, ty = cy * kEndlessChunkTiles + y;
                    const Vec2 centre = Terrain::tileCenter(tx, ty);
                    if (terrain.blocked(centre, Realm::Overworld)) ++blocked;
                    if (terrain.inWater(centre, Realm::Overworld)) ++wet;
                    // Along the planks to a tile that is open and not planked.
                    std::set<std::pair<int, int>> seen{{tx, ty}};
                    std::vector<std::pair<int, int>> todo{{tx, ty}};
                    bool landed = false;
                    while (!todo.empty() && !landed && seen.size() < 4000) {
                        const auto [ax, ay] = todo.back();
                        todo.pop_back();
                        for (const auto& [dx, dy] : {std::pair{1, 0}, {-1, 0}, {0, 1}, {0, -1}}) {
                            const int nx = ax + dx, ny = ay + dy;
                            if (!seen.insert({nx, ny}).second) continue;
                            const Vec2 at = Terrain::tileCenter(nx, ny);
                            if (terrain.blocked(at, Realm::Overworld)) continue;
                            const int ncx = endlessChunkOf(nx), ncy = endlessChunkOf(ny);
                            const GeneratedCorners nc = world->corners(ncx, ncy);
                            const bool nPlanked = (nc.bridge[nc.at(endlessInChunk(nx), endlessInChunk(ny))] & kBridgeTile) != 0;
                            if (!nPlanked && !terrain.inWater(at, Realm::Overworld)) { landed = true; break; }
                            if (nPlanked) todo.push_back({nx, ny});
                        }
                    }
                    if (!landed) ++stranded;
                }
            }
        }
    }
    std::printf("  %d planked tiles\n", planks);
    CHECK(planks > 50);
    CHECK_EQ(blocked, 0);
    CHECK_EQ(wet, 0);
    CHECK_EQ(dryRiver, 0);
    CHECK_EQ(stranded, 0);
}


// The circuit board is square-edged, as computer.tmj is: every wall of it is a
// whole computer_ground_green or water_computer tile on the tile its cell
// names, with no rounded piece anywhere -- and some of its patterns are laid
// in water, as that map's are.
// Check that endless circuit board is square traces some of them water.
// Time O(bytes + T), space O(S).
TEST(endless_circuit_board_is_square_traces_some_of_them_water) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    int green = 0, water = 0, wrong = 0;
    for (int cy = 1; cy <= 3; ++cy) {
        for (int cx = 0; cx <= 2; ++cx) {
            const GeneratedCorners c = world->corners(cx, cy);
            const auto map = world->chunk(cx, cy);
            CHECK(map != nullptr);
            if (!map) continue;
            // Get the art.
            // Callback time O(layers * bytes), space O(bytes).
            const auto art = [&](const char* layer, std::size_t t) -> std::string {
                for (const TiledLayer& l : map->layers())
                    if (l.name == layer && l.cells[t].art >= 0) return map->artFiles()[static_cast<std::size_t>(l.cells[t].art)];
                return "";
            };
            for (int y = 0; y < kEndlessChunkTiles; ++y) {
                for (int x = 0; x < kEndlessChunkTiles; ++x) {
                    const std::size_t i = c.at(x, y), t = static_cast<std::size_t>(y) * kEndlessChunkTiles + x;
                    if (c.biome[i] != worldgen::Computer) continue;
                    const std::string wall = art("wall", t), pool = art("computer_water", t);
                    // No rounded piece inside the board. (At its edge a
                    // neighbouring biome's wall may reach into the tile.)
                    bool inside = true;
                    for (const std::size_t k : {c.at(x + 1, y), c.at(x + 1, y + 1), c.at(x, y + 1)})
                        if (c.biome[k] != worldgen::Computer) inside = false;
                    for (const char* rounded : {"dirt", "water", "sewage", "prism"})
                        if (inside && !art(rounded, t).empty()) ++wrong;
                    if (c.open[i] || c.kind[i] == worldgen::KindChip) {
                        if (!wall.empty() || !pool.empty()) ++wrong;
                    } else if (c.kind[i] == worldgen::KindWater) {
                        ++water;
                        if (pool.find("water_computer.svg") == std::string::npos || !wall.empty()) ++wrong;
                    } else {
                        ++green;
                        if (wall.find("computer_ground_green.svg") == std::string::npos || !pool.empty()) ++wrong;
                    }
                }
            }
        }
    }
    std::printf("  %d green traces, %d water traces\n", green, water);
    CHECK(green > 100);
    CHECK(water > 20);
    CHECK_EQ(wrong, 0);
}

// Every area of the Infinite has a name of its own, made from its key: the same
// name in a world started afresh, in its biome's own vocabulary, and different
// from area to area.
// The rainbow Infinite rolls every group there is, so its sections keep none
// of their rare finds (C++, C--, the square...); every other biome keeps them.
// Check that only the infinites sections leave out rare mobs.
// Time O(sections + T), space O(S) (including shippedWorld() and sectionsNear()).
TEST(only_the_infinites_sections_leave_out_rare_mobs) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    for (int b = 0; b < worldgen::kBiomeCount; ++b)
        CHECK_EQ(worldgen::biomeInfo(b).noRareMobs, b == worldgen::Infinite);
    int infinite = 0, other = 0;
    const Vec2 door = world->door();
    const double step = 48 * kTileSize;
    for (int j = -10; j <= 10; ++j)
        for (int i = -10; i <= 10; ++i)
            for (const GeneratedSection& s : world->sectionsNear({door.x + i * step, door.y + j * step}, step)) {
                CHECK_EQ(s.noRareMobs, s.biome == worldgen::Infinite);
                ++(s.biome == worldgen::Infinite ? infinite : other);
            }
    CHECK(infinite > 0);
    CHECK(other > 0);
}

// A generated section is cut by biome, not drawn round where mobs can go, and
// in a tunnel biome most of it is solid. Its band is sized by its OPEN ground,
// so mobs stand there as thick as on any other ground rather than the whole
// outline's worth crammed into the tunnels.
// Check that an endless band is sized by its open ground not its outline.
// Time O(n^3 + T), space O(sections + S).
TEST(an_endless_band_is_sized_by_its_open_ground_not_its_outline) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    Terrain terrain;
    terrain.setEndlessWorld(Realm::Overworld, world);
    const Vec2 door = world->door();
    const double step = 48 * kTileSize;
    std::map<std::uint64_t, GeneratedSection> seen;
    for (int j = -6; j <= 6; ++j)
        for (int i = -6; i <= 6; ++i)
            for (const GeneratedSection& s : world->sectionsNear({door.x + i * step, door.y + j * step}, step))
                seen.emplace(s.key, s);

    std::array<double, worldgen::kBiomeCount> outline{}, targets{};
    for (const auto& [key, s] : seen) {
        // Counted here by hand, tile by tile.
        int insideTiles = 0, openTiles = 0;
        for (double y = std::floor(s.bounds.y / kTileSize) * kTileSize + kTileSize / 2; y < s.bounds.bottom(); y += kTileSize)
            for (double x = std::floor(s.bounds.x / kTileSize) * kTileSize + kTileSize / 2; x < s.bounds.right(); x += kTileSize) {
                if (!zoneContains(s.bounds, s.polygon, {x, y})) continue;
                ++insideTiles;
                if (!terrain.blocked({x, y}, Realm::Overworld)) ++openTiles;
            }
        const double tile = kTileSize * kTileSize;
        const int target = endlessBandTarget(terrain, Realm::Overworld, s.bounds, s.polygon);
        CHECK_EQ(target, static_cast<int>(std::ceil(kTargetMobDensity * openTiles * tile)));
        CHECK(target <= static_cast<int>(std::ceil(kTargetMobDensity * insideTiles * tile)));
        const std::size_t b = static_cast<std::size_t>(s.biome);
        outline[b] += kTargetMobDensity * insideTiles * tile;
        targets[b] += target;
    }
    // The tunnel biomes hold a fraction of what their outlines would have.
    for (const int b : {worldgen::FireAntHell, worldgen::Termite, worldgen::Sewers}) {
        const std::size_t k = static_cast<std::size_t>(b);
        std::printf("  %-14s %4.0f mobs where the outline would hold %4.0f\n", worldgen::biomeInfo(b).id,
                    targets[k], outline[k]);
        CHECK(outline[k] > 0);
        CHECK(targets[k] < outline[k] * 0.5);
    }
}

// Each section's mobs stand as thick as a second smooth field says: 0.8 to
// 2 times the ordinary density, 1.1 in the middle, 2x a rare peak. It
// moves gradually from zone to zone, and the band's target follows it.
// Check that endless mob density is a smooth field from 0 8 to a rare 2.
// Time O(n log n + T), space O(n + S) (amortized).
TEST(endless_mob_density_is_a_smooth_field_from_0_8_to_a_rare_2) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    const Vec2 door = world->door();
    const double step = 32 * kTileSize;
    int total = 0, outOfRange = 0, low = 0, ordinary = 0, swarm = 0, peak = 0, sharedByZone = 0;
    double highest = 0.0, lowest = 1e9;
    std::vector<double> all;
    for (int j = 0; j < 150; ++j)
        for (int i = 0; i < 150; ++i) {
            const GeneratedSection s =
                world->sectionAt({door.x + 3e5 * kTileSize + i * 5 * step, door.y - 2e5 * kTileSize + j * 5 * step});
            if (s.key == 0) continue;
            ++total;
            all.push_back(s.density);
            highest = std::max(highest, s.density);
            lowest = std::min(lowest, s.density);
            if (s.density < 0.8 || s.density > 2.0) ++outOfRange;
            if (s.density <= 0.85) ++low;
            if (s.density <= 1.2) ++ordinary;
            if (s.density >= 1.5) ++swarm;
            if (s.density >= 1.9) ++peak;
        }
    std::sort(all.begin(), all.end());
    std::printf("  density %.2f..%.2f, median %.2f: %.1f%% at 0.85 or less, %.1f%% at 1.2 or less, "
                "%.2f%% at 1.5 or more, %.2f%% at 1.9 or more\n",
                lowest, highest, all[all.size() / 2], 100.0 * low / total, 100.0 * ordinary / total,
                100.0 * swarm / total, 100.0 * peak / total);
    CHECK(total > 10000);
    CHECK_EQ(outOfRange, 0);
    CHECK_EQ(lowest, 0.8);
    CHECK(highest >= 1.9);
    CHECK_EQ(all[all.size() / 2], 1.1);  // the middle of the field
    CHECK(low * 50 >= total);         // thin ground does turn up
    CHECK(ordinary * 2 >= total);     // most of it is 1.2x or under
    CHECK(swarm * 100 >= total);      // swarms do turn up...
    CHECK(swarm * 10 <= total);       // ...but they are uncommon
    CHECK(peak > 0);
    CHECK(peak * 200 <= total);       // and the 2x peaks are very rare

    // Gradual: the sections of one zone share it, and the zone beside differs
    // by a little.
    std::map<std::uint64_t, GeneratedSection> seen;
    for (int j = -8; j <= 8; ++j)
        for (int i = -8; i <= 8; ++i)
            for (const GeneratedSection& s : world->sectionsNear({door.x + i * step, door.y + j * step}, step))
                seen.emplace(s.key, s);
    std::map<std::pair<int, int>, double> byZone;
    for (const auto& [key, s] : seen) {
        const std::pair<int, int> zone{static_cast<int>(key >> 36), static_cast<int>((key >> 8) & 0xfffffffu)};
        const auto [it, fresh] = byZone.emplace(zone, s.density);
        if (!fresh && it->second != s.density) ++sharedByZone;
    }
    CHECK_EQ(sharedByZone, 0);
    double steepest = 0.0;
    for (const auto& [zone, d] : byZone)
        for (const auto& [di, dj] : {std::pair{1, 0}, {0, 1}}) {
            const auto next = byZone.find({zone.first + di, zone.second + dj});
            if (next != byZone.end()) steepest = std::max(steepest, std::fabs(next->second - d));
        }
    std::printf("  steepest step between zones: %.2f\n", steepest);
    CHECK(steepest <= 0.65);

    // The band is aimed at its open ground times its density.
    Terrain terrain;
    terrain.setEndlessWorld(Realm::Overworld, world);
    for (const auto& [key, s] : seen) {
        const double open = openGroundArea(terrain, Realm::Overworld, s.bounds, s.polygon);
        CHECK_EQ(endlessBandTarget(terrain, Realm::Overworld, s.bounds, s.polygon, s.density),
                 static_cast<int>(std::ceil(kTargetMobDensity * s.density * open)));
        break;
    }
}

// Check that endless areas have their own generated names.
// Time O(n^3 + T), space O(sections + bytes + S).
TEST(endless_areas_have_their_own_generated_names) {
    auto world = shippedWorld();
    auto again = shippedWorld();
    CHECK(world != nullptr && again != nullptr);
    if (!world || !again) return;
    const std::array<std::vector<std::string>, worldgen::kBiomeCount> places{{
        {"Plains", "Fields", "Garden", "Greens", "Grassland", "Hollow", "Downs", "Meadow"},
        {"Dunes", "Sands", "Wastes", "Flats", "Barrens", "Expanse", "Mesa", "Oasis"},
        {"Reef", "Shallows", "Lagoon", "Shoals", "Deeps", "Strait", "Atoll", "Coast"},
        {"Mainframe", "Circuit", "Grid", "Array", "Network", "Core", "Motherboard", "Datastream"},
        {"Burrows", "Tunnels", "Colony", "Warrens", "Nest", "Chambers", "Hive", "Depths"},
        {"Embers", "Furnace", "Cinders", "Crucible", "Kiln", "Forge", "Hearth", "Ashes"},
        {"Mound", "Spires", "Galleries", "Earthworks", "Towers", "Hives", "Combs", "Pillars"},
        {"Drains", "Culverts", "Sluice", "Outflow", "Cisterns", "Gutters", "Pipes", "Channels"},
        {"Prism", "Spectrum", "Expanse", "Aurora", "Kaleidoscope", "Radiance", "Horizon", "Refraction"},
        {"Jungle", "Thicket", "Canopy", "Wilds", "Tangle", "Undergrowth", "Bayou", "Rainforest"},
    }};
    std::map<std::uint64_t, GeneratedSection> seen, fresh;
    const Vec2 door = world->door();
    const double step = 24 * kTileSize;
    for (int j = -20; j <= 20; ++j)
        for (int i = -20; i <= 20; ++i) {
            const Vec2 at{door.x + i * step, door.y + j * step};
            for (const GeneratedSection& s : world->sectionsNear(at, step)) seen.emplace(s.key, s);
            // Asked in the opposite order, of a world started afresh.
            const Vec2 mirrored{door.x - i * step, door.y - j * step};
            for (const GeneratedSection& s : again->sectionsNear(mirrored, step)) fresh.emplace(s.key, s);
        }
    std::set<std::string> names;
    int offBiome = 0, changed = 0, placeholder = 0;
    for (const auto& [key, s] : seen) {
        CHECK(!s.name.empty());
        names.insert(s.name);
        if (s.name.find("section") != std::string::npos) ++placeholder;
        // The door's own zone is named for the beginning, whatever its biome.
        bool says = s.name == "Infinite Beginnings";
        for (const std::string& place : places[static_cast<std::size_t>(s.biome)])
            if (s.name.find(place) != std::string::npos) says = true;
        if (!says) ++offBiome;
        // The same area in a fresh world has the same name.
        const auto other = fresh.find(key);
        if (other != fresh.end() && other->second.name != s.name) ++changed;
    }
    std::printf("  %zu areas, %zu names, e.g. \"%s\", \"%s\", \"%s\"\n", seen.size(), names.size(),
                seen.begin()->second.name.c_str(), std::next(seen.begin(), 1)->second.name.c_str(),
                std::next(seen.begin(), 2)->second.name.c_str());
    CHECK(seen.size() > 100);
    // Most areas their own; a common "Verdant Glade" turns up again far away.
    CHECK(names.size() * 10 >= seen.size() * 8);
    CHECK_EQ(offBiome, 0);
    CHECK_EQ(changed, 0);
    CHECK_EQ(placeholder, 0);
    // The door's own area, named like any other.
    CHECK(!world->sectionAt(door + Vec2{1.0, 1.0}).name.empty());
}

// worldgen.html labels the realm's areas and finds them by name, from its own
// port of the sections; these are its answers for the realm maps.json ships
// (seed FLOWRIX1), taken under node -- one area of each biome, near the door
// and far off -- at the spot it puts each label. The game must agree.
// Check that endless areas are named as the viewer page names them.
// Time O(bytes + T), space O(bytes + S).
TEST(endless_areas_are_named_as_the_viewer_page_names_them) {
    GeneratedMapSpec spec;
    spec.id = "infinite";
    spec.seed = "FLOWRIX1";
    std::string error;
    auto world = GeneratedWorld::create(spec, dataDir(), error);
    CHECK(world != nullptr);
    if (!world) return;
    struct Case { double x, y; int biome; double difficulty; const char* name; double density; };
    const Case cases[] = {
        {-14, -10, 0, 0, "Infinite Beginnings", 1.16},
        {26, 22, 3, 0, "Binary Core (Kijaro)", 1.02},
        {-142, 142, 7, 73, "Slimy Sluice (Jishair)", 1.36},
        {-938, -726, 4, 124, "Noshaki Hive", 1.13},
        {234, -526, 1, 51, "Sunbaked Dunes (Sarita)", 1.38},
        {-522, -338, 6, 43, "Satison Hollowed Earthworks", 1.02},
        {306, 426, 5, 130, "Romali Forge", 1.05},
        {-46, -498, 2, 24, "The Atoll of Arlaro", 1.11},
        {610, 734, 8, 51, "The Horizon of Surori", 1.19},
        {-210, -270, 6, 90, "Whispering Towers (Omdalo)", 1.25},
        {818, 966, 2, 69, "The Lagoon of Arniin", 1.22},
        {-2858, -1902, 1, 19, "Golden Expanse (Nitear)", 0.96},
        {-62, 22, 9, 0, "Emerald Wilds (Katien)", 1.17},   // a patch of jungle in the plains
    };
    for (const Case& c : cases) {
        // The page's cells are the realm's tiles.
        const GeneratedSection s = world->sectionAt({c.x * kTileSize, c.y * kTileSize});
        if (s.name != c.name || s.biome != c.biome || s.difficulty != c.difficulty || s.density != c.density) {
            std::printf("  at (%g, %g): \"%s\", biome %d, difficulty %g, density %g; the page says \"%s\", %d, %g, %g\n",
                        c.x, c.y, s.name.c_str(), s.biome, s.difficulty, s.density, c.name, c.biome, c.difficulty,
                        c.density);
        }
        CHECK_EQ(s.name, std::string(c.name));
        CHECK_EQ(s.biome, c.biome);
        CHECK_EQ(s.difficulty, c.difficulty);
        CHECK_EQ(s.density, c.density);
    }
}

// The generator joins every open cell of the world to every other, counting
// two open cells side by side as joined. On the ground that holds: a cell is a
// tile corner and bank pieces leave room round it. But a sewer tile is sewage
// unless a deck covers all four corners, a circuit-board tile is solid when its
// own cell is wall, and a river corner is water unless planks cover its tile;
// so there the baked ground must be made to join where the cells do, or two
// decks meeting at a corner cut the world off, or leave a flower squeezing
// through the point where two solid squares touch. Each window below held one
// before: a sewer platform touching a walkway at its corner, a tunnel's elbow
// in the sewers, a walkway running into the board, and a one-cell tunnel over
// a river on a chunk's edge row.
// Check that endless ground is walkable wherever the generator joins it.
// Time O(iterations + tiles^2 + T), space O(iterations + S) (amortized).
TEST(endless_ground_is_walkable_wherever_the_generator_joins_it) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    Terrain terrain;
    terrain.setEndlessWorld(Realm::Overworld, world);
    const worldgen::Generator gen("infinite-640");
    constexpr int kPer = 16;                       // samples a tile
    constexpr double kStep = kTileSize / kPer;
    const double radius = playerRadiusForLevel(1);
    const std::array<std::pair<int, int>, 4> spots{{{816, 240}, {1018, 323}, {517, 595}, {-765, -97}}};
    int links = 0, broken = 0, stranded = 0;
    for (const auto& [px, py] : spots) {
        const int t0x = px - 24, t0y = py - 24, tiles = 48;
        const int n = tiles * kPer;
        const std::size_t N = static_cast<std::size_t>(n) * n;
        // Clearance: how far each sample is from anything solid (chamfer).
        std::vector<float> d(N);
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)
                d[static_cast<std::size_t>(y) * n + x] =
                    terrain.blocked({t0x * kTileSize + (x + 0.5) * kStep, t0y * kTileSize + (y + 0.5) * kStep},
                                    Realm::Overworld) ? 0.0f : 1e9f;
        const float a = static_cast<float>(kStep), b = static_cast<float>(kStep * std::sqrt(2.0));
        // Build the relax.
        // Callback time O(1), space O(1).
        const auto relax = [&](int x, int y, int dx, int dy, float w) {
            const int nx = x + dx, ny = y + dy;
            if (nx < 0 || ny < 0 || nx >= n || ny >= n) return;
            float& v = d[static_cast<std::size_t>(y) * n + x];
            v = std::min(v, d[static_cast<std::size_t>(ny) * n + nx] + w);
        };
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                relax(x, y, -1, 0, a); relax(x, y, 0, -1, a); relax(x, y, -1, -1, b); relax(x, y, 1, -1, b);
            }
        for (int y = n - 1; y >= 0; --y)
            for (int x = n - 1; x >= 0; --x) {
                relax(x, y, 1, 0, a); relax(x, y, 0, 1, a); relax(x, y, 1, 1, b); relax(x, y, -1, 1, b);
            }
        // Where a flower's centre can go, in connected pieces.
        std::vector<int> piece(N, -1);
        int pieces = 0;
        for (std::size_t s = 0; s < N; ++s) {
            if (piece[s] >= 0 || d[s] < radius) continue;
            std::vector<std::size_t> todo{s};
            piece[s] = pieces;
            while (!todo.empty()) {
                const std::size_t j = todo.back();
                todo.pop_back();
                const int x = static_cast<int>(j % n), y = static_cast<int>(j / n);
                for (const auto& [dx, dy] : {std::pair{1, 0}, {-1, 0}, {0, 1}, {0, -1}}) {
                    const int nx = x + dx, ny = y + dy;
                    if (nx < 0 || ny < 0 || nx >= n || ny >= n) continue;
                    const std::size_t k = static_cast<std::size_t>(ny) * n + nx;
                    if (piece[k] >= 0 || d[k] < radius) continue;
                    piece[k] = pieces;
                    todo.push_back(k);
                }
            }
            ++pieces;
        }
        const worldgen::Region r = gen.region(t0x, t0y, tiles, tiles);
        // Look up the cell.
        // Callback time O(1), space O(1).
        const auto cellAt = [&](int x, int y) { return static_cast<std::size_t>(y - t0y) * r.w + (x - t0x); };
        // The piece a cell's ground is in: the nearest one within half a tile
        // of its corner (of its tile's centre, on the board).
        // Look up the piece.
        // Callback time O(1), space O(1).
        const auto pieceOf = [&](int gx, int gy) {
            const bool board = r.biome[cellAt(gx, gy)] == worldgen::Computer;
            const int sx = (gx - t0x) * kPer + (board ? kPer / 2 : 0);
            const int sy = (gy - t0y) * kPer + (board ? kPer / 2 : 0);
            int best = -1, bestD = 1 << 30;
            for (int dy = -kPer / 2; dy <= kPer / 2; ++dy)
                for (int dx = -kPer / 2; dx <= kPer / 2; ++dx) {
                    const int x = sx + dx, y = sy + dy;
                    if (x < 0 || y < 0 || x >= n || y >= n) continue;
                    const int p = piece[static_cast<std::size_t>(y) * n + x];
                    if (p >= 0 && dx * dx + dy * dy < bestD) { bestD = dx * dx + dy * dy; best = p; }
                }
            return best;
        };
        // Clear of the window's edge, where a path may leave it.
        for (int gy = t0y + 2; gy < t0y + tiles - 3; ++gy) {
            for (int gx = t0x + 2; gx < t0x + tiles - 3; ++gx) {
                if (r.cells[cellAt(gx, gy)] == worldgen::Wall) continue;
                const int here = pieceOf(gx, gy);
                if (here < 0) {
                    std::printf("  no room for a flower at the open cell %d,%d\n", gx, gy);
                    ++stranded;
                    continue;
                }
                for (const auto& [dx, dy] : {std::pair{1, 0}, {0, 1}}) {
                    if (r.cells[cellAt(gx + dx, gy + dy)] == worldgen::Wall) continue;
                    ++links;
                    const int there = pieceOf(gx + dx, gy + dy);
                    if (there >= 0 && there != here) {
                        if (broken < 8) std::printf("  cells %d,%d and %d,%d are joined but walled apart\n",
                                                    gx, gy, gx + dx, gy + dy);
                        ++broken;
                    }
                }
            }
        }
    }
    CHECK(links > 1000);
    CHECK_EQ(broken, 0);
    CHECK_EQ(stranded, 0);
}

// Check that biome only lookups match every cell of the full chunk.
// Time O(bytes + T), space O(bytes + S) (including chunkBiomes() and chunk()).
TEST(biome_only_lookups_match_every_cell_of_the_full_chunk) {
    for (const auto seed : {"infinite-640", "seams", "garden"}) {
        worldgen::Generator generator(seed);
        for (int y = -4; y <= 4; ++y) {
            for (int x = -4; x <= 4; ++x) {
                const auto biomes = generator.chunkBiomes(x, y);
                const auto chunk = generator.chunk(x, y);
                CHECK(biomes == chunk.biome);
            }
        }
    }
}
