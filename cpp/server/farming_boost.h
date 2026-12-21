#pragma once
// The farming boost.
//
// Killing Ultra and Super mobs while moving builds a drop boost, up to 5x:
// +0.0015x per Ultra and +0.015x per Super. Anything below Ultra counts for
// nothing, and so do Eternal and Apex (bosses). Killing an Apex knocks a boost
// over 3x back down to 3x.
//
// Standing still while killing Ultra+ mobs (AFK farming) takes the same amount
// off instead, down to 0.5x.
//
// With no kill for 3 minutes the boost falls to 3x at most, at 4 minutes to 2x,
// and at 5 minutes it is gone (1x). Damaging an Eternal or Apex counts as
// activity, so a long boss fight does not cost the boost. A penalty under 1x
// does not wear off by waiting; it is won back by farming on the move.
//
// The state lives in the server's memory, per account.
//
// Drops: every petal picked up counts as `boost` petals. Whole petals go in as
// they are; what is left over goes in as the rarity below at 30 for 1 (so 0.5
// of an Ultra is 15 Mythics), and so on down. Less than one Common is kept and
// added to the next Common.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "shared/core/types.h"
#include "shared/game/rarity.h"

namespace farm_boost {
using flix::Vec2;
using flix::Rarity;
using flix::kRarityCount;

inline constexpr double kMaxBoost = 5.0;
inline constexpr double kMinBoost = 0.5;
inline constexpr double kUltraGain = 0.0015;
inline constexpr double kSuperGain = 0.015;
inline constexpr double kApexCap = 3.0;
inline constexpr double kPerRarityBelow = 30.0;
inline constexpr double kMinute = 60.0 * 1000.0;
/// Moved at least this far (two tiles) in the last kStillWindow = moving.
inline constexpr double kMoveDistance = 512.0;
inline constexpr double kStillWindow = 20.0 * 1000.0;

struct State {
    double boost = 1.0;
    double lastKill = -1e18;        // last Ultra/Super kill made on the move
    double lastBossHit = -1e18;     // last tick this flower damaged an Eternal/Apex
    double bossDamageSeen = 0;
    Vec2 anchor{};
    bool anchored = false;
    double lastMove = -1e18;
    double lastTick = 0;
    double shown = 1.0;             // last boost told to the player
    std::array<double, kRarityCount> carry{};   // fractions below one Common
    double sent = -1;               // last exact value sent to the HUD readout
    double nextSend = 0;
    unsigned long long conn = 0;      // the connection last sent to
};

inline std::unordered_map<std::string, State>& states() {
    static std::unordered_map<std::string, State> all;
    return all;
}
inline State& state(const std::string& userId) { return states()[userId]; }
/// The server clock as of the last tick (rewards are banked inside the tick).
inline double& clock() {
    static double now = 0;
    return now;
}

inline std::string fmt(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2fx", v);
    return buf;
}

inline bool moving(const State& s, double now) { return now - s.lastMove <= kStillWindow; }

/// A message for the player when the boost has moved enough to say so, else "".
inline std::string report(State& s, const std::string& why = "") {
    if (!why.empty()) { s.shown = s.boost; return "Boost " + fmt(s.boost) + " - " + why; }
    const double step = 0.25;
    if (std::floor(s.boost / step) != std::floor(s.shown / step)) {
        s.shown = s.boost;
        return "Boost " + fmt(s.boost);
    }
    return "";
}

/// A kill this account was credited with.
inline std::string onKill(State& s, Rarity rarity, double now) {
    if (rarity == Rarity::Apex) {
        if (s.boost > kApexCap) { s.boost = kApexCap; return report(s, "an Apex kill drops it to 3x"); }
        return "";
    }
    double gain = rarity == Rarity::Ultra ? kUltraGain : rarity == Rarity::Super ? kSuperGain : 0.0;
    if (gain <= 0.0) return "";
    if (!moving(s, now)) {
        s.boost = std::max(kMinBoost, s.boost - gain);
        if (std::floor(s.boost / 0.25) != std::floor(s.shown / 0.25))
            return report(s, "you are standing still, move to farm");
        return "";
    }
    s.lastKill = now;
    s.boost = std::min(kMaxBoost, s.boost + gain);
    return report(s);
}

/// Called every tick for each playing flower.
inline std::string tick(State& s, Vec2 pos, double now, double bossDamage) {
    if (!s.anchored) { s.anchor = pos; s.anchored = true; s.lastMove = now; }
    const double dx = pos.x - s.anchor.x, dy = pos.y - s.anchor.y;
    if (dx * dx + dy * dy >= kMoveDistance * kMoveDistance) { s.anchor = pos; s.lastMove = now; }
    // Hitting a boss is activity: its damage total going up keeps the boost alive.
    if (bossDamage > s.bossDamageSeen + 1e-9) s.lastBossHit = now;
    s.bossDamageSeen = bossDamage;

    s.lastTick = now;
    if (s.boost <= 1.0) return "";
    const double idle = now - std::max(s.lastKill, s.lastBossHit);
    double cap = kMaxBoost;
    if (idle >= 5 * kMinute) cap = 1.0;
    else if (idle >= 4 * kMinute) cap = 2.0;
    else if (idle >= 3 * kMinute) cap = 3.0;
    if (s.boost > cap) {
        s.boost = cap;
        return report(s, cap <= 1.0 ? "5 minutes without a kill, boost gone" : "keep killing to hold it");
    }
    return "";
}

/// What `count` petals of `rarity` come to under the boost: whole petals of
/// the rarity, the rest as the rarity below at 30 for 1, and so on down.
inline std::vector<std::pair<Rarity, int>> boostedDrop(State& s, Rarity rarity, double count = 1.0) {
    std::vector<std::pair<Rarity, int>> out;
    double amount = count * s.boost;
    int r = static_cast<int>(rarity);
    while (amount > 1e-9) {
        const int whole = static_cast<int>(std::floor(amount + 1e-9));
        if (whole > 0) out.emplace_back(static_cast<Rarity>(r), whole);
        amount -= whole;
        if (amount <= 1e-9) break;
        if (r == 0) {
            s.carry[0] += amount;
            if (s.carry[0] >= 1.0) {
                const int extra = static_cast<int>(std::floor(s.carry[0]));
                s.carry[0] -= extra;
                out.emplace_back(Rarity::Common, extra);
            }
            break;
        }
        amount *= kPerRarityBelow;
        --r;
    }
    return out;
}

}  // namespace farm_boost
