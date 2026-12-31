// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "client/net_client.h"
#include "client/interpolation.h"
#include "server/db.h"
#include "server/game_server.h"
#include "server/systems/mob_ai.h"
#include "server/systems/petals.h"
#include "server/systems/spawning.h"
#include "server_harness.h"
#include "shared/ecs/components/replication.h"
#include "shared/game/config.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

using namespace flix;

// These tests answer "is it still a multiplayer game": a real server object,
// real sockets on loopback, real clients speaking the real protocol.
// Everything below the socket is the shipping code path.

namespace {

using flix::testsupport::connectClient;
using flix::testsupport::Harness;
using flix::testsupport::onlyPlayer;
using flix::testsupport::playersVisibleTo;
using flix::testsupport::sawText;
using flix::testsupport::seedUser;

} // namespace

// Check that a client connects registers and joins.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_client_connects_registers_and_joins) {
    Harness h("join");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));

    client.requestRegister("alice", "hunter2!");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    CHECK(!client.sessionToken().empty());
    CHECK_EQ(client.profile().username, std::string("alice"));

    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    // Rendering uses this local copy, so it must be byte-for-byte the server
    // terrain that movement and collisions are using.
    CHECK(std::equal(client.terrain().tiles(),
                     client.terrain().tiles() + client.terrain().tileCount(),
                     h.server.terrain().tiles()));

    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.view().self().netId != 0; }));
    CHECK(client.view().self().maxHealth > 0);
    CHECK(client.view().self().health > 0);
    CHECK_EQ(client.view().self().level, 1);
}

// Check that a wrong password is refused and a right one is not.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_wrong_password_is_refused_and_a_right_one_is_not) {
    Harness h("auth");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestRegister("bob", "correct-horse");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));

    NetClient wrong;
    CHECK(connectClient(h, wrong));
    wrong.authAnswered = false;
    wrong.requestLogin("bob", "wrong");
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&wrong}, [&] { return wrong.authAnswered; }));
    CHECK_EQ(static_cast<int>(wrong.authStatus), static_cast<int>(net::AuthStatus::BadCredentials));
    CHECK(wrong.status() != NetClient::Status::LoggedIn);

    NetClient right;
    CHECK(connectClient(h, right));
    right.authAnswered = false;
    right.requestLogin("bob", "correct-horse");
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&right}, [&] { return right.authAnswered; }));
    CHECK_EQ(static_cast<int>(right.authStatus), static_cast<int>(net::AuthStatus::Ok));
}

// Check that a refused registration says which rule it broke.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_refused_registration_says_which_rule_it_broke) {
    // Every refusal createUser made used to reach the client as UsernameTaken,
    // which App::updateLogin reads as "that account exists, log in instead" --
    // so a malformed name sent an auto-login off to sign in to an account that
    // was never made. Worse, registration ran two validators that disagreed:
    // a hyphenated name or a seven-character password got past the first and
    // was refused by the second, as "taken".
    Harness h("register-refusals");
    if (!h.ready) { CHECK(false); return; }

    // Get the answer.
    // Callback time O(T), space O(S) (including connectClient() and requestRegister()).
    const auto answer = [&](const std::string& name, const std::string& password) {
        NetClient client;
        CHECK(connectClient(h, client));
        client.authAnswered = false;
        client.requestRegister(name, password);
        // Check whether the server replied to the sign-in request.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&client}, [&] { return client.authAnswered; }));
        CHECK(client.status() != NetClient::Status::LoggedIn);
        CHECK(!client.authMessage.empty());
        return static_cast<int>(client.authStatus);
    };
    const int usernameInvalid = static_cast<int>(net::AuthStatus::UsernameInvalid);
    const int passwordInvalid = static_cast<int>(net::AuthStatus::PasswordInvalid);

    CHECK_EQ(answer("my-name", "password7"), usernameInvalid);
    CHECK_EQ(answer("_under", "password7"), usernameInvalid);
    CHECK_EQ(answer("7seven", "password7"), usernameInvalid);
    CHECK_EQ(answer("seventeen_letters", "password7"), usernameInvalid);
    CHECK_EQ(answer("BigDick", "password7"), usernameInvalid);
    CHECK_EQ(answer("hasty", "seven77"), passwordInvalid);
    CHECK_EQ(answer("verbose", std::string(73, 'x')), passwordInvalid);
    for (const char* refused : {"my-name", "_under", "7seven", "seventeen_letters", "BigDick",
                                "hasty", "verbose"}) {
        CHECK(h.server.database().findUser(refused) == nullptr);
    }

    // A name that IS taken still says so, in any case.
    NetClient first;
    CHECK(loginNew(h, first, "claimed", "password7"));
    CHECK_EQ(answer("Claimed", "password7"), static_cast<int>(net::AuthStatus::UsernameTaken));
}

// Check that an account made under an older rule still signs in.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_account_made_under_an_older_rule_still_signs_in) {
    // The rules are asked at registration and nowhere else. An account made
    // before they tightened -- a hyphen, a leading digit, twenty characters, a
    // six-character password -- is a real account with a real owner, and
    // login must still let them in.
    const std::string name = "9-lives-of-a-flowers";
    const std::string password = "abc123";
    // Prepare the test database.
    // Callback time O(bytes + rounds + passwordBytes), space O(bytes).
    Harness h("register-legacy", [&](const std::string& path) {
        const std::string hash = crypto::bcryptHash(password, crypto::kBcryptMinCost);
        flix::testsupport::writeText(
            path, "{\"users\": {\"" + name + "\": {\"id\": \"u-legacy\", \"username\": \"" + name +
                      "\", \"password\": \"" + hash + "\"}}, \"players\": {\"u-legacy\": {}}}");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.authAnswered = false;
    client.requestLogin(name, password);
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.authAnswered; }));
    CHECK_EQ(static_cast<int>(client.authStatus), static_cast<int>(net::AuthStatus::Ok));
    CHECK_EQ(client.profile().username, name);
}

// Check that a changed password replaces the old one.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_changed_password_replaces_the_old_one) {
    Harness h("changepw");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "changer", "first-password"));

    client.requestChangePassword("first-password", "second-password");
    // Check whether the password request has a result.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.passwordOutcome().pending; }));
    CHECK(client.passwordOutcome().ok);
    // The session that asked survives it. A change-password answer is not an
    // auth answer, and must not put this client back on the login form.
    CHECK(client.status() == NetClient::Status::LoggedIn);

    NetClient stale;
    CHECK(connectClient(h, stale));
    stale.authAnswered = false;
    stale.requestLogin("changer", "first-password");
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&stale}, [&] { return stale.authAnswered; }));
    CHECK_EQ(static_cast<int>(stale.authStatus), static_cast<int>(net::AuthStatus::BadCredentials));

    NetClient fresh;
    CHECK(connectClient(h, fresh));
    fresh.authAnswered = false;
    fresh.requestLogin("changer", "second-password");
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&fresh}, [&] { return fresh.authAnswered; }));
    CHECK_EQ(static_cast<int>(fresh.authStatus), static_cast<int>(net::AuthStatus::Ok));
}

// Check that an admins password cannot be changed at any tier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_admins_password_cannot_be_changed_at_any_tier) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("changepw-admin", [](const std::string& path) {
        seedUser(path, "boss", "password7", true, 1);
        seedUser(path, "low", "password7", true, 4);
    });
    if (!h.ready) { CHECK(false); return; }

    for (const char* name : {"boss", "low"}) {
        NetClient client;
        CHECK(loginAs(h, client, name, "password7"));
        client.requestChangePassword("password7", "a-new-password8");
        // Check whether the password request has a result.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&client}, [&] { return client.passwordOutcome().pending; }));
        CHECK(!client.passwordOutcome().ok);
        CHECK_EQ(client.passwordOutcome().message, std::string("Admin passwords cannot be changed."));
        CHECK(!client.sessionTokenRenewed);

        // The old one still opens the account, and the new one does not.
        NetClient again;
        CHECK(loginAs(h, again, name, "password7"));
        NetClient wrong;
        CHECK(connectClient(h, wrong));
        wrong.authAnswered = false;
        wrong.requestLogin(name, "a-new-password8");
        // Check whether the server replied to the sign-in request.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&wrong}, [&] { return wrong.authAnswered; }));
        CHECK_EQ(static_cast<int>(wrong.authStatus),
                 static_cast<int>(net::AuthStatus::BadCredentials));
    }
}

// Check that a change password needs the current one.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_change_password_needs_the_current_one) {
    Harness h("changepw-wrong");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "guard", "right-password"));

    client.requestChangePassword("not-the-password", "brand-new-password");
    // Check whether the password request has a result.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.passwordOutcome().pending; }));
    CHECK(!client.passwordOutcome().ok);
    CHECK(!client.passwordOutcome().message.empty());

    // Nothing moved: an account whose owner mistyped is not half-changed, and
    // the token it was holding is not revoked either.
    CHECK(!client.sessionTokenRenewed);
    NetClient again;
    CHECK(connectClient(h, again));
    again.authAnswered = false;
    again.requestLogin("guard", "right-password");
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&again}, [&] { return again.authAnswered; }));
    CHECK_EQ(static_cast<int>(again.authStatus), static_cast<int>(net::AuthStatus::Ok));
}

// Check that a new password the rules refuse never reaches the account.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_new_password_the_rules_refuse_never_reaches_the_account) {
    Harness h("changepw-rules");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "hasty", "long-enough-password"));

    // Under Database::validPassword's eight characters. The client's own form
    // catches this first; the server is what makes it true.
    client.requestChangePassword("long-enough-password", "short");
    // Check whether the password request has a result.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.passwordOutcome().pending; }));
    CHECK(!client.passwordOutcome().ok);
    CHECK(!client.passwordOutcome().message.empty());

    NetClient again;
    CHECK(connectClient(h, again));
    again.authAnswered = false;
    again.requestLogin("hasty", "long-enough-password");
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&again}, [&] { return again.authAnswered; }));
    CHECK_EQ(static_cast<int>(again.authStatus), static_cast<int>(net::AuthStatus::Ok));
}

// Check that changing a password revokes the tokens it replaces.
// Time O(setup + ticks * tickCost), space O(state).
TEST(changing_a_password_revokes_the_tokens_it_replaces) {
    Harness h("changepw-tokens");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "rotator", "old-password1"));
    const std::string before = client.sessionToken();
    CHECK(!before.empty());

    client.requestChangePassword("old-password1", "new-password2");
    // Check whether the password request has a result.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.passwordOutcome().pending; }));
    CHECK(client.passwordOutcome().ok);

    // This client is holding a REPLACEMENT, not the token the change revoked.
    const std::string after = client.sessionToken();
    CHECK(!after.empty());
    CHECK(after != before);
    CHECK(client.sessionTokenRenewed);

    // A token minted before the change resumes nothing, which is most of the
    // point: a session somebody else was holding is what a password change is
    // meant to end, and thirty days is how long it would otherwise outlive it.
    NetClient stolen;
    CHECK(connectClient(h, stolen));
    stolen.authAnswered = false;
    stolen.resumeSession(before);
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&stolen}, [&] { return stolen.authAnswered; }));
    CHECK_EQ(static_cast<int>(stolen.authStatus),
             static_cast<int>(net::AuthStatus::SessionExpired));

    // And the replacement is a real session, not a string that merely differs.
    NetClient resumed;
    CHECK(connectClient(h, resumed));
    resumed.authAnswered = false;
    resumed.resumeSession(after);
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&resumed}, [&] { return resumed.authAnswered; }));
    CHECK_EQ(static_cast<int>(resumed.authStatus), static_cast<int>(net::AuthStatus::Ok));
}

// Check that a content mismatch is reported rather than misparsed.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_content_mismatch_is_reported_rather_than_misparsed) {
    Harness h("proto");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    // Content the server does not have. The handshake must reject it outright
    // instead of letting the two sides disagree about every stat all session.
    client.contentHash = 0xDEADBEEF;
    CHECK(client.connect("127.0.0.1", h.port));
    // Check whether the client is in a failed state.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Failed; }));
    CHECK(!client.lastError().empty());
}

// Check that a refused handshake is not redialled.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_refused_handshake_is_not_redialled) {
    Harness h("proto-noretry");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    client.contentHash = 0xDEADBEEF;
    CHECK(client.connect("127.0.0.1", h.port));
    // Check whether the client is in a failed state.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Failed; }));

    // A server that refuses this build refuses it every time, so nothing
    // redials. What has to change is the build, which is what the flag says.
    CHECK(!client.reconnecting());
    CHECK(client.staleBuild);
}

// Check that a client redials a server that restarted.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_client_redials_a_server_that_restarted) {
    // Set up the test database.
    // Callback time O(T), space O(S) (including load() and createUser()).
    const auto seed = [](const std::string& path) {
        Database db;
        std::string error;
        db.load(path, error);
        db.setPasswordCost(4);
        db.createUser("returner", "password7");
        db.markDirty();
        db.save();
    };

    NetClient client;
    std::uint16_t port = 0;
    {
        Harness first("restart-a", seed);
        if (!first.ready) { CHECK(false); return; }
        port = first.port;
        CHECK(connectClient(first, client));
        client.requestLogin("returner", "password7");
        CHECK(first.stepUntil({&client},
                              // Check whether the client is signed in.
                              // Callback time O(1), space O(1).
                              [&] { return client.status() == NetClient::Status::LoggedIn; }));
    }
    // The server process is gone -- which is exactly what a restart looks like
    // from here.
    for (int i = 0; i < 200 && client.status() != NetClient::Status::Failed; ++i) {
        client.poll(1);
    }
    CHECK(client.status() == NetClient::Status::Failed);
    CHECK(client.reconnecting());
    CHECK(!client.reconnected);

    // The reconnect must reach the same address even if another test
    // freed a lower port while the first server was running.
    Harness second("restart-b", seed, flix::testsupport::dataDir(), -1,
                   // Prepare the test database.
                   // Callback time O(1), space O(1).
                   [port](ServerConfig& config) { config.port = port; });
    if (!second.ready) { CHECK(false); return; }
    CHECK(second.port == port);

    // The backoff starts at a second of real time, so the budget is real time
    // too, not ticks -- a step costs next to nothing once nothing is in
    // flight, and 2000 of them no longer outlast one backoff. Five seconds
    // covers two or three attempts.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool back = false;
    while (!back && std::chrono::steady_clock::now() < deadline) {
        second.step(1, {&client});
        back = client.status() == NetClient::Status::Ready ||
               client.status() == NetClient::Status::LoggedIn;
        if (!back) ::usleep(1000);
    }
    CHECK(back);
    CHECK(client.reconnected);

    // And the socket is genuinely usable again, not merely open: the account
    // goes back in over it.
    //
    // With a password rather than the token this client is still holding.
    // Sessions live in the database, and these two harnesses own separate
    // files -- on a real restart the same inventory.json comes back up and the
    // token resumes, which is what App::onReconnected presents.
    client.requestLogin("returner", "password7");
    CHECK(second.stepUntil({&client},
                           // Check whether the client is signed in.
                           // Callback time O(1), space O(1).
                           [&] { return client.status() == NetClient::Status::LoggedIn; }));
}

