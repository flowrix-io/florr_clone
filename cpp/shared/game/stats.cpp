// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "shared/game/stats.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "shared/game/petal_effects.h"

namespace flix {
namespace {

// Mob speeds in the data are fractions of a flower's top speed.
constexpr double kMobSpeedUnitsPerSecond = kPlayerMaxSpeed;
// Match the drawn diameter of 20 world units per size.
constexpr double kPetalRadiusPerSize = 10.0;
constexpr double kAdminCombatMultiplier = 25.0;

// Scale the bonus above 1. Leave switches and direction changes like Yin Yang alone.
// Get the scaled multiplier.
// Time O(1), space O(1).
double scaledMultiplier(double value, double scale) {
    if (value <= 0.0) return value;
    return 1.0 + (value - 1.0) * scale;
}

// Apply the reflection.
// Time O(1), space O(1).
void applyReflection(PetalStats& stats, const PetalConfig& petal, Rarity grade, double strength) {
    const auto& reflection = petal.projectileReflection;
    if (!reflection.present) return;

    // Universal and Admin have their own reload adjustments but share Apex's damage curve.
    const auto actual = static_cast<std::size_t>(rarityIndex(grade));
    const auto tier = static_cast<std::size_t>(ladderIndex(grade));
    stats.reflectionSpeedMultiplier =
        reflection.speedMultiplier + reflection.speedMultiplierPerRarity * actual;
    const double share =
        std::min(1.0, reflection.damageMultiplier + reflection.damageMultiplierPerRarity * tier);
    stats.reflectionDamageMultiplier = reflection.damageMultiplierByRarity[tier].value_or(share);
    stats.reflectionBodyMultiplier =
        reflection.bodyDamageMultiplierByRarity[tier].value_or(stats.reflectionDamageMultiplier);
    stats.reflectionDamageCap = reflection.damageCap * strength;
    stats.reloadMillis /= std::pow(reflection.reloadDivisorPerRarity, static_cast<double>(actual));
    const double reduction = reflection.reloadReductionMillisByRarity[actual];
    if (reduction > 0.0) stats.reloadMillis = std::max(1.0, stats.reloadMillis - reduction);
}

// Apply the durability and reload.
// Time O(1), space O(1).
void applyDurabilityAndReload(PetalStats& stats, const PetalConfig& petal, Rarity tier) {
    const auto& scale = petal.scaling;
    const int steps = std::min(rarityIndex(tier), rarityIndex(scale.reloadCapTier));
    if (scale.flatDamage) stats.damage = petal.damage;
    if (scale.reloadBaseMs > 0) stats.reloadMillis = scale.reloadBaseMs;
    if (scale.reloadFactor != 1) stats.reloadMillis *= std::pow(scale.reloadFactor, steps);
    stats.reloadMillis = std::max(scale.minReloadMs, stats.reloadMillis + scale.reloadStepMs * steps);
}

void applyUtility(PetalStats& stats, const PetalConfig& petal, Rarity tier, double heal) {
    const auto& scale = petal.scaling;
    const int level = rarityIndex(tier);
    stats.knockback = petal.knockback;
    stats.flowerKnockback = scale.flowerKnockbackPerTier * (level + 1);
    stats.overhealShield = scale.overhealShieldPerTier * (level + 1);
    stats.healBonus = scale.healBonus + scale.healBonusPerTier * level;
    stats.manaRestoreBonus = scale.manaRestoreBonus + scale.manaRestoreBonusPerTier * level;
    stats.reloadCut = scale.reloadCutPerTier * (level + 1);
    if (scale.collisionResistPerTier > 0)
        stats.collisionResist = 1.0 - std::pow(1.0 - scale.collisionResistPerTier, level + 1);
    if (scale.undeadMs > 0) {
        stats.undeadMillis = scale.undeadMs * std::pow(scale.undeadGrowth, level);
        stats.unrevivableMillis = scale.unrevivableMs;
        stats.undeadBodyDamageCut = scale.undeadBodyDamageCut;
    }
    stats.shield = petal.burstShield * heal;
    stats.slowFactor = petal.slowFactor;
    stats.slowDurationMillis = petal.slowDurationMillis * (1.0 + level * scale.slowDurationGrowth);
    stats.webRadius = petal.webRadius * (1.0 + (rarityIndex(tier) / 8.0) * 3.5);
    stats.spongeDamageDurationMillis = petal.spongeDamageDurationMillis * (1.0 + rarityIndex(tier));
    stats.attractionForce = petal.attractionForce;
    stats.radius = scale.radiusPerTier > 0 ? scale.radiusPerTier * (level + 1)
                                           : petal.size * kPetalRadiusPerSize;
    stats.size = petal.size;
    stats.visualScale = petal.visualScale;
    stats.damageIntervalMillis = petal.damageIntervalMillis;
}

// Count the pieces in a petal.
// Time O(rarityCounts), space O(1).
int pieceCount(const PetalConfig& petal, Rarity grade) {
    const Rarity tier = ladderRarity(grade);
    int count = petal.count;
    if (tier == Rarity::Apex && petal.egg) count = apexEggCountFor(grade);

    // Designers can override the defaults with rarityCounts in petals.json.
    for (const auto& entry : petal.rarityCounts) {
        if (rarityIndex(grade) >= rarityIndex(entry.from)) count = entry.count;
    }
    return count;
}

// Split the slot stats.
// Time O(rarityCounts), space O(1).
void splitSlotStats(PetalStats& stats, const PetalConfig& petal, Rarity grade) {
    stats.count = pieceCount(petal, grade);
    // Damage and poison belong to the whole slot. Health is per piece until
    // a higher tier adds more pieces, which share the original health pool.
    if (stats.count > 1 && !petal.perPieceStats) {
        stats.damage /= stats.count;
        stats.poisonPerSecond /= stats.count;
    }
    const int authoredCount = std::max(1, petal.count);
    if (stats.count > authoredCount && !petal.perPieceStats) {
        stats.health *= static_cast<double>(authoredCount) / stats.count;
    }
    if (petal.flatHealth) stats.health = petal.health;
    stats.breakable = petal.breakable;
    stats.ignoresReloadCut = petal.mechanics.ignoreGoldenLeaf;
}

// Apply the flower modifiers.
// Time O(1), space O(1).
void applyFlowerModifiers(PetalStats& stats, const PetalConfig& petal, Rarity tier) {
    const double modifier = petalModifierScale(tier);
    stats.cameraZoom = scaledMultiplier(petal.cameraZoom, petalZoomScale(tier));

    stats.modifiers = petal.modifiers;
    stats.modifiers.maxHealth = scaledMultiplier(petal.modifiers.maxHealth, modifier);
    if (petal.maxHealthGrowth > 0.0 && petal.modifiers.maxHealth > 1.0) {
        stats.modifiers.maxHealth = 1.0 + (petal.modifiers.maxHealth - 1.0) *
                                              std::pow(petal.maxHealthGrowth, rarityIndex(tier));
    }
    if (petal.scaling.maxHealthPerTier > 0)
        stats.modifiers.maxHealth = 1.0 + petal.scaling.maxHealthPerTier * (rarityIndex(tier) + 1);
    stats.modifiers.speed = scaledMultiplier(petal.modifiers.speed, modifier);
    stats.modifiers.rotationSpeed = scaledMultiplier(petal.modifiers.rotationSpeed, modifier);
    stats.modifiers.playerRadius = scaledMultiplier(petal.modifiers.playerRadius, modifier);
    stats.modifiers.damage = scaledMultiplier(petal.modifiers.damage, modifier);
    stats.modifiers.aggroRange = petalAggroRangeScale(petal.modifiers.aggroRange, tier);
    stats.modifiers.attackRange = petalAttackRange(petal.modifiers.attackRange, tier, petal.minRarity);
    stats.modifiers.luck = petal.modifiers.luck * modifier;
    // Pickup reach climbs faster than the shared modifier ladder: +56% of the
    // common figure a tier (petalModifierScale gives +37.5%), so Eternal is
    // 5.5x common rather than 4x -- and Apex and above triple Eternal's.
    {
        constexpr int kEternal = static_cast<int>(Rarity::Eternal);
        const double toEternal =
            1.0 + (std::min(ladderIndex(tier), kEternal) / static_cast<double>(kEternal)) * 4.5;
        const double apexJump = rarityIndex(tier) >= rarityIndex(Rarity::Apex) ? 3.0 : 1.0;
        stats.modifiers.magnetism = petal.modifiers.magnetism * toEternal * apexJump;
    }
    stats.modifiers.aggroRadius = petal.modifiers.aggroRadius * modifier;
    stats.modifiers.petalAttractionRadius = petal.modifiers.petalAttractionRadius * modifier;
    stats.modifiers.poisonArmor = petal.modifiers.poisonArmor * modifier;
    stats.modifiers.evasion = petalEvasionScale(petal.modifiers.evasion, tier);
}

// Absolute values replace the normal curves before cumulative rarity buffs.
void applyPetalOverrides(PetalStats& stats, const PetalConfig& petal, Rarity tier, double stat) {
    if (petal.scaling.poisonArmorByStrength)
        stats.modifiers.poisonArmor = petal.modifiers.poisonArmor * stat;
    for (const auto& curve : petal.rarityStats) {
        const auto value = curve.values[static_cast<std::size_t>(ladderIndex(tier))];
        if (!value) continue;
        if (curve.stat) stats.*curve.stat = *value;
        else if (curve.modifier) stats.modifiers.*curve.modifier = *value;
    }
}

// Apply the rarity buffs.
// Time O(buffs), space O(1).
void applyRarityBuffs(PetalStats& stats, const PetalConfig& petal, Rarity grade) {
    if (petalBurrows(petal) && petal.scaling.surfaceMs > 0 && grade < Rarity::Apex) {
        stats.minReloadMillis = stats.burrowMillis + petal.scaling.surfaceMs;
    }
    // Buffs stack in order. The last explicit reload time wins.
    for (const PetalConfig::RarityBuff& buff : petal.rarityBuffs) {
        if (rarityIndex(grade) < rarityIndex(buff.from)) break;
        stats.damage *= buff.damage;
        stats.health *= buff.health;
        stats.critDamage *= buff.critDamage;
        stats.heal *= buff.heal;
        stats.passiveHealPerSecond *= buff.heal;
        stats.mana *= buff.mana;
        stats.passiveManaPerSecond *= buff.mana;
        stats.modifiers.poisonArmor *= buff.poisonArmor;
        stats.modifiers.petalAttractionRadius *= buff.attractionRange;
        if (buff.reloadMillis > 0.0) stats.reloadMillis = buff.reloadMillis;
        stats.extraPets += buff.extraPets;
        stats.healsOwnPets = stats.healsOwnPets || buff.healsOwnPets;
    }
}

// Apply the admin boost.
// Time O(1), space O(1).
void applyAdminBoost(PetalStats& stats, const PetalConfig& petal) {
    constexpr double boost = 10.0;
    stats.damage *= kAdminCombatMultiplier;
    stats.health *= kAdminCombatMultiplier;
    stats.bodyDamage *= kAdminCombatMultiplier;
    stats.critDamage *= kAdminCombatMultiplier;
    stats.poisonPerSecond *= kAdminCombatMultiplier;
    stats.armorReduction *= boost;
    stats.armorPerStack *= boost;
    stats.petalArmor *= boost;
    stats.heal *= boost;
    stats.passiveHealPerSecond *= boost;
    stats.killHealPerSecond *= boost;
    stats.maxMana *= boost;
    stats.mana *= boost;
    stats.passiveManaPerSecond *= boost;
    stats.shield *= boost;
    stats.knockback *= boost;
    stats.webRadius *= boost;
    stats.attractionForce *= boost;
    stats.healBonus *= boost;
    stats.manaRestoreBonus *= boost;
    stats.overhealShield *= boost;
    stats.undeadMillis *= boost;
    stats.unrevivableMillis *= 0.5;
    stats.undeadBodyDamageCut /= boost;
    stats.reloadCut = std::min(0.5, stats.reloadCut * boost);
    stats.collisionResist = std::min(0.95, stats.collisionResist * boost);
    stats.lifesteal *= boost;
    stats.poisonDurationMillis *= boost;
    stats.extraPoisonMillis *= boost;
    stats.noHealDurationMillis *= boost;
    stats.burrowMillis *= boost;
    stats.killHealDurationMillis *= boost;
    stats.slowDurationMillis *= boost;
    if (stats.slowFactor < 1.0) stats.slowFactor = std::min(0.05, stats.slowFactor);
    stats.spongeDamageDurationMillis *= boost;
    stats.flowerKnockback *= boost;
    stats.damageIntervalMillis *= 0.5;
    stats.reloadMillis *= 0.5;
    stats.healChargeMillis *= 0.5;
    stats.manaChargeMillis *= 0.5;
    stats.requiredMana /= boost;
    stats.petManaCost /= boost;
    stats.cameraZoom = std::max(0.05, stats.cameraZoom / (stats.cameraZoom < 1.0 ? boost : 1.0));
    auto& mods = stats.modifiers;
    mods.maxHealth = 1.0 + (mods.maxHealth - 1.0) * boost;
    mods.damage = 1.0 + (mods.damage - 1.0) * boost;
    if (mods.speed > 1.0) mods.speed = std::min(20.0, 1.0 + (mods.speed - 1.0) * boost);
    if (mods.playerRadius > 1.0)
        mods.playerRadius = std::min(10.0, 1.0 + (mods.playerRadius - 1.0) * boost);
    mods.rotationSpeed = std::clamp(1.0 + (mods.rotationSpeed - 1.0) * boost, -6.0, 6.0);
    if (mods.aggroRange < 1.0)
        mods.aggroRange /= boost;
    else if (mods.aggroRange > 1.0)
        mods.aggroRange *= boost;
    mods.attackRange *= boost;
    mods.luck *= boost;
    mods.magnetism *= boost;
    mods.aggroRadius *= boost;
    mods.petalAttractionRadius *= boost;
    mods.poisonArmor *= boost;
    mods.evasion = std::min(0.95, mods.evasion * boost);
    mods.damageReflection *= boost;
    if (petal.scaling.adminAttractionWorldFraction > 0)
        mods.petalAttractionRadius = kWorldSize * petal.scaling.adminAttractionWorldFraction;
    if (petal.scaling.adminPower > 0) {
        stats.damage = petal.scaling.adminPower;
        stats.health = petal.scaling.adminPower;
        stats.petalArmor = petal.scaling.adminPower;
    }
}

} // namespace

// Calculate mob stats for the chosen rarity.
// Time O(1), space O(1).
MobStats buildMobStats(const MobConfig& mob, Rarity rarity, StatScaling scaling) {
    const int tier = ladderIndex(clampRarity(rarityIndex(rarity)));
    const std::size_t t = static_cast<std::size_t>(tier);
    const bool rift = scaling == StatScaling::Rift;

    MobStats stats;
    const double scaledSize = mob.size * kMobSizeScale[t];
    stats.health = mob.health * (rift ? riftMobHealthScale(rarity) : kMobHealthScale[t]);
    stats.damage = mob.damage * (rift ? riftScale(rarity) : kMobDamageScale[t]);
    stats.armor = mob.armor * (rift ? riftScale(rarity) : kMobArmorScale[t]);
    stats.evasion = mob.evasion;
    stats.radius = mob.dungeon.portal ? kTeleporterArtRadius : scaledSize * kMobBaseRadius;
    stats.mass = bodyMassForRadius(stats.radius) * (mob.speed == 0.0 ? kAnchoredMassScale : 1.0);
    stats.speed = mob.speed * kMobSpeedUnitsPerSecond;
    stats.chaseSpeed = mob.chaseSpeed > 0.0 ? mob.chaseSpeed * kMobSpeedUnitsPerSecond : stats.speed;
    stats.cruiseSpeed = mob.cruiseSpeed * kMobSpeedUnitsPerSecond;
    stats.disguiseSpeed = mob.disguise.present ? mob.disguise.speed * kMobSpeedUnitsPerSecond : 0.0;
    stats.xp = mob.xp[t];
    stats.aggroRange = mob.range * kMobSizeScale[t] / kMobSizeScale[0];
    stats.attackCooldownMillis = mob.cooldownMillis;
    stats.poisonPerSecond = mob.poisonPerSecond * (rift ? riftScale(rarity) : kMobDamageScale[t]);
    stats.poisonDurationMillis = mob.poisonDurationMillis;
    stats.visualScale = mob.visualScale;
    stats.spawnWeight = mob.spawnWeight;
    stats.ai = mob.ai;
    if (mob.id == "bee" && tier >= rarityIndex(Rarity::Rare)) stats.ai = AiKind::Neutral;
    if (mob.id == "ladybug" && tier >= rarityIndex(Rarity::Rare)) stats.ai = AiKind::Neutral;
    if ((mob.id == "centipede" || mob.id == "centipede_body") && tier >= rarityIndex(Rarity::Epic)) {
        stats.ai = AiKind::Neutral;
    }
    stats.gardnMotion =
        mob.gardnMotion ||
        ((stats.ai == AiKind::Neutral || stats.ai == AiKind::Hostile) && mob.speed != 0.0 &&
         mob.segmentCount == 0 && !mob.chainBody && !mob.jump.present);
    stats.ambient = tier >= rarityIndex(mob.minRarity) && !mob.groups.empty() && !mob.neverAmbient;
    return stats;
}

// Calculate petal stats for the chosen rarity.
// Time O(rarityCounts + buffs + T), space O(S) (including stat overrides).
PetalStats buildPetalStats(const PetalConfig& petal, Rarity rarity, StatScaling scaling) {
    const Rarity grade = clampRarity(rarityIndex(rarity));
    const Rarity tier = ladderRarity(grade);
    // Universal and Admin use Apex for most effects. Keep the actual rarity
    // for exceptions like eggs, reflection, and the final Admin multiplier.
    const bool rift = scaling == StatScaling::Rift;
    const double rung = rift ? riftScale(tier) : petalStatScale(tier);
    const double strength = grade == Rarity::Admin
                                ? rung * (kAdminStrengthBoost / kAdminCombatMultiplier)
                                : rung * strengthBoost(grade);
    const double heal = rift ? rung : petalHealScale(tier);
    const double mana = rift ? rung : petalManaScale(tier);

    PetalStats stats;
    stats.damage = petal.elementalDamage.value_or(petal.damage) * strength;
    stats.health = petal.health * strength;
    stats.armorReduction = petal.armorReduction * rung;
    stats.armorPerStack = petal.armorPerStack * rung;
    stats.petalArmor = petal.petalArmor * rung;
    stats.critDamage = petal.clawCritDamage * strength;
    stats.lifesteal = petal.lifesteal;
    stats.reloadMillis = petal.cooldownMillis;

    applyReflection(stats, petal, grade, strength);
    applyDurabilityAndReload(stats, petal, tier);

    stats.bodyDamage = petal.bodyDamage * strength;
    stats.poisonPerSecond = petal.poisonPerSecond * strength;
    stats.poisonDurationMillis = petal.poisonDurationMillis;
    // Flat, as florr's privet tooltip is: one constant at every tier.
    stats.extraPoisonMillis = petal.extraPoisonMillis;
    stats.noHealDurationMillis = petal.noHealDurationMillis;
    stats.burrowMillis = petal.burrowMillis;

    stats.heal = petal.burstHeal * heal;
    stats.healChargeMillis = petal.burstHealChargeMillis;
    stats.passiveHealPerSecond = petal.passiveHeal * heal;
    stats.killHealPerSecond = petal.killHeal * heal;
    stats.killHealDurationMillis = petal.killHealDurationMillis;

    stats.maxMana = petal.baseMaxMana * mana;
    stats.mana = petal.burstMana * mana;
    stats.manaChargeMillis = petal.burstManaChargeMillis;
    stats.passiveManaPerSecond = petal.passiveMana * mana;
    stats.requiredMana = petal.requiredMana * (petal.manaCostGrowth > 0.0 && !rift
                                                   ? std::pow(petal.manaCostGrowth, ladderIndex(tier))
                                                   : mana);
    stats.petManaCost = petal.petManaCost * mana;
    if (!rift) {
        stats.requiredMana *= petalManaCostScale(tier);
        // The wand pays per squad, not per reload, and keeps the plain ladder.
        if (!petal.petMobRandom) stats.petManaCost *= petalManaCostScale(tier);
    }

    applyUtility(stats, petal, tier, heal);
    splitSlotStats(stats, petal, grade);
    applyFlowerModifiers(stats, petal, tier);
    applyPetalOverrides(stats, petal, tier, rung);
    applyRarityBuffs(stats, petal, grade);
    // Apply this last so it also boosts flat stats and per-petal overrides.
    if (grade == Rarity::Admin) applyAdminBoost(stats, petal);
    return stats;
}

} // namespace flix
