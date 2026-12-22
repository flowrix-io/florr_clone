// Skin likes, dislikes and favourites: where a vote is kept, who may cast one,
// and what every client is told about it.
//
// Votes live on the VOTER's account row and the counts are the server's tally
// of those rows, so these cases read both ends: the tally a client is sent,
// and the row the save will write.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "client/net_client.h"
#include "server/db.h"
#include "server_harness.h"
#include "shared/game/skin_format.h"

#include <string>
#include <vector>

using namespace flix;
using flix::testsupport::connectClient;
using flix::testsupport::browseAll;
using flix::testsupport::Harness;
using flix::testsupport::loginAs;
using flix::testsupport::loginNew;
using flix::testsupport::sawText;
using flix::testsupport::say;

namespace {

/// A skin that looks like nothing else in the catalog: a plain disc, told
/// apart by its colour, so the start-up fold leaves every one of them alone.
/// Render a disc.
/// Time O(bytes), space O(bytes).
CustomSkin disc(const char* id, const char* author, const char* fill, double createdAt) {
    SkinShape body;
    body.t = SkinShapeType::Circle;
    body.r = 20;
    body.fill = fill;
    CustomSkin skin;
    skin.id = id;
    skin.name = id;
    skin.author = author;
    skin.createdAt = createdAt;
    skin.shapes = {body};
    return skin;
}

/// Seeds `artist` (password hunter2!) and two skins of theirs.
/// Set up the catalog.
/// Time O(log fields + T), space O(S).
void seedCatalog(Database& db) {
    db.setPasswordCost(4);
    db.createUser("artist", "hunter2!");
    Json& catalog = db.rawTable("customSkins");
    catalog["sk_red"] = skinToJson(disc("sk_red", "artist", "#d01c1d", 100));
    catalog["sk_blue"] = skinToJson(disc("sk_blue", "artist", "#3a86ff", 200));
}

/// An account that may vote (GameServer::skinVoteRefusal): well past the
/// level, and older than the field that dates it. `hash` is the network it
/// was made from, as registration records it.
/// Set up the voter.
/// Time O(bytes + T), space O(bytes + S) (including createUser()).
std::string seedVoter(Database& db, const char* name, const std::string& hash = {}) {
    CreateResult created = db.createUser(name, "hunter2!", hash);
    if (!created.ok()) return {};
    created.account->createdAtMillis = 0;
    const std::string id = created.account->id;
    db.progress(id).totalXp = 100000;
    return id;
}

// Find the skin in the selected area.
// Time O(items * bytes), space O(bytes).
const CustomSkin* skinIn(const NetClient& client, const char* id) {
    return client.findSkin(id);
}

// Get the row.
// Time O(bytes), space O(bytes).
const PlayerRecord* rowOf(const Harness& h, const char* username) {
    const Account* account = h.server.database().findUser(username);
    return account ? h.server.database().findProgress(account->id) : nullptr;
}

} // namespace