// Check that two players see each other move.
// Time O(setup + ticks * tickCost), space O(state).
TEST(two_players_see_each_other_move) {
    Harness h("twoplayers");
    if (!h.ready) { CHECK(false); return; }

    NetClient alice, bob;
    CHECK(connectClient(h, alice));
    CHECK(connectClient(h, bob));

    alice.requestRegister("alice", "password1");
    bob.requestRegister("bob", "password2");
    // Check whether both clients are signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return alice.status() == NetClient::Status::LoggedIn &&
               bob.status() == NetClient::Status::LoggedIn;
    }));

    // The nameplate carries the flower's name, not the account's, so the two
    // bodies are told apart below by the name sent here.
    alice.joinGame(1280, 720, {}, "alice");
    bob.joinGame(1280, 720, {}, "bob");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return alice.status() == NetClient::Status::Playing &&
               bob.status() == NetClient::Status::Playing;
    }));

    // Stand them next to each other. Spawns are scattered across the map's
    // beginner zone, which is thousands of units wide -- far enough apart that
    // whether two arrivals can see one another is a coin toss, and this test is
    // about replication, not about where the map puts people.
    World& world = h.server.world();
    Entity bobBody = NULL_ENTITY;
    Vec2 aliceAt{};
    Query<PlayerTag, PlayerAccount, Transform> bodies{world};
    // Find the player by account.
    // Callback time O(1), space O(1).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account, Transform& transform) {
        if (account.username == "alice") aliceAt = transform.position;
        else if (account.username == "bob") bobBody = e;
    });
    CHECK(bobBody != NULL_ENTITY);
    if (bobBody != NULL_ENTITY) world.get<Transform>(bobBody).position = aliceAt + Vec2{60, 0};

    // And clear the ground in front of them. The door is a single tile inside
    // the garden's common band, which the band fill stocked before anyone
    // arrived, and a mob standing (or wandering) in Alice's lane shoves her
    // sideways as she runs through it -- a real collision, not a replication
    // fault, and not what this test measures.
    std::vector<Entity> bystanders;
    Query<MobTag, Transform> mobs{world};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity e, MobTag&, Transform& transform) {
        if (distanceSq(transform.position, aliceAt) < 4000.0 * 4000.0) bystanders.push_back(e);
    });
    for (Entity e : bystanders) world.destroy(e);

    // Check the player state.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return playersVisibleTo(alice) >= 2 && playersVisibleTo(bob) >= 2;
    }));

    // Find Alice's body in Bob's view, drive Alice, and confirm Bob sees the
    // movement. That is the whole multiplayer contract in one assertion.
    const std::uint32_t aliceNetId = alice.view().self().netId;
    CHECK(aliceNetId != 0);
    CHECK(bob.view().entities().count(aliceNetId) == 1);
    const Vec2 before = bob.view().entities().at(aliceNetId).targetPosition;

    net::InputFrame input;
    input.moveAngle = 0;          // straight along +x
    input.moveStrength = 1.0;
    for (int i = 0; i < 40; ++i) {
        input.sequence = static_cast<std::uint32_t>(i + 1);
        alice.sendInput(input);
        h.step(1, {&alice, &bob});
    }

    CHECK(bob.view().entities().count(aliceNetId) == 1);
    const Vec2 after = bob.view().entities().at(aliceNetId).targetPosition;
    // Forty ticks at full speed is well over a second of running; less than a
    // hundred units means input is not reaching the simulation.
    CHECK(after.x - before.x > 100.0);
    CHECK_NEAR(after.y, before.y, 60.0);
}

// Check that chat reaches the other player.
// Time O(setup + ticks * tickCost), space O(state).
TEST(chat_reaches_the_other_player) {
    Harness h("chat");
    if (!h.ready) { CHECK(false); return; }

    NetClient alice, bob;
    CHECK(connectClient(h, alice));
    CHECK(connectClient(h, bob));
    alice.requestRegister("alice", "password1");
    bob.requestRegister("bob", "password2");
    // Check whether both clients are signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return alice.status() == NetClient::Status::LoggedIn &&
               bob.status() == NetClient::Status::LoggedIn;
    }));

    const std::size_t before = bob.chat().size();
    alice.sendChat("hello bob");
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] { return bob.chat().size() > before; }));

    bool found = false;
    for (const ChatLine& line : bob.chat()) {
        if (line.text == "hello bob" && line.author == "alice") found = true;
    }
    CHECK(found);
}

// Check that chat images from unlisted hosts never reach the other player.
// Time O(setup + ticks * tickCost), space O(state).
TEST(chat_images_from_unlisted_hosts_never_reach_the_other_player) {
    Harness h("chat-images");
    if (!h.ready) { CHECK(false); return; }

    NetClient alice, bob;
    CHECK(connectClient(h, alice));
    CHECK(connectClient(h, bob));
    alice.requestRegister("alice", "password1");
    bob.requestRegister("bob", "password2");
    // Check whether both clients are signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return alice.status() == NetClient::Status::LoggedIn &&
               bob.status() == NetClient::Status::LoggedIn;
    }));

    // Text and a listed picture survive; the unlisted one is cut, and only
    // the sender hears why.
    alice.sendChat("look <img src=\"https://evil.example/a.png\"> and "
                   "<img src=\"https://media.tenor.com/b.gif\">");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&alice, &bob}, [&] { return sawText(bob, "look"); }));
    CHECK(sawText(bob, "media.tenor.com/b.gif"));
    CHECK(!sawText(bob, "evil.example"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&alice, &bob}, [&] { return sawText(alice, "known image host"); }));
    CHECK(!sawText(bob, "known image host"));

    // A line that was nothing but a blocked picture is not sent at all.
    const std::size_t before = bob.chat().size();
    alice.sendChat("<img src=\"https://evil.example/c.png\">");
    h.step(16, {&alice, &bob}); // Respect the cooldown after the last delivered line.
    alice.sendChat("after");
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&alice, &bob}, [&] { return sawText(bob, "after"); }));
    CHECK_EQ(bob.chat().size(), before + 1);
}

// Check that a new session opens on the conversation already in progress.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_new_session_opens_on_the_conversation_already_in_progress) {
    // A client that has just loaded sits on the title screen with an empty
    // transcript unless the server hands it what was said before it arrived.
    Harness h("chat-backlog", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(connectClient(h, alice));
    alice.requestRegister("alice", "password1");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::LoggedIn; }));
    alice.sendChat("said before carol came");
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return !alice.chat().empty(); }));

    NetClient carol;
    CHECK(connectClient(h, carol));
    carol.requestRegister("carol", "password3");
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &carol}, [&] { return !carol.chat().empty(); }));
    h.step(16, {&alice, &carol}); // Separate delivered chat lines by the server cooldown.
    alice.sendChat("said after");
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &carol}, [&] { return carol.chat().size() >= 2; }));

    // Once each, backlog first: the replay and the live stream meet exactly.
    // Count the matches.
    // Callback time O(items * bytes), space O(1).
    const auto count = [&](const std::string& text) {
        return std::count_if(carol.chat().begin(), carol.chat().end(),
                             // Read the latest chat result.
                             // Callback time O(bytes), space O(1).
                             [&](const ChatLine& line) { return line.text == text; });
    };
    CHECK_EQ(count("said before carol came"), 1);
    CHECK_EQ(count("said after"), 1);
    if (carol.chat().size() >= 2) {
        CHECK_EQ(carol.chat()[0].text, std::string("said before carol came"));
        CHECK_EQ(carol.chat()[0].author, std::string("alice"));
        CHECK_EQ(carol.chat()[0].speakerNetId, std::uint32_t{0});
        CHECK(carol.chat()[0].wallClockMillis > 0);
        CHECK_EQ(carol.chat()[1].text, std::string("said after"));
    }

    // Signing in again -- what a reconnect does -- is sent the backlog again,
    // and a client that already holds it must not print it twice.
    carol.authAnswered = false;
    carol.resumeSession(carol.sessionToken());
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &carol}, [&] { return carol.authAnswered; }));
    h.step(5, {&alice, &carol});
    CHECK_EQ(count("said before carol came"), 1);
    CHECK_EQ(count("said after"), 1);
}

// Check that a spoken line is anchored to the speakers body.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_spoken_line_is_anchored_to_the_speakers_body) {
    // The whole point of the speaker id on the wire: a listener has to be able
    // to find the flower that said it in their OWN view, which means the id is
    // the one the snapshot stream uses and not an index into anything local.
    Harness h("bubble");
    if (!h.ready) { CHECK(false); return; }

    NetClient alice, bob;
    CHECK(connectClient(h, alice));
    CHECK(connectClient(h, bob));
    alice.requestRegister("alice", "password1");
    bob.requestRegister("bob", "password2");
    // Check whether both clients are signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return alice.status() == NetClient::Status::LoggedIn &&
               bob.status() == NetClient::Status::LoggedIn;
    }));
    alice.joinGame(1280, 720, {}, "alice");
    bob.joinGame(1280, 720, {}, "bob");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return alice.status() == NetClient::Status::Playing &&
               bob.status() == NetClient::Status::Playing &&
               alice.view().self().netId != 0;
    }));

    const std::size_t before = bob.chat().size();
    alice.sendChat("over my head");
    // Check whether the expected chat message arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] { return bob.chat().size() > before; }));

    const std::uint32_t aliceNetId = alice.view().self().netId;
    bool anchored = false;
    for (const ChatLine& line : bob.chat()) {
        if (line.text == "over my head") anchored = line.speakerNetId == aliceNetId;
    }
    CHECK(anchored);

    // And the speaker's own client raises the bubble over its own body, which
    // is the case a "broadcast to everyone else" would quietly miss.
    CHECK_EQ(alice.chatBubbles().all().size(), std::size_t{1});
    if (!alice.chatBubbles().all().empty()) {
        CHECK_EQ(alice.chatBubbles().all()[0].speakerNetId, aliceNetId);
        CHECK_EQ(alice.chatBubbles().all()[0].text, std::string("over my head"));
    }

    // Nobody said the server's own announcements, so they float over no body.
    const std::size_t bubblesBefore = bob.chatBubbles().all().size();
    bob.addSystemMessage("A super Hornet has spawned!");
    CHECK_EQ(bob.chatBubbles().all().size(), bubblesBefore);
}

// Check that chat flooding is rate limited.
// Time O(setup + ticks * tickCost), space O(state).
TEST(chat_flooding_is_rate_limited) {
    Harness h("flood");
    if (!h.ready) { CHECK(false); return; }

    NetClient alice, bob;
    CHECK(connectClient(h, alice));
    CHECK(connectClient(h, bob));
    alice.requestRegister("alice", "password1");
    bob.requestRegister("bob", "password2");
    // Check whether both clients are signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return alice.status() == NetClient::Status::LoggedIn &&
               bob.status() == NetClient::Status::LoggedIn;
    }));

    const std::size_t before = bob.chat().size();
    for (int i = 0; i < 50; ++i) alice.sendChat("spam " + std::to_string(i));
    h.step(40, {&alice, &bob});

    // A client controls how often it sends; the server controls how often it
    // will listen. Far fewer than fifty lines must get through.
    CHECK(bob.chat().size() - before < 20);
}

// Check that the drawn flower tracks the server without ever stepping backwards.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_drawn_flower_tracks_the_server_without_ever_stepping_backwards) {
    // The property that makes the world look still while you run through it.
    // The client simulates nothing, so its drawn position is a low-pass of a
    // monotonically advancing authoritative one -- and a low-pass of a
    // monotonic signal is monotonic. Any backwards step along the heading is
    // a correction, and because the camera is pinned to this position, a
    // correction is a jolt of the entire world.
    Harness h("drawn-flower");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestRegister("carol", "password3");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.view().self().netId != 0; }));

    net::InputFrame input;
    input.moveAngle = 0.7;
    input.moveStrength = 1.0;

    // Put the body where the whole run is provably clear of walls: a wall stop
    // is a legitimate reversal of the SERVER position, and this test is about
    // what the client adds on top of it.
    const double reach = kPlayerMaxSpeed * net::kTickSeconds * 60.0 + kPlayerBaseRadius * 2;
    const Vec2 heading = Vec2::fromAngle(input.moveAngle, reach);
    World& world = h.server.world();
    // By its account: the usual bots are running, and a bot is a flower too.
    const Entity body = onlyPlayer(world);
    CHECK(body != NULL_ENTITY);
    if (body != NULL_ENTITY) {
        Vec2 open = world.get<Transform>(body).position;
        for (int attempt = 0; attempt < 400; ++attempt) {
            if (!h.server.terrain().blocked(open, Realm::Overworld) &&
                !h.server.terrain().segmentBlocked(open, open + heading, Realm::Overworld)) {
                break;
            }
            open = h.server.terrain().findOpenSpawn(h.probeRng, {kWorldHalf * 0.2, kWorldHalf * 0.6},
                                                    4000.0, Realm::Overworld);
        }
        world.get<Transform>(body).position = open;
    }
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        return distance(client.view().self().position, world.get<Transform>(body).position) < 1.0;
    }));

    // A mob touching the flower bounces it back (gardn's contact bounce, a
    // kick to its velocity), which is a real server-side reversal and not what
    // this measures. Sweep the lane.
    // Clear the lane.
    // Callback time O(entities + mobs), space O(1).
    const auto clearLane = [&] {
        if (body == NULL_ENTITY) return;
        const Vec2 at = world.get<Transform>(body).position;
        std::vector<Entity> doomed;
        Query<MobTag, Transform> mobs{world};
        // Collect matching mobs.
        // Callback time O(1), space O(1) (amortized).
        mobs.each([&](Entity e, MobTag&, Transform& transform) {
            if (distance(transform.position, at) < 2000.0) doomed.push_back(e);
        });
        for (const Entity e : doomed) world.destroy(e);
    };
    clearLane();

    WorldView& view = client.view();
    view.snapAll();
    const Vec2 forward = Vec2::fromAngle(input.moveAngle, 1.0);
    // Get the along.
    // Callback time O(1), space O(1).
    const auto along = [&forward](Vec2 p) { return p.x * forward.x + p.y * forward.y; };
    double previousAlong = along(view.selfDrawnPosition());
    double worstBackwards = 0;
    double worstLag = 0;

    for (int i = 0; i < 60; ++i) {
        clearLane();
        input.sequence = static_cast<std::uint32_t>(i + 1);
        client.sendInput(input);
        h.step(1, {&client});
        // Two rendered frames per server tick, as a 60 Hz client gets.
        // The harness runs its server clock faster than the real one the samples
        // are stamped on, so drawn past the newest of them: this is about the
        // ease, and the glide between samples has its own tests.
        const double drawnAt = renderClockMillis() + 60'000.0;
        view.interpolate(drawnAt, net::kTickSeconds / 2.0);
        view.interpolate(drawnAt + net::kTickMillis / 2.0, net::kTickSeconds / 2.0);

        const double now = along(view.selfDrawnPosition());
        worstBackwards = std::max(worstBackwards, previousAlong - now);
        previousAlong = now;
        // Settled in after a few ticks, before which the client is still
        // learning where it spawned.
        if (i > 10) {
            worstLag = std::max(worstLag,
                                distance(view.selfDrawnPosition(), view.self().position));
        }
    }

    // Not "small": zero. The ease only ever moves toward the target.
    CHECK_NEAR(worstBackwards, 0.0, 1e-9);
    // And it stays within a few frames of travel of the truth rather than
    // drifting away from it.
    CHECK(worstLag < kPlayerMaxSpeed * 0.5);
}

// Check that a disconnect removes the player from everyone else.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_disconnect_removes_the_player_from_everyone_else) {
    // No bots: a bot can be born in the same door a joining player is put
    // down in. "Alice sees exactly one flower once Bob is gone" is a statement
    // about the disconnect, and it cannot be made in a crowd.
    Harness h("disconnect", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    std::uint32_t aliceNetId = 0;
    {
        NetClient bob;
        CHECK(connectClient(h, alice));
        CHECK(connectClient(h, bob));
        alice.requestRegister("alice", "password1");
        bob.requestRegister("bob", "password2");
        // Check whether both clients are signed in.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&alice, &bob}, [&] {
            return alice.status() == NetClient::Status::LoggedIn &&
                   bob.status() == NetClient::Status::LoggedIn;
        }));
        alice.joinGame(1280, 720, {}, "alice");
        bob.joinGame(1280, 720, {}, "bob");
        // Check whether both clients are in the game.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&alice, &bob}, [&] {
            return alice.status() == NetClient::Status::Playing &&
                   bob.status() == NetClient::Status::Playing;
        }));
        // Spawns scatter across a zone thousands of units wide; stand them
        // together so this tests the disconnect, not the spawn scatter.
        World& world = h.server.world();
        Vec2 aliceAt{};
        Entity bobBody = NULL_ENTITY;
        Query<PlayerTag, PlayerAccount, Transform> bodies{world};
        // Find the player by account.
        // Callback time O(1), space O(1).
        bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account, Transform& transform) {
            if (account.username == "alice") aliceAt = transform.position;
            else if (account.username == "bob") bobBody = e;
        });
        if (bobBody != NULL_ENTITY) world.get<Transform>(bobBody).position = aliceAt + Vec2{60, 0};

        // Check the player state.
        // Callback time O(entities), space O(1).
        CHECK(h.stepUntil({&alice, &bob}, [&] { return playersVisibleTo(alice) >= 2; }));
        aliceNetId = alice.view().self().netId;
        CHECK(aliceNetId != 0);
        bob.disconnect();
    }

    // Bob's socket is gone. The server must drop his body and tell Alice,
    // rather than leaving a ghost standing there forever.
    // Check the expected state of the first player.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return playersVisibleTo(alice) == 1; }));
}

