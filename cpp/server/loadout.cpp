// Editing the worn ring: equipping out of the bag, swapping slots and rows,
// and the saved presets.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/game_server.h"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include "server/game_server_internal.h"
#include "server/systems/dungeons.h"
#include "shared/ecs/components/loadout.h"
#include "shared/ecs/predicates.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"
#include "shared/game/skills.h"

namespace flix {

namespace {

/// How closely a preset load came to what was saved.
struct PresetLoad {
    int downgraded = 0; ///< equipped, but at a lower rarity than was saved
    int missing = 0;    ///< not owned at the saved rarity or any below it
};

/// Re-equips a saved preset onto `record`.
///
/// Everything worn goes back into the bag first, so each slot draws from the
/// whole collection: a petal the preset wants in slot 0 may be sitting in
/// slot 7 right now. Then two passes. The first seats every petal that is
/// there at its saved rarity; only then does the second step what is left
/// down a rarity at a time. In one pass, a slot early on the bar that had to
/// step down could take the very petal a later slot was saved with, and the
/// later slot would step down too. A petal owned at no rarity at or below its
/// saved one leaves its slot empty.
/// Equip the preset.
/// Time O(slots + items * bytes + T), space O(items + slots + S) (amortized).
PresetLoad equipPreset(PlayerRecord& record, const std::vector<std::optional<StoredItem>>& preset) {
    if (record.loadout.size() < kLoadoutSlots) record.loadout.resize(kLoadoutSlots);
    const std::vector<std::optional<StoredItem>> previous = record.loadout;
    for (const std::optional<StoredItem>& worn : previous) {
        // Under its raw key, not via the index: a petal this build no longer
        // knows still belongs to the account, and the bag keeps unknown keys.
        if (worn && !worn->petalType.empty() && !isCustomId(worn->petalType)) {
            record.addItem(worn->rarity, inventoryKeyForPetalId(worn->petalType), 1);
        }
    }

    std::vector<std::optional<StoredItem>> next(kLoadoutSlots);
    std::vector<std::size_t> unseated;
    PresetLoad result;
    const std::size_t slots = std::min<std::size_t>(preset.size(), kLoadoutSlots);
    for (std::size_t i = 0; i < slots; ++i) {
        if (!preset[i]) continue;
        const std::uint16_t index = content().petalIndex(preset[i]->petalType);
        if (index >= content().filePetalCount()) {
            ++result.missing;
        } else if (takeFromInventory(record, index, preset[i]->rarity, 1)) {
            next[i] = petalItem(preset[i]->petalType, preset[i]->rarity);
        } else {
            unseated.push_back(i);
        }
    }
    for (const std::size_t i : unseated) {
        const std::uint16_t index = content().petalIndex(preset[i]->petalType);
        for (int tier = rarityIndex(preset[i]->rarity) - 1; tier >= 0 && !next[i]; --tier) {
            const Rarity rarity = static_cast<Rarity>(tier);
            if (takeFromInventory(record, index, rarity, 1)) {
                next[i] = petalItem(preset[i]->petalType, rarity);
            }
        }
        if (next[i])
            ++result.downgraded;
        else
            ++result.missing;
    }

    // A slot that ends up holding what it already held keeps its own item,
    // and with it whatever per-instance state it carried.
    for (std::size_t i = 0; i < next.size() && i < previous.size(); ++i) {
        if (next[i] && previous[i] && previous[i]->petalType == next[i]->petalType &&
            previous[i]->rarity == next[i]->rarity) {
            next[i] = previous[i];
        }
    }
    record.loadout = std::move(next);
    return result;
}

} // namespace

// Get the editable loadout.
// Time O(1), space O(1).
PlayerRecord& GameServer::editableLoadout(Session& session) {
    PlayerRecord& record = liveRecord(session);
    if (record.loadout.size() < kLoadoutSlots) record.loadout.resize(kLoadoutSlots);
    return record;
}

// Record the edited.
// Time O(T), space O(S) (including applyAccountToSession() and sendProfile()).
void GameServer::recordEdited(Session& session, net::Connection& connection) {
    // An event's kit is the event's: there is nothing of the account's to save.
    if (!session.eventKit) database_.markDirty();
    if (session.playing() && world_.isAlive(session.entity)) applyAccountToSession(session);
    sendProfile(session, connection);

    // Copies past a petal's limit sit there doing nothing (petalPastLimit), so
    // the player is told why.
    const PlayerRecord& worn = editableLoadout(session);
    for (std::size_t i = 0; i < kLoadoutActiveSlots; ++i) {
        if (!worn.loadout[i]) continue;
        const std::string& id = worn.loadout[i]->petalType;
        const std::uint16_t index = content().petalIndex(id);
        if (index == kInvalidIndex) continue;
        const PetalConfig& config = content().petal(index);
        if (config.maxEquipped <= 0) continue;
        int copies = 0;
        for (std::size_t j = 0; j <= i; ++j) {
            if (worn.loadout[j] && worn.loadout[j]->petalType == id) ++copies;
        }
        if (copies == config.maxEquipped + 1) {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "Only " + std::to_string(config.maxEquipped) + " " + config.name +
                           " work at once. The extra ones do nothing.");
        }
    }
}

