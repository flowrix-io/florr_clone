#pragma once
// The daily streak's petal: the first login of each UTC day hands out one free
// petal beside the stars it already pays.
//
// WHICH petal is uniform: every petal that may be given at all is as likely as
// any other. WHAT TIER it comes at is read off what the account already holds,
// on its three best rungs:
//
//   B    the highest ladder tier the account holds at least one petal of,
//        but never above kDailyRewardTopRarity (eternal)
//   luck 1 + min(streak, 100) / 50                    1.0 on day one, 3.0 at day 100
//   P(B)   = min(cap, luck * nB^2 / 16000)            nB:  copies at B and up
//          cap rises from 25% toward 50% with apex (and higher) held
//   P(B-1) = min(65%, luck * nB1^2 / 500000)          nB1: copies held at B-1
//   P(B-2) = whatever is left                         never below 10%
//
// So the best tier stays nearly out of reach until it is stockpiled -- four
// copies of it is a 0.1% chance -- while the tier below opens up much sooner,
// and a long streak multiplies both. A rung below common is common.
//
// It is a login gift, not a jackpot: nothing above eternal is ever given, and
// only petals that are easy to come by are in the draw at all -- never an
// admin petal, nor a rare drop, a boss's egg or a petal with no ordinary drop
// (kDailyRewardMaxRank, measured by collectionBaseRanks on the server).
//
// Pure and deterministic: the roll is seeded by the account and the day, so the
// same login always draws the same petal and a reconnect cannot re-roll it.
// Nothing here touches the database; GameServer::sendDailyStreak counts the
// holdings, rolls, and grants.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "shared/core/types.h"
#include "shared/game/config.h"
#include "shared/game/rarity.h"

