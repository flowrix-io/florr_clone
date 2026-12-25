// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <sys/socket.h>

#include "pickup_fixture.h"
#include "server/systems/spawning.h"
#include "server_harness.h"

using namespace flix;
using namespace flix::testsupport;

// A pickup made while the picker's connection is backed up.
//
// A client still holding more than a couple of snapshots' worth of bytes is
// skipped (GameServer::replicate), and the events of a skipped tick used to go
// with it. Most of those are cosmetic, but the PickedUp cue is how the client
// learns an item went into its bag. Without it the item never appeared in the
// death card's "Collected this run", and the drop just vanished from the next
// snapshot as if it had expired. The connection backs up exactly when the
// fight is busiest: an apex pays ten copies of everything to everyone.

namespace {

// Join the game as the selected player.
// Time O(bytes + T), space O(bytes + S).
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

/// The viewer's own pickup cues in what the client has taken in since the last
/// call, which empties the list the way a drawn frame does.
/// Get the own pickup cues.
/// Time O(events + items), space O(1).
int ownPickupCues(NetClient& client, std::uint16_t petal) {
    int cues = 0;
    for (const ViewEvent& event : client.view().events()) {
        if (event.kind == net::EventKind::PickedUp &&
            event.otherNetId == client.view().self().netId &&
            static_cast<std::uint16_t>(event.amount) == petal) {
            ++cues;
        }
    }
    client.view().events().clear();
    return cues;
}

} // namespace

// Check that a pickup made while the connection is backed up still reaches the client.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pickup_made_while_the_connection_is_backed_up_still_reaches_the_client) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("pickup-backlog", [](const std::string& path) { seedUser(path, "picker", "password7"); },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(joinAs(h, client, "picker"));
    World& world = h.server.world();
    h.step(5, {&client});
    const Entity body = bodyNamed(world, "picker");
    if (body == NULL_ENTITY) { CHECK(false); return; }
    const std::uint16_t rose = content().petalIndex("rose");
    CHECK_EQ(ownPickupCues(client, rose), 0);
    const std::uint32_t before = client.profile().stackCount(rose, Rarity::Rare);

    // Half a megabyte of harmless notices that nobody reads yet: well past the
    // point where the server starts skipping this client, and well short of the
    // cap that would hang up on it. Loopback's socket buffers are big enough to
    // swallow all of it, so they are shrunk at both ends. Then the backlog
    // stays in the server's own queue, as it does on a slow line.
    net::Connection* theirs = h.serverEndOf(client);
    if (theirs == nullptr || client.dialer().connection() == nullptr) { CHECK(false); return; }
    const int small = 4096;
    ::setsockopt(theirs->fd(), SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
    ::setsockopt(client.dialer().connection()->fd(), SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    for (int i = 0; i < 16; ++i) {
        ByteWriter w;
        w.u8(static_cast<std::uint8_t>(net::ServerMessage::Notice));
        w.u8(static_cast<std::uint8_t>(net::NoticeSeverity::Info));
        w.str(std::string(32 * 1024, 'x'));
        theirs->send(w);
    }
    // Check the backed up.
    // Callback time O(connections), space O(1).
    const auto backedUp = [&] {
        const net::Connection* end = h.serverEndOf(client);
        return end != nullptr && end->backlogBytes() > 64u * 1024u;
    };
    CHECK(backedUp());

    // Laid at its feet, and taken on the next tick: a snapshot this client is
    // not sent.
    const Transform& at = world.get<Transform>(body);
    const Entity drop = GameServerPeer::loot(h.server).spawnDrop(world, rose, Rarity::Rare,
                                                                 at.position, at.realm, {body});
    CHECK(drop != NULL_ENTITY);
    const std::uint64_t skippedBefore = GameServerPeer::skippedSnapshots(h.server);
    h.step(2, {});
    CHECK(!world.isAlive(drop));
    // The pickup's own snapshot really was the one held back.
    CHECK(GameServerPeer::skippedSnapshots(h.server) > skippedBefore);
    CHECK(backedUp());

    // Caught up, the client has the item in its bag AND the cue that says it
    // picked it up -- once.
    int cues = 0;
    // Check whether the profile reflects the change.
    // Callback time O(events + items), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        cues += ownPickupCues(client, rose);
        return cues > 0 && client.profile().stackCount(rose, Rarity::Rare) == before + 1;
    }, 400));
    h.step(10, {&client});
    cues += ownPickupCues(client, rose);
    CHECK_EQ(cues, 1);
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Rare), before + 1);
}

