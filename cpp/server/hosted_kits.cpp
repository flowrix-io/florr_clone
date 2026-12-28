// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"
#include "server/text.h"
#include "shared/ecs/components/effect.h"
#include "shared/ecs/components/petal.h"
#include "shared/ecs/components/projectile.h"
#include "shared/game/admin_arena.h"
#include "shared/game/config.h"
#include "shared/game/hosted_teams.h"
#include "shared/game/tiled_map.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace flix {

// Clear the hosted gear.
// Time O(entities * n), space O(1).
void GameServer::clearHostedGear(Session& s) {
    std::vector<Entity> gear;
    Query<Transform> owned{world_};
    // Collect matching entities.
    // Callback time O(1), space O(1) (amortized).
    owned.each([&](Entity e, Transform&) {
        Entity owner = NULL_ENTITY;
        if (const auto* p = world_.tryGet<PetalInstance>(e))
            owner = p->owner;
        else if (const auto* pet = world_.tryGet<Pet>(e))
            owner = pet->owner;
        else if (const auto* shot = world_.tryGet<Projectile>(e))
            owner = shot->creditTo != NULL_ENTITY ? shot->creditTo : shot->owner;
        else if (const auto* field = world_.tryGet<GroundEffect>(e))
            owner = field->owner;
        if (owner != NULL_ENTITY &&
            (owner == s.entity || (s.splitOther != NULL_ENTITY && owner == s.splitOther)))
            gear.push_back(e);
    });
    for (Entity e : gear)
        destroyBody(e);
}

// Find the hosted team.
// Time O(bytes + log fields), space O(bytes).
int GameServer::hostedTeamFor(const Session& s) const {
    const auto mode = hostedArenaTeams_["mode"].asString();
    if (mode == "solo") return s.userId == hostedArenaTeams_["leader"].asString() ? 1 : 2;
    if (mode == "admins") return effectiveAdmin(s) ? 1 : 2;
    if (mode == "manual") return std::clamp(hostedArenaTeams_["assignments"][s.userId].asInt(2), 1, 4);
    return 0;
}

// Apply the hosted team.
// Time O(bytes + log fields), space O(bytes).
void GameServer::applyHostedTeam(Session& s) {
    for (Entity e : bodiesOf(s))
        if (auto* side = world_.tryGet<Faction>(e)) {
            const auto* at = world_.tryGet<Transform>(e);
            side->hostedTeam = at && at->realm == kAdminArenaRealm ? hostedTeamFor(s) : 0;
        }
}

// End the hosted kit.
// Time O(T), space O(S) (including clearHostedGear() and levelFromTotalXp()).
void GameServer::endHostedKit(Session& s) {
    for (Entity e : bodiesOf(s))
        if (auto* side = world_.tryGet<Faction>(e)) side->hostedTeam = 0;
    s.eventRestricted.reset();
    if (!s.eventKit) return;
    clearHostedGear(s);
    s.eventKit.reset();
    const auto& record = database_.progress(s.userId);
    for (Entity e : bodiesOf(s))
        if (auto* progress = world_.tryGet<PlayerProgress>(e)) {
            progress->totalXp = s.realm == Realm::Maze ? record.mazeTotalXp : record.totalXp;
            progress->level = levelFromTotalXp(progress->totalXp).level;
        }
    applyAccountToSession(s);
}

// Apply the hosted kit.
// Time O(T), space O(S) (including clearHostedGear() and endHostedKit()).
void GameServer::applyHostedKit(Session& s) {
    const double stars = s.eventKit ? s.eventKit->stars : database_.progress(s.userId).stars;
    if (!s.eventKit) clearHostedGear(s);
    endHostedKit(s);
    auto kit = std::make_unique<PlayerRecord>(database_.progress(s.userId));
    if (hostedArenaKit_.isObject()) {
        const auto stored = parsePlayerRecord(hostedArenaKit_);
        kit->inventory = stored.inventory;
        kit->loadout = stored.loadout;
    }
    kit->stars = stars;
    s.eventKit = std::move(kit);
    enforceHostedRules(s);
    if (auto* progress = world_.tryGet<PlayerProgress>(s.entity)) {
        progress->totalXp = s.eventKit->totalXp;
        progress->level = levelFromTotalXp(progress->totalXp).level;
    }
    applyHostedTeam(s);
}

