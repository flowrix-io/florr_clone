#pragma once
// How far an account is along each achievement (shared/game/achievements.h).
//
// Pure reads of a PlayerRecord, kept out of GameServer so the arithmetic can be
// tested without a server. The handlers that answer the client and pay a claim
// are GameServer's, in achievements.cpp.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <array>
#include <cstdint>
#include <vector>
#include <string>
#include <unordered_map>

#include "server/db.h"
#include "shared/game/achievements.h"
#include "shared/game/rarity.h"

namespace flix {

/// The record key claims are kept under: an object of achievement id -> the
/// Database::nowMillis() it was claimed at. Unknown to db.cpp, so it rides in
/// PlayerRecord::extra and round-trips like any other extra key.
inline constexpr const char* kAchievementsKey = "achievements";

/// The record key the highest tier ever crafted is kept under, as a rarity
/// save key. Like kAchievementsKey it rides in PlayerRecord::extra.
inline constexpr const char* kBestCraftKey = "bestCraft";

/// Notes a successful craft of `made` on the record, for CraftedAtRarity.
/// Record the craft.
/// Time O(log fields + bytes), space O(bytes).
void recordCraft(PlayerRecord& record, Rarity made);

/// Credit the player who discovered the first area of an Infinite zone.
void recordInfiniteZone(PlayerRecord& record);

/// Count a trip back to the title screen for failing an AFK check.
void recordAfkDespawn(PlayerRecord& record);

/// Note an AFK check passed in its last two seconds.
void recordAfkCloseCall(PlayerRecord& record);

/// What an achievement needs that the player row does not keep: the
/// account's join date, the clock, and which petals the drop tables hand out.
/// A default context (the tests', or a lookup that failed) completes none of
/// the goals that read it.
struct AchievementContext {
    /// Account::createdAtMillis: 0 for an account made before join dates were
    /// kept, -1 when it was not looked up.
    std::int64_t createdAtMillis = -1;
    /// Database::nowMillis(), wall-clock milliseconds since the epoch.
    std::int64_t nowMillis = 0;
    /// Indexed by petal index: no game mob names it as a drop.
    const std::vector<bool>* unlisted = nullptr;
    /// Indexed by petal index: nothing hands it out at all.
    const std::vector<bool>* undropped = nullptr;
};

/// Every figure an achievement goal reads, gathered in one pass over the
/// record.
struct AchievementStats {
    int level = 1;
    int mazeLevel = 1;
    double totalKills = 0;
    /// Kills at exactly each tier; KillsAtRarity sums from its tier up.
    std::array<double, kRarityCount> killsByRarity{};
    /// mob id -> kills at every tier.
    std::unordered_map<std::string, double> killsByMob;
    int speciesKilled = 0;
    /// Petal copies held at exactly each tier, the worn loadout included.
    std::array<double, kRarityCount> petalsByRarity{};
    int petalSpecies = 0;
    double stars = 0;
    int dailyStreak = 0;
    int talentPointsSpent = 0;
    int trialFloorsCleared = 0;
    double infiniteZones = 0;
    bool skinEquipped = false;
    int claimed = 0;
    /// The highest tier ever crafted, or -1 for none.
    int bestCrafted = -1;
    double afkDespawns = 0;
    bool afkCloseCall = false;
    /// From the AchievementContext.
    std::int64_t createdAtMillis = -1;
    std::int64_t nowMillis = 0;
    bool holdsUnlisted = false;
    bool holdsUndropped = false;
};

// Get the achievement stats.
// Time O(n^3 + T), space O(members + bytes + slots) (expected).
AchievementStats achievementStats(const PlayerRecord& record,
                                  const AchievementContext& context = {});

/// The goal's figure for `def`, capped at its target: what the panel's bar
/// shows. Complete exactly when it equals `def.target`.
/// Get the achievement progress.
/// Time O(bytes), space O(1) (expected).
double achievementProgress(const AchievementDef& def, const AchievementStats& stats);

// Check whether the achievement is complete.
// Time O(bytes), space O(1).
inline bool achievementComplete(const AchievementDef& def, const AchievementStats& stats) {
    return achievementProgress(def, stats) >= def.target;
}

/// Whether the record already holds a claim of `def`. Read only.
/// Check the achievement claimed.
/// Time O(log fields + bytes), space O(bytes).
bool achievementClaimed(const PlayerRecord& record, const AchievementDef& def);

/// The name style the record wears, as the wire carries it
/// (PlayerVisuals::nameStyle): kNoNameStyle unless the record names a style
/// whose achievement it has claimed. Read only.
/// Get the worn name style.
/// Time O(log fields + bytes + iterations), space O(bytes).
std::uint8_t wornNameStyle(const PlayerRecord& record);

} // namespace flix
