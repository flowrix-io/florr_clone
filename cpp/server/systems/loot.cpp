// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/systems/loot.h"
#include "shared/ecs/components/digger.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"
#include "shared/ecs/predicates.h"
#include "shared/ecs/prefabs/drop.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <unordered_set>

#include "server/loot_eligibility.h"
#include "shared/core/json.h"

namespace flix {

// ---------------------------------------------------------------------------
// DropTables
// ---------------------------------------------------------------------------

// Check whether the connection leads to the requested server.
// Time O(1), space O(1).
bool DropTables::linkedTo(const ContentRegistry& content) const {
    return loaded_ && content_ == &content && contentHash_ == content.contentHash() &&
           creationRevision_ == content.creationRevision();
}

// Load the drop tables.
// Time O(n^3 + T), space O(bytes + keys * entries + S) (amortized).
bool DropTables::load(const ContentRegistry& content, const std::string& path, std::string& errorOut) {
    Json root;
    std::string parseError;
    if (!Json::parseFile(path, root, parseError)) {
        errorOut = path + ": " + parseError;
        return false;
    }
    if (!root.isObject()) {
        errorOut = path + ": top level is not an object";
        return false;
    }

    std::vector<SourceEntry> loaded;
    std::vector<std::pair<std::string, double>> chances;
    for (const std::string& mobId : root.keys()) {
        if (isCustomId(mobId)) {
            errorOut = path + ": reserved mob id '" + mobId + "'";
            return false;
        }
        const Json& table = root[mobId];
        if (!table.isObject() || !table["drops"].isArray()) {
            errorOut = path + ": table for '" + mobId + "' must contain a drops array";
            return false;
        }
        if (table.contains("fullRarityChance")) {
            if (!table["fullRarityChance"].isNumber()) {
                errorOut = path + ": fullRarityChance for '" + mobId + "' must be a number";
                return false;
            }
            chances.emplace_back(mobId, clamp(table["fullRarityChance"].asDouble(), 0.0, 1.0));
        }

        for (const Json& entry : table["drops"].items()) {
            if (!entry.isObject()) {
                errorOut = path + ": a drop for '" + mobId + "' is not an object";
                return false;
            }
            const std::string type = entry["type"].asString();
            const std::string itemId = entry["itemType"].asString();
            if (isCustomId(itemId)) {
                errorOut = path + ": reserved drop id '" + itemId + "'";
                return false;
            }
            const std::string rarity = entry["rarity"].asString();
            if (itemId.empty() || rarity.empty() || !entry["probability"].isNumber()) {
                errorOut =
                    path + ": a drop for '" + mobId + "' is missing itemType, rarity, or probability";
                return false;
            }

            // Ladder tiers only: nothing drops universal, so a table naming
            // it is refused like any other unknown tier.
            int rarityOffset = -1;
            for (int i = 0; i < kLadderRarityCount; ++i) {
                if (rarity == kRarityNames[static_cast<std::size_t>(i)]) {
                    rarityOffset = i;
                    break;
                }
            }
            if (rarityOffset < 0) {
                errorOut = path + ": drop '" + itemId + "' for '" + mobId + "' has an unknown rarity";
                return false;
            }

            // Mobs do not drop consumables: a `consumable` row is not part of
            // the mob's table at all.
            if (type == "consumable") continue;

            SourceEntry source;
            source.mobId = mobId;
            source.petalId = itemId;
            // Anything else is a petal, which is how the reference reads the
            // field. Every row is kept whatever its kind: the row list is what
            // the mob HAS, and above common a mob leaves one of everything it
            // has.
            source.kind = itemId == "random"                ? Kind::RandomPetal
                          : itemId == kElementalStickDropId ? Kind::ElementalStick
                                                            : Kind::Petal;
            source.rarityOffset = rarityOffset;
            source.probability = clamp(entry["probability"].asDouble(), 0.0, 1.0);
            source.minCount = std::max(1, entry["minQuantity"].asInt(1));
            source.maxCount = std::max(source.minCount, entry["maxQuantity"].asInt(source.minCount));
            source.bonus = entry["bonus"].asBool(false);
            if (entry.contains("universalProbability")) {
                const Json& chance = entry["universalProbability"];
                if (!source.bonus || !chance.isNumber() || !std::isfinite(chance.asDouble()) ||
                    chance.asDouble() < 0.0 || chance.asDouble() > 1.0) {
                    errorOut =
                        path + ": drop '" + itemId + "' has an invalid Universal bonus probability";
                    return false;
                }
                source.universalProbability = chance.asDouble();
            }
            if (entry.contains("minMobRarity") &&
                (!entry["minMobRarity"].isString() ||
                 !tryParseRarity(entry["minMobRarity"].asString(), source.minMobRarity) ||
                 rarityIndex(source.minMobRarity) >= kLadderRarityCount)) {
                errorOut = path + ": drop '" + itemId + "' has an invalid minimum mob rarity";
                return false;
            }
            if (entry.contains("sameTier") && (!source.bonus || !entry["sameTier"].isBool())) {
                errorOut = path + ": drop '" + itemId + "' has invalid bonus rarity options";
                return false;
            }
            source.sameTier = entry["sameTier"].asBool(false);
            if (entry.contains("maxMobRarity") &&
                (!source.bonus || !entry["maxMobRarity"].isString() ||
                 !tryParseRarity(entry["maxMobRarity"].asString(), source.maxMobRarity) ||
                 rarityIndex(source.maxMobRarity) >= kLadderRarityCount ||
                 rarityIndex(source.maxMobRarity) < rarityIndex(source.minMobRarity))) {
                errorOut = path + ": drop '" + itemId + "' has an invalid maximum mob rarity";
                return false;
            }
            if (entry.contains("fixedRarity") &&
                (!source.bonus || source.sameTier || !entry["fixedRarity"].isBool())) {
                errorOut = path + ": drop '" + itemId + "' has invalid fixed rarity options";
                return false;
            }
            source.fixedRarity = entry["fixedRarity"].asBool(false);
            loaded.push_back(std::move(source));
        }
    }

    source_ = std::move(loaded);
    sourceDropChance_ = std::move(chances);
    loaded_ = true;
    content_ = nullptr;
    contentHash_ = 0;
    resolve(content);
    errorOut.clear();
    return true;
}

// Load the default.
// Time O(bytes + T), space O(bytes + S) (including load() and resolve()).
void DropTables::loadDefault(const ContentRegistry& content) {
    // Relative to the working directory. From a build directory the first is
    // the staged copy; from the repository root it is the source, and so are
    // the other two from cpp/ and from cpp/build.
    static constexpr const char* kCandidates[] = {
        "data/mob_drops.json",
        "../data/mob_drops.json",
        "../../data/mob_drops.json",
    };

    for (const char* candidate : kCandidates) {
        std::ifstream probe(candidate, std::ios::binary);
        if (!probe) continue;
        std::string ignored;
        if (load(content, candidate, ignored)) return;
    }

    // A standalone system test can have no data directory at all. Mark the
    // attempt so the steady-state tick does not repeatedly hit the filesystem.
    loaded_ = true;
    resolve(content);
}

// Link the drop tables.
// Time O(T), space O(S) (including loadDefault() and resolve()).
void DropTables::link(const ContentRegistry& content) {
    if (!loaded_) loadDefault(content);
    if (linkedTo(content)) return;
    resolve(content);
}

// Resolve the drop tables.
// Time O(n^3 + T), space O(entries + bytes + S) (amortized).
void DropTables::resolve(const ContentRegistry& content) {
    content_ = &content;
    contentHash_ = content.contentHash();
    creationRevision_ = content.creationRevision();

    byMob_.assign(content.mobCount(), std::vector<Entry>{});
    bonusByMob_.assign(content.mobCount(), std::vector<Entry>{});
    randomByMob_.clear();
    unresolved_.clear();
    dropChance_.assign(content.mobCount(), 1.0);
    for (const auto& [mobId, chance] : sourceDropChance_) {
        const std::uint16_t mobIndex = content.mobIndex(mobId);
        if (mobIndex != kInvalidIndex && mobIndex < dropChance_.size()) dropChance_[mobIndex] = chance;
    }

    for (const SourceEntry& source : source_) {
        const std::uint16_t mobIndex = content.mobIndex(source.mobId);
        if (mobIndex == kInvalidIndex || mobIndex >= byMob_.size()) {
            unresolved_.push_back(std::string("mob '") + source.mobId +
                                  "' has a drop table but no config");
            continue;
        }

        Entry resolved;
        // A row whose item this build cannot hand out -- an id the petal
        // registry does not know -- still belongs in the table: on
        // a common mob it is an independent roll and above one it is a
        // guaranteed drop. Only the payout is missing, and kNoPetal is already
        // what spawnDrop treats as "nothing". (The `random` sentinel keeps
        // kNoPetal here too, as does `elemental_stick`; both are resolved
        // per copy in awardDeaths.)
        resolved.kind = source.kind;
        if (source.kind == Kind::RandomPetal) {
            resolved.randomMob = mobIndex;
            randomByMob_.try_emplace(mobIndex);
        }
        resolved.petalIndex =
            source.kind == Kind::Petal ? content.petalIndex(source.petalId) : kNoPetal;
        if (!mobAllowsDropRow(content, source.mobId, resolved.petalIndex)) continue;
        resolved.rarityOffset = source.rarityOffset;
        resolved.probability = source.probability;
        resolved.minCount = source.minCount;
        resolved.maxCount = source.maxCount;
        resolved.bonus = source.bonus;
        resolved.minMobRarity = source.minMobRarity;
        resolved.maxMobRarity = source.maxMobRarity;
        resolved.sameTier = source.sameTier;
        resolved.fixedRarity = source.fixedRarity;
        resolved.universalProbability = source.universalProbability;
        // A bonus row is no part of the mob's table: not a common mob's
        // independent rolls, not a row the featured draw weighs.
        (source.bonus ? bonusByMob_ : byMob_)[mobIndex].push_back(resolved);
    }

    // The skin-studio designs' own tables (ContentRegistry::putCreationMob):
    // mob_drops.json rows written in the studio, already held to the file's
    // rules (sanitizeCreationStats), graded by the mob's tier like any
    // authored row. Only a petal a mob may drop at all, or a petal design not
    // deleted, is honoured -- or the file's `random` and `elemental_stick`
    // sentinels; a design naming an admin petal, a magic form or an id this
    // build lacks simply has one row fewer.
    for (std::size_t i = content.fileMobCount(); i < content.mobCount(); ++i) {
        const MobConfig& mob = content.mob(static_cast<std::uint16_t>(i));
        if (!mob.creation) continue;
        for (const CreationDrop& drop : mob.creationDrops) {
            if (!(drop.chance > 0.0)) continue;
            Entry row;
            row.kind = drop.petal == "random"                ? Kind::RandomPetal
                       : drop.petal == kElementalStickDropId ? Kind::ElementalStick
                                                             : Kind::Petal;
            if (row.kind == Kind::Petal) {
                row.petalIndex = content.petalIndex(drop.petal);
                if (!petalIsDesignDrop(content, row.petalIndex)) continue;
            }
            row.rarityOffset = std::min(rarityIndex(drop.rarity), kLadderRarityCount - 1);
            row.probability = std::clamp(drop.chance, 0.0, 1.0);
            row.minCount = std::clamp(drop.minQuantity, 1, kMaxCreationDropQuantity);
            row.maxCount = std::clamp(drop.maxQuantity, row.minCount, kMaxCreationDropQuantity);
            row.bonus = drop.bonus;
            row.minMobRarity = drop.minMobRarity;
            if (drop.bonus) {
                row.maxMobRarity = drop.maxMobRarity;
                row.sameTier = drop.sameTier;
                row.fixedRarity = drop.fixedRarity && !drop.sameTier;
            }
            (row.bonus ? bonusByMob_ : byMob_)[i].push_back(row);
        }
    }

    // Give each eligible mob one roll for its own egg. Reuse an authored
    // Common row if present, without touching another mob's egg rewards.
    for (std::size_t i = 0; i < content.mobCount(); ++i) {
        const MobConfig& mob = content.mob(static_cast<std::uint16_t>(i));
        const std::uint16_t egg = mobEggPetal(content, mob);
        if (egg == kInvalidIndex) continue;
        auto& rows = byMob_[i];
        // Check the entry against the requested kind and petal index.
        // Callback time O(1), space O(1).
        auto existing = std::find_if(rows.begin(), rows.end(), [&](const Entry& row) {
            return row.kind == Kind::Petal && row.petalIndex == egg &&
                   row.rarityOffset == rarityIndex(Rarity::Common);
        });
        if (existing == rows.end()) {
            existing = rows.emplace(rows.begin());
            existing->petalIndex = egg;
        }
        existing->mobEgg = true;
        existing->probability = mobEggDropChance(mob);
    }

    // Above Common every authored row pays out, so the habit of giving one
    // petal two lines -- a common rose beside an uncommon one -- would leave
    // two roses on the ground per kill. They are one drop TYPE, so they fold
    // into one row here, once, rather than per corpse. Built after the egg
    // pass above so a hand-authored egg row cannot come back as a second egg.
    // Cache each tier's eligible merge once. Filtering after a merge would
    // let a high-tier duplicate donate its weight/rarity to a low-tier row.
    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        auto& byMob = mergedByTier_[static_cast<std::size_t>(tier)];
        byMob.assign(byMob_.size(), std::vector<Entry>{});
        for (std::size_t i = 0; i < byMob_.size(); ++i) {
            std::vector<Entry>& merged = byMob[i];
            for (const Entry& row : byMob_[i]) {
                if (tier < rarityIndex(row.minMobRarity)) continue;
                // Only a NAMED petal can collide. The `random` sentinel and an
                // unknown id both resolve to kNoPetal, and folding those together
                // would merge two unrelated rows.
                Entry* into = nullptr;
                if (row.kind == Kind::Petal && row.petalIndex != kNoPetal) {
                    for (Entry& candidate : merged) {
                        if (candidate.kind == row.kind && candidate.petalIndex == row.petalIndex) {
                            into = &candidate;
                            break;
                        }
                    }
                }
                if (into == nullptr) {
                    merged.push_back(row);
                    continue;
                }
                // The chance either authored line would have fired, which is what
                // those two lines meant together before the merge.
                into->probability = 1.0 - (1.0 - into->probability) * (1.0 - row.probability);
                into->rarityOffset = std::max(into->rarityOffset, row.rarityOffset);
                into->minCount = std::max(into->minCount, row.minCount);
                into->maxCount = std::max(into->maxCount, row.maxCount);
            }
        }
    }