// Check that a vote moves the tally for everyone and is kept on the voters row.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_vote_moves_the_tally_for_everyone_and_is_kept_on_the_voters_row) {
    // Prepare the test database.
    // Callback time O(T), space O(S) (including load() and seedCatalog()).
    Harness h("skin-votes", [](const std::string& path) {
        Database db;
        std::string error;
        db.load(path, error);
        seedCatalog(db);
        seedVoter(db, "fan");
        db.markDirty();
        db.save();
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient fan;
    NetClient watcher;
    CHECK(loginAs(h, fan, "fan", "hunter2!"));
    CHECK(loginNew(h, watcher, "watcher", "hunter2!"));
    CHECK(browseAll(h, watcher, {&fan}));
    CHECK(skinIn(watcher, "sk_red") != nullptr);

    fan.voteSkin("sk_red", SkinVote::Like);
    // Check the expected sk red.
    // Callback time O(items * bytes), space O(bytes).
    CHECK(h.stepUntil({&fan, &watcher}, [&] {
        const CustomSkin* seen = skinIn(watcher, "sk_red");
        return fan.skinVote("sk_red") == SkinVote::Like && seen && seen->likes == 1;
    }));
    CHECK(rowOf(h, "fan") && rowOf(h, "fan")->skinVotes.at("sk_red") == SkinVote::Like);
    // Only the skin voted on moved, and only on the voter's side.
    CHECK_EQ(skinIn(watcher, "sk_blue")->likes, 0u);
    CHECK(watcher.skinVote("sk_red") == SkinVote::None);

    // A vote is replaced, not added to.
    fan.voteSkin("sk_red", SkinVote::Dislike);
    // Check the expected likes.
    // Callback time O(items * bytes), space O(bytes).
    CHECK(h.stepUntil({&fan, &watcher}, [&] {
        const CustomSkin* seen = skinIn(watcher, "sk_red");
        return seen && seen->likes == 0 && seen->dislikes == 1;
    }));
    CHECK(fan.skinVote("sk_red") == SkinVote::Dislike);

    fan.voteSkin("sk_red", SkinVote::None);
    // Check the expected dislikes.
    // Callback time O(items * bytes), space O(bytes).
    CHECK(h.stepUntil({&fan, &watcher}, [&] {
        const CustomSkin* seen = skinIn(watcher, "sk_red");
        return seen && seen->dislikes == 0 && fan.skinVote("sk_red") == SkinVote::None;
    }));
    CHECK(rowOf(h, "fan")->skinVotes.empty());
}

// Check that a vote never touches the skin catalogs save text.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_vote_never_touches_the_skin_catalogs_save_text) {
    // The reason votes sit on the voter's row: the catalogue is one cached
    // blob in the file, and a vote that edited it would have every save after
    // it re-dump every skin.
    // Prepare the test database.
    // Callback time O(T), space O(S) (including load() and seedCatalog()).
    Harness h("skin-votes-cache", [](const std::string& path) {
        Database db;
        std::string error;
        db.load(path, error);
        seedCatalog(db);
        seedVoter(db, "fan");
        db.markDirty();
        db.save();
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    h.step(2, {});
    CHECK(h.server.database().tableTextCached("customSkins"));

    NetClient fan;
    CHECK(loginAs(h, fan, "fan", "hunter2!"));
    fan.voteSkin("sk_red", SkinVote::Like);
    fan.favoriteSkin("sk_blue", true);
    // Check the expected sk red.
    // Callback time O(bytes), space O(1).
    CHECK(h.stepUntil({&fan}, [&] {
        return fan.skinVote("sk_red") == SkinVote::Like && fan.isFavoriteSkin("sk_blue");
    }));
    CHECK(h.server.database().tableTextCached("customSkins"));
}

// Check that an author and a guest cannot vote but may star.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_author_and_a_guest_cannot_vote_but_may_star) {
    // Prepare the test database.
    // Callback time O(T), space O(S) (including load() and seedCatalog()).
    Harness h("skin-votes-refused", [](const std::string& path) {
        Database db;
        std::string error;
        db.load(path, error);
        seedCatalog(db);
        db.markDirty();
        db.save();
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient artist;
    CHECK(loginAs(h, artist, "artist", "hunter2!"));
    CHECK(browseAll(h, artist));
    artist.voteSkin("sk_red", SkinVote::Like);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&artist}, [&] { return sawText(artist, "can't vote on your own skin"); }));
    CHECK(rowOf(h, "artist")->skinVotes.empty());
    // Starring your own is only a bookmark.
    artist.favoriteSkin("sk_red", true);
    // Check the favorite skin setting.
    // Callback time O(bytes), space O(1).
    CHECK(h.stepUntil({&artist}, [&] { return artist.isFavoriteSkin("sk_red"); }));

    NetClient guest;
    CHECK(connectClient(h, guest));
    guest.requestGuest();
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&guest}, [&] { return guest.status() == NetClient::Status::LoggedIn; }));
    guest.voteSkin("sk_red", SkinVote::Dislike);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&guest}, [&] { return sawText(guest, "non-guest"); }));
    guest.favoriteSkin("sk_blue", true);
    // Check the favorite skin setting.
    // Callback time O(bytes), space O(1).
    CHECK(h.stepUntil({&guest}, [&] { return guest.isFavoriteSkin("sk_blue"); }));

    h.step(5, {&artist, &guest});
    const CustomSkin* red = skinIn(artist, "sk_red");
    CHECK(red && red->likes == 0 && red->dislikes == 0);
    CHECK(guest.skinVote("sk_red") == SkinVote::None);
}

