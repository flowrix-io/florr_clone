// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"
#include "server_harness.h"
#include "server/game_server_internal.h"
#include "shared/game/hel.h"
#include "shared/game/petal_effects.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

// Join the Hel test.
// Time O(T), space O(S) (including loginNew() and joinGame()).
bool joinHelTest(Harness& h, NetClient& client, const char* name) {
    if (!loginNew(h, client, name, "password7")) return false;
    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; });
}

// Wear the corruption.
// Time O(bytes + T), space O(bytes + S).
void wearCorruption(Harness& h, const char* name, Rarity rarity, std::size_t slot = 0) {
    auto& record = GameServerPeer::record(h.server, name);
    record.loadout.resize(kLoadoutSlots);
    record.loadout[slot] = petalItem("corruption", rarity);
    GameServerPeer::applyAccount(h.server, name);
}

// Get the marking petal.
// Time O(bytes), space O(bytes).
Entity markingPetal(Harness& h, Entity owner, Entity corpse, Rarity rarity) {
    World& world = h.server.world();
    const Transform at = world.get<Transform>(corpse);
    const Entity petal = world.create();
    PetalInstance instance;
    instance.owner = owner;
    instance.configIndex = content().petalIndex("dark_mark");
    instance.rarity = rarity;
    instance.slot = 0;
    world.add<PetalTag>(petal);
    world.add<PetalInstance>(petal, instance);
    world.add<Transform>(petal, at);
    world.add<Health>(petal, Health{100, 100});
    world.add<Body>(petal, Body{12, 1});
    world.add<Faction>(petal, Faction{Team::Players, false});
    return petal;
}

// Build the down.
// Time O(1), space O(1).
void down(Harness& h, Entity body) {
    h.server.world().get<Health>(body).current = 0;
    h.server.world().ensure<Dead>(body);
}

} // namespace