    // Only named drops from game mobs establish a source. In particular, a
    // studio design cannot unlock a petal for the rest of the game. Count
    // generated eggs and bonus rows, but never let random rows seed each other.
    struct Source {
        std::uint16_t first = kInvalidIndex;
        bool multiple = false;
    };
    std::vector<Source> sources(content.filePetalCount());
    for (std::uint16_t mob = 0; mob < content.fileMobCount(); ++mob) {
        const auto& config = content.mob(mob);
        if (config.npc.present) continue;
        const auto record = [&](const Entry& row) {
            if (row.kind != Kind::Petal || row.petalIndex >= sources.size()) return;
            if (config.minRarity > row.maxMobRarity) return;
            if (row.probability <= 0.0 &&
                (row.maxMobRarity < Rarity::Apex || row.universalProbability.value_or(0.0) <= 0.0))
                return;
            const auto& petal = content.petal(row.petalIndex);
            if (row.fixedRarity && !petalComesAt(petal, clampRarity(row.rarityOffset))) return;
            if (row.sameTier && !petalComesAt(petal, capDropRarity(row.maxMobRarity))) return;
            auto& source = sources[row.petalIndex];
            if (source.first == kInvalidIndex) source.first = mob;
            else if (source.first != mob) source.multiple = true;
        };
        for (const Entry& row : byMob_[mob]) record(row);
        for (const Entry& row : bonusByMob_[mob]) record(row);
    }

    named_.assign(sources.size(), false);
    for (std::size_t i = 0; i < sources.size(); ++i)
        named_[i] = sources[i].first != kInvalidIndex;

