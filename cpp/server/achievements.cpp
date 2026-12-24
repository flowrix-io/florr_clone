// Achievements: reading an account's progress off its record, telling the
// client, recording a claim, and wearing the name style a claim unlocks
// (shared/game/name_styles.h).
//
// Nothing here runs on a timer. Progress is worked out when the client asks
// for it (the panel opening, a claim, sign-in), from the record alone and
// through the const accessors, so an account that is only being looked at
// never has its row rewritten. The only writes are a claim and a change of
// worn style, each a click.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/achievements.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_set>

#include "server/game_server.h"
#include "server/game_server_internal.h"
#include "shared/game/constants.h"
#include "shared/game/name_styles.h"
#include "shared/game/skills.h"
#include "shared/game/trials.h"

namespace flix {

namespace {

constexpr const char* kInfiniteZonesKey = "infiniteZonesDiscovered";

/// The rung a database tier key names, or -1. Takes the old "unique" key the
/// file still files eternals under (kRaritySaveKeys).
/// Get the tier of save key.
/// Time O(bytes), space O(1).
int tierOfSaveKey(const std::string& key) {
    for (int i = 0; i < kRarityCount; ++i) {
        if (key == kRaritySaveKeys[static_cast<std::size_t>(i)]) return i;
    }
    return -1;
}

/// Only positive numbers count toward a goal.
/// Get the number of positives.
/// Time O(1), space O(1).
double positiveCount(const Json& value) {
    const double n = value.asDouble(0);
    return n > 0 ? n : 0;
}

/// Floors whose clear the Trial Grounds' save records. Its `cleared` field is
/// a bitmask (writeProgress); a save from before that wrote an array of flags.
/// Get the trial floors cleared.
/// Time O(items + log fields), space O(1).
int trialFloorsCleared(const PlayerRecord& record) {
    const Json& cleared = record.extra["trialGrounds"]["cleared"];
    int floors = 0;
    if (cleared.isNumber()) {
        const auto bits = static_cast<std::uint64_t>(std::max<std::int64_t>(0, cleared.asInt64(0)));
        for (int i = 0; i < kTrialFloorCount; ++i) {
            if ((bits >> i) & 1u) ++floors;
        }
    } else if (cleared.isArray()) {
        for (const Json& flag : cleared.items()) {
            if (flag.asBool(false) || flag.asDouble(0) > 0) ++floors;
        }
    }
    return std::min(floors, kTrialFloorCount);
}

} // namespace

// Get the achievement stats.
// Time O(n^3 + T), space O(members + bytes + slots) (expected).
AchievementStats achievementStats(const PlayerRecord& record) {
    AchievementStats stats;
    stats.level = levelFromTotalXp(record.totalXp).level;
    stats.mazeLevel = levelFromTotalXp(record.mazeTotalXp).level;
    stats.stars = record.stars;
    stats.dailyStreak = record.dailyStreak;
    stats.talentPointsSpent = record.skills.spent();
    stats.trialFloorsCleared = trialFloorsCleared(record);
    stats.infiniteZones = positiveCount(record.extra[kInfiniteZonesKey]);
    stats.skinEquipped = !record.equippedSkinId.empty();

    if (record.mobKills.isObject()) {
        for (const auto& [mob, tiers] : record.mobKills.members()) {
            if (!tiers.isObject()) continue;
            double mobTotal = 0;
            for (const auto& [tierKey, count] : tiers.members()) {
                const double n = positiveCount(count);
                if (n <= 0) continue;
                const int tier = tierOfSaveKey(tierKey);
                if (tier >= 0) stats.killsByRarity[static_cast<std::size_t>(tier)] += n;
                mobTotal += n;
            }
            if (mobTotal <= 0) continue;
            stats.killsByMob[mob] = mobTotal;
            stats.totalKills += mobTotal;
            ++stats.speciesKilled;
        }
    }

    // The bag, and the worn loadout, which is out of the bag while the row is
    // in memory (see dailyRewardTotals in accounts.cpp).
    std::unordered_set<std::string> species;
    constexpr char kPetalPrefix[] = "petal_";
    if (record.inventory.isObject()) {
        for (const auto& [tierKey, bucket] : record.inventory.members()) {
            const int tier = tierOfSaveKey(tierKey);
            if (tier < 0 || !bucket.isObject()) continue;
            for (const auto& [item, count] : bucket.members()) {
                if (item.rfind(kPetalPrefix, 0) != 0) continue;
                const int n = PlayerRecord::stackCount(count);
                if (n <= 0) continue;
                stats.petalsByRarity[static_cast<std::size_t>(tier)] += n;
                species.insert(item.substr(sizeof(kPetalPrefix) - 1));
            }
        }
    }
    for (const std::optional<StoredItem>& slot : record.loadout) {
        if (!slot || slot->petalType.empty()) continue;
        const int tier = rarityIndex(slot->rarity);
        if (tier < 0 || tier >= kRarityCount) continue;
        stats.petalsByRarity[static_cast<std::size_t>(tier)] += 1;
        species.insert(slot->petalType);
    }
    stats.petalSpecies = static_cast<int>(species.size());

    if (record.extra[kBestCraftKey].isString()) {
        stats.bestCrafted = tierOfSaveKey(record.extra[kBestCraftKey].asString());
    }

    const Json& claims = record.extra[kAchievementsKey];
    if (claims.isObject()) {
        for (const std::string& id : claims.keys()) {
            // A secret claim is a bonus, not a step to the completionist.
            const int index = achievementIndex(id.c_str());
            if (index >= 0 && !kAchievements[index].secret) ++stats.claimed;
        }
    }
    return stats;
}

// Record the craft.
// Time O(log fields + bytes), space O(bytes).
void recordCraft(PlayerRecord& record, Rarity made) {
    const int tier = rarityIndex(made);
    if (tier < 0 || tier >= kRarityCount) return;
    const Json& best = record.extra[kBestCraftKey];
    if (best.isString() && tierOfSaveKey(best.asString()) >= tier) return;
    record.extra[kBestCraftKey] = std::string(kRaritySaveKeys[static_cast<std::size_t>(tier)]);
}

void recordInfiniteZone(PlayerRecord& record) {
    Json& count = record.extra[kInfiniteZonesKey];
    count = positiveCount(count) + 1;
}

// Get the achievement progress.
// Time O(bytes), space O(1) (expected).
double achievementProgress(const AchievementDef& def, const AchievementStats& stats) {
    // Read the value from tier.
    // Callback time O(1), space O(1).
    const auto fromTier = [](const std::array<double, kRarityCount>& tiers, Rarity lowest) {
        double total = 0;
        for (int i = rarityIndex(lowest); i < kRarityCount; ++i) {
            total += tiers[static_cast<std::size_t>(i)];
        }
        return total;
    };

    double value = 0;
    switch (def.goal) {
        case AchievementGoal::Level:
            value = stats.level;
            break;
        case AchievementGoal::TotalKills:
            value = stats.totalKills;
            break;
        case AchievementGoal::KillsAtRarity:
            value = fromTier(stats.killsByRarity, def.param);
            break;
        case AchievementGoal::MobKills: {
            const auto it = stats.killsByMob.find(def.mob);
            value = it == stats.killsByMob.end() ? 0 : it->second;
            break;
        }
        case AchievementGoal::SpeciesKilled:
            value = stats.speciesKilled;
            break;
        case AchievementGoal::PetalAtRarity:
            value = fromTier(stats.petalsByRarity, def.param);
            break;
        case AchievementGoal::PetalSpecies:
            value = stats.petalSpecies;
            break;
        case AchievementGoal::StarsHeld:
            value = stats.stars;
            break;
        case AchievementGoal::DailyStreak:
            value = stats.dailyStreak;
            break;
        case AchievementGoal::TalentPoints:
            value = stats.talentPointsSpent;
            break;
        case AchievementGoal::TrialFloors:
            value = stats.trialFloorsCleared;
            break;
        case AchievementGoal::MazeLevel:
            value = stats.mazeLevel;
            break;
        case AchievementGoal::SkinEquipped:
            value = stats.skinEquipped ? 1 : 0;
            break;
        case AchievementGoal::AchievementsClaimed:
            value = stats.claimed;
            break;
        case AchievementGoal::CraftedAtRarity:
            value = stats.bestCrafted >= rarityIndex(def.param) ? 1 : 0;
            break;
        case AchievementGoal::InfiniteZones:
            value = stats.infiniteZones;
            break;
    }
    if (!(value > 0)) return 0; // NaN included
    return std::min(value, def.target);
}

// Check the achievement claimed.
// Time O(log fields + bytes), space O(bytes).
bool achievementClaimed(const PlayerRecord& record, const AchievementDef& def) {
    const Json& claims = record.extra[kAchievementsKey];
    return claims.isObject() && claims.contains(def.id);
}

// Get the worn name style.
// Time O(log fields + bytes + iterations), space O(bytes).
std::uint8_t wornNameStyle(const PlayerRecord& record) {
    const Json& worn = record.extra[kNameStyleKey];
    if (!worn.isString()) return kNoNameStyle;
    const int index = achievementIndex(worn.asString().c_str());
    // A style whose claim is gone -- an edited row -- is not worn.
    if (index < 0 || !achievementClaimed(record, kAchievements[index])) return kNoNameStyle;
    return nameStyleByte(index);
}

// ---------------------------------------------------------------------------
// GameServer
// ---------------------------------------------------------------------------

// Send the achievements.
// Time O(T), space O(S) (including findProgress() and achievementStats()).
void GameServer::sendAchievements(Session& session, net::Connection& connection) {
    if (!session.authenticated()) return;
    // Read only: a mutable accessor would mark the row for the journal on
    // every look, and the panel looks every few seconds while it is open.
    const PlayerRecord* record = std::as_const(database_).findProgress(session.userId);
    const PlayerRecord empty;
    const PlayerRecord& source = record != nullptr ? *record : empty;
    const AchievementStats stats = achievementStats(source);
    const std::uint8_t worn = wornNameStyle(source);

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Achievements));
    w.u16(static_cast<std::uint16_t>(kAchievementCount));
    for (int i = 0; i < kAchievementCount; ++i) {
        const AchievementDef& def = kAchievements[i];
        std::uint8_t flags = 0;
        if (achievementClaimed(source, def)) flags |= net::kAchievementClaimed;
        if (worn == nameStyleByte(i)) flags |= net::kAchievementStyleWorn;
        w.u8(flags);
        w.f64(achievementProgress(def, stats));
    }
    connection.send(w);
}

