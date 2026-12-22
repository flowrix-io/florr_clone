// The guild protocol and the notification feed, end to end over loopback.
//
// Both surfaces used to be drawn against structures nothing ever filled, so
// what these cover is specifically the round trip: a request leaves a client,
// the server changes the database, and every affected client is told.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <string>
#include <vector>

#include "server_harness.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

// seedUser and loginAs are the harness's own (server_harness.h).

/// Notifications are stored as a JSON ARRAY, which is the one shape rawTable()
/// would destroy -- so the seed writes the table by hand, exactly as the
/// TypeScript build's database files carry it.
/// Set up the notifications.
/// Time O(n^2), space O(bytes + depth).
void seedNotifications(const std::string& path, int count) {
    Json feed = Json::array();
    for (int i = 0; i < count; ++i) {
        Json entry = Json::object();
        entry["id"] = Json("n" + std::to_string(i));
        entry["type"] = Json(i % 2 == 0 ? "apex_craft" : "star_code");
        entry["message"] = Json("notice " + std::to_string(i));
        // Ascending, so the newest is the LAST one written and a correct
        // server has to sort rather than echo the file's order.
        entry["timestamp"] = Json(1000.0 + i);
        feed.push(std::move(entry));
    }
    Json root;
    std::string error;
    if (!Json::parseFile(path, root, error)) root = Json::object();
    root["notifications"] = std::move(feed);
    root.writeFile(path, 2);
}

} // namespace

// Check that the leaderboard carries the account count beside its rows.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_leaderboard_carries_the_account_count_beside_its_rows) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("board-count", [](const std::string& path) {
        seedUser(path, "one", "password7");
        seedUser(path, "two", "password7");
        seedUser(path, "three", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "one", "password7"));
    client.requestLeaderboard();
    // Check whether the leaderboard has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.leaderboard().empty(); }, 200));

    // The count is over every account, not over the rows that fit.
    CHECK_EQ(client.totalAccounts(), 3u);
    // The active-today figure is admin-only, and this account is not one.
    CHECK_EQ(client.dailyActiveUsers(), 0u);
}

// Check that the notification feed arrives newest first and pages backwards.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_notification_feed_arrives_newest_first_and_pages_backwards) {
    // Create the test account.
    // Callback time O(n^2), space O(bytes + depth).
    Harness h("notices", [](const std::string& path) {
        seedUser(path, "reader", "password7");
        seedNotifications(path, 7);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "reader", "password7"));

    client.requestNotifications(3, 0);
    // Check the notification request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.notificationsPending(); }, 200));
    CHECK_EQ(client.notifications().size(), static_cast<std::size_t>(3));
    // Newest first, whatever order the file stored them in.
    CHECK_EQ(client.notifications()[0].id, std::string("n6"));
    CHECK_EQ(client.notifications()[2].id, std::string("n4"));
    // A full page means there may be another behind it.
    CHECK(client.notificationsHaveMore());
    // The stored `type` tag survives as the wire enum the stripe colour reads.
    CHECK_EQ(static_cast<int>(client.notifications()[0].kind),
             static_cast<int>(net::NotificationKind::ApexCraft));

    // Paging APPENDS behind the oldest entry held rather than replacing.
    const double oldest = client.notifications().back().timestampMillis;
    client.requestNotifications(3, oldest);
    // Check the notification request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.notificationsPending(); }, 200));
    CHECK_EQ(client.notifications().size(), static_cast<std::size_t>(6));
    CHECK_EQ(client.notifications()[3].id, std::string("n3"));

    // The tail page is short, which is how the panel learns to stop asking.
    client.requestNotifications(3, client.notifications().back().timestampMillis);
    // Check the notification request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.notificationsPending(); }, 200));
    CHECK_EQ(client.notifications().size(), static_cast<std::size_t>(7));
    CHECK(!client.notificationsHaveMore());
}

