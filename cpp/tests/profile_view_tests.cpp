// `/profile [name]`, end to end over loopback.
//
// The card is read from the saved row, so it has to work for an account that
// is not signed in, and it has to say who is on. What goes over the wire is
// checked by the client reading it back: a field written in the wrong order
// would show here as a name in the level.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <string>
#include <vector>

#include "server_harness.h"
#include "test_data.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

/// The stack of `petalKey` at `rarity` in a card's bag, or 0.
/// Get the stack.
/// Time O(stacks + bytes), space O(bytes).
std::uint32_t stackOf(const PlayerProfileView& card, const char* petalKey, Rarity rarity) {
    const std::uint16_t index = petalIndexFromInventoryKey(petalKey);
    for (const Profile::Stack& stack : card.inventory) {
        if (stack.petalIndex == index && stack.rarity == rarity) return stack.count;
    }
    return 0;
}

} // namespace

// Check that profile shows an offline accounts saved card.
// Time O(setup + ticks * tickCost), space O(state).
TEST(profile_shows_an_offline_accounts_saved_card) {
    // Prepare the test inventory.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("profile-offline", [](const std::string& path) {
        seedUser(path, "asker", "password7");
        seedUser(path, "ghost", "password7");
        seedStack(path, "ghost", "petal_rose", Rarity::Legendary, 3);
        seedStack(path, "ghost", "petal_rose", Rarity::Common, 12);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient asker;
    CHECK(loginAs(h, asker, "asker", "password7"));
    asker.joinGame(1000, 800, {}, "Asker");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker}, [&] { return asker.status() == NetClient::Status::Playing; }));

    // Any capitalisation of the name finds the account.
    asker.sendChat("/profile GHOST");
    // Check whether the requested profile is visible.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker}, [&] { return asker.playerProfileView().name == "ghost"; }));
    CHECK(asker.takePlayerProfileRequest());
    CHECK(!asker.takePlayerProfileRequest());   // once per answer

    const PlayerProfileView& card = asker.playerProfileView();
    CHECK(!card.online);
    CHECK(card.level == 1);
    CHECK(card.totalXp == 0.0);
    CHECK(card.loadout.size() == static_cast<std::size_t>(kLoadoutSlots));
    CHECK(stackOf(card, "petal_rose", Rarity::Legendary) == 3);
    CHECK(stackOf(card, "petal_rose", Rarity::Common) == 12);
    // Rarest first, which is the order the card lays the bag out in.
    CHECK(!card.inventory.empty());
    if (!card.inventory.empty()) {
        CHECK(rarityIndex(card.inventory.front().rarity) >= rarityIndex(card.inventory.back().rarity));
    }
}

// Check that profile says who is online and defaults to yourself.
// Time O(setup + ticks * tickCost), space O(state).
TEST(profile_says_who_is_online_and_defaults_to_yourself) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("profile-online", [](const std::string& path) {
        seedUser(path, "asker", "password7");
        seedUser(path, "other", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient asker, other;
    CHECK(loginAs(h, asker, "asker", "password7"));
    CHECK(loginAs(h, other, "other", "password7"));
    asker.joinGame(1000, 800, {}, "Asker");
    other.joinGame(1000, 800, {}, "Other");
    // Check whether both clients are in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker, &other}, [&] {
        return asker.status() == NetClient::Status::Playing &&
               other.status() == NetClient::Status::Playing;
    }));

    asker.sendChat("/profile other");
    // Check whether the requested profile is visible.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker, &other}, [&] { return asker.playerProfileView().name == "other"; }));
    CHECK(asker.playerProfileView().online);

    // No name is the asker's own card. A second client, so the one-a-second
    // limit on the first is not what this waits on.
    other.sendChat("/profile");
    // Check whether the requested profile is visible.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker, &other}, [&] { return other.playerProfileView().name == "other"; }));
    CHECK(other.playerProfileView().online);
}