// Check that votes and stars come back with the next sign in.
// Time O(setup + ticks * tickCost), space O(state).
TEST(votes_and_stars_come_back_with_the_next_sign_in) {
    // The tally is counted from the rows at start, so seeded rows are a
    // restart: three likes and a dislike that no running server ever saw.
    // Prepare the test database.
    // Callback time O(bytes + log strings + T), space O(bytes + S).
    Harness h("skin-votes-restart", [](const std::string& path) {
        Database db;
        std::string error;
        db.load(path, error);
        seedCatalog(db);
        const std::string fan = db.createUser("fan", "hunter2!").account->id;
        db.progress(fan).skinVotes["sk_blue"] = SkinVote::Like;
        db.progress(fan).favoriteSkins = {"sk_red", "sk_gone"};
        for (const char* name : {"one", "two"}) {
            const std::string id = db.createUser(name, "hunter2!").account->id;
            db.progress(id).skinVotes["sk_blue"] = SkinVote::Like;
            db.progress(id).skinVotes["sk_red"] = SkinVote::Dislike;
        }
        db.markDirty();
        db.save();
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient fan;
    CHECK(loginAs(h, fan, "fan", "hunter2!"));
    CHECK(browseAll(h, fan));
    CHECK_EQ(skinIn(fan, "sk_blue")->likes, 3u);
    CHECK_EQ(skinIn(fan, "sk_red")->dislikes, 2u);
    CHECK(fan.skinVote("sk_blue") == SkinVote::Like);
    CHECK(fan.isFavoriteSkin("sk_red"));
    // A star on a skin that is gone is not sent: there is no card for it.
    CHECK(!fan.isFavoriteSkin("sk_gone"));

    // Unstarred, it stays unstarred on the next sign-in too.
    fan.favoriteSkin("sk_red", false);
    // Check the favorite skin setting.
    // Callback time O(bytes), space O(1).
    CHECK(h.stepUntil({&fan}, [&] { return !fan.isFavoriteSkin("sk_red"); }));
    fan.disconnect();
    NetClient again;
    CHECK(loginAs(h, again, "fan", "hunter2!"));
    CHECK(browseAll(h, again));
    CHECK(!again.isFavoriteSkin("sk_red"));
    CHECK(again.skinVote("sk_blue") == SkinVote::Like);
}

// Check that taking a skin down forgets every vote and star on it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(taking_a_skin_down_forgets_every_vote_and_star_on_it) {
    // Prepare the test database.
    // Callback time O(T), space O(S) (including load() and seedCatalog()).
    Harness h("skin-votes-delete", [](const std::string& path) {
        Database db;
        std::string error;
        db.load(path, error);
        seedCatalog(db);
        seedVoter(db, "fan");
        db.markDirty();
        db.save();
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient fan;
    NetClient artist;
    CHECK(loginAs(h, fan, "fan", "hunter2!"));
    CHECK(loginAs(h, artist, "artist", "hunter2!"));
    CHECK(browseAll(h, fan, {&artist}));
    CHECK(browseAll(h, artist, {&fan}));
    fan.voteSkin("sk_red", SkinVote::Like);
    fan.favoriteSkin("sk_red", true);
    // Check whether the requested skin is present.
    // Callback time O(items * bytes), space O(bytes).
    CHECK(h.stepUntil({&fan, &artist}, [&] {
        return fan.isFavoriteSkin("sk_red") && skinIn(artist, "sk_red") &&
               skinIn(artist, "sk_red")->likes == 1;
    }));

    artist.deleteSkin("sk_red");
    // Check whether the requested skin is present.
    // Callback time O(items * bytes), space O(bytes).
    CHECK(h.stepUntil({&fan, &artist}, [&] { return skinIn(fan, "sk_red") == nullptr; }));
    CHECK(!fan.isFavoriteSkin("sk_red"));
    CHECK(fan.skinVote("sk_red") == SkinVote::None);
    const PlayerRecord* row = rowOf(h, "fan");
    CHECK(row && row->skinVotes.empty() && row->favoriteSkins.empty());
}

// Check that a new or low level account cannot vote but may take a vote back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_new_or_low_level_account_cannot_vote_but_may_take_a_vote_back) {
    // What makes a dislike-bomb cost something: every throwaway account would
    // have to be played to the level and then kept for a day.
    // Prepare the test database.
    // Callback time O(bytes + log strings + T), space O(bytes + S).
    Harness h("skin-votes-earned", [](const std::string& path) {
        Database db;
        std::string error;
        db.load(path, error);
        seedCatalog(db);
        // Levelled, but made just now -- and holding a vote from before the
        // rule, which it may still take back.
        const std::string young = db.createUser("young", "hunter2!").account->id;
        db.progress(young).totalXp = 100000;
        db.progress(young).skinVotes["sk_blue"] = SkinVote::Dislike;
        db.markDirty();
        db.save();
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient fresh;
    CHECK(loginNew(h, fresh, "fresh", "hunter2!"));
    CHECK(browseAll(h, fresh));
    fresh.voteSkin("sk_red", SkinVote::Dislike);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&fresh}, [&] { return sawText(fresh, "Reach level 15"); }));
    CHECK(rowOf(h, "fresh")->skinVotes.empty());

    NetClient young;
    CHECK(loginAs(h, young, "young", "hunter2!"));
    CHECK(browseAll(h, young, {&fresh}));
    young.voteSkin("sk_red", SkinVote::Dislike);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&young}, [&] { return sawText(young, "a day old"); }));
    CHECK(rowOf(h, "young")->skinVotes.count("sk_red") == 0);
    CHECK_EQ(skinIn(fresh, "sk_red")->dislikes, 0u);

    CHECK_EQ(skinIn(fresh, "sk_blue")->dislikes, 1u);
    young.voteSkin("sk_blue", SkinVote::None);
    // Check the expected dislikes.
    // Callback time O(items * bytes), space O(bytes).
    CHECK(h.stepUntil({&young, &fresh}, [&] {
        const CustomSkin* blue = skinIn(fresh, "sk_blue");
        return blue && blue->dislikes == 0;
    }));
    CHECK(rowOf(h, "young")->skinVotes.empty());
}

