// The splitter petal, end to end on a real server.
//
// Four claims, and they are the whole feature:
//
//   * EQUIPPING it splits the flower, with no reload paid and no message sent
//     -- the split follows the loadout.
//   * The two halves are placed on either side of the petal's own cut line,
//     which its artwork draws vertically: one left, one right.
//   * CLICKING the loaded petal hands control to the other half and spends the
//     slot, so switching costs a reload and wearing it does not.
//   * The two halves are one person: they cannot hurt each other, they are
//     each other's squadmates, and no other squad will take them.
//
// Everything below the socket is the shipping path -- a real GameServer, a
// real NetClient, the real protocol.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <cmath>
#include <string>
#include <vector>

#include "client/net_client.h"
#include "server/game_server.h"
#include "server/loot_eligibility.h"
#include "server_harness.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"
#include "shared/game/config.h"
#include "shared/game/shop.h"

using namespace flix;

namespace {

using flix::testsupport::GameServerPeer;
using flix::testsupport::Harness;
using flix::testsupport::loginNew;

/// Every flower in the world belonging to `username`, however many bodies it
/// is steering. The test asks the WORLD rather than the session table because
/// "how many bodies does this account have" is exactly what is under test.
/// Get the bodies named.
/// Time O(bodies * bytes), space O(1).
std::vector<Entity> bodiesNamed(World& world, const std::string& username) {
    std::vector<Entity> found;
    Query<PlayerTag, PlayerAccount> bodies{world};
    // Collect bodies belonging to the player.
    // Callback time O(bytes), space O(1) (amortized).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.userId == username || account.username == username) found.push_back(e);
    });
    return found;
}

/// The one body a just-joined client owns.
/// Get the sole body.
/// Time O(bodies * bytes), space O(1).
Entity soleBody(World& world, const std::string& name) {
    const std::vector<Entity> found = bodiesNamed(world, name);
    return found.size() == 1 ? found.front() : NULL_ENTITY;
}

/// Equips a splitter the way a player does: a petal into the account's bag,
/// then a SetLoadout message.
///
/// Deliberately NOT a write into the live body's Loadout, which is the
/// shortcut the sponge and root tests take. A splitter's second body is built
/// from the ACCOUNT RECORD, so a petal that exists only on one body's
/// component is a splitter the clone does not wear -- and then switching to
/// the clone merges the flower straight back together. The real path is the
/// only one that tests the real thing.
/// Equip the splitter.
/// Time O(bytes + T), space O(bytes + S).
bool equipSplitter(Harness& h, NetClient& client, const char* account, std::uint16_t splitter) {
    if (!h.server.grantAdmin(client.sessionToken())) return false;
    client.sendChat(std::string("/admin give ") + account + " " + kSplitterPetalId + " common 1");
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] {
            return client.profile().stackCount(splitter, Rarity::Common) > 0;
        })) {
        return false;
    }
    client.setLoadoutSlot(0, splitter, Rarity::Common);
    // Check the updated loadout.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] {
        return !client.profile().loadout.empty() &&
               client.profile().loadout[0].petalIndex == splitter;
    });
}

/// Every live pet whose owner is `body`.
/// Get the pets.
/// Time O(pets), space O(1).
std::vector<Entity> petsOf(World& world, Entity body) {
    std::vector<Entity> found;
    Query<Pet> pets{world};
    // Collect matching pets.
    // Callback time O(1), space O(1) (amortized).
    pets.each([&](Entity e, Pet& pet) {
        if (pet.owner == body && !world.has<Dead>(e)) found.push_back(e);
    });
    return found;
}

/// Pets whose owner is no longer in the world. An ownerless pet wanders for
/// good, so any of these is a leaked summon.
/// Get the orphaned pets.
/// Time O(pets), space O(1).
std::size_t orphanedPets(World& world) {
    std::size_t orphans = 0;
    Query<Pet> pets{world};
    // Count matching pets.
    // Callback time O(1), space O(1).
    pets.each([&](Entity, Pet& pet) {
        if (!world.isAlive(pet.owner)) ++orphans;
    });
    return orphans;
}

/// Splits `account`'s flower, puts an egg in slot 1 -- which, through the one
/// shared account, both halves wear -- and waits for BOTH halves to hatch.
/// Returns the parked half, or NULL_ENTITY if any step failed.
/// Split with pets on both halves.
/// Time O(bodies + bytes + T), space O(bytes + S).
Entity splitWithPetsOnBothHalves(Harness& h, NetClient& client, const char* account) {
    World& world = h.server.world();
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    const std::uint16_t egg = content().petalIndex("soldier_ant_egg");
    if (splitter == kInvalidIndex || egg == kInvalidIndex) return NULL_ENTITY;

    if (!equipSplitter(h, client, account, splitter)) return NULL_ENTITY;
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(bytes).
    if (!h.stepUntil({&client}, [&] { return bodiesNamed(world, account).size() == 2; })) {
        return NULL_ENTITY;
    }
    client.sendChat(std::string("/admin give ") + account + " soldier_ant_egg common 1");
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] {
            return client.profile().stackCount(egg, Rarity::Common) > 0;
        })) {
        return NULL_ENTITY;
    }
    client.setLoadoutSlot(1, egg, Rarity::Common);
    // Past the egg's equip cooldown, on both halves. A pet that has hatched
    // is kept out of harm's way until the other half's has too: a wild mob at
    // the door can kill a common soldier ant first, and whether one is about
    // depends on everything else the world's dice were spent on. The roads
    // out under test destroy the pets; none of them hurts one.
    // Check the updated health.
    // Callback time O(entities * pets + bodies * bytes), space O(bytes).
    if (!h.stepUntil({&client}, [&] {
            const std::vector<Entity> halves = bodiesNamed(world, account);
            if (halves.size() != 2) return false;
            bool both = true;
            for (const Entity half : halves) {
                const std::vector<Entity> pets = petsOf(world, half);
                for (const Entity pet : pets) {
                    world.get<Health>(pet).invulnerableUntilMillis = 1e18;
                }
                if (pets.empty()) both = false;
            }
            return both;
        }, 600)) {
        return NULL_ENTITY;
    }

    const std::uint32_t steered = client.view().self().netId;
    for (const Entity half : bodiesNamed(world, account)) {
        if (world.get<NetId>(half).value != steered) return half;
    }
    return NULL_ENTITY;
}

} // namespace

