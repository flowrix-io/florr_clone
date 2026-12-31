// The chat command surface, end to end over loopback.
//
// The bug these exist to keep fixed: handleChat used to sanitise a line and
// broadcast it, so every command the client offers in its autocomplete --
// "/help", "/admin spawn ..." -- reached the world as ordinary chat. The first
// test here is that one directly; the rest cover the commands that change
// server state, which are the ones a silent regression would hide.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <utime.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <string>
#include <utility>
#include <vector>

#include "server_harness.h"

#include "client/afk_view.h"
#include "server/bot_identity.h"
#include "server/chat_moderation.h"
#include "server/db.h"
#include "server/systems/combat.h"
#include "server/systems/spawning.h"
#include "server/universal_loot.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"
#include "shared/game/map_elements.h"
#include "shared/game/terrain.h"
#include "test_data.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

std::int64_t universalTestWallMillis = 0;
// Get the universal test wall clock.
// Time O(1), space O(1).
std::int64_t universalTestWallClock() { return universalTestWallMillis; }

// Two eligible mob types, plus a native mob whose biome has no Ultra ground.
// The command's rejection must not depend on which bands the shipped maps
// happen to carry this week.
// Get the universal command data directory.
// Time O(T), space O(S) (including fixtureDoor() and stageDataDir()).
std::string universalCommandDataDir(const std::string& name) {
    const std::string door = fixtureDoor("garden", "Garden", 600, 600, 600, 600);
    return stageDataDir(name, {
        {"garden", fixtureMap(40, 40, door, "",
            fixtureBand(600, 600, 9000, 9000, "bee 50% soldier_ant 50%", 100))},
        {"desert", fixtureMap(40, 40, fixtureDoor("desert", "Desert", 600, 600, 600, 600), "",
            fixtureBand(600, 600, 9000, 9000, "hornet 100%", 0))},
    });
}

/// `/admin spawn <mob> <rarity> <x> <y> 1`, the console an operator uses.
/// Look up the admin spawn at the given position.
/// Time O(bytes + frames), space O(bytes).
void adminSpawnAt(NetClient& client, const char* mob, const char* rarity, Vec2 at) {
    client.sendChat("/admin spawn " + std::string(mob) + " " + rarity + " " +
                    std::to_string(static_cast<int>(at.x)) + " " +
                    std::to_string(static_cast<int>(at.y)) + " 1");
}

// seedUser, loginAs, transcript, sawText, sawTextSince and say are the
// harness's own (server_harness.h).

/// The newest line whose text is exactly `text`, or null. For the tests that
/// care which channel carried a line and who it was signed by.
/// Get the line reading.
/// Time O(items * bytes), space O(1).
const ChatLine* lineReading(const NetClient& client, const std::string& text) {
    for (auto it = client.chat().rbegin(); it != client.chat().rend(); ++it) {
        if (it->text == text) return &*it;
    }
    return nullptr;
}

/// The snapshots this harness's database wrote, read back off disk. A backup
/// is only a backup if it loads, so the test that makes one opens it.
/// Reopen the backups.
/// Time O(T), space O(S) (including load() and listBackups()).
std::vector<Database::BackupInfo> reopenBackups(Harness& h) {
    Database probe;
    std::string error;
    probe.load(h.dbPath, error);
    return probe.listBackups();
}

} // namespace

// Check that admin dashboard shows a bag and a full admin announces.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_dashboard_shows_a_bag_and_a_full_admin_announces) {
    // The dashboard's panel reads the player list and a bag over its own
    // binary message (admin_dashboard_tests.cpp has the rest of it); here it
    // is held to the console's rule for who gets an answer at all, beside
    // the console's own announce.
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("dashboard-admin", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "visitor", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return boss.isSkinAdmin(); }));
    boss.joinGame(1000, 800, {}, "Boss");
    visitor.joinGame(1000, 800, {}, "Visitor");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return boss.status() == NetClient::Status::Playing && visitor.status() == NetClient::Status::Playing; }));
    CHECK(say(h, boss, "/admin give visitor rose legendary 3"));

    // By the row's connection, which is how the list names a player.
    boss.adminDashboardPlayers("", 0);
    // Check whether the admin dashboard has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return boss.adminDashboard().players.size() == 2; }));
    net::ConnectionId visitorId = 0;
    for (const net::AdminDashboardPlayer& row : boss.adminDashboard().players) {
        if (row.username == "visitor") visitorId = row.connection;
    }
    CHECK(visitorId != 0);
    boss.adminDashboardInventory(visitorId, "visitor", 0);
    // Check whether the admin dashboard has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return boss.adminDashboard().bagUsername == "visitor"; }));
    bool rose = false;
    for (const net::AdminDashboardStack& stack : boss.adminDashboard().bag) {
        if (content().petal(stack.petalIndex).id == "rose") rose = stack.count == 3;
    }
    CHECK(rose);

    // A player asking the same is not answered at all.
    visitor.adminDashboardPlayers("", 0);
    h.step(8, {&boss, &visitor});
    CHECK(visitor.adminDashboard().players.empty());
    CHECK(visitor.adminDashboard().playersPending);
    visitor.sendChat("/admin announce fake");
    h.step(8, {&boss, &visitor});
    CHECK(sawText(visitor, "Command does not exist."));
    CHECK(boss.adminAnnouncement().text.empty());

    boss.sendChat("/admin announce Hello & welcome");
    // Check the expected text.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return visitor.adminAnnouncement().text == "Hello & welcome"; }));
    CHECK_EQ(visitor.adminAnnouncement().author, std::string("boss"));
    const auto* line = lineReading(visitor, "Hello &amp; welcome");
    CHECK(line != nullptr);
    if (line) {
        CHECK_EQ(line->channel, net::ChatChannel::Admin);
        CHECK_EQ(line->messageId, 0u);
    }
    if (line) CHECK_EQ(line->author, std::string("boss"));
}

// Check that admin dashboard control changes view and releases.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_dashboard_control_changes_view_and_releases) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("dashboard-control", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "visitor", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    boss.joinGame(1000, 800, {}, "Boss");
    visitor.joinGame(1000, 800, {}, "Visitor");
    // Check whether the local player has entered the world.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return boss.selfPlaced() && visitor.selfPlaced(); }));
    const auto ownId = boss.view().self().netId;
    const auto otherId = visitor.view().self().netId;
    CHECK(ownId != otherId);
    boss.sendChat("/admin control visitor");
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return boss.view().self().netId == otherId; }));
    CHECK(boss.controllingFlower());
    net::InputFrame steering;
    steering.sequence = 10;
    steering.moveStrength = 1;
    steering.moveAngle = 0.5;
    steering.flags = net::InputAttack;
    boss.sendInput(steering);
    net::InputFrame competing;
    competing.sequence = 20;
    visitor.sendInput(competing);
    h.step(2, {&boss, &visitor});
    bool foundTarget = false;
    Query<NetId, PlayerInput> controlledInputs{h.server.world()};
    // Check each controlled input against the expected state.
    // Callback time O(1), space O(1).
    controlledInputs.each([&](Entity, NetId& id, PlayerInput& input) {
        if (id.value == otherId) {
            foundTarget = true;
            CHECK_NEAR(input.current.moveStrength, 1.0, 0.001);
            CHECK_EQ(input.current.flags, net::InputAttack);
        }
    });
    CHECK(foundTarget);
    boss.sendChat("/admin release");
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return boss.view().self().netId == ownId; }));
    CHECK(!boss.controllingFlower());
    // A player has no console to control anybody with: the line is answered
    // the way any `/admin` from them is, and nothing moves.
    CHECK(say(h, visitor, "/admin control boss"));
    CHECK(sawText(visitor, "Command does not exist."));
    h.step(8, {&boss, &visitor});
    CHECK_EQ(visitor.view().self().netId, otherId);
    CHECK_EQ(boss.view().self().netId, ownId);
    // A name nobody plays under is refused in words of its own.
    CHECK(say(h, boss, "/admin control nobody"));
    CHECK(sawText(boss, "No player named nobody is in the world."));
    boss.sendChat("/admin control visitor");
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return boss.view().self().netId == otherId; }));
    visitor.disconnect();
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss}, [&] { return boss.view().self().netId == ownId; }));
}

// Check that a slash command is answered rather than broadcast.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_slash_command_is_answered_rather_than_broadcast) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-not-broadcast", [](const std::string& path) {
        seedUser(path, "asker", "password7");
        seedUser(path, "bystander", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient asker;
    NetClient bystander;
    CHECK(loginAs(h, asker, "asker", "password7"));
    CHECK(loginAs(h, bystander, "bystander", "password7"));

    const std::size_t before = asker.chat().size();
    asker.sendChat("/help");
    CHECK(h.stepUntil({&asker, &bystander},
                      // Check whether the expected chat message arrived.
                      // Callback time O(1), space O(1).
                      [&] { return asker.chat().size() > before; }, 120));

    // The asker got the listing...
    CHECK(sawText(asker, "/biome"));
    CHECK(sawText(asker, "/rot-speed"));
    CHECK(sawText(asker, "0 (0.75 rad/s) to 1 (2.5 rad/s)"));
    // ...and it went to the asker ALONE. The regression this guards is the
    // whole reason the file exists: "/help" used to arrive at everybody as a
    // chat message reading "/help".
    CHECK(!sawText(bystander, "/help"));
    CHECK(!sawText(bystander, "/biome"));
}

// Time O(setup + ticks * tickCost), space O(state).
TEST(rot_speed_changes_only_the_senders_ring_and_survives_respawn) {
    Harness h("cmd-rot-speed", [](const std::string& path) {
        seedUser(path, "alice", "password7");
        seedUser(path, "bob", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient alice, bob;
    CHECK(loginAs(h, alice, "alice", "password7"));
    CHECK(loginAs(h, bob, "bob", "password7"));
    CHECK(say(h, alice, "/rot-speed 0.5"));
    CHECK(sawText(alice, "Base petal rotation speed is 1.625 rad/s"));
    alice.joinGame(1000, 800, {}, "Alice");
    bob.joinGame(1000, 800, {}, "Bob");
    CHECK(h.stepUntil({&alice, &bob}, [&] { return alice.selfPlaced() && bob.selfPlaced(); }));

    World& world = h.server.world();
    Entity body = GameServerPeer::bodyOf(h.server, "alice");
    const Entity other = GameServerPeer::bodyOf(h.server, "bob");
    const auto checkSpeed = [&](double radiansPerSecond) {
        const double start = world.get<PetalRing>(body).spin;
        const double otherStart = world.get<PetalRing>(other).spin;
        h.step(4, {&alice, &bob});
        const double elapsed = 4 * net::kTickSeconds;
        CHECK_NEAR(wrapAngle(world.get<PetalRing>(body).spin - start),
                   elapsed * radiansPerSecond, 1e-9);
        CHECK_NEAR(wrapAngle(world.get<PetalRing>(other).spin - otherStart), elapsed * 2.5, 1e-9);
    };
    checkSpeed(1.625);
    for (const char* value : {"-0.1", "1.1", "nan", "inf", "0.2x", "0.2 1"}) {
        const auto mark = alice.chatSequence();
        CHECK(say(h, alice, std::string("/rot-speed ") + value));
        CHECK(sawTextSince(alice, mark, "Use /rot-speed"));
        checkSpeed(1.625);
    }
    CHECK(say(h, alice, "/rot-speed 0"));
    checkSpeed(0.75);
    const auto mark = alice.chatSequence();
    CHECK(say(h, alice, "/rot-speed"));
    CHECK(sawTextSince(alice, mark, "Base petal rotation speed is 0.75 rad/s"));
    world.get<Health>(body).current = 0;
    world.add<Dead>(body);
    h.step(2, {&alice, &bob});
    alice.requestRespawn();
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        const Entity fresh = GameServerPeer::bodyOf(h.server, "alice");
        return fresh != NULL_ENTITY && fresh != body;
    }));
    body = GameServerPeer::bodyOf(h.server, "alice");
    checkSpeed(0.75);
    CHECK(say(h, alice, "/rot-speed 1"));
    CHECK(sawText(alice, "Base petal rotation speed is 2.5 rad/s"));
    checkSpeed(2.5);
    CHECK(!sawText(bob, "/rot-speed"));
    CHECK(!sawText(bob, "Base petal rotation speed"));
}

// Check that an unknown command is refused and still not broadcast.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_unknown_command_is_refused_and_still_not_broadcast) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-unknown", [](const std::string& path) {
        seedUser(path, "asker", "password7");
        seedUser(path, "bystander", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient asker;
    NetClient bystander;
    CHECK(loginAs(h, asker, "asker", "password7"));
    CHECK(loginAs(h, bystander, "bystander", "password7"));

    const std::size_t before = asker.chat().size();
    asker.sendChat("/notacommand");
    CHECK(h.stepUntil({&asker, &bystander},
                      // Check whether the expected chat message arrived.
                      // Callback time O(1), space O(1).
                      [&] { return asker.chat().size() > before; }, 120));

    CHECK(sawText(asker, "Unknown command"));
    CHECK(!sawText(bystander, "/notacommand"));
}

// Check that an ordinary line still reaches everyone.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_ordinary_line_still_reaches_everyone) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-plain-chat", [](const std::string& path) {
        seedUser(path, "talker", "password7");
        seedUser(path, "listener", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient talker;
    NetClient listener;
    CHECK(loginAs(h, talker, "talker", "password7"));
    CHECK(loginAs(h, listener, "listener", "password7"));

    const std::size_t before = listener.chat().size();
    const std::string message = "my loadout does 900k DPS";
    talker.sendChat(message);
    CHECK(h.stepUntil({&talker, &listener},
                      // Check whether the expected chat message arrived.
                      // Callback time O(1), space O(1).
                      [&] { return listener.chat().size() > before; }, 120));
    CHECK(sawText(listener, message));
}

// Check that the admin console is denied to a non admin.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_admin_console_is_denied_to_a_non_admin) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-admin-denied", [](const std::string& path) {
        seedUser(path, "nobody", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "nobody", "password7"));
    CHECK(say(h, client, "/admin list-players"));

    // The command's EXISTENCE is denied, not the permission: telling a
    // stranger a console is there is half of finding a way in.
    CHECK(sawText(client, "Command does not exist."));
    CHECK(!sawText(client, "level"));
}

// Check that an admin can run the console.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_admin_can_run_the_console) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-admin-allowed", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    CHECK(say(h, client, "/admin list-players"));
    CHECK(sawText(client, "[ADMIN] boss executed: list-players"));
    CHECK(sawText(client, "boss"));
}

// Check that an account registered as a19kisme is an ordinary player.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_account_registered_as_a19kisme_is_an_ordinary_player) {
    // The project owner's account name used to be read as a grant: the
    // permanent admin flag at registration and at every load, a console with
    // no chat or command budget, a way past mutes, an "[ADMIN]" label on its
    // lines -- and anybody could register the name on a server that did not
    // have it yet. A name is not a privilege, so whoever registers it, in
    // either case, is an ordinary player, in memory and on disk.
    for (const std::string spelling : {"a19kisme", "A19KISME"}) {
        Harness h(spelling == "a19kisme" ? "cmd-a19-lower" : "cmd-a19-upper",
                  // Create the test accounts.
                  // Callback time O(bytes * log records), space O(bytes).
                  [](const std::string& path) {
                      seedUser(path, "boss", "password7", true);
                      seedUser(path, "listener", "password7");
                  }, dataDir(), 0);
        if (!h.ready) { CHECK(false); return; }

        NetClient squatter;
        NetClient boss;
        NetClient listener;
        CHECK(loginNew(h, squatter, spelling.c_str(), "password7"));
        CHECK(loginAs(h, boss, "boss", "password7"));
        CHECK(loginAs(h, listener, "listener", "password7"));
        const std::vector<NetClient*> all{&squatter, &boss, &listener};
        h.step(5, all);

        CHECK(!squatter.isSkinAdmin());
        const Account* account = h.server.database().findUser(spelling);
        CHECK(account != nullptr);
        if (account != nullptr) CHECK(!account->admin);
        // And not on disk either, where a flag read in at load used to be
        // written straight back out.
        h.server.persistAll();
        Database probe;
        std::string error;
        CHECK(probe.load(h.dbPath, error));
        const Account* stored = probe.findUser(spelling);
        CHECK(stored != nullptr);
        if (stored != nullptr) CHECK(!stored->admin);

        CHECK(say(h, squatter, "/admin list-players"));
        CHECK(sawText(squatter, "Command does not exist."));

        // Signed with the account's own name, and nothing else.
        const std::size_t heard = listener.chat().size();
        squatter.sendChat("hello there");
        // Check whether the expected chat message arrived.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil(all, [&] { return listener.chat().size() > heard; }, 120));
        const ChatLine* line = lineReading(listener, "hello there");
        CHECK(line != nullptr);
        if (line != nullptr) CHECK_EQ(line->author, spelling);
        CHECK(!sawText(listener, "[ADMIN]"));

        // A mute holds.
        CHECK(say(h, boss, "/admin mute " + spelling));
        CHECK(sawText(boss, "Muted " + spelling));
        squatter.sendChat("can you hear me");
        h.step(30, all);
        CHECK(sawText(squatter, "You are muted"));
        CHECK(!sawText(listener, "can you hear me"));

        // So do both budgets: four lines, then a refusal; twelve commands,
        // then a refusal.
        for (int i = 0; i < 6; ++i) squatter.sendChat("line " + std::to_string(i));
        h.step(10, all);
        CHECK(sawText(squatter, "You are sending messages too quickly."));
        for (int i = 0; i < 16; ++i) squatter.sendChat("/notacommand");
        h.step(10, all);
        CHECK(sawText(squatter, "You are sending commands too quickly."));
    }
}

// Check that give writes the petal into the account.
// Time O(setup + ticks * tickCost), space O(state).
TEST(give_writes_the_petal_into_the_account) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-give", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    const std::uint16_t rose = content().petalIndex("rose");
    CHECK(rose != kInvalidIndex);

    // Get the number of roses.
    // Callback time O(stacks), space O(1).
    const auto roseCount = [&] {
        std::uint32_t total = 0;
        for (const Profile::Stack& stack : client.profile().inventory) {
            if (stack.petalIndex == rose && stack.rarity == Rarity::Legendary) total += stack.count;
        }
        return total;
    };
    CHECK_EQ(roseCount(), 0u);

    client.sendChat("/admin give boss rose legendary 3");
    // The give re-sends the profile, so waiting on the inventory is waiting on
    // the command rather than on a fixed number of ticks.
    // Check the expected rose count.
    // Callback time O(stacks), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return roseCount() == 3u; }, 200));
    CHECK(sawText(client, "Gave 3x legendary rose"));
}

// Check that give hands out a universal petal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(give_hands_out_a_universal_petal) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-give-universal", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    const std::uint16_t rose = content().petalIndex("rose");
    CHECK(rose != kInvalidIndex);

    // The one way a universal petal comes into the game.
    client.sendChat("/admin give boss rose universal 2");
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        return client.profile().stackCount(rose, Rarity::Universal) == 2u;
    }, 200));
    CHECK(sawText(client, "Gave 2x universal rose"));
}

// Check that give rejects an unknown petal and an unknown rarity.
// Time O(setup + ticks * tickCost), space O(state).
TEST(give_rejects_an_unknown_petal_and_an_unknown_rarity) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-give-bad", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));

    CHECK(say(h, client, "/admin give boss notapetal legendary"));
    CHECK(sawText(client, "Petal type \"notapetal\" does not exist"));

    CHECK(say(h, client, "/admin give boss rose notararity"));
    CHECK(sawText(client, "Invalid rarity. Valid rarities:"));

    // Past an int is refused, not narrowed: 4294967297 used to wrap to a give
    // of exactly one.
    CHECK(say(h, client, "/admin give boss rose legendary 4294967297"));
    CHECK(sawText(client, "Invalid amount \"4294967297\""));
}

// Check that spawn places a mob and killall clears only non trial mobs.
// Time O(setup + ticks * tickCost), space O(state).
TEST(spawn_places_a_mob_and_killall_clears_only_non_trial_mobs) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-spawn", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    // Get the live mobs.
    // Callback time O(mobs), space O(1).
    const auto liveMobs = [&] {
        int count = 0;
        Query<MobTag> mobs{h.server.world()};
        // Count matching mobs.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&) { ++count; });
        return count;
    };

    const int before = liveMobs();
    CHECK(say(h, client, "/admin spawn bee rare 3 stack"));
    CHECK(sawText(client, "rare bee"));
    CHECK(liveMobs() > before);

    Entity protectedTrialMob = NULL_ENTITY;
    Query<MobTag> spawned{h.server.world()};
    // Check the matching spawned.
    // Callback time O(1), space O(1).
    spawned.each([&](Entity entity, MobTag&) {
        if (protectedTrialMob == NULL_ENTITY) protectedTrialMob = entity;
    });
    CHECK(protectedTrialMob != NULL_ENTITY);
    h.server.world().add<TrialMob>(protectedTrialMob);

    CHECK(say(h, client, "/admin killall"));
    // The destroy runs through the command buffer, so it lands on the tick
    // after the command rather than inside it.
    h.step(2, {&client});
    CHECK_EQ(liveMobs(), 1);
    CHECK(h.server.world().isAlive(protectedTrialMob));
    CHECK(sawText(client, "pets left intact"));
}

// Check that admin spawn options keep an invisible boss damageable and dangerous.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_spawn_options_keep_an_invisible_boss_damageable_and_dangerous) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-spawn-options", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the local player has entered the world.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.selfPlaced(); }, 200));

    World& world = h.server.world();
    const auto bee = content().mobIndex("bee");
    Query<MobType> mobs{world};

    CHECK(say(h, client, "/admin spawn bee rare 1 stack size=0 invisible=false"));
    Entity tiny = NULL_ENTITY;
    // Check the matching mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobType& type) {
        if (type.configIndex == bee && type.spawnOptions.sizeScale == 0.0) tiny = e;
    });
    CHECK(tiny != NULL_ENTITY);
    if (tiny != NULL_ENTITY) {
        CHECK(!world.has<Intangible>(tiny));
        CHECK_NEAR(world.get<Body>(tiny).radius * 2.0 * content().mob(bee).visualScale,
                   1.0, 1e-9);
        world.destroy(tiny);
    }
    CHECK(say(h, client, "/admin spawn bee common speed=-1"));
    CHECK(sawText(client, "Invalid speed multiplier"));

    CHECK(say(h, client, "/admin spawn bee super size=2 speed=0 invisible=true"));
    Entity boss = NULL_ENTITY;
    // Check the matching mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobType& type) {
        if (type.configIndex == bee && type.spawnOptions.invisible) boss = e;
    });
    CHECK(boss != NULL_ENTITY);
    if (boss == NULL_ENTITY) return;
    CHECK_EQ(world.get<MobType>(boss).spawnOptions.speedScale, 0.0);
    CHECK(!world.has<Intangible>(boss));
    CHECK(world.has<ContactDamage>(boss));
    const double radius = content().mobStats(bee, Rarity::Super).radius * 2.0;
    CHECK_NEAR(world.get<Body>(boss).radius, radius, 1e-9);
    // Check for the entity in the client view.
    // Callback time O(1), space O(1) (expected).
    CHECK(h.stepUntil({&client}, [&] {
        const auto* id = world.tryGet<NetId>(boss);
        if (!id) return false;
        const auto& entities = client.view().entities();
        const auto found = entities.find(id->value);
        if (found == entities.end()) return false;
        const RemoteEntity& received = found->second;
        CHECK_NEAR(received.radius, radius, 0.01);
        CHECK_EQ(received.rarity, Rarity::Super);
        CHECK(received.healthFraction > 0.0);
        return received.isInvisibleMobPart();
    }));

    const Entity player = onlyPlayer(world);
    CHECK(player != NULL_ENTITY);
    if (player == NULL_ENTITY) return;
    const double initialHealth = world.get<Health>(player).max;
    world.get<Health>(player) = Health{initialHealth, initialHealth};
    world.get<ContactDamage>(boss).amount = initialHealth * 0.5;
    world.get<Transform>(player).position = world.get<Transform>(boss).position;
    // Check the updated health.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        const auto& health = world.get<Health>(player);
        return health.current < initialHealth && health.hitCooldownUntilMillis > h.clock;
    }, 5));

    CombatSystem combat;
    EventQueue combatEvents;
    combat.beginTick(world, h.clock, 0.0, combatEvents);
    const std::uint32_t bossId = world.get<NetId>(boss).value;
    const double bossHealth = world.get<Health>(boss).current;
    const double armor = world.get<Armor>(boss).amount;
    CHECK(combat.applyDamage(world, boss, player, armor + bossHealth * 0.5, h.clock).applied > 0.0);
    CHECK(combat.applyDamage(world, boss, player, armor + bossHealth, h.clock).killed);
    CHECK(world.has<Dead>(boss));
    CHECK(std::none_of(combatEvents.events().begin(), combatEvents.events().end(),
                       // Find the expected world event.
                       // Callback time O(1), space O(1).
                       [&](const WireEvent& event) {
        return event.kind == net::EventKind::Damage && event.netId == bossId;
    }));

    world.get<Health>(player).invulnerableUntilMillis = h.clock + 30000.0;
    // Mythic, so the flower it is spawned on top of cannot bite it to death
    // (two contact bites of an admin's body) before it is looked at.
    CHECK(say(h, client, "/admin spawn dandelion mythic invisible=true"));
    const auto dandelion = content().mobIndex("dandelion");
    Entity ringMob = NULL_ENTITY;
    // Check the matching mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobType& type) {
        if (type.configIndex == dandelion && type.spawnOptions.invisible) ringMob = e;
    });
    CHECK(ringMob != NULL_ENTITY);
    if (ringMob != NULL_ENTITY) {
        const auto* ring = world.tryGet<MobPetalRing>(ringMob);
        CHECK(ring != nullptr && !ring->seats.empty());
        if (ring != nullptr && !ring->seats.empty()) {
            const Entity seed = ring->seats.front();
            CHECK(world.has<ContactDamage>(seed));
            // Check for the entity in the client view.
            // Callback time O(1), space O(1) (expected).
            CHECK(h.stepUntil({&client}, [&] {
                const auto* id = world.tryGet<NetId>(seed);
                if (!id) return false;
                const auto& entities = client.view().entities();
                const auto found = entities.find(id->value);
                return found != entities.end() && found->second.isRingPetal() &&
                       found->second.isInvisibleMobPart();
            }));
        }
    }
}

// Check that triggerspawn makes a named biome spawn its own mob.
// Time O(setup + ticks * tickCost), space O(state).
TEST(triggerspawn_makes_a_named_biome_spawn_its_own_mob) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-triggerspawn", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    // Look up the mobs.
    // Callback time O(mobs), space O(1).
    const auto mobsOf = [&](Rarity rarity) {
        int count = 0;
        Query<MobTag, MobType> mobs{h.server.world()};
        // Inspect each mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, MobType& type) { count += type.rarity == rarity; });
        return count;
    };

    // Either order, and the biome's label as well as its id.
    const int epics = mobsOf(Rarity::Epic);
    CHECK(say(h, client, "/admin triggerspawn epic Desert"));
    CHECK(sawText(client, "Spawned epic "));
    CHECK(sawText(client, " in Desert at ("));
    CHECK(mobsOf(Rarity::Epic) > epics);

    CHECK(say(h, client, "/admin triggerspawn nowhere rare"));
    CHECK(sawText(client, "Unknown biome \"nowhere\". Biomes: garden"));

    CHECK(say(h, client, "/admin triggerspawn prestige_garden apex"));
    CHECK(sawText(client, "Refused: no apex can stand in a prestige biome"));
}

// Check that universal events require spawn permissions and share a durable 72 hour clock.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_events_require_spawn_permissions_and_share_a_durable_72_hour_clock) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-universal", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "visitor", "password7");
        seedUser(path, "four", "password7", true, 4);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, visitor, four;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    CHECK(loginAs(h, four, "four", "password7"));
    universalTestWallMillis = h.server.database().nowMillis();
    GameServerPeer::setDatabaseClock(h.server, universalTestWallClock);
    CHECK(say(h, visitor, "/admin universal spawn"));
    CHECK(sawText(visitor, "Command does not exist."));
    CHECK(say(h, four, "/admin universal spawn"));
    CHECK(sawText(four, "cannot spawn mobs"));
    CHECK(h.server.database().storedTable("universalSpawn").isNull());
    CHECK(say(h, boss, "/admin universal status"));
    CHECK(sawText(boss, "Universal event ready."));
    CHECK(say(h, boss, "/admin universal nonsense"));
    CHECK(sawText(boss, "Usage: /admin universal"));

    CHECK(say(h, boss, "/admin universal spawn"));
    const Json first = h.server.database().storedTable("universalSpawn");
    CHECK(first["placed"].asBool());
    CHECK(!first["pending"].asBool());
    constexpr std::int64_t cooldown = 72LL * 60 * 60 * 1000;
    CHECK_EQ(first["readyAt"].asDouble(), static_cast<double>(universalTestWallMillis + cooldown));
    // Get the universal roots.
    // Callback time O(mobs), space O(1).
    const auto universalRoots = [&] {
        int count = 0;
        Query<UniversalEvent> mobs{h.server.world()};
        // Inspect each mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, UniversalEvent& event) { count += event.root == e; });
        return count;
    };
    CHECK_EQ(universalRoots(), 1);
    CHECK_EQ(h.server.database().storedTable("notifications").size(), std::size_t(1));
    CHECK(h.server.database().storedTable("notifications")[0]["message"].asString().find(
              "A Universal ") == 0);

    // Read the journal as a restarted server does, before the 30-second
    // snapshot: neither a crash nor another operator grants another spawn.
    {
        Database reopened;
        std::string error;
        CHECK(reopened.load(h.dbPath, error));
        CHECK_EQ(reopened.storedTable("universalSpawn")["readyAt"].asDouble(), first["readyAt"].asDouble());
    }
    CHECK(say(h, boss, "/admin universal spawn"));
    CHECK_EQ(universalRoots(), 1);
    CHECK_EQ(h.server.database().storedTable("universalSpawn")["requestId"].asString(), first["requestId"].asString());

    universalTestWallMillis += cooldown - 1;
    CHECK(say(h, boss, "/admin universal spawn"));
    CHECK_EQ(universalRoots(), 1);
    ++universalTestWallMillis;
    CHECK(say(h, boss, "/admin universal spawn random"));
    CHECK(h.server.database().storedTable("universalSpawn")["placed"].asBool());
    CHECK(h.server.database().storedTable("universalSpawn")["requestId"].asString() != first["requestId"].asString());
    CHECK_EQ(universalRoots(), 2);
    CHECK_EQ(h.server.database().storedTable("notifications").size(), std::size_t(2));
    GameServerPeer::setDatabaseClock(h.server, nullptr);
}

// Check that universal spawn accepts mob IDs and display names.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_spawn_accepts_mob_ids_and_display_names) {
    const std::string dir = universalCommandDataDir("universal-choice");
    CHECK(!dir.empty());
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-universal-choice", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    }, dir, 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    universalTestWallMillis = h.server.database().nowMillis();
    GameServerPeer::setDatabaseClock(h.server, universalTestWallClock);
    constexpr std::int64_t cooldown = 72LL * 60 * 60 * 1000;
    const std::vector<std::pair<std::string, std::string>> requests = {
        {"bee", "bee"}, {"soldier_ant", "soldier_ant"}, {"SoLdIeR   AnT", "soldier_ant"},
    };
    int expectedRoots = 0;
    for (const auto& request : requests) {
        CHECK(say(h, boss, "/admin universal spawn " + request.first));
        const Json saved = h.server.database().storedTable("universalSpawn");
        CHECK(saved["placed"].asBool());
        CHECK(!saved["pending"].asBool());
        CHECK_EQ(saved["mob"].asString(), request.second);
        CHECK_EQ(saved["readyAt"].asDouble(), static_cast<double>(universalTestWallMillis + cooldown));
        ++expectedRoots;
        int roots = 0;
        int selectedRoots = 0;
        Query<UniversalEvent, MobType> mobs{h.server.world()};
        // Count matching mobs.
        // Callback time O(bytes), space O(1).
        mobs.each([&](Entity entity, UniversalEvent& event, MobType& type) {
            if (event.root != entity) return;
            ++roots;
            CHECK_EQ(type.rarity, Rarity::Universal);
            if (content().mob(type.configIndex).id == request.second) ++selectedRoots;
        });
        CHECK_EQ(roots, expectedRoots);
        CHECK_EQ(selectedRoots, request.second == "bee" ? 1 : expectedRoots - 1);
        universalTestWallMillis += cooldown;
    }
    GameServerPeer::setDatabaseClock(h.server, nullptr);
}

