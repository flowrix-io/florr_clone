// The Disguise petal, end to end: worn, the flower takes on a mob of the band
// it stands in and every viewer is told; taken off, it is a flower again.
// The aggro half is in mob_ai_tests.cpp, the roll itself in spawning_tests.cpp.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include <limits>

#include "shared/ecs/components/replication.h"
#include "test.h"
#include "server_harness.h"
#include "server/game_server_internal.h"
#include "server/systems/spawning.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

// Join the disguise test.
// Time O(T), space O(S) (including loginNew() and joinGame()).
bool joinDisguiseTest(Harness& h, NetClient& client, const char* name) {
    if (!loginNew(h, client, name, "password7")) return false;
    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; });
}

// Wear the disguise.
// Time O(bytes + T), space O(bytes + S).
void wear(Harness& h, const char* name, const char* petal, std::size_t slot = 0,
          Rarity rarity = Rarity::Common) {
    auto& record = GameServerPeer::record(h.server, name);
    record.loadout.resize(kLoadoutSlots);
    record.loadout[slot] = petalItem(petal, rarity);
    GameServerPeer::applyAccount(h.server, name);
}

// Take off.
// Time O(bytes + T), space O(bytes + S) (including record() and applyAccount()).
void takeOff(Harness& h, const char* name, std::size_t slot = 0) {
    auto& record = GameServerPeer::record(h.server, name);
    record.loadout.resize(kLoadoutSlots);
    record.loadout[slot].reset();
    GameServerPeer::applyAccount(h.server, name);
}

/// Carries `name` onto band ground and keeps it alive there: a bare flower in
/// a band is dead to its mobs in seconds, long before a slow reload runs out.
/// Set up the stand-in band.
/// Time O(bytes + T), space O(bytes + S).
void standInBand(Harness& h, const char* name) {
    Vec2 at;
    CHECK(GameServerPeer::spawning(h.server)
              .randomBandPoint(h.server.terrain(), Realm::Overworld, h.probeRng, at));
    CHECK(GameServerPeer::carry(h.server, name, Realm::Overworld, at));
    const Entity body = GameServerPeer::bodyOf(h.server, name);
    if (Health* health = h.server.world().tryGet<Health>(body)) {
        health->invulnerableUntilMillis = std::numeric_limits<double>::infinity();
    }
}

// Check whether the entry has already been seen.
// Time O(1), space O(1) (expected).
const RemoteEntity* seen(const NetClient& client, Entity body, World& world) {
    const NetId* id = world.tryGet<NetId>(body);
    if (id == nullptr) return nullptr;
    const auto& entities = client.view().entities();
    const auto it = entities.find(id->value);
    return it == entities.end() ? nullptr : &it->second;
}

} // namespace

// Check that the disguise petal is shipped as a worn petal.
// Time O(setup + T), space O(state + S).
TEST(the_disguise_petal_is_shipped_as_a_worn_petal) {
    Harness h("disguise-content", {}, dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    const std::uint16_t index = content().petalIndex("disguise");
    CHECK(index != kInvalidIndex);
    if (index == kInvalidIndex) return;
    const PetalConfig& config = content().petal(index);
    CHECK(petalDisguises(config));
    CHECK(config.noPhysics);
    CHECK_EQ(config.count, 0);
    // 20 s up to ultra; past it, a better petal only reloads faster.
    for (const Rarity tier : {Rarity::Common, Rarity::Rare, Rarity::Legendary, Rarity::Ultra}) {
        CHECK_NEAR(content().petalStats(index, tier).reloadMillis, 20000.0, 1e-6);
    }
    CHECK_NEAR(content().petalStats(index, Rarity::Super).reloadMillis, 15000.0, 1e-6);
    CHECK_NEAR(content().petalStats(index, Rarity::Eternal).reloadMillis, 10000.0, 1e-6);
    CHECK_NEAR(content().petalStats(index, Rarity::Apex).reloadMillis, 5000.0, 1e-6);
    CHECK_NEAR(content().petalStats(index, Rarity::Universal).reloadMillis, 1000.0, 1e-6);
}

// Check that a disguise goes up only once its reload has run out.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_disguise_goes_up_only_once_its_reload_has_run_out) {
    Harness h("disguise-reload", {}, dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    NetClient alice;
    CHECK(joinDisguiseTest(h, alice, "alice"));
    World& world = h.server.world();
    const Entity body = GameServerPeer::bodyOf(h.server, "alice");
    standInBand(h, "alice");

    wear(h, "alice", "disguise");
    const double equipped = h.clock;
    // Most of a common's 20 s: still reloading, still a flower.
    h.step(net::kTicksPerSecond * 19, {&alice});
    CHECK(!world.get<PlayerVisuals>(body).disguised());
    // Check whether the player is disguised.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return world.get<PlayerVisuals>(body).disguised(); },
                      net::kTicksPerSecond * 3));
    CHECK(h.clock - equipped >= 20000.0 - net::kTickMillis);
}

