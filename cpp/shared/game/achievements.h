#pragma once
// Achievements: tasks a player completes once, for good, and claims from the
// Achievements panel. A claim pays a name style (shared/game/name_styles.h),
// one per achievement, which the player can then wear on their nameplate.
//
// The table is CODE on both sides rather than data shipped over the wire: the
// client draws every name, description, rarity and difficulty from this same
// list, so the server only has to say how far along each one is and whether it
// was already claimed (net::ServerMessage::Achievements). That makes the
// table's ORDER part of the protocol -- the message is one entry per row, in
// this order -- so a row added, removed or moved is a kProtocolVersion bump.
// The `id` is what an account's record keeps (`achievements` in the player
// row's extra keys, id -> claim time), so an id is never reused or renamed:
// a renamed row would read as unclaimed and be paid a second time.
//
// Two separate axes:
//   - RARITY is how prestigious the achievement is, Common through Apex, drawn
//     in the same tier colours as petals and mobs so a player reads it the
//     same way.
//   - DIFFICULTY is how much effort it takes, and is what sets how showy the
//     name style it pays is.
// They usually move together, but not always: a lucky early drop can make a
// rare achievement an easy one.
//
// Every goal is read from what the account's record already keeps (its XP,
// kill counts, bag, streak, talents...), so progress is never a second ledger
// that could drift from the first, and an account that did the work before
// this panel existed can claim it straight away.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "shared/game/rarity.h"

