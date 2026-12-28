#pragma once
// The talent tree: what a branch is, what a tier costs, and what it multiplies.
//
// Talent points are DERIVED, never stored: a player has earned one per level
// and spent whatever their tiers cost. Keeping a balance as well is a second
// source of truth that drifts the first time a level-up and a spend race, and
// the refund rule -- "resetting hands back your level in points" -- only makes
// sense if the two were the same number all along.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "shared/game/rarity.h"

namespace flix {

enum class SkillId : std::uint8_t {
    Damage = 0,
    PetalHealth,
    PlayerHealth,
    Healing,
    Absorbing,
    Reload,
    SecondChance,
    /// Appended rather than filed beside Petal Health: the wire and the
    /// profile both carry a branch by this index, so a new branch goes on the
    /// end where it cannot renumber one an older build already knows.
    PetHealth,
    /// Two tiers under one id: Duplicator, then Triplicator. One branch rather
    /// than two because the second REPLACES the first -- a tier that is bought
    /// in order and supersedes the one below is exactly what a tier already is,
    /// and the refund, the wire and the "bought in order" rule come with it.
    Duplicator,
    /// Widens the pickup reach, the way a magnet petal does.
    Magnetism,
    /// One node at the root: unlocks the prestige biomes (shared/game/
    /// prestige.h). Owned or not; it multiplies nothing.
    Prestige,
    /// Luck points for the Dice petal's roll, and for nothing else: spawns,
    /// drops and every other luck reader still see the flower's own luck.
    Luck,
    /// The rate of the poison the flower's petals leave -- ring contact and
    /// shots alike -- and nothing else: their direct damage stays the Damage
    /// branch's.
    Poison,
    /// Speeds up the flower's petal ring at its chosen rotation setting.
    PetalRotation,
    Count,
};

inline constexpr int kSkillCount = static_cast<int>(SkillId::Count);

/// The keys the database stores: the TypeScript build's names, kept so the
/// trees it saved still load. Stored rather than derived from the enum so a
/// reordering here cannot silently rename a saved branch out from under an
/// account.
inline constexpr std::array<const char*, kSkillCount> kSkillKeys = {
    "damage",   "petalHealth",  "playerHealth", "healingMultiplier", "absorbing",
    "reload",   "secondChance", "petHealth",    "duplicator",        "magnetism",
    "prestige", "luck",         "poison",       "petalRotation",
};

inline constexpr std::array<const char*, kSkillCount> kSkillLabels = {
    "Damage",     "Petal Health", "Flower Health", "Healing",  "Absorption", "Reload", "Second Chance",
    "Pet Health", "Duplicator",   "Magnetism",     "Prestige", "Luck",       "Poison", "Petal Rotation",
};

/// Speed relative to the equipped ring, from Common through Mythic.
inline constexpr std::array<double, rarityIndex(Rarity::Mythic) + 1> kPetalRotationSkillScale = {
    1.10, 1.25, 1.50, 2.0, 2.5, 3.0,
};

/// Healing ends at Epic, Petal Rotation at Mythic and Reload at Eternal.
/// The three forks have two or three tiers each and Prestige is a single node.
/// No branch goes beyond Apex.
inline constexpr std::array<int, kSkillCount> kSkillTiers = {
    kLadderRarityCount,
    kLadderRarityCount,
    kLadderRarityCount,
    4,
    kLadderRarityCount,
    rarityIndex(Rarity::Eternal) + 1,
    2,
    kLadderRarityCount,
    2,
    3,
    1,
    kLadderRarityCount,
    kLadderRarityCount,
    static_cast<int>(kPetalRotationSkillScale.size()),
};

/// What one tier costs in talent points. Steep at the top, so the last tiers
/// are a long-term goal rather than an afternoon's levelling.
inline constexpr std::array<int, kLadderRarityCount> kTierCost = {
    1, 2, 3, 5, 8, 12, 18, 25, 26, 30,
};

/// The utility branches -- Petal Health, Flower Health, Pet Health, Healing,
/// Absorption, Luck and Petal Rotation -- on a cheaper ladder.
/// Full Damage and full Reload took every point most players had, and nothing
/// else on the tree was worth what it cost next to them. Every entry is at or
/// under the ladder's, so no tree already bought ever costs MORE than it did:
/// points are derived from level, and a price raised would take them back.
inline constexpr std::array<int, kLadderRarityCount> kUtilityTierCost = {
    1, 1, 2, 3, 5, 7, 10, 14, 16, 18,
};

inline constexpr bool isUtilityBranch(SkillId id) {
    return id == SkillId::PetalHealth || id == SkillId::PlayerHealth ||
           id == SkillId::PetHealth || id == SkillId::Healing || id == SkillId::Absorbing ||
           id == SkillId::Luck || id == SkillId::PetalRotation;
}

/// The Duplicator branch is priced on its own: Duplicator 15, Triplicator 20.
/// It sits past a mythic tier, so the ladder's own 1 and 2 would make the
/// strongest node on the tree the cheapest one.
inline constexpr std::array<int, 2> kDuplicatorTierCost = {15, 20};

/// Magnetism is priced on from where it forks: legendary Absorption's own
/// price and the two ladder steps after it, not the ladder's opening 1-2-3.
/// Cut from 5-8-12 (2026-12-15): it cost a legendary's price for a reach
/// nobody could see.
inline constexpr std::array<int, 3> kMagnetismTierCost = {2, 4, 6};

/// Prestige's one node. Priced as an endgame goal on its own rather than off
/// the ladder: it opens a whole second world.
inline constexpr int kPrestigeCost = 195;

/// What a tier costs, on the branch it belongs to. Every caller that prices a
/// tier -- the purchase, the refund total, the panel -- asks this rather than
/// indexing kTierCost, so a branch with its own prices cannot be charged at
/// one rate and refunded at another.
/// Get the skill tier cost.
/// Time O(1), space O(1).
inline int skillTierCost(SkillId id, int tier) {
    if (tier < 0) return 0;
    const std::size_t t = static_cast<std::size_t>(tier);
    if (id == SkillId::Duplicator) return t < kDuplicatorTierCost.size() ? kDuplicatorTierCost[t] : 0;
    if (id == SkillId::Magnetism) return t < kMagnetismTierCost.size() ? kMagnetismTierCost[t] : 0;
    if (id == SkillId::Prestige) return t == 0 ? kPrestigeCost : 0;
    if (isUtilityBranch(id)) return t < kUtilityTierCost.size() ? kUtilityTierCost[t] : 0;
    return t < kTierCost.size() ? kTierCost[t] : 0;
}

/// Second Chance forks off Flower Health and stays locked until that branch
/// reaches rare.
inline constexpr SkillId kSecondChanceParent = SkillId::PlayerHealth;
inline constexpr Rarity kSecondChanceRequirement = Rarity::Rare;

/// Duplicator forks off Absorption at mythic.
inline constexpr SkillId kDuplicatorParent = SkillId::Absorbing;
inline constexpr Rarity kDuplicatorRequirement = Rarity::Mythic;

/// Magnetism forks off Absorption one tier earlier, at legendary.
inline constexpr SkillId kMagnetismParent = SkillId::Absorbing;
inline constexpr Rarity kMagnetismRequirement = Rarity::Legendary;

/// A branch that grows out of another branch's node rather than out of the
/// flower, and stays locked until that parent reaches `requirement`.
struct SkillFork {
    SkillId child;
    SkillId parent;
    Rarity requirement;
};

inline constexpr std::array<SkillFork, 3> kSkillForks = {{
    {SkillId::SecondChance, kSecondChanceParent, kSecondChanceRequirement},
    {SkillId::Duplicator, kDuplicatorParent, kDuplicatorRequirement},
    {SkillId::Magnetism, kMagnetismParent, kMagnetismRequirement},
}};

/// The fork `id` hangs off, or nullptr for a branch that grows from the flower.
/// Get the skill fork.
/// Time O(1), space O(1).
inline const SkillFork* skillFork(SkillId id) {
    for (const SkillFork& fork : kSkillForks) {
        if (fork.child == id) return &fork;
    }
    return nullptr;
}

/// What a node is called. Duplicator's second tier has a name of its own; every
/// other tier is its branch's label.
/// Get the skill tier label.
/// Time O(1), space O(1).
inline const char* skillTierLabel(SkillId id, int tier) {
    if (id == SkillId::Duplicator && tier == 1) return "Triplicator";
    const std::size_t i = static_cast<std::size_t>(id);
    return i < kSkillLabels.size() ? kSkillLabels[i] : "";
}

/// Copies Duplicator (+1) and Triplicator (+2) add to a petal. The second tier
/// replaces the first rather than stacking on it.
inline constexpr std::array<int, 2> kDuplicatorExtraCopies = {1, 2};
/// The fewest copies a petal must already field to be duplicated. A single
/// petal is left alone: the talent multiplies clumps, it does not turn a rose
/// into two roses.
inline constexpr int kDuplicatorMinCopies = 2;
/// The most petals one slot may field: the config loader's cap on `count`,
/// which the petal system's per-slot bitmask is sized to.
inline constexpr int kMaxPetalCopies = 64;

/// Pickup reach each Magnetism tier adds, in world units; each tier replaces
/// the one below. Tripled on 2026-12-15 (was 50/100/150, a reach nobody could
/// see): the top tier is still under a common magnet's 500, so the petal --
/// which climbs with its rarity -- keeps its place.
inline constexpr std::array<double, 3> kMagnetismBonus = {500.0, 775.0, 1500.0};

/// What a Second Chance tier buys: the killing blow leaves the flower at 1 HP
/// with this much invulnerability, then locks the talent out for the cooldown.
///
/// Only two tiers, matching kSkillTiers. The reference's tables define common
/// and uncommon and nothing else, and its `if (!duration) return false` makes
/// every higher tier a no-op rather than an extrapolation -- so a tier outside
/// this range must not revive at all.
inline constexpr std::array<double, 2> kSecondChanceDurationMillis = {300.0, 1500.0};
inline constexpr std::array<double, 2> kSecondChanceCooldownMillis = {60000.0, 30000.0};

/// The window and lockout for a tier, or {0, 0} when that tier does nothing.
/// Get the second chance effect.
/// Time O(1), space O(1).
inline std::array<double, 2> secondChanceEffect(int tier) {
    if (tier < 0 || tier >= static_cast<int>(kSecondChanceDurationMillis.size())) return {0.0, 0.0};
    const std::size_t t = static_cast<std::size_t>(tier);
    return {kSecondChanceDurationMillis[t], kSecondChanceCooldownMillis[t]};
}

// Index 0 of every table below is the COMMON tier -- the first one bought, not
// "no talent" (an untouched branch is -1, which scaleAt reads as 1.0). Common
// is half of the step to uncommon: at 1.0 it cost points and did nothing.

/// Applied to the player's own numbers: max health and body damage.
/// A gentle curve -- these compound with level and with petal modifiers.
inline constexpr std::array<double, kLadderRarityCount> kStatSkillScale = {
    1.05, 1.1, 1.2, 1.3, 1.4, 1.5, 1.6, 1.7, 1.8, 1.9,
};

/// Flower Health's own curve (2026-12-15): it used to share the stat curve
/// above and topped out at 1.9x for a full branch, which bought less than a
/// couple of cactus petals. Body damage keeps the stat curve.
inline constexpr std::array<double, kLadderRarityCount> kFlowerHealthSkillScale = {
    1.1, 1.2, 1.35, 1.55, 1.8, 2.1, 2.45, 2.85, 3.3, 3.8,
};

/// Healing's own curve: the branch has four tiers, and on the effect curve
/// those came to +35% at most. Past the fourth the entries only fill the
/// ladder; no tree reaches them.
inline constexpr std::array<double, kLadderRarityCount> kHealingSkillScale = {
    1.15, 1.35, 1.65, 2.0, 2.0, 2.0, 2.0, 2.0, 2.0, 2.0,
};

/// Applied to petal EFFECTS: healing output. Steeper than the stat curve.
inline constexpr std::array<double, kLadderRarityCount> kEffectSkillScale = {
    1.05, 1.1, 1.2, 1.35, 1.6, 2.0, 2.6, 3.3, 4.0, 4.8,
};

/// Applied to the health of what the flower fields: its petals (Petal Health)
/// and its summons (Pet Health). One table for the tooltip and the server, so
/// the percentage a tier advertises is the percentage it grants. The effect
/// curve's shape through eternal, and 4.5x at apex.
inline constexpr std::array<double, kLadderRarityCount> kHealthSkillScale = {
    1.05, 1.1, 1.2, 1.35, 1.6, 2.0, 2.6, 3.3, 4.0, 4.5,
};

/// Applied to absorbed-petal XP. Geometric, so apex lands on exactly 8x.
inline constexpr std::array<double, kLadderRarityCount> kAbsorbSkillScale = {
    1.12, 1.26, 1.59, 2.0, 2.52, 3.17, 4.0, 5.04, 6.35, 8.0,
};

/// Applied to petal COOLDOWNS, and the only table that shrinks its input: a
/// reload is a wait, so the branch is worth having when the number goes DOWN.
/// Geometric like the absorb curve, so every step is worth the same proportion
/// of the last. The branch stops at eternal (0.292), so no tree can reach
/// the apex entry.
inline constexpr std::array<double, kLadderRarityCount> kReloadSkillScale = {
    0.93, 0.857, 0.735, 0.630, 0.540, 0.463, 0.397, 0.340, 0.292, 0.25,
};

/// Luck points the Luck branch adds to a Dice petal's roll, each tier
/// replacing the one below. A point adds the configured critChancePerLuck on top
/// of the dice's own 5%, so apex rolls the 35x one swing in five.
inline constexpr std::array<double, kLadderRarityCount> kLuckSkillBonus = {
    0.25, 0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 2.5, 3.0, 4.0,
};

/// Applied to the poison a flower's petals leave, per second. The effect
/// curve, the one petal damage takes from the Damage branch: poison never
/// carries that branch, so a poison build climbing this one keeps pace with a
/// damage build climbing Damage, tier for tier.
inline constexpr const std::array<double, kLadderRarityCount>& kPoisonSkillScale = kEffectSkillScale;

/// `tier` is a rarity index, or -1 for a branch never touched. Out-of-range
/// tiers read as neutral rather than clamping, because the only way to get one
/// is a corrupt record, and a corrupt record must not grant a bonus.
/// Look up the scale at the given position.
/// Time O(1), space O(1).
template <std::size_t N>
inline double scaleAt(const std::array<double, N>& table, int tier) {
    const auto index = static_cast<std::size_t>(tier);
    return index < N ? table[index] : 1.0;
}

/// One account's tree.
struct SkillSet {
    std::array<std::int8_t, kSkillCount> tier{};

