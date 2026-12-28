// Friends and blocking end to end over loopback: the commands the friends menu
// sends, the lists every client involved is sent back, and what a star and a
// block each change for the other player.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <string>
#include <vector>

#include <unistd.h>

#include "server_harness.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

// Seed the friend accounts.
// Time O(bytes * log records), space O(bytes).
void seedFriends(const std::string& path) {
    seedUser(path, "ann", "password7");
    seedUser(path, "bob", "password7");
    seedUser(path, "cat", "password7");
}

// Send a command and wait for its answer.
// Time O(ticks * tickCost), space O(state).
bool answers(Harness& h, const std::vector<NetClient*>& all, NetClient& from, const std::string& line,
             const std::string& answer) {
    const std::uint64_t mark = from.chatSequence();
    from.sendChat(line);
    // Check for the expected answer.
    // Callback time O(n^3), space O(bytes).
    return h.stepUntil(all, [&] { return sawTextSince(from, mark, answer); }, 120);
}

} // namespace

// Check that a friend request is accepted and shown to both players.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_friend_request_is_accepted_and_shown_to_both_players) {
    Harness h("friends", seedFriends, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient ann, bob;
    CHECK(loginAs(h, ann, "ann", "password7"));
    CHECK(loginAs(h, bob, "bob", "password7"));
    const std::vector<NetClient*> all{&ann, &bob};

    CHECK(answers(h, all, ann, "/friend nobody", "No player named"));
    CHECK(answers(h, all, ann, "/friend ann", "You cannot do that to yourself."));
    CHECK(answers(h, all, ann, "/friend-accept bob", "has not sent you a friend request"));
    // Any capitalisation of a name is that account.
    CHECK(answers(h, all, ann, "/friend BOB", "Friend request sent to <b>bob</b>"));
    CHECK(answers(h, all, ann, "/friend bob", "already sent"));
    // Not friends until bob says so.
    CHECK(h.stepUntil(all, [&] { return bob.friends().requests.size() == 1; }));
    CHECK_EQ(bob.friends().requests[0].name, std::string("ann"));
    CHECK(bob.friends().friends.empty() && ann.friends().friends.empty());

    CHECK(answers(h, all, bob, "/friend-accept ann", "are now friends"));
    CHECK(h.stepUntil(all, [&] {
        return ann.friends().friends.size() == 1 && bob.friends().friends.size() == 1;
    }));
    CHECK(bob.friends().requests.empty());
    CHECK_EQ(ann.friends().friends[0].name, std::string("bob"));
    CHECK(ann.friends().friends[0].online);

    // Somebody who comes back is sent their list, and a friend who leaves is
    // shown to have.
    bob.disconnect();
    CHECK(h.stepUntil(all, [&] { return !ann.friends().friends[0].online; }));
    NetClient again;
    CHECK(loginAs(h, again, "bob", "password7"));
    CHECK(h.stepUntil({&ann, &again}, [&] {
        return again.friends().friends.size() == 1 && ann.friends().friends[0].online;
    }));

    // Unfriending takes it off both lists.
    CHECK(answers(h, {&ann, &again}, again, "/unfriend ann", "from your friends"));
    CHECK(h.stepUntil({&ann, &again}, [&] {
        return ann.friends().friends.empty() && again.friends().friends.empty();
    }));

    // Asking somebody who already asked you is a yes.
    CHECK(answers(h, {&ann, &again}, ann, "/friend bob", "Friend request sent"));
    CHECK(answers(h, {&ann, &again}, again, "/friend ann", "are now friends"));
}