// Check that accounts sharing a network each count.
// Time O(setup + ticks * tickCost), space O(state).
TEST(accounts_sharing_a_network_each_count) {
    // One school, one address: every player there still has a vote.
    const std::string school(24, 'a');
    // Prepare the test database.
    // Callback time O(log strings + T), space O(S).
    Harness h("skin-votes-network", [&](const std::string& path) {
        Database db;
        std::string error;
        db.load(path, error);
        seedCatalog(db);
        for (const char* name : {"kid1", "kid2"}) {
            db.progress(seedVoter(db, name, school)).skinVotes["sk_red"] = SkinVote::Like;
        }
        seedVoter(db, "kid3", school);
        db.markDirty();
        db.save();
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient watcher;
    CHECK(loginNew(h, watcher, "watcher", "hunter2!"));
    CHECK(browseAll(h, watcher));
    CHECK_EQ(skinIn(watcher, "sk_red")->likes, 2u);
    NetClient kid;
    CHECK(loginAs(h, kid, "kid3", "hunter2!"));
    kid.voteSkin("sk_red", SkinVote::Like);
    // Check the expected likes.
    // Callback time O(items * bytes), space O(bytes).
    CHECK(h.stepUntil({&kid, &watcher}, [&] {
        const CustomSkin* red = skinIn(watcher, "sk_red");
        return red && red->likes == 3;
    }));
}

// Check that an admin sees who voted on a skin and clears a bombers votes.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_admin_sees_who_voted_on_a_skin_and_clears_a_bombers_votes) {
    // Prepare the test database.
    // Callback time O(bytes + log strings + T), space O(bytes + S).
    Harness h("skin-votes-clear", [&](const std::string& path) {
        Database db;
        std::string error;
        db.load(path, error);
        seedCatalog(db);
        // Three alts made just now (levelled, voting from before the rule),
        // and one critic of long standing.
        for (const char* name : {"alt1", "alt2", "alt3"}) {
            CreateResult made = db.createUser(name, "hunter2!");
            PlayerRecord& row = db.progress(made.account->id);
            row.totalXp = 400;
            row.skinVotes["sk_red"] = SkinVote::Dislike;
            row.skinVotes["sk_blue"] = SkinVote::Dislike;
        }
        PlayerRecord& critic = db.progress(seedVoter(db, "critic"));
        critic.skinVotes["sk_red"] = SkinVote::Dislike;
        critic.skinVotes["sk_blue"] = SkinVote::Like;
        CreateResult boss = db.createUser("boss", "hunter2!");
        boss.account->admin = true;
        db.markDirty();
        db.save();
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "hunter2!"));
    CHECK(browseAll(h, boss));
    CHECK_EQ(skinIn(boss, "sk_red")->dislikes, 4u);

    // By name, as the Browse tab shows it.
    CHECK(say(h, boss, "/admin skin_votes SK_RED"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss}, [&] { return sawText(boss, "critic - level"); }));
    CHECK(sawText(boss, "4 dislike(s); 3 of the dislikes are from accounts under a week old."));
    CHECK(sawText(boss, "alt1 - level 16, made 0h ago, 2 of 2 vote(s) are dislikes"));
    CHECK(sawText(boss, "an old account, 1 of 2 vote(s) are dislikes"));

    CHECK(say(h, boss, "/admin clear_skin_votes alt1 alt2 nobody"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss}, [&] {
        return sawText(boss, "No account named \"nobody\" exists. Nothing was changed.");
    }));
    CHECK(rowOf(h, "alt1")->skinVotes.size() == 2);

    CHECK(say(h, boss, "/admin clear_skin_votes alt1 alt2 alt3"));
    // Check the expected dislikes.
    // Callback time O(items * bytes), space O(bytes).
    CHECK(h.stepUntil({&boss}, [&] {
        const CustomSkin* red = skinIn(boss, "sk_red");
        const CustomSkin* blue = skinIn(boss, "sk_blue");
        return red && blue && red->dislikes == 1 && blue->dislikes == 0 && blue->likes == 1;
    }));
    CHECK(sawText(boss, "Took 6 skin vote(s) off 3 account(s)."));
    CHECK(rowOf(h, "alt2")->skinVotes.empty() && rowOf(h, "alt3")->skinVotes.empty());
    CHECK(rowOf(h, "critic")->skinVotes.size() == 2);
}