    // Build a separate pool only for mobs with a random row. Other users
    // (daily rewards and studio mobs) have no source of their own to exclude.
    droppable_.clear();
    for (const std::uint16_t index : content.petalDisplayOrder()) {
        if (index >= sources.size() || !petalIsMobLoot(content, index)) continue;
        const auto& source = sources[index];
        const auto obtainable = content.petal(index).obtainable;
        if (!obtainable.value_or(source.first != kInvalidIndex)) continue;
        droppable_.push_back(index);
        for (auto& [mob, pool] : randomByMob_) {
            if (obtainable.value_or(false) || source.multiple || source.first != mob)
                pool.push_back(index);
        }
    }

    // What an `elemental_stick` row may turn into. Taken from the whole
    // catalogue, not from droppable_: the sticks are ownSource precisely so
    // that a `random` row never names them.
    inPool_.assign(sources.size(), false);
    for (const std::uint16_t index : droppable_) {
        if (index < inPool_.size()) inPool_[index] = true;
    }

    elementalSticks_.clear();
    for (const std::uint16_t index : content.petalDisplayOrder()) {
        if (petalIsElementalStick(content.petal(index))) elementalSticks_.push_back(index);
    }
}

// Look up the entry for the mob.
// Time O(1), space O(1).
const std::vector<DropTables::Entry>& DropTables::forMob(std::uint16_t mobIndex) const {
    static const std::vector<Entry> kNothing;
    if (mobIndex >= byMob_.size()) return kNothing;
    return byMob_[mobIndex];
}

// Get the guaranteed for mob.
// Time O(1), space O(1).
const std::vector<DropTables::Entry>& DropTables::guaranteedForMob(std::uint16_t mobIndex,
                                                                   Rarity mobRarity) const {
    static const std::vector<Entry> kNothing;
    const auto& byMob = mergedByTier_[static_cast<std::size_t>(rarityIndex(ladderRarity(mobRarity)))];
    if (mobIndex >= byMob.size()) return kNothing;
    return byMob[mobIndex];
}

// Get the bonus for mob.
// Time O(1), space O(1).
const std::vector<DropTables::Entry>& DropTables::bonusForMob(std::uint16_t mobIndex) const {
    static const std::vector<Entry> kNothing;
    if (mobIndex >= bonusByMob_.size()) return kNothing;
    return bonusByMob_[mobIndex];
}

// Get the universal petals.
// Time O(items log items + entries * items), space O(log items).
std::vector<std::uint16_t> DropTables::universalPetals(std::uint16_t mobIndex) const {
    std::vector<std::uint16_t> pool;
    if (content_ == nullptr) return pool;
    // Add the next entry.
    // Callback time O(1), space O(1) (amortized).
    const auto add = [&](std::uint16_t petal) {
        if (petal >= content_->petalCount()) return;
        const PetalConfig& config = content_->petal(petal);
        if (!config.isAdminPetal && petalComesAt(config, Rarity::Eternal)) pool.push_back(petal);
    };
    // Process one row.
    // Callback time O(items), space O(1).
    const auto row = [&](const Entry& entry) {
        if (rarityIndex(entry.minMobRarity) > rarityIndex(Rarity::Apex) ||
            rarityIndex(entry.maxMobRarity) < rarityIndex(Rarity::Apex) ||
            (entry.bonus && entry.universalProbability.value_or(entry.probability) <= 0.0))
            return;
        if (entry.kind == Kind::RandomPetal) {
            for (const auto petal : droppablePetals(mobIndex))
                add(petal);
        } else if (entry.kind == Kind::ElementalStick) {
            for (const auto petal : elementalSticks_)
                add(petal);
        } else {
            add(entry.petalIndex);
        }
    };
    for (const Entry& entry : guaranteedForMob(mobIndex, Rarity::Apex))
        row(entry);
    for (const Entry& entry : bonusForMob(mobIndex))
        row(entry);
    std::sort(pool.begin(), pool.end());
    pool.erase(std::unique(pool.begin(), pool.end()), pool.end());
    return pool;
}

// Choose a random petal.
// Time O(petals) worst case, space O(1).
std::uint16_t DropTables::randomPetal(Rng& rng, Rarity rarity, std::uint16_t mob) const {
    const auto& pool = droppablePetals(mob);
    if (pool.empty()) return kNoPetal;
    for (int draw = 0; draw < 8; ++draw) {
        const auto index = pool[rng.below(static_cast<std::uint32_t>(pool.size()))];
        if (petalComesAt(content_->petal(index), rarity)) return index;
    }
    // Sparse tiers still get a uniform draw, or nothing if the tier is empty.
    std::uint16_t choice = kNoPetal;
    std::uint32_t count = 0;
    for (const auto index : pool) {
        if (petalComesAt(content_->petal(index), rarity) && rng.below(++count) == 0) choice = index;
    }
    return choice;
}

// Choose a random elemental stick.
// Time O(1), space O(1).
std::uint16_t DropTables::randomElementalStick(Rng& rng, Rarity rarity) const {
    if (elementalSticks_.empty()) return kNoPetal;
    for (int draw = 0; draw < 8; ++draw) {
        const std::uint16_t index =
            elementalSticks_[rng.below(static_cast<std::uint32_t>(elementalSticks_.size()))];
        if (content_ == nullptr || petalComesAt(content_->petal(index), rarity)) return index;
    }
    return kNoPetal;
}

// Find the petal.
// Time O(1), space O(1).
std::uint16_t DropTables::petalFor(const Entry& entry, Rng& rng, Rarity rarity) const {
    switch (entry.kind) {
        case Kind::RandomPetal:
            return randomPetal(rng, rarity, entry.randomMob);
        case Kind::ElementalStick:
            return randomElementalStick(rng, rarity);
        case Kind::Petal:
            break;
    }
    return entry.petalIndex;
}

// ---------------------------------------------------------------------------
// Rolls
// ---------------------------------------------------------------------------

namespace {
/// One graded copy of a Universal event: its own fixed table
/// (kUniversalEternalDropChance), where an apex uses kApexEternalDropChance.
/// Finish the universal drop rarity.
/// Time O(1), space O(1).
Rarity finishUniversalDropRarity(Rng& rng) {
    const double roll = rng.unit();
    if (roll < kUniversalEternalDropChance) return Rarity::Eternal;
    if (roll < kUniversalEternalDropChance + kUniversalUltraDropChance) return Rarity::Ultra;
    return Rarity::Super;
}
} // namespace

// Scale the drop rarity.
// Time O(1), space O(1).
Rarity LootSystem::scaleDropRarity(Rarity authoredRarity, Rarity mobRarity, Rng& rng) {
    // Above uncommon, 90% of graded rows first become one tier below the
    // mob; common and uncommon rows keep their authored table rarity.
    if (rarityIndex(mobRarity) > rarityIndex(Rarity::Uncommon) && rng.chance(0.9)) {
        return clampRarity(rarityIndex(mobRarity) - 1);
    }
    return authoredRarity;
}

// Get the chaff drop rarity.
// Time O(1), space O(1).
Rarity LootSystem::chaffDropRarity(Rarity mobRarity, Rng& rng) {
    // Flat, and deliberately not run through finishDropRarity: the rarity
    // floor there exists to hold the mob's ONE graded drop up near its tier,
    // and applying it to the extra rows would undo the whole point of them
    // being chaff -- a rare mob's floor would lift every one of them back to
    // uncommon. A super's is the one exception (chaffUpgradeChance).
    const int tier = rarityIndex(mobRarity);
    const double up = chaffUpgradeChance(mobRarity);
    if (up > 0.0 && rng.chance(up)) return clampRarity(tier - 1);
    return clampRarity(tier - 2);
}