// Check that a starred friend reads a private profile.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_starred_friend_reads_a_private_profile) {
    Harness h("friend-star", seedFriends, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient ann, bob;
    CHECK(loginAs(h, ann, "ann", "password7"));
    CHECK(loginAs(h, bob, "bob", "password7"));
    const std::vector<NetClient*> all{&ann, &bob};
    ann.requestSetProfileHidden(true);
    CHECK(h.stepUntil(all, [&] { return ann.profile().profileHidden; }));

    CHECK(answers(h, all, ann, "/friend-star bob", "is not your friend"));
    CHECK(answers(h, all, ann, "/friend bob", "Friend request sent"));
    CHECK(answers(h, all, bob, "/friend ann", "are now friends"));
    // A friend alone is still a stranger to it.
    CHECK(answers(h, all, bob, "/profile ann", "profile is private"));

    CHECK(answers(h, all, ann, "/friend-star bob", "Starred"));
    CHECK(h.stepUntil(all, [&] { return ann.friends().friends[0].starred; }));
    // The star is ann's: bob has given nobody one, and is not told of hers.
    CHECK(!bob.friends().friends[0].starred);
    // Past the one-a-second limit on profiles, which is on the wall clock.
    ::usleep(1100000);
    bob.sendChat("/profile ann");
    CHECK(h.stepUntil(all, [&] { return bob.playerProfileView().name == "ann"; }));

    CHECK(answers(h, all, ann, "/friend-star bob", "Unstarred"));
    ::usleep(1100000);
    CHECK(answers(h, all, bob, "/profile ann", "profile is private"));
}

// Check that a blocked player's messages are not shown.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_blocked_players_messages_are_not_shown) {
    Harness h("friend-block", seedFriends, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient ann, bob, cat;
    CHECK(loginAs(h, ann, "ann", "password7"));
    CHECK(loginAs(h, bob, "bob", "password7"));
    CHECK(loginAs(h, cat, "cat", "password7"));
    const std::vector<NetClient*> all{&ann, &bob, &cat};
    CHECK(answers(h, all, ann, "/friend bob", "Friend request sent"));
    CHECK(answers(h, all, bob, "/friend ann", "are now friends"));
    bob.sendChat("first words");
    CHECK(h.stepUntil(all, [&] { return sawText(ann, "first words"); }));

    CHECK(answers(h, all, ann, "/block bob", "Blocked <b>bob</b>"));
    CHECK(h.stepUntil(all, [&] { return ann.friends().blocked.size() == 1; }));
    CHECK(ann.friends().friends.empty());
    CHECK(h.stepUntil(all, [&] { return bob.friends().friends.empty(); }));
    // What he had already said went with him.
    CHECK(!sawText(ann, "first words"));

    // Everyone else still hears him, and he hears her.
    h.step(20, all);
    bob.sendChat("second words");
    CHECK(h.stepUntil(all, [&] { return sawText(cat, "second words"); }));
    h.step(5, all);
    CHECK(!sawText(ann, "second words"));
    ann.sendChat("still talking");
    CHECK(h.stepUntil(all, [&] { return sawText(bob, "still talking"); }));

    CHECK(answers(h, all, bob, "/w ann hello there", "not taking messages from you"));
    CHECK(!sawText(ann, "hello there"));
    // A request reads as sent and goes nowhere.
    CHECK(answers(h, all, bob, "/friend ann", "Friend request sent"));
    h.step(10, all);
    CHECK(ann.friends().requests.empty());

    // Nor is it in the backlog she signs back in to.
    ann.disconnect();
    h.step(5, {&bob, &cat});
    NetClient again;
    CHECK(loginAs(h, again, "ann", "password7"));
    CHECK(h.stepUntil({&again, &bob, &cat}, [&] { return sawText(again, "still talking"); }));
    CHECK(!sawText(again, "second words"));
    CHECK_EQ(again.friends().blocked.size(), std::size_t{1});

    const std::vector<NetClient*> later{&again, &bob, &cat};
    CHECK(answers(h, later, again, "/unblock bob", "Unblocked"));
    h.step(20, later);
    bob.sendChat("third words");
    CHECK(h.stepUntil(later, [&] { return sawText(again, "third words"); }));
}