// Handle the request for the achievement reward.
// Time O(bytes + log fields + T), space O(bytes + S).
void GameServer::handleClaimAchievement(Session& session, net::Connection& connection,
                                        ByteReader& reader) {
    const std::uint16_t index = reader.u16();
    if (!reader.ok() || !session.authenticated()) return;
    if (index >= kAchievementCount) {
        sendAchievements(session, connection);
        return;
    }
    const AchievementDef& def = kAchievements[index];

    // Checked on the read-only row first, so a refused claim (a modified
    // client, or a double click racing the answer) writes nothing.
    const PlayerRecord* current = std::as_const(database_).findProgress(session.userId);
    if (current == nullptr) {
        sendNotice(connection, net::NoticeSeverity::Warning, "Your account has no progress yet.");
        return;
    }
    if (achievementClaimed(*current, def)) {
        sendAchievements(session, connection);
        return;
    }
    if (!achievementComplete(def, achievementStats(*current))) {
        sendNotice(connection, net::NoticeSeverity::Warning,
                   std::string("\"") + def.name + "\" is not complete yet.");
        sendAchievements(session, connection);
        return;
    }

    PlayerRecord& record = database_.progress(session.userId);
    record.extra[kAchievementsKey][def.id] = static_cast<double>(database_.nowMillis());
    // The first style an account earns goes straight on; after that, a new
    // one waits in the panel rather than replacing the one the player chose.
    const bool wear = wornNameStyle(record) == kNoNameStyle;
    if (wear) record.extra[kNameStyleKey] = std::string(def.id);
    database_.markDirty();
    if (wear) applyNameStyle(session, nameStyleByte(index));

    sendNotice(connection, net::NoticeSeverity::Good,
               std::string("Achievement claimed: ") + def.name +
                   (wear ? "! Its name style is now on your nameplate."
                         : "! New name style unlocked -- wear it from the Achievements panel."));
    sendAchievements(session, connection);
}

