// The sacrifice petal, end to end on a real server: Hel lays one on its
// ground on a clock, and a flower that dies wearing one summons a mob of the
// ground it fell on.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <string>
#include <vector>

#include "server/game_server.h"
#include "server/systems/spawning.h"
#include "server/text.h"
#include "server_harness.h"
#include "shared/ecs/components/replication.h"
#include "shared/game/config.h"
#include "shared/game/map_elements.h"

using namespace flix;

namespace {

using flix::testsupport::GameServerPeer;
using flix::testsupport::Harness;
using flix::testsupport::loginNew;
using flix::testsupport::sawText;

// Get the sole body.
// Time O(bodies * bytes), space O(1).
Entity soleBody(World& world, const std::string& name) {
    Entity found = NULL_ENTITY;
    int count = 0;
    Query<PlayerTag, PlayerAccount> bodies{world};
    // Count matching bodies.
    // Callback time O(bytes), space O(1).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.username != name) return;
        found = e;
        ++count;
    });
    return count == 1 ? found : NULL_ENTITY;
}

/// An open point in the first overworld band whose difficulty passes (or
/// fails) groundTakesSacrifice -- read off the shipped map, which the author
/// rebalances, rather than written down.
/// Check the overworld band point.
/// Time O(elements^2 + T), space O(S) (including zoneContains() and blocked()).
bool overworldBandPoint(const GameServer& server, bool rough, Vec2& out) {
    const MapData* map = server.worldMaps().forRealm(Realm::Overworld);
    if (map == nullptr) return false;
    for (const MapElement& band : map->elements()) {
        if (!band.isSpawnBand()) continue;
        if (groundTakesSacrifice(band.difficulty) != rough) continue;
        // The first match in map order is the band a point reads as, so the
        // point must not also sit in an earlier band of the other kind.
        for (int i = 0; i < 400; ++i) {
            const Vec2 at{band.bounds.x + band.bounds.w * ((i % 20) + 0.5) / 20.0,
                          band.bounds.y + band.bounds.h * ((i / 20) + 0.5) / 20.0};
            if (!zoneContains(band.bounds, band.polygon, at)) continue;
            if (server.terrain().blocked(at, Realm::Overworld)) continue;
            bool earlier = false;
            for (const MapElement& other : map->elements()) {
                if (&other == &band) break;
                if (other.isSpawnBand() && zoneContains(other.bounds, other.polygon, at)) {
                    earlier = true;
                }
            }
            if (earlier) continue;
            out = at;
            return true;
        }
    }
    return false;
}

/// Wears an apex sacrifice in slot 0, the way a player does.
/// Wear the sacrifice.
/// Time O(bytes + T), space O(bytes + S).
bool wearSacrifice(Harness& h, NetClient& client, const char* account, std::uint16_t sacrifice) {
    if (!h.server.grantAdmin(client.sessionToken())) return false;
    client.sendChat(std::string("/admin give ") + account + " sacrifice apex 1");
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] {
            return client.profile().stackCount(sacrifice, Rarity::Apex) > 0;
        })) {
        return false;
    }
    client.setLoadoutSlot(0, sacrifice, Rarity::Apex);
    // Check the updated loadout.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] {
        return !client.profile().loadout.empty() &&
               client.profile().loadout[0].petalIndex == sacrifice;
    });
}

// Kill the target.
// Time O(1), space O(1).
void kill(World& world, Entity body) {
    world.get<Health>(body).current = 0.0;
    world.add<Dead>(body, Dead{NULL_ENTITY});
}

// Find the rituals in the selected area.
// Time O(entities), space O(1).
std::vector<Entity> ritualsIn(World& world) {
    std::vector<Entity> found;
    Query<SacrificeRitual> rituals{world};
    // Collect matching rituals.
    // Callback time O(1), space O(1) (amortized).
    rituals.each([&](Entity e, SacrificeRitual&) { found.push_back(e); });
    return found;
}

// Get the apex mobs.
// Time O(mobs), space O(1).
int apexMobsNear(World& world, Vec2 at, double reach) {
    int n = 0;
    Query<MobTag, MobType, Transform> mobs{world};
    // Count matching mobs.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobTag&, MobType& type, Transform& transform) {
        if (world.has<Dead>(e) || type.rarity != Rarity::Apex) return;
        if (distance(transform.position, at) <= reach) ++n;
    });
    return n;
}

} // namespace