// Check that clear skin votes takes a search and shows who it finds before it clears.
// Time O(setup + ticks * tickCost), space O(state).
TEST(clear_skin_votes_takes_a_search_and_shows_who_it_finds_before_it_clears) {
    // Prepare the test database.
    // Callback time O(bytes + log strings + T), space O(bytes + S).
    Harness h("skin-votes-clear-search", [&](const std::string& path) {
        Database db;
        std::string error;
        db.load(path, error);
        seedCatalog(db);
        for (const char* name : {"alt1", "alt2", "alt3"}) {
            CreateResult made = db.createUser(name, "hunter2!");
            PlayerRecord& row = db.progress(made.account->id);
            row.totalXp = 400;
            row.skinVotes["sk_red"] = SkinVote::Dislike;
            row.skinVotes["sk_blue"] = SkinVote::Dislike;
        }
        PlayerRecord& critic = db.progress(seedVoter(db, "critic"));
        critic.skinVotes["sk_red"] = SkinVote::Dislike;
        CreateResult boss = db.createUser("boss", "hunter2!");
        boss.account->admin = true;
        db.markDirty();
        db.save();
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "hunter2!"));
    CHECK(browseAll(h, boss));

    // The database editor's grammar: made today and levelled, which is the
    // alts and not the old critic, nor the level-1 artist and boss.
    CHECK(say(h, boss, "/admin clear_skin_votes created<1d level>=10"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss}, [&] { return sawText(boss, "--confirm"); }));
    // The console escapes its output, so the search's brackets arrive as entities.
    CHECK(sawText(boss, "\"created&lt;1d level&gt;=10\" finds 3 accounts: alt1, alt2, alt3."));
    CHECK(sawText(boss, "They hold 6 skin votes."));
    CHECK(sawText(boss, "send: /admin clear_skin_votes created&lt;1d level&gt;=10 --confirm"));
    CHECK(rowOf(h, "alt1")->skinVotes.size() == 2);

    CHECK(say(h, boss, "/admin clear_skin_votes created<1d level>=10 --confirm"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss}, [&] { return sawText(boss, "Took 6 skin vote(s) off 3 account(s)."); }));
    CHECK(rowOf(h, "alt1")->skinVotes.empty() && rowOf(h, "alt3")->skinVotes.empty());
    CHECK(rowOf(h, "critic")->skinVotes.size() == 1);

    // A search that does not read, or finds nobody, says so and clears nothing.
    CHECK(say(h, boss, "/admin clear_skin_votes level>=ten --confirm"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss}, [&] { return sawText(boss, "needs a number"); }));
    CHECK(say(h, boss, "/admin clear_skin_votes username:zzz --confirm"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&boss}, [&] {
        return sawText(boss, "No account matches \"username:zzz\". Nothing was changed.");
    }));
    CHECK(rowOf(h, "critic")->skinVotes.size() == 1);
}