// Check that universal bypass requires spawn permission and preserves the normal clock.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_bypass_requires_spawn_permission_and_preserves_the_normal_clock) {
    const std::string dir = universalCommandDataDir("universal-bypass");
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-universal-bypass", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "three", "password7", true, 3);
        seedUser(path, "four", "password7", true, 4);
        seedUser(path, "visitor", "password7");
    }, dir, 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, three, four, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, three, "three", "password7"));
    CHECK(loginAs(h, four, "four", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    // Get the roots.
    // Callback time O(events), space O(1).
    const auto roots = [&] {
        int count = 0;
        Query<UniversalEvent> events{h.server.world()};
        // Inspect each event.
        // Callback time O(1), space O(1).
        events.each([&](Entity entity, UniversalEvent& event) { count += event.root == entity; });
        return count;
    };
    CHECK(say(h, visitor, "/admin universal bypass"));
    CHECK(sawText(visitor, "Command does not exist."));
    CHECK(say(h, four, "/admin universal bypass bee"));
    CHECK(sawText(four, "cannot spawn mobs"));
    CHECK_EQ(roots(), 0);
    CHECK(h.server.database().storedTable("universalBypassRequests").isNull());

    // A bypass before the first normal event does not start its clock.
    CHECK(say(h, three, "/admin universal bypass"));
    CHECK_EQ(roots(), 1);
    CHECK(h.server.database().storedTable("universalSpawn").isNull());
    CHECK_EQ(h.server.database().storedTable("universalBypassRequests").size(), std::size_t{0});
    CHECK(sawText(three, "normal Universal cooldown is unchanged"));

    CHECK(say(h, boss, "/admin universal spawn bee"));
    CHECK_EQ(roots(), 2);
    const Json normal = h.server.database().storedTable("universalSpawn");
    CHECK(normal["placed"].asBool());
    int expected = 2;
    for (const std::string choice : {"bee", "\"Soldier Ant\"", "random"}) {
        CHECK(say(h, boss, "/admin universal bypass " + choice));
        CHECK_EQ(roots(), ++expected);
        CHECK_EQ(h.server.database().storedTable("universalSpawn").dump(), normal.dump());
        CHECK_EQ(h.server.database().storedTable("universalBypassRequests").size(), std::size_t{0});
    }
    CHECK_EQ(h.server.database().storedTable("notifications").size(), std::size_t{5});
    CHECK(say(h, boss, "/admin universal bypass not_a_real_mob"));
    CHECK(sawText(boss, "Unknown mob"));
    CHECK(say(h, boss, "/admin universal bypass hornet"));
    CHECK(sawText(boss, "No reachable Ultra zone"));
    CHECK(say(h, boss, "/admin universal spawn bee"));
    CHECK(sawText(boss, "Universal cooldown:"));
    CHECK_EQ(roots(), expected);
    CHECK_EQ(h.server.database().storedTable("universalSpawn").dump(), normal.dump());
    CHECK_EQ(h.server.database().storedTable("universalBypassRequests").size(), std::size_t{0});
    Database reopened;
    std::string error;
    CHECK(reopened.load(h.dbPath, error));
    CHECK_EQ(reopened.storedTable("universalSpawn").dump(), normal.dump());
    CHECK_EQ(reopened.storedTable("universalBypassRequests").size(), std::size_t{0});
}

// Check that universal bypass completion is scoped to its request and cleans failed requests.
// Time O(setup + T), space O(state + S).
TEST(universal_bypass_completion_is_scoped_to_its_request_and_cleans_failed_requests) {
    Harness h("cmd-universal-bypass-completion", {}, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    Json normal = Json::object();
    normal["requestId"] = "normal-pending";
    normal["pending"] = true;
    normal["slot"] = 2;
    normal["mob"] = "bee";
    normal["realm"] = 0;
    normal["readyAt"] = static_cast<double>(h.server.database().nowMillis() + 72LL * 60 * 60 * 1000);
    GameServerPeer::seedUniversalSpawnRequest(h.server, normal, false);
    Json bypass = normal;
    bypass.erase("readyAt");
    bypass["requestId"] = "bypass-pending";
    GameServerPeer::seedUniversalSpawnRequest(h.server, bypass, true);

    // Another shard cannot complete or release this request.
    GameServerPeer::completeUniversalSpawn(h.server, "bypass-pending", false, 3);
    CHECK_EQ(h.server.database().storedTable("universalBypassRequests").size(), std::size_t{1});
    GameServerPeer::completeUniversalSpawn(h.server, "bypass-pending", false, 2);
    CHECK_EQ(h.server.database().storedTable("universalBypassRequests").size(), std::size_t{0});
    CHECK_EQ(h.server.database().storedTable("universalSpawn").dump(), normal.dump());
    CHECK_EQ(h.server.database().storedTable("notifications").size(), std::size_t{0});

    // A late/duplicate success cannot revive a failed bypass or overwrite
    // the normal reservation that was pending alongside it.
    GameServerPeer::completeUniversalSpawn(h.server, "bypass-pending", true, 2);
    CHECK_EQ(h.server.database().storedTable("notifications").size(), std::size_t{0});
    CHECK_EQ(h.server.database().storedTable("universalSpawn").dump(), normal.dump());
    GameServerPeer::completeUniversalSpawn(h.server, "normal-pending", false, 2);
    CHECK_EQ(h.server.database().storedTable("universalSpawn")["readyAt"].asDouble(), 0.0);
}

// Check that universal spawn rejects unknown and mobs without ultra biomes without spending
// cooldown.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_spawn_rejects_unknown_and_mobs_without_ultra_biomes_without_spending_cooldown) {
    const std::string dir = universalCommandDataDir("universal-invalid-choice");
    CHECK(!dir.empty());
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-universal-invalid-choice", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    }, dir, 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    universalTestWallMillis = h.server.database().nowMillis();
    GameServerPeer::setDatabaseClock(h.server, universalTestWallClock);
    // Set up the unchanged after refusals.
    // Callback time O(T), space O(S) (including dump() and storedTable()).
    const auto unchangedAfterRefusals = [&] {
        const std::string before = h.server.database().storedTable("universalSpawn").dump();
        const auto unknownMark = boss.chatSequence();
        CHECK(say(h, boss, "/admin universal spawn not_a_real_mob"));
        CHECK(sawTextSince(boss, unknownMark, "Unknown mob"));
        CHECK_EQ(h.server.database().storedTable("universalSpawn").dump(), before);
        const auto noZoneMark = boss.chatSequence();
        CHECK(say(h, boss, "/admin universal spawn hornet"));
        CHECK(sawTextSince(boss, noZoneMark, "No reachable Ultra zone"));
        CHECK_EQ(h.server.database().storedTable("universalSpawn").dump(), before);
    };
    unchangedAfterRefusals();
    CHECK(h.server.database().storedTable("universalSpawn").isNull());
    const auto listMark = boss.chatSequence();
    CHECK(say(h, boss, "/admin universal list"));
    CHECK(sawTextSince(boss, listMark, "Universal mobs available in Ultra zones:"));
    CHECK(sawTextSince(boss, listMark, "Bee"));
    CHECK(sawTextSince(boss, listMark, "Soldier Ant"));
    CHECK(!sawTextSince(boss, listMark, "Hornet"));
    CHECK(h.server.database().storedTable("universalSpawn").isNull());

    CHECK(say(h, boss, "/admin universal spawn bee"));
    CHECK(h.server.database().storedTable("universalSpawn")["placed"].asBool());
    universalTestWallMillis += 72LL * 60 * 60 * 1000;
    // An expired durable event row is preserved too, including its request ID
    // and readyAt timestamp; a refusal does not start a new reservation.
    unchangedAfterRefusals();
    int roots = 0;
    Query<UniversalEvent> mobs{h.server.world()};
    // Inspect each mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity entity, UniversalEvent& event) { roots += event.root == entity; });
    CHECK_EQ(roots, 1);
    CHECK_EQ(h.server.database().storedTable("notifications").size(), std::size_t(1));
    GameServerPeer::setDatabaseClock(h.server, nullptr);
}

// Check that universal credit follows a real account through split last body and reconnect.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_credit_follows_a_real_account_through_split_last_body_and_reconnect) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("universal-account-credit", [](const std::string& path) {
        seedUser(path, "alice", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient alice;
    CHECK(loginAs(h, alice, "alice", "password7"));
    alice.joinGame(1000, 800, "garden", "Alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));
    const Entity target = h.server.world().create();
    Health health;
    health.current = health.max = 1000;
    h.server.world().add<Health>(target, health);
    h.server.world().add<UniversalEvent>(target, UniversalEvent{target});
    Entity body = GameServerPeer::bodyOf(h.server, "alice");
    GameServerPeer::creditUniversal(h.server, target, body, 8);
    CHECK(GameServerPeer::split(h.server, "alice"));
    Session* session = GameServerPeer::sessionOf(h.server, "alice");
    CHECK(session != nullptr && session->splitOther != NULL_ENTITY);
    if (session == nullptr || session->splitOther == NULL_ENTITY) return;
    GameServerPeer::creditUniversal(h.server, target, session->splitOther, 8);
    auto paid = GameServerPeer::universalRecipients(h.server, target);
    CHECK_EQ(paid.size(), std::size_t(1));
    CHECK(paid == std::vector<Entity>{session->entity});
    const auto& splitLedger = h.server.world().get<UniversalDamageLedger>(target);
    CHECK_EQ(splitLedger.members.size(), std::size_t(1));

    alice.leaveGame();
    // Check whether the player has the expected body.
    // Callback time O(sessions * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return GameServerPeer::bodyOf(h.server, "alice") == NULL_ENTITY; }));
    session = GameServerPeer::sessionOf(h.server, "alice");
    CHECK(session != nullptr && session->lastBody != NULL_ENTITY);
    if (session == nullptr) return;
    const Entity lastBody = session->lastBody;
    GameServerPeer::creditUniversal(h.server, target, lastBody, 1);
    paid = GameServerPeer::universalRecipients(h.server, target);
    CHECK_EQ(paid.size(), std::size_t(1));
    CHECK(paid == std::vector<Entity>{lastBody});

    alice.joinGame(1000, 800, "garden", "Alice");
    // Check whether the player has the expected body.
    // Callback time O(sessions * bytes), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return GameServerPeer::bodyOf(h.server, "alice") != NULL_ENTITY; }));
    body = GameServerPeer::bodyOf(h.server, "alice");
    CHECK(body != lastBody);
    paid = GameServerPeer::universalRecipients(h.server, target);
    CHECK_EQ(paid.size(), std::size_t(1));
    CHECK(paid == std::vector<Entity>{body});
    alice.disconnect();
    // Check whether the player has an active session.
    // Callback time O(sessions * bytes), space O(1).
    CHECK(h.stepUntil({}, [&] { return GameServerPeer::sessionOf(h.server, "alice") == nullptr; }));
    CHECK(GameServerPeer::universalRecipients(h.server, target).empty());
    NetClient reconnect;
    CHECK(loginAs(h, reconnect, "alice", "password7"));
    reconnect.joinGame(1000, 800, "garden", "Alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&reconnect}, [&] { return reconnect.status() == NetClient::Status::Playing; }));
    paid = GameServerPeer::universalRecipients(h.server, target);
    CHECK_EQ(paid.size(), std::size_t(1));
    CHECK(paid == std::vector<Entity>{GameServerPeer::bodyOf(h.server, "alice")});
    const auto& ledger = h.server.world().get<UniversalDamageLedger>(target);
    CHECK_EQ(ledger.members.size(), std::size_t(1));
    CHECK_EQ(ledger.creditedDamage, 17.0);
    CHECK(say(h, reconnect, "/squad-create"));
    CHECK(sawText(reconnect, "credited with damage to a Universal mob"));
    CHECK(!reconnect.squad().inSquad);
    h.server.world().destroy(target);
    CHECK(say(h, reconnect, "/squad-create"));
    CHECK(reconnect.squad().inSquad);
}

// Leaving on the first hit does not change the personal loot threshold.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_damage_removes_squad_members_but_preserves_individual_credit) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("universal-squad-credit", [](const std::string& path) {
        seedUser(path, "lead", "password7");
        seedUser(path, "mate", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient lead, mate;
    CHECK(loginAs(h, lead, "lead", "password7"));
    CHECK(loginAs(h, mate, "mate", "password7"));
    lead.joinGame(1000, 800, "garden", "Lead");
    mate.joinGame(1000, 800, "garden", "Mate");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&lead, &mate}, [&] {
        return lead.status() == NetClient::Status::Playing && mate.status() == NetClient::Status::Playing;
    }));
    const Entity target = h.server.world().create();
    Health health;
    health.current = health.max = 1000;
    h.server.world().add<Health>(target, health);
    h.server.world().add<UniversalEvent>(target, UniversalEvent{target});
    const Entity leadBody = GameServerPeer::bodyOf(h.server, "lead");
    const Entity mateBody = GameServerPeer::bodyOf(h.server, "mate");
    constexpr std::uint32_t bossId = 1234567;
    h.server.world().add<NetId>(target, NetId{bossId});
    h.server.world().add<Transform>(target);
    h.server.world().add<MobType>(target).rarity = Rarity::Universal;
    h.server.world().add<Bounty>(target);
    CHECK(say(h, lead, "/squad-create public"));
    CHECK(say(h, lead, "/squad-invite mate"));
    h.step(3, {&lead, &mate});
    CHECK(say(h, mate, "/squad-accept"));
    h.step(3, {&lead, &mate});
    CHECK_EQ(mate.squad().members.size(), std::size_t(2));
    const std::string squadId = lead.squad().id;
    // An ordinary mob and an encounter helper cannot earn boss credit.
    const Entity helper = h.server.world().create();
    h.server.world().add<Health>(helper, health);
    GameServerPeer::damageAndBankKills(h.server, helper, leadBody, 1, h.clock);
    h.server.world().add<UniversalEvent>(helper, UniversalEvent{target});
    GameServerPeer::damageAndBankKills(h.server, helper, leadBody, 1, h.clock);
    h.server.world().destroy(helper);
    GameServerPeer::creditUniversal(h.server, target, leadBody, 0);
    GameServerPeer::creditUniversal(h.server, target, leadBody, -1);
    h.step(2, {&lead, &mate});
    CHECK(lead.squad().inSquad);

    GameServerPeer::damageAndBankKills(h.server, target, leadBody, 1, h.clock);
    CHECK(h.stepUntil({&lead, &mate}, [&] {
        return !lead.squad().inSquad && mate.squad().members.size() == 1 &&
               mate.squad().members.front().leader;
    }));
    CHECK_EQ(mate.squad().id, squadId);
    CHECK(sawText(lead, "removed from your squad"));
    CHECK(GameServerPeer::universalRecipients(h.server, target).empty());
    CHECK(say(h, lead, "/squad-join " + squadId));
    CHECK(sawText(lead, "credited with damage to a Universal mob"));
    CHECK(!lead.squad().inSquad);
    CHECK(say(h, mate, "/squad-invite lead"));
    CHECK(sawText(mate, "credited with damage to a Universal mob"));
    h.step(2, {&lead, &mate});
    CHECK(!lead.squadInvite().waiting);

    GameServerPeer::damageAndBankKills(h.server, target, leadBody, 14, h.clock);
    CHECK(GameServerPeer::universalRecipients(h.server, target) == std::vector<Entity>{leadBody});
    GameServerPeer::damageAndBankKills(h.server, target, mateBody, 14, h.clock);
    CHECK(GameServerPeer::universalRecipients(h.server, target) == std::vector<Entity>{leadBody});
    CHECK(h.stepUntil({&lead, &mate}, [&] {
        const auto* first = lead.mobDamageBoard().find(bossId);
        const auto* second = mate.mobDamageBoard().find(bossId);
        return first && first->permille == 15 && first->eligible &&
               second && second->permille == 14 && !second->eligible;
    }));
    CHECK(!mate.squad().inSquad);
    CHECK(say(h, mate, "/squad-create"));
    CHECK(!mate.squad().inSquad);
    GameServerPeer::damageAndBankKills(h.server, target, mateBody, 1, h.clock);
    CHECK(h.stepUntil({&lead, &mate}, [&] {
        const auto* share = mate.mobDamageBoard().find(bossId);
        return share && share->permille == 15 && share->eligible;
    }));
    h.server.world().add<Dead>(mateBody, Dead{});
    const auto paid = GameServerPeer::universalRecipients(h.server, target);
    CHECK_EQ(paid.size(), std::size_t(2));
    CHECK(std::find(paid.begin(), paid.end(), leadBody) != paid.end());
    CHECK(std::find(paid.begin(), paid.end(), mateBody) != paid.end());
}

TEST(universal_damage_blocks_squad_invites_until_the_last_encounter_ends) {
    Harness h("universal-squad-invites", [](const std::string& path) {
        seedUser(path, "lead", "password7");
        seedUser(path, "mate", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient lead, mate;
    CHECK(loginAs(h, lead, "lead", "password7"));
    CHECK(loginAs(h, mate, "mate", "password7"));
    CHECK(say(h, lead, "/guild-create ABC12"));
    CHECK(say(h, lead, "/guild-invite mate"));
    CHECK(say(h, mate, "/guild-accept"));
    mate.joinGame(1000, 800, "garden", "Mate");
    CHECK(h.stepUntil({&lead, &mate}, [&] {
        return mate.guild().joined && mate.status() == NetClient::Status::Playing;
    }));
    CHECK(say(h, lead, "/squad-create public"));
    CHECK(say(h, lead, "/squad-invite mate"));
    CHECK(h.stepUntil({&lead, &mate}, [&] { return mate.squadInvite().waiting; }));

    World& world = h.server.world();
    const Entity body = GameServerPeer::bodyOf(h.server, "mate");
    const Entity first = world.create(), second = world.create();
    for (const Entity boss : {first, second}) {
        auto& health = world.add<Health>(boss);
        health.current = health.max = 1000;
        world.add<UniversalEvent>(boss, UniversalEvent{boss});
        GameServerPeer::creditUniversal(h.server, boss, body, 0.25);
    }
    CHECK(h.stepUntil({&lead, &mate}, [&] { return !mate.squadInvite().waiting; }));
    CHECK(say(h, mate, "/squad-accept"));
    CHECK(sawText(mate, "credited with damage to a Universal mob"));
    CHECK(!mate.squad().inSquad);
    world.destroy(first);
    const auto mark = lead.chatSequence();
    lead.requestGuildInviteToSquad("mate");
    lead.requestGuildSquadAll();
    mate.requestGuildSquadAll();
    mate.requestGuildInviteToSquad("lead");
    h.step(10, {&lead, &mate});
    CHECK(sawTextSince(lead, mark, "credited with damage to a Universal mob"));
    CHECK(sawTextSince(lead, mark, "No online guildmates available"));
    CHECK(!mate.squadInvite().waiting);
    CHECK(!mate.squad().inSquad);
    CHECK(say(h, mate, "/squad-join " + lead.squad().id));
    CHECK(!mate.squad().inSquad);

    world.add<Dead>(second);
    CHECK(say(h, mate, "/squad-join " + lead.squad().id));
    CHECK_EQ(mate.squad().members.size(), std::size_t(2));
}

// Check that admin apex lists apex mobs alive and players in the trial grounds.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_apex_lists_apex_mobs_alive_and_players_in_the_trial_grounds) {
    // Create the test accounts.
    // Callback time O(log fields + T), space O(S).
    Harness h("cmd-apex", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "trialist", "password7");
        // The Trial Grounds open only once the secret room is found.
        Database db;
        std::string error;
        db.load(path, error);
        const Account* account = db.findUser("trialist");
        if (account == nullptr) return;
        db.progress(account->id).extra["trialGrounds"]["unlocked"] = true;
        db.markDirty();
        db.save();
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    boss.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss}, [&] { return boss.status() == NetClient::Status::Playing; }, 200));

    // Nothing to report yet.
    std::uint64_t mark = boss.chatSequence();
    CHECK(say(h, boss, "/admin apex"));
    h.step(2, {&boss});
    CHECK(sawTextSince(boss, mark, "No apex mobs alive."));
    CHECK(sawTextSince(boss, mark, "Nobody is in the Trial Grounds."));

    NetClient trialist;
    CHECK(loginAs(h, trialist, "trialist", "password7"));
    trialist.joinGame(1920, 1080, std::string(kTrialsSpawnChoice) + ":1", "trialist", false);
    CHECK(h.stepUntil({&boss, &trialist},
                      // Check whether the client is in the game.
                      // Callback time O(1), space O(1).
                      [&] { return trialist.status() == NetClient::Status::Playing; }, 200));

    // A fresh server's apex clocks are cooling down, so the console refuses
    // an apex: two rare bees, and one of them made apex in place.
    CHECK(say(h, boss, "/admin spawn bee rare 2"));
    h.step(2, {&boss, &trialist});
    const std::uint16_t bee = content().mobIndex("bee");
    int promoted = 0;
    Query<MobTag, MobType> bees{h.server.world()};
    // Count matching bees.
    // Callback time O(1), space O(1).
    bees.each([&](Entity, MobTag&, MobType& type) {
        if (promoted == 0 && type.configIndex == bee && type.rarity == Rarity::Rare) {
            type.rarity = Rarity::Apex;
            ++promoted;
        }
    });
    CHECK_EQ(promoted, 1);

    mark = boss.chatSequence();
    CHECK(say(h, boss, "/admin trials"));
    h.step(2, {&boss, &trialist});
    // The apex bee, once; the rare one is not listed.
    CHECK(sawTextSince(boss, mark, "Apex mobs alive (1):"));
    CHECK(sawTextSince(boss, mark, "Apex Bee - "));
    CHECK(sawTextSince(boss, mark, "% health"));
    CHECK(!sawTextSince(boss, mark, "Rare Bee"));
    CHECK(sawTextSince(boss, mark, "In the Trial Grounds (1):"));
    CHECK(sawTextSince(boss, mark, "trialist - floor 1 (Common), chamber 1/3, waiting to start"));
}

// Check that a magician casts its wands and pays only for itself through the real server loop.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_magician_casts_its_wands_and_pays_only_for_itself_through_the_real_server_loop) {
    // The shipped mob, with its wand and drops as the test's own petals: the
    // ring is under test here, whatever the shipped wand's numbers come to.
    const std::string dir = stageDataDirWithPetals("magician", R"JSON({
      "magic_wand": {"name": "Test Wand", "damage": 0, "size": 1, "cooldown": 1500, "count": 1,
        "petMobRandom": true, "petCount": 1, "petCountMax": 3, "ignoresMobs": true},
      "divider": {"name": "Test Divider", "damage": 0, "size": 1, "cooldown": 1500, "count": 1}
    })JSON");
    if (dir.empty()) { CHECK(false); return; }
    struct Cleanup {
        std::string dir;
        // Clean up after the test.
        // Time O(bytes), space O(bytes).
        ~Cleanup() { removeDataDir(dir); }
    } cleanup{dir};

    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-magician", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    }, dir, 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    World& world = h.server.world();
    Entity player = NULL_ENTITY;
    Query<PlayerTag> players{world};
    // Inspect each player.
    // Callback time O(1), space O(1).
    players.each([&](Entity e, PlayerTag&) { player = e; });
    CHECK(player != NULL_ENTITY);
    if (player == NULL_ENTITY) return;
    world.get<Health>(player).invulnerableUntilMillis = 1e18;

    CHECK(say(h, client, "/admin spawn magician super 1"));
    const std::uint16_t magicianType = content().mobIndex("magician");
    Entity magician = NULL_ENTITY;
    // Check the expected magician.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        Query<MobTag, MobType> mobs{world};
        // Check the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, MobType& type) {
            if (type.configIndex == magicianType) magician = e;
        });
        return magician != NULL_ENTITY;
    }, 60));
    if (magician == NULL_ENTITY) return;

    // It finds the flower on its own, and every wand comes round.
    // Check the wand ring around the mob.
    // Callback time O(squads), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        const MobWandRing* ring = world.tryGet<MobWandRing>(magician);
        if (ring == nullptr) return false;
        for (const std::vector<Entity>& squad : ring->squads) {
            if (squad.empty()) return false;
        }
        return true;
    }, 200));
    std::vector<Entity> summons;
    Query<WandSummon> conjured{world};
    // Collect matching conjured.
    // Callback time O(1), space O(1) (amortized).
    conjured.each([&](Entity e, WandSummon& summon) {
        CHECK_EQ(summon.caster, magician);
        summons.push_back(e);
    });
    CHECK(summons.size() >= 5);
    for (const Entity pet : summons) {
        CHECK(!world.has<Bounty>(pet));
        CHECK(rarityIndex(world.get<MobType>(pet).rarity) <= rarityIndex(Rarity::Ultra));
        CHECK(world.get<Faction>(pet).team == Team::Hostiles);
    }

    // Who the client can see, a summon being a mob like any other to it.
    // Check the entities visible to the client.
    // Callback time O(1), space O(1) (expected).
    CHECK(h.stepUntil({&client}, [&] {
        const auto& seen = client.view().entities();
        return seen.count(world.get<NetId>(magician).value) != 0 &&
               seen.count(world.get<NetId>(summons.front()).value) != 0;
    }, 60));

    // Get the drops on ground.
    // Callback time O(drops + ids log ids), space O(log ids).
    const auto dropsOnGround = [&] {
        std::vector<std::string> ids;
        Query<DropTag, DropItem> drops{world};
        // Collect matching drops.
        // Callback time O(1), space O(1) (amortized).
        drops.each([&](Entity, DropTag&, DropItem& item) {
            const std::string& id = content().petal(item.configIndex).id;
            if (id == "magic_wand" || id == "divider") ids.push_back(id);
        });
        std::sort(ids.begin(), ids.end());
        return ids;
    };

    // A summon the flower kills leaves nothing on the ground.
    world.add<Dead>(summons.front(), Dead{player});
    h.step(5, {&client});
    CHECK(dropsOnGround().empty());

    // The magician itself pays out one of each, and takes the rest with it.
    // The flower steps away first: a drop that lands beside it is picked up
    // within the five ticks below, and which of the two lands nearest is the
    // luck of the scatter roll. Keep the kill on screen so even an Eternal+
    // drop stays on the ground to count.
    world.get<Transform>(player).position = world.get<Transform>(magician).position +
                                            Vec2{600.0, 0.0};
    Health& health = world.get<Health>(magician);
    world.get<Bounty>(magician).credit(player, health.max);
    health.current = 0.0;
    world.add<Dead>(magician, Dead{player});
    h.step(5, {&client});
    CHECK(dropsOnGround() == (std::vector<std::string>{"divider", "magic_wand"}));
    for (const Entity pet : summons) {
        CHECK(!world.isAlive(pet) || world.has<Dead>(pet));
    }
}

// Check that a boss from the console is announced to the whole server.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_boss_from_the_console_is_announced_to_the_whole_server) {
    // The announcement is a property of the SPAWNER, not of the band fill: a
    // boss the console conjures is as much an event as one a difficulty-200
    // band rolled in a corner nobody has visited, and the same queue carries
    // both into chat and on to the bot controller.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-boss-announce", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    CHECK(say(h, client, "/admin spawn bee super 1"));
    // The queue is drained on the tick after the command, and the line is
    // worded per recipient: this one is standing on the boss, so it is told
    // where rather than that it happened "somewhere".
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, "has spawned"); }, 60));
    CHECK(sawText(client, "A Super Bee has spawned"));

    // And nothing below the line says a word, an ultra included. Named
    // precisely rather than "no spawn line at all", because the world is
    // stocking itself the whole time this runs and its own difficulty-100
    // band is entitled to roll a super while we watch.
    CHECK(say(h, client, "/admin spawn bee ultra 1"));
    h.step(30, {&client});
    CHECK(!sawText(client, "Ultra bee has spawned"));
}

// Check that a boss is announced to a player still on the title screen.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_boss_is_announced_to_a_player_still_on_the_title_screen) {
    // The title screen draws the same chat box the game does, so signing in is
    // what puts a player in the audience, not joining. With no flower there is
    // no section to be standing in, so the line can only say "somewhere".
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-boss-announce-title", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "idle", "password8");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient idle;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, idle, "idle", "password8"));
    boss.joinGame(1920, 1080, {}, "Boss");
    CHECK(h.stepUntil({&boss, &idle},
                      // Check whether the client is in the game.
                      // Callback time O(1), space O(1).
                      [&] { return boss.status() == NetClient::Status::Playing; }, 200));

    boss.sendChat("/admin spawn bee super 1");
    CHECK(h.stepUntil({&boss, &idle},
                      // Check for the expected chat message.
                      // Callback time O(bytes * pattern), space O(bytes).
                      [&] { return sawText(idle, "A Super Bee has spawned somewhere!"); }, 120));
    CHECK(idle.status() == NetClient::Status::LoggedIn);
}

// Check that the console cannot spawn an eternal while its biome clock cools down.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_console_cannot_spawn_an_eternal_while_its_biome_clock_cools_down) {
    // A server that has just started has every boss clock cooling down (they
    // are dealt out over one cooldown, none ready at boot), so an eternal or an
    // apex typed now is refused -- nothing stands and chat says why -- while
    // a super beside it is spawned as ever.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-spawn-cooling", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    // Get the live of rarity.
    // Callback time O(mobs), space O(1).
    const auto liveOfRarity = [&](Rarity rarity) {
        int count = 0;
        Query<MobTag, MobType> mobs{h.server.world()};
        // Inspect each mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, MobType& type) { count += type.rarity == rarity ? 1 : 0; });
        return count;
    };

    CHECK(say(h, client, "/admin spawn bee unique"));
    CHECK(sawText(client, "unique clock is cooling down"));
    CHECK(say(h, client, "/admin spawn bee apex 3"));
    CHECK(sawText(client, "apex clock is cooling down"));
    h.step(30, {&client});
    CHECK_EQ(liveOfRarity(Rarity::Eternal), 0);
    CHECK_EQ(liveOfRarity(Rarity::Apex), 0);
    CHECK(!sawText(client, "Eternal bee has spawned"));
    CHECK(!sawText(client, "Apex bee has spawned"));

    const int supers = liveOfRarity(Rarity::Super);
    CHECK(say(h, client, "/admin spawn bee super"));
    CHECK(sawText(client, "Spawned super bee"));
    CHECK(liveOfRarity(Rarity::Super) > supers);

    // The same cooling clocks let a whole batch of dummies through. They
    // must still be unchanged after the population pass records live bosses.
    const std::string clocksBefore = h.server.database().storedTable("bossClocks").dump();
    CHECK(say(h, client, "/admin spawn target_dummy unique 1000 1000"));
    CHECK(sawText(client, "Spawned unique target_dummy"));
    CHECK(say(h, client, "/admin spawn target_dummy apex 1000 1000 2"));
    CHECK(sawText(client, "Spawned 2x apex target_dummy"));
    h.clock += kPopulationIntervalMillis;
    h.step(1, {&client});
    CHECK_EQ(liveOfRarity(Rarity::Eternal), 1);
    CHECK_EQ(liveOfRarity(Rarity::Apex), 2);
    CHECK_EQ(h.server.database().storedTable("bossClocks").dump(), clocksBefore);
}

// Check that a full admin named a19kisme is held to the boss clock.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_full_admin_named_a19kisme_is_held_to_the_boss_clock) {
    // The owner's account name used to wave the console past a biome's boss
    // clocks. Being a full admin is the database flag and nothing more, so a
    // full admin of that name is refused exactly as any other is -- nothing
    // stands, and the clock is not spent again.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-spawn-cooling-a19", [](const std::string& path) {
        seedUser(path, "a19kisme", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "a19kisme", "password7"));
    client.joinGame(1920, 1080, {}, "Owner");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    // Get the live of rarity.
    // Callback time O(mobs), space O(1).
    const auto liveOfRarity = [&](Rarity rarity) {
        int count = 0;
        Query<MobTag, MobType> mobs{h.server.world()};
        // Inspect each mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, MobType& type) { count += type.rarity == rarity ? 1 : 0; });
        return count;
    };
    const std::string clocksBefore = h.server.database().storedTable("bossClocks").dump();

    CHECK(say(h, client, "/admin spawn bee unique"));
    CHECK(sawText(client, "unique clock is cooling down"));
    CHECK(say(h, client, "/admin spawn bee apex 3"));
    CHECK(sawText(client, "apex clock is cooling down"));
    h.step(30, {&client});
    CHECK_EQ(liveOfRarity(Rarity::Eternal), 0);
    CHECK_EQ(liveOfRarity(Rarity::Apex), 0);
    CHECK(!sawText(client, "Eternal bee has spawned"));
    CHECK(!sawText(client, "Apex bee has spawned"));
    CHECK_EQ(h.server.database().storedTable("bossClocks").dump(), clocksBefore);
}

// Check that an eternal from the console restarts its biome clock.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_eternal_from_the_console_restarts_its_biome_clock) {
    // An admin's eternal spends the biome's clock just as a wild one does: let
    // in while the clock is ready, and then the next one there waits a whole
    // cooldown. Per tier, so the apex clock is still ready afterwards.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-spawn-charge", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    // Bees only: every OTHER biome's clock is ready too, so a wild eternal can
    // roll elsewhere on the same step and is not what this test is about.
    const std::uint16_t bee = content().mobIndex("bee");
    // Get the live of rarity.
    // Callback time O(mobs), space O(1).
    const auto liveOfRarity = [&](Rarity rarity) {
        int count = 0;
        Query<MobTag, MobType> mobs{h.server.world()};
        // Inspect each mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, MobType& type) {
            count += type.configIndex == bee && type.rarity == rarity ? 1 : 0;
        });
        return count;
    };

    // Every clock is dealt within one cooldown of the first spawner pass, so
    // one apex cooldown on, all of them stand ready.
    h.clock += kApexSpawnCooldownMaxMillis;
    h.step(1, {&client});

    CHECK(say(h, client, "/admin spawn bee unique"));
    CHECK(sawText(client, "Spawned unique bee"));
    CHECK_EQ(liveOfRarity(Rarity::Eternal), 1);

    CHECK(say(h, client, "/admin spawn bee unique"));
    CHECK(sawText(client, "unique clock is cooling down"));
    CHECK_EQ(liveOfRarity(Rarity::Eternal), 1);

    CHECK(say(h, client, "/admin spawn bee apex"));
    CHECK(sawText(client, "Spawned apex bee"));
    CHECK_EQ(liveOfRarity(Rarity::Apex), 1);
    CHECK(say(h, client, "/admin spawn bee apex"));
    CHECK(sawText(client, "apex clock is cooling down"));
}

// Check that boss clocks are kept in the database and survive a restart.
// Time O(setup + ticks * tickCost), space O(state).
TEST(boss_clocks_are_kept_in_the_database_and_survive_a_restart) {
    // First run: the spawner deals the clocks out and they reach the
    // database's `bossClocks` table as wall-clock ready times.
    std::vector<std::string> biomes;
    {
        // Create the test account.
        // Callback time O(bytes * log records), space O(bytes).
        Harness h("cmd-boss-clock-save", [](const std::string& path) {
            seedUser(path, "boss", "password7", true);
        });
        if (!h.ready) { CHECK(false); return; }
        NetClient client;
        CHECK(loginAs(h, client, "boss", "password7"));
        client.joinGame(1920, 1080, {}, "Boss");
        CHECK(h.stepUntil({&client},
                          // Check whether the client is in the game.
                          // Callback time O(1), space O(1).
                          [&] { return client.status() == NetClient::Status::Playing; }, 200));
        h.step(2, {&client});

        const Json& table = h.server.database().storedTable("bossClocks");
        CHECK(table.isObject());
        biomes = table.keys();
        CHECK(!biomes.empty());
        const double now = static_cast<double>(h.server.database().nowMillis());
        for (const std::string& biome : biomes) {
            // Scattered over one cooldown from boot: still cooling, and never
            // further off than a whole cooldown.
            const double eternal = table[biome]["uniqueReadyAt"].asDouble();
            const double apex = table[biome]["apexReadyAt"].asDouble();
            CHECK(eternal > now - 1000.0 && eternal <= now + kEternalSpawnCooldownMillis + 1000.0);
            CHECK(apex > now - 1000.0 && apex <= now + kApexSpawnCooldownMaxMillis + 1000.0);
        }

        // Anyone may ask, not only an admin.
        CHECK(say(h, client, "/boss-timers"));
        CHECK(sawText(client, "Boss cooldowns:"));
    }

    // Second run, on a database whose eternal clocks came ready while it was
    // down and whose apex clocks have an hour to go: the eternal is let in at
    // once (a fresh boot would refuse it), the apex is not.
    // Create the test account.
    // Callback time O(biomes * log fields + T), space O(S).
    Harness h("cmd-boss-clock-load", [&](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        Database db;
        std::string error;
        db.load(path, error);
        const double now = static_cast<double>(db.nowMillis());
        for (const std::string& biome : biomes) {
            Json entry = Json::object();
            entry["uniqueReadyAt"] = now - 60000.0;
            entry["apexReadyAt"] = now + 3600000.0;
            db.rawTable("bossClocks")[biome] = std::move(entry);
        }
        db.markDirty();
        db.save();
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    CHECK(say(h, client, "/boss-timers"));
    CHECK(sawText(client, "eternal ready, apex 59m") || sawText(client, "eternal ready, apex 1h 0m"));

    CHECK(say(h, client, "/admin spawn bee unique"));
    CHECK(sawText(client, "Spawned unique bee"));
    CHECK(say(h, client, "/admin spawn bee apex"));
    CHECK(sawText(client, "apex clock is cooling down"));
}

// Check that an open apex window survives a restart.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_open_apex_window_survives_a_restart) {
    // Every apex clock ready: the biomes' windows ran out while the server
    // was down, all but the first's, which has an hour to go. Every biome with
    // a band on it has somewhere to put its apex.
    std::vector<std::string> biomes;
    WorldMaps shipped;
    std::string loadError;
    CHECK(shipped.load(testsupport::dataDir(), nullptr, loadError));
    for (const MapData& map : shipped.maps()) {
        const bool banded = std::any_of(map.elements().begin(), map.elements().end(),
                                        // Identify a spawn band.
                                        // Callback time O(1), space O(1).
                                        [](const MapElement& e) { return e.isSpawnBand(); });
        if (!banded || map.prestige()) continue;
        if (std::find(biomes.begin(), biomes.end(), map.biome()) != biomes.end()) continue;
        biomes.push_back(map.biome());
    }
    CHECK(biomes.size() > 1);
    // Create the test account.
    // Callback time O(biomes * log fields + T), space O(S).
    Harness h("cmd-boss-clock-window", [&](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        Database db;
        std::string error;
        db.load(path, error);
        const double now = static_cast<double>(db.nowMillis());
        for (std::size_t i = 0; i < biomes.size(); ++i) {
            Json entry = Json::object();
            entry["uniqueReadyAt"] = now + 600000.0;
            entry["apexReadyAt"] = now - 4.0 * 3600000.0;
            entry["apexDueAt"] = i > 0 ? now - 60000.0 : now + 3600000.0;
            db.rawTable("bossClocks")[biomes[i]] = std::move(entry);
        }
        db.markDirty();
        db.save();
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    h.step(net::kTicksPerSecond, {&client});

    const Json& table = h.server.database().storedTable("bossClocks");
    const double now = static_cast<double>(h.server.database().nowMillis());
    for (std::size_t i = 0; i < biomes.size(); ++i) {
        const Json& entry = table[biomes[i]];
        if (i > 0) {
            // Placed: the window is gone and the clock reads refunded while
            // the apex stands.
            CHECK(!entry["apexDueAt"].isNumber());
            CHECK(entry["apexReadyAt"].asDouble() > now - 1.1 * 3600000.0);
        } else {
            CHECK_NEAR(entry["apexDueAt"].asDouble(), now + 3600000.0, 60000.0);
        }
    }
    int apexes = 0;
    Query<MobTag, MobType, AmbientMob> mobs{h.server.world()};
    // Inspect each mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobTag&, MobType& type, AmbientMob&) {
        const BodySegment* segment = h.server.world().tryGet<BodySegment>(e);
        if (segment != nullptr && segment->chainHead != e) return;
        apexes += type.rarity == Rarity::Apex ? 1 : 0;
    });
    CHECK_EQ(apexes, static_cast<int>(biomes.size()) - 1);
}

// Check that a boss standing at a restart hands its clock back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_boss_standing_at_a_restart_hands_its_clock_back) {
    // An eternal the restart takes away was never killed, so it must not cost
    // its biome a cooldown: while it stands the table holds its clock as of
    // the moment it was spent, and a run booted from that table lets the
    // next one in at once. Killed, it spent the clock for real, and the table
    // is a whole cooldown out.
    Json standing;
    Json killed;
    {
        // Create the test account.
        // Callback time O(bytes * log records), space O(bytes).
        Harness h("cmd-boss-clock-standing", [](const std::string& path) {
            seedUser(path, "boss", "password7", true);
        });
        if (!h.ready) { CHECK(false); return; }
        NetClient client;
        CHECK(loginAs(h, client, "boss", "password7"));
        client.joinGame(1920, 1080, {}, "Boss");
        CHECK(h.stepUntil({&client},
                          // Check whether the client is in the game.
                          // Callback time O(1), space O(1).
                          [&] { return client.status() == NetClient::Status::Playing; }, 200));
        h.clock += kApexSpawnCooldownMaxMillis;
        h.step(1, {&client});

        const std::uint16_t bee = content().mobIndex("bee");
        CHECK(say(h, client, "/admin spawn bee unique"));
        CHECK(sawText(client, "Spawned unique bee"));
        Entity boss = NULL_ENTITY;
        Query<MobTag, MobType> mobs{h.server.world()};
        // Check the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, MobType& type) {
            if (type.configIndex == bee && type.rarity == Rarity::Eternal) boss = e;
        });
        CHECK(boss != NULL_ENTITY);
        if (boss == NULL_ENTITY) return;

        // Past a population pass, which is where a standing boss is noticed.
        h.step(net::kTicksPerSecond, {&client});
        standing = h.server.database().storedTable("bossClocks");

        h.server.world().add<Dead>(boss, Dead{NULL_ENTITY});
        h.step(net::kTicksPerSecond, {&client});
        killed = h.server.database().storedTable("bossClocks");
    }

    // The bee's biome is the one clock the kill sent a whole cooldown out;
    // while the bee stood, that same clock read as already spent.
    double killedAt = 0.0;
    std::string beeBiome;
    for (const std::string& biome : killed.keys()) {
        const double eternal = killed[biome]["uniqueReadyAt"].asDouble();
        if (eternal > killedAt) {
            killedAt = eternal;
            beeBiome = biome;
        }
    }
    CHECK(!beeBiome.empty());
    if (beeBiome.empty()) return;
    const double standingAt = standing[beeBiome]["uniqueReadyAt"].asDouble();
    CHECK_NEAR(killedAt - standingAt, kEternalSpawnCooldownMillis, 5000.0);

    // Look up the boot.
    // Callback time O(bytes + T), space O(bytes + S).
    const auto bootFrom = [](const char* name, const Json& table) {
        // Create the test account.
        // Callback time O(T), space O(S) (including seedUser() and load()).
        Harness h(name, [&](const std::string& path) {
            seedUser(path, "boss", "password7", true);
            Database db;
            std::string error;
            db.load(path, error);
            db.rawTable("bossClocks") = table;
            db.markDirty();
            db.save();
        });
        if (!h.ready) return std::string("no server");
        NetClient client;
        loginAs(h, client, "boss", "password7");
        client.joinGame(1920, 1080, {}, "Boss");
        // Check whether the client is in the game.
        // Callback time O(1), space O(1).
        h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                    200);
        say(h, client, "/admin spawn bee unique");
        if (sawText(client, "Spawned unique bee")) return std::string("spawned");
        if (sawText(client, "unique clock is cooling down")) return std::string("cooling");
        return std::string("no answer");
    };
    CHECK_EQ(bootFrom("cmd-boss-clock-after-standing", standing), std::string("spawned"));
    CHECK_EQ(bootFrom("cmd-boss-clock-after-kill", killed), std::string("cooling"));
}