    // Initialize the skill set.
    // Time O(1), space O(1).
    SkillSet() { clear(); }

    // Clear the skill set.
    // Time O(1), space O(1).
    void clear() { tier.fill(-1); }

    // Get the level.
    // Time O(1), space O(1).
    int level(SkillId id) const { return tier[static_cast<std::size_t>(id)]; }
    // Set the skill set value.
    // Time O(1), space O(1).
    void set(SkillId id, int t) { tier[static_cast<std::size_t>(id)] = static_cast<std::int8_t>(t); }

    /// Points already committed to the tree: every tier up to and including
    /// the one bought, on every branch.
    /// Get the spent.
    /// Time O(tiers), space O(1).
    int spent() const {
        int total = 0;
        for (int s = 0; s < kSkillCount; ++s) {
            for (int t = 0; t <= tier[static_cast<std::size_t>(s)] && t < kLadderRarityCount; ++t) {
                total += skillTierCost(static_cast<SkillId>(s), t);
            }
        }
        return total;
    }

    // Calculate the stat scale.
    // Time O(1), space O(1).
    double statScale(SkillId id) const {
        return scaleAt(id == SkillId::PlayerHealth ? kFlowerHealthSkillScale : kStatSkillScale,
                       level(id));
    }
    // Get the effect scale.
    // Time O(1), space O(1).
    double effectScale(SkillId id) const {
        return scaleAt(id == SkillId::Healing ? kHealingSkillScale : kEffectSkillScale, level(id));
    }
    /// Petal Health's or Pet Health's multiplier. See kHealthSkillScale.
    /// Calculate the health scale.
    /// Time O(1), space O(1).
    double healthScale(SkillId id) const { return scaleAt(kHealthSkillScale, level(id)); }

