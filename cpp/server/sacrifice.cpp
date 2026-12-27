// The sacrifice petal: florr's "On death, summons a mob to fight again. Mob
// type depends on where the sacrifice happens. Cannot be used in low mob
// rarity areas."
//
// Two halves, both here:
//
//   * WHERE IT COMES FROM. Nothing drops it and nobody sells it. One Apex
//     Sacrifice is put down on Hel's ground at a time, on a clock dealt
//     uniformly from nothing to a day, without a word in chat. First human
//     to walk over it keeps it; bots leave it alone.
//   * WHAT IT DOES. A flower that dies with one on its active bar spends it:
//     a mob of the band it fell in comes out where it fell, at the petal's
//     tier (SpawnSystem::summonSacrifice), over florr's summoning circle
//     (net::EventKind::Summon). Ground below epic turns it away
//     (groundTakesSacrifice), and then the petal stays on the bar.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"
#include "server/game_server_internal.h"
#include "server/routine_log_policy.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "server/systems/combat.h"
#include "server/systems/loot.h"
#include "server/systems/petals.h"
#include "server/systems/spawning.h"
#include "server/text.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/predicates.h"
#include "shared/ecs/prefabs/effect.h"
#include "shared/game/config.h"
#include "shared/game/rarity.h"

namespace flix {

namespace {

/// The longest wait between two of Hel's sacrifices. Each wait is dealt
/// uniformly between zero and this.
constexpr double kSacrificeSpawnMaxGapMillis = 24.0 * 60.0 * 60.0 * 1000.0;

/// The map the sacrifice appears on, by id, and the tier it appears at.
constexpr const char* kSacrificeMapId = "hel";
constexpr Rarity kSacrificeSpawnRarity = Rarity::Apex;

/// How long one lies on the ground: until somebody takes it. A drop's own
/// lifetime is minutes at most, and Hel is a big place to search.
constexpr double kSacrificeDropLifetimeSeconds = 1e12;

/// The database table the clock is kept in, on the wall clock.
constexpr const char* kSacrificeTable = "sacrificeSpawn";

/// Where the moderators' last one is kept, and how long it is until the next.
constexpr const char* kModeratorSacrificeTable = "moderatorSacrifice";
constexpr double kModeratorSacrificeWaitMillis = 32.0 * 60.0 * 60.0 * 1000.0;

} // namespace

// Process the sacrifice spawn.
// Time O(bytes + log fields + T), space O(bytes + S).
void GameServer::serviceSacrificeSpawn(double nowMillis) {
    const std::uint16_t petal = content().petalIndex(kSacrificePetalId);
    if (petal == kInvalidIndex) return;
    bool found = false;
    const Realm hel = worldMaps_.realmOfId(kSacrificeMapId, found);
    if (!found || !hosted_.hosts(hel)) return;

    // The wall clock is the only one two runs share; this run's clock is
    // whatever tick() is handed.
    const double toWall = static_cast<double>(database_.nowMillis()) - nowMillis;
    if (sacrificeReadyMillis_ < 0.0) {
        const Json& stored = database_.storedTable(kSacrificeTable);
        if (stored.isObject() && stored["readyAt"].isNumber()) {
            // One elapsed while the server was down comes back due now; one
            // further out than a whole gap can only be a wall clock set back
            // since, and is pulled in.
            sacrificeReadyMillis_ = std::min(stored["readyAt"].asDouble() - toWall,
                                             nowMillis + kSacrificeSpawnMaxGapMillis);
            savedSacrificeReadyMillis_ = sacrificeReadyMillis_;
        } else {
            sacrificeReadyMillis_ = nowMillis + sacrificeRng_.unit() * kSacrificeSpawnMaxGapMillis;
        }
    }

    if (nowMillis >= sacrificeReadyMillis_) {
        // One on the ground at a time. The last one still lying there is the
        // server's sacrifice for this turn too; the clock just deals again.
        if (!sacrificeLying()) placeSacrifice();
        sacrificeReadyMillis_ = nowMillis + sacrificeRng_.unit() * kSacrificeSpawnMaxGapMillis;
    }

    if (sacrificeReadyMillis_ != savedSacrificeReadyMillis_) {
        savedSacrificeReadyMillis_ = sacrificeReadyMillis_;
        Json entry = Json::object();
        entry["readyAt"] = std::round(sacrificeReadyMillis_ + toWall);
        database_.rawTable(kSacrificeTable) = std::move(entry);
        database_.markDirty();
    }
}

// Check the sacrifice lying.
// Time O(1), space O(1).
bool GameServer::sacrificeLying() const {
    return sacrificeDrop_ != NULL_ENTITY && world_.isAlive(sacrificeDrop_) &&
           world_.has<DropItem>(sacrificeDrop_);
}

// Format the sacrifice map label.
// Time O(bytes), space O(bytes).
std::string GameServer::sacrificeMapLabel(Realm hel) const {
    const MapData* map = worldMaps_.forRealm(hel);
    return map != nullptr && !map->displayName().empty() ? map->displayName() : "Hel";
}

// Place the sacrifice.
// Time O(bytes + T), space O(bytes + S).
Entity GameServer::placeSacrifice() {
    const std::uint16_t petal = content().petalIndex(kSacrificePetalId);
    if (petal == kInvalidIndex) return NULL_ENTITY;
    bool found = false;
    const Realm hel = worldMaps_.realmOfId(kSacrificeMapId, found);
    if (!found) return NULL_ENTITY;
    Vec2 at;
    if (!spawning_->randomBandPoint(*terrain_, hel, sacrificeRng_, at)) return NULL_ENTITY;
    sacrificeDrop_ = loot_->spawnDrop(world_, petal, kSacrificeSpawnRarity, at, hel, {});
    if (sacrificeDrop_ == NULL_ENTITY) return NULL_ENTITY;

    DropItem& item = world_.get<DropItem>(sacrificeDrop_);
    item.singleCopy = true;
    item.humansOnly = true;
    world_.get<Lifetime>(sacrificeDrop_).remainingSeconds = kSacrificeDropLifetimeSeconds;

    // Laid silently: only the server log says it is there.
    std::printf("[SACRIFICE] placed in %s at (%.0f, %.0f)\n", sacrificeMapLabel(hel).c_str(), at.x,
                at.y);
    return sacrificeDrop_;
}

// Get the admin place sacrifice.
// Time O(bytes + T), space O(bytes + S).
std::string GameServer::adminPlaceSacrifice() {
    // Hel's own placement, run now instead of when its clock says, and the
    // clock left alone. Still one on the ground at a time: a test that wants
    // a second has to pick the first one up.
    bool found = false;
    const Realm hel = worldMaps_.realmOfId(kSacrificeMapId, found);
    if (!found || content().petalIndex(kSacrificePetalId) == kInvalidIndex) {
        return "There is no Hel map or no sacrifice petal staged.";
    }
    const bool lying = sacrificeLying();
    const Entity drop = lying ? sacrificeDrop_ : placeSacrifice();
    if (drop == NULL_ENTITY) return "Found nowhere in " + sacrificeMapLabel(hel) + " to lay it.";
    // Asked for rather than found: this one has to be caught.
    if (!lying) letSacrificeRun(drop);
    const Vec2 at = world_.get<Transform>(drop).position;
    char coordinates[64];
    std::snprintf(coordinates, sizeof coordinates, "(%.0f, %.0f)", at.x, at.y);
    return std::string(lying ? "One is already lying in " : "Placed one in ") + sacrificeMapLabel(hel) +
           " at " + coordinates + ".";
}

// Get the moderator sacrifice wait.
// Time O(log fields), space O(1).
double GameServer::moderatorSacrificeWait() const {
    const double at = database_.storedTable(kModeratorSacrificeTable)["at"].asDouble();
    if (!(at > 0.0) || !std::isfinite(at)) return 0.0;
    // A clock set back must not hold them longer than the wait.
    return clamp(at + kModeratorSacrificeWaitMillis - static_cast<double>(database_.nowMillis()), 0.0,
                 kModeratorSacrificeWaitMillis);
}

// Start the moderator sacrifice wait.
// Time O(bytes), space O(bytes).
void GameServer::startModeratorSacrificeWait(const Session& session) {
    Json entry = Json::object();
    entry["at"] = static_cast<double>(database_.nowMillis());
    entry["by"] = session.username;
    database_.rawTable(kModeratorSacrificeTable) = std::move(entry);
    database_.markDirty();
}

// Lay a sacrifice here.
// Time O(bytes + sessions + T), space O(bytes + S).
std::string GameServer::laySacrificeHere(Session& session) {
    const bool moderator = !effectiveAdmin(session);
    if (moderator && !chatModerator(session)) return "Command does not exist.";
    // A shard's gateway keeps the moderators' clock, and has already asked it
    // (gwRouteChat).
    if (moderator && !shard_) {
        if (const double wait = moderatorSacrificeWait(); wait > 0.0) {
            const auto minutes = static_cast<long long>(std::ceil(wait / 60000.0));
            return "A moderator has already summoned a sacrifice. The next one can be summoned in " +
                   std::to_string(minutes / 60) + "h " + std::to_string(minutes % 60) + "m.";
        }
    }
    const Transform* from = world_.tryGet<Transform>(session.entity);
    if (!session.playing() || from == nullptr || !isStanding(world_, session.entity) ||
        !isWorldRealm(from->realm)) {
        return "You have to be alive in a biome to summon a sacrifice.";
    }
    const std::uint16_t petal = content().petalIndex(kSacrificePetalId);
    if (petal == kInvalidIndex) return "There is no sacrifice petal staged.";

    // Just past the caller's own reach, the way they face; round to either side
    // of a wall, and under them when they are walled in.
    const Body* body = world_.tryGet<Body>(session.entity);
    const double reach = (body != nullptr ? body->radius * 2.0 : 0.0) + 20.0;
    const Realm realm = from->realm;
    const Vec2 stand = from->position;
    const double facing = from->angle;
    Vec2 at = stand;
    for (int i = 0; i < 8; ++i) {
        const double turn = (i % 2 == 0 ? 1.0 : -1.0) * ((i + 1) / 2) * kPi / 4.0;
        const Vec2 spot = stand + Vec2::fromAngle(facing + turn, reach);
        if (terrain_->blocked(spot, realm) || terrain_->segmentBlocked(stand, spot, realm)) continue;
        at = spot;
        break;
    }
    const Entity drop = loot_->spawnDrop(world_, petal, kSacrificeSpawnRarity, at, realm, {});
    if (drop == NULL_ENTITY) return "A sacrifice cannot be summoned here.";
    DropItem& item = world_.get<DropItem>(drop);
    item.singleCopy = true;
    item.humansOnly = true;
    item.notForModerators = moderator;
    world_.get<Lifetime>(drop).remainingSeconds = kSacrificeDropLifetimeSeconds;
    letSacrificeRun(drop);
    if (moderator && !shard_) startModeratorSacrificeWait(session);
    std::printf("[SACRIFICE] %s (%s) laid one in %s at (%.0f, %.0f)\n", session.username.c_str(),
                moderator ? "moderator" : "admin", biomeOfRealm(realm).c_str(), at.x, at.y);
    return std::string("Sacrifice summoned. It can be caught in 15 seconds") +
           (moderator ? ", but not by moderators." : ".");
}

// Offer the sacrifice.
// Time O(bytes + entities + T), space O(bytes + S).
void GameServer::offerSacrifice(Session& session, Entity corpse) {
    // The ring's run is a scratch record with its own bar, and the ring is
    // no band anyway.
    if (session.arena || session.userId.empty()) return;
    const std::uint16_t petal = content().petalIndex(kSacrificePetalId);
    if (petal == kInvalidIndex) return;
    const Loadout* loadout = world_.tryGet<Loadout>(corpse);
    const Transform* transform = world_.tryGet<Transform>(corpse);
    if (loadout == nullptr || transform == nullptr) return;

    // The best one on the ACTIVE bar, the leftmost of equals. The petal
    // itself, not a mimic copying it: a mimic is spent on nothing.
    int slot = -1;
    Rarity tier = Rarity::Common;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const LoadoutSlot& at = loadout->slots[static_cast<std::size_t>(i)];
        if (at.configIndex != petal) continue;
        if (slot < 0 || rarityIndex(at.rarity) > rarityIndex(tier)) {
            slot = i;
            tier = at.rarity;
        }
    }
    if (slot < 0) return;