// Check that a boss cleared by killall is saved gone by a save straight after.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_boss_cleared_by_killall_is_saved_gone_by_a_save_straight_after) {
    // killall only queues its mobs for removal at the end of the tick, so a
    // save landing first -- `/admin save` in the same breath -- still finds
    // the boss in the world. It is gone all the same, and the file must say
    // the clock it spent is spent.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-boss-clock-killall", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    h.clock += kApexSpawnCooldownMaxMillis;
    h.step(1, {&client});
    CHECK(say(h, client, "/admin spawn bee unique"));
    CHECK(sawText(client, "Spawned unique bee"));
    h.step(net::kTicksPerSecond, {&client});

    // The eternal clocks as the database FILE holds them, in ms from now.
    // Respond to the disk event.
    // Callback time O(keys * log fields + T), space O(keys + S) (including load() and storedTable()).
    const auto onDisk = [&] {
        Database db;
        std::string error;
        db.load(h.dbPath, error);
        const Json& table = db.storedTable("bossClocks");
        const double now = static_cast<double>(db.nowMillis());
        std::vector<std::pair<std::string, double>> waits;
        for (const std::string& biome : table.keys()) {
            waits.emplace_back(biome, table[biome]["uniqueReadyAt"].asDouble() - now);
        }
        return waits;
    };
    // Standing, the bee's clock is saved spent: the one biome whose clock the
    // file holds as ready, and only just.
    CHECK(say(h, client, "/admin save"));
    std::string beeBiome;
    for (const auto& wait : onDisk()) {
        if (wait.second <= 0.0 && wait.second > -60000.0) {
            CHECK(beeBiome.empty());
            beeBiome = wait.first;
        }
    }
    CHECK(!beeBiome.empty());

    // Get the saves.
    // Callback time O(bytes^2), space O(1).
    const auto saves = [&] {
        int n = 0;
        for (const ChatLine& line : client.chat()) n += line.text.find("Saved ") == 0 ? 1 : 0;
        return n;
    };
    const int savesBefore = saves();
    client.sendChat("/admin killall");
    client.sendChat("/admin save");
    // Check the latest save.
    // Callback time O(bytes^2), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return saves() > savesBefore; }, 60));
    for (const auto& wait : onDisk()) {
        if (wait.first == beeBiome) CHECK(wait.second > kEternalSpawnCooldownMillis - 60000.0);
    }
}

// Check that spawn with a bad mob type spawns nothing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(spawn_with_a_bad_mob_type_spawns_nothing) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-spawn-bad", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));

    // Get the live mobs.
    // Callback time O(mobs), space O(1).
    const auto liveMobs = [&] {
        int count = 0;
        Query<MobTag> mobs{h.server.world()};
        // Count matching mobs.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&) { ++count; });
        return count;
    };

    // A bad mob type is a server-console diagnostic and nothing else -- the
    // reference logs it inside spawnMob and still acknowledges in chat -- so
    // the only thing a player can observe is that nothing was spawned.
    const int before = liveMobs();
    CHECK(say(h, client, "/admin spawn notamob rare"));
    CHECK(sawText(client, "Spawned rare notamob"));
    CHECK_EQ(liveMobs(), before);
}

// Check that teleport moves the flower and refuses a point off the map.
// Time O(setup + ticks * tickCost), space O(state).
TEST(teleport_moves_the_flower_and_refuses_a_point_off_the_map) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-teleport", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    // A point taken from the OVERWORLD'S OWN extent, not a pair of round
    // numbers: every map states its size now, and the command refuses a
    // coordinate past the map -- so a hard-coded point is a test that starts
    // failing the moment an author resizes the world.
    //
    // And an OPEN one. The shipped map is about half solid now --
    // collision is a layer property and water, dirt and castle all collide --
    // so the middle of the map is as likely to be inside a castle wall as not.
    // `tp` puts the body exactly where it is told, and the very next movement
    // substep shoves it out of a wall, which would read here as the command
    // having missed. The nearest open tile to the geometric target is still a
    // point nobody typed into this file, so the test still follows an author
    // resizing the world.
    const Terrain& terrain = h.server.terrain();
    const Vec2 extent = terrain.realmExtent(Realm::Overworld);
    int openTx = 0;
    int openTy = 0;
    CHECK(terrain.nearestOpenTile({extent.x * 0.5, extent.y * 0.25}, openTx, openTy,
                                  Realm::Overworld));
    const Vec2 openCentre = Terrain::tileCenter(openTx, openTy);
    const double targetX = std::floor(openCentre.x);
    const double targetY = std::floor(openCentre.y);
    CHECK(!terrain.blocked({targetX, targetY}, Realm::Overworld));
    CHECK(say(h, client, "/admin tp boss " + std::to_string(static_cast<long>(targetX)) + " " +
                             std::to_string(static_cast<long>(targetY))));
    CHECK(sawText(client, "Teleported"));

    bool landed = false;
    Query<PlayerTag, Transform, PlayerAccount> flowers{h.server.world()};
    // Find the player by account.
    // Callback time O(1), space O(1).
    flowers.each([&](Entity, PlayerTag&, Transform& transform, PlayerAccount& account) {
        if (account.username != "Boss") return;
        landed = std::abs(transform.position.x - targetX) < 1.0 &&
                 std::abs(transform.position.y - targetY) < 1.0;
    });
    CHECK(landed);

    // A coordinate past the map is a typo, and typing one is how the
    // TypeScript build used to hang its tick loop. It is refused, not clamped.
    CHECK(say(h, client, "/admin tp boss 1e20 1e20"));
    CHECK(sawText(client, "Coordinates out of range"));
}

// Check that kill drops a flower and kick sends it to the title screen.
// Time O(setup + ticks * tickCost), space O(state).
TEST(kill_drops_a_flower_and_kick_sends_it_to_the_title_screen) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-kill-kick", [](const std::string& path) {
        seedUser(path, "boss", "password7", true, 1);
        seedUser(path, "peer", "password7", true, 1);
        seedUser(path, "victim", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss, peer, victim;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, peer, "peer", "password7"));
    CHECK(loginAs(h, victim, "victim", "password7"));
    peer.joinGame(1920, 1080, {}, "Peer");
    victim.joinGame(1920, 1080, {}, "Victim");
    std::vector<NetClient*> all{&boss, &peer, &victim};
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] {
        return peer.status() == NetClient::Status::Playing &&
               victim.status() == NetClient::Status::Playing;
    }, 200));

    // Usage, and nobody by that name.
    CHECK(say(h, boss, "/admin kill"));
    CHECK(sawText(boss, "Usage: kill"));
    CHECK(say(h, boss, "/admin kick nobody"));
    CHECK(sawText(boss, "Player \"nobody\" not found"));

    // An admin of the caller's own tier is out of reach of either.
    CHECK(say(h, boss, "/admin kill peer"));
    CHECK(sawText(boss, "lower tier than your own"));
    CHECK(say(h, boss, "/admin kick peer"));
    CHECK(peer.status() == NetClient::Status::Playing);

    // Get the standing.
    // Callback time O(flowers), space O(1).
    const auto standing = [&] {
        bool found = false;
        Query<PlayerTag, PlayerAccount> flowers{h.server.world()};
        // Find the player by account.
        // Callback time O(1), space O(1).
        flowers.each([&](Entity, PlayerTag&, PlayerAccount& account) {
            if (account.username == "Victim") found = true;
        });
        return found;
    };

    // kick: back on the title screen, signed in, the body gone from the world.
    CHECK(say(h, boss, "/admin kick victim"));
    CHECK(sawText(boss, "Kicked victim to the title screen."));
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return victim.status() == NetClient::Status::LoggedIn; }, 120));
    CHECK(!standing());
    // And off the title screen there is nothing left to kick.
    CHECK(say(h, boss, "/admin kick victim"));
    CHECK(sawText(boss, "Player \"victim\" not found"));

    // kill: the ordinary death, death card and all, once they are back.
    victim.joinGame(1920, 1080, {}, "Victim");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return victim.status() == NetClient::Status::Playing; }, 200));
    CHECK(say(h, boss, "/admin kill victim"));
    CHECK(sawText(boss, "Killed victim."));
    // Check whether the player has died.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return victim.dead(); }, 120));
    CHECK(say(h, boss, "/admin kill victim"));
    CHECK(sawText(boss, "already dead"));
}

// Check that admin kill all and revive reach playing players.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_kill_all_and_revive_reach_playing_players) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-kill-revive", [](const std::string& path) {
        seedUser(path, "boss", "password7", true, 1);
        seedUser(path, "peer", "password7", true, 1);
        seedUser(path, "alice", "password7");
        seedUser(path, "bob", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, peer, alice, bob;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, peer, "peer", "password7"));
    CHECK(loginAs(h, alice, "alice", "password7"));
    CHECK(loginAs(h, bob, "bob", "password7"));
    peer.joinGame(1920, 1080, {}, "Peer");
    alice.joinGame(1920, 1080, {}, "Alice");
    bob.joinGame(1920, 1080, {}, "Bob");
    const std::vector<NetClient*> clients{&boss, &peer, &alice, &bob};
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] {
        return peer.status() == NetClient::Status::Playing &&
               alice.status() == NetClient::Status::Playing &&
               bob.status() == NetClient::Status::Playing;
    }, 200));

    CHECK(say(h, boss, "/admin kill all"));
    CHECK(sawText(boss, "Killed 2 players."));
    // Check whether the player has died.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] { return alice.dead() && bob.dead(); }, 120));
    CHECK(!peer.dead());
    CHECK(say(h, boss, "/admin revive alice"));
    // Check whether the player is alive.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] { return !alice.dead(); }, 120));
    CHECK(bob.dead());
    CHECK(say(h, boss, "/admin kill alice"));
    // Check whether the player has died.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] { return alice.dead(); }, 120));
    CHECK(say(h, boss, "/admin revive all"));
    CHECK(sawText(boss, "Revived 2 players."));
    // Check whether the player is alive.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] { return !alice.dead() && !bob.dead(); }, 120));
}

// Check that mute stops chat but not commands.
// Time O(setup + ticks * tickCost), space O(state).
TEST(mute_stops_chat_but_not_commands) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-mute", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "loud", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient loud;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, loud, "loud", "password7"));

    CHECK(say(h, boss, "/admin mute loud"));
    CHECK(sawText(boss, "Muted loud"));

    const std::size_t bossLines = boss.chat().size();
    loud.sendChat("can you hear me");
    h.step(30, {&boss, &loud});
    CHECK_EQ(boss.chat().size(), bossLines);
    CHECK(sawText(loud, "You are muted"));

    // A mute bars a player from talking to other players, not from asking the
    // server about their own account.
    CHECK(say(h, loud, "/biome"));
    CHECK(sawText(loud, "populated biome"));

    CHECK(say(h, boss, "/admin unmute loud"));
    const std::size_t after = boss.chat().size();
    loud.sendChat("and now");
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &loud}, [&] { return boss.chat().size() > after; }, 120));
    CHECK(sawText(boss, "and now"));
}

// Check that a guest cannot talk until it has a username.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_guest_cannot_chat_until_it_picks_a_username) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-guest-chat", [](const std::string& path) { seedUser(path, "boss", "password7", true); });
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, guest;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(connectClient(h, guest));
    guest.requestGuest();
    // Check whether the guest is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &guest}, [&] {
        return guest.status() == NetClient::Status::LoggedIn && !guest.profile().username.empty();
    }));
    const std::size_t lines = boss.chat().size();
    for (const char* line : {"hello all", "/w boss psst", "/g hi", "/s hi"}) {
        guest.sendChat(line);
        h.step(30, {&boss, &guest});
    }
    CHECK_EQ(boss.chat().size(), lines);
    CHECK(sawText(guest, "Guest accounts cannot chat"));
    // Its commands still answer.
    CHECK(say(h, guest, "/biome"));
    CHECK(sawText(guest, "populated biome"));

    guest.requestSetUsername("Newcomer");
    // Check for the new username.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &guest}, [&] { return guest.profile().username == "Newcomer"; }));
    guest.sendChat("hello as myself");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &guest}, [&] { return sawText(boss, "hello as myself"); }));
}

// Check when AFK checks come, and that the time to answer runs from the card.
// Time O(setup + ticks * tickCost), space O(state).
TEST(afk_checks_come_only_at_the_half_hour_and_time_from_when_they_are_seen) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-afk", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "idler", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    afk_view::state() = {};
    NetClient boss, idler;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, idler, "idler", "password7"));
    World& world = h.server.world();
    // Put the player in the world where nothing can kill them.
    // Callback time O(T), space O(S).
    const auto join = [&] {
        idler.joinGame(1920, 1080, {}, "Idler");
        CHECK(h.stepUntil({&boss, &idler},
                          [&] { return idler.status() == NetClient::Status::Playing; }, 200));
        Query<PlayerTag> players{world};
        players.each([&](Entity e, PlayerTag&) { world.get<Health>(e).invulnerableUntilMillis = 1e18; });
    };
    // Let some seconds of play go by, a second a tick.
    // Callback time O(seconds * T), space O(S).
    const auto pass = [&](int seconds) {
        for (int i = 0; i < seconds; ++i) {
            h.clock += 1000.0 - net::kTickMillis;
            h.step(1, {&boss, &idler});
        }
    };
    // Drag the dot straight down the middle of the path.
    // Callback time O(path), space O(path).
    const auto answer = [&] {
        const afk_view::State& card = afk_view::state();
        std::vector<afk_check::Point> points;
        for (const int cell : card.path) points.push_back(afk_check::centre(cell));
        idler.sendChat(std::string(afk_check::kAnswerVerb) + " " + std::to_string(card.id) + " " +
                       afk_check::encodePoints(points));
    };
    join();

    // Standing still all the while: a check only ever opens at a mark, and
    // about half the marks open one.
    constexpr int kMarks = 16;
    int asked = 0, elsewhere = 0;
    bool wasOpen = false;
    for (int second = 1; second <= kMarks * 1800 + 30; ++second) {
        pass(1);
        const bool open = afk_view::active();
        if (open && !wasOpen) {
            const int past = second % 1800;
            if (past > 5 && past < 1795) ++elsewhere;
            ++asked;
        }
        if (open && second % 1800 == 20) answer();
        wasOpen = open;
    }
    CHECK_EQ(elsewhere, 0);
    CHECK(asked >= 3 && asked <= 13);
    CHECK(!afk_view::active());
    CHECK(idler.status() == NetClient::Status::Playing);

    // Seen late -- the tab was in the background for most of a minute -- the
    // player still has the whole time the card shows.
    CHECK(say(h, boss, "/mod afk idler"));
    pass(50);
    CHECK(afk_view::active());
    const std::string shown = afk_view::shownLine(0.0);
    CHECK(!shown.empty());
    CHECK(afk_view::shownLine(1.0).empty());
    idler.sendChat(shown);
    pass(58);
    CHECK(afk_view::active());
    CHECK(idler.status() == NetClient::Status::Playing);
    answer();
    pass(3);
    CHECK(!afk_view::active());
    CHECK(idler.status() == NetClient::Status::Playing);

    // Leaving does not get out of one.
    CHECK(say(h, boss, "/mod afk idler"));
    pass(2);
    CHECK(afk_view::active());
    idler.leaveGame();
    pass(5);
    CHECK(!afk_view::active());
    join();
    pass(2);
    CHECK(afk_view::active());
    // Never answered: out, once the time is up and not before.
    idler.sendChat(afk_view::shownLine(0.0));
    pass(61);
    CHECK(idler.status() == NetClient::Status::Playing);
    pass(8);
    CHECK(idler.status() != NetClient::Status::Playing);
    CHECK(!afk_view::active());
}

// Check that the AFK card never touches the chat, on any screen.
// Time O(screens * spots), space O(1).
TEST(the_afk_card_stays_on_the_screen_and_off_the_chat) {
    Rng rng(5);
    const double w = 278.0, height = 266.0;
    const double screens[][2] = {{1920, 1080}, {1366, 768}, {1280, 720}, {1080, 1920},
                                 {960, 600},   {2560, 1080}, {900, 500}};
    for (const auto& screen : screens) {
        const afk_view::Rect chat{96.0, screen[1] - 378.0, 558.0, 378.0};
        for (int i = 0; i < 400; ++i) {
            afk_view::State s;
            s.spotX = rng.range(0.0, 1.0);
            s.spotY = rng.range(0.0, 1.0);
            s.spotSide = rng.range(0.0, 1.0);
            const afk_view::Rect card = afk_view::placeCard(s, screen[0], screen[1], w, height, chat);
            CHECK(card.x >= 0 && card.y >= 0);
            CHECK(card.x + card.w <= screen[0] && card.y + card.h <= screen[1]);
            CHECK(card.x >= chat.x + chat.w || card.y + card.h <= chat.y);
            CHECK(s.scale > 0.7);
        }
    }
}

// Check that wiggling the dot about never spoils the answer.
// Time O(paths * steps), space O(path).
TEST(a_wiggled_afk_dot_still_passes) {
    Rng rng(9);
    for (int run = 0; run < 60; ++run) {
        const std::vector<int> path =
            afk_check::makePath([&](int n) { return static_cast<int>(rng.next() % static_cast<std::uint64_t>(n)); });
        afk_view::State& s = afk_view::state();
        s = {};
        s.open = true;
        s.id = 7;
        s.path = path;
        afk_view::resetDot(s);
        afk_view::step(s.dot, true, true, 1.0);
        std::string line;
        // Two cells on, one and a bit back, all the way there.
        for (std::size_t i = 1; i < path.size() && line.empty(); ++i) {
            for (int k = 0; k < 12 && line.empty(); ++k) {
                const bool back = k % 4 == 3 && i > 1;
                line = afk_view::step(afk_check::centre(path[back ? i - 1 : i]), true, false, 1.0);
            }
        }
        CHECK(!line.empty());
        CHECK(line.size() < 200);
        const std::size_t at = line.rfind(' ');
        CHECK(afk_check::judge(path, afk_check::decodePoints(line.substr(at + 1))));
    }
    afk_view::state() = {};
}

// Check that mute takes several names or a search confirmed.
// Time O(setup + ticks * tickCost), space O(state).
TEST(mute_takes_several_names_or_a_search_confirmed) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-mute-search", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "spam1", "password7");
        seedUser(path, "spam2", "password7");
        seedUser(path, "spam3", "password7");
        seedUser(path, "quiet", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    const Database& db = h.server.database();

    // Names, every one exact: a missing one stops the lot.
    CHECK(say(h, boss, "/admin mute spam1 spam"));
    CHECK(sawText(boss, "No account named \"spam\" exists. Nothing was changed."));
    CHECK(!db.findUser("spam1")->muted);
    CHECK(say(h, boss, "/admin mute spam1 SPAM2"));
    CHECK(sawText(boss, "Muted 2 of 2 accounts."));
    CHECK(db.findUser("spam1")->muted && db.findUser("spam2")->muted);

    // A search is shown first, and acts when confirmed.
    CHECK(say(h, boss, "/admin mute username:spam"));
    CHECK(sawText(boss, "\"username:spam\" finds 3 accounts: spam1, spam2, spam3."));
    CHECK(!db.findUser("spam3")->muted);
    CHECK(say(h, boss, "/admin mute username:spam --confirm"));
    CHECK(sawText(boss, "spam1 is already muted."));
    CHECK(sawText(boss, "Muted spam3 (offline)."));
    CHECK(sawText(boss, "Muted 1 of 3 accounts."));
    CHECK(db.findUser("spam3")->muted && !db.findUser("quiet")->muted);

    CHECK(say(h, boss, "/admin unmute is:muted --confirm"));
    CHECK(sawText(boss, "Unmuted 3 of 3 accounts."));
    CHECK(!db.findUser("spam1")->muted && !db.findUser("spam3")->muted);
}

// Check that unmute all lifts every mute online or not.
// Time O(setup + ticks * tickCost), space O(state).
TEST(unmute_all_lifts_every_mute_online_or_not) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-unmute-all", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "loud", "password7");
        seedUser(path, "away", "password7");
        seedUser(path, "quiet", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient loud;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, loud, "loud", "password7"));

    CHECK(say(h, boss, "/admin mute loud"));
    CHECK(say(h, boss, "/admin mute away"));
    CHECK(h.server.database().findUser("away")->muted);

    CHECK(say(h, boss, "/admin unmute_all"));
    CHECK(sawText(boss, "Unmuted 2 accounts."));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &loud}, [&] { return sawText(loud, "You have been unmuted"); }, 60));
    CHECK(!h.server.database().findUser("loud")->muted);
    CHECK(!h.server.database().findUser("away")->muted);
    CHECK(!h.server.database().findUser("quiet")->muted);

    CHECK(say(h, boss, "/admin unmute_all"));
    CHECK(sawText(boss, "Nobody is muted."));
}

// Check that tier one and the owner see who muted and unmuted a player.
// Time O(setup + ticks * tickCost), space O(state).
TEST(tier_one_and_the_owner_see_who_muted_and_unmuted_a_player) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-mute-history", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "chief", "password7", true, kOwnerAdminTier);
        seedUser(path, "deputy", "password7", true, 2);
        seedUser(path, "helper", "password7");
        seedUser(path, "loud", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient chief;
    NetClient deputy;
    NetClient helper;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, chief, "chief", "password7"));
    CHECK(loginAs(h, deputy, "deputy", "password7"));
    CHECK(loginAs(h, helper, "helper", "password7"));
    CHECK(say(h, boss, "/admin grant_mod helper"));

    // Nothing yet, and nothing to read for an account that does not exist.
    CHECK(say(h, boss, "/admin mute_history loud"));
    CHECK(sawText(boss, "loud has never been muted or unmuted."));
    CHECK(say(h, boss, "/admin mute_history"));
    CHECK(sawText(boss, "No mutes or unmutes have been recorded."));
    CHECK(say(h, boss, "/admin mute_history nobodyhere"));
    CHECK(sawText(boss, "No account named \"nobodyhere\" exists."));

    // A tier 2 admin mutes, a moderator unmutes, tier 1 mutes again and the
    // owner lifts every mute at once. The player is offline throughout.
    CHECK(say(h, deputy, "/admin mute loud"));
    CHECK(say(h, helper, "/mod unmute loud"));
    CHECK(say(h, boss, "/admin mute loud"));
    CHECK(say(h, chief, "/admin unmute_all"));
    CHECK(sawText(chief, "Unmuted 1 account."));

    const std::vector<Account::MuteEvent>& history =
        h.server.database().findUser("loud")->muteHistory;
    CHECK_EQ(history.size(), static_cast<std::size_t>(4));
    if (history.size() == 4) {
        CHECK(history[0].muted);
        CHECK_EQ(history[0].by, std::string("deputy"));
        CHECK_EQ(history[0].byId, h.server.database().findUser("deputy")->id);
        CHECK_EQ(history[0].standing, std::string("tier 2"));
        CHECK(!history[1].muted);
        CHECK_EQ(history[1].standing, std::string("chat moderator"));
        CHECK_EQ(history[2].standing, std::string("tier 1"));
        CHECK(!history[3].muted);
        CHECK(history[3].all);
        CHECK_EQ(history[3].standing, std::string("the server owner"));
        CHECK(history[0].atMillis > 0);
    }

    // Tier 1 reads it, with a time each.
    CHECK(say(h, boss, "/admin mute_history loud"));
    CHECK(sawText(boss, "Mute history of loud (not muted now), oldest first:"));
    CHECK(sawText(boss, "muted by deputy (tier 2)"));
    CHECK(sawText(boss, "unmuted by helper (chat moderator)"));
    CHECK(sawText(boss, "muted by boss (tier 1)"));
    CHECK(sawText(boss, "unmuted by chief (the server owner, unmute_all)"));
    CHECK(sawText(boss, " UTC ("));

    // The owner reads it too, and across every account without a name.
    CHECK(say(h, chief, "/admin mute_history"));
    CHECK(sawText(chief, "Recent mutes and unmutes"));
    CHECK(sawText(chief, "loud muted by deputy (tier 2)"));

    // Tier 2 does not, by either form, and a moderator has no console at all.
    CHECK(say(h, deputy, "/admin mute_history loud"));
    CHECK(sawText(deputy, "Tier 2 admins cannot see who muted or unmuted a player (tier 1 only)."));
    CHECK(!sawText(deputy, "Mute history of"));
    CHECK(say(h, deputy, "/admin mutelog"));
    CHECK(!sawText(deputy, "Recent mutes and unmutes"));
    CHECK(say(h, helper, "/admin mute_history loud"));
    CHECK(!sawText(helper, "Mute history of"));

    // Reading it writes nothing to the account.
    const std::size_t kept = h.server.database().findUser("loud")->muteHistory.size();
    CHECK(say(h, boss, "/admin mute_history loud"));
    CHECK_EQ(h.server.database().findUser("loud")->muteHistory.size(), kept);
}

// Check that a full admin cannot be muted.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_full_admin_cannot_be_muted) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-mute-admin", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "other", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(say(h, boss, "/admin mute other"));
    CHECK(sawText(boss, "is a full admin and cannot be muted"));
}

// Check that an admin makes a chat moderator who mutes and unmutes players.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_admin_makes_a_chat_moderator_who_mutes_and_unmutes_players) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-moderator", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "keeper", "password7");
        seedUser(path, "loud", "password7");
        seedUser(path, "peer", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss, keeper, loud;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, keeper, "keeper", "password7"));
    CHECK(loginAs(h, loud, "loud", "password7"));

    // Not a moderator yet: the console is not there, and a player cannot make
    // one.
    CHECK(say(h, keeper, "/mod mute loud"));
    CHECK(sawText(keeper, "Command does not exist."));
    CHECK(!h.server.database().findUser("loud")->muted);
    CHECK(!keeper.isChatModerator());
    CHECK(say(h, loud, "/admin grant_mod loud"));
    CHECK(!h.server.database().findUser("loud")->chatModerator);

    CHECK(say(h, boss, "/admin grant_mod keeper"));
    CHECK(sawText(boss, "Made keeper a chat moderator."));
    // Check whether the player can moderate chat.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &keeper}, [&] { return keeper.isChatModerator(); }));
    CHECK(sawText(keeper, "You are now a chat moderator"));
    CHECK(!keeper.isSkinAdmin());
    CHECK(h.server.database().findUser("keeper")->chatModerator);

    CHECK(say(h, keeper, "/mod mute loud"));
    CHECK(sawText(keeper, "Muted loud."));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&keeper, &loud}, [&] { return sawText(loud, "muted by a moderator"); }));
    const std::size_t bossLines = boss.chat().size();
    loud.sendChat("can you hear me");
    h.step(30, {&boss, &loud});
    CHECK_EQ(boss.chat().size(), bossLines);

    // Never an admin, never themselves, never another moderator -- whom an
    // admin still reaches, offline too.
    CHECK(say(h, keeper, "/mod mute boss"));
    CHECK(sawText(keeper, "boss is a full admin and cannot be muted."));
    CHECK(say(h, keeper, "/mod mute keeper"));
    CHECK(sawText(keeper, "You cannot mute yourself."));
    CHECK(say(h, boss, "/admin grant_mod peer"));
    CHECK(sawText(boss, "Made peer a chat moderator (offline)."));
    CHECK(say(h, keeper, "/mod mute peer"));
    CHECK(sawText(keeper, "peer is a chat moderator. Only an admin can mute a moderator."));
    CHECK(!h.server.database().findUser("peer")->muted);
    CHECK(say(h, boss, "/mod mute peer"));
    CHECK(sawText(boss, "Muted peer (offline)."));
    CHECK(h.server.database().findUser("peer")->muted);

    CHECK(say(h, keeper, "/mod muted"));
    CHECK(sawText(keeper, "Muted accounts (2):"));
    CHECK(sawText(keeper, "loud \xE2\x80\x94 by keeper"));

    CHECK(say(h, keeper, "/mod unmute loud"));
    CHECK(sawText(keeper, "Unmuted loud."));
    CHECK(!h.server.database().findUser("loud")->muted);

    CHECK(say(h, boss, "/admin list_mods"));
    CHECK(sawText(boss, "Chat moderators (2):"));
    CHECK(sawText(boss, "keeper \xE2\x80\x94 made by boss, online"));

    // Taken back, the console goes with it, from the next command on.
    CHECK(say(h, boss, "/admin revoke_mod keeper"));
    CHECK(sawText(boss, "Took chat moderator from keeper."));
    // Check chat moderation access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &keeper}, [&] { return !keeper.isChatModerator(); }));
    const std::uint64_t mark = keeper.chatSequence();
    CHECK(say(h, keeper, "/mod mute loud"));
    CHECK(sawTextSince(keeper, mark, "Command does not exist."));
    CHECK(!h.server.database().findUser("loud")->muted);
}

// Check that a mute given a time lifts itself when it is up.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_moderator_mutes_for_a_time_and_it_lifts_itself) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-timed-mute", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "loud", "password7");
        seedUser(path, "away", "password7");
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, loud;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, loud, "loud", "password7"));
    universalTestWallMillis = h.server.database().nowMillis();
    GameServerPeer::setDatabaseClock(h.server, universalTestWallClock);

    for (const char* bad : {"10", "m", "0s", "10x", "-5m", "999d"}) {
        CHECK(say(h, boss, std::string("/mod mute loud ") + bad));
        CHECK(!h.server.database().findUser("loud")->muted);
    }
    CHECK(sawText(boss, "is not a time."));

    CHECK(say(h, boss, "/mod mute loud 10m"));
    CHECK(sawText(boss, "Muted loud for 10m."));
    CHECK_EQ(h.server.database().findUser("loud")->mutedUntilMillis,
             universalTestWallMillis + 10 * 60 * 1000);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &loud}, [&] { return sawText(loud, "muted by an admin for 10m"); }));
    CHECK(say(h, loud, "hello there"));
    CHECK(sawText(loud, "cannot send chat messages for another 10m"));
    CHECK(say(h, boss, "/mod muted"));
    CHECK(sawText(boss, "10m left"));

    // Given again, the new time stands.
    CHECK(say(h, boss, "/mod mute loud 10s"));
    CHECK(sawText(boss, "Muted loud for 10s."));
    CHECK(say(h, boss, "/mod mute away 1h30m"));
    CHECK(sawText(boss, "Muted away for 1h 30m (offline)."));

    universalTestWallMillis += 11 * 1000;
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &loud}, [&] { return sawText(loud, "Your mute has ended."); }));
    CHECK(!h.server.database().findUser("loud")->muted);
    CHECK(h.server.database().findUser("away")->muted);
    loud.sendChat("i am back");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &loud}, [&] { return sawText(boss, "i am back"); }));
    GameServerPeer::setDatabaseClock(h.server, nullptr);
}

// Check that only a full admin bans, and that a ban shuts every way in.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_ban_signs_a_player_out_and_keeps_them_out_until_lifted) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-ban", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "chief", "password7", true);
        seedUser(path, "keeper", "password7");
        seedUser(path, "cheat", "password7");
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, keeper, cheat;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, keeper, "keeper", "password7"));
    CHECK(loginAs(h, cheat, "cheat", "password7"));
    CHECK(say(h, boss, "/admin grant_mod keeper"));

    // The command is refused by the account's own standing, moderators too.
    CHECK(say(h, keeper, "/admin ban cheat"));
    CHECK(say(h, cheat, "/admin ban keeper"));
    CHECK(sawText(keeper, "Command does not exist."));
    CHECK(!h.server.database().findUser("cheat")->banned);
    CHECK(!h.server.database().findUser("keeper")->banned);

    CHECK(say(h, boss, "/admin ban boss"));
    CHECK(sawText(boss, "You cannot ban yourself."));
    CHECK(say(h, boss, "/admin ban chief"));
    CHECK(!h.server.database().findUser("chief")->banned);

    CHECK(say(h, boss, "/admin ban cheat"));
    CHECK(sawText(boss, "Banned cheat."));
    // Check whether the session has ended.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &cheat}, [&] { return !cheat.haveSession(); }));
    CHECK_EQ(cheat.authMessage, std::string("This account is banned."));
    CHECK(say(h, boss, "/admin list_bans"));
    CHECK(sawText(boss, "cheat \xE2\x80\x94 by boss"));

    NetClient again;
    CHECK(!loginAs(h, again, "cheat", "password7"));
    CHECK_EQ(again.authMessage, std::string("This account is banned."));

    CHECK(say(h, boss, "/admin unban cheat"));
    CHECK(sawText(boss, "Unbanned cheat."));
    NetClient back;
    CHECK(loginAs(h, back, "cheat", "password7"));
}

// Check that chat deletion checks current standing and removes exactly one line and its bubble.
// Time O(setup + ticks * tickCost), space O(state).
TEST(chat_deletion_checks_current_standing_and_removes_exactly_one_line_and_its_bubble) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("chat-delete", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "keeper", "password7");
        seedUser(path, "talker", "password7");
        seedUser(path, "later", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, keeper, talker, later;
    CHECK(loginAs(h, talker, "talker", "password7"));
    talker.joinGame(1280, 720, {}, "Talker");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&talker}, [&] { return talker.status() == NetClient::Status::Playing; }));
    CHECK(say(h, talker, "same words"));
    const auto* first = lineReading(talker, "same words");
    CHECK(first && first->messageId != 0);
    if (!first) return;
    const std::uint64_t id = first->messageId;
    CHECK_EQ(talker.chatBubbles().all().size(), std::size_t{1});

    // A backfilled copy is a valid target after a live promotion.
    CHECK(loginAs(h, keeper, "keeper", "password7"));
    CHECK(loginAs(h, boss, "boss", "password7"));
    const std::vector<NetClient*> all{&boss, &keeper, &talker};
    // Check whether the chat command has the requested entry.
    // Callback time O(items), space O(1).
    const auto has = [](const NetClient& client, std::uint64_t target) {
        return std::any_of(client.chat().begin(), client.chat().end(),
                           // Read the latest chat result.
                           // Callback time O(1), space O(1).
                           [target](const ChatLine& line) { return line.messageId == target; });
    };
    // Check that both recipients have the message.
    // Callback time O(items), space O(1).
    CHECK(h.stepUntil(all, [&] { return has(keeper, id) && has(boss, id); }));
    boss.sendChat("same words");
    // Check the expected author.
    // Callback time O(items * bytes), space O(1).
    CHECK(h.stepUntil(all, [&] {
        const auto* line = lineReading(talker, "same words");
        return line && line->author == "boss";
    }));
    const auto* second = lineReading(talker, "same words");
    if (!second) return;
    const auto otherId = second->messageId;
    CHECK(otherId != 0 && otherId != id);

    keeper.deleteChat(id);
    h.step(8, all);
    CHECK(has(talker, id));
    CHECK(say(h, boss, "/admin grant_mod keeper"));
    // Check whether the player can moderate chat.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return keeper.isChatModerator(); }));
    const auto mark = talker.chatSequence();
    keeper.deleteChat(id);
    // Check that the message disappeared for every recipient.
    // Callback time O(items), space O(1).
    CHECK(h.stepUntil(all, [&] { return !has(talker, id) && !has(keeper, id) && !has(boss, id); }));
    CHECK(talker.chatBubbles().all().empty());
    CHECK_EQ(talker.chatSequence(), mark);
    CHECK(has(talker, otherId) && has(keeper, otherId) && has(boss, otherId));
    CHECK(loginAs(h, later, "later", "password7"));
    // Check whether the late arrival can see the message.
    // Callback time O(items), space O(1).
    CHECK(h.stepUntil({&later}, [&] { return has(later, otherId); }));
    CHECK(!has(later, id));

    // A stale click, then an attempted deletion after revocation.
    keeper.deleteChat(id);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(all, [&] { return sawText(keeper, "no longer available"); }));
    CHECK(say(h, boss, "/admin revoke_mod keeper"));
    // Check chat moderation access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return !keeper.isChatModerator(); }));
    keeper.deleteChat(otherId);
    h.step(8, all);
    CHECK(has(talker, otherId));
    later.disconnect();
    boss.deleteChat(otherId);
    // Check that the message disappeared for every recipient.
    // Callback time O(items), space O(1).
    CHECK(h.stepUntil(all, [&] { return !has(talker, otherId) && !has(boss, otherId); }));
    // The same client reconnecting after missing the removal gets an empty backlog.
    CHECK(loginAs(h, later, "later", "password7"));
    h.step(5, {&later});
    CHECK(!has(later, otherId));
}

