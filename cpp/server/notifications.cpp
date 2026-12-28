// The global notification feed: rare crafts and star codes, kept in the
// database and paged to whoever opens the panel.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <string>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "shared/game/config.h"

namespace flix {

namespace {

/// How many rows of the global feed are kept. The browser build trims to the
/// last thousand on every write, so a feed that has been running for months is
/// still one screen of scrollback rather than a megabyte of the save file.
constexpr std::size_t kNotificationHistory = 1000;

} // namespace

// Outside the file's own namespace, and declared in game_server.h, because the
// console's `notification` command (server/chat_commands.cpp) asks it which
// tags are real.
// Get the notification kind.
// Time O(1), space O(1).
net::NotificationKind notificationKind(const std::string& type) {
    if (type == "super_craft") return net::NotificationKind::SuperCraft;
    // The database tags an eternal craft unique_craft, eternal's old name, as
    // it files eternal items under "unique"; eternal_craft, which rows were
    // briefly written with, still reads.
    if (type == "unique_craft" || type == "eternal_craft") return net::NotificationKind::EternalCraft;
    if (type == "apex_craft") return net::NotificationKind::ApexCraft;
    if (type == "star_code") return net::NotificationKind::StarCode;
    if (type == "universal_craft") return net::NotificationKind::UniversalCraft;
    if (type == "universal_spawn") return net::NotificationKind::UniversalSpawn;
    return net::NotificationKind::Generic;
}

namespace {

// Check for a craft.
// Time O(1), space O(1).
bool isCraft(net::NotificationKind kind) {
    return kind == net::NotificationKind::SuperCraft || kind == net::NotificationKind::EternalCraft ||
           kind == net::NotificationKind::ApexCraft || kind == net::NotificationKind::UniversalCraft;
}

/// The petal a craft row written before rows carried a `subject` names, read
/// back out of its sentence: "<A|An|The> <Tier> <Petal>[ xN] has been
/// crafted|forged by ...". kNoPetal when the sentence is not that shape.
/// Get the crafted petal.
/// Time O(items * bytes), space O(bytes).
std::uint16_t craftedPetalOf(const ContentRegistry& content, const std::string& message) {
    std::size_t end = message.find(" has been crafted by ");
    if (end == std::string::npos) end = message.find(" has been forged by ");
    if (end == std::string::npos) return kNoPetal;
    // Past the article and the tier, both one word.
    std::size_t start = message.find(' ');
    if (start == std::string::npos || start >= end) return kNoPetal;
    start = message.find(' ', start + 1);
    if (start == std::string::npos || start >= end) return kNoPetal;
    std::string name = message.substr(start + 1, end - start - 1);
    // A stack's " xN".
    const std::size_t x = name.rfind(" x");
    if (x != std::string::npos && x + 2 < name.size() &&
        name.find_first_not_of("0123456789", x + 2) == std::string::npos) {
        name.erase(x);
    }
    for (std::size_t i = 0; i < content.petalCount(); ++i) {
        const auto index = static_cast<std::uint16_t>(i);
        if (content.petal(index).name == name) return index;
    }
    return kNoPetal;
}

/// The same, for a universal spawn: "A Universal <Mob> has spawned in ...".
/// Get the spawned mob.
/// Time O(items * bytes), space O(bytes).
std::uint16_t spawnedMobOf(const ContentRegistry& content, const std::string& message) {
    const std::string lead = "A Universal ";
    const std::size_t end = message.find(" has spawned in ");
    if (message.compare(0, lead.size(), lead) != 0 || end == std::string::npos || end <= lead.size()) {
        return kInvalidIndex;
    }
    const std::string name = message.substr(lead.size(), end - lead.size());
    for (std::size_t i = 0; i < content.mobCount(); ++i) {
        const auto index = static_cast<std::uint16_t>(i);
        if (content.mob(index).name == name) return index;
    }
    return kInvalidIndex;
}

/// What the panel draws a row's icon from: the index of the petal a craft
/// made, or of the mob a universal spawn placed, and kInvalidIndex for
/// anything else -- or for a subject this build's content no longer has.
/// Get the subject index.
/// Time O(log fields + items * bytes), space O(bytes).
std::uint16_t subjectIndex(const ContentRegistry& content, const Json& entry,
                           net::NotificationKind kind) {
    const bool craft = isCraft(kind);
    if (!craft && kind != net::NotificationKind::UniversalSpawn) return kInvalidIndex;
    const std::string subject = entry["subject"].asString();
    if (!subject.empty()) {
        return craft ? content.petalIndex(subject) : content.mobIndex(subject);
    }
    const std::string message = entry["message"].asString();
    return craft ? craftedPetalOf(content, message) : spawnedMobOf(content, message);
}

} // namespace

// Add the notification.
// Time O(n + T), space O(bytes + S) (including shNotify() and rawArrayTable()).
void GameServer::addNotification(const std::string& type, const std::string& message,
                                 const std::string& subject) {
    if (shard_) {
        shNotify(type, message, subject);
        return;
    }
    // rawArrayTable, never rawTable: this is the one unmodelled table stored
    // as an ARRAY, the shape the browser build gave it, and coercing it would
    // replace the whole feed with an empty object.
    Json& feed = database_.rawArrayTable("notifications");
    const std::int64_t now = database_.nowMillis();
    Json entry = Json::object();
    entry["id"] = std::to_string(now) + "-" + std::to_string(++notificationSequence_);
    entry["type"] = type;
    entry["message"] = message;
    if (!subject.empty()) entry["subject"] = subject;
    entry["timestamp"] = static_cast<double>(now);
    feed.push(std::move(entry));

    // Trimmed from the FRONT, because the feed is in the order it was written
    // and the newest row is the one just pushed.
    std::vector<Json>& rows = feed.items();
    if (rows.size() > kNotificationHistory) {
        rows.erase(rows.begin(),
                   rows.begin() + static_cast<std::ptrdiff_t>(rows.size() - kNotificationHistory));
    }
    database_.markDirty();
#ifdef __EMSCRIPTEN__
    // Push only new entries, once, at the feed owner. A page request, a
    // journal replay or a shard forwarding this notice must never send it.
    if (EM_ASM_INT({ return Module.flixPush && Module.flixPush.size ? 1 : 0; }) &&
        database_.flushJournal()) {
        EM_ASM({ Module.flixPush.publish(UTF8ToString($0), $1); }, message.c_str(),
               static_cast<int>(notificationKind(type)));
    }
#endif
}

// Handle the request for the notifications.
// Time O(n^2 + T), space O(n + S) (amortized).
void GameServer::handleNotifications(net::Connection& connection, ByteReader& reader) {
    const std::uint16_t limit = reader.u16();
    const double before = reader.f64();
    if (!reader.ok()) return;

    // Read through storedTable(), never rawTable(): this is the one unmodelled
    // table stored as an ARRAY, the shape the browser build gave it, and
    // rawTable() would coerce the whole feed to an empty object on the way
    // past.
    const Json& table = database_.storedTable("notifications");

    struct Row {
        const Json* entry;
        double stamp;
    };
    std::vector<Row> rows;
    if (table.isArray()) {
        rows.reserve(table.size());
        for (const Json& entry : table.items()) {
            const double stamp = entry["timestamp"].asDouble();
            // `before` is exclusive, which is what lets a page request start
            // exactly at the oldest entry the client already holds.
            if (before > 0 && stamp >= before) continue;
            rows.push_back({&entry, stamp});
        }
    }
    // Compare rows by stamp.
    // Callback time O(1), space O(1).
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.stamp > b.stamp; });

    const std::size_t want = std::min<std::size_t>(limit == 0 ? 50 : limit, 200);
    const std::size_t shown = std::min(want, rows.size());

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Notifications));
    // "More" is a full page, not a count of what is left: the browser reads
    // `batch.length === limit` and so pages one request past the end.
    w.boolean(shown == want);
    w.u16(static_cast<std::uint16_t>(shown));
    for (std::size_t i = 0; i < shown; ++i) {
        const Json& entry = *rows[i].entry;
        w.str(entry["id"].asString());
        const net::NotificationKind kind = notificationKind(entry["type"].asString());
        w.u8(static_cast<std::uint8_t>(kind));
        w.u16(subjectIndex(content(), entry, kind));
        w.str(entry["message"].asString());
        w.f64(rows[i].stamp);
    }
    connection.send(w);
}

} // namespace flix
