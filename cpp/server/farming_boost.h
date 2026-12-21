#pragma once
// The farming boost.
//
// Killing Ultra and Super mobs while moving builds a drop boost, up to 3x:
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
// Moving the exact same way over and over (a macro: the same inputs held for
// the same times, repeated) counts as standing still.
//
// Loot from an Eternal or Apex (or a Universal event) is never boosted, and
// nor is picking up Hel's sacrifice.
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
#include <deque>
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

inline constexpr double kMaxBoost = 3.0;
inline constexpr double kMinBoost = 0.5;
inline constexpr double kUltraGain = 0.0015;
inline constexpr double kSuperGain = 0.015;
inline constexpr double kApexCap = 3.0;
inline constexpr double kPerRarityBelow = 30.0;
inline constexpr double kMinute = 60.0 * 1000.0;
/// Moved at least this far (two tiles) in the last kStillWindow = moving.
inline constexpr double kMoveDistance = 512.0;
inline constexpr double kStillWindow = 20.0 * 1000.0;

// --- macro detection ---------------------------------------------------------
// Movement is recorded as segments: one input (direction and strength) and how
// long it was held. A macro plays the same segments back with the same timing;
// a person never repeats several in a row to within a few ticks.
/// Segments compared at once.
inline constexpr int kMacroRun = 8;
/// Segments remembered.
inline constexpr std::size_t kMacroHistory = 48;
/// How close two holds must be to count as the same: this many ms, or this
/// fraction of the hold, whichever is more (network jitter).
inline constexpr double kMacroSlackMs = 60.0;
inline constexpr double kMacroSlackFraction = 0.025;
/// A hold this short or long is not timed (taps and long straight walks are
/// what people do too).
inline constexpr double kMacroShortest = 250.0;
inline constexpr double kMacroLongest = 15.0 * 1000.0;
/// Repeats in a row before the movement is called a macro.
inline constexpr int kMacroRepeats = 4;
/// How long a macro flag lasts after the last repeat.
inline constexpr double kMacroHoldMs = 60.0 * 1000.0;

struct MoveSegment {
    long long sig = 0;     // quantised direction and strength; -1 = no input
    double heldMs = 0;
};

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
    // macro detection
    std::deque<MoveSegment> segments;
    long long curSig = -2;          // -2: nothing recorded yet
    double curSince = 0;
    int macroStreak = 0;
    double macroUntil = -1e18;
    bool macroWarned = false;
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

inline bool macroing(const State& s, double now) { return now < s.macroUntil; }
inline bool moving(const State& s, double now) {
    return now - s.lastMove <= kStillWindow && !macroing(s, now);
}

/// One input's signature: its bearing to about half a degree and its strength
/// to a twentieth, or -1 when nothing is held.
inline long long moveSignature(double angle, double strength) {
    if (!(strength > 0.01)) return -1;
    double a = std::fmod(angle, 2.0 * 3.14159265358979323846);
    if (a < 0) a += 2.0 * 3.14159265358979323846;
    const long long bearing = static_cast<long long>(std::lround(a * 100.0)) % 629;
    const long long force = static_cast<long long>(std::lround(std::min(1.0, strength) * 20.0));
    return bearing * 32 + force;
}

inline bool sameHold(const MoveSegment& a, const MoveSegment& b) {
    if (a.sig != b.sig) return false;
    const double slack = std::max(kMacroSlackMs, kMacroSlackFraction * std::max(a.heldMs, b.heldMs));
    return std::abs(a.heldMs - b.heldMs) <= slack;
}

/// True when the newest kMacroRun segments were played before, the same way.
inline bool repeatsItself(const std::deque<MoveSegment>& seg) {
    const std::size_t n = seg.size();
    const std::size_t run = kMacroRun;
    if (n < run * 2) return false;
    int timed = 0;
    for (std::size_t i = n - run; i < n; ++i) {
        if (seg[i].heldMs >= kMacroShortest && seg[i].heldMs <= kMacroLongest) ++timed;
    }
    // A run that is all one hold (walking straight) or untimed proves nothing.
    if (timed < static_cast<int>(run) - 1) return false;
    bool varied = false;
    for (std::size_t i = n - run + 1; i < n; ++i) varied = varied || seg[i].sig != seg[n - run].sig;
    if (!varied) return false;
    for (std::size_t start = 0; start + run <= n - run; ++start) {
        bool same = true;
        for (std::size_t k = 0; k < run && same; ++k) same = sameHold(seg[start + k], seg[n - run + k]);
        if (same) return true;
    }
    return false;
}

/// Records this tick's movement input; returns a message the first time a
/// macro is caught.
inline std::string watchInput(State& s, double now, double angle, double strength) {
    const long long sig = moveSignature(angle, strength);
    if (s.curSig == -2) { s.curSig = sig; s.curSince = now; return ""; }
    if (sig == s.curSig) return "";
    s.segments.push_back({s.curSig, now - s.curSince});
    while (s.segments.size() > kMacroHistory) s.segments.pop_front();
    s.curSig = sig;
    s.curSince = now;
    if (repeatsItself(s.segments)) {
        if (++s.macroStreak >= kMacroRepeats) {
            s.macroUntil = now + kMacroHoldMs;
            if (!s.macroWarned) {
                s.macroWarned = true;
                return "Boost " + std::string(fmt(s.boost)) +
                       " - the same movement over and over counts as standing still";
            }
        }
    } else {
        s.macroStreak = std::max(0, s.macroStreak - 1);
        if (!macroing(s, now)) s.macroWarned = false;
    }
    return "";
}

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
inline std::string tick(State& s, Vec2 pos, double now, double bossDamage);
/// tick() with the flower's movement input, which the macro check reads.
inline std::string tick(State& s, Vec2 pos, double now, double bossDamage, double moveAngle,
                        double moveStrength) {
    const std::string caught = watchInput(s, now, moveAngle, moveStrength);
    const std::string note = tick(s, pos, now, bossDamage);
    return caught.empty() ? note : caught;
}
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