// Check that Hel corruption eternal spends one equipped copy not the bag and never retriggers.
// Time O(setup + T), space O(state + S).
TEST(hel_corruption_eternal_spends_one_equipped_copy_not_the_bag_and_never_retriggers) {
    Harness h("hel-corruption-eternal", {}, dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    NetClient alice; CHECK(joinHelTest(h, alice, "alice"));
    const Entity body = GameServerPeer::bodyOf(h.server, "alice");
    GameServerPeer::record(h.server, "alice").setItemCount(Rarity::Eternal, "petal_corruption", 4);
    wearCorruption(h, "alice", Rarity::Eternal);
    GameServerPeer::activateHelCorruption(h.server, "alice");
    CHECK(!GameServerPeer::record(h.server, "alice").loadout[0]);
    CHECK_EQ(GameServerPeer::record(h.server, "alice").itemCount(Rarity::Eternal, "petal_corruption"), 4);
    CHECK(h.server.world().get<PlayerVisuals>(body).corrupted);
    CHECK(h.server.world().get<PlayerVisuals>(body).corruptionHarmless);
    const double grace = h.server.world().get<PlayerVisuals>(body).corruptionHarmlessUntilMillis;
    // Equipping a second copy while already corrupted leaves that copy alone.
    wearCorruption(h, "alice", Rarity::Eternal);
    for (int i = 0; i < 5; ++i) GameServerPeer::activateHelCorruption(h.server, "alice");
    CHECK(GameServerPeer::record(h.server, "alice").loadout[0].has_value());
    CHECK_EQ(h.server.world().get<PlayerVisuals>(body).corruptionHarmlessUntilMillis, grace);
    CHECK(GameServerPeer::record(h.server, "alice").extra[kHelCorruptionKey].asBool());
}

// Check that Hel corruption apex converts pet beetles and universal adds a local aura.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hel_corruption_apex_converts_pet_beetles_and_universal_adds_a_local_aura) {
    Harness h("hel-corruption-reusable", {}, dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    NetClient alice, bob;
    CHECK(joinHelTest(h, alice, "alice"));
    CHECK(joinHelTest(h, bob, "bob"));
    auto& world = h.server.world();
    const Entity body = GameServerPeer::bodyOf(h.server, "alice");
    const Entity neighbor = GameServerPeer::bodyOf(h.server, "bob");
    const std::vector<NetClient*> clients{&alice, &bob};
    if (!body || !neighbor) return;
    wearCorruption(h, "alice", Rarity::Eternal, kLoadoutActiveSlots);
    h.step(1, clients);
    CHECK(!world.get<PlayerVisuals>(body).isCorrupted());
    CHECK(GameServerPeer::record(h.server, "alice").loadout[kLoadoutActiveSlots].has_value());
    wearCorruption(h, "alice", Rarity::Super);
    h.step(1, clients);
    CHECK(!world.get<PlayerVisuals>(body).isCorrupted());

    const auto beetle = content().mobIndex("beetle");
    const auto helBeetle = content().mobIndex("hel_beetle");
    GameServerPeer::record(h.server, "alice").loadout[1] = petalItem("beetle_egg", Rarity::Rare);
    GameServerPeer::applyAccount(h.server, "alice");
    Entity summon = NULL_ENTITY;
    Query<Pet, MobType> summons{world};
    // Check the expected summon.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil(clients, [&] {
        // Check the matching summon.
        // Callback time O(1), space O(1).
        summons.each([&](Entity e, Pet& pet, MobType& type) {
            if (pet.owner == body && type.configIndex == beetle) summon = e;
        });
        return summon != NULL_ENTITY;
    }, 340));
    if (summon == NULL_ENTITY) return;

    world.get<Transform>(neighbor) = world.get<Transform>(body);
    wearCorruption(h, "alice", Rarity::Apex);
    h.step(1, clients);
    CHECK(world.get<PlayerVisuals>(body).isCorrupted());
    CHECK(!world.get<PlayerVisuals>(neighbor).isCorrupted());
    CHECK_EQ(world.get<MobType>(summon).configIndex, helBeetle);
    CHECK_EQ(world.get<Pet>(summon).owner, body);
    CHECK(GameServerPeer::record(h.server, "alice").loadout[0].has_value());

    world.get<Transform>(neighbor) = world.get<Transform>(body);
    wearCorruption(h, "alice", Rarity::Universal);
    h.step(1, clients);
    CHECK(world.get<PlayerVisuals>(neighbor).corruptionNearby);
    CHECK_EQ(world.get<MobType>(summon).configIndex, helBeetle);
    CHECK(GameServerPeer::record(h.server, "alice").loadout[0].has_value());

    GameServerPeer::record(h.server, "alice").loadout[0].reset();
    GameServerPeer::applyAccount(h.server, "alice");
    h.step(1, clients);
    CHECK(!world.get<PlayerVisuals>(body).isCorrupted());
    CHECK(!world.get<PlayerVisuals>(neighbor).isCorrupted());
    CHECK_EQ(world.get<MobType>(summon).configIndex, beetle);
}

// Check that Hel corruption carries the same life without buying new grace and death clears it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hel_corruption_carries_the_same_life_without_buying_new_grace_and_death_clears_it) {
    Harness h("hel-corruption-life", {}, dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    NetClient alice; CHECK(joinHelTest(h, alice, "alice"));
    const Entity body = GameServerPeer::bodyOf(h.server, "alice");
    wearCorruption(h, "alice", Rarity::Eternal);
    GameServerPeer::activateHelCorruption(h.server, "alice");
    const Entity arriving = h.server.world().create();
    h.server.world().add<PlayerVisuals>(arriving);
    GameServerPeer::record(h.server, "alice").extra[kHelCorruptionGraceKey] =
        static_cast<double>(h.server.database().nowMillis()) - 1;
    GameServerPeer::restoreHelCorruption(h.server, "alice", arriving);
    CHECK(h.server.world().get<PlayerVisuals>(arriving).corrupted);
    CHECK(!h.server.world().get<PlayerVisuals>(arriving).corruptionHarmless);
    down(h, body);
    h.step(1, {&alice});
    CHECK(!GameServerPeer::record(h.server, "alice").extra[kHelCorruptionKey].asBool());
    CHECK(!h.server.world().get<PlayerVisuals>(body).corrupted);
    CHECK(!GameServerPeer::record(h.server, "alice").loadout[0]);
}