// Check that profile of a name that is no account is answered in chat.
// Time O(setup + ticks * tickCost), space O(state).
TEST(profile_of_a_name_that_is_no_account_is_answered_in_chat) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("profile-missing", [](const std::string& path) {
        seedUser(path, "asker", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient asker;
    CHECK(loginAs(h, asker, "asker", "password7"));
    asker.joinGame(1000, 800, {}, "Asker");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker}, [&] { return asker.status() == NetClient::Status::Playing; }));

    const std::uint64_t mark = asker.chatSequence();
    asker.sendChat("/profile nobody_by_this_name");
    // Check the player state.
    // Callback time O(n^3), space O(bytes).
    CHECK(h.stepUntil({&asker}, [&] {
        return sawTextSince(asker, mark, "No player named");
    }));
    // Nothing to open: the card state is still empty.
    CHECK(asker.playerProfileView().name.empty());
    CHECK(!asker.takePlayerProfileRequest());
}

// Check that a hidden profile is shown only to its owner and admins.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_hidden_profile_is_shown_only_to_its_owner_and_admins) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("profile-hidden", [](const std::string& path) {
        seedUser(path, "asker", "password7");
        seedUser(path, "shy", "password7");
        seedUser(path, "staff", "password7", /*admin=*/true);
        seedUser(path, "keeper", "password7");
        seedUser(path, "later", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient asker, shy, staff;
    CHECK(loginAs(h, asker, "asker", "password7"));
    CHECK(loginAs(h, shy, "shy", "password7"));
    CHECK(loginAs(h, staff, "staff", "password7"));
    asker.joinGame(1000, 800, {}, "Asker");
    shy.joinGame(1000, 800, {}, "Shy");
    staff.joinGame(1000, 800, {}, "Staff");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker, &shy, &staff}, [&] {
        return asker.status() == NetClient::Status::Playing &&
               shy.status() == NetClient::Status::Playing &&
               staff.status() == NetClient::Status::Playing;
    }));
    CHECK(!shy.profile().profileHidden);

    // The switch is answered with a Profile that says it is on.
    shy.requestSetProfileHidden(true);
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker, &shy, &staff}, [&] { return shy.profile().profileHidden; }));

    // Another player is told it is private, and given no card -- whatever
    // capitalisation of the name they type.
    const std::uint64_t mark = asker.chatSequence();
    asker.sendChat("/profile SHY");
    // Check for the private profile notice.
    // Callback time O(n^3), space O(bytes).
    CHECK(h.stepUntil({&asker, &shy, &staff}, [&] {
        return sawTextSince(asker, mark, "profile is private");
    }));
    CHECK(asker.playerProfileView().name.empty());
    CHECK(!asker.takePlayerProfileRequest());

    // The owner still sees their own, by name or without one.
    shy.sendChat("/profile shy");
    // Check whether the requested profile is visible.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker, &shy, &staff}, [&] { return shy.playerProfileView().name == "shy"; }));

    // So does an admin -- by the account's flag, not its name.
    staff.sendChat("/profile shy");
    // Check whether the requested profile is visible.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker, &shy, &staff}, [&] { return staff.playerProfileView().name == "shy"; }));

    // And a chat moderator, who is also told the account is muted. The owner
    // of a muted account is not.
    CHECK(say(h, staff, "/admin grant_mod keeper"));
    CHECK(!staff.playerProfileView().muted);
    NetClient keeper;
    CHECK(loginAs(h, keeper, "keeper", "password7"));
    CHECK(say(h, keeper, "/mod mute shy 10m"));
    keeper.sendChat("/profile shy");
    shy.sendChat("/profile");
    // Check whether the requested profile is visible.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&keeper, &shy}, [&] { return keeper.playerProfileView().name == "shy"; }));
    CHECK(keeper.playerProfileView().muted);
    h.step(20, {&keeper, &shy});
    CHECK(!shy.playerProfileView().muted);

    // Off again, and the card is everyone's. A fresh asker, so the
    // one-a-second limit on the first is not what this waits on.
    shy.requestSetProfileHidden(false);
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker, &shy, &staff}, [&] { return !shy.profile().profileHidden; }));
    NetClient later;
    CHECK(loginAs(h, later, "later", "password7"));
    later.joinGame(1000, 800, {}, "Later");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&later}, [&] { return later.status() == NetClient::Status::Playing; }));
    later.sendChat("/profile shy");
    // Check whether the requested profile is visible.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&later}, [&] { return later.playerProfileView().name == "shy"; }));
}

