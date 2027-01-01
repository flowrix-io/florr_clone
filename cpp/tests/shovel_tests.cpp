// The shovel, end to end on a real server: a real GameServer, a real
// NetClient, the shipped petal and the real protocol.
//
// Popping a shovel spends every petal on the bar, and underground nothing on
// the bar reloads -- not another shovel, not the one that took the flower
// there -- and the client is told so, so the bar's wedge holds
// still rather than sweeping and snapping back every snapshot. Two shovels
// cannot chain: each one only reloads above ground.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>

#include "client/net_client.h"
#include "server/game_server.h"
#include "server_harness.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/loadout.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/query.h"
#include "shared/ecs/world.h"
#include "shared/game/config.h"

using namespace flix;

namespace {

using flix::testsupport::Harness;
using flix::testsupport::loginNew;

// Get the body.
// Time O(bodies * bytes), space O(1).
Entity bodyOf(World& world, const std::string& username) {
    Entity found = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> bodies{world};
    // Find the player by account.
    // Callback time O(bytes), space O(1).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.userId == username || account.username == username) found = e;
    });
    return found;
}

// Send the flags.
// Time O(bytes + frames), space O(bytes).
void sendFlags(NetClient& client, std::uint8_t flags) {
    static std::uint32_t sequence = 0;
    net::InputFrame frame;
    frame.sequence = ++sequence;
    frame.flags = flags;
    client.sendInput(frame);
}

/// A server with alice playing, two shovels of `tier` and a basic on her bar
/// (slots 0, 1, 2), all loaded. False if any step of that failed.
/// Check two shovels.
/// Time O(bytes + T), space O(bytes + S).
bool twoShovels(Harness& h, NetClient& alice, Rarity tier) {
    const std::uint16_t shovel = content().petalIndex("shovel");
    const std::uint16_t basic = content().petalIndex("basic");
    if (!h.ready || shovel == kInvalidIndex || basic == kInvalidIndex) return false;
    if (!loginNew(h, alice, "alice", "hunter2!")) return false;
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; })) {
        return false;
    }
    if (!h.server.grantAdmin(alice.sessionToken())) return false;
    alice.sendChat(std::string("/admin give alice shovel ") + rarityName(tier) + " 2");
    alice.sendChat("/admin give alice basic common 1");
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&alice}, [&] {
            return alice.profile().stackCount(shovel, tier) >= 2 &&
                   alice.profile().stackCount(basic, Rarity::Common) >= 1;
        })) {
        return false;
    }
    alice.setLoadoutSlot(0, shovel, tier);
    alice.setLoadoutSlot(1, shovel, tier);
    alice.setLoadoutSlot(2, basic, Rarity::Common);
    World& world = h.server.world();
    // Check the expected config index.
    // Callback time O(bodies * bytes), space O(1).
    return h.stepUntil({&alice}, [&] {
        const Entity body = bodyOf(world, "alice");
        if (body == NULL_ENTITY) return false;
        if (Health* health = world.tryGet<Health>(body)) health->invulnerableUntilMillis = 1e18;
        const Loadout& l = world.get<Loadout>(body);
        return l.slots[0].configIndex == shovel && l.slots[1].configIndex == shovel &&
               l.slots[2].configIndex == basic && !l.slots[0].broken && !l.slots[1].broken &&
               !l.slots[2].broken;
    }, 1200);
}

} // namespace

