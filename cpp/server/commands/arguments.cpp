// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "server/commands/arguments.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <limits>

#include "server/admin_tiers.h"
#include "server/crypto.h"
#include "server/db.h"
#include "server/text.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/world.h"
#include "shared/game/terrain.h"

namespace flix::command {

// Reject trailing characters and overflow. Web builds cannot catch conversion exceptions.
// Parse the integer.
// Time O(bytes), space O(1).
bool parseInteger(const std::string& text, int& out) {
    if (text.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const long long value = std::strtoll(text.c_str(), &end, 10);
    if (end == text.c_str() || errno == ERANGE) return false;
    const std::size_t used = static_cast<std::size_t>(end - text.c_str());
    if (used != text.size()) return false;
    if (value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max()) {
        return false;
    }
    out = static_cast<int>(value);
    return true;
}

// Parse the number.
// Time O(bytes), space O(1).
bool parseNumber(const std::string& text, double& out) {
    if (text.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || errno == ERANGE) return false;
    const std::size_t used = static_cast<std::size_t>(end - text.c_str());
    if (used != text.size() || !std::isfinite(value)) return false;
    out = value;
    return true;
}

// Get the whole number.
// Time O(bytes), space O(bytes).
std::string wholeNumber(double value) {
    char buffer[40];
    std::snprintf(buffer, sizeof buffer, "%.0f", value);
    return buffer;
}

// Find the sane coordinate in the selected area.
// Time O(1), space O(1).
bool saneCoordinateIn(const Terrain& terrain, Realm realm, double x, double y) {
    // Ground that repeats for ever is under every number there is.
    if (terrain.repeats(realm)) return std::isfinite(x) && std::isfinite(y);
    const Rect bounds = terrain.realmBounds(realm);
    return std::isfinite(x) && std::isfinite(y) && x >= bounds.left() && y >= bounds.top() &&
           x <= bounds.right() && y <= bounds.bottom();
}

// Format the realm extent text.
// Time O(bytes), space O(bytes).
std::string realmExtentText(const Terrain& terrain, Realm realm) {
    const Rect bounds = terrain.realmBounds(realm);
    return std::to_string(static_cast<long long>(bounds.left())) + ".." +
           std::to_string(static_cast<long long>(bounds.right())) + " x " +
           std::to_string(static_cast<long long>(bounds.top())) + ".." +
           std::to_string(static_cast<long long>(bounds.bottom()));
}

// Get the realm.
// Time O(1), space O(1).
Realm realmOf(const World& world, Entity entity) {
    const Transform* transform = world.tryGet<Transform>(entity);
    return transform != nullptr ? transform->realm : Realm::Overworld;
}

// Unlike a save file, a command with a typo should never default to Common.
// Parse the rarity strict.
// Time O(bytes), space O(bytes).
bool parseRarityStrict(const std::string& text, Rarity& out) {
    const std::string key = lowerCase(text);
    for (int i = 0; i < kRarityCount; ++i) {
        // Admin commands call eternal "unique", as the database does
        // (kRaritySaveKeys); "eternal", the name players see, works too.
        if (key == kRarityNames[static_cast<std::size_t>(i)] ||
            key == kRaritySaveKeys[static_cast<std::size_t>(i)]) {
            out = static_cast<Rarity>(i);
            return true;
        }
    }
    return false;
}

// Get the admin rarity name.
// Time O(1), space O(1).
const char* adminRarityName(Rarity rarity) {
    return raritySaveKey(rarity);
}

// Get the rarity list.
// Time O(bytes), space O(bytes).
std::string rarityList() {
    std::string out;
    for (int i = 0; i < kRarityCount; ++i) {
        if (i > 0) out += ", ";
        out += kRaritySaveKeys[static_cast<std::size_t>(i)];
    }
    return out;
}

// Get the joined.
// Time O(words * bytes), space O(bytes).
std::string joined(const std::vector<std::string>& words, std::size_t from) {
    std::string out;
    for (std::size_t i = from; i < words.size(); ++i) {
        if (!out.empty()) out += ' ';
        out += words[i];
    }
    return out;
}

// Get the argument.
// Time O(bytes), space O(bytes).
std::string argumentOf(const std::string& line) {
    const std::size_t space = line.find_first_of(" \t");
    if (space == std::string::npos) return {};
    return trimmed(line.substr(space + 1));
}

// Parse the duration time in milliseconds.
// Time O(iterations * bytes), space O(bytes).
bool parseDurationMillis(const std::string& text, double& out) {
    std::size_t digits = 0;
    while (digits < text.size() && std::isdigit(static_cast<unsigned char>(text[digits]))) {
        ++digits;
    }
    if (digits == 0) return false;
    std::string unit = text.substr(digits);
    while (!unit.empty() && (unit.front() == ' ' || unit.front() == '\t'))
        unit.erase(0, 1);
    unit = lowerCase(unit);

    double scale = 0;
    if (unit.empty() || unit == "s" || unit == "sec" || unit == "secs")
        scale = 1000.0;
    else if (unit == "m" || unit == "min" || unit == "mins")
        scale = 60000.0;
    else if (unit == "h" || unit == "hr" || unit == "hrs")
        scale = 3600000.0;
    else
        return false;

    out = std::strtod(text.substr(0, digits).c_str(), nullptr) * scale;
    return true;
}

// Get the kilobytes.
// Time O(bytes), space O(bytes).
std::string kilobytes(std::size_t bytes) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.1f", static_cast<double>(bytes) / 1024.0);
    return buffer;
}

// Get the verb.
// Time O(bytes^2), space O(bytes).
std::string verbOf(const std::string& line) {
    const std::vector<std::string> words = splitWords(line);
    return words.empty() ? std::string() : lowerCase(words[0]);
}

// Get the plural.
// Time O(bytes), space O(bytes).
std::string plural(int n, const char* singular, const char* many) {
    return std::to_string(n) + " " + (n == 1 ? singular : many);
}

// Format the ago label.
// Time O(bytes), space O(bytes).
std::string agoLabel(std::int64_t millis) {
    const long minutes = static_cast<long>(millis / 60000);
    if (minutes < 1) return "just now";
    if (minutes < 60) return std::to_string(minutes) + "m ago";
    return std::to_string(minutes / 60) + "h " + std::to_string(minutes % 60) + "m ago";
}

// Format the clock wait label.
// Time O(bytes), space O(bytes).
std::string clockWaitLabel(double leftMillis) {
    if (leftMillis <= 0.0) return "ready";
    const long seconds = static_cast<long>(std::ceil(leftMillis / 1000.0));
    if (seconds < 3600) {
        return std::to_string(seconds / 60) + "m " + std::to_string(seconds % 60) + "s";
    }
    return std::to_string(seconds / 3600) + "h " + std::to_string(seconds % 3600 / 60) + "m";
}

// Get the locale timestamp.
// Time O(bytes), space O(bytes).
std::string localeTimestamp(std::int64_t millis) {
    const std::time_t seconds = static_cast<std::time_t>(millis / 1000);
    std::tm parts{};
    localtime_r(&seconds, &parts);
    char buffer[64];
    if (std::strftime(buffer, sizeof buffer, "%m/%d/%Y, %I:%M:%S %p", &parts) == 0) return {};
    return buffer;
}

// Get the UTC timestamp.
// Time O(bytes), space O(bytes).
std::string utcTimestamp(std::int64_t millis) {
    const std::time_t seconds = static_cast<std::time_t>(millis / 1000);
    std::tm parts{};
    gmtime_r(&seconds, &parts);
    char buffer[64];
    if (std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S UTC", &parts) == 0) return {};
    return buffer;
}

// A star code is redeemable by anyone who knows it. Use the secure token source.
// Get the mint code.
// Time O(iterations * bytes), space O(bytes) (amortized).
std::string mintCode() {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::string code;
    code.reserve(8);
    while (code.size() < 8) {
        std::uint8_t byte = 0;
        crypto::secureRandom().bytes(&byte, 1);
        // 252 is the largest multiple of 36 a byte holds; drawing again above
        // it keeps every character equally likely.
        if (byte < 252) code.push_back(kAlphabet[byte % 36]);
    }
    return code;
}

// Get the invalid tier.
// Time O(bytes), space O(bytes).
std::string invalidTier(const std::string& word) {
    return "Invalid tier \"" + word + "\". A tier is a whole number from " +
           std::to_string(kTopAdminTier) + " (everything) to " + std::to_string(kBottomAdminTier) +
           ". Server owner is not a tier: it is set only in the database file on the server.";
}

} // namespace flix::command
