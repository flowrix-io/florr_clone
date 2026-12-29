// NPCs, and the first two with a service: the oracle and the trader.
//
// An NPC is a mob's config standing in the world without being a mob
// (shared/game/npc.h). These hold the whole chain to account: the map places
// one, its pool never moves -- a friendly one refuses every hit, a hostile one
// like the target dummy takes them all and loses nothing -- it watches whoever
// walks up, it is streamed as its own kind and drawn with the mob's plate and
// an invulnerable bar, an admin can still spawn the same creature as an enemy,
// and the oracle's service, a guaranteed craft at a fixed price, is charged
// exactly that price and is refused to anyone not standing at it. The trader's,
// one petal for one coin of its tier once a day, is held to the same.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"
#include "shared/ecs/components/replication.h"
#include "shared/game/casino.h"
#include "shared/game/shop.h"

#include <algorithm>
#include <set>
#include <cmath>
#include <string>
#include <vector>

#include "client/camera.h"
#include "client/render/sprites.h"
#include "client/render/world_renderer.h"
#include "client/ui/theme.h"
#include "client/world_view.h"
#include "fixture_content.h"
#include "server/db.h"
#include "server/systems/combat.h"
#include "server/systems/movement.h"
#include "server/systems/npcs.h"
#include "server_harness.h"
#include "shared/game/map_elements.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

/// An account joinAs() below can log in: every one here shares its password.
/// (seedStack, awaitProfile, bodyNamed, onlyPlayer and sawText are the harness's
/// own, in server_harness.h.)
/// Set up the account.
/// Time O(bytes * log records), space O(bytes).
void seedAccount(const std::string& path, const std::string& username, bool admin = false) {
    seedUser(path, username, "password7", admin);
}

/// Where the fixture's oracle stands: a cell and a half east of the one-cell
/// door, so a flower put down anywhere in the door is inside the server's
/// reach of it without starting on top of it.
constexpr double kOracleX = kTileSize * 3.5;
constexpr double kOracleY = kTileSize * 2.5;

/// A 24x24 walled field: one small door, and whatever `npcs` the test names.
/// Get the NPC world.
/// Time O(T), space O(S) (including fixtureMap() and fixtureDoor()).
std::string npcWorld(const std::string& name, const std::string& npcs) {
    const double cell = kTileSize;
    const std::string map =
        fixtureMap(24, 24, fixtureDoor("meadow", "Meadow", cell * 2, cell * 2, cell, cell, true, 0.0),
                   std::string(), std::string(), {}, {}, {}, npcs);
    return stageDataDir(name, {{"meadow", map}});
}

// Get the oracle world.
// Time O(T), space O(S) (including npcWorld() and fixtureNpc()).
std::string oracleWorld(const std::string& name) {
    return npcWorld(name, fixtureNpc(kOracleX, kOracleY, "oracle", "epic"));
}

/// The NPC standing in `world` that wears mob `id`, or NULL_ENTITY.
/// Get the NPC wearing.
/// Time O(entities * bytes), space O(bytes).
Entity npcWearing(World& world, const char* id) {
    Entity found = NULL_ENTITY;
    Query<NpcTag, Npc> npcs{world};
    // Find the matching NPC.
    // Callback time O(bytes), space O(bytes).
    npcs.each([&](Entity e, NpcTag&, Npc& npc) {
        if (npc.configIndex == content().mobIndex(id)) found = e;
    });
    return found;
}

/// Steps until every petal `flower` has equipped is out. A new flower's ring
/// arrives a couple of seconds after it does, and a test that starts counting
/// hits before then is counting the wait.
/// Wait for the ring.
/// Time O(items + T), space O(items + S) (including stepUntil()).
bool awaitRing(Harness& h, const std::vector<NetClient*>& clients, World& world, Entity flower) {
    // Check whether the count matches.
    // Callback time O(1), space O(1).
    return h.stepUntil(clients, [&] {
        const Loadout& loadout = world.get<Loadout>(flower);
        std::size_t equipped = 0;
        for (const LoadoutSlot& slot : loadout.slots) equipped += slot.empty() ? 0 : 1;
        return equipped > 0 && loadout.spawned.size() >= equipped;
    }, 200);
}

/// One full turn of the ring and a little over: every petal passes a given
/// point once, which is as many hits as a ring of petals that each break on
/// their first touch can land.
constexpr int kOneRingTurnTicks = static_cast<int>(kTau / kPetalSpinRate * net::kTicksPerSecond) + 15;

/// Where `flower` stands to sweep its ring through `npc` without touching it:
/// just off the NPC's skin, on its west side. The ring orbits wider than the
/// flower's own body, so from here the petals pass through the NPC while the
/// body stays clear of a hostile one's bite -- a flower parked on the ring's
/// own radius is flush against the dummy, and is bitten to death in seconds.
/// Get the ring only.
/// Time O(1), space O(1).
Vec2 ringOnly(World& world, Entity npc, Entity flower) {
    const double standoff = world.get<Body>(npc).radius + world.get<Body>(flower).radius + 8.0;
    return world.get<Transform>(npc).position - Vec2{standoff, 0.0};
}

/// Stands the one flower just clear of the NPC wearing `id`, wherever its
/// cruise has taken it, and lets a tick pass so the server has it there. The
/// oracle does not hold still any more, so "at the oracle" is a place that has
/// to be looked up at the moment it is needed.
/// Set up the stand beside.
/// Time O(n^2), space O(bytes + S).
void standBeside(Harness& h, NetClient& client, const char* id) {
    World& world = h.server.world();
    const Entity npc = npcWearing(world, id);
    const Entity player = onlyPlayer(world);
    if (npc == NULL_ENTITY || player == NULL_ENTITY) return;
    const Vec2 at = world.get<Transform>(npc).position;
    world.get<Transform>(player).position = at + Vec2{world.get<Body>(npc).radius + 60.0, 0.0};
    h.step(1, {&client});
}

/// Logs `name` in and puts it in the world, waiting for both.
/// Join the game as the selected player.
/// Time O(bytes + T), space O(bytes + S).
bool joinAs(Harness& h, NetClient& client, const char* name) {
    if (!connectClient(h, client)) return false;
    client.requestLogin(name, "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; })) {
        return false;
    }
    client.joinGame(1920, 1080, {}, name);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                       200);
}

// Find the NPCs in the selected area.
// Time O(entities), space O(1).
std::vector<Entity> npcsIn(World& world) {
    std::vector<Entity> out;
    Query<NpcTag> npcs{world};
    // Collect matching NPCs.
    // Callback time O(1), space O(1) (amortized).
    npcs.each([&](Entity e, NpcTag&) { out.push_back(e); });
    return out;
}

/// Waits for the oracle's answer and hands it back with `pending` cleared, as
/// the panel reads it.
/// Wait for the oracle.
/// Time O(T), space O(S) (including stepUntil()).
bool awaitOracle(Harness& h, NetClient& client, OracleOutcome& out) {
    // Check the pending result.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.oracleOutcome().pending; }, 200)) return false;
    out = client.oracleOutcome();
    client.oracleOutcome().pending = false;
    return true;
}

// Make sure the shipped game data is loaded.
// Time O(T), space O(S) (including loadContent() and dataDir()).
bool ensureShippedContent() {
    std::string error;
    return loadContent(dataDir(), error);
}

} // namespace

// ---------------------------------------------------------------------------
// The price list and the content
// ---------------------------------------------------------------------------

// Check that the oracle charges the stated price for every tier.
// Time O(1), space O(1).
TEST(the_oracle_charges_the_stated_price_for_every_tier) {
    // The design's own numbers, tier by tier -- "unusual" is this game's
    // uncommon. Apex and universal cost nothing because nothing crafts out of
    // either.
    const int expected[] = {7, 11, 19, 34, 65, 128, 253, 506, 1012, 0, 0, 0};
    static_assert(sizeof(expected) / sizeof(expected[0]) == kRarityCount);
    for (int i = 0; i < kRarityCount; ++i) {
        CHECK_EQ(oracleCraftCost(static_cast<Rarity>(i)), expected[i]);
    }
}

// Check that the shipped oracle is a mob that offers a service.
// Time O(items + bytes + T), space O(bytes + S).
TEST(the_shipped_oracle_is_a_mob_that_offers_a_service) {
    CHECK(ensureShippedContent());
    const std::uint16_t oracle = content().mobIndex("oracle");
    CHECK(oracle != kInvalidIndex);
    if (oracle == kInvalidIndex) return;
    const MobConfig& config = content().mob(oracle);
    CHECK(config.npc.present);
    CHECK(config.npc.service == NpcService::Oracle);
    CHECK(config.npc.team == Team::Players);
    // Drawn by code, not a document: the reference art is a 12-frame capture
    // whose eye has to move.
    CHECK_EQ(config.image, std::string("$oracle"));
    // Never grown by the ground: an oracle in the world is one a map, an
    // admin or a hatched egg put there. Its egg does drop (data/mobs.json).
    CHECK(!config.noEggDrop);
    CHECK(!content().mobStats(oracle, Rarity::Common).ambient);
    // The target dummy is another NPC: on the hostiles' side, so a flower
    // can hit it, and offering nothing but that. The trader is the third, the
    // titan, assembler, Hel, Mr. Bee and the Bounty Keeper complete the NPC
    // roster.
    // Nothing else in the shipped content is an NPC by accident.
    const std::uint16_t dummy = content().mobIndex("target_dummy");
    CHECK(dummy != kInvalidIndex);
    if (dummy != kInvalidIndex) {
        CHECK(content().mob(dummy).npc.present);
        CHECK(content().mob(dummy).npc.team == Team::Hostiles);
        CHECK(content().mob(dummy).npc.service == NpcService::None);
    }
    const std::uint16_t trader = content().mobIndex("trader");
    const std::uint16_t titan = content().mobIndex("titan");
    const std::uint16_t assembler = content().mobIndex("assembler");
    const std::uint16_t casino = content().mobIndex("hel_casino");
    const std::uint16_t market = content().mobIndex("mr_bee");
    const std::uint16_t keeper = content().mobIndex("bounty_keeper");
    for (std::uint16_t i = 0; i < content().mobCount(); ++i) {
        if (i == oracle || i == dummy || i == trader || i == titan || i == assembler || i == casino || i == market ||
            i == keeper) continue;
        CHECK(!content().mob(i).npc.present);
    }
}

// Check that an NPC block is read and its unknowns are reported.
// Time O(bytes + T), space O(bytes + S).
TEST(an_npc_block_is_read_and_its_unknowns_are_reported) {
    ContentRegistry registry;
    std::string error;
    // A service or a side this build does not know is SAID, and read as the
    // default -- the mob is still an NPC, so a map that places one still gets
    // something standing there. A block that is not an object is no NPC.
    const std::string mobs = R"({
        "seer": { "name": "Seer", "health": 10, "npc": { "service": "oracle" } },
        "fake": { "name": "Fake", "health": 10, "npc": { "service": "banker" } },
        "post": { "name": "Post", "health": 10, "npc": { "team": "hostile" } },
        "odd": { "name": "Odd", "health": 10, "npc": { "team": "pirates" } },
        "flat": { "name": "Flat", "health": 10, "npc": "oracle" },
        "wild": { "name": "Wild", "health": 10 }
    })";
    const std::string petals = R"({ "basic": { "name": "Basic" } })";
    const std::string dir = tempDir("florr-npc-config-" + std::to_string(::getpid()));
    CHECK(test::loadFixtureContent(registry, dir, mobs, petals, error));
    // Get the spec.
    // Callback time O(bytes), space O(bytes).
    const auto spec = [&](const char* id) { return registry.mob(registry.mobIndex(id)).npc; };
    CHECK(spec("seer").present);
    CHECK(spec("seer").service == NpcService::Oracle);
    CHECK(spec("seer").team == Team::Players);
    CHECK(spec("fake").present);
    CHECK(spec("fake").service == NpcService::None);
    CHECK(spec("post").present);
    CHECK(spec("post").team == Team::Hostiles);
    CHECK(spec("odd").present);
    CHECK(spec("odd").team == Team::Players);
    CHECK(!spec("flat").present);
    CHECK(!spec("wild").present);
    // Check whether a warning was issued.
    // Callback time O(n^3), space O(1).
    const auto warned = [&](const char* needle) {
        for (const std::string& line : registry.warnings()) {
            if (line.find(needle) != std::string::npos) return true;
        }
        return false;
    };
    CHECK(warned("banker"));
    CHECK(warned("pirates"));
    CHECK(warned("npc is"));
    removeDataDir(dir);
}

// ---------------------------------------------------------------------------
// The map
// ---------------------------------------------------------------------------

// Check that an NPC object is a point naming its mob and tier.
// Time O(elements * bytes + T), space O(bytes + S).
TEST(an_npc_object_is_a_point_naming_its_mob_and_tier) {
    CHECK(ensureShippedContent());
    // Tiled is where an author types "Epic", so the tier is read case-blind;
    // an object naming no mob is dropped rather than placed as nothing.
    const std::string dir = npcWorld("npc-map", fixtureNpc(700.0, 900.0, "oracle", "Epic") + "," +
                                                    fixtureNpc(300.0, 300.0, "", "rare"));
    if (dir.empty()) { CHECK(false); return; }
    MapData map;
    std::string error;
    CHECK(map.loadTiled(dir + "/meadow.tmj", error));
    int npcs = 0;
    for (const MapElement& element : map.elements()) {
        if (element.kind != MapElementKind::Npc) continue;
        ++npcs;
        CHECK_EQ(element.npcId, std::string("oracle"));
        CHECK(element.npcRarity == Rarity::Epic);
        CHECK_NEAR(element.bounds.x, 700.0, 1e-6);
        CHECK_NEAR(element.bounds.y, 900.0, 1e-6);
    }
    CHECK_EQ(npcs, 1);
    removeDataDir(dir);
}

// Check that a site that names no NPC is reported and left empty.
// Time O(bytes + T), space O(bytes + S).
TEST(a_site_that_names_no_npc_is_reported_and_left_empty) {
    CHECK(ensureShippedContent());
    // A mob that offers nothing, and a mob that does not exist: both are
    // typos for an NPC someone meant, and both say so.
    const std::string dir = npcWorld(
        "npc-sites", fixtureNpc(700.0, 700.0, "oracle", "common") + "," +
                         fixtureNpc(900.0, 700.0, "bee", "common") + "," +
                         fixtureNpc(1100.0, 700.0, "not_a_mob", "common"));
    if (dir.empty()) { CHECK(false); return; }
    MapData map;
    std::string error;
    CHECK(map.loadTiled(dir + "/meadow.tmj", error));
    WorldMaps maps;
    maps.adoptSingle(std::move(map));

    NpcSystem npcs;
    std::vector<std::string> warnings;
    npcs.loadSites(maps, content(), warnings);
    CHECK_EQ(npcs.sites().size(), std::size_t(1));
    CHECK_EQ(warnings.size(), std::size_t(2));
    if (!npcs.sites().empty()) {
        CHECK_EQ(npcs.sites()[0].mobIndex, content().mobIndex("oracle"));
    }
    removeDataDir(dir);
}

// Check that an NPC object classed with its layers name is read.
// Time O(elements * bytes + T), space O(bytes + S).
TEST(an_npc_object_classed_with_its_layers_name_is_read) {
    CHECK(ensureShippedContent());
    // "npcs" on the "npcs" layer is what the jungle's author typed, and every
    // dummy on it was dropped for not saying "npc". The layer's name is as
    // plain a statement of kind as the singular; another layer's kind is not.
    std::string layerNamed = fixtureNpc(700.0, 900.0, "target_dummy", "rare");
    std::string otherKind = fixtureNpc(300.0, 300.0, "oracle", "common");
    const std::string npcClass = "\"type\": \"npc\"";
    layerNamed.replace(layerNamed.find(npcClass), npcClass.size(), "\"type\": \"npcs\"");
    otherKind.replace(otherKind.find(npcClass), npcClass.size(), "\"type\": \"spawn\"");
    const std::string dir = npcWorld("npc-layer-class", layerNamed + "," + otherKind);
    if (dir.empty()) { CHECK(false); return; }
    MapData map;
    std::string error;
    CHECK(map.loadTiled(dir + "/meadow.tmj", error));
    int npcs = 0;
    for (const MapElement& element : map.elements()) {
        if (element.kind != MapElementKind::Npc) continue;
        ++npcs;
        CHECK_EQ(element.npcId, std::string("target_dummy"));
        CHECK(element.npcRarity == Rarity::Rare);
    }
    CHECK_EQ(npcs, 1);
    removeDataDir(dir);
}

// Check that the shipped jungle stands its target dummies.
// Time O(maps + sites + T), space O(S).
TEST(the_shipped_jungle_stands_its_target_dummies) {
    CHECK(ensureShippedContent());
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(dataDir(), &terrain, error));
    Realm jungle = Realm::Overworld;
    bool found = false;
    for (std::size_t slot = 0; slot < maps.maps().size(); ++slot) {
        if (maps.maps()[slot].id() != "jungle") continue;
        jungle = maps.maps()[slot].realm();
        found = true;
    }
    CHECK(found);
    NpcSystem npcs;
    std::vector<std::string> warnings;
    npcs.loadSites(maps, content(), warnings);
    int dummies = 0;
    for (const NpcSystem::Site& site : npcs.sites()) {
        if (site.realm != jungle || site.mobIndex != content().mobIndex("target_dummy")) continue;
        ++dummies;
    }
    // One plot per tier, common to apex. Whatever the count becomes, zero is
    // the bug: a whole layer dropped on the class of its objects.
    CHECK(dummies > 0);
    CHECK_EQ(dummies, kLadderRarityCount);
}

// Check that the shipped oracle stands on open ground where it was drawn.
// Time O(sites + T), space O(S).
TEST(the_shipped_oracle_stands_on_open_ground_where_it_was_drawn) {
    // The one place a petal is crafted up, so the shipped world has to hold an
    // oracle a flower can walk up to. WHICH map it stands on is the author's
    // call -- it was drawn in the garden first and has since moved to the
    // ocean -- so the realm is not pinned: whichever map draws it, it is a map
    // of the catalogue, and the oracle stands on open ground in it.
    CHECK(ensureShippedContent());
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(dataDir(), &terrain, error));
    NpcSystem npcs;
    std::vector<std::string> warnings;
    npcs.loadSites(maps, content(), warnings);
    CHECK(warnings.empty());
    int oracles = 0;
    for (const NpcSystem::Site& site : npcs.sites()) {
        if (content().mob(site.mobIndex).npc.service != NpcService::Oracle) continue;
        ++oracles;
        CHECK(maps.forRealm(site.realm) != nullptr);
        // Standing where it was drawn: a centre pushed out of a wall would be
        // somewhere its author did not put it. An NPC meets walls as a point.
        const Vec2 placed = terrain.resolveCircle(site.position, kMobWallRadius, site.realm);
        CHECK_NEAR(placed.x, site.position.x, 1e-6);
        CHECK_NEAR(placed.y, site.position.y, 1e-6);
        CHECK(!terrain.blocked(site.position, site.realm));
    }
    CHECK(oracles >= 1);
}

// Check that an NPC meets walls with its centre not its body.
// Time O(rows + T), space O(S).
TEST(an_npc_meets_walls_with_its_centre_not_its_body) {
    CHECK(ensureShippedContent());
    Terrain terrain;
    for (int ty = 0; ty < terrain.tileRows(); ++ty) terrain.setTile(10, ty, Tile::Solid);
    const double face = 10.0 * kTileSize;
    World world;
    NpcSystem npcs;
    const std::uint16_t oracle = content().mobIndex("oracle");

    // A big one, so a body-sized standoff would be unmistakable: drawn with
    // its centre just short of the wall, it stands exactly there.
    const Entity beside = npcs.spawnNpc(world, terrain, content(), oracle, Rarity::Mythic,
                                        {face - 5.0, 5000.0}, Realm::Overworld, 0.0);
    CHECK(world.get<Body>(beside).radius > 100.0);
    CHECK_NEAR(world.get<Transform>(beside).position.x, face - 5.0, 1e-9);

    // Drawn inside the wall: out to the face, not a body's width back from it.
    const Entity inside = npcs.spawnNpc(world, terrain, content(), oracle, Rarity::Mythic,
                                        {face + 20.0, 6000.0}, Realm::Overworld, 0.0);
    const Vec2 at = world.get<Transform>(inside).position;
    CHECK(!terrain.blocked(at, Realm::Overworld));
    CHECK(at.x <= face - kMobWallRadius + 1e-6);
    CHECK(at.x > face - 1.0);
}

// Check that a target dummy NPC shrinks with its tier like a band fixture.
// Time O(T), space O(S) (including ensureShippedContent() and mobIndex()).
TEST(a_target_dummy_npc_shrinks_with_its_tier_like_a_band_fixture) {
    // The dummy a map places as an NPC is the same practice target a band
    // plants: a common one is a common mob's size, an eternal one three
    // quarters of a wild eternal. An NPC that skipped the ramp stood a third
    // bigger than its band twin at eternal.
    CHECK(ensureShippedContent());
    Terrain terrain;
    World world;
    NpcSystem npcs;
    const std::uint16_t dummy = content().mobIndex("target_dummy");
    const std::uint16_t oracle = content().mobIndex("oracle");
    // Look up the radius.
    // Callback time O(T), space O(S) (including spawnNpc()).
    const auto radiusOf = [&](std::uint16_t mob, Rarity rarity, double x) {
        const Entity e = npcs.spawnNpc(world, terrain, content(), mob, rarity, {x, 5000.0},
                                       Realm::Overworld, 0.0);
        return world.get<Body>(e).radius;
    };
    CHECK_NEAR(radiusOf(dummy, Rarity::Common, 2000.0),
               content().mobStats(dummy, Rarity::Common).radius, 1e-9);
    CHECK_NEAR(radiusOf(dummy, Rarity::Eternal, 4000.0),
               content().mobStats(dummy, Rarity::Eternal).radius * 0.75, 1e-9);
    // Only the fixture shrinks: an oracle stands at its mob's full size.
    CHECK_NEAR(radiusOf(oracle, Rarity::Eternal, 6000.0),
               content().mobStats(oracle, Rarity::Eternal).radius, 1e-9);
}