// Time O(setup + ticks * tickCost), space O(state).
TEST(offscreen_pickup_sends_cues_only_for_eternal_and_higher_until_the_player_returns) {
    Harness h("offscreen-loot", [](const std::string& path) { seedUser(path, "picker", "password7"); },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(joinAs(h, client, "picker"));
    World& world = h.server.world();
    h.step(5, {&client});
    const Entity body = bodyNamed(world, "picker");
    if (body == NULL_ENTITY) { CHECK(false); return; }

    CHECK(loadPickupDrops(GameServerPeer::loot(h.server), content()));
    const Transform me = world.get<Transform>(body);
    const Entity mob = GameServerPeer::spawning(h.server).spawnMob(
        world, h.server.terrain(), content(), content().mobIndex("sponge"), Rarity::Legendary,
        me.position + Vec2{2500.0, 0.0}, me.realm, h.clock, h.probeRng, false);
    if (mob == NULL_ENTITY) { CHECK(false); return; }
    const auto rose = content().petalIndex("rose");
    const auto commonBefore = client.profile().stackCount(rose, Rarity::Common);
    client.view().events().clear();
    world.get<Bounty>(mob).credit(body, world.get<Health>(mob).max);
    world.get<Health>(mob).current = 0.0;
    world.add<Dead>(mob, Dead{body});

    int cues = 0;
    CHECK(h.stepUntil({&client}, [&] {
        cues += ownPickupCues(client, rose);
        return client.profile().stackCount(rose, Rarity::Eternal) == 1 &&
               client.profile().stackCount(rose, Rarity::Apex) == 1 && cues >= 2;
    }, 120));
    h.step(10, {&client});
    cues += ownPickupCues(client, rose);
    CHECK_EQ(cues, 2);
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Common), commonBefore);
    CHECK_EQ(client.profile().stackCount(rose, Rarity::Super), 0u);

    // Bring the two reserved drops within reach and check normal collection.
    int onGround = 0;
    Query<DropItem, Transform> drops{world};
    drops.each([&](Entity, DropItem& item, Transform& at) {
        if (item.configIndex != rose || !claimed(item.eligible, body, 0)) return;
        CHECK(item.rarity == Rarity::Common || item.rarity == Rarity::Super);
        ++onGround;
        at = world.get<Transform>(body);
    });
    CHECK_EQ(onGround, 2);
    CHECK(h.stepUntil({&client}, [&] {
        cues += ownPickupCues(client, rose);
        return client.profile().stackCount(rose, Rarity::Common) == commonBefore + 1 &&
               client.profile().stackCount(rose, Rarity::Super) == 1 && cues >= 4;
    }, 120));
    CHECK_EQ(cues, 4);
}

// A second player keeps the map running while the contributor is on the title screen.
TEST(leaving_the_game_before_a_kill_auto_collects_only_eternal_and_higher_petals) {
    Harness h("title-loot", [](const std::string& path) {
        seedUser(path, "picker", "password7");
        seedUser(path, "watcher", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient picker, watcher;
    CHECK(joinAs(h, watcher, "watcher"));
    CHECK(joinAs(h, picker, "picker"));
    World& world = h.server.world();
    const Entity body = bodyNamed(world, "picker");
    if (body == NULL_ENTITY) { CHECK(false); return; }
    CHECK(loadPickupDrops(GameServerPeer::loot(h.server), content()));
    const Transform me = world.get<Transform>(body);
    const auto owner = world.get<PlayerAccount>(body).connection;
    const Entity mob = GameServerPeer::spawning(h.server).spawnMob(
        world, h.server.terrain(), content(), content().mobIndex("sponge"), Rarity::Legendary,
        me.position + Vec2{2500.0, 0.0}, me.realm, h.clock, h.probeRng, false);
    if (mob == NULL_ENTITY) { CHECK(false); return; }
    world.get<Bounty>(mob).credit(body, world.get<Health>(mob).max);
    picker.leaveGame();
    CHECK(h.stepUntil({&picker, &watcher}, [&] { return !world.isAlive(body); }));
    if (!world.isAlive(mob)) { CHECK(false); return; }
    world.get<Health>(mob).current = 0.0;
    world.add<Dead>(mob, Dead{NULL_ENTITY});
    h.step(2, {&picker, &watcher});
    const auto& bag = GameServerPeer::record(h.server, "picker");
    CHECK_EQ(bag.itemCount(Rarity::Super, "petal_rose"), 0);
    CHECK_EQ(bag.itemCount(Rarity::Eternal, "petal_rose"), 1);
    CHECK_EQ(bag.itemCount(Rarity::Apex, "petal_rose"), 1);
    int reserved = 0;
    Query<DropItem> drops{world};
    drops.each([&](Entity, DropItem& item) {
        if (!claimed(item.eligible, NULL_ENTITY, owner)) return;
        CHECK(item.rarity == Rarity::Common || item.rarity == Rarity::Super);
        ++reserved;
    });
    CHECK_EQ(reserved, 2);
}
