// The admin log (server/admin_log.h): its binary file, what the console
// writes to it, and the `/admin history` menu that reads it.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "render_rig.h"
#include "server_harness.h"
#include "client/ui/menus.h"
#include "server/admin_log.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

// Get the file bytes.
// Time O(1), space O(1).
std::string fileBytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

// Append the bytes.
// Time O(1), space O(1).
void appendBytes(const std::string& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::app);
    out << bytes;
}

// Write the bytes.
// Time O(1), space O(1).
void writeBytes(const std::string& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
}

// Get the entry.
// Time O(bytes), space O(bytes).
AdminLogEntry entry(std::int64_t at, const std::string& user, const std::string& command,
                    int tier = 1, const std::string& lentBy = {}) {
    AdminLogEntry e;
    e.atMillis = at;
    e.username = user;
    e.command = command;
    e.tier = tier;
    e.lentBy = lentBy;
    return e;
}

/// Sends one admin_history page request and waits for its answer.
/// Check the history page.
/// Time O(log fields + bytes + T), space O(bytes + S).
bool historyPage(Harness& h, NetClient& c, int offset, const std::string& filter = {}) {
    const double revision = c.adminTools("admin_history")["revision"].asDouble();
    Json q = Json::object();
    q["kind"] = "admin_history";
    q["action"] = "page";
    q["offset"] = offset;
    q["filter"] = filter;
    c.requestAdminTools(q);
    // Check for a new revision of the admin panel.
    // Callback time O(log fields), space O(1).
    return h.stepUntil({&c}, [&] {
        return c.adminTools("admin_history")["revision"].asDouble() > revision;
    });
}

/// A log of `count` commands, "cmd 0" oldest, alternating between boss and
/// aide, written where the harness's server will find it.
/// Set up the log.
/// Time O(bytes^2 + T), space O(bytes + S).
void seedLog(const std::string& dbPath, int count) {
    AdminLog log;
    std::string note;
    CHECK(log.open(AdminLog::fileFor(dbPath), note));
    for (int i = 0; i < count; ++i) {
        CHECK(log.append(entry(1'700'000'000'000 + i * 1000, i % 2 == 0 ? "boss" : "aide",
                               "cmd " + std::to_string(i), i % 2 == 0 ? 1 : 3)));
    }
}

} // namespace

// Check that admin log round trips and cuts a damaged tail.
// Time O(bytes + T), space O(bytes + S).
TEST(admin_log_round_trips_and_cuts_a_damaged_tail) {
    const std::string home = harnessHome("admin-log-file");
    ::mkdir(home.c_str(), 0755);
    const std::string path = home + "/" + AdminLog::kFileName;
    std::remove(path.c_str());
    std::remove((path + ".unreadable").c_str());
    std::string note;

    {
        AdminLog log;
        CHECK(log.open(path, note));
        CHECK(note.empty());
        CHECK(log.entries().empty());
        CHECK(log.append(entry(1000, "boss", "give alice basic 5")));
        CHECK(log.append(entry(2000, "aide", "teleport bob", 3, "boss")));
        // Multi-byte text, and one long enough to be cut at a UTF-8 boundary.
        std::string longCommand = "announce ";
        while (longCommand.size() < AdminLog::kMaxCommandBytes + 10) longCommand += "\xC3\xA9";
        CHECK(log.append(entry(3000, "root", longCommand, 0)));
        CHECK_EQ(log.entries().back().command.size() <= AdminLog::kMaxCommandBytes, true);
    }
    const std::string whole = fileBytes(path);
    CHECK_EQ(whole.substr(0, 4), std::string("FXAL"));

    AdminLog log;
    CHECK(log.open(path, note));
    CHECK(note.empty());
    CHECK_EQ(log.entries().size(), std::size_t(3));
    if (log.entries().size() == 3) {
        const AdminLogEntry& second = log.entries()[1];
        CHECK_EQ(second.atMillis, std::int64_t(2000));
        CHECK_EQ(second.username, std::string("aide"));
        CHECK_EQ(second.lentBy, std::string("boss"));
        CHECK_EQ(second.tier, 3);
        CHECK_EQ(second.command, std::string("teleport bob"));
        CHECK_EQ(log.entries()[2].tier, 0);
        // Cut on a character boundary: the last byte ends a two-byte é.
        const std::string& cut = log.entries()[2].command;
        CHECK_EQ(static_cast<unsigned char>(cut.back()), 0xA9u);
    }
    log.close();

    // A crash mid-append leaves a torn record: it is cut off, and the next
    // append follows the last whole one.
    const std::string next = AdminLog::encodeRecord(entry(4000, "boss", "save"));
    appendBytes(path, next.substr(0, 9));
    CHECK(log.open(path, note));
    CHECK(!note.empty());
    CHECK_EQ(log.entries().size(), std::size_t(3));
    CHECK_EQ(fileBytes(path).size(), whole.size());
    CHECK(log.append(entry(4000, "boss", "save")));
    log.close();
    CHECK(log.open(path, note));
    CHECK(note.empty());
    CHECK_EQ(log.entries().size(), std::size_t(4));
    log.close();

    // A record whose checksum does not hold is damage, and so is everything
    // after it.
    std::string damaged = fileBytes(path);
    damaged[damaged.size() - 6] ^= 0x5A;
    writeBytes(path, damaged);
    CHECK(log.open(path, note));
    CHECK(!note.empty());
    CHECK_EQ(log.entries().size(), std::size_t(3));
    log.close();

    // Something that is not an admin log is set aside, never overwritten.
    writeBytes(path, "{\"not\": \"a log\"}");
    CHECK(log.open(path, note));
    CHECK(note.find("unreadable") != std::string::npos);
    CHECK(log.entries().empty());
    CHECK_EQ(fileBytes(path + ".unreadable"), std::string("{\"not\": \"a log\"}"));
    CHECK_EQ(fileBytes(path), AdminLog::header());
    log.close();

    std::remove(path.c_str());
    std::remove((path + ".unreadable").c_str());
    ::rmdir(home.c_str());
}