    // The account's bar is what is spent, so it has to agree with the body's.
    PlayerRecord& record = database_.progress(session.userId);
    const std::size_t index = static_cast<std::size_t>(slot);
    if (index >= record.loadout.size() || !record.loadout[index].has_value() ||
        record.loadout[index]->petalType != kSacrificePetalId ||
        record.loadout[index]->rarity != tier) {
        return;
    }

    const Vec2 position = transform->position;
    const Realm realm = transform->realm;
    SpawnSystem::Sacrifice plan =
        spawning_->planSacrifice(world_, content(), tier, position, realm, rng_);
    // A ritual still drawing its pentagram is that tier's boss already, as
    // far as a second sacrifice in the same map is concerned: two would both
    // summon, and the later would be culled as the biome's second.
    if (plan.outcome == SpawnSystem::SacrificeOutcome::Summoned &&
        (plan.rarity == Rarity::Eternal || plan.rarity == Rarity::Apex)) {
        Query<SacrificeRitual, Transform> rituals{world_};
        // Find the matching ritual.
        // Callback time O(1), space O(1).
        rituals.each([&](Entity, SacrificeRitual& ritual, Transform& at) {
            if (ritual.mob == NULL_ENTITY && ritual.rarity == plan.rarity && at.realm == realm) {
                plan.outcome = SpawnSystem::SacrificeOutcome::Taken;
            }
        });
    }