    /// What every petal cooldown is multiplied by. A factor below one, so it
    /// is the one scale a caller must not clamp UP to 1.0 on a missing tree.
    /// Reload the scale.
    /// Time O(1), space O(1).
    double reloadScale() const { return scaleAt(kReloadSkillScale, level(SkillId::Reload)); }

    /// What the poison a flower's petals leave is multiplied by, per second.
    /// Calculate the poison scale.
    /// Time O(1), space O(1).
    double poisonScale() const { return scaleAt(kPoisonSkillScale, level(SkillId::Poison)); }

    double petalRotationScale() const {
        return scaleAt(kPetalRotationSkillScale, level(SkillId::PetalRotation));
    }

    /// True when `id` may be bought: always for a branch off the flower, and
    /// for a fork once its parent has reached the tier it hangs off.
    /// Check the prerequisite met.
    /// Time O(1), space O(1).
    bool prerequisiteMet(SkillId id) const {
        const SkillFork* fork = skillFork(id);
        return fork == nullptr || level(fork->parent) >= rarityIndex(fork->requirement);
    }

    /// True when Second Chance's prerequisite is satisfied.
    /// Check whether the second chance is unlocked.
    /// Time O(1), space O(1).
    bool secondChanceUnlocked() const { return prerequisiteMet(SkillId::SecondChance); }