// Check that reading the notification feed leaves the stored array intact.
// Time O(setup + ticks * tickCost), space O(state).
TEST(reading_the_notification_feed_leaves_the_stored_array_intact) {
    // Create the test account.
    // Callback time O(n^2), space O(bytes + depth).
    Harness h("notices-shape", [](const std::string& path) {
        seedUser(path, "reader", "password7");
        seedNotifications(path, 2);
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "reader", "password7"));
    client.requestNotifications(50, 0);
    // Check the notification request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.notificationsPending(); }, 200));

    // The feed is the one unmodelled table stored as an array -- the shape the
    // TypeScript build wrote, which existing databases carry. A read through
    // rawTable() would have coerced it to an empty object, and the next save
    // would have written that back over the whole feed.
    Database db;
    std::string error;
    CHECK(db.load(h.dbPath, error));
    CHECK(db.storedTable("notifications").isArray());
    CHECK_EQ(db.storedTable("notifications").size(), static_cast<std::size_t>(2));
}

// Check that a guild is created named and pushed back to its leader.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_guild_is_created_named_and_pushed_back_to_its_leader) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("guild-create", [](const std::string& path) {
        seedUser(path, "leader", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "leader", "password7"));
    // Logging in with no guild is answered, not left silent: the panel needs
    // to know it is in the no-guild state rather than the not-asked-yet one.
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.guild().joined; }, 100));

    // Names are upper-cased and must be exactly five alphanumerics.
    client.requestGuildCreate("nope");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(!h.stepUntil({&client}, [&] { return client.guild().joined; }, 40));

    client.requestGuildCreate("alpha");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.guild().joined; }, 200));
    CHECK_EQ(client.guild().tag, std::string("ALPHA"));
    // No display name was given, so the card is headed with the tag.
    CHECK_EQ(client.guild().name, std::string("ALPHA"));
    CHECK_EQ(client.guild().leader, std::string("leader"));
    CHECK_EQ(client.guild().members.size(), static_cast<std::size_t>(1));
    // The leader is online, so their own roster says so.
    CHECK_EQ(client.guild().onlineCount(), static_cast<std::size_t>(1));

    // A second guild under the same name is refused, and the first survives.
    NetClient other;
    CHECK(loginNew(h, other, "rival", "password7"));
    other.requestGuildCreate("ALPHA");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(!h.stepUntil({&client, &other}, [&] { return other.guild().joined; }, 40));
}

// Check that an invitation reaches the invitee and joins them on accept.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_invitation_reaches_the_invitee_and_joins_them_on_accept) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("guild-invite", [](const std::string& path) {
        seedUser(path, "leader", "password7");
        seedUser(path, "recruit", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient recruit;
    CHECK(loginAs(h, boss, "leader", "password7"));
    CHECK(loginAs(h, recruit, "recruit", "password7"));

    boss.requestGuildCreate("ALPHA");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &recruit}, [&] { return boss.guild().joined; }, 200));

    boss.requestGuildInvite("recruit");
    // Check whether the guild invitation arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &recruit}, [&] { return recruit.guildInvite().waiting; }, 200));
    CHECK_EQ(recruit.guildInvite().guildName, std::string("ALPHA"));
    CHECK_EQ(recruit.guildInvite().fromUsername, std::string("leader"));
    // Created with no display name, so the invitation names it by its tag.
    CHECK_EQ(recruit.guildInvite().displayName, std::string("ALPHA"));
    // The arrival flag is what force-opens the panel, and it is raised once.
    CHECK(recruit.guildInvite().justArrived);

    recruit.requestGuildAccept();
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &recruit}, [&] { return recruit.guild().joined; }, 200));
    // Both ends see the new roster: the leader's online column changed too.
    CHECK_EQ(boss.guild().members.size(), static_cast<std::size_t>(2));
    CHECK_EQ(recruit.guild().members.size(), static_cast<std::size_t>(2));
    CHECK_EQ(recruit.guild().leader, std::string("leader"));
    // Joining answers whatever invitation was outstanding.
    CHECK(!recruit.guildInvite().waiting);
}