// Change how the player's name appears.
// Time O(bytes + log fields + T), space O(bytes + S).
void GameServer::handleSetNameStyle(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::uint16_t index = reader.u16();
    if (!reader.ok() || !session.authenticated()) return;
    constexpr std::uint16_t kTakeOff = 0xFFFF;

    // Checked on the read-only row, so a refused change writes nothing.
    const PlayerRecord* current = std::as_const(database_).findProgress(session.userId);
    if (current == nullptr) return;
    if (index != kTakeOff &&
        (index >= kAchievementCount || !achievementClaimed(*current, kAchievements[index]))) {
        sendAchievements(session, connection);
        return;
    }
    const std::uint8_t worn = index == kTakeOff ? kNoNameStyle : nameStyleByte(index);
    if (wornNameStyle(*current) == worn) {
        sendAchievements(session, connection);
        return;
    }

    PlayerRecord& record = database_.progress(session.userId);
    if (worn == kNoNameStyle) {
        record.extra.erase(kNameStyleKey);
    } else {
        record.extra[kNameStyleKey] = std::string(kAchievements[index].id);
    }
    database_.markDirty();
    applyNameStyle(session, worn);
    sendAchievements(session, connection);
}

// Apply the name style.
// Time O(1), space O(1).
void GameServer::applyNameStyle(Session& session, std::uint8_t worn) {
    // Onto the live bodies too, or the change waits for the next respawn:
    // the snapshot reads the component, never the account row.
    if (!session.playing()) return;
    for (const Entity body : bodiesOf(session)) {
        if (body == NULL_ENTITY || !world_.isAlive(body)) continue;
        world_.ensure<PlayerVisuals>(body).nameStyle = worn;
    }
}

} // namespace flix