// Finish the drop rarity.
// Time O(1), space O(1).
Rarity LootSystem::finishDropRarity(Rarity baseRarity, Rarity mobRarity, Rng& rng) {
    // An apex grades off its own table, not the split below: see
    // kApexEternalDropChance.
    if (mobRarity == Rarity::Apex) {
        const double roll = rng.unit();
        if (roll < kApexEternalDropChance) return Rarity::Eternal;
        if (roll < kApexEternalDropChance + kApexUltraDropChance) return Rarity::Ultra;
        return Rarity::Super;
    }
    Rarity base = baseRarity;
    const double upgrade =
        clamp(dropUpgradeChance(base) * dropUpgradeMultiplier(mobRarity), 0.0, kMaxDropUpgradeChance);
    if (rng.chance(upgrade)) {
        base = upgradeRarity(base);
    } else if (rng.chance(dropDowngradeChance(base) * dropDowngradeMultiplier(mobRarity))) {
        base = downgradeRarity(base);
    }

    // Rare mobs floor at tier-1; epic and above floor at tier-2, a super at
    // tier-1 (gradedDropFloor).
    const int floor = gradedDropFloor(mobRarity);
    if (rarityIndex(base) < floor) base = clampRarity(floor);
    return base;
}

// Get the roll drop rarity.
// Time O(1), space O(1).
Rarity LootSystem::rollDropRarity(Rarity authoredRarity, Rarity mobRarity, Rng& rng) {
    return finishDropRarity(scaleDropRarity(authoredRarity, mobRarity, rng), mobRarity, rng);
}

// Check the may pick up.
// Time O(claims), space O(1).
bool LootSystem::mayPickUp(const DropItem& drop, Entity player, net::ConnectionId owner) {
    // By the OWNER where there is one, so a player who died between the kill
    // and the walk back still collects what was reserved for them -- and
    // still cannot collect it twice by dying again. See LootClaim.
    if (claimed(drop.pickedUpBy, player, owner)) return false;
    // Gone to the first taker, even before the destroy is flushed: two
    // flowers reaching it on the same tick do not both get it.
    if (drop.singleCopy && !drop.pickedUpBy.empty()) return false;
    return drop.eligible.empty() || claimed(drop.eligible, player, owner);
}

// ---------------------------------------------------------------------------
// The magic and glitch orbs' conversion
// ---------------------------------------------------------------------------

namespace {

/// The best orb of each kind on a flower's ACTIVE bar.
///
/// Active slots only, for the reason every other worn bonus reads only those:
/// a stashed orb is not a worn one. The BEST of several rather than the first,
/// because two orbs are one conversion, at the better tier.
/// Get the worn orbs.
/// Time O(items * bytes), space O(bytes).
LootSystem::WornOrbs wornOrbs(const World& world, const ContentRegistry& content, Entity player,
                              std::uint16_t magicOrb, std::uint16_t glitchOrb) {
    LootSystem::WornOrbs best;
    const Loadout* loadout = world.tryGet<Loadout>(player);
    if (loadout == nullptr) return best;
    // Build the raise.
    // Callback time O(1), space O(1).
    const auto raise = [](int& held, int tier) {
        if (held == kRarityCount || tier > held) held = tier;
    };
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        // Resolved: a mimic beside an orb is an orb at the mimic's tier.
        const EquippedPetal slot = equippedPetal(content, *loadout, i);
        if (slot.empty()) continue;
        if (slot.configIndex == magicOrb) raise(best.magic, rarityIndex(slot.rarity));
        if (slot.configIndex == glitchOrb) raise(best.glitch, rarityIndex(slot.rarity));
    }
    return best;
}

/// What one flower's copy of a drop becomes. `magic` and `glitch` are the
/// petal's forms, kInvalidIndex for one it does not have. A flower wearing both
/// orbs, on a petal with both forms, gets the better orb's; a tie is glitch.
/// Find the orb form.
/// Time O(1), space O(1).
LootSystem::OrbForm orbFormFor(const ContentRegistry& content, const LootSystem::WornOrbs& worn,
                               std::uint16_t petal, Rarity rarity, std::uint16_t magic,
                               std::uint16_t glitch) {
    // Some forms begin later than their original petal (Magic Eye begins at
    // Mythic, Third Eye at Legendary). An insufficient orb or earned drop
    // keeps the original item, never erases it or creates an impossible tier.
    // Check whether the loot is available.
    // Callback time O(1), space O(1).
    const auto available = [&](std::uint16_t form, int cap) {
        return form < content.petalCount() && cap != kRarityCount &&
               petalComesAt(content.petal(form), clampRarity(std::min(rarityIndex(rarity), cap)));
    };
    const bool useMagic = available(magic, worn.magic);
    const bool useGlitch = available(glitch, worn.glitch);
    if (useGlitch && (!useMagic || worn.glitch >= worn.magic)) return {glitch, worn.glitch};
    if (useMagic) return {magic, worn.magic};
    return {petal, kRarityCount};
}

} // namespace

// ---------------------------------------------------------------------------
// Drops
// ---------------------------------------------------------------------------

// Spawn the public mob loot.
// Time O(rows + items + T), space O(S).
void LootSystem::spawnPublicMobLoot(World& world, const ContentRegistry& content, Rng& rng,
                                    std::uint16_t mob, Rarity tier, Vec2 at, Realm realm) {
    if (!content.mobAllowedIn(mob, realm)) return;
    selected_.clear();
    rollTable(tables_.guaranteedForMob(mob, tier), tier, rng);
    const auto featured = pickFeatured(rng);
    for (std::size_t row = 0; row < selected_.size(); ++row) {
        const auto& entry = *selected_[row];
        const Rarity rarity = row == featured
                                  ? rollDropRarity(clampRarity(entry.rarityOffset), tier, rng)
                                  : chaffDropRarity(tier, rng);
        const auto index = tables_.petalFor(entry, rng, rarity);
        if (index == kNoPetal || index >= content.petalCount() ||
            rarityIndex(rarity) < rarityIndex(content.petal(index).minRarity))
            continue;
        const Vec2 scatter = Vec2::fromAngle(rng.angle()) * (20 + rng.unit() * 45);
        const Entity e = spawnDrop(world, index, rarity, at + scatter, realm, {});
        if (e != NULL_ENTITY) {
            auto& item = world.get<DropItem>(e);
            item.singleCopy = true;
            item.humansOnly = true;
        }
    }
}

net::ConnectionId LootSystem::lootOwner(const World& world, Entity body) const {
    if (const auto* account = world.tryGet<PlayerAccount>(body)) return account->connection;
    // A reservation follows a player between lives to their next body.
    return !world.isAlive(body) && ownerOfGoneBody ? ownerOfGoneBody(body) : 0;
}

// Spawn the drop.
// Time O(n + T), space O(items + S + bytes) (including allowsDrop()).
Entity LootSystem::spawnDrop(World& world, std::uint16_t petalIndex, Rarity rarity, Vec2 position,
                             Realm realm, const std::vector<Entity>& eligible) {
    if (!tables_.allowsDrop(petalIndex, realm)) return NULL_ENTITY;
    // Nothing is ever dropped in the Trial Grounds, whatever asked for it: the
    // floor reward is a chamber's only payout.
    if (isTrialRealm(realm)) return NULL_ENTITY;

    DropItem item;
    item.configIndex = petalIndex;
    item.rarity = rarity;
    item.magnetReadyAtMillis = nowMillis_ + kMagnetPickupDelayMillis;
    // Resolved to CLAIMS here, where the world is in hand: the ranking that
    // produced this list deals in bodies, and a body is not who a drop
    // belongs to.
    item.eligible.reserve(eligible.size());
    for (const Entity claimant : eligible) {
        item.eligible.emplace_back(claimant, lootOwner(world, claimant));
    }
    const Lifetime lifetime{kDropLifetimeByRarity[static_cast<std::size_t>(rarityIndex(rarity))]};
    const Entity e = prefab::drop(world, std::move(item), Transform{position, 0.0, realm},
                                  Body{kDropBodyRadius, 1.0}, lifetime);
    if (netIds != nullptr) world.add<NetId>(e, NetId{netIds->next()});
    return e;
}

// ---------------------------------------------------------------------------
// The tick
// ---------------------------------------------------------------------------