// Check that chat deletion of a whisper is limited to its recipients.
// Time O(setup + ticks * tickCost), space O(state).
TEST(chat_deletion_of_a_whisper_is_limited_to_its_recipients) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("whisper-delete", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "keeper", "password7");
        seedUser(path, "talker", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, keeper, talker;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, keeper, "keeper", "password7"));
    CHECK(loginAs(h, talker, "talker", "password7"));
    const std::vector<NetClient*> all{&boss, &keeper, &talker};
    CHECK(say(h, boss, "/admin grant_mod keeper"));
    talker.sendChat("/w keeper private line");
    // Check the expected chat line.
    // Callback time O(items * bytes), space O(1).
    CHECK(h.stepUntil(all, [&] {
        return lineReading(talker, "private line") && lineReading(keeper, "private line");
    }));
    const auto* sent = lineReading(talker, "private line");
    const auto* received = lineReading(keeper, "private line");
    if (!sent || !received) return;
    const auto id = sent->messageId;
    CHECK(id != 0 && id == received->messageId);
    CHECK(!sawText(boss, "private line"));
    boss.deleteChat(id);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(all, [&] { return sawText(boss, "no longer available"); }));
    CHECK(sawText(talker, "private line") && sawText(keeper, "private line"));
    keeper.deleteChat(id);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(all, [&] {
        return !sawText(talker, "private line") && !sawText(keeper, "private line");
    }));
}

// Check that a moderator edits the chat filters terms and chat obeys at once.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_moderator_edits_the_chat_filters_terms_and_chat_obeys_at_once) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-chat-terms", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "keeper", "password7");
        seedUser(path, "talker", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss, keeper, talker;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, keeper, "keeper", "password7"));
    CHECK(loginAs(h, talker, "talker", "password7"));
    CHECK(say(h, boss, "/admin grant_mod keeper"));
    // Check whether the player can moderate chat.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &keeper}, [&] { return keeper.isChatModerator(); }));

    // A player does not reach the list.
    CHECK(say(h, talker, "/mod terms block hello"));
    CHECK(sawText(talker, "Command does not exist."));
    CHECK(h.server.database().chatTermEdits().empty());

    talker.sendChat("you noob");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &talker}, [&] { return sawText(boss, "you noob"); }));

    CHECK(say(h, keeper, "/mod terms block noob"));
    CHECK(sawText(keeper, "Blocked \"noob\" as a whole word."));
    h.step(60, {&boss, &talker});   // past the per-line cooldown
    talker.sendChat("noob again");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &talker}, [&] { return sawText(talker, "not allowed in chat"); }));
    h.step(10, {&boss, &talker});
    CHECK(!sawText(boss, "noob again"));

    CHECK(say(h, keeper, "/mod terms check what a n00b"));
    CHECK(sawText(keeper, "Blocked in chat: it reads as \"noob\"."));
    CHECK(say(h, keeper, "/mod terms block sh1t"));
    CHECK(sawText(keeper, "A term is 2 to 32 letters a-z"));
    CHECK(say(h, keeper, "/mod terms"));
    CHECK(sawText(keeper, "Blocked here: noob (word)"));
    CHECK(say(h, keeper, "/mod terms list"));
    CHECK(sawText(keeper, "Blocked as a whole word or its plural ("));

    // A built-in term switched off and on, by an admin this time: /mod is
    // theirs too.
    CHECK(say(h, boss, "/mod terms unblock ass"));
    CHECK(sawText(boss, "Stopped blocking \"ass\"."));
    h.step(60, {&boss, &talker});   // past the per-line cooldown
    talker.sendChat("kick ass");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &talker}, [&] { return sawText(boss, "kick ass"); }));
    CHECK(say(h, boss, "/mod terms block ass"));
    CHECK(sawText(boss, "Blocking \"ass\" again, as a whole word."));

    CHECK(say(h, boss, "/mod terms unblock noob"));
    h.step(60, {&boss, &talker});   // past the per-line cooldown
    talker.sendChat("noob once more");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &talker}, [&] { return sawText(boss, "noob once more"); }));

    // Kept as edits over the built-in lists, in the database.
    CHECK(say(h, keeper, "/mod terms allow grassy"));
    const ChatTermEdits stored = h.server.database().chatTermEdits();
    CHECK(stored.blocked.empty());
    CHECK(stored.unblocked.empty());
    CHECK(stored.allowed == std::vector<std::string>{"grassy"});
}

// Check that a temporary grant opens the console and closes on respawn.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_temporary_grant_opens_the_console_and_closes_on_respawn) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-grant", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "helper", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient helper;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, helper, "helper", "password7"));
    helper.joinGame(1920, 1080, {}, "Helper");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &helper}, [&] { return helper.status() == NetClient::Status::Playing; }, 200));

    CHECK(!helper.isSkinAdmin());
    CHECK(say(h, boss, "/admin grant_admin helper"));
    CHECK(sawText(boss, "Granted temporary admin"));
    // The grantee's client is told, so its command autocomplete stops hiding
    // the admin rows.
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &helper}, [&] { return helper.isSkinAdmin(); }, 120));

    CHECK(say(h, helper, "/admin list-players"));
    CHECK(sawText(helper, "[ADMIN] helper executed"));

    // The loan does not extend itself: a grantee may not hand out a successor.
    CHECK(say(h, helper, "/admin grant_admin boss"));
    CHECK(sawText(helper, "Only a full admin can grant or revoke admin access."));

    // And it ends with the life it was lent for.
    helper.requestRespawn();
    // Check whether skin admin access was removed.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &helper}, [&] { return !helper.isSkinAdmin(); }, 200));
    const std::size_t before = helper.chat().size();
    helper.sendChat("/admin list-players");
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &helper}, [&] { return helper.chat().size() > before; }, 120));
    CHECK(sawText(helper, "Command does not exist."));
}

// Check that each admin tier loses one more power.
// Time O(setup + ticks * tickCost), space O(state).
TEST(each_admin_tier_loses_one_more_power) {
    // Tier 1 updates, gives and spawns; tier 2 cannot update; tier 3 cannot
    // give either, except to themselves; tier 4 cannot spawn either.
    // Everything else in the console stays open to all four.
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-tiers", [](const std::string& path) {
        seedUser(path, "one", "password7", true, 1);
        seedUser(path, "two", "password7", true, 2);
        seedUser(path, "three", "password7", true, 3);
        seedUser(path, "four", "password7", true, 4);
        seedUser(path, "target", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient one, two, three, four;
    CHECK(loginAs(h, one, "one", "password7"));
    CHECK(loginAs(h, two, "two", "password7"));
    CHECK(loginAs(h, three, "three", "password7"));
    CHECK(loginAs(h, four, "four", "password7"));
    NetClient* admins[] = {&one, &two, &three, &four};
    const char* names[] = {"one", "two", "three", "four"};

    const std::string targetId = h.server.database().findUser("target")->id;
    // Check the player's rose count.
    // Callback time O(bytes + log fields), space O(bytes).
    const auto roses = [&] {
        const PlayerRecord* record = h.server.database().findProgress(targetId);
        return record != nullptr ? record->itemCount(Rarity::Legendary, "petal_rose") : 0;
    };

    for (int tier = 1; tier <= 4; ++tier) {
        NetClient& admin = *admins[tier - 1];
        const std::string n = std::to_string(tier);

        // `update` is refused before it does anything -- a native build has
        // nothing to install, which is tier 1's answer here.
        std::uint64_t mark = admin.chatSequence();
        CHECK(say(h, admin, "/admin update now"));
        if (tier == 1) {
            CHECK(sawTextSince(admin, mark, "cannot update itself"));
        } else {
            CHECK(sawTextSince(admin, mark,
                               "Tier " + n + " admins cannot update the server (tier 1 only)."));
        }
        mark = admin.chatSequence();
        CHECK(say(h, admin, "/admin update status"));
        CHECK_EQ(sawTextSince(admin, mark, "cannot update the server"), tier > 1);

        const int rosesBefore = roses();
        mark = admin.chatSequence();
        CHECK(say(h, admin, "/admin give target rose legendary"));
        if (tier <= 2) {
            CHECK(sawTextSince(admin, mark, "Gave legendary rose petal to target"));
            CHECK_EQ(roses(), rosesBefore + 1);
        } else {
            CHECK(sawTextSince(admin, mark, "Tier " + n + " admins can give petals only to "
                                            "themselves (tiers 1-2 give to anyone)."));
            CHECK_EQ(roses(), rosesBefore);
        }
        // Every bulk give to someone else too, and an unknown name is refused
        // the same way, not answered with "not found".
        for (const char* line : {"/admin give all common 1 target", "/admin give nobody rose legendary"}) {
            mark = admin.chatSequence();
            CHECK(say(h, admin, line));
            CHECK_EQ(sawTextSince(admin, mark, "can give petals only to themselves"), tier > 2);
        }
        CHECK_EQ(roses(), rosesBefore + (tier <= 2 ? 1 : 0));
        // Every tier gives to its own account, by name or by leaving it out.
        const std::string ownId = h.server.database().findUser(names[tier - 1])->id;
        // Get the number of owns.
        // Callback time O(bytes + log fields), space O(bytes).
        const auto ownCount = [&](Rarity rarity) {
            const PlayerRecord* record = h.server.database().findProgress(ownId);
            return record != nullptr ? record->itemCount(rarity, "petal_rose") : 0;
        };
        const int legendaryBefore = ownCount(Rarity::Legendary);
        const int epicBefore = ownCount(Rarity::Epic);
        mark = admin.chatSequence();
        CHECK(say(h, admin, "/admin give " + std::string(names[tier - 1]) + " rose legendary 2"));
        CHECK(sawTextSince(admin, mark, "Gave 2x legendary rose petal to " +
                                            std::string(names[tier - 1])));
        CHECK_EQ(ownCount(Rarity::Legendary), legendaryBefore + 2);
        mark = admin.chatSequence();
        CHECK(say(h, admin, "/admin give all epic 3"));
        CHECK(sawTextSince(admin, mark, "Gave 3x every epic petal to yourself."));
        CHECK_EQ(ownCount(Rarity::Epic), epicBefore + 3);
        mark = admin.chatSequence();
        CHECK(say(h, admin, "/admin give"));
        CHECK(sawTextSince(admin, mark, "Usage: give"));
        // The command allowance (12, refilled at two a second) runs dry before
        // the end otherwise.
        h.step(150, {&one, &two, &three, &four});

        mark = admin.chatSequence();
        CHECK(say(h, admin, "/admin spawn bee rare"));
        if (tier <= 3) {
            CHECK(sawTextSince(admin, mark, "Spawned rare bee"));
        } else {
            CHECK(sawTextSince(admin, mark,
                               "Tier 4 admins cannot spawn mobs (tiers 1-3 only)."));
            CHECK(!sawTextSince(admin, mark, "Spawned"));
        }
        mark = admin.chatSequence();
        CHECK(say(h, admin, "/admin spawn_npc bee"));
        CHECK_EQ(sawTextSince(admin, mark, "cannot spawn mobs"), tier == 4);

        // A star code is petals at the shop and the sacrifice is an Apex
        // petal on the ground: both are giving, and refused with it.
        const std::size_t codesBefore = h.server.database().storedTable("codes").keys().size();
        mark = admin.chatSequence();
        CHECK(say(h, admin, "/admin generate_code 1000000000 0"));
        CHECK_EQ(sawTextSince(admin, mark, "[CODE GENERATED]"), tier <= 2);
        CHECK_EQ(sawTextSince(admin, mark,
                              "Tier " + n + " admins cannot give petals (tiers 1-2 only)."),
                 tier > 2);
        CHECK_EQ(h.server.database().storedTable("codes").keys().size(),
                 codesBefore + (tier <= 2 ? 1 : 0));
        for (const char* verb : {"/admin list_codes", "/admin delete_code NOPE", "/admin sacrifice"}) {
            mark = admin.chatSequence();
            CHECK(say(h, admin, verb));
            CHECK_EQ(sawTextSince(admin, mark, "cannot give petals"), tier > 2);
        }

        // The rest of the console is every tier's.
        mark = admin.chatSequence();
        CHECK(say(h, admin, "/admin list-players"));
        CHECK(sawTextSince(admin, mark,
                           "[ADMIN] " + std::string(names[tier - 1]) + " executed: list-players"));
        CHECK(!sawTextSince(admin, mark, "admins cannot"));

        mark = admin.chatSequence();
        CHECK(say(h, admin, "/help"));
        CHECK(sawTextSince(admin, mark, "You are a tier " + n + " admin."));
    }
    CHECK_EQ(roses(), 2);
}

// Check that a grant is lent at the lenders tier or below.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_grant_is_lent_at_the_lenders_tier_or_below) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-grant-tier", [](const std::string& path) {
        seedUser(path, "boss", "password7", true, 2);
        seedUser(path, "helper", "password7");
        seedUser(path, "aide", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss, helper, aide;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, helper, "helper", "password7"));
    CHECK(loginAs(h, aide, "aide", "password7"));
    helper.joinGame(1920, 1080, {}, "Helper");
    aide.joinGame(1920, 1080, {}, "Aide");
    std::vector<NetClient*> all{&boss, &helper, &aide};
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] {
        return helper.status() == NetClient::Status::Playing &&
               aide.status() == NetClient::Status::Playing;
    }, 200));

    // Never above the lender's own tier, and only a tier that exists.
    CHECK(say(h, boss, "/admin grant_admin helper 1"));
    CHECK(sawText(boss, "You are a tier 2 admin, so you can grant tier 2 to 4 only."));
    CHECK(say(h, boss, "/admin grant_admin helper 5"));
    CHECK(sawText(boss, "Invalid tier \"5\""));
    CHECK(say(h, boss, "/admin grant_admin helper two"));
    CHECK(sawText(boss, "Invalid tier \"two\""));
    h.step(10, all);
    CHECK(!helper.isSkinAdmin());

    // Unnamed, it is the lender's own.
    CHECK(say(h, boss, "/admin grant_admin helper"));
    CHECK(sawText(boss, "Granted temporary admin to helper ("));
    CHECK(sawText(boss, ") at tier 2 until they respawn."));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return helper.isSkinAdmin(); }, 120));
    CHECK(sawText(helper, "You have been granted tier 2 admin commands"));
    CHECK(say(h, helper, "/admin update now"));
    CHECK(sawText(helper, "Tier 2 admins cannot update the server"));
    CHECK(say(h, helper, "/admin give helper rose legendary"));
    CHECK(sawText(helper, "Gave legendary rose petal to helper"));

    // Named, a lower one.
    CHECK(say(h, boss, "/admin grant_admin aide 4"));
    CHECK(sawText(boss, ") at tier 4 until they respawn."));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return aide.isSkinAdmin(); }, 120));
    // Not even to itself, as a database tier 4 admin may: otherwise a tier 3
    // or 4 admin could pass petals to anyone by lending the console.
    CHECK(say(h, aide, "/admin give aide rose legendary"));
    CHECK(sawText(aide, "A temporary tier 4 admin cannot give petals (tiers 1-2 only)."));
    CHECK(!sawText(aide, "Gave"));
    // Nor stars, which the shop turns into petals on any account the code
    // is passed to.
    std::uint64_t mark = aide.chatSequence();
    CHECK(say(h, aide, "/admin generate_code 1000000000 0"));
    CHECK(sawTextSince(aide, mark, "Tier 4 admins cannot give petals"));
    CHECK(!sawTextSince(aide, mark, "[CODE GENERATED]"));
    CHECK(say(h, aide, "/admin spawn bee rare"));
    CHECK(sawText(aide, "Tier 4 admins cannot spawn mobs"));
    CHECK(!sawText(aide, "Spawned"));

    CHECK(say(h, boss, "/admin list_admins"));
    CHECK(sawText(boss, "tier 2, granted by boss"));
    CHECK(sawText(boss, "tier 4, granted by boss"));
}

// Check that a higher tier bans and unbans a lower one.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_higher_tier_bans_and_unbans_a_lower_one) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-ban-admin", [](const std::string& path) {
        seedUser(path, "one", "password7", true, 1);
        seedUser(path, "two", "password7", true, 2);
        seedUser(path, "peer", "password7", true, 2);
        seedUser(path, "three", "password7", true, 3);
        seedUser(path, "four", "password7", true, 4);
        seedUser(path, "away", "password7", true, 4);
        seedUser(path, "victim", "password7");
        seedUser(path, "helper", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient one, two, three, four, victim, helper;
    CHECK(loginAs(h, one, "one", "password7"));
    CHECK(loginAs(h, two, "two", "password7"));
    CHECK(loginAs(h, three, "three", "password7"));
    CHECK(loginAs(h, four, "four", "password7"));
    CHECK(loginAs(h, victim, "victim", "password7"));
    CHECK(loginAs(h, helper, "helper", "password7"));
    three.joinGame(1920, 1080, {}, "Three");
    victim.joinGame(1920, 1080, {}, "Victim");
    helper.joinGame(1920, 1080, {}, "Helper");
    std::vector<NetClient*> all{&one, &two, &three, &four, &victim, &helper};
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] {
        return three.status() == NetClient::Status::Playing &&
               victim.status() == NetClient::Status::Playing &&
               helper.status() == NetClient::Status::Playing;
    }, 200));
    // Check whether the account is banned.
    // Callback time O(bytes), space O(bytes).
    const auto banned = [&](const char* name) {
        return h.server.database().findUser(name)->adminBanned;
    };

    // Only downward: not up, not across, not yourself, and tier 4 reaches
    // nobody.
    CHECK(say(h, four, "/admin ban_admin three"));
    CHECK(sawText(four, "You can only ban admins of a lower tier than your own (tier 4). three is "
                        "tier 3."));
    CHECK(say(h, three, "/admin ban_admin three"));
    CHECK(sawText(three, "three is tier 3."));
    CHECK(say(h, two, "/admin ban_admin peer"));
    CHECK(sawText(two, "peer is tier 2."));
    CHECK(say(h, two, "/admin ban_admin one"));
    CHECK(sawText(two, "one is tier 1."));
    CHECK(!banned("three") && !banned("peer") && !banned("one"));

    // Steering a flower when the ban lands: it goes back.
    CHECK(say(h, three, "/admin control victim"));
    // Check whether the player controls the expected flower.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return three.controllingFlower(); }, 60));

    CHECK(say(h, two, "/admin ban_admin three"));
    CHECK(sawText(two, "Banned three (tier 3) from admin permissions."));
    CHECK(banned("three"));
    // Check whether skin admin access was removed.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return !three.isSkinAdmin(); }, 120));
    CHECK(sawText(three, "You have been banned from using admin permissions"));
    CHECK(sawText(three, "Control ended: your admin permissions were banned."));
    // Check whether the player controls the expected flower.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return !three.controllingFlower(); }, 60));
    const std::uint64_t beforeRefusal = three.chatSequence();
    CHECK(say(h, three, "/admin list-players"));
    CHECK(sawTextSince(three, beforeRefusal, "You are banned from using admin permissions."));
    CHECK(!sawTextSince(three, beforeRefusal, "[ADMIN] three executed"));
    CHECK(say(h, two, "/admin ban_admin three"));
    CHECK(sawText(two, "three is already banned from admin permissions."));

    // A banned admin holds none of an admin's standing: a grant would be the
    // way round the ban, and the mute immunity goes with the rest.
    CHECK(say(h, one, "/admin grant_admin three"));
    CHECK(sawText(one, "three is banned from admin permissions."));
    CHECK(!three.isSkinAdmin());
    CHECK(say(h, one, "/admin mute three"));
    CHECK(sawText(one, "Muted three."));
    CHECK(say(h, one, "/admin unmute three"));

    // The ban is on the account: offline too, and it outlives the session.
    CHECK(say(h, two, "/admin ban_admin away"));
    CHECK(sawText(two, "Banned away (tier 4) from admin permissions (offline)."));
    NetClient awayClient;
    CHECK(loginAs(h, awayClient, "away", "password7"));
    h.step(10, {&awayClient});
    CHECK(!awayClient.isSkinAdmin());

    // A temporary grantee is not banned, and does not ban.
    CHECK(say(h, one, "/admin grant_admin helper"));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return helper.isSkinAdmin(); }, 120));
    CHECK(say(h, two, "/admin ban_admin helper"));
    CHECK(sawText(two, "helper is not a full admin."));
    CHECK(say(h, helper, "/admin unban_admin four"));
    CHECK(sawText(helper, "Only a full admin can ban or unban admins."));

    CHECK(say(h, one, "/admin list_admins"));
    CHECK(sawText(one, "Banned admins (2):"));
    CHECK(sawText(one, "three \xE2\x80\x94 tier 3, banned by two"));

    // Lifted the same way: only from above.
    CHECK(say(h, four, "/admin unban_admin three"));
    CHECK(sawText(four, "You can only unban admins of a lower tier than your own (tier 4)."));
    CHECK(say(h, one, "/admin unban_admin three"));
    CHECK(sawText(one, "Unbanned three (tier 3): admin permissions restored."));
    CHECK(!banned("three"));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return three.isSkinAdmin(); }, 120));
    CHECK(sawText(three, "Your admin permissions have been restored."));
    CHECK(say(h, three, "/admin list-players"));
    CHECK(sawText(three, "[ADMIN] three executed: list-players"));
    CHECK(say(h, one, "/admin unban_admin three"));
    CHECK(sawText(one, "three is not banned from admin permissions."));
}

// Check that a higher tier promotes a lower one up to its own tier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_higher_tier_promotes_a_lower_one_up_to_its_own_tier) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-promote-admin", [](const std::string& path) {
        seedUser(path, "one", "password7", true, 1);
        seedUser(path, "two", "password7", true, 2);
        seedUser(path, "peer", "password7", true, 2);
        seedUser(path, "three", "password7", true, 3);
        seedUser(path, "four", "password7", true, 4);
        seedUser(path, "away", "password7", true, 4);
        seedUser(path, "plain", "password7");
        seedUser(path, "helper", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient one, two, three, four, helper;
    CHECK(loginAs(h, one, "one", "password7"));
    CHECK(loginAs(h, two, "two", "password7"));
    CHECK(loginAs(h, three, "three", "password7"));
    CHECK(loginAs(h, four, "four", "password7"));
    CHECK(loginAs(h, helper, "helper", "password7"));
    helper.joinGame(1920, 1080, {}, "Helper");
    std::vector<NetClient*> all{&one, &two, &three, &four, &helper};
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return helper.status() == NetClient::Status::Playing; }, 200));
    // Look up the tier.
    // Callback time O(bytes), space O(bytes).
    const auto tierOf = [&](const char* name) {
        return h.server.database().findUser(name)->adminTier;
    };

    // Before: tier 4 cannot spawn.
    CHECK(say(h, four, "/admin spawn bee rare"));
    CHECK(sawText(four, "Tier 4 admins cannot spawn mobs"));

    // One tier up by default, and the new powers are live at once.
    CHECK(say(h, two, "/admin promote_admin four"));
    CHECK(sawText(two, "Promoted four from tier 4 to tier 3."));
    CHECK_EQ(tierOf("four"), 3);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(all, [&] { return sawText(four, "You have been promoted to tier 3 admin."); },
                      60));
    std::uint64_t mark = four.chatSequence();
    CHECK(say(h, four, "/admin spawn bee rare"));
    CHECK(sawTextSince(four, mark, "Spawned rare bee"));

    // Up to the promoter's own tier, and no further.
    CHECK(say(h, two, "/admin promote_admin four 1"));
    CHECK(sawText(two, "You can promote up to your own tier (tier 2) only."));
    CHECK_EQ(tierOf("four"), 3);
    CHECK(say(h, two, "/admin promote_admin four 2"));
    CHECK(sawText(two, "Promoted four from tier 3 to tier 2."));
    mark = four.chatSequence();
    CHECK(say(h, four, "/help"));
    CHECK(sawTextSince(four, mark, "You are a tier 2 admin."));

    // Never a peer, a higher tier, or yourself; and a tier must be a tier and
    // a raise.
    CHECK(say(h, two, "/admin promote_admin four"));
    CHECK(sawText(two, "four is tier 2."));
    CHECK(say(h, two, "/admin promote_admin peer"));
    CHECK(sawText(two, "peer is tier 2."));
    CHECK(say(h, three, "/admin promote_admin two"));
    CHECK(sawText(three, "two is tier 2."));
    CHECK(say(h, three, "/admin promote_admin three"));
    CHECK(sawText(three, "three is tier 3."));
    CHECK(say(h, one, "/admin promote_admin three x"));
    CHECK(sawText(one, "Invalid tier \"x\""));
    CHECK(say(h, one, "/admin promote_admin three 4"));
    CHECK(sawText(one, "three is already tier 3; promote_admin only raises a tier."));
    CHECK_EQ(tierOf("two"), 2);
    CHECK_EQ(tierOf("peer"), 2);
    CHECK_EQ(tierOf("three"), 3);

    // It raises admins; it does not make them, and temporary admins do not
    // promote.
    CHECK(say(h, one, "/admin promote_admin plain"));
    CHECK(sawText(one, "plain is not a full admin."));
    CHECK(!h.server.database().findUser("plain")->admin);
    CHECK(say(h, one, "/admin grant_admin helper"));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return helper.isSkinAdmin(); }, 120));
    CHECK(say(h, helper, "/admin promote_admin three"));
    CHECK(sawText(helper, "Only a full admin can promote admins."));

    // A banned admin is unbanned first.
    CHECK(say(h, one, "/admin ban_admin three"));
    CHECK(say(h, one, "/admin promote_admin three"));
    CHECK(sawText(one, "three is banned from admin permissions. unban_admin lifts it first."));
    CHECK_EQ(tierOf("three"), 3);

    // Offline by account name, and saved; tier 1 reaches tier 1.
    CHECK(say(h, one, "/admin promote_admin away 1"));
    CHECK(sawText(one, "Promoted away from tier 4 to tier 1 (offline)."));
    h.server.persistAll();
    Database probe;
    std::string error;
    CHECK(probe.load(h.dbPath, error));
    const Account* stored = probe.findUser("away");
    CHECK(stored != nullptr);
    if (stored != nullptr) CHECK_EQ(stored->adminTier, 1);
}

// Check that a higher tier demotes a lower one.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_higher_tier_demotes_a_lower_one) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-demote-admin", [](const std::string& path) {
        seedUser(path, "one", "password7", true, 1);
        seedUser(path, "two", "password7", true, 2);
        seedUser(path, "peer", "password7", true, 2);
        seedUser(path, "three", "password7", true, 3);
        seedUser(path, "four", "password7", true, 4);
        seedUser(path, "away", "password7", true, 3);
        seedUser(path, "plain", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient one, two, four;
    CHECK(loginAs(h, one, "one", "password7"));
    CHECK(loginAs(h, two, "two", "password7"));
    CHECK(loginAs(h, four, "four", "password7"));
    std::vector<NetClient*> all{&one, &two, &four};
    // Look up the tier.
    // Callback time O(bytes), space O(bytes).
    const auto tierOf = [&](const char* name) {
        return h.server.database().findUser(name)->adminTier;
    };
    // Get the editor answers.
    // Callback time O(n^2), space O(items + bytes + S) (including adminDbList() and step()).
    const auto editorAnswers = [&] {
        two.adminDbList("", 0);
        h.step(30, all);
        return !two.adminDb().accounts.empty();
    };

    // Tier 2 holds the editor's key when the demotion lands.
    CHECK(say(h, two, "/admin db " + h.server.adminDbKey()));
    // Check whether the database view has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return two.adminDb().openRequested; }, 60));

    // One tier down by default, and the lost powers are gone at once.
    CHECK(say(h, one, "/admin demote_admin two"));
    CHECK(sawText(one, "Demoted two from tier 2 to tier 3."));
    CHECK_EQ(tierOf("two"), 3);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(all, [&] { return sawText(two, "You have been demoted to tier 3 admin."); },
                      60));
    CHECK(say(h, two, "/admin give one rose legendary"));
    CHECK(sawText(two, "Tier 3 admins can give petals only to themselves"));
    CHECK(!editorAnswers());

    // Promoted back, the editor asks for its key again.
    CHECK(say(h, one, "/admin promote_admin two"));
    CHECK(sawText(one, "Promoted two from tier 3 to tier 2."));
    h.step(10, all);
    CHECK(!editorAnswers());
    CHECK(say(h, two, "/admin db " + h.server.adminDbKey()));
    CHECK(editorAnswers());

    // Named, and only downward: to the bottom and not past it.
    CHECK(say(h, one, "/admin demote_admin three 4"));
    CHECK(sawText(one, "Demoted three from tier 3 to tier 4 (offline)."));
    CHECK(say(h, one, "/admin demote_admin four"));
    CHECK(sawText(one, "four is already tier 4, the bottom tier."));
    CHECK(say(h, one, "/admin demote_admin peer 1"));
    CHECK(sawText(one, "peer is already tier 2; demote_admin only lowers a tier."));
    CHECK(say(h, one, "/admin demote_admin peer 9"));
    CHECK(sawText(one, "Invalid tier \"9\""));
    CHECK_EQ(tierOf("peer"), 2);

    // Never a peer, a higher tier, or yourself; tier 4 demotes nobody.
    CHECK(say(h, two, "/admin demote_admin peer"));
    CHECK(sawText(two, "You can only demote admins of a lower tier than your own (tier 2). peer "
                       "is tier 2."));
    CHECK(say(h, two, "/admin demote_admin one"));
    CHECK(sawText(two, "one is tier 1."));
    CHECK(say(h, two, "/admin demote_admin two"));
    CHECK(sawText(two, "two is tier 2."));
    CHECK(say(h, four, "/admin demote_admin three"));
    CHECK(sawText(four, "three is tier 4."));
    CHECK_EQ(tierOf("one"), 1);
    CHECK_EQ(tierOf("peer"), 2);

    // It does not unmake an admin, and a ban does not hold it up: lowered,
    // the banned admin stays in the banner's reach.
    CHECK(say(h, one, "/admin demote_admin plain"));
    CHECK(sawText(one, "plain is not a full admin."));
    CHECK(say(h, one, "/admin ban_admin away"));
    CHECK(say(h, one, "/admin demote_admin away"));
    CHECK(sawText(one, "Demoted away from tier 3 to tier 4 (offline)."));
    CHECK(h.server.database().findUser("away")->adminBanned);
    CHECK(h.server.database().findUser("away")->admin);
}

// Check that a tier one admin renames any account.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_tier_one_admin_renames_any_account) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-rename", [](const std::string& path) {
        seedUser(path, "boss", "password7", true, 1);
        seedUser(path, "peer", "password7", true, 1);
        seedUser(path, "two", "password7", true, 2);
        seedUser(path, "victim", "password7");
        seedUser(path, "leader", "password7");
        seedUser(path, "sleeper", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss, two, victim, leader;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, two, "two", "password7"));
    CHECK(loginAs(h, victim, "victim", "password7"));
    CHECK(loginAs(h, leader, "leader", "password7"));
    std::vector<NetClient*> all{&boss, &two, &victim, &leader};
    const std::string victimId = h.server.database().findUser("victim")->id;

    // In a guild, so the rename has a record beyond the account to move.
    CHECK(say(h, leader, "/guild-create ABC12"));
    CHECK(say(h, leader, "/guild-invite victim"));
    CHECK(say(h, victim, "/guild-accept"));

    // Tier 1 and the owner only.
    CHECK(say(h, two, "/admin rename victim Fresh"));
    CHECK(sawText(two, "Tier 2 admins cannot rename accounts (tier 1 only)."));
    CHECK(h.server.database().findUser("victim") != nullptr);

    CHECK(say(h, boss, "/admin rename victim"));
    CHECK(sawText(boss, "Usage: rename"));
    CHECK(say(h, boss, "/admin rename nobody Fresh"));
    CHECK(sawText(boss, "No account named \"nobody\" exists."));
    // A player's own rules: taken in any case, and the guest names.
    CHECK(say(h, boss, "/admin rename victim LEADER"));
    CHECK(sawText(boss, "That username is taken."));
    CHECK(say(h, boss, "/admin rename victim User12345678"));
    CHECK(sawText(boss, "kept for guest accounts"));
    // Another admin only from above.
    CHECK(say(h, boss, "/admin rename peer Peerless"));
    CHECK(sawText(boss, "lower tier than your own"));
    CHECK(h.server.database().findUser("peer") != nullptr);

    CHECK(say(h, boss, "/admin rename victim Fresh"));
    CHECK(sawText(boss, "Renamed victim to Fresh."));
    CHECK(h.server.database().findUser("victim") == nullptr);
    const Account* renamed = h.server.database().findUser("Fresh");
    CHECK(renamed != nullptr && renamed->id == victimId);
    // Told, and signed in under the new name without logging in again.
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(all, [&] { return sawText(victim, "An admin changed your username to Fresh."); }));
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, victim, [](const Profile& p) { return p.username == "Fresh"; }));
    CHECK(victim.status() == NetClient::Status::LoggedIn);
    // The guild knows the member by the new name.
    bool inGuild = false;
    const Json& guilds = h.server.database().storedTable("guilds");
    for (const std::string& key : guilds.keys()) {
        for (const Json& member : guilds[key]["memberUsernames"].items()) {
            if (member.asString() == "Fresh") inGuild = true;
            CHECK(member.asString() != "victim");
        }
    }
    CHECK(inGuild);

    // A lower-tier admin, and an account nobody is signed in to.
    CHECK(say(h, boss, "/admin rename two Second"));
    CHECK(sawText(boss, "Renamed two to Second."));
    CHECK(say(h, boss, "/admin rename sleeper Dreamer"));
    CHECK(sawText(boss, "Renamed sleeper to Dreamer (offline)."));
    CHECK(h.server.database().findUser("Dreamer") != nullptr);
    // And the old name is free for the taking.
    CHECK(say(h, boss, "/admin rename Dreamer sleeper"));
    CHECK(sawText(boss, "Renamed Dreamer to sleeper (offline)."));
}

// Check that the server owner is tier one that manages tier one.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_server_owner_is_tier_one_that_manages_tier_one) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-owner", [](const std::string& path) {
        seedUser(path, "owner", "password7", true, kOwnerAdminTier);
        seedUser(path, "one", "password7", true, 1);
        seedUser(path, "peer", "password7", true, 1);
        seedUser(path, "helper", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient owner, one, helper;
    CHECK(loginAs(h, owner, "owner", "password7"));
    CHECK(loginAs(h, one, "one", "password7"));
    CHECK(loginAs(h, helper, "helper", "password7"));
    helper.joinGame(1920, 1080, {}, "Helper");
    std::vector<NetClient*> all{&owner, &one, &helper};
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return helper.status() == NetClient::Status::Playing; }, 200));
    // Look up the tier.
    // Callback time O(bytes), space O(bytes).
    const auto tierOf = [&](const char* name) {
        return h.server.database().findUser(name)->adminTier;
    };

    // Tier 1's powers, every one of them.
    CHECK(say(h, owner, "/help"));
    CHECK(sawText(owner, "You are the server owner."));
    CHECK(say(h, owner, "/admin update now"));
    CHECK(sawText(owner, "cannot update itself"));
    CHECK(say(h, owner, "/admin give helper rose legendary"));
    CHECK(sawText(owner, "Gave legendary rose petal to helper"));
    CHECK(say(h, owner, "/admin spawn bee rare"));
    CHECK(sawText(owner, "Spawned rare bee"));
    CHECK(!sawText(owner, "admins cannot"));

    // And over tier 1: bans, unbans, demotes and promotes it back.
    CHECK(say(h, owner, "/admin ban_admin one"));
    CHECK(sawText(owner, "Banned one (tier 1) from admin permissions."));
    // Check whether skin admin access was removed.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return !one.isSkinAdmin(); }, 60));
    CHECK(say(h, owner, "/admin unban_admin one"));
    CHECK(sawText(owner, "Unbanned one (tier 1): admin permissions restored."));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return one.isSkinAdmin(); }, 60));
    CHECK(say(h, owner, "/admin demote_admin one"));
    CHECK(sawText(owner, "Demoted one from tier 1 to tier 2."));
    CHECK_EQ(tierOf("one"), 2);
    CHECK(say(h, owner, "/admin promote_admin one"));
    CHECK(sawText(owner, "Promoted one from tier 2 to tier 1."));
    CHECK_EQ(tierOf("one"), 1);
    // The command allowance (12, refilled at two a second) runs dry before
    // the end otherwise.
    h.step(150, all);

    // Ownership is not a tier: never promoted to, never lent.
    CHECK(say(h, owner, "/admin promote_admin one 0"));
    CHECK(sawText(owner, "Invalid tier \"0\""));
    CHECK(sawText(owner, "Server owner is not a tier"));
    CHECK(say(h, owner, "/admin promote_admin one"));
    CHECK(sawText(owner, "one is already tier 1, the top tier."));
    CHECK_EQ(tierOf("one"), 1);
    CHECK(say(h, owner, "/admin grant_admin helper 0"));
    CHECK(sawText(owner, "Invalid tier \"0\""));
    CHECK(say(h, owner, "/admin grant_admin helper"));
    CHECK(sawText(owner, ") at tier 1 until they respawn."));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return helper.isSkinAdmin(); }, 120));

    // Tier 1 reaches neither the owner nor a peer; the owner not itself.
    CHECK(say(h, one, "/admin ban_admin owner"));
    CHECK(sawText(one, "You can only ban admins of a lower tier than your own (tier 1). owner is "
                       "the server owner."));
    CHECK(say(h, one, "/admin demote_admin owner"));
    CHECK(sawText(one, "You can only demote admins of a lower tier than your own (tier 1)."));
    CHECK(say(h, one, "/admin ban_admin peer"));
    CHECK(sawText(one, "peer is tier 1."));
    CHECK(say(h, owner, "/admin demote_admin owner"));
    CHECK(sawText(owner, "lower tier than your own (the server owner). owner is the server "
                         "owner."));
    CHECK_EQ(tierOf("owner"), kOwnerAdminTier);
    CHECK(!h.server.database().findUser("owner")->adminBanned);

    // The permanent grant helper leaves an owner the owner.
    CHECK(h.server.grantAdmin(owner.sessionToken()));
    CHECK_EQ(tierOf("owner"), kOwnerAdminTier);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(all, [&] { return sawText(owner, "Admin enabled for this local account."); }, 60));
    CHECK(say(h, owner, "/admin ban_admin peer"));
    CHECK(sawText(owner, "Banned peer (tier 1) from admin permissions (offline)."));

    // Written back as the owner field, not as a tier.
    h.server.persistAll();
    Database probe;
    std::string error;
    CHECK(probe.load(h.dbPath, error));
    const Account* stored = probe.findUser("owner");
    CHECK(stored != nullptr);
    if (stored != nullptr) CHECK_EQ(stored->adminTier, kOwnerAdminTier);
}