// Check that equipping a splitter cuts the flower along the petals line.
// Time O(setup + ticks * tickCost), space O(state).
TEST(equipping_a_splitter_cuts_the_flower_along_the_petals_line) {
    Harness h("splitter-equip", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const Entity original = soleBody(world, "alice");
    CHECK(original != NULL_ENTITY);
    if (original == NULL_ENTITY) return;

    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    CHECK(splitter != kInvalidIndex);
    if (splitter == kInvalidIndex) return;

    // No use, no chord, no reload: wearing it is what splits you. Budgeted at
    // a handful of ticks rather than the default four hundred, because "as
    // soon as it is equipped" is the claim -- a version that waited out the
    // petal's ten-second cooldown would pass an open-ended wait.
    CHECK(equipSplitter(h, alice, "alice", splitter));
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }, 5));
    const std::vector<Entity> halves = bodiesNamed(world, "alice");
    CHECK_EQ(halves.size(), std::size_t{2});
    if (halves.size() != 2) return;

    // The petal's artwork is a flower clipped by a vertical line, so the cut
    // is vertical and the halves are a LEFT one and a RIGHT one: same row,
    // one body's width apart. Measured on the tick the split happened, before
    // the ordinary body separation has had anything to say about it.
    const Vec2 a = world.get<Transform>(halves[0]).position;
    const Vec2 b = world.get<Transform>(halves[1]).position;
    const double radius = world.get<Body>(halves[0]).radius;
    CHECK(std::fabs(a.y - b.y) < 1.0);
    CHECK(std::fabs(std::fabs(a.x - b.x) - radius * 2.0) < 1.0);

    // And it did not wait for a reload -- it split THROUGH one. Every slot
    // serves a full cooldown the moment its contents change, equipping
    // included (PetalSystem::reconcileSlots), so the flower coming apart while
    // that one is still running is the proof that wearing the petal is the
    // whole trigger. Switching halves is the part that has to wait for it.
    CHECK(world.get<Loadout>(original).slots[0].broken);
}

// Time O(setup + ticks * tickCost), space O(state).
TEST(rot_speed_applies_to_new_and_existing_split_halves) {
    Harness h("splitter-rot-speed", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    CHECK(h.stepUntil({&alice}, [&] { return alice.selfPlaced(); }));
    CHECK(flix::testsupport::say(h, alice, "/rot-speed 0.75"));
    CHECK(equipSplitter(h, alice, "alice", content().petalIndex(kSplitterPetalId)));
    World& world = h.server.world();
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }));
    const auto halves = bodiesNamed(world, "alice");
    for (Entity body : halves) CHECK_NEAR(world.get<PlayerInput>(body).petalSpinFraction, 0.75, 1e-9);
    CHECK(flix::testsupport::say(h, alice, "/rot-speed 0"));
    for (Entity body : halves) CHECK_NEAR(world.get<PlayerInput>(body).petalSpinFraction, 0.0, 1e-9);
}

// Check that a split flower counts once in biome.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_split_flower_counts_once_in_biome) {
    Harness h("splitter-biome", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    CHECK(splitter != kInvalidIndex);
    if (splitter == kInvalidIndex) return;
    CHECK(equipSplitter(h, alice, "alice", splitter));
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }, 5));

    // Two bodies, one person: /biome is asking where PEOPLE are.
    alice.sendChat("/biome");
    // Check whether the server replied.
    // Callback time O(bytes^2), space O(1).
    const auto answered = [&] {
        for (const auto& line : alice.chat()) {
            if (line.text.find("Most populated biome") != std::string::npos) return true;
        }
        return false;
    };
    CHECK(h.stepUntil({&alice}, answered, 60));
    bool once = false;
    for (const auto& line : alice.chat()) {
        if (line.text.find("Most populated biome") == std::string::npos) continue;
        once = line.text.find("(1 player)") != std::string::npos;
    }
    CHECK(once);
}

