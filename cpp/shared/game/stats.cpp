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
    if (petal.id == "yggdrasil") {
        stats.damage = 1.0;
        stats.health = 1.0;
        stats.reloadMillis = 512000.0 / std::pow(2.0, rarityIndex(tier));
    } else if (petal.id == "glitch_lightning") {
        stats.health = 10.0;
    } else if (petal.id == "bubble" || petal.id == "magic_bubble") {
        stats.reloadMillis *= std::pow(petal.id == "bubble" ? 0.85 : 0.75, rarityIndex(tier));
        stats.reloadMillis = std::max(50.0, stats.reloadMillis);
    } else if (petalWardsHits(petal)) {
        stats.reloadMillis *= std::pow(0.7, std::min(rarityIndex(tier), 8));
    } else if (petalSpentOnHit(petal)) {
        stats.reloadMillis *= std::pow(0.7, std::min(rarityIndex(tier), 8));
        stats.health = petal.health;
    } else if (petalBurrows(petal)) {
        stats.reloadMillis =
            kShovelReloadMillis - kShovelReloadStepMillis * std::min(rarityIndex(tier), 8);
    }
}

// Apply the utility.
// Time O(bytes), space O(1).
void applyUtility(PetalStats& stats, const PetalConfig& petal, Rarity tier, double heal) {
    stats.knockback = petal.knockback;
    if (petal.id == "jelly") {
        static constexpr std::array<double, kLadderRarityCount> kJellyKnockback = {
            10.5, 35.0, 70.0, 175.0, 350.0, 1260.0, 7000.0, 17500.0, 35000.0, 70000.0,
        };
        stats.knockback = kJellyKnockback[static_cast<std::size_t>(rarityIndex(tier))];
    }
    if (petalSoaksLightning(petal)) stats.flowerKnockback = 0.3 * (rarityIndex(tier) + 1);
    if (petalConvertsOverheal(petal)) stats.overhealShield = 0.05 * (rarityIndex(tier) + 1);
    const double basilBonus = 0.2 + 0.05 * rarityIndex(tier);
    if (petalBoostsHealing(petal)) stats.healBonus = basilBonus;
    if (petal.id == "magic_basil") stats.manaRestoreBonus = basilBonus;
    if (petalCutsReload(petal)) stats.reloadCut = 0.025 * (rarityIndex(tier) + 1);
    if (petalResistsCollisions(petal))
        stats.collisionResist = 1.0 - std::pow(0.91, rarityIndex(tier) + 1);
    if (petalDelaysDeath(petal)) {
        stats.undeadMillis = 1500.0 * std::pow(1.4, rarityIndex(tier));
        stats.unrevivableMillis = 30000.0;
        stats.undeadBodyDamageCut = 0.75;
    }
    stats.shield = petal.burstShield * heal;
    stats.slowFactor = petal.slowFactor;
    stats.slowDurationMillis = petal.slowDurationMillis;
    if (petal.id == "pincer" || petal.id == "honey") {
        stats.slowDurationMillis = petal.slowDurationMillis * (1.0 + rarityIndex(tier) * 0.375);
    }
    stats.webRadius = petal.webRadius * (1.0 + (rarityIndex(tier) / 8.0) * 1.2);
    stats.spongeDamageDurationMillis = petal.spongeDamageDurationMillis * (1.0 + rarityIndex(tier));
    stats.attractionForce = petal.attractionForce;
    stats.radius = petal.size * kPetalRadiusPerSize;
    if (petal.id == kWaxPetalId || petal.id == kMoonPetalId) {
        stats.radius = kLoosePetalRadiusPerTier * (rarityIndex(tier) + 1);
    }
    stats.size = petal.size;
    stats.visualScale = petal.visualScale;
    stats.damageIntervalMillis = petal.damageIntervalMillis;
}

// Count the pieces in a petal.
// Time O(rarityCounts), space O(1).
int pieceCount(const PetalConfig& petal, Rarity grade) {
    const Rarity tier = ladderRarity(grade);
    const auto index = static_cast<std::size_t>(rarityIndex(tier));
    static constexpr std::array<int, kLadderRarityCount> light = {1, 2, 2, 3, 3, 5, 5, 5, 5, 5};
    static constexpr std::array<int, kLadderRarityCount> pollen = {1, 1, 1, 2, 3, 3, 3, 3, 3, 3};
    static constexpr std::array<int, kLadderRarityCount> stinger = {1, 1, 1, 1, 1, 3, 5, 5, 5, 7};

    int count = petal.count;
    if (petal.id == "light" || petal.id == "glitch_light") count = light[index];
    if (petal.id == "pollen") count = pollen[index];
    if (petal.id == "stinger" || petal.id == "blood_stinger") count = stinger[index];
    if (tier == Rarity::Apex && isEggPetalId(petal.id)) count = apexEggCountFor(grade);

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
    if (petalSharesFlowerDamage(petal)) stats.modifiers.maxHealth = 1.0 + 0.1 * (rarityIndex(tier) + 1);
    stats.modifiers.speed = scaledMultiplier(petal.modifiers.speed, modifier);
    stats.modifiers.rotationSpeed = scaledMultiplier(petal.modifiers.rotationSpeed, modifier);
    stats.modifiers.playerRadius = scaledMultiplier(petal.modifiers.playerRadius, modifier);
    stats.modifiers.damage = scaledMultiplier(petal.modifiers.damage, modifier);
    stats.modifiers.aggroRange = petalAggroRangeScale(petal.modifiers.aggroRange, tier);
    stats.modifiers.attackRange = petalAttackRange(petal.modifiers.attackRange, tier, petal.minRarity);
    stats.modifiers.luck = petal.modifiers.luck * modifier;
    stats.modifiers.magnetism = petal.modifiers.magnetism * modifier;
    stats.modifiers.aggroRadius = petal.modifiers.aggroRadius * modifier;
    stats.modifiers.petalAttractionRadius = petal.modifiers.petalAttractionRadius * modifier;
    stats.modifiers.poisonArmor = petal.modifiers.poisonArmor * modifier;
    stats.modifiers.evasion = petalEvasionScale(petal.modifiers.evasion, tier);
}