// Check that a cruising NPC flies up to a wall with its centre.
// Time O(rows + T), space O(S).
TEST(a_cruising_npc_flies_up_to_a_wall_with_its_centre) {
    // The oracle cruises on a leash about its home. Homed beside a wall, its
    // flight takes it against the wall, and it is the CENTRE that stops there:
    // measured from the body it could never come nearer than its radius.
    CHECK(ensureShippedContent());
    Terrain terrain;
    for (int ty = 0; ty < terrain.tileRows(); ++ty) terrain.setTile(10, ty, Tile::Solid);
    const double face = 10.0 * kTileSize;
    World world;
    NpcSystem npcs;
    const Entity oracle = npcs.spawnNpc(world, terrain, content(), content().mobIndex("oracle"),
                                        Rarity::Common, {face - 60.0, 5000.0},
                                        Realm::Overworld, 0.0);
    CHECK(world.get<Npc>(oracle).cruises);
    const double radius = world.get<Body>(oracle).radius;

    double now = 0.0;
    double closest = 1e30;
    int inside = 0;
    for (int i = 0; i < 3000; ++i) {
        npcs.run(world, terrain, content(), {}, now);
        now += net::kTickSeconds * 1000.0;
        const Vec2 at = world.get<Transform>(oracle).position;
        if (terrain.blocked(at, Realm::Overworld) || at.x >= face) ++inside;
        closest = std::min(closest, face - at.x);
    }
    CHECK_EQ(inside, 0);
    CHECK(closest < radius * 0.5);
}

// ---------------------------------------------------------------------------
// In the world
// ---------------------------------------------------------------------------

// Check that the map places a friendly oracle whose pool never moves.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_map_places_a_friendly_oracle_whose_pool_never_moves) {
    const std::string dir = oracleWorld("npc-place");
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("npc-place", [](const std::string& path) { seedAccount(path, "seer"); }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(joinAs(h, client, "seer"));
    h.step(5, {&client});

    World& world = h.server.world();
    const std::vector<Entity> npcs = npcsIn(world);
    CHECK_EQ(npcs.size(), std::size_t(1));
    if (npcs.size() != 1) { removeDataDir(dir); return; }
    const Entity oracle = npcs[0];

    const Npc& npc = world.get<Npc>(oracle);
    CHECK(npc.service == NpcService::Oracle);
    CHECK(npc.rarity == Rarity::Epic);
    // Its home is the map's mark, and its cruise keeps it about there.
    CHECK_NEAR(npc.home.x, kOracleX, 1e-6);
    CHECK_NEAR(npc.home.y, kOracleY, 1e-6);
    CHECK(npc.cruises);
    CHECK(distance(world.get<Transform>(oracle).position, npc.home) < kNpcLeashRadius);
    // On the players' side, wearing its mob's pool at its tier -- the one its
    // plate is drawn over -- full.
    CHECK(world.get<Faction>(oracle).team == Team::Players);
    CHECK(world.has<Health>(oracle));
    const MobStats stats = content().mobStats(content().mobIndex("oracle"), Rarity::Epic);
    CHECK_NEAR(world.get<Health>(oracle).max, stats.health, 1e-9);
    CHECK_NEAR(world.get<Health>(oracle).current, stats.health, 1e-9);
    // Not a mob: nothing that hunts, farms or recycles mobs can see it.
    CHECK(!world.has<MobTag>(oracle));
    CHECK(!world.has<MobType>(oracle));
    CHECK(!world.has<MobAi>(oracle));
    CHECK(!world.has<Motion>(oracle));

    // Streamed as its own kind, wearing the oracle's config.
    // Check the state of the entity.
    // Callback time O(entities * bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] {
        for (const auto& entry : client.view().entities()) {
            if (entry.second.kind == net::EntityKind::Npc &&
                entry.second.typeIndex == content().mobIndex("oracle")) {
                return true;
            }
        }
        return false;
    }, 60));
    removeDataDir(dir);
}

// Check that an NPC that stands turns to look at the flower beside it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_npc_that_stands_turns_to_look_at_the_flower_beside_it) {
    // The dummy stands still, so it is the one that watches: walked round to
    // the far side of it, the facing follows the flower.
    const double dummyX = kTileSize * 8.0;
    const double dummyY = kTileSize * 8.0;
    const std::string dir =
        npcWorld("npc-look", fixtureNpc(dummyX, dummyY, "target_dummy", "common"));
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("npc-look", [](const std::string& path) { seedAccount(path, "seer"); }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(joinAs(h, client, "seer"));
    h.step(3, {&client});
    World& world = h.server.world();
    const Entity dummy = npcWearing(world, "target_dummy");
    const Entity player = onlyPlayer(world);
    if (dummy == NULL_ENTITY || player == NULL_ENTITY) { CHECK(false); removeDataDir(dir); return; }

    for (const Vec2 at : {Vec2{dummyX, dummyY + 300.0}, Vec2{dummyX - 300.0, dummyY},
                          Vec2{dummyX + 300.0, dummyY - 10.0}}) {
        world.get<Transform>(player).position = at;
        h.step(2, {&client});
        const Transform& self = world.get<Transform>(dummy);
        const Vec2 flower = world.get<Transform>(player).position;
        const double toward = (flower - self.position).angle();
        CHECK(std::fabs(angleDelta(self.angle, toward)) < 0.05);
    }
    removeDataDir(dir);
}

// Check that the oracle looks where it is flying even with a flower beside it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_oracle_looks_where_it_is_flying_even_with_a_flower_beside_it) {
    // The oracle cruises, and its eye is on where it is going: a flower
    // standing right next to it does not turn its head.
    const std::string dir = oracleWorld("npc-look-fly");
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("npc-look-fly", [](const std::string& path) { seedAccount(path, "seer"); }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(joinAs(h, client, "seer"));
    h.step(3, {&client});
    World& world = h.server.world();
    const Entity oracle = npcWearing(world, "oracle");
    const Entity player = onlyPlayer(world);
    if (oracle == NULL_ENTITY || player == NULL_ENTITY) { CHECK(false); removeDataDir(dir); return; }

    int checked = 0;
    for (int i = 0; i < 120; ++i) {
        // Kept right beside it, on the side it is NOT flying toward, so a head
        // that turned to the flower would be pointing the wrong way.
        const Transform& at = world.get<Transform>(oracle);
        const double side = at.angle + kPi * 0.5;
        world.get<Transform>(player).position =
            at.position + Vec2::fromAngle(side, world.get<Body>(oracle).radius + 60.0);
        const Vec2 before = at.position;
        h.step(1, {&client});
        const Transform& after = world.get<Transform>(oracle);
        const Vec2 step = after.position - before;
        if (step.lengthSq() < 1e-6) continue;
        CHECK_NEAR(angleDelta(after.angle, step.angle()), 0.0, 1e-9);
        ++checked;
    }
    CHECK(checked > 60);
    removeDataDir(dir);
}

// Check that an NPC pool never moves whatever lands on it.
// Time O(T), space O(S) (including World() and applyDamage()).
TEST(an_npc_pool_never_moves_whatever_lands_on_it) {
    // The one rule the damage path adds, asked of the damage path itself: a
    // hit on an NPC LANDS -- it is not refused, it reports what it was worth
    // -- and nothing comes off, not even a blow worth ten times the pool.
    World world;
    CombatSystem combat;
    // Find the player's body.
    // Callback time O(1), space O(1).
    const auto body = [&](Team team, double health) {
        const Entity e = world.create();
        world.add<Transform>(e, Transform{{0.0, 0.0}, 0.0});
        world.add<Body>(e, Body{20.0, 1.0});
        world.add<Health>(e, Health{health, health, 0.0, 0.0});
        world.add<Faction>(e, Faction{team, false});
        return e;
    };
    const Entity flower = body(Team::Players, 100.0);
    world.add<PlayerTag>(flower);
    const Entity dummy = body(Team::Hostiles, 100.0);
    world.add<NpcTag>(dummy);
    // The control: the same body as a mob loses what it is hit for.
    const Entity mob = body(Team::Hostiles, 100.0);
    world.add<MobTag>(mob);

    const DamageResult hit = combat.applyDamage(world, dummy, flower, 40.0, 1000.0);
    CHECK(!hit.refused);
    CHECK_NEAR(hit.applied, 40.0, 1e-9);
    CHECK_NEAR(world.get<Health>(dummy).current, 100.0, 1e-9);
    CHECK(world.get<Health>(dummy).flashUntilMillis > 1000.0);

    const DamageResult overkill = combat.applyDamage(world, dummy, flower, 1000.0, 2000.0);
    CHECK(!overkill.refused);
    CHECK(!overkill.killed);
    CHECK_NEAR(world.get<Health>(dummy).current, 100.0, 1e-9);
    CHECK(!world.has<Dead>(dummy));

    combat.applyDamage(world, mob, flower, 40.0, 1000.0);
    CHECK_NEAR(world.get<Health>(mob).current, 60.0, 1e-9);
}

// Check that a friendly NPC refuses the hit its team would allow.
// Time O(T), space O(S) (including canHit() and applyDamage()).
TEST(a_friendly_npc_refuses_the_hit_its_team_would_allow) {
    // Team rules already keep a flower's petals off the oracle. What they do
    // NOT keep off it is the other side: a mob wandering through it is a
    // hostile body touching a player-side one. That hit is refused, where the
    // same body without the tag -- a summon, say -- takes it.
    World world;
    CombatSystem combat;
    // Find the player's body.
    // Callback time O(1), space O(1).
    const auto body = [&](Team team) {
        const Entity e = world.create();
        world.add<Transform>(e, Transform{{0.0, 0.0}, 0.0});
        world.add<Body>(e, Body{20.0, 1.0});
        world.add<Health>(e, Health{100.0, 100.0, 0.0, 0.0});
        world.add<Faction>(e, Faction{team, false});
        return e;
    };
    const Entity mob = body(Team::Hostiles);
    world.add<MobTag>(mob);
    const Entity oracle = body(Team::Players);
    world.add<NpcTag>(oracle);
    const Entity summon = body(Team::Players);

    CHECK(!CombatSystem::canHit(world, oracle, mob, 1000.0));
    const DamageResult refused = combat.applyDamage(world, oracle, mob, 30.0, 1000.0);
    CHECK(refused.refused);
    CHECK_EQ(world.get<Health>(oracle).flashUntilMillis, 0.0);

    CHECK(CombatSystem::canHit(world, summon, mob, 1000.0));
    CHECK(!combat.applyDamage(world, summon, mob, 30.0, 1000.0).refused);
}

// Check that a hostile NPC takes every hit and a friendly one refuses them.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_hostile_npc_takes_every_hit_and_a_friendly_one_refuses_them) {
    // The dummy stands on the hostiles' side, so a flower's ring hits it:
    // every hit flashes it and is numbered for the DPS readout, and its pool
    // stays full. The oracle, beside it, is on the players' side, and the same
    // ring passing through it lands nothing at all.
    const double dummyX = kTileSize * 8.0;
    const double oracleX = kTileSize * 14.0;
    const double y = kTileSize * 8.0;
    const std::string dir = npcWorld("npc-hits", fixtureNpc(dummyX, y, "target_dummy", "common") +
                                                    "," + fixtureNpc(oracleX, y, "oracle", "common"));
    Harness h("npc-hits", {}, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    // A registered account, so it wears the starter ring of five basics.
    NetClient client;
    CHECK(loginNew(h, client, "hitter", "password7"));
    client.joinGame(1920, 1080, {}, "hitter");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                      200));
    h.step(3, {&client});
    World& world = h.server.world();
    const Entity dummy = npcWearing(world, "target_dummy");
    const Entity oracle = npcWearing(world, "oracle");
    const Entity player = onlyPlayer(world);
    if (dummy == NULL_ENTITY || oracle == NULL_ENTITY || player == NULL_ENTITY) {
        CHECK(false);
        removeDataDir(dir);
        return;
    }
    CHECK(world.get<Faction>(dummy).team == Team::Hostiles);
    const std::uint32_t dummyId = world.get<NetId>(dummy).value;
    const std::uint32_t oracleId = world.get<NetId>(oracle).value;
    const double dummyMax = world.get<Health>(dummy).max;
    const double oracleMax = world.get<Health>(oracle).max;

    // Each NPC in turn sits on the ring's orbit, so the five petals sweep
    // straight through it.
    CHECK(awaitRing(h, {&client}, world, player));
    // Set up the stand beside.
    // Callback time O(n^2), space O(S) (including step()).
    const auto standBeside = [&](Entity npc) {
        client.view().events().clear();
        for (int i = 0; i < kOneRingTurnTicks; ++i) {
            world.get<Transform>(player).position = ringOnly(world, npc, player);
            h.step(1, {&client});
        }
    };
    // Get the numbered.
    // Callback time O(events), space O(1).
    const auto numbered = [&](std::uint32_t netId) {
        int count = 0;
        for (const ViewEvent& event : client.view().events()) {
            if (event.kind == net::EventKind::Damage && event.netId == netId && event.amount > 0) {
                ++count;
            }
        }
        return count;
    };

    standBeside(dummy);
    CHECK(numbered(dummyId) > 3);
    CHECK(world.get<Health>(dummy).flashUntilMillis > 0.0);
    CHECK_NEAR(world.get<Health>(dummy).current, dummyMax, 1e-9);
    CHECK(!world.has<Dead>(dummy));

    standBeside(oracle);
    CHECK_EQ(numbered(oracleId), 0);
    CHECK_EQ(world.get<Health>(oracle).flashUntilMillis, 0.0);
    CHECK_NEAR(world.get<Health>(oracle).current, oracleMax, 1e-9);
    removeDataDir(dir);
}

// Check that a hostile NPC bites the flower touching it and breaks the petals striking it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_hostile_npc_bites_the_flower_touching_it_and_breaks_the_petals_striking_it) {
    // The dummy hits back with its mob's body, as the TypeScript build's dummy
    // -- an ordinary mob -- always did: a flower pressed against it is bumped and
    // bitten, and a ring sweeping through it pays for every hit and breaks.
    // The oracle beside it, on the players' side, does neither.
    const double dummyX = kTileSize * 8.0;
    const double oracleX = kTileSize * 14.0;
    const double y = kTileSize * 8.0;
    const std::string dir = npcWorld("npc-bites", fixtureNpc(dummyX, y, "target_dummy", "common") +
                                                     "," + fixtureNpc(oracleX, y, "oracle", "common"));
    Harness h("npc-bites", {}, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(loginNew(h, client, "bitten", "password7"));
    client.joinGame(1920, 1080, {}, "bitten");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                      200));
    h.step(3, {&client});
    World& world = h.server.world();
    const Entity dummy = npcWearing(world, "target_dummy");
    const Entity oracle = npcWearing(world, "oracle");
    const Entity player = onlyPlayer(world);
    if (dummy == NULL_ENTITY || oracle == NULL_ENTITY || player == NULL_ENTITY) {
        CHECK(false);
        removeDataDir(dir);
        return;
    }
    CHECK(world.has<ContactDamage>(dummy));
    CHECK(!world.has<ContactDamage>(oracle));

    // The ring on the dummy: some petal breaks.
    CHECK(awaitRing(h, {&client}, world, player));
    bool broke = false;
    for (int i = 0; i < kOneRingTurnTicks && !broke; ++i) {
        world.get<Transform>(player).position = ringOnly(world, dummy, player);
        h.step(1, {&client});
        for (const LoadoutSlot& slot : world.get<Loadout>(player).slots) broke |= slot.broken;
    }
    CHECK(broke);

    // The flower against it -- flush, which is as close as it can ever get --
    // with its spawn shield dropped: bitten, and shoved off.
    // Push the body against the obstacle.
    // Callback time O(ticks * (clients + stepCost)), space O(S) (including step()).
    const auto pressAgainst = [&](Entity npc) {
        // Copied out: the step below may relocate the flower's row.
        const double max = world.get<Health>(player).max;
        world.get<Health>(player).current = max;
        world.get<Health>(player).invulnerableUntilMillis = 0.0;
        world.get<Health>(player).hitCooldownUntilMillis = 0.0;
        const Vec2 at = world.get<Transform>(npc).position;
        const double reach = world.get<Body>(npc).radius + world.get<Body>(player).radius;
        world.get<Transform>(player).position = at - Vec2{reach - 3.0, 0.0};
        h.step(1, {&client});
        return max - world.get<Health>(player).current;
    };
    const double dummyBite = pressAgainst(dummy);
    CHECK(dummyBite > 0.0);
    // The bounce is velocity (gardn's), so the flower slides clear over the
    // next few ticks rather than being put there in the one it was bitten in.
    h.step(15, {&client});
    CHECK(distance(world.get<Transform>(player).position, world.get<Transform>(dummy).position) >
          world.get<Body>(dummy).radius + world.get<Body>(player).radius + 10.0);

    CHECK_NEAR(pressAgainst(oracle), 0.0, 1e-9);
    removeDataDir(dir);
}

// Check that a dummy counts a hit as yours only on your own wire.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dummy_counts_a_hit_as_yours_only_on_your_own_wire) {
    // Two flowers, one dummy, one of them hitting it. The hitter's snapshots
    // mark every number on the dummy as theirs; the watcher is sent the same
    // numbers, none of them marked -- so the watcher's DPS readout stays at
    // zero while the hitter's climbs.
    const double dummyX = kTileSize * 8.0;
    const double y = kTileSize * 8.0;
    const std::string dir =
        npcWorld("npc-dps-owner", fixtureNpc(dummyX, y, "target_dummy", "common"));
    Harness h("npc-dps-owner", {}, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient hitter, watcher;
    CHECK(loginNew(h, hitter, "hitter", "password7"));
    CHECK(loginNew(h, watcher, "watcher", "password7"));
    hitter.joinGame(1920, 1080, {}, "hitter");
    watcher.joinGame(1920, 1080, {}, "watcher");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&hitter, &watcher}, [&] {
        return hitter.status() == NetClient::Status::Playing &&
               watcher.status() == NetClient::Status::Playing;
    }, 200));
    h.step(3, {&hitter, &watcher});
    World& world = h.server.world();
    const Entity dummy = npcWearing(world, "target_dummy");
    Entity hitterBody = NULL_ENTITY;
    Entity watcherBody = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> bodies{world};
    // Find the player by account.
    // Callback time O(1), space O(1).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.username == "hitter") hitterBody = e;
        if (account.username == "watcher") watcherBody = e;
    });
    if (dummy == NULL_ENTITY || hitterBody == NULL_ENTITY || watcherBody == NULL_ENTITY) {
        CHECK(false);
        removeDataDir(dir);
        return;
    }
    const std::uint32_t dummyId = world.get<NetId>(dummy).value;

    CHECK(awaitRing(h, {&hitter, &watcher}, world, hitterBody));
    hitter.view().events().clear();
    watcher.view().events().clear();
    for (int i = 0; i < kOneRingTurnTicks; ++i) {
        world.get<Transform>(hitterBody).position = ringOnly(world, dummy, hitterBody);
        // Well clear of the dummy and of the hitter's ring, well inside view.
        world.get<Transform>(watcherBody).position = Vec2{dummyX + 700.0, y};
        h.step(1, {&hitter, &watcher});
    }
    // Count the matches.
    // Callback time O(events), space O(1).
    const auto count = [&](NetClient& client, bool mine) {
        int n = 0;
        for (const ViewEvent& event : client.view().events()) {
            if (event.kind != net::EventKind::Damage || event.netId != dummyId) continue;
            if (((event.flag & net::DamageByViewer) != 0) == mine) ++n;
        }
        return n;
    };
    CHECK(count(hitter, true) > 3);
    CHECK_EQ(count(hitter, false), 0);
    CHECK(count(watcher, false) > 3);
    CHECK_EQ(count(watcher, true), 0);
    removeDataDir(dir);
}

// Check that a flower cannot walk through an NPC.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_cannot_walk_through_an_npc) {
    // The dummy stands still, which makes it the clean case: a flower put down
    // on its centre, and one pressing into its side, both end the tick just
    // clear of its body -- and the dummy is where it was.
    const double dummyX = kTileSize * 8.0;
    const double y = kTileSize * 8.0;
    const std::string dir =
        npcWorld("npc-solid", fixtureNpc(dummyX, y, "target_dummy", "common"));
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("npc-solid", [](const std::string& path) { seedAccount(path, "seer"); }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(joinAs(h, client, "seer"));
    h.step(3, {&client});
    World& world = h.server.world();
    const Entity dummy = npcWearing(world, "target_dummy");
    const Entity player = onlyPlayer(world);
    if (dummy == NULL_ENTITY || player == NULL_ENTITY) {
        CHECK(false);
        removeDataDir(dir);
        return;
    }
    CHECK(!world.get<Npc>(dummy).cruises);
    const Vec2 home = world.get<Transform>(dummy).position;
    const double reach = world.get<Body>(dummy).radius + world.get<Body>(player).radius;

    for (const Vec2 start : {home, home + Vec2{-reach * 0.5, 3.0}, home + Vec2{0.0, reach - 2.0}}) {
        world.get<Transform>(player).position = start;
        h.step(1, {&client});
        const Vec2 after = world.get<Transform>(player).position;
        CHECK(distance(after, home) >= reach - 1e-6);
        // Out the near side, not through to the far one.
        if (start.x != home.x || start.y != home.y) {
            CHECK((after - home).x * (start - home).x + (after - home).y * (start - home).y > 0.0);
        }
    }
    CHECK_NEAR(world.get<Transform>(dummy).position.x, home.x, 1e-9);
    CHECK_NEAR(world.get<Transform>(dummy).position.y, home.y, 1e-9);
    removeDataDir(dir);
}

