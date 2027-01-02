// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/db.h"
#include "server/durable_file.h"

#include "server/chat_moderation.h"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "shared/core/civil_date.h"
#include "shared/core/text.h"
#include "shared/game/checkpoints.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"
#include "shared/game/player_flags.h"

namespace flix {
namespace {

// Flush between rows. A row larger than this is written in one piece.
constexpr std::size_t kStagedWriteBytes = 256 * 1024;

// Write to file.
// Time O(bytes), space O(1).
auto writeToFile(std::FILE* file) {
    // Write a block of data to the file.
    // Callback time O(bytes), space O(1).
    return [file](const std::string& bytes) {
        return std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    };
}

#ifdef __EMSCRIPTEN__
/// The size of `file` on the HOST's filesystem, asked of Node's own fs: -1
/// when the host has no such file, -2 when there is no Node to ask -- a page,
/// whose only lasting storage is the browser's. Under emscripten the wasm's
/// own stat() answers for its virtual filesystem, where a directory nothing
/// mounted from the host is MEMFS: a file written there opens, fills, flushes
/// and stats exactly like a real one, and is gone when the process is. Only
/// the host can say a file is on disk. The path is the same on both sides
/// because server/main.cpp mounts each host directory at its own absolute
/// path.
/// Get the host file size.
/// Time O(1), space O(1).
double hostFileSize(const std::string& file) {
    // clang-format off
    return EM_ASM_DOUBLE({
        if (typeof process !== "object" || typeof require !== "function") return -2;
        try {
            const stat = require("fs").statSync(UTF8ToString($0));
            return stat.isFile() ? stat.size : -1;
        } catch (e) {
            return -1;
        }
    }, file.c_str());
    // clang-format on
}
#endif

/// Days since the epoch for a stored "YYYY-MM-DD", or nullopt when the record
/// holds something else. A record written by hand, or by a version that stored
/// a timestamp, must reset the streak rather than crash the login.
/// Parse the UTC date.
/// Time O(bytes), space O(bytes).
std::optional<std::int64_t> parseUtcDate(const std::string& text) {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') return std::nullopt;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i == 4 || i == 7) continue;
        if (text[i] < '0' || text[i] > '9') return std::nullopt;
    }
    const int year = std::stoi(text.substr(0, 4));
    const int month = std::stoi(text.substr(5, 2));
    const int day = std::stoi(text.substr(8, 2));
    if (month < 1 || month > 12 || day < 1 || day > 31) return std::nullopt;
    return daysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
}

// Get the file exists.
// Time O(1), space O(1).
bool fileExists(const std::string& path) {
    struct stat info{};
    return ::stat(path.c_str(), &info) == 0;
}

/// The database's own whole-file read, deliberately not flix::readFile
/// (shared/core/file.h). That one reads through an iostream, and a filebuf
/// turns a failed read into an early end of file: it hands back what it got
/// and calls it a success. For a content file the parse that follows says the
/// rest. For the database the message a failed load leaves is what an operator
/// acts on -- "read error" says the disk failed and the file may well be fine,
/// where a parse error says the file itself is damaged -- so this reads
/// through stdio and asks ferror. Either way the load fails and writes stay
/// blocked.
/// Read a file into memory.
/// Time O(bytes), space O(bytes).
bool readWholeFile(const std::string& path, std::string& out, std::string& errorOut) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        errorOut = path + ": cannot open for reading";
        return false;
    }
    out.clear();
    struct stat info{};
    printf("Reading %s\n", path.c_str());
    if (::fstat(::fileno(f), &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 &&
        static_cast<std::uint64_t>(info.st_size) <= out.max_size())
        out.reserve(static_cast<std::size_t>(info.st_size));
    char chunk[64 * 1024];
    while (std::size_t got = std::fread(chunk, 1, sizeof(chunk), f)){
        out.append(chunk, got);
        printf("\u25a0");
    }
    printf("\n");
    const bool failed = std::ferror(f) != 0;
    std::fclose(f);
    if (failed) {
        errorOut = path + ": read error";
        return false;
    }
    return true;
}

// Check whether the value matches one of the options.
// Time O(bytes^2), space O(1).
bool isOneOf(const std::string& key, std::initializer_list<const char*> known) {
    for (const char* k : known) {
        if (key == k) return true;
    }
    return false;
}

/// Copies every key of `source` that `known` does not claim into `out`. This
/// is what keeps a field the rewrite has never heard of alive across a save.
/// Collect the extras.
/// Time O(n^2 + T), space O(items) (including isOneOf()).
void collectExtras(const Json& source, std::initializer_list<const char*> known, Json& out) {
    out = Json::object();
    if (!source.isObject()) return;
    for (const std::string& key : source.keys()) {
        if (!isOneOf(key, known)) out[key] = source[key];
    }
}

// Append the extras.
// Time O(keys * log fields), space O(1).
void appendExtras(const Json& extra, Json& out) {
    if (!extra.isObject()) return;
    for (const std::string& key : extra.keys())
        out[key] = extra[key];
}

/// Timestamps go out as doubles rather than through Json's integer
/// constructors: std::int64_t is `long` on Linux and `long long` on macOS, and
/// only one of those has an exact overload. Unix millis are well inside a
/// double's exact integer range for the next 200,000 years.
/// Get the time in milliseconds JSON.
/// Time O(1), space O(1).
Json millisJson(std::int64_t millis) {
    return Json(static_cast<double>(millis));
}

/// Inventory keys that are no longer what the item is saved under, and the key
/// each one became: the TypeScript build's consumables, as the bare keys it
/// saved them under in an account's rarity buckets, and petals whose id was
/// renamed.
struct LegacyConsumable {
    const char* key;
    const char* petal;
};
constexpr LegacyConsumable kLegacyConsumables[] = {
    {"speed_boost", "petal_powder"},
    {"health_potion", "petal_rose"},
    {"shield", "petal_shell"},
    // The Magic Eye was `magic_eye` until 2026-12-10. petalIndex() resolves
    // the old id, so a bag holding both showed two Magic Eye stacks, and only
    // the new one could be crafted, sold or equipped from.
    {"petal_magic_eye", "petal_magic_third_eye"},
    {"petal_key", "petal_dungeon_key"},
};

/// A stored slot's petal id under its current name (see kLegacyConsumables).
/// Get current petal type.
/// Time O(bytes), space O(bytes).
std::string currentPetalType(std::string petalType) {
    if (petalType == kLegacyMagicEyePetalId) return kMagicEyePetalId;
    if (petalType == kLegacyKeyPetalId) return kDungeonKeyPetalId;
    return petalType;
}

/// Folds those keys into their petals: `{"epic": {"shield": 3}}` becomes
/// `{"epic": {"petal_shell": 3}}`, added to any shells already there. Same
/// tier, same count; the old key goes. This build has nothing that reads one,
/// so left alone they were dead weight a player could never see or spend.
/// Convert the legacy consumables.
/// Time O(n^3), space O(items + bytes).
void convertLegacyConsumables(Json& inventory) {
    if (!inventory.isObject()) return;
    const std::vector<std::string> tiers = inventory.keys();
    for (const std::string& tier : tiers) {
        Json& bucket = inventory[tier];
        if (!bucket.isObject()) continue;
        for (const LegacyConsumable& consumable : kLegacyConsumables) {
            if (!bucket.contains(consumable.key)) continue;
            const int count = PlayerRecord::stackCount(bucket[consumable.key]);
            bucket.erase(consumable.key);
            if (count == 0) continue;
            const std::string petal = consumable.petal;
            const std::int64_t sum =
                static_cast<std::int64_t>(PlayerRecord::stackCount(bucket[petal])) + count;
            bucket[petal] = static_cast<int>(std::min<std::int64_t>(sum, kMaxStackCount));
        }
        if (bucket.size() == 0) inventory.erase(tier);
    }
}

/// Mob ids that were folded into another, and the mob each one became. The
/// sponge was two mobs, one per colour, until it became one mob that picks its
/// colour per entity (2026-10-26).
struct LegacyMob {
    const char* id;
    const char* mob;
};
constexpr LegacyMob kLegacyMobs[] = {
    {"sponge_1", "sponge"},
    {"sponge_2", "sponge"},
};

/// Folds a retired mob's kills into the mob it became, tier by tier, so the
/// gallery keeps the count it showed: `{"sponge_1": {"epic": 2}, "sponge_2":
/// {"epic": 3}}` becomes `{"sponge": {"epic": 5}}`. The old key goes -- this
/// build has no mob by that id, so it would only ever sit in the record unseen.
/// Convert the legacy mob kills.
/// Time O(n^2), space O(bytes + nodes).
void convertLegacyMobKills(Json& mobKills) {
    if (!mobKills.isObject()) return;
    for (const LegacyMob& legacy : kLegacyMobs) {
        if (!mobKills.contains(legacy.id)) continue;
        const Json old = mobKills[legacy.id];
        mobKills.erase(legacy.id);
        if (!old.isObject()) continue;
        Json& into = mobKills[legacy.mob];
        for (const std::string& tier : old.keys()) {
            const std::int64_t sum = std::max<std::int64_t>(0, into[tier].asInt64(0)) +
                                     std::max<std::int64_t>(0, old[tier].asInt64(0));
            into[tier] = static_cast<int>(std::min<std::int64_t>(sum, kMaxStackCount));
        }
    }
}

// -- record <-> JSON ---------------------------------------------------------

// Read the player from JSON.
// Time O(n^2 log n + T), space O(bytes + S) (amortized).
// During load the input belongs to us. Take the two large subtrees instead
// of cloning them. Public parsePlayerRecord callers keep their const input.
template <class Row>
PlayerRecord playerFromJson(Row&& row) {
    const Json& value = row;
    PlayerRecord record;
    if (!value.isObject()) return record;

    record.totalXp = value["totalXP"].asDouble(0);
    record.stars = value["stars"].asDouble(0);
    record.casinoChips = value["casinoChips"].asDouble(0);
    record.killCoins = value["killCoins"].asDouble(0);
    record.farmBoostUntilMillis = value["farmBoostUntilMillis"].asInt64(0);
    record.casinoReadyAt = value["casinoReadyAt"].asDouble(0);
    record.dailyStreak = value["dailyStreak"].asInt(0);
    record.lastStreakDate = value["lastStreakDate"].asString();
    const Json& absorb = value["dailyAbsorb"];
    record.absorbDay = absorb["day"].asInt64(0);
    record.absorbUsage.level = std::clamp(absorb["level"].asInt(0), 0, 65535);
    record.absorbUsage.baseXp = std::max(0.0, absorb["xp"].asDouble(0));
    if (value["logoutSpot"].isObject()) {
        const Json& spot = value["logoutSpot"];
        record.logoutSpot.map = spot["map"].asString();
        record.logoutSpot.x = spot["x"].asDouble(0);
        record.logoutSpot.y = spot["y"].asDouble(0);
        record.logoutSpot.health = std::clamp(spot["health"].asDouble(1), 0.0, 1.0);
        record.logoutSpot.savedAtMillis = static_cast<std::int64_t>(spot["savedAt"].asDouble(0));
    }
    record.renderFlags =
        static_cast<std::uint32_t>(value["renderFlags"].asDouble(0)) & ~kRetiredRenderFlags;
    record.equippedSkinId = value["equippedSkinId"].asString();
    // Anything but a +1 or a -1 is no vote: a hand-edited 5 must not count
    // five times, nor a 0 as an entry that is there and says nothing.
    if (value["skinVotes"].isObject()) {
        const Json& votes = value["skinVotes"];
        for (const std::string& id : votes.keys()) {
            const double vote = votes[id].asDouble(0);
            if (id.empty() || (vote != 1 && vote != -1)) continue;
            record.skinVotes[id] = vote > 0 ? SkinVote::Like : SkinVote::Dislike;
        }
    }
    if (value["favoriteSkins"].isArray()) {
        for (const Json& id : value["favoriteSkins"].items()) {
            const std::string text = id.asString();
            if (text.empty() ||
                record.favoriteSkins.size() >= static_cast<std::size_t>(kMaxFavoriteSkins) ||
                std::find(record.favoriteSkins.begin(), record.favoriteSkins.end(), text) !=
                    record.favoriteSkins.end()) {
                continue;
            }
            record.favoriteSkins.push_back(text);
        }
    }

    if (value["checkpoints"].isArray()) {
        for (const Json& stored : value["checkpoints"].items()) {
            if (record.checkpoints.size() >= static_cast<std::size_t>(kMaxCheckpoints)) break;
            if (!stored.isObject()) continue;
            SavedCheckpoint checkpoint;
            checkpoint.map = stored["map"].asString();
            checkpoint.x = stored["x"].asDouble(0);
            checkpoint.y = stored["y"].asDouble(0);
            checkpoint.section = std::strtoull(stored["section"].asString().c_str(), nullptr, 16);
            checkpoint.name = stored["name"].asString();
            checkpoint.difficulty = stored["difficulty"].asInt(0);
            // One that names no realm or no finite place leads nowhere.
            if (checkpoint.map.empty() || !std::isfinite(checkpoint.x) || !std::isfinite(checkpoint.y))
                continue;
            record.checkpoints.push_back(std::move(checkpoint));
        }
    }

    if (value["inventory"].isObject()) record.inventory = std::move(row["inventory"]);
    convertLegacyConsumables(record.inventory);
    if (value["mobKills"].isObject()) record.mobKills = std::move(row["mobKills"]);
    convertLegacyMobKills(record.mobKills);
    // Branches this build does not know are dropped rather than kept as raw
    // JSON: a tier only means something to the code that applies it, and
    // round-tripping one would let it silently reappear as a bonus.
    // Read the skills.
    // Callback time O(keys * log fields + keys * bytes), space O(bytes).
    const auto readSkills = [](const Json& skills, SkillSet& out, Json* unknown) {
        if (!skills.isObject()) return;
        for (const std::string& key : skills.keys()) {
            const SkillId id = skillFromKey(key);
            if (id == SkillId::Count) {
                if (unknown != nullptr) (*unknown)[key] = skills[key];
                continue;
            }
            // A tier past the branch's top is clamped to it, not dropped: a
            // branch that was later cut short (Reload lost apex) keeps every
            // tier that still exists and refunds only the ones that don't.
            const int tier = rarityIndex(parseRarity(skills[key].asString()));
            out.set(id, std::min(tier, skillTierCount(id) - 1));
        }
    };
    readSkills(value["skills"], record.skills, nullptr);
    record.mazeTotalXp = value["mazeTotalXP"].asDouble(0);
    readSkills(value["mazeSkills"], record.mazeSkills, &record.mazeSkillsExtra);
    // Read the slots.
    // Callback time O(items + T), space O(items + S) (including fromJson()).
    const auto readSlots = [](const Json& slots) {
        std::vector<std::optional<StoredItem>> out;
        for (const Json& slot : slots.items()) {
            if (slot.isObject())
                out.push_back(StoredItem::fromJson(slot));
            else
                out.push_back(std::nullopt);
        }
        return out;
    };
    if (value["loadout"].isArray()) record.loadout = readSlots(value["loadout"]);
    // A record marked `loadoutInInventory` stores worn petals in the bag too
    // (see playerToJson), so each slot claims its petal back out of it here.
    // A slot the bag cannot cover is dropped, never conjured: whatever went
    // wrong with the loadout, the inventory is what the account owns. An
    // unmarked record is the old shape -- worn petals already out of the bag.
    if (value["loadoutInInventory"].asBool(false)) {
        for (std::optional<StoredItem>& slot : record.loadout) {
            if (!slot) continue;
            const std::string key = "petal_" + slot->petalType;
            if (slot->petalType.empty() || record.itemCount(slot->rarity, key) < 1) {
                slot.reset();
                continue;
            }
            record.addItem(slot->rarity, key, -1);
        }
    }
    if (value["loadoutPresets"].isObject()) {
        const Json& presets = value["loadoutPresets"];
        for (const std::string& name : presets.keys()) {
            if (presets[name].isArray()) record.loadoutPresets[name] = readSlots(presets[name]);
        }
    }
    record.activeLoadoutPreset = value["activeLoadoutPreset"].asInt(-1);
    if (record.activeLoadoutPreset < 0 || record.activeLoadoutPreset >= kLoadoutPresetCount) {
        record.activeLoadoutPreset = -1;
    }
    if (value["loadoutPresetSkills"].isObject()) {
        const Json& presets = value["loadoutPresetSkills"];
        for (const std::string& name : presets.keys()) {
            if (!presets[name].isObject()) continue;
            SkillSet saved;
            readSkills(presets[name], saved, nullptr);
            record.loadoutPresetSkills[name] = saved;
        }
    }

    collectExtras(value,
                  {"totalXP",
                   "stars",
                   "casinoChips",
                   "killCoins",
                   "farmBoostUntilMillis",
                   "casinoReadyAt",
                   "dailyStreak",
                   "lastStreakDate",
                   "dailyAbsorb",
                   "logoutSpot",
                   "renderFlags",
                   "equippedSkinId",
                   "skinVotes",
                   "favoriteSkins",
                   "checkpoints",
                   "inventory",
                   "mobKills",
                   "loadout",
                   "loadoutInInventory",
                   "loadoutPresets",
                   "activeLoadoutPreset",
                   "loadoutPresetSkills",
                   "skills",
                   "tp",
                   "mazeTotalXP",
                   "mazeSkills",
                   "mazeTp"},
                  record.extra);
    return record;
}