namespace {

/// Registers `name`, joins the world and returns the session token, with the
/// client Playing.
/// Register and join.
/// Time O(bytes + T), space O(bytes + S).
std::string registerAndJoin(Harness& h, NetClient& client, const std::string& name) {
    if (!connectClient(h, client)) return {};
    client.requestRegister(name, "password9");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; })) {
        return {};
    }
    client.joinGame(1280, 720, {}, name);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; })) {
        return {};
    }
    return client.sessionToken();
}

/// How many flowers in the world carry this nameplate.
/// Get the bodies named.
/// Time O(players * bytes), space O(1).
int bodiesNamed(World& world, const std::string& name) {
    int count = 0;
    Query<PlayerTag, PlayerAccount> players{world};
    // Count matching players.
    // Callback time O(bytes), space O(1).
    players.each([&](Entity, PlayerTag&, PlayerAccount& account) {
        if (account.username == name) ++count;
    });
    return count;
}

} // namespace

// Check that a player who reconnects within ten seconds is back in the same flower.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_player_who_reconnects_within_ten_seconds_is_back_in_the_same_flower) {
    Harness h("reconnect-grace", {}, flix::testsupport::dataDir(), 0,
              // Prepare the test database.
              // Callback time O(1), space O(1).
              [](ServerConfig& c) { c.reconnectGraceMillis = 10000.0; });
    if (!h.ready) { CHECK(false); return; }
    World& world = h.server.world();

    Entity body = NULL_ENTITY;
    Vec2 where{};
    std::string token;
    {
        NetClient first;
        token = registerAndJoin(h, first, "grace");
        CHECK(!token.empty());
        body = flix::testsupport::bodyNamed(world, "grace");
        CHECK(body != NULL_ENTITY);
        if (body == NULL_ENTITY) return;
        where = world.get<Transform>(body).position;
        first.disconnect();
    }

    // Five seconds on, the flower is still standing where it was left.
    h.step(static_cast<int>(5000.0 / net::kTickMillis), {});
    CHECK(world.isAlive(body));
    CHECK_EQ(bodiesNamed(world, "grace"), 1);

    NetClient back;
    CHECK(connectClient(h, back));
    back.resumeSession(token);
    // Straight into the world: no join, the same body.
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&back}, [&] { return back.status() == NetClient::Status::Playing; }));
    CHECK(world.isAlive(body));
    CHECK_EQ(bodiesNamed(world, "grace"), 1);
    CHECK_EQ(flix::testsupport::bodyNamed(world, "grace"), body);
    CHECK(distance(world.get<Transform>(body).position, where) < 200.0);

    // And it is theirs to steer again, long after the grace would have run out.
    h.step(static_cast<int>(12000.0 / net::kTickMillis), {&back});
    CHECK(world.isAlive(body));
    CHECK_EQ(back.status(), NetClient::Status::Playing);
}

// A browser can reconnect through a proxy before the server sees the old
// socket close. The resume must take the same flower in either order.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_reconnect_that_beats_the_old_socket_close_keeps_the_same_flower) {
    Harness h("reconnect-overlap", {}, flix::testsupport::dataDir(), 0,
              [](ServerConfig& c) { c.reconnectGraceMillis = 10000.0; });
    if (!h.ready) { CHECK(false); return; }
    World& world = h.server.world();
    NetClient first;
    const std::string token = registerAndJoin(h, first, "roamer");
    CHECK(!token.empty());
    const Entity body = flix::testsupport::bodyNamed(world, "roamer");
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    const auto originalId = world.get<NetId>(body).value;

    NetClient back;
    CHECK(connectClient(h, back));
    back.resumeSession(token);
    CHECK(h.stepUntil({&first, &back}, [&] { return first.sessionReplaced && back.authAnswered; }));
    CHECK(!first.reconnecting());
    h.step(5, {&back});
    CHECK_EQ(back.status(), NetClient::Status::Playing);
    CHECK_EQ(back.view().self().netId, originalId);
    CHECK_EQ(bodiesNamed(world, "roamer"), 1);
    CHECK_EQ(flix::testsupport::bodyNamed(world, "roamer"), body);
    CHECK_EQ(h.server.playerCount(), std::size_t(1));
}

// A silent browser socket never reports a close. Stop servicing the server
// to simulate lost replies without waiting for an OS network timeout.
TEST(unanswered_pings_trigger_a_reconnect_but_replies_reset_the_count) {
    Harness h("reconnect-pings", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    const std::string token = registerAndJoin(h, client, "pingtest");
    CHECK(!token.empty());
    for (int i = 0; i < 5; ++i) client.sendPing();
    CHECK_EQ(client.status(), NetClient::Status::Playing);
    CHECK(h.stepUntil({&client}, [&] { return client.averagePingMillis() > 0; }));
    for (int i = 0; i < 5; ++i) client.sendPing();
    CHECK_EQ(client.status(), NetClient::Status::Playing);
    client.sendPing();
    CHECK_EQ(client.status(), NetClient::Status::Failed);
    CHECK(client.reconnecting());
    CHECK_EQ(client.sessionToken(), token);
    CHECK(!client.dialer().connected());
}

// Check that a dropped players flower is taken out once ten seconds pass.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dropped_players_flower_is_taken_out_once_ten_seconds_pass) {
    Harness h("reconnect-expire", {}, flix::testsupport::dataDir(), 0,
              // Prepare the test database.
              // Callback time O(1), space O(1).
              [](ServerConfig& c) { c.reconnectGraceMillis = 10000.0; });
    if (!h.ready) { CHECK(false); return; }
    World& world = h.server.world();

    // Somebody else stays on, as on a live server: with nobody at all the
    // server idles and applies nothing, the removal included.
    NetClient watcher;
    CHECK(!registerAndJoin(h, watcher, "watcher").empty());
    std::string token;
    {
        NetClient first;
        token = registerAndJoin(h, first, "lapsed");
        CHECK(!token.empty());
        first.disconnect();
    }
    h.step(static_cast<int>(12000.0 / net::kTickMillis), {&watcher});
    CHECK_EQ(bodiesNamed(world, "lapsed"), 0);

    // Coming back late is an ordinary sign-in: the title screen, not the world.
    NetClient back;
    CHECK(connectClient(h, back));
    back.authAnswered = false;
    back.resumeSession(token);
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&back, &watcher}, [&] { return back.authAnswered; }));
    h.step(20, {&back, &watcher});
    CHECK(back.status() != NetClient::Status::Playing);
    CHECK_EQ(bodiesNamed(world, "lapsed"), 0);
}

// Check that a flower taken out leaves no petal of its own behind.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_taken_out_leaves_no_petal_of_its_own_behind) {
    // The ghost petals: a body is reaped at the end of the tick it is taken
    // out in, and until then the petal pass can still put a fresh petal on its
    // ring -- one the destroy list, copied when the removal was asked for,
    // never saw. Such a petal outlived its flower, unhittable at zero health
    // and still swinging at every mob that walked over it. Whatever the body
    // owns when the queue is flushed goes with it.
    Harness h("ghost-petals", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    World& world = h.server.world();
    NetClient watcher;
    CHECK(!registerAndJoin(h, watcher, "watcher").empty());
    Entity body = NULL_ENTITY;
    {
        NetClient leaving;
        CHECK(!registerAndJoin(h, leaving, "leaving").empty());
        Query<PlayerTag, PlayerAccount> players{world};
        // Find the player by account.
        // Callback time O(1), space O(1).
        players.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
            if (account.username == "leaving") body = e;
        });
        CHECK(body != NULL_ENTITY);
        if (body == NULL_ENTITY) return;
        // A petal of its own that its loadout's list does not name, as one
        // put out on the removal tick is not named there.
        const Entity stray = world.create();
        PetalInstance instance;
        instance.owner = body;
        world.add<PetalInstance>(stray, instance);
        world.add<Transform>(stray, world.get<Transform>(body));
        world.add<Body>(stray, Body{10.0, 1.0});
        world.add<Health>(stray, Health{0.0, 10.0});
        leaving.disconnect();
    }
    h.step(5, {&watcher});
    CHECK(!world.isAlive(body));
    int orphans = 0;
    Query<PetalInstance> petals{world};
    // Count matching petals.
    // Callback time O(1), space O(1).
    petals.each([&](Entity, PetalInstance& petal) {
        if (!world.isAlive(petal.owner)) ++orphans;
    });
    CHECK_EQ(orphans, 0);
}

// Check that a held flower can still die and then is not waited for.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_held_flower_can_still_die_and_then_is_not_waited_for) {
    Harness h("reconnect-death", {}, flix::testsupport::dataDir(), 0,
              // Prepare the test database.
              // Callback time O(1), space O(1).
              [](ServerConfig& c) { c.reconnectGraceMillis = 10000.0; });
    if (!h.ready) { CHECK(false); return; }
    World& world = h.server.world();

    NetClient watcher;
    CHECK(!registerAndJoin(h, watcher, "watcher").empty());
    std::string token;
    Entity body = NULL_ENTITY;
    {
        NetClient first;
        token = registerAndJoin(h, first, "fallen");
        CHECK(!token.empty());
        body = flix::testsupport::bodyNamed(world, "fallen");
        first.disconnect();
    }
    h.step(5, {&watcher});
    CHECK(world.isAlive(body));
    if (!world.isAlive(body)) return;
    // Killed where it stands, as anything in the world can kill it.
    Health& health = world.get<Health>(body);
    health.invulnerableUntilMillis = 0;
    health.current = 0;
    h.step(static_cast<int>(2000.0 / net::kTickMillis), {&watcher});
    CHECK_EQ(bodiesNamed(world, "fallen"), 0);

    NetClient back;
    CHECK(connectClient(h, back));
    back.authAnswered = false;
    back.resumeSession(token);
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&back, &watcher}, [&] { return back.authAnswered; }));
    h.step(20, {&back, &watcher});
    CHECK(back.status() != NetClient::Status::Playing);
}

// Check that a session token lets a returning player back in.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_session_token_lets_a_returning_player_back_in) {
    Harness h("persist");
    if (!h.ready) { CHECK(false); return; }

    std::string token;
    {
        NetClient client;
        CHECK(connectClient(h, client));
        client.requestRegister("dave", "password4");
        // Check whether the client is signed in.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
        token = client.sessionToken();
        CHECK(!token.empty());
    }

    // A returning client presents only its token; the password is never stored
    // anywhere but in the player's head.
    NetClient returning;
    CHECK(connectClient(h, returning));
    returning.authAnswered = false;
    returning.resumeSession(token);
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&returning}, [&] { return returning.authAnswered; }));
    CHECK_EQ(static_cast<int>(returning.authStatus), static_cast<int>(net::AuthStatus::Ok));
    CHECK_EQ(returning.profile().username, std::string("dave"));

    // A made-up token must not be accepted.
    NetClient forged;
    CHECK(connectClient(h, forged));
    forged.authAnswered = false;
    forged.resumeSession("not-a-real-token");
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&forged}, [&] { return forged.authAnswered; }));
    CHECK_EQ(static_cast<int>(forged.authStatus), static_cast<int>(net::AuthStatus::SessionExpired));
}

// Check that mobs spawn and are replicated to a player.
// Time O(setup + ticks * tickCost), space O(state).
TEST(mobs_spawn_and_are_replicated_to_a_player) {
    Harness h("mobs");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestRegister("erin", "password5");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    // Use the largest accepted viewport so newly spawned ring mobs enter the
    // replication prefetch region without relying on random AI movement.
    client.joinGame(2600, 2600);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    // Check the state of the entity.
    // Callback time O(entities), space O(1).
    const bool sawMobs = h.stepUntil({&client}, [&] {
        for (const auto& e : client.view().entities()) {
            if (e.second.kind == net::EntityKind::Mob) return true;
        }
        return false;
    }, 600);
    CHECK(sawMobs);

    // Whatever spawned must be drawable: a valid config index and a real size.
    for (const auto& entry : client.view().entities()) {
        if (entry.second.kind != net::EntityKind::Mob) continue;
        CHECK(entry.second.typeIndex < content().mobCount());
        CHECK(entry.second.radius > 0);
        CHECK(entry.second.healthFraction > 0);
    }
}

// Check that a camera petal lets its wearer claim the world it draws.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_camera_petal_lets_its_wearer_claim_the_world_it_draws) {
    // The reported viewport is what replication streams and what wakes the
    // spawn bands, so the server clamps it. A flat clamp cut eternal antennae's
    // tenfold view to a quarter of its width: mobs culled in plain view, bands
    // empty outside a box round the flower. The ceiling is the default screen
    // over the zoom the body's own loadout grants -- and no more than that.
    Harness h("camerazoom");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestRegister("hazel", "password9");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    const Vec2 drawn{kViewportWidth * 10.0, kViewportHeight * 10.0};
    client.joinGame(static_cast<int>(drawn.x), static_cast<int>(drawn.y));
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> bodies{world};
    // The one body with a connection: the rest are bots.
    // Find the matching body.
    // Callback time O(1), space O(1).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.connection != 0) body = e;
    });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    // Check whether the reward has been claimed.
    // Callback time O(1), space O(1).
    const auto claimed = [&] { return world.get<PlayerLocation>(body).viewport; };

    // Nothing worn that zooms out: held to the flat allowance.
    CHECK(claimed().x <= 2600.0);
    CHECK(claimed().y <= 2600.0);

    std::uint32_t sequence = 0;
    // Send an input frame with the test report.
    // Callback time O(n^2), space O(bytes + S) (including sendInput() and step()).
    const auto report = [&](Vec2 viewport) {
        net::InputFrame input;
        input.sequence = ++sequence;
        input.viewportWidth = static_cast<std::uint16_t>(viewport.x);
        input.viewportHeight = static_cast<std::uint16_t>(viewport.y);
        client.sendInput(input);
        h.step(2, {&client});
    };

    // Eternal antennae on the bar: the whole of what it draws is claimable.
    const std::uint16_t antennae = content().petalIndex("antennae");
    CHECK(antennae != kInvalidIndex);
    world.get<Loadout>(body).slots[0] = LoadoutSlot{antennae, Rarity::Eternal, 0.0, false};
    report(drawn);
    CHECK_NEAR(claimed().x, drawn.x, 1e-6);
    CHECK_NEAR(claimed().y, drawn.y, 1e-6);

    // But not more than it pays for, however much the client asks.
    report({60000.0, 60000.0});
    CHECK(claimed().x < drawn.x * 1.05);
    CHECK(claimed().y < drawn.y * 1.05);

    // A silent modified client cannot retain the view after unequipping.
    world.get<Loadout>(body).slots[0] = LoadoutSlot{};
    h.step(2, {&client});
    CHECK(claimed().x <= 2600.0);
    CHECK(claimed().y <= 2600.0);
    world.get<Loadout>(body).slots[0] = LoadoutSlot{antennae, Rarity::Eternal, 0.0, false};
    report(drawn);
    CHECK_NEAR(claimed().x, drawn.x, 1e-6);

    // A zero-size report also cannot retain the claim.
    world.get<Loadout>(body).slots[0] = LoadoutSlot{};
    report({0, 0});
    CHECK(claimed().x <= 2600.0);
    CHECK(claimed().y <= 2600.0);

    // Taken off, the next packet is held to the flat allowance again.
    world.get<Loadout>(body).slots[0] = LoadoutSlot{};
    report(drawn);
    CHECK(claimed().x <= 2600.0);
    CHECK(claimed().y <= 2600.0);
}

// Check that a player who leaves to the menu keeps their account.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_player_who_leaves_to_the_menu_keeps_their_account) {
    Harness h("leave");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestRegister("frank", "password6");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    client.leaveGame();
    h.step(10, {&client});
    // Leaving drops the body but not the login: the connection is still
    // authenticated and can join again without another password.
    CHECK(client.status() != NetClient::Status::Playing);
    CHECK_EQ(client.profile().username, std::string("frank"));

    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));
}