void GameServer::useDungeonKeys(Session& session, double nowMillis) {
    if (!session.playing() || session.userId.empty() || session.arena || session.eventKit ||
        session.parkedUntilMillis > 0 || !isWorldRealm(session.realm)) return;
    const Entity player = session.entity;
    const Loadout* bar = world_.tryGet<Loadout>(player);
    if (!bar || bar->disabled(nowMillis)) return;

    struct UsedKey {
        std::size_t slot;
        Entity entrance;
        StoredItem item;
    };
    std::vector<UsedKey> used;
    for (std::size_t i = 0; i < kLoadoutActiveSlots; ++i) {
        // Only a real Key on the account's active row can pay. A split
        // flower shares this bar and uses it once, from the steered body.
        const LoadoutSlot& worn = bar->slots[i];
        if (worn.empty()) continue;
        const PetalConfig& petal = content().petal(worn.configIndex);
        const auto mob = petal.mechanics.dungeonOnEquip;
        if (mob == kInvalidIndex) continue;
        if (!isStanding(world_, player) || helConfinementRemaining(session) > 0) return;
        const auto& saved = viewRecord(session).loadout;
        if (i >= saved.size() || !saved[i] || saved[i]->petalType != petal.id ||
            saved[i]->rarity != worn.rarity) continue;

        const Entity entrance = dungeons_->spawnKeyEntrance(
            world_, *terrain_, content(), *spawning_, rng_, nowMillis, player, mob, worn.rarity);
        if (entrance == NULL_ENTITY) continue;
        // Equipping already removed this copy from the bag.
        auto& item = database_.progress(session.userId).loadout[i];
        used.push_back({i, entrance, std::move(*item)});
        item.reset();
        bar = &world_.get<Loadout>(player);
    }
    if (used.empty()) return;
    database_.markDirty();
    if (!database_.flushJournal()) {
        auto& slots = database_.progress(session.userId).loadout;
        for (auto& key : used) {
            slots[key.slot] = std::move(key.item);
            world_.destroy(key.entrance);
        }
        return;
    }
    applyAccountToSession(session);
    sendProfile(session);
}