// Check that admin log secrets are blanked.
// Time O(words * bytes + bytes^2), space O(bytes).
TEST(admin_log_secrets_are_blanked) {
    CHECK_EQ(adminCommandForLog("db hunter2"), std::string("db ****"));
    CHECK_EQ(adminCommandForLog("database hunter2 users"), std::string("database **** users"));
    CHECK_EQ(adminCommandForLog("cluster key s3cret"), std::string("cluster key ****"));
    CHECK_EQ(adminCommandForLog("cluster key new"), std::string("cluster key new"));
    CHECK_EQ(adminCommandForLog("give alice basic 5"), std::string("give alice basic 5"));
}

// Check that admin commands are logged with their standing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_commands_are_logged_with_their_standing) {
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("admin-log-console", [](const std::string& p) {
        seedUser(p, "boss", "password7", true);
        seedUser(p, "helper", "password7");
    }, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    NetClient boss, helper;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, helper, "helper", "password7"));
    helper.joinGame(1920, 1080, {}, "Helper");
    CHECK(h.stepUntil({&boss, &helper},
                      // Check whether the client is in the game.
                      // Callback time O(1), space O(1).
                      [&] { return helper.status() == NetClient::Status::Playing; }, 200));

    // A stranger's `/admin` is not a command anybody ran.
    CHECK(say(h, helper, "/admin list-players"));
    CHECK(h.server.adminLog().entries().empty());

    CHECK(say(h, boss, "/admin list-players"));
    CHECK(say(h, boss, "/admin db hunter2secret"));
    // Reading the log is not written to it.
    CHECK(say(h, boss, "/admin history"));
    CHECK(say(h, boss, "/admin grant_admin helper"));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss, &helper}, [&] { return helper.isSkinAdmin(); }, 120));
    CHECK(say(h, helper, "/admin list-sockets"));

    const auto& entries = h.server.adminLog().entries();
    CHECK_EQ(entries.size(), std::size_t(4));
    if (entries.size() == 4) {
        CHECK_EQ(entries[0].username, std::string("boss"));
        CHECK_EQ(entries[0].command, std::string("list-players"));
        CHECK_EQ(entries[0].tier, 1);
        CHECK(entries[0].lentBy.empty());
        CHECK(entries[0].atMillis > 0);
        CHECK_EQ(entries[1].command, std::string("db ****"));
        CHECK_EQ(entries[2].command, std::string("grant_admin helper"));
        CHECK_EQ(entries[3].username, std::string("helper"));
        CHECK_EQ(entries[3].lentBy, std::string("boss"));
        CHECK_EQ(entries[3].command, std::string("list-sockets"));
    }
    // On disk, and with neither secret in it.
    const std::string bytes = fileBytes(AdminLog::fileFor(h.dbPath));
    CHECK(bytes.find("list-sockets") != std::string::npos);
    CHECK(bytes.find("hunter2secret") == std::string::npos);

    // A lent console may run commands but not read what every admin did.
    const double revision = helper.adminTools("admin_history")["revision"].asDouble();
    CHECK(say(h, helper, "/admin history"));
    CHECK(sawText(helper, "Only a full admin can read the admin log."));
    CHECK(historyPage(h, helper, 0));
    CHECK(helper.adminTools("admin_history")["revision"].asDouble() > revision);
    CHECK(!helper.adminTools("admin_history")["ok"].asBool());
    CHECK(!helper.adminTools("admin_history")["rows"].isArray());
    CHECK(!helper.takeAdminHistoryRequest());
}

