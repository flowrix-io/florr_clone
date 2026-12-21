#pragma once
// The boost the server last told this client (the farming boost). The
// server sends it as a Notice that starts with kBoostTag; the client
// keeps the number for the HUD instead of printing the line in chat.
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>

namespace boost_view {
inline constexpr const char* kBoostTag = "\x01" "farm-boost:";
/// What a pickup really gave, beyond the one item its cue counts:
/// "petal,rarity,delta;" repeated. Kept until the death card's tally takes it.
inline constexpr const char* kLootTag = "\x01" "farm-loot:";
inline std::map<std::pair<std::uint16_t, int>, long long>& pendingLoot() {
    static std::map<std::pair<std::uint16_t, int>, long long> pending;
    return pending;
}
inline double& value() { static double v = 1.0; return v; }
inline bool& known() { static bool k = false; return k; }
/// True (and the value kept) when `text` was a boost update.
inline bool take(const std::string& text) {
    const std::string loot = kLootTag;
    if (text.compare(0, loot.size(), loot) == 0) {
        const char* p = text.c_str() + loot.size();
        while (*p != '\0') {
            char* end = nullptr;
            const long petal = std::strtol(p, &end, 10);
            if (end == p || *end != ',') break;
            p = end + 1;
            const long rarity = std::strtol(p, &end, 10);
            if (end == p || *end != ',') break;
            p = end + 1;
            const long long delta = std::strtoll(p, &end, 10);
            if (end == p) break;
            p = *end == ';' ? end + 1 : end;
            if (petal >= 0 && petal < 65536 && delta != 0)
                pendingLoot()[{static_cast<std::uint16_t>(petal), static_cast<int>(rarity)}] += delta;
        }
        return true;
    }
    const std::string tag = kBoostTag;
    if (text.compare(0, tag.size(), tag) != 0) return false;
    value() = std::strtod(text.c_str() + tag.size(), nullptr);
    known() = true;
    return true;
}
}  // namespace boost_view