// Check that dying with a sacrifice on rough ground summons an apex there and spends it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(dying_with_a_sacrifice_on_rough_ground_summons_an_apex_there_and_spends_it) {
    Harness h("sacrifice-summon", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t sacrifice = content().petalIndex(kSacrificePetalId);
    if (sacrifice == kInvalidIndex) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));
    CHECK(wearSacrifice(h, alice, "alice", sacrifice));

    World& world = h.server.world();
    const Entity body = soleBody(world, "alice");
    if (body == NULL_ENTITY) { CHECK(false); return; }
    if (world.get<Transform>(body).realm != Realm::Overworld) { CHECK(false); return; }
    Vec2 at;
    if (!overworldBandPoint(h.server, true, at)) { CHECK(false); return; }
    world.get<Transform>(body).position = at;
    CHECK_EQ(apexMobsNear(world, at, 400.0), 0);

    const double killedAt = h.clock;
    kill(world, body);
    // Spent at once, and the ritual laid where the flower fell -- with no mob
    // yet: the pentagram is still being drawn.
    // Check the updated loadout.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        return !alice.profile().loadout.empty() && alice.profile().loadout[0].empty();
    }));
    CHECK_EQ(alice.profile().stackCount(sacrifice, Rarity::Apex), 0u);
    const std::vector<Entity> rituals = ritualsIn(world);
    CHECK_EQ(rituals.size(), std::size_t(1));
    if (rituals.size() != 1) return;
    const Entity ritual = rituals.front();
    CHECK(distance(world.get<Transform>(ritual).position, at) < 1.0);
    CHECK(world.get<Replicated>(ritual).kind == net::EntityKind::Effect);
    CHECK_EQ(apexMobsNear(world, at, 400.0), 0);

    // Five seconds on, the pentagram is complete and the mob comes out at its
    // centre; the star is five times the mob.
    while (h.clock < killedAt + kSacrificeRitualMillis - 100.0) h.step(1, {&alice});
    CHECK_EQ(apexMobsNear(world, at, 400.0), 0);
    // Check for a single Apex mob near the ritual.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return apexMobsNear(world, at, 400.0) == 1; }, 10));
    const SacrificeRitual& answered = world.get<SacrificeRitual>(ritual);
    CHECK(answered.mob != NULL_ENTITY);
    CHECK_NEAR(answered.radius,
               world.get<Body>(answered.mob).radius * kSacrificeRitualRadiusScale, 1e-6);
    // The summoned mob is flagged, so its own star does not grey it.
    CHECK((world.get<Replicated>(answered.mob).spawnFlags & net::SpawnSacrificed) != 0);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&alice}, [&] { return sawText(alice, "summoned"); }));

    // The star and the pentagram stand until the mob is dead.
    h.step(30, {&alice});
    CHECK(world.isAlive(ritual));
    world.add<Dead>(answered.mob, Dead{NULL_ENTITY});
    // Check whether the entity was removed.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return !world.isAlive(ritual); }, 10));
}

// Check that a restart during a sacrifice hands the apex clock back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_restart_during_a_sacrifice_hands_the_apex_clock_back) {
    // The ritual spends its biome's apex clock the moment the pentagram
    // starts. A restart before the apex is out, or while it stands, loses it
    // unkilled, so what the save leaves on disk is a clock already spent --
    // ready to the next run. Once the apex is dead the whole cooldown is.
    Harness h("sacrifice-restart", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t sacrifice = content().petalIndex(kSacrificePetalId);
    if (sacrifice == kInvalidIndex) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));
    CHECK(wearSacrifice(h, alice, "alice", sacrifice));

    World& world = h.server.world();
    const Entity body = soleBody(world, "alice");
    if (body == NULL_ENTITY) { CHECK(false); return; }
    Vec2 at;
    if (!overworldBandPoint(h.server, true, at)) { CHECK(false); return; }
    world.get<Transform>(body).position = at;

    // Each biome's apex wait as the database file would hold it: persistAll
    // is the save a shutdown ends on, and the periodic one is the same call.
    // Get the saved apex waits.
    // Callback time O(keys * log fields + T), space O(keys + S) (including persistAll() and storedTable()).
    const auto savedApexWaits = [&] {
        h.server.persistAll();
        const Json& table = h.server.database().storedTable("bossClocks");
        const double now = static_cast<double>(h.server.database().nowMillis());
        std::vector<std::pair<std::string, double>> waits;
        for (const std::string& biome : table.keys()) {
            waits.emplace_back(biome, table[biome]["apexReadyAt"].asDouble() - now);
        }
        return waits;
    };
    // A fresh boot deals every apex clock somewhere inside one cooldown.
    for (const auto& wait : savedApexWaits()) CHECK(wait.second > 0.0);

    kill(world, body);
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return ritualsIn(world).size() == 1; }, 10));
    if (ritualsIn(world).size() != 1) return;
    const Entity ritual = ritualsIn(world).front();
    CHECK(world.get<SacrificeRitual>(ritual).mob == NULL_ENTITY);

    // Mid-pentagram: exactly one biome's apex clock is spent, and it is saved
    // as ready.
    std::string biome;
    for (const auto& wait : savedApexWaits()) {
        if (wait.second <= 0.0) {
            CHECK(biome.empty());
            biome = wait.first;
        }
    }
    CHECK(!biome.empty());
    if (biome.empty()) return;

    // Get the saved wait.
    // Callback time O(strings * bytes + T), space O(S).
    const auto savedWait = [&] {
        for (const auto& wait : savedApexWaits()) {
            if (wait.first == biome) return wait.second;
        }
        return -1e300;
    };
    // The apex out and standing: still saved as ready.
    // Check the sacrifice ritual.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return world.get<SacrificeRitual>(ritual).mob != NULL_ENTITY; },
                      static_cast<int>(kSacrificeRitualMillis / net::kTickMillis) + 10));
    const Entity apex = world.get<SacrificeRitual>(ritual).mob;
    if (apex == NULL_ENTITY) return;
    CHECK(savedWait() <= 0.0);

    // Dead, the apex spent the clock for real.
    world.add<Dead>(apex, Dead{NULL_ENTITY});
    h.step(2, {&alice});
    CHECK(savedWait() > kApexSpawnCooldownMinMillis - 60000.0);
}

