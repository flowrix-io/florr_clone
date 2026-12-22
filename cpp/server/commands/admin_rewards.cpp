// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/commands/admin_command.h"

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"

namespace flix {
using namespace command;

// Generate the code.
// Time O(bytes + log fields + T), space O(bytes + S).
void GameServer::AdminCommand::generateCode() {
    if (lacks(AdminPower::GivePetals)) return;
    if (words.size() < 2) {
        out("Usage: generate_code <stars> [maxUses]");
        out("  Default maxUses is 1. Use 0 for unlimited.");
        out("  Examples:");
        out("    generate_code 100  (single use)");
        out("    generate_code 500 10  (max 10 uses)");
        out("    generate_code 1000 0  (unlimited uses)");
        out("    gen_code 1000  (shorthand, single use)");
        return;
    }
    // Star amounts can exceed a signed 32-bit integer.
    double stars = 0;
    if (!parseNumber(words[1], stars) || !(stars >= 1.0)) {
        out("Invalid stars amount. Usage: generate_code <stars> [maxUses]");
        out("  Default maxUses is 1. Use 0 for unlimited.");
        return;
    }
    // Only an explicit zero means unlimited uses.
    int maxUses = 1;
    if (words.size() >= 3) {
        int requested = 0;
        if (parseInteger(words[2], requested) && requested >= 0) maxUses = requested;
    }

    Json& codes = server.database_.rawTable("codes");
    std::string code;
    for (int attempt = 0; attempt < 100; ++attempt) {
        code = mintCode();
        if (!codes.contains(code)) break;
        code.clear();
    }
    if (code.empty()) {
        out("Failed to generate unique code after 100 attempts");
        return;
    }

    stars = std::floor(stars);

    Json entry = Json::object();
    entry["code"] = code;
    entry["stars"] = stars;
    // The redemption handler treats a missing limit as unlimited.
    if (maxUses > 0) entry["maxUses"] = maxUses;
    entry["uses"] = 0;
    entry["usedBy"] = Json::array();
    entry["createdBy"] = session.username;
    entry["createdAt"] = static_cast<double>(server.database_.nowMillis());
    codes[code] = std::move(entry);
    server.database_.markDirty();

    out("[CODE GENERATED]");
    out("Code: " + code);
    out("Stars: " + wholeNumber(stars));
    out(maxUses > 0 ? "Max Uses: " + std::to_string(maxUses) : "Max Uses: Unlimited");
    out("Created by: " + session.username);
    out("Players can redeem this code in the shop!");
    // Not the code itself: it is a bearer credential for stars, and the
    // log is read by more than its holder. The table keeps createdBy.
    audit("generated a star code worth " + wholeNumber(stars) + " stars, " +
          (maxUses > 0 ? std::to_string(maxUses) + " use(s)" : std::string("unlimited uses")));
}

// List the codes.
// Time O(n^2 + T), space O(bytes + S).
void GameServer::AdminCommand::listCodes() {
    if (lacks(AdminPower::GivePetals)) return;
    const Json& codes = server.database_.storedTable("codes");
    if (!codes.isObject() || codes.keys().empty()) {
        out("No codes have been generated.");
        return;
    }
    out("[GENERATED CODES] (" + std::to_string(codes.keys().size()) + " total)");
    for (const std::string& code : codes.keys()) {
        const Json& entry = codes[code];
        const int maxUses = entry["maxUses"].asInt(0);
        out("Code: " + code);
        out("  Stars: " + wholeNumber(entry["stars"].asDouble(0)));
        out("  Uses: " + std::to_string(entry["uses"].asInt(0)) +
            (maxUses > 0 ? "/" + std::to_string(maxUses) : std::string(" (unlimited)")));
        out("  Created by: " + entry["createdBy"].asString("Unknown"));
        const std::int64_t createdAt = static_cast<std::int64_t>(entry["createdAt"].asDouble(0));
        if (createdAt > 0) out("  Created: " + localeTimestamp(createdAt));
    }
}

// Delete the code.
// Time O(n^2), space O(bytes).
void GameServer::AdminCommand::deleteCode() {
    if (lacks(AdminPower::GivePetals)) return;
    if (words.size() != 2) {
        out("Usage: delete_code <code>");
        return;
    }
    std::string code = words[1];
    for (char& c : code)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    Json& codes = server.database_.rawTable("codes");
    if (!codes.contains(code)) {
        out("Code " + code + " not found.");
        return;
    }
    codes.erase(code);
    server.database_.markDirty();
    out("Code " + code + " has been deleted.");
}

// Send a notification.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::notification() {
    const std::string type = words.size() >= 2 ? lowerCase(words[1]) : std::string();
    const std::string text = words.size() >= 3 ? joined(words, 2) : std::string();
    if (text.empty()) {
        out("Usage: notification <type> <message>");
        out("  Or: notify <type> <message> (shorthand)");
        out("  Valid types: super_craft, unique_craft, apex_craft, star_code, universal_craft");
        out("  Examples:");
        out("    notification star_code Special event starting now!");
        out("    notify unique_craft New eternal petal discovered!");
        return;
    }
    // The feed's own list of tags (notificationKind), so a tag the console
    // accepts is always one the feed can tell apart from Generic.
    if (notificationKind(type) == net::NotificationKind::Generic) {
        out("Invalid notification type. Valid types: super_craft, unique_craft, apex_craft, "
            "star_code, universal_craft");
        return;
    }
    // The same writer a rare craft and a redeemed code go through, so a
    // hand-written notice cannot end up shaped differently from an earned
    // one.
    server.addNotification(type, text);
    out("Notification created: " + text);
}

// Clear the notifications.
// Time O(n), space O(bytes).
void GameServer::AdminCommand::clearNotifications() {
    Json& feed = server.database_.rawArrayTable("notifications");
    const std::size_t count = feed.size();
    feed = Json::array();
    server.database_.markDirty();
    out("Cleared " + std::to_string(count) + " notification(s)");
}

} // namespace flix