// Check that a worn disguise takes on a mob of the band and every viewer sees it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_worn_disguise_takes_on_a_mob_of_the_band_and_every_viewer_sees_it) {
    Harness h("disguise-worn", {}, dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    NetClient alice, bob;
    CHECK(joinDisguiseTest(h, alice, "alice"));
    CHECK(joinDisguiseTest(h, bob, "bob"));
    const std::vector<NetClient*> clients{&alice, &bob};
    World& world = h.server.world();

    // Both on band ground, side by side, so each is in the other's view.
    Vec2 at;
    CHECK(GameServerPeer::spawning(h.server)
              .randomBandPoint(h.server.terrain(), Realm::Overworld, h.probeRng, at));
    CHECK(GameServerPeer::carry(h.server, "alice", Realm::Overworld, at));
    CHECK(GameServerPeer::carry(h.server, "bob", Realm::Overworld, at + Vec2{60.0, 0.0}));
    h.step(3, clients);
    const Entity body = GameServerPeer::bodyOf(h.server, "alice");
    CHECK(!world.get<PlayerVisuals>(body).disguised());

    wear(h, "alice", "disguise", 0, Rarity::Universal);   // a 1 s reload
    // Check whether the player is disguised.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] { return world.get<PlayerVisuals>(body).disguised(); }, 60));
    const PlayerVisuals rolled = world.get<PlayerVisuals>(body);
    CHECK(rolled.disguiseMob < content().mobCount());
    CHECK(!content().mob(rolled.disguiseMob).neverAmbient);

    // Told to everyone, its own player included.
    // Check whether the player is disguised.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] {
        const RemoteEntity* bySelf = seen(alice, body, world);
        const RemoteEntity* byOther = seen(bob, body, world);
        return bySelf != nullptr && byOther != nullptr && bySelf->disguised() &&
               byOther->disguised();
    }));
    const RemoteEntity* byOther = seen(bob, body, world);
    CHECK(byOther != nullptr);
    if (byOther != nullptr) {
        CHECK_EQ(byOther->disguiseMob, rolled.disguiseMob);
        CHECK(byOther->disguiseRarity == rolled.disguiseRarity);
    }

    // The look is the one the petal went on with, wherever the flower goes:
    // walking on does not roll it again.
    Vec2 elsewhere;
    CHECK(GameServerPeer::spawning(h.server)
              .randomBandPoint(h.server.terrain(), Realm::Overworld, h.probeRng, elsewhere));
    CHECK(GameServerPeer::carry(h.server, "alice", Realm::Overworld, elsewhere));
    h.step(10, clients);
    CHECK_EQ(world.get<PlayerVisuals>(body).disguiseMob, rolled.disguiseMob);
    CHECK(world.get<PlayerVisuals>(body).disguiseRarity == rolled.disguiseRarity);

    // Off the bar, it is a flower again, on the wire too.
    takeOff(h, "alice");
    // Check the player's disguise.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] { return !world.get<PlayerVisuals>(body).disguised(); }, 20));
    // Check whether the player is disguised.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] {
        const RemoteEntity* bySelf = seen(alice, body, world);
        return bySelf != nullptr && !bySelf->disguised();
    }));
}