// Check that a sacrifice on gentle ground is turned away and kept.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sacrifice_on_gentle_ground_is_turned_away_and_kept) {
    Harness h("sacrifice-gentle", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t sacrifice = content().petalIndex(kSacrificePetalId);
    if (sacrifice == kInvalidIndex) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));
    CHECK(wearSacrifice(h, alice, "alice", sacrifice));

    World& world = h.server.world();
    const Entity body = soleBody(world, "alice");
    if (body == NULL_ENTITY) { CHECK(false); return; }
    Vec2 at;
    if (!overworldBandPoint(h.server, false, at)) { CHECK(false); return; }
    world.get<Transform>(body).position = at;

    kill(world, body);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&alice}, [&] {
        return sawText(alice, "cannot be used in low mob rarity areas");
    }));
    h.step(5, {&alice});
    CHECK(!alice.profile().loadout.empty() &&
          alice.profile().loadout[0].petalIndex == sacrifice);
    CHECK_EQ(apexMobsNear(world, at, 400.0), 0);
}

// Check that Hel lays one apex sacrifice on its clock for the first human to find.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hel_lays_one_apex_sacrifice_on_its_clock_for_the_first_human_to_find) {
    Harness h("sacrifice-hel", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t sacrifice = content().petalIndex(kSacrificePetalId);
    if (sacrifice == kInvalidIndex) { CHECK(false); return; }
    bool found = false;
    const Realm hel = h.server.worldMaps().realmOfId("hel", found);
    CHECK(found);

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    // A fresh server deals its first wait: never more than a day off.
    const double dealt = GameServerPeer::sacrificeReadyMillis(h.server);
    CHECK(dealt >= 0.0);
    const Json& table = h.server.database().storedTable("sacrificeSpawn");
    CHECK(table.isObject() && table["readyAt"].isNumber());
    const double wallNow = static_cast<double>(h.server.database().nowMillis());
    CHECK(table["readyAt"].asDouble() <= wallNow + 24.0 * 3600.0 * 1000.0 + 1000.0);
    CHECK(GameServerPeer::sacrificeDrop(h.server) == NULL_ENTITY);

    GameServerPeer::windSacrificeClock(h.server, 0.0);
    // Check whether the ritual produced a drop.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        return GameServerPeer::sacrificeDrop(h.server) != NULL_ENTITY;
    }));
    World& world = h.server.world();
    const Entity drop = GameServerPeer::sacrificeDrop(h.server);
    CHECK(world.isAlive(drop));
    const DropItem& item = world.get<DropItem>(drop);
    CHECK_EQ(item.configIndex, sacrifice);
    CHECK(item.rarity == Rarity::Apex);
    CHECK(item.singleCopy);
    CHECK(item.humansOnly);
    CHECK(world.get<Transform>(drop).realm == hel);
    CHECK(GameServerPeer::sacrificeReadyMillis(h.server) > 0.0);
    // Laid without a word: nobody is told it is there.
    h.step(10, {&alice});
    CHECK(!sawText(alice, "Sacrifice has appeared"));

    // Its clock running out again while it still lies there lays no second.
    GameServerPeer::windSacrificeClock(h.server, 0.0);
    h.step(3, {&alice});
    CHECK(GameServerPeer::sacrificeDrop(h.server) == drop);
    int sacrifices = 0;
    Query<DropItem> drops{world};
    // Inspect each drop.
    // Callback time O(1), space O(1).
    drops.each([&](Entity, DropItem& d) { sacrifices += d.configIndex == sacrifice ? 1 : 0; });
    CHECK_EQ(sacrifices, 1);
}