// Check that a split flowers two halves are one persons.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_split_flowers_two_halves_are_one_persons) {
    Harness h("splitter-one-person", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const Entity original = soleBody(world, "alice");
    CHECK(original != NULL_ENTITY);
    if (original == NULL_ENTITY) return;
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    if (splitter == kInvalidIndex) { CHECK(false); return; }

    // Wounded going in: a split is a flower cut in two, not a second one
    // issued free, so the halves come out at the fraction it was standing at
    // rather than one of them at full.
    Health& pool = world.get<Health>(original);
    pool.current = pool.max * 0.5;
    CHECK(equipSplitter(h, alice, "alice", splitter));
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }));

    const std::vector<Entity> halves = bodiesNamed(world, "alice");
    if (halves.size() != 2) { CHECK(false); return; }
    const double hurt = world.get<Health>(halves[0]).fraction();
    // Stated as "the same, and not full" rather than as an exact 0.5: the
    // equip takes a handful of ticks to come back and a flower's own passive
    // heal runs through them, so pinning the number would be pinning the
    // regeneration rate as well.
    CHECK(hurt < 0.9);
    CHECK(std::fabs(world.get<Health>(halves[1]).fraction() - hurt) < 0.02);

    // The same connection on both, which is what every "one person" rule below
    // keys off -- combat's friendly-fire exemption and the loot ranking's
    // one-share-per-person.
    const net::ConnectionId owner = world.get<PlayerAccount>(halves[0]).connection;
    CHECK(owner != 0);
    CHECK_EQ(world.get<PlayerAccount>(halves[1]).connection, owner);

    // BOTH ARE STREAMED to their owner's client. The parked half is one click
    // away from being the one you are steering, so it is never allowed to fall
    // out of the snapshot -- and its party bar is drawn from the body, so a
    // half that is not streamed is a bar with nothing in it.
    // Check the expected flowers.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        std::size_t flowers = 0;
        for (const auto& e : alice.view().entities()) {
            if (e.second.kind == net::EntityKind::Player) ++flowers;
        }
        return flowers == 2;
    }));

    // One squad, holding both bodies: the party HUD carries a bar for the half
    // the player is not looking through.
    // Check whether the squad state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.squad().inSquad; }));
    CHECK_EQ(alice.squad().members.size(), std::size_t{2});
    CHECK(alice.squad().members[0].netId != 0);
    CHECK(alice.squad().members[1].netId != 0);
    CHECK(alice.squad().members[0].netId != alice.squad().members[1].netId);
}

// Check that one persons two bodies rank and are paid as one.
// Time O(T), space O(S) (including contenderSize() and selectLootRecipients()).
TEST(one_persons_two_bodies_rank_and_are_paid_as_one) {
    // The loot ranking is a pure function over a damage tally, so the claim is
    // made here rather than through a socket: two bodies on one connection are
    // ONE contender scored on one person's damage, and they take one of the
    // corpse's slots between them.
    SquadEntityIndex index;
    const Entity left = static_cast<Entity>(101);
    const Entity right = static_cast<Entity>(102);
    index.groups.push_back({SquadBody{left, 7}, SquadBody{right, 7}});
    index.group[left] = 0;
    index.group[right] = 0;

    CHECK_EQ(contenderSize(index.groups[0]), 1);

    std::vector<Bounty::Share> shares;
    shares.push_back({left, 50.0});
    std::vector<Entity> paid;
    selectLootRecipients(shares, 4, &index, paid);
    // One slot spent, on the half that did the work.
    CHECK_EQ(paid.size(), std::size_t{1});
    if (!paid.empty()) CHECK_EQ(paid.front(), left);

    // And two real people in a squad still take two slots, so the rule above
    // did not just turn every squad into one payout.
    SquadEntityIndex pair;
    pair.groups.push_back({SquadBody{left, 7}, SquadBody{right, 8}});
    pair.group[left] = 0;
    pair.group[right] = 0;
    CHECK_EQ(contenderSize(pair.groups[0]), 2);
    selectLootRecipients(shares, 4, &pair, paid);
    CHECK_EQ(paid.size(), std::size_t{2});
}

// Check that clicking the loaded splitter swaps halves and pays a reload.
// Time O(setup + ticks * tickCost), space O(state).
TEST(clicking_the_loaded_splitter_swaps_halves_and_pays_a_reload) {
    Harness h("splitter-click", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const Entity original = soleBody(world, "alice");
    if (original == NULL_ENTITY) { CHECK(false); return; }
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    if (splitter == kInvalidIndex) { CHECK(false); return; }

    CHECK(equipSplitter(h, alice, "alice", splitter));
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }, 5));

    // Which flower the client is looking through, before and after. The client
    // learns this from the self flag on a spawn record, which is what the
    // switch's view reset restates.
    const std::uint32_t steered = alice.view().self().netId;
    CHECK(steered != 0);

    // A click before the petal has loaded does nothing at all -- the equip
    // cooldown is a real one, and the tile is drawn with its wedge over it.
    alice.usePetal(0);
    h.step(10, {&alice});
    CHECK_EQ(alice.view().self().netId, steered);

    // Loaded, and now it swaps. Budgeted past the petal's own ten seconds, and
    // waiting on BOTH halves: they were born a tick apart, so their equip
    // cooldowns lapse a tick apart, and "loaded" has to mean the one the click
    // will land on as well as the one it is sent from.
    // Check the state of the entity.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        for (const Entity half : bodiesNamed(world, "alice")) {
            if (world.get<Loadout>(half).slots[0].broken) return false;
        }
        return true;
    }, 600));
    alice.usePetal(0);
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.view().self().netId != steered; }));
    // Still two flowers: a switch does not merge them.
    CHECK_EQ(bodiesNamed(world, "alice").size(), std::size_t{2});
    // And the slot is reloading, on BOTH halves, so the bar reads the same
    // whichever body is being steered.
    for (const Entity half : bodiesNamed(world, "alice")) {
        CHECK(world.get<Loadout>(half).slots[0].broken);
    }
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        return alice.view().self().slotReloadRemainingMillis[0] > 0.0;
    }));

    // A second click while it reloads does nothing: the switch is rationed by
    // the petal's own cooldown.
    const std::uint32_t nowSteering = alice.view().self().netId;
    alice.usePetal(0);
    h.step(10, {&alice});
    CHECK_EQ(alice.view().self().netId, nowSteering);
}