// Check that the oracle cruises about its home like a bee.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_oracle_cruises_about_its_home_like_a_bee) {
    const std::string dir = oracleWorld("npc-cruise");
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("npc-cruise", [](const std::string& path) { seedAccount(path, "seer"); }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(joinAs(h, client, "seer"));
    h.step(2, {&client});
    World& world = h.server.world();
    const Entity oracle = npcWearing(world, "oracle");
    const Entity player = onlyPlayer(world);
    if (oracle == NULL_ENTITY || player == NULL_ENTITY) { CHECK(false); removeDataDir(dir); return; }
    CHECK(world.get<Npc>(oracle).cruises);
    const Vec2 home = world.get<Npc>(oracle).home;

    // Nobody near: the flower is parked across the field, far out of its watch.
    const Vec2 away{kTileSize * 20.0, kTileSize * 20.0};
    double travelled = 0.0;
    double farthest = 0.0;
    Vec2 last = world.get<Transform>(oracle).position;
    for (int i = 0; i < 900; ++i) {
        world.get<Transform>(player).position = away;
        const Vec2 previous = world.get<Transform>(oracle).position;
        h.step(1, {&client});
        const Transform& at = world.get<Transform>(oracle);
        travelled += distance(at.position, last);
        last = at.position;
        farthest = std::max(farthest, distance(at.position, home));
        // A cruiser looks along the step it just took.
        if (distance(at.position, previous) > 1e-6) {
            CHECK_NEAR(angleDelta(at.angle, (at.position - previous).angle()), 0.0, 1e-9);
        }
    }
    // It really does fly -- thirty seconds of cruising covers ground -- and it
    // never strays much past its leash: the turn back is a curve, not a wall.
    CHECK(travelled > 300.0);
    CHECK(farthest < kNpcLeashRadius + 200.0);
    removeDataDir(dir);
}

// Check that an NPC the map placed comes back and killall leaves it alone.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_npc_the_map_placed_comes_back_and_killall_leaves_it_alone) {
    const std::string dir = oracleWorld("npc-return");
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("npc-return", [](const std::string& path) { seedAccount(path, "boss", true); },
              dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(joinAs(h, client, "boss"));
    h.step(3, {&client});
    World& world = h.server.world();
    CHECK_EQ(npcsIn(world).size(), std::size_t(1));

    // Wild mobs are cleared; the NPC is not a wild mob.
    client.sendChat("/admin killall");
    h.step(4, {&client});
    CHECK_EQ(npcsIn(world).size(), std::size_t(1));

    // Clearing the NPCs is honoured -- and the map's own is back on the tick
    // after, because it is part of the map.
    const Entity before = npcsIn(world)[0];
    client.sendChat("/admin clear_npcs");
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        const std::vector<Entity> now = npcsIn(world);
        return now.size() == 1 && now[0] != before;
    }, 30));
    removeDataDir(dir);
}

// Check that spawn makes the oracle an enemy and spawn NPC puts down any mob.
// Time O(setup + ticks * tickCost), space O(state).
TEST(spawn_makes_the_oracle_an_enemy_and_spawn_npc_puts_down_any_mob) {
    const std::string dir = oracleWorld("npc-admin");
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("npc-admin", [](const std::string& path) { seedAccount(path, "boss", true); },
              dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(joinAs(h, client, "boss"));
    h.step(3, {&client});
    World& world = h.server.world();
    const std::uint16_t oracle = content().mobIndex("oracle");

    // `spawn` is the ENEMY: an ordinary mob wearing the oracle's config, on
    // the hostile team, thinking like any other. Put down across the field,
    // well outside its aggro range: a rare one bites hard enough to put the
    // admin on the death card before the next command.
    client.sendChat("/admin spawn oracle rare 4000 4000");
    // Check the matching mob.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        bool found = false;
        Query<MobTag, MobType> mobs{world};
        // Find the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, MobType& type) {
            if (type.configIndex != oracle) return;
            found = type.rarity == Rarity::Rare && world.get<Faction>(e).team == Team::Hostiles &&
                    world.has<MobAi>(e) && world.has<Health>(e) && !world.has<Npc>(e);
        });
        return found;
    }, 30));

    // `spawn_npc` is the FRIEND, where the admin stands.
    const std::size_t npcsBefore = npcsIn(world).size();
    client.sendChat("/admin spawn_npc oracle legendary");
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return npcsIn(world).size() == npcsBefore + 1; }, 30));
    bool placed = false;
    for (const Entity e : npcsIn(world)) {
        if (world.get<Npc>(e).rarity == Rarity::Legendary) placed = true;
    }
    CHECK(placed);

    // The target dummy is an NPC too, on its own side.
    client.sendChat("/admin spawn_npc target_dummy");
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return npcsIn(world).size() == npcsBefore + 2; }, 30));
    const Entity dummy = npcWearing(world, "target_dummy");
    CHECK(dummy != NULL_ENTITY && world.get<Faction>(dummy).team == Team::Hostiles);

    // ANY mob can be one. A bee has no `npc` block, so it stands as an empty
    // block would have it: the players' side, offering nothing, touching
    // nobody.
    const std::uint16_t bee = content().mobIndex("bee");
    // Get the bee NPC.
    // Callback time O(entities), space O(1).
    const auto beeNpc = [&](Team team) {
        Entity found = NULL_ENTITY;
        for (const Entity e : npcsIn(world)) {
            if (world.get<Npc>(e).configIndex == bee && world.get<Faction>(e).team == team) found = e;
        }
        return found;
    };
    client.sendChat("/admin spawn_npc bee");
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return npcsIn(world).size() == npcsBefore + 3; }, 30));
    const Entity friendlyBee = beeNpc(Team::Players);
    CHECK(friendlyBee != NULL_ENTITY);
    if (friendlyBee != NULL_ENTITY) {
        CHECK(world.get<Npc>(friendlyBee).service == NpcService::None);
        CHECK(!world.has<ContactDamage>(friendlyBee));
    }

    // A side typed after it -- before or after the tier -- overrides that,
    // and a hostile one bites with its mob's body.
    client.sendChat("/admin spawn_npc bee hostile rare");
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return npcsIn(world).size() == npcsBefore + 4; }, 30));
    const Entity hostileBee = beeNpc(Team::Hostiles);
    CHECK(hostileBee != NULL_ENTITY);
    if (hostileBee != NULL_ENTITY) {
        CHECK(world.get<Npc>(hostileBee).rarity == Rarity::Rare);
        CHECK(world.has<ContactDamage>(hostileBee));
        CHECK(!world.has<MobTag>(hostileBee));
    }

    // A word that is neither a tier nor a side places nothing.
    client.sendChat("/admin spawn_npc bee sideways");
    h.step(10, {&client});
    CHECK_EQ(npcsIn(world).size(), npcsBefore + 4);
    removeDataDir(dir);
}

// ---------------------------------------------------------------------------
// The service
// ---------------------------------------------------------------------------

// Capture the same structured result the Node host would sign.
static auto captureCraft(Json& result) {
    return [&](ServerConfig& config) {
        config.webhookMask = [] { return 2; };
        config.publishWebhook = [&](const std::string& type, const std::string& data) {
            CHECK_EQ(type, "craft.result");
            CHECK(result.isNull());
            result = Json::parseOrNull(data);
        };
    };
}

// Check that an oracle craft is certain and costs exactly its price.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_oracle_craft_is_certain_and_costs_exactly_its_price) {
    Json event;
    const std::string dir = oracleWorld("oracle-craft");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("oracle-craft", [](const std::string& path) {
        seedAccount(path, "seer");
        seedStack(path, "seer", "petal_rose", Rarity::Common, 20);
    }, dir, 0, captureCraft(event));
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t rose = content().petalIndex("rose");
    if (rose == kInvalidIndex) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(joinAs(h, client, "seer"));
    h.step(3, {&client});
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Common) == 20u;
    }));
    CHECK_EQ(client.oracleCooldownRemainingMillis(), 0.0);

    // The daily gift is already claimed, so only the Oracle can change the stack.
    CHECK(client.dailyStreak().known);
    CHECK(!client.dailyStreak().newDay);
    OracleOutcome outcome;
    standBeside(h, client, "oracle");
    client.requestOracleCraft(rose, Rarity::Common);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.crafted, 1);
    CHECK_EQ(outcome.spent, 7u);
    CHECK(outcome.rarity == Rarity::Uncommon);
    CHECK_EQ(event["method"].asString(), "oracle");
    CHECK_EQ(event["inputs"].size(), std::size_t(1));
    for (const auto& input : event["inputs"].items()) CHECK_EQ(input["count"].asInt(), 7);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Common) == 13u &&
               p.stackCount(rose, Rarity::Uncommon) == 1u;
    }));
    removeDataDir(dir);
}

// Check that the oracle refuses a short stack and apex and neither starts the wait.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_oracle_refuses_a_short_stack_and_apex_and_neither_starts_the_wait) {
    const std::string dir = oracleWorld("oracle-refuse");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("oracle-refuse", [](const std::string& path) {
        seedAccount(path, "seer");
        seedStack(path, "seer", "petal_rose", Rarity::Common, 6);
        seedStack(path, "seer", "petal_rose", Rarity::Uncommon, 11);
        seedStack(path, "seer", "petal_rose", Rarity::Apex, 3000);
        seedStack(path, "seer", "petal_rose", Rarity::Universal, 3000);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t rose = content().petalIndex("rose");

    NetClient client;
    CHECK(joinAs(h, client, "seer"));
    h.step(3, {&client});

    OracleOutcome outcome;
    // Six is not seven: all or nothing, never a part. Standing at the oracle
    // each time, so every refusal is for its own reason and not for reach.
    standBeside(h, client, "oracle");
    client.requestOracleCraft(rose, Rarity::Common);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(!outcome.success);
    CHECK_EQ(outcome.spent, 0u);
    // Nothing crafts out of apex, however many are offered.
    standBeside(h, client, "oracle");
    client.requestOracleCraft(rose, Rarity::Apex);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(!outcome.success);
    // Nor out of universal, which is only ever given.
    standBeside(h, client, "oracle");
    client.requestOracleCraft(rose, Rarity::Universal);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(!outcome.success);

    h.step(5, {&client});
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Common), 6u);
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Apex), 3000u);
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Universal), 3000u);
    CHECK_EQ(client.oracleCooldownRemainingMillis(), 0.0);

    // A refusal is not a craft: the wait has not started, and a craft the
    // stack CAN pay for still goes through.
    standBeside(h, client, "oracle");
    client.requestOracleCraft(rose, Rarity::Uncommon);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(outcome.success);
    removeDataDir(dir);
}

// Check that the oracle serves only a flower standing at it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_oracle_serves_only_a_flower_standing_at_it) {
    const std::string dir = oracleWorld("oracle-far");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("oracle-far", [](const std::string& path) {
        seedAccount(path, "seer");
        seedStack(path, "seer", "petal_rose", Rarity::Common, 20);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t rose = content().petalIndex("rose");

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("seer", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));

    // On the title screen there is no body to be standing anywhere.
    OracleOutcome outcome;
    client.requestOracleCraft(rose, Rarity::Common);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(!outcome.success);

    client.joinGame(1920, 1080, {}, "seer");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                      200));
    h.step(3, {&client});
    World& world = h.server.world();
    const Entity player = onlyPlayer(world);
    if (player == NULL_ENTITY) { CHECK(false); removeDataDir(dir); return; }
    const double radius =
        content().mobStats(content().mobIndex("oracle"), Rarity::Epic).radius;

    // Just outside what the server allows -- the reach and its slack, from the
    // oracle's skin, wherever it has cruised to -- is refused...
    const Entity oracle = npcWearing(world, "oracle");
    if (oracle == NULL_ENTITY) { CHECK(false); removeDataDir(dir); return; }
    Vec2 at = world.get<Transform>(oracle).position;
    world.get<Transform>(player).position =
        Vec2{at.x + radius + kNpcServiceReach + kNpcServiceSlack + 40.0, at.y};
    h.step(1, {&client});
    client.requestOracleCraft(rose, Rarity::Common);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(!outcome.success);
    CHECK(outcome.reason.find("far") != std::string::npos);

    // ...and just inside it is served, slack included: the client measured a
    // drawn position a snapshot old, and that must not cost the player.
    at = world.get<Transform>(oracle).position;
    world.get<Transform>(player).position =
        Vec2{at.x + radius + kNpcServiceReach + kNpcServiceSlack - 40.0, at.y};
    h.step(1, {&client});
    client.requestOracleCraft(rose, Rarity::Common);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(outcome.success);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Common) == 13u &&
               p.stackCount(rose, Rarity::Uncommon) == 1u;
    }));
    removeDataDir(dir);
}

// Check that a super bought from the oracle is announced.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_super_bought_from_the_oracle_is_announced) {
    const std::string dir = oracleWorld("oracle-announce");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("oracle-announce", [](const std::string& path) {
        seedAccount(path, "seer");
        seedStack(path, "seer", "petal_rose", Rarity::Ultra, 253);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t rose = content().petalIndex("rose");

    NetClient client;
    CHECK(joinAs(h, client, "seer"));
    h.step(3, {&client});
    const std::size_t chatBefore = client.chat().size();

    OracleOutcome outcome;
    standBeside(h, client, "oracle");
    client.requestOracleCraft(rose, Rarity::Ultra);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(outcome.success);
    CHECK(outcome.rarity == Rarity::Super);
    // Check whether the test should keep running.
    // Callback time O(items * bytes), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        for (std::size_t i = chatBefore; i < client.chat().size(); ++i) {
            if (client.chat()[i].text.find("has been crafted by") != std::string::npos) return true;
        }
        return false;
    }, 60));
    removeDataDir(dir);
}

// ---------------------------------------------------------------------------
// The wait between crafts
// ---------------------------------------------------------------------------

// Check that the wait is said in whole minutes rounded up.
// Time O(bytes), space O(bytes).
TEST(the_wait_is_said_in_whole_minutes_rounded_up) {
    // The reference's own sentence. Rounded up, so a wait of seconds reads as
    // a minute and never as zero.
    CHECK_EQ(oracleCooldownText(27.0 * 60000.0),
             std::string("You'll be able to craft again in 27 minutes"));
    CHECK_EQ(oracleCooldownText(26.2 * 60000.0),
             std::string("You'll be able to craft again in 27 minutes"));
    CHECK_EQ(oracleCooldownText(kOracleCooldownMillis),
             std::string("You'll be able to craft again in 30 minutes"));
    CHECK_EQ(oracleCooldownText(60000.0), std::string("You'll be able to craft again in 1 minute"));
    CHECK_EQ(oracleCooldownText(1.0), std::string("You'll be able to craft again in 1 minute"));
}

// Check that the oracle grants one craft every thirty minutes.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_oracle_grants_one_craft_every_thirty_minutes) {
    const std::string dir = oracleWorld("oracle-wait");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("oracle-wait", [](const std::string& path) {
        seedAccount(path, "seer");
        seedStack(path, "seer", "petal_rose", Rarity::Common, 20);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t rose = content().petalIndex("rose");

    NetClient client;
    CHECK(joinAs(h, client, "seer"));
    h.step(3, {&client});

    OracleOutcome outcome;
    standBeside(h, client, "oracle");
    client.requestOracleCraft(rose, Rarity::Common);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(outcome.success);

    // The craft started the half hour, and the profile that followed it says
    // so -- which is what turns the panel's line red.
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Uncommon) == 1u;
    }));
    const double wait = client.oracleCooldownRemainingMillis();
    CHECK(wait > kOracleCooldownMillis - 60000.0);
    CHECK(wait <= kOracleCooldownMillis);

    // The next one is refused in the panel's own words, and costs nothing.
    standBeside(h, client, "oracle");
    client.requestOracleCraft(rose, Rarity::Common);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(!outcome.success);
    CHECK_EQ(outcome.reason, std::string("You'll be able to craft again in 30 minutes"));
    h.step(5, {&client});
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Common), 13u);
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Uncommon), 1u);

    removeDataDir(dir);
}

// Check that the oracle wait is the accounts across a relog and ends on the server clock.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_oracle_wait_is_the_accounts_across_a_relog_and_ends_on_the_server_clock) {
    const std::string dir = oracleWorld("oracle-wait-kept");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("oracle-wait-kept", [](const std::string& path) {
        seedAccount(path, "seer");
        seedStack(path, "seer", "petal_rose", Rarity::Common, 30);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t rose = content().petalIndex("rose");

    {
        NetClient client;
        CHECK(joinAs(h, client, "seer"));
        h.step(3, {&client});
        OracleOutcome outcome;
        standBeside(h, client, "oracle");
        client.requestOracleCraft(rose, Rarity::Common);
        CHECK(awaitOracle(h, client, outcome));
        CHECK(outcome.success);
        client.disconnect();
        h.step(10, {});
    }

    // A new connection is the same account, so the wait came with it: the
    // join's profile already carries it, and the craft is refused.
    NetClient client;
    CHECK(joinAs(h, client, "seer"));
    h.step(3, {&client});
    CHECK(client.oracleCooldownRemainingMillis() > kOracleCooldownMillis - 60000.0);
    OracleOutcome outcome;
    standBeside(h, client, "oracle");
    client.requestOracleCraft(rose, Rarity::Common);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(!outcome.success);

    // The wait is measured on the server's own tick clock, so moving that
    // clock is the whole of "half an hour later". A minute and a half short,
    // what is left rounds up to two...
    h.clock += kOracleCooldownMillis - 90000.0;
    h.step(3, {&client});
    standBeside(h, client, "oracle");
    client.requestOracleCraft(rose, Rarity::Common);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(!outcome.success);
    CHECK_EQ(outcome.reason, std::string("You'll be able to craft again in 2 minutes"));

    // ...and past it, the oracle serves again.
    h.clock += 120000.0;
    h.step(3, {&client});
    standBeside(h, client, "oracle");
    client.requestOracleCraft(rose, Rarity::Common);
    CHECK(awaitOracle(h, client, outcome));
    CHECK(outcome.success);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Uncommon) == 2u;
    }));
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Common), 16u);
    removeDataDir(dir);
}

// ---------------------------------------------------------------------------
// The trader
// ---------------------------------------------------------------------------

namespace {

/// With petals of its own beside the shipped ones: a trinket the trader takes,
/// a keepsake marked untradable, and the coin it pays in, marked untradable as
/// the trade needs it to be. Which shipped petals are tradable is the
/// author's to change; that the flag is the rule is the trader's.
/// Get the trader world.
/// Time O(bytes + T), space O(bytes + S).
std::string traderWorld(const std::string& name) {
    const std::string dir = npcWorld(name, fixtureNpc(kOracleX, kOracleY, "trader", "common"));
    if (dir.empty()) return dir;
    if (!addPetals(dir, R"JSON({
        "trinket": {"name": "Trinket", "health": 10, "damage": 10, "size": 1, "cooldown": 2500,
          "count": 1},
        "keepsake": {"name": "Keepsake", "health": 10, "damage": 10, "size": 1, "cooldown": 2500,
          "count": 1, "tradable": false},
        "coin": {"name": "Coin", "health": 10, "damage": 15, "size": 1, "cooldown": 2500,
          "count": 1, "tradable": false}
    })JSON")) {
        removeDataDir(dir);
        return std::string();
    }
    return dir;
}

/// Waits for the trader's answer and hands it back with `pending` cleared, as
/// the panel reads it.
/// Wait for the trade.
/// Time O(T), space O(S) (including stepUntil()).
bool awaitTrade(Harness& h, NetClient& client, TradeOutcome& out) {
    // Check the latest trade update.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.tradeOutcome().pending; }, 200)) return false;
    out = client.tradeOutcome();
    client.tradeOutcome().pending = false;
    return true;
}

constexpr double kHourMillis = 60.0 * 60.0 * 1000.0;

} // namespace

// Check that the trader wait is said in whole hours rounded down then in minutes.
// Time O(bytes), space O(bytes).
TEST(the_trader_wait_is_said_in_whole_hours_rounded_down_then_in_minutes) {
    // The reference says 23 the moment a trade is made: whole hours, down.
    CHECK_EQ(traderCooldownText(kTraderCooldownMillis - 1000.0),
             std::string("You'll be able to trade again in 23 hours"));
    CHECK_EQ(traderCooldownText(kTraderCooldownMillis),
             std::string("You'll be able to trade again in 24 hours"));
    CHECK_EQ(traderCooldownText(1.5 * kHourMillis),
             std::string("You'll be able to trade again in 1 hour"));
    // Under an hour there is no whole hour to say: minutes, rounded up, and
    // never zero.
    CHECK_EQ(traderCooldownText(30.0 * 60000.0),
             std::string("You'll be able to trade again in 30 minutes"));
    CHECK_EQ(traderCooldownText(29.2 * 60000.0),
             std::string("You'll be able to trade again in 30 minutes"));
    CHECK_EQ(traderCooldownText(1.0), std::string("You'll be able to trade again in 1 minute"));
}

// Check that the shipped trader stands in the desert.
// Time O(n + T), space O(bytes + S).
TEST(the_shipped_trader_stands_in_the_desert) {
    CHECK(ensureShippedContent());
    const std::uint16_t trader = content().mobIndex("trader");
    CHECK(trader != kInvalidIndex);
    if (trader == kInvalidIndex) return;
    const MobConfig& config = content().mob(trader);
    CHECK(config.npc.present);
    CHECK(config.npc.service == NpcService::Trader);
    CHECK(config.npc.team == Team::Players);
    // Drawn by code: its eyes are a flower's, and they move.
    CHECK_EQ(config.image, std::string("$trader"));
    // Its egg drops (data/mobs.json).
    CHECK(!config.noEggDrop);
    CHECK(!content().mobStats(trader, Rarity::Common).ambient);
    // It wanders about its point on the oracle's leashed cruise rather than
    // standing on it.
    CHECK(config.beeFlight);
    CHECK(content().mobStats(trader, Rarity::Common).speed > 0.0);
    // Which petals it takes is each petal's `tradable` flag, and which ones
    // petals.json marks is the author's: the trade tests below bring their own
    // (traderWorld).

    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(dataDir(), &terrain, error));
    Realm desert = Realm::Overworld;
    bool haveDesert = false;
    for (const MapData& map : maps.maps()) {
        if (map.id() != "desert") continue;
        desert = map.realm();
        haveDesert = true;
    }
    CHECK(haveDesert);
    NpcSystem npcs;
    std::vector<std::string> warnings;
    npcs.loadSites(maps, content(), warnings);
    CHECK(warnings.empty());
    int traders = 0;
    int prestigeTraders = 0;
    for (const NpcSystem::Site& site : npcs.sites()) {
        if (content().mob(site.mobIndex).npc.service != NpcService::Trader) continue;
        // The prestige desert is the same map, trader and all.
        if (maps.isPrestige(site.realm)) {
            ++prestigeTraders;
            continue;
        }
        ++traders;
        CHECK(site.realm == desert);
        CHECK(site.rarity == Rarity::Common);
        // On open ground, body and all: nothing pushes it off its point, and
        // a flower can walk right round it.
        const double radius = content().mobStats(site.mobIndex, site.rarity).radius;
        const Vec2 placed = terrain.resolveCircle(site.position, radius, site.realm);
        CHECK_NEAR(placed.x, site.position.x, 1e-6);
        CHECK_NEAR(placed.y, site.position.y, 1e-6);
    }
    CHECK_EQ(traders, 1);
    CHECK_EQ(prestigeTraders, 1);
}

