// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/systems/dungeons.h"

#include <algorithm>
#include <cstdio>

#include "server/systems/combat.h"
#include "server/systems/spawning.h"
#include "shared/ecs/command_buffer.h"
#include "shared/ecs/components/bounty.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/drop.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/predicates.h"
#include "shared/ecs/query.h"
#include "shared/ecs/world.h"
#include "shared/game/content_report.h"
#include "shared/game/rarity.h"

namespace flix {

// Look up the index in the dungeon system.
// Time O(n^3), space O(items + bytes + maps) (amortized).
void DungeonSystem::index(const ContentRegistry& content) {
    indexed_ = true;
    instances_.clear();
    byRealm_.fill(-1);
    if (worldMaps == nullptr) return;
    std::vector<std::string> seen;
    for (std::size_t i = 0; i < content.mobCount(); ++i) {
        const MobConfig& config = content.mob(static_cast<std::uint16_t>(i));
        if (!config.dungeon.present) continue;
        const std::string& mapId = config.dungeon.mapId;
        if (std::find(seen.begin(), seen.end(), mapId) != seen.end()) continue;
        seen.push_back(mapId);
        const std::vector<Realm> copies = worldMaps->copiesOf(mapId);
        if (copies.empty()) {
            // A content bug, not a runtime condition: the nest is an
            // untouchable stone until somebody stages the map.
            contentWarning("[dungeon] %s leads into map \"%s\", which is not staged\n",
                           config.id.c_str(), mapId.c_str());
        }
        for (const Realm realm : copies) {
            Instance instance;
            instance.realm = realm;
            instance.mapId = mapId;
            byRealm_[realmIndex(realm)] = static_cast<int>(instances_.size());
            instances_.push_back(instance);
        }
    }
}

// Check for an instance.
// Time O(1), space O(1).
bool DungeonSystem::isInstance(Realm realm) const {
    return indexed_ && byRealm_[realmIndex(realm)] >= 0;
}

// Get the rarity.
// Time O(1), space O(1).
bool DungeonSystem::rarityOf(Realm realm, Rarity& out) const {
    if (!isInstance(realm)) return false;
    const Instance& instance = instances_[static_cast<std::size_t>(byRealm_[realmIndex(realm)])];
    if (!instance.live) return false;
    out = instance.rarity;
    return true;
}

// Claim the dungeon instance.
// Time O(items * bytes), space O(1).
DungeonSystem::Instance* DungeonSystem::claim(const std::string& mapId) {
    for (Instance& instance : instances_) {
        if (!instance.live && instance.mapId == mapId) return &instance;
    }
    return nullptr;
}

// Get the arrival point.
// Time O(T), space O(S) (including defaultSpawn()).
Vec2 DungeonSystem::arrivalPoint(const Instance& instance, Rng& rng, const Terrain& terrain) const {
    const MapData* map = worldMaps != nullptr ? worldMaps->forRealm(instance.realm) : nullptr;
    if (map == nullptr) return {};
    // The map's front door: its first player spawn in button order.
    return map->defaultSpawn(rng, terrain);
}

// Get the exit point.
// Time O(1), space O(1).
Vec2 DungeonSystem::exitPoint(const Instance& instance, Rng& rng, double bodyRadius) const {
    return instance.returnAt +
           Vec2::fromAngle(rng.angle(), instance.returnRadius + bodyRadius + kDungeonExitGap);
}

// Find the exit.
// Time O(1), space O(1).
bool DungeonSystem::exitFor(Realm realm, Rng& rng, double bodyRadius, Realm& outRealm,
                            Vec2& out) const {
    if (!isInstance(realm)) return false;
    const Instance& instance = instances_[static_cast<std::size_t>(byRealm_[realmIndex(realm)])];
    if (!instance.live) return false;
    outRealm = instance.returnRealm;
    out = exitPoint(instance, rng, bodyRadius);
    return true;
}

// Populate the dungeon system.
// Time O(n^3 + T), space O(entries^2 + S) (amortized).
bool DungeonSystem::populate(World& world, const Terrain& terrain, const ContentRegistry& content,
                             SpawnSystem& spawning, Rng& rng, double nowMillis, Instance& instance,
                             Entity entrance) {
    const MobType* type = world.tryGet<MobType>(entrance);
    const Transform* at = world.tryGet<Transform>(entrance);
    const Body* body = world.tryGet<Body>(entrance);
    const MapData* map = worldMaps != nullptr ? worldMaps->forRealm(instance.realm) : nullptr;
    if (type == nullptr || at == nullptr || body == nullptr || map == nullptr) return false;
    const DungeonSpec spec = content.mob(type->configIndex).dungeon;
    // What a nest's brood comes out at everywhere else: the nest's own tier,
    // held to ultra, so a super mound is the boss and not a dungeon of supers.
    // Its queen (the overmind) is the exception: the mound's own tier, past
    // the boss clock, one per mound.
    const Rarity rarity = minionRarity(type->rarity);
    const std::uint16_t queenIndex = content.mob(type->configIndex).queenIndex;
    bool queenLaid = false;

    instance.live = true;
    instance.entrance = entrance;
    instance.rarity = type->rarity;
    instance.returnRealm = at->realm;
    instance.returnAt = at->position;
    instance.returnRadius = body->radius;
    instance.clearedAtMillis = -1;
    instance.emptySinceMillis = -1;
    instance.dwellers = 0;

    // Every row that shares a door is spread over it as ONE population, so
    // the brood covers the room evenly -- soldiers, workers and babies mixed
    // through it -- instead of each termite rolling its own spot and the
    // three kinds each clumping wherever their dice fell.
    std::vector<std::pair<std::string, std::vector<Vec2>>> spots;
    for (const DungeonSpec::Entry& entry : spec.brood) {
        if (entry.door.empty()) continue;
        const auto known = std::find_if(spots.begin(), spots.end(),
                                        // Check the entry against the requested door.
                                        // Callback time O(1), space O(1).
                                        [&](const auto& s) { return s.first == entry.door; });
        if (known != spots.end()) continue;
        int count = 0;
        for (const DungeonSpec::Entry& other : spec.brood) {
            if (other.door == entry.door) count += other.count;
        }
        std::vector<Vec2> points;
        if (!map->spreadAt(entry.door, count, rng, terrain, points)) {
            contentWarning("[dungeon] map \"%s\" has no spawn \"%s\"; its brood goes in the "
                           "front door\n",
                           instance.mapId.c_str(), entry.door.c_str());
        }
        for (std::size_t i = points.size(); i > 1; --i) {
            std::swap(points[i - 1], points[rng.below(static_cast<std::uint32_t>(i))]);
        }
        spots.emplace_back(entry.door, std::move(points));
    }

    double broodHealth = 0.0;
    std::vector<Entity> placed;
    const auto place = [&](std::uint16_t index, Vec2 where, bool queen) {
        const Entity mob = queen
            ? spawning.spawnNestBoss(world, terrain, content, entrance, index, where, instance.realm,
                                     nowMillis, rng)
            : spawning.spawnMob(world, terrain, content, index, rarity, where, instance.realm,
                                nowMillis, rng);
        if (mob == NULL_ENTITY) return;
        if (queen) queenLaid = true;
        if (const Health* health = world.tryGet<Health>(mob)) broodHealth += health->max;
        placed.push_back(mob);
    };
    for (const DungeonSpec::Entry& entry : spec.brood) {
        std::vector<Vec2>* doorSpots = nullptr;
        for (auto& [door, points] : spots) {
            if (door == entry.door) doorSpots = &points;
        }
        for (int i = 0; i < entry.count; ++i) {
            Vec2 where;
            if (doorSpots != nullptr && !doorSpots->empty()) {
                where = doorSpots->back();
                doorSpots->pop_back();
            } else {
                where = map->defaultSpawn(rng, terrain);
            }
            place(entry.mobIndex, where, !queenLaid && entry.mobIndex == queenIndex);
        }
    }
    if (spec.mobsPerRegion > 0) {
        // Pick one of the actual regional rolls, so each room keeps its
        // population and the boss belongs to the region where it appears.
        struct Resident {
            std::uint16_t index;
            Vec2 where;
        };
        std::vector<Resident> residents;
        for (const MapElement& region : map->elements()) {
            if (!region.isMobRegion()) continue;
            for (int i = 0; i < spec.mobsPerRegion; ++i) {
                Vec2 where;
                if (!map->spawnInElement(region, rng, terrain, where)) continue;
                const auto index = spawning.chooseDungeonMob(content, instance.realm, where, rarity, rng);
                if (index != kInvalidIndex) residents.push_back({index, where});
            }
        }
        if (!queenLaid && !residents.empty()) {
            // A centipede would also give its tier to every segment.
            const auto end = std::partition(residents.begin(), residents.end(), [&](const Resident& r) {
                return content.mob(r.index).segmentCount == 0;
            });
            const auto limit = end == residents.begin() ? residents.end() : end;
            const auto boss = rng.below(static_cast<std::uint32_t>(limit - residents.begin()));
            place(residents[boss].index, residents[boss].where, true);
            residents.erase(residents.begin() + boss);
        }
        for (const auto& mob : residents) place(mob.index, mob.where, false);
    }
    // Tagged after every spawn: a spawn creates entities, and a component
    // added between two of them could be relocated under the next.
    for (const Entity mob : placed) {
        world.add<DungeonDweller>(mob, DungeonDweller{entrance});
        world.add<KeepAwake>(mob);
    }

    DungeonEntrance& door = world.get<DungeonEntrance>(entrance);
    door.claimed = true;
    door.realm = instance.realm;
    door.broodHealth = broodHealth;
    if (!world.has<KeepAwake>(entrance)) world.add<KeepAwake>(entrance);
    return true;
}

// Evict the dungeon system.
// Time O(entities + players + T), space O(S).
void DungeonSystem::evict(World& world, Instance& instance, Rng& rng) {
    std::vector<std::pair<Entity, double>> inside;
    Query<PlayerTag, Transform> players{world};
    // Collect matching players.
    // Callback time O(1), space O(1) (amortized).
    players.each([&](Entity e, PlayerTag&, Transform& transform) {
        if (transform.realm != instance.realm) return;
        const Body* body = world.tryGet<Body>(e);
        inside.emplace_back(e, body != nullptr ? body->radius : 25.0);
    });
    if (!moveToRealm) return;
    for (const auto& [player, radius] : inside) {
        moveToRealm(player, instance.returnRealm, exitPoint(instance, rng, radius));
    }
}

// Release the dungeon system.
// Time O(entities + contributors), space O(contributors).
void DungeonSystem::release(World& world, Instance& instance, CommandBuffer& commands) {
    // Whatever is left in the copy -- the brood of a party that gave up, the
    // drops nobody collected, shots still in the air -- goes with it.
    Query<Transform> everything{world};
    // Remove the matching entity.
    // Callback time O(1), space O(1).
    everything.each([&](Entity e, Transform& transform) {
        if (transform.realm != instance.realm || world.has<PlayerTag>(e)) return;
        if (world.has<MobTag>(e) || world.has<DropItem>(e) || world.has<ProjectileTag>(e)) {
            commands.destroy(e);
        }
    });

    // A nest still standing goes back to being an unclaimed one: the next
    // flower to walk in finds a fresh brood, and nobody keeps a share of a
    // fight that was never finished.
    const Entity entrance = instance.entrance;
    if (world.isAlive(entrance) && !world.has<Dead>(entrance)) {
        if (DungeonEntrance* door = world.tryGet<DungeonEntrance>(entrance)) {
            door->claimed = false;
            door->broodHealth = 0.0;
        }
        if (Bounty* bounty = world.tryGet<Bounty>(entrance)) bounty->replaceContributors({});
        if (world.has<KeepAwake>(entrance)) world.remove<KeepAwake>(entrance);
    }

    instance.live = false;
    instance.entrance = NULL_ENTITY;
    instance.clearedAtMillis = -1;
    instance.emptySinceMillis = -1;
    instance.dwellers = 0;
    instance.players = 0;
}

Entity DungeonSystem::spawnKeyEntrance(World& world, const Terrain& terrain,
                                       const ContentRegistry& content, SpawnSystem& spawning,
                                       Rng& rng, double nowMillis, Entity player,
                                       std::uint16_t mobIndex, Rarity rarity) {
    if (!indexed_) index(content);
    const Transform at = world.get<Transform>(player);
    if (!isWorldRealm(at.realm) || isInstance(at.realm)) return NULL_ENTITY;
    const MobConfig& mob = content.mob(mobIndex);
    if (!claim(mob.dungeon.mapId)) return NULL_ENTITY;

    // Keep the door outside the flower's reach so entry is a choice. A
    // player summon follows the same tier ceiling as a nest's minions.
    const Rarity tier = minionRarity(rarity);
    const double radius = content.mobStats(mobIndex, tier).radius * mob.maxRandomSize();
    const double reach = radius + world.get<Body>(player).radius + kDungeonExitGap;
    const double start = rng.angle();
    constexpr int directions = 16;
    Query<PlayerTag, Transform, Body> players{world};
    for (int i = 0; i < directions; ++i) {
        const Vec2 spot = at.position + Vec2::fromAngle(start + i * kTau / directions, reach);
        if (terrain.blocked(spot, at.realm) || terrain.segmentBlocked(at.position, spot, at.realm))
            continue;
        // Never pull another flower in by placing a door under it.
        bool occupied = false;
        players.each([&](Entity e, PlayerTag&, Transform& other, Body& body) {
            if (occupied || other.realm != at.realm || !isStanding(world, e)) return;
            const double gap = mob.dungeon.portal ? kTeleporterSuctionRadius : radius + body.radius;
            occupied = distanceSq(other.position, spot) <= gap * gap;
        });
        if (occupied) continue;
        const Entity entrance = spawning.spawnMob(world, terrain, content, mobIndex, tier, spot,
                                                   at.realm, nowMillis, rng);
        if (entrance != NULL_ENTITY) world.get<DungeonEntrance>(entrance).keyRarity = rarity;
        return entrance;
    }
    return NULL_ENTITY;
}

void DungeonSystem::enter(World& world, const Terrain& terrain, const ContentRegistry& content,
                          SpawnSystem& spawning, Rng& rng, double nowMillis, Entity player,
                          Entity nest) {
    if (!indexed_) index(content);
    if (!isStanding(world, nest) || !isStanding(world, player)) return;
    // Overlapping entrances can finish their dwell together. Only the
    // first can take this player out of the original realm.
    if (world.get<Transform>(player).realm != world.get<Transform>(nest).realm) return;
    const MobType* type = world.tryGet<MobType>(nest);
    const DungeonEntrance* door = world.tryGet<DungeonEntrance>(nest);
    if (type == nullptr || door == nullptr) return;
    Instance* instance = nullptr;
    if (door->claimed && isInstance(door->realm)) {
        instance = &instances_[static_cast<std::size_t>(byRealm_[realmIndex(door->realm)])];
    } else {
        // Every copy taken: the flower stays out until one comes free.
        instance = claim(content.mob(type->configIndex).dungeon.mapId);
        if (instance == nullptr) return;
        if (!populate(world, terrain, content, spawning, rng, nowMillis, *instance, nest)) {
            instance->live = false;
            return;
        }
    }
    if (instance->clearedAtMillis >= 0.0) return;
    if (moveToRealm) moveToRealm(player, instance->realm, arrivalPoint(*instance, rng, terrain));
    approaches_.erase(std::remove_if(approaches_.begin(), approaches_.end(),
                                     [&](const Approach& a) { return a.player == player; }),
                      approaches_.end());
}

// Advance active dungeons.
// Time O(n^2 + T), space O(S).
void DungeonSystem::run(World& world, const Terrain& terrain, const ContentRegistry& content,
                        SpawnSystem& spawning, CombatSystem& combat, Rng& rng, double nowMillis,
                        CommandBuffer& commands) {
    if (!indexed_) index(content);
    if (instances_.empty()) return;

    // --- who is standing on a nest -----------------------------------------
    struct Flower {
        Entity entity;
        Realm realm;
        Vec2 position;
        double radius;
    };
    std::vector<Flower> flowers;
    Query<PlayerTag, Transform, Body> players{world};
    // Collect matching players.
    // Callback time O(1), space O(1) (amortized).
    players.each([&](Entity e, PlayerTag&, Transform& transform, Body& body) {
        if (!isStanding(world, e)) return;
        flowers.push_back({e, transform.realm, transform.position, body.radius});
    });

    std::vector<Approach> stillApproaching;
    std::vector<std::pair<Entity, Entity>> entering; // (player, nest)
    Query<DungeonEntrance, Transform, Body> nests{world};
    // Collect matching nests.
    // Callback time O(flowers * items + T), space O(S) (amortized).
    nests.each([&](Entity nest, DungeonEntrance& door, Transform& transform, Body& body) {
        // Movement already handled portal suction, charge and entry this tick.
        if (door.portal || !isStanding(world, nest)) return;
        for (const Flower& flower : flowers) {
            if (flower.realm != transform.realm) continue;
            const double reach = body.radius + flower.radius;
            if (distanceSq(flower.position, transform.position) > reach * reach) continue;
            if (admits && !admits(flower.entity)) continue;
            const TeleporterState* pads = world.tryGet<TeleporterState>(flower.entity);
            if (pads != nullptr && nowMillis < pads->cooldownUntilMillis) continue;
            double since = nowMillis;
            for (const Approach& old : approaches_) {
                if (old.player == flower.entity && old.entrance == nest) since = old.sinceMillis;
            }
            stillApproaching.push_back({flower.entity, nest, since});
            if (nowMillis - since >= kDungeonEnterDwellMillis) {
                entering.emplace_back(flower.entity, nest);
            }
        }
    });
    approaches_ = std::move(stillApproaching);

    for (const auto& [player, nest] : entering) {
        enter(world, terrain, content, spawning, rng, nowMillis, player, nest);
    }

    // --- every live copy ------------------------------------------------------
    for (Instance& instance : instances_) {
        instance.dwellers = 0;
        instance.players = 0;
    }
    std::vector<std::pair<Entity, Instance*>> adopted;
    Query<MobTag, Transform> mobs{world};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity e, MobTag&, Transform& transform) {
        const int slot = byRealm_[realmIndex(transform.realm)];
        if (slot < 0) return;
        Instance& instance = instances_[static_cast<std::size_t>(slot)];
        if (!instance.live || !isStanding(world, e)) return;
        ++instance.dwellers;
        if (!world.has<DungeonDweller>(e)) {
            // Born in here after the brood was put down -- by any mob whose
            // config spawns others -- and every bit as much a part of the
            // dungeon.
            adopted.emplace_back(e, &instance);
        }
    });
    for (const auto& [mob, instance] : adopted) {
        world.add<DungeonDweller>(mob, DungeonDweller{instance->entrance});
        if (!world.has<KeepAwake>(mob)) world.add<KeepAwake>(mob);
    }
    for (const Flower& flower : flowers) {
        const int slot = byRealm_[realmIndex(flower.realm)];
        if (slot >= 0) ++instances_[static_cast<std::size_t>(slot)].players;
    }
    // Dead flowers count as inside too: one waiting on the death screen has
    // not left, and its party should not be cleaned out from under it.
    // Count matching players.
    // Callback time O(1), space O(1).
    players.each([&](Entity e, PlayerTag&, Transform& transform, Body&) {
        if (isStanding(world, e)) return;
        const int slot = byRealm_[realmIndex(transform.realm)];
        if (slot >= 0) ++instances_[static_cast<std::size_t>(slot)].players;
    });

    for (std::size_t i = 0; i < instances_.size(); ++i) {
        Instance& instance = instances_[i];
        if (!instance.live) continue;
        const Entity nest = instance.entrance;
        const bool nestStands = isStanding(world, nest);

        if (instance.clearedAtMillis < 0.0) {
            if (!nestStands) {
                // The nest went some other way -- an operator, a reset. There
                // is nothing to come out beside but where it stood.
                evict(world, instance, rng);
                release(world, instance, commands);
                continue;
            }
            if (instance.dwellers == 0) {
                // Cleared. The nest falls where it stands, to whoever did the
                // most: its ledger holds every swing the dungeon took.
                Entity killer = NULL_ENTITY;
                if (const Bounty* bounty = world.tryGet<Bounty>(nest)) {
                    double best = 0.0;
                    for (const Bounty::Share& share : bounty->contributors()) {
                        if (share.damage > best && world.isAlive(share.player)) {
                            best = share.damage;
                            killer = share.player;
                        }
                    }
                }
                combat.fell(world, nest, killer);
                // Dungeon entrances fall after the regular death pass. Roll
                // their Digger now, before this tick's loot pass and reaper.
                spawning.answerDeaths(world, terrain, content, {nest}, rng, nowMillis, 0.0, commands);
                instance.clearedAtMillis = nowMillis;
                continue;
            }
        } else if (nowMillis - instance.clearedAtMillis >= kDungeonClearedLingerMillis) {
            evict(world, instance, rng);
            release(world, instance, commands);
            continue;
        }

        if (instance.players == 0) {
            if (instance.emptySinceMillis < 0.0) instance.emptySinceMillis = nowMillis;
            if (nowMillis - instance.emptySinceMillis >= kDungeonAbandonMillis) {
                release(world, instance, commands);
            }
        } else {
            instance.emptySinceMillis = -1;
        }
    }
}

} // namespace flix