// Apply the petal overrides.
// Time O(1), space O(1).
void applyPetalOverrides(PetalStats& stats, const PetalConfig& petal, Rarity tier, double stat) {
    const std::size_t ti = static_cast<std::size_t>(rarityIndex(tier));
    if (petal.id == "clover") {
        static constexpr std::array<double, kLadderRarityCount> values = {
            0.08, 0.12, 0.17, 0.24, 0.35, 0.5, 0.72, 1.04, 1.5, 2.0,
        };
        stats.modifiers.luck = values[ti];
    } else if (petal.id == "faster") {
        static constexpr std::array<double, kLadderRarityCount> values = {
            1.1, 1.2, 1.3, 1.4, 1.6, 1.8, 2.1, 2.7, 3.5, 4.5,
        };
        stats.modifiers.rotationSpeed = values[ti];
    } else if (petal.id == "powder") {
        static constexpr std::array<double, kLadderRarityCount> values = {
            1.1, 1.1, 1.4, 1.6, 1.8, 2.0, 2.2, 2.4, 2.6, 2.8,
        };
        stats.modifiers.speed = values[ti];
    } else if (petal.id == "stardust") {
        static constexpr std::array<double, kLadderRarityCount> values = {
            1.1, 1.1, 1.4, 1.6, 1.8, 2.0, 2.2, 2.4, 2.6, 2.8,
        };
        stats.modifiers.speed = values[ti];
    } else if (petal.id == "soil") {
        static constexpr std::array<double, kLadderRarityCount> speed = {
            0.95, 0.95, 0.9, 0.85, 0.8, 0.75, 0.7, 0.65, 0.6, 0.6,
        };
        static constexpr std::array<double, kLadderRarityCount> radius = {
            1.05, 1.05, 1.1, 1.2, 1.3, 1.4, 1.5, 1.6, 1.7, 1.8,
        };
        stats.modifiers.speed = speed[ti];
        stats.modifiers.playerRadius = radius[ti];
    } else if (petal.id == "air") {
        static constexpr std::array<double, kLadderRarityCount> values = {
            1.1, 1.2, 1.6, 1.8, 2.0, 2.2, 2.4, 2.6, 2.8, 3.0,
        };
        stats.modifiers.playerRadius = values[ti];
    } else if (petal.id == "lotus") {
        stats.modifiers.poisonArmor = 5.0 * stat;
    } else if (petal.id == "lentil") {
        static constexpr std::array<double, kLadderRarityCount> radius = {
            20, 29, 38, 47, 56, 64, 73, 82, 91, 100,
        };
        static constexpr std::array<double, kLadderRarityCount> force = {
            2000, 2889, 3778, 4667, 5556, 6444, 7333, 8222, 9111, 10000,
        };
        stats.modifiers.petalAttractionRadius = radius[ti];
        stats.attractionForce = force[ti];
    }
    if (petal.id == "antennae" && rarityIndex(tier) >= rarityIndex(Rarity::Rare)) {
        stats.cameraZoom = 1.0 / antennaeVisionRangeScale(tier);
    }
}

// Apply the rarity buffs.
// Time O(buffs), space O(1).
void applyRarityBuffs(PetalStats& stats, const PetalConfig& petal, Rarity grade) {
    if (petalBurrows(petal) && rarityIndex(grade) < rarityIndex(Rarity::Apex)) {
        stats.minReloadMillis = stats.burrowMillis + kShovelSurfaceMillis;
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
    if (petal.id == "lentil") mods.petalAttractionRadius = kWorldSize * 0.2;
    if (petal.id == "sparkle") {
        constexpr double sparklePower = 0x1p64; // Exactly 2^64 in double precision.
        stats.damage = sparklePower;
        stats.health = sparklePower;
        stats.petalArmor = sparklePower;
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
    stats.radius = scaledSize * kMobBaseRadius;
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
