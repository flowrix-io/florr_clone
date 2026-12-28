#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "shared/core/types.h"
#include "shared/game/rarity.h"

namespace flix::farm_boost {

inline constexpr std::int64_t kDurationMillis = 60 * 60 * 1000;

struct MoveSegment {
    long long sig = 0; // quantised direction and strength; -1 = no input
    double heldMs = 0;
};

struct State {
    std::int64_t untilMillis = 0; // identifies the activation that earned this multiplier
    double boost = 1.0;
    double lastKill = -1e18;    // last Ultra/Super kill made on the move
    double lastBossHit = -1e18; // last tick this flower damaged an Eternal/Apex
    double bossDamageSeen = 0;
    Vec2 anchor{};
    /// The body last measured, and where: a player who changes body -- a
    /// splitter's other half, a respawn -- has not walked the gap between.
    std::uint64_t body = 0;
    Vec2 last{};
    bool anchored = false;
    double lastMove = -1e18;
    double shown = 1.0;     // last boost told to the player
    double commonCarry = 0; // fractions below one Common
    double sent = -1;       // last exact value sent to the HUD readout
    double nextSend = 0;
    std::uint64_t connection = 0; // the connection last sent to
    // macro detection
    std::deque<MoveSegment> segments;
    long long curSig = -2; // -2: nothing recorded yet
    double curSince = 0;
    int macroStreak = 0;
    double macroUntil = -1e18;
    bool macroWarned = false;
};

// The returned text is empty unless the player needs a notice.
// Record the kill.
// Time O(bytes), space O(bytes).
std::string onKill(State&, Rarity, double nowMillis);
// Advance the farming boost by one tick.
// Time O(bytes), space O(bytes).
std::string tick(State&, Vec2 position, double nowMillis, double bossDamage, std::uint64_t body = 0);
// Advance the farming boost by one tick.
// Time O(bytes + entries + items^2), space O(bytes).
std::string tick(State&, Vec2 position, double nowMillis, double bossDamage, double moveAngle,
                 double moveStrength, std::uint64_t body = 0);

// Half an Ultra pays 15 Mythics. Fractions smaller than a Common carry over.
// Get the boosted drop.
// Time O(iterations), space O(iterations) (amortized).
std::vector<std::pair<Rarity, int>> boostedDrop(State&, Rarity, double count = 1.0);

} // namespace flix::farm_boost