namespace {

/// How far a flower reaches for loot without a magnet.
/// Get the base pickup reach.
/// Time O(1), space O(1).
double basePickupReach(const World& world, Entity player) {
    const Body* body = world.tryGet<Body>(player);
    return body != nullptr ? body->radius * 2.0 : kDropPickupRadius;
}

/// How far a flower reaches for loot.
///
/// Magnetism widens the reach and nothing else. Pulling the drop in would
/// consume it before a snapshot ever carried it.
/// Get the pickup reach.
/// Time O(1), space O(1).
double pickupReach(const World& world, Entity player, const PlayerModifiers& mods) {
    return basePickupReach(world, player) + std::max(0.0, mods.magnetism);
}

/// Whether `claimant` had the corpse at `at` on its screen when the mob fell:
/// same map, and inside the window its client reported (PlayerLocation). A
/// flower that did not -- a poison tick or a pet finished the mob after it
/// walked off, a boss went down at the far end of the fight -- has no reason
/// to ever walk to where the loot lies, so a drop there just expires. A body
/// no longer in the world is left to the ground drop and its reservation by
/// connection (ownerOfGoneBody, creditsGoneBody).
/// Check the corpse on screen.
/// Time O(1), space O(1).
bool corpseOnScreen(const World& world, Entity claimant, Vec2 at, Realm realm) {
    const Transform* transform = world.tryGet<Transform>(claimant);
    if (transform == nullptr) return true;
    if (transform->realm != realm) return false;
    Vec2 viewport{kViewportWidth, kViewportHeight};
    Vec2 centre = transform->position;
    if (const PlayerLocation* location = world.tryGet<PlayerLocation>(claimant)) {
        viewport = location->viewport;
        centre += location->viewOffset;
    }
    return std::abs(at.x - centre.x) <= viewport.x * 0.5 &&
           std::abs(at.y - centre.y) <= viewport.y * 0.5;
}

} // namespace

// Bind the loot system to the world.
// Time O(1), space O(1).
void LootSystem::bind(World& world) {
    if (boundWorld_ == &world) return;
    // The server can restore progress before the first tick.
    if (boundWorld_ != nullptr) apexKillsSinceKey_ = 0;
    boundWorld_ = &world;
    collectors_.emplace(world);
    collectors_->without<Dead>();
    drops_.emplace(world);
    corpses_.emplace(world);
    // A pet dying is its owner's petal breaking, not a kill, and a corpse that
    // has already paid out must never be walked again.
    corpses_->without<LootAwarded, Pet>();
}

// Process drops and pickups.
// Time O(items + bytes + T), space O(bytes + S).
void LootSystem::run(World& world, const SpatialGrid& grid, const ContentRegistry& content, Rng& rng,
                     double nowMillis, double dt, CommandBuffer& commands, EventQueue& events) {
    bind(world);
    tables_.link(content);
    pickups_.clear();
    nowMillis_ = nowMillis;
    sacrificeIndex_ = content.petalIndex(kSacrificePetalId);

    maintainDrops(dt, commands);
    collectPickups(world, grid, commands, events);
    awardDeaths(world, content, rng, events);
    // Deaths pay out after the broadphase pass, but their loot is still
    // collectable this tick by a flower standing on it -- its own reach, not
    // a magnet's, which waits half a second (kMagnetPickupDelayMillis). The
    // client is not left with nothing to animate -- the pickup cue carries the
    // drop's position and look for exactly this case.
    collectFresh(world, commands, events);
}

// Maintain the drops.
// Time O(entities + drops + T), space O(S).
void LootSystem::maintainDrops(double dt, CommandBuffer& commands) {
    expired_.clear();
    // Collect matching drops.
    // Callback time O(T), space O(S) (including resolveCircle() and outside()).
    drops_->each([&](Entity e, DropTag&, Transform& transform, Lifetime& lifetime, DropItem& item) {
        // Nothing resolves the +-50 spawn scatter -- the reference does not
        // either, by design -- so this push is the only way a drop that landed
        // inside a rock, a wall or water ever becomes reachable again. Pickup
        // is a plain distance test, and a tile face is far wider than its reach.
        // Once per place it comes to rest: a drop that has not moved since the
        // last push (only a magnet moves one) is where that push left it, and
        // resolving every drop every tick was most of what this phase cost.
        const bool moved = !item.settled || item.settledAt.x != transform.position.x ||
                           item.settledAt.y != transform.position.y;
        if (terrain != nullptr && moved) {
            transform.position =
                terrain->resolveCircle(transform.position, kDropWallRadius, transform.realm);
            if (terrain->outside(transform.position, transform.realm)) {
                expired_.push_back(e);
                return;
            }
        }
        item.settled = true;
        item.settledAt = transform.position;
        lifetime.remainingSeconds -= dt;
        // Loot lying in a trial chamber goes the tick it is seen, however it
        // got there (spawnDrop already refuses to put any there).
        if (isTrialRealm(transform.realm) || !tables_.allowsDrop(item.configIndex, transform.realm)) {
            expired_.push_back(e);
            return;
        }
        // Outside its realm's playable area, where nothing can ever reach it.
        // Tested after the wall push, which is what normally pulls an escaping
        // drop back inside -- what reaches here is a drop the resolver could
        // not save.
        // No terrain -- a harness driving the system on its own -- means no
        // realm rectangle to be outside of, so the drop only ever times out.
        if (lifetime.remainingSeconds <= 0.0) expired_.push_back(e);
    });
    for (const Entity e : expired_)
        commands.destroy(e);
}

// Collect the pickups.
// Time O(entities + T), space O(S).
void LootSystem::collectPickups(World& world, const SpatialGrid& grid, CommandBuffer& commands,
                                EventQueue& events) {
    // Inspect the health of the player.
    // Callback time O(candidates + T), space O(S) (including query() and tryCollect()).
    collectors_->each([&](Entity player, PlayerTag&, Transform& transform, PlayerModifiers& mods) {
        const Health* health = world.tryGet<Health>(player);
        if (health != nullptr && !health->alive()) return;

        const double reach = pickupReach(world, player, mods);
        const double base = basePickupReach(world, player);
        grid.query(transform.realm, transform.position, reach, candidates_);
        for (const Entity candidate : candidates_) {
            tryCollect(world, player, transform.position, transform.realm, reach * reach, base * base,
                       candidate, commands, events);
        }
    });
}

// Collect the fresh.
// Time O(entities + T), space O(S).
void LootSystem::collectFresh(World& world, CommandBuffer& commands, EventQueue& events) {
    if (fresh_.empty()) return;
    // Inspect the health of the player.
    // Callback time O(entities + T), space O(S) (including tryCollect()).
    collectors_->each([&](Entity player, PlayerTag&, Transform& transform, PlayerModifiers& mods) {
        const Health* health = world.tryGet<Health>(player);
        if (health != nullptr && !health->alive()) return;

        const double reach = pickupReach(world, player, mods);
        const double base = basePickupReach(world, player);
        for (const Entity candidate : fresh_) {
            tryCollect(world, player, transform.position, transform.realm, reach * reach, base * base,
                       candidate, commands, events);
        }
    });
}