/// playerToJson's tree. With `placeholders`, `inventory` and `mobKills` are
/// left null in their places, for playerToText to write from the record
/// itself: they are most of a row, and copying them into a tree only to dump
/// it was most of what writing one cost.
/// Get the player tree.
/// Time O(n^2 + T), space O(bytes + nodes + S).
Json playerTree(const PlayerRecord& record, bool placeholders) {
    Json out = Json::object();
    out["totalXP"] = record.totalXp;
    // Live, an equipped petal is out of the bag. Stored, it is still in it,
    // and the loadout only names which ones are worn: a loadout that is lost
    // or garbled in the file then costs a re-equip, not the petals.
    if (placeholders) {
        out["inventory"] = Json();
    } else {
        PlayerRecord stored;
        stored.inventory = record.inventory;
        for (const std::optional<StoredItem>& slot : record.loadout) {
            if (slot && !slot->petalType.empty())
                stored.addItem(slot->rarity, "petal_" + slot->petalType, 1);
        }
        out["inventory"] = std::move(stored.inventory);
    }
    out["loadoutInInventory"] = true;
    // Write the slots.
    // Callback time O(slots + T), space O(S) (including toJson()).
    const auto writeSlots = [](const std::vector<std::optional<StoredItem>>& slots) {
        Json out = Json::array();
        for (const std::optional<StoredItem>& slot : slots) {
            out.push(slot ? slot->toJson() : Json());
        }
        return out;
    };
    if (!record.loadout.empty()) out["loadout"] = writeSlots(record.loadout);
    if (!record.loadoutPresets.empty()) {
        Json presets = Json::object();
        for (const auto& [name, slots] : record.loadoutPresets)
            presets[name] = writeSlots(slots);
        out["loadoutPresets"] = presets;
    }
    if (record.activeLoadoutPreset >= 0) out["activeLoadoutPreset"] = record.activeLoadoutPreset;
    if (record.mobKills.isObject() && record.mobKills.size() > 0) {
        out["mobKills"] = placeholders ? Json() : record.mobKills;
    }
    // Write the skills.
    // Callback time O(log fields + bytes), space O(bytes).
    const auto writeSkills = [](const SkillSet& set, Json skills) {
        for (int i = 0; i < kSkillCount; ++i) {
            const int tier = set.tier[static_cast<std::size_t>(i)];
            if (tier < 0) continue;
            skills[kSkillKeys[static_cast<std::size_t>(i)]] =
                std::string(raritySaveKey(clampRarity(tier)));
        }
        return skills;
    };
    const Json skills = writeSkills(record.skills, Json::object());
    if (skills.size() > 0) {
        out["skills"] = skills;
        // `tp` is derived here and never read back. It is still written
        // because files the TypeScript build wrote carry it beside `skills`,
        // so a save diffs cleanly against an old backup instead of dropping it.
        out["tp"] = record.talentPoints();
    }
    if (!record.loadoutPresetSkills.empty()) {
        Json presets = Json::object();
        // Written even when the saved tree is empty: an empty tree saved with
        // a preset still means "load this preset with no talents".
        for (const auto& [name, set] : record.loadoutPresetSkills) {
            presets[name] = writeSkills(set, Json::object());
        }
        out["loadoutPresetSkills"] = presets;
    }
    // The maze track, on the same terms and only when it carries anything.
    if (record.mazeTotalXp != 0) out["mazeTotalXP"] = record.mazeTotalXp;
    const Json mazeSkills = writeSkills(record.mazeSkills, record.mazeSkillsExtra);
    if (mazeSkills.size() > 0) {
        out["mazeSkills"] = mazeSkills;
        out["mazeTp"] = record.mazeTalentPoints();
    }
    // Optional fields are written only when they carry information. A missing
    // key and an explicit 0/false read identically to every consumer, and this
    // file has one record per account -- the noise is not free.
    if (record.stars != 0) out["stars"] = record.stars;
    if (record.casinoChips != 0) out["casinoChips"] = record.casinoChips;
    if (record.killCoins != 0) out["killCoins"] = record.killCoins;
    if (record.farmBoostUntilMillis != 0)
        out["farmBoostUntilMillis"] = millisJson(record.farmBoostUntilMillis);
    if (record.casinoReadyAt != 0) out["casinoReadyAt"] = record.casinoReadyAt;
    if (record.renderFlags != 0) out["renderFlags"] = static_cast<double>(record.renderFlags);
    if (!record.equippedSkinId.empty()) out["equippedSkinId"] = record.equippedSkinId;
    if (!record.skinVotes.empty()) {
        Json votes = Json::object();
        for (const auto& [id, vote] : record.skinVotes) {
            votes[id] = vote == SkinVote::Like ? 1 : -1;
        }
        out["skinVotes"] = std::move(votes);
    }
    if (!record.favoriteSkins.empty()) {
        Json favorites = Json::array();
        for (const std::string& id : record.favoriteSkins)
            favorites.push(Json(id));
        out["favoriteSkins"] = std::move(favorites);
    }
    if (!record.checkpoints.empty()) {
        Json checkpoints = Json::array();
        for (const SavedCheckpoint& checkpoint : record.checkpoints) {
            Json entry = Json::object();
            entry["map"] = checkpoint.map;
            entry["x"] = checkpoint.x;
            entry["y"] = checkpoint.y;
            char key[17];
            std::snprintf(key, sizeof key, "%016llx",
                          static_cast<unsigned long long>(checkpoint.section));
            entry["section"] = std::string(key);
            entry["name"] = checkpoint.name;
            entry["difficulty"] = checkpoint.difficulty;
            checkpoints.push(std::move(entry));
        }
        out["checkpoints"] = std::move(checkpoints);
    }
    if (record.dailyStreak != 0) out["dailyStreak"] = record.dailyStreak;
    if (!record.lastStreakDate.empty()) out["lastStreakDate"] = record.lastStreakDate;
    if (record.absorbUsage.baseXp > 0) {
        Json& absorb = out["dailyAbsorb"];
        absorb["day"] = static_cast<double>(record.absorbDay);
        absorb["level"] = record.absorbUsage.level;
        absorb["xp"] = record.absorbUsage.baseXp;
    }
    if (record.logoutSpot.held()) {
        Json spot = Json::object();
        spot["map"] = record.logoutSpot.map;
        spot["x"] = record.logoutSpot.x;
        spot["y"] = record.logoutSpot.y;
        spot["health"] = record.logoutSpot.health;
        spot["savedAt"] = static_cast<double>(record.logoutSpot.savedAtMillis);
        out["logoutSpot"] = std::move(spot);
    }
    appendExtras(record.extra, out);
    return out;
}

// Serialize the player as JSON.
// Time O(T), space O(S) (including playerTree()).
Json playerToJson(const PlayerRecord& record) {
    return playerTree(record, false);
}

/// One tier of the stored inventory as its text: the bag's tier, with the worn
/// petals of that tier added back when any are worn. `worn` is whether any
/// are, which the caller has usually found out already.
/// Render the stored tier.
/// Time O(log fields + slots * bytes + T), space O(bytes + S) (including dumpTo() and addItem()).
std::string renderStoredTier(const PlayerRecord& record, const std::string& tier, bool worn) {
    std::string text;
    if (!worn) {
        record.inventory[tier].dumpTo(text, 0, 0);
        return text;
    }
    PlayerRecord stored;
    stored.inventory = Json::object();
    if (record.inventory.contains(tier)) stored.inventory[tier] = record.inventory[tier];
    for (const std::optional<StoredItem>& slot : record.loadout) {
        if (!slot || slot->petalType.empty() || raritySaveKey(slot->rarity) != tier) continue;
        stored.addItem(slot->rarity, "petal_" + slot->petalType, 1);
    }
    std::as_const(stored.inventory)[tier].dumpTo(text, 0, 0);
    return text;
}

/// One stack of the stored inventory, as renderStoredTier() writes it inside
/// its tier: the bag's own value when nothing worn is of it, and otherwise
/// the count with each worn one added back as that does, one at a time. For
/// a stack the bag holds.
/// Write the stored stack.
/// Time O(n^2 + T), space O(bytes + S) (including addItem() and dumpTo()).
void writeStoredStack(const PlayerRecord& record, const std::string& tier, const std::string& item,
                      std::string& out) {
    const Json& held = std::as_const(record.inventory)[tier][item];
    PlayerRecord stored;
    bool worn = false;
    for (const std::optional<StoredItem>& slot : record.loadout) {
        if (!slot || slot->petalType.empty() || raritySaveKey(slot->rarity) != tier) continue;
        if ("petal_" + slot->petalType != item) continue;
        if (!worn) {
            stored.inventory = Json::object();
            stored.inventory[tier] = Json::object();
            stored.inventory[tier][item] = held;
            worn = true;
        }
        stored.addItem(slot->rarity, item, 1);
    }
    if (!worn) {
        held.dumpTo(out, 0, 0);
        return;
    }
    std::as_const(stored.inventory)[tier][item].dumpTo(out, 0, 0);
}

/// The stored inventory (the bag with every worn petal added back, exactly as
/// playerToJson builds it) written straight to `out`. Only the rarity tiers a
/// worn petal lands in are copied; the rest are dumped where they stand.
/// Write the stored inventory.
/// Time O(n^2 + T), space O(bytes + slots + S) (amortized).
void writeStoredInventory(const PlayerRecord& record, std::string& out,
                          PlayerRecord::RenderedParts* cache = nullptr) {
    std::vector<std::string> tiers; // first-touched order
    for (const std::optional<StoredItem>& slot : record.loadout) {
        if (!slot || slot->petalType.empty()) continue;
        const std::string tier = raritySaveKey(slot->rarity);
        if (std::find(tiers.begin(), tiers.end(), tier) == tiers.end()) tiers.push_back(tier);
    }
    if (cache != nullptr && record.inventory.isObject()) {
        // A tier at a time, each rendered once and kept until something
        // changes it: what the tree path below writes, byte for byte -- its
        // tiers in the bag's order, then the ones only a worn petal names.
        // Format the tier text.
        // Callback time O(bytes + items + T), space O(S) (including tier() and renderStoredTier()).
        const auto tierText = [&](const std::string& tier) -> const std::string& {
            if (const std::string* kept = cache->tier(tier)) return *kept;
            const bool worn = std::find(tiers.begin(), tiers.end(), tier) != tiers.end();
            cache->tiers.emplace_back(tier, renderStoredTier(record, tier, worn));
            return cache->tiers.back().second;
        };
        char separator = '{';
        // Store the next value.
        // Callback time O(bytes + T), space O(bytes + S).
        const auto put = [&](const std::string& tier) {
            out += separator;
            separator = ',';
            jsonEscapeTo(out, tier);
            out += ':';
            out += tierText(tier);
        };
        for (const std::string& tier : record.inventory.keys())
            put(tier);
        for (const std::string& tier : tiers) {
            if (!record.inventory.contains(tier)) put(tier);
        }
        if (separator == '{') out += '{';
        out += '}';
        return;
    }
    if (tiers.empty()) {
        record.inventory.dumpTo(out, 0, 0);
        return;
    }
    if (!record.inventory.isObject()) {
        // A shape only a hand-edited file has; the tree path knows its rules.
        PlayerRecord stored;
        stored.inventory = record.inventory;
        for (const std::optional<StoredItem>& slot : record.loadout) {
            if (slot && !slot->petalType.empty())
                stored.addItem(slot->rarity, "petal_" + slot->petalType, 1);
        }
        stored.inventory.dumpTo(out, 0, 0);
        return;
    }
    // Each touched tier, with its worn petals added in slot order -- through
    // addItem itself, on a record holding only that tier, which is everything
    // addItem looks at.
    std::vector<PlayerRecord> touched(tiers.size());
    for (std::size_t i = 0; i < tiers.size(); ++i) {
        touched[i].inventory = Json::object();
        if (record.inventory.contains(tiers[i]))
            touched[i].inventory[tiers[i]] = record.inventory[tiers[i]];
    }
    for (const std::optional<StoredItem>& slot : record.loadout) {
        if (!slot || slot->petalType.empty()) continue;
        const std::string tier = raritySaveKey(slot->rarity);
        const std::size_t i =
            static_cast<std::size_t>(std::find(tiers.begin(), tiers.end(), tier) - tiers.begin());
        touched[i].addItem(slot->rarity, "petal_" + slot->petalType, 1);
    }
    // Format the tier text.
    // Callback time O(items + log fields), space O(1).
    const auto tierText = [&](const std::string& tier) -> const Json& {
        const std::size_t i =
            static_cast<std::size_t>(std::find(tiers.begin(), tiers.end(), tier) - tiers.begin());
        return i < tiers.size() ? std::as_const(touched[i].inventory)[tier] : record.inventory[tier];
    };
    // Tiers already in the bag keep their places; new ones follow, in the
    // order the first worn petal of each was met -- as addItem appends them.
    char separator = '{';
    for (const std::string& tier : record.inventory.keys()) {
        out += separator;
        separator = ',';
        jsonEscapeTo(out, tier);
        out += ':';
        tierText(tier).dumpTo(out, 0, 0);
    }
    for (const std::string& tier : tiers) {
        if (record.inventory.contains(tier)) continue;
        out += separator;
        separator = ',';
        jsonEscapeTo(out, tier);
        out += ':';
        tierText(tier).dumpTo(out, 0, 0);
    }
    if (separator == '{') out += '{';
    out += '}';
}

/// Byte for byte playerToJson(record).dump(0), without building the copies of
/// the inventory and the kill counts that tree is mostly made of. What every
/// save and every journal line writes a player row with.
/// Serialize the player as text.
/// Time O(n^2 + T), space O(kills + bytes + S).
std::string playerToText(const PlayerRecord& record) {
    // An unknown key of the same name would have replaced the placeholder.
    if (record.extra.isObject() &&
        (record.extra.contains("inventory") || record.extra.contains("mobKills"))) {
        return playerToJson(record).dump(0);
    }
    const Json head = playerTree(record, true);
    // A row that keeps its big parts rendered renders each once and splices
    // it in after that, until something changes that part (RenderedParts).
    PlayerRecord::RenderedParts& parts = record.rendered;
    const bool spliced = parts.keep;
    if (spliced && !parts.mobKillsValid) {
        record.mobKills.dumpTo(parts.mobKills, 0, 0);
        parts.mobKillsValid = true;
    }
    std::string out;
    out.reserve(256 + record.inventory.size() * 64 +
                (spliced ? parts.mobKills.size() : record.mobKills.size() * 48));
    char separator = '{';
    for (const std::string& key : head.keys()) {
        out += separator;
        separator = ',';
        jsonEscapeTo(out, key);
        out += ':';
        if (key == "inventory") {
            writeStoredInventory(record, out, spliced ? &parts : nullptr);
        } else if (key == "mobKills") {
            if (spliced)
                out += parts.mobKills;
            else
                record.mobKills.dumpTo(out, 0, 0);
        } else {
            head[key].dumpTo(out, 0, 0);
        }
    }
    out += '}';
    return out;
}

// Read the account from JSON.
// Time O(fields + items + bytes + T), space O(bytes + S) (including nested records).
Account accountFromJson(const Json& value, const std::string& storedKey) {
    Account account;
    if (!value.isObject()) {
        account.username = storedKey;
        return account;
    }

    account.id = value["id"].asString();
    account.username = value["username"].asString(storedKey);
    account.passwordHash = value["password"].asString();
    account.isPlainText = value["isPlainText"].asBool(false);
    account.admin = value["admin"].asBool(false);
    if (value["owner"].asBool(false)) {
        // The server owner, by its own field and only a JSON `true`: never a
        // number in adminTier, where a mistyped value must read low, not high.
        // It outranks any adminTier beside it.
        account.adminTier = kOwnerAdminTier;
    } else if (value.contains("adminTier")) {
        // Hand-written on the server's machine, so read strictly: a value that
        // is not a whole number from 1 to 4 is the bottom tier, never the top.
        const Json& tier = value["adminTier"];
        const double number = tier.isNumber() ? tier.asDouble(0) : 0;
        const bool whole =
            number >= kTopAdminTier && number <= kBottomAdminTier && number == std::floor(number);
        account.adminTier = whole ? static_cast<int>(number) : kBottomAdminTier;
    }
    account.adminBanned = value["adminBanned"].asBool(false);
    account.adminBannedAtMillis = static_cast<std::int64_t>(value["adminBannedAt"].asDouble(0));
    account.adminBannedBy = value["adminBannedBy"].asString();
    account.lastActiveAtMillis = static_cast<std::int64_t>(value["lastActiveAt"].asDouble(0));
    account.muted = value["muted"].asBool(false);
    account.mutedAtMillis = static_cast<std::int64_t>(value["mutedAt"].asDouble(0));
    account.mutedBy = value["mutedBy"].asString();
    account.mutedUntilMillis =
        account.muted ? static_cast<std::int64_t>(value["mutedUntil"].asDouble(0)) : 0;
    account.banned = value["banned"].asBool(false);
    account.bannedAtMillis =
        account.banned ? static_cast<std::int64_t>(value["bannedAt"].asDouble(0)) : 0;
    account.bannedBy = account.banned ? value["bannedBy"].asString() : "";
    // Read strictly: an entry that does not say "mute" or "unmute" is dropped
    // rather than guessed at, so the record never claims what nobody did.
    for (const Json& entry : value["muteHistory"].items()) {
        if (!entry.isObject()) continue;
        const std::string action = entry["action"].asString();
        if (action != "mute" && action != "unmute") continue;
        Account::MuteEvent event;
        event.atMillis = static_cast<std::int64_t>(entry["at"].asDouble(0));
        event.muted = action == "mute";
        event.by = entry["by"].asString();
        event.byId = entry["byId"].asString();
        event.standing = entry["as"].asString();
        event.all = entry["all"].asBool(false);
        event.forMillis = static_cast<std::int64_t>(entry["for"].asDouble(0));
        account.noteMute(std::move(event));
    }
    account.chatModerator = value["chatModerator"].asBool(false);
    account.chatModeratorBy = account.chatModerator ? value["chatModeratorBy"].asString() : "";
    account.createdAtMillis = static_cast<std::int64_t>(value["createdAt"].asDouble(0));
    account.createdFromHash = value["createdFromHash"].asString();
    account.guest = value["guest"].asBool(false);
    account.passwordChosen = value["passwordChosen"].asBool(true);
    account.profileHidden = value["profileHidden"].asBool(false);
    account.profileShowsBuilds = value["profileShowsBuilds"].asBool(false);

    collectExtras(value,
                  {"id",
                   "username",
                   "password",
                   "isPlainText",
                   "admin",
                   "owner",
                   "adminTier",
                   "adminBanned",
                   "adminBannedAt",
                   "adminBannedBy",
                   "lastActiveAt",
                   "muted",
                   "mutedAt",
                   "mutedBy",
                   "mutedUntil",
                   "banned",
                   "bannedAt",
                   "bannedBy",
                   "muteHistory",
                   "chatModerator",
                   "chatModeratorBy",
                   "createdAt",
                   "createdFromHash",
                   "guest",
                   "passwordChosen",
                   "profileHidden",
                   "profileShowsBuilds"},
                  account.extra);
    return account;
}