// Check that a summon is announced as summoned and somewhere outside its biome.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_summon_is_announced_as_summoned_and_somewhere_outside_its_biome) {
    Harness h("sacrifice-summon-line", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t sacrifice = content().petalIndex(kSacrificePetalId);
    if (sacrifice == kInvalidIndex) { CHECK(false); return; }

    NetClient alice;
    NetClient bob;
    NetClient carol;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    CHECK(loginNew(h, bob, "bob", "hunter2!"));
    CHECK(loginNew(h, carol, "carol", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    bob.joinGame(1280, 720, kMazeSpawnChoice, "bob");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob, &carol}, [&] {
        return alice.status() == NetClient::Status::Playing &&
               bob.status() == NetClient::Status::Playing;
    }));
    CHECK(wearSacrifice(h, alice, "alice", sacrifice));

    World& world = h.server.world();
    const Entity body = soleBody(world, "alice");
    if (body == NULL_ENTITY) { CHECK(false); return; }
    Vec2 at;
    if (!overworldBandPoint(h.server, true, at)) { CHECK(false); return; }
    world.get<Transform>(body).position = at;

    kill(world, body);
    CHECK(h.stepUntil({&alice, &bob, &carol},
                      // Check for a single Apex mob near the ritual.
                      // Callback time O(mobs), space O(1).
                      [&] { return apexMobsNear(world, at, 400.0) == 1; }));
    const std::vector<Entity> rituals = ritualsIn(world);
    if (rituals.size() != 1) { CHECK(false); return; }
    const Entity mob = world.get<SacrificeRitual>(rituals.front()).mob;
    if (mob == NULL_ENTITY) { CHECK(false); return; }
    const std::string named =
        "A Apex " + content().mob(world.get<MobType>(mob).configIndex).name;

    // Alice fell in the summon's biome; bob is in the maze; carol is still on
    // the title screen.
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&alice, &bob, &carol}, [&] {
        return sawText(alice, named + " has been summoned!") &&
               sawText(bob, named + " has been summoned somewhere!") &&
               sawText(carol, named + " has been summoned somewhere!");
    }));
    // ...and not also as an ordinary boss spawn.
    h.step(5, {&alice, &bob, &carol});
    CHECK(!sawText(alice, named + " has spawned"));
    CHECK(!sawText(bob, named + " has spawned"));
    CHECK(!sawText(carol, named + " has spawned"));
}

// Check that the console lays hels sacrifice now.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_console_lays_hels_sacrifice_now) {
    Harness h("sacrifice-console", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    bool found = false;
    const Realm hel = h.server.worldMaps().realmOfId("hel", found);
    CHECK(found);

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));
    CHECK(h.server.grantAdmin(alice.sessionToken()));

    // Its clock a day off, so only the command can be what lays it.
    GameServerPeer::windSacrificeClock(h.server, h.clock + 24.0 * 3600.0 * 1000.0);
    const double readyAt = GameServerPeer::sacrificeReadyMillis(h.server);
    CHECK(GameServerPeer::sacrificeDrop(h.server) == NULL_ENTITY);

    alice.sendChat("/admin sacrifice");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&alice}, [&] { return sawText(alice, "Placed one in"); }));
    const Entity drop = GameServerPeer::sacrificeDrop(h.server);
    World& world = h.server.world();
    CHECK(drop != NULL_ENTITY && world.isAlive(drop));
    if (drop == NULL_ENTITY) return;
    CHECK(world.get<Transform>(drop).realm == hel);
    CHECK(world.get<DropItem>(drop).rarity == Rarity::Apex);
    CHECK(world.get<DropItem>(drop).singleCopy);
    CHECK(!sawText(alice, "Sacrifice has appeared"));
    CHECK_EQ(GameServerPeer::sacrificeReadyMillis(h.server), readyAt);

    // Asked again, it says where the first one lies rather than laying two.
    alice.sendChat("/admin sacrifice");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&alice}, [&] { return sawText(alice, "One is already lying in"); }));
    CHECK(GameServerPeer::sacrificeDrop(h.server) == drop);
}

// Check that the sacrifice star is the grey star not its circle.
// Time O(1), space O(1).
TEST(the_sacrifice_star_is_the_grey_star_not_its_circle) {
    const Vec2 centre{100.0, -50.0};
    const double facing = 0.7;
    const double r = 200.0;
    // Get the along.
    // Callback time O(1), space O(1).
    const auto along = [&](double turn, double reach) {
        return centre + Vec2::fromAngle(facing + turn * kTau, reach);
    };
    CHECK(insideSacrificeStar(centre, facing, r, centre));
    // Out along a point, nearly to its tip.
    for (int k = 0; k < 5; ++k) CHECK(insideSacrificeStar(centre, facing, r, along(k / 5.0, r * 0.95)));
    // Between two points: in up to the inner corner, out past it.
    for (int k = 0; k < 5; ++k) {
        CHECK(insideSacrificeStar(centre, facing, r, along((k + 0.5) / 5.0, r * kSacrificeStarInner * 0.95)));
        CHECK(!insideSacrificeStar(centre, facing, r, along((k + 0.5) / 5.0, r * kSacrificeStarInner * 1.05)));
        CHECK(!insideSacrificeStar(centre, facing, r, along((k + 0.5) / 5.0, r * 0.9)));
    }
    CHECK(!insideSacrificeStar(centre, facing, r, along(0.0, r * 1.01)));
}