// Check that a split flower has one AFK clock whichever half is steered.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_split_flower_has_one_afk_clock_whichever_half_is_steered) {
    Harness h("splitter-afk", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));
    World& world = h.server.world();
    const Entity original = soleBody(world, "alice");
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    if (original == NULL_ENTITY || splitter == kInvalidIndex) { CHECK(false); return; }

    // Still for four minutes, then split: the second flower is no fresh start.
    world.get<PlayerInput>(original).stillMillis = 240000.0;
    CHECK(equipSplitter(h, alice, "alice", splitter));
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }, 5));
    // The least either half says it has been still.
    const auto still = [&] {
        double least = 1e18;
        for (const Entity half : bodiesNamed(world, "alice"))
            least = std::min(least, world.get<PlayerInput>(half).stillMillis);
        return least;
    };
    h.step(5, {&alice});
    CHECK(still() >= 240000.0);

    // Switched there and back without a step taken, holding a key into a wall
    // for good measure: still counting.
    for (const Entity half : bodiesNamed(world, "alice")) {
        PlayerInput& input = world.get<PlayerInput>(half);
        if (half == original) input.current.moveStrength = input.stillMoveStrength = 1.0;
    }
    for (int i = 0; i < 2; ++i) {
        const std::uint32_t steered = alice.view().self().netId;
        CHECK(h.stepUntil({&alice}, [&] {
            for (const Entity half : bodiesNamed(world, "alice"))
                if (world.get<Loadout>(half).slots[0].broken) return false;
            return true;
        }, 600));
        const double before = still();
        alice.usePetal(0);
        CHECK(h.stepUntil({&alice}, [&] { return alice.view().self().netId != steered; }));
        h.step(5, {&alice});
        CHECK(still() >= before);
    }

    // Losing the steered half does not start the other one over either.
    const double before = still();
    const std::uint32_t steered = alice.view().self().netId;
    for (const Entity half : bodiesNamed(world, "alice")) {
        if (world.get<NetId>(half).value != steered) continue;
        world.get<Health>(half).current = 0.0;
        world.ensure<Dead>(half);
        break;
    }
    CHECK(h.stepUntil({&alice}, [&] { return alice.view().self().netId != steered; }));
    CHECK(still() >= before);

    // A real change of movement is still what restarts it, for both.
    h.step(2, {&alice});
    CHECK(still() > 0.0);
}

// Check that taking the splitter off puts the flower back together.
// Time O(setup + ticks * tickCost), space O(state).
TEST(taking_the_splitter_off_puts_the_flower_back_together) {
    Harness h("splitter-merge", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const Entity original = soleBody(world, "alice");
    if (original == NULL_ENTITY) { CHECK(false); return; }
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    if (splitter == kInvalidIndex) { CHECK(false); return; }

    CHECK(equipSplitter(h, alice, "alice", splitter));
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }));

    // Off the bar. One account, one loadout: the unequip reaches both bodies
    // through applyAccountToSession, which is what the merge then reads.
    alice.setLoadoutSlot(0, kNoPetal, Rarity::Common);
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 1; }));
    // The flower left standing is the one the player was steering, and its
    // client is still looking through it.
    const std::vector<Entity> left = bodiesNamed(world, "alice");
    CHECK_EQ(left.size(), std::size_t{1});
    if (left.empty()) return;
    CHECK(world.has<NetId>(left.front()));
    CHECK_EQ(alice.view().self().netId, world.get<NetId>(left.front()).value);
}

// Check that a split flower may not join a squad.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_split_flower_may_not_join_a_squad) {
    Harness h("splitter-squad", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    NetClient bob;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    CHECK(loginNew(h, bob, "bob", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    bob.joinGame(1280, 720, {}, "bob");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return alice.status() == NetClient::Status::Playing &&
               bob.status() == NetClient::Status::Playing;
    }));

    World& world = h.server.world();
    const Entity original = soleBody(world, "alice");
    if (original == NULL_ENTITY) { CHECK(false); return; }
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    if (splitter == kInvalidIndex) { CHECK(false); return; }

    CHECK(equipSplitter(h, alice, "alice", splitter));
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }));

    // Bob opens a squad and invites the split flower. The invitation is
    // refused at the door rather than left pending, so nothing is waiting for
    // an answer when the splitter comes off.
    bob.sendChat("/squad create public");
    h.step(5, {&alice, &bob});
    bob.sendChat("/squad-invite alice");
    h.step(10, {&alice, &bob});

    // Alice is still in her OWN squad -- the one the split made -- and it holds
    // nobody but her two flowers.
    CHECK(alice.squad().inSquad);
    CHECK_EQ(alice.squad().members.size(), std::size_t{2});
    for (const auto& member : alice.squad().members) CHECK_EQ(member.account, std::string("alice"));
    // Bob's squad is still his alone: the invite did not quietly land.
    CHECK(bob.squad().inSquad);
    CHECK_EQ(bob.squad().members.size(), std::size_t{1});

    // And she cannot walk into a public one either.
    alice.sendChat("/squad-join " + std::string("squad_nonexistent"));
    h.step(5, {&alice, &bob});
    CHECK_EQ(alice.squad().members.size(), std::size_t{2});

    // Damage from the parked half removes the private squad without
    // unequipping the splitter or removing either body.
    const Entity boss = world.create();
    auto& hp = world.add<Health>(boss);
    hp.current = hp.max = 1000;
    world.add<UniversalEvent>(boss, UniversalEvent{boss});
    const auto* session = GameServerPeer::sessionOf(h.server, "alice");
    if (!session || !session->split()) { CHECK(false); return; }
    GameServerPeer::creditUniversal(h.server, boss, session->splitOther, 1);
    CHECK(h.stepUntil({&alice, &bob}, [&] { return !alice.squad().inSquad; }));
    CHECK_EQ(bodiesNamed(world, "alice").size(), std::size_t{2});
    CHECK(bob.squad().inSquad);
}

