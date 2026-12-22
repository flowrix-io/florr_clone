// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <cmath>

#include "server/cluster/shard.h"
#include "server/game_server_internal.h"
#include "server/systems/petals.h"
#include "shared/game/hel.h"
#include "shared/game/petal_effects.h"

namespace flix {

namespace {

// Get the reusable corruption.
// Time O(1), space O(1).
Rarity reusableCorruption(const Loadout& loadout, std::uint16_t corruptionIndex) {
    Rarity found = Rarity::Common;
    for (std::size_t i = 0; i < kLoadoutActiveSlots; ++i) {
        const LoadoutSlot& slot = loadout.slots[i];
        if (slot.configIndex != corruptionIndex || !corruptionAvailable(slot.rarity) ||
            corruptionSpentOnUse(slot.rarity))
            continue;
        if (slot.rarity == Rarity::Universal) return slot.rarity;
        found = slot.rarity;
    }
    return found;
}

} // namespace

// Get the Hel confinement remaining.
// Time O(log fields + bytes), space O(bytes).
double GameServer::helConfinementRemaining(const Session& session) const {
    const PlayerRecord* record = database_.findProgress(session.userId);
    if (record == nullptr) return 0;
    const double until = record->extra[kHelConfinementKey].asDouble();
    return std::isfinite(until) ? std::max(0.0, until - database_.nowMillis()) : 0.0;
}

// Restore the Hel corruption.
// Time O(log fields + bytes), space O(bytes).
void GameServer::restoreHelCorruption(Session& session, Entity body) {
    const PlayerRecord* record = database_.findProgress(session.userId);
    if (record == nullptr || !record->extra[kHelCorruptionKey].asBool(false)) return;
    const double grace =
        std::max(0.0, record->extra[kHelCorruptionGraceKey].asDouble() - database_.nowMillis());
    if (PlayerVisuals* visuals = world_.tryGet<PlayerVisuals>(body)) {
        if (visuals->corrupted) return;
        visuals->corrupted = true;
        visuals->corruptionHarmless = grace > 0;
        visuals->corruptionHarmlessUntilMillis = clockMillis_ + grace;
    }
}

// Clear the Hel corruption.
// Time O(log fields + bytes), space O(bytes).
void GameServer::clearHelCorruption(Session& session) {
    const PlayerRecord* before = database_.findProgress(session.userId);
    if (before == nullptr || !before->extra[kHelCorruptionKey].asBool(false)) return;
    PlayerRecord& record = database_.progress(session.userId);
    record.extra[kHelCorruptionKey] = false;
    record.extra[kHelCorruptionGraceKey] = 0;
    for (const Entity body : bodiesOf(session)) {
        if (PlayerVisuals* visuals = world_.tryGet<PlayerVisuals>(body)) {
            visuals->corrupted = false;
            visuals->corruptionHarmless = false;
        }
    }
}

// Activate the Hel corruption.
// Time O(n + T), space O(bytes + nodes + S).
void GameServer::activateHelCorruption(Session& session) {
    if (!session.playing() || session.userId.empty() || session.arena || session.eventKit ||
        !isStanding(world_, session.entity))
        return;
    const PlayerRecord* before = database_.findProgress(session.userId);
    if (before == nullptr) return;
    if (before->extra[kHelCorruptionKey].asBool(false)) {
        // A shard Walk keeps a life, and does not buy another opening grace.
        for (const Entity body : bodiesOf(session))
            restoreHelCorruption(session, body);
        return;
    }
    for (const Entity body : bodiesOf(session)) {
        const PlayerVisuals* visuals = world_.tryGet<PlayerVisuals>(body);
        if (visuals != nullptr && visuals->isCorrupted()) return;
    }
    const Loadout* loadout = world_.tryGet<Loadout>(session.entity);
    if (loadout == nullptr) return;
    const auto corruptionIndex = content().petalIndex("corruption");
    if (corruptionIndex == kInvalidIndex ||
        reusableCorruption(*loadout, corruptionIndex) != Rarity::Common)
        return;
    for (std::size_t i = 0; i < kLoadoutActiveSlots && i < before->loadout.size(); ++i) {
        const auto& item = before->loadout[i];
        if (!item || item->petalType != "corruption" || !corruptionSpentOnUse(item->rarity)) continue;
        // Read the real slot, not equippedPetal(): a mimic cannot spend a
        // Corruption that the player has never owned.
        const LoadoutSlot& worn = loadout->slots[i];
        if (worn.configIndex != corruptionIndex || worn.rarity != item->rarity) continue;
        const StoredItem held = *item;
        const Json oldExtra = before->extra;
        PlayerRecord& record = database_.progress(session.userId);
        record.loadout[i].reset();
        record.extra[kHelCorruptionKey] = true;
        record.extra[kHelCorruptionGraceKey] =
            static_cast<double>(database_.nowMillis()) + kCorruptionHarmlessMillis;
        // Ownership is durable before PvP changes or a profile is sent. The
        // equipped item is outside the bag already; no second bag copy is spent.
        if (!database_.flushJournal()) {
            PlayerRecord& rollback = database_.progress(session.userId);
            rollback.loadout[i] = held;
            rollback.extra = oldExtra;
            database_.markDirty();
            return;
        }
        applyAccountToSession(session);
        for (const Entity body : bodiesOf(session))
            restoreHelCorruption(session, body);
        sendProfile(session);
        if (net::Connection* connection = listener_.find(session.connection)) {
            sendNotice(
                *connection, net::NoticeSeverity::Warning,
                "Eternal Corruption was consumed. You can fight other players until this life ends.");
        }
        return;
    }
}

// Update the reusable corruption.
// Time O(sessions + bytes + players * items), space O(sessions + bytes) (expected, amortized).
void GameServer::updateReusableCorruption(double nowMillis) {
    const auto corruptionIndex = content().petalIndex("corruption");
    if (corruptionIndex == kInvalidIndex) return;

    std::unordered_map<Entity, Rarity> wearers;
    std::vector<RealmPoint> auras;
    for (const auto& entry : sessions_) {
        const Session& session = entry.second;
        if (!session.playing() || session.userId.empty() || session.arena || session.eventKit) continue;
        for (const Entity body : bodiesOf(session)) {
            const auto* loadout = world_.tryGet<Loadout>(body);
            const auto* at = world_.tryGet<Transform>(body);
            if (!loadout || !at || !isStanding(world_, body)) continue;
            const Rarity rarity = reusableCorruption(*loadout, corruptionIndex);
            if (rarity == Rarity::Common) continue;
            wearers.emplace(body, rarity);
            if (rarity == Rarity::Universal) auras.push_back({at->position, at->realm});
        }
    }

    Query<PlayerTag, Transform, PlayerVisuals> players{world_};
    // Process each player.
    // Callback time O(items), space O(1) (expected).
    players.each([&](Entity body, PlayerTag&, Transform& at, PlayerVisuals& visuals) {
        const bool wasCorrupted = visuals.isCorrupted();
        const auto wearer = wearers.find(body);
        visuals.equippedCorruption = wearer == wearers.end() ? Rarity::Common : wearer->second;
        visuals.corruptionNearby =
            visuals.equippedCorruption == Rarity::Common && !auras.empty() &&
            isStanding(world_, body) &&
            // Check the entry against the requested realm and position.
            // Callback time O(1), space O(1).
            std::any_of(auras.begin(), auras.end(), [&](const RealmPoint& aura) {
                return aura.realm == at.realm && distanceSq(aura.position, at.position) <=
                                                     kCorruptionAuraRange * kCorruptionAuraRange;
            });
        if (!wasCorrupted && visuals.isCorrupted()) {
            visuals.corruptionHarmless = true;
            visuals.corruptionHarmlessUntilMillis = nowMillis + kCorruptionHarmlessMillis;
        } else if (wasCorrupted && !visuals.isCorrupted()) {
            visuals.corruptionHarmless = false;
        }
    });
}

// Place the dark mark.
// Time O(n), space O(bytes) (amortized).
bool GameServer::placeDarkMark(Entity petal, Entity target, double nowMillis) {
    const PetalInstance* source = world_.tryGet<PetalInstance>(petal);
    const Transform* placed = world_.tryGet<Transform>(petal);
    const Health* health = world_.tryGet<Health>(petal);
    const Transform* corpse = world_.tryGet<Transform>(target);
    if (!source || !placed || !health || !health->alive() || !corpse ||
        content().petal(source->configIndex).id != "dark_mark" || isStanding(world_, target) ||
        !world_.has<Dead>(target) || placed->realm != corpse->realm ||
        distanceSq(placed->position, corpse->position) > kDarkMarkReach * kDarkMarkReach)
        return false;
    Session* owner = sessionForEntity(source->owner);
    Session* victim = sessionForEntity(target);
    if (!owner || !victim || owner == victim || victim->entity != target || owner->arena ||
        victim->arena || owner->eventKit || victim->eventKit || !isWorldRealm(corpse->realm))
        return false;
    for (const Entity body : bodiesOf(*victim))
        if (isStanding(world_, body)) return false;
    if (const Unrevivable* lock = world_.tryGet<Unrevivable>(target);
        lock && lock->active(nowMillis) && source->rarity != Rarity::Admin)
        return false;
    // Check the entry against the requested owner and target.
    // Callback time O(1), space O(1).
    if (std::any_of(darkMarks_.begin(), darkMarks_.end(), [&](const PlacedDarkMark& mark) {
            return mark.owner == source->owner && mark.target == target && world_.isAlive(mark.petal);
        }))
        return false;

    PetalInstance instance = *source;
    const Realm realm = corpse->realm;
    const Vec2 at = corpse->position;
    const Health pool = *health;
    const Body* sourceBody = world_.tryGet<Body>(petal);
    const double radius = sourceBody
                              ? sourceBody->radius
                              : content().petalStats(instance.configIndex, instance.rarity).radius;
    const Faction* sourceSide = world_.tryGet<Faction>(petal);
    const Faction side = sourceSide ? *sourceSide : Faction{Team::Players, false};
    world_.get<Health>(petal).current = 0;
    const Entity mark = world_.create();
    instance.slot = 255; // Detached from pooled slot health and ring ownership.
    instance.spawnedAtMillis = nowMillis;
    instance.collisionFired = true;
    world_.add<PetalTag>(mark);
    world_.add<PetalInstance>(mark, instance);
    world_.add<LoosePetal>(mark);
    world_.add<Transform>(mark, Transform{at, 0, realm});
    world_.add<Body>(mark, Body{radius, kLoosePetalMass});
    world_.add<Health>(mark, Health{pool.current, pool.max});
    world_.add<Faction>(mark, side);
    world_.add<HitCooldowns>(mark);
    Replicated replicated;
    replicated.kind = net::EntityKind::Petal;
    replicated.typeIndex = instance.configIndex;
    replicated.rarity = instance.rarity;
    replicated.spawnFlags = net::SpawnLoosePetal;
    world_.add<Replicated>(mark, replicated);
    world_.add<NetId>(mark, NetId{netIds_.next()});
    darkMarks_.push_back(
        {mark, instance.owner, target, realm, nowMillis + darkMarkActivationMillis(instance.rarity)});
    if (net::Connection* connection = listener_.find(victim->connection)) {
        sendNotice(
            *connection, net::NoticeSeverity::Warning,
            "Dark Mark is binding your fallen flower. When it activates, you will revive in Hel for five minutes.");
    }
    return true;
}

// Complete the dark mark.
// Time O(n + T), space O(nodes + bytes + S).
bool GameServer::completeDarkMark(Entity owner, Entity target) {
    Session* victim = sessionForEntity(target);
    if (!victim || victim->entity != target || !world_.has<Dead>(target)) return false;
    bool found = false;
    const Realm hel = worldMaps_.realmOfId("hel", found);
    if (!found || (shard_ && !hosted_.hosts(hel) && !shard_->reachable[realmIndex(hel)])) return false;
    const MapData* map = worldMaps_.forRealm(hel);
    if (!map) return false;
    std::vector<MobDisc> blockers;
    collectSpawnBlockers(hel, blockers);
    const Vec2 spawn = map->defaultSpawn(rng_, *terrain_, &blockers);
    const Json oldExtra = viewRecord(*victim).extra;
    database_.progress(victim->userId).extra[kHelConfinementKey] =
        static_cast<double>(database_.nowMillis()) + kDarkMarkConfinementMillis;
    if (!database_.flushJournal()) {
        database_.progress(victim->userId).extra = oldExtra;
        database_.markDirty();
        return false;
    }
    endSplit(*victim, clockMillis_, false);
    if (Health* health = world_.tryGet<Health>(target)) {
        health->current = health->max;
        health->invulnerableUntilMillis = clockMillis_ + kRespawnInvulnerabilitySeconds * 1000;
    }
    world_.remove<Dead>(target);
    if (world_.has<Unrevivable>(target)) world_.remove<Unrevivable>(target);
    victim->trialFloor = 0;
    victim->prestige = false;
    onPlayerRevived(target, owner);
    moveEntityToRealm(target, hel, spawn);
    return true;
}

// Process the Hel petals.
// Time O(n^2 + T), space O(S).
void GameServer::serviceHelPetals(double nowMillis) {
    for (std::size_t i = 0; i < darkMarks_.size();) {
        const PlacedDarkMark mark = darkMarks_[i];
        const Health* health = world_.tryGet<Health>(mark.petal);
        const Transform* target = world_.tryGet<Transform>(mark.target);
        const Session* owner = sessionForEntity(mark.owner);
        const Session* victim = sessionForEntity(mark.target);
        const Unrevivable* lock = world_.tryGet<Unrevivable>(mark.target);
        const PetalInstance* instance = world_.tryGet<PetalInstance>(mark.petal);
        const bool valid =
            health && health->alive() && !world_.has<Dead>(mark.petal) && owner && victim &&
            owner->playing() && victim->entity == mark.target && target &&
            target->realm == mark.realm && world_.has<Dead>(mark.target) &&
            (!lock || !lock->active(nowMillis) || (instance && instance->rarity == Rarity::Admin));
        if (valid && nowMillis < mark.activatesAtMillis) {
            ++i;
            continue;
        }
        if (valid) completeDarkMark(mark.owner, mark.target);
        if (world_.isAlive(mark.petal)) world_.destroy(mark.petal);
        darkMarks_.erase(darkMarks_.begin() + static_cast<std::ptrdiff_t>(i));
    }

    // Dark Mark is on hold. Keep resolving existing marks, but don't place new ones.
    constexpr bool enableDarkMark = false;
    if (!enableDarkMark) return;

    const auto index = content().petalIndex("dark_mark");
    if (index == kInvalidIndex) return;
    std::vector<Entity> petals;
    Query<PetalInstance, Transform, Health> candidates{world_};
    // Collect matching entities.
    // Callback time O(1), space O(1) (amortized).
    candidates.each([&](Entity entity, PetalInstance& instance, Transform&, Health& health) {
        if (instance.configIndex == index && instance.slot < kLoadoutActiveSlots && health.alive() &&
            !world_.has<Dead>(entity))
            petals.push_back(entity);
    });
    for (const Entity petal : petals) {
        for (auto& entry : sessions_) {
            const Session& session = entry.second;
            if (!session.playing() || !world_.has<Dead>(session.entity)) continue;
            if (placeDarkMark(petal, session.entity, nowMillis)) break;
        }
    }
}

} // namespace flix