// Check that a sacrifice star kills the summons in it and reloads the eggs in it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sacrifice_star_kills_the_summons_in_it_and_reloads_the_eggs_in_it) {
    Harness h("sacrifice-star", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t egg = content().petalIndex("soldier_ant_egg");
    if (egg == kInvalidIndex) { CHECK(false); return; }

    NetClient bob;
    CHECK(loginNew(h, bob, "bob", "hunter2!"));
    bob.joinGame(1280, 720, {}, "bob");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&bob}, [&] { return bob.status() == NetClient::Status::Playing; }));
    CHECK(h.server.grantAdmin(bob.sessionToken()));
    bob.sendChat("/admin give bob soldier_ant_egg common 1");
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&bob}, [&] { return bob.profile().stackCount(egg, Rarity::Common) > 0; }));
    bob.setLoadoutSlot(0, egg, Rarity::Common);

    World& world = h.server.world();
    const Entity body = soleBody(world, "bob");
    if (body == NULL_ENTITY) { CHECK(false); return; }
    // Get the first pet.
    // Callback time O(pets), space O(1).
    const auto firstPet = [&] {
        Entity found = NULL_ENTITY;
        Query<Pet> pets{world};
        // Find the matching pet.
        // Callback time O(1), space O(1).
        pets.each([&](Entity e, Pet& pet) {
            if (pet.owner == body && !world.has<Dead>(e) && found == NULL_ENTITY) found = e;
        });
        return found;
    };
    // Get the eggs out.
    // Callback time O(petals), space O(1).
    const auto eggsOut = [&] {
        int n = 0;
        Query<PetalInstance> petals{world};
        // Count matching petals.
        // Callback time O(1), space O(1).
        petals.each([&](Entity e, PetalInstance& instance) {
            if (instance.owner == body && instance.configIndex == egg && !world.has<Dead>(e)) ++n;
        });
        return n;
    };
    // Bob, his ring and his summons are kept out of harm's way while the test
    // waits: a wild mob at the door can break an egg or kill a common soldier
    // ant, and whether one is about depends on everything else the world's
    // dice were spent on. The star kills by fell() and reloads by spending the
    // slot, which no invulnerability stops.
    // Build the shield.
    // Callback time O(pets + petals), space O(1).
    const auto shield = [&] {
        const double until = h.clock + 1000.0;
        world.get<Health>(body).invulnerableUntilMillis = until;
        Query<Pet, Health> pets{world};
        // Inspect the health of the pet.
        // Callback time O(1), space O(1).
        pets.each([&](Entity, Pet& pet, Health& health) {
            if (pet.owner == body) health.invulnerableUntilMillis = until;
        });
        Query<PetalInstance, Health> ring{world};
        // Inspect the health of the ring.
        // Callback time O(1), space O(1).
        ring.each([&](Entity, PetalInstance& instance, Health& health) {
            if (instance.owner == body) health.invulnerableUntilMillis = until;
        });
    };
    // Check whether the operation can proceed.
    // Callback time O(pets + petals), space O(1).
    const auto ready = [&] {
        shield();
        return !world.get<Loadout>(body).slots[0].broken && eggsOut() > 0 && firstPet() != NULL_ENTITY;
    };
    CHECK(h.stepUntil({&bob}, ready, 600));
    if (!ready()) return;

    // A ritual laid by hand, its pentagram forever being drawn.
    // Get the lay star.
    // Callback time O(1), space O(1).
    const auto layStar = [&](Vec2 at, double radius) {
        SacrificeRitual ritual;
        ritual.mobIndex = 0;
        ritual.rarity = Rarity::Apex;
        ritual.summonAtMillis = 1e18;
        ritual.radius = radius;
        const Entity e = world.create();
        world.add<Transform>(e, Transform{at, 0.0, world.get<Transform>(body).realm});
        world.add<SacrificeRitual>(e, ritual);
        return e;
    };

    // A spot `reach` off the flower that it can see: a pet out of its owner's
    // sight is teleported back beside it.
    // Get the in sight.
    // Callback time O(T), space O(S) (including blocked() and segmentBlocked()).
    const auto inSight = [&](double reach) {
        const Transform& at = world.get<Transform>(body);
        for (int i = 0; i < 16; ++i) {
            const Vec2 spot = at.position + Vec2::fromAngle(i * kTau / 16.0, reach);
            if (!h.server.terrain().blocked(spot, at.realm) &&
                !h.server.terrain().segmentBlocked(at.position, spot, at.realm)) {
                return spot;
            }
        }
        return at.position + Vec2{reach, 0.0};
    };

    // A summon carried into a star away from its flower dies there, and its
    // egg goes back on its reload.
    Entity pet = firstPet();
    Vec2 away = inSight(600.0);
    world.get<Transform>(pet).position = away;
    Entity star = layStar(away, 100.0);
    h.step(1, {&bob});
    CHECK(!world.isAlive(pet) || world.has<Dead>(pet));
    CHECK(world.get<Loadout>(body).slots[0].broken);
    CHECK(world.get<Loadout>(body).slots[0].reloadReadyAtMillis > h.clock);
    CHECK_EQ(eggsOut(), 0);
    world.destroy(star);

    // An egg in a star reloads, and the summon it hatched, standing outside
    // the star, is left alone.
    CHECK(h.stepUntil({&bob}, ready, 600));
    if (!ready()) return;
    pet = firstPet();
    away = inSight(600.0);
    world.get<Transform>(pet).position = away;
    star = layStar(world.get<Transform>(body).position, 300.0);
    h.step(1, {&bob});
    CHECK(world.get<Loadout>(body).slots[0].broken);
    CHECK_EQ(eggsOut(), 0);
    CHECK(world.isAlive(pet) && !world.has<Dead>(pet));
    world.destroy(star);
}