// Check that logging out ends the session at both ends.
// Time O(setup + ticks * tickCost), space O(state).
TEST(logging_out_ends_the_session_at_both_ends) {
    Harness h("logout");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestRegister("grace", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    const std::string token = client.sessionToken();
    CHECK(!token.empty());

    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.view().self().netId != 0; }));

    client.logout();
    h.step(10, {&client});

    // The client keeps nothing of the account: no token to resume with, no
    // profile for a panel to draw, and no body left on the screen. The socket
    // itself is untouched -- it is back where a fresh connection sits, ready
    // for the login form.
    CHECK(client.sessionToken().empty());
    CHECK(client.profile().username.empty());
    CHECK_EQ(playersVisibleTo(client), std::size_t(0));
    CHECK(client.status() == NetClient::Status::Ready);

    // The server dropped the body with it, rather than leaving a flower nobody
    // is steering.
    CHECK_EQ(h.server.playerCount(), std::size_t(0));

    // The token is revoked, not merely forgotten: a copy of it kept anywhere
    // else is now worthless.
    NetClient stale;
    CHECK(connectClient(h, stale));
    stale.authAnswered = false;
    stale.resumeSession(token);
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&stale}, [&] { return stale.authAnswered; }));
    CHECK_EQ(static_cast<int>(stale.authStatus), static_cast<int>(net::AuthStatus::SessionExpired));

    // And the same socket can log straight back in, which is what the form
    // behind the Log Out button expects: no reconnect between the two.
    client.authAnswered = false;
    client.requestLogin("grace", "password7");
    // Check whether the server replied to the sign-in request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.authAnswered; }));
    CHECK_EQ(static_cast<int>(client.authStatus), static_cast<int>(net::AuthStatus::Ok));
    CHECK_EQ(client.profile().username, std::string("grace"));
    CHECK(client.sessionToken() != token);
}

// Check that logging out ends every session the account has.
// Time O(setup + ticks * tickCost), space O(state).
TEST(logging_out_ends_every_session_the_account_has) {
    Harness h("logout-all");
    if (!h.ready) { CHECK(false); return; }

    // Three tokens on one account: two left behind by earlier sign-ins -- one
    // on a connection since closed, the copy left on some other machine, and
    // one on a connection a later sign-in replaced -- and the live one that
    // logs out. Only the last is signed in: one account, one session.
    NetClient parked;
    CHECK(connectClient(h, parked));
    parked.requestRegister("heidi", "password8");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&parked}, [&] { return parked.status() == NetClient::Status::LoggedIn; }));
    const std::string parkedToken = parked.sessionToken();
    parked.disconnect();

    NetClient there;
    CHECK(connectClient(h, there));
    there.requestLogin("heidi", "password8");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&there}, [&] { return there.status() == NetClient::Status::LoggedIn; }));
    const std::string thereToken = there.sessionToken();
    there.joinGame(1280, 720);
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&there}, [&] { return there.view().self().netId != 0; }));

    NetClient here;
    CHECK(connectClient(h, here));
    here.requestLogin("heidi", "password8");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&here, &there}, [&] {
        return here.status() == NetClient::Status::LoggedIn && there.sessionReplaced;
    }));

    // A different account, which a logout of this one must not touch.
    NetClient bystander;
    CHECK(connectClient(h, bystander));
    bystander.requestRegister("ivan", "password9");
    CHECK(h.stepUntil({&bystander},
                      // Check whether the client is signed in.
                      // Callback time O(1), space O(1).
                      [&] { return bystander.status() == NetClient::Status::LoggedIn; }));

    here.logout();
    h.step(10, {&here, &bystander});

    // The one that logged out was not "signed out elsewhere" -- it did this.
    CHECK(!here.signedOutElsewhere);
    CHECK(here.status() == NetClient::Status::Ready);
    CHECK_EQ(h.server.playerCount(), std::size_t(0));

    // Every token the account had is dead, including the ones nobody was
    // using -- the replaced tab's among them, so it cannot play here again.
    for (const std::string& token : {thereToken, parkedToken}) {
        NetClient stale;
        CHECK(connectClient(h, stale));
        stale.authAnswered = false;
        stale.resumeSession(token);
        // Check whether the server replied to the sign-in request.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&stale}, [&] { return stale.authAnswered; }));
        CHECK_EQ(static_cast<int>(stale.authStatus),
                 static_cast<int>(net::AuthStatus::SessionExpired));
    }

    CHECK(!bystander.signedOutElsewhere);
    CHECK(bystander.status() == NetClient::Status::LoggedIn);
    CHECK_EQ(bystander.profile().username, std::string("ivan"));
}

// Check that signing in elsewhere replaces the session and the first tab can take it back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(signing_in_elsewhere_replaces_the_session_and_the_first_tab_can_take_it_back) {
    Harness h("replaced", {}, flix::testsupport::dataDir(), 0,
              [](ServerConfig& c) { c.reconnectGraceMillis = 10000.0; });
    if (!h.ready) { CHECK(false); return; }

    // The first tab, playing.
    NetClient first;
    CHECK(connectClient(h, first));
    first.requestRegister("jules", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&first}, [&] { return first.status() == NetClient::Status::LoggedIn; }));
    first.joinGame(1280, 720);
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&first}, [&] { return first.view().self().netId != 0; }));
    CHECK_EQ(h.server.playerCount(), std::size_t(1));

    // Another account, which none of this may touch.
    NetClient bystander;
    CHECK(connectClient(h, bystander));
    bystander.requestRegister("kim", "password8");
    CHECK(h.stepUntil({&bystander},
                      // Check whether the client is signed in.
                      // Callback time O(1), space O(1).
                      [&] { return bystander.status() == NetClient::Status::LoggedIn; }));

    // The same account signs in on a second tab. That tab wins, and the first
    // is told why rather than simply dropped.
    NetClient second;
    CHECK(connectClient(h, second));
    second.requestLogin("jules", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&first, &second, &bystander}, [&] {
        return second.status() == NetClient::Status::LoggedIn && first.sessionReplaced;
    }));
    first.sessionReplaced = false;
    CHECK(first.status() == NetClient::Status::Failed);
    CHECK(!first.lastError().empty());
    CHECK_EQ(playersVisibleTo(first), std::size_t(0));
    // Its body left the world with it: no second flower on the account.
    CHECK_EQ(h.server.playerCount(), std::size_t(0));
    // It kept the token -- still good, and what "play on this tab" resumes.
    CHECK(!first.sessionToken().empty());

    // And it does NOT redial on its own. Waited out on the wall clock, past
    // the first redial's delay: a redial would resume the token, replace the
    // second tab, and the two would trade the account forever.
    CHECK(!first.reconnecting());
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (std::chrono::steady_clock::now() < until) h.step(1, {&first, &second, &bystander});
    CHECK(first.status() == NetClient::Status::Failed);
    CHECK(!first.reconnected);
    CHECK(!second.sessionReplaced);
    CHECK(second.status() == NetClient::Status::LoggedIn);

    second.joinGame(1280, 720);
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&second}, [&] { return second.view().self().netId != 0; }));
    CHECK_EQ(h.server.playerCount(), std::size_t(1));

    // "Play on this tab": a fresh socket, and the token presented on it --
    // what App::onReconnected does when that handshake lands. Now the SECOND
    // tab is the one replaced, and its body goes.
    first.redial();
    // Check whether the first client reconnected.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&first, &second, &bystander}, [&] { return first.reconnected; }));
    first.reconnected = false;
    first.resumeSession(first.sessionToken());
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&first, &second, &bystander}, [&] {
        return first.status() == NetClient::Status::LoggedIn && second.sessionReplaced;
    }));
    CHECK_EQ(first.profile().username, std::string("jules"));
    CHECK(second.status() == NetClient::Status::Failed);
    CHECK(!second.reconnecting());
    CHECK_EQ(h.server.playerCount(), std::size_t(0));

    // The other account never noticed any of it.
    CHECK(!bystander.sessionReplaced);
    CHECK(bystander.status() == NetClient::Status::LoggedIn);
}

// Check that a hornets missile reaches the client at the size it was fired at.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_hornets_missile_reaches_the_client_at_the_size_it_was_fired_at) {
    // No bots: they join at the same door this flower does now, and a farming
    // bot kills the hornet under test before it ever fires.
    Harness h("volley", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "hornetwatch", "password9"));
    client.joinGame(2600, 2600);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    // Where THIS client's flower stands, so the hornet can be put in its face.
    //
    // Matched by the viewer's own net id rather than by taking the first
    // PlayerTag in the world: even with the bots off, the only flower that
    // must be found is this client's. A hornet anchored on somebody else
    // fires shots this viewer's stream never carries.
    World& world = h.server.world();
    const std::uint32_t selfNetId = client.view().self().netId;
    Query<PlayerTag, NetId, Transform> flowers(world);
    Vec2 at{0, 0};
    bool found = false;
    // Find the matching flower.
    // Callback time O(1), space O(1).
    flowers.each([&](Entity, PlayerTag&, NetId& id, Transform& transform) {
        if (id.value == selfNetId) { at = transform.position; found = true; }
    });
    CHECK(found);

    // A hornet built the way the spawner builds one -- the shipping AI, the
    // shipping content -- close enough that it has a target immediately.
    const std::uint16_t hornetIndex = content().mobIndex("hornet");
    const MobStats stats = content().mobStats(hornetIndex, Rarity::Common);
    const Entity hornet = world.create();
    world.add<MobTag>(hornet);
    world.add<Transform>(hornet, Transform{at + Vec2{160, 0}, 0.0});
    world.add<Motion>(hornet);
    world.add<Body>(hornet, Body{stats.radius, stats.mass});
    world.add<Health>(hornet, Health{stats.health, stats.health, 0, 0});
    world.add<MobType>(hornet, MobType{hornetIndex, Rarity::Common, 1.0});
    world.add<Faction>(hornet, Faction{Team::Hostiles, false});
    world.add<ContactDamage>(hornet, ContactDamage{stats.damage, kMobHitIntervalMillis});
    MobAi brain;
    brain.kind = stats.ai;
    brain.aggroRange = stats.aggroRange;
    world.add<MobAi>(hornet, brain);

    // What the wire should carry, worked out from the same two inputs the
    // server has: the ammunition's body and the SHOOTER's, which is where the
    // hornet's 1.3 size enters.
    const std::uint16_t ammo = content().petalIndex("hornet_missile");
    const PetalStats ammoStats = content().petalStats(ammo, Rarity::Common);
    const double ownerScale = stats.radius / kMobBaseRadius;
    const double expected = std::max(
        1.0, ammoStats.size * kProjectileRadiusPerSize * ownerScale / kProjectileSizeDivisor);

    // THIS hornet's shot, found through the server's Projectile.owner and
    // its net id, not the first projectile the stream happens to carry: the
    // flower stands at the garden door, where the band over it puts hornets
    // of other tiers within sight, and an uncommon one firing first would
    // deliver a shot 1.3x this size that has nothing to do with the port
    // under test.
    double seenRadius = -1.0;
    std::uint16_t seenType = 0xFFFF;
    Query<Projectile, NetId> shots(world);
    // Check for the entity in the client view.
    // Callback time O(shots), space O(1).
    const bool sawShot = h.stepUntil({&client}, [&] {
        bool seen = false;
        // Inspect each shot.
        // Callback time O(1), space O(1) (expected).
        shots.each([&](Entity, Projectile& shot, NetId& id) {
            if (seen || shot.owner != hornet) return;
            const auto entry = client.view().entities().find(id.value);
            if (entry == client.view().entities().end()) return;
            if (entry->second.kind != net::EntityKind::Projectile) return;
            seenRadius = entry->second.radius;
            seenType = entry->second.typeIndex;
            seen = true;
        });
        return seen;
    }, 600);
    CHECK(sawShot);

    // The client draws a shot at twice this, so a radius that arrived wrong is
    // artwork drawn at the wrong calibre. Tolerance is the f32 the wire uses.
    CHECK_NEAR(seenRadius, expected, 1e-3);
    CHECK_EQ(seenType, ammo);
    // And it really is smaller than the ammunition petal's own body: a shot is
    // half its petal, then the shooter's scale over the divisor.
    CHECK(seenRadius < ammoStats.radius);
}

// Check that a mantis bursts its peas through the real server loop.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mantis_bursts_its_peas_through_the_real_server_loop) {
    // The AI tests drive MobAiSystem directly. This one goes through the whole
    // shipping path -- GameServer's tick, the spawner's component set, the
    // wire -- because "the burst is gone in the actual game" is a claim about
    // THAT, and a unit test on the gate cannot answer it.
    Harness h("mantisburst", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "mantiswatch", "password9"));
    client.joinGame(2600, 2600);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const std::uint32_t selfNetId = client.view().self().netId;
    Query<PlayerTag, NetId, Transform> flowers(world);
    Vec2 at{0, 0};
    bool found = false;
    // Find the matching flower.
    // Callback time O(1), space O(1).
    flowers.each([&](Entity, PlayerTag&, NetId& id, Transform& transform) {
        if (id.value == selfNetId) { at = transform.position; found = true; }
    });
    CHECK(found);
    if (!found) return;

    // Built the way the spawner builds one, and far enough out that it opens
    // fire long before it is close enough to chew the flower up.
    const std::uint16_t mantisIndex = content().mobIndex("mantis");
    const MobStats stats = content().mobStats(mantisIndex, Rarity::Common);
    const Entity mantis = world.create();
    world.add<MobTag>(mantis);
    world.add<Transform>(mantis, Transform{at + Vec2{420, 0}, 0.0});
    world.add<Motion>(mantis);
    world.add<Body>(mantis, Body{stats.radius, stats.mass});
    world.add<Health>(mantis, Health{stats.health, stats.health, 0, 0});
    world.add<MobType>(mantis, MobType{mantisIndex, Rarity::Common, 1.0});
    world.add<Faction>(mantis, Faction{Team::Hostiles, false});
    world.add<ContactDamage>(mantis, ContactDamage{stats.damage, kMobHitIntervalMillis});
    MobAi brain;
    brain.kind = stats.ai;
    brain.aggroRange = stats.aggroRange;
    world.add<MobAi>(mantis, brain);

    // Every pea THIS mantis fires, timed by the server's own clock. Keyed on
    // net id because a pea only lives about a second: counting what is alive
    // would lose the first one as the fourth goes out.
    std::vector<double> firedAt;
    std::vector<std::uint32_t> seen;
    bool reachedClient = false;
    Query<Projectile, NetId> shots(world);
    // Check for the entity in the client view.
    // Callback time O(shots * items), space O(1).
    h.stepUntil({&client}, [&] {
        // Collect matching shots.
        // Callback time O(items), space O(1) (expected, amortized).
        shots.each([&](Entity, Projectile& shot, NetId& id) {
            if (shot.owner != mantis) return;
            if (std::find(seen.begin(), seen.end(), id.value) != seen.end()) return;
            seen.push_back(id.value);
            firedAt.push_back(h.clock);
            const auto entry = client.view().entities().find(id.value);
            if (entry != client.view().entities().end() &&
                entry->second.kind == net::EntityKind::Projectile) {
                reachedClient = true;
            }
        });
        return firedAt.size() >= 5;
    }, 300);

    // Five peas is a burst, the pause, and the opening pea of the next one --
    // enough to see the shape rather than just the rate.
    CHECK_EQ(firedAt.size(), std::size_t(5));
    if (firedAt.size() < 5) return;
    CHECK(reachedClient);

    const ProjectileSpec& spec = content().mob(mantisIndex).projectile;
    const double cadence = stats.attackCooldownMillis;
    for (std::size_t i = 1; i < firedAt.size(); ++i) {
        const double gap = firedAt[i] - firedAt[i - 1];
        const double expected = i % 3 == 0 ? cadence : spec.burstIntervalMillis;
        CHECK(gap >= expected - 1e-9);
        CHECK(gap < expected + 2.0 * net::kTickMillis);
    }
    // Which is to say the three peas of a burst really are closer together
    // than the pause that follows them -- the thing a player sees.
    CHECK(firedAt[1] - firedAt[0] < firedAt[3] - firedAt[2]);
}

// Check that persist all writes the database and keeps serving.
// Time O(setup + ticks * tickCost), space O(state).
TEST(persist_all_writes_the_database_and_keeps_serving) {
    Harness h("persist-all");
    if (!h.ready) { CHECK(false); return; }

    // A registration is dirty in memory and, left alone, reaches the disk
    // only on the periodic save. persistAll() is the on-demand flush: the
    // offline page calls it from the tab's unload handler, where nothing
    // else would ever write the file.
    NetClient client;
    CHECK(flix::testsupport::loginNew(h, client, "carol", "hunter2!"));
    // Nobody is in the world yet, so no player is written -- but the database is.
    CHECK_EQ(h.server.persistAll(), std::size_t{0});
    {
        Database probe;
        std::string error;
        CHECK(probe.load(h.dbPath, error));
        CHECK(probe.findUser("carol") != nullptr);
    }

    // Unlike shutdown(), the listener is still up afterwards.
    NetClient second;
    CHECK(connectClient(h, second));

    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));
    CHECK_EQ(h.server.persistAll(), std::size_t{1});
}