TEST(jellyfish_wave_can_be_dug_under_and_a_hit_locks_both_loadout_rows_on_the_server) {
    Harness h("jellyfish-shovel", {}, flix::testsupport::dataDir(), 0);
    NetClient alice;
    if (!twoShovels(h, alice, Rarity::Common)) { CHECK(false); return; }
    World& world = h.server.world();
    const Entity body = bodyOf(world, "alice");
    world.get<Health>(body).invulnerableUntilMillis = 0;
    // A stationary jellyfish well outside lightning range. Bring each
    // release forward so the test only has to wait out the actual wave.
    const Entity jelly = world.create();
    world.add<MobTag>(jelly);
    world.add<MobType>(jelly, MobType{content().mobIndex("jellyfish"), Rarity::Super, 1, {}});
    world.add<Body>(jelly, Body{100, 1});
    world.add<Transform>(jelly, world.get<Transform>(body));
    world.get<Transform>(jelly).position.x += 600;
    world.add<LightningClock>(jelly).nextWaveMillis = h.clock + net::kTickMillis;
    const auto& self = alice.view().self();
    h.step(3, {&alice});
    sendFlags(alice, net::InputDefend);
    CHECK(h.stepUntil({&alice}, [&] { return world.get<Afflictions>(body).burrowed; }, 8));
    sendFlags(alice, 0);
    CHECK(h.stepUntil({&alice}, [&] { return !world.get<Afflictions>(body).burrowed; }));
    CHECK_EQ(self.loadoutDisabledMillis, 0.0);
    CHECK_EQ(world.get<Loadout>(body).disabledUntilMillis, 0.0);

    world.get<LightningClock>(jelly).nextWaveMillis = h.clock + net::kTickMillis;
    CHECK(h.stepUntil({&alice}, [&] { return self.loadoutDisabledMillis > 0; }, 50));
    CHECK_NEAR(self.loadoutDisabledMillis, 5000.0, net::kTickMillis + 1);
    alice.swapLoadoutSlots(0, 10);
    alice.swapLoadoutRows();
    alice.setLoadoutSlot(1, kNoPetal, Rarity::Common);
    alice.loadLoadoutPreset(0, false);
    h.step(8, {&alice});
    const auto& bar = world.get<Loadout>(body);
    CHECK(bar.spawned.empty());
    CHECK_EQ(bar.slots[0].configIndex, content().petalIndex("shovel"));
    CHECK_EQ(bar.slots[1].configIndex, content().petalIndex("shovel"));
    CHECK_EQ(bar.slots[2].configIndex, content().petalIndex("basic"));
    CHECK(h.stepUntil({&alice}, [&] { return self.loadoutDisabledMillis == 0; }, 200));
    alice.swapLoadoutSlots(2, 12);
    CHECK(h.stepUntil({&alice}, [&] {
        return world.get<Loadout>(body).slots[12].configIndex == content().petalIndex("basic");
    }, 20));
}

// Check that two shovels on a real server reload only above ground.
// Time O(setup + ticks * tickCost), space O(state).
TEST(two_shovels_on_a_real_server_reload_only_above_ground) {
    Harness h("shovel-pair", {}, flix::testsupport::dataDir(), 0);
    NetClient alice;
    const bool ready = twoShovels(h, alice, Rarity::Common);
    CHECK(ready);
    if (!ready) return;
    World& world = h.server.world();
    // Find the player's body.
    // Callback time O(bodies * bytes), space O(1).
    const auto body = [&] { return bodyOf(world, "alice"); };
    // Keep the alive.
    // Callback time O(bodies * bytes), space O(1).
    const auto keepAlive = [&] {
        if (Health* health = world.tryGet<Health>(body())) health->invulnerableUntilMillis = 1e18;
    };
    // Look up the slot.
    // Callback time O(bodies * bytes), space O(1).
    const auto slot = [&](int i) -> const LoadoutSlot& {
        return world.get<Loadout>(body()).slots[static_cast<std::size_t>(i)];
    };
    // Find the left edge.
    // Callback time O(bodies * bytes), space O(1).
    const auto left = [&](int i) {
        return slot(i).broken ? slot(i).reloadReadyAtMillis - h.clock : 0.0;
    };
    // Get the under.
    // Callback time O(bodies * bytes), space O(1).
    const auto under = [&] { return world.get<Afflictions>(body()).burrowed; };
    // Get the self.
    // Callback time O(1), space O(1).
    const auto self = [&]() -> const SelfState& { return alice.view().self(); };

    // Holds through a whole burrow: every reloading slot stands still on the
    // server and on the client, and the client knows not to sweep it.
    // Get the holds through burrow.
    // Callback time O(ticks + T), space O(S).
    const auto holdsThroughBurrow = [&] {
        const std::array<double, 3> serverLeft{left(0), left(1), left(2)};
        const std::array<double, 3> clientLeft{self().slotReloadRemainingMillis[0],
                                               self().slotReloadRemainingMillis[1],
                                               self().slotReloadRemainingMillis[2]};
        int ticks = 0;
        while (ticks < 400) {
            keepAlive();
            h.step(1, {&alice});
            ++ticks;
            if (!under()) break;
            for (int i = 0; i < 3; ++i) {
                const auto k = static_cast<std::size_t>(i);
                CHECK_NEAR(left(i), serverLeft[k], 1e-6);
                if (serverLeft[k] <= 0.0) continue;
                CHECK(self().slotReloadHeld[i]);
                CHECK_NEAR(self().slotReloadRemainingMillis[i], clientLeft[k], 1.0);
            }
        }
        return ticks;
    };

    // One goes off, and spends the whole bar with it: nothing is loaded
    // underground, and no reload runs there.
    sendFlags(alice, net::InputDefend);
    // Keep the session alive until the player is underground.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { keepAlive(); return under(); }, 40));
    sendFlags(alice, 0);
    h.step(2, {&alice});
    CHECK(slot(0).broken && slot(1).broken && slot(2).broken);
    const std::array<double, 3> atDig{left(0), left(1), left(2)};
    CHECK(atDig[0] > 0.0 && atDig[1] > 0.0 && atDig[2] > 0.0);
    CHECK(holdsThroughBurrow() > 30);   // ~2 s at 20 Hz
    CHECK(!under());
    CHECK(slot(0).broken && slot(1).broken && slot(2).broken);
    for (int i = 0; i < 3; ++i) {
        CHECK(left(i) >= atDig[static_cast<std::size_t>(i)] - 2.0 * net::kTickMillis - 1e-6);
    }

    // Up: they reload now, and nothing digs until one has.
    // Check whether the local player is present.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] {
        keepAlive();
        return !self().slotReloadHeld[0] && !self().slotReloadHeld[1] &&
               !self().slotReloadHeld[2];
    }, 10));
    const double surfacedAt = h.clock;
    sendFlags(alice, net::InputDefend);
    // Keep the session alive until the player is underground.
    // Callback time O(bodies * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { keepAlive(); return under(); }, 800));
    sendFlags(alice, 0);
    CHECK(h.clock - surfacedAt >= std::min(atDig[0], atDig[1]) - 3.0 * net::kTickMillis);
    h.step(2, {&alice});
    CHECK(slot(0).broken && slot(1).broken && slot(2).broken);
    CHECK(holdsThroughBurrow() > 30);
}