// Check that a stored vote is a like or a dislike and nothing else.
// Time O(log fields + log strings + T), space O(S).
TEST(a_stored_vote_is_a_like_or_a_dislike_and_nothing_else) {
    Json row = Json::object();
    Json votes = Json::object();
    votes["sk_a"] = 1;
    votes["sk_b"] = -1;
    votes["sk_c"] = 5;       // hand-edited: not five likes
    votes["sk_d"] = 0;
    votes["sk_e"] = "yes";
    row["skinVotes"] = votes;
    Json favorites = Json::array();
    for (const char* id : {"sk_a", "sk_a", "", "sk_b"}) favorites.push(Json(id));
    row["favoriteSkins"] = favorites;

    const PlayerRecord record = parsePlayerRecord(row);
    CHECK_EQ(record.skinVotes.size(), std::size_t(2));
    CHECK(record.skinVotes.at("sk_a") == SkinVote::Like);
    CHECK(record.skinVotes.at("sk_b") == SkinVote::Dislike);
    CHECK_EQ(record.favoriteSkins.size(), std::size_t(2));

    // And back out as the +1 / -1 it was read from; an account with neither
    // writes neither key.
    const Json out = playerRecordJson(record);
    CHECK_EQ(out["skinVotes"]["sk_a"].asInt(), 1);
    CHECK_EQ(out["skinVotes"]["sk_b"].asInt(), -1);
    CHECK_EQ(out["favoriteSkins"].size(), std::size_t(2));
    const Json empty = playerRecordJson(PlayerRecord{});
    CHECK(!empty.contains("skinVotes"));
    CHECK(!empty.contains("favoriteSkins"));
}
