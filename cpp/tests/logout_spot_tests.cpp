// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "client/net_client.h"
#include "server/db.h"
#include "server/game_server.h"
#include "server_harness.h"
#include "test_data.h"
#include "shared/game/config.h"

#include <cmath>
#include <cstdio>
#include <string>

using namespace flix;

// A player who drops while their flower is alive comes back where they were
// (GameServer::rememberLogoutSpot), with the health they left with.

namespace {

std::int64_t gSpotClock = 1'000'000'000'000;
// Get the spot clock.
// Time O(1), space O(1).
std::int64_t spotClock() { return gSpotClock; }

using flix::testsupport::connectClient;
using flix::testsupport::Harness;
using flix::testsupport::loginAs;

// Join the game as the selected player.
// Time O(T), space O(S) (including joinGame() and stepUntil()).
bool joinAs(Harness& h, NetClient& client, const std::string& name) {
    client.joinGame(1280, 720, {}, name);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; });
}

// Register and join.
// Time O(T), space O(S) (including connectClient() and requestRegister()).
bool registerAndJoin(Harness& h, NetClient& client, const std::string& name) {
    if (!connectClient(h, client)) return false;
    client.requestRegister(name, "password9");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; })) return false;
    return joinAs(h, client, name);
}

/// Open floor well away from where the body stands, and moves the body there.
/// Walk the away.
/// Time O(T), space O(S) (including findOpenSpawn()).
Vec2 walkAway(Harness& h, Entity body) {
    World& world = h.server.world();
    Transform& transform = world.get<Transform>(body);
    Rng rng(7);
    const Vec2 target = h.server.terrain().findOpenSpawn(
        rng, transform.position + Vec2{900.0, 300.0}, 30.0, transform.realm);
    transform.position = target;
    if (Motion* motion = world.tryGet<Motion>(body)) *motion = Motion{};
    return target;
}

} // namespace

// Check that a player who drops while alive comes back where they were.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_player_who_drops_while_alive_comes_back_where_they_were) {
    Harness h("logout-spot");
    if (!h.ready) { CHECK(false); return; }
    World& world = h.server.world();

    Vec2 door{};
    Vec2 left{};
    {
        NetClient first;
        CHECK(registerAndJoin(h, first, "roamer"));
        const Entity body = flix::testsupport::bodyNamed(world, "roamer");
        CHECK(body != NULL_ENTITY);
        if (body == NULL_ENTITY) return;
        door = world.get<Transform>(body).position;
        left = walkAway(h, body);
        CHECK(distance(door, left) > 400.0);
        Health& health = world.get<Health>(body);
        health.current = health.max * 0.4;
        h.step(2, {&first});
        first.disconnect();
    }
    h.step(5, {});
    CHECK(flix::testsupport::bodyNamed(world, "roamer") == NULL_ENTITY);

    NetClient back;
    CHECK(loginAs(h, back, "roamer", "password9"));
    CHECK(joinAs(h, back, "roamer"));
    const Entity body = flix::testsupport::bodyNamed(world, "roamer");
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    CHECK(distance(world.get<Transform>(body).position, left) < 2.0 * kTileSize);
    const Health& health = world.get<Health>(body);
    CHECK(std::abs(health.current / health.max - 0.4) < 0.05);

    // Used up: leaving by the menu and joining again is an ordinary door.
    back.leaveGame();
    // Check whether the client is no longer in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&back}, [&] { return back.status() != NetClient::Status::Playing; }));
    CHECK(joinAs(h, back, "roamer"));
    const Entity again = flix::testsupport::bodyNamed(world, "roamer");
    CHECK(again != NULL_ENTITY);
    if (again == NULL_ENTITY) return;
    CHECK(distance(world.get<Transform>(again).position, left) > 400.0);
}

// Check that a flower that was dead when its player dropped is not put back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_that_was_dead_when_its_player_dropped_is_not_put_back) {
    Harness h("logout-spot-dead");
    if (!h.ready) { CHECK(false); return; }
    World& world = h.server.world();

    Vec2 left{};
    {
        NetClient first;
        CHECK(registerAndJoin(h, first, "goner"));
        const Entity body = flix::testsupport::bodyNamed(world, "goner");
        CHECK(body != NULL_ENTITY);
        if (body == NULL_ENTITY) return;
        left = walkAway(h, body);
        world.get<Health>(body).current = 0;
        first.disconnect();
    }
    h.step(5, {});

    NetClient back;
    CHECK(loginAs(h, back, "goner", "password9"));
    CHECK(joinAs(h, back, "goner"));
    const Entity body = flix::testsupport::bodyNamed(world, "goner");
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    CHECK(distance(world.get<Transform>(body).position, left) > 400.0);
    const Health& health = world.get<Health>(body);
    CHECK_EQ(health.current, health.max);
}