    /// How many petals a slot fields once Duplicator has had its say, given
    /// the `copies` its petal and tier field on their own. Gated on the fork's
    /// prerequisite as well as the tier, so a record that holds the branch
    /// without the mythic Absorption under it grants nothing.
    /// Get the petal copies.
    /// Time O(1), space O(1).
    int petalCopies(int copies) const {
        const int t = level(SkillId::Duplicator);
        if (copies < kDuplicatorMinCopies || t < 0 ||
            t >= static_cast<int>(kDuplicatorExtraCopies.size()) ||
            !prerequisiteMet(SkillId::Duplicator)) {
            return copies;
        }
        const int boosted = copies + kDuplicatorExtraCopies[static_cast<std::size_t>(t)];
        return boosted < kMaxPetalCopies ? boosted : kMaxPetalCopies;
    }

    /// Pickup reach the Magnetism branch adds. Gated on legendary Absorption
    /// the same way petalCopies is gated on mythic.
    /// Get the magnetism bonus.
    /// Time O(1), space O(1).
    double magnetismBonus() const {
        const int t = level(SkillId::Magnetism);
        if (t < 0 || t >= static_cast<int>(kMagnetismBonus.size()) ||
            !prerequisiteMet(SkillId::Magnetism)) {
            return 0.0;
        }
        return kMagnetismBonus[static_cast<std::size_t>(t)];
    }