// Check that losing a half ends the split and the splitter reloads.
// Time O(setup + ticks * tickCost), space O(state).
TEST(losing_a_half_ends_the_split_and_the_splitter_reloads) {
    Harness h("splitter-death", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const Entity original = soleBody(world, "alice");
    if (original == NULL_ENTITY) { CHECK(false); return; }
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    if (splitter == kInvalidIndex) { CHECK(false); return; }

    CHECK(equipSplitter(h, alice, "alice", splitter));
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }));

    // Kill the half the player is NOT steering. That is a lost flower, not a
    // death: no death card, and the player carries on in the one still up.
    const std::uint32_t steered = alice.view().self().netId;
    Entity parked = NULL_ENTITY;
    for (const Entity half : bodiesNamed(world, "alice")) {
        if (world.get<NetId>(half).value != steered) parked = half;
    }
    CHECK(parked != NULL_ENTITY);
    if (parked == NULL_ENTITY) return;
    world.get<Health>(parked).current = 0.0;

    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 1; }));
    CHECK(!alice.dead());
    CHECK_EQ(alice.view().self().netId, steered);

    // And the splitter is reloading, which is what keeps the spare from being
    // replaced on the very next tick. When it lapses, the flower splits again
    // -- the petal is still on the bar and the bar is what splits you.
    const Entity survivor = bodiesNamed(world, "alice").front();
    CHECK(world.get<Loadout>(survivor).slots[0].broken);
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }, 600));
}

// Check that taking the splitter off takes the parked halfs pets with it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(taking_the_splitter_off_takes_the_parked_halfs_pets_with_it) {
    // The dupe: let the parked half hatch its own squad, take the splitter
    // off, and the half went but its pets stayed -- ownerless, wandering, and
    // one more squad on every re-equip.
    Harness h("splitter-merge-pets", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const Entity parked = splitWithPetsOnBothHalves(h, alice, "alice");
    CHECK(parked != NULL_ENTITY);
    if (parked == NULL_ENTITY) return;
    const std::vector<Entity> parkedPets = petsOf(world, parked);
    CHECK(!parkedPets.empty());

    alice.setLoadoutSlot(0, kNoPetal, Rarity::Common);
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 1; }));
    h.step(5, {&alice});

    for (const Entity pet : parkedPets) CHECK(!world.isAlive(pet));
    CHECK_EQ(orphanedPets(world), std::size_t{0});
    // The half still standing keeps its own: the merge takes the OTHER body's
    // kit, not the player's.
    const std::vector<Entity> survivor = bodiesNamed(world, "alice");
    CHECK_EQ(survivor.size(), std::size_t{1});
    if (!survivor.empty()) CHECK(!petsOf(world, survivor.front()).empty());
}

// Check that losing the parked half takes its pets with it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(losing_the_parked_half_takes_its_pets_with_it) {
    // The other road out of a split: the parked half is KILLED, and the
    // reaper meets a corpse nobody owns on the same tick. Killed by a mob,
    // not by zeroing its health between ticks: combat runs after the ring
    // pass, so a combat death is never seen down by the pass that recalls a
    // downed flower's summons. A health bar emptied from outside the tick is,
    // and would pass this test with the leak still in.
    Harness h("splitter-death-pets", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const Entity parked = splitWithPetsOnBothHalves(h, alice, "alice");
    CHECK(parked != NULL_ENTITY);
    if (parked == NULL_ENTITY) return;
    const std::vector<Entity> parkedPets = petsOf(world, parked);
    CHECK(!parkedPets.empty());

    // The mob is left nothing else to kill. A pet it killed would be reaped
    // as a death, and the steered half going down too would recall its own
    // squad through the ordinary death path -- either one empties the count
    // below without ever touching the leak.
    for (const Entity half : bodiesNamed(world, "alice")) {
        if (half == parked) continue;
        world.get<Health>(half).invulnerableUntilMillis = 1e18;
        for (const Entity pet : petsOf(world, half)) {
            world.get<Health>(pet).invulnerableUntilMillis = 1e18;
        }
    }
    for (const Entity pet : parkedPets) world.get<Health>(pet).invulnerableUntilMillis = 1e18;
    Health& health = world.get<Health>(parked);
    health.current = health.max * 1e-4;
    health.invulnerableUntilMillis = 0.0;
    health.hitCooldownUntilMillis = 0.0;
    const Vec2 at = world.get<Transform>(parked).position;
    alice.sendChat("/admin spawn soldier_ant mythic " + std::to_string(static_cast<int>(at.x)) +
                   " " + std::to_string(static_cast<int>(at.y)) + " 1");
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 1; }));
    h.step(5, {&alice});

    for (const Entity pet : parkedPets) CHECK(!world.isAlive(pet));
    CHECK_EQ(orphanedPets(world), std::size_t{0});
}