// Check that a kick empties the kicked players guild and shortens everyone elses.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_kick_empties_the_kicked_players_guild_and_shortens_everyone_elses) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("guild-kick", [](const std::string& path) {
        seedUser(path, "leader", "password7");
        seedUser(path, "member", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient member;
    CHECK(loginAs(h, boss, "leader", "password7"));
    CHECK(loginAs(h, member, "member", "password7"));
    boss.requestGuildCreate("ALPHA");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &member}, [&] { return boss.guild().joined; }, 200));
    boss.requestGuildInvite("member");
    // Check whether the guild invitation arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &member}, [&] { return member.guildInvite().waiting; }, 200));
    member.requestGuildAccept();
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &member}, [&] { return member.guild().joined; }, 200));

    // Only the leader may kick: the member's attempt changes nothing.
    member.requestGuildKick("leader");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(!h.stepUntil({&boss, &member}, [&] { return !boss.guild().joined; }, 40));

    boss.requestGuildKick("member");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &member}, [&] { return !member.guild().joined; }, 200));
    CHECK_EQ(boss.guild().members.size(), static_cast<std::size_t>(1));
}

// Check that the last member out disbands the guild and frees its name.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_last_member_out_disbands_the_guild_and_frees_its_name) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("guild-leave", [](const std::string& path) {
        seedUser(path, "leader", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "leader", "password7"));
    client.requestGuildCreate("ALPHA");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.guild().joined; }, 200));

    client.requestGuildLeave();
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return !client.guild().joined; }, 200));

    // Disbanded, not left standing empty holding a five-character name.
    client.requestGuildCreate("ALPHA");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.guild().joined; }, 200));
    CHECK_EQ(client.guild().members.size(), static_cast<std::size_t>(1));
}

// Check that leaving promotes the next member rather than orphaning the guild.
// Time O(setup + ticks * tickCost), space O(state).
TEST(leaving_promotes_the_next_member_rather_than_orphaning_the_guild) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("guild-promote", [](const std::string& path) {
        seedUser(path, "leader", "password7");
        seedUser(path, "member", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient member;
    CHECK(loginAs(h, boss, "leader", "password7"));
    CHECK(loginAs(h, member, "member", "password7"));
    boss.requestGuildCreate("ALPHA");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &member}, [&] { return boss.guild().joined; }, 200));
    boss.requestGuildInvite("member");
    // Check whether the guild invitation arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &member}, [&] { return member.guildInvite().waiting; }, 200));
    member.requestGuildAccept();
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &member}, [&] { return member.guild().joined; }, 200));

    boss.requestGuildLeave();
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &member}, [&] { return !boss.guild().joined; }, 200));
    CHECK(h.stepUntil({&boss, &member},
                      // Check whether the guild state matches.
                      // Callback time O(bytes), space O(bytes).
                      [&] { return member.guild().leader == std::string("member"); }, 200));
    CHECK_EQ(member.guild().members.size(), static_cast<std::size_t>(1));
}

// Check that a guild is written to the database in the browser builds own shape.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_guild_is_written_to_the_database_in_the_browser_builds_own_shape) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("guild-persist", [](const std::string& seedPath) {
        seedUser(seedPath, "leader", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "leader", "password7"));
    client.requestGuildCreate("ALPHA");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.guild().joined; }, 200));

    // The database is written on a 30-second timer, so the clock is walked
    // past one rather than the test running 750 real ticks to reach it.
    h.clock += 40000.0;
    h.step(1, {&client});

    // Keyed by the upper-cased name, exactly as the TypeScript build stored
    // it, so a database that build wrote reads back with its guilds intact.
    Database db;
    std::string error;
    CHECK(db.load(h.dbPath, error));
    const Json& guilds = db.storedTable("guilds");
    CHECK(guilds.isObject());
    CHECK(guilds.contains("ALPHA"));
    CHECK_EQ(guilds["ALPHA"]["leaderUsername"].asString(), std::string("leader"));
    CHECK_EQ(guilds["ALPHA"]["memberUsernames"].size(), static_cast<std::size_t>(1));
}