// Serialize the account as JSON.
// Time O(n^2), space O(bytes).
Json accountToJson(const Account& account) {
    Json out = Json::object();
    out["id"] = account.id;
    out["username"] = account.username;
    out["password"] = account.passwordHash;
    if (account.isPlainText) out["isPlainText"] = true;
    if (account.admin) out["admin"] = true;
    // Kept whether or not `admin` is set, so taking the flag away for a while
    // and giving it back does not quietly promote the account to tier 1.
    if (account.adminTier == kOwnerAdminTier) {
        out["owner"] = true;
    } else if (account.adminTier != kTopAdminTier) {
        out["adminTier"] = account.adminTier;
    }
    if (account.adminBanned) {
        out["adminBanned"] = true;
        if (account.adminBannedAtMillis != 0) {
            out["adminBannedAt"] = millisJson(account.adminBannedAtMillis);
        }
        if (!account.adminBannedBy.empty()) out["adminBannedBy"] = account.adminBannedBy;
    }
    if (account.lastActiveAtMillis != 0) out["lastActiveAt"] = millisJson(account.lastActiveAtMillis);
    if (account.muted) {
        out["muted"] = true;
        if (account.mutedAtMillis != 0) out["mutedAt"] = millisJson(account.mutedAtMillis);
        if (!account.mutedBy.empty()) out["mutedBy"] = account.mutedBy;
        if (account.mutedUntilMillis != 0) out["mutedUntil"] = millisJson(account.mutedUntilMillis);
    }
    if (account.banned) {
        out["banned"] = true;
        if (account.bannedAtMillis != 0) out["bannedAt"] = millisJson(account.bannedAtMillis);
        if (!account.bannedBy.empty()) out["bannedBy"] = account.bannedBy;
    }
    if (!account.muteHistory.empty()) {
        Json history = Json::array();
        for (const Account::MuteEvent& event : account.muteHistory) {
            Json entry = Json::object();
            entry["at"] = millisJson(event.atMillis);
            entry["action"] = event.muted ? "mute" : "unmute";
            entry["by"] = event.by;
            if (!event.byId.empty()) entry["byId"] = event.byId;
            if (!event.standing.empty()) entry["as"] = event.standing;
            if (event.all) entry["all"] = true;
            if (event.forMillis != 0) entry["for"] = millisJson(event.forMillis);
            history.push(std::move(entry));
        }
        out["muteHistory"] = std::move(history);
    }
    if (account.chatModerator) {
        out["chatModerator"] = true;
        if (!account.chatModeratorBy.empty()) out["chatModeratorBy"] = account.chatModeratorBy;
    }
    // Both omitted when unset, so accounts written before the registration
    // limits existed round-trip through this build unchanged.
    if (account.createdAtMillis != 0) out["createdAt"] = millisJson(account.createdAtMillis);
    if (!account.createdFromHash.empty()) out["createdFromHash"] = account.createdFromHash;
    // Written only while they say something, for the same reason: every
    // account that predates them is a registered one with a typed password.
    if (account.guest) out["guest"] = true;
    if (!account.passwordChosen) out["passwordChosen"] = false;
    if (account.profileHidden) out["profileHidden"] = true;
    if (account.profileShowsBuilds) out["profileShowsBuilds"] = true;
    appendExtras(account.extra, out);
    return out;
}

// Read the session from JSON.
// Time O(bytes + log fields), space O(bytes).
Database::Session sessionFromJson(const Json& value, const std::string& storedKey) {
    Database::Session session;
    session.tokenHash = value["tokenHash"].asString(storedKey);
    session.userId = value["userId"].asString();
    session.username = value["username"].asString();
    session.createdAtMillis = static_cast<std::int64_t>(value["createdAt"].asDouble(0));
    session.expiresAtMillis = static_cast<std::int64_t>(value["expiresAt"].asDouble(0));
    return session;
}