// Check whether the current body can edit its loadout.
// Time O(log fields + bytes + frames), space O(bytes).
bool GameServer::loadoutLocked(Session& session, net::Connection& connection) {
    if (const auto* bar = world_.tryGet<Loadout>(session.entity);
        bar && bar->disabled(clockMillis_)) return true;
    if (session.eventKit && hostedArenaRules_["lockLoadout"].asBool()) {
        sendNotice(connection, net::NoticeSeverity::Warning, "The host locked event loadouts.");
        return true;
    }
    if (!session.playingIn(Realm::Maze)) return false;
    // The maze body plays a DERIVED ring -- the account's, one rarity down --
    // and the reference locks the loadout for the run rather than let an edit
    // made in maze terms be persisted in regular ones.
    sendNotice(connection, net::NoticeSeverity::Warning, "Your loadout is locked inside the maze.");
    return true;
}

// Check whether the presets are closed.
// Time O(bytes + frames), space O(bytes).
bool GameServer::presetsClosed(const Session& session, net::Connection& connection) {
    // Custom event kits and public arena kits stay isolated from the
    // account's presets. Personal-gear events save and load against their own
    // temporary copy.
    if (!session.arena && !(session.eventKit && hostedArenaKit_.isObject())) return false;
    sendNotice(connection, net::NoticeSeverity::Warning, "Saved loadouts can't be used in the arena.");
    return true;
}

// Update the player's loadout.
// Time O(T), space O(S) (including petalAllowedIn() and loadoutLocked()).
void GameServer::handleSetLoadout(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::uint8_t slot = reader.u8();
    const std::uint16_t petalIndex = reader.u16();
    const Rarity rarity = clampRarity(reader.u8());
    if (!reader.ok() || !session.authenticated()) return;
    if (slot >= kLoadoutSlots) return;
    if (petalIndex != kNoPetal && !content().petalAllowedIn(petalIndex, session.accountRealm())) return;
    if (loadoutLocked(session, connection)) return;

    PlayerRecord& record = editableLoadout(session);

    // Equipping must come out of the inventory, or a client can name any petal
    // it likes and simply be given it. The server's bag is the only one that
    // counts: a stack the client shows and this record does not hold was
    // edited into its memory or is a Profile out of date, and either way it is
    // put right.
    if (petalIndex != kNoPetal && !takeFromInventory(record, petalIndex, rarity, 1)) {
        resyncProfile(session, connection);
        return;
    }

    // Whatever was in the slot goes back to the inventory. Doing this after the
    // take, not before, means a failed take cannot also have emptied the slot.
    if (record.loadout[slot].has_value()) {
        const StoredItem& previous = *record.loadout[slot];
        const std::uint16_t previousIndex = content().petalIndex(previous.petalType);
        if (content().petalAllowedIn(previousIndex, session.accountRealm())) {
            giveToInventory(record, previousIndex, previous.rarity, 1);
        }
    }

    if (petalIndex == kNoPetal) {
        record.loadout[slot].reset();
    } else {
        record.loadout[slot] = petalItem(content().petal(petalIndex).id, rarity);
    }
    recordEdited(session, connection);
}

// Handle a request to swap a loadout.
// Time O(T), space O(S) (including loadoutLocked() and recordEdited()).
void GameServer::handleSwapLoadout(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::uint8_t a = reader.u8();
    const std::uint8_t b = reader.u8();
    if (!reader.ok() || !session.authenticated()) return;
    if (a >= kLoadoutSlots || b >= kLoadoutSlots || a == b) return;
    if (loadoutLocked(session, connection)) return;

    PlayerRecord& record = editableLoadout(session);
    std::swap(record.loadout[a], record.loadout[b]);
    recordEdited(session, connection);
}

// Handle a request to swap loadout rows.
// Time O(T), space O(S) (including loadoutLocked() and recordEdited()).
void GameServer::handleSwapLoadoutRows(Session& session, net::Connection& connection) {
    if (!session.authenticated()) return;
    if (loadoutLocked(session, connection)) return;

    PlayerRecord& record = editableLoadout(session);
    for (std::size_t i = 0; i < kLoadoutActiveSlots; ++i) {
        std::swap(record.loadout[i], record.loadout[i + kLoadoutActiveSlots]);
    }
    recordEdited(session, connection);
}