namespace {

// Get the roster entry.
// Time O(members * bytes), space O(1).
const GuildState::Member* rosterEntry(const NetClient& client, const std::string& name) {
    for (const GuildState::Member& member : client.guild().members) {
        if (member.name == name) return &member;
    }
    return nullptr;
}

/// `leader` founds ALPHA and `member` joins it.
/// Check the found and join.
/// Time O(T), space O(S) (including requestGuildCreate() and stepUntil()).
bool foundAndJoin(Harness& h, NetClient& boss, NetClient& member) {
    boss.requestGuildCreate("ALPHA", "Alpha Squad");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&boss, &member}, [&] { return boss.guild().joined; }, 200)) return false;
    boss.requestGuildInvite("member");
    // Check whether the guild invitation arrived.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&boss, &member}, [&] { return member.guildInvite().waiting; }, 200)) {
        return false;
    }
    member.requestGuildAccept();
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    return h.stepUntil({&boss, &member}, [&] { return member.guild().joined; }, 200);
}

} // namespace

// Check that a guild carries a display name and only its leader edits it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_guild_carries_a_display_name_and_only_its_leader_edits_it) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("guild-edit", [](const std::string& path) {
        seedUser(path, "leader", "password7");
        seedUser(path, "member", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient member;
    CHECK(loginAs(h, boss, "leader", "password7"));
    CHECK(loginAs(h, member, "member", "password7"));
    CHECK(foundAndJoin(h, boss, member));
    // The tag is the key and the name is free text: both reach every member.
    CHECK_EQ(member.guild().tag, std::string("ALPHA"));
    CHECK_EQ(member.guild().name, std::string("Alpha Squad"));
    CHECK(member.guild().description.empty());

    // A member's edit changes nothing.
    member.requestGuildEdit("Hijacked", "not yours");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(!h.stepUntil({&boss, &member}, [&] { return boss.guild().name == "Hijacked"; }, 40));

    boss.requestGuildEdit("  Alpha Company ", "Weekly raids, all welcome");
    CHECK(h.stepUntil({&boss, &member},
                      // Check whether the guild state matches.
                      // Callback time O(1), space O(1).
                      [&] { return member.guild().description == "Weekly raids, all welcome"; },
                      200));
    // Trimmed, as every other name the server stores is.
    CHECK_EQ(member.guild().name, std::string("Alpha Company"));

    // Over the limits: refused whole, so the stored pair survives.
    boss.requestGuildEdit("Alpha Company", std::string(121, 'x'));
    boss.requestGuildEdit(std::string(21, 'n'), "short");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(!h.stepUntil({&boss, &member}, [&] {
        return boss.guild().description.size() == 121 || boss.guild().description == "short";
    }, 40));

    h.clock += 40000.0;
    h.step(1, {&boss, &member});
    Database db;
    std::string error;
    CHECK(db.load(h.dbPath, error));
    const Json& guild = db.storedTable("guilds")["ALPHA"];
    CHECK_EQ(guild["name"].asString(), std::string("ALPHA"));
    CHECK_EQ(guild["displayName"].asString(), std::string("Alpha Company"));
    CHECK_EQ(guild["description"].asString(), std::string("Weekly raids, all welcome"));
}

// Check that the guild roster places members in their biome and drops them on disconnect.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_guild_roster_places_members_in_their_biome_and_drops_them_on_disconnect) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("guild-presence", [](const std::string& path) {
        seedUser(path, "leader", "password7");
        seedUser(path, "member", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient member;
    CHECK(loginAs(h, boss, "leader", "password7"));
    CHECK(loginAs(h, member, "member", "password7"));
    CHECK(foundAndJoin(h, boss, member));

    // Signed in but on the title screen: online, and nowhere.
    const GuildState::Member* seen = rosterEntry(boss, "member");
    CHECK(seen != nullptr && seen->online && seen->location.empty());

    member.joinGame(1920, 1080);
    // Check whether the collection is empty.
    // Callback time O(members * bytes), space O(1).
    CHECK(h.stepUntil({&boss, &member}, [&] {
        const GuildState::Member* entry = rosterEntry(boss, "member");
        return entry != nullptr && !entry->location.empty();
    }, 200));

    // Gone without a word to the guild: the roster still notices.
    member.disconnect();
    // Check whether the collection is empty.
    // Callback time O(members * bytes), space O(1).
    CHECK(h.stepUntil({&boss}, [&] {
        const GuildState::Member* entry = rosterEntry(boss, "member");
        return entry != nullptr && !entry->online && entry->location.empty();
    }, 200));
}