    net::Connection* connection = listener_.find(session.connection);
    const std::string petalName = std::string(rarityLabel(tier)) + " " + content().petal(petal).name;
    if (plan.outcome != SpawnSystem::SacrificeOutcome::Summoned) {
        if (connection == nullptr) return;
        std::string why;
        switch (plan.outcome) {
            case SpawnSystem::SacrificeOutcome::LowGround:
                why = tier == Rarity::Universal
                          ? "Your " + petalName + " can only be used in Ultra mob rarity areas."
                          : "Your " + petalName + " cannot be used in low mob rarity areas.";
                break;
            case SpawnSystem::SacrificeOutcome::Prestige:
                why = "Your " + petalName +
                      " went unanswered: no Eternal, Apex or Universal can stand in a Prestige biome.";
                break;
            case SpawnSystem::SacrificeOutcome::Taken:
                why = "Your " + petalName + " went unanswered: an " + rarityLabel(ladderRarity(tier)) +
                      " already roams this biome.";
                break;
            default:
                why = "Your " + petalName + " went unanswered: nothing lives here.";
                break;
        }
        sendNotice(*connection, net::NoticeSeverity::Warning, why);
        return;
    }

    // Spent now, at the death: the ritual is already under way.
    record.loadout[index].reset();
    database_.markDirty();
    applyAccountToSession(session);
    // The biome's clock is spent from the moment the ritual begins, so a wild
    // boss of the same tier cannot step in while the pentagram is drawn. A
    // Universal answers to no clock: neither this nor the event's own.
    if (plan.rarity != Rarity::Universal) spawning_->chargeBossClock(plan.rarity, realm, clockMillis_);