    /// Luck points the Luck branch adds to a Dice petal's roll -- and only
    /// to that roll. Zero on an untouched branch or a corrupt tier.
    /// Get the dice luck bonus.
    /// Time O(1), space O(1).
    double diceLuckBonus() const {
        const int t = level(SkillId::Luck);
        return (t >= 0 && t < kLadderRarityCount) ? kLuckSkillBonus[static_cast<std::size_t>(t)] : 0.0;
    }

    /// Whether this tree may join the prestige biomes.
    /// Check whether the prestige is unlocked.
    /// Time O(1), space O(1).
    bool prestigeUnlocked() const { return level(SkillId::Prestige) >= 0; }
};

/// A slot's copy count for a flower that may or may not carry a tree. Bots and
/// test rigs without one field the petal's own count.
/// Get the petal copies.
/// Time O(1), space O(1).
inline int petalCopies(int copies, const SkillSet* skills) {
    return skills != nullptr ? skills->petalCopies(copies) : copies;
}

/// Points available: one per level, less what the tree already holds. Clamped
/// at zero so a rebalance that raises a tier cost can never mint negative TP.
/// Get the available talent points.
/// Time O(tiers), space O(1).
inline int availableTalentPoints(int level, const SkillSet& skills) {
    const int free = level - skills.spent();
    return free > 0 ? free : 0;
}

/// Resolves a database key. Returns SkillId::Count for anything unknown, which
/// is how an older record's retired branch is ignored rather than misapplied.
/// Derive the skill from the key.
/// Time O(bytes), space O(1).
inline SkillId skillFromKey(const std::string& key) {
    for (int i = 0; i < kSkillCount; ++i) {
        if (key == kSkillKeys[static_cast<std::size_t>(i)]) return static_cast<SkillId>(i);
    }
    return SkillId::Count;
}

// Get the skill tier count.
// Time O(1), space O(1).
inline int skillTierCount(SkillId id) {
    const std::size_t i = static_cast<std::size_t>(id);
    return i < kSkillTiers.size() ? kSkillTiers[i] : kLadderRarityCount;
}

/// One node in the tree: a branch and the tier on it.
struct SkillStep {
    SkillId id = SkillId::Damage;
    int tier = 0;
};

/// Remove this tier and everything that depends on it. Each branch stores
/// only its highest tier, so the next lower tier keeps all earlier purchases.
/// The panel previews this on a copy of the same tree the server edits.
inline bool refundSkill(SkillSet& skills, SkillId id, int tier) {
    if (id >= SkillId::Count || tier < 0 || tier >= skillTierCount(id) || tier > skills.level(id))
        return false;
    skills.set(id, tier - 1);
    for (const SkillFork& fork : kSkillForks) {
        if (fork.parent == id && !skills.prerequisiteMet(fork.child))
            refundSkill(skills, fork.child, 0);
    }
    return true;
}

/// Every tier still missing on the way to `tier` of `id`, in the order the
/// server accepts them: a fork's parent up to the tier the fork hangs off
/// first, then the branch itself from its next tier. Empty when `tier` is
/// already owned or is not a tier of the branch. The talent tree buys a node
/// and everything under it in one go, the way florr's does, by sending these
/// one at a time -- each is a request the server checks on its own.
/// Get the skill purchase path.
/// Time O(items + tiers), space O(items + tiers) (amortized).
inline std::vector<SkillStep> skillPurchasePath(const SkillSet& skills, SkillId id, int tier) {
    std::vector<SkillStep> path;
    if (tier < 0 || tier >= skillTierCount(id) || tier <= skills.level(id)) return path;
    if (const SkillFork* fork = skillFork(id); fork != nullptr && !skills.prerequisiteMet(id)) {
        for (int t = skills.level(fork->parent) + 1; t <= rarityIndex(fork->requirement); ++t) {
            path.push_back({fork->parent, t});
        }
    }
    for (int t = skills.level(id) + 1; t <= tier; ++t)
        path.push_back({id, t});
    return path;
}

/// What skillPurchasePath costs in talent points.
/// Get the skill purchase cost.
/// Time O(tiers + items), space O(items + tiers).
inline int skillPurchaseCost(const SkillSet& skills, SkillId id, int tier) {
    int total = 0;
    for (const SkillStep& step : skillPurchasePath(skills, id, tier)) {
        total += skillTierCost(step.id, step.tier);
    }
    return total;
}

} // namespace flix