// Check that a yggdrasil revival takes the death screen back down.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_yggdrasil_revival_takes_the_death_screen_back_down) {
    // Bots are off: they carry yggdrasil for each other and path to any corpse
    // they can reach, so with them running the revive under test could be one
    // of theirs and the name in the line would not be Bob's.
    Harness h("yggdrasil-revive", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice, bob;
    CHECK(flix::testsupport::loginNew(h, alice, "alice", "password1"));
    CHECK(flix::testsupport::loginNew(h, bob, "bob", "password2"));
    alice.joinGame(1280, 720, {}, "alice");
    bob.joinGame(1280, 720, {}, "bob");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return alice.status() == NetClient::Status::Playing &&
               bob.status() == NetClient::Status::Playing;
    }));

    World& world = h.server.world();
    Entity aliceBody = NULL_ENTITY;
    Entity bobBody = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount, Transform> bodies{world};
    // Find the player by account.
    // Callback time O(1), space O(1).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account, Transform&) {
        if (account.username == "alice") aliceBody = e;
        else if (account.username == "bob") bobBody = e;
    });
    CHECK(aliceBody != NULL_ENTITY);
    CHECK(bobBody != NULL_ENTITY);
    if (aliceBody == NULL_ENTITY || bobBody == NULL_ENTITY) return;

    // Alice goes down where she stands, and the client is told so: the death
    // card is up and nothing she presses moves the body.
    world.get<Health>(aliceBody).current = 0;
    world.add<Dead>(aliceBody, Dead{NULL_ENTITY});
    // Check whether the player has died.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] { return alice.dead(); }));
    CHECK(!alice.revived);

    // Bob walks over her with a yggdrasil out. Close enough that the petal's
    // own orbit -- not just his body -- is inside the revival range.
    const Vec2 corpse = world.get<Transform>(aliceBody).position;
    world.get<Transform>(bobBody).position = corpse + Vec2{30, 0};
    world.get<Transform>(bobBody).realm = world.get<Transform>(aliceBody).realm;
    const std::uint16_t yggdrasil = content().petalIndex("yggdrasil");
    CHECK(yggdrasil != kInvalidIndex);
    world.get<Loadout>(bobBody).slots[0].configIndex = yggdrasil;
    world.get<Loadout>(bobBody).slots[0].rarity = Rarity::Common;
    // One tick for the slot pass to see the swap, then the equip reload is
    // waived: yggdrasil serves 512 seconds before it ever reaches the ring,
    // and this test is about what happens when it does.
    h.step(1, {&alice, &bob});
    world.get<Loadout>(bobBody).slots[0].broken = false;
    world.get<Loadout>(bobBody).slots[0].reloadReadyAtMillis = 0;

    // Check whether the player is alive.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] { return !alice.dead(); }, 200));
    // The world half really happened, and not by the corpse being replaced:
    // it is the same entity, standing.
    CHECK(world.isAlive(aliceBody));
    CHECK(!world.has<Dead>(aliceBody));
    CHECK(world.get<Health>(aliceBody).current > 0.0);

    // The client half. `revived` is the one-shot the app reads to take the
    // death card down; without it the screen stays up over a body that is
    // alive and the player cannot move.
    CHECK(alice.revived);
    bool sawLine = false;
    for (const ChatLine& line : alice.chat()) {
        if (line.text == "You were revived by bob.") sawLine = true;
    }
    CHECK(sawLine);

    // And she can move again -- which is the bug this fixes, from the
    // simulation's side: a body with no Dead tag is one movement steps.
    const Vec2 before = world.get<Transform>(aliceBody).position;
    net::InputFrame input;
    input.moveAngle = 0;
    input.moveStrength = 1.0;
    for (int i = 0; i < 30; ++i) {
        input.sequence = static_cast<std::uint32_t>(i + 1);
        alice.sendInput(input);
        h.step(1, {&alice, &bob});
    }
    CHECK(distance(world.get<Transform>(aliceBody).position, before) > 50.0);
}

// Check that a flower its bandage let die stays down until the lock runs out.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_its_bandage_let_die_stays_down_until_the_lock_runs_out) {
    // Bots off, as for the yggdrasil test above: the revive under test must
    // be Bob's.
    Harness h("bandage-unrevivable", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice, bob;
    CHECK(flix::testsupport::loginNew(h, alice, "alice", "password1"));
    CHECK(flix::testsupport::loginNew(h, bob, "bob", "password2"));
    alice.joinGame(1280, 720, {}, "alice");
    bob.joinGame(1280, 720, {}, "bob");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return alice.status() == NetClient::Status::Playing &&
               bob.status() == NetClient::Status::Playing;
    }));

    World& world = h.server.world();
    Entity aliceBody = NULL_ENTITY;
    Entity bobBody = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount, Transform> bodies{world};
    // Find the player by account.
    // Callback time O(1), space O(1).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account, Transform&) {
        if (account.username == "alice") aliceBody = e;
        else if (account.username == "bob") bobBody = e;
    });
    CHECK(aliceBody != NULL_ENTITY);
    CHECK(bobBody != NULL_ENTITY);
    if (aliceBody == NULL_ENTITY || bobBody == NULL_ENTITY) return;

    // Alice's bandage is holding her up past a killing blow, for one more
    // second. Her own client sees her wrapped.
    world.get<Health>(aliceBody).current = 1.0;
    world.add<Undead>(aliceBody, Undead{h.clock + 1000.0, NULL_ENTITY, 30000.0, 0.25});
    // Check the local player in the client view.
    // Callback time O(1), space O(1) (expected).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        const auto mine = alice.view().entities().find(alice.view().self().netId);
        return mine != alice.view().entities().end() && (mine->second.faceFlags & FaceUndead);
    }));
    CHECK(!alice.dead());

    // Then the time is up, and she goes down.
    // Check whether the player has died.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] { return alice.dead(); }));
    CHECK(world.has<Dead>(aliceBody));
    CHECK(!world.has<Undead>(aliceBody));
    const double diedAt = h.clock;

    // Bob stands over her with a yggdrasil out, and it raises nothing while
    // the lock lasts.
    const Vec2 corpse = world.get<Transform>(aliceBody).position;
    world.get<Transform>(bobBody).position = corpse + Vec2{30, 0};
    world.get<Transform>(bobBody).realm = world.get<Transform>(aliceBody).realm;
    const std::uint16_t yggdrasil = content().petalIndex("yggdrasil");
    CHECK(yggdrasil != kInvalidIndex);
    world.get<Loadout>(bobBody).slots[0].configIndex = yggdrasil;
    world.get<Loadout>(bobBody).slots[0].rarity = Rarity::Common;
    // Bob is kept standing and his yggdrasil kept out through the wait: a
    // wild mob wandering by may break it, which would put it on its 512 s
    // reload and prove nothing about the lock.
    // Keep the bob ready.
    // Callback time O(1), space O(1).
    const auto keepBobReady = [&] {
        world.get<Health>(bobBody).invulnerableUntilMillis = h.clock + 1000.0;
        LoadoutSlot& slot = world.get<Loadout>(bobBody).slots[0];
        slot.broken = false;
        slot.reloadReadyAtMillis = 0;
    };
    h.step(1, {&alice, &bob});
    keepBobReady();
    // Check whether the player's body has revived.
    // Callback time O(1), space O(1).
    CHECK(!h.stepUntil({&alice, &bob}, [&] {
        keepBobReady();
        return !world.has<Dead>(aliceBody);
    }, static_cast<int>(25000.0 / net::kTickMillis)));
    CHECK(alice.dead());

    // Once it has run out, the same petal raises her.
    // Check whether the player is alive.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        keepBobReady();
        return !alice.dead();
    }, static_cast<int>(10000.0 / net::kTickMillis)));
    CHECK(h.clock - diedAt >= 30000.0);
    CHECK(!world.has<Dead>(aliceBody));
}

// Check that a sponge prints its stored damage on the owners bar.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sponge_prints_its_stored_damage_on_the_owners_bar) {
    // The whole path the loadout bar's number takes: a sponge in a real
    // server's loadout, the petal system publishing what the flower is still
    // holding, the snapshot carrying it, and the owner's client decoding it
    // into what the bar prints inside that slot's top border.
    Harness h("sponge-counter");
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(flix::testsupport::loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> bodies{world};
    // Find the player by account.
    // Callback time O(1), space O(1).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.username == "alice") body = e;
    });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    const std::uint16_t sponge = content().petalIndex("sponge");
    CHECK(sponge != kInvalidIndex);
    world.get<Loadout>(body).slots[0] = LoadoutSlot{sponge, Rarity::Common, 0.0, false};

    // Nothing absorbed yet: an idle sponge stands at zero, and the petals
    // beside it -- which have no number of their own -- print nothing.
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.view().self().slotCounter[0] == 0; }));
    CHECK_EQ(alice.view().self().slotCounter[1], -1);

    // A hit combat deferred into the sponge. Held rather than draining, so the
    // number this asserts on is a fixed one.
    SpongeDamageEffect stored;
    stored.remainingDamage = 12.0;
    stored.damagePerSecond = 0.0;
    world.ensure<SpongeDamageState>(body).effects.push_back(stored);

    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.view().self().slotCounter[0] == 12; }));

    // Paid back: the gauge falls to zero and stays on the tile.
    world.get<SpongeDamageState>(body).effects.clear();
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.view().self().slotCounter[0] == 0; }));

    // Unequipped: now there is no number at all.
    world.get<Loadout>(body).slots[0] = LoadoutSlot{};
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.view().self().slotCounter[0] == -1; }));
}

// Check that a root prints its armour stacks on the owners bar.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_root_prints_its_armour_stacks_on_the_owners_bar) {
    // The whole path the number takes for the other petal that has one: a
    // root in a real server's loadout, the petal system banking stacks on the
    // tick clock, the snapshot carrying the count, and the owner's client
    // decoding it into what the bar prints inside that slot's top border.
    Harness h("root-counter");
    if (!h.ready) { CHECK(false); return; }

    NetClient alice;
    CHECK(flix::testsupport::loginNew(h, alice, "alice", "hunter2!"));
    alice.joinGame(1280, 720, {}, "alice");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> bodies{world};
    // Find the player by account.
    // Callback time O(1), space O(1).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account) {
        if (account.username == "alice") body = e;
    });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    const std::uint16_t root = content().petalIndex("root");
    CHECK(root != kInvalidIndex);
    if (root == kInvalidIndex) return;
    world.get<Loadout>(body).slots[0] = LoadoutSlot{root, Rarity::Common, 0.0, false};

    // An empty bank still prints, and the petal beside it -- which has no
    // number of its own -- prints nothing.
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.view().self().slotCounter[0] == 0; }));
    CHECK_EQ(alice.view().self().slotCounter[1], -1);

    // Banked on the server's own clock, so the bar counts up on its own.
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.view().self().slotCounter[0] >= 1; }));

    // Spent by a hit, and the bar reports the fall as it reported the climb.
    const int banked = alice.view().self().slotCounter[0];
    world.get<ArmorStackState>(body).stacks = banked + 4;
    CHECK(h.stepUntil(
        // Check the local player in the client view.
        // Callback time O(1), space O(1).
        {&alice}, [&] { return alice.view().self().slotCounter[0] == banked + 4; }));
    world.get<ArmorStackState>(body).stacks = 0;
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.view().self().slotCounter[0] == 0; }));

    // Unequipped: now there is no number at all.
    world.get<Loadout>(body).slots[0] = LoadoutSlot{};
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice}, [&] { return alice.view().self().slotCounter[0] == -1; }));
}

// Check that a dandelion sheds a seed through the real server loop.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dandelion_sheds_a_seed_through_the_real_server_loop) {
    // The unit tests drive each link on its own -- combat books the seed, the
    // AI fires it, the replicator carries what is left of the ring. This one
    // goes through the shipping path end to end, because "hit a dandelion and
    // a petal flies off" is a claim about THAT.
    Harness h("dandelion", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(flix::testsupport::loginNew(h, client, "seedwatch", "password9"));
    client.joinGame(2600, 2600);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    const std::uint32_t selfNetId = client.view().self().netId;
    Query<PlayerTag, NetId, Transform> flowers(world);
    Vec2 at{0, 0};
    Realm realm = Realm::Overworld;
    bool found = false;
    // Find the matching flower.
    // Callback time O(1), space O(1).
    flowers.each([&](Entity, PlayerTag&, NetId& id, Transform& transform) {
        if (id.value != selfNetId) return;
        at = transform.position;
        realm = transform.realm;
        found = true;
    });
    CHECK(found);
    if (!found) return;

    // A dandelion the SPAWNER made, not one assembled here: the component set
    // it arrives with is half of what is under test, and a hand-built mob
    // would be the test asserting its own setup.
    Entity dandelion = NULL_ENTITY;
    const std::uint16_t dandelionIndex = content().mobIndex("dandelion");
    Query<MobTag, MobType, Transform> mobs(world);
    // Check the expected dandelion.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        // Check the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, MobType& type, Transform&) {
            if (dandelion == NULL_ENTITY && type.configIndex == dandelionIndex) dandelion = e;
        });
        return dandelion != NULL_ENTITY;
    }, 200));
    CHECK(dandelion != NULL_ENTITY);
    if (dandelion == NULL_ENTITY) return;

    const MobPetalRing* ring = world.tryGet<MobPetalRing>(dandelion);
    CHECK(ring != nullptr);
    if (ring == nullptr) return;
    CHECK_EQ(ring->seats.size(), std::size_t(10));
    // Every seat is filled with a real entity by the spawner, not a count.
    for (const Entity seedSeat : ring->seats) CHECK(seedSeat != NULL_ENTITY);

    // Read now, while the mob is certainly alive: the petals may kill it
    // before the flight budget below is worked out, and World::get on a dead
    // handle asserts -- which would take the whole test binary down with it
    // instead of failing this one case.
    const Rarity spawnedRarity = world.get<MobType>(dandelion).rarity;
    // Whatever tier the spawner rolled, the flower's petals must be able to
    // scratch it: a high-tier dandelion's armour would turn every hit away
    // and no seed would ever be shed.
    if (Armor* armor = world.tryGet<Armor>(dandelion)) armor->amount = 0.0;

    // Into the client's view first, but well clear of the flower's petals.
    // The client has to have seen the whole ring before a seed goes, or "one
    // fewer" has nothing to be fewer than -- and the dandelion the spawner
    // made can stand anywhere on the map, so the client has usually never
    // seen it. Dropped straight into the ring it is hit on the very tick it
    // arrives, before any snapshot has carried it, and the first the client
    // ever knows of it is a ring already a seat short.
    world.get<Transform>(dandelion).position = at + Vec2{600.0, 0.0};
    world.get<Transform>(dandelion).realm = realm;

    // What the CLIENT ends up believing, which is the only place the ring is
    // ever drawn from: one petal entity per seat, anchored to this mob, and
    // one fewer of them once a seed has gone.
    const std::uint32_t mobNetId = world.get<NetId>(dandelion).value;
    // Get the seats seen.
    // Callback time O(entities), space O(1).
    const auto seatsSeen = [&] {
        std::size_t seen = 0;
        for (const auto& entry : client.view().entities()) {
            if (entry.second.kind != net::EntityKind::Petal) continue;
            if (!entry.second.isRingPetal()) continue;
            if (entry.second.ownerNetId == mobNetId) ++seen;
        }
        return seen;
    };
    // Check the expected seats seen.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return seatsSeen() == 10; }, 200));
    // Now into the flower's ring, where the petals will chew on it.
    if (Transform* transform = world.tryGet<Transform>(dandelion)) transform->position = at;
    // Check whether a seat became available.
    // Callback time O(entities), space O(1).
    const bool shed = h.stepUntil({&client}, [&] { return seatsSeen() < 10; }, 400);
    CHECK(shed);

    // And the seed itself reached the wire as a dandelion petal.
    const std::uint16_t seedType = content().petalIndex("dandelion");
    // Get the shots in flight.
    // Callback time O(entities), space O(1).
    const auto shotsInFlight = [&] {
        std::size_t seen = 0;
        for (const auto& entry : client.view().entities()) {
            if (entry.second.kind != net::EntityKind::Projectile) continue;
            if (entry.second.typeIndex == seedType) ++seen;
        }
        return seen;
    };
    CHECK(shotsInFlight() > 0);

    // ...and it LEAVES. A shed seed that never expires is a lingering entity,
    // which on this stack is always a server liveness bug and never a lost
    // message -- the client erases only what a removal names. The shot's own
    // range is the clock: `distance / speed` seconds, plus slack for the
    // dandelion still being shot at while this runs.
    const PetalRingSpec& spec = content().mob(dandelionIndex).petalRing;
    // Reach rides the tier ladder and the speed does not, so a seed off a big
    // dandelion is in the air for longer. Taken off the mob that actually
    // spawned rather than assumed common, so the budget cannot silently go
    // short if the spawner hands this test a graded one.
    const std::size_t tier = static_cast<std::size_t>(
        ladderIndex(clampRarity(rarityIndex(spawnedRarity))));
    const double tierScale = kMobSizeScale[tier] / kProjectileReachReferenceScale;
    const double flightMillis = spec.shotSpeed > 0.0
                                    ? 1000.0 * spec.shotDistance * tierScale / spec.shotSpeed
                                    : 1000.0;
    const int budget = static_cast<int>(flightMillis / net::kTickMillis) + 200;
    // Stop feeding it hits -- unless the petals have already killed it, in
    // which case nothing is feeding it anything.
    if (Transform* transform = world.tryGet<Transform>(dandelion)) {
        transform->position = at + Vec2{6000.0, 0.0};
    }
    // Check the expected shots in flight.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return shotsInFlight() == 0; }, budget));
}