// Check that a guild tag follows its members bodies on everyones screen.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_guild_tag_follows_its_members_bodies_on_everyones_screen) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("guild-tag", [](const std::string& path) {
        seedUser(path, "leader", "password7");
        seedUser(path, "member", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient boss;
    NetClient member;
    CHECK(loginAs(h, boss, "leader", "password7"));
    CHECK(loginAs(h, member, "member", "password7"));
    boss.joinGame(1920, 1080);
    member.joinGame(1920, 1080);

    // The tag each client reads under its own flower; "?" before it has one.
    // Check the own tag.
    // Callback time O(bytes), space O(bytes) (expected).
    const auto ownTag = [](const NetClient& client) {
        const auto found = client.view().entities().find(client.view().self().netId);
        return found == client.view().entities().end() ? std::string("?")
                                                       : found->second.guildName;
    };
    // Check whether the collection is empty.
    // Callback time O(bytes), space O(bytes).
    CHECK(h.stepUntil({&boss, &member}, [&] {
        return ownTag(boss).empty() && ownTag(member).empty();
    }, 400));

    // Both were already in the world: the guild reaches bodies that are out.
    CHECK(foundAndJoin(h, boss, member));
    // Check the expected boss.
    // Callback time O(bytes), space O(bytes).
    CHECK(h.stepUntil({&boss, &member}, [&] {
        return ownTag(boss) == "ALPHA" && ownTag(member) == "ALPHA";
    }, 200));
    // Guildmates are streamed from any distance, so this is the other's plate.
    // Check the local player in the client view.
    // Callback time O(1), space O(1) (expected).
    CHECK(h.stepUntil({&boss, &member}, [&] {
        const auto seen = boss.view().entities().find(member.view().self().netId);
        return seen != boss.view().entities().end() && seen->second.guildName == "ALPHA";
    }, 200));

    // A kick takes it off the kicked body, and the last member's leaving off
    // the one whose guild stops existing.
    boss.requestGuildKick("member");
    // Check whether the collection is empty.
    // Callback time O(bytes), space O(bytes).
    CHECK(h.stepUntil({&boss, &member}, [&] { return ownTag(member).empty(); }, 200));
    CHECK_EQ(ownTag(boss), std::string("ALPHA"));
    boss.requestGuildLeave();
    // Check whether the collection is empty.
    // Callback time O(bytes), space O(bytes).
    CHECK(h.stepUntil({&boss, &member}, [&] { return ownTag(boss).empty(); }, 200));
}

// Check that guild chat commands take a display name and a description.
// Time O(setup + ticks * tickCost), space O(state).
TEST(guild_chat_commands_take_a_display_name_and_a_description) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("guild-chat-name", [](const std::string& path) {
        seedUser(path, "leader", "password7");
    });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginAs(h, client, "leader", "password7"));
    client.sendChat("/guild-create beta2 Beta Team");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.guild().joined; }, 200));
    CHECK_EQ(client.guild().tag, std::string("BETA2"));
    CHECK_EQ(client.guild().name, std::string("Beta Team"));

    client.sendChat("/guild-description Hello <there>");
    CHECK(h.stepUntil({&client},
                      // Check whether the guild state matches.
                      // Callback time O(1), space O(1).
                      [&] { return client.guild().description == "Hello <there>"; }, 200));
    client.sendChat("/guild-rename Renamed");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.guild().name == "Renamed"; }, 200));
    // A bare description command clears it.
    client.sendChat("/guild-description");
    // Check whether the guild state matches.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.guild().description.empty(); }, 200));
}