// Check that profile carries the accounts mob gallery.
// Time O(setup + ticks * tickCost), space O(state).
TEST(profile_carries_the_accounts_mob_gallery) {
    // Kills saved on the row, as the server keeps them: by mob id, then tier.
    // Create the test accounts.
    // Callback time O(log fields + T), space O(S).
    Harness h("profile-gallery", [](const std::string& path) {
        seedUser(path, "asker", "password7");
        seedUser(path, "hunter", "password7");
        Database db;
        std::string error;
        db.load(path, error);
        if (const Account* account = db.findUser("hunter")) {
            Json& kills = db.progress(account->id).mobKills;
            kills = Json::object();
            kills["ladybug"] = Json::object();
            kills["ladybug"]["common"] = 25;
            kills["ladybug"]["legendary"] = 2;
            kills["bee"] = Json::object();
            kills["bee"]["super"] = 1;
            kills["no_such_mob"] = Json::object();
            kills["no_such_mob"]["common"] = 9;
            db.markDirty();
            db.save();
        }
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient asker;
    CHECK(loginAs(h, asker, "asker", "password7"));
    asker.joinGame(1000, 800, {}, "Asker");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker}, [&] { return asker.status() == NetClient::Status::Playing; }));

    asker.sendChat("/profile hunter");
    // Check whether the requested profile is visible.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&asker}, [&] { return asker.playerProfileView().name == "hunter"; }));
    const PlayerProfileView& card = asker.playerProfileView();
    const std::uint16_t ant = content().mobIndex("ladybug");
    const std::uint16_t bee = content().mobIndex("bee");
    CHECK(ant != kInvalidIndex && bee != kInvalidIndex);
    CHECK_EQ(card.killCount(ant, Rarity::Common), 25u);
    CHECK_EQ(card.killCount(ant, Rarity::Legendary), 2u);
    CHECK_EQ(card.killCount(ant, Rarity::Rare), 0u);
    CHECK_EQ(card.killCount(bee, Rarity::Super), 1u);
    // The bag and the rest still read in order after the new block.
    CHECK(card.mobsKilled == 25.0 + 2.0 + 1.0 + 9.0);
}

// Check that profile shows saved builds only once the owner chooses to.
// Time O(setup + ticks * tickCost), space O(state).
TEST(profile_shows_saved_builds_only_once_the_owner_chooses_to) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("profile-builds", [](const std::string& path) {
        seedUser(path, "owner", "password7");
        seedUser(path, "first", "password7");
        seedUser(path, "second", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient owner, first, second;
    CHECK(loginAs(h, owner, "owner", "password7"));
    CHECK(loginAs(h, first, "first", "password7"));
    CHECK(loginAs(h, second, "second", "password7"));
    owner.joinGame(1000, 800, {}, "Owner");
    first.joinGame(1000, 800, {}, "First");
    second.joinGame(1000, 800, {}, "Second");
    const std::vector<NetClient*> all{&owner, &first, &second};
    // Check whether every client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] {
        return owner.status() == NetClient::Status::Playing &&
               first.status() == NetClient::Status::Playing &&
               second.status() == NetClient::Status::Playing;
    }));

    // Off until chosen: a saved build is not on the card.
    CHECK(!owner.profile().profileShowsBuilds);
    owner.saveLoadoutPreset(0);
    h.step(10, all);
    first.sendChat("/profile owner");
    // Check whether the requested profile is visible.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return first.playerProfileView().name == "owner"; }));
    CHECK(first.playerProfileView().builds.empty());

    // Turned on, the next card carries it, under its preset.
    owner.requestSetProfileShowsBuilds(true);
    // Check whether the server stored the choice.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return owner.profile().profileShowsBuilds; }));
    second.sendChat("/profile owner");
    // Check whether the requested profile is visible.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return second.playerProfileView().name == "owner"; }));
    const PlayerProfileView& card = second.playerProfileView();
    CHECK(card.builds.size() == 1);
    if (!card.builds.empty()) {
        CHECK(card.builds.front().first == 0);
        CHECK(card.builds.front().second.size() == static_cast<std::size_t>(kLoadoutSlots));
    }

    // And off again, it is gone from the card.
    owner.requestSetProfileShowsBuilds(false);
    // Check whether the server stored the choice.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return !owner.profile().profileShowsBuilds; }));
    owner.sendChat("/profile owner");
    // Check whether the requested profile is visible.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(all, [&] { return owner.playerProfileView().name == "owner"; }));
    CHECK(owner.playerProfileView().builds.empty());
}