// Check that a trade is one petal for one coin of the same tier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_trade_is_one_petal_for_one_coin_of_the_same_tier) {
    const std::string dir = traderWorld("trader-trade");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("trader-trade", [](const std::string& path) {
        seedAccount(path, "merchant");
        seedStack(path, "merchant", "petal_trinket", Rarity::Epic, 3);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t trinket = content().petalIndex("trinket");
    const std::uint16_t coin = content().petalIndex(kTraderCoinPetal);
    if (trinket == kInvalidIndex || coin == kInvalidIndex) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(joinAs(h, client, "merchant"));
    h.step(3, {&client});
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(trinket, Rarity::Epic) == 3u;
    }));
    CHECK_EQ(client.traderCooldownRemainingMillis(), 0.0);

    TradeOutcome outcome;
    standBeside(h, client, "trader");
    client.requestTrade(trinket, Rarity::Epic);
    CHECK(awaitTrade(h, client, outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.petalIndex, trinket);
    CHECK(outcome.rarity == Rarity::Epic);
    CHECK_EQ(outcome.receivedIndex, coin);
    // One out of the stack, one coin of its tier in -- and the day's wait on
    // the profile that followed, which the oracle's is not part of.
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(trinket, Rarity::Epic) == 2u && p.stackCount(coin, Rarity::Epic) == 1u;
    }));
    CHECK_EQ(client.profile().stackCount(coin, Rarity::Common), 0u);
    const double wait = client.traderCooldownRemainingMillis();
    CHECK(wait > kTraderCooldownMillis - 60000.0);
    CHECK(wait <= kTraderCooldownMillis);
    CHECK_EQ(client.oracleCooldownRemainingMillis(), 0.0);
    removeDataDir(dir);
}

// Check that the trader refuses what it does not take and a refusal starts no wait.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_trader_refuses_what_it_does_not_take_and_a_refusal_starts_no_wait) {
    const std::string dir = traderWorld("trader-refuse");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("trader-refuse", [](const std::string& path) {
        seedAccount(path, "merchant");
        seedStack(path, "merchant", "petal_keepsake", Rarity::Common, 3);
        seedStack(path, "merchant", "petal_coin", Rarity::Rare, 2);
        seedStack(path, "merchant", "petal_trinket", Rarity::Apex, 1);
        seedStack(path, "merchant", "petal_trinket", Rarity::Universal, 1);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t trinket = content().petalIndex("trinket");
    const std::uint16_t coin = content().petalIndex(kTraderCoinPetal);
    const std::uint16_t keepsake = content().petalIndex("keepsake");

    NetClient client;
    CHECK(joinAs(h, client, "merchant"));
    h.step(3, {&client});
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(coin, Rarity::Rare) == 2u && p.stackCount(keepsake, Rarity::Common) > 0u;
    }));
    const std::uint32_t keepsakes = client.profile().stackCount(keepsake, Rarity::Common);

    // Marked untradable, both of them: the keepsake, and a coin -- which
    // would otherwise trade for itself.
    TradeOutcome outcome;
    standBeside(h, client, "trader");
    client.requestTrade(keepsake, Rarity::Common);
    CHECK(awaitTrade(h, client, outcome));
    CHECK(!outcome.success);
    CHECK_EQ(outcome.receivedIndex, kNoPetal);
    standBeside(h, client, "trader");
    client.requestTrade(coin, Rarity::Rare);
    CHECK(awaitTrade(h, client, outcome));
    CHECK(!outcome.success);
    // A petal the account does not have, at a tier it does not have.
    standBeside(h, client, "trader");
    client.requestTrade(trinket, Rarity::Epic);
    CHECK(awaitTrade(h, client, outcome));
    CHECK(!outcome.success);
    // A tradable petal at universal: a universal coin would be a universal
    // nobody gave.
    standBeside(h, client, "trader");
    client.requestTrade(trinket, Rarity::Universal);
    CHECK(awaitTrade(h, client, outcome));
    CHECK(!outcome.success);
    CHECK_EQ(outcome.receivedIndex, kNoPetal);

    h.step(5, {&client});
    CHECK_EQ(client.profile().stackCount(trinket, Rarity::Universal), 1u);
    CHECK_EQ(client.profile().stackCount(coin, Rarity::Universal), 0u);
    CHECK_EQ(client.profile().stackCount(keepsake, Rarity::Common), keepsakes);
    CHECK_EQ(client.profile().stackCount(coin, Rarity::Rare), 2u);
    CHECK_EQ(client.traderCooldownRemainingMillis(), 0.0);

    // None of that was a trade, so the day has not started -- and the top
    // tier trades like any other.
    standBeside(h, client, "trader");
    client.requestTrade(trinket, Rarity::Apex);
    CHECK(awaitTrade(h, client, outcome));
    CHECK(outcome.success);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(trinket, Rarity::Apex) == 0u && p.stackCount(coin, Rarity::Apex) == 1u;
    }));
    removeDataDir(dir);
}

// Check that the trader serves only a flower standing at it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_trader_serves_only_a_flower_standing_at_it) {
    const std::string dir = traderWorld("trader-far");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("trader-far", [](const std::string& path) {
        seedAccount(path, "merchant");
        seedStack(path, "merchant", "petal_trinket", Rarity::Common, 5);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t trinket = content().petalIndex("trinket");

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("merchant", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));

    // On the title screen there is no body to be standing anywhere.
    TradeOutcome outcome;
    client.requestTrade(trinket, Rarity::Common);
    CHECK(awaitTrade(h, client, outcome));
    CHECK(!outcome.success);

    client.joinGame(1920, 1080, {}, "merchant");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                      200));
    h.step(3, {&client});
    World& world = h.server.world();
    const Entity player = onlyPlayer(world);
    const Entity trader = npcWearing(world, "trader");
    if (player == NULL_ENTITY || trader == NULL_ENTITY) { CHECK(false); removeDataDir(dir); return; }
    const double radius = world.get<Body>(trader).radius;

    // Just past the reach and its slack, from the trader's skin, wherever it
    // has cruised to: refused...
    Vec2 at = world.get<Transform>(trader).position;
    world.get<Transform>(player).position =
        Vec2{at.x + radius + kNpcServiceReach + kNpcServiceSlack + 40.0, at.y};
    h.step(1, {&client});
    client.requestTrade(trinket, Rarity::Common);
    CHECK(awaitTrade(h, client, outcome));
    CHECK(!outcome.success);
    CHECK(outcome.reason.find("far") != std::string::npos);

    // ...and just inside, served. It has flown on while the refusal came
    // back, so "at the trader" is looked up again.
    at = world.get<Transform>(trader).position;
    world.get<Transform>(player).position =
        Vec2{at.x + radius + kNpcServiceReach + kNpcServiceSlack - 40.0, at.y};
    h.step(1, {&client});
    client.requestTrade(trinket, Rarity::Common);
    CHECK(awaitTrade(h, client, outcome));
    CHECK(outcome.success);
    removeDataDir(dir);
}

// Check that the trader grants one trade a day kept across a relog.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_trader_grants_one_trade_a_day_kept_across_a_relog) {
    const std::string dir = traderWorld("trader-wait");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("trader-wait", [](const std::string& path) {
        seedAccount(path, "merchant");
        seedStack(path, "merchant", "petal_trinket", Rarity::Common, 5);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t trinket = content().petalIndex("trinket");
    const std::uint16_t coin = content().petalIndex(kTraderCoinPetal);

    {
        NetClient client;
        CHECK(joinAs(h, client, "merchant"));
        h.step(3, {&client});
        TradeOutcome outcome;
        standBeside(h, client, "trader");
        client.requestTrade(trinket, Rarity::Common);
        CHECK(awaitTrade(h, client, outcome));
        CHECK(outcome.success);

        // The next is refused in the panel's own words, and costs nothing.
        standBeside(h, client, "trader");
        client.requestTrade(trinket, Rarity::Common);
        CHECK(awaitTrade(h, client, outcome));
        CHECK(!outcome.success);
        CHECK_EQ(outcome.reason, std::string("You'll be able to trade again in 23 hours"));
        client.disconnect();
        h.step(10, {});
    }

    // A new connection is the same account, and the wait came with it.
    NetClient client;
    CHECK(joinAs(h, client, "merchant"));
    h.step(3, {&client});
    CHECK(client.traderCooldownRemainingMillis() > kTraderCooldownMillis - 60000.0);
    CHECK_EQ(client.profile().stackCount(trinket, Rarity::Common), 4u);
    CHECK_EQ(client.profile().stackCount(coin, Rarity::Common), 1u);

    // Measured on the server's tick clock: half an hour short of the day...
    TradeOutcome outcome;
    h.clock += kTraderCooldownMillis - 30.0 * 60000.0;
    h.step(3, {&client});
    standBeside(h, client, "trader");
    client.requestTrade(trinket, Rarity::Common);
    CHECK(awaitTrade(h, client, outcome));
    CHECK(!outcome.success);
    CHECK_EQ(outcome.reason, std::string("You'll be able to trade again in 30 minutes"));

    // ...and past it, the trader deals again.
    h.clock += 31.0 * 60000.0;
    h.step(3, {&client});
    standBeside(h, client, "trader");
    client.requestTrade(trinket, Rarity::Common);
    CHECK(awaitTrade(h, client, outcome));
    CHECK(outcome.success);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(trinket, Rarity::Common) == 3u && p.stackCount(coin, Rarity::Common) == 2u;
    }));
    removeDataDir(dir);
}

// ---------------------------------------------------------------------------
// On screen
// ---------------------------------------------------------------------------

namespace {

constexpr int kFrame = 200;

/// How many pixels of the oracle's pupil colour sit left and right of `cx`.
struct PupilSides {
    int left = 0;
    int right = 0;
    int outsideSocket = 0;
};

// Get the pupil sides.
// Time O(1), space O(1).
PupilSides pupilSides(const std::vector<std::uint8_t>& pixels, double cx, double cy,
                      double socketRadius) {
    PupilSides out;
    for (int y = 0; y < kFrame; ++y) {
        for (int x = 0; x < kFrame; ++x) {
            const std::size_t i = static_cast<std::size_t>((y * kFrame + x) * 4);
            if (pixels[i] != 0xEE || pixels[i + 1] != 0xEE || pixels[i + 2] != 0xEE) continue;
            const double dx = x + 0.5 - cx;
            const double dy = y + 0.5 - cy;
            if (dx < 0) ++out.left;
            else ++out.right;
            if (dx * dx + dy * dy > socketRadius * socketRadius) ++out.outsideSocket;
        }
    }
    return out;
}

// Load the shipped sprites.
// Time O(T), space O(S).
const SpriteCache& shippedSprites() {
    // Prepare the test sprites.
    // Callback time O(T), space O(S) (including ensureShippedContent() and build()).
    static const SpriteCache sprites = [] {
        ensureShippedContent();
        SpriteCache cache;
        cache.build(content(), dataDir());
        return cache;
    }();
    return sprites;
}

} // namespace

// Check that the oracle painter puts its pupil where it looks and keeps it in the socket.
// Time O(T), space O(S) (including ensureShippedContent() and mobIndex()).
TEST(the_oracle_painter_puts_its_pupil_where_it_looks_and_keeps_it_in_the_socket) {
    CHECK(ensureShippedContent());
    const std::uint16_t oracle = content().mobIndex("oracle");
    const SpriteCache& sprites = shippedSprites();
    CHECK(sprites.mobArt(oracle) == MobArt::Oracle);
    CHECK(sprites.mobDrawable(oracle));

    // A body 100 across in a 200 frame: the socket is 15/28 of the radius.
    const double diameter = 100.0;
    const double socket = 15.0 / 28.0 * diameter * 0.5;
    // Render the next frame.
    // Callback time O(T), space O(S) (including drawMob()).
    const auto frame = [&](Vec2 gaze) {
        Canvas canvas = Canvas::createVirtual(kFrame, kFrame);
        sprites.drawMob(canvas, oracle, Rarity::Common, kFrame * 0.5, kFrame * 0.5, diameter, 0.0,
                        0.0, false, 0.0, gaze);
        return canvas.getImageData(0, 0, kFrame, kFrame);
    };

    const PupilSides east = pupilSides(frame({1.0, 0.0}), kFrame * 0.5, kFrame * 0.5, socket);
    const PupilSides west = pupilSides(frame({-1.0, 0.0}), kFrame * 0.5, kFrame * 0.5, socket);
    CHECK(east.right > east.left * 2);
    CHECK(west.left > west.right * 2);
    // A gaze longer than one is clamped: the pupil runs to the rim and stops.
    const PupilSides wild = pupilSides(frame({40.0, 0.0}), kFrame * 0.5, kFrame * 0.5, socket);
    CHECK(wild.right > 0);
    CHECK_EQ(wild.outsideSocket, 0);
    CHECK_EQ(east.outsideSocket, 0);
}

// Check that an NPC is drawn with its eye on its facing and an invulnerable bar.
// Time O(T), space O(S) (including ensureShippedContent() and mobIndex()).
TEST(an_npc_is_drawn_with_its_eye_on_its_facing_and_an_invulnerable_bar) {
    CHECK(ensureShippedContent());
    const std::uint16_t oracle = content().mobIndex("oracle");
    const Vec2 at{1000.0, 1000.0};
    // Render the next frame.
    // Callback time O(T), space O(S) (including setRealm() and shippedSprites()).
    const auto frame = [&](net::EntityKind kind, double angle) {
        Canvas canvas = Canvas::createVirtual(kFrame, kFrame);
        WorldView view;
        view.setRealm(Realm::Overworld);
        RemoteEntity npc;
        npc.netId = 42;
        npc.kind = kind;
        npc.typeIndex = oracle;
        npc.rarity = Rarity::Common;
        npc.position = npc.targetPosition = at;
        npc.angle = npc.targetAngle = angle;
        npc.needsSnap = false;
        npc.radius = content().mobStats(oracle, Rarity::Common).radius;
        npc.healthFraction = 0.5;
        view.seedForTest(npc);
        WorldRenderer renderer;
        renderer.setContent(&content());
        renderer.setSprites(&shippedSprites());
        Camera camera;
        camera.setViewport(kFrame, kFrame);
        camera.userZoom = 1.0;
        camera.snapTo(at);
        renderer.draw(canvas, view, camera, at, 0.0);
        return canvas.getImageData(0, 0, kFrame, kFrame);
    };
    // Get the health pixels.
    // Callback time O(pixels), space O(1).
    const auto healthPixels = [](const std::vector<std::uint8_t>& pixels) {
        const std::uint8_t r = (ui::kHealth >> 16) & 0xFF;
        const std::uint8_t g = (ui::kHealth >> 8) & 0xFF;
        const std::uint8_t b = ui::kHealth & 0xFF;
        int found = 0;
        for (std::size_t i = 0; i + 2 < pixels.size(); i += 4) {
            if (pixels[i] == r && pixels[i + 1] == g && pixels[i + 2] == b) ++found;
        }
        return found;
    };

    // The body is upright; the facing is where the EYE goes.
    const double socket = 15.0 / 28.0 * content().mobStats(oracle, Rarity::Common).radius;
    const PupilSides lookingWest =
        pupilSides(frame(net::EntityKind::Npc, kPi), kFrame * 0.5, kFrame * 0.5, socket + 1.0);
    const PupilSides lookingEast =
        pupilSides(frame(net::EntityKind::Npc, 0.0), kFrame * 0.5, kFrame * 0.5, socket + 1.0);
    CHECK(lookingWest.left > lookingWest.right * 2);
    CHECK(lookingEast.right > lookingEast.left * 2);

    // The mob's plate, with the bar in its invulnerable state: no green, and
    // the spawn-shield yellow a flower's bar turns, the whole width of the bar
    // even though the wire says half -- where the same creature as a mob wears
    // half a green bar.
    // Get the colour pixels.
    // Callback time O(pixels), space O(1).
    const auto colourPixels = [](const std::vector<std::uint8_t>& pixels, std::uint32_t colour) {
        const std::uint8_t r = (colour >> 16) & 0xFF;
        const std::uint8_t g = (colour >> 8) & 0xFF;
        const std::uint8_t b = colour & 0xFF;
        int found = 0;
        for (std::size_t i = 0; i + 2 < pixels.size(); i += 4) {
            if (pixels[i] == r && pixels[i + 1] == g && pixels[i + 2] == b) ++found;
        }
        return found;
    };
    constexpr std::uint32_t kInvulnerable = 0xFAFFC9u;
    const std::vector<std::uint8_t> npcFrame = frame(net::EntityKind::Npc, 0.0);
    const std::vector<std::uint8_t> mobFrame = frame(net::EntityKind::Mob, 0.0);
    CHECK_EQ(healthPixels(npcFrame), 0);
    CHECK(colourPixels(npcFrame, kInvulnerable) > 0);
    CHECK(healthPixels(mobFrame) > 0);
    CHECK_EQ(colourPixels(mobFrame, kInvulnerable), 0);
    // Full width: yellow on both sides of the body's centre line.
    int left = 0;
    int right = 0;
    for (int y = 0; y < kFrame; ++y) {
        for (int x = 0; x < kFrame; ++x) {
            const std::size_t i = static_cast<std::size_t>((y * kFrame + x) * 4);
            if (npcFrame[i] != 0xFA || npcFrame[i + 1] != 0xFF || npcFrame[i + 2] != 0xC9) continue;
            if (x < kFrame / 2 - 10) ++left;
            if (x > kFrame / 2 + 10) ++right;
        }
    }
    CHECK(left > 0);
    CHECK(right > 0);
}

namespace {

/// White pixels inside a flower's two eye sockets -- the ellipses at (+-7,
/// -4.8), 3.2 by 6.5, in its radius-25 art space -- split by which side of the
/// sockets' middles they sit on: across when `vertical` is false, down when
/// it is true. `unit` is pixels to the art unit, about the frame's centre.
struct EyeSplit {
    int before = 0;
    int after = 0;
};

// Get the eye split.
// Time O(1), space O(1).
EyeSplit eyeSplit(const std::vector<std::uint8_t>& pixels, double unit, bool vertical) {
    EyeSplit out;
    const double c = kFrame * 0.5;
    for (int y = 0; y < kFrame; ++y) {
        for (int x = 0; x < kFrame; ++x) {
            const std::size_t i = static_cast<std::size_t>((y * kFrame + x) * 4);
            if (pixels[i] != 0xFF || pixels[i + 1] != 0xFF || pixels[i + 2] != 0xFF) continue;
            const double ax = (x + 0.5 - c) / unit;
            const double ay = (y + 0.5 - c) / unit;
            for (const double eye : {-7.0, 7.0}) {
                const double dx = ax - eye;
                const double dy = ay + 4.8;
                if (dx * dx / (3.2 * 3.2) + dy * dy / (6.5 * 6.5) > 1.0) continue;
                const double along = vertical ? dy : dx;
                if (along < 0.0) ++out.before;
                else ++out.after;
            }
        }
    }
    return out;
}

} // namespace

// Check that the trader painter borders only the rings outer edge and moves its eyes like a flower.
// Time O(T), space O(S) (including ensureShippedContent() and mobIndex()).
TEST(the_trader_painter_borders_only_the_rings_outer_edge_and_moves_its_eyes_like_a_flower) {
    CHECK(ensureShippedContent());
    const std::uint16_t trader = content().mobIndex("trader");
    const SpriteCache& sprites = shippedSprites();
    CHECK(sprites.mobArt(trader) == MobArt::Trader);
    CHECK(sprites.mobDrawable(trader));

    // 180 across in a 200 frame. The body's radius is the ring's outer edge,
    // 33.75 art units -- the flower in the middle is 25 of them.
    const double diameter = 180.0;
    const double unit = diameter * 0.5 / 33.75;
    const double c = kFrame * 0.5;
    // Render the next frame.
    // Callback time O(T), space O(S) (including drawMob()).
    const auto frame = [&](Vec2 gaze) {
        Canvas canvas = Canvas::createVirtual(kFrame, kFrame);
        sprites.drawMob(canvas, trader, Rarity::Common, c, c, diameter, 0.0, 0.0, false, 0.0, gaze);
        return canvas.getImageData(0, 0, kFrame, kFrame);
    };
    // Sample the color at the given position.
    // Callback time O(1), space O(1).
    const auto rgbAt = [&](const std::vector<std::uint8_t>& pixels, double angle, double art) {
        const int x = static_cast<int>(c + std::cos(angle) * art * unit);
        const int y = static_cast<int>(c + std::sin(angle) * art * unit);
        const std::size_t i = static_cast<std::size_t>((y * kFrame + x) * 4);
        return (static_cast<std::uint32_t>(pixels[i]) << 16) |
               (static_cast<std::uint32_t>(pixels[i + 1]) << 8) | pixels[i + 2];
    };

    const std::vector<std::uint8_t> picture = frame({1.0, 0.0});
    for (int i = 0; i < 12; ++i) {
        const double spoke = kTau * i / 12;
        // Halfway between two spokes, just outside the flower's ring, is where
        // two petals overlap -- and where the capture drew both their outlines
        // across the white. It is white.
        CHECK_EQ(rgbAt(picture, spoke + kPi / 12, 27.6), 0xFFFFFFu);
        // The ring's outer edge wears the basic petal's grey, on every petal.
        CHECK_EQ(rgbAt(picture, spoke, 34.0), 0xCFCFCFu);
        // And the flower's own ring is a player's: the flower yellow at 0.8.
        CHECK_EQ(rgbAt(picture, spoke + kPi / 12, 25.0), 0xCCB94Fu);
    }

    // The eyes travel as a flower's do: two units across, 4.4 down.
    const EyeSplit east = eyeSplit(frame({1.0, 0.0}), unit, false);
    const EyeSplit west = eyeSplit(frame({-1.0, 0.0}), unit, false);
    const EyeSplit down = eyeSplit(frame({0.0, 1.0}), unit, true);
    const EyeSplit up = eyeSplit(frame({0.0, -1.0}), unit, true);
    CHECK(east.after > east.before * 2);
    CHECK(west.before > west.after * 2);
    CHECK(down.after > down.before * 2);
    CHECK(up.before > up.after * 2);
}