// Check that a local grant makes an admin the respawn does not take back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_local_grant_makes_an_admin_the_respawn_does_not_take_back) {
    // GameServer::grantAdmin is a direct server call rather than anything on
    // a wire. It is the PERMANENT flag, which is
    // the whole difference from `/admin grant_admin` -- a console lent for one
    // life would be gone the first time that page's player died.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-local-grant", [](const std::string& path) {
        seedUser(path, "solo", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "solo", "password7"));
    client.joinGame(1920, 1080, {}, "Solo");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    CHECK(!client.isSkinAdmin());

    // A token that names no account is a refusal, not a silently invented one.
    CHECK(!h.server.grantAdmin("nobody-at-all"));
    CHECK(!h.server.grantAdmin(""));

    // Nor is anything that names this very account without being the
    // credential its client was issued: its name, in either spelling, the
    // nameplate it joined under, its id. A "helpful" fallback that looked any
    // of these up would let whatever a player can type aim the grant -- the
    // thing grantAdmin is keyed on the token to rule out.
    const Account* before = h.server.database().findUser("solo");
    CHECK(before != nullptr);
    const std::string accountId = before != nullptr ? before->id : std::string();
    for (const std::string& notAToken :
         {std::string("solo"), std::string("Solo"), std::string("SOLO"), accountId}) {
        CHECK(!h.server.grantAdmin(notAToken));
    }
    h.step(30, {&client});
    CHECK(!client.isSkinAdmin());
    before = h.server.database().findUser("solo");
    CHECK(before != nullptr);
    if (before != nullptr) CHECK(!before->admin);

    // A trusted in-process caller can optionally require one resolved account
    // username without ever accepting a username as the target credential.
    CHECK(!h.server.grantAdmin(client.sessionToken(), "cookerylocal"));
    before = h.server.database().findUser("solo");
    CHECK(before != nullptr);
    if (before != nullptr) CHECK(!before->admin);

    // Keyed on the session token the client was issued, as the offline page
    // hands it over -- never on the account's name.
    CHECK(h.server.grantAdmin(client.sessionToken()));
    // The client is told, the same resend a temporary grant does: that flag is
    // what stops the command autocomplete hiding the /admin rows.
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.isSkinAdmin(); }, 120));
    CHECK(say(h, client, "/admin list-players"));
    CHECK(sawText(client, "[ADMIN] solo executed: list-players"));

    // Survives the life the loan would have ended with.
    client.requestRespawn();
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    CHECK(client.isSkinAdmin());

    // And survives the page: the account carries the flag, and the database is
    // dirty so the next write puts it on disk rather than in nothing.
    const Account* account = h.server.database().findUser("solo");
    CHECK(account != nullptr);
    if (account != nullptr) CHECK(account->admin);
    h.server.persistAll();
    Database probe;
    std::string error;
    CHECK(probe.load(h.dbPath, error));
    const Account* stored = probe.findUser("solo");
    CHECK(stored != nullptr);
    if (stored != nullptr) CHECK(stored->admin);

    // Granting it twice is a no-op that still reports the standing.
    CHECK(h.server.grantAdmin(client.sessionToken()));
}

// Check that the offline admin toggle works for every local account and can be reversed.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_offline_admin_toggle_works_for_every_local_account_and_can_be_reversed) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-local-admin-toggle", [](const std::string& path) {
        seedUser(path, "localtester", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "localtester", "password7"));
    CHECK(!client.isSkinAdmin());

    // Only the server-issued token can aim the change. No reserved username
    // is needed, and a typed account name is not accepted as a substitute.
    CHECK(!h.server.setLocalAdmin("localtester", true));
    CHECK(h.server.setLocalAdmin(client.sessionToken(), true));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.isSkinAdmin(); }, 120));

    const Account* enabled = h.server.database().findUser("localtester");
    CHECK(enabled != nullptr);
    if (enabled != nullptr) CHECK(enabled->adminActive());

    CHECK(h.server.setLocalAdmin(client.sessionToken(), false));
    // Check whether skin admin access was removed.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.isSkinAdmin(); }, 120));
    const Account* disabled = h.server.database().findUser("localtester");
    CHECK(disabled != nullptr);
    if (disabled != nullptr) CHECK(!disabled->admin);

    // It remains a true toggle rather than a one-way grant.
    CHECK(h.server.setLocalAdmin(client.sessionToken(), true));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.isSkinAdmin(); }, 120));
}

// Check that a command never takes a nameplate for the player it names.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_command_never_takes_a_nameplate_for_the_player_it_names) {
    // A nameplate is whatever its client typed on the title screen, so a
    // player can wear another's account name. While the account it names was
    // not in the world -- on the title screen, or not signed in at all -- the
    // console used to settle for the flower wearing it: the grant, the give,
    // the control and the confirmation all went to the impostor.
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-nameplate", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "alice", "password7");
        seedUser(path, "mallory", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient alice;
    NetClient mallory;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, alice, "alice", "password7"));   // and stays on the title screen
    CHECK(loginAs(h, mallory, "mallory", "password7"));
    boss.joinGame(1920, 1080, {}, "Boss");
    mallory.joinGame(1920, 1080, {}, "alice");
    std::vector<NetClient*> all{&boss, &alice, &mallory};
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] {
        return boss.status() == NetClient::Status::Playing &&
               mallory.status() == NetClient::Status::Playing;
    }, 200));

    const std::string aliceId = h.server.database().findUser("alice")->id;
    const std::string malloryId = h.server.database().findUser("mallory")->id;
    // Check the player's rose count.
    // Callback time O(bytes + log fields), space O(bytes).
    const auto roses = [&](const std::string& userId) {
        const PlayerRecord* record = h.server.database().findProgress(userId);
        return record != nullptr ? record->itemCount(Rarity::Rare, "petal_rose") : 0;
    };

    // Set up the none of it reached mallory.
    // Callback time O(items + T), space O(items + S).
    const auto noneOfItReachedMallory = [&] {
        const std::uint64_t mark = boss.chatSequence();
        CHECK(say(h, boss, "/admin grant_admin alice"));
        CHECK(sawTextSince(boss, mark, "Player \"alice\" not found"));
        const auto ownView = boss.view().self().netId;
        CHECK(say(h, boss, "/admin control alice"));
        CHECK(sawTextSince(boss, mark, "No player named alice is in the world."));
        h.step(10, all);
        CHECK_EQ(boss.view().self().netId, ownView);
        CHECK(!mallory.isSkinAdmin());

        // A give by name lands on the account of that name, as an offline
        // give does, and never on the flower wearing it.
        const int aliceBefore = roses(aliceId);
        CHECK(say(h, boss, "/admin give alice rose rare 2"));
        // A title-screen account now receives its updated Profile on its
        // authenticated socket; only a disconnected account is "offline".
        CHECK(sawTextSince(boss, mark, "petal to alice ("));
        if (alice.status() == NetClient::Status::Offline) {
            CHECK(sawTextSince(boss, mark, "petal to alice (offline)"));
        } else {
            CHECK(!sawTextSince(boss, mark, "petal to alice (offline)"));
        }
        CHECK_EQ(roses(aliceId), aliceBefore + 2);
        CHECK_EQ(roses(malloryId), 0);
        CHECK(!sawTextSince(boss, mark, "Granted"));
    };

    // alice on the title screen...
    noneOfItReachedMallory();

    // ...and signed out altogether.
    alice.disconnect();
    all = {&boss, &mallory};
    h.step(10, all);
    noneOfItReachedMallory();

    // A mute is by account name too.
    CHECK(say(h, boss, "/admin mute alice"));
    CHECK(h.server.database().findUser("alice")->muted);
    CHECK(!h.server.database().findUser("mallory")->muted);

    // And what a command does resolve, it names by ACCOUNT: mallory's grant
    // says "mallory", whatever her flower is called.
    CHECK(say(h, boss, "/admin grant_admin mallory"));
    CHECK(sawText(boss, "Granted temporary admin to mallory ("));
    CHECK(!sawText(boss, "Granted temporary admin to alice"));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return mallory.isSkinAdmin(); }, 120));
}

// Check that a bot is still named by its nameplate.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bot_is_still_named_by_its_nameplate) {
    // Bots own no account, so a nameplate is all there is to call one by, and
    // the console still answers to it.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-bot-target", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    }, dataDir(), 3);
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    boss.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss}, [&] { return boss.status() == NetClient::Status::Playing; }, 200));

    // A bot whose name is one word, so it can be typed as one argument.
    std::string name;
    // Check whether the name has changed.
    // Callback time O(flowers * bytes), space O(bytes).
    CHECK(h.stepUntil({&boss}, [&] {
        Query<PlayerTag, PlayerAccount> flowers{h.server.world()};
        // Find the player by account.
        // Callback time O(bytes), space O(bytes).
        flowers.each([&](Entity, PlayerTag&, PlayerAccount& account) {
            if (!name.empty() || !account.userId.empty() || account.username.empty()) return;
            if (account.username.find(' ') != std::string::npos) return;
            name = account.username;
        });
        return !name.empty();
    }, 600));
    if (name.empty()) return;

    CHECK(say(h, boss, "/admin corrupt " + name + " on"));
    CHECK(sawText(boss, "Corrupted " + name + " ("));
    int corrupted = 0;
    Query<PlayerTag, PlayerAccount, PlayerVisuals> flowers{h.server.world()};
    // Count matching flowers.
    // Callback time O(bytes), space O(1).
    flowers.each([&](Entity, PlayerTag&, PlayerAccount& account, PlayerVisuals& visuals) {
        if (account.userId.empty() && account.username == name && visuals.corrupted) ++corrupted;
    });
    CHECK(corrupted > 0);

    // It holds no session, so nothing that needs one resolves to it.
    CHECK(say(h, boss, "/admin grant_admin " + name));
    CHECK(sawText(boss, "Player \"" + name + "\" not found"));
}

// Check that set bot count clamps and applies.
// Time O(setup + ticks * tickCost), space O(state).
TEST(set_bot_count_clamps_and_applies) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-botcount", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));

    // The TypeScript build reported the clamp and then returned WITHOUT
    // applying anything, so a count over the cap said it had capped and did
    // nothing.
    // Both halves are asserted: the wording, and that it applied. The number
    // is derived from the cap rather than written out, so raising the ceiling
    // does not silently turn this into a test of the un-clamped path.
    CHECK(say(h, client, "/admin set_bot_count " + std::to_string(kMaxBots + 50)));
    CHECK(sawText(client, "capped at " + std::to_string(kMaxBots)));

    CHECK(say(h, client, "/admin set_bot_count default"));
    CHECK(sawText(client, "override cleared"));

    // A double space is not an error worth a diagnostic. The reply carries the
    // previous population after the target, so this matches the target alone.
    CHECK(say(h, client, "/admin set_bot_count  4"));
    CHECK(sawText(client, "Bot count target set to 4 (was "));
}

// Check that generate code mints a redeemable code.
// Time O(setup + ticks * tickCost), space O(state).
TEST(generate_code_mints_a_redeemable_code) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-code", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    CHECK(say(h, client, "/admin generate_code 250 3"));
    CHECK(sawText(client, "[CODE GENERATED]"));
    CHECK(sawText(client, "Stars: 250"));
    CHECK(sawText(client, "Max Uses: 3"));

    CHECK(say(h, client, "/admin list_codes"));
    CHECK(sawText(client, "Stars: 250"));

    // A refused mint says so rather than writing a zero-star code.
    CHECK(say(h, client, "/admin generate_code notanumber"));
    CHECK(sawText(client, "Usage: generate_code"));
}

// Check that notifications are appended to the array table not over it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(notifications_are_appended_to_the_array_table_not_over_it) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-notify", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));

    CHECK(say(h, client, "/admin notify star_code Event starting now"));
    CHECK(sawText(client, "Notification created: Event starting now"));

    // The feed is the one unmodelled table stored as an ARRAY. Reading it back
    // through the notification request is what proves it was not coerced to an
    // empty object on the way in.
    client.requestNotifications(20, 0);
    // Check whether the notification list has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.notifications().empty(); }, 200));
    CHECK_EQ(client.notifications().size(), 1u);
    CHECK_EQ(client.notifications()[0].message, std::string("Event starting now"));

    CHECK(say(h, client, "/admin notify nosuchtype hello"));
    CHECK(sawText(client, "Valid types:"));

    CHECK(say(h, client, "/admin clear_notifications"));
    CHECK(sawText(client, "Cleared 1 notification(s)"));
}

// Check that loadout from string reports the build the world would spawn.
// Time O(setup + ticks * tickCost), space O(state).
TEST(loadout_from_string_reports_the_build_the_world_would_spawn) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-fromstring", [](const std::string& path) {
        seedUser(path, "asker", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "asker", "password7"));

    CHECK(say(h, client, "/level-from-string m28"));
    // Whatever the level is, it is the SAME level the bot factory rolls -- one
    // shared roll, so the console cannot describe a bot the world would not
    // build.
    const BotIdentity expected = botIdentityForName("m28", kLoadoutActiveSlots);
    CHECK(sawText(client, "would be level " + std::to_string(expected.level)));

    CHECK(say(h, client, "/loadout-from-string m28"));
    CHECK(sawText(client, "Slot 1: " + std::string(rarityName(expected.slots[0].rarity)) + " " +
                              content().petal(expected.slots[0].petalIndex).id));

    CHECK(say(h, client, "/level-from-string"));
    CHECK(sawText(client, "Usage: /level-from-string &lt;name&gt;"));
}

// Check that a command this build lacks is left unanswered.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_command_this_build_lacks_is_left_unanswered) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-unsupported", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));

    // The reference's command chain falls off its last branch for an admin
    // verb it does not know, and the echo is all the operator sees. This build
    // says exactly as much -- no apology of its own about what it lacks.
    CHECK(say(h, client, "/admin nosuchverb"));
    CHECK(sawText(client, "[ADMIN] boss executed: nosuchverb"));
    CHECK(!sawText(client, "not available"));

    // `update` is the one command that answers with what this build cannot do,
    // because the thing it installs is a JavaScript build and a native server
    // has nowhere to put one. Note it does NOT back the database up first:
    // refusing has to happen before the step that writes a file.
    CHECK(say(h, client, "/admin update now"));
    CHECK(sawText(client, "cannot update itself"));
    CHECK(!sawText(client, "Step 1/4"));
}

// Check that a squad forms talks and disbands.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_squad_forms_talks_and_disbands) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-squad", [](const std::string& path) {
        seedUser(path, "lead", "password7");
        seedUser(path, "mate", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient lead;
    NetClient mate;
    CHECK(loginAs(h, lead, "lead", "password7"));
    CHECK(loginAs(h, mate, "mate", "password7"));

    CHECK(say(h, lead, "/squad-create"));
    CHECK(sawText(lead, "private squad created!"));
    CHECK(lead.squad().inSquad);
    CHECK(lead.squad().members.size() == 1);

    // The hyphen form and the space form are the same command: the reference
    // rewrites one into the other, and so does this.
    CHECK(say(h, lead, "/squad invite mate"));
    CHECK(sawText(lead, "Invite sent to mate."));
    // say() only polls the client it spoke for, and the invitation is a line
    // sent to the OTHER one.
    h.step(3, {&lead, &mate});
    CHECK(sawText(mate, "@lead has invited you to their squad."));

    CHECK(say(h, mate, "/squad-accept"));
    h.step(3, {&lead, &mate});
    CHECK(sawText(lead, "mate has joined the squad."));
    // The squad's own notice: on its channel, signed by nobody, so the chat
    // box files it under Squad and colours it as the squad's.
    const ChatLine* joined = lineReading(lead, "mate has joined the squad.");
    CHECK(joined != nullptr && joined->channel == net::ChatChannel::Squad &&
          joined->author.empty() && joined->messageId == 0);
    CHECK(lead.squad().members.size() == 2);
    CHECK(mate.squad().members.size() == 2);
    CHECK(mate.squad().id == lead.squad().id);

    CHECK(say(h, lead, "/squad-info"));
    CHECK(sawText(lead, "[levels 1-6]"));
    CHECK(sawText(lead, "@lead [lead] (Leader)"));
    CHECK(sawText(lead, "@mate [mate]"));

    const std::size_t before = mate.chat().size();
    lead.sendChat("/s regroup");
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&lead, &mate}, [&] { return mate.chat().size() > before; }));
    CHECK(sawText(mate, "regroup"));
    CHECK(sawText(lead, "regroup"));
    // Signed with the speaker alone; the channel is what tags it "[Squad]".
    const ChatLine* said = lineReading(mate, "regroup");
    CHECK(said != nullptr && said->channel == net::ChatChannel::Squad && said->author == "lead");
    if (said) CHECK(said->messageId != 0);

    // The leader leaving promotes the next member and tells them both things.
    CHECK(say(h, lead, "/squad-leave"));
    h.step(3, {&lead, &mate});
    CHECK(sawText(lead, "You have left the squad."));
    CHECK(!lead.squad().inSquad);
    CHECK(sawText(mate, "mate is now the squad leader."));
    CHECK(sawText(mate, "lead has left the squad."));
    CHECK(mate.squad().members.size() == 1);
}

// Check that a squad invite is refused when it should be.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_squad_invite_is_refused_when_it_should_be) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-squad-refuse", [](const std::string& path) {
        seedUser(path, "one", "password7");
        seedUser(path, "two", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient one;
    NetClient two;
    CHECK(loginAs(h, one, "one", "password7"));
    CHECK(loginAs(h, two, "two", "password7"));

    CHECK(say(h, one, "/squad-invite nobody"));
    CHECK(sawText(one, "Player \"nobody\" not found."));

    CHECK(say(h, one, "/squad-create"));
    CHECK(say(h, one, "/squad-invite one"));
    CHECK(sawText(one, "You cannot invite yourself."));

    // A member who is not the leader may not invite, which is the rule a squad
    // filling itself up from four directions at once would break.
    CHECK(say(h, one, "/squad-invite two"));
    CHECK(say(h, two, "/squad-accept"));
    h.step(3, {&one, &two});
    CHECK(say(h, two, "/squad-invite one"));
    CHECK(sawText(two, "Only the squad leader can invite players."));

    CHECK(say(h, one, "/squad-invite two"));
    CHECK(sawText(one, "That player is already in a squad."));
}

namespace {

double xpAtLevel(int level) {
    double xp = 0;
    for (int i = 1; i < level; ++i) xp += xpForNextLevel(i);
    return xp;
}

} // namespace

TEST(squad_level_limits_apply_to_public_squads_and_pending_invites) {
    Harness h("cmd-squad-limits", [](const std::string& path) {
        seedUser(path, "lead", "password7");
        seedUser(path, "mate", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient lead, mate;
    CHECK(loginAs(h, lead, "lead", "password7"));
    CHECK(loginAs(h, mate, "mate", "password7"));
    // In the lobby, 49 and 54 can still squad across the cutoff.
    GameServerPeer::record(h.server, "lead").totalXp = xpAtLevel(49);
    GameServerPeer::record(h.server, "mate").totalXp = xpAtLevel(55) - 1;
    CHECK(say(h, lead, "/squad-create public"));
    const std::string id = lead.squad().id;
    CHECK(say(h, lead, "/squad-invite mate"));
    CHECK(h.stepUntil({&lead, &mate}, [&] { return mate.squadInvite().waiting; }));

    // A one-level increase puts the invitee outside the leader's limit.
    GameServerPeer::record(h.server, "mate").totalXp = xpAtLevel(55);
    CHECK(say(h, mate, "/squad-accept"));
    CHECK(sawText(mate, "This squad can accept levels 44-54."));
    CHECK(!mate.squadInvite().waiting);
    CHECK(!mate.squad().inSquad);
    CHECK(say(h, lead, "/squad-invite mate"));
    CHECK(sawText(lead, "mate is level 55."));
    CHECK(say(h, mate, "/squad-find-public"));
    CHECK(sawText(mate, "No public squads available in your biome at your level."));
    CHECK(!sawText(mate, id));
    CHECK(say(h, mate, "/squad-join " + id));
    CHECK(!mate.squad().inSquad);
    CHECK(!mate.squadInvite().waiting);

    // The leader reaching 50 widens the gap to 10 without recreating the squad.
    GameServerPeer::record(h.server, "lead").totalXp = xpAtLevel(50);
    CHECK(say(h, mate, "/squad-join " + id));
    CHECK_EQ(mate.squad().members.size(), std::size_t{2});
}

TEST(a_squad_uses_only_the_current_leaders_level_even_after_promotion) {
    Harness h("cmd-squad-span", [](const std::string& path) {
        seedUser(path, "lead", "password7");
        seedUser(path, "low", "password7");
        seedUser(path, "high", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient lead, low, high;
    CHECK(loginAs(h, lead, "lead", "password7"));
    CHECK(loginAs(h, low, "low", "password7"));
    CHECK(loginAs(h, high, "high", "password7"));
    GameServerPeer::record(h.server, "lead").totalXp = xpAtLevel(50);
    GameServerPeer::record(h.server, "low").totalXp = xpAtLevel(40);
    GameServerPeer::record(h.server, "high").totalXp = xpAtLevel(60);
    CHECK(say(h, lead, "/squad-create public"));
    const std::string id = lead.squad().id;
    CHECK(say(h, lead, "/squad-invite high"));
    CHECK(h.stepUntil({&lead, &high}, [&] { return high.squadInvite().waiting; }));
    CHECK(say(h, low, "/squad-join " + id));
    CHECK_EQ(low.squad().members.size(), std::size_t{2});
    CHECK(say(h, high, "/squad-accept"));
    CHECK(h.stepUntil({&lead, &low, &high}, [&] { return lead.squad().members.size() == 3; }));
    CHECK(say(h, lead, "/squad-info"));
    CHECK(sawText(lead, "[levels 40-60]"));

    // The level 40 member inherits the squad and its new range is 35-45.
    CHECK(say(h, lead, "/squad-leave"));
    CHECK(h.stepUntil({&lead, &low, &high}, [&] {
        return !high.squad().inSquad && low.squad().members.size() == 1 &&
               low.squad().members.front().leader;
    }));
    CHECK_EQ(low.squad().id, id);
    CHECK(sawText(high, "outside the leader's range of 35-45"));
    CHECK(say(h, lead, "/squad-join " + id));
    CHECK(!lead.squad().inSquad);
}

TEST(guild_squad_invites_respect_level_limits) {
    Harness h("guild-squad-limits", [](const std::string& path) {
        seedUser(path, "lead", "password7");
        seedUser(path, "mate", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient lead, mate;
    CHECK(loginAs(h, lead, "lead", "password7"));
    CHECK(loginAs(h, mate, "mate", "password7"));
    CHECK(say(h, lead, "/guild-create ABC12"));
    CHECK(say(h, lead, "/guild-invite mate"));
    CHECK(say(h, mate, "/guild-accept"));
    h.step(3, {&lead, &mate});

    GameServerPeer::record(h.server, "lead").totalXp = xpAtLevel(300);
    GameServerPeer::record(h.server, "mate").totalXp = xpAtLevel(336);
    lead.requestGuildInviteToSquad("mate");
    CHECK(h.stepUntil({&lead, &mate}, [&] { return sawText(lead, "mate is level 336."); }));
    lead.requestGuildSquadAll();
    CHECK(h.stepUntil({&lead, &mate}, [&] { return sawText(lead, "No online guildmates available"); }));
    CHECK(!mate.squadInvite().waiting);

    GameServerPeer::record(h.server, "lead").totalXp = xpAtLevel(301);
    lead.requestGuildSquadAll();
    CHECK(h.stepUntil({&lead, &mate}, [&] { return mate.squadInvite().waiting; }));
    CHECK(say(h, mate, "/squad-accept"));
    CHECK_EQ(mate.squad().members.size(), std::size_t{2});
}

TEST(a_squad_stays_together_until_a_member_exceeds_the_level_limit) {
    Harness h("cmd-squad-level-up", [](const std::string& path) {
        seedUser(path, "lead", "password7");
        seedUser(path, "mate", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient lead, mate;
    CHECK(loginAs(h, lead, "lead", "password7"));
    CHECK(loginAs(h, mate, "mate", "password7"));
    lead.joinGame(1000, 800, "garden", "lead");
    mate.joinGame(1000, 800, "garden", "mate");
    CHECK(h.stepUntil({&lead, &mate}, [&] { return lead.selfPlaced() && mate.selfPlaced(); }));
    CHECK(say(h, lead, "/squad-create public"));
    const std::string id = lead.squad().id;
    CHECK(say(h, mate, "/squad-join " + id));
    const auto setLevel = [&](const std::string& name, int level) {
        auto& progress = h.server.world().get<PlayerProgress>(GameServerPeer::bodyOf(h.server, name));
        progress.totalXp = xpAtLevel(level);
        progress.level = level;
    };
    // Evaluate the whole tick together. Both players can move up together.
    setLevel("lead", 210);
    setLevel("mate", 185);
    h.step(3, {&lead, &mate});
    CHECK_EQ(lead.squad().members.size(), std::size_t{2});
    setLevel("lead", 211);
    CHECK(h.stepUntil({&lead, &mate}, [&] {
        return !mate.squad().inSquad && lead.squad().members.size() == 1;
    }));
    CHECK_EQ(lead.squad().id, id);
    CHECK(sawText(mate, "outside the leader's range of 186-236"));
    CHECK(say(h, mate, "/squad-join " + id));
    CHECK(!mate.squad().inSquad);

    // A member can also outgrow a stationary leader.
    setLevel("mate", 236);
    CHECK(say(h, mate, "/squad-join " + id));
    CHECK_EQ(mate.squad().members.size(), std::size_t{2});
    setLevel("mate", 237);
    CHECK(h.stepUntil({&lead, &mate}, [&] { return !mate.squad().inSquad; }));
    CHECK_EQ(lead.squad().id, id);
}

// Check that a squad cannot span biomes.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_squad_cannot_span_biomes) {
    // A squad is a party you are PLAYING with: the party bar, the pink
    // minimap dots and the shared loot ranking all say "these people are
    // here". Two flowers on two maps are none of that, and a squad across
    // them was a way to rank for loot on ground you were not standing on.
    Harness h("cmd-squad-biome",
              // Create the test accounts.
              // Callback time O(bytes * log records), space O(bytes).
              [](const std::string& path) {
                  seedUser(path, "here", "password7");
                  seedUser(path, "away", "password7");
              },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient here;
    NetClient away;
    CHECK(loginAs(h, here, "here", "password7"));
    CHECK(loginAs(h, away, "away", "password7"));
    here.joinGame(1280, 720, "garden", "here");
    away.joinGame(1280, 720, "desert", "away");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&here, &away}, [&] {
        return here.status() == NetClient::Status::Playing &&
               away.status() == NetClient::Status::Playing;
    }));

    CHECK(say(h, here, "/squad-create public"));
    CHECK(say(h, here, "/squad-invite away"));
    CHECK(sawText(here, "A squad cannot span biomes."));
    CHECK(sawText(here, "Desert"));
    h.step(3, {&here, &away});
    CHECK(!sawText(away, "has invited you to their squad"));

    // And the public listing does not offer what it would refuse.
    CHECK(say(h, away, "/squad-find-public"));
    CHECK(sawText(away, "No public squads available in your biome at your level."));
    const std::string squadId = here.squad().id;
    CHECK(!squadId.empty());
    CHECK(say(h, away, "/squad-join " + squadId));
    CHECK(sawText(away, "A squad cannot span biomes."));
    CHECK(!away.squad().inSquad);

    // Same biome: the ordinary rules, unchanged.
    away.leaveGame();
    h.step(3, {&here, &away});
    away.joinGame(1280, 720, "garden", "away");
    CHECK(h.stepUntil({&here, &away},
                      // Check whether the client is in the game.
                      // Callback time O(1), space O(1).
                      [&] { return away.status() == NetClient::Status::Playing; }));
    CHECK(say(h, away, "/squad-join " + squadId));
    h.step(3, {&here, &away});
    CHECK(away.squad().inSquad);
    CHECK(away.squad().members.size() == 2);

    // Leaving the biome leaves the squad. This is the half the join-time
    // checks cannot cover: a player can squad up in the garden, walk back to
    // the title screen and press play on another door.
    away.leaveGame();
    h.step(3, {&here, &away});
    away.joinGame(1280, 720, "desert", "away");
    CHECK(h.stepUntil({&here, &away},
                      // Check whether the client is in the game.
                      // Callback time O(1), space O(1).
                      [&] { return away.status() == NetClient::Status::Playing; }));
    h.step(5, {&here, &away});
    CHECK(!away.squad().inSquad);
    CHECK(sawText(away, "A squad cannot span biomes."));
    CHECK(sawText(here, "away has left the squad."));
    CHECK(here.squad().members.size() == 1);
}

// Check that a squadmate is sent the drop their squad earned.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_squadmate_is_sent_the_drop_their_squad_earned) {
    // END TO END, over the socket, because the unit rules passing says
    // nothing about whether a player SEES the drop: the eligibility list is
    // server state, and a drop only reaches a client that the replicator
    // decided to stream it to. This walks the whole chain -- squad roster,
    // the per-tick ranking index, the kill, the reservation, the wire -- and
    // asserts at both ends, so a failure says which end is wrong.
    Harness h("cmd-squad-loot",
              // Create the test accounts.
              // Callback time O(bytes * log records), space O(bytes).
              [](const std::string& path) {
                  seedUser(path, "fighter", "password7", true);
                  seedUser(path, "mate", "password7");
              },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient fighter;
    NetClient mate;
    CHECK(loginAs(h, fighter, "fighter", "password7"));
    CHECK(loginAs(h, mate, "mate", "password7"));
    fighter.joinGame(1280, 720, "garden", "fighter");
    mate.joinGame(1280, 720, "garden", "mate");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&fighter, &mate}, [&] {
        return fighter.status() == NetClient::Status::Playing &&
               mate.status() == NetClient::Status::Playing;
    }));

    CHECK(say(h, fighter, "/squad-create public"));
    CHECK(say(h, fighter, "/squad-invite mate"));
    h.step(3, {&fighter, &mate});
    CHECK(say(h, mate, "/squad-accept"));
    h.step(3, {&fighter, &mate});
    CHECK(fighter.squad().members.size() == 2);
    if (fighter.squad().members.size() != 2) return;

    World& world = h.server.world();
    // Look up the body.
    // Callback time O(players + entities * bytes), space O(1).
    const auto bodyOf = [&](const char* name) {
        Entity found = NULL_ENTITY;
        Query<PlayerTag, PlayerAccount> people{world};
        // Find the player by account.
        // Callback time O(bytes), space O(1).
        people.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
            if (account.username == name) found = e;
        });
        return found;
    };
    const Entity fighterBody = bodyOf("fighter");
    const Entity mateBody = bodyOf("mate");
    CHECK(fighterBody != NULL_ENTITY && mateBody != NULL_ENTITY);
    if (fighterBody == NULL_ENTITY || mateBody == NULL_ENTITY) return;

    // Side by side, so the drop lands in both viewports: a squadmate across
    // the map is eligible for a drop the replicator never sends them, which
    // is correct and would make this test ask the wrong question.
    const Vec2 at = world.get<Transform>(fighterBody).position;
    world.get<Transform>(mateBody).position = at + Vec2{60, 0};

    // A common mob dropped ON the fighter, killed by the flower's own body
    // damage. Only the fighter ever touches it.
    const std::uint32_t before = static_cast<std::uint32_t>(
        world.get<PlayerProgress>(mateBody).totalXp);
    adminSpawnAt(fighter, "starfish", "uncommon", at + Vec2{5, 0});
    Entity mob = NULL_ENTITY;
    // Check the matching mob.
    // Callback time O(mobs * bytes), space O(bytes).
    CHECK(h.stepUntil({&fighter, &mate}, [&] {
        Query<MobTag, MobType, Transform> mobs{world};
        // Find the matching mob.
        // Callback time O(bytes), space O(bytes).
        mobs.each([&](Entity e, MobTag&, MobType& type, Transform& where) {
            if (mob != NULL_ENTITY) return;
            if (type.configIndex != content().mobIndex("starfish")) return;
            if (distance(where.position, at) > 400.0) return;
            mob = e;
        });
        return mob != NULL_ENTITY;
    }, 120));
    if (mob == NULL_ENTITY) { CHECK(false); return; }

    // Killed by the fighter's own body, which is the ordinary kill path --
    // contact damage, a real Bounty, a real death. Stacked the odds so it
    // takes one touch rather than a minute of shoving: what is under test is
    // who gets paid, not how long a starfish lasts. The MAX comes down with
    // it: the body hit the flower lands is its own stat, not the 500 below,
    // and a kill is only paid to a flower that did 3% of the mob's health.
    world.get<Health>(mob).max = 1.0;
    world.get<Health>(mob).current = 1.0;
    world.get<ContactDamage>(fighterBody).amount = 500.0;
    world.get<Transform>(mob).position = at;
    // Check whether the collection is empty.
    // Callback time O(drops), space O(drops).
    CHECK(h.stepUntil({&fighter, &mate}, [&] {
        Query<DropTag, DropItem> drops{world};
        return !drops.collect().empty();
    }, 240));

    Query<DropTag, DropItem> drops{world};
    const std::vector<Entity> dropped = drops.collect();
    CHECK(!dropped.empty());
    if (dropped.empty()) return;

    // SERVER SIDE: the squadmate rolled the table too, and is on the
    // reservation of whatever their roll came out as.
    Entity mateDrop = NULL_ENTITY;
    for (const Entity drop : dropped) {
        if (claimed(world.get<DropItem>(drop).eligible, mateBody, 0)) {
            mateDrop = drop;
            break;
        }
    }
    CHECK(mateDrop != NULL_ENTITY);
    if (mateDrop == NULL_ENTITY) return;
    // ...and was paid the kill's XP without landing a hit.
    CHECK(world.get<PlayerProgress>(mateBody).totalXp > before);

    // CLIENT SIDE: the drop actually reached the squadmate's screen.
    const NetId* dropId = world.tryGet<NetId>(mateDrop);
    CHECK(dropId != nullptr);
    if (dropId == nullptr) return;
    // Check whether the client view reflects the change.
    // Callback time O(1), space O(1) (expected).
    CHECK(h.stepUntil({&fighter, &mate}, [&] {
        return mate.view().entities().count(dropId->value) != 0;
    }, 120));
    CHECK(mate.view().entities().count(dropId->value) != 0);

    // And the console can say all of that out loud, which is what an operator
    // has to go on when a player reports that sharing is not working.
    CHECK(say(h, fighter, "/admin squads"));
    CHECK(sawText(fighter, ", shares)"));
    // The console escapes its own output, so the arrow arrives as `-&gt;`.
    CHECK(sawText(fighter, "pooled: loot and XP are shared"));
    CHECK(!sawText(fighter, ", ALONE)"));
}

// Check that a player squadded with a bot is paid for what the bot kills.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_player_squadded_with_a_bot_is_paid_for_what_the_bot_kills) {
    // THE PARTY A QUIET SERVER ACTUALLY HAS. A player invites a bot, the bot
    // does the killing, and the player is paid for it -- loot reserved and
    // XP banked -- without landing a hit. Reported as "squad loot sharing is
    // not working... squadmates are bots", which it could not do while bots
    // were left out of the reward index entirely.
    Harness h("cmd-squad-bot",
              // Create the test account.
              // Callback time O(bytes * log records), space O(bytes).
              [](const std::string& path) { seedUser(path, "owner", "password7", true); },
              dataDir(), 4);
    if (!h.ready) { CHECK(false); return; }

    NetClient owner;
    CHECK(loginAs(h, owner, "owner", "password7"));
    owner.joinGame(1280, 720, "garden", "owner");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&owner}, [&] { return owner.status() == NetClient::Status::Playing; }));
    h.step(120, {&owner});

    World& world = h.server.world();
    // A bot in the player's own realm, by the nameplate `/squad-invite`
    // matches on.
    Entity ownerBody = NULL_ENTITY;
    std::vector<std::pair<Entity, std::string>> bots;
    Query<PlayerTag, PlayerAccount, Transform> flowers{world};
    // Collect bodies belonging to the player.
    // Callback time O(1), space O(1) (amortized).
    flowers.each([&](Entity e, PlayerTag&, PlayerAccount& account, Transform& where) {
        if (!account.userId.empty()) { ownerBody = e; return; }
        if (where.realm != Realm::Overworld) return;
        bots.push_back({e, account.username});
    });
    CHECK(ownerBody != NULL_ENTITY);
    CHECK(!bots.empty());
    if (ownerBody == NULL_ENTITY || bots.empty()) return;

    // A bot joins instantly but must still fit the level limit.
    // Bots roll at most level 225, so 301+ cannot invite any of them.
    auto& ownerProgress = world.get<PlayerProgress>(ownerBody);
    ownerProgress.level = 301;
    ownerProgress.totalXp = xpAtLevel(301);
    CHECK(say(h, owner, "/squad-create"));
    CHECK(say(h, owner, "/squad-invite " + bots.front().second));
    CHECK(sawText(owner, "This squad can accept levels 266-336."));
    CHECK_EQ(owner.squad().members.size(), std::size_t{1});
    CHECK(say(h, owner, "/squad-leave"));

    // Match a local bot. If it already hosts a public squad, join it by
    // code. Otherwise invite the bot directly into the player's squad.
    const auto& botProgress = world.get<PlayerProgress>(bots.front().first);
    auto& player = world.get<PlayerProgress>(ownerBody);
    player.level = botProgress.level;
    player.totalXp = botProgress.totalXp;
    CHECK(say(h, owner, "/squad-find-public"));
    const std::string listing = owner.chat().back().text;
    const auto code = listing.find("squad_");
    if (code != std::string::npos) {
        CHECK(say(h, owner, "/squad-join " + listing.substr(code, 15)));
    } else {
        CHECK(say(h, owner, "/squad-create"));
        CHECK(say(h, owner, "/squad-invite " + bots.front().second));
    }
    h.step(3, {&owner});
    CHECK(owner.squad().members.size() >= 2);
    if (owner.squad().members.size() < 2) return;

    // Which bot shares the squad.
    Entity botBody = NULL_ENTITY;
    for (const auto& candidate : bots) {
        for (const auto& member : owner.squad().members) {
            if (member.bot && member.name == candidate.second) botBody = candidate.first;
        }
    }
    CHECK(botBody != NULL_ENTITY);
    if (botBody == NULL_ENTITY) return;

    // The console agrees that the two of them are pooled, which is the line
    // an operator reads when this is reported again.
    CHECK(say(h, owner, "/admin squads"));
    CHECK(sawText(owner, "pooled: loot and XP are shared"));

    // Keep the drop on screen but the player's body out of reach. The bot
    // must do all the damage.
    const Vec2 at = world.get<Transform>(botBody).position;
    world.get<Transform>(ownerBody).position = at + Vec2{500, 0};

    // Dropped on the bot, which kills it on the spot -- bots fight what is
    // put in front of them, which is the whole reason this is the test.
    const double before = world.get<PlayerProgress>(ownerBody).totalXp;
    adminSpawnAt(owner, "starfish", "uncommon", at);

    // Waited for and picked out BY NAME. Every mob above common leaves one of
    // everything in its table now, so the zone's other bots keep the ground
    // covered in their own kills and the first drop the query hands back is
    // rarely this one.
    const std::uint16_t starfishPetal = content().petalIndex("starfish");
    // Read the value from the kill.
    // Callback time O(drops), space O(1).
    const auto fromTheKill = [&] {
        Entity found = NULL_ENTITY;
        Query<DropTag, DropItem, Transform> drops{world};
        // Find the matching drop.
        // Callback time O(1), space O(1).
        drops.each([&](Entity e, DropTag&, DropItem& item, Transform& where) {
            if (item.configIndex != starfishPetal) return;
            // On this spot too: the +-50 spawn scatter is the whole distance a
            // drop travels from the mob that left it.
            if (distance(where.position, at) > 100.0) return;
            found = e;
        });
        return found;
    };
    // Check the expected from the kill.
    // Callback time O(drops), space O(1).
    CHECK(h.stepUntil({&owner}, [&] { return fromTheKill() != NULL_ENTITY; }, 240));
    const Entity dropped = fromTheKill();
    CHECK(dropped != NULL_ENTITY);
    if (dropped == NULL_ENTITY) return;

    // The player never touched it, and is on the reservation and paid the XP.
    const PlayerAccount& account = world.get<PlayerAccount>(ownerBody);
    CHECK(claimed(world.get<DropItem>(dropped).eligible, ownerBody, account.connection));
    CHECK(world.get<PlayerProgress>(ownerBody).totalXp > before);
}