// Save a loadout preset.
// Time O(bytes + T), space O(bytes + S).
void GameServer::handleSaveLoadoutPreset(Session& session, net::Connection& connection,
                                         ByteReader& reader) {
    const std::uint8_t preset = reader.u8();
    if (!reader.ok() || !session.authenticated()) return;
    if (preset >= kLoadoutPresetCount) return;
    if (presetsClosed(session, connection)) return;

    storeLoadoutPreset(session, preset);
    // The profile carries the presets, and the bar's K/L row is drawn from it.
    sendProfile(session, connection);
    sendNotice(connection, net::NoticeSeverity::Good,
               "Saved loadout " + loadoutPresetName(preset) + " with talents.");
}

// Load the preset talents.
// Time O(bytes * log skills + tiers + items), space O(1).
GameServer::TalentLoad GameServer::loadPresetTalents(Session& session, PlayerRecord& record,
                                                     const std::string& name) {
    const auto saved = record.loadoutPresetSkills.find(name);
    if (saved == record.loadoutPresetSkills.end()) return TalentLoad::NoneSaved;
    // Only the account's own tree, and only where it may be bought: not with
    // an event's lent gear, not in the arena, not in the maze's own track.
    if (session.eventKit || session.playingIn(Realm::Arena) || session.playingIn(Realm::Maze)) {
        return TalentLoad::NotHere;
    }
    // Nor in a prestige biome: the tree is left as it is there, whatever the
    // preset holds.
    if (session.playing()) {
        for (const Entity body : bodiesOf(session)) {
            if (body == NULL_ENTITY || !world_.isAlive(body)) continue;
            const Transform* at = world_.tryGet<Transform>(body);
            if (at != nullptr && worldMaps_.isPrestige(at->realm)) return TalentLoad::NotHere;
        }
    }

    // Rebuilt branch by branch so a tree that no longer fits the rules (a
    // branch cut short, a fork's parent below its requirement) loads only
    // what is still legal. Prestige is left as it is: it is what lets the
    // flower stand in a prestige biome, not part of a build, and taking it
    // away here would throw a flower out of the world for loading petals.
    SkillSet next;
    for (int s = 0; s < kSkillCount; ++s) {
        const SkillId id = static_cast<SkillId>(s);
        if (id == SkillId::Prestige) continue;
        next.set(id, std::min<int>(saved->second.level(id), skillTierCount(id) - 1));
    }
    for (int s = 0; s < kSkillCount; ++s) {
        const SkillId id = static_cast<SkillId>(s);
        if (id != SkillId::Prestige && !next.prerequisiteMet(id)) next.set(id, -1);
    }
    next.set(SkillId::Prestige, record.skills.level(SkillId::Prestige));

    if (next.tier == record.skills.tier) return TalentLoad::Unchanged;
    if (next.spent() > levelFromTotalXp(record.totalXp).level) return TalentLoad::TooFewPoints;
    record.skills = next;
    return TalentLoad::Loaded;
}

// Store the loadout preset.
// Time O(bytes * log strings + slots * bytes), space O(bytes).
void GameServer::storeLoadoutPreset(Session& session, int preset) {
    // Saving in the maze is allowed: nothing is edited, and the account's own
    // ring -- what the player will have back outside -- is what gets saved. In
    // a personal-gear event, the ring the event lent.
    PlayerRecord& record = database_.progress(session.userId);
    const PlayerRecord& source = session.eventKit ? *session.eventKit : record;
    std::vector<std::optional<StoredItem>> saved(kLoadoutSlots);
    for (std::size_t i = 0; i < saved.size() && i < source.loadout.size(); ++i) {
        const std::optional<StoredItem>& worn = source.loadout[i];
        if (worn && !worn->petalType.empty() && !isCustomId(worn->petalType)) {
            saved[i] = petalItem(worn->petalType, worn->rarity);
        }
    }
    record.loadoutPresets[loadoutPresetName(preset)] = std::move(saved);
    // The account's own talent tree goes with it (never the maze's): the
    // tree the flower plays with outside is the one a build is made of.
    record.loadoutPresetSkills[loadoutPresetName(preset)] = record.skills;
    // An event's lent ring is not the account's: the account's own ring was
    // neither saved nor changed, so the preset it is "on" stays what it was.
    if (!session.eventKit) record.activeLoadoutPreset = preset;
    database_.markDirty();
}

