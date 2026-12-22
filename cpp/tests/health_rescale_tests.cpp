// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "client/net_client.h"
#include "server/game_server.h"
#include "server_harness.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/world.h"

#include <string>

using namespace flix;

// A living flower's health is rescaled by fraction whenever its pool changes
// size -- a level, a loadout swap, a preset loaded. A sliver of a big pool (the
// 1 HP Second Chance or Undead leaves) used to round down to 0: a flower at 0
// that never died, whose petals stopped and that nothing could kill.

namespace {

// Join the named.
// Time O(T), space O(S) (including connectClient() and requestRegister()).
bool joinNamed(flix::testsupport::Harness& h, NetClient& client, const std::string& name) {
    if (!flix::testsupport::connectClient(h, client)) return false;
    client.requestRegister(name, "password9");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; })) {
        return false;
    }
    client.joinGame(1280, 720, {}, name);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; });
}

} // namespace

// Check that a flower at one HP survives its pool being rescaled.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_at_one_hp_survives_its_pool_being_rescaled) {
    flix::testsupport::Harness h("health-rescale");
    if (!h.ready) { CHECK(false); return; }
    NetClient player;
    CHECK(joinNamed(h, player, "survivor"));
    World& world = h.server.world();
    const Entity body = flix::testsupport::bodyNamed(world, "survivor");
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    // What Second Chance leaves -- 1 HP -- on a pool far bigger than the one
    // the petal pass is about to set, as a build swap that drops health petals
    // makes it.
    Health& health = world.get<Health>(body);
    health.max *= 10000.0;
    health.current = 1.0;
    h.step(2, {&player});

    const Health& after = world.get<Health>(body);
    CHECK(after.current >= 1.0);
    CHECK(after.alive());
    CHECK(after.current <= after.max);
}

// Check that a dead flower is not raised by a rescale.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dead_flower_is_not_raised_by_a_rescale) {
    flix::testsupport::Harness h("health-rescale-dead");
    if (!h.ready) { CHECK(false); return; }
    NetClient player;
    CHECK(joinNamed(h, player, "corpse"));
    World& world = h.server.world();
    const Entity body = flix::testsupport::bodyNamed(world, "corpse");
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    Health& health = world.get<Health>(body);
    health.max *= 2.0;
    health.current = 0.0;
    world.ensure<Dead>(body);
    h.step(2, {&player});
    if (world.isAlive(body)) CHECK_EQ(world.get<Health>(body).current, 0.0);
}