// Check that the trader is drawn upright with its eyes on its facing.
// Time O(T), space O(S) (including ensureShippedContent() and mobIndex()).
TEST(the_trader_is_drawn_upright_with_its_eyes_on_its_facing) {
    CHECK(ensureShippedContent());
    const std::uint16_t trader = content().mobIndex("trader");
    const Vec2 at{1000.0, 1000.0};
    // Three screen pixels to the world unit, so the eyes are big enough to
    // count pixels in.
    constexpr double kZoom = 3.0;
    const double radius = content().mobStats(trader, Rarity::Common).radius;
    const double unit = radius / 33.75 * kZoom;
    // Render the next frame.
    // Callback time O(T), space O(S) (including setRealm() and shippedSprites()).
    const auto frame = [&](double angle) {
        Canvas canvas = Canvas::createVirtual(kFrame, kFrame);
        WorldView view;
        view.setRealm(Realm::Overworld);
        RemoteEntity npc;
        npc.netId = 43;
        npc.kind = net::EntityKind::Npc;
        npc.typeIndex = trader;
        npc.rarity = Rarity::Common;
        npc.position = npc.targetPosition = at;
        npc.angle = npc.targetAngle = angle;
        npc.needsSnap = false;
        npc.radius = radius;
        npc.healthFraction = 1.0;
        view.seedForTest(npc);
        WorldRenderer renderer;
        renderer.setContent(&content());
        renderer.setSprites(&shippedSprites());
        Camera camera;
        camera.setViewport(kFrame, kFrame);
        camera.userZoom = kZoom;
        camera.snapTo(at);
        renderer.draw(canvas, view, camera, at, 0.0);
        return canvas.getImageData(0, 0, kFrame, kFrame);
    };
    // Facing west, the pupils sit west in their sockets; facing east, east.
    // Were the body turned instead, the eyes would swing round the middle
    // and neither would hold.
    const EyeSplit west = eyeSplit(frame(kPi), unit, false);
    const EyeSplit east = eyeSplit(frame(0.0), unit, false);
    CHECK(west.before > west.after * 2);
    CHECK(east.after > east.before * 2);
}

// ---------------------------------------------------------------------------
// The titan: the universal forge, wearing a ring of its own
// ---------------------------------------------------------------------------

namespace {

/// Where the fixture's titan stands: the middle of the field, well clear of
/// the door and every wall -- it is a thousand units across, and its ring
/// orbits forty past its edge.
constexpr double kTitanX = kTileSize * 12.0;
constexpr double kTitanY = kTileSize * 12.0;

// Get the titan world.
// Time O(T), space O(S) (including npcWorld() and fixtureNpc()).
std::string titanWorld(const std::string& name) {
    return npcWorld(name, fixtureNpc(kTitanX, kTitanY, "titan", "universal"));
}

/// Waits for the titan's answer and hands it back with `pending` cleared, as
/// the panel reads it.
/// Wait for the forge.
/// Time O(items + T), space O(items + S) (including stepUntil()).
bool awaitForge(Harness& h, const std::vector<NetClient*>& clients, NetClient& client,
                TitanForgeOutcome& out) {
    // Check the Titan forge result.
    // Callback time O(1), space O(1).
    if (!h.stepUntil(clients, [&] { return client.titanForgeOutcome().pending; }, 200)) {
        return false;
    }
    out = client.titanForgeOutcome();
    client.titanForgeOutcome().pending = false;
    return true;
}

/// Wears `petal` in loadout slot `slot` of `username`'s record.
/// Set up the worn.
/// Time O(bytes + T), space O(bytes + S).
void seedWorn(const std::string& path, const std::string& username, std::size_t slot,
              const char* petal, Rarity rarity) {
    Database db;
    std::string error;
    db.load(path, error);
    const Account* account = db.findUser(username);
    if (account == nullptr) return;
    PlayerRecord& record = db.progress(account->id);
    if (record.loadout.size() < kLoadoutSlots) record.loadout.resize(kLoadoutSlots);
    StoredItem item;
    item.petalType = petal;
    item.rarity = rarity;
    record.loadout[slot] = item;
    db.markDirty();
    db.save();
}

/// Stands `username`'s flower just off the titan's east edge -- inside its
/// ring's band, where the petals sweep through it.
/// Set up the stand at titan.
/// Time O(n^2), space O(items + bytes + S).
void standAtTitan(Harness& h, const std::vector<NetClient*>& clients, const std::string& username) {
    World& world = h.server.world();
    const Entity titan = npcWearing(world, "titan");
    const Entity body = bodyNamed(world, username);
    if (titan == NULL_ENTITY || body == NULL_ENTITY) return;
    world.get<Transform>(body).position =
        world.get<Transform>(titan).position + Vec2{world.get<Body>(titan).radius + 60.0, 0.0};
    h.step(1, clients);
}

/// Every petal on the field whose owner is `owner`.
/// Get the petals.
/// Time O(petals), space O(1).
std::vector<Entity> petalsOf(World& world, Entity owner) {
    std::vector<Entity> out;
    Query<PetalInstance> petals{world};
    // Collect matching petals.
    // Callback time O(1), space O(1) (amortized).
    petals.each([&](Entity e, PetalInstance& petal) {
        if (petal.owner == owner) out.push_back(e);
    });
    return out;
}

// Get the live mobs.
// Time O(mobs * bytes), space O(bytes).
int liveMobsOf(World& world, const char* id) {
    int count = 0;
    Query<MobTag, MobType> mobs{world};
    // Count matching mobs.
    // Callback time O(bytes), space O(bytes).
    mobs.each([&](Entity e, MobTag&, MobType& type) {
        if (type.configIndex == content().mobIndex(id) && !world.has<Dead>(e)) ++count;
    });
    return count;
}

} // namespace

// Check that the shipped titan stands in the jungle wearing a universal ring.
// Time O(n^2 + T), space O(bytes + S).
TEST(the_shipped_titan_stands_in_the_jungle_wearing_a_universal_ring) {
    CHECK(ensureShippedContent());
    const std::uint16_t titan = content().mobIndex("titan");
    CHECK(titan != kInvalidIndex);
    if (titan == kInvalidIndex) return;
    const MobConfig& config = content().mob(titan);
    CHECK(config.npc.present);
    CHECK(config.npc.service == NpcService::Titan);
    CHECK(config.npc.team == Team::Players);
    CHECK_EQ(config.image, std::string("$titan"));
    CHECK(config.noEggDrop);
    // It cruises about its point on the oracle's leashed flight.
    CHECK(config.beeFlight);
    CHECK(content().mobStats(titan, Rarity::Universal).speed > 0.0);
    // A full bar of universals, every one a petal this build has.
    CHECK(config.npc.wearsPetals());
    CHECK_EQ(config.npc.petals.size(), static_cast<std::size_t>(kLoadoutActiveSlots));
    for (const std::uint16_t petal : config.npc.petals) CHECK(petal < content().petalCount());
    CHECK(config.npc.petalRarity == Rarity::Universal);

    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(dataDir(), &terrain, error));
    Realm jungle = Realm::Overworld;
    for (const MapData& map : maps.maps()) {
        if (map.id() == "jungle") jungle = map.realm();
    }
    NpcSystem npcs;
    std::vector<std::string> warnings;
    npcs.loadSites(maps, content(), warnings);
    CHECK(warnings.empty());
    int titans = 0;
    int prestigeTitans = 0;
    for (const NpcSystem::Site& site : npcs.sites()) {
        if (site.mobIndex != titan) continue;
        // The prestige jungle is the same map, titan and all.
        if (maps.isPrestige(site.realm)) {
            ++prestigeTitans;
            continue;
        }
        ++titans;
        CHECK(site.realm == jungle);
        // Universal on its plate, as florr's titan is the top tier on its.
        CHECK(site.rarity == Rarity::Universal);
        // On open ground, body AND ring, as far as its cruise takes it -- the
        // leash and the curve back past it, the bound the oracle's cruise is
        // held to: it meets walls with its centre only, so its body and ring
        // would sweep through any wall closer than that.
        const double radius = content().mobStats(titan, site.rarity).radius;
        const double ringReach = radius + kPetalOrbitRestGap + 20.0;
        const double cruiseReach = ringReach + kNpcLeashRadius + 200.0;
        const Vec2 placed = terrain.resolveCircle(site.position, cruiseReach, site.realm);
        CHECK_NEAR(placed.x, site.position.x, 1e-6);
        CHECK_NEAR(placed.y, site.position.y, 1e-6);
        // Clear of every target dummy, whose hits would otherwise be the
        // titan's on everybody's screen.
        for (const NpcSystem::Site& other : npcs.sites()) {
            if (other.mobIndex == titan || other.realm != site.realm) continue;
            CHECK(distance(other.position, site.position) > cruiseReach + 200.0);
        }
    }
    CHECK_EQ(titans, 1);
    CHECK_EQ(prestigeTitans, 1);
}

// Check that a titan forge turns five apex into one universal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_titan_forge_turns_five_apex_into_one_universal) {
    Json event;
    const std::string dir = titanWorld("titan-forge");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("titan-forge", [](const std::string& path) {
        seedAccount(path, "smith");
        seedStack(path, "smith", "petal_rose", Rarity::Apex, 7);
    }, dir, 0, captureCraft(event));
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t rose = content().petalIndex("rose");
    // The petal's display name is the author's; the sentence around it is not.
    const std::string forged = "Universal " + content().petal(rose).name + " has been forged by";

    NetClient client;
    CHECK(joinAs(h, client, "smith"));
    h.step(3, {&client});
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Apex) == 7u;
    }));

    standAtTitan(h, {&client}, "smith");
    client.requestTitanForge(rose);
    TitanForgeOutcome outcome;
    CHECK(awaitForge(h, {&client}, client, outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.petalIndex, rose);
    CHECK_EQ(event["method"].asString(), "titan");
    CHECK_EQ(event["outputs"].size(), std::size_t(1));
    for (const auto& output : event["outputs"].items())
        CHECK_EQ(output["rarity"].asString(), "universal");
    // Exactly five out, exactly one universal in, no roll: the two left over
    // are untouched.
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Apex) == 2u && p.stackCount(rose, Rarity::Universal) == 1u;
    }));
    // Announced, as a rare craft is -- said to be forged, and in the
    // universal grey, as each tier announces in its own colour.
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, forged); }, 30));
    // "The": there is only ever one of each petal at universal.
    CHECK(sawText(client, "<b style=\"color: #555555;\">The " + forged));
    removeDataDir(dir);
}

// Check that the titan refuses a short stack and a flower not standing at it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_titan_refuses_a_short_stack_and_a_flower_not_standing_at_it) {
    const std::string dir = titanWorld("titan-refuse");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("titan-refuse", [](const std::string& path) {
        seedAccount(path, "smith");
        seedStack(path, "smith", "petal_rose", Rarity::Apex, 4);
        seedStack(path, "smith", "petal_basic", Rarity::Apex, 5);
        seedStack(path, "smith", "petal_basic", Rarity::Eternal, 9);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t rose = content().petalIndex("rose");
    const std::uint16_t basic = content().petalIndex("basic");

    NetClient client;
    CHECK(joinAs(h, client, "smith"));
    h.step(3, {&client});
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(basic, Rarity::Apex) == 5u;
    }));

    // From the door, a field away: refused, and nothing taken.
    TitanForgeOutcome outcome;
    client.requestTitanForge(basic);
    CHECK(awaitForge(h, {&client}, client, outcome));
    CHECK(!outcome.success);
    CHECK(outcome.reason.find("too far") != std::string::npos);

    standAtTitan(h, {&client}, "smith");
    // Four apex is not five, and nine eternal is not apex at all.
    client.requestTitanForge(rose);
    CHECK(awaitForge(h, {&client}, client, outcome));
    CHECK(!outcome.success);
    CHECK(outcome.reason.find("5 Apex Rose") != std::string::npos);
    // A petal id nobody has.
    client.requestTitanForge(0xFFFE);
    CHECK(awaitForge(h, {&client}, client, outcome));
    CHECK(!outcome.success);
    h.step(3, {&client});
    const Profile& profile = client.profile();
    CHECK_EQ(profile.stackCount(rose, Rarity::Apex), 4u);
    CHECK_EQ(profile.stackCount(basic, Rarity::Apex), 5u);
    CHECK_EQ(profile.stackCount(basic, Rarity::Eternal), 9u);
    CHECK_EQ(profile.stackCount(rose, Rarity::Universal), 0u);
    CHECK_EQ(profile.stackCount(basic, Rarity::Universal), 0u);
    removeDataDir(dir);
}

// Check that a forged universal is taken from every other account and refunded four apex apiece.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_forged_universal_is_taken_from_every_other_account_and_refunded_four_apex_apiece) {
    const std::string dir = titanWorld("titan-takeover");
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedAccount() and seedStack()).
    Harness h("titan-takeover", [](const std::string& path) {
        seedAccount(path, "smith");
        seedStack(path, "smith", "petal_rose", Rarity::Apex, 5);
        // Online: one in the bag and one worn.
        seedAccount(path, "rival");
        seedStack(path, "rival", "petal_rose", Rarity::Universal, 1);
        seedWorn(path, "rival", 0, "rose", Rarity::Universal);
        // Offline, holding three.
        seedAccount(path, "absent");
        seedStack(path, "absent", "petal_rose", Rarity::Universal, 3);
        // A universal of another petal is nobody's business.
        seedAccount(path, "bystander");
        seedStack(path, "bystander", "petal_basic", Rarity::Universal, 1);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t rose = content().petalIndex("rose");
    World& world = h.server.world();

    NetClient smith;
    NetClient rival;
    CHECK(joinAs(h, smith, "smith"));
    CHECK(joinAs(h, rival, "rival"));
    const std::vector<NetClient*> both{&smith, &rival};
    h.step(3, both);
    const Entity rivalBody = bodyNamed(world, "rival");
    CHECK(rivalBody != NULL_ENTITY);
    if (rivalBody == NULL_ENTITY) { removeDataDir(dir); return; }
    CHECK_EQ(world.get<Loadout>(rivalBody).slots[0].configIndex, rose);

    standAtTitan(h, both, "smith");
    smith.requestTitanForge(rose);
    TitanForgeOutcome outcome;
    CHECK(awaitForge(h, both, smith, outcome));
    CHECK(outcome.success);

    // The rival's two -- bag and bar -- are gone, and eight apex are back.
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, rival, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Universal) == 0u &&
               p.stackCount(rose, Rarity::Apex) == 2u * kTitanForgeRefund &&
               !p.loadout.empty() && p.loadout[0].empty();
    }));
    // Off the live body too: the ring loses it at once.
    CHECK(world.get<Loadout>(rivalBody).slots[0].empty());
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(both, [&] { return sawText(rival, "Another player forged the Universal Rose"); },
                      30));
    // And the forger holds the one that is left.
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, smith, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Universal) == 1u && p.stackCount(rose, Rarity::Apex) == 0u;
    }));

    // The offline account's record has paid too, at four apex apiece.
    const Database& db = h.server.database();
    const Account* absent = db.findUser("absent");
    const Account* bystander = db.findUser("bystander");
    CHECK(absent != nullptr && bystander != nullptr);
    if (absent != nullptr && bystander != nullptr) {
        const PlayerRecord* gone = db.findProgress(absent->id);
        const PlayerRecord* kept = db.findProgress(bystander->id);
        CHECK(gone != nullptr && kept != nullptr);
        if (gone != nullptr && kept != nullptr) {
            CHECK_EQ(gone->itemCount(Rarity::Universal, "petal_rose"), 0);
            CHECK_EQ(gone->itemCount(Rarity::Apex, "petal_rose"), 3 * kTitanForgeRefund);
            CHECK_EQ(kept->itemCount(Rarity::Universal, "petal_basic"), 1);
        }
    }
    removeDataDir(dir);
}

// Check that a petal somebody forged cannot be forged again for thirty two hours.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_somebody_forged_cannot_be_forged_again_for_thirty_two_hours) {
    static std::int64_t wall;
    wall = 1'800'000'000'000;
    const std::string dir = titanWorld("titan-wait");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("titan-wait", [](const std::string& path) {
        for (const char* name : {"smith", "rival"}) {
            seedAccount(path, name);
            seedStack(path, name, "petal_rose", Rarity::Apex, 5);
            seedStack(path, name, "petal_basic", Rarity::Apex, 5);
        }
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    GameServerPeer::setDatabaseClock(h.server, [] { return wall; });
    const std::uint16_t rose = content().petalIndex("rose");
    const std::uint16_t basic = content().petalIndex("basic");

    NetClient smith, rival;
    CHECK(joinAs(h, smith, "smith"));
    CHECK(joinAs(h, rival, "rival"));
    const std::vector<NetClient*> both{&smith, &rival};
    h.step(3, both);
    standAtTitan(h, both, "smith");
    standAtTitan(h, both, "rival");
    TitanForgeOutcome outcome;
    smith.requestTitanForge(rose);
    CHECK(awaitForge(h, both, smith, outcome));
    CHECK(outcome.success);

    // An hour short of it, the rival is refused and keeps all five.
    wall += 31LL * 60 * 60 * 1000;
    rival.requestTitanForge(rose);
    CHECK(awaitForge(h, both, rival, outcome));
    CHECK(!outcome.success);
    CHECK(outcome.reason.find("Try again in 1h 0m") != std::string::npos);
    h.step(3, both);
    CHECK_EQ(rival.profile().stackCount(rose, Rarity::Apex), 5u);
    // The titan says how long is left when it is asked about the petal.
    h.step(4, both);
    rival.requestTitanHolder(rose);
    CHECK(h.stepUntil(both, [&] { return rival.titanHolder(rose) != nullptr; }, 30));
    CHECK_NEAR(rival.titanForgeWait(rose), 60.0 * 60.0 * 1000.0, 5000.0);
    // Any other petal is nobody's yet.
    rival.requestTitanForge(basic);
    CHECK(awaitForge(h, both, rival, outcome));
    CHECK(outcome.success);

    // And once it has passed, it changes hands as it always did.
    wall += 60LL * 60 * 1000;
    rival.requestTitanForge(rose);
    CHECK(awaitForge(h, both, rival, outcome));
    CHECK(outcome.success);
    CHECK(awaitProfile(h, smith, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Universal) == 0u &&
               p.stackCount(rose, Rarity::Apex) == static_cast<std::uint32_t>(kTitanForgeRefund);
    }));
    removeDataDir(dir);
}

// Check that the titan will not forge a universal the forger already holds.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_titan_will_not_forge_a_universal_the_forger_already_holds) {
    const std::string dir = titanWorld("titan-held");
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedAccount() and seedStack()).
    Harness h("titan-held", [](const std::string& path) {
        // One worn, and plenty of apex to forge another.
        seedAccount(path, "smith");
        seedStack(path, "smith", "petal_rose", Rarity::Apex, 12);
        seedWorn(path, "smith", 0, "rose", Rarity::Universal);
        seedStack(path, "smith", "petal_basic", Rarity::Apex, 5);
        seedStack(path, "smith", "petal_basic", Rarity::Universal, 1);
        // Somebody else's, which a refused forge must not touch.
        seedAccount(path, "rival");
        seedStack(path, "rival", "petal_rose", Rarity::Universal, 1);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t rose = content().petalIndex("rose");
    const std::uint16_t basic = content().petalIndex("basic");

    NetClient client;
    CHECK(joinAs(h, client, "smith"));
    h.step(3, {&client});
    standAtTitan(h, {&client}, "smith");

    // Worn or in the bag, it is the one universal of that petal: there is
    // never a second, the forger's own included.
    TitanForgeOutcome outcome;
    client.requestTitanForge(rose);
    CHECK(awaitForge(h, {&client}, client, outcome));
    CHECK(!outcome.success);
    CHECK_EQ(outcome.reason, "You already have the Universal " + content().petal(rose).name + ".");
    client.requestTitanForge(basic);
    CHECK(awaitForge(h, {&client}, client, outcome));
    CHECK(!outcome.success);
    CHECK_EQ(outcome.reason, "You already have the Universal " + content().petal(basic).name + ".");

    // Nothing was spent, nothing was made, and nobody lost theirs.
    h.step(3, {&client});
    const Profile& profile = client.profile();
    CHECK_EQ(profile.stackCount(rose, Rarity::Apex), 12u);
    CHECK_EQ(profile.stackCount(rose, Rarity::Universal), 0u);
    CHECK(!profile.loadout.empty() && profile.loadout[0].petalIndex == rose &&
          profile.loadout[0].rarity == Rarity::Universal);
    CHECK_EQ(profile.stackCount(basic, Rarity::Apex), 5u);
    CHECK_EQ(profile.stackCount(basic, Rarity::Universal), 1u);
    const Database& db = h.server.database();
    const Account* rival = db.findUser("rival");
    CHECK(rival != nullptr);
    if (rival != nullptr) {
        const PlayerRecord* record = db.findProgress(rival->id);
        CHECK(record != nullptr && record->itemCount(Rarity::Universal, "petal_rose") == 1);
    }
    removeDataDir(dir);
}

// Check that the titan will not forge the champions crown.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_titan_will_not_forge_the_champions_crown) {
    const std::string dir = titanWorld("titan-crown");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("titan-crown", [](const std::string& path) {
        seedAccount(path, "smith");
        seedStack(path, "smith", "petal_champion_crown", Rarity::Apex, 5);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t crown = content().petalIndex(kChampionCrownPetalId);
    CHECK(!titanMayForge(content().petal(crown)));
    CHECK(titanMayForge(content().petal(content().petalIndex("rose"))));

    NetClient client;
    CHECK(joinAs(h, client, "smith"));
    const std::vector<NetClient*> one{&client};
    h.step(3, one);
    standAtTitan(h, one, "smith");
    client.requestTitanForge(crown);
    TitanForgeOutcome outcome;
    CHECK(awaitForge(h, one, client, outcome));
    CHECK(!outcome.success);
    // The five apex stay where they were, and nothing universal appears.
    h.step(5, one);
    CHECK_EQ(client.profile().stackCount(crown, Rarity::Apex), 5u);
    CHECK_EQ(client.profile().stackCount(crown, Rarity::Universal), 0u);
    removeDataDir(dir);
}

// Check that five apex fragments forge the universal mjolnir not a universal fragment.
// Time O(setup + ticks * tickCost), space O(state).
TEST(five_apex_fragments_forge_the_universal_mjolnir_not_a_universal_fragment) {
    const std::string dir = titanWorld("titan-mjolnir");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("titan-mjolnir", [](const std::string& path) {
        seedAccount(path, "smith");
        seedStack(path, "smith", "petal_fragment", Rarity::Apex, 6);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t fragment = content().petalIndex("fragment");
    const std::uint16_t mjolnir = content().petalIndex("mjolnir");
    CHECK(fragment < content().petalCount());
    CHECK(mjolnir < content().petalCount());
    CHECK_EQ(titanForgeProduct(content(), fragment), mjolnir);
    CHECK_EQ(titanForgeProduct(content(), mjolnir), mjolnir);
    CHECK_EQ(titanForgeProduct(content(), content().petalIndex("rose")),
             content().petalIndex("rose"));

    NetClient client;
    CHECK(joinAs(h, client, "smith"));
    const std::vector<NetClient*> one{&client};
    h.step(3, one);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(fragment, Rarity::Apex) == 6u;
    }));
    standAtTitan(h, one, "smith");
    client.requestTitanForge(fragment);
    TitanForgeOutcome outcome;
    CHECK(awaitForge(h, one, client, outcome));
    CHECK(outcome.success);
    // Five fragments out, the Mjolnir in, and no universal fragment at all.
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(fragment, Rarity::Apex) == 1u &&
               p.stackCount(mjolnir, Rarity::Universal) == 1u &&
               p.stackCount(fragment, Rarity::Universal) == 0u;
    }));
    removeDataDir(dir);
}