// Check that a sacrifice a command laid runs from the nearest player and can be caught.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sacrifice_the_console_lays_runs_from_the_nearest_player_and_can_be_caught) {
    Harness h("sacrifice-runner", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t sacrifice = content().petalIndex(kSacrificePetalId);
    if (sacrifice == kInvalidIndex) { CHECK(false); return; }
    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));
    CHECK(h.server.grantAdmin(alice.sessionToken()));
    GameServerPeer::windSacrificeClock(h.server, h.clock + 24.0 * 3600.0 * 1000.0);
    alice.sendChat("/admin sacrifice");
    CHECK(h.stepUntil({&alice}, [&] { return sawText(alice, "Placed one in"); }));
    CHECK(sawText(alice, "An Apex crawling sacrifice has spawned in Hel, go catch it!"));

    World& world = h.server.world();
    const Entity drop = GameServerPeer::sacrificeDrop(h.server);
    const Entity body = soleBody(world, "alice");
    if (drop == NULL_ENTITY || body == NULL_ENTITY) { CHECK(false); return; }
    CHECK(world.has<SacrificeRunner>(drop));

    // Nobody in Hel: it stands where it was laid.
    const Vec2 laid = world.get<Transform>(drop).position;
    h.step(20, {&alice});
    CHECK(distance(world.get<Transform>(drop).position, laid) < 1.0);
    // Onto calm ground on alice's own map, where no mob interferes.
    Vec2 at;
    if (!overworldBandPoint(h.server, false, at)) { CHECK(false); return; }
    world.get<Transform>(body).position = at;
    world.get<Transform>(drop).realm = Realm::Overworld;
    // In sight but not close: it does not stir.
    const Vec2 waiting = at + Vec2{330.0, 0.0};
    world.get<Transform>(drop).position = waiting;
    h.step(20, {&alice});
    CHECK(distance(world.get<Transform>(drop).position, waiting) < 1.0);
    world.get<Transform>(drop).position = at + Vec2{120.0, 0.0};

    // Away, at two and a quarter times a plain flower's speed however fast she is,
    // and never into a wall.
    const Terrain& terrain = h.server.terrain();
    Vec2 before = world.get<Transform>(drop).position;
    double ran = 0.0;
    double fastest = 0.0;
    for (int i = 0; i < 60; ++i) {
        const double clock = h.clock;
        h.step(1, {&alice});
        const Vec2 now = world.get<Transform>(drop).position;
        const double step = distance(now, before);
        ran += step;
        fastest = std::max(fastest, step / ((h.clock - clock) / 1000.0));
        CHECK(!terrain.blocked(now, Realm::Overworld));
        before = now;
    }
    // Her map walls it in here: it takes the far corner and stays in it.
    CHECK(ran > 120.0);
    CHECK(fastest > kPlayerMaxSpeed * 2.0);
    CHECK(distance(before, world.get<Transform>(body).position) > 250.0);
    CHECK(fastest <= kPlayerMaxSpeed * 2.25 * 1.05);

    // The client is told it is the kind with legs.
    bool seen = false;
    for (const auto& entry : alice.view().entities()) {
        const RemoteEntity& entity = entry.second;
        if (entity.kind == net::EntityKind::Drop && (entity.spawnFlags & net::SpawnSacrificed) != 0) seen = true;
    }
    CHECK(seen);

    // Far enough from her it stops, short of catching her eye again.
    CHECK(world.get<SacrificeRunner>(drop).running);
    world.get<Transform>(body).position = before - Vec2{900.0, 0.0};
    h.step(1, {&alice});
    CHECK(!world.get<SacrificeRunner>(drop).running);

    // Not in its first fifteen seconds; reached after them, it is one Apex
    // Sacrifice like any other.
    CHECK(world.get<DropItem>(drop).pickableAtMillis > h.clock);
    world.get<Transform>(body).position = world.get<Transform>(drop).position;
    h.step(1, {&alice});
    CHECK(world.isAlive(drop));
    world.get<DropItem>(drop).pickableAtMillis = 0.0;
    world.get<Transform>(body).position = world.get<Transform>(drop).position;
    CHECK(h.stepUntil({&alice}, [&] {
        return alice.profile().stackCount(sacrifice, Rarity::Apex) == 1u;
    }));
    CHECK(!world.isAlive(drop));
    CHECK(h.stepUntil({&alice}, [&] { return sawText(alice, "Sacrifice has been caught by"); }));
    CHECK(!sawText(alice, "Sacrifice has been collected by"));
}

