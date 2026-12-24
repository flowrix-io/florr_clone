#pragma once
// Rarity: the single axis both mobs and items are graded on.
//
// Twelve tiers: the ten-rung LADDER, common through apex, then universal
// and the operator-only Admin tier above it. Rarity curves use the same ordered
// table, with no string comparisons in any hot path.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <array>
#include <cstdint>
#include <string>

#include "shared/core/types.h"

namespace flix {

enum class Rarity : std::uint8_t {
    Common = 0,
    Uncommon,
    Rare,
    Epic,
    Legendary,
    Mythic,
    Ultra,
    Super,
    Eternal,
    Apex,
    Universal,
    Admin,
    Count
};

inline constexpr int kRarityCount = static_cast<int>(Rarity::Count);

inline constexpr std::array<const char*, kRarityCount> kRarityNames = {
    "common", "uncommon", "rare",    "epic", "legendary", "mythic",
    "ultra",  "super",    "eternal", "apex", "universal", "admin",
};

/// The names the account database files items, skills and kill counts under.
/// The same as kRarityNames except one: eternal used to be called "unique",
/// and every save already holds its eternals in a "unique" bucket. Renaming
/// the bucket would mean an older server -- after a rollback -- read every
/// eternal as a common (parseRarity's fallback), so the file keeps the old
/// key. Only the database's own reads and writes use this; everything a
/// person types or sees says eternal, and tryParseRarity takes both.
inline constexpr std::array<const char*, kRarityCount> kRaritySaveKeys = {
    "common", "uncommon", "rare",   "epic", "legendary", "mythic",
    "ultra",  "super",    "unique", "apex", "universal", "admin",
};

/// Display names, used on drop labels and inventory tooltips.
inline constexpr std::array<const char*, kRarityCount> kRarityLabels = {
    "Common", "Uncommon", "Rare",    "Epic", "Legendary", "Mythic",
    "Ultra",  "Super",    "Eternal", "Apex", "Universal", "Admin",
};

/// Tier colours. These carry meaning at a glance -- a player reads rarity from
/// the border colour long before the label -- so they are shared verbatim by
/// the drop glow, the inventory border, and the mob outline.
inline constexpr std::array<std::uint32_t, kRarityCount> kRarityColors = {
    0x7EEF6Du, // common     green
    0xFFE65Du, // uncommon   yellow
    0x4D52E3u, // rare       blue
    0x861FDEu, // epic       purple
    0xDE1F1Fu, // legendary  red
    0x1FDBDEu, // mythic     cyan
    0xFF2B75u, // ultra      pink
    0x2BFFA3u, // super      mint
    0xEEEEEEu, // eternal     white
    0xFF00FFu, // apex       magenta
    0x555555u, // universal  grey
    0xFFB020u, // admin      gold
};

// Get the rarity index.
// Time O(1), space O(1).
inline constexpr int rarityIndex(Rarity r) {
    return static_cast<int>(r);
}
// Get the rarity name.
// Time O(1), space O(1).
inline constexpr const char* rarityName(Rarity r) {
    return rarityIndex(r) < kRarityCount ? kRarityNames[rarityIndex(r)] : "common";
}
/// The key the account database files `r` under (kRaritySaveKeys).
/// Get the rarity save key.
/// Time O(1), space O(1).
inline constexpr const char* raritySaveKey(Rarity r) {
    return rarityIndex(r) < kRarityCount ? kRaritySaveKeys[rarityIndex(r)] : "common";
}
// Format the rarity label.
// Time O(1), space O(1).
inline constexpr const char* rarityLabel(Rarity r) {
    return rarityIndex(r) < kRarityCount ? kRarityLabels[rarityIndex(r)] : "Common";
}
// Get the rarity color.
// Time O(1), space O(1).
inline constexpr std::uint32_t rarityColor(Rarity r) {
    return rarityIndex(r) < kRarityCount ? kRarityColors[rarityIndex(r)] : 0xFFFFFFu;
}

/// THE LADDER: common through apex, the tiers the game grades things on by
/// itself. Every mob, drop, spawn band, craft and talent tier lives on it, and
/// every per-tier table in the game has one entry per rung.
///
/// Universal sits above the ladder: it is forged at the titan or given by
/// an operator. Admin sits above Universal and is created only by an operator
/// (`give`, or the database editor).
/// Neither tier drops, crafts through the ladder, or trades in the shop.
/// Universal reads utility at apex and health/damage at sqrt(2) times apex;
/// Admin boosts that baseline further in buildPetalStats.
inline constexpr Rarity kTopLadderRarity = Rarity::Apex;
inline constexpr int kLadderRarityCount = rarityIndex(kTopLadderRarity) + 1;

/// How heavy a mob of each rarity is when two mobs push each other apart: one
/// number per tier, whatever the mob. The lighter of a pair gives way more --
/// a Universal shoulders an ultra crowd aside, a common is barely felt by an
/// apex -- and two of one tier still part evenly. See
/// MovementSystem::separateMobs; knockback and flowers do not read it.
inline constexpr std::array<double, kRarityCount> kRarityMass = {
    1.0,  1.25, 1.5, 2.0, 2.5,  // common .. legendary
    3.0,  4.0,  6.5, 9.0, 14.0, // mythic .. apex
    20.0, 20.0,                 // universal, admin
};
// Get the rarity mass.
// Time O(1), space O(1).
inline constexpr double rarityMass(Rarity rarity) {
    return kRarityMass[static_cast<std::size_t>(rarityIndex(rarity))];
}

/// The rung a tier reads the ladder's tables and curves at: itself, or apex
/// for universal and Admin.
/// Get the ladder rarity.
/// Time O(1), space O(1).
inline constexpr Rarity ladderRarity(Rarity r) {
    return rarityIndex(r) < kLadderRarityCount ? r : kTopLadderRarity;
}
// Get the ladder index.
// Time O(1), space O(1).
inline constexpr int ladderIndex(Rarity r) {
    return rarityIndex(ladderRarity(r));
}

/// Parses a rarity name exactly as the tier table spells it ("epic", not
/// "Epic"). False, with `out` untouched, for anything else: for the readers
/// that must tell an unknown name from a real "common" and say so.
/// Try to parse the rarity.
/// Time O(bytes), space O(1).
bool tryParseRarity(const std::string& name, Rarity& out);

/// Parses a config/database rarity string. Unknown text reads as Common, so a
/// hand-edited save or an older record degrades instead of failing to load.
/// Parse the rarity.
/// Time O(bytes), space O(1).
Rarity parseRarity(const std::string& name);

/// One rung up, stopping at apex: no upgrade -- a craft, an oracle, a lucky
/// drop -- ever reaches universal.
/// Upgrade the rarity.
/// Time O(1), space O(1).
inline constexpr Rarity upgradeRarity(Rarity r) {
    const int i = rarityIndex(r);
    return i + 1 < kLadderRarityCount ? static_cast<Rarity>(i + 1) : r;
}

// Downgrade the rarity.
// Time O(1), space O(1).
inline constexpr Rarity downgradeRarity(Rarity r) {
    const int i = rarityIndex(r);
    return i > 0 ? static_cast<Rarity>(i - 1) : r;
}

/// Any tier, universal and Admin included: what a rarity read off the wire or out of a
/// save becomes.
/// Clamp the rarity.
/// Time O(1), space O(1).
inline constexpr Rarity clampRarity(int index) {
    return static_cast<Rarity>(clamp(index, 0, kRarityCount - 1));
}

/// A tier on the ladder: what rarity ARITHMETIC -- a nest's offset, a spawn
/// roll, a mob's floor -- becomes, so no sum ever lands a mob on universal.
/// Clamp the ladder rarity.
/// Time O(1), space O(1).
inline constexpr Rarity clampLadderRarity(int index) {
    return static_cast<Rarity>(clamp(index, 0, kLadderRarityCount - 1));
}

/// The tier at which a mob stops being scenery and becomes an EVENT.
///
/// One line, shared by everything that has an opinion about bosses: the
/// spawner announces at it and places such a mob as a live entity wherever it
/// rolled, the mob AI keeps it thinking at full rate however far from anybody
/// it stands, and the bot controller rallies a raid on it. ULTRA IS BELOW IT
/// on purpose -- an ultra is a hard mob you find, a super is a thing the whole
/// server is told about.
/// Check for a boss rarity.
/// Time O(1), space O(1).
inline constexpr bool isBossRarity(Rarity r) {
    return rarityIndex(r) >= rarityIndex(Rarity::Super);
}

/// The tier a nest's minion comes out at: the tier the nest asks for, held to
/// ULTRA. A super ant hole or queen ant is the boss; what it sends out is
/// never a boss of its own, or one super hole would be a stream of super
/// ants, each announced, each worth a super's loot.
/// Get the minion rarity.
/// Time O(1), space O(1).
inline constexpr Rarity minionRarity(Rarity asked) {
    return rarityIndex(asked) > rarityIndex(Rarity::Ultra) ? Rarity::Ultra : asked;
}

// ---------------------------------------------------------------------------
// Stat scaling
// ---------------------------------------------------------------------------

/// Mob health per tier. Superlinear on purpose: each tier is meant to be a
/// wall, not a gentle step, so a common-tier loadout cannot chip down a
/// legendary by patience alone.
inline constexpr std::array<double, kLadderRarityCount> kMobHealthScale = {
    1.0, 3.75, 13.5, 54.0, 324.0, 3159.0, 126830.0, 2374000.0, 1e7, 8e8,
};

/// Mob damage per tier -- a clean 3x ladder, so a tier above you roughly
/// triples what one touch costs. Apex too (the user's call, 2026-12-13): it
/// used to jump 50x past eternal.
inline constexpr std::array<double, kLadderRarityCount> kMobDamageScale = {
    1.0, 3.0, 9.0, 27.0, 81.0, 243.0, 729.0, 2187.0, 6561.0, 19683.0,
};

/// kMobDamageScale for any rarity: universal and Admin read apex's, as a mob
/// asked for at those tiers is built (buildMobStats).
/// Get the mob damage scale.
/// Time O(1), space O(1).
inline constexpr double mobDamageScale(Rarity r) {
    return kMobDamageScale[static_cast<std::size_t>(ladderIndex(clampRarity(rarityIndex(r))))];
}

/// Mob armour per tier: a flat amount subtracted from every DIRECT hit.
///
/// The same 3x ladder as damage, but it STOPS AT ULTRA and repeats that figure
/// for the three tiers above it. Carried to apex the ladder would reach 1.9m,
/// which is more than most apex-tier rings do in a swing -- a mob nothing can
/// scratch is not a wall, it is a bug report. Ultra is where the cap belongs
/// for the same reason isBossRarity() draws its line one tier higher: below it
/// a mob is something you find and fight, above it a thing a raid is called
/// for, and a raid's damage is not what armour is meant to be balanced against.
inline constexpr std::array<double, kLadderRarityCount> kMobArmorScale = {
    1.0, 3.0, 9.0, 27.0, 81.0, 243.0, 729.0, 729.0, 729.0, 729.0,
};

/// Mob body size per tier: 1 + 0.5 * 1.7^tier, so a size-1 mob's radius is
/// 20 + 10 * 1.7^tier. A smooth fit to the measured radii common through super
/// (30, 40, 50, 60, 100, 160, 256, 420) -- within ~8% everywhere but epic,
/// which the curve puts at 69 where the list's +10 steps turn into x1.6 ones.
/// Eternal and apex follow the curve on from super.
/// Calculate the mob size scale.
/// Callback time O(1), space O(1).
inline constexpr std::array<double, kLadderRarityCount> kMobSizeScale = [] {
    std::array<double, kLadderRarityCount> scale{};
    double growth = 1.0;
    for (int i = 0; i < kLadderRarityCount; ++i) {
        scale[static_cast<std::size_t>(i)] = 1.0 + 0.5 * growth;
        growth *= 1.7;
    }
    return scale;
}();

/// Pet body size per tier: the ladder kMobSizeScale was before the wild mobs
/// were resized (a0425bf9, 19f6b364). A pet is sized off this smaller table,
/// not the wild one -- the pet ramp (kPetSizeScaleAtEternal) was tuned on it,
/// and on the wild curve an eternal pet came out a third larger again.
inline constexpr std::array<double, kLadderRarityCount> kPetSizeScale = {
    1.5, 1.65, 1.95, 2.58, 4.5, 7.5, 10.5, 16.777216, 26.8435456, 42.949673,
};

/// A pull-down on kMobSizeScale for a mob that must not grow like a wild one:
/// 1x at common, `scaleAtEternal` at eternal, linear in the rarity index, and
/// apex continues the slope. The reference's buildSizeRamp (src/mobs.ts).
///
/// Linear rather than geometric on purpose: kMobSizeScale only grows ~1.23x from
/// common to uncommon, so a geometric pull-down would make an uncommon smaller
/// than a common. Linear keeps the effective size growing at every step.
/// Get the mob size ramp.
/// Time O(1), space O(1).
inline double mobSizeRamp(Rarity r, double scaleAtEternal) {
    constexpr double kEternalIndex = static_cast<double>(static_cast<int>(Rarity::Eternal));
    return 1.0 - (1.0 - scaleAtEternal) * (ladderIndex(r) / kEternalIndex);
}

/// How far a jelly shoves a mob at or below its own tier, in world units:
/// two and a half radii of a usual mob of the jelly's tier. stallPower takes
/// it down for a mob above that.
inline double jellyMobShove(Rarity r) {
    return 2.5 * 20.0 * kMobSizeScale[static_cast<std::size_t>(ladderIndex(r))];
}

/// Petal damage and health per tier: a flat 3x ladder matching mob damage, so
/// upgrading a petal one tier keeps pace with the mobs one tier up. The other
/// numbers that ride the 3x ladder without being health or damage -- a bur's
/// armour strip, a root's stack -- read it here, so universal gives them apex.
/// Get the petal stat scale.
/// Time O(1), space O(1).
inline double petalStatScale(Rarity r) {
    return std::pow(3.0, ladderIndex(r));
}

/// What universal's health and damage are over apex's.
/// Icosahedron's maximum distinct ricochet targets, including first contact.
/// Get the icosahedron maximum hits.
/// Time O(1), space O(1).
inline constexpr int icosahedronMaxHits(Rarity r) {
    constexpr std::array<int, kRarityCount> limits = {4, 5, 6, 7, 8, 10, 12, 14, 16, 20, 24, 32};
    return limits[static_cast<std::size_t>(rarityIndex(clampRarity(rarityIndex(r))))];
}

/// How many mobs a lightning petal's strike lands on: florr's Bounces, tier + 2
/// -- two at common, eleven at apex. Universal and Admin read apex's, as every
/// other non-strength figure does. The glitch form, the cutter and the battery
/// are not capped; this is the plain lightning petal's alone.
/// Get the lightning strike targets.
/// Time O(1), space O(1).
inline constexpr int lightningStrikeTargets(Rarity r) {
    return ladderIndex(r) + 2;
}

/// Multipliers for scripted effects that do not read PetalStats.
/// Get the admin effect scale.
/// Time O(1), space O(1).
inline constexpr double adminEffectScale(Rarity r) {
    return r == Rarity::Admin ? 10.0 : 1.0;
}
// Get the admin reach scale.
// Time O(1), space O(1).
inline constexpr double adminReachScale(Rarity r) {
    return r == Rarity::Admin ? 3.0 : 1.0;
}

/// Universal is one more step of the ladder past apex: 3x, like every tier
/// before it (user's rule, 2026-12-02; it was sqrt(2)).
inline constexpr double kUniversalStrengthBoost = 3.0;
/// Size and movement of controlled Universal mob encounters, relative to
/// Apex. These do not change Universal petals, pets, or authored NPCs.
inline constexpr double kUniversalMobSizeScale = 5.0;
inline constexpr double kUniversalMobSpeedScale = 5.0;
/// Admin over apex. Pinned to what it was when universal was sqrt(2) and Admin
/// 25 times universal, so making universal stronger did not move Admin.
inline constexpr double kAdminStrengthBoost = 1.4142135623730951 * 25.0;

/// What a tier's health and damage are over its ladder rung's: 3 for
/// universal, kAdminStrengthBoost for Admin, 1 on the ladder.
/// Get the strength boost.
/// Time O(1), space O(1).
inline double strengthBoost(Rarity r) {
    return r == Rarity::Admin       ? kAdminStrengthBoost
           : r == Rarity::Universal ? kUniversalStrengthBoost
                                    : 1.0;
}

/// Which set of rarity ladders a stat is figured on. Normal is the game's;
/// Rift is florr's Rift (the Custom mode plays on it, scalingIn()), where
/// rarity counts for far less: florr's client picks one ladder or the other
/// on a flag carried with the rarity (client.wasm, the select between its
/// tables at 0x6be78 and 0x411690).
enum class StatScaling : std::uint8_t { Normal, Rift };

/// florr's Rift ladder, common through its tenth tier (client.wasm data at
/// 0x6be78). It stands in for EVERY rarity ladder there: petal damage,
/// health, armour, poison, heals and mana, and mob damage and armour; mob
/// health takes its cube (riftMobHealthScale).
inline constexpr std::array<double, kLadderRarityCount> kRiftScale = {
    1.0, 1.3, 1.8, 2.3, 2.9, 3.6, 4.4, 5.4, 6.4, 6.4,
};
// Calculate the rift scale.
// Time O(1), space O(1).
inline double riftScale(Rarity r) {
    return kRiftScale[static_cast<std::size_t>(ladderIndex(clampRarity(rarityIndex(r))))];
}
/// Mob health on the Rift: the ladder cubed, as florr's mob health getter
/// takes pow(rift, 3) where it would read its own table.
/// Calculate the rift mob health scale.
/// Time O(1), space O(1).
inline double riftMobHealthScale(Rarity r) {
    const double rung = riftScale(r);
    return rung * rung * rung;
}

/// Petal HEALTH and DAMAGE per tier -- petalStatScale, with universal at
/// 3 times apex and Admin at kAdminStrengthBoost times it.
/// Get the petal strength scale.
/// Time O(1), space O(1).
inline double petalStrengthScale(Rarity r) {
    return petalStatScale(r) * strengthBoost(r);
}

/// Healing scales 3x per tier only to mythic, then sqrt(3) per tier.
///
/// Healing that kept tripling would outpace every damage source in the game
/// at the top tiers and make a maxed loadout unkillable; the softer tail keeps
/// high-rarity healing strong without ending combat.
/// Get the petal heal scale.
/// Time O(1), space O(1).
inline double petalHealScale(Rarity r) {
    constexpr int kMythic = static_cast<int>(Rarity::Mythic);
    const int i = ladderIndex(r);
    if (i <= kMythic) return std::pow(3.0, i);
    return std::pow(3.0, kMythic) * std::pow(std::sqrt(3.0), i - kMythic);
}

/// Mana -- the pool, what refills it, and what a cast costs -- doubles per
/// tier.
///
/// ONE ladder for the whole resource, supply and demand together, so a kit
/// built at a single tier casts at exactly the rate it did at the tier below:
/// an apex orb fuels an apex missile as often as a common orb fuels a common
/// one, and what upgrading buys is the damage the cast lands, not more casts.
/// Splitting the two -- the pool on one curve, the cost on another -- would
/// quietly take casts away at every tier, which is an upgrade that makes the
/// build worse. Mixing tiers is where the decision lives, and 2x rather than
/// the 3x of damage is what keeps that decision from being absurd: a magic
/// petal one tier down is expensive to feed, not unfeedable.
/// Get the petal mana scale.
/// Time O(1), space O(1).
inline double petalManaScale(Rarity r) {
    return std::pow(2.0, ladderIndex(r));
}

/// What a cast costs over the ladder above. Magic Orb makes 45% more from
/// eternal up (its rarityBuffs in petals.json), so an eternal cast asks 45%
/// more: about 1.7 eternal orbs keep an eternal petal going. An apex cast costs
/// what an eternal one does, so the same eternal orbs, or half as many apex
/// ones, feed it too.
/// Get the mana cost scale.
/// Time O(1), space O(1).
inline double petalManaCostScale(Rarity r) {
    const int tier = ladderIndex(r);
    if (tier >= rarityIndex(Rarity::Apex)) return 1.45 / 2.0;
    return tier >= rarityIndex(Rarity::Eternal) ? 1.45 : 1.0;
}

/// Camera zoom: the authored figure's distance from 1 multiplies by 4/3 per
/// tier.
///
/// Geometric where petalModifierScale is linear, and deliberately so. Zoom is
/// read as a WIDTH -- how much more world a tier shows -- and a linear ramp
/// spends almost all of its growth in the first few tiers. A 4/3 step gives
/// camera petals such as observer the same visible gain every time. Petals
/// authored far from 1 can run through zero near the top of the ladder;
/// loadoutCameraZoom's floor catches those generic camera values.
/// Get the petal zoom scale.
/// Time O(1), space O(1).
inline double petalZoomScale(Rarity r) {
    return std::pow(4.0 / 3.0, ladderIndex(r));
}

/// Antennae's effective vision-range multiplier from the requested output
/// table. Apex keeps the eternal-tier cap.
/// Calculate the antennae vision range scale.
/// Time O(1), space O(1).
inline double antennaeVisionRangeScale(Rarity r) {
    static constexpr std::array<double, kLadderRarityCount> kVisionScale = {
        1.0, 1.0, 1.25, 4.0 / 3.0, 10.0 / 7.0, 2.0, 20.0 / 7.0, 5.0, 10.0, 10.0,
    };
    return kVisionScale[static_cast<std::size_t>(ladderIndex(clampRarity(rarityIndex(r))))];
}

/// Passive player modifiers (luck, magnetism, extra max health) scale linearly
/// from 1x at common to 4x at eternal. Geometric scaling here would make a
/// single high-tier utility petal worth more than a whole loadout.
/// Get the petal modifier scale.
/// Time O(1), space O(1).
inline double petalModifierScale(Rarity r) {
    constexpr double kEternalIndex = static_cast<double>(static_cast<int>(Rarity::Eternal));
    return 1.0 + (ladderIndex(r) / kEternalIndex) * 3.0;
}

/// A mob-aggro-range multiplier at a tier: the authored common figure applied
/// once more per tier, so every upgrade takes the same fraction off whatever
/// range the tier below left. Poo's 0.75 is
///
///   common -25%, uncommon -43.8%, rare -57.8%, epic -68.4%, legendary -76.3%,
///   mythic -82.2%, ultra -86.7%, super -90%, eternal -92.5%, apex -94.4%
///
/// -- the table it was balanced to, and apex is the same curve one step on.
/// A boost rides the same curve the other way: bulb's 1.33 is 1.33x at
/// common, 2.35x at rare, 4.2x at legendary and 23x at apex, which on a big
/// mob soon meets the retain radius a mob's notice is capped at.
/// Neither of the other passive curves can produce this: petalModifierScale
/// would take a -25% to -100% by eternal -- mobs blind to the flower -- and the
/// zoom curve grows away from 1 rather than towards 0.
/// Get the petal aggro range scale.
/// Time O(1), space O(1).
inline double petalAggroRangeScale(double authored, Rarity r) {
    return std::pow(authored, ladderIndex(r) + 1);
}

/// What an attack-range modifier adds per tier above the lowest one its
/// petal comes at.
inline constexpr double kAttackRangePerTier = 50.0;

/// An attack-range modifier (the third eye's) at a tier: the authored figure
/// at `floor`, the petal's lowest tier, and kAttackRangePerTier more for every
/// tier above it. Below its floor it does nothing. The user's numbers: 40 at
/// legendary and +50 a tier, so
///
///   legendary 40, mythic 90, ultra 140, super 190, eternal 240, apex 290.
/// Get the petal attack range.
/// Time O(1), space O(1).
inline double petalAttackRange(double authored, Rarity r, Rarity floor) {
    if (!(authored > 0.0)) return 0.0;
    const int above = ladderIndex(r) - ladderIndex(floor);
    if (above < 0) return 0.0;
    return authored + kAttackRangePerTier * above;
}

/// A dodge chance at a tier: the authored common figure added once more per
/// tier, so talisman's 0.03 is
///
///   common 3%, uncommon 6%, rare 9%, ... eternal 27%, apex 30%.
///
/// Not petalModifierScale: that curve stops at 4x by eternal, and a dodge
/// chance is the one modifier stated as a flat step per tier. Clamped because
/// a chance past 1 is not a stronger dodge, it is a flower nothing can touch.
/// Get the petal evasion scale.
/// Time O(1), space O(1).
inline double petalEvasionScale(double authored, Rarity r) {
    return clamp(authored * (ladderIndex(r) + 1), 0.0, 1.0);
}

// ---------------------------------------------------------------------------
// Crafting and drop rolls
// ---------------------------------------------------------------------------

/// The 64%-halving ladder: 64% at common, 32% at uncommon, ... 1% at ultra.
/// What crafting began as, and still what the DROP rolls are built from (see
/// dropUpgradeChance and dropDowngradeChance) -- so crafting can be retuned
/// without moving a single drop rate.
/// Get the drop ladder chance.
/// Time O(1), space O(1).
inline double dropLadderChance(Rarity tier) {
    return 0.64 / std::pow(2.0, rarityIndex(tier));
}

/// Probability that a craft from `from` to the next tier succeeds. Halves each
/// tier from a base of 64% up to ultra -> super's 1%, so common->uncommon is
/// routine; past ultra it stops halving: super -> eternal is 0.9%, and
/// eternal -> apex is pinned at 0.5%, so apex crafts stay rare.
/// Get the craft success chance.
/// Time O(1), space O(1).
inline double craftSuccessChance(Rarity from) {
    const int i = rarityIndex(from);
    const int ultra = rarityIndex(Rarity::Ultra);
    if (from == Rarity::Eternal) return 0.005;
    if (i > ultra) return std::max(0.0, dropLadderChance(Rarity::Ultra) - 0.001 * (i - ultra));
    return dropLadderChance(from);
}

/// Whether anything -- the forge or the oracle -- crafts out of this tier.
/// Not apex, which has no rung above it, and not universal, which is only
/// ever given.
/// Get the crafts out.
/// Time O(1), space O(1).
inline constexpr bool craftsOutOf(Rarity from) {
    return rarityIndex(from) < rarityIndex(kTopLadderRarity);
}

/// What an oracle charges for ONE guaranteed upgrade out of `from`: this many
/// of the same petal at that tier, for one of the next, with no roll at all.
///
/// A table rather than a formula because the numbers are the design's own,
/// stated tier by tier. They run close to doubling -- the forge's odds halve
/// each tier, so its EXPECTED cost doubles, and the oracle is that price made
/// certain with a premium on top. Apex and universal are zero: nothing crafts
/// out of either, the same reason the forge refuses them (craftsOutOf).
inline constexpr std::array<int, kRarityCount> kOracleCraftCost = {
    7,    // common    -> uncommon
    11,   // uncommon  -> rare
    19,   // rare      -> epic
    34,   // epic      -> legendary
    65,   // legendary -> mythic
    128,  // mythic    -> ultra
    253,  // ultra     -> super
    506,  // super     -> eternal
    1012, // eternal    -> apex
    0,    // apex: nothing above it
    0,    // universal: only ever given
    0,    // admin: give command only
};

// Calculate the oracle craft cost.
// Time O(1), space O(1).
inline constexpr int oracleCraftCost(Rarity from) {
    return rarityIndex(from) < kRarityCount ? kOracleCraftCost[rarityIndex(from)] : 0;
}

/// Chance a drop rolls one tier above the mob that dropped it.
///
/// Read only for the one GRADED drop of a kill -- see
/// LootSystem::finishDropRarity. The extra rows a mob hands out on top of it
/// are never promoted; they are flat chaff two tiers down.
/// Get the drop upgrade chance.
/// Time O(1), space O(1).
inline double dropUpgradeChance(Rarity mobRarity) {
    if (rarityIndex(mobRarity) >= kLadderRarityCount - 1) return 0.0;
    return dropLadderChance(mobRarity) / 3.0;
}

/// What a mob's tier multiplies dropUpgradeChance by: 5x from rare to
/// legendary, and the plain chance below that. A better DISTRIBUTION, not more
/// items -- the kill still leaves one graded drop. Shared so the gallery
/// tooltip quotes what the server rolls.
///
/// Mythic and up are set by the own-tier drop they buy -- a kill's graded drop
/// lands a tier below the mob 90% of the time, so about 0.9x the upgrade
/// chance: a mythic mob ~61% mythic (51x), an ultra ~68% ultra (112.5x, right
/// at kMaxDropUpgradeChance), a super ~45% super (150x) and an eternal ~27%
/// eternal (180x). The high tiers are where a kill is hard won, and their
/// own-tier drop has to feel like a reward.
///
/// Uncommon only gets 2x: its common rows upgrade 21% of the time, so 5x
/// would saturate at 100% and every drop would come out uncommon.
/// The most a graded drop's upgrade can ever be. Below 1 so the tier under a
/// mob always drops too: at 100% an ultra mob's drop would climb every time
/// and it would never leave a mythic.
inline constexpr double kMaxDropUpgradeChance = 0.75;

// Get the drop upgrade multiplier.
// Time O(1), space O(1).
inline double dropUpgradeMultiplier(Rarity mobRarity) {
    switch (mobRarity) {
        case Rarity::Uncommon:
            return 2.0;
        case Rarity::Rare:
        case Rarity::Epic:
        case Rarity::Legendary:
            return 5.0;
        case Rarity::Mythic:
            return 51.0;
        case Rarity::Ultra:
            return 112.5;
        case Rarity::Super:
            return 150.0;
        case Rarity::Eternal:
            return 180.0;
        default:
            return 1.0;
    }
}

/// An apex's graded drop does not run the upgrade/downgrade split: it is this
/// table, per copy: eternal, then ultra, and super for the rest. Across the ten
/// copies of a row that always drops, that is about three eternals a kill.
/// Never below the eternal share of an eternal mob's own graded drop (about
/// 27%, see dropUpgradeMultiplier): an apex must not quote a worse eternal rate
/// than the tier under it (user).
inline constexpr double kApexEternalDropChance = 0.30;
inline constexpr double kApexUltraDropChance = 0.20;
/// A Universal event grades off its own table, a step past an apex's: a
/// good deal more Eternal, far less Ultra (Super is the rest, 50%).
inline constexpr double kUniversalEternalDropChance = 0.42;
inline constexpr double kUniversalUltraDropChance = 0.08;

/// The highest tier a mob drop ever comes at, an apex's included: apex items
/// are made, not found. Every path that hands a drop the mob's own tier (a
/// `sameTier` bonus row) is held to it, as the apex table above already is.
inline constexpr Rarity kTopDropRarity = Rarity::Eternal;
// Get the cap drop rarity.
// Time O(1), space O(1).
inline constexpr Rarity capDropRarity(Rarity r) {
    return rarityIndex(r) > rarityIndex(kTopDropRarity) ? kTopDropRarity : r;
}

/// What a mob's tier multiplies dropDowngradeChance by. A super's graded drop
/// never slips a tier, so it is a super or an ultra. Shared so the gallery
/// tooltip quotes what the server rolls.
/// Get the drop downgrade multiplier.
/// Time O(1), space O(1).
inline double dropDowngradeMultiplier(Rarity mobRarity) {
    return mobRarity == Rarity::Super ? 0.0 : 1.0;
}

/// The lowest tier a mob's ONE graded drop may land at, as a rarity index:
/// a rare mob's one tier under it, an epic or better two -- except a super,
/// whose graded drop is held to ultra, one tier under it.
/// Get the graded drop floor.
/// Time O(1), space O(1).
inline int gradedDropFloor(Rarity mobRarity) {
    const int tier = rarityIndex(mobRarity);
    if (mobRarity == Rarity::Super) return tier - 1;
    if (tier >= rarityIndex(Rarity::Epic)) return tier - 2;
    if (tier >= rarityIndex(Rarity::Rare)) return tier - 1;
    return 0;
}

/// The chance a mob's chaff -- every drop that is not its graded one, flat two
/// tiers under it -- comes out one tier higher instead. Only a super's: its
/// chaff is an ultra 60% of the time and a mythic otherwise, so a super kill
/// leaves more ultras than mythics.
/// Get the chaff upgrade chance.
/// Time O(1), space O(1).
inline double chaffUpgradeChance(Rarity mobRarity) {
    return mobRarity == Rarity::Super ? 0.6 : 0.0;
}

/// Chance a drop rolls one tier below the mob that dropped it.
/// Get the drop downgrade chance.
/// Time O(1), space O(1).
inline double dropDowngradeChance(Rarity mobRarity) {
    const int i = rarityIndex(mobRarity);
    if (i <= 0) return 0.0;
    // The TypeScript formula uses the crafting ladder as a percentage (64,
    // 32, ...), then uses the result as a probability. craftSuccessChance()
    // is stored as a fraction for actual crafting, so restore that scale here.
    return 1.0 / (1.0 + dropLadderChance(static_cast<Rarity>(i - 1)) * 100.0);
}

/// How much of a slow lands on a mob: full at equal rarity, a third per tier
/// the mob is above the slow's source, never more than full. Out-rareing a mob
/// buys reliability, never a slow stronger than the petal was designed for.
/// Get the stall power.
/// Time O(1), space O(1).
inline double stallPower(Rarity source, Rarity target) {
    return std::min(1.0, std::pow(3.0, ladderIndex(source) - ladderIndex(target)));
}

/// What a salt's authored share is multiplied by against an attacker: 1 at
/// equal rarity, 3x for every tier the attacker is BELOW the salt and a third
/// for every tier above -- a rare salt repays a common bite 9x over and a
/// legendary one at a ninth. stallPower's ladder without its ceiling.
/// Calculate the reflection scale.
/// Time O(1), space O(1).
inline double reflectionScale(Rarity salt, Rarity attacker) {
    return std::pow(3.0, ladderIndex(salt) - ladderIndex(attacker));
}

} // namespace flix