// Check that the titan names whoever holds a petal at universal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_titan_names_whoever_holds_a_petal_at_universal) {
    CHECK_EQ(titanMemoryText("bob"),
             std::string("\"Ah, I remember forging that petal for a flower named bob...\""));

    const std::string dir = titanWorld("titan-holder");
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedAccount() and seedStack()).
    Harness h("titan-holder", [](const std::string& path) {
        seedAccount(path, "smith");
        seedStack(path, "smith", "petal_basic", Rarity::Universal, 1);
        seedStack(path, "smith", "petal_wing", Rarity::Apex, 5);
        seedAccount(path, "rival");
        seedWorn(path, "rival", 0, "rose", Rarity::Universal);
        seedAccount(path, "keeper");
        seedStack(path, "keeper", "petal_wing", Rarity::Universal, 1);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t basic = content().petalIndex("basic");
    const std::uint16_t rose = content().petalIndex("rose");
    const std::uint16_t wing = content().petalIndex("wing");
    const std::uint16_t stinger = content().petalIndex("stinger");

    NetClient client;
    CHECK(joinAs(h, client, "smith"));
    h.step(3, {&client});
    // Asked from the door, a field away, the titan says nothing at all.
    client.requestTitanHolder(rose);
    h.step(10, {&client});
    CHECK(client.titanHolder(rose) == nullptr);

    standAtTitan(h, {&client}, "smith");
    // Request the current Titan holder.
    // Callback time O(bytes + T), space O(bytes + S).
    const auto ask = [&](std::uint16_t petal) -> std::string {
        client.forgetTitanHolder(petal);
        // Past the per-session spacing, so the query is not the one dropped.
        h.step(4, {&client});
        client.requestTitanHolder(petal);
        // Check the expected petal.
        // Callback time O(1), space O(1).
        if (!h.stepUntil({&client}, [&] { return client.titanHolder(petal) != nullptr; }, 30)) {
            return "<no answer>";
        }
        return *client.titanHolder(petal);
    };
    // Worn or bagged, somebody else's or your own, and nobody's at all.
    CHECK_EQ(ask(rose), std::string("rival"));
    CHECK_EQ(ask(basic), std::string("smith"));
    CHECK_EQ(ask(stinger), std::string());
    CHECK_EQ(ask(wing), std::string("keeper"));

    // A forge moves the memory with the petal at once.
    client.requestTitanForge(wing);
    TitanForgeOutcome outcome;
    CHECK(awaitForge(h, {&client}, client, outcome));
    CHECK(outcome.success);
    CHECK_EQ(ask(wing), std::string("smith"));

    // Two at once: the second comes too soon and is dropped, and is answered
    // when asked again once the spacing has passed.
    client.forgetTitanHolder(rose);
    client.forgetTitanHolder(basic);
    h.step(4, {&client});
    client.requestTitanHolder(rose);
    client.requestTitanHolder(basic);
    h.step(2, {&client});
    CHECK(client.titanHolder(rose) != nullptr);
    CHECK(client.titanHolder(basic) == nullptr);
    CHECK_EQ(ask(basic), std::string("smith"));
    removeDataDir(dir);
}

// Check that an admins universals are outside the one of each rule.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_admins_universals_are_outside_the_one_of_each_rule) {
    const std::string dir = titanWorld("titan-admin");
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedAccount() and seedStack()).
    Harness h("titan-admin", [](const std::string& path) {
        // The admin holds a rose in the bag, wears a basic, and has the apex
        // to forge a wing.
        seedAccount(path, "boss", true);
        seedStack(path, "boss", "petal_rose", Rarity::Universal, 1);
        seedWorn(path, "boss", 0, "basic", Rarity::Universal);
        seedStack(path, "boss", "petal_wing", Rarity::Apex, 5);
        // A player about to forge a rose, and one holding the wing.
        seedAccount(path, "smith");
        seedStack(path, "smith", "petal_rose", Rarity::Apex, 5);
        seedAccount(path, "keeper");
        seedStack(path, "keeper", "petal_wing", Rarity::Universal, 1);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t basic = content().petalIndex("basic");
    const std::uint16_t rose = content().petalIndex("rose");
    const std::uint16_t wing = content().petalIndex("wing");

    NetClient smith;
    NetClient boss;
    CHECK(joinAs(h, smith, "smith"));
    CHECK(joinAs(h, boss, "boss"));
    const std::vector<NetClient*> both{&smith, &boss};
    h.step(3, both);
    standAtTitan(h, both, "smith");

    // Request the current Titan holder.
    // Callback time O(items + bytes + T), space O(items + bytes + S).
    const auto ask = [&](std::uint16_t petal) -> std::string {
        smith.forgetTitanHolder(petal);
        h.step(4, both);
        smith.requestTitanHolder(petal);
        // Check the expected petal.
        // Callback time O(1), space O(1).
        if (!h.stepUntil(both, [&] { return smith.titanHolder(petal) != nullptr; }, 30)) {
            return "<no answer>";
        }
        return *smith.titanHolder(petal);
    };
    // The admin's, bagged or worn, are nobody's as far as the titan knows.
    CHECK_EQ(ask(rose), std::string());
    CHECK_EQ(ask(basic), std::string());
    CHECK_EQ(ask(wing), std::string("keeper"));

    // A player's forge leaves the admin's rose where it is: nothing taken,
    // nothing refunded, no notice -- and is still announced as ever.
    TitanForgeOutcome outcome;
    smith.requestTitanForge(rose);
    CHECK(awaitForge(h, both, smith, outcome));
    CHECK(outcome.success);
    CHECK_EQ(ask(rose), std::string("smith"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(both, [&] {
        return sawText(smith, "Universal " + content().petal(rose).name + " has been forged by");
    }, 30));
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, boss, [&](const Profile& p) {
        return p.stackCount(rose, Rarity::Universal) == 1u &&
               p.stackCount(rose, Rarity::Apex) == 0u;
    }));
    CHECK(!sawText(boss, "Another player forged"));

    // The admin's own forge takes nobody's wing, leaves the titan naming
    // the player who holds it, and is not announced.
    standAtTitan(h, both, "boss");
    boss.requestTitanForge(wing);
    CHECK(awaitForge(h, both, boss, outcome));
    CHECK(outcome.success);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, boss, [&](const Profile& p) {
        return p.stackCount(wing, Rarity::Universal) == 1u &&
               p.stackCount(wing, Rarity::Apex) == 0u;
    }));
    h.step(10, both);
    CHECK(!sawText(smith, "Universal Wing has been forged by"));
    CHECK(!sawText(boss, "Universal Wing has been forged by"));
    standAtTitan(h, both, "smith");
    CHECK_EQ(ask(wing), std::string("keeper"));
    const Database& db = h.server.database();
    const Account* keeper = db.findUser("keeper");
    CHECK(keeper != nullptr);
    if (keeper != nullptr) {
        const PlayerRecord* record = db.findProgress(keeper->id);
        CHECK(record != nullptr);
        if (record != nullptr) {
            CHECK_EQ(record->itemCount(Rarity::Universal, "petal_wing"), 1);
            CHECK_EQ(record->itemCount(Rarity::Apex, "petal_wing"), 0);
        }
    }
    removeDataDir(dir);
}

// Check that a found universal crown is taken from its last holder and only it is announced.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_found_universal_crown_is_taken_from_its_last_holder_and_only_it_is_announced) {
    const std::string dir = titanWorld("crown-found");
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedAccount() and seedWorn()).
    Harness h("crown-found", [](const std::string& path) {
        seedAccount(path, "finder");
        // Online and wearing it.
        seedAccount(path, "holder");
        seedWorn(path, "holder", 0, "champion_crown", Rarity::Universal);
        // Offline, with one in the bag (an operator's give).
        seedAccount(path, "absent");
        seedStack(path, "absent", "petal_champion_crown", Rarity::Universal, 1);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t crown = content().petalIndex(kChampionCrownPetalId);
    World& world = h.server.world();

    NetClient finder;
    NetClient holder;
    CHECK(joinAs(h, finder, "finder"));
    CHECK(joinAs(h, holder, "holder"));
    const std::vector<NetClient*> both{&finder, &holder};
    h.step(3, both);
    const Entity finderBody = bodyNamed(world, "finder");
    const Entity holderBody = bodyNamed(world, "holder");
    CHECK(finderBody != NULL_ENTITY && holderBody != NULL_ENTITY);
    if (finderBody == NULL_ENTITY || holderBody == NULL_ENTITY) { removeDataDir(dir); return; }
    CHECK_EQ(world.get<Loadout>(holderBody).slots[0].configIndex, crown);
    // Set apart, so only the finder reaches what is put down at its feet.
    world.get<Transform>(holderBody).position =
        world.get<Transform>(finderBody).position + Vec2{kTileSize * 6.0, 0.0};
    h.step(2, both);

    // Drop at finder.
    // Callback time O(T), space O(S) (including spawnDrop()).
    const auto dropAtFinder = [&](Rarity rarity) {
        const Transform& at = world.get<Transform>(finderBody);
        const Entity drop = GameServerPeer::loot(h.server).spawnDrop(
            world, crown, rarity, at.position, at.realm, {finderBody});
        CHECK(drop != NULL_ENTITY);
    };

    // A crown below universal is picked up in silence.
    dropAtFinder(Rarity::Mythic);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, finder, [&](const Profile& p) {
        return p.stackCount(crown, Rarity::Mythic) == 1u;
    }));
    h.step(5, both);
    CHECK(!sawText(finder, "has been taken by"));
    CHECK(!sawText(holder, "has been taken by"));

    // The universal one: the finder holds it, the holder's is off the bar
    // and not refunded, and everyone is told.
    dropAtFinder(Rarity::Universal);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, finder, [&](const Profile& p) {
        return p.stackCount(crown, Rarity::Universal) == 1u;
    }));
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, holder, [&](const Profile& p) {
        return p.stackCount(crown, Rarity::Universal) == 0u &&
               p.stackCount(crown, Rarity::Apex) == 0u && !p.loadout.empty() &&
               p.loadout[0].empty();
    }));
    CHECK(world.get<Loadout>(holderBody).slots[0].empty());
    const std::string taken = "The " + content().petal(crown).name + " has been taken by";
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(both, [&] { return sawText(holder, taken) && sawText(finder, taken); }, 30));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(both, [&] {
        return sawText(holder, "Another player found the Universal " + content().petal(crown).name);
    }, 30));
    const Database& db = h.server.database();
    if (const Account* absent = db.findUser("absent")) {
        const PlayerRecord* record = db.findProgress(absent->id);
        CHECK(record != nullptr);
        if (record != nullptr) {
            CHECK_EQ(record->itemCount(Rarity::Universal, "petal_champion_crown"), 0);
            CHECK_EQ(record->itemCount(Rarity::Apex, "petal_champion_crown"), 0);
        }
    } else {
        CHECK(false);
    }

    // Another found by the one who holds it is no second crown.
    dropAtFinder(Rarity::Universal);
    h.step(10, both);
    CHECK_EQ(finder.profile().stackCount(crown, Rarity::Universal), 1u);
    removeDataDir(dir);
}

// Check that the titans ring orbits it as a flower's does and kills mobs but spares flowers.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_titans_ring_orbits_it_as_a_flowers_does_and_kills_mobs_but_spares_flowers) {
    const std::string dir = titanWorld("titan-ring");
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("titan-ring", [](const std::string& path) { seedAccount(path, "boss", true); },
              dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    NetClient client;
    CHECK(joinAs(h, client, "boss"));
    World& world = h.server.world();
    const Entity titan = npcWearing(world, "titan");
    CHECK(titan != NULL_ENTITY);
    if (titan == NULL_ENTITY) { removeDataDir(dir); return; }
    const double radius = world.get<Body>(titan).radius;
    // It cruises, as the oracle does -- and is held still here, so the ring
    // is measured about a centre that stays put.
    CHECK(world.get<Npc>(titan).cruises);
    world.get<Npc>(titan).cruises = false;

    // Its ring out -- one body for every copy each slot fields at the ring's
    // tier, so the petals' counts are petals.json's to set -- every one the
    // titan's, universal, on the players' side, and orbiting forty past its
    // edge -- a flower's rest radius past its own.
    const NpcSpec& spec = content().mob(content().mobIndex("titan")).npc;
    std::size_t bodies = 0;
    for (std::size_t i = 0; i < spec.petals.size() && i < kLoadoutActiveSlots; ++i) {
        bodies += static_cast<std::size_t>(
            std::max(0, content().petalStats(spec.petals[i], spec.petalRarity).count));
    }
    CHECK(bodies > 0u);
    // Check whether the count matches.
    // Callback time O(petals), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return petalsOf(world, titan).size() == bodies; }, 200));
    // Wearing a ring makes it no flower: it keeps its mob's body, pool and
    // bite at its own tier, where a flower's are set by its level.
    const MobStats stats = content().mobStats(content().mobIndex("titan"), Rarity::Universal);
    CHECK_NEAR(world.get<Body>(titan).radius, stats.radius, 1e-9);
    CHECK_NEAR(world.get<Health>(titan).max, stats.health, 1e-6);
    CHECK_NEAR(world.get<ContactDamage>(titan).amount, stats.damage, 1e-6);
    CHECK(radius > 400.0);
    // Two seconds: the ring step's swing out to a ring that wide has died away.
    h.step(60, {&client});
    const std::vector<Entity> ring = petalsOf(world, titan);
    CHECK_EQ(ring.size(), bodies);
    const Vec2 centre = world.get<Transform>(titan).position;
    const double orbit = radius + kPetalOrbitRestGap;
    for (const Entity petal : ring) {
        CHECK(world.get<PetalInstance>(petal).rarity == Rarity::Universal);
        CHECK(world.get<Faction>(petal).team == Team::Players);
        CHECK_NEAR(distance(world.get<Transform>(petal).position, centre), orbit, 12.0);
    }
    // And it turns.
    const Vec2 before = world.get<Transform>(ring[0]).position;
    h.step(5, {&client});
    CHECK(distance(world.get<Transform>(ring[0]).position, before) > 20.0);

    // A flower standing in the ring's band is swept by it a whole turn and
    // loses nothing; a mob in it dies. The rock is put down on screen, just
    // outside the band and clear of the flower, and only then moved into it:
    // put down in the band, it could die before anything saw it alive.
    standAtTitan(h, {&client}, "boss");
    const Entity body = bodyNamed(world, "boss");
    const double full = world.get<Health>(body).max;
    const double bearing = 0.35;
    const Vec2 outside = centre + Vec2::fromAngle(bearing, orbit + 140.0);
    char command[96];
    std::snprintf(command, sizeof command, "/admin spawn rock common %.0f %.0f", outside.x,
                  outside.y);
    client.sendChat(command);
    // Check for a live rock mob.
    // Callback time O(mobs * bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return liveMobsOf(world, "rock") > 0; }, 30));
    {
        Query<MobTag, MobType, Transform> mobs{world};
        // Set the position of the mob.
        // Callback time O(bytes), space O(bytes).
        mobs.each([&](Entity, MobTag&, MobType& type, Transform& transform) {
            if (type.configIndex == content().mobIndex("rock")) {
                transform.position = centre + Vec2::fromAngle(bearing, orbit);
            }
        });
    }
    // Check the expected rock.
    // Callback time O(mobs * bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return liveMobsOf(world, "rock") == 0; },
                      kOneRingTurnTicks * 2));
    h.step(kOneRingTurnTicks, {&client});
    CHECK_NEAR(world.get<Health>(body).current, full, 1e-9);

    // Clearing it takes its ring with it, rather than leaving its petals
    // orbiting nothing; the map's titan is back with a ring of its own.
    client.sendChat("/admin clear_npcs");
    // Check the state of the entity.
    // Callback time O(entities * bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] {
        const Entity now = npcWearing(world, "titan");
        return now != NULL_ENTITY && now != titan;
    }, 30));
    CHECK(petalsOf(world, titan).empty());
    removeDataDir(dir);
}

// Check that the titan painter draws its cog and scowl and moves its glints.
// Time O(T), space O(S) (including ensureShippedContent() and mobIndex()).
TEST(the_titan_painter_draws_its_cog_and_scowl_and_moves_its_glints) {
    CHECK(ensureShippedContent());
    const std::uint16_t titan = content().mobIndex("titan");
    const SpriteCache& sprites = shippedSprites();
    CHECK(sprites.mobArt(titan) == MobArt::Titan);
    CHECK(sprites.mobDrawable(titan));

    // The teeth's tips on the drawn radius: 90 pixels, so an art unit is
    // 90/27.35 of a pixel.
    const double diameter = 180.0;
    const double unit = diameter * 0.5 / 27.35;
    // Render the next frame.
    // Callback time O(T), space O(S) (including drawMob()).
    const auto frame = [&](Vec2 gaze) {
        Canvas canvas = Canvas::createVirtual(kFrame, kFrame);
        sprites.drawMob(canvas, titan, Rarity::Common, kFrame * 0.5, kFrame * 0.5, diameter, 0.0,
                        0.0, false, 0.0, gaze);
        return canvas.getImageData(0, 0, kFrame, kFrame);
    };
    // Sample the color at the given position.
    // Callback time O(1), space O(1).
    const auto rgbAt = [&](const std::vector<std::uint8_t>& pixels, double ax, double ay) {
        const int x = static_cast<int>(kFrame * 0.5 + ax * unit);
        const int y = static_cast<int>(kFrame * 0.5 + ay * unit);
        const std::size_t i = static_cast<std::size_t>((y * kFrame + x) * 4);
        if (pixels[i + 3] == 0) return 0x01000000u;   // nothing drawn there
        return (static_cast<std::uint32_t>(pixels[i]) << 16) |
               (static_cast<std::uint32_t>(pixels[i + 1]) << 8) | pixels[i + 2];
    };
    const std::vector<std::uint8_t> picture = frame({1.0, 0.0});
    // A tooth's flat top is cog out to the tip; between two teeth, past the
    // root, there is nothing.
    CHECK_EQ(rgbAt(picture, 26.8, 0.0), 0x535353u);
    const double valley = kPi / 20.0;
    CHECK_EQ(rgbAt(picture, 26.5 * std::cos(valley), 26.5 * std::sin(valley)), 0x01000000u);
    CHECK_EQ(rgbAt(picture, 0.0, 17.0), 0x666666u);
    // No frame round the eye: beside it is face. Then the eye; and above the
    // brow the scowl cuts the eye off, so the top of the socket is face.
    CHECK_EQ(rgbAt(picture, -11.8, -4.0), 0x666666u);
    CHECK_EQ(rgbAt(picture, -8.6, -2.0), 0x111111u);
    CHECK_EQ(rgbAt(picture, -7.0, -10.4), 0x666666u);
    CHECK_EQ(rgbAt(picture, 7.0, -10.4), 0x666666u);

    // The glints travel as a flower's pupils do, and never leave their
    // sockets: glint pixels split by which side of their own eye's middle
    // they sit on.
    // Get the glints.
    // Callback time O(T), space O(S).
    const auto glints = [&](Vec2 gaze) {
        const std::vector<std::uint8_t> pixels = frame(gaze);
        PupilSides out;
        for (int y = 0; y < kFrame; ++y) {
            for (int x = 0; x < kFrame; ++x) {
                const std::size_t i = static_cast<std::size_t>((y * kFrame + x) * 4);
                if (pixels[i] != 0xEE || pixels[i + 1] != 0xEE || pixels[i + 2] != 0xEE) continue;
                const double ax = (x + 0.5 - kFrame * 0.5) / unit;
                const double ay = (y + 0.5 - kFrame * 0.5) / unit;
                const double dx = ax - (ax < 0.0 ? -7.0 : 7.0);
                const double dy = ay + 5.0;
                if (dx < 0.0) ++out.left;
                else ++out.right;
                if (dx * dx / 9.0 + dy * dy / 36.0 > 1.0) ++out.outsideSocket;
            }
        }
        return out;
    };
    const PupilSides east = glints({1.0, 0.0});
    const PupilSides west = glints({-1.0, 0.0});
    CHECK(east.right > east.left * 2);
    CHECK(west.left > west.right * 2);
    CHECK_EQ(east.outsideSocket, 0);
    CHECK_EQ(west.outsideSocket, 0);
}