// Check that a squad that is not pooled says why.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_squad_that_is_not_pooled_says_why) {
    // The other half of the diagnostic: a squad the loot rule does NOT pool
    // has to say what is wrong with it, because "ALONE" on its own sends the
    // reader back to whoever wrote the command.
    Harness h("cmd-squads-why",
              // Create the test account.
              // Callback time O(bytes * log records), space O(bytes).
              [](const std::string& path) { seedUser(path, "solo", "password7", true); },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient solo;
    CHECK(loginAs(h, solo, "solo", "password7"));
    solo.joinGame(1280, 720, "garden", "solo");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&solo}, [&] { return solo.status() == NetClient::Status::Playing; }));

    CHECK(say(h, solo, "/squad-create public"));
    CHECK(say(h, solo, "/admin squads"));
    CHECK(sawText(solo, ", ALONE)"));
    CHECK(sawText(solo, "not pooled: a squad needs two members in the world"));
}

// Check that a public squad is listed and joinable.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_public_squad_is_listed_and_joinable) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-squad-public", [](const std::string& path) {
        seedUser(path, "host", "password7");
        seedUser(path, "guest", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient host;
    NetClient guest;
    CHECK(loginAs(h, host, "host", "password7"));
    CHECK(loginAs(h, guest, "guest", "password7"));

    CHECK(say(h, host, "/squad-create public"));
    CHECK(sawText(host, "public squad created!"));

    CHECK(say(h, guest, "/squad-find-public"));
    CHECK(sawText(guest, "Public squads:"));
    CHECK(sawText(guest, "leader: host"));

    const std::string squadId = host.squad().id;
    CHECK(!squadId.empty());
    CHECK(say(h, guest, "/squad-join " + squadId));
    h.step(3, {&host, &guest});
    CHECK(sawText(host, "guest has joined the squad."));
    CHECK(guest.squad().members.size() == 2);

    // A private squad drops off the listing, which is the whole difference
    // between the two.
    CHECK(say(h, host, "/squad-private"));
    h.step(3, {&host, &guest});
    CHECK(sawText(guest, "Squad is now private."));
    CHECK(!host.squad().isPublic);
}

// Check that a squadmate is streamed across the map.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_squadmate_is_streamed_across_the_map) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-squad-view", [](const std::string& path) {
        seedUser(path, "near", "password7", true);
        seedUser(path, "far", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient near;
    NetClient far;
    CHECK(loginAs(h, near, "near", "password7"));
    CHECK(loginAs(h, far, "far", "password7"));
    near.joinGame(1280, 720, {}, "near");
    far.joinGame(1280, 720, {}, "far");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&near, &far}, [&] {
        return near.status() == NetClient::Status::Playing &&
               far.status() == NetClient::Status::Playing;
    }));

    // Half a world apart: well outside the four-screen box the replicator
    // streams, so nothing but a squad could put them in each other's view.
    CHECK(say(h, near, "/admin teleport near 1000 1000"));
    CHECK(say(h, near, "/admin teleport far 30000 30000"));
    h.step(20, {&near, &far});

    // Check what the player can see.
    // Callback time O(1), space O(1) (expected).
    const auto sees = [](const NetClient& viewer, const NetClient& other) {
        return viewer.view().entities().count(other.view().self().netId) != 0;
    };
    CHECK(!sees(near, far));

    CHECK(say(h, near, "/squad-create"));
    CHECK(say(h, near, "/squad-invite far"));
    h.step(3, {&near, &far});
    CHECK(say(h, far, "/squad-accept"));
    h.step(20, {&near, &far});

    // Both directions: the exemption is the VIEWER's squad, so it has to be
    // applied per recipient rather than to the entity being looked at.
    CHECK(sees(near, far));
    CHECK(sees(far, near));
    CHECK(near.squad().members.size() == 2);
    for (const SquadState::Member& member : near.squad().members) {
        // A member in the world carries the wire id the minimap and the party
        // bars find their body by.
        CHECK(member.netId != 0);
    }

    // And it stops when the squad does.
    CHECK(say(h, far, "/squad-leave"));
    h.step(20, {&near, &far});
    CHECK(!sees(near, far));
}

// Check that a restart warns and can be called off.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_restart_warns_and_can_be_called_off) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-restart", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "player", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient player;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, player, "player", "password7"));

    CHECK(say(h, boss, "/admin restart cancel"));
    CHECK(sawText(boss, "No pending restart to cancel."));

    CHECK(say(h, boss, "/admin restart 12s"));
    CHECK(sawText(boss, "Restart scheduled in 12s."));

    CHECK(say(h, boss, "/admin restart status"));
    CHECK(sawText(boss, "(reason: admin)."));

    // Every player is warned, not just the one who typed it. Two seconds of
    // ticks reaches the ten-second mark and no other.
    h.step(90, {&boss, &player});
    CHECK(sawText(player, "Server restarting in 10 seconds!"));
    CHECK(!sawText(player, "Server will restart in 1 minute"));

    CHECK(say(h, boss, "/admin restart cancel"));
    CHECK(sawText(boss, "Pending restart cancelled."));

    // And nothing fires afterwards: fifteen more seconds of ticks past what
    // was the deadline.
    const std::size_t before = player.chat().size();
    h.step(450, {&boss, &player});
    CHECK(player.chat().size() == before);
}

// Check that a fired restart exits non zero.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_fired_restart_exits_non_zero) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-restart-exit", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));

    // Nothing has asked the server to stop, so there is no code to report yet.
    CHECK(h.server.exitCode() == 0);

    CHECK(say(h, boss, "/admin restart 1s"));
    // A second to the deadline, another for the last notice to leave the
    // sockets, and a margin on top.
    h.step(150, {&boss});

    CHECK(sawText(boss, "Server restarting now"));
    // The whole point: pm2 and systemd leave a cleanly-exited process down, so
    // the exit that is meant to be followed by a start is NOT a clean one.
    CHECK(h.server.exitCode() == GameServer::kRestartExit);
    CHECK(h.server.exitCode() != 0);
}

// Check that the database backs up and lists its backups.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_database_backs_up_and_lists_its_backups) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-backup", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));

    CHECK(say(h, boss, "/admin backup_db"));
    CHECK(sawText(boss, "Database backed up to"));
    CHECK(sawText(boss, "-manual-boss.snapshot.json"));

    // The one file this test made, as the reply names it. It is in the
    // harness's own directory -- the database sits at <home>/db/, so its
    // backups go to <home>/db_backups -- and it is the ONLY file the test
    // deletes: a directory of backups is somebody's rescue kit, and a test
    // that cleaned up "every snapshot it could see" once reached the repo's
    // own db_backups through a relative TMPDIR.
    std::string written;
    for (const ChatLine& line : boss.chat()) {
        const std::string lead = "Database backed up to ";
        const std::size_t at = line.text.find(lead);
        if (at == std::string::npos) continue;
        const std::size_t end = line.text.find(" (", at + lead.size());
        if (end == std::string::npos) continue;
        written = line.text.substr(at + lead.size(), end - at - lead.size());
    }
    const std::string ownDirectory = h.files.home + "/db_backups/";
    CHECK(!written.empty());
    CHECK_EQ(written.compare(0, ownDirectory.size(), ownDirectory), 0);

    CHECK(say(h, boss, "/admin backup_db list"));
    CHECK(sawText(boss, "Database backups (1, newest first):"));
    CHECK(sawText(boss, "To restore: copy a backup over inventory.json"));
    CHECK(sawText(boss, "Only this server's own snapshots (*.snapshot.json) are pruned"));

    CHECK(say(h, boss, "/admin backup_db everything"));
    CHECK(sawText(boss, "Usage: backup_db [list]"));

    // The snapshot is a real, complete file: anything less is worse than none,
    // because it looks like a rescue and is not one.
    const std::vector<Database::BackupInfo> backups = reopenBackups(h);
    CHECK(backups.size() == 1);
    if (backups.size() == 1) CHECK_EQ(backups.front().file, written);
    Database reread;
    std::string error;
    CHECK(reread.load(written, error));
    CHECK(reread.findUser("boss") != nullptr);
    if (!written.empty() && written.compare(0, ownDirectory.size(), ownDirectory) == 0) {
        std::remove(written.c_str());
    }
}

// Check that pruning deletes only the server's own snapshots.
// Time O(bytes + T), space O(state + S) (including database operations).
TEST(pruning_deletes_only_the_servers_own_snapshots) {
    // The backup directory is shared. The TypeScript server kept its snapshots
    // there under the very pattern this one used to write, and an operator
    // keeps copies of their own beside them -- so once the Node server's
    // backups started reaching the real ~/db_backups, a prune that took
    // "every inventory-*.json past the newest thirty" would have deleted the
    // oldest of somebody else's, the four-megabyte pre-purge rescue among
    // them. Only names this build writes are pruned.
    const std::string home = tempDir("florr-prune-" + std::to_string(::getpid()));
    ::mkdir((home + "/db").c_str(), 0755);
    const std::string directory = home + "/db_backups";
    ::mkdir(directory.c_str(), 0755);
    const std::string path = home + "/db/inventory.json";
    CHECK_EQ(Database::backupDirectoryFor(path), directory);

    // Everything planted is OLDER than the backup about to be taken, by a day
    // per file, so the prune's newest-first order puts every one of them past
    // the backup itself.
    // Get the plant.
    // Callback time O(bytes), space O(bytes).
    const auto plant = [&](const std::string& name, int daysAgo) {
        const std::string file = directory + "/" + name;
        CHECK(writeText(file, "{}"));
        const std::time_t when = std::time(nullptr) - static_cast<std::time_t>(daysAgo) * 86400;
        struct utimbuf stamp {when, when};
        ::utime(file.c_str(), &stamp);
        return file;
    };
    // The TypeScript server's two, by the names prod really has.
    const std::vector<std::string> foreign{
        plant("inventory-2026-07-17T02-00-27-265Z-pre-update.json", 90),
        plant("inventory-2026-09-03T23-36-13-000Z-pre-spam-purge.json", 80),
        // An operator's copy, and one that only nearly looks like ours.
        plant("inventory-before-the-migration.json", 70),
        plant("inventory-2026-09-05T00-00-00-000Z-Manual.snapshot.json", 60),
    };
    // Thirty of this server's own, the oldest five weeks old.
    std::vector<std::string> own;
    for (int i = 0; i < static_cast<int>(Database::kMaxDatabaseBackups); ++i) {
        char name[96];
        std::snprintf(name, sizeof name,
                      "inventory-2026-08-%02dT00-00-%02d-000Z-pre-update.snapshot.json",
                      i % 28 + 1, i);
        own.push_back(plant(name, 35 - i));
    }
    // Get the bare.
    // Callback time O(bytes), space O(bytes).
    const auto bare = [](const std::string& file) {
        return file.substr(file.find_last_of('/') + 1);
    };
    for (const std::string& file : own) CHECK(Database::isOwnSnapshotName(bare(file)));
    for (const std::string& file : foreign) CHECK(!Database::isOwnSnapshotName(bare(file)));

    Database::BackupInfo made;
    std::size_t listed = 0;
    {
        // Scoped, so its last save -- a database loaded from nothing is dirty,
        // and ~Database writes a dirty one -- lands before the cleanup below
        // rather than after it.
        Database db;
        std::string error;
        db.load(path, error);
        CHECK(db.backup("pre-update", made, error));
        listed = db.listBackups().size();
    }
    CHECK(Database::isOwnSnapshotName(bare(made.file)));

    // Thirty-one of ours now, so the oldest one goes -- and only it.
    // Check whether the entry exists.
    // Callback time O(1), space O(1).
    const auto exists = [](const std::string& file) {
        struct stat info {};
        return ::stat(file.c_str(), &info) == 0;
    };
    CHECK(!exists(own.front()));
    for (std::size_t i = 1; i < own.size(); ++i) CHECK(exists(own[i]));
    CHECK(exists(made.file));
    for (const std::string& file : foreign) CHECK(exists(file));
    // And the list shows everybody's, so an operator can see what is there.
    CHECK_EQ(listed, own.size() + foreign.size());

    // Only what this test planted or made, then the directories.
    for (const std::string& file : own) std::remove(file.c_str());
    for (const std::string& file : foreign) std::remove(file.c_str());
    std::remove(made.file.c_str());
    std::remove(path.c_str());
    std::remove((path + ".tmp").c_str());
    ::rmdir(directory.c_str());
    ::rmdir((home + "/db").c_str());
    ::rmdir(home.c_str());
}

// Check that change maze rotates the active maze.
// Time O(setup + ticks * tickCost), space O(state).
TEST(change_maze_rotates_the_active_maze) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-maze", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));

    const std::int64_t started = activeMaze().day();
    CHECK(say(h, boss, "/admin change-maze next"));
    CHECK(sawText(boss, "Maze changed to day " + std::to_string(started + 1)));
    CHECK(activeMaze().day() == started + 1);

    CHECK(say(h, boss, "/admin change-maze rubbish"));
    CHECK(sawText(boss, "Usage: change-maze [next|garden|desert|ocean|"));

    // Back where the rest of the suite expects it: the active maze is one
    // process-wide object, so a test that moves it has to put it back.
    CHECK(say(h, boss, "/admin change-maze " + std::to_string(started)));
    CHECK(activeMaze().day() == started);
}

// Check that guild commands reach the same logic as the guild panel.
// Time O(setup + ticks * tickCost), space O(state).
TEST(guild_commands_reach_the_same_logic_as_the_guild_panel) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-guild", [](const std::string& path) {
        seedUser(path, "leader", "password7");
        seedUser(path, "member", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient leader;
    NetClient member;
    CHECK(loginAs(h, leader, "leader", "password7"));
    CHECK(loginAs(h, member, "member", "password7"));

    CHECK(say(h, leader, "/guild-create AB12"));
    // The same validation the binary GuildCreate applies: exactly five
    // alphanumerics, because the tag hangs under a nameplate.
    CHECK(sawText(leader, "exactly 5 alphanumeric characters"));

    CHECK(say(h, leader, "/guild-create ABC12"));
    CHECK(sawText(leader, "created"));

    CHECK(say(h, leader, "/guild-invite member"));
    CHECK(sawText(leader, "Guild invite sent to member"));

    CHECK(say(h, member, "/guild-accept"));
    CHECK(say(h, leader, "/guild-info"));
    CHECK(sawText(leader, "ABC12"));
    CHECK(sawText(leader, "member"));

    // A guild message reaches the guild.
    const std::size_t before = member.chat().size();
    leader.sendChat("/g meeting at the lake");
    CHECK(h.stepUntil({&leader, &member},
                      // Check whether the expected chat message arrived.
                      // Callback time O(1), space O(1).
                      [&] { return member.chat().size() > before; }, 120));
    CHECK(sawText(member, "meeting at the lake"));
    const ChatLine* said = lineReading(member, "meeting at the lake");
    CHECK(said != nullptr && said->channel == net::ChatChannel::Guild &&
          said->author == "leader" && said->messageId != 0);
    // The guild's own notice, like the squad's, is on its channel unsigned.
    const ChatLine* joined = lineReading(leader, "member has joined the guild.");
    CHECK(joined != nullptr && joined->channel == net::ChatChannel::Guild &&
          joined->author.empty() && joined->messageId == 0);
}

// Check that admin guild rename allows tier one and the owner and keeps the roster.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_guild_rename_allows_tier_one_and_the_owner_and_keeps_the_roster) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-guild-tag", [](const std::string& path) {
        seedUser(path, "owner", "password7", true, kOwnerAdminTier);
        seedUser(path, "one", "password7", true, 1);
        seedUser(path, "two", "password7", true, 2);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient owner, one, two;
    CHECK(loginAs(h, owner, "owner", "password7"));
    CHECK(loginAs(h, one, "one", "password7"));
    CHECK(loginAs(h, two, "two", "password7"));
    CHECK(say(h, owner, "/guild-create ABC12 Garden Club"));
    CHECK(say(h, owner, "/guild-invite two"));
    CHECK(say(h, two, "/admin guild rename ABC12 BAD"));
    CHECK(sawText(two, "Tier 2 admins cannot rename guild tags"));
    CHECK(say(h, one, "/admin guild rename ABC12 XX"));
    CHECK(sawText(one, "3 to 5 letters or digits"));
    CHECK(say(h, one, "/admin guild rename ABC12 ivy"));
    CHECK(sawText(one, "Renamed guild [ABC12] to [IVY]"));
    CHECK(say(h, two, "/guild-accept"));
    CHECK(say(h, owner, "/admin guild rename ivy BUDS"));
    CHECK(sawText(owner, "Renamed guild [IVY] to [BUDS]"));
    const Json& guilds = h.server.database().storedTable("guilds");
    CHECK(!guilds.contains("ABC12"));
    CHECK(!guilds.contains("IVY"));
    CHECK(!guilds.contains("BAD"));
    CHECK_EQ(guilds["BUDS"]["name"].asString(), std::string("BUDS"));
    CHECK_EQ(guilds["BUDS"]["displayName"].asString(), std::string("Garden Club"));
    CHECK_EQ(guilds["BUDS"]["memberUsernames"].size(), std::size_t{2});
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&owner, &one, &two}, [&] {
        return owner.guild().tag == "BUDS" && two.guild().tag == "BUDS";
    }, 120));
}

// Check that a whisper reaches one player and echoes to the sender.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_whisper_reaches_one_player_and_echoes_to_the_sender) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-whisper", [](const std::string& path) {
        seedUser(path, "alice", "password7");
        seedUser(path, "bob", "password7");
        seedUser(path, "carol", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    NetClient bob;
    NetClient carol;
    CHECK(loginAs(h, alice, "alice", "password7"));
    CHECK(loginAs(h, bob, "bob", "password7"));
    CHECK(loginAs(h, carol, "carol", "password7"));

    const std::size_t carolBefore = carol.chat().size();
    const std::size_t bobBefore = bob.chat().size();
    // Typed in the wrong case: the copies carry the account's own spelling.
    alice.sendChat("/w BOB meet me by the oak");
    CHECK(h.stepUntil({&alice, &bob, &carol},
                      // Check whether the expected chat message arrived.
                      // Callback time O(1), space O(1).
                      [&] { return bob.chat().size() > bobBefore; }, 120));
    h.step(3, {&alice, &bob, &carol});

    // Each copy names the OTHER party, on the channel that says which way it
    // went, and both sides now answer the right person.
    const ChatLine* received = lineReading(bob, "meet me by the oak");
    CHECK(received != nullptr && received->channel == net::ChatChannel::Whisper &&
          received->author == "alice");
    const ChatLine* echoed = lineReading(alice, "meet me by the oak");
    CHECK(echoed != nullptr && echoed->channel == net::ChatChannel::WhisperSent &&
          echoed->author == "bob");
    CHECK_EQ(bob.whisperPartner(), std::string("alice"));
    CHECK_EQ(alice.whisperPartner(), std::string("bob"));
    // Nobody else hears it.
    CHECK_EQ(carol.chat().size(), carolBefore);
    CHECK(!sawText(carol, "meet me by the oak"));

    CHECK(say(h, alice, "/w nobody hello"));
    CHECK(sawText(alice, "No player named nobody is online."));
    CHECK(say(h, alice, "/w alice hello"));
    CHECK(sawText(alice, "You cannot whisper to yourself."));
    CHECK(say(h, alice, "/w bob"));
    CHECK(sawText(alice, "Usage: /w"));
}

// Check that a line with a blocked word reaches nobody and the speaker is told.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_line_with_a_blocked_word_reaches_nobody_and_the_speaker_is_told) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-words", [](const std::string& path) {
        seedUser(path, "alice", "password7");
        seedUser(path, "bob", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    NetClient bob;
    CHECK(loginAs(h, alice, "alice", "password7"));
    CHECK(loginAs(h, bob, "bob", "password7"));

    // Global: nothing of it goes out, the speaker's own copy included.
    const std::size_t bobBefore = bob.chat().size();
    CHECK(say(h, alice, u8"well <b>𝑠ℎ1𝑡</b>, that hurt"));
    h.step(10, {&alice, &bob});
    CHECK(sawText(alice, "Your message was not sent: it contains a word that is not allowed"));
    CHECK(!sawText(alice, "that hurt"));
    CHECK_EQ(bob.chat().size(), bobBefore);

    // A whisper takes the command path, and is refused the same way.
    CHECK(say(h, alice, "/w bob you f.u.c.k"));
    h.step(10, {&alice, &bob});
    CHECK_EQ(bob.chat().size(), bobBefore);
    CHECK(!sawText(alice, "f.u.c.k"));

    for(const char* message:{u8"s\u200Cemen",u8"傻\u200C逼","n1g13t","kcuf"}) {
        CHECK(say(h,alice,message));h.step(4,{&alice,&bob});CHECK_EQ(bob.chat().size(),bobBefore);
        CHECK(say(h,alice,std::string("/w bob ")+message));h.step(4,{&alice,&bob});CHECK_EQ(bob.chat().size(),bobBefore);
    }
    // And a clean line still gets through, once the refused lines' share of
    // the chat budget (half a line a second) has come back: they were billed.
    h.step(ticksFor(2.0), {&alice, &bob});
    alice.sendChat(u8"ℊℴℴ𝒹 𝑔𝑎𝑚𝑒");
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] { return bob.chat().size() > bobBefore; }, 120));
    CHECK(lineReading(bob, u8"ℊℴℴ𝒹 𝑔𝑎𝑚𝑒") != nullptr);
}

// Check that a line that a browser would draw reversed reaches nobody and the speaker is told.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_line_that_a_browser_would_draw_reversed_reaches_nobody_and_the_speaker_is_told) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-reversed", [](const std::string& path) {
        seedUser(path, "alice", "password7");
        seedUser(path, "bob", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    NetClient bob;
    CHECK(loginAs(h, alice, "alice", "password7"));
    CHECK(loginAs(h, bob, "bob", "password7"));

    // U+202E: stored "kcuf", which the word check passes, and drawn "fuck".
    const std::size_t bobBefore = bob.chat().size();
    CHECK(say(h, alice, "\xE2\x80\xAE" "kcuf"));
    h.step(10, {&alice, &bob});
    CHECK(sawText(alice, "Your message was not sent: it contains invisible characters"));
    CHECK_EQ(bob.chat().size(), bobBefore);

    // Spelled as a character reference, which no byte scan of the line sees.
    CHECK(say(h, alice, "&#x202E;kcuf you"));
    h.step(10, {&alice, &bob});
    CHECK_EQ(bob.chat().size(), bobBefore);

    // A whisper takes the command path, and is refused the same way.
    CHECK(say(h, alice, "/w bob \xE2\x80\xAE" "reggin"));
    h.step(10, {&alice, &bob});
    CHECK_EQ(bob.chat().size(), bobBefore);

    // Right-to-left writing as it is typed is not a control that opens a
    // direction, so it still gets through: Hebrew, then a right-to-left mark.
    alice.sendChat("\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D\xE2\x80\x8F");
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] { return bob.chat().size() > bobBefore; }, 120));
}

// Check that spam is refused on every channel.
// Time O(setup + ticks * tickCost), space O(state).
TEST(spam_is_refused_on_every_channel) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-spam", [](const std::string& path) {
        seedUser(path, "alice", "password7");
        seedUser(path, "bob", "password7");
        seedUser(path, "carol", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    NetClient bob;
    NetClient carol;
    const std::vector<NetClient*> all{&alice, &bob, &carol};
    CHECK(loginAs(h, alice, "alice", "password7"));
    CHECK(loginAs(h, bob, "bob", "password7"));
    CHECK(loginAs(h, carol, "carol", "password7"));
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    const auto heard = [&](const NetClient& client, const std::string& text) {
        int count = 0;
        for (const ChatLine& line : client.chat()) count += line.text == text ? 1 : 0;
        return count;
    };

    // The same line again, however it is dressed, is refused -- once.
    alice.sendChat("anyone want to trade?");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(h.stepUntil(all, [&] { return heard(bob, "anyone want to trade?") == 1; }, 120));
    CHECK(say(h, alice, "ANYONE want to trade??", 120));
    CHECK(sawText(alice, "Your message was not sent: you said that a moment ago."));
    h.step(10, all);
    CHECK_EQ(heard(bob, "ANYONE want to trade??"), 0);

    h.step(16, all); // Separate accepted messages by the shared chat cooldown.
    // Whispering it to somebody new is not saying it again.
    CHECK(say(h, alice, "/w bob anyone want to trade?", 120));
    h.step(10, all);
    CHECK_EQ(heard(bob, "anyone want to trade?"), 2);

    // A flood of one character never reaches anyone.
    CHECK(say(h, alice, std::string(40, 'a'), 120));
    CHECK(sawText(alice, "Your message was not sent: it is mostly the same thing over and over."));
    h.step(10, all);
    CHECK(!sawText(bob, std::string(40, 'a')));

    // Once the window has passed the line is the speaker's to say again --
    // the allowance has refilled by then too.
    h.step(static_cast<int>(31.0 / net::kTickSeconds), all);
    alice.sendChat("anyone want to trade?");
    // Check for the expected chat message.
    // Callback time O(bytes^2), space O(1).
    CHECK(h.stepUntil(all, [&] { return heard(bob, "anyone want to trade?") == 3; }, 120));

    // A guild line spends the chat allowance, not the command one: a burst
    // runs dry at the chat rate rather than six times faster.
    carol.sendChat("/guild-create spams Spam Team");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return carol.guild().joined; }, 200));
    for (int i = 0; i < 8; ++i) carol.sendChat("/g line number " + std::to_string(i));
    h.step(20, all);
    int guildLines = 0;
    for (const ChatLine& line : carol.chat()) {
        if (line.channel == net::ChatChannel::Guild && line.author == "carol") ++guildLines;
    }
    CHECK_EQ(guildLines, 1);
    CHECK(sawText(carol, "You are sending messages too quickly."));
}

// Check that a local line reaches only the players who can see the speaker.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_local_line_reaches_only_the_players_who_can_see_the_speaker) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-local", [](const std::string& path) {
        seedUser(path, "alice", "password7");
        seedUser(path, "bob", "password7");
        seedUser(path, "carol", "password7");
        seedUser(path, "dave", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    NetClient bob;
    NetClient carol;
    NetClient dave;   // stays on the title screen
    CHECK(loginAs(h, alice, "alice", "password7"));
    CHECK(loginAs(h, bob, "bob", "password7"));
    CHECK(loginAs(h, carol, "carol", "password7"));
    CHECK(loginAs(h, dave, "dave", "password7"));
    alice.joinGame(1280, 720, "garden", "alice");
    bob.joinGame(1280, 720, "garden", "bob");
    carol.joinGame(1280, 720, "garden", "carol");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob, &carol, &dave}, [&] {
        return alice.status() == NetClient::Status::Playing &&
               bob.status() == NetClient::Status::Playing &&
               carol.status() == NetClient::Status::Playing;
    }, 300));

    // Bob a step from Alice, well inside her 1280x720 screen and she inside
    // his; Carol in the same realm but several screens away. Placed on open
    // ground, so the next movement substep has no wall to shove them out of.
    World& world = h.server.world();
    const Terrain& terrain = h.server.terrain();
    Entity aliceBody = NULL_ENTITY;
    Entity bobBody = NULL_ENTITY;
    Entity carolBody = NULL_ENTITY;
    Query<PlayerTag, Transform, PlayerAccount> flowers{world};
    // Find the player by account.
    // Callback time O(1), space O(1).
    flowers.each([&](Entity e, PlayerTag&, Transform&, PlayerAccount& account) {
        if (account.username == "alice") aliceBody = e;
        if (account.username == "bob") bobBody = e;
        if (account.username == "carol") carolBody = e;
    });
    CHECK(aliceBody != NULL_ENTITY && bobBody != NULL_ENTITY && carolBody != NULL_ENTITY);
    if (aliceBody == NULL_ENTITY || bobBody == NULL_ENTITY || carolBody == NULL_ENTITY) return;
    const Transform from = world.get<Transform>(aliceBody);
    // Look up the place.
    // Callback time O(tiles), space O(tiles).
    const auto placeNear = [&](Entity body, Vec2 target) {
        int tx = 0;
        int ty = 0;
        CHECK(terrain.nearestOpenTile(target, tx, ty, from.realm));
        Transform& transform = world.get<Transform>(body);
        transform.position = Terrain::tileCenter(tx, ty);
        transform.realm = from.realm;
    };
    placeNear(bobBody, {from.position.x + 150.0, from.position.y});
    placeNear(carolBody, {from.position.x + 4000.0, from.position.y});
    h.step(3, {&alice, &bob, &carol, &dave});
    const Vec2 here = world.get<Transform>(aliceBody).position;
    const Vec2 near = world.get<Transform>(bobBody).position;
    const Vec2 far = world.get<Transform>(carolBody).position;
    CHECK(std::abs(near.x - here.x) < 500.0 && std::abs(near.y - here.y) < 300.0);
    CHECK(std::abs(far.x - here.x) > 1500.0 || std::abs(far.y - here.y) > 1000.0);

    const std::size_t carolBefore = carol.chat().size();
    const std::size_t daveBefore = dave.chat().size();
    const std::size_t bobBefore = bob.chat().size();
    alice.sendChat("/l hello neighbours");
    CHECK(h.stepUntil({&alice, &bob, &carol, &dave},
                      // Check whether the expected chat message arrived.
                      // Callback time O(1), space O(1).
                      [&] { return bob.chat().size() > bobBefore; }, 120));
    h.step(3, {&alice, &bob, &carol, &dave});

    const ChatLine* heard = lineReading(bob, "hello neighbours");
    CHECK(heard != nullptr && heard->channel == net::ChatChannel::Local &&
          heard->author == "alice" && heard->speakerNetId != 0);
    // The speaker sees her own line, as anyone does in a box they typed in.
    const ChatLine* own = lineReading(alice, "hello neighbours");
    CHECK(own != nullptr && own->channel == net::ChatChannel::Local);
    // Out of sight is out of earshot, and so is the title screen.
    CHECK_EQ(carol.chat().size(), carolBefore);
    CHECK_EQ(dave.chat().size(), daveBefore);

    // With no flower there is nothing to be near, and the server says so
    // rather than dropping the line silently.
    CHECK(say(h, dave, "/l anyone here?"));
    CHECK(sawText(dave, "not in the world"));
    CHECK(!sawText(bob, "anyone here?"));

    // Global still reaches everyone, near, far and on the title screen.
    const std::size_t carolGlobal = carol.chat().size();
    h.step(16, {&alice, &bob, &carol, &dave});
    alice.sendChat("hello everyone");
    CHECK(h.stepUntil({&alice, &bob, &carol, &dave},
                      // Check whether the expected chat message arrived.
                      // Callback time O(1), space O(1).
                      [&] { return carol.chat().size() > carolGlobal; }, 120));
    h.step(3, {&alice, &bob, &carol, &dave});
    const ChatLine* global = lineReading(dave, "hello everyone");
    CHECK(global != nullptr && global->channel == net::ChatChannel::Global);
    CHECK(lineReading(carol, "hello everyone") != nullptr);
}

// Check that delete guests keeps a guest that actually played.
// Time O(setup + ticks * tickCost), space O(state).
TEST(delete_guests_keeps_a_guest_that_actually_played) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-guests", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "User12345678", "password7");
        seedUser(path, "User87654321", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    // One of the two guests has XP, which makes it a player whose account
    // happens to be named like a guest.
    {
        Database db;
        std::string error;
        db.load(h.dbPath, error);
        if (const Account* played = db.findUser("User87654321")) {
            db.progress(played->id).totalXp = 5000;
            db.markDirty();
            db.save();
        }
    }
    // The server already loaded the file this test just edited, so restart the
    // check against a server that sees the edit.
    // Load the saved values into a fresh JSON document.
    // Callback time O(n log n), space O(bytes + depth).
    Harness fresh("cmd-guests-2", [&](const std::string& path) {
        Json root;
        std::string error;
        if (Json::parseFile(h.dbPath, root, error)) root.writeFile(path, 2);
    });
    if (!fresh.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(fresh, client, "boss", "password7"));
    CHECK(say(fresh, client, "/admin delete_guests"));
    CHECK(sawText(client, "Deleted 1 guest account(s) and their player data."));
}

// A squad outside the garden is still a squad.
//
// The bug: a member with no body was read as standing wherever the picker
// OPENS -- the garden -- rather than nowhere. So a flower in the desert could
// invite nobody who was not already in the world, while one in the garden
// could invite anybody, and squads looked broken in every biome but the first.
// Check that a squad outside the garden can invite someone with no body yet.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_squad_outside_the_garden_can_invite_someone_with_no_body_yet) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-squad-biome", [](const std::string& path) {
        seedUser(path, "digger", "password7");
        seedUser(path, "lobbyist", "password7");
        seedUser(path, "gardener", "password7");
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient digger;     // playing, in the desert
    NetClient lobbyist;   // logged in, no body, no door of their own
    NetClient gardener;   // playing, in the garden
    CHECK(loginAs(h, digger, "digger", "password7"));
    CHECK(loginAs(h, lobbyist, "lobbyist", "password7"));
    CHECK(loginAs(h, gardener, "gardener", "password7"));

    digger.joinGame(1280, 720, "desert", "digger");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&digger}, [&] { return digger.status() == NetClient::Status::Playing; }));
    gardener.joinGame(1280, 720, "garden", "gardener");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&gardener}, [&] { return gardener.status() == NetClient::Status::Playing; }));
    h.step(5, {&digger, &lobbyist, &gardener});

    CHECK(say(h, digger, "/squad-create"));
    CHECK(say(h, digger, "/squad-invite lobbyist"));
    CHECK(sawText(digger, "Invite sent to lobbyist."));
    CHECK(!sawText(digger, "cannot span biomes"));

    h.step(5, {&digger, &lobbyist});
    CHECK(say(h, lobbyist, "/squad-accept"));
    CHECK(h.stepUntil({&digger, &lobbyist},
                      // Check whether the squad state matches.
                      // Callback time O(1), space O(1).
                      [&] { return lobbyist.squad().members.size() == 2; }));

    // The rule itself still holds: somebody STANDING in another biome is
    // refused, which is the whole reason the test above is not just "anyone
    // may join".
    CHECK(say(h, digger, "/squad-invite gardener"));
    CHECK(sawText(digger, "gardener is in Garden, and the squad is in Desert."));
}