// Check that a bolting sacrifice sends a fake off that turns away and is worth nothing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bolting_sacrifice_sends_a_fake_off_that_turns_away_and_is_worth_nothing) {
    Harness h("sacrifice-decoy", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t sacrifice = content().petalIndex(kSacrificePetalId);
    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));
    CHECK(h.server.grantAdmin(alice.sessionToken()));
    GameServerPeer::windSacrificeClock(h.server, h.clock + 24.0 * 3600.0 * 1000.0);
    alice.sendChat("/admin sacrifice");
    CHECK(h.stepUntil({&alice}, [&] { return sawText(alice, "Placed one in"); }));
    World& world = h.server.world();
    const Entity drop = GameServerPeer::sacrificeDrop(h.server);
    const Entity body = soleBody(world, "alice");
    if (drop == NULL_ENTITY || body == NULL_ENTITY) { CHECK(false); return; }
    const Terrain& terrain = h.server.terrain();

    // Open ground, so both have room to part.
    const auto openRound = [&](Vec2 at) {
        for (int x = -10; x <= 10; ++x) {
            for (int y = -10; y <= 10; ++y) {
                const Vec2 spot = at + Vec2{x * 100.0, y * 100.0};
                if (terrain.outside(spot, Realm::Overworld) || terrain.blocked(spot, Realm::Overworld)) return false;
            }
        }
        return true;
    };
    Vec2 at;
    bool open = false;
    for (double x = -20000.0; x < 20000.0 && !open; x += 250.0) {
        for (double y = -20000.0; y < 20000.0 && !open; y += 250.0) {
            at = Vec2{x, y};
            open = openRound(at);
        }
    }
    CHECK(open);
    if (!open) return;
    world.get<Transform>(body).position = at;
    world.get<Transform>(drop).realm = Realm::Overworld;
    world.get<Transform>(drop).position = at + Vec2{200.0, 0.0};
    h.step(1, {&alice});
    const Entity fake = world.get<SacrificeRunner>(drop).decoy;
    CHECK(world.isAlive(fake));
    if (!world.isAlive(fake)) return;
    CHECK(world.get<SacrificeRunner>(fake).decoyOf == drop);
    CHECK(world.get<DropItem>(fake).pickableAtMillis == world.get<DropItem>(drop).pickableAtMillis);

    // Together at first, whichever way they go; then well apart.
    double clock = h.clock;
    while (h.clock < clock + 350.0) h.step(1, {&alice});
    CHECK(world.isAlive(fake));
    if (!world.isAlive(fake)) return;
    const double together = distance(world.get<Transform>(fake).position, world.get<Transform>(drop).position);
    CHECK(together > 40.0 && together < 200.0);
    CHECK(distance(world.get<Transform>(fake).position, at) > 350.0);
    clock = h.clock;
    double apart = 0.0;
    while (h.clock < clock + 1200.0 && world.isAlive(fake)) {
        apart = std::max(apart, distance(world.get<Transform>(fake).position, world.get<Transform>(drop).position));
        h.step(1, {&alice});
    }
    CHECK(apart > 400.0);

    // Near enough to scare it again: another goes with it. Grabbed, it says so,
    // pays nothing, and the real one is still there to be had.
    while (world.isAlive(world.get<SacrificeRunner>(drop).decoy)) {
        world.get<Transform>(body).position = at + Vec2{0.0, 9000.0};
        h.step(1, {&alice});
    }
    world.get<Transform>(body).position = at;
    world.get<Transform>(drop).position = at + Vec2{200.0, 0.0};
    h.step(1, {&alice});
    const Entity second = world.get<SacrificeRunner>(drop).decoy;
    CHECK(world.isAlive(second));
    if (!world.isAlive(second)) return;
    clock = h.clock;
    while (h.clock < clock + 1000.0) h.step(1, {&alice});
    CHECK(world.isAlive(second));
    if (!world.isAlive(second)) return;
    world.get<DropItem>(second).pickableAtMillis = 0.0;
    for (int i = 0; i < 5 && world.isAlive(second); ++i) {
        world.get<Transform>(body).position = world.get<Transform>(second).position;
        h.step(1, {&alice});
    }
    CHECK(!world.isAlive(second));
    h.step(20, {&alice});
    CHECK_EQ(alice.profile().stackCount(sacrifice, Rarity::Apex), 0u);
    CHECK(world.isAlive(drop));
}

namespace {

// Seed a chat moderator.
// Time O(bytes * log records), space O(bytes).
void seedModerator(const std::string& path, const std::string& username, const std::string& password) {
    flix::testsupport::seedUser(path, username, password);
    Database db;
    std::string error;
    db.load(path, error);
    db.findUser(username)->chatModerator = true;
    db.markDirty();
    db.save();
}

} // namespace