namespace flix {

enum class AchievementDifficulty : std::uint8_t { Easy = 0, Normal, Hard, Expert, Insane, Count };

inline constexpr int kAchievementDifficultyCount = static_cast<int>(AchievementDifficulty::Count);

inline constexpr std::array<const char*, kAchievementDifficultyCount> kAchievementDifficultyLabels = {
    "Easy", "Normal", "Hard", "Expert", "Insane",
};

/// A traffic-light ramp, green to red, then the apex magenta for Insane.
inline constexpr std::array<std::uint32_t, kAchievementDifficultyCount> kAchievementDifficultyColors = {
    0x5FD35Fu, // easy    green
    0x4FA8F0u, // normal  blue
    0xF0B43Cu, // hard    amber
    0xF0643Cu, // expert  red-orange
    0xD03CF0u, // insane  magenta
};

// Format the achievement difficulty label.
// Time O(1), space O(1).
inline constexpr const char* achievementDifficultyLabel(AchievementDifficulty d) {
    const int i = static_cast<int>(d);
    return i >= 0 && i < kAchievementDifficultyCount ? kAchievementDifficultyLabels[i] : "Easy";
}
// Get the achievement difficulty color.
// Time O(1), space O(1).
inline constexpr std::uint32_t achievementDifficultyColor(AchievementDifficulty d) {
    const int i = static_cast<int>(d);
    return i >= 0 && i < kAchievementDifficultyCount ? kAchievementDifficultyColors[i] : 0xFFFFFFu;
}

/// What an achievement counts. Each reads one figure off the account (see
/// AchievementStats in server/achievements.h).
enum class AchievementGoal : std::uint8_t {
    Level,               ///< the outside level
    TotalKills,          ///< every mob killed, any kind, any tier
    KillsAtRarity,       ///< mobs killed at `rarity` or above
    MobKills,            ///< `mob` killed, any tier
    SpeciesKilled,       ///< distinct kinds of mob killed
    PetalAtRarity,       ///< petals held (bag + loadout) at `rarity` or above
    PetalSpecies,        ///< distinct kinds of petal held
    StarsHeld,           ///< stars in hand right now
    DailyStreak,         ///< the daily login streak
    TalentPoints,        ///< talent points spent on the outside tree
    TrialFloors,         ///< Trial Grounds floors cleared
    MazeLevel,           ///< the maze track's level
    SkinEquipped,        ///< 1 once a skin is worn
    AchievementsClaimed, ///< other achievements already claimed
    /// 1 once a petal of `rarity` or above has been crafted (the craft table
    /// or an oracle). Kept on the record from the first craft after this
    /// goal existed (kBestCraftKey in server/achievements.h).
    CraftedAtRarity,
    InfiniteZones,       ///< new zones explored in Infinite
    AfkDespawns,         ///< times sent to the title screen by a failed AFK check
    /// 1 once an AFK check has been passed in its last two seconds.
    AfkCloseCall,
    /// 1 for an account with no join date (made before the rework), from
    /// Jan 1 of `year` + 1 on.
    NoJoinDate,
    /// 1 for an account that joined in `year` or before, or has no join date,
    /// from Jan 1 of `year` + 1 on.
    JoinedByYear,
    /// 1 while holding a petal no game mob names as a drop
    /// (DropTables::namedDrop). The starter Basic and admin petals never count.
    UnlistedPetal,
    /// 1 while holding a petal nothing drops at all (DropTables::dropsAnywhere),
    /// or an NPC's egg however it came.
    UndroppedPetal,
};

struct AchievementDef {
    const char* id;
    const char* name;
    const char* description;
    Rarity rarity;
    AchievementDifficulty difficulty;
    AchievementGoal goal;
    double target;
    /// KillsAtRarity / PetalAtRarity: the lowest tier that counts.
    Rarity param = Rarity::Common;
    /// MobKills: the mob's id in mobs.json.
    const char* mob = "";
    /// Kept out of the panel until it is complete: no name, no goal, no
    /// heading. Not counted by AchievementsClaimed either, so the
    /// completionist never needs it and can never be reached through it.
    bool secret = false;
    /// NoJoinDate / JoinedByYear: the year the goal is about. The row opens on
    /// Jan 1 of the year after.
    int year = 0;
    /// The achievement-only Impossible tier, above Universal: drawn under its
    /// own heading and colour (achievementTierLabel / achievementTierColor).
    /// Always secret, and nothing to work towards -- you have it or you don't.
    bool impossible = false;
};

/// Every achievement, in the order the wire carries them (the panel sorts its
/// own: achievementDisplayOrder). APPEND ONLY between releases, and see the
/// header on ids.
inline constexpr AchievementDef kAchievements[] = {
    // --- Easy --------------------------------------------------------
    {"first_blood", "Need to Start Somewhere", "Kill your first mob.", Rarity::Common,
     AchievementDifficulty::Easy, AchievementGoal::TotalKills, 1},
    {"level_10", "Sprouting", "Reach level 10.", Rarity::Common, AchievementDifficulty::Easy,
     AchievementGoal::Level, 10},
    {"ladybug_100", "Ladybug Squisher", "Kill 100 Ladybugs.", Rarity::Common,
     AchievementDifficulty::Easy, AchievementGoal::MobKills, 100, Rarity::Common, "ladybug"},
    {"bee_100", "Beekeeper", "Kill 100 Bees.", Rarity::Common, AchievementDifficulty::Easy,
     AchievementGoal::MobKills, 100, Rarity::Common, "bee"},
    {"petal_rare", "Rare Find", "Hold a Rare petal or better.", Rarity::Uncommon,
     AchievementDifficulty::Easy, AchievementGoal::PetalAtRarity, 1, Rarity::Rare},
    {"streak_3", "Regular", "Reach a 3 day login streak.", Rarity::Common, AchievementDifficulty::Easy,
     AchievementGoal::DailyStreak, 3},
    {"dress_up", "Dress Up", "Equip a skin.", Rarity::Common, AchievementDifficulty::Easy,
     AchievementGoal::SkinEquipped, 1},

    // --- Medium ---------------------------------------------------
    {"level_30", "Getting There", "Reach level 30.", Rarity::Uncommon, AchievementDifficulty::Normal,
     AchievementGoal::Level, 30},
    {"kills_1000", "Bug Squisher", "Kill 1,000 mobs.", Rarity::Uncommon, AchievementDifficulty::Normal,
     AchievementGoal::TotalKills, 1000},
    {"kill_legendary", "Giant Slayer", "Kill a Legendary mob or better.", Rarity::Rare,
     AchievementDifficulty::Normal, AchievementGoal::KillsAtRarity, 1, Rarity::Legendary},
    {"petal_epic", "Epic Loot", "Hold an Epic petal or better.", Rarity::Rare,
     AchievementDifficulty::Normal, AchievementGoal::PetalAtRarity, 1, Rarity::Epic},
    {"species_15", "Biodiversity", "Kill 15 different kinds of mob.", Rarity::Uncommon,
     AchievementDifficulty::Normal, AchievementGoal::SpeciesKilled, 15},
    {"petals_10", "Petal Collector", "Hold 10 different kinds of petal.", Rarity::Uncommon,
     AchievementDifficulty::Normal, AchievementGoal::PetalSpecies, 10},
    {"talents_10", "Talented", "Spend 10 talent points.", Rarity::Uncommon,
     AchievementDifficulty::Normal, AchievementGoal::TalentPoints, 10},
    {"streak_7", "Weekly Ritual", "Reach a 7 day login streak.", Rarity::Rare,
     AchievementDifficulty::Normal, AchievementGoal::DailyStreak, 7},
    {"trial_1", "Trial Run", "Clear a Trial Grounds floor.", Rarity::Rare,
     AchievementDifficulty::Normal, AchievementGoal::TrialFloors, 1},
    {"hornet_250", "Hornet Warrior", "Kill 250 Hornets.", Rarity::Uncommon,
     AchievementDifficulty::Normal, AchievementGoal::MobKills, 250, Rarity::Common, "hornet"},

    // --- Hard -----------------------------------------------------------
    {"level_60", "Old Growth", "Reach level 60.", Rarity::Epic, AchievementDifficulty::Hard,
     AchievementGoal::Level, 60},
    {"kills_10000", "Bug Destroyer", "Kill 10,000 mobs.", Rarity::Epic, AchievementDifficulty::Hard,
     AchievementGoal::TotalKills, 10000},
    {"kill_mythic", "Myth Buster", "Kill a Mythic mob or better.", Rarity::Epic,
     AchievementDifficulty::Hard, AchievementGoal::KillsAtRarity, 1, Rarity::Mythic},
    {"petal_legendary", "Legendary Secret", "Hold a Legendary petal or better.", Rarity::Epic,
     AchievementDifficulty::Hard, AchievementGoal::PetalAtRarity, 1, Rarity::Legendary},
    {"queen_ant_50", "Regicide", "Kill 50 Queen Ants.", Rarity::Rare, AchievementDifficulty::Hard,
     AchievementGoal::MobKills, 50, Rarity::Common, "queen_ant"},
    {"species_30", "Naturalist", "Kill 30 different kinds of mob.", Rarity::Epic,
     AchievementDifficulty::Hard, AchievementGoal::SpeciesKilled, 30},
    {"petals_25", "Hoarder", "Hold 25 different kinds of petal.", Rarity::Epic,
     AchievementDifficulty::Hard, AchievementGoal::PetalSpecies, 25},
    {"stars_1000", "Middle Class", "Hold 1,000 stars at once.", Rarity::Rare,
     AchievementDifficulty::Hard, AchievementGoal::StarsHeld, 1000},
    {"streak_30", "Devoted", "Reach a 30 day login streak.", Rarity::Legendary,
     AchievementDifficulty::Hard, AchievementGoal::DailyStreak, 30},
    {"trial_6", "Trial Master", "Clear 6 Trial Grounds floors.", Rarity::Epic,
     AchievementDifficulty::Hard, AchievementGoal::TrialFloors, 6},
    {"maze_10", "Lost and Found", "Reach maze level 10.", Rarity::Rare, AchievementDifficulty::Hard,
     AchievementGoal::MazeLevel, 10},

    // --- Expert ------------------------------------------------------------
    {"level_100", "Veteran", "Reach level 100.", Rarity::Legendary, AchievementDifficulty::Expert,
     AchievementGoal::Level, 100},
    {"kills_100000", "Extinction Event", "Kill 100,000 mobs.", Rarity::Legendary,
     AchievementDifficulty::Expert, AchievementGoal::TotalKills, 100000},
    {"kill_ultra", "Ultra Conqueror", "Kill an Ultra mob or better.", Rarity::Legendary,
     AchievementDifficulty::Expert, AchievementGoal::KillsAtRarity, 1, Rarity::Ultra},
    {"petal_mythic", "Mythical", "Hold a Mythic petal or better.", Rarity::Legendary,
     AchievementDifficulty::Expert, AchievementGoal::PetalAtRarity, 1, Rarity::Mythic},
    {"overmind_25", "Fat Slayer", "Kill 25 Termite Overminds.", Rarity::Legendary,
     AchievementDifficulty::Expert, AchievementGoal::MobKills, 25, Rarity::Common, "termite_overmind"},
    {"stars_25000", "A Bit Rich", "Hold 25,000 stars at once.", Rarity::Legendary,
     AchievementDifficulty::Expert, AchievementGoal::StarsHeld, 25000},
    {"trial_12", "Trial Master", "Clear 12 Trial Grounds floors.", Rarity::Mythic,
     AchievementDifficulty::Expert, AchievementGoal::TrialFloors, 12},
    {"half_done", "Halfway There", "Claim 20 other achievements.", Rarity::Mythic,
     AchievementDifficulty::Expert, AchievementGoal::AchievementsClaimed, 20},

    // --- Insane -------------------------------------------------------------
    {"kill_super", "Super Nova", "Kill a Super mob or better.", Rarity::Ultra,
     AchievementDifficulty::Insane, AchievementGoal::KillsAtRarity, 1, Rarity::Super},
    {"petal_super", "A Super Achievement", "Hold a Super petal or better.", Rarity::Super,
     AchievementDifficulty::Insane, AchievementGoal::PetalAtRarity, 1, Rarity::Super},
    {"kills_1000000", "Mob Exterminator", "Kill 1,000,000 mobs.", Rarity::Super,
     AchievementDifficulty::Insane, AchievementGoal::TotalKills, 1000000},
    {"kill_eternal", "Forever Fallen", "Kill an Eternal mob or better.", Rarity::Eternal,
     AchievementDifficulty::Insane, AchievementGoal::KillsAtRarity, 1, Rarity::Eternal},
    {"petal_eternal", "Eternal Secret", "Hold an Eternal petal or better.", Rarity::Eternal,
     AchievementDifficulty::Insane, AchievementGoal::PetalAtRarity, 1, Rarity::Eternal},
    {"kill_apex", "Apex Predator", "Kill an Apex mob.", Rarity::Apex, AchievementDifficulty::Insane,
     AchievementGoal::KillsAtRarity, 1, Rarity::Apex},
    {"completionist", "Completionist", "Claim every other achievement.", Rarity::Apex,
     AchievementDifficulty::Insane, AchievementGoal::AchievementsClaimed, 51},

    // --- Secret (Universal) ---------------------------------------------------
    {"apex_500", "Beyond the Apex", "Kill 500 Apex mobs.", Rarity::Universal,
     AchievementDifficulty::Insane, AchievementGoal::KillsAtRarity, 500, Rarity::Apex, "", true},

    // --- Appended (the wire order is append-only; the panel sorts them) ------
    {"species_50", "Field Guide", "Kill 50 different kinds of mob.", Rarity::Mythic,
     AchievementDifficulty::Expert, AchievementGoal::SpeciesKilled, 50},
    {"level_150", "Ancient Tree", "Reach level 150.", Rarity::Ultra, AchievementDifficulty::Insane,
     AchievementGoal::Level, 150},
    {"craft_ultra", "Master Crafter", "Craft an Ultra petal or better.", Rarity::Ultra,
     AchievementDifficulty::Insane, AchievementGoal::CraftedAtRarity, 1, Rarity::Ultra},
    {"petal_universal", "Hold the Universe", "Hold a Universal petal.", Rarity::Universal,
     AchievementDifficulty::Insane, AchievementGoal::PetalAtRarity, 1, Rarity::Universal, "", true},
    {"apex_hoard", "Apex Hoarder", "Hold 5 Apex petals or better, of any kind.", Rarity::Universal,
     AchievementDifficulty::Insane, AchievementGoal::PetalAtRarity, 5, Rarity::Apex, "", true},
    {"infinite_10", "First Footprints", "Be first to discover 10 zones in Infinite with Exploring on.",
     Rarity::Legendary, AchievementDifficulty::Easy, AchievementGoal::InfiniteZones, 10},
    {"infinite_100", "Pathfinder", "Be first to discover 100 zones in Infinite with Exploring on.",
     Rarity::Mythic, AchievementDifficulty::Normal, AchievementGoal::InfiniteZones, 100},
    {"infinite_500", "Cartographer", "Be first to discover 500 zones in Infinite with Exploring on.",
     Rarity::Ultra, AchievementDifficulty::Hard, AchievementGoal::InfiniteZones, 500},
    {"infinite_1000", "Trailblazer", "Be first to discover 1,000 zones in Infinite with Exploring on.",
     Rarity::Super, AchievementDifficulty::Expert, AchievementGoal::InfiniteZones, 1000},
    {"infinite_5000", "Beyond the Horizon",
     "Be first to discover 5,000 zones in Infinite with Exploring on.", Rarity::Eternal,
     AchievementDifficulty::Insane, AchievementGoal::InfiniteZones, 5000},
    {"afk_25", "AFK", "Get sent back by the AFK check 25 times.", Rarity::Mythic,
     AchievementDifficulty::Hard, AchievementGoal::AfkDespawns, 25, Rarity::Common, "", true},
    {"afk_close_call", "Close One", "Pass an AFK check in its last two seconds.", Rarity::Ultra,
     AchievementDifficulty::Normal, AchievementGoal::AfkCloseCall, 1, Rarity::Common, "", true},
    {"afk_100", "AFK Master", "Get sent back by the AFK check 100 times.", Rarity::Super,
     AchievementDifficulty::Expert, AchievementGoal::AfkDespawns, 100, Rarity::Common, "", true},
    {"eternal_1000", "Hoarder", "Hold 1,000 Eternal petals or better.", Rarity::Apex,
     AchievementDifficulty::Insane, AchievementGoal::PetalAtRarity, 1000, Rarity::Eternal},
    {"eternal_2500", "Mega-save", "Hold 2,500 Eternal petals or better.", Rarity::Universal,
     AchievementDifficulty::Insane, AchievementGoal::PetalAtRarity, 2500, Rarity::Eternal, "", true},
    {"og", "OG", "Play the game before the rework.", Rarity::Universal,
     AchievementDifficulty::Insane, AchievementGoal::NoJoinDate, 1, Rarity::Common, "", true, 2026,
     true},
    {"joined_2026", "2026", "Play the game in 2026.", Rarity::Universal, AchievementDifficulty::Insane,
     AchievementGoal::JoinedByYear, 1, Rarity::Common, "", true, 2026, true},
    {"unlisted_petal", "What???", "Hold a petal that no mob lists as a drop.", Rarity::Universal,
     AchievementDifficulty::Insane, AchievementGoal::UnlistedPetal, 1, Rarity::Common, "", true, 0,
     true},
    {"undropped_petal", "?????", "Hold a petal that nothing drops at all.", Rarity::Universal,
     AchievementDifficulty::Insane, AchievementGoal::UndroppedPetal, 1, Rarity::Common, "", true, 0,
     true},
};

inline constexpr int kAchievementCount =
    static_cast<int>(sizeof(kAchievements) / sizeof(kAchievements[0]));

namespace achievement_detail {
// Get the number of publics.
// Time O(1), space O(1).
constexpr int publicCount() {
    int n = 0;
    for (const AchievementDef& def : kAchievements)
        n += def.secret ? 0 : 1;
    return n;
}
// Compare the IDs.
// Time O(iterations), space O(1).
constexpr bool sameId(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
// Get the completionist target.
// Time O(iterations), space O(1).
constexpr double completionistTarget() {
    for (const AchievementDef& def : kAchievements) {
        if (sameId(def.id, "completionist")) return def.target;
    }
    return -1;
}
} // namespace achievement_detail

/// The completionist's target is every OTHER row that is not secret: kept
/// honest at compile time, so a row appended without bumping it fails the
/// build rather than making the achievement impossible or free.
static_assert(achievement_detail::completionistTarget() == achievement_detail::publicCount() - 1,
              "completionist must count every other non-secret achievement");

/// The achievement-only tier above Universal (AchievementDef::impossible).
inline constexpr const char* kImpossibleLabel = "Impossible";
inline constexpr std::uint32_t kImpossibleColor = 0x161616u;

/// The heading a row is listed under: its rarity, or Impossible.
inline constexpr const char* achievementTierLabel(const AchievementDef& def) {
    return def.impossible ? kImpossibleLabel : rarityLabel(def.rarity);
}
/// The colour a row's card and heading are drawn in.
inline constexpr std::uint32_t achievementTierColor(const AchievementDef& def) {
    return def.impossible ? kImpossibleColor : rarityColor(def.rarity);
}
/// Where the row's tier sorts: Impossible after every rarity.
inline constexpr int achievementTierRank(const AchievementDef& def) {
    return def.impossible ? kRarityCount : rarityIndex(def.rarity);
}

/// Every row's index, in the order the panel lists them: by rarity, Common
/// first (Impossible last), then by difficulty, then in table order.
/// Get the achievement display order.
/// Time O(items log items), space O(items).
inline const std::vector<int>& achievementDisplayOrder() {
    // Get the order.
    // Callback time O(items log items), space O(items).
    static const std::vector<int> order = [] {
        std::vector<int> out(static_cast<std::size_t>(kAchievementCount));
        for (int i = 0; i < kAchievementCount; ++i)
            out[static_cast<std::size_t>(i)] = i;
        // Compare entries by rarity and difficulty.
        // Callback time O(1), space O(1).
        std::stable_sort(out.begin(), out.end(), [](int a, int b) {
            const AchievementDef& x = kAchievements[a];
            const AchievementDef& y = kAchievements[b];
            if (achievementTierRank(x) != achievementTierRank(y))
                return achievementTierRank(x) < achievementTierRank(y);
            return static_cast<int>(x.difficulty) < static_cast<int>(y.difficulty);
        });
        return out;
    }();
    return order;
}

/// The row of `id`, or -1.
/// Get the achievement index.
/// Time O(iterations), space O(1).
inline int achievementIndex(const char* id) {
    for (int i = 0; i < kAchievementCount; ++i) {
        const char* a = kAchievements[i].id;
        const char* b = id;
        while (*a != '\0' && *a == *b) {
            ++a;
            ++b;
        }
        if (*a == *b) return i;
    }
    return -1;
}

} // namespace flix