// Check that a join over a split that lost its active half takes the other half out.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_join_over_a_split_that_lost_its_active_half_takes_the_other_half_out) {
    // spawnPlayer will not put a body down over one the session still holds
    // (reauth_tests.cpp, "A body the stage forgot", has the rest of that
    // guard). This is its second clause: a split held with no active half to
    // end it through -- `entity` gone, `splitOther` still standing.
    // despawnPlayer starts from the active half, so it has nothing to do
    // there, and without the clause the new body would become the active
    // half of the old split, with last life's parked flower still on the
    // session. No road leads to that state. This builds it by hand from a
    // real split: the stage dropped under it, so nothing that services a
    // playing split ends this one, and the active half let go of and killed,
    // so the reaper takes it as a body nobody owns -- with bob in the world,
    // because a server with nobody playing freezes its tick, the reaper
    // included.
    Harness h("splitter-lost-active", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice, bob;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));
    World& world = h.server.world();
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    if (splitter == kInvalidIndex) { CHECK(false); return; }
    CHECK(equipSplitter(h, alice, "alice", splitter));
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }));
    // Bob joins only now: equipSplitter steps alice alone, and a client in the
    // world that nobody polls just piles up a snapshot backlog.
    const std::vector<NetClient*> both{&alice, &bob};
    CHECK(loginNew(h, bob, "bob", "hunter2!"));
    bob.joinGame(1280, 720, {}, "bob");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(both, [&] { return bob.status() == NetClient::Status::Playing; }));

    Session* session = GameServerPeer::sessionOf(h.server, "alice");
    if (session == nullptr || !session->split()) { CHECK(false); return; }
    const Entity active = session->entity;
    const Entity parked = session->splitOther;
    session->stage = SessionStage::Authenticated;
    session->entity = NULL_ENTITY;
    world.get<Health>(active).current = 0.0;
    world.add<Dead>(active, Dead{NULL_ENTITY});
    // Check whether the entity was removed.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(both, [&] { return !world.isAlive(active); }));
    session = GameServerPeer::sessionOf(h.server, "alice");
    if (session == nullptr) { CHECK(false); return; }
    CHECK(session->split());
    CHECK(world.isAlive(parked));

    alice.joinGame(1280, 720, {}, "alice");
    // Check the current session after the split.
    // Callback time O(sessions * bytes), space O(1).
    CHECK(h.stepUntil(both, [&] {
        const Session* now = GameServerPeer::sessionOf(h.server, "alice");
        return now != nullptr && now->playing();
    }));
    h.step(3, both);
    // The old half is gone, and whatever alice stands in now -- the splitter is
    // still on the bar, so it may already be two bodies again -- is all new.
    CHECK(!world.isAlive(parked));
    const std::vector<Entity> now = bodiesNamed(world, "alice");
    CHECK(!now.empty());
    for (const Entity body : now) CHECK(body != parked);
}

// Check that the parked half taking a pad leaves the client where it is.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_parked_half_taking_a_pad_leaves_the_client_where_it_is) {
    // The parked half is a body of its own, so a shove can put it on a pad and
    // the pad takes it. sessionForEntity matches EITHER half, and the crossing
    // used to be reported to the client as if the steered half had made it:
    // the session's realm flipped and a RealmChange loaded the far map under a
    // flower that was still standing on this one. Only switching to the half
    // over there may move the client.
    const std::string dir = flix::testsupport::twoMapDataDir("splitterpad");
    CHECK(!dir.empty());
    if (dir.empty()) return;
    Harness h("splitter-pad", {}, dir, 0);
    if (!h.ready) { CHECK(false); flix::testsupport::removeDataDir(dir); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));
    World& world = h.server.world();
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    const MapData* overworld = h.server.worldMaps().forRealm(Realm::Overworld);
    const MapElement* pad = nullptr;
    if (overworld != nullptr) {
        for (const MapElement& element : overworld->elements()) {
            if (element.kind == MapElementKind::Teleporter && element.targetMap == "warren") {
                pad = &element;
            }
        }
    }
    bool found = false;
    const Realm warren = h.server.worldMaps().realmOfId("warren", found);
    if (splitter == kInvalidIndex || pad == nullptr || !found) {
        CHECK(false);
        flix::testsupport::removeDataDir(dir);
        return;
    }

    CHECK(equipSplitter(h, alice, "alice", splitter));
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }));
    Session* session = GameServerPeer::sessionOf(h.server, "alice");
    if (session == nullptr || !session->split()) {
        CHECK(false);
        flix::testsupport::removeDataDir(dir);
        return;
    }
    const Entity active = session->entity;
    const Entity parked = session->splitOther;
    const std::uint32_t steered = alice.view().self().netId;
    CHECK_EQ(steered, world.get<NetId>(active).value);
    Vec2 arrival;
    while (alice.takeRealmChange(arrival)) {}

    // Held on the pad until it fires. A parked half has an empty input frame,
    // so it stays where it is put.
    world.get<Transform>(parked).position = pad->centre();
    // Check the expected realm.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return world.get<Transform>(parked).realm == warren; }, 150));
    h.step(10, {&alice});

    // The steered half never moved, and nothing told the client it had.
    CHECK(world.get<Transform>(active).realm == Realm::Overworld);
    session = GameServerPeer::sessionOf(h.server, "alice");
    CHECK(session != nullptr && session->realm == Realm::Overworld);
    CHECK(!alice.takeRealmChange(arrival));
    CHECK(alice.view().realm() == Realm::Overworld);
    CHECK_EQ(alice.view().self().netId, steered);

    // Switching to the half in the warren is what sends the client there.
    // Check the state of the entity.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        for (const Entity half : bodiesNamed(world, "alice")) {
            if (world.get<Loadout>(half).slots[0].broken) return false;
        }
        return true;
    }, 600));
    alice.usePetal(0);
    // Check which realm the client sees.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.view().realm() == warren; }));
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        return alice.view().self().netId == world.get<NetId>(parked).value;
    }));
    session = GameServerPeer::sessionOf(h.server, "alice");
    CHECK(session != nullptr && session->realm == warren);
    flix::testsupport::removeDataDir(dir);
}