// Check that admin history opens its menu and pages newest first.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_history_opens_its_menu_and_pages_newest_first) {
    // Create the test accounts.
    // Callback time O(T), space O(S) (including seedUser() and seedLog()).
    Harness h("admin-log-history", [](const std::string& p) {
        seedUser(p, "boss", "password7", true);
        seedUser(p, "visitor", "password7");
        seedLog(p, 120);
    }, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    // What the file held before the start is what the server read back.
    CHECK_EQ(h.server.adminLog().entries().size(), std::size_t(120));

    NetClient boss, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));

    CHECK(say(h, boss, "/admin history"));
    // Check whether the admin tools have updated.
    // Callback time O(log fields), space O(1).
    CHECK(h.stepUntil({&boss}, [&] { return boss.adminTools("admin_history")["open"].asBool(); }));
    CHECK(boss.takeAdminHistoryRequest());
    CHECK(!boss.takeAdminHistoryRequest());
    const Json* page = &boss.adminTools("admin_history");
    CHECK_EQ((*page)["total"].asInt(), 120);
    CHECK_EQ((*page)["rows"].size(), std::size_t(50));
    CHECK_EQ((*page)["rows"][0]["command"].asString(), std::string("cmd 119"));
    CHECK_EQ((*page)["rows"][0]["user"].asString(), std::string("aide"));
    CHECK_EQ((*page)["rows"][0]["tier"].asInt(), 3);
    CHECK((*page)["saved"].asBool());

    CHECK(historyPage(h, boss, 50));
    page = &boss.adminTools("admin_history");
    CHECK(!(*page)["open"].asBool());
    CHECK_EQ((*page)["offset"].asInt(), 50);
    CHECK_EQ((*page)["rows"][0]["command"].asString(), std::string("cmd 69"));
    CHECK(historyPage(h, boss, 100));
    CHECK_EQ(boss.adminTools("admin_history")["rows"].size(), std::size_t(20));
    CHECK_EQ(boss.adminTools("admin_history")["rows"][19]["command"].asString(),
             std::string("cmd 0"));
    // Past the end is the last page.
    CHECK(historyPage(h, boss, 5000));
    CHECK_EQ(boss.adminTools("admin_history")["offset"].asInt(), 100);

    // The filter: "cmd 11" and "cmd 110" to "cmd 119"; case ignored.
    CHECK(historyPage(h, boss, 0, "CMD 11"));
    CHECK_EQ(boss.adminTools("admin_history")["total"].asInt(), 11);
    CHECK_EQ(boss.adminTools("admin_history")["filter"].asString(), std::string("cmd 11"));
    CHECK(historyPage(h, boss, 0, "aide"));
    CHECK_EQ(boss.adminTools("admin_history")["total"].asInt(), 60);

    // `/admin history <filter>` opens on that filter.
    CHECK(say(h, boss, "/admin history boss"));
    // Check the admin history request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss}, [&] { return boss.takeAdminHistoryRequest(); }));
    CHECK_EQ(boss.adminTools("admin_history")["filter"].asString(), std::string("boss"));
    CHECK_EQ(boss.adminTools("admin_history")["total"].asInt(), 60);

    // A player who is no admin is told no, and shown nothing.
    CHECK(historyPage(h, visitor, 0));
    CHECK(!visitor.adminTools("admin_history")["ok"].asBool());
    CHECK(!visitor.adminTools("admin_history")["rows"].isArray());
}

// Check that admin history panel renders a page.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_history_panel_renders_a_page) {
    // Create the test account.
    // Callback time O(T), space O(S) (including seedUser() and seedLog()).
    Harness h("admin-log-render", [](const std::string& p) {
        seedUser(p, "boss", "password7", true);
        seedLog(p, 30);
    }, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    // Check whether the player has skin admin access.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss}, [&] { return boss.isSkinAdmin(); }));
    CHECK(fontsReady());
    CHECK(say(h, boss, "/admin history"));
    // Check the admin history request.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&boss}, [&] { return boss.takeAdminHistoryRequest(); }));

    SpriteCache sprites;
    WorldRenderer renderer;
    Window window;
    ClientSettings settings;
    DragState drag;
    AdminHistoryPanel panel;
    panel.reset();
    Canvas canvas = Canvas::createVirtual(900, 640);
    MenuContext ctx{canvas, window, boss, sprites, renderer, settings, drag};
    ctx.bounds = AdminHistoryPanel::bounds(900, 640);
    CHECK(panel.render(ctx));
    canvas.savePPM((tempRoot() + "/flowrix-admin-history.ppm").c_str());
    // A narrow phone still gets a card that fits.
    const Rect narrow = AdminHistoryPanel::bounds(360, 640);
    CHECK(narrow.x >= 0.0);
    CHECK(narrow.right() <= 360.0);
}