TEST(dungeon_key_consumes_only_the_copy_that_opens_an_entrance) {
    Harness h("dungeon-key", [](const std::string& path) {
        seedUser(path, "keeper", "password7");
        testsupport::seedStack(path, "keeper", "petal_key", Rarity::Rare, 2);
    }, testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(testsupport::loginAs(h, client, "keeper", "password7"));
    const auto key = content().petalIndex("dungeon_key");
    CHECK(key != kInvalidIndex);
    CHECK_EQ(content().petalIndex("key"), key);
    client.joinGame(1280, 720);
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));
    World& world = h.server.world();
    const Entity player = onlyPlayer(world);
    if (player == NULL_ENTITY) { CHECK(false); return; }
    world.get<Health>(player).invulnerableUntilMillis = h.clock + 60000;
    const Realm home = world.get<Transform>(player).realm;
    const auto entrances = [&] {
        std::vector<Entity> doors;
        Query<DungeonEntrance, Transform>{world}.each([&](Entity e, DungeonEntrance&, Transform& at) {
            if (at.realm == home) doors.push_back(e);
        });
        return doors;
    };

    client.setLoadoutSlot(kLoadoutActiveSlots, key, Rarity::Rare);
    CHECK(h.stepUntil({&client}, [&] {
        return world.get<Loadout>(player).slots[kLoadoutActiveSlots].configIndex == key;
    }));
    CHECK(entrances().empty());
    client.swapLoadoutSlots(0, kLoadoutActiveSlots);
    CHECK(h.stepUntil({&client}, [&] { return entrances().size() == 1; }, 20));
    if (entrances().empty()) return;
    const Entity entrance = entrances().front();
    CHECK(world.get<Loadout>(player).slots[0].empty());
    CHECK(h.stepUntil({&client}, [&] {
        return client.profile().loadout[0].empty() && client.profile().stackCount(key, Rarity::Rare) == 1;
    }));
    CHECK_EQ(world.get<MobType>(entrance).configIndex, content().mobIndex("dungeon_entrance"));
    CHECK(world.get<MobType>(entrance).rarity == Rarity::Rare);
    CHECK_NEAR(world.get<Body>(entrance).radius, kTeleporterArtRadius, 1e-6);
    const Vec2 spot = world.get<Transform>(entrance).position;
    CHECK(!h.server.terrain().blocked(spot, home));
    CHECK(distance(spot, world.get<Transform>(player).position) >
          world.get<Body>(entrance).radius + world.get<Body>(player).radius);

    // Taking the spent slot off the bar can't refund the Key or close its door.
    client.setLoadoutSlot(0, kNoPetal, Rarity::Common);
    h.step(60, {&client});
    CHECK_EQ(client.profile().stackCount(key, Rarity::Rare), 1u);
    CHECK(entrances() == std::vector<Entity>{entrance});
    CHECK(world.get<Transform>(player).realm == home);
    // The flower overlaps the portal art here, but its centre is only in
    // suction range. The first tick pulls it without starting the charge.
    const Vec2 outside = (world.get<Transform>(player).position - spot).normalized();
    world.get<Transform>(player).position = spot + outside * kTeleporterArtRadius;
    h.step(1, {&client});
    CHECK(distance(world.get<Transform>(player).position, spot) < kTeleporterArtRadius);
    CHECK(!world.get<TeleporterState>(player).charging());
    world.get<Transform>(player).position = spot;
    // The old nest dwell was 600 ms. A portal must still be charging at 800 ms.
    h.step(static_cast<int>(800 / net::kTickMillis), {&client});
    CHECK(world.get<Transform>(player).realm == home);
    CHECK(world.get<TeleporterState>(player).portal == entrance);
    const auto self = client.view().entities().find(client.view().self().netId);
    CHECK(self != client.view().entities().end() && (self->second.state & net::StatePadCharging));
    CHECK(h.stepUntil({&client}, [&] { return world.get<Transform>(player).realm != home; }, 100));
    CHECK(!world.get<TeleporterState>(player).charging());
    CHECK_NEAR(world.get<TeleporterState>(player).cooldownUntilMillis,
               h.clock + kTeleporterCooldownMillis, 1.0);
    const Realm inside = world.get<Transform>(player).realm;
    const auto* map = h.server.worldMaps().forRealm(inside);
    CHECK(map && map->templateId() == "dungeon");
    CHECK(world.get<DungeonEntrance>(entrance).claimed);
    if (!map || inside == home) return;
    CHECK_EQ(map->playerSpawns().size(), 1u);
    if (map->playerSpawns().empty()) return;
    const auto& start = *map->playerSpawns().front();
    CHECK(!start.pickable);
    CHECK(start.contains(world.get<Transform>(player).position));
    CHECK(!h.server.terrain().blocked({7.5 * 256, 7.5 * 256}, inside)); // bridge over water

    int regions = 0;
    for (const auto& area : map->elements()) {
        CHECK(!area.isSpawnBand()); // no ambient refills
        if (!area.isMobRegion()) continue;
        ++regions;
        int inhabitants = 0;
        Query<DungeonDweller, Transform>{world}.each([&](Entity e, DungeonDweller& mob, Transform& at) {
            if (at.realm != inside || !area.contains(at.position)) return;
            CHECK(mob.entrance == entrance);
            CHECK(!world.has<DungeonEntrance>(e));
            ++inhabitants;
        });
        CHECK(inhabitants > 0);
    }
    CHECK_EQ(regions, 6);
    CHECK(h.stepUntil({&client}, [&] { return client.view().realm() == inside; }));
    CHECK_EQ(client.terrain().tileCols(inside), map->width());
    CHECK_EQ(client.terrain().tileRows(inside), map->height());

    // Another Key cannot open a nested dungeon. It stays equipped and
    // can be returned to the bag without losing a copy.
    client.setLoadoutSlot(0, key, Rarity::Rare);
    CHECK(h.stepUntil({&client}, [&] { return client.profile().loadout[0].petalIndex == key; }));
    h.step(5, {&client});
    CHECK(world.get<Loadout>(player).slots[0].configIndex == key);
    CHECK(entrances() == std::vector<Entity>{entrance});
    Query<DungeonEntrance, Transform>{world}.each([&](Entity, DungeonEntrance&, Transform& at) {
        CHECK(at.realm != inside);
    });
    client.setLoadoutSlot(0, kNoPetal, Rarity::Common);
    CHECK(h.stepUntil({&client}, [&] {
        return client.profile().loadout[0].empty() && client.profile().stackCount(key, Rarity::Rare) == 1;
    }));

    // Clearing the instance closes the entrance and returns the player home.
    std::vector<Entity> dwellers;
    Query<DungeonDweller>{world}.each([&](Entity e, DungeonDweller& mob) {
        if (mob.entrance == entrance) dwellers.push_back(e);
    });
    Entity boss = NULL_ENTITY;
    for (const Entity e : dwellers) {
        if (world.has<NestQueen>(e)) {
            CHECK(boss == NULL_ENTITY);
            boss = e;
            CHECK_EQ(world.get<MobType>(boss).rarity, Rarity::Rare);
        } else {
            world.destroy(e);
        }
    }
    CHECK(boss != NULL_ENTITY);
    h.step(2, {&client});
    CHECK(!world.has<Dead>(entrance) && world.isAlive(entrance));
    if (boss != NULL_ENTITY) world.destroy(boss);
    CHECK(h.stepUntil({&client}, [&] { return world.get<Transform>(player).realm == home; },
                      7 * net::kTicksPerSecond));
    CHECK(h.stepUntil({&client}, [&] { return client.view().realm() == home; }));
    CHECK(entrances().empty());
    CHECK_EQ(client.profile().stackCount(key, Rarity::Rare), 1u);
}

TEST(dungeon_keys_in_a_starting_loadout_are_spent_once_and_stay_spent_on_disk) {
    Harness h("dungeon-key-start", [](const std::string& path) {
        seedUser(path, "keeper", "password7");
        testsupport::seedStack(path, "keeper", "petal_dungeon_key", Rarity::Apex, 2);
    }, testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(testsupport::loginAs(h, client, "keeper", "password7"));
    const auto key = content().petalIndex("dungeon_key");
    client.setLoadoutSlot(0, key, Rarity::Apex);
    client.setLoadoutSlot(1, key, Rarity::Apex);
    CHECK(h.stepUntil({&client}, [&] {
        const auto& slots = client.profile().loadout;
        return slots.size() >= 2 && slots[0].petalIndex == key && slots[1].petalIndex == key;
    }));
    client.joinGame(1280, 720);
    World& world = h.server.world();
    CHECK(h.stepUntil({&client}, [&] {
        const auto& slots = client.profile().loadout;
        return client.status() == NetClient::Status::Playing && slots[0].empty() && slots[1].empty();
    }));
    const auto entrances = [&] {
        int count = 0;
        Query<DungeonEntrance, Transform>{world}.each([&](Entity e, DungeonEntrance&, Transform& at) {
            if (at.realm != Realm::Overworld) return;
            CHECK(world.get<MobType>(e).rarity == Rarity::Ultra);
            CHECK(world.get<DungeonEntrance>(e).keyRarity == Rarity::Apex);
            CHECK_NEAR(world.get<Body>(e).radius, kTeleporterArtRadius, 1e-6);
            ++count;
        });
        return count;
    };
    CHECK_EQ(entrances(), 2);
    client.swapLoadoutRows();
    client.swapLoadoutRows();
    h.step(10, {&client});
    CHECK_EQ(entrances(), 2);
    CHECK_EQ(client.profile().stackCount(key, Rarity::Apex), 0u);

    Database reopened;
    std::string error;
    CHECK(reopened.load(h.dbPath, error));
    const auto* account = reopened.findUser("keeper");
    const auto* saved = account ? reopened.findProgress(account->id) : nullptr;
    if (!saved) { CHECK(false); return; }
    CHECK_EQ(saved->itemCount(Rarity::Apex, "petal_dungeon_key"), 0);
    for (const auto& slot : saved->loadout) CHECK(!slot || slot->petalType != "dungeon_key");
}

// Check that a loadout edit keeps the XP earned since the last save.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_loadout_edit_keeps_the_xp_earned_since_the_last_save) {
    // A kill pays the live body; the account record only catches up on the
    // 30-second autosave. A number-key petal swap re-applies the account to
    // the body, and that used to re-seed XP from the record as well: the HUD
    // showed the new level for a few frames, then fell back to the saved one,
    // and the next save wrote the rewound figure over the XP for good.
    Harness h("loadout-keeps-xp");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestRegister("grinder", "hunter2!");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    client.joinGame(1280, 720);
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.view().self().netId != 0; }));

    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, NetId> people{world};
    // Find the matching player.
    // Callback time O(1), space O(1).
    people.each([&](Entity e, PlayerTag&, NetId& id) {
        if (id.value == client.view().self().netId) body = e;
    });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    // Earned on the body, the way a kill pays it. The record still says zero.
    const double earned = xpForNextLevel(1) + xpForNextLevel(2);
    const int level = levelFromTotalXp(earned).level;
    CHECK_EQ(level, 3);
    world.get<PlayerProgress>(body).totalXp = earned;
    world.get<PlayerProgress>(body).level = level;
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.view().self().totalXp == earned; }));

    // Both edit paths: the number-key swap and a drag onto the bar.
    client.swapLoadoutSlots(0, kLoadoutActiveSlots);
    h.step(10, {&client});
    client.setLoadoutSlot(1, kNoPetal, Rarity::Common);
    h.step(10, {&client});

    CHECK_NEAR(world.get<PlayerProgress>(body).totalXp, earned, 1e-9);
    CHECK_EQ(world.get<PlayerProgress>(body).level, level);
    CHECK_NEAR(client.view().self().totalXp, earned, 1e-9);
    CHECK_EQ(levelFromTotalXp(client.view().self().totalXp).level, level);
    // The stats the edit re-derives come off the live level, not the saved one.
    CHECK(world.get<Health>(body).max > maxHealthForLevel(1));

    // And the XP is still there to be saved when the flower leaves.
    client.leaveGame();
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    const Account* account = h.server.database().findUser("grinder");
    CHECK(account != nullptr);
    if (account == nullptr) return;
    const PlayerRecord* saved = h.server.database().findProgress(account->id);
    CHECK(saved != nullptr);
    if (saved != nullptr) CHECK_NEAR(saved->totalXp, earned, 1e-9);
}

// Check that a wax is put down through the real server loop and arrives loose.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_wax_is_put_down_through_the_real_server_loop_and_arrives_loose) {
    // No bots: a bot standing on the join point would walk into the slab.
    Harness h("wax-loop", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginNew(h, client, "chandler", "long-enough-password"));
    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    Entity player = NULL_ENTITY;
    Query<PlayerTag> players{world};
    // Inspect each player.
    // Callback time O(1), space O(1).
    players.each([&](Entity e, PlayerTag&) { player = e; });
    CHECK(player != NULL_ENTITY);
    if (player == NULL_ENTITY) return;
    // Nothing on the map gets to end the test early by killing the flower
    // while its wax serves the thirty-second equip reload.
    world.get<Health>(player).invulnerableUntilMillis = 1e18;
    LoadoutSlot& slot = world.get<Loadout>(player).slots[0];
    slot.configIndex = content().petalIndex(kWaxPetalId);
    slot.rarity = Rarity::Rare;

    Entity wax = NULL_ENTITY;
    // Check the loose petals.
    // Callback time O(petals), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        Query<LoosePetal> loose{world};
        // Inspect each loose.
        // Callback time O(1), space O(1).
        loose.each([&](Entity e, LoosePetal&) { wax = e; });
        return wax != NULL_ENTITY;
    }, 1000));
    if (wax == NULL_ENTITY) return;
    CHECK_NEAR(world.get<Body>(wax).radius, 90.0, 1e-9);
    CHECK_EQ(world.get<PetalInstance>(wax).owner, player);

    // On the wire it is a loose petal at its full radius, which is what the
    // client sizes, layers and smooths it by.
    const RemoteEntity* seen = nullptr;
    // Check the expected seen.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        for (const auto& entry : client.view().entities()) {
            if (entry.second.kind == net::EntityKind::Petal && entry.second.isLoosePetal()) {
                seen = &entry.second;
            }
        }
        return seen != nullptr;
    }, 20));
    if (seen == nullptr) return;
    CHECK(!seen->isRingPetal());
    CHECK_NEAR(seen->radius, 90.0, 0.01);
}