// Check that god makes the admin invulnerable until turned off.
// Time O(setup + ticks * tickCost), space O(state).
TEST(god_makes_the_admin_invulnerable_until_turned_off) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-god", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> people{world};
    // Find the matching player.
    // Callback time O(1), space O(1).
    people.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.connection != 0) body = e;   // bots own no connection
    });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    CHECK(say(h, client, "/admin god on"));
    CHECK(sawText(client, "You are now invulnerable."));
    CHECK(std::isinf(world.get<Health>(body).invulnerableUntilMillis));

    // A mob that bites hard, pinned onto the flower every tick so the contact
    // never breaks. Too tough for the flower's own body damage to kill.
    const Vec2 at = world.get<Transform>(body).position;
    adminSpawnAt(client, "starfish", "uncommon", at);
    Entity mob = NULL_ENTITY;
    // Check the matching mob.
    // Callback time O(mobs * bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] {
        Query<MobTag, MobType, Transform> mobs{world};
        // Find the matching mob.
        // Callback time O(bytes), space O(bytes).
        mobs.each([&](Entity e, MobTag&, MobType& type, Transform& where) {
            if (mob != NULL_ENTITY) return;
            if (type.configIndex != content().mobIndex("starfish")) return;
            if (distance(where.position, at) > 400.0) return;
            mob = e;
        });
        return mob != NULL_ENTITY;
    }, 120));
    if (mob == NULL_ENTITY) { CHECK(false); return; }
    world.get<Health>(mob).max = 1e9;
    world.get<Health>(mob).current = 1e9;
    world.get<ContactDamage>(mob).amount = 50.0;
    // Keep the mob in position for the test.
    // Callback time O(1), space O(1).
    const auto pin = [&] {
        if (!world.isAlive(mob) || !world.isAlive(body)) return;
        world.get<Transform>(mob).position = world.get<Transform>(body).position;
    };

    const double full = world.get<Health>(body).max;
    for (int i = 0; i < 150; ++i) {
        pin();
        h.step(1, {&client});
    }
    CHECK(world.isAlive(body));
    CHECK_EQ(world.get<Health>(body).current, full);

    // The same bite, the moment the protection comes off -- which is what
    // shows the mob was ever able to hurt anyone.
    CHECK(say(h, client, "/admin god off"));
    CHECK(sawText(client, "You are no longer invulnerable."));
    // Check whether the entity was removed.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        pin();
        return !world.isAlive(body) || world.get<Health>(body).current < full;
    }, 240));
}

// Check that a fire ant hole springs on a flower and falls with its brood.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_fire_ant_hole_springs_on_a_flower_and_falls_with_its_brood) {
    // The whole ambush through the shipping loop: the broadphase the hole is
    // kept out of, the spawner that opens it and the combat that closes it.
    // The unit tests drive each of those alone; this is the claim about all
    // three at once.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-fire-ant-ambush", [](const std::string& path) {
        seedUser(path, "digger", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "digger", "password7"));
    client.joinGame(1920, 1080, {}, "Digger");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    // Ten soldiers at once is not the fight under test.
    CHECK(say(h, client, "/admin god on"));

    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> people{world};
    // Find the matching player.
    // Callback time O(1), space O(1).
    people.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.connection != 0) body = e;   // bots own no connection
    });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    const std::uint16_t holeType = content().mobIndex("fire_ant_hole");
    const std::uint16_t antType = content().mobIndex("soldier_fire_ant");
    const int broodSize = content().mob(holeType).ambush.count;
    CHECK(broodSize > 0);

    // Down well clear of the flower first.
    const Transform placed = world.get<Transform>(body);
    adminSpawnAt(client, "fire_ant_hole", "common", placed.position + Vec2{600, 0});
    Entity hole = NULL_ENTITY;
    // Check the expected hole.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        // The one just spawned: a bot elsewhere keeps the ambient holes of
        // its own map awake too.
        Query<MobTag, MobType, Transform> mobs{world};
        // Inspect each mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, MobType& type, Transform& at) {
            if (hole == NULL_ENTITY && type.configIndex == holeType && at.realm == placed.realm &&
                distance(at.position, placed.position + Vec2{600, 0}) < 200) {
                hole = e;
            }
        });
        return hole != NULL_ENTITY;
    }, 120));
    if (hole == NULL_ENTITY) { CHECK(false); return; }

    // Get the brood.
    // Callback time O(mobs), space O(1).
    const auto brood = [&] {
        std::vector<Entity> out;
        Query<MobTag, MobType, HoleTether> ants{world};
        ants.without<Dead>();
        // Collect matching ants.
        // Callback time O(1), space O(1) (amortized).
        ants.each([&](Entity e, MobTag&, MobType& type, HoleTether& tether) {
            if (type.configIndex == antType && tether.hole == hole) out.push_back(e);
        });
        return out;
    };
    h.step(30, {&client});
    CHECK(brood().empty());

    // Right under the flower: its body sits on the hole and its ring sweeps
    // through it every tick from here on. Out they come, all of them at once.
    world.get<Transform>(hole).position = world.get<Transform>(body).position;
    // Check whether the collection is empty.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !brood().empty(); }, 30));
    CHECK_EQ(static_cast<int>(brood().size()), broodSize);

    // The ring chews at it for two seconds and it never loses a point -- and
    // nothing more comes out of it.
    const double holeMax = world.get<Health>(hole).max;
    h.step(60, {&client});
    CHECK(world.isAlive(hole));
    if (!world.isAlive(hole)) return;
    CHECK_NEAR(world.get<Health>(hole).current, holeMax, 1e-9);
    CHECK(static_cast<int>(brood().size()) <= broodSize);

    // Every ant down to its last sliver, so the flower's own body and ring
    // finish them -- the ordinary kill path -- and the hole goes with the last.
    //
    // Back onto the hole first. Ten soldiers ramming a flower bounce it the
    // way gardn's do, and two seconds of it carries the flower hundreds of
    // units off the hole -- out past where a tethered soldier will follow it
    // before turning home, so the brood would never reach it.
    world.get<Transform>(body).position = world.get<Transform>(hole).position;
    world.get<Motion>(body).velocity = Vec2{0, 0};
    for (const Entity ant : brood()) world.get<Health>(ant).current = 0.01;
    // Check whether the entity was removed.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !world.isAlive(hole); }, 600));
    CHECK(brood().empty());
}

// Check that a termite mound leads into its own dungeon and falls when it is cleared.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_termite_mound_leads_into_its_own_dungeon_and_falls_when_it_is_cleared) {
    // The whole dungeon through the shipping loop: in by standing on the
    // mound, out by the copy's pad (beside the mound, not wherever the pad's
    // targetMap says), back in to the SAME copy, and the mound falling with
    // loot the moment the last thing inside dies -- then everyone carried out.
    //
    // The shipped mound has no pad any more -- clearing it is the only way
    // out, since "fix termites" (5ffec410) took the pad off its map -- but a
    // copy's own pad still leads out beside the nest it was entered through,
    // and that is half of what this walks. So it boots on the shipped world
    // with the pad the mound had until then put back, where it stood.
    // Adjust the test map before loading it.
    // Callback time O(items * bytes + items * log fields), space O(bytes).
    const std::string dir = stageShippedDataDir("termite-dungeon", "termite_mound", [](Json& map) {
        const int id = map["nextobjectid"].asInt(1);
        for (Json& layer : map["layers"].items()) {
            const Json& read = layer;
            if (read["name"].asString() != "teleporters") continue;
            // Drawn back in since: that pad is the one to walk.
            if (!read["objects"].items().empty()) return true;
            Json target = Json::object();
            target["name"] = Json("targetMap");
            target["type"] = Json("string");
            target["value"] = Json("jungle");
            Json pad = Json::object();
            pad["id"] = Json(id);
            pad["name"] = Json("");
            pad["type"] = Json("");
            pad["point"] = Json(true);
            pad["x"] = Json(1280);
            pad["y"] = Json(1280);
            pad["width"] = Json(0);
            pad["height"] = Json(0);
            pad["rotation"] = Json(0);
            pad["visible"] = Json(true);
            pad["properties"] = Json::array();
            pad["properties"].push(std::move(target));
            layer["objects"].push(std::move(pad));
            map["nextobjectid"] = Json(id + 1);
            return true;
        }
        return false;
    });
    CHECK(!dir.empty());
    if (dir.empty()) return;
    // Removed on every way out, and only after the server reading it is gone.
    struct Cleanup {
        std::string dir;
        // Clean up after the test.
        // Time O(bytes), space O(bytes).
        ~Cleanup() { removeDataDir(dir); }
    } cleanup{dir};
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-termite-dungeon", [](const std::string& path) {
        seedUser(path, "digger", "password7", true);
    }, dir);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "digger", "password7"));
    client.joinGame(1920, 1080, {}, "Digger");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    CHECK(say(h, client, "/admin god on"));

    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> people{world};
    // Find the matching player.
    // Callback time O(1), space O(1).
    people.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.connection != 0) body = e;
    });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    const Realm home = world.get<Transform>(body).realm;

    const std::uint16_t moundType = content().mobIndex("termite_mound");
    const std::uint16_t overmindType = content().mobIndex("termite_overmind");
    // Uncommon, not common: a common mob rolls each drop row on its own and
    // may leave nothing, and the loot is part of what is under test.
    adminSpawnAt(client, "termite_mound", "uncommon", world.get<Transform>(body).position + Vec2{600, 0});
    Entity mound = NULL_ENTITY;
    // Check the expected mound.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        Query<MobTag, MobType> mobs{world};
        // Check the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, MobType& type) {
            if (mound == NULL_ENTITY && type.configIndex == moundType) mound = e;
        });
        return mound != NULL_ENTITY;
    }, 120));
    if (mound == NULL_ENTITY) { CHECK(false); return; }
    const Vec2 moundAt = world.get<Transform>(mound).position;

    // Look up the realm.
    // Callback time O(1), space O(1).
    const auto realmOf = [&] { return world.get<Transform>(body).realm; };
    // Check for a copy.
    // Callback time O(1), space O(1).
    const auto isCopy = [&](Realm realm) {
        const MapData* map = h.server.worldMaps().forRealm(realm);
        return map != nullptr && map->templateId() == "termite_mound";
    };
    // Get the dwellers.
    // Callback time O(mobs), space O(1).
    const auto dwellers = [&](Realm realm, std::uint16_t onlyType = kInvalidIndex) {
        std::vector<Entity> out;
        Query<MobTag, MobType, Transform> mobs{world};
        mobs.without<Dead>();
        // Collect matching mobs.
        // Callback time O(1), space O(1) (amortized).
        mobs.each([&](Entity e, MobTag&, MobType& type, Transform& transform) {
            if (transform.realm != realm) return;
            if (onlyType != kInvalidIndex && type.configIndex != onlyType) return;
            out.push_back(e);
        });
        return out;
    };

    // In: stand on it.
    world.get<Transform>(body).position = moundAt;
    // Check whether the player entered a copy of the realm.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return isCopy(realmOf()); }, 120));
    const Realm inside = realmOf();
    if (!isCopy(inside)) return;
    // Check which realm the client sees.
    // Callback time O(1), space O(1).
    CHECK(client.view().realm() == inside || h.stepUntil({&client}, [&] {
        return client.view().realm() == inside;
    }, 30));
    CHECK_EQ(dwellers(inside, overmindType).size(), std::size_t(1));
    // 30 termites, ten of each kind, spread over the room rather than rolled
    // one by one:
    // thirty independent rolls over this map leave some pair within a body
    // width or two, an even spread keeps every one of them far apart.
    CHECK_EQ(dwellers(inside, content().mobIndex("worker_termite")).size(), std::size_t(10));
    CHECK_EQ(dwellers(inside, content().mobIndex("baby_termite")).size(), std::size_t(10));
    CHECK_EQ(dwellers(inside, content().mobIndex("soldier_termite")).size(), std::size_t(10));
    {
        std::vector<Vec2> at;
        for (const Entity mob : dwellers(inside)) {
            if (world.get<MobType>(mob).configIndex != overmindType) {
                at.push_back(world.get<Transform>(mob).position);
            }
        }
        double closest = 1e18;
        for (std::size_t i = 0; i < at.size(); ++i) {
            for (std::size_t j = i + 1; j < at.size(); ++j) closest = std::min(closest, distance(at[i], at[j]));
        }
        CHECK(closest > 400);
    }
    // A hit on one termite is shared with those connected to it (the
    // "psionic connection"), and a termite that only took a share is still
    // numbered: its damage event reaches the flower watching it.
    {
        const Vec2 at = world.get<Transform>(body).position;
        Entity struck = NULL_ENTITY;
        Entity onlyShared = NULL_ENTITY;
        for (const Entity mob : dwellers(inside, content().mobIndex("worker_termite"))) {
            if (struck == NULL_ENTITY) {
                struck = mob;
                world.get<Transform>(mob).position = at + Vec2{30, 0};
            } else if (onlyShared == NULL_ENTITY) {
                // Connected to the struck one (within 100 of it; more above
                // common) but on its far side, clear of the flower.
                onlyShared = mob;
                world.get<Transform>(mob).position = at + Vec2{30.0 + 90.0, 0};
            }
        }
        CHECK(onlyShared != NULL_ENTITY);
        if (onlyShared != NULL_ENTITY) {
            const double before = world.get<Health>(onlyShared).current;
            const std::uint32_t id = world.get<NetId>(onlyShared).value;
            bool numbered = false;
            // Check the events received by the client.
            // Callback time O(events), space O(1).
            CHECK(h.stepUntil({&client}, [&] {
                for (const ViewEvent& event : client.view().events()) {
                    if (event.kind == net::EventKind::Damage && event.netId == id) numbered = true;
                }
                return numbered;
            }, 40));
            CHECK(world.get<Health>(onlyShared).current < before);
        }
    }
    // The overmind is the one queen that lays nothing: three seconds later
    // the brood is still exactly what was put down.
    h.step(90, {&client});
    CHECK_EQ(dwellers(inside, content().mobIndex("soldier_termite")).size(), std::size_t(10));
    CHECK_EQ(dwellers(inside).size(), std::size_t(31));
    // The mound outside is unhurt and still there.
    CHECK(world.isAlive(mound) && !world.has<Dead>(mound));

    // Out by the pad, which puts the flower down beside the mound.
    const MapData* map = h.server.worldMaps().forRealm(inside);
    Vec2 pad;
    bool padFound = false;
    for (const MapElement& element : map->elements()) {
        if (element.kind != MapElementKind::Teleporter) continue;
        pad = element.centre();
        padFound = true;
    }
    CHECK(padFound);
    if (!padFound) return;
    h.step(160, {&client});   // past the arrival's pad lockout
    // Check the updated position.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        if (realmOf() == home) return true;
        world.get<Transform>(body).position = pad;
        return false;
    }, 200));
    const double rim = world.get<Body>(mound).radius;
    CHECK(distance(world.get<Transform>(body).position, moundAt) > rim);
    CHECK(distance(world.get<Transform>(body).position, moundAt) < rim + 400);

    // Back in: the same copy, with the same brood.
    h.step(160, {&client});
    // Check the updated position.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        if (isCopy(realmOf())) return true;
        world.get<Transform>(body).position = moundAt;
        return false;
    }, 200));
    CHECK(realmOf() == inside);

    // Everything the flower did in there was forwarded to the mound's ledger.
    // A fight from slivers is worth slivers, though, and the loot floor is 1%
    // of the mound -- so the ledger is handed a real fight's worth first.
    const double handedCredit = world.get<Health>(mound).max;
    world.get<Bounty>(mound).credit(body, handedCredit);
    double ledgerCredit = 0.0;

    // Clear it: every termite at a sliver and brought to the flower, so its
    // own body finishes them the ordinary way. Armour off too: this flower
    // carries no petals, and its bare body hits for less than a rare
    // overmind wears.
    // Check whether the entity was removed.
    // Callback time O(entities + contributors + mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        const Vec2 at = world.get<Transform>(body).position;
        for (const Entity mob : dwellers(inside)) {
            if (Armor* armor = world.tryGet<Armor>(mob)) armor->amount = 0.0;
            world.get<Health>(mob).current = std::min(world.get<Health>(mob).current, 0.01);
            world.get<Transform>(mob).position = at + Vec2{30, 0};
        }
        if (world.isAlive(mound)) {
            for (const Bounty::Share& share : world.get<Bounty>(mound).contributors()) {
                if (share.player == body) ledgerCredit = share.damage;
            }
        }
        return !world.isAlive(mound) || world.has<Dead>(mound);
    }, 900));
    // The flower's swings in there reached the mound's ledger on top.
    CHECK(ledgerCredit > handedCredit);

    // The uncommon mound fell offscreen. Its drops wait outside the dungeon
    // until the flower is carried back and walks over them.
    CHECK(h.stepUntil({&client}, [&] { return realmOf() == home; }, 300));
    CHECK(distance(world.get<Transform>(body).position, moundAt) < rim + 400);
    CHECK(dwellers(inside).empty());
    Entity dropped = NULL_ENTITY;
    Query<DropItem, Transform> drops{world};
    drops.each([&](Entity e, DropItem& item, Transform& transform) {
        if (transform.realm == home && distance(transform.position, moundAt) < 300 &&
            claimed(item.eligible, body, 0)) {
            CHECK(item.rarity <= Rarity::Super);
            CHECK(LootSystem::mayPickUp(item, body, 0));
            dropped = e;
        }
    });
    if (dropped == NULL_ENTITY) { CHECK(false); return; }
    const auto petal = world.get<DropItem>(dropped).configIndex;
    const auto tier = world.get<DropItem>(dropped).rarity;
    const auto before = client.profile().stackCount(petal, tier);
    world.get<Transform>(body).position = world.get<Transform>(dropped).position;
    CHECK(awaitProfile(h, client, [&](const Profile& profile) {
        return profile.stackCount(petal, tier) > before;
    }));
}

// Check that termites out in the open share a hit with the ones near them.
// Time O(setup + ticks * tickCost), space O(state).
TEST(termites_out_in_the_open_share_a_hit_with_the_ones_near_them) {
    // The psionic connection is distance and nothing else: three workers
    // spawned in the overworld, two of them 90 apart and the third 600 away,
    // and only the pair shares what the flower's body does to one of them --
    // as the flower's own hit, which is what provokes a neutral worker.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-termite-open", [](const std::string& path) {
        seedUser(path, "warden", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "warden", "password7"));
    client.joinGame(1920, 1080, {}, "Warden");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    CHECK(say(h, client, "/admin god on"));

    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> people{world};
    // Find the matching player.
    // Callback time O(1), space O(1).
    people.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.connection != 0) body = e;
    });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    const Vec2 at = world.get<Transform>(body).position;

    const std::uint16_t worker = content().mobIndex("worker_termite");
    for (int i = 0; i < 3; ++i) adminSpawnAt(client, "worker_termite", "common", at + Vec2{0, 900.0 + 50 * i});
    // Only the three spawned here: ant hell grows workers of its own.
    const Realm home = world.get<Transform>(body).realm;
    std::vector<Entity> workers;
    // Check whether the count matches.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        workers.clear();
        Query<MobTag, MobType, Transform> mobs{world};
        // Collect matching mobs.
        // Callback time O(1), space O(1) (amortized).
        mobs.each([&](Entity e, MobTag&, MobType& type, Transform& where) {
            if (type.configIndex != worker || where.realm != home) return;
            if ((where.position - (at + Vec2{0, 950})).length() > 400) return;
            workers.push_back(e);
        });
        return workers.size() == 3;
    }, 120));
    if (workers.size() != 3) return;
    for (const Entity e : workers) {
        CHECK(world.has<ColonyMember>(e));
        // Deep enough that the flower's body never finishes one mid-test.
        world.get<Health>(e).max = world.get<Health>(e).current = 1e6;
    }

    const Entity struck = workers[0];
    const Entity partner = workers[1];
    const Entity straggler = workers[2];
    const double partnerBefore = world.get<Health>(partner).current;
    const double stragglerBefore = world.get<Health>(straggler).current;
    // Check the updated health.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        const Vec2 flower = world.get<Transform>(body).position;
        world.get<Transform>(struck).position = flower + Vec2{30, 0};
        world.get<Transform>(partner).position = flower + Vec2{120, 0};
        world.get<Transform>(straggler).position = flower + Vec2{-600, 0};
        return world.get<Health>(partner).current < partnerBefore;
    }, 60));
    CHECK_NEAR(world.get<Health>(straggler).current, stragglerBefore, 1e-9);
    // The share is the flower's hit on the partner: on its ledger, and a
    // neutral worker turns on whoever hurt it.
    const Bounty& ledger = world.get<Bounty>(partner);
    CHECK_EQ(ledger.contributors().size(), std::size_t(1));
    if (!ledger.contributors().empty()) CHECK(ledger.contributors()[0].player == body);
    // Check the expected brain.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        const MobAi* brain = world.tryGet<MobAi>(partner);
        return brain != nullptr && brain->target == body;
    }, 10));
}

// Check that an apex pickup is announced with the kill lines credit.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_apex_pickup_is_announced_with_the_kill_lines_credit) {
    // Picking up an apex petal tells the server, crediting the collector the
    // way a boss kill credits its top dealer. An eternal is collected silently.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-apex-pickup", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> people{world};
    // Find the matching player.
    // Callback time O(1), space O(1).
    people.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.connection != 0) body = e;
    });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    const std::uint16_t rose = content().petalIndex("rose");
    // Look up the drop.
    // Callback time O(1), space O(1).
    const auto dropUnder = [&](Rarity rarity) {
        const Transform& at = world.get<Transform>(body);
        const Entity drop = world.create();
        world.add<DropTag>(drop);
        world.add<Transform>(drop, Transform{at.position, 0.0, at.realm});
        world.add<Body>(drop, Body{10.0, 1.0});
        DropItem item;
        item.configIndex = rose;
        item.rarity = rarity;
        world.add<DropItem>(drop, std::move(item));
        world.add<Lifetime>(drop, Lifetime{30.0});
        world.add<Replicated>(drop, Replicated{net::EntityKind::Drop, 0, rose, rarity, 0});
    };

    dropUnder(Rarity::Eternal);
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        return client.profile().stackCount(rose, Rarity::Eternal) == 1;
    }, 120));
    h.step(10, {&client});
    CHECK(!sawText(client, "has been collected by"));

    dropUnder(Rarity::Apex);
    // The petal's display name is the author's; the sentence around it is not.
    const std::string line = "<b style=\"color: #ff00ff;\">An Apex " + content().petal(rose).name +
                             " has been collected by "
                             "<span style=\"color: #00ff00;\">@boss</span> "
                             "[<span style=\"color: yellow;\">Boss</span>]!</b>";
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, line); }, 120));
}

// Check that a boss no player killed is still announced.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_boss_no_player_killed_is_still_announced) {
    // Nobody to credit -- a boss finished by poison with no flower behind it,
    // the same as one a mob killed -- still gets its line in chat, just
    // without the "by".
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-boss-uncredited", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    CHECK(say(h, client, "/admin spawn bee super"));
    CHECK(sawText(client, "Spawned super bee"));

    const std::uint16_t bee = content().mobIndex("bee");
    int poisoned = 0;
    std::vector<Entity> supers;
    Query<MobTag, MobType> mobs{h.server.world()};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity e, MobTag&, MobType& type) {
        if (type.configIndex == bee && type.rarity == Rarity::Super) supers.push_back(e);
    });
    for (Entity e : supers) {
        Afflictions* afflictions = h.server.world().tryGet<Afflictions>(e);
        if (afflictions == nullptr) {
            h.server.world().add<Afflictions>(e, Afflictions{});
            afflictions = h.server.world().tryGet<Afflictions>(e);
        }
        afflictions->poisonStacks.push_back({NULL_ENTITY, 1e12, 1e18});
        ++poisoned;
    }
    CHECK(poisoned > 0);

    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, "Super Bee has been defeated!"); },
                      120));
    CHECK(!sawText(client, "Super Bee has been defeated by"));
}

namespace {

/// Every super bee standing: the one the console made, and any the world
/// stocked while the test ran, so none of them dies under another name.
/// Get the super bees.
/// Time O(mobs + bytes), space O(bytes).
std::vector<Entity> superBees(World& world) {
    const std::uint16_t bee = content().mobIndex("bee");
    std::vector<Entity> supers;
    Query<MobTag, MobType> mobs{world};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity e, MobTag&, MobType& type) {
        if (type.configIndex == bee && type.rarity == Rarity::Super) supers.push_back(e);
    });
    return supers;
}

/// Poison from `source` heavy enough to finish `mob` on its next tick, landing
/// a sliver of `source`'s own on the ledger as it does.
/// Identify the source of the poison.
/// Time O(1), space O(1) (amortized).
void poisonFrom(World& world, Entity mob, Entity source) {
    if (!world.has<Afflictions>(mob)) world.add<Afflictions>(mob, Afflictions{});
    world.get<Afflictions>(mob).poisonStacks.push_back({source, 1e12, 1e18});
}

// Kill the flower.
// Time O(1), space O(1).
void killFlower(World& world, Entity body) {
    Health& health = world.get<Health>(body);
    health.invulnerableUntilMillis = 0;
    health.current = 0;
    world.add<Dead>(body, Dead{NULL_ENTITY});
}

const char* const kBossCreditedLine =
    "Super Bee has been defeated by <span style=\"color: #00ff00;\">@boss</span>";

} // namespace

// Check that a boss is credited to a top dealer who died and came back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_boss_is_credited_to_a_top_dealer_who_died_and_came_back) {
    // The ledger names a flower by its body, and the way back from the death
    // card is LeaveGame then JoinGame -- a new body. Whoever did most of the
    // damage before they died is still who the boss fell to; the line used to
    // go anonymous because it looked for the body that was gone.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-boss-credit-respawn", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    World& world = h.server.world();
    const Entity first = onlyPlayer(world);
    CHECK(first != NULL_ENTITY);
    if (first == NULL_ENTITY) return;

    CHECK(say(h, client, "/admin spawn bee super"));
    CHECK(sawText(client, "Spawned super bee"));
    const std::vector<Entity> supers = superBees(world);
    CHECK(!supers.empty());
    for (const Entity e : supers) world.get<Bounty>(e).credit(first, 1e15);

    killFlower(world, first);
    // Check whether the player has died.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.dead(); }, 60));
    client.leaveGame();
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    const Entity second = onlyPlayer(world);
    CHECK(second != NULL_ENTITY && second != first);
    if (second == NULL_ENTITY || second == first) return;
    // One person, one row: the old body's damage is the new body's now.
    for (const Entity e : supers) {
        const Bounty& bounty = world.get<Bounty>(e);
        CHECK(bounty.contributors().size() == 1);
        CHECK(!bounty.contributors().empty() && bounty.contributors().front().player == second);
    }

    // The new body finishes it with a sliver of its own; the old body's share
    // dwarfs it, so the line is only right if the two are the same person.
    for (const Entity e : supers) poisonFrom(world, e, second);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, kBossCreditedLine); }, 120));
    CHECK(!sawText(client, "Super Bee has been defeated!"));
}

// Check that a boss that falls while its top dealer is on the title screen is theirs.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_boss_finished_by_nobodys_blow_is_still_credited_to_its_top_dealer) {
    // The killing blow resolves to no living flower -- poison left ticking by
    // a flower that is gone, a stray petal -- yet a player did the damage.
    // The line used to go out with no name ("has been defeated!").
    Harness h("cmd-boss-credit-orphan-blow", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    World& world = h.server.world();
    const Entity body = onlyPlayer(world);
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    CHECK(say(h, client, "/admin spawn bee super"));
    CHECK(sawText(client, "Spawned super bee"));
    const std::vector<Entity> supers = superBees(world);
    CHECK(!supers.empty());
    for (const Entity e : supers) {
        world.get<Bounty>(e).credit(body, 1e15);
        poisonFrom(world, e, NULL_ENTITY);
    }
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, kBossCreditedLine); }, 120));
    CHECK(!sawText(client, "Super Bee has been defeated!"));
}

TEST(a_boss_that_falls_while_its_top_dealer_is_on_the_title_screen_is_theirs) {
    // Between the death card and the next join the top dealer has no body at
    // all. They have not left: a boss a squadmate finishes in those seconds is
    // still credited to them.
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-boss-credit-title", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "mate", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient mate;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, mate, "mate", "password7"));
    boss.joinGame(1920, 1080, {}, "Boss");
    mate.joinGame(1920, 1080, {}, "Mate");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &mate}, [&] {
        return boss.status() == NetClient::Status::Playing &&
               mate.status() == NetClient::Status::Playing;
    }, 200));

    World& world = h.server.world();
    const Entity bossBody = bodyNamed(world, "Boss");
    const Entity mateBody = bodyNamed(world, "Mate");
    CHECK(bossBody != NULL_ENTITY && mateBody != NULL_ENTITY);
    if (bossBody == NULL_ENTITY || mateBody == NULL_ENTITY) return;

    CHECK(say(h, boss, "/admin spawn bee super"));
    CHECK(sawText(boss, "Spawned super bee"));
    const std::vector<Entity> supers = superBees(world);
    CHECK(!supers.empty());
    for (const Entity e : supers) world.get<Bounty>(e).credit(bossBody, 1e15);

    killFlower(world, bossBody);
    // Check whether the player has died.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &mate}, [&] { return boss.dead(); }, 60));
    boss.leaveGame();
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &mate}, [&] {
        return boss.status() == NetClient::Status::LoggedIn;
    }));
    CHECK(!world.isAlive(bossBody));

    for (const Entity e : supers) poisonFrom(world, e, mateBody);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &mate}, [&] { return sawText(mate, kBossCreditedLine); }, 120));
    CHECK(!sawText(mate, "Super Bee has been defeated!"));
}

// Check that killall announces the bosses it removes.
// Time O(setup + ticks * tickCost), space O(state).
TEST(killall_announces_the_bosses_it_removes) {
    // killall removes mobs without killing them, so the death path never sees
    // them; it announces the bosses it clears itself, with nobody credited.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-killall-announce", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    CHECK(say(h, client, "/admin spawn bee super"));
    CHECK(sawText(client, "Spawned super bee"));
    CHECK(say(h, client, "/admin killall"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, "Super Bee has been defeated!"); },
                      120));
}

// Check that a dead summon is not announced.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dead_summon_is_not_announced) {
    // A flower's summon is not a boss: it was never announced on the way in,
    // and losing one says nothing in chat either, killer or no killer.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-summon-unannounced", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "boss", "password7"));
    client.joinGame(1920, 1080, {}, "Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> people{world};
    // Find the matching player.
    // Callback time O(1), space O(1).
    people.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.connection != 0) body = e;
    });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    CHECK(say(h, client, "/admin spawn bee super"));
    CHECK(sawText(client, "Spawned super bee"));

    const std::uint16_t bee = content().mobIndex("bee");
    std::vector<Entity> supers;
    Query<MobTag, MobType> mobs{world};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity e, MobTag&, MobType& type) {
        if (type.configIndex == bee && type.rarity == Rarity::Super) supers.push_back(e);
    });
    CHECK(!supers.empty());
    for (Entity e : supers) {
        world.add<Pet>(e, Pet{body, 0});
        Afflictions* afflictions = world.tryGet<Afflictions>(e);
        if (afflictions == nullptr) {
            world.add<Afflictions>(e, Afflictions{});
            afflictions = world.tryGet<Afflictions>(e);
        }
        afflictions->poisonStacks.push_back({NULL_ENTITY, 1e12, 1e18});
    }

    // Check the remaining live entities.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        for (Entity e : supers) {
            if (world.isAlive(e)) return false;
        }
        return true;
    }, 120));
    h.step(10, {&client});
    CHECK(!sawText(client, "Super Bee has been defeated"));
}

// Check that give all admin petals is self only and requires give permission.
// Time O(setup + ticks * tickCost), space O(state).
TEST(give_all_admin_petals_is_self_only_and_requires_give_permission) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-give-all-admin", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "visitor", "password7");
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    visitor.sendChat("/admin give all admin 3");
    h.step(3, {&boss, &visitor});
    for (std::size_t i = 0; i < content().petalCount(); ++i) {
        CHECK_EQ(visitor.profile().stackCount(i, Rarity::Admin), 0u);
    }
    boss.sendChat("/admin give all admin 3");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &visitor}, [&] {
        return sawText(boss, "Gave 3x every admin petal to yourself.");
    }));
    for (std::size_t i = 0; i < content().petalCount(); ++i) {
        CHECK_EQ(boss.profile().stackCount(i, Rarity::Admin), 3u);
        CHECK_EQ(visitor.profile().stackCount(i, Rarity::Admin), 0u);
    }
    const auto lentil = content().petalIndex("lentil");
    boss.setLoadoutSlot(0, lentil, Rarity::Admin);
    // Check the updated loadout.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss}, [&] {
        return boss.profile().loadout[0].rarity == Rarity::Admin;
    }));
    CHECK_EQ(boss.profile().stackCount(lentil, Rarity::Admin), 2u);
    boss.sendChat("/admin give boss lentil admin 2");
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss}, [&] {
        return boss.profile().stackCount(lentil, Rarity::Admin) == 4u;
    }));
}

// Check that give all rejects bad amounts and rarities without partial grants.
// Time O(setup + ticks * tickCost), space O(state).
TEST(give_all_rejects_bad_amounts_and_rarities_without_partial_grants) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-give-all-invalid", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    for (const char* command : {"/admin give all admin 0", "/admin give all admin -1",
                                "/admin give all admin 99999999999999999",
                                "/admin give all nope 2", "/admin give all admin"}) {
        boss.sendChat(command);
        h.step(3, {&boss});
    }
    for (std::size_t i = 0; i < content().petalCount(); ++i) {
        CHECK_EQ(boss.profile().stackCount(i, Rarity::Admin), 0u);
    }
}

// Check that give all can target online and offline accounts.
// Time O(setup + ticks * tickCost), space O(state).
TEST(give_all_can_target_online_and_offline_accounts) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-give-all-target", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "visitor", "password7");
        seedUser(path, "absent", "password7");
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    boss.sendChat("/admin give all admin 2 visitor");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &visitor}, [&] {
        return sawText(boss, "Gave 2x every admin petal to visitor.");
    }));
    for (std::size_t i = 0; i < content().petalCount(); ++i) {
        CHECK_EQ(visitor.profile().stackCount(i, Rarity::Admin), 2u);
        CHECK_EQ(boss.profile().stackCount(i, Rarity::Admin), 0u);
    }
    boss.sendChat("/admin give all rare 4 absent");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &visitor}, [&] {
        return sawText(boss, "Gave 4x every rare petal to absent.");
    }));
    const Account* account = h.server.database().findUser("absent");
    CHECK(account != nullptr);
    if (account == nullptr) return;
    const PlayerRecord* record = h.server.database().findProgress(account->id);
    CHECK(record != nullptr);
    if (record == nullptr) return;
    for (std::size_t i = 0; i < content().petalCount(); ++i) {
        CHECK_EQ(record->itemCount(Rarity::Rare, "petal_" + content().petal(i).id), 4);
    }
    boss.sendChat("/admin give all admin 2 nobody");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return sawText(boss, "not found"); }));
    for (std::size_t i = 0; i < content().petalCount(); ++i) {
        CHECK_EQ(boss.profile().stackCount(i, Rarity::Admin), 0u);
    }
}

// Check that give all excludes multiple petals without removing owned copies.
// Time O(setup + ticks * tickCost), space O(state).
TEST(give_all_excludes_multiple_petals_without_removing_owned_copies) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-give-exclude", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    const auto basic = content().petalIndex("basic");
    const auto rose = content().petalIndex("rose");
    const auto lentil = content().petalIndex("lentil");
    boss.sendChat("/admin give boss basic admin 2");
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss}, [&] { return boss.profile().stackCount(basic, Rarity::Admin) == 2; }));
    boss.sendChat("/admin give all admin 3 --exclude BASIC,rose basic");
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss}, [&] { return boss.profile().stackCount(lentil, Rarity::Admin) == 3; }));
    for (std::size_t i = 0; i < content().petalCount(); ++i) {
        CHECK_EQ(boss.profile().stackCount(i, Rarity::Admin), i == basic ? 2u : i == rose ? 0u : 3u);
    }
}

// Check that give all exclusions support online and offline targets.
// Time O(setup + ticks * tickCost), space O(state).
TEST(give_all_exclusions_support_online_and_offline_targets) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-give-exclude-target", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "visitor", "password7");
        seedUser(path, "absent", "password7");
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    const auto basic = content().petalIndex("basic");
    const auto rose = content().petalIndex("rose");
    const auto lentil = content().petalIndex("lentil");
    boss.sendChat("/admin give all admin 4 visitor --exclude basic rose");
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return visitor.profile().stackCount(lentil, Rarity::Admin) == 4; }));
    CHECK_EQ(visitor.profile().stackCount(basic, Rarity::Admin), 0u);
    CHECK_EQ(visitor.profile().stackCount(rose, Rarity::Admin), 0u);
    boss.sendChat("/admin give all admin 5 absent --exclude basic,rose");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss}, [&] { return sawText(boss, "to absent."); }));
    const auto* account = h.server.database().findUser("absent");
    CHECK(account != nullptr);
    if (account == nullptr) return;
    const auto* record = h.server.database().findProgress(account->id);
    CHECK(record != nullptr);
    if (record == nullptr) return;
    CHECK_EQ(record->itemCount(Rarity::Admin, "petal_basic"), 0);
    CHECK_EQ(record->itemCount(Rarity::Admin, "petal_rose"), 0);
    CHECK_EQ(record->itemCount(Rarity::Admin, "petal_lentil"), 5);
}