// Check that a player away longer than two minutes comes back at a door.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_player_away_longer_than_two_minutes_comes_back_at_a_door) {
    Harness h("logout-spot-late");
    if (!h.ready) { CHECK(false); return; }
    World& world = h.server.world();
    Database& db = const_cast<Database&>(h.server.database());
    gSpotClock = 1'000'000'000'000;
    db.setClock(&spotClock);

    Vec2 left{};
    {
        NetClient first;
        CHECK(registerAndJoin(h, first, "wanderer"));
        const Entity body = flix::testsupport::bodyNamed(world, "wanderer");
        CHECK(body != NULL_ENTITY);
        if (body == NULL_ENTITY) { db.setClock(nullptr); return; }
        left = walkAway(h, body);
        first.disconnect();
    }
    h.step(5, {});
    gSpotClock += kLogoutSpotKeepMillis + 1000;

    NetClient back;
    CHECK(loginAs(h, back, "wanderer", "password9"));
    CHECK(joinAs(h, back, "wanderer"));
    const Entity body = flix::testsupport::bodyNamed(world, "wanderer");
    CHECK(body != NULL_ENTITY);
    if (body != NULL_ENTITY) CHECK(distance(world.get<Transform>(body).position, left) > 400.0);
    db.setClock(nullptr);
}

// Check that a held logout spot survives a restart and is handed out once.
// Time O(bytes + T), space O(state + S) (including database operations).
TEST(a_held_logout_spot_survives_a_restart_and_is_handed_out_once) {
    const std::string path = testsupport::tempUnique("florr-logout-spot", ".json");
    std::remove(path.c_str());
    std::string userId;
    {
        Database db;
        std::string error;
        db.load(path, error);
        db.setPasswordCost(4);
        gSpotClock = 1'000'000'000'000;
        db.setClock(&spotClock);
        const CreateResult created = db.createUser("roamer", "password7");
        CHECK(created.ok() && created.account);
        if (!created.ok() || !created.account) return;
        userId = created.account->id;
        CHECK(!db.takeLogoutSpot(userId).held());
        LogoutSpot spot;
        spot.map = "garden";
        spot.x = 1234.5;
        spot.y = -67.25;
        spot.health = 0.3;
        db.setLogoutSpot(userId, spot);
        CHECK(db.save());
    }
    {
        Database db;
        std::string error;
        CHECK(db.load(path, error));
        db.setClock(&spotClock);
        gSpotClock += kLogoutSpotKeepMillis - 1000;   // just inside the two minutes
        const LogoutSpot spot = db.takeLogoutSpot(userId);
        CHECK_EQ(spot.map, std::string("garden"));
        CHECK_EQ(spot.x, 1234.5);
        CHECK_EQ(spot.y, -67.25);
        CHECK_EQ(spot.health, 0.3);
        CHECK(!db.takeLogoutSpot(userId).held());
    }
    std::remove(path.c_str());
    std::remove((path + ".tmp").c_str());
}

// Check that a logout spot older than two minutes is forgotten.
// Time O(bytes + T), space O(state + S) (including database operations).
TEST(a_logout_spot_older_than_two_minutes_is_forgotten) {
    Database db;
    db.setPasswordCost(4);
    gSpotClock = 1'000'000'000'000;
    db.setClock(&spotClock);
    const CreateResult created = db.createUser("drifter", "password7");
    CHECK(created.ok() && created.account);
    if (!created.ok() || !created.account) return;
    const std::string userId = created.account->id;
    LogoutSpot spot;
    spot.map = "garden";
    db.setLogoutSpot(userId, spot);
    gSpotClock += kLogoutSpotKeepMillis + 1;
    CHECK(!db.takeLogoutSpot(userId).held());
    // And gone, not just passed over.
    gSpotClock -= kLogoutSpotKeepMillis;
    CHECK(!db.takeLogoutSpot(userId).held());
}