// Check that spaceship shots bring at most three glitch flowers through the real server loop.
// Time O(setup + ticks * tickCost), space O(state).
TEST(spaceship_shots_bring_at_most_three_glitch_flowers_through_the_real_server_loop) {
    // The unit tests drive each half on its own -- combat books the landing,
    // the ring answers it. This fires real shots through the server's tick,
    // from a spaceship in every slot, so the cap is the flower's and not each
    // slot's. The spaceship is the test's own -- a summoning shot capped at
    // three -- so the cap under test is the one written here, whatever the
    // shipped spaceship does.
    const std::string dir = flix::testsupport::stageDataDirWithPetals("spaceship", R"JSON({
      "test_spaceship": {"name": "Test Spaceship", "damage": 15, "health": 5, "size": 1,
        "cooldown": 5000, "count": 1,
        "projectile": {"count": 1, "distance": 700, "speed": 350, "spreadAngle": 0,
          "seekRange": 1000, "seekCone": 0.7853981633974483,
          "summonMobType": "glitch_flower", "summonMax": 3}}
    })JSON");
    if (dir.empty()) { CHECK(false); return; }
    // Removed on every way out, and only after the server reading it is gone.
    struct Cleanup {
        std::string dir;
        // Clean up after the test.
        // Time O(bytes), space O(bytes).
        ~Cleanup() { flix::testsupport::removeDataDir(dir); }
    } cleanup{dir};
    Harness h("spaceship", {}, dir, 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(flix::testsupport::loginNew(h, client, "astronaut", "long-enough-password"));
    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    Entity player = NULL_ENTITY;
    Query<PlayerTag> players{world};
    // Inspect each player.
    // Callback time O(1), space O(1).
    players.each([&](Entity e, PlayerTag&) { player = e; });
    CHECK(player != NULL_ENTITY);
    if (player == NULL_ENTITY) return;
    world.get<Health>(player).invulnerableUntilMillis = 1e18;
    const Realm realm = world.get<Transform>(player).realm;
    Loadout& loadout = world.get<Loadout>(player);
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        LoadoutSlot& slot = loadout.slots[static_cast<std::size_t>(i)];
        slot.configIndex = content().petalIndex("test_spaceship");
        slot.rarity = Rarity::Super;
    }
    net::InputFrame attack;
    attack.sequence = 1;
    attack.flags = net::InputAttack;
    client.sendInput(attack);

    // Wild mobs held in a ring around the flower, out past its petals and well
    // inside a shot's reach, so whichever way a spaceship faces when it fires
    // there is one ahead of it. Too tough to die, so none runs out.
    std::vector<Entity> targets;
    // Check whether the count matches.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        targets.clear();
        Query<MobTag, Transform, Health> mobs{world};
        mobs.without<Pet, BodySegment, Intangible>();
        // Collect matching mobs.
        // Callback time O(1), space O(1) (amortized).
        mobs.each([&](Entity e, MobTag&, Transform& transform, Health&) {
            // Plain bodies only: a dandelion's seed ring stands between it and
            // a shot, and a boss is its own fight. Which mobs the spawner put
            // down first is luck, so the test picks rather than takes.
            if (world.has<MobPetalRing>(e)) return;
            if (isBossRarity(world.get<MobType>(e).rarity)) return;
            if (transform.realm == realm && targets.size() < 8) targets.push_back(e);
        });
        return targets.size() >= 4;
    }, 400));
    if (targets.size() < 4) return;
    // And unarmoured: whichever mobs the spawner happened to put down first
    // may be high-tier ones, whose armour would turn every shot away.
    for (const Entity target : targets) {
        world.get<Health>(target) = Health{1e15, 1e15, 0.0, 0.0};
        if (Armor* armor = world.tryGet<Armor>(target)) armor->amount = 0.0;
    }
    // Hold the target at the center of the test area.
    // Callback time O(targets), space O(1).
    const auto pin = [&] {
        const Vec2 centre = world.get<Transform>(player).position;
        for (std::size_t i = 0; i < targets.size(); ++i) {
            Transform* transform = world.tryGet<Transform>(targets[i]);
            if (transform == nullptr) continue;
            const double angle = kTau * static_cast<double>(i) / static_cast<double>(targets.size());
            transform->position = centre + Vec2::fromAngle(angle, 400.0);
            if (Motion* motion = world.tryGet<Motion>(targets[i])) motion->velocity = {0, 0};
        }
    };

    const std::uint16_t glitchFlower = content().mobIndex("glitch_flower");
    int most = 0;
    // Get the summoned.
    // Callback time O(pets), space O(1).
    const auto summoned = [&] {
        int count = 0;
        Query<Pet, MobType> pets{world};
        // Count matching pets.
        // Callback time O(1), space O(1).
        pets.each([&](Entity, Pet& pet, MobType& type) {
            if (pet.owner == player && type.configIndex == glitchFlower) ++count;
        });
        most = std::max(most, count);
        return count;
    };
    // Check the expected summoned.
    // Callback time O(targets + pets), space O(1).
    CHECK(h.stepUntil({&client}, [&] { pin(); return summoned() == 3; }, 1500));
    const std::vector<Entity> firstThree = world.get<PetalSlotState>(player).shotSummons;
    CHECK_EQ(firstThree.size(), std::size_t(3));
    if (firstThree.size() != 3) return;

    // Landings at the cap bring no fourth: they move the oldest out to where
    // they hit, which sends it, still standing, to the back of the line.
    const Entity oldest = firstThree.front();
    // Check whether the entity is still alive.
    // Callback time O(targets + pets), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        pin();
        summoned();
        const std::vector<Entity>& now = world.get<PetalSlotState>(player).shotSummons;
        return world.isAlive(oldest) && !now.empty() && now.back() == oldest;
    }, 1500));
    CHECK_EQ(most, 3);
}

// Check that a squadmate's kill earns a totem stack through the real server loop.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_squadmates_kill_earns_a_totem_stack_through_the_real_server_loop) {
    // The mate wears the totem and kills nothing; the leader, wearing none,
    // kills a mob beside them. The kill is the leader's, the stack the mate's.
    const std::string dir = flix::testsupport::stageDataDirWithPetals("totem-squad", R"JSON({
      "test_totem": {"name": "Test Totem", "damage": 10, "health": 10, "size": 1.3,
        "cooldown": 2500, "count": 1, "killHeal": 1, "killHealDuration": 10000,
        "defendOnly": true, "ignoresMobs": true}
    })JSON");
    if (dir.empty()) { CHECK(false); return; }
    struct Cleanup {
        std::string dir;
        // Clean up after the test.
        // Time O(bytes), space O(bytes).
        ~Cleanup() { flix::testsupport::removeDataDir(dir); }
    } cleanup{dir};
    Harness h("totem-squad", {}, dir, 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient lead, mate;
    CHECK(flix::testsupport::loginNew(h, lead, "leader", "long-enough-password"));
    CHECK(flix::testsupport::loginNew(h, mate, "matey", "long-enough-password"));
    lead.sendChat("/squad-create");
    h.step(5, {&lead, &mate});
    lead.sendChat("/squad invite matey");
    h.step(5, {&lead, &mate});
    mate.sendChat("/squad-accept");
    // Check whether both are in the squad.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&lead, &mate}, [&] { return lead.squad().members.size() == 2; }));
    lead.joinGame(1280, 720);
    mate.joinGame(1280, 720);
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&lead, &mate}, [&] {
        return lead.status() == NetClient::Status::Playing &&
               mate.status() == NetClient::Status::Playing;
    }));

    World& world = h.server.world();
    const Entity leader = flix::testsupport::GameServerPeer::bodyOf(h.server, "leader");
    const Entity matey = flix::testsupport::GameServerPeer::bodyOf(h.server, "matey");
    CHECK(leader != NULL_ENTITY && matey != NULL_ENTITY);
    if (leader == NULL_ENTITY || matey == NULL_ENTITY) return;
    for (const Entity e : {leader, matey}) world.get<Health>(e).invulnerableUntilMillis = 1e18;
    // Same realm, but well clear of the mob, so only the leader can land
    // the blow -- the mate's stack can only be the squad's.
    world.get<Transform>(matey).position = world.get<Transform>(leader).position + Vec2{400.0, 0.0};
    const Realm realm = world.get<Transform>(leader).realm;
    CHECK(world.get<Transform>(matey).realm == realm);
    // The mate wears the totem and nothing else, so it can kill nothing
    // itself: any stack it gets is a squadmate's kill.
    for (LoadoutSlot& s : world.get<Loadout>(matey).slots) s.configIndex = kNoPetal;
    LoadoutSlot& slot = world.get<Loadout>(matey).slots[0];
    slot.configIndex = content().petalIndex("test_totem");
    slot.rarity = Rarity::Rare;
    // Nor by bumping into one: a flower's body deals damage on contact.
    world.ensure<ContactDamage>(matey).amount = 0.0;

    Entity mob = NULL_ENTITY;
    // Find a mob in the realm.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&lead, &mate}, [&] {
        Query<MobTag, Transform> mobs{world};
        mobs.without<Pet, BodySegment, Intangible, NpcTag, RisesUndead>();
        // Find the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, Transform& at) {
            if (mob == NULL_ENTITY && at.realm == realm) mob = e;
        });
        return mob != NULL_ENTITY;
    }, 400));
    if (mob == NULL_ENTITY) return;
    CHECK(world.get<PetalSlotState>(matey).killHealStacks.empty());

    // Parked on the LEADER one hit from death, so the leader's body or
    // petals land the blow; the mate stays put beside it.
    // Check whether the mate holds a stack.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&lead, &mate}, [&] {
        if (!world.get<PetalSlotState>(matey).killHealStacks.empty()) return true;
        world.ensure<ContactDamage>(matey).amount = 0.0;
        if (!world.isAlive(mob) || world.has<Dead>(mob)) return false;
        world.get<Transform>(mob).position = world.get<Transform>(leader).position;
        world.get<Health>(mob).max = 1.0;
        world.get<Health>(mob).current = 1.0;
        world.get<Health>(mob).invulnerableUntilMillis = 0;
        if (world.has<Armor>(mob)) world.get<Armor>(mob).amount = 0.0;
        return false;
    }, 200));
    // The stack is the squad's and nobody else's: the leader made the kill,
    // and the mate -- who has no way to kill -- has none of its own.
    // Count an account's kills.
    // Callback time O(mobs * tiers), space O(1).
    const auto kills = [&](const char* name) {
        const PlayerRecord& r = flix::testsupport::GameServerPeer::record(h.server, name);
        double n = 0;
        for (const std::string& id : r.mobKills.keys())
            for (const std::string& tier : r.mobKills[id].keys()) n += r.mobKills[id][tier].asDouble(0);
        return n;
    };
    CHECK(kills("leader") >= 1.0);
    CHECK_NEAR(kills("matey"), 0.0, 1e-9);
}

// Check that a totem kill earns a heal stack through the real server loop.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_totem_kill_earns_a_heal_stack_through_the_real_server_loop) {
    // The unit tests hand out stacks themselves. This kills a mob through the
    // server's tick with a totem on the bar, so the kill is the one combat
    // credits. The totem is the test's own: one that heals after a kill.
    const std::string dir = flix::testsupport::stageDataDirWithPetals("totem", R"JSON({
      "test_totem": {"name": "Test Totem", "damage": 10, "health": 10, "size": 1.3,
        "cooldown": 2500, "count": 1, "killHeal": 1, "killHealDuration": 10000,
        "defendOnly": true, "ignoresMobs": true}
    })JSON");
    if (dir.empty()) { CHECK(false); return; }
    // Removed on every way out, and only after the server reading it is gone.
    struct Cleanup {
        std::string dir;
        // Clean up after the test.
        // Time O(bytes), space O(bytes).
        ~Cleanup() { flix::testsupport::removeDataDir(dir); }
    } cleanup{dir};
    Harness h("totem", {}, dir, 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(flix::testsupport::loginNew(h, client, "shaman", "long-enough-password"));
    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    Entity player = NULL_ENTITY;
    Query<PlayerTag> players{world};
    // Inspect each player.
    // Callback time O(1), space O(1).
    players.each([&](Entity e, PlayerTag&) { player = e; });
    CHECK(player != NULL_ENTITY);
    if (player == NULL_ENTITY) return;
    world.get<Health>(player).invulnerableUntilMillis = 1e18;
    const Realm realm = world.get<Transform>(player).realm;
    LoadoutSlot& slot = world.get<Loadout>(player).slots[0];
    slot.configIndex = content().petalIndex("test_totem");
    slot.rarity = Rarity::Rare;

    Entity mob = NULL_ENTITY;
    // Check the matching mob.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        Query<MobTag, Transform> mobs{world};
        mobs.without<Pet, BodySegment, Intangible, NpcTag, RisesUndead>();
        // Find the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, Transform& at) {
            if (mob == NULL_ENTITY && at.realm == realm) mob = e;
        });
        return mob != NULL_ENTITY;
    }, 400));
    if (mob == NULL_ENTITY) return;
    CHECK(world.get<PetalSlotState>(player).killHealStacks.empty());

    // Parked on the flower one hit from death, as the kill-ledger test does.
    // Check whether the entity was removed.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        if (!world.get<PetalSlotState>(player).killHealStacks.empty()) return true;
        if (!world.isAlive(mob) || world.has<Dead>(mob)) return false;
        world.get<Transform>(mob).position = world.get<Transform>(player).position;
        world.get<Health>(mob).max = 1.0;
        world.get<Health>(mob).current = 1.0;
        world.get<Health>(mob).invulnerableUntilMillis = 0;
        if (world.has<Armor>(mob)) world.get<Armor>(mob).amount = 0.0;
        return false;
    }, 200));
    CHECK(!world.isAlive(mob) || world.has<Dead>(mob));
}

// Check that a yin yang turns a cpp into a cminus through the real server loop.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_yin_yang_turns_a_cpp_into_a_cminus_through_the_real_server_loop) {
    // Combat books the hit and the spawner makes the swap, each tested on its
    // own; this runs a ring of yin yangs into a C++ through the server's tick
    // and asks the client what it now sees.
    Harness h("yin-yang", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(flix::testsupport::loginNew(h, client, "taijitu", "long-enough-password"));
    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    Entity player = NULL_ENTITY;
    Query<PlayerTag> players{world};
    // Inspect each player.
    // Callback time O(1), space O(1).
    players.each([&](Entity e, PlayerTag&) { player = e; });
    CHECK(player != NULL_ENTITY);
    if (player == NULL_ENTITY) return;
    world.get<Health>(player).invulnerableUntilMillis = 1e18;
    const Realm realm = world.get<Transform>(player).realm;
    Loadout& loadout = world.get<Loadout>(player);
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        LoadoutSlot& slot = loadout.slots[static_cast<std::size_t>(i)];
        slot.configIndex = content().petalIndex("yin_yang");
        slot.rarity = Rarity::Common;
    }

    // A C++ comes out of the computer group, one roll in a hundred, so a
    // spawner-made mob is made one: the component set it arrives with is the
    // spawner's, the type is the only thing set here.
    const std::uint16_t cpp = content().mobIndex("c++");
    const std::uint16_t cMinus = content().mobIndex("c--");
    CHECK(cpp != kInvalidIndex && cMinus != kInvalidIndex);
    Entity mob = NULL_ENTITY;
    // Check the matching mob.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        Query<MobTag, Transform, AmbientMob> mobs{world};
        mobs.without<Pet, BodySegment, Intangible, MobPetalRing, Spawner, NestWaves>();
        // Find the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, Transform& transform, AmbientMob&) {
            if (mob == NULL_ENTITY && transform.realm == realm) mob = e;
        });
        return mob != NULL_ENTITY;
    }, 400));
    if (mob == NULL_ENTITY) return;
    world.get<MobType>(mob).configIndex = cpp;
    world.get<Replicated>(mob).typeIndex = cpp;
    // Too tough to die, so the ring's hits turn it rather than kill it.
    world.get<Health>(mob) = Health{1e15, 1e15, 0.0, 0.0};
    const std::uint32_t cppNetId = world.get<NetId>(mob).value;

    Vec2 last;
    // Check whether the entity was removed.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        if (!world.isAlive(mob)) return true;
        last = world.get<Transform>(player).position + Vec2{70.0, 0.0};
        world.get<Transform>(mob).position = last;
        if (Motion* motion = world.tryGet<Motion>(mob)) motion->velocity = {0, 0};
        return false;
    }, 600));
    CHECK(!world.isAlive(mob));

    // A C-- stands where the C++ was, owing the flower that hit it.
    Entity turned = NULL_ENTITY;
    Query<MobTag, MobType, Transform> mobs{world};
    // Check the matching mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobTag&, MobType& type, Transform& transform) {
        if (type.configIndex == cMinus && distance(transform.position, last) < 100.0) turned = e;
    });
    CHECK(turned != NULL_ENTITY);
    if (turned == NULL_ENTITY) return;
    CHECK(!world.has<Dead>(turned));
    CHECK(world.get<Bounty>(turned).contributors().size() == 1);
    // The ring is still on it, and the client has a second to see it yet.
    world.get<Health>(turned) = Health{1e15, 1e15, 0.0, 0.0};

    // And the client sees the swap: the C++ gone, a C-- in its place.
    const std::uint32_t turnedNetId = world.get<NetId>(turned).value;
    // Check for the entity in the client view.
    // Callback time O(1), space O(1) (expected).
    CHECK(h.stepUntil({&client}, [&] {
        const auto& seen = client.view().entities();
        const auto now = seen.find(turnedNetId);
        return seen.find(cppNetId) == seen.end() && now != seen.end() &&
               now->second.typeIndex == cMinus;
    }, 30));
}

