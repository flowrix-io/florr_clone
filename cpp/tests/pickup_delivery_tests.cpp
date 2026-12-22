// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <sys/socket.h>

#include "server/systems/loot.h"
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

// A mob that falls where its flower cannot see it -- finished by poison or a
// pet after the flower walked off -- pays into the flower's bag, with the cue
// "Collected this run" counts, rather than onto the ground where it died.
// Check that a mob that dies off the flowers screen still pays it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_that_dies_off_the_flowers_screen_still_pays_it) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("offscreen-loot", [](const std::string& path) { seedUser(path, "picker", "password7"); },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(joinAs(h, client, "picker"));
    World& world = h.server.world();
    h.step(5, {&client});
    const Entity body = bodyNamed(world, "picker");
    if (body == NULL_ENTITY) { CHECK(false); return; }

    // Any live mob on the flower's map, put down three screens away.
    const Transform me = world.get<Transform>(body);
    Entity mob = NULL_ENTITY;
    Query<MobType, Transform, Health> mobs{world};
    // Find the matching mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobType& type, Transform& at, Health& health) {
        if (mob == NULL_ENTITY && at.realm == me.realm && health.alive() && !world.has<Dead>(e) &&
            !world.has<Pet>(e) && !isBossRarity(type.rarity)) {
            mob = e;
        }
    });
    CHECK(mob != NULL_ENTITY);
    if (mob == NULL_ENTITY) return;
    world.get<MobType>(mob).rarity = Rarity::Uncommon;
    const Vec2 corpseAt = me.position + Vec2{6000.0, 0.0};
    world.get<Transform>(mob).position = corpseAt;
    if (!world.has<Bounty>(mob)) world.add<Bounty>(mob);
    world.get<Bounty>(mob).credit(body, 1e12);
    world.get<Health>(mob).current = 0.0;

    std::uint64_t before = 0;
    for (const Profile::Stack& stack : client.profile().inventory) before += stack.count;
    client.view().events().clear();
    world.add<Dead>(mob, Dead{body});

    int cues = 0;
    std::uint64_t bag = before;
    // Check the updated inventory.
    // Callback time O(events + stacks + items), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        for (const ViewEvent& event : client.view().events()) {
            if (event.kind == net::EventKind::PickedUp &&
                event.otherNetId == client.view().self().netId) {
                ++cues;
            }
        }
        client.view().events().clear();
        bag = 0;
        for (const Profile::Stack& stack : client.profile().inventory) bag += stack.count;
        return cues > 0 && bag > before;
    }, 120));
    h.step(10, {&client});
    for (const ViewEvent& event : client.view().events()) {
        if (event.kind == net::EventKind::PickedUp && event.otherNetId == client.view().self().netId) {
            ++cues;
        }
    }
    bag = 0;
    for (const Profile::Stack& stack : client.profile().inventory) bag += stack.count;
    // One cue per item, and nothing left lying where it died for this flower.
    CHECK_EQ(static_cast<std::uint64_t>(cues), bag - before);
    Query<DropItem, Transform> drops{world};
    // Check each drop against the expected state.
    // Callback time O(claims), space O(1).
    drops.each([&](Entity, DropItem& item, Transform& at) {
        if (distance(at.position, corpseAt) < 200.0) CHECK(!claimed(item.eligible, body, 0));
    });
}