// Try to collect the drop.
// Time O(T + bytes + items * claims), space O(S + bytes) (amortized).
void LootSystem::tryCollect(World& world, Entity player, Vec2 playerPosition, Realm playerRealm,
                            double reachSq, double baseReachSq, Entity candidate,
                            CommandBuffer& commands, EventQueue& events) {
    DropItem* drop = world.tryGet<DropItem>(candidate);
    if (drop == nullptr) return;
    const Transform* at = world.tryGet<Transform>(candidate);
    if (at == nullptr) return;
    // A drop on another map is out of reach whatever the numbers say. The
    // broadphase pass only ever finds drops filed under the flower's realm,
    // but the fresh pass walks this tick's drops directly -- so without this
    // a flower standing at the same coordinates on another map, a contributor
    // who changed map on the tick of the kill, took its copy from there.
    if (at->realm != playerRealm) return;
    // Never picked up in a trial: maintainDrops has queued its destroy.
    if (isTrialRealm(at->realm) || !tables_.allowsDrop(drop->configIndex, at->realm)) return;
    // A magnet reaches only for loot that has lain half a second: a fresh kill's
    // drops are seen on the ground first. Loot already lying there when the
    // magnet goes on is old enough, and comes in at once.
    // Sacrifice must be reached in person, regardless of its age or the
    // collector's magnet petals and talents. Both pickup passes come here.
    const bool magnetApplies =
        drop->configIndex != sacrificeIndex_ && nowMillis_ >= drop->magnetReadyAtMillis;
    const double reach = magnetApplies ? reachSq : baseReachSq;
    if (distanceSq(at->position, playerPosition) > reach) return;
    const PlayerAccount* taker = world.tryGet<PlayerAccount>(player);
    const net::ConnectionId owner = taker != nullptr ? taker->connection : 0;
    // A bot's body carries no connection; see DropItem::humansOnly.
    if (drop->humansOnly && owner == 0) return;
    if (nowMillis_ < drop->pickableAtMillis) return;
    if (drop->notForModerators && playerIsModerator && playerIsModerator(player)) return;
    if (!mayPickUp(*drop, player, owner)) return;
    // A fake pays nobody. Its claim is only so that one tick has one taker.
    if (const SacrificeRunner* legs = world.tryGet<SacrificeRunner>(candidate);
        legs != nullptr && legs->decoyOf != NULL_ENTITY) {
        if (!drop->pickedUpBy.empty()) return;
        drop->pickedUpBy.push_back(LootClaim{player, owner});
        if (onDecoyTouched) onDecoyTouched(player);
        commands.destroy(candidate);
        return;
    }

    const Pickup pickup{player, drop->configIndex, drop->rarity, drop->fromBoss, at->realm,
                        world.has<SacrificeRunner>(candidate)};
    pickups_.push_back(pickup);
    if (onPickup) onPickup(pickup);

    const NetId* dropId = world.tryGet<NetId>(candidate);
    const NetId* playerId = world.tryGet<NetId>(player);
    if (dropId != nullptr && playerId != nullptr) {
        events.pickedUp(dropId->value, playerId->value, at->position, at->realm, drop->configIndex,
                        drop->rarity);
    }
    drop->pickedUpBy.push_back(LootClaim{player, owner});
    bool finished = drop->singleCopy;
    if (!finished && !drop->eligible.empty()) {
        finished =
            // Check the entry against the requested picked up by and body.
            // Callback time O(claims), space O(1).
            std::all_of(drop->eligible.begin(), drop->eligible.end(), [&](const LootClaim& claim) {
                return claimed(drop->pickedUpBy, claim.body, claim.owner);
            });
    }
    if (finished) commands.destroy(candidate);
}

// Credit the directly.
// Time O(T), space O(S).
void LootSystem::creditDirectly(World& world, Entity player, std::uint16_t petal, Rarity rarity,
                                Realm sourceRealm, EventQueue& events) {
    const Pickup pickup{player, petal, rarity, placingBossLoot_, sourceRealm};
    pickups_.push_back(pickup);
    if (onPickup) onPickup(pickup);
    // Played at the flower itself, not at the corpse: the item pops out at
    // its feet and flies in, instead of streaking in from off the screen.
    const NetId* playerId = world.tryGet<NetId>(player);
    const Transform* transform = world.tryGet<Transform>(player);
    if (playerId != nullptr && transform != nullptr) {
        events.pickedUp(netIds != nullptr ? netIds->next() : 0, playerId->value, transform->position,
                        transform->realm, petal, rarity);
    }
}

namespace {
// Use the nest's final list, including squad members and any Universal rules.
// The nest is reaped this tick, but its Digger can outlive it by a minute.
void rememberDiggerLooters(World& world, Entity corpse, const std::vector<Entity>& recipients) {
    if (const auto* spawn = world.tryGet<DiggerSpawn>(corpse)) {
        if (auto* digger = world.tryGet<WildDigger>(spawn->child)) digger->looters = recipients;
    }
}
} // namespace

bool LootSystem::countApexKill() {
    apexKillsSinceKey_ = (apexKillsSinceKey_ + 1) % kApexKillsPerDungeonKey;
    if (onDungeonKeyProgress) onDungeonKeyProgress(apexKillsSinceKey_);
    return apexKillsSinceKey_ == 0;
}

std::optional<std::uint32_t> LootSystem::pickDungeonKeyRecipient(const World& world, Rng& rng) const {
    std::unordered_set<net::ConnectionId> owners;
    std::optional<std::uint32_t> winner;
    std::uint32_t players = 0;
    for (std::uint32_t i = 0; i < eligible_.size(); ++i) {
        const Entity body = eligible_[i];
        const auto owner = lootOwner(world, body);
        if (owner != 0) {
            if (!owners.insert(owner).second) continue; // Both halves of a split flower.
        } else if (world.has<PlayerAccount>(body) || !world.has<PlayerTag>(body)) {
            continue; // Bot or departed player. Standalone worlds can have bare player bodies.
        }
        // Reservoir sampling gives every distinct player the same chance.
        if (rng.below(++players) == 0) winner = i;
    }
    return winner;
}

// Award the deaths.
// Time O(entities * items + T), space O(entities + S).
void LootSystem::awardDeaths(World& world, const ContentRegistry& content, Rng& rng,
                             EventQueue& events) {
    fresh_.clear();
    corpses_->collect(corpseList_);
    for (const Entity corpse : corpseList_) {
        // A chamber mob, or anything it made of itself -- summons, a divider's
        // pieces -- drops nothing.
        if (inTrialGrounds(world, corpse)) {
            world.add<LootAwarded>(corpse);
            continue;
        }
        const MobType* type = world.tryGet<MobType>(corpse);
        const Transform* transform = world.tryGet<Transform>(corpse);
        if (type == nullptr || transform == nullptr) continue;

        // Read the corpse out in full first. Everything below is a structural
        // change, and these pointers are into an archetype column. The realm
        // too: adding LootAwarded moves the corpse out of its row, and the
        // corpse swapped into that row may be standing on another map.
        const std::uint16_t mobIndex = type->configIndex;
        const Rarity mobRarity = type->rarity;
        const Vec2 at = transform->position;
        const Realm realm = transform->realm;
        if (!content.mobAllowedIn(mobIndex, realm)) {
            world.add<LootAwarded>(corpse);
            continue;
        }
        const Dead* dead = world.tryGet<Dead>(corpse);
        const Entity killer = dead != nullptr ? dead->killer : NULL_ENTITY;

        if (const UniversalEvent* event = world.tryGet<UniversalEvent>(corpse)) {
            const bool root = event->root == corpse;
            world.add<LootAwarded>(corpse);
            if (root) awardUniversal(world, content, corpse, mobIndex, at, realm, rng, events);
            continue;
        }

        if (const auto* digger = world.tryGet<WildDigger>(corpse)) {
            eligible_ = digger->looters;
        } else {
            rankContributors(world, world.tryGet<Bounty>(corpse), Credit::IncludeDeparted, ranked_);
            selectMobRewardRecipients(world, corpse, mobRarity, ranked_, squads, eligible_);
            rememberDiggerLooters(world, corpse, eligible_);
        }

        // Marked before a single drop is rolled: a corpse with an empty table
        // must be just as finished as one that paid out.
        world.add<LootAwarded>(corpse);
        if (eligible_.empty()) continue;

        // The kill needs somebody to pay: the killer, or failing that ANY
        // flower that earned a share and can still receive it. The reference
        // only tried the biggest damage dealer, so a boss finished by a poison
        // tick or a mob while its top hitter was between lives paid every
        // other looter nothing.
        // Check whether the player can receive.
        // Callback time O(T), space O(S).
        const auto canReceive = [&](Entity player) {
            if (world.has<PlayerTag>(player)) return true;
            if (world.isAlive(player)) return false;
            return (creditsGoneBody && creditsGoneBody(player)) ||
                   (banksDownedBody && banksDownedBody(player, realm));
        };
        if (!world.has<PlayerTag>(killer) &&
            std::none_of(eligible_.begin(), eligible_.end(), canReceive)) {
            continue;
        }

        // A piece of a divided mob has that share of every drop rate the mob
        // has, so killing every piece pays what killing it whole does on
        // average, and a divider is no way to multiply loot. A figure, because
        // the drops below relocate the row a pointer would be into.
        const DividedMob* divided = world.tryGet<DividedMob>(corpse);
        const double dropShare = divided != nullptr ? 1.0 / divided->pieces : 1.0;
        rollMobRewards(world, content, mobIndex, mobRarity,
                       mobRarity == Rarity::Apex ? kApexDropCopies : 1, dropShare, universalCrownChance,
                       rng);

        // This reward is independent of the species' loot table. Garbage
        // and Glitch count even though their random rows cannot roll Keys.
        if (mobRarity == Rarity::Apex && countApexKill()) {
            const auto key = content.petalIndex(kDungeonKeyPetalId);
            const auto winner = pickDungeonKeyRecipient(world, rng);
            if (key != kInvalidIndex && winner) {
                outcomes_.push_back({key, Rarity::Apex, *winner});
            }
        }

        placingBossLoot_ = mobRarity == Rarity::Eternal || mobRarity == Rarity::Apex;
        placeOutcomes(world, at, realm, rng, events);
        placingBossLoot_ = false;
    }
}

