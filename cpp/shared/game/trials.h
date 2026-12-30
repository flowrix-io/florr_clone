#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

#include "shared/game/rarity.h"

namespace flix {

inline constexpr int kTrialFloorsPerRarity = 2;
inline constexpr int kTrialChambersPerFloor = 3;
inline constexpr int kTrialStarsToUnlockNextFloor = 6;
inline constexpr int kTrialRarityCount = 10; // Common through Apex.
inline constexpr int kTrialFloorCount = kTrialRarityCount * kTrialFloorsPerRarity;
inline constexpr int kTrialPermanentFloorCount = 16; // Common through Super.
// Preserve the permanent roster and rewards from the edition before the split
// between fixed and rotating content.
inline constexpr int kPermanentTrialEdition = 692;
/// The refreshing floors' rotation (17 on). It changes only when code that
/// ships a new trial update says so, never on a timer: bump it in the commit
/// that changes the rotating trials. A new value wipes every account's scores
/// and reward flags on those floors and reshuffles their biome and roster; the
/// permanent floors are untouched. Only ever increase it, so no old save can
/// match. (693 is the December 1, 2026 rotation, which ran on a monthly clock
/// before this; keeping it leaves that month's progress in place.)
inline constexpr int kTrialSeason = 695;
inline constexpr double kTrialReviveMillis = 5000.0;
/// The waiting room's disc, before a floor starts and after it ends. A running
/// chamber is sized from its wave (trialChamberRadius) instead.
inline constexpr double kTrialArenaRadius = 1200.0;
/// The smallest a running chamber gets: a Common wave keeps its fight about
/// one screen across rather than leaving the flower in a huge empty disc.
inline constexpr double kTrialMinArenaRadius = 1000.0;
inline constexpr const char* kTrialsSpawnChoice = "trials";

enum class TrialPhase : std::uint8_t { Idle = 0, Active, Intermission, Preparing, Complete, Failed };
enum class TrialChallenge : std::uint8_t { Defeat = 0, Timed };
enum class TrialBuffKind : std::uint8_t {
    ProjectileDamage = 0,
    LightningDamage,
    ProjectileCritical,
    AllDamage,
    Count,
};
inline constexpr TrialBuffKind kTrialActiveBuff = TrialBuffKind::AllDamage;
inline constexpr double kTrialAllDamageMultiplier = 1.10;

/// A trial's Apex keeps the health scale apexes had before the Nov 23 and
/// Nov 24 balance updates doubled it twice (2e8 -> 4e8 -> 8e8): the wild
/// apex was buffed as a raid's fight, and a trial is one flower's. A figure
/// rather than a ratio so a later change to the wild apex does not drag the
/// trial's along, and never more than the wild one.
inline constexpr double kTrialApexHealthScale = 2e8;
// Get the trial mob health scale.
// Time O(1), space O(1).
inline double trialMobHealthScale(Rarity r) {
    if (r != Rarity::Apex) return 1.0;
    return std::min(1.0, kTrialApexHealthScale /
                             kMobHealthScale[static_cast<std::size_t>(rarityIndex(Rarity::Apex))]);
}

// Get the trial rarity index.
// Time O(1), space O(1).
inline int trialRarityIndex(int floor) {
    return std::clamp((floor - 1) / kTrialFloorsPerRarity, 0, kTrialRarityCount - 1);
}
// Get the trial rarity.
// Time O(1), space O(1).
inline Rarity trialRarity(int floor) {
    return static_cast<Rarity>(trialRarityIndex(floor));
}
/// How far from the centre a wave's mobs spawn: clear of the flower and its
/// loadout, and far enough round the ring that `count` of them do not touch.
/// Get the trial spawn radius.
/// Time O(1), space O(1).
inline double trialSpawnRadius(double mobRadius, int count) {
    const double clearance = 25.0 /* kPlayerBaseRadius */ + mobRadius + 500.0;
    constexpr double kPi = 3.14159265358979323846;
    const double spacing = count > 1 ? (mobRadius + 200.0) / std::sin(kPi / (2.0 * (count - 1))) : 0.0;
    return std::max(clearance, spacing);
}
/// The chamber's disc for a wave: sized from the mobs actually in it, so small
/// Common bodies fight in a small room and Apex bodies get room to turn. The
/// space behind the ring grows with the body (two radii) for the big ones.
/// Get the trial chamber radius.
/// Time O(1), space O(1).
inline double trialChamberRadius(double mobRadius, int count) {
    return std::max(kTrialMinArenaRadius,
                    trialSpawnRadius(mobRadius, count) + mobRadius + 500.0 + 2.0 * mobRadius);
}
// Get the trial reward power.
// Time O(items), space O(1).
inline double trialRewardPower(double base, int floor) {
    double result = 1.0;
    for (int rung = 0; rung < trialRarityIndex(floor); ++rung)
        result *= base;
    return result;
}
// Get the trial reward floor multiplier.
// Time O(1), space O(1).
inline double trialRewardFloorMultiplier(int floor) {
    return floor % 2 == 0 ? 1.25 : 1.0;
}
// Get the trial base reward stars.
// Time O(items), space O(1).
inline int trialBaseRewardStars(int floor) {
    // Star-shop prices grow by rarity too. A linear reward becomes irrelevant
    // at the top of the ladder, so each rarity triples the previous payout.
    return static_cast<int>(25.0 * trialRewardPower(3.0, floor) * trialRewardFloorMultiplier(floor));
}
// Get the trial base reward XP.
// Time O(items), space O(1).
inline double trialBaseRewardXp(int floor) {
    // XP requirements span many orders of magnitude. Four times per rarity
    // keeps Eternal and Apex trials meaningful to endgame accounts.
    return 1500.0 * trialRewardPower(4.0, floor) * trialRewardFloorMultiplier(floor);
}
// Get the trial full reward stars.
// Time O(items), space O(1).
inline int trialFullRewardStars(int floor) {
    return trialBaseRewardStars(floor) / 2;
}
// Get the trial full reward XP.
// Time O(items), space O(1).
inline double trialFullRewardXp(int floor) {
    return trialBaseRewardXp(floor) * 0.5;
}
// Get the trial reward rarity.
// Time O(1), space O(1).
inline Rarity trialRewardRarity(int floor) {
    // Apex petals are too valuable for a repeatable monthly reward. One Apex
    // petal is represented by twenty of the same Eternal petal instead.
    return trialRarity(floor) == Rarity::Apex ? Rarity::Eternal : trialRarity(floor);
}
// Get the trial reward petal multiplier.
// Time O(1), space O(1).
inline int trialRewardPetalMultiplier(int floor) {
    return trialRarity(floor) == Rarity::Apex ? 20 : 1;
}
// Get the trial base reward petals.
// Time O(1), space O(1).
inline int trialBaseRewardPetals(int floor) {
    return (1 + std::max(1, floor) / 5) * trialRewardPetalMultiplier(floor);
}
// Get the trial full reward petals.
// Time O(1), space O(1).
inline int trialFullRewardPetals(int floor) {
    return trialRewardPetalMultiplier(floor);
}
inline constexpr std::array<std::string_view, 10> kTrialRewardPetals{
    "basic", "rose", "stinger", "light", "rock", "cactus", "lightning", "missile", "jelly", "cutter",
};
// Get the trial reward petal.
// Time O(bytes), space O(bytes).
inline std::string_view trialRewardPetal(int floor) {
    if (floor >= 19) return "glitch_light";
    if (floor >= 17) return "missile";
    // An allowlist is intentional: admin, debug, bespoke-source and extreme
    // petals (including C++ and C--) can never enter Trial rewards merely by
    // being added to the general catalogue.
    const int offset = trialRarityIndex(floor) + kPermanentTrialEdition;
    return kTrialRewardPetals[static_cast<std::size_t>(offset) % kTrialRewardPetals.size()];
}
// Check the trial is wave floor.
// Time O(1), space O(1).
inline bool trialIsWaveFloor(int floor) {
    return floor % 2 == 0;
}
// Check the trial is refreshing.
// Time O(1), space O(1).
inline bool trialIsRefreshing(int floor) {
    return floor > kTrialPermanentFloorCount;
}
// Get the trial challenge.
// Time O(1), space O(1).
inline TrialChallenge trialChallenge(int floor, int chamber) {
    // Apex health makes a clock a loadout check rather than a fair challenge.
    // Its difficulty comes from survival and the deliberate multi-Apex waves.
    if (trialRarity(floor) == Rarity::Apex) return TrialChallenge::Defeat;
    return chamber == 2 ? TrialChallenge::Timed : TrialChallenge::Defeat;
}
// Get the trial mob count.
// Time O(1), space O(1).
inline int trialMobCount(int floor, int chamber) {
    static constexpr int kIntroduction[] = {1, 2, 2};
    static constexpr int kWave[] = {3, 5, 7};
    const int slot = std::clamp(chamber, 1, 3) - 1;
    if (floor == 19) {
        static constexpr int kApexIntroduction[] = {1, 2, 3};
        return kApexIntroduction[slot];
    }
    if (floor == 20) {
        // I: three singles. II: one pair. III: two pairs.
        static constexpr int kApexWave[] = {3, 2, 4};
        return kApexWave[slot];
    }
    return trialIsWaveFloor(floor) ? kWave[slot] : kIntroduction[slot];
}
// Get the trial wave count.
// Time O(1), space O(1).
inline int trialWaveCount(int floor, int chamber) {
    const int slot = std::clamp(chamber, 1, 3) - 1;
    if (floor == 19) return trialMobCount(floor, chamber); // Apexes stay one at a time.
    if (floor == 20) {
        static constexpr int kApexWaves[] = {3, 1, 2};
        return kApexWaves[slot];
    }
    static constexpr int kIntroductionWaves[] = {1, 2, 2};
    static constexpr int kWaveFloorWaves[] = {1, 2, 3};
    return trialIsWaveFloor(floor) ? kWaveFloorWaves[slot] : kIntroductionWaves[slot];
}
// Get the trial mobs in wave.
// Time O(1), space O(1).
inline int trialMobsInWave(int floor, int chamber, int wave) {
    const int waves = trialWaveCount(floor, chamber);
    if (wave < 1 || wave > waves) return 0;
    if (floor == 19 || (floor == 20 && chamber == 1)) return 1;
    if (floor == 20) return 2;
    const int total = trialMobCount(floor, chamber);
    return total / waves + (wave <= total % waves ? 1 : 0);
}
// Get the trial three star seconds.
// Time O(1), space O(1).
inline double trialThreeStarSeconds(int floor, int chamber) {
    // Harder mobs need more real combat time, but the allowance rises more
    // slowly than their raw health so higher floors remain harder to 3-star.
    static constexpr std::array<double, kTrialRarityCount> kSecondsPerMob{
        4.0, 5.0, 6.0, 8.0, 11.0, 15.0, 21.0, 30.0, 45.0, 70.0,
    };
    const int rarity = trialRarityIndex(floor);
    const int pauses = std::max(0, trialWaveCount(floor, chamber) - 1);
    return 20.0 + trialMobCount(floor, chamber) * kSecondsPerMob[rarity] + pauses * 2.5;
}
// Get the trial time grace seconds.
// Time O(1), space O(1).
inline double trialTimeGraceSeconds(int floor, int chamber) {
    return std::max(15.0, trialThreeStarSeconds(floor, chamber) * 0.20);
}
// Get the trial two star seconds.
// Time O(1), space O(1).
inline double trialTwoStarSeconds(int floor, int chamber) {
    return trialThreeStarSeconds(floor, chamber) + trialTimeGraceSeconds(floor, chamber);
}
// Get the trial one star seconds.
// Time O(1), space O(1).
inline double trialOneStarSeconds(int floor, int chamber) {
    return trialThreeStarSeconds(floor, chamber) + trialTimeGraceSeconds(floor, chamber) * 2.0;
}
// Get the trial failure seconds.
// Time O(1), space O(1).
inline double trialFailureSeconds(int floor, int chamber) {
    return trialThreeStarSeconds(floor, chamber) + trialTimeGraceSeconds(floor, chamber) * 3.0;
}
// Get the trial buff label.
// Time O(1), space O(1).
inline const char* trialBuffLabel(TrialBuffKind buff) {
    switch (buff) {
        case TrialBuffKind::ProjectileDamage:
            return "+20% projectile damage";
        case TrialBuffKind::LightningDamage:
            return "+20% lightning damage";
        case TrialBuffKind::ProjectileCritical:
            return "Projectile hits crit for 1.5x damage once every 4 seconds";
        case TrialBuffKind::AllDamage:
            return "+10% petal damage";
        case TrialBuffKind::Count:
            break;
    }
    return "No active blessing";
}
// Get the trial floor label.
// Time O(bytes), space O(bytes).
inline std::string trialFloorLabel(int floor) {
    return std::string(rarityLabel(trialRarity(floor))) + (trialIsWaveFloor(floor) ? " II" : " I");
}

} // namespace flix