    // The ritual: drawn by every client in view, answered by the server once
    // the pentagram is complete (serviceSacrificeRituals).
    SacrificeRitual ritual;
    ritual.mobIndex = plan.mobIndex;
    ritual.rarity = plan.rarity;
    ritual.summonAtMillis = clockMillis_ + kSacrificeRitualMillis;
    ritual.radius = content().mobStats(plan.mobIndex, plan.rarity).radius * kSacrificeRitualRadiusScale;
    ritual.ownerConnection = session.connection;
    const Entity e =
        prefab::sacrifice(world_, ritual, Transform{position, sacrificeRng_.angle(), realm});
    world_.add<NetId>(e, NetId{netIds_.next()});

    if (shouldLogRoutineActivity(session.username)) {
        std::printf("[SACRIFICE] %s spent a %s\n", session.username.c_str(), petalName.c_str());
    }
    if (connection != nullptr) sendProfile(session, *connection);
}

// Announce the sacrifice summon.
// Time O(bytes + T), space O(bytes + S).
void GameServer::announceSacrificeSummon(Entity mob, Realm realm) {
    // The admin arena's summons are no news for the rest of the game.
    if (realm == kAdminArenaRealm) return;
    const MobType& type = world_.get<MobType>(mob);
    const std::string& name = content().mob(type.configIndex).name;
    const std::string biome = biomeOfRealm(realm);
    // Worded per recipient, as a boss spawn is: a player in the summon's own
    // biome is told it was summoned, everyone else -- the title screen included
    // -- that it was summoned "somewhere".
    const std::string line = rarityBoldTag(type.rarity) + "A " + rarityLabel(type.rarity) + " " + name +
                             " has been summoned";
    // Select players in the affected biome.
    // Callback time O(bytes), space O(bytes).
    announceByPlace(line + "!</b>", line + " somewhere!</b>", [&](const Session& session) {
        return session.playing() && !biome.empty() && biomeOfEntity(session.entity) == biome;
    });
}