// Rebuild the hosted rules.
// Time O(petals * bans * keyBytes + T), space O(rules + S) (including rarity checks).
void GameServer::rebuildHostedRules() {
    // Replies must round-trip through the rules editor, including old saves.
    for (const char* key : {"bannedPetals", "bannedRarities", "petalBans"})
        if (!hostedArenaRules_[key].isArray()) hostedArenaRules_[key] = Json::array();
    hostedArenaAllowed_.assign(content().filePetalCount(), 0);
    const int maximum =
        std::clamp(hostedArenaRules_["maxRarity"].asInt(kRarityCount - 1), 0, kRarityCount - 1);
    for (std::size_t i = 0; i < content().filePetalCount(); ++i) {
        const auto& petal = content().petal(i);
        const bool healing = petal.burstHeal > 0 || petal.passiveHeal > 0 || petal.killHeal > 0 ||
                             petal.lifesteal > 0 || petalBoostsHealing(petal) ||
                             petal.mechanics.reviveRadius > 0;
        const bool summon = petal.hatchesPets() || petal.projectile.summonMobIndex != kInvalidIndex ||
                            petalIsSacrifice(petal);
        bool banned = (hostedArenaRules_["noHealing"].asBool() && healing) ||
                      (hostedArenaRules_["noProjectiles"].asBool() && petal.projectile.present) ||
                      (hostedArenaRules_["noSummons"].asBool() && summon) ||
                      (hostedArenaRules_["noAdmin"].asBool() && petal.isAdminPetal);
        for (const auto& id : hostedArenaRules_["bannedPetals"].items())
            if (id.asString() == petal.id) banned = true;
        if (banned) continue;
        for (int rarity = 0; rarity <= maximum; ++rarity) {
            if (rarity == int(Rarity::Admin) && hostedArenaRules_["noAdmin"].asBool()) continue;
            bool blocked = false;
            for (const auto& r : hostedArenaRules_["bannedRarities"].items())
                if (r.asInt(-1) == rarity) blocked = true;
            for (const auto& ban : hostedArenaRules_["petalBans"].items())
                if (ban["id"].asString() == petal.id &&
                    (ban["rarity"].asInt(-1) == -1 || ban["rarity"].asInt(-1) == rarity))
                    blocked = true;
            if (!blocked) hostedArenaAllowed_[i] |= 1u << rarity;
        }
    }
}

// Enforce the hosted rules.
// Time O(n^2 + T), space O(n + S).
void GameServer::enforceHostedRules(Session& s) {
    if (!s.eventKit) return;
    auto& kit = *s.eventKit;
    if (!s.eventRestricted) s.eventRestricted = std::make_unique<PlayerRecord>();
    auto& hidden = *s.eventRestricted;
    hidden.loadout.resize(kit.loadout.size());
    // Check whether the operation is permitted.
    // Callback time O(bytes), space O(bytes).
    const auto allowed = [&](const std::string& id, int rarity) {
        const auto index = content().petalIndex(id);
        return index < hostedArenaAllowed_.size() && rarity >= 0 && rarity < kRarityCount &&
               (hostedArenaAllowed_[index] & (1u << rarity));
    };
    const int slots = std::clamp(hostedArenaRules_["activeSlots"].asInt(kLoadoutActiveSlots), 1,
                                 int(kLoadoutActiveSlots));
    // Get the slot allowed.
    // Callback time O(bytes), space O(bytes).
    const auto slotAllowed = [&](std::size_t i, const StoredItem& item) {
        return allowed(item.petalType, int(item.rarity)) &&
               !(i < kLoadoutActiveSlots && i >= std::size_t(slots));
    };
    // Return only newly permitted gear. Other bans still apply, and unrelated
    // inventory, loot, and player loadout changes survive rule edits.
    for (int r = 0; r < kRarityCount; ++r) {
        const std::string rarity = raritySaveKey(Rarity(r));
        const auto keys = hidden.inventory[rarity].keys();
        for (const auto& key : keys) {
            if (key.rfind("petal_", 0) == 0 && allowed(key.substr(6), r)) {
                kit.addItem(Rarity(r), key, hidden.itemCount(Rarity(r), key));
                hidden.inventory[rarity].erase(key);
            }
        }
    }
    for (std::size_t i = 0; i < kit.loadout.size(); ++i) {
        auto& saved = hidden.loadout[i];
        if (saved && slotAllowed(i, *saved)) {
            if (!kit.loadout[i])
                kit.loadout[i] = saved;
            else
                kit.addItem(saved->rarity, "petal_" + saved->petalType, 1);
            saved.reset();
        }
        auto& slot = kit.loadout[i];
        if (slot && !slotAllowed(i, *slot)) {
            if (saved) hidden.addItem(saved->rarity, "petal_" + saved->petalType, 1);
            saved = slot;
            slot.reset();
        }
    }
    for (int r = 0; r < kRarityCount; ++r) {
        const std::string rarity = raritySaveKey(Rarity(r));
        const auto keys = kit.inventory[rarity].keys();
        for (const auto& key : keys) {
            if (key.rfind("petal_", 0) == 0 && !allowed(key.substr(6), r)) {
                hidden.addItem(Rarity(r), key, kit.itemCount(Rarity(r), key));
                kit.inventory[rarity].erase(key);
            }
        }
    }
}

} // namespace flix