// Check that Hel dark mark automatically binds a nearby fallen player during play.
// Time O(setup + T), space O(state + S).
TEST(hel_dark_mark_automatically_binds_a_nearby_fallen_player) {
    Harness h("hel-mark-enabled", {}, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    NetClient alice, bob;
    CHECK(joinHelTest(h, alice, "alice"));
    CHECK(joinHelTest(h, bob, "bob"));
    const Entity owner = GameServerPeer::bodyOf(h.server, "alice");
    const Entity target = GameServerPeer::bodyOf(h.server, "bob");
    down(h, target);
    const Entity source = markingPetal(h, owner, target, Rarity::Super);

    GameServerPeer::serviceHel(h.server, h.clock);
    CHECK_EQ(GameServerPeer::darkMarks(h.server).size(), 1u);
    CHECK_EQ(h.server.world().get<Health>(source).current, 0);
    CHECK(h.server.world().has<Dead>(target));
    GameServerPeer::serviceHel(h.server, h.clock);
    CHECK_EQ(GameServerPeer::darkMarks(h.server).size(), 1u);
}

// Check that Hel dark mark waits then revives in Hel and confinement blocks escape and respawn
// choices.
// Time O(setup + T), space O(state + S).
TEST(hel_dark_mark_waits_then_revives_in_hel_and_confinement_blocks_escape_and_respawn_choices) {
    Harness h("hel-mark-complete", {}, dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    NetClient alice, bob;
    CHECK(joinHelTest(h, alice, "alice")); CHECK(joinHelTest(h, bob, "bob"));
    const Entity owner = GameServerPeer::bodyOf(h.server, "alice");
    const Entity target = GameServerPeer::bodyOf(h.server, "bob");
    const Vec2 before = h.server.world().get<Transform>(target).position;
    down(h, target);
    const Entity source = markingPetal(h, owner, target, Rarity::Super);
    GameServerPeer::serviceHel(h.server, h.clock);
    CHECK_EQ(GameServerPeer::darkMarks(h.server).size(), 1u);
    const auto placed = GameServerPeer::darkMarks(h.server).front();
    CHECK_EQ(placed.activatesAtMillis - h.clock, 4000);
    CHECK(h.server.world().has<LoosePetal>(placed.petal));
    CHECK_EQ(h.server.world().get<Health>(source).current, 0);
    GameServerPeer::serviceHel(h.server, placed.activatesAtMillis - 1);
    CHECK(h.server.world().has<Dead>(target));
    CHECK(h.server.world().get<Transform>(target).realm == Realm::Overworld);
    GameServerPeer::serviceHel(h.server, placed.activatesAtMillis);
    CHECK(GameServerPeer::darkMarks(h.server).empty());
    CHECK(!h.server.world().isAlive(placed.petal));
    CHECK(!h.server.world().has<Dead>(target));
    CHECK(h.server.world().get<Health>(target).current > 0);
    bool found = false;
    const Realm hel = h.server.worldMaps().realmOfId("hel", found);
    CHECK(found);
    CHECK(h.server.world().get<Transform>(target).realm == hel);
    CHECK(GameServerPeer::spawnRealmFor(h.server, "bob") == hel);
    const double until = GameServerPeer::record(h.server, "bob").extra[kHelConfinementKey].asDouble();
    CHECK_EQ(kDarkMarkConfinementMillis, 300000.0);
    CHECK_NEAR(until - h.server.database().nowMillis(), 300000.0, 1000);
    GameServerPeer::carry(h.server, "bob", Realm::Overworld, before);
    CHECK(h.server.world().get<Transform>(target).realm == hel);
    GameServerPeer::record(h.server, "bob").extra[kHelConfinementKey] =
        static_cast<double>(h.server.database().nowMillis()) - 1;
    GameServerPeer::carry(h.server, "bob", Realm::Overworld, before);
    CHECK(h.server.world().get<Transform>(target).realm == Realm::Overworld);
}

// Check that Hel dark mark destroyed or revived target never completes and does not retarget.
// Time O(setup + T), space O(state + S).
TEST(hel_dark_mark_destroyed_or_revived_target_never_completes_and_does_not_retarget) {
    Harness h("hel-mark-cancel", {}, dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    NetClient alice, bob;
    CHECK(joinHelTest(h, alice, "alice")); CHECK(joinHelTest(h, bob, "bob"));
    const Entity owner = GameServerPeer::bodyOf(h.server, "alice");
    const Entity target = GameServerPeer::bodyOf(h.server, "bob");
    down(h, target);
    for (int reason = 0; reason < 4; ++reason) {
        const Entity source = markingPetal(h, owner, target, Rarity::Apex);
        CHECK(GameServerPeer::placeDarkMark(h.server, source, target, h.clock));
        const auto placed = GameServerPeer::darkMarks(h.server).back();
        if (reason == 0) h.server.world().get<Health>(placed.petal).current = 0;
        if (reason == 1) {
            h.server.world().remove<Dead>(target);
            h.server.world().get<Health>(target).current = 100;
        }
        if (reason == 2) h.server.world().get<Transform>(target).realm = Realm::Maze;
        if (reason == 3) h.server.world().ensure<Unrevivable>(target).untilMillis =
            placed.activatesAtMillis + 10000;
        GameServerPeer::serviceHel(h.server, placed.activatesAtMillis + 1);
        CHECK(GameServerPeer::darkMarks(h.server).empty());
        CHECK(!h.server.world().isAlive(placed.petal));
        CHECK_EQ(GameServerPeer::record(h.server, "bob").extra[kHelConfinementKey].asDouble(), 0);
        h.server.world().get<Transform>(target).realm = Realm::Overworld;
        if (h.server.world().has<Unrevivable>(target)) h.server.world().remove<Unrevivable>(target);
        down(h, target);
    }
}

// Check that Hel dark mark disconnect invalidates the placed target.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hel_dark_mark_disconnect_invalidates_the_placed_target) {
    Harness h("hel-mark-disconnect", {}, dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    NetClient alice, bob;
    CHECK(joinHelTest(h, alice, "alice")); CHECK(joinHelTest(h, bob, "bob"));
    const Entity owner = GameServerPeer::bodyOf(h.server, "alice");
    const Entity target = GameServerPeer::bodyOf(h.server, "bob");
    down(h, target);
    const Entity source = markingPetal(h, owner, target, Rarity::Super);
    CHECK(GameServerPeer::placeDarkMark(h.server, source, target, h.clock));
    const auto placed = GameServerPeer::darkMarks(h.server).front();
    bob.disconnect();
    // Check whether the player has an active session.
    // Callback time O(sessions * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return GameServerPeer::sessionOf(h.server, "bob") == nullptr; }));
    GameServerPeer::serviceHel(h.server, placed.activatesAtMillis + 1);
    CHECK(GameServerPeer::darkMarks(h.server).empty());
    CHECK(!h.server.world().isAlive(placed.petal));
}

// Check that Hel confined shard arrival ignores stale trial and preserves corruption only for
// walks.
// Time O(setup + T), space O(state + S).
TEST(hel_confined_shard_arrival_ignores_stale_trial_and_preserves_corruption_only_for_walks) {
    for (const auto how : {cluster::FlowerState::How::Join, cluster::FlowerState::How::Walk}) {
        Harness h("hel-shard-arrival", {}, dataDir(), 0);
        CHECK(h.ready); if (!h.ready) return;
        NetClient alice;
        CHECK(loginNew(h, alice, "alice", "password7"));
        auto& record = GameServerPeer::record(h.server, "alice");
        record.extra[kHelConfinementKey] = static_cast<double>(h.server.database().nowMillis()) + 300000;
        record.extra[kHelCorruptionKey] = true;
        record.extra[kHelCorruptionGraceKey] = static_cast<double>(h.server.database().nowMillis()) - 1;
        bool found = false;
        const Realm hel = h.server.worldMaps().realmOfId("hel", found);
        CHECK(found);
        cluster::FlowerState state;
        state.how = how;
        state.realm = hel;
        state.trialFloor = 1;
        state.spawnChoice = kTrialsSpawnChoice;
        state.prestige = true;
        net::Connection* connection = h.serverEndOf(alice);
        CHECK(connection != nullptr); if (!connection) return;
        GameServerPeer::enterFromShard(h.server, "alice", *connection, state);
        const Session* session = GameServerPeer::sessionOf(h.server, "alice");
        CHECK(session != nullptr); if (!session) return;
        CHECK(session->playing());
        CHECK_EQ(session->trialFloor, 0);
        CHECK(!session->prestige);
        CHECK(session->spawnChoice.empty());
        CHECK(h.server.world().get<Transform>(session->entity).realm == hel);
        const PlayerVisuals& visuals = h.server.world().get<PlayerVisuals>(session->entity);
        CHECK_EQ(visuals.corrupted, how == cluster::FlowerState::How::Walk);
        CHECK(!visuals.corruptionHarmless);
    }
}