// ---------------------------------------------------------------------------
// The assembler
// ---------------------------------------------------------------------------

namespace {

/// One `npcs` object drawn as an AREA (a rectangle, not a point): the NPC it
/// names stands somewhere inside it, picked when it is placed.
/// Build the test NPC area.
/// Time O(bytes), space O(bytes).
std::string fixtureNpcArea(double x, double y, double w, double h, const std::string& npc,
                           const std::string& rarity) {
    std::string out = fixtureNpc(x, y, npc, rarity);
    const std::string point = "\"point\": true, \"rotation\": 0, \"width\": 0, \"height\": 0,";
    out.replace(out.find(point), point.size(),
                "\"rotation\": 0, \"width\": " + std::to_string(w) + ", \"height\": " +
                    std::to_string(h) + ",");
    return out;
}

// Get the assembler world.
// Time O(bytes + T), space O(bytes + S) (including npcWorld() and fixtureNpc()).
std::string assemblerWorld(const std::string& name, const char* rarity = "epic") {
    return npcWorld(name, fixtureNpc(kOracleX, kOracleY, "assembler", rarity));
}

/// Waits for the assembler's answer and hands it back with `pending`
/// cleared, as the panel reads it.
/// Wait for the assemble.
/// Time O(T), space O(S) (including stepUntil()).
bool awaitAssemble(Harness& h, NetClient& client, AssembleOutcome& out) {
    // Check the pending result.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.assembleOutcome().pending; }, 200)) {
        return false;
    }
    out = client.assembleOutcome();
    client.assembleOutcome().pending = false;
    return true;
}

/// The index of the first recipe of mob `mob` that makes `output`, or -1.
/// Get the recipe making.
/// Time O(recipes^2 + bytes), space O(bytes).
int recipeMaking(std::uint16_t mob, const char* output) {
    const std::uint16_t petal = content().petalIndex(output);
    const std::vector<AssemblyRecipe>& recipes = content().mob(mob).npc.recipes;
    for (std::size_t i = 0; i < recipes.size(); ++i) {
        for (const AssemblyRecipe::Stack& made : recipes[i].outputs) {
            if (made.petal == petal) return static_cast<int>(i);
        }
    }
    return -1;
}

/// Makes the fixture's assembler offer the recipe that makes `output`, as if
/// it had rolled it, and returns that recipe's index.
/// Offer the recipe.
/// Time O(entities * bytes + recipes^2), space O(bytes).
std::uint8_t offerRecipe(Harness& h, const char* output) {
    World& world = h.server.world();
    const Entity npc = npcWearing(world, "assembler");
    const int index = recipeMaking(content().mobIndex("assembler"), output);
    if (npc != NULL_ENTITY && index >= 0) {
        world.get<Npc>(npc).recipe = static_cast<std::uint8_t>(index);
    }
    return static_cast<std::uint8_t>(std::max(0, index));
}

// Find the assemblers in the selected area.
// Time O(entities), space O(1).
std::vector<Entity> assemblersIn(World& world) {
    std::vector<Entity> out;
    Query<NpcTag, Npc> npcs{world};
    // Collect matching NPCs.
    // Callback time O(1), space O(1) (amortized).
    npcs.each([&](Entity e, NpcTag&, Npc& npc) {
        if (npc.service == NpcService::Assembler) out.push_back(e);
    });
    return out;
}

} // namespace

// Check that the shipped assembler makes a sawblade out of fragments triangles and ram.
// Time O(bytes + T), space O(bytes + S).
TEST(the_shipped_assembler_makes_a_sawblade_out_of_fragments_and_triangles) {
    CHECK(ensureShippedContent());
    const std::uint16_t assembler = content().mobIndex("assembler");
    CHECK(assembler != kInvalidIndex);
    if (assembler == kInvalidIndex) return;
    const MobConfig& config = content().mob(assembler);
    CHECK(config.npc.present);
    CHECK(config.npc.service == NpcService::Assembler);
    CHECK(config.npc.team == Team::Players);
    CHECK_EQ(config.image, std::string("$assembler"));
    CHECK(config.noEggDrop);
    CHECK(!content().mobStats(assembler, Rarity::Common).ambient);
    // Completely still (user, 2026-10-14): no cruise, no turning.
    CHECK(config.npc.still);
    CHECK(!config.beeFlight);
    CHECK_EQ(content().mobStats(assembler, Rarity::Common).speed, 0.0);

    // The user's sawblade recipe, and every one of florr's own recipes
    // (its client's table, 0x10234f910) whose petals all exist here -- ten of
    // its twenty (user, 2026-10-14) -- and two squares = pentagon (user,
    // 2026-10-26), the computer-chip recipe, and Prism's three tier-specific extras.
    CHECK_EQ(config.npc.recipes.size(), std::size_t(18));
    const int saw = recipeMaking(assembler, "sawblade");
    CHECK(saw >= 0);
    if (saw < 0) return;
    const AssemblyRecipe& recipe = config.npc.recipes[static_cast<std::size_t>(saw)];
    // Five fragments and ten triangles, no RAM (user, 2026-12-16).
    CHECK_EQ(recipe.inputs.size(), std::size_t(2));
    CHECK_EQ(recipe.takes(content().petalIndex("fragment")), std::int64_t(5));
    CHECK_EQ(recipe.takes(content().petalIndex("triangle")), std::int64_t(10));
    CHECK_EQ(recipe.outputs.size(), std::size_t(1));
    // florr's counts come with them: three honey for a wax, a hundred
    // thousand rocks for a moon, three batteries for a battery and a bolt.
    const int wax = recipeMaking(assembler, "wax");
    CHECK(wax >= 0);
    if (wax >= 0) {
        CHECK_EQ(config.npc.recipes[static_cast<std::size_t>(wax)].takes(
                     content().petalIndex("honey")), std::int64_t(3));
    }
    const int moon = recipeMaking(assembler, "moon");
    CHECK(moon >= 0);
    if (moon >= 0) {
        CHECK_EQ(config.npc.recipes[static_cast<std::size_t>(moon)].takes(
                     content().petalIndex("rock")), std::int64_t(100000));
    }
    const int bolt = recipeMaking(assembler, "lightning");
    CHECK(bolt >= 0);
    if (bolt >= 0) {
        const AssemblyRecipe& r = config.npc.recipes[static_cast<std::size_t>(bolt)];
        CHECK_EQ(r.outputs.size(), std::size_t(2));
        CHECK_EQ(r.takes(content().petalIndex("battery")), std::int64_t(3));
    }
    // A pentagon is two squares. (What each is worth is petals.json's.)
    const int pentagon = recipeMaking(assembler, "pentagon");
    CHECK(pentagon >= 0);
    if (pentagon >= 0) {
        const AssemblyRecipe& r = config.npc.recipes[static_cast<std::size_t>(pentagon)];
        CHECK_EQ(r.inputs.size(), std::size_t(1));
        CHECK_EQ(r.takes(content().petalIndex("square")), std::int64_t(2));
        CHECK_EQ(r.outputs.size(), std::size_t(1));
    }
}

// Check that an assembler is its own size at every tier.
// Time O(T), space O(S) (including ensureShippedContent() and mobIndex()).
TEST(an_assembler_is_its_own_size_at_every_tier) {
    // Its own `size` in data/mobs.json on the mob ladder (it was a hornet's
    // until 1705b9d2 made it smaller), so an apex assembler is an apex
    // assembler's size, as a body and as an NPC.
    CHECK(ensureShippedContent());
    const std::uint16_t assembler = content().mobIndex("assembler");
    CHECK(assembler != kInvalidIndex);
    if (assembler == kInvalidIndex) return;
    Terrain terrain;
    World world;
    NpcSystem npcs;
    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        const double expected = content().mobStats(assembler, rarity).radius;
        CHECK_NEAR(NpcSystem::npcRadius(content(), assembler, rarity), expected, 1e-9);
        const Entity e = npcs.spawnNpc(world, terrain, content(), assembler, rarity,
                                       {2000.0 + 300.0 * tier, 2000.0}, Realm::Overworld, 0.0);
        CHECK_NEAR(world.get<Body>(e).radius, expected, 1e-9);
    }
}

// Check that an NPC recipe list is read and its mistakes are reported.
// Time O(bytes + T), space O(bytes + S).
TEST(an_npc_recipe_list_is_read_and_its_mistakes_are_reported) {
    ContentRegistry registry;
    std::string error;
    // A recipe naming a petal that does not exist is dropped whole -- half a
    // recipe would make something out of less than it says -- and so is one
    // taking more petals than the window has seats for. A petal named twice
    // is taken twice. Recipes on anything but an assembler are refused.
    const std::string mobs = R"({
        "maker": { "name": "Maker", "health": 10, "npc": { "service": "assembler",
            "recipes": [
                { "from": ["basic", "rock"], "to": "rock" },
                { "from": ["basic", "nothing"], "to": "rock" },
                { "from": ["basic", "basic", "basic", "basic", "basic", "basic"], "to": "rock" },
                { "from": ["basic", "basic"], "to": "unheard" },
                { "from": ["rock", "rock"], "to": "basic" },
                "garbage",
                { "from": [{ "petal": "rock", "count": 10 }],
                  "to": [{ "petal": "basic", "count": 2 }, "rock"] },
                { "from": [{ "petal": "rock", "count": 0 }], "to": "basic" }
            ] } },
        "seer": { "name": "Seer", "health": 10, "npc": { "service": "oracle",
            "recipes": [ { "from": ["basic"], "to": "rock" } ] } }
    })";
    const std::string petals = R"({ "basic": { "name": "Basic" }, "rock": { "name": "Rock" } })";
    const std::string dir = tempDir("florr-npc-recipes-" + std::to_string(::getpid()));
    CHECK(test::loadFixtureContent(registry, dir, mobs, petals, error));
    const NpcSpec& maker = registry.mob(registry.mobIndex("maker")).npc;
    CHECK(maker.service == NpcService::Assembler);
    CHECK_EQ(maker.recipes.size(), std::size_t(3));
    if (maker.recipes.size() == 3) {
        CHECK_EQ(maker.recipes[0].outputs.size(), std::size_t(1));
        CHECK_EQ(maker.recipes[0].outputs[0].petal, registry.petalIndex("rock"));
        CHECK_EQ(maker.recipes[0].takes(registry.petalIndex("basic")), std::int64_t(1));
        CHECK_EQ(maker.recipes[1].takes(registry.petalIndex("rock")), std::int64_t(2));
        CHECK_EQ(maker.recipes[1].outputs[0].petal, registry.petalIndex("basic"));
        // Counted stacks, and a list of outputs in the order given.
        const AssemblyRecipe& counted = maker.recipes[2];
        CHECK_EQ(counted.takes(registry.petalIndex("rock")), std::int64_t(10));
        CHECK_EQ(counted.outputs.size(), std::size_t(2));
        if (counted.outputs.size() == 2) {
            CHECK_EQ(counted.outputs[0].petal, registry.petalIndex("basic"));
            CHECK_EQ(counted.outputs[0].count, std::int64_t(2));
            CHECK_EQ(counted.outputs[1].petal, registry.petalIndex("rock"));
            CHECK_EQ(counted.outputs[1].count, std::int64_t(1));
        }
    }
    CHECK(registry.mob(registry.mobIndex("seer")).npc.recipes.empty());
    // Check whether a warning was issued.
    // Callback time O(n^3), space O(1).
    const auto warned = [&](const char* needle) {
        for (const std::string& line : registry.warnings()) {
            if (line.find(needle) != std::string::npos) return true;
        }
        return false;
    };
    CHECK(warned("nothing"));
    CHECK(warned("unheard"));
    CHECK(warned("takes 6 petals"));
    CHECK(warned("npc recipe 5"));
    CHECK(warned("only an assembler's"));
    CHECK(warned("count is not a whole number"));
    removeDataDir(dir);
}

// Check that an NPC area with every rarity is one roaming site per tier.
// Time O(n + T), space O(bytes + S).
TEST(an_npc_area_with_every_rarity_is_one_roaming_site_per_tier) {
    CHECK(ensureShippedContent());
    const double cell = kTileSize;
    const std::string dir = npcWorld(
        "npc-area", fixtureNpcArea(cell * 4, cell * 4, cell * 16, cell * 16, "assembler", "All") +
                        "," + fixtureNpc(kOracleX, kOracleY, "oracle", "rare"));
    if (dir.empty()) { CHECK(false); return; }
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(dir, &terrain, error));
    if (maps.maps().empty()) { CHECK(false); removeDataDir(dir); return; }
    int areas = 0;
    for (const MapElement& element : maps.maps()[0].elements()) {
        if (element.kind != MapElementKind::Npc || element.npcId != "assembler") continue;
        ++areas;
        CHECK(element.npcEveryRarity);
        CHECK(element.npcRoams());
    }
    CHECK_EQ(areas, 1);
    const Rect area{cell * 4, cell * 4, cell * 16, cell * 16};
    NpcSystem npcs;
    std::vector<std::string> warnings;
    npcs.loadSites(maps, content(), warnings);
    CHECK(warnings.empty());
    // A site for every ladder tier, and the oracle's point beside them.
    CHECK_EQ(npcs.sites().size(), static_cast<std::size_t>(kLadderRarityCount) + 1);
    std::vector<int> perTier(kRarityCount, 0);
    for (const NpcSystem::Site& site : npcs.sites()) {
        if (site.mobIndex != content().mobIndex("assembler")) {
            CHECK(!site.roams);
            continue;
        }
        CHECK(site.roams);
        ++perTier[static_cast<std::size_t>(rarityIndex(site.rarity))];
    }
    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        CHECK_EQ(perTier[static_cast<std::size_t>(tier)], 1);
    }
    CHECK_EQ(perTier[static_cast<std::size_t>(rarityIndex(Rarity::Universal))], 0);

    // Placed: inside the area, on open ground, one of each tier -- and one
    // removed comes back, at a spot of its own, while the rest stay put.
    World world;
    npcs.placeMissing(world, terrain, content(), 0.0);
    std::vector<Entity> standing = assemblersIn(world);
    CHECK_EQ(standing.size(), static_cast<std::size_t>(kLadderRarityCount));
    Entity epic = NULL_ENTITY;
    for (const Entity e : standing) {
        const Vec2 at = world.get<Transform>(e).position;
        CHECK(area.contains(at));
        CHECK(!terrain.blocked(at, Realm::Overworld));
        if (world.get<Npc>(e).rarity == Rarity::Epic) epic = e;
    }
    CHECK(epic != NULL_ENTITY);
    if (epic == NULL_ENTITY) { removeDataDir(dir); return; }
    world.destroy(epic);
    npcs.placeMissing(world, terrain, content(), 0.0);
    standing = assemblersIn(world);
    CHECK_EQ(standing.size(), static_cast<std::size_t>(kLadderRarityCount));
    int epics = 0;
    for (const Entity e : standing) epics += world.get<Npc>(e).rarity == Rarity::Epic ? 1 : 0;
    CHECK_EQ(epics, 1);
    removeDataDir(dir);
}

// Check that the computer holds one assembler of every tier somewhere inside it.
// Time O(n + T), space O(entities + S) (amortized).
TEST(the_computer_holds_one_assembler_of_every_tier_somewhere_inside_it) {
    CHECK(ensureShippedContent());
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(dataDir(), &terrain, error));
    Realm computer = Realm::Overworld;
    bool haveComputer = false;
    for (const MapData& map : maps.maps()) {
        if (map.id() != "computer") continue;
        computer = map.realm();
        haveComputer = true;
    }
    CHECK(haveComputer);
    NpcSystem npcs;
    std::vector<std::string> warnings;
    npcs.loadSites(maps, content(), warnings);
    CHECK(warnings.empty());
    // The prestige computer is the same map and holds a set of its own.
    bool found = false;
    const Realm prestigeComputer = maps.prestigeRealm(computer, found);
    CHECK(found);
    std::vector<int> perTier(kRarityCount, 0);
    std::vector<int> prestigePerTier(kRarityCount, 0);
    for (const NpcSystem::Site& site : npcs.sites()) {
        if (content().mob(site.mobIndex).npc.service != NpcService::Assembler) continue;
        CHECK(site.roams);
        if (site.realm == prestigeComputer) {
            ++prestigePerTier[static_cast<std::size_t>(rarityIndex(site.rarity))];
            continue;
        }
        CHECK(site.realm == computer);
        ++perTier[static_cast<std::size_t>(rarityIndex(site.rarity))];
    }
    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        CHECK_EQ(perTier[static_cast<std::size_t>(tier)], 1);
        CHECK_EQ(prestigePerTier[static_cast<std::size_t>(tier)], 1);
    }

    // Each put down on open, dry ground in the computer, its body clear of
    // the walls.
    World world;
    npcs.placeMissing(world, terrain, content(), 0.0);
    std::vector<Entity> standing;
    for (const Entity e : assemblersIn(world)) {
        if (world.get<Transform>(e).realm == computer) standing.push_back(e);
    }
    CHECK_EQ(standing.size(), static_cast<std::size_t>(kLadderRarityCount));
    for (const Entity e : standing) {
        const Transform& transform = world.get<Transform>(e);
        CHECK(transform.realm == computer);
        CHECK(!terrain.blocked(transform.position, computer));
        CHECK(!terrain.inWater(transform.position, computer));
        CHECK(!terrain.resolveWall(transform.position, world.get<Body>(e).radius, computer)
                   .collided);
    }
}

// Check that an assembler never moves or turns whoever walks round or into it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_assembler_never_moves_or_turns_whoever_walks_round_or_into_it) {
    // A machine, not a creature: put down facing east, its drawing's own
    // pose, it holds that spot and that facing while a flower circles it and
    // shoves into it -- the flower is what gives way.
    const std::string dir = assemblerWorld("assembler-still");
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("assembler-still", [](const std::string& path) { seedAccount(path, "builder"); },
              dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    NetClient client;
    CHECK(joinAs(h, client, "builder"));
    h.step(3, {&client});
    World& world = h.server.world();
    const Entity npc = npcWearing(world, "assembler");
    const Entity player = onlyPlayer(world);
    if (npc == NULL_ENTITY || player == NULL_ENTITY) { CHECK(false); removeDataDir(dir); return; }
    CHECK(world.get<Npc>(npc).still);
    CHECK(!world.get<Npc>(npc).cruises);
    const Vec2 home = world.get<Transform>(npc).position;
    CHECK_EQ(world.get<Transform>(npc).angle, 0.0);
    const double radius = world.get<Body>(npc).radius;

    for (const double bearing : {kPi * 0.5, kPi, -kPi * 0.5, 0.25}) {
        // Beside it, then pressed halfway into it.
        world.get<Transform>(player).position = home + Vec2::fromAngle(bearing, radius + 80.0);
        h.step(10, {&client});
        world.get<Transform>(player).position = home + Vec2::fromAngle(bearing, radius * 0.5);
        h.step(10, {&client});
        const Transform& self = world.get<Transform>(npc);
        CHECK_NEAR(self.position.x, home.x, 1e-9);
        CHECK_NEAR(self.position.y, home.y, 1e-9);
        CHECK_EQ(self.angle, 0.0);
        // Pushed back out to its skin.
        CHECK(distance(world.get<Transform>(player).position, home) >= radius);
    }
    // Long enough for any cruise or glance to have shown itself.
    world.get<Transform>(player).position = home + Vec2{0.0, radius + 2000.0};
    h.step(150, {&client});
    CHECK_NEAR(world.get<Transform>(npc).position.x, home.x, 1e-9);
    CHECK_NEAR(world.get<Transform>(npc).position.y, home.y, 1e-9);
    CHECK_EQ(world.get<Transform>(npc).angle, 0.0);
    removeDataDir(dir);
}

// The rose + light = dahlia recipe stands in for any two-input one below.
// Check that an assembly takes one of each input per run at the assemblers tier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_assembly_takes_one_of_each_input_per_run_at_the_assemblers_tier) {
    Json event;
    const std::string dir = assemblerWorld("assembler-make");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("assembler-make", [](const std::string& path) {
        seedAccount(path, "builder");
        seedStack(path, "builder", "petal_rose", Rarity::Epic, 3);
        seedStack(path, "builder", "petal_light", Rarity::Epic, 2);
        seedStack(path, "builder", "petal_rose", Rarity::Rare, 4);
        seedStack(path, "builder", "petal_light", Rarity::Rare, 4);
    }, dir, 0, captureCraft(event));
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t mimic = content().petalIndex("rose");
    const std::uint16_t ram = content().petalIndex("light");
    const std::uint16_t saw = content().petalIndex("dahlia");

    NetClient client;
    CHECK(joinAs(h, client, "builder"));
    h.step(3, {&client});
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(ram, Rarity::Epic) == 2u;
    }));

    AssembleOutcome outcome;
    const std::uint8_t recipe = offerRecipe(h, "dahlia");
    standBeside(h, client, "assembler");
    client.requestAssemble(Rarity::Epic, recipe, 2);
    CHECK(awaitAssemble(h, client, outcome));
    CHECK(outcome.success);
    CHECK(outcome.rarity == Rarity::Epic);
    CHECK_EQ(outcome.recipe, recipe);
    CHECK_EQ(outcome.made, 2);
    CHECK_EQ(event["method"].asString(), "assembler");
    CHECK_EQ(event["inputs"].size(), std::size_t(2));
    CHECK_EQ(event["outputs"].size(), std::size_t(1));
    for (const auto& output : event["outputs"].items()) {
        CHECK_EQ(output["petal"].asString(), "dahlia");
        CHECK_EQ(output["count"].asInt(), 2);
    }
    // Two of each in, two dahlias out, all at the assembler's tier; the
    // rare stacks are another tier's, and untouched.
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(mimic, Rarity::Epic) == 1u && p.stackCount(ram, Rarity::Epic) == 0u &&
               p.stackCount(saw, Rarity::Epic) == 2u;
    }));
    CHECK_EQ(client.profile().stackCount(mimic, Rarity::Rare), 4u);
    CHECK_EQ(client.profile().stackCount(ram, Rarity::Rare), 4u);
    CHECK_EQ(client.profile().stackCount(saw, Rarity::Rare), 0u);
    // No wait: the next one is a matter of having the petals.
    CHECK_EQ(client.oracleCooldownRemainingMillis(), 0.0);
    CHECK_EQ(client.traderCooldownRemainingMillis(), 0.0);
    removeDataDir(dir);
}

