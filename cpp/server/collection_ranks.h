#pragma once
// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/db.h"
#include "server/systems/loot.h"
#include "shared/game/collection.h"
#include "shared/game/daily_reward.h"
#include "shared/game/kill_coins.h"
#include <cmath>
namespace flix {

/// Relative frequency of a mob at the first tier that can supply a drop.
inline double mobSourceWeight(const MobConfig& mob, int tier) {
    const double weight = mob.replacesMobs() ? mob.replaceChance[tier] : mob.spawnWeight;
    return std::clamp(weight, 0.000001, 1.0) / std::pow(3.0, tier);
}

// An acquisition-difficulty INDEX, not a literal drop probability. Prefer
// the easiest source, with minimum mob tier, spawn/replacement weight, drop
// chance, and quantity all contributing. Special/conversion-only forms are
// handled separately instead of pretending they have ordinary mob drops.
// Get the collection base ranks.
// Time O(n^3), space O(1).
inline std::vector<int> collectionBaseRanks(const ContentRegistry& content, const DropTables& drops) {
    std::vector<double> availability(content.petalCount(), 0);
    for (std::uint16_t mob = 0; mob < content.mobCount(); ++mob) {
        const auto& m = content.mob(mob);
        if (m.npc.service != NpcService::None || m.creation) continue;
        const double weight = mobSourceWeight(m, ladderIndex(m.minRarity));
        for (const auto& row : drops.forMob(mob)) {
            const double chance = weight * std::clamp(row.probability, 0.0, 1.0) *
                                  std::max(1.0, (row.minCount + row.maxCount) * .5);
            if (row.kind == DropTables::Kind::Petal && row.petalIndex < availability.size())
                availability[row.petalIndex] = std::max(availability[row.petalIndex], chance);
            else if (row.kind == DropTables::Kind::RandomPetal && !drops.droppablePetals().empty())
                for (const auto index : drops.droppablePetals())
                    availability[index] =
                        std::max(availability[index], chance / drops.droppablePetals().size());
            else if (row.kind == DropTables::Kind::ElementalStick && !drops.elementalSticks().empty())
                for (const auto index : drops.elementalSticks())
                    availability[index] =
                        std::max(availability[index], chance / drops.elementalSticks().size());
        }
    }
    std::vector<int> result(content.petalCount(), 100);
    for (std::uint16_t i = 0; i < result.size(); ++i) {
        const auto& p = content.petal(i);
        if (availability[i] > 0)
            result[i] =
                std::clamp(int(std::lround(1 - 19.8 * std::log10(std::min(1.0, availability[i])))) +
                               ladderIndex(p.minRarity) * 3,
                           1, 100);
        if (p.id == "basic") result[i] = 1;
    }
    for (std::uint16_t i = 0; i < result.size(); ++i) {
        const auto source = content.magicSourceOf(i);
        if (source != kInvalidIndex) result[i] = std::min(100, result[source] + 12);
    }
    return result;
}
// Calculate the collection unit score.
// Time O(1), space O(1).
inline double collectionUnitScore(const ContentRegistry& content, const std::vector<int>& ranks,
                                  std::uint16_t index, Rarity rarity) {
    if (index >= ranks.size() || rarityIndex(rarity) >= kRarityCount ||
        content.petal(index).isAdminPetal)
        return 0;
    return ranks[index] * kCollectionMultipliers[rarityIndex(rarity)];
}
// Calculate the collection record score.
// Time O(n^3 + T), space O(bytes + S) (including tryParseRarity() and petalIndex()).
inline double collectionRecordScore(const ContentRegistry& content, const std::vector<int>& ranks,
                                    const PlayerRecord& record) {
    double score = 0;
    // Walk only sparse owned entries; presets are references, not ownership.
    for (const auto& tier : record.inventory.keys()) {
        Rarity rarity;
        if (!tryParseRarity(tier, rarity)) continue;
        const auto& items = record.inventory[tier];
        for (const auto& key : items.keys())
            if (key.compare(0, 6, "petal_") == 0) {
                const auto index = content.petalIndex(key.substr(6));
                score += collectionUnitScore(content, ranks, index, rarity) *
                         PlayerRecord::stackCount(items[key]);
            }
    }
    for (const auto& slot : record.loadout)
        if (slot && slot->type == "petal")
            score +=
                collectionUnitScore(content, ranks, content.petalIndex(slot->petalType), slot->rarity);
    return score;
}

/// The petals the daily streak's roll may name (shared/game/daily_reward.h):
/// what a `random` drop row may give -- no admin petal, magic form, cutter or
/// petal with a rule of its own -- that is also no harder to come by than
/// kDailyRewardMaxRank on the scale above.
/// Get the daily reward pool.
/// Time O(n^3), space O(1).
inline DailyRewardPool dailyRewardPool(const ContentRegistry& content, const DropTables& drops) {
    const std::vector<int> ranks = collectionBaseRanks(content, drops);
    DailyRewardPool pool(content.petalCount(), false);
    for (const std::uint16_t index : drops.droppablePetals()) {
        if (index < pool.size() && index < ranks.size() && !content.petal(index).isAdminPetal &&
            ranks[index] <= kDailyRewardMaxRank) {
            pool[index] = true;
        }
    }
    return pool;
}

/// Count every mob that drops a petal. A random row favours no particular
/// petal, and elemental sticks have their own source, so only named rows count.
inline KillCoinPool buildKillCoinPool(const DropTables& drops) {
    const auto& data = content();
    // Keep even a sellable petal with no named drop in the draw. Its starting
    // weight is one hundredth of a guaranteed drop from an ordinary common mob.
    constexpr double kBaseWeight = 0.01;
    std::vector<double> weights(data.filePetalCount(), kBaseWeight);
    for (std::uint16_t mob = 0; mob < data.fileMobCount(); ++mob) {
        const auto& config = data.mob(mob);
        if (config.npc.present) continue;
        const auto addDrop = [&](const DropTables::Entry& row) {
            if (row.kind != DropTables::Kind::Petal || row.petalIndex >= weights.size()) return;
            const int tier = std::max(ladderIndex(config.minRarity), ladderIndex(row.minMobRarity));
            if (tier > ladderIndex(row.maxMobRarity)) return;
            weights[row.petalIndex] += mobSourceWeight(config, tier) * row.probability;
        };
        // The merged table includes generated eggs and counts each regular
        // petal once per mob. Bonus drops have independent chances.
        for (const auto& row : drops.guaranteedForMob(mob)) addDrop(row);
        for (const auto& row : drops.bonusForMob(mob)) addDrop(row);
    }

    KillCoinPool pool;
    for (const auto index : data.petalDisplayOrder()) {
        if (!petalSellable(index)) continue;
        for (int tier = 0; tier < kLadderRarityCount; ++tier) {
            if (!petalComesAt(data.petal(index), static_cast<Rarity>(tier))) continue;
            auto& candidates = pool[static_cast<std::size_t>(tier)];
            const double total = candidates.empty() ? 0.0 : candidates.back().cumulativeWeight;
            candidates.push_back({index, total + weights[index]});
        }
    }
    return pool;
}

}