// Check that a divider splits a mob through the real server loop.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_divider_splits_a_mob_through_the_real_server_loop) {
    // Combat books the hit and the spawner makes the pieces, each tested on
    // their own; this runs a ring of dividers into a mob through the server's
    // tick and asks the client what it now sees. A petal of the test's own, so
    // the rule under test is the one keyed on the id, whatever the shipped
    // divider's numbers are.
    const std::string dir = flix::testsupport::stageDataDirWithPetals("divider", R"JSON({
      "divider": {"mechanics":{"divideMobs":true},
        "name": "Test Divider", "damage": 0, "health": null, "size": 1,
        "cooldown": 1500, "count": 1}
    })JSON");
    if (dir.empty()) { CHECK(false); return; }
    struct Cleanup {
        std::string dir;
        // Clean up after the test.
        // Time O(bytes), space O(bytes).
        ~Cleanup() { flix::testsupport::removeDataDir(dir); }
    } cleanup{dir};

    // Run the test with the divider in place.
    // Callback time O(pieces + players + T), space O(pieces + S) (amortized).
    const auto run = [&](const char* user, Rarity tier, int expected) {
        Harness h("divider", {}, dir, 0);
        if (!h.ready) { CHECK(false); return; }
        NetClient client;
        CHECK(flix::testsupport::loginNew(h, client, user, "long-enough-password"));
        client.joinGame(1280, 720);
        // Check whether the client is in the game.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

        World& world = h.server.world();
        Entity player = NULL_ENTITY;
        Query<PlayerTag> players{world};
        // Inspect each player.
        // Callback time O(1), space O(1).
        players.each([&](Entity e, PlayerTag&) { player = e; });
        CHECK(player != NULL_ENTITY);
        if (player == NULL_ENTITY) return;
        world.get<Health>(player).invulnerableUntilMillis = 1e18;
        const Realm realm = world.get<Transform>(player).realm;
        Loadout& loadout = world.get<Loadout>(player);
        for (int i = 0; i < kLoadoutActiveSlots; ++i) {
            LoadoutSlot& slot = loadout.slots[static_cast<std::size_t>(i)];
            slot.configIndex = content().petalIndex("divider");
            slot.rarity = tier;
        }

        Entity mob = NULL_ENTITY;
        // Check the matching mob.
        // Callback time O(mobs), space O(1).
        CHECK(h.stepUntil({&client}, [&] {
            Query<MobTag, MobType, Transform, AmbientMob> mobs{world};
            mobs.without<Pet, BodySegment, Intangible, MobPetalRing, Spawner, NestWaves>();
            // Find the matching mob.
            // Callback time O(1), space O(1).
            mobs.each([&](Entity e, MobTag&, MobType& type, Transform& transform, AmbientMob&) {
                if (mob == NULL_ENTITY && transform.realm == realm &&
                    rarityIndex(type.rarity) < rarityIndex(Rarity::Eternal) &&
                    dividerReaches(tier, type.rarity)) {
                    mob = e;
                }
            });
            return mob != NULL_ENTITY;
        }, 400));
        if (mob == NULL_ENTITY) return;
        // A figure nothing else has, which picks its pieces out of the world.
        const double toughness = 1e15;
        world.get<Health>(mob) = Health{toughness, toughness, 0.0, 0.0};
        const double radius = world.get<Body>(mob).radius;

        // Held against the flower until the ring reaches it. Nothing but the
        // divider's hit comes of it: the petal has no damage to swing with.
        std::array<std::uint32_t, kLoadoutActiveSlots> petalIds{};
        std::vector<std::uint32_t> cues;
        // Note the cues.
        // Callback time O(events), space O(1) (amortized).
        const auto noteCues = [&] {
            for (const ViewEvent& e : client.view().events()) {
                if (e.kind == net::EventKind::Killed) cues.push_back(e.netId);
            }
        };
        // Check the updated position.
        // Callback time O(slots + events), space O(1).
        CHECK(h.stepUntil({&client}, [&] {
            noteCues();
            if (world.has<DividedMob>(mob)) return true;
            for (const Entity petal : loadout.spawned) {
                const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
                const NetId* id = world.tryGet<NetId>(petal);
                if (instance != nullptr && id != nullptr && instance->slot < petalIds.size()) {
                    petalIds[instance->slot] = id->value;
                }
            }
            world.get<Transform>(mob).position = world.get<Transform>(player).position + Vec2{70.0, 0.0};
            if (Motion* motion = world.tryGet<Motion>(mob)) motion->velocity = {0, 0};
            return false;
        }, 900));
        CHECK(world.isAlive(mob));
        if (!world.isAlive(mob) || !world.has<DividedMob>(mob)) return;

        // The petal that did it broke; the slot is out for its reload.
        int spent = -1;
        for (int i = 0; i < kLoadoutActiveSlots; ++i) {
            if (loadout.slots[static_cast<std::size_t>(i)].broken) spent = i;
        }
        CHECK(spent >= 0);
        if (spent < 0) return;
        // And the client is told, so it plays the petal's death.
        const std::uint32_t brokenId = petalIds[static_cast<std::size_t>(spent)];
        // Check the expected broken ID.
        // Callback time O(items + events), space O(1).
        CHECK(h.stepUntil({&client}, [&] {
            noteCues();
            return std::find(cues.begin(), cues.end(), brokenId) != cues.end();
        }, 30));

        // Get the pieces of it.
        // Callback time O(entities), space O(1).
        const auto piecesOfIt = [&] {
            std::vector<Entity> pieces;
            Query<MobTag, DividedMob, Health> all{world};
            // Collect matching mobs.
            // Callback time O(1), space O(1) (amortized).
            all.each([&](Entity e, MobTag&, DividedMob&, Health& health) {
                if (health.max == toughness / expected) pieces.push_back(e);
            });
            return pieces;
        };
        const std::vector<Entity> pieces = piecesOfIt();
        CHECK_EQ(pieces.size(), static_cast<std::size_t>(expected));
        const double shrunk = radius / expected;
        for (const Entity piece : pieces) CHECK_NEAR(world.get<Body>(piece).radius, shrunk, 1e-9);

        // Standing clear of each other with the ring still on them: a petal
        // landing on a piece must not leave them stacked.
        const Vec2 flower = world.get<Transform>(player).position;
        std::vector<Vec2> holds;
        // Check the position of the player.
        // Callback time O(pieces^2), space O(1).
        const auto stood = [&] {
            for (std::size_t i = 0; i < pieces.size(); ++i) {
                for (std::size_t j = i + 1; j < pieces.size(); ++j) {
                    if (distance(world.get<Transform>(pieces[i]).position,
                                 world.get<Transform>(pieces[j]).position) < shrunk) {
                        return false;
                    }
                }
            }
            return true;
        };
        CHECK(stood());
        h.step(10, {&client});
        CHECK(stood());
        for (const Entity piece : pieces) {
            holds.push_back(world.get<Transform>(piece).position - flower);
        }

        // And the client sees every one of them, at the size it now is.
        // Check whether the entity was removed.
        // Callback time O(pieces), space O(1) (expected).
        CHECK(h.stepUntil({&client}, [&] {
            const auto& seen = client.view().entities();
            for (const Entity piece : pieces) {
                if (!world.isAlive(piece) || !world.has<NetId>(piece)) return false;
                const auto it = seen.find(world.get<NetId>(piece).value);
                if (it == seen.end() || std::fabs(it->second.radius - shrunk) > 1.0) return false;
            }
            return true;
        }, 60));

        // The slot comes back after its reload, and the pieces stay as they
        // are with the whole ring still on them.
        // Check whether the entity was removed.
        // Callback time O(pieces), space O(1).
        CHECK(h.stepUntil({&client}, [&] {
            for (std::size_t i = 0; i < pieces.size(); ++i) {
                if (!world.isAlive(pieces[i])) continue;
                world.get<Transform>(pieces[i]).position =
                    world.get<Transform>(player).position + holds[i];
            }
            return spent >= 0 && !loadout.slots[static_cast<std::size_t>(spent)].broken;
        }, 200));
        CHECK_EQ(piecesOfIt().size(), static_cast<std::size_t>(expected));
    };
    run("halver", Rarity::Rare, 2);
    run("quarterer", Rarity::Apex, 4);
}

// Check that a divider leaves a mob above its own rarity whole.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_divider_leaves_a_mob_above_its_own_rarity_whole) {
    const std::string dir = flix::testsupport::stageDataDirWithPetals("divider-cap", R"JSON({
      "divider": {"mechanics":{"divideMobs":true},
        "name": "Test Divider", "damage": 0, "health": null, "size": 1,
        "cooldown": 1500, "count": 1}
    })JSON");
    if (dir.empty()) { CHECK(false); return; }
    struct Cleanup {
        std::string dir;
        // Clean up after the test.
        // Time O(bytes), space O(bytes).
        ~Cleanup() { flix::testsupport::removeDataDir(dir); }
    } cleanup{dir};
    Harness h("divider-cap", {}, dir, 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(flix::testsupport::loginNew(h, client, "undersized", "long-enough-password"));
    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    Entity player = NULL_ENTITY;
    Query<PlayerTag> players{world};
    // Inspect each player.
    // Callback time O(1), space O(1).
    players.each([&](Entity e, PlayerTag&) { player = e; });
    CHECK(player != NULL_ENTITY);
    if (player == NULL_ENTITY) return;
    world.get<Health>(player).invulnerableUntilMillis = 1e18;
    const Realm realm = world.get<Transform>(player).realm;
    Loadout& loadout = world.get<Loadout>(player);
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        LoadoutSlot& slot = loadout.slots[static_cast<std::size_t>(i)];
        slot.configIndex = content().petalIndex("divider");
        slot.rarity = Rarity::Common;
    }

    Entity mob = NULL_ENTITY;
    // Check the matching mob.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        Query<MobTag, Transform, AmbientMob> mobs{world};
        mobs.without<Pet, BodySegment, Intangible, MobPetalRing, Spawner, NestWaves, AmbushNest,
                     DungeonEntrance>();
        // Find the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, Transform& transform, AmbientMob&) {
            if (mob == NULL_ENTITY && transform.realm == realm) mob = e;
        });
        return mob != NULL_ENTITY;
    }, 400));
    if (mob == NULL_ENTITY) return;
    world.get<MobType>(mob).rarity = Rarity::Uncommon;
    const double max = world.get<Health>(mob).max;
    // Keep the mob at its assigned position.
    // Callback time O(1), space O(1).
    const auto hold = [&] {
        world.get<Transform>(mob).position =
            world.get<Transform>(player).position + Vec2{70.0, 0.0};
        if (Motion* motion = world.tryGet<Motion>(mob)) motion->velocity = {0, 0};
    };

    // Long past the equip reload, the ring on it the whole time.
    for (int i = 0; i < 4 * net::kTicksPerSecond; ++i) {
        h.step(1, {&client});
        hold();
    }
    CHECK(world.isAlive(mob));
    if (!world.isAlive(mob)) return;
    CHECK(!world.has<DividedMob>(mob));
    CHECK_NEAR(world.get<Health>(mob).max, max, 1e-9);

    // The same ring on the same mob, now within its reach: it was only ever
    // the tier that stood in the way.
    world.get<MobType>(mob).rarity = Rarity::Common;
    // Check the mob state.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        hold();
        return world.has<DividedMob>(mob);
    }, 300));
}

// Check that inventory packet flood shares a budget across opcodes and recovers.
// Time O(setup + ticks * tickCost), space O(state).
TEST(inventory_packet_flood_shares_a_budget_across_opcodes_and_recovers) {
    Harness h("inventory-flood");
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(connectClient(h, client));
    client.requestRegister("flooder", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    CHECK(!client.profile().loadout[0].empty());
    // Invalid swaps still cost work and must consume the same bucket as a
    // different mutation. One TCP burst, before advancing the server clock.
    for (int i = 0; i < 100; ++i) client.swapLoadoutSlots(0, 0);
    client.setLoadoutSlot(0, kNoPetal, Rarity::Common);
    h.step(3, {&client});
    const Account* account = h.server.database().findUser("flooder");
    CHECK(account != nullptr);
    if (account == nullptr) return;
    const PlayerRecord* record = h.server.database().findProgress(account->id);
    CHECK(record != nullptr);
    if (record == nullptr) return;
    CHECK(record->loadout[0].has_value());
    // Excess packets are dropped, never queued to execute after a refill.
    h.step(30, {&client});
    CHECK(record->loadout[0].has_value());
    client.setLoadoutSlot(0, kNoPetal, Rarity::Common);
    // Check the updated loadout.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.profile().loadout[0].empty(); }));
    CHECK(!record->loadout[0].has_value());
}

// Check that admin yggdrasil bypasses and clears the bandage revive lock.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_yggdrasil_bypasses_and_clears_the_bandage_revive_lock) {
    // Bots off, as for the yggdrasil test above: the revive under test must
    // be Bob's.
    Harness h("admin-ygg-bandage", {}, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient alice, bob;
    CHECK(flix::testsupport::loginNew(h, alice, "alice", "password1"));
    CHECK(flix::testsupport::loginNew(h, bob, "bob", "password2"));
    alice.joinGame(1280, 720, {}, "alice");
    bob.joinGame(1280, 720, {}, "bob");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        return alice.status() == NetClient::Status::Playing &&
               bob.status() == NetClient::Status::Playing;
    }));

    World& world = h.server.world();
    Entity aliceBody = NULL_ENTITY;
    Entity bobBody = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount, Transform> bodies{world};
    // Find the player by account.
    // Callback time O(1), space O(1).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount& account, Transform&) {
        if (account.username == "alice") aliceBody = e;
        else if (account.username == "bob") bobBody = e;
    });
    CHECK(aliceBody != NULL_ENTITY);
    CHECK(bobBody != NULL_ENTITY);
    if (aliceBody == NULL_ENTITY || bobBody == NULL_ENTITY) return;

    // Alice's bandage is holding her up past a killing blow, for one more
    // second. Her own client sees her wrapped.
    world.get<Health>(aliceBody).current = 1.0;
    world.add<Undead>(aliceBody, Undead{h.clock + 1000.0, NULL_ENTITY, 30000.0, 0.25});
    // Check the local player in the client view.
    // Callback time O(1), space O(1) (expected).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        const auto mine = alice.view().entities().find(alice.view().self().netId);
        return mine != alice.view().entities().end() && (mine->second.faceFlags & FaceUndead);
    }));
    CHECK(!alice.dead());

    // Then the time is up, and she goes down.
    // Check whether the player has died.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] { return alice.dead(); }));
    CHECK(world.has<Dead>(aliceBody));
    CHECK(!world.has<Undead>(aliceBody));
    const double diedAt = h.clock;

    // Bob stands over her with a yggdrasil out, and it raises nothing while
    // the lock lasts.
    const Vec2 corpse = world.get<Transform>(aliceBody).position;
    world.get<Transform>(bobBody).position = corpse + Vec2{30, 0};
    world.get<Transform>(bobBody).realm = world.get<Transform>(aliceBody).realm;
    const std::uint16_t yggdrasil = content().petalIndex("yggdrasil");
    CHECK(yggdrasil != kInvalidIndex);
    world.get<Loadout>(bobBody).slots[0].configIndex = yggdrasil;
    world.get<Loadout>(bobBody).slots[0].rarity = Rarity::Common;
    // Bob is kept standing and his yggdrasil kept out through the wait: a
    // wild mob wandering by may break it, which would put it on its 512 s
    // reload and prove nothing about the lock.
    // Keep the bob ready.
    // Callback time O(1), space O(1).
    const auto keepBobReady = [&] {
        world.get<Health>(bobBody).invulnerableUntilMillis = h.clock + 1000.0;
        LoadoutSlot& slot = world.get<Loadout>(bobBody).slots[0];
        slot.broken = false;
        slot.reloadReadyAtMillis = 0;
    };
    h.step(1, {&alice, &bob});
    keepBobReady();
    // Admin rarity can raise a bandage-locked corpse immediately.
    world.get<Loadout>(bobBody).slots[0].rarity = Rarity::Admin;
    // Once it has run out, the same petal raises her.
    // Check whether the player is alive.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice, &bob}, [&] {
        keepBobReady();
        return !alice.dead();
    }, static_cast<int>(10000.0 / net::kTickMillis)));
    CHECK(h.clock - diedAt < 30000.0);
    CHECK(!world.has<Unrevivable>(aliceBody));
    CHECK(!world.has<Dead>(aliceBody));
}