// Award the universal.
// Time O(T), space O(S) (including rollMobRewards() and placeOutcomes()).
void LootSystem::awardUniversal(World& world, const ContentRegistry& content, Entity corpse,
                                std::uint16_t mobIndex, Vec2 at, Realm realm, Rng& rng,
                                EventQueue& events) {
    if (const auto* digger = world.tryGet<WildDigger>(corpse)) {
        eligible_ = digger->looters;
    } else {
        eligible_ = universalRecipients ? universalRecipients(corpse) : std::vector<Entity>{};
        rememberDiggerLooters(world, corpse, eligible_);
    }
    if (eligible_.empty()) return;
    // Each normal row pays 60 copies, with 50 guaranteed Eternal before
    // ordinary orb conversions. The remaining copies use event rarity rolls.
    // Eligibility and root-only payout still belong to the event system.
    // Same-tier bonuses stop at Eternal; the Crown keeps its separate roll.
    rollMobRewards(world, content, mobIndex, Rarity::Apex, kUniversalDropCopies, 1.0,
                   universalEventCrownChance, rng, true);
    placingBossLoot_ = true;
    placeOutcomes(world, at, realm, rng, events);
    placingBossLoot_ = false;
}

// Roll for the mob rewards.
// Time O(n^3 + T), space O(bytes + S) (amortized).
void LootSystem::rollMobRewards(World& world, const ContentRegistry& content, std::uint16_t mobIndex,
                                Rarity mobRarity, int copies, double dropShare, double crownChance,
                                Rng& rng, bool universalEvent) {
    const Rarity bonusCap = universalEvent ? Rarity::Eternal : Rarity::Apex;
    // Universal events also enter here as Apex, with a larger copy count.
    const bool bossAntHole = mobRarity == Rarity::Apex && content.mob(mobIndex).id == "ant_hole";
    const auto soldierEgg = bossAntHole ? content.petalIndex("soldier_ant_egg") : kNoPetal;
    // Common mobs roll individual rows. Higher tiers use the merged table.
    const auto& table = mobRarity == Rarity::Common ? tables_.forMob(mobIndex)
                                                    : tables_.guaranteedForMob(mobIndex, mobRarity);
    const std::uint16_t magicOrb = content.petalIndex("magic_orb");
    const std::uint16_t glitchOrb = content.petalIndex("glitch_orb");
    const std::uint16_t crown = content.petalIndex(kChampionCrownPetalId);
    // A worn magic orb rewrites what this mob leaves behind: everything
    // with a magic form drops as that form instead, and nothing gets past
    // the ORB'S OWN TIER. A common orb turns every leaf this mob would
    // have dropped into a common magic leaf and nothing else -- no
    // ordinary leaf, and no magic leaf above common -- so the way to farm
    // better magic petals is to carry a better orb. A worn glitch orb does
    // exactly the same with glitch forms. Read off each flower and applied
    // to that flower's own roll: an orb is a bonus its wearer carries, not
    // a rule for the whole kill.
    //
    // Every eligible flower ROLLS the table on its own, so one lucky roll
    // no longer hands the same rare petal to everybody who hit the mob:
    // each flower faces the odds a shared roll gave, but separately.
    //
    // Rolled per flower, PLACED per outcome. Flowers whose rolls came out
    // the same share one drop on the ground, reserved for all of them --
    // which is what every drop was before -- and replication still hides
    // each drop from everyone it is not reserved for. Most of what a mob
    // leaves is chaff at a fixed tier, so most rolls agree, and a kill
    // paid to twenty-five flowers puts barely more on the ground than a
    // kill paid to one: the count is bounded by how many DIFFERENT
    // outcomes came up, not by how many flowers were paid.
    //
    // Which row is the mob's REAL drop: above unusual a kill hands out
    // exactly one graded item, picked out of the table by a
    // probability-weighted draw, and every OTHER row drops flat at two
    // tiers below the mob -- more loot per kill, at the bottom of the
    // mob's band, where it cannot move progression. A common or unusual
    // mob grades every row it hands out; neither has a weighted draw.
    const bool gradeEveryRow = rarityIndex(mobRarity) <= rarityIndex(Rarity::Uncommon);
    const double tableChance = tables_.dropChanceForMob(mobIndex);
    outcomes_.clear();
    for (std::size_t who = 0; who < eligible_.size(); ++who) {
        const WornOrbs worn = wornOrbs(world, content, eligible_[who], magicOrb, glitchOrb);
        const bool wearsOrb = worn.magic != kRarityCount || worn.glitch != kRarityCount;

        selected_.clear();
        rollTable(table, mobRarity, rng);
        // The table's odds of its graded drop coming at full rarity
        // (fullRarityChance). Missed, it still drops, a rarity lower. A
        // universal encounter pays at full rarity, as its own rules set it.
        const bool fullRarity = universalEvent || !(tableChance < 1.0) || rng.chance(tableChance);
        const std::size_t featured = gradeEveryRow ? 0 : pickFeatured(rng);

        for (std::size_t row = 0; row < selected_.size(); ++row) {
            const DropTables::Entry* entry = selected_[row];
            const bool graded = gradeEveryRow || row == featured;
            // The mob's tier scale is rolled ONCE per graded row, upstream
            // of the copies: an apex batch shares one base rarity and its
            // items differ only by their own upgrade rolls.
            const Rarity base = graded
                                    ? scaleDropRarity(clampRarity(entry->rarityOffset), mobRarity, rng)
                                    : chaffDropRarity(mobRarity, rng);
            // Ordinary Apex ant-hole egg copies are full clutches. Universal
            // normal rows all keep their 60-copy cap, including eggs.
            const bool clutch = !universalEvent && bossAntHole &&
                                entry->kind == DropTables::Kind::Petal &&
                                entry->petalIndex == soldierEgg;
            const int rowCopies = copies * (clutch ? entry->maxCount : 1);
            for (int i = 0; i < rowCopies; ++i) {
                if (dropShare < 1.0 && !rng.chance(dropShare)) continue;
                Rarity rarity =
                    universalEvent
                        ? (i < kUniversalGuaranteedEternalCopies ? Rarity::Eternal
                                                                 : finishUniversalDropRarity(rng))
                        : (!graded ? base : finishDropRarity(base, mobRarity, rng));
                // A sentinel row (`random`, `elemental_stick`) resolves
                // per COPY, not per row.
                const std::uint16_t petalIndex = tables_.petalFor(*entry, rng, rarity);
                // A petal that does not come at the tier this copy rolled
                // is not dropped at all -- not lifted to its floor, which
                // would turn a common spider's third eye into a legendary
                // one.
                if (petalIndex >= content.petalCount() ||
                    !petalComesAt(content.petal(petalIndex), rarity)) continue;
                // A missed full-rarity roll: one rarity down, unless the
                // petal does not come that low, when it keeps this one.
                if (graded && !fullRarity && rarityIndex(rarity) > 0) {
                    const Rarity lower = clampRarity(rarityIndex(rarity) - 1);
                    if (petalComesAt(content.petal(petalIndex), lower)) rarity = lower;
                }
                OrbForm form{petalIndex, kRarityCount};
                if (wearsOrb) {
                    form =
                        orbFormFor(content, worn, petalIndex, rarity, content.magicFormOf(petalIndex),
                                   content.glitchFormOf(petalIndex));
                }
                // The orb's gate. Applied AFTER the ordinary roll rather
                // than instead of it, so a low orb does not also flatten
                // the odds -- it caps what those odds can produce.
                if (rarityIndex(rarity) > form.cap) rarity = clampRarity(form.cap);
                outcomes_.push_back({form.petal, rarity, static_cast<std::uint32_t>(who)});
            }
        }

        // Bonus rows: each its own chance, at every tier, on top of the
        // table above -- and when one lands it is graded exactly as the
        // featured row is, copies and all.
        for (const DropTables::Entry& entry : tables_.bonusForMob(mobIndex)) {
            if (rarityIndex(mobRarity) < rarityIndex(entry.minMobRarity) ||
                rarityIndex(mobRarity) > rarityIndex(entry.maxMobRarity))
                continue;
            const double chance = universalEvent
                                      ? entry.universalProbability.value_or(entry.probability)
                                      : entry.probability;
            if (!rng.chance(chance)) continue;
            const Rarity authored = clampRarity(entry.rarityOffset);
            const Rarity base = entry.fixedRarity ? authored
                                : entry.sameTier  ? capDropRarity(ladderRarity(mobRarity))
                                                  : scaleDropRarity(authored, mobRarity, rng);
            // Fixed bonuses pay one item per successful roll, including on Apex
            // and Universal kills. Event bonuses are capped before checking
            // the petal's minimum rarity, so Apex-only items cannot slip in.
            const int bonusCopies =
                entry.fixedRarity ? 1 : (universalEvent ? kUniversalBonusCopies : copies);
            for (int i = 0; i < bonusCopies; ++i) {
                if (dropShare < 1.0 && !rng.chance(dropShare)) continue;
                const Rarity rolled = entry.sameTier || entry.fixedRarity ? base
                                      : universalEvent ? finishUniversalDropRarity(rng)
                                                       : finishDropRarity(base, mobRarity, rng);
                const Rarity rarity = clampRarity(std::min(rarityIndex(rolled), rarityIndex(bonusCap)));
                const std::uint16_t petalIndex = tables_.petalFor(entry, rng, rarity);
                if (petalIndex >= content.petalCount() ||
                    !petalComesAt(content.petal(petalIndex), rarity)) {
                    continue;
                }
                outcomes_.push_back({petalIndex, rarity, static_cast<std::uint32_t>(who)});
            }
        }

        // The Universal Champion's Crown: the caller's separate chance, once
        // per flower paid, past every orb (the crown has no other form).
        // A piece of a divided apex has its share of the chance, as of
        // every other drop. Universal events also use Apex loot rules here;
        // other tiers do not roll a Crown.
        if (mobRarity == Rarity::Apex && crown < content.petalCount() &&
            (!mayFindUniversalCrown || mayFindUniversalCrown(eligible_[who])) &&
            rng.chance(crownChance * dropShare)) {
            outcomes_.push_back({crown, Rarity::Universal, static_cast<std::uint32_t>(who)});
        }
    }
}