// Check that a disguise is as strong as the best disguise petal worn.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_disguise_is_as_strong_as_the_best_disguise_petal_worn) {
    Harness h("disguise-tier", {}, dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    NetClient alice;
    CHECK(joinDisguiseTest(h, alice, "alice"));
    World& world = h.server.world();
    const Entity body = GameServerPeer::bodyOf(h.server, "alice");
    standInBand(h, "alice");

    wear(h, "alice", "disguise", 0, Rarity::Eternal);    // a 10 s reload
    // Check whether the player is disguised.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return world.get<PlayerVisuals>(body).disguised(); },
                      net::kTicksPerSecond * 12));
    CHECK(world.get<PlayerVisuals>(body).disguisePetalRarity == Rarity::Eternal);
    const std::uint16_t look = world.get<PlayerVisuals>(body).disguiseMob;

    // A better one beside it sets the tier once it has reloaded, and the look
    // already up stays.
    wear(h, "alice", "disguise", 1, Rarity::Apex);       // a 5 s reload
    // Check the expected disguise petal rarity.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        return world.get<PlayerVisuals>(body).disguisePetalRarity == Rarity::Apex;
    }, net::kTicksPerSecond * 7));
    CHECK_EQ(world.get<PlayerVisuals>(body).disguiseMob, look);

    // The rule itself: strictly below the petal, and never past ultra.
    const PlayerVisuals& visuals = world.get<PlayerVisuals>(body);
    CHECK(visuals.fools(look, Rarity::Epic));
    CHECK(visuals.fools(look, Rarity::Ultra));
    CHECK(!visuals.fools(look, Rarity::Super));
    CHECK(!visuals.fools(look, Rarity::Eternal));
    CHECK(!visuals.fools(look, Rarity::Apex));
    CHECK(PlayerVisuals::foolsTier(Rarity::Epic, Rarity::Legendary));
    CHECK(!PlayerVisuals::foolsTier(Rarity::Legendary, Rarity::Legendary));
    CHECK(!PlayerVisuals::foolsTier(Rarity::Super, Rarity::Universal));
}

// Check that a disguise waits for band ground to roll.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_disguise_waits_for_band_ground_to_roll) {
    // Nothing grows where no band is drawn, so there is nothing to pass for:
    // the petal does nothing until the flower walks into a band.
    Harness h("disguise-no-band", {}, dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    NetClient alice;
    CHECK(joinDisguiseTest(h, alice, "alice"));
    World& world = h.server.world();
    const Entity body = GameServerPeer::bodyOf(h.server, "alice");
    SpawnSystem& spawner = GameServerPeer::spawning(h.server);

    // An open point no band covers, found by asking the spawner itself.
    Vec2 open;
    bool found = false;
    for (int i = 0; i < 400 && !found; ++i) {
        const Vec2 probe = h.server.terrain().findOpenSpawn(
            h.probeRng, {h.probeRng.range(0.05, 0.95) * kWorldSize, h.probeRng.range(0.05, 0.95) * kWorldSize},
            200.0, Realm::Overworld);
        Rng scratch{7};
        if (spawner.rollDisguise(content(), probe, Realm::Overworld, scratch).mobIndex ==
            kInvalidIndex) {
            open = probe;
            found = true;
        }
    }
    CHECK(found);
    if (!found) return;
    CHECK(GameServerPeer::carry(h.server, "alice", Realm::Overworld, open));
    wear(h, "alice", "disguise", 0, Rarity::Universal);   // a 1 s reload
    h.step(net::kTicksPerSecond * 3, {&alice});
    CHECK(!world.get<PlayerVisuals>(body).disguised());

    Vec2 band;
    CHECK(spawner.randomBandPoint(h.server.terrain(), Realm::Overworld, h.probeRng, band));
    CHECK(GameServerPeer::carry(h.server, "alice", Realm::Overworld, band));
    // Check whether the player is disguised.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return world.get<PlayerVisuals>(body).disguised(); }, 20));
}