// Check that give all invalid exclusions refuse the entire grant.
// Time O(setup + ticks * tickCost), space O(state).
TEST(give_all_invalid_exclusions_refuse_the_entire_grant) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-give-exclude-invalid", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    for (const char* command : {"/admin give all admin 2 --exclude",
         "/admin give all admin 2 --exclude rose nope", "/admin give all admin 2 --exclude rose,",
         "/admin give all admin 2 boss --wrong basic"}) {
        CHECK(say(h, boss, command));
        for (std::size_t i = 0; i < content().petalCount(); ++i) {
            CHECK_EQ(boss.profile().stackCount(i, Rarity::Admin), 0u);
        }
    }
}

// Check that restarting selected biomes is atomic and preserves players and other biomes.
// Time O(setup + ticks * tickCost), space O(state).
TEST(restarting_selected_biomes_is_atomic_and_preserves_players_and_other_biomes) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("restart-biomes", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "visitor", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    boss.joinGame(1000, 800);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return boss.status() == NetClient::Status::Playing; }));
    Session* session = GameServerPeer::sessionOf(h.server, "boss");
    if (!session) { CHECK(false); return; }
    const Entity player = session->entity;
    Realm garden = Realm::Overworld, desert = Realm::Overworld, other = Realm::Overworld;
    for (const auto& map : h.server.worldMaps().maps()) {
        if (map.id() == "garden") garden = map.realm();
        if (map.id() == "desert") desert = map.realm();
        if (map.id() == "ocean") other = map.realm();
    }
    CHECK(garden != desert);
    CHECK(other != garden);
    World& world = h.server.world();
    // Look up the mob.
    // Callback time O(1), space O(1).
    const auto mob = [&](Realm realm) {
        const Entity e = world.create();
        world.add<Transform>(e, Transform{{1000, 1000}, 0, realm});
        world.add<MobTag>(e);
        return e;
    };
    const Entity a = mob(garden), b = mob(desert), c = mob(other);
    const Entity pet = mob(garden);
    world.add<Pet>(pet);
    const auto progress = playerRecordJson(*h.server.database().findProgress(session->userId)).dump();
    CHECK(say(h, visitor, "/admin restart garden"));
    CHECK(world.isAlive(a));
    CHECK(say(h, boss, "/admin restart garden not_a_biome"));
    CHECK(sawText(boss, "Unknown biome:"));
    CHECK(world.isAlive(a)); // No partial restart on a misspelling.
    CHECK(world.isAlive(b));
    CHECK(say(h, boss, "/admin restart garden,desert"));
    CHECK(sawText(boss, "Restarted biome(s):"));
    CHECK(!world.isAlive(a));
    CHECK(!world.isAlive(b));
    CHECK(world.isAlive(c));
    CHECK(world.isAlive(pet));
    CHECK(world.isAlive(player));
    CHECK_EQ(playerRecordJson(*h.server.database().findProgress(session->userId)).dump(), progress);
    const Entity a2 = mob(garden), b2 = mob(desert);
    CHECK(say(h, boss, "/admin restart garden desert"));
    CHECK(!world.isAlive(a2));
    CHECK(!world.isAlive(b2));
    CHECK(say(h, boss, "/admin restart status"));
    CHECK(sawText(boss, "No restart scheduled."));
    CHECK_EQ(h.server.exitCode(), 0);
}

// Check that admin give XP updates live and offline totals and accepts negative amounts.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_give_xp_updates_live_and_offline_totals_and_accepts_negative_amounts) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-give-xp", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "visitor", "password7");
        seedUser(path, "absent", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    visitor.joinGame(1000, 800, {}, "Visitor");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return visitor.status() == NetClient::Status::Playing; }));
    Session* target = GameServerPeer::sessionOf(h.server, "visitor");
    CHECK(target != nullptr);
    if (!target) return;
    World& world = h.server.world();
    world.get<Health>(target->entity).invulnerableUntilMillis = INFINITY;
    auto& live = world.get<PlayerProgress>(target->entity);
    live.totalXp = 1234; // Earned since the last account save.
    live.level = levelFromTotalXp(1234).level;
    CHECK(say(h, boss, "/admin give_xp 1000 visitor"));
    CHECK_EQ(world.get<PlayerProgress>(target->entity).totalXp, 2234.0);
    CHECK_EQ(world.get<PlayerProgress>(target->entity).level, levelFromTotalXp(2234).level);
    CHECK_EQ(h.server.database().findProgress(target->userId)->totalXp, 2234.0);
    CHECK(say(h, boss, "/admin give_xp -500 visitor"));
    CHECK_EQ(world.get<PlayerProgress>(target->entity).totalXp, 1734.0);
    CHECK(say(h, boss, "/admin give_xp -1e12 visitor"));
    CHECK_EQ(world.get<PlayerProgress>(target->entity).totalXp, 0.0);
    CHECK_EQ(world.get<PlayerProgress>(target->entity).level, 1);
    CHECK(say(h, boss, "/admin give_xp 1e20 absent"));
    const std::string absent = h.server.database().findUser("absent")->id;
    for (const char* amount : {"0", "1.5", "nan", "inf", "1e309", "1", "-1", "5junk"}) {
        h.step(20, {&boss, &visitor}); // Respect the existing console token bucket.
        CHECK(say(h, boss, "/admin give_xp " + std::string(amount) + " absent"));
        CHECK_EQ(h.server.database().findProgress(absent)->totalXp, 1e20);
    }
    CHECK(say(h, boss, "/admin give_xp -1e20 absent"));
    CHECK_EQ(h.server.database().findProgress(absent)->totalXp, 0.0);
    CHECK(say(h, boss, "/admin give_xp 1e308 absent"));
    CHECK_EQ(h.server.database().findProgress(absent)->totalXp, 1e308);
    CHECK(say(h, boss, "/admin give_xp 1e308 absent"));
    CHECK_EQ(h.server.database().findProgress(absent)->totalXp, 1e308);
    CHECK(say(h, boss, "/admin give_xp -1e308 absent"));
    CHECK_EQ(h.server.database().findProgress(absent)->totalXp, 0.0);
    CHECK(say(h, boss, "/admin give_xp 1000"));
    const std::string owner = h.server.database().findUser("boss")->id;
    CHECK_EQ(h.server.database().findProgress(owner)->totalXp, 1000.0);
    h.server.persistAll();
    Database saved;
    std::string error;
    CHECK(saved.load(h.dbPath, error));
    CHECK_EQ(saved.findProgress(target->userId)->totalXp, 0.0);
    CHECK_EQ(saved.findProgress(owner)->totalXp, 1000.0);
}

// Check that admin give XP uses existing give permissions and separate maze track.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_give_xp_uses_existing_give_permissions_and_separate_maze_track) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-give-xp-rights", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "lower", "password7", true, 3);
        seedUser(path, "visitor", "password7");
        seedUser(path, "owner", "password7", true, kOwnerAdminTier);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, lower, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, lower, "lower", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    const std::string own = h.server.database().findUser("lower")->id;
    const std::string other = h.server.database().findUser("visitor")->id;
    CHECK(say(h, lower, "/admin give_xp 1000"));
    CHECK_EQ(h.server.database().findProgress(own)->totalXp, 1000.0);
    CHECK(say(h, lower, "/admin give_xp 1000 visitor"));
    CHECK_EQ(h.server.database().findProgress(other)->totalXp, 0.0);
    CHECK(say(h, visitor, "/admin give_xp 1000"));
    CHECK_EQ(h.server.database().findProgress(other)->totalXp, 0.0);
    CHECK(say(h, boss, "/admin grant_admin visitor 3"));
    CHECK(say(h, visitor, "/admin give_xp 1000"));
    CHECK_EQ(h.server.database().findProgress(other)->totalXp, 0.0);
    CHECK(say(h, boss, "/admin give_xp 200 owner"));
    CHECK(say(h, boss, "/admin give_xp -50 owner"));
    CHECK_EQ(h.server.database().findProgress(h.server.database().findUser("owner")->id)->totalXp, 200.0);
    CHECK(say(h, boss, "/admin give_xp 200 visitor"));
    visitor.joinGame(1000, 800, {}, "Visitor");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return visitor.status() == NetClient::Status::Playing; }));
    Session* target = GameServerPeer::sessionOf(h.server, "visitor");
    CHECK(target != nullptr);
    if (!target) return;
    World& world = h.server.world();
    world.get<Health>(target->entity).invulnerableUntilMillis = INFINITY;
    target->realm = Realm::Maze;
    world.get<Transform>(target->entity).realm = Realm::Maze;
    world.get<PlayerProgress>(target->entity).totalXp = 75;
    CHECK(say(h, boss, "/admin give_xp 25 visitor"));
    CHECK_EQ(h.server.database().findProgress(other)->totalXp, 200.0);
    CHECK_EQ(h.server.database().findProgress(other)->mazeTotalXp, 100.0);
    CHECK_EQ(world.get<PlayerProgress>(target->entity).totalXp, 100.0);
    target->arena = std::make_unique<PlayerRecord>();
    CHECK(say(h, boss, "/admin give_xp 25 visitor"));
    CHECK_EQ(h.server.database().findProgress(other)->mazeTotalXp, 100.0);
    target->arena.reset();
}

// Check that hosted arenan admin entry invitation return and inventory preservation.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_arena_admin_entry_invitation_return_and_inventory_preservation) {
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("hosted-arena-access", [](const std::string& path) {
        seedUser(path,"boss","password7",true);
        seedUser(path,"visitor","password7");
        seedStack(path,"visitor","petal_rose",Rarity::Rare,7);
    },dataDir(),0);
    if(!h.ready){CHECK(false);return;}
    NetClient boss,visitor;
    const std::vector<NetClient*> all{&boss,&visitor};
    CHECK(loginAs(h,boss,"boss","password7"));
    CHECK(loginAs(h,visitor,"visitor","password7"));
    visitor.joinGame(1000,800,kAdminArenaSpawnChoice,"Visitor");
    h.step(10,all);
    CHECK(visitor.status()!=NetClient::Status::Playing);
    boss.joinGame(1000,800,kAdminArenaSpawnChoice,"Boss");
    visitor.joinGame(1000,800,{},"Visitor");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all,[&]{return boss.status()==NetClient::Status::Playing && visitor.status()==NetClient::Status::Playing;}));
    Session* host=GameServerPeer::sessionOf(h.server,"boss");
    Session* guest=GameServerPeer::sessionOf(h.server,"visitor");
    if(!host||!guest){CHECK(false);return;}
    // Hel is too large for the arena, so it defaults to the first map that fits.
    const int gardenWidth = h.server.terrain().tileCols(Realm::Overworld);
    CHECK(host->realm==kAdminArenaRealm);
    CHECK(guest->realm!=kAdminArenaRealm);
    CHECK_EQ(h.server.terrain().tileCols(kAdminArenaRealm),gardenWidth);
    CHECK_EQ(h.server.terrain().adminArena.floor,adminArenaTheme("garden"));
    CHECK_EQ(h.server.terrain().adminArena.wall,std::uint8_t(0));
    const Realm oldRealm=guest->realm;
    const auto oldBag=h.server.database().findProgress(guest->userId)->inventory.dump();
    CHECK(say(h,boss,"/admin arena bring all"));
    // Check which realm the client sees.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all,[&]{return visitor.view().realm()==kAdminArenaRealm;}));
    // The guest must see the same map as the host.
    CHECK_EQ(h.server.terrain().adminArena.base,std::string("garden"));
    CHECK_EQ(visitor.terrain().tileCols(kAdminArenaRealm),gardenWidth);
    CHECK_EQ(visitor.terrain().adminArena.base,std::string("garden"));
    CHECK(h.server.terrain().collisionShapeCellCount(kAdminArenaRealm)>0);
    CHECK(guest->adminArenaAdmitted);
    CHECK(guest->realm==kAdminArenaRealm);
    int ambient = 0;
    Query<MobTag,Transform> mobs{h.server.world()};
    // Count matching mobs.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity, MobTag&, Transform& at){ if(at.realm==kAdminArenaRealm) ++ambient; });
    CHECK_EQ(ambient,0);
    h.server.world().get<Health>(guest->entity).current=0;
    h.server.world().add<Dead>(guest->entity);
    h.step(2,all);
    visitor.requestRespawn();
    // Check the updated world state.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all,[&]{return !h.server.world().has<Dead>(guest->entity); }));
    CHECK(guest->realm==kAdminArenaRealm);
    CHECK(!h.server.world().get<Faction>(guest->entity).friendlyFireEnabled);
    CHECK(say(h,boss,"/admin arena pvp on"));
    CHECK(h.server.world().get<Faction>(guest->entity).friendlyFireEnabled);
    // Already-equipped petals must follow a PvP toggle in both directions.
    // Check the kit.
    // Callback time O(petals), space O(1).
    auto checkKit = [&](bool enabled) {
        Query<PetalInstance,Faction> kit{h.server.world()};
        // Check each kit against the expected state.
        // Callback time O(1), space O(1).
        kit.each([&](Entity, PetalInstance& petal, Faction& side) {
            if (petal.owner == guest->entity) CHECK_EQ(side.friendlyFireEnabled,enabled);
        });
    };
    checkKit(true);
    CHECK(say(h,boss,"/admin arena pvp off"));
    checkKit(false);
    CHECK(say(h,boss,"/admin arena pvp on"));
    checkKit(true);
    CHECK(say(h,visitor,"/admin arena empty 8"));
    CHECK_EQ(h.server.terrain().tileCols(kAdminArenaRealm),gardenWidth);
    // Even a dead guest can be returned; respawning follows the restored choice.
    h.server.world().get<Health>(guest->entity).current=0;
    h.server.world().add<Dead>(guest->entity);
    h.step(2,all);
    CHECK(say(h,boss,"/admin arena return all"));
    CHECK(guest->realm==oldRealm);
    CHECK(!guest->adminArenaAdmitted);
    checkKit(false);
    CHECK(!h.server.world().get<Faction>(guest->entity).friendlyFireEnabled);
    CHECK_EQ(h.server.database().findProgress(guest->userId)->inventory.dump(),oldBag);
}

// Check that hosted arena build validation themes and restart persistence.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_arena_build_validation_themes_and_restart_persistence) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("hosted-arena-build",[](const std::string& path){seedUser(path,"boss","password7",true);},dataDir(),0);
    if(!h.ready){CHECK(false);return;}
    NetClient boss;
    CHECK(loginAs(h,boss,"boss","password7"));
    CHECK(say(h,boss,"/admin arena empty 12"));
    CHECK_EQ(h.server.terrain().tileCols(kAdminArenaRealm),12);
    CHECK(h.server.terrain().atTile(0,5,kAdminArenaRealm)==Tile::Solid);
    CHECK(say(h,boss,"/admin arena build 2 2 3 2 wall"));
    CHECK(h.server.terrain().atTile(2,2,kAdminArenaRealm)==Tile::Solid);
    CHECK(h.server.terrain().atTile(5,2,kAdminArenaRealm)==Tile::Open);
    CHECK(say(h,boss,"/admin arena build 1 1 10 10 wall"));
    CHECK(h.server.terrain().atTile(5,2,kAdminArenaRealm)==Tile::Open);
    CHECK(say(h,boss,"/admin arena empty 99999999999999999999"));
    CHECK_EQ(h.server.terrain().tileCols(kAdminArenaRealm),12);
    CHECK(say(h,boss,"/admin arena wall desert"));
    CHECK(say(h,boss,"/admin arena floor garden"));
    CHECK_EQ(h.server.terrain().adminArena.wall,std::uint8_t(2));
    CHECK_EQ(h.server.terrain().adminArena.floor,std::uint8_t(0));
    h.server.persistAll();
    Database db;
    std::string error;
    CHECK(db.load(h.dbPath,error));
    const Json configuration=db.storedTable("adminArena");
    // Create the test account.
    // Callback time O(T), space O(S) (including seedUser() and load()).
    Harness restarted("hosted-arena-restored",[&](const std::string& path){
        seedUser(path,"boss","password7",true);
        Database fresh; std::string e; CHECK(fresh.load(path,e));
        fresh.rawTable("adminArena")=configuration; fresh.markDirty(); CHECK(fresh.save());
    },dataDir(),0);
    CHECK(restarted.ready);
    if(restarted.ready){
        CHECK_EQ(restarted.server.terrain().tileCols(kAdminArenaRealm),12);
        CHECK(restarted.server.terrain().atTile(2,2,kAdminArenaRealm)==Tile::Solid);
        CHECK_EQ(restarted.server.terrain().adminArena.wall,std::uint8_t(2));
        CHECK_EQ(restarted.server.terrain().adminArena.floor,std::uint8_t(0));
    }
}

// Check that hosted arena transfers keep maze progress separate.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_arena_transfers_keep_maze_progress_separate) {
    // Create the test accounts.
    // Callback time O(T), space O(S) (including seedUser() and load()).
    Harness h("hosted-arena-maze",[](const std::string& path){
        seedUser(path,"boss","password7",true); seedUser(path,"visitor","password7");
        Database db; std::string e; CHECK(db.load(path,e));
        auto& record=db.progress(db.findUser("visitor")->id);
        record.totalXp=5678; record.mazeTotalXp=1234; db.markDirty(); CHECK(db.save());
    },dataDir(),0);
    if(!h.ready){CHECK(false);return;}
    NetClient boss,visitor;
    CHECK(loginAs(h,boss,"boss","password7")); CHECK(loginAs(h,visitor,"visitor","password7"));
    visitor.joinGame(1000,800,kMazeSpawnChoice,"Visitor");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss,&visitor},[&]{return visitor.status()==NetClient::Status::Playing;}));
    Session* guest=GameServerPeer::sessionOf(h.server,"visitor");
    if(!guest){CHECK(false);return;}
    CHECK(say(h,boss,"/admin arena bring visitor"));
    CHECK(guest->realm==kAdminArenaRealm);
    CHECK_EQ(h.server.world().get<PlayerProgress>(guest->entity).totalXp,5678.0);
    CHECK(say(h,boss,"/admin arena return visitor"));
    CHECK(guest->realm==Realm::Maze);
    CHECK_EQ(h.server.world().get<PlayerProgress>(guest->entity).totalXp,1234.0);
    CHECK_EQ(h.server.database().findProgress(guest->userId)->totalXp,5678.0);
    CHECK_EQ(h.server.database().findProgress(guest->userId)->mazeTotalXp,1234.0);
}

// Check that chat cooldown is shared by global whispers and admin announcements.
// Time O(setup + ticks * tickCost), space O(state).
TEST(chat_cooldown_is_shared_by_global_whispers_and_admin_announcements) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("chat-shared-cooldown",[](const std::string& path){seedUser(path,"alice","password7",true);seedUser(path,"bob","password7");},dataDir(),0);
    CHECK(h.ready);if(!h.ready)return;NetClient alice,bob;
    CHECK(loginAs(h,alice,"alice","password7"));CHECK(loginAs(h,bob,"bob","password7"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    alice.sendChat("first message");CHECK(h.stepUntil({&alice,&bob},[&]{return sawText(bob,"first message");}));
    alice.sendChat("/w bob second message");alice.sendChat("/admin announce third message");
    h.step(4,{&alice,&bob});CHECK(!sawText(bob,"second message"));CHECK(!sawText(bob,"third message"));
    CHECK(sawText(alice,"Wait 0.5 seconds between messages."));
    h.step(16,{&alice,&bob});alice.sendChat("/w bob after cooldown");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&alice,&bob},[&]{return sawText(bob,"after cooldown");}));
}

// Check that a flower inside a folder counts toward the computer in biome.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_inside_a_folder_counts_toward_the_computer_in_biome) {
    // A folder is a room inside the computer, as a termite mound's dungeon is
    // one inside the jungle: /biome must not list "folder" as a biome of its
    // own beside the computer it is in.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-biome-folder", [](const std::string& path) {
        seedUser(path, "inside", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "inside", "password7"));
    client.joinGame(1280, 720, {}, "Inside");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    const std::vector<Realm> folders = h.server.worldMaps().copiesOf("folder");
    CHECK(!folders.empty());
    if (folders.empty()) return;
    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> people{world};
    // Find the matching player.
    // Callback time O(1), space O(1).
    people.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.connection != 0) body = e;
    });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    world.get<Transform>(body).realm = folders.back();

    CHECK(say(h, client, "/biome"));
    // Bots are counted too and stand in every biome, so the computer need
    // not be the busiest -- but it is listed, and the folder is not.
    CHECK(sawText(client, "<br/>Computer: "));
    CHECK(!sawText(client, "folder"));
    CHECK(!sawText(client, "Folder"));
}

// Check that a squad invite raises the card and joining takes it down.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_squad_invite_raises_the_card_and_joining_takes_it_down) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-squad-card", [](const std::string& path) {
        seedUser(path, "lead", "password7");
        seedUser(path, "mate", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient lead;
    NetClient mate;
    CHECK(loginAs(h, lead, "lead", "password7"));
    CHECK(loginAs(h, mate, "mate", "password7"));

    CHECK(say(h, lead, "/squad-create"));
    CHECK(say(h, lead, "/squad-invite mate"));
    // Check for the pending squad invitation.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&lead, &mate}, [&] { return mate.squadInvite().waiting; }));
    CHECK(mate.squadInvite().fromUsername == "lead");
    CHECK(mate.squadInvite().expiresAtMillis > 0);

    // The card's Join button sends exactly this.
    CHECK(say(h, mate, "/squad-accept"));
    // Check whether the squad state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&lead, &mate}, [&] { return mate.squad().inSquad; }));
    CHECK(!mate.squadInvite().waiting);
}

// Check that players online counts signed in people.
// Time O(setup + ticks * tickCost), space O(state).
TEST(players_online_counts_signed_in_people) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-players-online", [](const std::string& path) {
        seedUser(path, "one", "password7");
        seedUser(path, "two", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient one;
    NetClient two;
    CHECK(loginAs(h, one, "one", "password7"));
    CHECK(loginAs(h, two, "two", "password7"));
    // One in a world, one still on the title screen.
    one.joinGame(1000, 800, {}, "One");
    // Check whether the local player has entered the world.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&one, &two}, [&] { return one.selfPlaced(); }));
    CHECK(say(h, one, "/players-online"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&one, &two}, [&] {
        return sawText(one, "Players online: <b>2</b> (in game: <b>1</b>, on title screen: "
                            "<b>1</b>)");
    }));
}

// Check that a worn compass holds still and then points its clients needle at an apex.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_worn_compass_holds_still_and_then_points_its_clients_needle_at_an_apex) {
    // The whole path a compass's needle takes: the server aims it, the
    // snapshot carries it, and the client's own view is what gets drawn.
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-compass-needle", [](const std::string& path) {
        seedUser(path, "seeker", "password7", true);
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "seeker", "password7"));
    client.joinGame(1920, 1080, {}, "Seeker");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));
    CHECK(say(h, client, "/admin god on"));

    const std::uint16_t compass = content().petalIndex("compass");
    CHECK(compass != kInvalidIndex);
    if (compass == kInvalidIndex) return;
    CHECK(say(h, client, "/admin give seeker compass common 1"));
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.profile().stackCount(compass, Rarity::Common) > 0; }));
    client.setLoadoutSlot(0, compass, Rarity::Common);

    // Get the needle.
    // Callback time O(entities), space O(1).
    const auto needle = [&]() -> const RemoteEntity* {
        const std::uint32_t self = client.view().self().netId;
        for (const auto& entry : client.view().entities()) {
            const RemoteEntity& e = entry.second;
            if (e.kind == net::EntityKind::Petal && e.typeIndex == compass && e.ownerNetId == self) {
                return &e;
            }
        }
        return nullptr;
    };
    // Check the expected needle.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return needle() != nullptr; }, 300));
    if (needle() == nullptr) return;

    // Whatever else the realm holds, an apex is something only this test puts
    // there -- so for now the needle has nothing to find, and holds still
    // (user's rule, 2026-12-02; it used to spin).
    h.step(20, {&client});
    double turned = 0.0;
    double last = needle()->targetAngle;
    for (int i = 0; i < 30; ++i) {
        h.step(1, {&client});
        if (needle() == nullptr) break;
        turned += std::abs(wrapAngle(needle()->targetAngle - last));
        last = needle()->targetAngle;
    }
    CHECK(turned < 0.05);

    // An admin's apex is refused while the biome's clock is cooling, and every
    // clock is dealt within one apex cooldown of the first pass.
    h.clock += kApexSpawnCooldownMaxMillis;
    h.step(1, {&client});
    const Vec2 self = client.view().self().position;
    const Vec2 apexAt = self + Vec2{1200.0, 0.0};
    adminSpawnAt(client, "square", "apex", apexAt);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, "Spawned apex square"); }));
    // The jump can cost the compass a hit; it is the needle once it is back.
    // Check the expected needle.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return needle() != nullptr; }, 300));
    h.step(40, {&client});
    if (needle() == nullptr) { CHECK(false); return; }
    const RemoteEntity& n = *needle();
    const double bearing = (apexAt - n.position).angle();
    CHECK(std::abs(wrapAngle(n.targetAngle - bearing)) < 0.25);
}

// Check that an admin takes petals from the bag then the bar.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_admin_takes_petals_from_the_bag_then_the_bar) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("admin-take", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "visitor", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    boss.joinGame(1000, 800, {}, "Boss");
    visitor.joinGame(1000, 800, {}, "Visitor");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] {
        return boss.status() == NetClient::Status::Playing &&
               visitor.status() == NetClient::Status::Playing;
    }));
    const std::string id = h.server.database().findUser("visitor")->id;
    // Check the contents of the bag.
    // Callback time O(bytes + log fields), space O(bytes).
    const auto bag = [&](Rarity rarity) {
        const PlayerRecord* record = h.server.database().findProgress(id);
        return record != nullptr ? record->itemCount(rarity, "petal_rose") : 0;
    };
    CHECK(say(h, boss, "/admin give visitor rose legendary 5"));
    CHECK(say(h, boss, "/admin give visitor rose rare 2"));
    CHECK_EQ(bag(Rarity::Legendary), 5);

    std::uint64_t mark = boss.chatSequence();
    CHECK(say(h, boss, "/admin take visitor rose legendary 3"));
    CHECK(sawTextSince(boss, mark, "Took 3x legendary rose from visitor."));
    CHECK_EQ(bag(Rarity::Legendary), 2);

    mark = boss.chatSequence();
    CHECK(say(h, boss, "/admin take visitor rose all all"));
    CHECK(sawTextSince(boss, mark, "Took 2x rare, 2x legendary rose from visitor."));
    CHECK_EQ(bag(Rarity::Legendary), 0);
    CHECK_EQ(bag(Rarity::Rare), 0);

    mark = boss.chatSequence();
    CHECK(say(h, boss, "/admin take visitor rose legendary"));
    CHECK(sawTextSince(boss, mark, "visitor has no rose at legendary to take."));

    // Worn petals come off the bar once the bag is empty.
    // Get the worn.
    // Callback time O(slots + bytes), space O(1).
    const auto worn = [&] {
        int n = 0;
        for (const auto& slot : h.server.database().findProgress(id)->loadout) {
            if (slot && slot->petalType == "rose" && slot->rarity == Rarity::Epic) ++n;
        }
        return n;
    };
    CHECK(say(h, boss, "/admin give visitor rose epic 2"));
    visitor.setLoadoutSlot(0, content().petalIndex("rose"), Rarity::Epic);
    // Check the expected worn.
    // Callback time O(slots + bytes), space O(1).
    CHECK(h.stepUntil({&boss, &visitor}, [&] { return worn() == 1; }));
    CHECK_EQ(bag(Rarity::Epic), 1);
    mark = boss.chatSequence();
    CHECK(say(h, boss, "/admin take visitor rose epic 2"));
    CHECK(sawTextSince(boss, mark, "Took 2x epic rose from visitor."));
    CHECK_EQ(bag(Rarity::Epic), 0);
    CHECK_EQ(worn(), 0);

    // A player is told the command does not exist.
    mark = visitor.chatSequence();
    visitor.sendChat("/admin take boss rose legendary");
    h.step(8, {&boss, &visitor});
    CHECK(sawTextSince(visitor, mark, "Command does not exist."));
}

// Check that only the owner wipes an IP hash and never one holding an admin.
// Time O(setup + ticks * tickCost), space O(state).
TEST(only_the_owner_wipes_an_ip_hash_and_never_one_holding_an_admin) {
    const std::string spam(24, 'a');
    const std::string shared(24, 'b');
    // Create the test accounts.
    // Callback time O(log fields + T), space O(S).
    Harness h("cmd-wipe-ip", [&](const std::string& path) {
        seedUser(path, "owner", "password7", true, kOwnerAdminTier);
        seedUser(path, "one", "password7", true, 1);
        Database db;
        std::string error;
        db.load(path, error);
        db.setPasswordCost(4);
        db.createUser("spamone", "password7", spam);
        db.createUser("spamtwo", "password7", spam);
        db.createUser("bystander", "password7");
        db.createUser("sharer", "password7", shared);
        CreateResult helper = db.createUser("helper", "password7", shared);
        helper.account->admin = true;
        helper.account->adminTier = 3;
        // A guild the wiped account leads, with somebody left in it.
        Json guild = Json::object();
        guild["name"] = "SPAMS";
        guild["displayName"] = "Spams";
        guild["leaderUsername"] = "spamone";
        Json members = Json::array();
        members.push(Json("spamone"));
        members.push(Json("bystander"));
        guild["memberUsernames"] = std::move(members);
        db.rawTable("guilds")["SPAMS"] = std::move(guild);
        db.markDirty();
        db.save();
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient owner, one, spammer;
    CHECK(loginAs(h, owner, "owner", "password7"));
    CHECK(loginAs(h, one, "one", "password7"));
    CHECK(loginAs(h, spammer, "spamtwo", "password7"));
    std::vector<NetClient*> all{&owner, &one, &spammer};
    // Check whether the entry exists.
    // Callback time O(bytes), space O(bytes).
    const auto exists = [&](const char* name) {
        return std::as_const(h.server.database()).findUser(name) != nullptr;
    };

    // Tier 1 is not enough.
    auto mark = one.chatSequence();
    CHECK(say(h, one, "/admin wipe_ip spamone --confirm"));
    CHECK(sawTextSince(one, mark, "Only the server owner can wipe"));
    CHECK(exists("spamone"));

    // An address that made an admin's account is refused whole.
    mark = owner.chatSequence();
    CHECK(say(h, owner, "/admin wipe_ip sharer --confirm"));
    CHECK(sawTextSince(owner, mark, "1 is an admin account: helper (tier 3). Nothing was deleted."));
    CHECK(exists("sharer"));
    CHECK(exists("helper"));

    // A name stands for its hash, and lists before it deletes.
    mark = owner.chatSequence();
    CHECK(say(h, owner, "/admin wipe_ip spamone"));
    CHECK(sawTextSince(owner, mark, "made 2 accounts: spamone, spamtwo. 1 of them online now."));
    CHECK(sawTextSince(owner, mark, "/admin wipe_ip " + spam + " --confirm"));
    CHECK(exists("spamone"));

    mark = owner.chatSequence();
    CHECK(say(h, owner, "/admin wipe_ip " + spam + " --confirm"));
    CHECK(sawTextSince(owner, mark, "Deleted 2 accounts made from ip hash " + spam));
    CHECK(sawTextSince(owner, mark, "Signed out 1 connection"));
    CHECK(!exists("spamone"));
    CHECK(!exists("spamtwo"));
    CHECK(exists("bystander"));
    CHECK(exists("sharer"));

    // The guild is the bystander's now, and the freed name has no seat in it.
    const Json& guilds = h.server.database().storedTable("guilds");
    CHECK(guilds.contains("SPAMS"));
    CHECK_EQ(guilds["SPAMS"]["leaderUsername"].asString(), std::string("bystander"));
    CHECK_EQ(guilds["SPAMS"]["memberUsernames"].size(), std::size_t{1});

    mark = owner.chatSequence();
    CHECK(say(h, owner, "/admin wipe_ip " + spam));
    CHECK(sawTextSince(owner, mark, "No accounts were made from ip hash " + spam + "."));
    h.step(4, all);
}

// Check that universal here uses authoritative position and preserves bypass cooldown.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_here_uses_authoritative_position_and_preserves_bypass_cooldown) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-universal-here", [](const std::string& path) {
        seedUser(path,"boss","password7",true);
        seedUser(path,"visitor","password7");
    }, dataDir(),0);
    CHECK(h.ready);if(!h.ready)return;
    NetClient boss,visitor;
    CHECK(loginAs(h,boss,"boss","password7"));
    CHECK(loginAs(h,visitor,"visitor","password7"));
    CHECK(say(h,visitor,"/admin universal here bee"));
    CHECK(sawText(visitor,"Command does not exist."));
    auto* session=GameServerPeer::sessionOf(h.server,"boss");
    CHECK(session);if(!session)return;
    CHECK(GameServerPeer::universalCommand(h.server,*session,"here bee").find("Join a biome")!=std::string::npos);
    CHECK(h.server.database().storedTable("universalSpawn").isNull());
    boss.joinGame(1000,800,{},"Boss");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss},[&]{return boss.status()==NetClient::Status::Playing;}));
    session=GameServerPeer::sessionOf(h.server,"boss");
    World& w=h.server.world();
    const auto at=w.get<Transform>(session->entity);
    CHECK(GameServerPeer::universalCommand(h.server,*session,"here bee").empty());
    const auto state=h.server.database().storedTable("universalSpawn");
    CHECK(state["placed"].asBool());CHECK(state["here"].asBool());
    CHECK(GameServerPeer::universalCommand(h.server,*session,"here bee").find("cooldown")!=std::string::npos);
    CHECK(GameServerPeer::universalCommand(h.server,*session,"bypass here Soldier Ant").empty());
    CHECK_EQ(h.server.database().storedTable("universalSpawn").dump(),state.dump());
    int roots=0;
    // Count matching entities.
    // Callback time O(1), space O(1).
    Query<UniversalBoss,Transform>{w}.each([&](Entity,UniversalBoss&,Transform& t){
        ++roots;CHECK_EQ(t.realm,at.realm);CHECK_NEAR(distance(t.position,at.position),0,1e-8);
    });
    CHECK_EQ(roots,2);
    CHECK_EQ(h.server.database().storedTable("notifications").size(),std::size_t(2));
}

TEST(mod_invis_hides_a_moderator_from_players_and_mobs_until_typed_again) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("cmd-mod-invis", [](const std::string& path) {
        seedUser(path, "boss", "password7", true);
        seedUser(path, "sneak", "password7");
        seedUser(path, "watcher", "password7");
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient boss, sneak, watcher;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, sneak, "sneak", "password7"));
    CHECK(loginAs(h, watcher, "watcher", "password7"));
    CHECK(say(h, boss, "/admin grant_mod sneak"));
    const std::vector<NetClient*> all{&boss, &sneak, &watcher};
    boss.joinGame(1000, 800, {}, "Boss");
    sneak.joinGame(1000, 800, {}, "Sneak");
    watcher.joinGame(1000, 800, {}, "Watcher");
    // Check whether everyone is placed in the world.
    // Callback time O(clients), space O(1).
    CHECK(h.stepUntil(all, [&] {
        for (NetClient* c : all)
            if (c->status() != NetClient::Status::Playing || !c->selfPlaced()) return false;
        return true;
    }));
    World& world = h.server.world();
    const Entity body = GameServerPeer::bodyOf(h.server, "sneak");
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    // Everyone stands on the moderator, so only the flag can keep them apart.
    for (const char* name : {"boss", "watcher"}) {
        const Entity other = GameServerPeer::bodyOf(h.server, name);
        world.get<Transform>(other) = world.get<Transform>(body);
        world.get<Transform>(other).position += Vec2{30.0, 0.0};
    }
    const std::uint32_t net = world.get<NetId>(body).value;
    CHECK(h.stepUntil(all, [&] { return watcher.view().entities().count(net) == 1; }));

    // A player is told there is no such command.
    CHECK(say(h, watcher, "/mod invis"));
    CHECK(sawText(watcher, "Command does not exist."));

    CHECK(say(h, sneak, "/mod invis"));
    CHECK(sawText(sneak, "You are invisible."));
    CHECK(h.stepUntil(all, [&] { return watcher.view().entities().count(net) == 0; }));
    h.step(10, all);
    CHECK_EQ(watcher.view().entities().count(net), std::size_t{0});
    // Staff, and the moderator, still see the flower, marked to draw faded.
    CHECK_EQ(boss.view().entities().count(net), std::size_t{1});
    CHECK_EQ(sneak.view().entities().count(net), std::size_t{1});
    if (boss.view().entities().count(net) == 1)
        CHECK((boss.view().entities().at(net).equipFlags & EquipModInvisible) != 0);
    // Burrowed in every way that counts: nothing touches it, no petals out.
    CHECK(world.get<Afflictions>(body).modInvisible);
    CHECK(CombatSystem::burrowed(world, body));
    CHECK((world.get<PlayerVisuals>(body).equipFlags & EquipUnderground) == 0);
    CHECK(world.get<Loadout>(body).spawned.empty() ||
          [&] {
              for (const Entity petal : world.get<Loadout>(body).spawned)
                  if (petal != NULL_ENTITY && world.isAlive(petal)) return false;
              return true;
          }());
    Entity mob = NULL_ENTITY;
    // Find any mob.
    // Callback time O(1), space O(1).
    Query<MobTag>{world}.each([&](Entity e, MobTag&) {
        if (mob == NULL_ENTITY) mob = e;
    });
    if (mob != NULL_ENTITY) CHECK(!CombatSystem::canDamage(world, mob, body));

    // Typed again, it is off: seen by everyone, and mortal.
    CHECK(say(h, sneak, "/mod invis"));
    CHECK(sawText(sneak, "You are visible again."));
    CHECK(h.stepUntil(all, [&] { return watcher.view().entities().count(net) == 1; }));
    CHECK(!world.get<Afflictions>(body).modInvisible);
    CHECK(!CombatSystem::burrowed(world, body));
}