// Restore a loadout preset.
// Time O(bytes * log slots + items + T), space O(bytes + items + S).
void GameServer::handleLoadLoadoutPreset(Session& session, net::Connection& connection,
                                         ByteReader& reader) {
    const std::uint8_t preset = reader.u8();
    const std::uint8_t flags = reader.u8();
    if (!reader.ok() || !session.authenticated()) return;
    if (preset >= kLoadoutPresetCount) return;
    if (presetsClosed(session, connection)) return;
    if (loadoutLocked(session, connection)) return;

    // Switching away from the preset the ring was loaded from writes the ring
    // back into it first, when the client asks (the "Automatically Save
    // Loadouts" setting; always, with the touch controls up). Only after the
    // refusals above: a switch that does not happen saves nothing. Never in
    // an event -- its lent ring must not overwrite one of the account's own.
    std::string text;
    if ((flags & net::kLoadPresetAutoSave) != 0 && !session.eventKit) {
        const PlayerRecord* account = database_.findProgress(session.userId);
        const int active = account != nullptr ? account->activeLoadoutPreset : -1;
        if (active >= 0 && active < kLoadoutPresetCount && active != preset) {
            storeLoadoutPreset(session, active);
            text = "Saved loadout " + loadoutPresetName(active) + ". ";
        }
    }

    PlayerRecord& permanent = database_.progress(session.userId);
    PlayerRecord& record = session.eventKit ? *session.eventKit : permanent;
    const std::string name = loadoutPresetName(preset);
    // A preset never saved is an empty loadout, and loads as one: every petal
    // goes back into the bag. Copied either way -- equipPreset rewrites the
    // record the preset lives in.
    const auto saved = permanent.loadoutPresets.find(name);
    const std::vector<std::optional<StoredItem>> slots =
        saved != permanent.loadoutPresets.end() ? saved->second
                                                : std::vector<std::optional<StoredItem>>(kLoadoutSlots);
    const PresetLoad result = equipPreset(record, slots);
    if (!session.eventKit) permanent.activeLoadoutPreset = preset;
    const TalentLoad talents = loadPresetTalents(session, permanent, name);
    // A personal-gear event then enforces its current bans on what came back.
    if (session.eventKit) {
        clearHostedGear(session);
        enforceHostedRules(session);
    }
    recordEdited(session, connection);

    text += "Loaded loadout " + name;
    if (result.downgraded > 0 || result.missing > 0) {
        // Check the equipped petals.
        // Callback time O(bytes), space O(bytes).
        const auto petals = [](int n) { return std::to_string(n) + (n == 1 ? " petal" : " petals"); };
        text += " (";
        if (result.downgraded > 0) text += petals(result.downgraded) + " at a lower rarity";
        if (result.downgraded > 0 && result.missing > 0) text += ", ";
        if (result.missing > 0) text += petals(result.missing) + " not found";
        text += ")";
    }
    text += ".";
    if (talents == TalentLoad::Loaded) text += " Talents loaded.";
    if (talents == TalentLoad::TooFewPoints) text += " Talents kept: not enough talent points.";
    if (talents == TalentLoad::NotHere) text += " Talents kept: they can't be changed here.";
    sendNotice(connection,
               result.missing > 0 || talents == TalentLoad::TooFewPoints ? net::NoticeSeverity::Warning
                                                                         : net::NoticeSeverity::Good,
               text);
}

} // namespace flix