// Serialize the session as JSON.
// Time O(log fields + bytes), space O(bytes).
Json sessionToJson(const Database::Session& session) {
    Json out = Json::object();
    out["tokenHash"] = session.tokenHash;
    out["userId"] = session.userId;
    out["username"] = session.username;
    out["createdAt"] = millisJson(session.createdAtMillis);
    out["expiresAt"] = millisJson(session.expiresAtMillis);
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// StoredItem
// ---------------------------------------------------------------------------

// Read the saved item from JSON.
// Time O(fields + bytes + T), space O(bytes + S) (including nested values).
StoredItem StoredItem::fromJson(const Json& value) {
    StoredItem item;
    if (!value.isObject()) return item;

    item.type = value["type"].asString("petal");
    item.rarity = parseRarity(value["rarity"].asString("common"));
    item.petalType = currentPetalType(value["petalType"].asString());
    if (value["health"].isNumber()) {
        item.health = value["health"].asDouble();
        item.hasHealth = true;
    }
    if (value["maxHealth"].isNumber()) {
        item.maxHealth = value["maxHealth"].asDouble();
        item.hasMaxHealth = true;
    }
    collectExtras(value, {"type", "rarity", "petalType", "health", "maxHealth"}, item.extra);
    return item;
}

// Convert the value to JSON.
// Time O(bytes + keys * log fields), space O(bytes).
Json StoredItem::toJson() const {
    Json out = Json::object();
    out["type"] = type;
    out["rarity"] = std::string(raritySaveKey(rarity));
    if (!petalType.empty()) out["petalType"] = petalType;
    if (hasHealth) out["health"] = health;
    if (hasMaxHealth) out["maxHealth"] = maxHealth;
    appendExtras(extra, out);
    return out;
}

// ---------------------------------------------------------------------------
// PlayerRecord
// ---------------------------------------------------------------------------

// Get the stack count.
// Time O(1), space O(1).
int PlayerRecord::stackCount(const Json& stored) {
    const double count = stored.asDouble(0);
    // Written so a NaN fails both tests and reads as empty.
    if (!(count >= 1.0)) return 0;
    if (!(count < static_cast<double>(kMaxStackCount))) return kMaxStackCount;
    return static_cast<int>(count);
}

// Get the item count.
// Time O(log fields + bytes), space O(bytes).
int PlayerRecord::itemCount(Rarity rarity, const std::string& itemType) const {
    const Json& bucket = inventory[std::string(raritySaveKey(rarity))];
    if (!bucket.isObject()) return 0;
    return stackCount(bucket[itemType]);
}

// Set the item count.
// Time O(log fields + fields * bytes), space O(bytes).
void PlayerRecord::setItemCount(Rarity rarity, const std::string& itemType, int count) {
    const std::string tier = raritySaveKey(rarity);
    if (count <= 0) {
        if (!inventory.contains(tier)) return;
        Json& bucket = inventory[tier];
        if (!bucket.isObject()) return;
        bucket.erase(itemType);
        // An empty tier is dropped so the file does not accumulate rubble from
        // every petal a player has ever crafted away.
        if (bucket.size() == 0) inventory.erase(tier);
        return;
    }
    // operator[] promotes a missing or non-object tier into an object.
    inventory[tier][itemType] = count;
}

// Add the item.
// Time O(log fields + fields * bytes), space O(bytes).
void PlayerRecord::addItem(Rarity rarity, const std::string& itemType, int delta) {
    // Summed wide: a full stack plus one is past int, and the wrapped result
    // is negative -- which setItemCount reads as "erase the stack".
    const std::int64_t sum = static_cast<std::int64_t>(itemCount(rarity, itemType)) + delta;
    setItemCount(rarity, itemType, static_cast<int>(std::min<std::int64_t>(sum, kMaxStackCount)));
}

// Get the kill count.
// Time O(log fields + bytes), space O(bytes).
int PlayerRecord::killCount(const std::string& mobType, Rarity rarity) const {
    const Json& bucket = mobKills[mobType];
    if (!bucket.isObject()) return 0;
    return bucket[std::string(raritySaveKey(rarity))].asInt(0);
}

// Record the kill.
// Time O(bytes + log fields), space O(bytes).
void PlayerRecord::recordKill(const std::string& mobType, Rarity rarity) {
    const std::string tier = raritySaveKey(rarity);
    mobKills[mobType][tier] = killCount(mobType, rarity) + 1;
}

// Get the talent points.
// Time O(tiers + items), space O(1).
int PlayerRecord::talentPoints() const {
    return availableTalentPoints(levelFromTotalXp(totalXp).level, skills);
}

// Get the maze talent points.
// Time O(tiers + items), space O(1).
int PlayerRecord::mazeTalentPoints() const {
    return availableTalentPoints(levelFromTotalXp(mazeTotalXp).level, mazeSkills);
}

// ---------------------------------------------------------------------------
// Database: lifecycle and persistence
// ---------------------------------------------------------------------------

// Release resources held by the database.
// Time O(T), space O(S) (including save() and flushJournal()).
Database::~Database() {
    // The rate limit means the last change of a session is usually still in
    // memory when the process is asked to stop. Flushing here is what turns
    // an orderly shutdown into a lossless one.
    // A background save still running counts: its file is half-written.
    if ((dirty_ || save_ != nullptr) && !loadFailed_ && !path_.empty()) save();
    // A save that failed leaves the changes in the journal, if anywhere.
    flushJournal();
    closeJournal();
}

// Clear the in-memory database.
// Time O(n + T), space O(S).
void Database::reset() {
    abandonBackgroundSave();
    closeJournal();
    touchedTop_.clear();
    journalId_.clear();
    journalBytes_ = 0;
    journalUnsynced_ = false;
    lastJournalSyncMillis_ = 0;
    journalBroken_ = false;
    journalLinesReplayed_ = 0;
    journalNote_.clear();
    journalBacklog_.clear();
    patches_.clear();
    patchOrder_.clear();
    users_.clear();
    players_.clear();
    sessions_.clear();
    usersByLowerName_.clear();
    usersById_.clear();
    usersByCreator_.clear();
    otherTop_ = Json::object();
    otherTopText_.clear();
    topKeyOrder_.clear();
    lastSaveBytes_ = 0;
    chatTerms_ = ChatTerms::builtIn();
    replica_ = false;
    // Decode a stored record.
    // Callback time O(T), space O(S) (including playerFromJson() and parseOrNull()).
    players_.parseWith([](const std::string& text, const std::string&) {
        return playerFromJson(Json::parseOrNull(text));
    });
    path_.clear();
    loadFailed_ = false;
    dirty_ = false;
    everWrote_ = false;
    lastWriteMillis_ = 0;
}

// Serialize the account as text.
// Time O(n^2), space O(depth + bytes).
static std::string accountToText(const Account& account);
// Serialize the session as text.
// Time O(bytes + nodes * log fields), space O(depth + bytes).
static std::string sessionToText(const Database::Session& session);

// Open the replica.
// Time O(T), space O(S) (including reset()).
void Database::openReplica() {
    reset();
    replica_ = true;
}

// Store the progress text.
// Time O(1), space O(1).
void Database::putProgressText(const std::string& userId, std::string text, bool touched) {
    players_.insertText(userId, std::move(text), touched);
    if (touched) markDirty();
}

// Format the progress text.
// Time O(bytes), space O(bytes).
std::string Database::progressText(const std::string& userId) const {
    const auto* text = players_.findText(userId, playerToText);
    return text ? *text : std::string{};
}

// Store the account.
// Time O(bytes + T), space O(bytes + S) (including forgetAccount()).
void Database::putAccount(const Account& account) {
    if (const auto had = usersById_.find(account.id);
        had != usersById_.end() && had->second != account.username) {
        forgetAccount(account.id);
    }
    users_.insert(account.username) = account;
    usersByLowerName_[lowerCase(account.username)] = account.username;
    usersById_[account.id] = account.username;
}

// Forget the account.
// Time O(bytes + T), space O(bytes + S) (including forget()).
void Database::forgetAccount(const std::string& userId) {
    const auto found = usersById_.find(userId);
    if (found == usersById_.end()) return;
    const std::string name = found->second;
    usersById_.erase(found);
    if (const auto lower = usersByLowerName_.find(lowerCase(name));
        lower != usersByLowerName_.end() && lower->second == name) {
        usersByLowerName_.erase(lower);
    }
    users_.forget(name);
}

// Store the table.
// Time O(bytes + log fields + T), space O(S) (including touchTop() and reloadChatTerms()).
void Database::putTable(const std::string& key, Json value, bool touched) {
    otherTopText_.erase(key);
    if (touched) {
        touchTop(key);
        markDirty();
    }
    otherTop_[key] = std::move(value);
    if (std::find(topKeyOrder_.begin(), topKeyOrder_.end(), key) == topKeyOrder_.end()) {
        topKeyOrder_.push_back(key);
    }
    if (key == "chatTerms") reloadChatTerms();
}

// Drain the replica.
// Time O(keys * log fields + T), space O(S).
void Database::drainReplica(const std::function<void(const std::string&, const std::string&)>& row,
                            const std::function<void(const std::string&, const std::string&)>& table) {
    players_.drainTouched(playerToText, row);
    users_.forgetTouched();
    sessions_.forgetTouched();
    std::vector<std::string> keys;
    keys.swap(touchedTop_);
    for (const std::string& key : keys) {
        if (std::as_const(otherTop_).contains(key)) {
            table(key, std::as_const(otherTop_)[key].dump(0));
        }
    }
}

// Visit every row.
// Time O(keys + sessions), space O(sessions + keys) (amortized).
std::vector<std::pair<Database::Part, std::string>> Database::everyRow() const {
    std::vector<std::pair<Part, std::string>> rows;
    rows.reserve(users_.size() + players_.size() + sessions_.size() + otherTop_.size());
    // Who before what: a copy cut off part way is at least people's accounts.
    for (const std::string& key : users_.keys())
        rows.emplace_back(Part::Users, key);
    for (const std::string& key : players_.keys())
        rows.emplace_back(Part::Players, key);
    for (const std::string& key : sessions_.keys())
        rows.emplace_back(Part::Sessions, key);
    for (const std::string& key : otherTop_.keys())
        rows.emplace_back(Part::Tables, key);
    return rows;
}

// Format the row text.
// Time O(bytes + nodes * log fields), space O(bytes + depth) (expected).
bool Database::rowText(Part part, const std::string& key, std::string& out) const {
    const auto* text = rowTextView(part, key);
    if (!text) return false;
    out = *text;
    return true;
}

const std::string* Database::rowTextView(Part part, const std::string& key) const {
    switch (part) {
        case Part::Players:
            return players_.findText(key, playerToText);
        case Part::Users:
            return users_.findText(key, accountToText);
        case Part::Sessions:
            return sessions_.findText(key, sessionToText);
        case Part::Tables: {
            auto it = otherTopText_.find(key);
            if (it == otherTopText_.end()) {
                if (!otherTop_.contains(key)) return nullptr;
                it = otherTopText_.emplace(key, otherTop_[key].dump(0)).first;
            }
            return &it->second;
        }
    }
    return nullptr;
}

// Open the copy.
// Time O(T), space O(S) (including reset()).
void Database::openCopy() {
    reset();
}

// Store the row.
// Time O(log fields + bytes + items), space O(bytes) (expected, amortized).
void Database::putRow(Part part, const std::string& key, std::string text) {
    // Touched only once there is a file for the journal to follow.
    const bool kept = !path_.empty();
    switch (part) {
        case Part::Players:
            players_.insertText(key, std::move(text), kept);
            break;
        case Part::Users:
            users_.insertText(key, std::move(text), kept);
            break;
        case Part::Sessions:
            sessions_.insertText(key, std::move(text), kept);
            break;
        case Part::Tables:
            // Only ever its text: the value is there to say it exists.
            otherTop_[key] = Json(true);
            otherTopText_[key] = std::move(text);
            if (std::find(topKeyOrder_.begin(), topKeyOrder_.end(), key) == topKeyOrder_.end()) {
                topKeyOrder_.push_back(key);
            }
            if (kept) touchTop(key);
            break;
    }
    if (kept) markDirty();
}

// Erase the row.
// Time O(bytes + T), space O(S) (expected).
void Database::eraseRow(Part part, const std::string& key) {
    const bool kept = !path_.empty();
    switch (part) {
        case Part::Players:
            if (kept)
                players_.erase(key);
            else
                players_.forget(key);
            break;
        case Part::Users:
            if (kept)
                users_.erase(key);
            else
                users_.forget(key);
            break;
        case Part::Sessions:
            if (kept)
                sessions_.erase(key);
            else
                sessions_.forget(key);
            break;
        case Part::Tables:
            otherTop_.erase(key);
            otherTopText_.erase(key);
            topKeyOrder_.erase(std::remove(topKeyOrder_.begin(), topKeyOrder_.end(), key),
                               topKeyOrder_.end());
            if (kept) touchTop(key);
            break;
    }
    if (kept) markDirty();
}

// Copy the complete.
// Time O(bytes + sections), space O(bytes + sections).
void Database::copyComplete(const std::string& path) {
    path_ = path;
    dirty_ = true;
    // No journal until the file it follows is there: changes wait in the
    // backlog, and go into the new journal behind the save that makes it.
    beginBackgroundSave();
}

// Load the database and replay pending changes.
// Time O(bytes + users * log users + T), space O(bytes + records + S).
// Including parsing and journal replay.
bool Database::load(const std::string& path, std::string& errorOut) {
    reset();
    path_ = path;

    // A missing file is a first run, not a failure: dirty so the file appears
    // on the first save rather than only once a player happens to earn
    // something. It still has a journal to read -- a first run killed before
    // its first save has nowhere else to have put the accounts it made.
    const bool existed = fileExists(path);
    if (!existed) dirty_ = true;

    // Each stage lets go of what the next one no longer needs. A wasm heap
    // only grows, so whatever the load holds at its peak stays resident for as
    // long as the server runs: this is the server's floor, not a passing
    // spike. Holding the text, the whole tree and every record at once, then
    // warming the save cache on top, took the prod database (15 MB, ~950k
    // values) to a 276 MB peak for 133 MB of records -- and the heap to 307 MB,
    // on a box with 909 MB and nothing else to give.
    {
        Json root = Json::object();
        if (existed) {
            std::string text;
            if (!readWholeFile(path, text, errorOut)) {
                loadFailed_ = true;
                return false;
            }
            std::string parseError;
            if (!Json::parse(text, root, parseError)) {
                loadFailed_ = true;
                errorOut = path + ": " + parseError;
                return false;
            }
        }
        // Which journal this snapshot is followed by. Not a table: it is
        // taken out before anything else reads the root, and save() writes
        // the next one.
        if (root.isObject() && root.contains("journal")) {
            journalId_ = root["journal"].asString();
            root.erase("journal");
        }
        // Only past every check that could latch loadFailed_ on the file
        // itself: a database that will never be saved must not have its
        // journal moved, truncated or appended to either.
        if (root.isObject()) replayJournal(root);
        if (!parseRoot(root, errorOut)) {
            loadFailed_ = true;
            closeJournal();
            return false;
        }
    }
    reloadChatTerms();
    // File order is not creation order, and creatorStanding walks newest first
    // and stops at its window.
    for (auto& entry : usersByCreator_) {
        std::stable_sort(
            // Compare second by created at time in milliseconds.
            // Callback time O(bytes), space O(1).
            entry.second.begin(), entry.second.end(), [&](const std::string& a, const std::string& b) {
                const Account* left = std::as_const(*this).findUserById(a);
                const Account* right = std::as_const(*this).findUserById(b);
                return (left ? left->createdAtMillis : 0) < (right ? right->createdAtMillis : 0);
            });
    }
    // loadRow left the tables clean. Pruning below is a real change.
    // Replayed lines are newer than the file: the next save has to happen.
    if (journalLinesReplayed_ > 0) dirty_ = true;
    pruneExpiredSessions();
    // Every row is uncached straight off the parse. Paying for that here, at
    // boot, is what keeps the FIRST save -- thirty seconds in, with the
    // players who reconnected after a restart already on -- off the tick.
    lastSaveBytes_ = writeSnapshot({}, SnapshotFormat::Compact, {});
    return true;
}

// Read the top-level database tables.
// Time O(rows * log rows + T), space O(records + S) (including row decoding).
bool Database::parseRoot(Json& root, std::string& errorOut) {
    if (!root.isObject()) {
        errorOut = path_ + ": top level is not a JSON object";
        return false;
    }
    topKeyOrder_ = root.keys();

    // Consumes `root`: a row's subtree is released the moment it is a record,
    // and the tables kept as JSON are moved rather than copied, so the tree
    // and what it becomes never both exist whole.
    for (const std::string& key : topKeyOrder_) {
        Json& value = root[key];
        // A collection that is present but is not an object is corruption, not
        // an old schema. Treating it as "no accounts" and carrying on is how a
        // damaged file becomes an empty one.
        if (key == "players" || key == "users" || key == "sessions") {
            if (!value.isObject()) {
                errorOut = path_ + ": \"" + key + "\" is not a JSON object";
                return false;
            }
        }

        if (key == "players") {
            players_.reserve(value.size());
            for (const std::string& userId : value.keys()) {
                Json& row = value[userId];
                players_.loadRow(userId) = playerFromJson(std::move(row));
                row = Json();
            }
        } else if (key == "users") {
            users_.reserve(value.size());
            usersById_.reserve(value.size());
            usersByLowerName_.reserve(value.size());
            for (const std::string& name : value.keys()) {
                Json& row = value[name];
                Account& account = users_.loadRow(name);
                account = accountFromJson(row, name);
                indexUser(name, account);
                row = Json();
            }
        } else if (key == "sessions") {
            sessions_.reserve(value.size());
            for (const std::string& tokenHash : value.keys()) {
                Json& row = value[tokenHash];
                sessions_.loadRow(tokenHash) = sessionFromJson(row, tokenHash);
                row = Json();
            }
        } else {
            otherTop_[key] = std::move(value);
        }
        value = Json();
    }
    return true;
}

// Get the raw array table.
// Time O(bytes + log fields + items), space O(1) (expected, amortized).
Json& Database::rawArrayTable(const std::string& key) {
    otherTopText_.erase(key);
    touchTop(key);
    Json& table = otherTop_[key];
    if (!table.isArray()) table = Json::array();
    if (std::find(topKeyOrder_.begin(), topKeyOrder_.end(), key) == topKeyOrder_.end()) {
        topKeyOrder_.push_back(key);
    }
    return table;
}

// Get the raw table.
// Time O(bytes + log fields + items), space O(1) (expected, amortized).
Json& Database::rawTable(const std::string& key) {
    otherTopText_.erase(key);
    touchTop(key);
    Json& table = otherTop_[key];
    if (!table.isObject()) table = Json::object();
    if (std::find(topKeyOrder_.begin(), topKeyOrder_.end(), key) == topKeyOrder_.end()) {
        topKeyOrder_.push_back(key);
    }
    return table;
}

// Read the stored table names.
// Time O(keys * log fields), space O(keys) (amortized).
std::vector<std::string> Database::storedTableNames() const {
    std::vector<std::string> names;
    for (const std::string& key : otherTop_.keys()) {
        if (key == "ipSalt") continue;
        const Json& table = otherTop_[key];
        if (table.isObject() || table.isArray()) names.push_back(key);
    }
    return names;
}

// Get the chat term edits.
// Time O(log fields + T), space O(S) (including fromJson()).
ChatTermEdits Database::chatTermEdits() const {
    // The const read: the table's cached text stays good.
    return ChatTermEdits::fromJson(otherTop_["chatTerms"]);
}

// Set the chat term edits.
// Time O(T), space O(S) (including rawTable() and toJson()).
void Database::setChatTermEdits(const ChatTermEdits& edits) {
    rawTable("chatTerms") = edits.toJson();
    markDirty();
    reloadChatTerms();
}

// Reload the chat terms.
// Time O(T), space O(S) (including applied() and chatTermEdits()).
void Database::reloadChatTerms() {
    chatTerms_ = chatTermEdits().applied();
}

// Check whether the address is blocked.
// Time O(log fields + bytes), space O(bytes).
bool Database::addressBlocked(const char* table, const std::string& addressHash) const {
    if (addressHash.empty()) return false;
    // The const read: the table's cached text stays good.
    const Json& blocks = otherTop_[table];
    return blocks.isObject() && blocks.contains(addressHash);
}

// Add the address block.
// Time O(log fields + bytes + items), space O(bytes).
bool Database::addAddressBlock(const char* table, const std::string& addressHash,
                               const std::string& by) {
    if (addressHash.empty() || addressBlocked(table, addressHash)) return false;
    Json entry = Json::object();
    entry["by"] = Json(by);
    entry["at"] = millisJson(nowMillis());
    rawTable(table)[addressHash] = std::move(entry);
    markDirty();
    return true;
}

// Remove the address block.
// Time O(log fields + fields * bytes + items), space O(bytes).
bool Database::removeAddressBlock(const char* table, const std::string& addressHash) {
    if (!addressBlocked(table, addressHash)) return false;
    rawTable(table).erase(addressHash);
    markDirty();
    return true;
}

// Get the address blocks.
// Time O(n^2), space O(bytes + keys + blocks) (amortized).
std::vector<Database::AddressBlock> Database::addressBlocks(const char* table) const {
    std::vector<AddressBlock> blocks;
    const Json& stored = otherTop_[table];
    if (!stored.isObject()) return blocks;
    for (const std::string& hash : stored.keys()) {
        const Json& entry = stored[hash];
        blocks.push_back({hash, entry["by"].asString(), entry["at"].asInt64()});
    }
    // Compare blocks by at time in milliseconds.
    // Callback time O(1), space O(1).
    std::stable_sort(blocks.begin(), blocks.end(), [](const AddressBlock& a, const AddressBlock& b) {
        return a.atMillis < b.atMillis;
    });
    return blocks;
}

// Check whether the guest creation is blocked.
// Time O(log fields + bytes), space O(bytes).
bool Database::guestCreationBlocked(const std::string& addressHash) const {
    return addressBlocked("guestBlocks", addressHash);
}
// Block the guest creation.
// Time O(log fields + bytes + items), space O(bytes).
bool Database::blockGuestCreation(const std::string& addressHash, const std::string& by) {
    return addAddressBlock("guestBlocks", addressHash, by);
}
// Unblock the guest creation.
// Time O(T), space O(S) (including removeAddressBlock()).
bool Database::unblockGuestCreation(const std::string& addressHash) {
    return removeAddressBlock("guestBlocks", addressHash);
}
// Get the guest blocks.
// Time O(n^2), space O(bytes + keys + blocks).
std::vector<Database::AddressBlock> Database::guestBlocks() const {
    return addressBlocks("guestBlocks");
}

// Check whether the signups are blocked.
// Time O(log fields + bytes), space O(bytes).
bool Database::signupsBlocked(const std::string& addressHash) const {
    return addressBlocked("signupBlocks", addressHash);
}
// Block the signups.
// Time O(log fields + bytes + items), space O(bytes).
bool Database::blockSignups(const std::string& addressHash, const std::string& by) {
    return addAddressBlock("signupBlocks", addressHash, by);
}
// Unblock the signups.
// Time O(T), space O(S) (including removeAddressBlock()).
bool Database::unblockSignups(const std::string& addressHash) {
    return removeAddressBlock("signupBlocks", addressHash);
}
// Register the blocks.
// Time O(n^2), space O(bytes + keys + blocks).
std::vector<Database::AddressBlock> Database::signupBlocks() const {
    return addressBlocks("signupBlocks");
}

// Serialize the account as text.
// Time O(n^2), space O(depth + bytes).
static std::string accountToText(const Account& account) {
    return accountToJson(account).dump(0);
}
// Serialize the session as text.
// Time O(bytes + nodes * log fields), space O(depth + bytes).
static std::string sessionToText(const Database::Session& session) {
    return sessionToJson(session).dump(0);
}

// Get the player record JSON.
// Time O(T), space O(S) (including playerToJson()).
Json playerRecordJson(const PlayerRecord& record) {
    return playerToJson(record);
}
// Get the player record text.
// Time O(T), space O(S) (including playerToText()).
std::string playerRecordText(const PlayerRecord& record) {
    return playerToText(record);
}
// Parse the player record.
// Time O(T), space O(S) (including playerFromJson()).
PlayerRecord parsePlayerRecord(const Json& value) {
    return playerFromJson(value);
}
// Get the account record JSON.
// Time O(n^2), space O(bytes).
Json accountRecordJson(const Account& account) {
    return accountToJson(account);
}
// Parse the account record.
// Time O(fields + items + bytes + T), space O(bytes + S) (including account decoding).
Account parseAccountRecord(const Json& value, const std::string& storedKey) {
    return accountFromJson(value, storedKey);
}

// Collect the sections to include in the snapshot.
// Time O(sections + keyBytes), space O(sections + keyBytes).
std::vector<std::string> Database::snapshotSections() const {
    // Keep the file's original order. Older databases may have no sessions.
    auto sections = topKeyOrder_;
    // Check for a missing entry.
    // Callback time O(bytes + sections), space O(1).
    const auto missing = [&](const char* name) {
        return std::find(sections.begin(), sections.end(), name) == sections.end();
    };
    if (missing("players")) sections.push_back("players");
    if (missing("users")) sections.push_back("users");
    if (missing("sessions") && sessions_.size() > 0) sections.push_back("sessions");
    return sections;
}

// Build the JSON representation of the database.
// Time O(rows * log rows + bytes + T), space O(bytes + S) (including row conversion).
Json Database::toJson() const {
    Json root = Json::object();
    for (const auto& name : snapshotSections()) {
        Json& table = root[name];
        if (name == "players") {
            table = Json::object();
            for (const auto& id : players_.keys())
                table[id] = playerToJson(*players_.find(id));
        } else if (name == "users") {
            table = Json::object();
            for (const auto& key : users_.keys())
                table[key] = accountToJson(*users_.find(key));
        } else if (name == "sessions") {
            table = Json::object();
            for (const auto& key : sessions_.keys())
                table[key] = sessionToJson(*sessions_.find(key));
        } else {
            table = otherTop_[name];
        }
    }
    return root;
}

// Encode the database as JSON.
// Time O(rows + bytes + T), space O(bytes + S) (including row formatting).
std::string Database::serialise() const {
    std::string text;
    text.reserve(lastSaveBytes_ + lastSaveBytes_ / 16);
    // Write a block of the snapshot.
    // Callback time O(bytes), space O(bytes).
    writeSnapshot({}, SnapshotFormat::Compact, [&](const std::string& chunk) {
        text += chunk;
        return true;
    });
    return text;
}

// Write a complete database snapshot.
// Time O(rows + bytes + T), space O(largestChunk + cacheGrowth + S) (including row formatting and writes).
std::size_t Database::writeSnapshot(const std::string& journalId, SnapshotFormat format,
                                    const std::function<bool(const std::string&)>& consume) const {
    const bool pretty = format == SnapshotFormat::Pretty;
    std::size_t written = 0;
    std::string out;
    if (consume) out.reserve(kStagedWriteBytes + 4096);
    // At boot warm the row caches and count the bytes without copying the
    // entire database into a throwaway staging buffer.
    const auto append = [&](const std::string& text) {
        if (consume) out += text;
        else written += text.size();
    };
    // Write the pending output.
    // Callback time O(T), space O(S).
    const auto flush = [&] {
        if (consume && !consume(out)) return false;
        written += out.size();
        out.clear();
        return true;
    };
    // Build the key.
    // Callback time O(bytes), space O(bytes).
    const auto key = [&](const std::string& name, int depth, bool first) {
        if (!first) out += ',';
        if (pretty) {
            out += '\n';
            out.append(2 * depth, ' ');
        }
        jsonEscapeTo(out, name);
        out += pretty ? ": " : ":";
    };

    // Backups use the same two-space indentation as toJson().dump(2).
    // Only one row needs a temporary JSON tree. Ordinary saves reuse cached text.
    // Check the database table.
    // Callback time O(keys + T), space O(S).
    const auto table = [&](const auto& rows, const auto& toText, const auto& toJson) {
        out += '{';
        bool first = true;
        for (const auto& id : rows.keys()) {
            key(id, 2, first);
            first = false;
            if (pretty)
                toJson(*rows.find(id)).dumpTo(out, 2, 2);
            else
                append(rows.text(id, toText));
            if (out.size() >= kStagedWriteBytes && !flush()) return false;
        }
        if (pretty && !first) out += "\n  ";
        out += '}';
        return true;
    };

    out += '{';
    bool first = true;
    for (const auto& name : snapshotSections()) {
        key(name, 1, first);
        first = false;
        if (name == "players") {
            if (!table(players_, playerToText, playerToJson)) return 0;
        } else if (name == "users") {
            if (!table(users_, accountToText, accountToJson)) return 0;
        } else if (name == "sessions") {
            if (!table(sessions_, sessionToText, sessionToJson)) return 0;
        } else if (pretty) {
            otherTop_[name].dumpTo(out, 2, 1);
        } else {
            auto it = otherTopText_.find(name);
            if (it == otherTopText_.end()) {
                it = otherTopText_.emplace(name, otherTop_[name].dump(0)).first;
            }
            append(it->second);
        }
        if (out.size() >= kStagedWriteBytes && !flush()) return 0;
    }
    if (!journalId.empty()) {
        key("journal", 1, first);
        jsonEscapeTo(out, journalId);
    }
    if (pretty) out += '\n';
    out += '}';
    return flush() ? written : 0;
}

namespace {
// Synchronize the descriptor.
// Time O(1), space O(1).
void syncDescriptor(int fd);
// Get the sync directory.
// Time O(bytes), space O(bytes).
void syncDirectoryOf(const std::string& path, bool wait);
} // namespace

// Save the database.
// Time O(rows + bytes + T), space O(largestChunk + cacheGrowth + S) (including row formatting and I/O).
bool Database::save() {
    // Nothing of a replica's is its own to save: the link has it, or will.
    if (replica_) return true;
    // The whole point of the flag. The in-memory database is the empty
    // default when a load fails, and writing that out turns a file an operator
    // can still repair into total, permanent account loss.
    if (loadFailed_ || path_.empty()) return false;
    // This one writes everything; a partial one in flight would only race it
    // for the file.
    abandonBackgroundSave();

    // Every snapshot names a journal of its own. Not flushed into the old one
    // first, and it does not need to be: rows changed since the last line
    // stay marked, so they reach whichever journal follows -- this snapshot's
    // when the rename below lands, the old one's when it does not.
    const std::string nextJournalId = crypto::secureRandom().hex(8);
    const std::string tmp = path_ + ".tmp";

    std::FILE* file = std::fopen(tmp.c_str(), "wb");
    if (!file) return false;
    const auto written = writeSnapshot(nextJournalId, SnapshotFormat::Compact, writeToFile(file));
    const bool flushed = std::fflush(file) == 0;
    // Through the real descriptor: ::fsync is a no-op on emscripten's NODEFS.
    if (flushed) syncDescriptor(::fileno(file));
    const bool closed = std::fclose(file) == 0;
    if (written == 0 || !flushed || !closed) {
        std::remove(tmp.c_str());
        return false;
    }

    // Verify before promoting. The failure this actually guards against is
    // truncation -- the process dying mid-write, or a full disk -- and a
    // truncated file is a SHORT one, which a length compare catches for free.
    // Re-parsing the file instead would cost megabytes of work per save to
    // catch a corruption mode a healthy filesystem does not produce.
    struct stat info{};
    if (::stat(tmp.c_str(), &info) != 0 || static_cast<std::size_t>(info.st_size) != written) {
        std::remove(tmp.c_str());
        return false;
    }

    // rename(2) is atomic within a filesystem: either the old file or the new
    // one is there, never a half of either.
    if (std::rename(tmp.c_str(), path_.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    lastSaveBytes_ = written;
    // The new name on the disk before the journal it names replaces the old
    // one: the other order can leave the OLD snapshot beside the NEW journal.
    syncDirectoryOf(path_, true);
    dirty_ = false;

    // Everything the old journal held, and every line that could not be
    // appended to it, is in the file now. A crash before startJournal lands
    // leaves the old journal beside a snapshot naming a different id: load()
    // sets it aside unread, which loses nothing, because it is all in here.
    journalId_ = nextJournalId;
    journalBacklog_.clear();
    if (!startJournal(journalId_)) {
        // Appending to the old file would put lines nothing will ever replay.
        // With no journal open every change waits in the backlog and
        // wantsSaveNow() asks for the snapshot that makes it moot.
        closeJournal();
        journalBroken_ = true;
    }
    return true;
}

namespace {

/// Asks the disk, not just the kernel, to hold what `fd` has been given.
/// Under emscripten the filesystem layer's fsync is a no-op (NODEFS has no
/// fsync in its stream_ops), so the real Node descriptor behind the wasm one
/// is synced directly.
/// Synchronize the descriptor.
/// Time O(1), space O(1).
void syncDescriptor(int fd) {
#ifdef __EMSCRIPTEN__
    // clang-format off
    EM_ASM({
        try {
            const stream = FS.getStream($0);
            if (stream && stream.nfd !== undefined) require("fs").fdatasyncSync(stream.nfd);
        } catch (e) {
        }
    }, fd);
    // clang-format on
#else
    ::fsync(fd);
#endif
}

/// Makes a rename inside `path`'s directory durable: the new name is a change
/// to the DIRECTORY, and until the directory itself is synced a power cut or
/// a machine reset can bring back the old name -- an old snapshot beside a
/// new, empty journal, which loses everything since the snapshot before.
/// `wait` false starts the sync on Node's thread pool and returns at once,
/// for a path the tick is on.
/// Get the sync directory.
/// Time O(bytes), space O(bytes).
void syncDirectoryOf(const std::string& path, bool wait) {
    const std::size_t slash = path.find_last_of('/');
    const std::string dir =
        slash == std::string::npos ? "." : (slash == 0 ? "/" : path.substr(0, slash));
#ifdef __EMSCRIPTEN__
    // clang-format off
    EM_ASM({
        if (typeof require !== "function") return;
        const fs = require("fs");
        const dir = UTF8ToString($0);
        if ($1) {
            let fd = -1;
            try { fd = fs.openSync(dir, "r"); fs.fsyncSync(fd); } catch (e) {}
            try { if (fd >= 0) fs.closeSync(fd); } catch (e) {}
            return;
        }
        fs.open(dir, "r", (openError, fd) => {
            if (openError) return;
            fs.fsync(fd, () => fs.close(fd, () => {}));
        });
    }, dir.c_str(), wait ? 1 : 0);
    // clang-format on
#else
    (void)wait;
    const int fd = ::open(dir.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
#endif
}

/// Starts syncing the file at `path` to the disk WITHOUT waiting for it: under
/// Node the open, fdatasync and close run on libuv's thread pool, and the
/// tick goes on. Returns a ticket for pollPathSync, or 0 when there is nothing
/// to wait for -- natively (done here, synchronously: no native build is a
/// production server) and in a page, which has no disk. Opens the file by
/// path rather than borrowing a descriptor, so closing ours meanwhile is safe.
/// Start the path sync.
/// Time O(1), space O(1).
int startPathSync(const std::string& path) {
#ifdef __EMSCRIPTEN__
    // clang-format off
    return EM_ASM_INT({
        if (typeof require !== "function") return 0;
        const g = globalThis;
        if (!g.flixSyncs) { g.flixSyncs = new Map(); g.flixSyncNext = 0; }
        const id = ++g.flixSyncNext;
        g.flixSyncs.set(id, 0);
        const fs = require("fs");
        fs.open(UTF8ToString($0), "r", (openError, fd) => {
            if (openError) { g.flixSyncs.set(id, 2); return; }
            fs.fdatasync(fd, (syncError) => {
                fs.close(fd, () => {});
                g.flixSyncs.set(id, syncError ? 2 : 1);
            });
        });
        return id;
    }, path.c_str());
    // clang-format on
#else
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
    return 0;
#endif
}

/// 0 while the sync `ticket` is still running, 1 once it succeeded, 2 if it
/// failed. A ticket of 0 is one that never had to wait.
/// Poll the path sync.
/// Time O(1), space O(1).
int pollPathSync(int ticket) {
#ifdef __EMSCRIPTEN__
    if (ticket == 0) return 1;
    // clang-format off
    return EM_ASM_INT({
        const g = globalThis;
        if (!g.flixSyncs || !g.flixSyncs.has($0)) return 1;
        const state = g.flixSyncs.get($0);
        if (state !== 0) g.flixSyncs.delete($0);
        return state;
    }, ticket);
    // clang-format on
#else
    (void)ticket;
    return 1;
#endif
}

/// Readies `path` to be replaced by a rename without the rename freeing its
/// blocks: a second name, `retired`, keeps the old file alive, and
/// dropRetired() lets it go on Node's thread pool afterwards. Freeing fourteen
/// megabytes inside rename(2) was the slowest thing left on the tick. True
/// when `retired` exists and dropRetired must follow; false changes nothing
/// (natively, in a page, or when the link fails) and the rename simply pays.
/// Retire for rename.
/// Time O(1), space O(1).
bool retireForRename(const std::string& path, const std::string& retired) {
#ifdef __EMSCRIPTEN__
    // clang-format off
    return EM_ASM_INT({
        if (typeof require !== "function") return 0;
        const fs = require("fs");
        try { fs.unlinkSync(UTF8ToString($1)); } catch (e) {}
        try { fs.linkSync(UTF8ToString($0), UTF8ToString($1)); return 1; } catch (e) { return 0; }
    }, path.c_str(), retired.c_str()) != 0;
    // clang-format on
#else
    (void)path;
    (void)retired;
    return false;
#endif
}

// Drop the retired.
// Time O(1), space O(1).
void dropRetired(const std::string& retired) {
#ifdef __EMSCRIPTEN__
    // clang-format off
    EM_ASM({
        try { require("fs").unlink(UTF8ToString($0), () => {}); } catch (e) {}
    }, retired.c_str());
    // clang-format on
#else
    std::remove(retired.c_str());
#endif
}

/// rename(from, to), with `to`'s old blocks freed off the tick (see above).
/// Rename the retiring.
/// Time O(1), space O(1).
bool renameRetiring(const std::string& from, const std::string& to, const std::string& retired) {
    const bool kept = retireForRename(to, retired);
    const bool renamed = std::rename(from.c_str(), to.c_str()) == 0;
    if (kept) dropRetired(retired);
    return renamed;
}

/// Writes all of `text` at the end of `fd`, whose length is `length`. On a
/// short write the file is cut back to `length` -- half a line followed by
/// the next whole one would read as one damaged line -- and false returned;
/// `fdOut` is closed and set to -1 when even that fails.
/// Append the whole.
/// Time O(bytes^2), space O(1).
bool appendWhole(int& fd, std::uint64_t& length, const std::string& text) {
    if (fd < 0) return false;
    std::size_t done = 0;
    while (done < text.size()) {
        const ssize_t wrote = ::write(fd, text.data() + done, text.size() - done);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) break;
        done += static_cast<std::size_t>(wrote);
    }
    if (done == text.size()) {
        length += done;
        return true;
    }
    if (done > 0 && ::ftruncate(fd, static_cast<off_t>(length)) != 0) {
        ::close(fd);
        fd = -1;
    }
    return false;
}

/// Reads one '\n'-terminated line into `line` (without the '\n'). False at
/// the end of the file; `complete` says whether the line had its '\n'.
/// Read the journal line.
/// Time O(bytes^2), space O(bytes).
bool readJournalLine(std::FILE* file, std::string& line, bool& complete) {
    line.clear();
    complete = false;
    char chunk[64 * 1024];
    bool any = false;
    while (std::fgets(chunk, sizeof chunk, file)) {
        any = true;
        const std::size_t length = std::strlen(chunk);
        if (length > 0 && chunk[length - 1] == '\n') {
            line.append(chunk, length - 1);
            complete = true;
            return true;
        }
        line.append(chunk, length);
    }
    return any;
}

/// One journal line onto the snapshot's tree. Each section is optional; a row
/// of null is an erased one. A section the snapshot holds as something other
/// than an object is left for parseRoot to refuse.
/// Apply the journal line.
/// Time O(bytes + T), space O(bytes + S) (including parsing and applying changes).
void applyJournalLine(Json& root, Json& line) {
    for (const char* name : {"players", "users", "sessions"}) {
        if (!line.contains(name)) continue;
        Json& rows = line[name];
        if (!rows.isObject()) continue;
        Json& table = root[name];
        if (table.isNull()) table = Json::object();
        if (!table.isObject()) continue;
        for (const std::string& key : rows.keys()) {
            Json& row = rows[key];
            if (row.isNull())
                table.erase(key);
            else
                table[key] = std::move(row);
        }
    }
    // Patches on rows the snapshot or an earlier line holds whole (see
    // Database::RowPatch). A row that is not there has nothing to patch: a
    // patch is only ever written for a row that was written whole first.
    if (line.contains("patch") && line["patch"].isObject() && root.contains("players") &&
        root["players"].isObject()) {
        Json& patches = line["patch"];
        Json& players = root["players"];
        for (const std::string& key : patches.keys()) {
            Json& patch = patches[key];
            if (!patch.isObject() || !players.contains(key)) continue;
            Json& row = players[key];
            if (!row.isObject()) continue;
            for (const char* field : {"totalXP", "mazeTotalXP", "stars"}) {
                if (patch.contains(field)) row[field] = std::move(patch[field]);
            }
            // The same assignments the record made, in the same order, so the
            // kill counts come back in the order they are kept in.
            if (patch.contains("kills") && patch["kills"].isArray()) {
                for (Json& kill : patch["kills"].items()) {
                    if (!kill.isArray() || kill.size() != 3 || !kill[0].isString() ||
                        !kill[1].isString()) {
                        continue;
                    }
                    row["mobKills"][kill[0].asString()][kill[1].asString()] = std::move(kill[2]);
                }
            }
            if (patch.contains("tiers") && patch["tiers"].isObject()) {
                Json& tiers = patch["tiers"];
                for (const std::string& tier : tiers.keys()) {
                    row["inventory"][tier] = std::move(tiers[tier]);
                }
            }
            // Stacks the row already has, each in its place.
            if (patch.contains("items") && patch["items"].isArray()) {
                for (Json& item : patch["items"].items()) {
                    if (!item.isArray() || item.size() != 3 || !item[0].isString() ||
                        !item[1].isString()) {
                        continue;
                    }
                    Json& tier = row["inventory"][item[0].asString()];
                    if (!tier.isObject()) continue;
                    tier[item[1].asString()] = std::move(item[2]);
                }
            }
        }
    }
    if (line.contains("tables") && line["tables"].isObject()) {
        Json& tables = line["tables"];
        for (const std::string& key : tables.keys()) {
            // The three modelled collections and the id are never tables.
            if (key == "players" || key == "users" || key == "sessions" || key == "journal") continue;
            Json& value = tables[key];
            if (value.isNull())
                root.erase(key);
            else
                root[key] = std::move(value);
        }
    }
}

// Get the journal header.
// Time O(bytes), space O(bytes).
std::string journalHeader(const std::string& id) {
    return "{\"journal\":" + jsonEscape(id) + "}\n";
}

} // namespace

namespace durable {

// Append the whole.
// Time O(bytes^2), space O(1).
bool appendWhole(int& fd, std::uint64_t& length, const std::string& text) {
    return flix::appendWhole(fd, length, text);
}
// Start the sync.
// Time O(1), space O(1).
int beginSync(const std::string& path) {
    return startPathSync(path);
}
// Synchronize the state.
// Time O(1), space O(1).
int syncState(int ticket) {
    return pollPathSync(ticket);
}

} // namespace durable

/// The size of `path` as this process's filesystem sees it, or -1.
/// Get the journal file size.
/// Time O(1), space O(1).
static double journalFileSize(const std::string& path) {
    struct stat info{};
    return ::stat(path.c_str(), &info) == 0 ? static_cast<double>(info.st_size) : -1.0;
}

// Touch the top.
// Time O(bytes + items), space O(1) (amortized).
void Database::touchTop(const std::string& key) {
    if (std::find(touchedTop_.begin(), touchedTop_.end(), key) == touchedTop_.end()) {
        touchedTop_.push_back(key);
    }
}

// Close the journal.
// Time O(1), space O(1).
void Database::closeJournal() {
    // Not synced on the way out: whatever closes a journal either has a
    // snapshot that supersedes it, or leaves the process -- and the page
    // cache, which outlives the process, already has every line.
    if (journalFd_ >= 0) ::close(journalFd_);
    journalFd_ = -1;
    journalUnsynced_ = false;
}

// Start the journal.
// Time O(bytes), space O(bytes).
bool Database::startJournal(const std::string& id) {
    const std::string path = journalPath();
    const std::string tmp = path + ".tmp";
    const std::string header = journalHeader(id);
    std::FILE* file = std::fopen(tmp.c_str(), "wb");
    if (!file) return false;
    const bool written = std::fwrite(header.data(), 1, header.size(), file) == header.size();
    const bool flushed = std::fflush(file) == 0;
    if (written && flushed) syncDescriptor(::fileno(file));
    const bool closed = std::fclose(file) == 0;
    if (!written || !flushed || !closed || std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    syncDirectoryOf(path, true);
    closeJournal();
    journalFd_ = ::open(path.c_str(), O_WRONLY | O_APPEND);
    if (journalFd_ < 0) return false;
    journalBytes_ = header.size();
    journalBroken_ = false;
    return true;
}

// Apply changes recorded in the journal.
// Time O(n^2 + T), space O(bytes + S) (amortized).
void Database::replayJournal(Json& root) {
    const std::string path = journalPath();
    const std::int64_t stamp = nowMillis();

    // Second names a background save gave the files it replaced, whose
    // deletion a restart got in ahead of (see retireForRename).
    {
        const std::size_t slash = path_.find_last_of('/');
        const std::string directory =
            slash == std::string::npos ? "." : (slash == 0 ? "/" : path_.substr(0, slash));
        const std::string base = slash == std::string::npos ? path_ : path_.substr(slash + 1);
        if (DIR* dir = ::opendir(directory.c_str())) {
            std::vector<std::string> doomed;
            while (const dirent* entry = ::readdir(dir)) {
                const std::string name = entry->d_name;
                if (name.compare(0, base.size(), base) == 0 &&
                    name.find(".retired-", base.size()) != std::string::npos) {
                    doomed.push_back(directory + "/" + name);
                }
            }
            ::closedir(dir);
            for (const std::string& file : doomed)
                std::remove(file.c_str());
        }
    }

    // A background save that was cut short leaves `.next` behind. If the file
    // names it, the snapshot's rename landed and only the journal's did not:
    // `.next` IS this file's journal, and the old one holds nothing the file
    // does not. Otherwise the save never got as far as the rename, and every
    // line `.next` has was written to the old journal first.
    const std::string next = path + ".next";
    if (fileExists(next)) {
        bool owns = false;
        if (std::FILE* file = std::fopen(next.c_str(), "rb")) {
            std::string header;
            bool complete = false;
            Json parsed;
            std::string error;
            owns = !journalId_.empty() && readJournalLine(file, header, complete) && complete &&
                   Json::parse(header, parsed, error) && parsed.isObject() &&
                   parsed["journal"].asString() == journalId_;
            std::fclose(file);
        }
        if (owns && std::rename(next.c_str(), path.c_str()) == 0) {
            journalNote_ = "journal: finished a save a restart interrupted";
        } else {
            std::remove(next.c_str());
        }
    }
    // Set the aside.
    // Callback time O(bytes), space O(bytes).
    const auto setAside = [&](const char* why) {
        const std::string aside = path + "." + why + "-" + std::to_string(stamp);
        if (std::rename(path.c_str(), aside.c_str()) == 0) {
            journalNote_ = std::string("journal ") + why + ": moved to " + aside;
        } else {
            journalNote_ = std::string("journal ") + why + ": could not move it aside; replacing it";
        }
    };

    std::FILE* file = fileExists(path) ? std::fopen(path.c_str(), "rb") : nullptr;
    if (file == nullptr) {
        if (fileExists(path)) setAside("unreadable");
        if (!startJournal(journalId_)) journalBroken_ = true;
        return;
    }

    std::string line;
    bool complete = false;
    // The header names the snapshot this journal follows. Any other --
    // the journal of a snapshot that has since been replaced (a crash between
    // a save and its startJournal), or the live journal next to an older file
    // an operator restored -- describes changes the file in hand either
    // already has or must not get. Moved aside rather than deleted: it is
    // somebody's data, and nothing here is in a position to judge it.
    bool headerMatches = false;
    if (readJournalLine(file, line, complete) && complete) {
        Json header;
        std::string error;
        headerMatches = Json::parse(line, header, error) && header.isObject() &&
                        header.contains("journal") && header["journal"].isString() &&
                        header["journal"].asString() == journalId_;
    }
    std::uint64_t goodBytes = line.size() + 1;
    if (!headerMatches) {
        // Nothing past a header -- what every clean stop leaves -- holds
        // nothing to keep, so there is nothing to set aside either.
        const bool empty = std::fgetc(file) == EOF;
        std::fclose(file);
        if (!empty) setAside("unused");
        if (!startJournal(journalId_)) journalBroken_ = true;
        return;
    }

    // Lines in order, stopping at the first that is not a whole, parseable
    // one. The last line torn by a death mid-append is the expected case,
    // and what it held was never acknowledged to anybody (flushJournal is
    // called before any byte leaves for a client), so it is simply dropped.
    bool damagedMidFile = false;
    while (readJournalLine(file, line, complete)) {
        Json parsed;
        std::string error;
        if (!complete || !Json::parse(line, parsed, error) || !parsed.isObject()) {
            // Anything after a bad line is a bad line in the MIDDLE: not a
            // torn append, and not something to truncate away.
            damagedMidFile = std::fgetc(file) != EOF;
            break;
        }
        applyJournalLine(root, parsed);
        goodBytes += line.size() + 1;
        ++journalLinesReplayed_;
    }
    std::fclose(file);

    if (damagedMidFile) {
        // What came before the damage is applied and will be in the next
        // snapshot; the original stays beside it for whoever wants the rest.
        setAside("damaged");
        startJournal(journalId_);
        // Broken either way: the lines replayed above are in memory and in the
        // file set aside, not in the new journal, so a snapshot is due now.
        journalBroken_ = true;
        return;
    }
    const double onDisk = journalFileSize(path);
    if (onDisk > static_cast<double>(goodBytes)) {
        journalNote_ =
            "journal: dropped an unfinished last line (" +
            std::to_string(static_cast<long long>(onDisk) - static_cast<long long>(goodBytes)) +
            " bytes) -- the process died mid-append, before anything in it was sent";
    }
    if (::truncate(path.c_str(), static_cast<off_t>(goodBytes)) != 0) {
        setAside("untruncatable");
        startJournal(journalId_);
        journalBroken_ = true; // as above
        return;
    }
    journalFd_ = ::open(path.c_str(), O_WRONLY | O_APPEND);
    if (journalFd_ < 0) journalBroken_ = true;
    journalBytes_ = goodBytes;
}

// Append the journal.
// Time O(bytes), space O(1).
bool Database::appendJournal(const std::string& text) {
    if (!appendWhole(journalFd_, journalBytes_, text)) return false;
    journalUnsynced_ = true;
    // While a background save runs, its journal gets every line as well: it
    // is the one the new file will name. A line it cannot take ends that
    // save, never this append -- the old journal, which did take it, is
    // still the one that counts.
    if (journalNextFd_ >= 0 && !appendWhole(journalNextFd_, journalNextBytes_, text)) {
        saveError_ = "could not append to the new journal";
        abandonBackgroundSave();
    }
    return true;
}

// Check whether the journal is pending.
// Time O(1), space O(1).
bool Database::journalPending() const {
    return players_.anyTouched() || users_.anyTouched() || sessions_.anyTouched() ||
           !patchOrder_.empty() || !touchedTop_.empty() || !journalBacklog_.empty();
}

// Write pending changes to the journal.
// Time O(changes + bytes + T), space O(bytes + S) (including serialization).
bool Database::flushJournal() {
    // A replica's changes are the link's to take (drainReplica).
    if (replica_) return true;
    if (loadFailed_ || path_.empty()) {
        // Nothing will ever be written: just do not let the lists grow.
        players_.forgetTouched();
        users_.forgetTouched();
        sessions_.forgetTouched();
        patches_.clear();
        patchOrder_.clear();
        touchedTop_.clear();
        return false;
    }
    if (!journalPending()) return true;

    std::string& line = journalBacklog_;
    const std::size_t lineStart = line.size();
    line += '{';
    bool any = false;
    // Build the section.
    // Callback time O(bytes), space O(bytes).
    const auto section = [&](const char* name, auto& table, const auto& toJson) {
        if (!table.anyTouched()) return;
        if (any) line += ',';
        any = true;
        line += '"';
        line += name;
        line += "\":{";
        table.takeTouched(line, toJson);
        line += '}';
    };
    if (onRowWritten) {
        for (const std::string& key : players_.touchedKeys())
            onRowWritten(Part::Players, key);
        for (const std::string& key : users_.touchedKeys())
            onRowWritten(Part::Users, key);
        for (const std::string& key : sessions_.touchedKeys())
            onRowWritten(Part::Sessions, key);
        for (const std::string& key : touchedTop_)
            onRowWritten(Part::Tables, key);
    }
    // Before the rows written whole, while they are still marked as such:
    // those carry everything their patches would.
    takePatches(line, any);
    section("players", players_, playerToText);
    if (onAccountWritten && users_.anyTouched()) {
        for (const std::string& key : users_.touchedKeys())
            onAccountWritten(key);
    }
    section("users", users_, accountToText);
    section("sessions", sessions_, sessionToText);
    if (!touchedTop_.empty()) {
        if (any) line += ',';
        any = true;
        line += "\"tables\":{";
        bool first = true;
        for (const std::string& key : touchedTop_) {
            if (!first) line += ',';
            first = false;
            jsonEscapeTo(line, key);
            line += ':';
            if (!std::as_const(otherTop_).contains(key)) {
                line += "null";
                continue;
            }
            auto it = otherTopText_.find(key);
            if (it == otherTopText_.end()) {
                it = otherTopText_.emplace(key, std::as_const(otherTop_)[key].dump(0)).first;
            }
            line += it->second;
            if (onTableWritten) onTableWritten(key, it->second);
        }
        line += '}';
        touchedTop_.clear();
    }
    if (any)
        line += "}\n";
    else
        line.resize(lineStart);

    if (journalBacklog_.empty()) return true;
    if (!appendJournal(journalBacklog_)) {
        journalBroken_ = true;
        return false;
    }
    journalBacklog_.clear();
    return true;
}

// Synchronize the journal.
// Time O(bytes), space O(bytes).
void Database::syncJournal(std::int64_t nowMillis) {
    if (!journalUnsynced_ || journalFd_ < 0) return;
    if (nowMillis - lastJournalSyncMillis_ < kJournalSyncMillis) return;
    // One at a time: on a disk slow enough to still be on the last one, a
    // second would only queue behind it.
    if (journalSyncTicket_ != 0 && pollPathSync(journalSyncTicket_) == 0) return;
    journalSyncTicket_ = startPathSync(journalPath());
    lastJournalSyncMillis_ = nowMillis;
    journalUnsynced_ = false;
}

// Check the wants save now.
// Time O(1), space O(1).
bool Database::wantsSaveNow() const {
    if (loadFailed_ || path_.empty()) return false;
    return journalBroken_ || journalFd_ < 0 || !journalBacklog_.empty() ||
           journalBytes_ > kJournalSaveBytes;
}

// ---------------------------------------------------------------------------
// Database: the background save
// ---------------------------------------------------------------------------

namespace {

// Get the steady time in milliseconds now.
// Time O(1), space O(1).
double steadyMillisNow() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

// Prepare an incremental database save.
// Time O(sections + keyBytes), space O(sections + keyBytes).
bool Database::beginBackgroundSave() {
    if (save_ != nullptr || loadFailed_ || path_.empty()) return false;
    // Everything up to now goes to the old journal, which the old file needs;
    // the new journal starts empty, at this instant.
    flushJournal();

    auto job = std::make_unique<BackgroundSave>();
    job->journalId = crypto::secureRandom().hex(8);
    job->tmpPath = path_ + ".tmp";
    const std::string next = journalPath() + ".next";
    const int nextFd = ::open(next.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
    if (nextFd < 0) {
        saveError_ = "could not create " + next;
        return false;
    }
    std::uint64_t nextBytes = 0;
    int fd = nextFd;
    if (!appendWhole(fd, nextBytes, journalHeader(job->journalId))) {
        if (fd >= 0) ::close(fd);
        std::remove(next.c_str());
        saveError_ = "could not write " + next;
        return false;
    }
    job->fd = ::open(job->tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (job->fd < 0) {
        ::close(fd);
        std::remove(next.c_str());
        saveError_ = "could not create " + job->tmpPath;
        return false;
    }
    journalNextFd_ = fd;
    journalNextBytes_ = nextBytes;

    job->sections = snapshotSections();
    job->staged.reserve(kStagedWriteBytes + 4096);
    save_ = std::move(job);
    // Anything from here on marks it again; a save that fails puts it back.
    dirty_ = false;
    return true;
}

// Abandon the background save.
// Time O(bytes), space O(bytes).
void Database::abandonBackgroundSave() {
    if (save_ == nullptr) return;
    players_.watchCursor(nullptr);
    users_.watchCursor(nullptr);
    sessions_.watchCursor(nullptr);
    if (save_->fd >= 0) ::close(save_->fd);
    // A sync still running on Node's side holds its own descriptor to the
    // staging file; removing the name under it is harmless.
    std::remove(save_->tmpPath.c_str());
    if (journalNextFd_ >= 0) ::close(journalNextFd_);
    journalNextFd_ = -1;
    journalNextBytes_ = 0;
    std::remove((journalPath() + ".next").c_str());
    save_.reset();
    dirty_ = true;
}

// Get the fail background save.
// Time O(bytes), space O(bytes).
Database::SaveProgress Database::failBackgroundSave(const std::string& why) {
    saveError_ = why;
    abandonBackgroundSave();
    return SaveProgress::Failed;
}

// Write the staged.
// Time O(bytes), space O(1).
bool Database::writeStaged() {
    BackgroundSave& job = *save_;
    if (job.staged.empty()) return true;
    std::uint64_t length = job.written;
    if (!appendWhole(job.fd, length, job.staged)) return false;
    job.written = length;
    job.staged.clear();
    return true;
}

// Build the next part of the database snapshot.
// Time O(bytes + rows + T), space O(largestChunk + cacheGrowth + S) (per slice).
bool Database::assembleSlice(double budgetMillis) {
    BackgroundSave& job = *save_;
    const double started = steadyMillisNow();
    // Get the over budget.
    // Callback time O(1), space O(1).
    const auto overBudget = [&] { return steadyMillisNow() - started >= budgetMillis; };
    // Build the key.
    // Callback time O(bytes), space O(bytes).
    const auto key = [&](const std::string& name) {
        job.staged += job.firstKey ? '{' : ',';
        job.firstKey = false;
        jsonEscapeTo(job.staged, name);
        job.staged += ':';
    };
    // One collection, a row at a time, by index -- the table moves the index
    // back for an erase ahead of it (watchCursor). Rows inserted since the
    // start are appended, so they are reached too; a row is read as it is
    // when the walk gets to it.
    // Write the next part of the database snapshot.
    // Callback time O(bytes^2), space O(bytes).
    const auto walk = [&](auto& rows, const auto& toText) -> int { // 1 done, 0 out of time, -1 failed
        if (!job.inTable) {
            key(job.sections[job.section]);
            job.inTable = true;
            job.rowSeparator = '{';
            job.row = 0;
            rows.watchCursor(&job.row);
        }
        int sinceClock = 0;
        while (job.row < rows.keys().size()) {
            const std::string& rowKey = rows.keys()[job.row];
            job.staged += job.rowSeparator;
            job.rowSeparator = ',';
            jsonEscapeTo(job.staged, rowKey);
            job.staged += ':';
            job.staged += rows.text(rowKey, toText);
            ++job.row;
            const bool full = job.staged.size() >= kStagedWriteBytes;
            if (full && !writeStaged()) return -1;
            if (full || ++sinceClock >= 16 || budgetMillis <= 0) {
                sinceClock = 0;
                if (overBudget()) return 0;
            }
        }
        job.staged += job.rowSeparator == '{' ? "{}" : "}";
        rows.watchCursor(nullptr);
        job.inTable = false;
        return 1;
    };

    while (job.section < job.sections.size()) {
        const std::string& name = job.sections[job.section];
        int state = 1;
        if (name == "players")
            state = walk(players_, playerToText);
        else if (name == "users")
            state = walk(users_, accountToText);
        else if (name == "sessions")
            state = walk(sessions_, sessionToText);
        else {
            auto it = otherTopText_.find(name);
            if (it == otherTopText_.end()) {
                it = otherTopText_.emplace(name, std::as_const(otherTop_)[name].dump(0)).first;
            }
            key(name);
            job.staged += it->second;
        }
        // What is staged and not yet written waits for the next slice: a
        // write is only made once there is a worthwhile amount of it.
        if (state < 0) return false;
        if (state == 0) return true;
        ++job.section;
        if (job.staged.size() >= kStagedWriteBytes && !writeStaged()) return false;
        if (overBudget()) return true;
    }
    key("journal");
    jsonEscapeTo(job.staged, job.journalId);
    job.staged += '}';
    if (!writeStaged()) return false;
    job.assembled = true;
    return true;
}

// Advance the pending database save.
// Time O(bytes + T), space O(bytes + S).
Database::SaveProgress Database::serviceBackgroundSave(double budgetMillis) {
    if (save_ == nullptr) return SaveProgress::Idle;
    BackgroundSave& job = *save_;

    if (!job.assembled) {
        if (!assembleSlice(budgetMillis)) return failBackgroundSave("could not write " + job.tmpPath);
        if (!job.assembled) return SaveProgress::Running;
        // Checked before it counts, as save() checks: a short file is what a
        // full disk leaves.
        const bool closed = ::close(job.fd) == 0;
        job.fd = -1;
        struct stat info{};
        if (!closed || ::stat(job.tmpPath.c_str(), &info) != 0 ||
            static_cast<std::uint64_t>(info.st_size) != job.written) {
            return failBackgroundSave("the staged file is not the size written");
        }
        job.syncTicket = startPathSync(job.tmpPath);
    }

    const int synced = pollPathSync(job.syncTicket);
    if (synced == 0) return SaveProgress::Running;
    if (synced != 1) return failBackgroundSave("could not sync " + job.tmpPath);
    return finishBackgroundSave();
}

// Finish the background save.
// Time O(bytes), space O(bytes).
Database::SaveProgress Database::finishBackgroundSave() {
    BackgroundSave& job = *save_;
    // Its data already on the disk, and the old file kept alive under another
    // name until Node's pool deletes it: a metadata change, and quick.
    if (!renameRetiring(job.tmpPath, path_, path_ + ".retired-" + job.journalId)) {
        return failBackgroundSave("could not rename " + job.tmpPath);
    }
    lastSaveBytes_ = static_cast<std::size_t>(job.written);
    journalId_ = job.journalId;
    // The file now names the new journal; its lines go on in it alone. The
    // backlog stays: lines that could not be appended anywhere are still
    // in order, and the new journal replays them as well as the old would.
    const std::string next = journalPath() + ".next";
    if (renameRetiring(next, journalPath(), journalPath() + ".retired-" + job.journalId)) {
        closeJournal();
        journalFd_ = journalNextFd_;
        journalBytes_ = journalNextBytes_;
        journalUnsynced_ = true;
        journalBroken_ = false;
    } else {
        // load() still finds `.next` and takes it; but nothing may be appended
        // to the old journal, which names the old file. Until a save makes it
        // right, lines wait in the backlog.
        closeJournal();
        if (journalNextFd_ >= 0) ::close(journalNextFd_);
        journalBroken_ = true;
    }
    // Both renames durable: on Node's thread pool, since this is on the tick.
    syncDirectoryOf(path_, false);
    journalNextFd_ = -1;
    journalNextBytes_ = 0;
    save_.reset();
    return SaveProgress::Saved;
}

// Find the backup directory.
// Time O(bytes), space O(bytes).
std::string Database::backupDirectoryFor(const std::string& databasePath) {
    // One level above the runtime directory, which is what puts snapshots
    // outside dist/ and therefore out of reach of a redeploy that replaces it.
    const std::size_t slash = databasePath.find_last_of('/');
    // A bare `inventory.json`: the working directory IS the level above.
    if (slash == std::string::npos) return "db_backups";
    // A database at the very root ("/inventory.json") has no level above.
    if (slash == 0) return "/db_backups";
    const std::string directory = databasePath.substr(0, slash);
    const std::size_t parent = directory.find_last_of('/');
    // A single relative component ("dist/inventory.json"), so again the
    // working directory.
    if (parent == std::string::npos) return "db_backups";
    // A single ABSOLUTE component ("/tmp/inventory.json"). The level above is
    // the filesystem root, which is not a place anything writes; the database's
    // own directory is as far up as this can usefully go.
    if (parent == 0) return directory + "/db_backups";
    return directory.substr(0, parent) + "/db_backups";
}

// Match the name against this server's snapshots.
// Time O(bytes), space O(bytes).
bool Database::isOwnSnapshotName(const std::string& name) {
    // inventory-YYYY-MM-DDTHH-MM-SS-mmmZ-<label>.snapshot.json, exactly as
    // backup() spells it below: the time in one fixed shape, then a label of
    // one to forty of [a-z0-9_-]. Strict on purpose. A pattern that merely
    // started and ended right would also take a copy an operator named to
    // look like one, and the cost of a miss is only a file nobody prunes.
    static const std::string prefix = "inventory-";
    static const std::string suffix = kSnapshotSuffix;
    static const char shape[] = "dddd-dd-ddTdd-dd-dd-dddZ-";
    const std::size_t stampLength = sizeof shape - 1;
    if (name.size() <= prefix.size() + stampLength + suffix.size()) return false;
    if (name.compare(0, prefix.size(), prefix) != 0) return false;
    if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) return false;
    for (std::size_t i = 0; i < stampLength; ++i) {
        const char c = name[prefix.size() + i];
        if (shape[i] == 'd' ? !(c >= '0' && c <= '9') : c != shape[i]) return false;
    }
    const std::size_t labelStart = prefix.size() + stampLength;
    const std::size_t labelLength = name.size() - suffix.size() - labelStart;
    if (labelLength == 0 || labelLength > 40) return false;
    for (std::size_t i = labelStart; i < labelStart + labelLength; ++i) {
        const char c = name[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// Write a backup of the database.
// Time O(rows + bytes + T), space O(largestChunk + backups + S) (including pretty printing and pruning).
bool Database::backup(const std::string& label, BackupInfo& out, std::string& errorOut) {
    // Same latch as save(): the in-memory database is the empty default when a
    // load fails, and a "backup" of that is a file that looks like a rescue and
    // is total account loss.
    if (loadFailed_) {
        errorOut = "the database failed to load; refusing to snapshot an empty one";
        return false;
    }

    std::string safeLabel;
    for (const char c : lowerCase(label)) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (ok)
            safeLabel.push_back(c);
        else if (!safeLabel.empty() && safeLabel.back() != '-')
            safeLabel.push_back('-');
        if (safeLabel.size() >= 40) break;
    }
    while (!safeLabel.empty() && safeLabel.back() == '-')
        safeLabel.pop_back();
    if (safeLabel.empty()) safeLabel = "manual";

    const std::string directory = backupDirectory();
    if (::mkdir(directory.c_str(), 0755) != 0 && errno != EEXIST) {
        errorOut = "could not create " + directory;
        return false;
    }

    // The reference's `new Date().toISOString()` with ':' and '.' replaced,
    // because a colon is not a filename character everywhere this runs.
    const std::int64_t millis = nowMillis();
    const std::int64_t days = millis / 86400000 - (millis % 86400000 < 0 ? 1 : 0);
    std::int64_t rest = millis - days * 86400000;
    char stamp[64];
    std::snprintf(stamp, sizeof stamp, "%sT%02d-%02d-%02d-%03dZ", civilFromDays(days).c_str(),
                  static_cast<int>(rest / 3600000), static_cast<int>(rest / 60000 % 60),
                  static_cast<int>(rest / 1000 % 60), static_cast<int>(rest % 1000));

    const std::string file = directory + "/inventory-" + stamp + "-" + safeLabel + kSnapshotSuffix;
    std::FILE* handle = std::fopen(file.c_str(), "wb");
    if (handle == nullptr) {
        errorOut = "could not open " + file;
        return false;
    }
    const auto written = writeSnapshot({}, SnapshotFormat::Pretty, writeToFile(handle));
    const bool flushed = std::fflush(handle) == 0;
    if (flushed) syncDescriptor(::fileno(handle));
    const bool closed = std::fclose(handle) == 0;

    struct stat info{};
    if (written == 0 || !flushed || !closed || ::stat(file.c_str(), &info) != 0 ||
        static_cast<std::size_t>(info.st_size) != written) {
        std::remove(file.c_str());
        errorOut = "the snapshot did not write in full";
        return false;
    }

#ifdef __EMSCRIPTEN__
    // Closed, not open, when the host cannot vouch for it. Every check above
    // passes on MEMFS, which is where a directory nothing mounted lands -- and
    // until server/main.cpp mounted this one, that was every Node server's
    // db_backups: `backup_db` and `update`'s mandatory first step reported a
    // real-looking path, and the snapshot went with the restart it was taken
    // for. A refusal here is what stops `update` going ahead on one. The
    // offline page has no host at all: only its database file is mirrored to
    // browser storage, so a snapshot there would be gone at the next reload,
    // and it is refused in the same way, in words that fit.
    const double onHost = hostFileSize(file);
    if (onHost != static_cast<double>(written)) {
        std::remove(file.c_str());
        errorOut = onHost == -2
                       ? std::string("this build keeps its database in browser storage and has no "
                                     "disk to keep a snapshot on")
                       : "the snapshot did not reach the host's disk (" + directory +
                             " is not mounted from it), so it would not survive a restart";
        return false;
    }
#endif

    out.file = file;
    out.bytes = written;
    out.modifiedMillis = millis;

    // Pruning is best-effort: it must never turn a good backup into a failure.
    // And it reaches only this server's own snapshots, by name: the directory
    // also holds the TypeScript server's, under the old pattern, and whatever
    // an operator keeps there, and neither is this server's to delete. Those
    // are listed and left alone, so they do not count towards the thirty.
    std::vector<BackupInfo> own;
    for (BackupInfo& info : listBackups()) {
        const std::size_t slash = info.file.find_last_of('/');
        if (isOwnSnapshotName(slash == std::string::npos ? info.file : info.file.substr(slash + 1))) {
            own.push_back(std::move(info));
        }
    }
    for (std::size_t i = kMaxDatabaseBackups; i < own.size(); ++i) {
        std::remove(own[i].file.c_str());
    }
    return true;
}

// List the backups.
// Time O(files + backups * log backups), space O(backups).
std::vector<Database::BackupInfo> Database::listBackups() const {
    std::vector<BackupInfo> out;
    const std::string directory = backupDirectory();
    DIR* dir = ::opendir(directory.c_str());
    if (dir == nullptr) return out;
    while (const dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name.rfind("inventory-", 0) != 0) continue;
        if (name.size() < 5 || name.compare(name.size() - 5, 5, ".json") != 0) continue;
        const std::string full = directory + "/" + name;
        struct stat info{};
        if (::stat(full.c_str(), &info) != 0) continue;
        out.push_back({full, static_cast<std::size_t>(info.st_size),
                       static_cast<std::int64_t>(info.st_mtime) * 1000});
    }
    ::closedir(dir);
    // Newest first, which is the order somebody looking for the last good one
    // wants to read.
    // Compare entries by modified time in milliseconds and file.
    // Callback time O(bytes), space O(1).
    std::sort(out.begin(), out.end(), [](const BackupInfo& a, const BackupInfo& b) {
        if (a.modifiedMillis != b.modifiedMillis) return a.modifiedMillis > b.modifiedMillis;
        return a.file > b.file;
    });
    return out;
}

// Check the maybe save.
// Time O(T), space O(S) (including save()).
bool Database::maybeSave(std::int64_t nowMillis) {
    if (!dirty_ || loadFailed_ || path_.empty()) return false;
    if (everWrote_ && nowMillis - lastWriteMillis_ < kMinWriteIntervalMillis) return false;
    const bool ok = save();
    // The stamp moves even on failure: a disk that is refusing writes must not
    // be retried every tick. The record stays dirty, so the next window tries
    // again and nothing is lost.
    lastWriteMillis_ = nowMillis;
    everWrote_ = true;
    return ok;
}

// Read the clock in milliseconds.
// Time O(1), space O(1).
std::int64_t Database::nowMillis() const {
    if (clock_) return clock_();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// ---------------------------------------------------------------------------
// Database: accounts
// ---------------------------------------------------------------------------

// Index the user.
// Time O(bytes), space O(bytes) (expected).
void Database::indexUser(const std::string& storedKey, const Account& account) {
    // emplace, not assignment: a legacy file may contain both "Bob" and "bob"
    // as separate accounts. Both records are kept -- deleting one on load
    // would be data loss -- and the first spelling wins the lookup. New
    // registrations can no longer create that situation.
    usersByLowerName_.emplace(lowerCase(storedKey), storedKey);
    if (!account.id.empty()) usersById_.emplace(account.id, storedKey);
    if (!account.id.empty() && !account.createdFromHash.empty()) {
        usersByCreator_[account.createdFromHash].push_back(account.id);
    }
}

// Find an account by username.
// Time O(keyBytes), space O(1) (expected).
Account* Database::findUser(const std::string& username) {
    if (username.empty()) return nullptr;
    if (Account* exact = users_.find(username)) return exact;
    auto it = usersByLowerName_.find(lowerCase(username));
    if (it == usersByLowerName_.end()) return nullptr;
    return users_.find(it->second);
}

// Find an account by username.
// Time O(keyBytes), space O(1) (expected).
const Account* Database::findUser(const std::string& username) const {
    // Through the const Table::find, which leaves the row's cached text alone:
    // a read must not cost the next save a re-serialise of the row.
    if (username.empty()) return nullptr;
    if (const Account* exact = users_.find(username)) return exact;
    auto it = usersByLowerName_.find(lowerCase(username));
    if (it == usersByLowerName_.end()) return nullptr;
    return users_.find(it->second);
}

// Find an account by user ID.
// Time O(keyBytes), space O(1) (expected).
Account* Database::findUserById(const std::string& userId) {
    auto it = usersById_.find(userId);
    if (it == usersById_.end()) return nullptr;
    return users_.find(it->second);
}

// Find an account by user ID.
// Time O(keyBytes), space O(1) (expected).
const Account* Database::findUserById(const std::string& userId) const {
    auto it = usersById_.find(userId);
    if (it == usersById_.end()) return nullptr;
    return users_.find(it->second);
}

// Get the canonical username.
// Time O(bytes), space O(bytes).
std::string Database::canonicalUsername(const std::string& username) const {
    const Account* account = findUser(username);
    return account ? account->username : std::string();
}

// Validate the username.
// Time O(bytes + T), space O(S) (including blockedWordInName()).
bool Database::validUsername(const std::string& username, std::string& reasonOut,
                             const ChatTerms& terms) {
    if (username.size() < 3 || username.size() > 16) {
        reasonOut = "Username must be 3 to 16 characters.";
        return false;
    }
    // Names are drawn on nameplates and typed at admin commands, so anything
    // that can be mistaken for a different name -- spaces, combining marks,
    // control characters, right-to-left overrides -- is refused at the door
    // rather than sanitised at every place a name is used.
    for (char c : username) {
        const bool allowed =
            (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!allowed) {
            reasonOut = "Username may only contain letters, digits and underscore.";
            return false;
        }
    }
    // A leading digit or symbol makes a name that reads like a system message
    // in chat, so require it to start with a letter.
    const char first = username[0];
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z'))) {
        reasonOut = "Username must start with a letter.";
        return false;
    }
    // Refused, as a chat line with the word in it is, and likewise logged
    // with the word, which is how an admin tells a false match from a real
    // one; the player is not shown it. Only asked of a new name: an account
    // that already holds one signs in without coming through here.
    if (const std::string word = blockedWordInName(username, terms); !word.empty()) {
        std::printf("[names] refused the username \"%s\" (\"%s\")\n", username.c_str(), word.c_str());
        reasonOut = "That username is not allowed. Pick another.";
        return false;
    }
    return true;
}

// Validate the password.
// Time O(bytes), space O(1).
bool Database::validPassword(const std::string& password, std::string& reasonOut) {
    if (password.size() < 8) {
        reasonOut = "Password must be at least 8 characters.";
        return false;
    }
    // bcrypt silently ignores everything past its 72nd byte. Accepting a
    // longer password would mean anyone who typed the first 72 characters got
    // in -- so the limit is enforced here, where it can be explained, rather
    // than hidden inside the hash.
    if (password.size() > crypto::kBcryptMaxPasswordBytes) {
        reasonOut = "Password must be at most 72 bytes.";
        return false;
    }
    for (char c : password) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte == 0x7F) {
            reasonOut = "Password may not contain control characters.";
            return false;
        }
    }
    return true;
}

// Set the password cost.
// Time O(1), space O(1).
void Database::setPasswordCost(int cost) {
    passwordCost_ = clamp(cost, crypto::kBcryptMinCost, crypto::kBcryptMaxCost);
}

// Create a new user ID.
// Time O(bytes), space O(1) (expected, amortized).
std::string Database::newUserId() {
    static const char kAlphabet[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    for (int attempt = 0; attempt < 64; ++attempt) {
        std::uint8_t raw[12];
        crypto::secureRandom().bytes(raw, sizeof(raw));
        std::string id;
        id.reserve(sizeof(raw));
        // The modulo bias is real and irrelevant: an id has to be unique, not
        // uniform, and 12 base-36 characters is ~62 bits either way.
        for (std::uint8_t byte : raw)
            id.push_back(kAlphabet[byte % 36]);
        if (usersById_.find(id) == usersById_.end()) return id;
    }
    return {};
}

// Get the server secret.
// Time O(bytes + log fields + items), space O(bytes) (expected, amortized).
std::string Database::serverSecret() {
    std::string salt = otherTop_["ipSalt"].asString();
    if (salt.empty()) {
        salt = crypto::secureRandom().hex(16);
        otherTop_["ipSalt"] = Json(salt);
        otherTopText_.erase("ipSalt");
        touchTop("ipSalt");
        if (std::find(topKeyOrder_.begin(), topKeyOrder_.end(), "ipSalt") == topKeyOrder_.end()) {
            topKeyOrder_.push_back("ipSalt");
        }
        markDirty();
    }
    return salt;
}

// Get the account address hash.
// Time O(bytes + log fields + items), space O(bytes).
std::string Database::accountAddressHash(const std::string& addressKey) {
    if (addressKey.empty()) return {};
    const std::string salt = serverSecret();
    // Same construction the TypeScript server's database.accountAddressHash
    // used, so the createdFromHash values it stored still count against the
    // address that made them.
    return crypto::sha256Hex(salt + "|" + addressKey).substr(0, 24);
}

// Get the creator standing.
// Time O(items * bytes + T), space O(1) (expected).
Database::CreatorStanding Database::creatorStanding(const std::string& addressHash,
                                                    std::int64_t idleWindowMillis,
                                                    std::int64_t standingWindowMillis) const {
    CreatorStanding standing;
    if (addressHash.empty()) return standing;
    const auto made = usersByCreator_.find(addressHash);
    if (made == usersByCreator_.end()) return standing;
    const std::int64_t now = nowMillis();
    for (auto it = made->second.rbegin(); it != made->second.rend(); ++it) {
        const Account* account = findUserById(*it);
        // An account the editor has since restamped is not this address's.
        if (account == nullptr || account->createdFromHash != addressHash) continue;
        if (account->createdAtMillis < now - standingWindowMillis) break;
        const PlayerRecord* record = findProgress(*it);
        if (record != nullptr && !isStarterProgress(*record))
            ++standing.played;
        else if (account->createdAtMillis >= now - idleWindowMillis)
            ++standing.idleToday;
    }
    return standing;
}

// Create a user account.
// Time O(T), space O(S) (including createAccount()).
CreateResult Database::createUser(const std::string& username, const std::string& password,
                                  const std::string& createdFromHash) {
    return createAccount(username, password, createdFromHash, passwordCost_);
}

// Create the account.
// Time O(bytes + T), space O(bytes + S).
CreateResult Database::createAccount(const std::string& username, const std::string& password,
                                     const std::string& createdFromHash, int cost) {
    CreateResult result;
    if (!validUsername(username, result.reason, chatTerms_)) {
        result.status = CreateStatus::UsernameInvalid;
        return result;
    }
    if (!validPassword(password, result.reason)) {
        result.status = CreateStatus::PasswordInvalid;
        return result;
    }
    if (findUser(username) != nullptr) {
        result.status = CreateStatus::UsernameTaken;
        result.reason = "that name is already registered";
        return result;
    }
    const std::string id = newUserId();
    if (id.empty()) {
        result.status = CreateStatus::ServerError;
        result.reason = "could not allocate an account id";
        return result;
    }

    Account& account = users_.insert(username);
    account.id = id;
    account.username = username;
    account.passwordHash = crypto::bcryptHash(password, cost);
    account.createdAtMillis = nowMillis();
    account.createdFromHash = createdFromHash;
    indexUser(username, account);
    // Give the account its (empty) progress row now, so `players` and `users`
    // never disagree about who exists.
    players_.insert(id);
    markDirty();

    result.account = &account;
    return result;
}

// Check for a guest username.
// Time O(items), space O(1).
bool Database::isGuestUsername(const std::string& username) {
    if (username.size() != 12 || username.compare(0, 4, "User") != 0) return false;
    for (std::size_t i = 4; i < username.size(); ++i) {
        if (username[i] < '0' || username[i] > '9') return false;
    }
    return true;
}

// Create the guest.
// Time O(bytes + T), space O(bytes + S).
CreateResult Database::createGuest(const std::string& createdFromHash) {
    CreateResult result;
    // Eight digits, zero-padded: the browser build's `User\d{8}`, which is the
    // shape `/admin delete_guests` sweeps. A collision is a retry, not a
    // refusal -- a hundred million names is room enough that a few draws
    // always land, and the loop is bounded so a full namespace cannot hang
    // the tick.
    std::string username;
    for (int attempt = 0; attempt < 64 && username.empty(); ++attempt) {
        std::uint8_t raw[4];
        crypto::secureRandom().bytes(raw, sizeof(raw));
        const std::uint32_t draw = (static_cast<std::uint32_t>(raw[0]) << 24) |
                                   (static_cast<std::uint32_t>(raw[1]) << 16) |
                                   (static_cast<std::uint32_t>(raw[2]) << 8) | raw[3];
        char digits[9];
        std::snprintf(digits, sizeof digits, "%08u", static_cast<unsigned>(draw % 100000000u));
        const std::string candidate = std::string("User") + digits;
        if (findUser(candidate) == nullptr) username = candidate;
    }
    if (username.empty()) {
        result.status = CreateStatus::ServerError;
        result.reason = "could not find a free guest name";
        return result;
    }

    // 32 random bytes, hex: a password with nobody to type it, so its only job
    // is to be unguessable. It passes validPassword (64 printable bytes) and is
    // then forgotten -- createUser hashes it and nothing keeps the text.
    result = createAccount(username, crypto::secureRandom().hex(32), createdFromHash,
                           crypto::kBcryptMinCost);
    if (result.ok() && result.account != nullptr) {
        result.account->guest = true;
        result.account->passwordChosen = false;
    }
    return result;
}

// Rename the user.
// Time O(keys * bytes + T), space O(bytes + S) (expected).
bool Database::renameUser(const std::string& userId, const std::string& username,
                          std::string& reasonOut, bool keepGuest) {
    auto stored = usersById_.find(userId);
    if (stored == usersById_.end()) {
        reasonOut = "That account no longer exists.";
        return false;
    }
    const std::string oldKey = stored->second;
    if (!validUsername(username, reasonOut, chatTerms_)) return false;
    if (isGuestUsername(username)) {
        reasonOut = "That name is kept for guest accounts. Pick another.";
        return false;
    }
    // Any other account, in any case: "Bob" and "bob" side by side is the
    // impersonation findUser's case-blindness exists to stop. The account's
    // own row does not count -- but a guest renaming itself to its own name is
    // refused above anyway, by the guest shape.
    const Account* holder = std::as_const(*this).findUser(username);
    if (holder != nullptr && holder->id != userId) {
        reasonOut = "That username is taken.";
        return false;
    }

    if (!users_.rekey(oldKey, username)) {
        reasonOut = "That username is taken.";
        return false;
    }
    Account* account = users_.find(username);
    account->username = username;
    if (!keepGuest) account->guest = false;
    // Only when the lower-case entry was this row's: a legacy file can hold
    // "Bob" and "bob" as two accounts, and the other one owns the lookup then.
    const auto lower = usersByLowerName_.find(lowerCase(oldKey));
    if (lower != usersByLowerName_.end() && lower->second == oldKey) {
        usersByLowerName_.erase(lower);
    }
    usersByLowerName_[lowerCase(username)] = username;
    usersById_[userId] = username;

    // Every token the account holds names it, and resolveSession drops one
    // whose name no longer finds the account -- so without this, picking a
    // name would sign the player out everywhere at their next resume.
    for (const std::string& tokenHash : sessions_.keys()) {
        const Session* session = std::as_const(sessions_).find(tokenHash);
        if (session == nullptr || session->userId != userId) continue;
        sessions_.find(tokenHash)->username = username;
    }
    markDirty();
    return true;
}

// Erase the user.
// Time O(n^2 + T), space O(bytes + keys + S) (including findUser() and erase()).
bool Database::eraseUser(const std::string& username) {
    // Resolve through findUser so any spelling works, then delete by the key
    // the account is actually STORED under -- a legacy file may hold both
    // "Bob" and "bob", and erasing the typed spelling would take the wrong one
    // or nothing at all.
    const Account* account = findUser(username);
    if (account == nullptr) return false;
    const std::string storedKey = account->username;
    const std::string userId = account->id;

    // Sessions first, while the account is still there to match against: a
    // token outliving its account resolves to nothing anyway, and leaving the
    // orphans in the file only means writing rubbish that the next load has to
    // step over.
    std::vector<std::string> doomedTokens;
    for (const std::string& tokenHash : sessions_.keys()) {
        const Session* session = std::as_const(sessions_).find(tokenHash);
        if (session != nullptr && session->userId == userId) doomedTokens.push_back(tokenHash);
    }
    for (const std::string& tokenHash : doomedTokens)
        sessions_.erase(tokenHash);

    if (const auto made = usersByCreator_.find(account->createdFromHash);
        made != usersByCreator_.end()) {
        auto& ids = made->second;
        ids.erase(std::remove(ids.begin(), ids.end(), userId), ids.end());
        if (ids.empty()) usersByCreator_.erase(made);
    }
    users_.erase(storedKey);
    if (!userId.empty()) players_.erase(userId);
    usersByLowerName_.erase(lowerCase(storedKey));
    if (!userId.empty()) usersById_.erase(userId);
    markDirty();
    return true;
}

// Check for a starter progress.
// Time O(slots + log fields), space O(1).
bool Database::isStarterProgress(const PlayerRecord& record) {
    if (record.totalXp > 0) return false;
    // A skin is account content somebody chose; it outranks the sweep.
    if (record.renderFlags != 0) return false;
    if (!record.equippedSkinId.empty()) return false;

    // The starter inventory is exactly {common: {petal_basic: 5}}. Anything
    // else -- a second rarity, a second petal, or a different count -- means
    // this account picked something up.
    if (record.inventory.isObject() && !record.inventory.keys().empty()) {
        if (record.inventory.keys().size() > 1) return false;
        const std::string& rarity = record.inventory.keys().front();
        if (rarity != "common") return false;
        const Json& items = record.inventory[rarity];
        if (!items.isObject()) return false;
        if (items.keys().size() > 1) return false;
        if (items.keys().size() == 1) {
            const std::string& key = items.keys().front();
            if (key != "petal_basic" || PlayerRecord::stackCount(items[key]) != 5) return false;
        }
    }

    for (const std::optional<StoredItem>& slot : record.loadout) {
        if (!slot.has_value()) continue;
        if (slot->petalType != "basic" || slot->rarity != Rarity::Common) return false;
    }
    return true;
}

// Check the supplied password.
// Time O(bytes + rounds + passwordBytes), space O(bytes).
bool Database::verifyPassword(const std::string& username, const std::string& password) {
    Account* account = findUser(username);
    if (!account) return false;

    bool ok = false;
    if (crypto::isBcryptHash(account->passwordHash)) {
        // The stored value's shape decides, not the isPlainText flag: the old
        // server tested `startsWith('$2b$')` and so mistook every $2a$ hash
        // for a plaintext password. A bcrypt hash is never something a player
        // typed, so this branch is always the right one when it matches.
        ok = crypto::bcryptVerify(password, account->passwordHash);
    } else {
        ok = crypto::constantTimeEquals(account->passwordHash, password);
        if (ok) {
            // The one moment the plaintext is available. Upgrade in place; the
            // account never stores a bare password again.
            account->passwordHash = crypto::bcryptHash(password, passwordCost_);
            account->isPlainText = false;
        }
    }
    if (!ok) return false;

    account->lastActiveAtMillis = nowMillis();
    markDirty();
    return true;
}

// Change the account password.
// Time O(bytes + rounds + passwordBytes), space O(bytes).
bool Database::setPassword(const std::string& username, const std::string& password,
                           std::string& reasonOut) {
    // An admin's password never changes from inside the running server, by
    // its owner, by another admin of any tier, or by anything else that ends
    // up here: a bug in some handler, a forged request, memory an exploit has
    // corrupted into calling this. Who holds an admin account is decided on
    // the server's own machine, like the flag itself (admin_db.cpp), so to
    // change one: take `admin` off the account in the file, change the
    // password, and put the flag back. Asked first and on the stored flag, so
    // the answer is the same whatever password came with the request. The
    // const lookup, as a refusal changes nothing (Database::Table).
    if (const Account* stored = std::as_const(*this).findUser(username);
        stored != nullptr && stored->admin) {
        reasonOut = kAdminPasswordLocked;
        return false;
    }
    if (!validPassword(password, reasonOut)) return false;

    Account* account = findUser(username);
    if (!account) {
        reasonOut = "no such account";
        return false;
    }

    account->passwordHash = crypto::bcryptHash(password, passwordCost_);
    // An account imported with a bare password stops being one here, the same
    // way a successful verify upgrades it: whatever the record was before, it
    // holds a hash now and the flag has to say so.
    account->isPlainText = false;
    // A guest's random password is replaced by one somebody typed -- its owner
    // through ChangePassword, or an admin who will tell them -- so from here a
    // change asks for the current one like any other account's.
    account->passwordChosen = true;
    markDirty();
    return true;
}

// ---------------------------------------------------------------------------
// Database: sessions
// ---------------------------------------------------------------------------

// Create the session.
// Time O(bytes + T), space O(bytes + S).
std::string Database::createSession(const std::string& userId, const std::string& username) {
    // 32 bytes: a token has to be unguessable in the whole keyspace, since a
    // guess is a login. Hex rather than base64 so it survives being pasted
    // into a URL, a header, or a support ticket unchanged.
    const std::string token = crypto::secureRandom().hex(32);
    const std::string tokenHash = crypto::sha256Hex(token);
    const std::int64_t now = nowMillis();

    pruneExpiredSessions();

    Session& session = sessions_.insert(tokenHash);
    session.tokenHash = tokenHash;
    session.userId = userId;
    session.username = username;
    session.createdAtMillis = now;
    session.expiresAtMillis = now + kSessionTtlMillis;
    markDirty();
    return token;
}

// Resolve the session.
// Time O(bytes + T), space O(S).
const Database::Session* Database::resolveSession(const std::string& token) {
    if (token.empty()) return nullptr;
    const std::string tokenHash = crypto::sha256Hex(token);
    Session* session = sessions_.find(tokenHash);
    if (!session) return nullptr;

    const std::int64_t now = nowMillis();
    if (session->expiresAtMillis <= now) {
        sessions_.erase(tokenHash);
        markDirty();
        return nullptr;
    }
    // The account may have been renamed or deleted since the token was issued.
    // A session must never resurrect an account or land on a different one
    // that has since taken the name.
    Account* account = findUser(session->username);
    if (!account || account->id != session->userId) {
        sessions_.erase(tokenHash);
        markDirty();
        return nullptr;
    }

    // The token is the only key to an account with no chosen password, so it
    // lapses after thirty days of NOT being used rather than thirty days from
    // the day it was issued. An account with a password keeps the fixed term:
    // its owner can always sign in again.
    if (!account->passwordChosen) session->expiresAtMillis = now + kSessionTtlMillis;

    account->lastActiveAtMillis = now;
    markDirty();
    return session;
}

// Revoke the session.
// Time O(T), space O(S) (including erase() and sha256Hex()).
void Database::revokeSession(const std::string& token) {
    if (token.empty()) return;
    if (sessions_.erase(crypto::sha256Hex(token))) markDirty();
}

// Revoke the sessions for user.
// Time O(strings + keys * bytes + T), space O(keys + S) (including erase()).
int Database::revokeSessionsForUser(const std::string& username) {
    const int removed = sessions_.eraseIf([username](const Session& s) { return s.username == username; });
    if (removed) markDirty();
    return removed;
}

// Remove stale the expired sessions.
// Time O(keys + strings + T), space O(keys + S) (including erase()).
int Database::pruneExpiredSessions() {
    const std::int64_t now = nowMillis();
    const int removed = sessions_.eraseIf([now](const Session& s) { return s.expiresAtMillis <= now; });
    if (removed) markDirty();
    return removed;
}

// ---------------------------------------------------------------------------
// Database: progress
// ---------------------------------------------------------------------------

// Get the progress.
// Time O(1), space O(1).
PlayerRecord& Database::progress(const std::string& userId) {
    const bool fresh = players_.find(userId) == nullptr;
    PlayerRecord& record = players_.insert(userId);
    if (fresh) markDirty();
    return record;
}

// Patch the row.
// Time O(log fields + bytes), space O(1) (expected, amortized).
PlayerRecord* Database::patchRow(const std::string& userId, RowPatch*& patch) {
    patch = nullptr;
    if (replica_ || players_.isTouched(userId)) return players_.findKeepingParts(userId);
    if (const PlayerRecord* row = std::as_const(players_).find(userId)) {
        // playerToText writes such a row from its tree, where an unknown key
        // of the same name takes the place of the real one: no part of it is
        // where a patch would put it.
        if (row->extra.isObject() &&
            (row->extra.contains("inventory") || row->extra.contains("mobKills"))) {
            return players_.findKeepingParts(userId);
        }
    }
    PlayerRecord* record = players_.findPatching(userId);
    if (record == nullptr) return nullptr;
    auto [it, fresh] = patches_.try_emplace(userId);
    if (fresh) patchOrder_.push_back(userId);
    patch = &it->second;
    return record;
}

// Collect the pending database changes.
// Time O(changes + bytes + T), space O(bytes + S) (including row conversion).
void Database::takePatches(std::string& line, bool& any) {
    if (patchOrder_.empty()) return;
    bool opened = false;
    for (const std::string& key : patchOrder_) {
        auto found = patches_.find(key);
        if (found == patches_.end()) continue;
        // Gone, or written whole in this very line.
        if (players_.isTouched(key)) continue;
        const PlayerRecord* record = std::as_const(players_).find(key);
        if (record == nullptr) continue;
        const RowPatch& patch = found->second;
        if (onRowWritten) onRowWritten(Part::Players, key);

        line += opened ? "," : (any ? ",\"patch\":{" : "\"patch\":{");
        opened = true;
        any = true;
        jsonEscapeTo(line, key);
        line += ':';
        char separator = '{';
        // Build the field.
        // Callback time O(bytes), space O(bytes).
        const auto field = [&](const char* name) {
            line += separator;
            separator = ',';
            line += '"';
            line += name;
            line += "\":";
        };
        if (patch.progress) {
            field("totalXP");
            Json(record->totalXp).dumpTo(line, 0, 0);
            field("mazeTotalXP");
            Json(record->mazeTotalXp).dumpTo(line, 0, 0);
            field("stars");
            Json(record->stars).dumpTo(line, 0, 0);
        }
        if (!patch.kills.empty()) {
            field("kills");
            char inner = '[';
            for (const auto& [mob, tier] : patch.kills) {
                line += inner;
                inner = ',';
                line += '[';
                jsonEscapeTo(line, mob);
                line += ',';
                jsonEscapeTo(line, tier);
                line += ',';
                record->mobKills[mob][tier].dumpTo(line, 0, 0);
                line += ']';
            }
            line += ']';
        }
        if (!patch.tiers.empty()) {
            field("tiers");
            PlayerRecord::RenderedParts& parts = record->rendered;
            char inner = '{';
            for (const std::string& tier : patch.tiers) {
                line += inner;
                inner = ',';
                jsonEscapeTo(line, tier);
                line += ':';
                if (const std::string* kept = parts.keep ? parts.tier(tier) : nullptr) {
                    line += *kept;
                    continue;
                }
                bool worn = false;
                for (const std::optional<StoredItem>& slot : record->loadout) {
                    if (slot && !slot->petalType.empty() && raritySaveKey(slot->rarity) == tier) {
                        worn = true;
                        break;
                    }
                }
                std::string text = renderStoredTier(*record, tier, worn);
                line += text;
                // What the row's next whole text splices in, too.
                if (parts.keep) parts.tiers.emplace_back(tier, std::move(text));
            }
            line += '}';
        }
        if (!patch.items.empty()) {
            field("items");
            char inner = '[';
            for (const auto& [tier, item] : patch.items) {
                line += inner;
                inner = ',';
                line += '[';
                jsonEscapeTo(line, tier);
                line += ',';
                jsonEscapeTo(line, item);
                line += ',';
                writeStoredStack(*record, tier, item, line);
                line += ']';
            }
            line += ']';
        }
        // A patch with nothing in it still names the row, as an empty object.
        if (separator == '{') line += '{';
        line += '}';
    }
    if (opened) line += '}';
    patches_.clear();
    patchOrder_.clear();
}

// Record the kill.
// Time O(kills + log fields + bytes), space O(bytes) (amortized).
PlayerRecord& Database::recordKill(const std::string& userId, const std::string& mobType,
                                   Rarity rarity) {
    RowPatch* patch = nullptr;
    PlayerRecord* record = patchRow(userId, patch);
    if (record == nullptr) record = &progress(userId);
    record->rendered.forgetMobKills();
    record->recordKill(mobType, rarity);
    if (patch != nullptr) {
        // The assignment the replay repeats: mobKills[mob][tier] = count.
        std::pair<std::string, std::string> kill{mobType, raritySaveKey(rarity)};
        if (std::find(patch->kills.begin(), patch->kills.end(), kill) == patch->kills.end()) {
            patch->kills.push_back(std::move(kill));
        }
    }
    markDirty();
    return *record;
}

// Add the item.
// Time O(n + T), space O(bytes + S) (amortized).
void Database::addItem(const std::string& userId, Rarity rarity, const std::string& itemType,
                       int delta) {
    RowPatch* patch = nullptr;
    PlayerRecord* record = patchRow(userId, patch);
    if (record == nullptr) record = &progress(userId);
    const std::string tier = raritySaveKey(rarity);
    // Check whether the record contains the value.
    // Callback time O(log fields), space O(1).
    const auto holds = [&] {
        if (!record->inventory.isObject() || !record->inventory.contains(tier)) return false;
        const Json& bucket = std::as_const(record->inventory)[tier];
        return bucket.isObject() && bucket.contains(itemType);
    };
    const bool had = record->inventory.isObject() && record->inventory.contains(tier);
    const bool hadStack = holds();
    record->rendered.forgetTier(tier);
    record->addItem(rarity, itemType, delta);
    if (patch != nullptr) {
        const bool has = record->inventory.isObject() && record->inventory.contains(tier);
        const bool wholeTier =
            std::find(patch->tiers.begin(), patch->tiers.end(), tier) != patch->tiers.end();
        if (had && has && hadStack && holds()) {
            // The same stack in the same place in its tier's text: its count.
            const std::pair<std::string, std::string> item{tier, itemType};
            if (!wholeTier &&
                std::find(patch->items.begin(), patch->items.end(), item) == patch->items.end()) {
                patch->items.push_back(item);
            }
        } else if (had && has) {
            // A stack came or went: the tier, whole, which says it for any
            // stack of it noted alone before.
            if (!wholeTier) patch->tiers.push_back(tier);
            patch->items.erase(std::remove_if(patch->items.begin(), patch->items.end(),
                                              // Choose which items to remove.
                                              // Callback time O(1), space O(1).
                                              [&](const auto& item) { return item.first == tier; }),
                               patch->items.end());
        } else {
            // A tier the bag gained or lost moves the others in the row's
            // text, which a patch on one tier cannot say: the whole row.
            players_.findKeepingParts(userId);
        }
    }
    markDirty();
}

// Set the live progress.
// Time O(log fields + bytes), space O(1).
void Database::setLiveProgress(const std::string& userId, bool maze, double totalXp, double stars) {
    RowPatch* patch = nullptr;
    PlayerRecord* record = patchRow(userId, patch);
    if (record == nullptr) record = &progress(userId);
    record->rendered.keep = true;
    if (maze)
        record->mazeTotalXp = totalXp;
    else
        record->totalXp = totalXp;
    record->stars = stars;
    if (patch != nullptr) patch->progress = true;
    markDirty();
}

// Set the logout spot.
// Time O(1), space O(1).
void Database::setLogoutSpot(const std::string& userId, const LogoutSpot& spot) {
    LogoutSpot& held = progress(userId).logoutSpot;
    held = spot;
    held.savedAtMillis = nowMillis();
    markDirty();
}

// Take the logout spot.
// Time O(bytes), space O(1).
LogoutSpot Database::takeLogoutSpot(const std::string& userId) {
    const PlayerRecord* found = findProgress(userId);
    if (found == nullptr || !found->logoutSpot.held()) return {};
    PlayerRecord& record = progress(userId);
    LogoutSpot spot = std::move(record.logoutSpot);
    record.logoutSpot = LogoutSpot{};
    markDirty();
    // Away too long: the spot is forgotten and the join is an ordinary door.
    if (nowMillis() - spot.savedAtMillis > kLogoutSpotKeepMillis) return {};
    return spot;
}

// Find the progress.
// Time O(keyBytes), space O(1) (expected).
const PlayerRecord* Database::findProgress(const std::string& userId) const {
    return players_.find(userId);
}

// Process the daily streak.
// Time O(bytes), space O(bytes).
DailyStreakResult Database::processDailyStreak(const std::string& userId) {
    PlayerRecord& record = progress(userId);

    const std::int64_t today = utcDayNumber(nowMillis());
    const std::int64_t todayMillis = today * kUtcDayMillis;
    const std::string todayText = civilFromDays(today);

    DailyStreakResult result;
    result.streak = record.dailyStreak;
    result.day = today;

    if (record.lastStreakDate != todayText) {
        const std::optional<std::int64_t> last = parseUtcDate(record.lastStreakDate);
        // Exactly one day ago continues the run; anything else -- a gap, a
        // first login, or an unreadable date -- starts a new one.
        result.streak = (last && *last == today - 1) ? record.dailyStreak + 1 : 1;
        result.starsAwarded = ((result.streak - 1) % 5) + 1;
        record.dailyStreak = result.streak;
        record.lastStreakDate = todayText;
        record.stars += result.starsAwarded;
        result.newDay = true;
        markDirty();
    }

    result.nextClaimAtMillis = todayMillis + kUtcDayMillis;
    result.streakExpiresAtMillis = todayMillis + 2 * kUtcDayMillis;
    return result;
}

} // namespace flix