// Check that a split flower pays for what it buys.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_split_flower_pays_for_what_it_buys) {
    Harness h("splitter-shop", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    const std::uint16_t rose = content().petalIndex("rose");
    if (splitter == kInvalidIndex || rose == kInvalidIndex) { CHECK(false); return; }
    CHECK(equipSplitter(h, alice, "alice", splitter));
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }));
    const std::vector<Entity> halves = bodiesNamed(world, "alice");
    if (halves.size() != 2) { CHECK(false); return; }

    // Both halves carry the balance, and the split levels them to the higher
    // of the two every tick. A purchase charged to the steered half alone was
    // refunded by the parked one on the next tick: the petal was free, and
    // every click bought another.
    constexpr double kBalance = 1000.0;
    for (const Entity half : halves) world.get<PlayerProgress>(half).stars = kBalance;
    const double price = shopPrice(rose, Rarity::Common);
    CHECK(price > 0 && price * 2 <= kBalance);

    alice.requestBuyPetal(rose, Rarity::Common);
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.profile().stackCount(rose, Rarity::Common) == 1; }));
    alice.requestBuyPetal(rose, Rarity::Common);
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.profile().stackCount(rose, Rarity::Common) == 2; }));
    h.step(10, {&alice});

    const double left = kBalance - price * 2;
    for (const Entity half : halves) CHECK_EQ(world.get<PlayerProgress>(half).stars, left);
    CHECK_EQ(alice.view().self().stars, left);
}

// Check that invert attack holds the parked half out too.
// Time O(setup + ticks * tickCost), space O(state).
TEST(invert_attack_holds_the_parked_half_out_too) {
    Harness h("splitter-invert", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const std::uint16_t splitter = content().petalIndex(kSplitterPetalId);
    CHECK(splitter != kInvalidIndex);
    if (splitter == kInvalidIndex) return;
    CHECK(equipSplitter(h, alice, "alice", splitter));
    // Check whether the expected player bodies exist.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return bodiesNamed(world, "alice").size() == 2; }, 5));

    // Get the parked half.
    // Callback time O(bodies * bytes), space O(1).
    const auto parkedHalf = [&] {
        const std::uint32_t steered = alice.view().self().netId;
        for (const Entity half : bodiesNamed(world, "alice")) {
            if (world.get<NetId>(half).value != steered) return half;
        }
        return NULL_ENTITY;
    };
    // Check the expected parked half.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return parkedHalf() != NULL_ENTITY; }, 30));

    // Invert Attack on, nothing held: the client sends attack (its own
    // inversion) and the invert bit, and the half it is not steering stands
    // with its petals out as well.
    std::uint32_t sequence = 1000;
    // Send the prepared message.
    // Callback time O(bytes + frames), space O(bytes).
    const auto send = [&](std::uint8_t flags) {
        net::InputFrame frame;
        frame.sequence = ++sequence;
        frame.flags = flags;
        alice.sendInput(frame);
    };
    send(net::InputAttack | net::InputInvertAttack);
    // Check the expected parked.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        const Entity parked = parkedHalf();
        return parked != NULL_ENTITY && world.get<PlayerInput>(parked).current.attacking();
    }, 30));
    CHECK(!world.get<PlayerInput>(parkedHalf()).current.defending());

    // Invert Defend instead: the parked half retracts and stops attacking.
    send(net::InputDefend | net::InputInvertDefend);
    // Check the controls of the parked body.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        const PlayerInput& parked = world.get<PlayerInput>(parkedHalf());
        return parked.current.defending() && !parked.current.attacking();
    }, 30));

    // Neither setting: the parked half is at rest, as it always was.
    send(0);
    // Check the controls of the parked body.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        const PlayerInput& parked = world.get<PlayerInput>(parkedHalf());
        return !parked.current.defending() && !parked.current.attacking();
    }, 30));
}