// Check that sac_here is every admin's and /mod sac the moderators' with one wait between them.
// Time O(setup + ticks * tickCost), space O(state).
TEST(sac_here_is_every_admins_and_mod_sac_the_moderators_with_one_wait_between_them) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("sacrifice-here", [](const std::string& path) {
        flix::testsupport::seedUser(path, "boss", "password7", true, 4);
        seedModerator(path, "mona", "password7");
        seedModerator(path, "mike", "password7");
        flix::testsupport::seedUser(path, "pat", "password7");
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const std::uint16_t sacrifice = content().petalIndex(kSacrificePetalId);
    NetClient boss, mona, mike, pat;
    const std::vector<NetClient*> all{&boss, &mona, &mike, &pat};
    const char* const names[] = {"boss", "mona", "mike", "pat"};
    for (std::size_t i = 0; i < all.size(); ++i) CHECK(loginAs(h, *all[i], names[i], "password7"));
    World& world = h.server.world();
    // Collect the running sacrifices.
    // Callback time O(entities), space O(entities).
    const auto runners = [&] {
        std::vector<Entity> found;
        Query<SacrificeRunner> query{world};
        query.each([&](Entity e, SacrificeRunner& runner) {
            if (runner.decoyOf == NULL_ENTITY) found.push_back(e);
        });
        return found;
    };
    // Send a line and wait for its answer.
    // Callback time O(ticks * tickCost), space O(state).
    const auto answered = [&](NetClient& from, const std::string& command, const std::string& answer) {
        const std::uint64_t mark = from.chatSequence();
        from.sendChat(command);
        return h.stepUntil(all, [&] { return flix::testsupport::sawTextSince(from, mark, answer); }, 120);
    };

    // Nothing is laid, and no wait spent, from the title screen.
    CHECK(answered(mona, "/mod sac", "You have to be alive in a biome"));
    for (std::size_t i = 0; i < all.size(); ++i) all[i]->joinGame(1280, 720, {}, names[i]);
    CHECK(h.stepUntil(all, [&] {
        return std::all_of(all.begin(), all.end(),
                           [](const NetClient* c) { return c->status() == NetClient::Status::Playing; });
    }));
    Vec2 at;
    if (!overworldBandPoint(h.server, false, at)) { CHECK(false); return; }
    // Everybody out of the way but the one whose turn it is.
    // Callback time O(entities), space O(1).
    const auto place = [&](const char* name) {
        for (const char* other : names) {
            const Entity body = soleBody(world, other);
            if (body != NULL_ENTITY) world.get<Transform>(body).position = at + Vec2{0.0, 3000.0};
        }
        world.get<Transform>(soleBody(world, name)).position = at;
    };

    place("pat");
    CHECK(answered(pat, "/admin sac_here", "Command does not exist."));
    CHECK(answered(pat, "/mod sac", "Command does not exist."));
    CHECK(runners().empty());

    // A moderator's, and the wait it leaves is every moderator's.
    place("mona");
    CHECK(answered(mona, "/admin sac_here", "Command does not exist."));
    CHECK(runners().empty());
    CHECK(answered(mona, "/mod sac", "Sacrifice summoned. It can be caught in 15 seconds, but not by moderators."));
    CHECK(h.stepUntil(all, [&] { return sawText(pat, "An Apex crawling sacrifice has spawned in"); }));
    CHECK_EQ(runners().size(), std::size_t(1));
    CHECK(answered(mike, "/mod sac", "The next one can be summoned in 32h 0m."));
    CHECK_EQ(runners().size(), std::size_t(1));
    if (runners().size() != 1) return;
    const Entity first = runners().front();
    CHECK(world.get<DropItem>(first).notForModerators);

    // Every tier of admin's, with no wait and nobody turned away.
    place("boss");
    CHECK(answered(boss, "/admin sac_here", "Sacrifice summoned. It can be caught in 15 seconds."));
    CHECK(answered(boss, "/mod sac", "Sacrifice summoned. It can be caught in 15 seconds."));
    CHECK_EQ(runners().size(), std::size_t(3));
    for (const Entity e : runners()) {
        if (e == first) continue;
        CHECK(!world.get<DropItem>(e).notForModerators);
        world.destroy(e);
    }

    // Its fifteen seconds over, a moderator standing on it still gets nothing,
    // and a player does.
    world.get<DropItem>(first).pickableAtMillis = 0.0;
    place("mike");
    world.get<Transform>(soleBody(world, "mike")).position = world.get<Transform>(first).position;
    h.step(2, all);
    CHECK(world.isAlive(first));
    place("pat");
    world.get<Transform>(soleBody(world, "pat")).position = world.get<Transform>(first).position;
    CHECK(h.stepUntil(all, [&] { return pat.profile().stackCount(sacrifice, Rarity::Apex) == 1u; }));
    CHECK(!world.isAlive(first));

    // The wait is the database's, so it is still there after a restart.
    CHECK(h.server.database().storedTable("moderatorSacrifice")["at"].asDouble() > 0.0);
}