// Check that the assembler refuses a short bag and a flower not standing at it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_assembler_refuses_a_short_bag_and_a_flower_not_standing_at_it) {
    const std::string dir = assemblerWorld("assembler-refuse");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("assembler-refuse", [](const std::string& path) {
        seedAccount(path, "builder");
        seedStack(path, "builder", "petal_rose", Rarity::Epic, 5);
        seedStack(path, "builder", "petal_light", Rarity::Epic, 2);
        seedStack(path, "builder", "petal_rose", Rarity::Rare, 5);
        seedStack(path, "builder", "petal_light", Rarity::Rare, 5);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t mimic = content().petalIndex("rose");
    const std::uint16_t ram = content().petalIndex("light");
    const std::uint16_t saw = content().petalIndex("dahlia");

    NetClient client;
    CHECK(joinAs(h, client, "builder"));
    h.step(3, {&client});
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(ram, Rarity::Epic) == 2u;
    }));

    AssembleOutcome outcome;
    const std::uint8_t recipe = offerRecipe(h, "dahlia");
    // Three runs need three Lights: all or nothing, so not one rose goes.
    standBeside(h, client, "assembler");
    client.requestAssemble(Rarity::Epic, recipe, 3);
    CHECK(awaitAssemble(h, client, outcome));
    CHECK(!outcome.success);
    CHECK_EQ(outcome.made, 0);
    CHECK(outcome.reason.find("Light") != std::string::npos);
    // A recipe it does not offer -- another of its mob's -- and no runs at all.
    // Looked up rather than assumed: the hourly rotation (assemblerOffersAt)
    // may be offering any one of them right now.
    std::uint8_t notOffered = recipe;
    {
        World& world = h.server.world();
        const Entity station = npcWearing(world, "assembler");
        if (station != NULL_ENTITY) {
            const Npc& npc = world.get<Npc>(station);
            const auto& recipes = content().mob(npc.configIndex).npc.recipes;
            const MapData* map =
                h.server.worldMaps().forRealm(world.get<Transform>(station).realm);
            const std::string mapId = map != nullptr ? map->id() : std::string();
            for (std::size_t i = 0; i < recipes.size(); ++i) {
                if (i == recipe || recipes[i].availableAtEveryStation) continue;
                if (assemblerOffersAt(recipes, i, shopClockNow(), mapId, npc.rarity)) continue;
                notOffered = static_cast<std::uint8_t>(i);
                break;
            }
        }
    }
    CHECK(notOffered != recipe);
    standBeside(h, client, "assembler");
    client.requestAssemble(Rarity::Epic, notOffered, 1);
    CHECK(awaitAssemble(h, client, outcome));
    CHECK(!outcome.success);
    CHECK(outcome.reason.find("does not make") != std::string::npos);
    standBeside(h, client, "assembler");
    client.requestAssemble(Rarity::Epic, recipe, 0);
    CHECK(awaitAssemble(h, client, outcome));
    CHECK(!outcome.success);
    // The flower is at the EPIC assembler: a rare run is asking for one that
    // is not there, whatever the bag holds.
    standBeside(h, client, "assembler");
    client.requestAssemble(Rarity::Rare, recipe, 1);
    CHECK(awaitAssemble(h, client, outcome));
    CHECK(!outcome.success);
    // Walked away: no assembler in reach.
    {
        World& world = h.server.world();
        const Entity player = onlyPlayer(world);
        const Entity npc = npcWearing(world, "assembler");
        if (player != NULL_ENTITY && npc != NULL_ENTITY) {
            const Vec2 at = world.get<Transform>(npc).position;
            world.get<Transform>(player).position =
                at + Vec2{0.0, world.get<Body>(npc).radius + kNpcServiceReach +
                                   kNpcServiceSlack + 400.0};
        }
        h.step(1, {&client});
    }
    client.requestAssemble(Rarity::Epic, recipe, 1);
    CHECK(awaitAssemble(h, client, outcome));
    CHECK(!outcome.success);

    h.step(5, {&client});
    CHECK_EQ(client.profile().stackCount(mimic, Rarity::Epic), 5u);
    CHECK_EQ(client.profile().stackCount(ram, Rarity::Epic), 2u);
    CHECK_EQ(client.profile().stackCount(mimic, Rarity::Rare), 5u);
    CHECK_EQ(client.profile().stackCount(saw, Rarity::Epic), 0u);
    CHECK_EQ(client.profile().stackCount(saw, Rarity::Rare), 0u);

    // Back at it, the two RAM make two.
    standBeside(h, client, "assembler");
    client.requestAssemble(Rarity::Epic, recipe, 2);
    CHECK(awaitAssemble(h, client, outcome));
    CHECK(outcome.success);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(saw, Rarity::Epic) == 2u && p.stackCount(mimic, Rarity::Epic) == 3u;
    }));
    removeDataDir(dir);
}

// Check that florrs counted recipes take and make their counts.
// Time O(setup + ticks * tickCost), space O(state).
TEST(florrs_counted_recipes_take_and_make_their_counts) {
    // battery x3 -> battery + lightning: three in, one of each out, per run.
    const std::string dir = assemblerWorld("assembler-counts", "rare");
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("assembler-counts", [](const std::string& path) {
        seedAccount(path, "builder");
        seedStack(path, "builder", "petal_battery", Rarity::Rare, 7);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }
    const std::uint16_t battery = content().petalIndex("battery");
    const std::uint16_t bolt = content().petalIndex("lightning");

    NetClient client;
    CHECK(joinAs(h, client, "builder"));
    h.step(3, {&client});
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(battery, Rarity::Rare) == 7u;
    }));
    AssembleOutcome outcome;
    const std::uint8_t recipe = offerRecipe(h, "lightning");
    // Three runs take nine: refused, nothing taken.
    standBeside(h, client, "assembler");
    client.requestAssemble(Rarity::Rare, recipe, 3);
    CHECK(awaitAssemble(h, client, outcome));
    CHECK(!outcome.success);
    // Two take six and give two of each back.
    standBeside(h, client, "assembler");
    client.requestAssemble(Rarity::Rare, recipe, 2);
    CHECK(awaitAssemble(h, client, outcome));
    CHECK(outcome.success);
    CHECK_EQ(outcome.made, 2);
    // Check whether the item count matches.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [&](const Profile& p) {
        return p.stackCount(battery, Rarity::Rare) == 3u && p.stackCount(bolt, Rarity::Rare) == 2u;
    }));
    removeDataDir(dir);
}

// Check that each assembler offers its own recipe and draws a new one every hour.
// Time O(n^2 + T), space O(bytes + sites + S).
TEST(each_assembler_offers_its_own_recipe_and_draws_a_new_one_every_hour) {
    // One ordinary recipe per station, drawn afresh each hour and on its own
    // for every station (user, 2026-12-07), from the clock on both sides.
    CHECK(ensureShippedContent());
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(dataDir(), &terrain, error));
    NpcSystem npcs;
    std::vector<std::string> warnings;
    npcs.loadSites(maps, content(), warnings);
    const std::uint16_t assembler = content().mobIndex("assembler");
    const std::vector<AssemblyRecipe>& recipes = content().mob(assembler).npc.recipes;

    // An ultra, a super, an eternal and an apex assembler in each computer map.
    for (const char* mapId : {"computer", "prestige_computer"}) {
        for (const Rarity tier : {Rarity::Ultra, Rarity::Super, Rarity::Eternal, Rarity::Apex}) {
            bool found = false;
            for (const NpcSystem::Site& site : npcs.sites()) {
                const MapData* map = maps.forRealm(site.realm);
                if (site.mobIndex == assembler && site.rarity == tier && map != nullptr &&
                    map->id() == mapId) {
                    found = true;
                }
            }
            CHECK(found);
        }
    }

    const std::int64_t hour = 494000;   // any rotation
    std::set<int> acrossStations;
    for (const NpcSystem::Site& site : npcs.sites()) {
        if (site.mobIndex != assembler) continue;
        const MapData* map = maps.forRealm(site.realm);
        const std::string mapId = map != nullptr ? map->id() : std::string();
        const std::uint8_t recipe = assemblerRecipe(recipes, hour, mapId, site.rarity);
        CHECK(recipe < recipes.size());
        if (recipe >= recipes.size()) continue;
        CHECK(!recipes[recipe].availableAtEveryStation);
        CHECK(recipes[recipe].availableAt(site.rarity, mapId));
        // The same hour is the same answer, which is what lets the client
        // work it out without being told.
        CHECK_EQ(assemblerRecipe(recipes, hour, mapId, site.rarity), recipe);
        acrossStations.insert(recipe);
    }
    CHECK(acrossStations.size() >= 3);

    std::set<int> acrossHours;
    for (std::int64_t r = hour; r < hour + 24; ++r) {
        acrossHours.insert(assemblerRecipe(recipes, r, "computer", Rarity::Super));
    }
    CHECK(acrossHours.size() >= 3);

    // A minute's grace either side of the turn, and no more.
    std::int64_t turned = hour + 1;
    while (assemblerRecipe(recipes, turned, "computer", Rarity::Super) ==
           assemblerRecipe(recipes, turned - 1, "computer", Rarity::Super)) {
        ++turned;
    }
    const std::uint8_t before = assemblerRecipe(recipes, turned - 1, "computer", Rarity::Super);
    const std::int64_t turn = turned * kShopRotationSeconds;
    CHECK(assemblerOffersAt(recipes, before, turn + 30, "computer", Rarity::Super));
    CHECK(!assemblerOffersAt(recipes, before, turn + 120, "computer", Rarity::Super));
}

// Check that the assembler painter draws florrs machine and turns its gears.
// Time O(T), space O(S) (including ensureShippedContent() and mobIndex()).
TEST(the_assembler_painter_draws_florrs_machine_and_turns_its_gears) {
    CHECK(ensureShippedContent());
    const std::uint16_t assembler = content().mobIndex("assembler");
    const SpriteCache& sprites = shippedSprites();
    CHECK(sprites.mobArt(assembler) == MobArt::Assembler);
    CHECK(sprites.mobDrawable(assembler));

    // A radius of 80 pixels: florr's 200-unit box at 80/90 of a pixel a
    // unit, centred on the frame.
    const double diameter = 160.0;
    const double unit = diameter * 0.5 / 90.0;
    // Render the next frame.
    // Callback time O(T), space O(S) (including drawMob()).
    const auto frame = [&](double clockMs) {
        Canvas canvas = Canvas::createVirtual(kFrame, kFrame);
        MobMotion motion;
        motion.clockMs = clockMs;
        motion.seed = 7;
        sprites.drawMob(canvas, assembler, Rarity::Common, kFrame * 0.5, kFrame * 0.5, diameter, 0.0,
                        0.0, false, 0.0, {1.0, 0.0}, &motion);
        return canvas.getImageData(0, 0, kFrame, kFrame);
    };
    // A design-box point (florr's numbers) to the pixel it lands on.
    // Sample the color at the given position.
    // Callback time O(1), space O(1).
    const auto pixelOf = [&](double dx, double dy) {
        const int x = static_cast<int>(kFrame * 0.5 + (dx - 100.0) * unit);
        const int y = static_cast<int>(kFrame * 0.5 + (dy - 100.0) * unit);
        return static_cast<std::size_t>((y * kFrame + x) * 4);
    };
    // Sample the color at the given position.
    // Callback time O(1), space O(1).
    const auto rgbAt = [&](const std::vector<std::uint8_t>& pixels, double dx, double dy) {
        const std::size_t i = pixelOf(dx, dy);
        if (pixels[i + 3] == 0) return 0x01000000u;
        return (static_cast<std::uint32_t>(pixels[i]) << 16) |
               (static_cast<std::uint32_t>(pixels[i + 1]) << 8) | pixels[i + 2];
    };
    const std::vector<std::uint8_t> still = frame(0.0);
    CHECK_EQ(rgbAt(still, 100.0, 100.0), 0x999999u);   // the body's middle
    CHECK_EQ(rgbAt(still, 100.0, 13.0), 0x4D4D4Du);    // the tread, between links
    CHECK_EQ(rgbAt(still, 100.0, 150.125), 0x00FF00u); // the lamp
    CHECK_EQ(rgbAt(still, 164.5, 37.5), 0x000000u);    // the port
    CHECK_EQ(rgbAt(still, 100.0, 197.0), 0x01000000u); // past the tread: nothing

    // A tenth of a second on, the gears have turned 0.3 rad: their housing
    // changes, and the body away from the gears and the dials does not.
    const std::vector<std::uint8_t> later = frame(100.0);
    int gearChanged = 0;
    int bodyChanged = 0;
    for (int y = 0; y < kFrame; ++y) {
        for (int x = 0; x < kFrame; ++x) {
            const double dx = 100.0 + (x + 0.5 - kFrame * 0.5) / unit;
            const double dy = 100.0 + (y + 0.5 - kFrame * 0.5) / unit;
            const std::size_t i = static_cast<std::size_t>((y * kFrame + x) * 4);
            const bool differs = still[i] != later[i] || still[i + 1] != later[i + 1] ||
                                 still[i + 2] != later[i + 2] || still[i + 3] != later[i + 3];
            if (!differs) continue;
            if (dx > 148.0 && dx < 190.0 && dy > 55.0 && dy < 140.0) ++gearChanged;
            else if (dx > 45.0 && dx < 140.0 && dy > 62.0 && dy < 138.0) ++bodyChanged;
        }
    }
    CHECK(gearChanged > 20);
    CHECK_EQ(bodyChanged, 0);
}

// Check that casino plinko exact odds and balance validation.
// Time O(1), space O(1).
TEST(casino_plinko_exact_odds_and_balance_validation) {
    int winning = 0, payout = 0;
    for (int roll = 0; roll < 100; ++roll) {
        const int slot = plinkoSlot(roll);
        CHECK(slot >= 0 && slot < 7);
        winning += kPlinkoPayouts[slot] > 0;
        payout += kPlinkoPayouts[slot];
    }
    CHECK_EQ(winning, 40);
    CHECK_EQ(payout, 88);
    CHECK_EQ(plinkoSlot(-1), -1);
    CHECK_EQ(plinkoSlot(100), -1);
    CHECK(!casinoBalanceValid(-1));
    CHECK(!casinoBalanceValid(1.5));
    CHECK(!casinoBalanceValid(INFINITY));
    CHECK(!casinoBalanceValid(NAN));
    CHECK(!casinoBalanceValid(kCasinoMaxBalance + 1));
    CHECK(casinoBalanceValid(kCasinoMaxBalance));
    CHECK_EQ(parseNpcService("casino"), NpcService::Casino);
}

// Check that casino removed commands cannot change account balances.
// Time O(setup + ticks * tickCost), space O(state).
TEST(casino_removed_commands_cannot_change_account_balances) {
    for (const std::string command : {"/casino buy 5", "/casino flip 10 heads", "/casino plinko 10", "/casino cashout 20"}) {
        const std::string dir = npcWorld("casino-wager", fixtureNpc(kOracleX, kOracleY, "hel_casino", "common"));
        // Create the test account.
        // Callback time O(T), space O(S) (including seedAccount() and load()).
        Harness h("casino-wager", [](const std::string& path) {
            seedAccount(path, "gambler");
            Database db;
            std::string error;
            CHECK(db.load(path, error));
            auto& record = db.progress(db.findUser("gambler")->id);
            record.stars = 5;
            record.casinoChips = 100;
            db.markDirty();
            CHECK(db.save());
        }, dir, 0);
        CHECK(h.ready);
        if (!h.ready) { removeDataDir(dir); return; }
        NetClient client;
        CHECK(joinAs(h, client, "gambler"));
        const double startingStars = h.server.database().findProgress(
            h.server.database().findUser("gambler")->id)->stars;
        standBeside(h, client, "hel_casino");
        const auto before = client.chat().size();
        client.sendChat(command);
        // Check whether the expected chat message arrived.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&client}, [&] { return client.chat().size() > before; }, 120));
        const auto* record = h.server.database().findProgress(h.server.database().findUser("gambler")->id);
        CHECK(record != nullptr);
        if (record) {
            CHECK_EQ(record->casinoChips, 100.0);
            CHECK_EQ(record->stars, startingStars);
        }
        removeDataDir(dir);
    }
}


// Check that casino database roundtrip keeps chips and cooldown.
// Time O(bytes + T), space O(state + S) (including database operations).
TEST(casino_database_roundtrip_keeps_chips_and_cooldown) {
    const std::string path = tempPath("casino-db");
    std::remove(path.c_str());
    std::string id;
    {
        Database db;
        std::string error;
        CHECK(db.load(path, error));
        db.setPasswordCost(4);
        auto created = db.createUser("chip_owner", "password7");
        CHECK(created.ok());
        if (!created.ok()) return;
        id = created.account->id;
        auto& record = db.progress(id);
        record.stars = 42;
        record.casinoChips = 123456;
        record.casinoReadyAt = 1900000000.125;
        db.markDirty();
        CHECK(db.save());
    }
    Database loaded;
    std::string error;
    CHECK(loaded.load(path, error));
    const auto* record = loaded.findProgress(id);
    CHECK(record != nullptr);
    if (record) {
        CHECK_EQ(record->stars, 42.0);
        CHECK_EQ(record->casinoChips, 123456.0);
        CHECK_EQ(record->casinoReadyAt, 1900000000.125);
    }
    std::remove(path.c_str());
}

// Check that casino map marker matches stationary NPC site when placed.
// Time O(T), space O(S) (including ensureShippedContent() and npcWorld()).
TEST(casino_map_marker_matches_stationary_npc_site_when_placed) {
    // The live Hel site was intentionally removed upstream while the casino
    // is polished. Verify map/NPC alignment with an explicit placed fixture.
    CHECK(ensureShippedContent());
    const std::string dir = npcWorld("casino-marker", fixtureNpc(kOracleX, kOracleY, "hel_casino", "common"));
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(dir, &terrain, error));
    const auto index = content().mobIndex("hel_casino");
    CHECK(index != kInvalidIndex);
    if (index == kInvalidIndex) { removeDataDir(dir); return; }
    CHECK(content().mob(index).npc.still);
    NpcSystem npcs;
    std::vector<std::string> warnings;
    npcs.loadSites(maps, content(), warnings);
    World world;
    npcs.placeMissing(world, terrain, content(), 0.0);
    CHECK_EQ(npcs.sites().size(), std::size_t(1));
    if (!npcs.sites().empty()) {
        const auto& site = npcs.sites()[0];
        const auto* transform = world.tryGet<Transform>(site.entity);
        CHECK(transform != nullptr);
        if (transform) {
            CHECK_NEAR(transform->position.x, kOracleX, 1e-6);
            CHECK_NEAR(transform->position.y, kOracleY, 1e-6);
        }
    }
    removeDataDir(dir);
}

// Check that a glitch petal on a dummy reaches the client green at its rolled amounts.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_glitch_petal_on_a_dummy_reaches_the_client_green_at_its_rolled_amounts) {
    // The whole road: a real server, a real socket and what the client read back
    // off it. Whichever glitch form ships, so this names no petal.
    std::string form;
    for (std::uint16_t i = 0; i < content().petalCount(); ++i) {
        if (content().isGlitchForm(i) && content().petalStats(i, Rarity::Common).damage > 0.0) {
            form = content().petal(i).id;
            break;
        }
    }
    if (form.empty()) return;

    const double dummyX = kTileSize * 8.0;
    const double y = kTileSize * 8.0;
    const std::string dir =
        npcWorld("npc-glitch-number", fixtureNpc(dummyX, y, "target_dummy", "common"));
    // Create the test account.
    // Callback time O(T), space O(S) (including seedAccount() and seedWorn()).
    Harness h("npc-glitch-number", [&](const std::string& path) {
        seedAccount(path, "hitter");
        seedWorn(path, "hitter", 0, form.c_str(), Rarity::Common);
    }, dir, 0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(joinAs(h, client, "hitter"));
    h.step(3, {&client});
    World& world = h.server.world();
    const Entity dummy = npcWearing(world, "target_dummy");
    const Entity player = onlyPlayer(world);
    if (dummy == NULL_ENTITY || player == NULL_ENTITY) {
        CHECK(false);
        removeDataDir(dir);
        return;
    }
    const std::uint32_t dummyId = world.get<NetId>(dummy).value;

    CHECK(awaitRing(h, {&client}, world, player));
    client.view().events().clear();
    for (int i = 0; i < kOneRingTurnTicks * 10; ++i) {
        world.get<Transform>(player).position = ringOnly(world, dummy, player);
        world.get<Health>(player).current = world.get<Health>(player).max;
        h.step(1, {&client});
    }

    int green = 0;
    int otherColour = 0;
    std::vector<double> amounts;
    for (const ViewEvent& event : client.view().events()) {
        if (event.kind != net::EventKind::Damage || event.netId != dummyId) continue;
        if ((event.flag & net::DamageGlitch) != 0) ++green; else ++otherColour;
        if (std::find(amounts.begin(), amounts.end(), event.amount) == amounts.end()) {
            amounts.push_back(event.amount);
        }
    }
    CHECK(green > 3);
    CHECK_EQ(otherColour, 0);
    // A fixed amount would mean the roll never made it to the wire.
    CHECK(amounts.size() > 1);
    removeDataDir(dir);
}