// Mark the sacrificed.
// Time O(segments + seeds), space O(1).
void GameServer::markSacrificed(Entity mob) {
    if (Replicated* replicated = world_.tryGet<Replicated>(mob)) {
        replicated->spawnFlags |= net::SpawnSacrificed;
    }
    Query<BodySegment, Replicated> segments{world_};
    // Check the matching segment.
    // Callback time O(1), space O(1).
    segments.each([&](Entity, BodySegment& link, Replicated& replicated) {
        if (link.chainHead == mob) replicated.spawnFlags |= net::SpawnSacrificed;
    });
    Query<MobRingPetal, Replicated> seeds{world_};
    // Find the matching seed.
    // Callback time O(1), space O(1).
    seeds.each([&](Entity, MobRingPetal& seed, Replicated& replicated) {
        if (seed.mob == mob) replicated.spawnFlags |= net::SpawnSacrificed;
    });
}

// Sweep the sacrifice stars.
// Time O(n + T), space O(S).
void GameServer::sweepSacrificeStars(const std::vector<Entity>& rituals, double nowMillis) {
    if (rituals.empty()) return;
    // Check the in star.
    // Callback time O(entities), space O(1).
    const auto inStar = [&](const Transform& at) {
        for (const Entity e : rituals) {
            const Transform& star = world_.get<Transform>(e);
            if (star.realm == at.realm &&
                insideSacrificeStar(star.position, star.angle, world_.get<SacrificeRitual>(e).radius,
                                    at.position)) {
                return true;
            }
        }
        return false;
    };

    // Summons first: killed where they stand, and the egg that hatched each
    // goes back on its reload. Collected before anything is touched, because
    // reloading a slot destroys the petals on it.
    std::vector<Entity> pets;
    Query<Pet, Transform> summons{world_};
    summons.without<Dead>();
    // Collect matching summons.
    // Callback time O(entities), space O(1) (amortized).
    summons.each([&](Entity pet, Pet&, Transform& at) {
        if (inStar(at)) pets.push_back(pet);
    });
    for (const Entity pet : pets) {
        petals_->reloadHatcher(world_, content(), pet, nowMillis);
        combat_->fell(world_, pet, NULL_ENTITY);
    }

    // Then the eggs themselves: a summoning petal on a ring that reaches into
    // the star is put on its reload. Its pets standing outside stay out.
    struct Egg {
        Entity owner;
        std::uint8_t slot;
    };
    std::vector<Egg> eggs;
    Query<PetalInstance, Transform> petals{world_};
    petals.without<Dead>();
    // Collect matching petals.
    // Callback time O(entities), space O(1) (amortized).
    petals.each([&](Entity, PetalInstance& instance, Transform& at) {
        if (!content().petal(instance.configIndex).hatchesPets()) return;
        if (inStar(at)) eggs.push_back({instance.owner, instance.slot});
    });
    for (const Egg& egg : eggs) {
        // A second grain of the same slot finds it already reloading.
        petals_->spendSlot(world_, content(), egg.owner, egg.slot, nowMillis, false);
    }
}

