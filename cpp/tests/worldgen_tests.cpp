// The procedural world (shared/game/worldgen.h) and the endless realm baked out
// of it (shared/game/generated_map.h): the generator is the page's, a chunk
// bakes the same whatever was baked before it and meets its neighbours, every
// wall is a rounded Wang piece, and every section is one rarity -- up to super
// in the Infinite and no further than ultra anywhere else.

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
#include <unordered_map>
#include <vector>

using namespace flix;
using namespace flix::testsupport;

namespace {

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
bool inside(const std::vector<Vec2>& polygon, Vec2 p) {
    bool in = false;
    for (std::size_t i = 0, j = polygon.size() - 1; i < polygon.size(); j = i++) {
        const Vec2& a = polygon[i];
        const Vec2& b = polygon[j];
        if ((a.y > p.y) != (b.y > p.y) && p.x < (b.x - a.x) * (p.y - a.y) / (b.y - a.y) + a.x) in = !in;
    }
    return in;
}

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
TEST(worldgen_matches_the_viewer_page_cell_for_cell) {
    struct Case { const char* seed; int cx; int cy; std::uint32_t print; };
    const Case cases[] = {
        {"organic-world-001", 0, 0, 0xccfc969eu},
        {"organic-world-001", -2, 1, 0xe47d70c9u},
        {"organic-world-001", 4, -5, 0xe79a69e2u},   // computer, desert
        {"infinite-640", -2, 2, 0x94d83b96u},        // the ant nests, the Infinite
        {"infinite-640", 1, 2, 0x46cdf2a6u},         // fire ants, ocean, termites, computer (water)
        {"infinite-640", -2, -2, 0x769f81aeu},       // sewers
        {"infinite-640", -1, -2, 0xf5a536d6u},       // garden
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
    // Past the realm's edge is wall.
    CHECK(terrain.blocked({-10.0, door.y}, Realm::Overworld));
    // Streaming bakes round the point and forgets what is far.
    terrain.streamChunks(Realm::Overworld, {door}, 1, 2, 100);
    CHECK_EQ(terrain.residentChunkCount(Realm::Overworld), 9);
    const Vec2 far{door.x + 40 * kEndlessChunkTiles * kTileSize, door.y};
    terrain.streamChunks(Realm::Overworld, {far}, 1, 2, 100);
    CHECK_EQ(terrain.residentChunkCount(Realm::Overworld), 9);
    // A wall hit far from anywhere streamed in still answers.
    CHECK(terrain.blocked(far, Realm::Overworld) || !terrain.blocked(far, Realm::Overworld));
    CHECK(terrain.residentChunkCount(Realm::Overworld) >= 9);
}

// "Each section has one rarity, up to super in the Infinite": every section
// is a whole tier; the Infinite's run epic..super and reach super; the rest
// stop at ultra; the door's is common; every biome of the page turns up; and
// the sections tile the ground, one over every point.
TEST(endless_sections_are_one_rarity_each_and_only_the_infinite_reaches_super) {
    auto world = shippedWorld();
    CHECK(world != nullptr);
    if (!world) return;
    const Vec2 door = world->door();
    std::unordered_map<std::uint64_t, GeneratedSection> seen;
    const double step = 32 * kTileSize;
    for (int j = -12; j <= 12; ++j)
        for (int i = -12; i <= 12; ++i)
            for (const GeneratedSection& s : world->sectionsNear({door.x + i * step, door.y + j * step}, step))
                seen.emplace(s.key, s);
    std::set<int> biomes;
    int supers = 0, tooHigh = 0, notWhole = 0;
    for (const auto& [key, s] : seen) {
        biomes.insert(s.biome);
        if (std::fabs(tierValueForDifficulty(s.difficulty) - s.tier) > 1e-6) ++notWhole;
        if (s.biome == worldgen::Infinite) {
            if (s.tier < rarityIndex(Rarity::Epic) || s.tier > rarityIndex(Rarity::Super)) ++tooHigh;
            if (s.tier == rarityIndex(Rarity::Super)) ++supers;
        } else if (s.tier > rarityIndex(Rarity::Ultra)) {
            ++tooHigh;
        }
        CHECK(s.polygon.size() >= 4);
    }
    CHECK_EQ(notWhole, 0);
    CHECK_EQ(tooHigh, 0);
    CHECK(supers > 0);
    if (static_cast<int>(biomes.size()) != worldgen::kBiomeCount)
        std::printf("  %d of %d biomes within reach of the door\n", static_cast<int>(biomes.size()),
                    worldgen::kBiomeCount);
    CHECK_EQ(static_cast<int>(biomes.size()), worldgen::kBiomeCount);

    // Nothing about the rarities is distance: a stretch of the world 10^6
    // tiles out spreads over the same tiers the door's neighbourhood does.
    const auto spread = [&](Vec2 middle) {
        std::set<int> ordinary, infinite;
        for (int j = -12; j <= 12; ++j)
            for (int i = -12; i <= 12; ++i)
                for (const GeneratedSection& s : world->sectionsNear({middle.x + i * step, middle.y + j * step}, step))
                    (s.biome == worldgen::Infinite ? infinite : ordinary).insert(s.tier);
        return std::pair{ordinary, infinite};
    };
    const auto farAway = spread({door.x + 1e6 * kTileSize, door.y - 1e6 * kTileSize});
    for (const auto& tiers : {farAway.first}) {
        CHECK(tiers.count(rarityIndex(Rarity::Common)) == 1);
        CHECK(tiers.count(rarityIndex(Rarity::Ultra)) == 1);
        CHECK(*tiers.rbegin() <= rarityIndex(Rarity::Ultra));
    }
    CHECK(farAway.second.count(rarityIndex(Rarity::Super)) == 1);
    CHECK(*farAway.second.begin() >= rarityIndex(Rarity::Epic));
    std::set<int> nearOrdinary;
    for (const auto& [key, s] : seen)
        if (s.biome != worldgen::Infinite) nearOrdinary.insert(s.tier);
    CHECK(nearOrdinary.count(rarityIndex(Rarity::Ultra)) == 1);

    const GeneratedSection atDoor = world->sectionAt(door + Vec2{1.0, 1.0});
    CHECK(atDoor.key != 0);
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
TEST(a_flower_in_the_infinite_is_surrounded_by_its_sections_mobs) {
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
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    World& world = h.server.world();
    Realm realm = Realm::Overworld;
    Vec2 at;
    Query<PlayerTag, Transform> people{world};
    people.each([&](Entity, PlayerTag&, Transform& t) { realm = t.realm; at = t.position; });
    CHECK(h.server.terrain().isEndless(realm));
    if (!h.server.terrain().isEndless(realm)) return;
    h.step(40, {&client});

    int mobs = 0;
    Query<MobTag, Transform> all{world};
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
    for (int k = 0; k < 400 && h.server.terrain().blocked(far, realm); ++k)
        far = {at.x + 300 * kTileSize + (k % 20) * 128.0, at.y + (k / 20) * 128.0};
    CHECK(!h.server.terrain().blocked(far, realm));
    people.each([&](Entity, PlayerTag&, Transform& t) { t.position = far; });
    const auto start = std::chrono::steady_clock::now();
    h.step(40, {&client});
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    int nearFar = 0;
    all.each([&](Entity, MobTag&, Transform& t) {
        if (t.realm == realm && distance(t.position, far) < 60 * kTileSize) ++nearFar;
    });
    std::printf("  %d mobs round the far point; 40 ticks there took %.1f ms\n", nearFar, ms);
    CHECK(nearFar > 0);

    // Long enough for the door's mobs to go back to sleep and its bands to
    // retire; then home again, where the slots they gave up grow it afresh.
    h.step(200, {&client});
    const auto liveNear = [&](Vec2 p) {
        int n = 0;
        all.each([&](Entity, MobTag&, Transform& t) {
            if (t.realm == realm && distance(t.position, p) < 40 * kTileSize) ++n;
        });
        return n;
    };
    CHECK_EQ(liveNear(at), 0);
    people.each([&](Entity, PlayerTag&, Transform& t) { t.position = at; });
    h.step(40, {&client});
    std::printf("  %d mobs round the door again\n", liveNear(at));
    CHECK(liveNear(at) > 0);
}

// The sewers as sewers.tmj builds them: sewage everywhere, walked on only
// over grate decks, each walkway fenced by the grate set's railings -- not
// banks of rounded sewage.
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


// "Completely infinite": no edge anyone will reach. The realm is centred on
// (0, 0), the door beside it, and runs 2^30 tiles (2.7e11 units, decades of
// walking) out on every side, negative as well as positive; out there it is
// the same world: chunks bake, meet and collide as at home.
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
                          Vec2{2.6e11, -2.6e11}, Vec2{-2.6e11, 2.6e11}}) {
        int open = 0;
        for (int j = 0; j < 40; ++j)
            for (int i = 0; i < 40; ++i)
                if (!terrain.blocked({at.x + i * 97.0, at.y + j * 89.0}, Realm::Overworld)) ++open;
        CHECK(open > 0);
        CHECK(!terrain.outside(at, Realm::Overworld));
        CHECK(!world->sectionsNear(at, 32 * kTileSize).empty());
        CHECK(world->sectionAt(at).key != 0);
        // Its chunks bake whole and meet their neighbours.
        const int cx = endlessChunkOf(Terrain::toTileCoord(at.x));
        const int cy = endlessChunkOf(Terrain::toTileCoord(at.y));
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
    // The outermost chunks on every side still bake.
    CHECK(world->chunk(-kEndlessReachChunks, -kEndlessReachChunks) != nullptr);
    CHECK(world->chunk(kEndlessReachChunks - 1, kEndlessReachChunks - 1) != nullptr);
}

// Billions of units from the door, on the negative side too, the client still
// knows to a fraction of a unit where its flower stands -- positions go over
// the wire as doubles -- and the ground there grows mobs as it does at home.
TEST(a_flower_billions_of_units_out_stands_exactly_where_the_server_says) {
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
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    World& world = h.server.world();
    Realm realm = Realm::Overworld;
    Vec2 door;
    Query<PlayerTag, Transform> people{world};
    people.each([&](Entity, PlayerTag&, Transform& t) { realm = t.realm; door = t.position; });

    for (const Vec2 offset : {Vec2{1e10, -4e9}, Vec2{-1e10, 1e10}, Vec2{-2.6e11, -2.6e11}}) {
        Vec2 far = door + offset;
        for (int k = 0; k < 400 && h.server.terrain().blocked(far, realm); ++k)
            far = door + offset + Vec2{(k % 20) * 128.0, (k / 20) * 128.0};
        CHECK(!h.server.terrain().blocked(far, realm));
        far.x += 0.3125;   // a fraction no f32 out here could carry
        people.each([&](Entity, PlayerTag&, Transform& t) { t.position = far; });
        h.step(40, {&client});
        Vec2 server;
        people.each([&](Entity, PlayerTag&, Transform& t) { server = t.position; });
        const Vec2 seen = client.view().self().position;
        CHECK(std::fabs(seen.x - server.x) < 0.05 && std::fabs(seen.y - server.y) < 0.05);
        int mobs = 0;
        Query<MobTag, Transform> all{world};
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

// The Infinite's supers are its stock, as a prestige twin's are: no spawn
// line, no defeat line, and no boss clock to turn one into an eternal or an
// apex -- but, unlike a twin, nothing is rolled a tier up.
TEST(an_infinite_super_is_neither_announced_nor_mourned_nor_upgraded) {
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
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    World& world = h.server.world();
    Realm realm = Realm::Overworld;
    Query<PlayerTag, Transform> people{world};
    people.each([&](Entity, PlayerTag&, Transform& t) { realm = t.realm; });
    CHECK(h.server.terrain().isEndless(realm));
    CHECK(!h.server.worldMaps().isPrestige(realm));
    CHECK(say(h, client, "/admin god on"));

    CHECK(say(h, client, "/admin spawn bee super"));
    CHECK(sawText(client, "Spawned super bee"));
    const std::uint16_t bee = shippedContent().mobIndex("bee");
    std::vector<Entity> supers;
    Query<MobTag, MobType, Transform> mobs{world};
    mobs.each([&](Entity e, MobTag&, MobType& type, Transform& at) {
        if (type.configIndex == bee && type.rarity == Rarity::Super && at.realm == realm) supers.push_back(e);
    });
    CHECK_EQ(supers.size(), std::size_t(1));
    for (const Entity e : supers) {
        if (world.tryGet<Afflictions>(e) == nullptr) world.add<Afflictions>(e, Afflictions{});
        world.tryGet<Afflictions>(e)->poisonStacks.push_back({NULL_ENTITY, 1e12, 1e18});
    }
    CHECK(h.stepUntil({&client}, [&] {
        for (const Entity e : supers)
            if (world.isAlive(e)) return false;
        return true;
    }, 120));

    // Into a super section of the Infinite a while: its supers spawn, every
    // one of them quiet, and none turns out an eternal or an apex.
    GeneratedWorld* endless = h.server.worldMaps().forRealm(realm)->endless();
    Vec2 inside;
    bool found = false;
    for (int ring = 1; ring < 40 && !found; ++ring) {
        for (const GeneratedSection& section :
             endless->sectionsNear(endless->door() + Vec2{ring * 64.0 * kTileSize, 0}, 64 * kTileSize)) {
            if (section.biome != worldgen::Infinite || section.tier != rarityIndex(Rarity::Super)) continue;
            for (double y = section.bounds.y; y < section.bounds.bottom() && !found; y += 97)
                for (double x = section.bounds.x; x < section.bounds.right() && !found; x += 89)
                    if (endless->sectionAt({x, y}).key == section.key &&
                        !h.server.terrain().blocked({x, y}, realm)) {
                        inside = {x, y};
                        found = true;
                    }
            if (found) break;
        }
    }
    CHECK(found);
    people.each([&](Entity, PlayerTag&, Transform& t) { t.position = inside; });
    h.step(300, {&client});
    int stock = 0, loud = 0, eternal = 0;
    mobs.each([&](Entity e, MobTag&, MobType& type, Transform& at) {
        if (at.realm != realm) return;
        if (type.rarity == Rarity::Super) {
            ++stock;
            if (!world.has<QuietBoss>(e)) ++loud;
        }
        if (rarityIndex(type.rarity) > rarityIndex(Rarity::Super)) ++eternal;
    });
    std::printf("  %d supers in the Infinite's super section\n", stock);
    CHECK(stock > 0);
    CHECK_EQ(loud, 0);
    CHECK_EQ(eternal, 0);
    CHECK(!sawText(client, "Super Bee has spawned!"));
    CHECK(!sawText(client, "Super Bee has been defeated"));
}


// The page draws a tunnel through a river of the plains or the desert as a
// bridge; the game lays planks there on a negate_collision layer over the
// river, which runs on under them. Every plank is walkable and dry, the river
// is drawn beneath, and each run of planks reaches dry land -- a crossing that
// stops short would leave the river to swim.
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
TEST(endless_areas_have_their_own_generated_names) {
    auto world = shippedWorld();
    auto again = shippedWorld();
    CHECK(world != nullptr && again != nullptr);
    if (!world || !again) return;
    const std::array<std::vector<std::string>, worldgen::kBiomeCount> places{{
        {"Meadow", "Fields", "Glade", "Greens", "Pastures", "Hollow", "Downs", "Lea"},
        {"Dunes", "Sands", "Wastes", "Flats", "Barrens", "Expanse", "Mesa", "Oasis"},
        {"Reef", "Shallows", "Lagoon", "Shoals", "Deeps", "Strait", "Atoll", "Coast"},
        {"Mainframe", "Circuit", "Grid", "Array", "Network", "Core", "Motherboard", "Datastream"},
        {"Burrows", "Tunnels", "Colony", "Warrens", "Nest", "Chambers", "Hive", "Depths"},
        {"Embers", "Furnace", "Cinders", "Crucible", "Kiln", "Forge", "Hearth", "Ashes"},
        {"Mound", "Spires", "Galleries", "Earthworks", "Towers", "Hives", "Combs", "Pillars"},
        {"Drains", "Culverts", "Sluice", "Outflow", "Cisterns", "Gutters", "Pipes", "Channels"},
        {"Prism", "Spectrum", "Expanse", "Aurora", "Kaleidoscope", "Radiance", "Horizon", "Refraction"},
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
        bool says = false;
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
        const auto cellAt = [&](int x, int y) { return static_cast<std::size_t>(y - t0y) * r.w + (x - t0x); };
        // The piece a cell's ground is in: the nearest one within half a tile
        // of its corner (of its tile's centre, on the board).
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