// Check that a split never hops a half over a thin wall.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_split_never_hops_a_half_over_a_thin_wall) {
    // The sewers' walls were grate rails, two 14-unit rails back to back. A
    // split puts each half one radius from where the flower stood, and only
    // the landing spot used to be tested -- so a flower pressed against a
    // rail that grew at the moment it split (Air going on with the splitter)
    // put its far half clean over the rail. A thick wall holds a landing spot
    // inside itself, so only the rails let anybody through.
    //
    // The sewers' walls are solid tiles now (ffaf6795) and no shipped map has
    // a rail left, so this one is a fixture: the fixture tileset's diagonal
    // tile redrawn as a 28-pixel rail (about 24 units), one column of it down
    // the middle of a small walled map.
    using namespace flix::testsupport;
    // Look up the rail.
    // Callback time O(1), space O(1).
    const auto railAt = [](int x, int y) { return x == 6 && y >= 1 && y <= 6; };
    const std::string dir = stageDataDir(
        "splitter-rail",
        {{"rails", fixtureMap(12, 8, fixtureDoor("door", "Door", 2 * kTileSize, 3 * kTileSize,
                                                 kTileSize, kTileSize),
                              "", "", {}, {}, railAt)}});
    CHECK(!dir.empty());
    if (dir.empty()) return;
    std::string tileset = fixtureTileset();
    const std::string triangle =
        R"("x": 0, "y": 0, "width": 0, "height": 0,
                     "polygon": [ { "x": 0, "y": 0 }, { "x": 300, "y": 300 },
                                  { "x": 0, "y": 300 } ] })";
    const std::size_t at = tileset.find(triangle);
    CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    tileset.replace(at, triangle.size(), R"("x": 136, "y": 0, "width": 28, "height": 300 })");
    CHECK(writeText(dir + "/fixture.tsj", tileset));
    Harness h("splitter-rail", {}, dir, 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    const Terrain& terrain = h.server.terrain();
    Realm rails = Realm::Overworld;   // the realm the rail was found in
    // Check whether the rails leave this position open.
    // Callback time O(T), space O(S) (including blocked()).
    const auto open = [&](Vec2 p) { return !terrain.blocked(p, rails); };
    // Check whether the entry will fit.
    // Callback time O(T), space O(S).
    const auto roomFor = [&](Vec2 c, double r) {
        if (!open(c)) return false;
        for (int k = 0; k < 16; ++k) {
            const double a = k * 3.14159265358979 / 8.0;
            if (!open({c.x + std::cos(a) * r, c.y + std::sin(a) * r})) return false;
        }
        return true;
    };
    // A vertical wall no thicker than 32 with open floor both sides: a rail.
    constexpr double kHop = 90.0;   // the grown flower's radius, and so its hop
    Vec2 standAt{};
    double railWest = 0, railEast = 0;
    bool placed = false;
    for (const MapData& map : h.server.worldMaps().maps()) {
        if (placed) break;
        if (map.endless() != nullptr || map.prestige()) continue;
        rails = map.realm();
        const int rows = map.height(), cols = map.width();
        for (int row = 0; row < rows && !placed; ++row) {
            const double y = row * 256.0 + 128.0;
            for (double x = 64.0; x < cols * 256.0 - 160.0 && !placed; x += 2.0) {
                if (!open({x - 1.0, y}) || open({x + 1.0, y})) continue;
                double w = 1.0;
                while (w < 40.0 && !open({x + w, y})) w += 1.0;
                if (w > 32.0) continue;
                const Vec2 stand{x - 26.0, y};
                if (!roomFor(stand, 25.0) || !open({stand.x + kHop, y})) continue;
                railWest = x;
                railEast = x + w;
                standAt = stand;
                placed = true;
            }
        }
    }
    CHECK(placed);
    if (!placed) return;
    CHECK(railEast - railWest < 33.0);
    CHECK(GameServerPeer::carry(h.server, "alice", rails, standAt));
    World& world = h.server.world();
    const Entity body = soleBody(world, "alice");
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    // Pressed against the rail, then grown and split in the same instant.
    world.get<Transform>(body).position = standAt;
    world.get<Body>(body).radius = kHop;
    CHECK(GameServerPeer::split(h.server, "alice"));
    const std::vector<Entity> halves = bodiesNamed(world, "alice");
    CHECK_EQ(halves.size(), std::size_t{2});
    for (const Entity half : halves) {
        const Transform& at = world.get<Transform>(half);
        CHECK(at.realm == rails);
        CHECK(at.position.x < railWest);   // still on the near side
    }
}

// Check that a split against a wall never puts a half inside it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_split_against_a_wall_never_puts_a_half_inside_it) {
    using flix::testsupport::fixtureDoor;
    using flix::testsupport::fixtureMap;
    using flix::testsupport::stageDataDir;
    // A flower standing near a wall, closer than a body's width: the seam's
    // right half had its centre on open floor and half its body in the wall,
    // and was stuck there -- the movement step will not carry a body out of
    // an overlap it cannot untangle. Both halves have to come out clear.
    // Check for a wall at this position.
    // Callback time O(1), space O(1).
    const auto wallAt = [](int x, int y) {
        return x == 0 || y == 0 || x == 11 || y == 7 || (x == 6 && y >= 1 && y <= 6);
    };
    const std::string dir = stageDataDir(
        "splitter-wall",
        {{"walled", fixtureMap(12, 8, fixtureDoor("door", "Door", 2 * kTileSize, 3 * kTileSize,
                                                  kTileSize, kTileSize),
                               "", "", wallAt)}});
    CHECK(!dir.empty());
    if (dir.empty()) return;
    Harness h("splitter-wall", {}, dir, 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient alice;
    CHECK(loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const Terrain& terrain = h.server.terrain();
    const Entity body = soleBody(world, "alice");
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    const Realm realm = world.get<Transform>(body).realm;
    const double radius = world.get<Body>(body).radius;

    // The wall's west face, along a row through the middle of the map.
    const double y = 3.5 * 256.0;
    double face = 0;
    for (double x = 4.0 * 256.0; x < 7.0 * 256.0; x += 1.0) {
        if (terrain.blocked({x, y}, realm)) { face = x; break; }
    }
    CHECK(face > 0);
    if (face <= 0) return;

    // Clear of the wall itself, but a seam's hop to the right lands inside it.
    const Vec2 standAt{face - radius * 1.4, y};
    world.get<Transform>(body).position = standAt;
    CHECK(!terrain.resolveWall(standAt, radius, realm).collided);
    CHECK(GameServerPeer::split(h.server, "alice"));
    const std::vector<Entity> halves = bodiesNamed(world, "alice");
    CHECK_EQ(halves.size(), std::size_t{2});
    for (const Entity half : halves) {
        const Vec2 at = world.get<Transform>(half).position;
        CHECK(at.x < face);
        CHECK(!terrain.blocked(at, realm));
        CHECK(!terrain.resolveWall(at, world.get<Body>(half).radius, realm).collided);
    }
}