namespace flix {

/// Copies held at each ladder rung, every petal summed and worn ones included.
/// A double because a veteran's commons run to millions, and the odds square
/// them.
using DailyRewardTotals = std::array<double, kLadderRarityCount>;

/// The highest tier the daily petal ever comes at, whatever the account holds:
/// apex is earned, never handed out for logging in.
inline constexpr Rarity kDailyRewardTopRarity = Rarity::Eternal;

/// The rarest petal the draw may name, on the 1 (everywhere) to 100 (no
/// ordinary drop) acquisition scale of collectionBaseRanks
/// (server/collection_ranks.h). 25 keeps every everyday drop and leaves out
/// the rare ones: c++, c--, amulet, capacitor, yggdrasil, third eye, nazar,
/// basil, mimic, spaceship, the boss eggs and everything only crafted,
/// converted or handed out by a rule of its own.
inline constexpr int kDailyRewardMaxRank = 25;

/// Which petals, by index, are common enough to be the daily petal. Built by
/// the server from its drop tables; the roll gives nothing outside it.
using DailyRewardPool = std::vector<bool>;

/// The streak stops adding luck here: day 100 and day 400 roll alike.
inline constexpr int kDailyRewardLuckStreakCap = 100;
/// Luck gained per day of streak.
inline constexpr double kDailyRewardLuckPerDay = 1.0 / 50.0;

/// The best tier's ceiling, and the stockpile that reaches it: 64 copies at
/// luck 1 is 4096 / 16000, just past 25%.
inline constexpr double kDailyRewardBestCap = 0.25;
inline constexpr double kDailyRewardBestScale = 16000.0;

/// The second tier's ceiling, and its far larger scale: a tier below the best
/// is held in hundreds long before the best is held in tens.
inline constexpr double kDailyRewardSecondCap = 0.65;
inline constexpr double kDailyRewardSecondScale = 500000.0;

/// Apex (and higher) copies are never handed out, but they now improve the
/// daily: they count toward the top tier's odds like eternals, and each lifts
/// the top tier's ceiling above kDailyRewardBestCap, up to kDailyRewardBestCapMax.
/// 64 copies above the cap reach the max; the bonus squares the count, as the
/// tier chances do.
inline constexpr double kDailyRewardBestCapMax = 0.50;
inline constexpr double kDailyRewardApexCapScale = 16384.0;

/// The streak's multiplier on both of the top two chances.
/// Get the daily reward luck.
/// Time O(1), space O(1).
inline double dailyRewardLuck(int streak) {
    return 1.0 + std::clamp(streak, 0, kDailyRewardLuckStreakCap) * kDailyRewardLuckPerDay;
}

/// The highest ladder tier held at least once, capped at
/// kDailyRewardTopRarity -- an account holding only apex rolls at eternal, not
/// at common; common for an empty bag.
/// Get the daily reward best.
/// Time O(1), space O(1).
inline Rarity dailyRewardBest(const DailyRewardTotals& totals) {
    for (int i = kLadderRarityCount - 1; i > 0; --i) {
        if (totals[static_cast<std::size_t>(i)] >= 1.0) {
            return static_cast<Rarity>(std::min(i, rarityIndex(kDailyRewardTopRarity)));
        }
    }
    return Rarity::Common;
}

/// The three outcomes of one roll, best first, and how likely each is.
struct DailyRewardOdds {
    Rarity best = Rarity::Common;
    /// best, one below it, two below it -- each floored at common.
    std::array<Rarity, 3> tier{};
    /// Sums to 1.
    std::array<double, 3> chance{};
};

// Get the daily reward odds.
// Time O(1), space O(1).
inline DailyRewardOdds dailyRewardOdds(const DailyRewardTotals& totals, int streak) {
    DailyRewardOdds odds;
    odds.best = dailyRewardBest(totals);
    const int b = rarityIndex(odds.best);
    const double luck = dailyRewardLuck(streak);
    // Copies held above the daily cap (apex, universal): never given, but they
    // count toward the top tier's chance and raise its ceiling.
    double aboveCap = 0.0;
    for (int i = b + 1; i < kLadderRarityCount; ++i)
        aboveCap += totals[static_cast<std::size_t>(i)];
    const double held = totals[static_cast<std::size_t>(b)] + aboveCap;
    const double heldBelow = b >= 1 ? totals[static_cast<std::size_t>(b - 1)] : 0.0;
    const double bestCap = std::min(kDailyRewardBestCapMax,
                                    kDailyRewardBestCap + aboveCap * aboveCap / kDailyRewardApexCapScale);
    odds.chance[0] = std::min(bestCap, luck * held * held / kDailyRewardBestScale);
    odds.chance[1] =
        std::min(kDailyRewardSecondCap, luck * heldBelow * heldBelow / kDailyRewardSecondScale);
    odds.chance[2] = 1.0 - odds.chance[0] - odds.chance[1];
    for (int k = 0; k < 3; ++k)
        odds.tier[static_cast<std::size_t>(k)] = static_cast<Rarity>(std::max(0, b - k));
    return odds;
}

/// Whether the daily roll may hand out this petal to an account whose best
/// tier is `best`, by its config alone (the roll also needs it in the
/// DailyRewardPool).
///
/// Out: operator-only petals; magic and glitch forms; the ones handed out by a rule of their own (the
/// sacrifice, the crown -- a free copy would void the rule they exist for); the
/// egg of a mob its config forbids eggs of; anything that only exists above the
/// ladder; and anything whose lowest tier is above the account's best, which
/// would be a tier it never reached handed over for logging in.
/// Check the daily reward may give.
/// Time O(bytes), space O(bytes).
inline bool dailyRewardMayGive(std::uint16_t petalIndex, Rarity best) {
    if (petalIndex >= content().petalCount()) return false;
    const PetalConfig& petal = content().petal(petalIndex);
    if (petal.isAdminPetal) return false;
    // Converted into by an orb, never found as they are.
    if (content().isMagicForm(petalIndex) || content().isGlitchForm(petalIndex)) return false;
    if (petalHasOwnSource(petal)) return false;
    const int lowest = rarityIndex(petal.minRarity);
    if (lowest >= kLadderRarityCount) return false;
    if (lowest > rarityIndex(best)) return false;
    constexpr char kEggSuffix[] = "_egg";
    constexpr std::size_t kEggSuffixLen = sizeof(kEggSuffix) - 1;
    if (petal.id.size() > kEggSuffixLen &&
        petal.id.compare(petal.id.size() - kEggSuffixLen, kEggSuffixLen, kEggSuffix) == 0) {
        const std::uint16_t mob =
            content().mobIndex(petal.id.substr(0, petal.id.size() - kEggSuffixLen));
        if (mob != kInvalidIndex && content().mob(mob).noEggDrop) return false;
    }
    return true;
}

/// The seed for one account's roll on one UTC day (days since the epoch).
/// FNV-1a over the id, as the assemblers hash their map: an account id is a
/// string, and two accounts must not share a day's draw.
/// Get the daily reward seed.
/// Time O(bytes), space O(1).
inline std::uint64_t dailyRewardSeed(const std::string& userId, std::int64_t day) {
    std::uint64_t hash = 1469598103934665603ull;
    for (const unsigned char c : userId)
        hash = (hash ^ c) * 1099511628211ull;
    return hash ^ (static_cast<std::uint64_t>(day) * 0x9E3779B97F4A7C15ull);
}

/// What one roll gave. `petalIndex` is kNoPetal when nothing could be given.
struct DailyRewardPetal {
    std::uint16_t petalIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
    // Check whether the reward has already been granted.
    // Time O(1), space O(1).
    bool given() const { return petalIndex != kNoPetal; }
};

/// The day's petal for `userId` holding `totals` on day `streak` of a streak,
/// drawn from the petals `pool` marks common enough to give. A petal that does not come as low as the rolled tier comes at its own
/// lowest instead, which is never above the best (dailyRewardMayGive).
/// Roll for the daily reward petal.
/// Time O(items * bytes), space O(items + bytes) (amortized).
inline DailyRewardPetal rollDailyRewardPetal(const DailyRewardTotals& totals, int streak,
                                             const std::string& userId, std::int64_t day,
                                             const DailyRewardPool& pool) {
    DailyRewardPetal out;
    const DailyRewardOdds odds = dailyRewardOdds(totals, streak);

    // Display order, not load order: the pool, and so the draw, is the same
    // on every machine that loaded the same petals.json.
    std::vector<std::uint16_t> candidates;
    for (const std::uint16_t index : content().petalDisplayOrder()) {
        if (index >= pool.size() || !pool[index]) continue;
        if (dailyRewardMayGive(index, odds.best)) candidates.push_back(index);
    }
    if (candidates.empty()) return out;

    Rng rng(dailyRewardSeed(userId, day));
    out.petalIndex = candidates[rng.below(static_cast<std::uint32_t>(candidates.size()))];
    const double roll = rng.unit();
    Rarity tier = odds.tier[2];
    if (roll < odds.chance[0])
        tier = odds.tier[0];
    else if (roll < odds.chance[0] + odds.chance[1])
        tier = odds.tier[1];
    const Rarity lowest = content().petal(out.petalIndex).minRarity;
    out.rarity = rarityIndex(tier) < rarityIndex(lowest) ? lowest : tier;
    return out;
}

} // namespace flix