// Process the sacrifice rituals.
// Time O(n^2 + T), space O(entities + bytes + S).
void GameServer::serviceSacrificeRituals(double nowMillis) {
    Query<SacrificeRitual, Transform> rituals{world_};
    std::vector<Entity> list;
    rituals.collect(list);
    sweepSacrificeStars(list, nowMillis);
    for (const Entity e : list) {
        SacrificeRitual& ritual = world_.get<SacrificeRitual>(e);
        if (ritual.mob == NULL_ENTITY) {
            if (world_.get<Transform>(e).realm == kAdminArenaRealm &&
                hostedArenaRules_["noSummons"].asBool()) {
                commands_.destroy(e);
                continue;
            }
            if (nowMillis < ritual.summonAtMillis) continue;
            // The pentagram is complete: the mob comes out at its centre.
            const Transform at = world_.get<Transform>(e);
            SpawnSystem::Sacrifice plan;
            plan.outcome = SpawnSystem::SacrificeOutcome::Summoned;
            plan.mobIndex = ritual.mobIndex;
            plan.rarity = ritual.rarity;
            const std::uint32_t owner = ritual.ownerConnection;
            const Entity mob = spawning_->spawnSacrifice(world_, *terrain_, content(), plan,
                                                         at.position, at.realm, nowMillis, rng_);
            // Re-fetched: the spawn created entities, which can move this row.
            if (mob == NULL_ENTITY) {
                commands_.destroy(e);
                continue;
            }
            // The summoned animal keeps its colour under its own star: the
            // mob, every segment of its body and every seed on its ring.
            markSacrificed(mob);
            SacrificeRitual& placed = world_.get<SacrificeRitual>(e);
            placed.mob = mob;
            if (const Body* body = world_.tryGet<Body>(mob)) {
                placed.radius = body->radius * kSacrificeRitualRadiusScale;
            }
            announceSacrificeSummon(mob, at.realm);
            if (Session* session = sessionFor(owner)) {
                if (net::Connection* connection = listener_.find(session->connection)) {
                    const MobType& type = world_.get<MobType>(mob);
                    const char* label = rarityLabel(type.rarity);
                    sendNotice(
                        *connection, net::NoticeSeverity::Info,
                        std::string("Your sacrifice summoned ") +
                            (std::string("AEIOU").find(label[0]) != std::string::npos ? "an " : "a ") +
                            label + " " + content().mob(type.configIndex).name + ".");
                }
            }
            continue;
        }
        // The star and the pentagram stand until the mob they brought is dead.
        if (!world_.isAlive(ritual.mob) || world_.has<Dead>(ritual.mob)) commands_.destroy(e);
    }
}

} // namespace flix