// Place the rolled drops or credit them directly.
// Time O(drops^2 + T), space O(drops + S) (including repeated claimant scans and awards).
void LootSystem::placeOutcomes(World& world, Vec2 at, Realm realm, Rng& rng, EventQueue& events) {
    // Equal outcomes side by side, and within one outcome each flower's
    // copies in a run of their own.
    // Compare outcomes by petal and rarity.
    // Callback time O(1), space O(1).
    std::sort(outcomes_.begin(), outcomes_.end(), [](const RolledDrop& a, const RolledDrop& b) {
        if (a.petal != b.petal) return a.petal < b.petal;
        if (a.rarity != b.rarity) return rarityIndex(a.rarity) < rarityIndex(b.rarity);
        return a.who < b.who;
    });
    for (std::size_t begin = 0; begin < outcomes_.size();) {
        std::size_t end = begin;
        while (end < outcomes_.size() && outcomes_[end].petal == outcomes_[begin].petal &&
               outcomes_[end].rarity == outcomes_[begin].rarity) {
            ++end;
        }
        // A flower that rolled this outcome k times is owed k copies, so
        // the group is laid down in layers: the j-th drop is reserved for
        // every flower that rolled it more than j times.
        for (std::size_t layer = 0;; ++layer) {
            claimants_.clear();
            for (std::size_t i = begin; i < end;) {
                std::size_t run = i;
                while (run < end && outcomes_[run].who == outcomes_[i].who)
                    ++run;
                if (run - i > layer) claimants_.push_back(eligible_[outcomes_[i].who]);
                i = run;
            }
            if (claimants_.empty()) break;
            const std::uint16_t petal = outcomes_[begin].petal;
            const Rarity rarity = outcomes_[begin].rarity;
            if (!tables_.allowsDrop(petal, realm)) break;
            // Lower tiers keep every claimant's reservation on the ground.
            if (creditOffScreen && canAutoPickUp(rarity)) {
                onScreen_.clear();
                for (const Entity claimant : claimants_) {
                    const bool down = !world.isAlive(claimant) || world.has<Dead>(claimant);
                    const bool banked = down && banksDownedBody && banksDownedBody(claimant, realm);
                    if (!banked && corpseOnScreen(world, claimant, at, realm)) {
                        onScreen_.push_back(claimant);
                    } else if (rarity != Rarity::Universal) {
                        creditDirectly(world, claimant, petal, rarity, realm, events);
                    }
                }
                // A single Crown stays up for grabs if anyone can race for it.
                if (onScreen_.empty()) {
                    if (rarity == Rarity::Universal) {
                        creditDirectly(world, claimants_.front(), petal, rarity, realm, events);
                    }
                    continue;
                }
                if (rarity != Rarity::Universal) claimants_.swap(onScreen_);
            }
            // Unresolved on purpose, as in the reference: the per-tick
            // pass is what pushes a drop out of the geometry it landed in.
            // Noted so the sweep tests the scattered position, as the
            // reference's same-step pickup does.
            const Vec2 scatter{rng.range(-50.0, 50.0), rng.range(-50.0, 50.0)};
            const Entity dropped = spawnDrop(world, petal, rarity, at + scatter, realm, claimants_);
            // One of it exists: two flowers who both rolled a universal
            // race for the one drop rather than each taking it from the
            // other.
            if (dropped != NULL_ENTITY && outcomes_[begin].rarity == Rarity::Universal) {
                world.get<DropItem>(dropped).singleCopy = true;
            }
            if (dropped != NULL_ENTITY) world.get<DropItem>(dropped).fromBoss = placingBossLoot_;
            if (dropped != NULL_ENTITY) fresh_.push_back(dropped);
        }
        begin = end;
    }
}

// Roll for the table.
// Time O(entries), space O(1) (amortized).
void LootSystem::rollTable(const std::vector<DropTables::Entry>& table, Rarity mobRarity, Rng& rng) {
    // Roll the egg once per looter, before the featured draw and boss copies.
    // Above Common the other rows are guaranteed and already tier-filtered.
    for (const DropTables::Entry& entry : table) {
        if (rarityIndex(mobRarity) < rarityIndex(entry.minMobRarity)) continue;
        if ((mobRarity == Rarity::Common || entry.mobEgg) && !rng.chance(entry.probability))
            continue;
        selected_.push_back(&entry);
    }
}

// Pick the featured.
// Time O(entries + items), space O(1).
double DropTables::dropChanceForMob(std::uint16_t mobIndex) const {
    return mobIndex < dropChance_.size() ? dropChance_[mobIndex] : 1.0;
}

std::size_t LootSystem::pickFeatured(Rng& rng) const {
    // The pre-guaranteed-drops weighted draw, unchanged down to the fallback:
    // a table whose probabilities are all zero picks its last row rather than
    // nothing, so a mob with such a table still leaves one graded item.
    if (selected_.empty()) return 0;
    double total = 0.0;
    for (const DropTables::Entry* entry : selected_)
        total += entry->featuredWeight();
    if (total <= 0.0) return selected_.size() - 1;
    double roll = rng.unit() * total;
    for (std::size_t i = 0; i < selected_.size(); ++i) {
        roll -= selected_[i]->featuredWeight();
        if (roll <= 0.0) return i;
    }
    return selected_.size() - 1;
}

} // namespace flix
