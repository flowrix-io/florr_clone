#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

#include "shared/game/constants.h"
#include "shared/game/gambling_petals.h"
#include "shared/game/rarity.h"

namespace flix {

// A single set of actions, shared by the selected events. An empty effect
// neither joins the spawn/break queues nor asks for a contact test.
struct PetalEffect {
    enum class Lightning : std::uint8_t { None, Nearest, All };
    Lightning lightning = Lightning::None;
    bool onSpawn = false;
    bool requireAttackOnSpawn = false;
    bool onCollision = false;
    bool consumeOnCollision = false;
    bool onBreak = false;
    double intervalMs = 0;
    double blastDamage = 0;
    double heal = 0;       // Negative values use the healing curve as a cost.
    double shield = 0;
    double selfDamage = 0; // Coalesced nonlethal hit, once per player per tick.
};

// Resolved once for built-in content. Keep switches and numeric parameters
// directly accessible without looking up strings or allocating during a tick.
struct PetalMechanics {
    bool splitOnClick = false;
    bool looseBody = false;
    bool anchorRing = false;
    bool ignoreGoldenLeaf = false;  ///< golden leaves on its bar do not cut its reload
    bool ignorePetalHealth = false; ///< the Petal Health talent does not reach it
    bool latchOntoMobs = false;
    bool shoveMobs = false;
    bool mimicLeft = false;
    bool bounceShots = false;
    bool soakLightning = false;
    bool shareFlowerDamage = false;
    bool spentOnHit = false;
    bool cycleRingSpin = false;
    bool invertCpp = false;
    bool divideMobs = false;
    bool compass = false;
    bool glitchCompass = false;
    bool controlPets = false;
    bool disguise = false;
    bool sacrifice = false;
    bool lendBasic = false;
    bool soakOwnerDamage = false;
    bool petsFight = false; ///< its summons fight other players' as egg pets do
    bool keepOnHatch = false;
    bool ricochet = false;
    bool additiveSpeed = false;
    bool adminInfiniteMana = false;
    bool rarityShove = false;
    bool randomForm = false;
    bool unrestrictedZoom = false;
    bool bestCopyOnly = false;
    bool aimPop = false;
    ReloadRoll reloadRoll = ReloadRoll::None;
    std::uint8_t charges = 0;
    std::uint16_t mimickedAs = kInvalidIndex;
    std::uint16_t contactSummon = kInvalidIndex;
    std::uint16_t dungeonOnEquip = kInvalidIndex; ///< entrance mob
    int summonCount = 1;
    double corruptChance = 0;

    double wardHitScale = 1;
    double slamIntervalMs = 0;
    double slamDamageScale = 1;
    double chargePerMs = 0;
    double maxCharge = 0;
    double chargeWindowMs = 0;
    double wornStrikeIntervalMs = 0;
    int manaStrikeTargets = 0;
    double manaStrikeFraction = 0;
    double damagePerMana = 0;
    double damagePerManaGrowth = 1;

    double throwSpeed = 0;
    double throwFriction = 0;
    double throwDistance = 0;
    double recallGlideMs = 0;
    double lungeReach = 0;
    double lungeRate = 0;
    double puffRadiusPerSize = 0;
    double puffLifetimeMs = 0;
    double popDistance = 0;
    double armDelayMs = 0;
    double armReductionMs = 0;
    double reviveRadius = 0;
    double evasion = 0;
    double auraRadius = 0;
    double auraRadiusPerTier = 0;
    double auraIntervalMs = 0;
    double lureRadius = 0;
    double lureRadiusPerTier = 0;

    double growthStepMs = 0;
    double maxGrowth = 1;
    double shotDamageScale = 1;
    double aloneDamageScale = 1;
    double damagePerCopy = 0;
    double critChance = 0;
    double critChancePerLuck = 0;
    double critMultiplier = 1;

    double damageGrowth(double ageMs) const {
        if (growthStepMs <= 0 || ageMs <= 0) return 1;
        return std::min(maxGrowth, 1.0 + std::floor(ageMs / growthStepMs));
    }
    double strikeDamagePerMana(Rarity grade) const {
        return damagePerMana * std::pow(damagePerManaGrowth, ladderIndex(grade));
    }
    int initialCharges(Rarity grade) const {
        return charges * (grade == Rarity::Admin ? 3 : 1);
    }
    double popDelay(Rarity grade) const {
        if (armDelayMs <= 0) return 0;
        return std::max(net::kTickMillis, armDelayMs - armReductionMs * rarityIndex(grade));
    }
    double auraReach(Rarity grade) const {
        return auraRadius + ladderIndex(grade) * auraRadiusPerTier;
    }
    double copyMultiplier(int equipped) const {
        return 1.0 + damagePerCopy * std::max(0, equipped - 1);
    }
};

// Used only while building the registry's cached stat rows.
struct PetalScaling {
    bool flatDamage = false;
    bool poisonArmorByStrength = false;
    Rarity reloadCapTier = Rarity::Apex;
    double reloadBaseMs = 0;
    double reloadFactor = 1;
    double reloadStepMs = 0;
    double minReloadMs = 0;
    double surfaceMs = 0;
    double radiusPerTier = 0;
    double slowDurationGrowth = 0;
    double flowerKnockbackPerTier = 0;
    double overhealShieldPerTier = 0;
    double healBonus = 0;
    double healBonusPerTier = 0;
    double manaRestoreBonus = 0;
    double manaRestoreBonusPerTier = 0;
    double reloadCutPerTier = 0;
    double collisionResistPerTier = 0;
    double undeadMs = 0;
    double undeadGrowth = 1;
    double unrevivableMs = 0;
    double undeadBodyDamageCut = 0;
    double maxHealthPerTier = 0;
    double adminAttractionWorldFraction = 0;
    double adminPower = 0;
};

struct PetalStats;
struct PetalModifiers;

// Each column writes one stat OR one flower modifier. A null tier keeps
// the normal calculation. Only petals with explicit columns store arrays.
struct PetalStatCurve {
    double PetalStats::*stat = nullptr;
    double PetalModifiers::*modifier = nullptr;
    std::array<std::optional<double>, kLadderRarityCount> values{};
};

} // namespace flix