// Check that two shovels held down never reload underground at any tier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(two_shovels_held_down_never_reload_underground_at_any_tier) {
    const Rarity tiers[] = {Rarity::Common, Rarity::Legendary, Rarity::Eternal, Rarity::Apex,
                            Rarity::Universal, Rarity::Admin};
    for (const Rarity tier : tiers) {
        Harness h("shovel-held", {}, flix::testsupport::dataDir(), 0);
        NetClient alice;
        const bool ready = twoShovels(h, alice, tier);
        CHECK(ready);
        if (!ready) continue;
        World& world = h.server.world();
        // Find the player's body.
        // Callback time O(bodies * bytes), space O(1).
        const auto body = [&] { return bodyOf(world, "alice"); };

        // Defend held down the whole way, as a player chaining them does.
        sendFlags(alice, net::InputDefend);
        int burrows = 0;
        int ticksUnder = 0;
        int heldTicks = 0;
        int violations = 0;
        int clientViolations = 0;
        int loadedUnder = 0;
        bool wasUnder = false;
        double lastUntil = 0.0;
        std::array<double, 3> lastLeft{};
        const int kTicks = 2400;
        for (int t = 0; t < kTicks; ++t) {
            if (Health* health = world.tryGet<Health>(body())) health->invulnerableUntilMillis = 1e18;
            h.step(1, {&alice});
            const Afflictions& a = world.get<Afflictions>(body());
            const Loadout& l = world.get<Loadout>(body());
            std::array<double, 3> left{};
            for (std::size_t s = 0; s < 3; ++s) {
                left[s] = l.slots[s].broken ? l.slots[s].reloadReadyAtMillis - h.clock : 0.0;
            }
            if (a.burrowed) ++ticksUnder;
            // Past the tick it dug: no petal on the bar is loaded underground.
            if (a.burrowed && wasUnder) {
                for (std::size_t s = 0; s < 3; ++s) {
                    if (!l.slots[s].broken) ++loadedUnder;
                }
            }
            if (a.burrowed && a.burrowedUntilMillis != lastUntil) ++burrows;
            // Two ticks running underground on the same burrow: no reload that
            // was already running may move. One only just charged (the shovel
            // spent last tick) starts held.
            if (a.burrowed && wasUnder && a.burrowedUntilMillis == lastUntil) {
                for (std::size_t s = 0; s < 3; ++s) {
                    if (lastLeft[s] <= 0.0) continue;
                    ++heldTicks;
                    if (std::abs(left[s] - lastLeft[s]) > 1e-6) {
                        if (violations < 5) {
                            std::printf("  %s: tick %d slot %zu left %.1f -> %.1f\n",
                                        rarityName(tier), t, s, lastLeft[s], left[s]);
                        }
                        ++violations;
                    }
                    if (!alice.view().self().slotReloadHeld[s]) ++clientViolations;
                }
            }
            wasUnder = a.burrowed;
            lastUntil = a.burrowedUntilMillis;
            lastLeft = left;
        }
        std::printf("  %s: %d burrows, %d of %d ticks underground, %d held slot-ticks, "
                    "%d server / %d client violations, %d loaded underground\n",
                    rarityName(tier), burrows, ticksUnder, kTicks, heldTicks, violations,
                    clientViolations, loadedUnder);
        CHECK_EQ(loadedUnder, 0);
        CHECK(burrows >= 2);
        CHECK_EQ(violations, 0);
        // A snapshot's lag at the start of each burrow, and no more.
        CHECK(clientViolations <= 2 * burrows);
        // No endless chain: below admin's twenty-second dig, the flower spends
        // real time above ground reloading.
        if (tier != Rarity::Admin) CHECK(ticksUnder < kTicks * 3 / 4);
    }
}
