// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/systems/mode_spawning.h"

#include <algorithm>
#include <cmath>

namespace flix {

// Get the maze population target.
// Time O(values), space O(1).
int ModeSpawner::mazePopulationTarget() {
    const double raw = std::round(activeMaze().floorCellCount() * kMazeMobsPerFloorCell);
    return static_cast<int>(std::min<double>(kMazeMaxMobs, raw));
}

// Resolve the pools.
// Time O(n^2), space O(bytes) (amortized).
void ModeSpawner::resolvePools(const ContentRegistry& content) {
    if (!arenaPoolReady_) {
        arenaPool_.clear();
        for (const ArenaMobEntry& entry : kArenaMobPool) {
            const std::uint16_t index = content.mobIndex(entry.id);
            // A pool entry the content does not define is skipped, not fatal:
            // the ring still fills from whatever it does define.
            if (index == kInvalidIndex) continue;
            arenaPool_.push_back({index, entry.weight});
        }
        arenaPoolReady_ = true;
    }

    if (!customPoolReady_ || customPoolRevision_ != content.creationRevision()) {
        customPool_.clear();
        for (std::size_t i = content.fileMobCount(); i < content.mobCount(); ++i) {
            const MobConfig& config = content.mob(static_cast<std::uint16_t>(i));
            if (!config.creation || config.creationRetired) continue;
            customPool_.push_back({static_cast<std::uint16_t>(i), 1.0});
        }
        customPoolRevision_ = content.creationRevision();
        customPoolReady_ = true;
    }

    const MazeBiome biome = activeMaze().biome();
    if (!mazePoolReady_ || mazePoolBiome_ != biome) {
        mazePool_.clear();
        // The maze borrows the mob GROUP its biome is drawn from: a garden
        // maze is full of garden mobs, and it says so by name rather than by
        // an index into a 3x3 grid the maze has nothing to do with.
        const std::uint16_t group =
            content.mobGroupIndex(kMazeBiomeGroups[static_cast<std::size_t>(biome)]);
        for (const MobGroupMember& member : content.mobGroup(group).members) {
            const MobConfig& config = content.mob(member.mob);
            bool excluded = false;
            for (const char* id : kMazeExcludedMobs) {
                if (config.id == id) excluded = true;
            }
            // A body segment is only ever laid out behind its head.
            for (std::uint16_t h = 0; h < content.mobCount() && !excluded; ++h) {
                if (content.mob(h).segmentBodyIndex == member.mob) excluded = true;
            }
            if (excluded) continue;
            // The group's own weight, so a mob that is rare in the garden is
            // rare in a garden maze too.
            mazePool_.push_back({member.mob, member.weight > 0.0 ? member.weight : 1.0});
        }
        mazePoolBiome_ = biome;
        mazePoolReady_ = true;
    }
}

// Pick the weighted.
// Time O(entries), space O(1).
std::uint16_t ModeSpawner::pickWeighted(const std::vector<PoolEntry>& pool, Rng& rng) const {
    double total = 0.0;
    for (const PoolEntry& entry : pool)
        total += entry.weight;
    if (!(total > 0.0)) return kInvalidIndex;
    double roll = rng.unit() * total;
    for (const PoolEntry& entry : pool) {
        roll -= entry.weight;
        if (roll <= 0.0) return entry.mobIndex;
    }
    return pool.back().mobIndex;
}

// Get the roll arena tier.
// Time O(1), space O(1).
Rarity ModeSpawner::rollArenaTier(Rng& rng) const {
    double total = 0.0;
    for (const double w : kArenaTierWeights)
        total += w;
    double roll = rng.unit() * total;
    for (std::size_t i = 0; i < kArenaTierWeights.size(); ++i) {
        roll -= kArenaTierWeights[i];
        if (roll <= 0.0) return static_cast<Rarity>(i);
    }
    return Rarity::Mythic;
}

// Check the near player.
// Time O(items), space O(1).
bool ModeSpawner::nearPlayer(Realm realm, Vec2 at, double gap) const {
    for (const RealmPoint& player : laps_) {
        if (player.realm != realm) continue;
        if (distanceSq(player.position, at) < gap * gap) return true;
    }
    return false;
}

// Check the near mob.
// Time O(candidates + cells + entries), space O(hits).
bool ModeSpawner::nearMob(World& world, const SpatialGrid& grid, Realm realm, Vec2 at, double radius,
                          double gap) {
    // Own radius plus clearance; the grid has already accounted for every
    // other body's size by filing it fat.
    grid.query(realm, at, radius + gap, candidates_);
    for (const Entity candidate : candidates_) {
        if (!world.has<MobTag>(candidate)) continue;
        const Transform* transform = world.tryGet<Transform>(candidate);
        const Body* body = world.tryGet<Body>(candidate);
        if (transform == nullptr || body == nullptr) continue;
        const double minDist = radius + body->radius + gap;
        if (distanceSq(transform->position, at) < minDist * minDist) return true;
    }
    return false;
}

// Check the maze body fits.
// Time O(1), space O(1).
bool ModeSpawner::mazeBodyFits(const Maze& maze, Vec2 at, double radius) {
    if (!maze.isFloor(at)) return false;
    const double r = std::min(radius, kMazeCellSize - 10.0);
    return maze.isFloor({at.x - r, at.y}) && maze.isFloor({at.x + r, at.y}) &&
           maze.isFloor({at.x, at.y - r}) && maze.isFloor({at.x, at.y + r});
}

// Count the entries in the mode spawner.
// Time O(players + mobs + values), space O(1).
void ModeSpawner::count(World& world, const std::vector<RealmPoint>& players,
                        const std::vector<RealmPoint>& laps) {
    census_ = Census{};
    laps_ = laps;
    for (const RealmPoint& player : players) {
        if (player.realm == Realm::Arena) ++census_.arenaPlayers;
        if (player.realm == Realm::Maze) ++census_.mazePlayers;
        if (player.realm == kCustomRealm) ++census_.customPlayers;
    }
    census_.mazeTarget = mazePopulationTarget();

    Query<MobTag, Transform, MobType> mobs{world};
    mobs.without<Dead, Pet>();
    // Count matching mobs.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobTag&, Transform& transform, MobType& type) {
        if (transform.realm == Realm::Arena) ++census_.arenaMobs;
        if (transform.realm == kCustomRealm) {
            // An apex is the clock's, not the crowd's: it is counted apart.
            if (type.rarity == Rarity::Apex)
                ++census_.customApex;
            else
                ++census_.customMobs;
        }
        if (transform.realm != Realm::Maze) return;
        ++census_.mazeMobs;
        // A centipede's body shares its head's tier, and only the head counts
        // as a boss -- or one ultra centipede would satisfy the boss cap
        // several times over and starve the other room.
        if (world.has<BodySegment>(e) && !world.get<BodySegment>(e).head) return;
        if (rarityIndex(type.rarity) >= rarityIndex(Rarity::Ultra)) ++census_.mazeBosses;
    });
}

// Spawn mobs for the current game mode.
// Time O(T), space O(S) (including resolvePools() and runArena()).
void ModeSpawner::run(World& world, const Terrain& terrain, const ContentRegistry& content,
                      SpawnSystem& spawner, const SpatialGrid& grid,
                      const std::vector<RealmPoint>& players, const std::vector<RealmPoint>& laps,
                      Rng& rng, double nowMillis) {
    if (nowMillis < nextPassMillis_) return;
    nextPassMillis_ = nowMillis + kModeSpawnIntervalMillis;

    resolvePools(content);
    count(world, players, laps);

    if (census_.arenaPlayers > 0) runArena(world, terrain, content, spawner, grid, rng, nowMillis);
    if (census_.customPlayers > 0) runCustom(world, terrain, content, spawner, grid, rng, nowMillis);
    if (census_.mazePlayers > 0) {
        runMaze(world, terrain, content, spawner, grid, rng, nowMillis);
        runMazeBosses(world, terrain, content, spawner, rng, nowMillis);
    }
}

// Run the arena.
// Time O(items + T), space O(S).
void ModeSpawner::runArena(World& world, const Terrain& terrain, const ContentRegistry& content,
                           SpawnSystem& spawner, const SpatialGrid& grid, Rng& rng, double nowMillis) {
    if (arenaPool_.empty()) return;
    const int target = std::min(kArenaMaxMobs, census_.arenaPlayers * kArenaMobsPerPlayer);
    const int needed = std::min(kArenaSpawnsPerPass, target - census_.arenaMobs);
    for (int i = 0; i < needed; ++i) {
        const std::uint16_t mobIndex = pickWeighted(arenaPool_, rng);
        if (mobIndex == kInvalidIndex) break;
        const Rarity tier = rollArenaTier(rng);
        const double radius = content.mobStats(mobIndex, tier).radius;
        // Uniform over the disc the body fits in, as the reference samples it.
        const double maxR = kArenaRadius - radius - kArenaSpawnEdgeMargin;
        if (maxR <= 0.0) continue;
        bool placed = false;
        for (int attempt = 0; attempt < 20 && !placed; ++attempt) {
            const Vec2 at = kArenaCentre + rng.insideCircle(maxR);
            // The gap is clear ground between the bodies, so an ultra's wide
            // hitbox keeps its edge as far off a flower as an ant's does.
            if (nearPlayer(Realm::Arena, at, kArenaSpawnPlayerGap + radius)) continue;
            if (nearMob(world, grid, Realm::Arena, at, radius, kArenaSpawnMobGap)) continue;
            if (spawner.spawnMob(world, terrain, content, mobIndex, tier, at, Realm::Arena, nowMillis,
                                 rng) != NULL_ENTITY) {
                ++census_.arenaMobs;
                placed = true;
            }
        }
    }
}

// Get the roll custom tier.
// Time O(1), space O(1).
Rarity ModeSpawner::rollCustomTier(Rng& rng) const {
    double total = 0.0;
    for (const double w : kCustomTierWeights)
        total += w;
    double roll = rng.unit() * total;
    for (std::size_t i = 0; i < kCustomTierWeights.size(); ++i) {
        roll -= kCustomTierWeights[i];
        if (roll <= 0.0) return static_cast<Rarity>(i);
    }
    return Rarity::Ultra;
}

// Check the custom spot.
// Time O(T), space O(S) (including blocked() and resolveCircle()).
bool ModeSpawner::customSpot(World& world, const Terrain& terrain, const SpatialGrid& grid, Rng& rng,
                             double radius, Vec2& out) {
    const Rect bounds = terrain.realmBounds(kCustomRealm);
    const double inset = radius + kCustomSpawnEdgeMargin;
    if (bounds.w <= 2.0 * inset || bounds.h <= 2.0 * inset) return false;
    const double fit = std::min(radius, kCustomSpawnFitRadius);
    for (int attempt = 0; attempt < 30; ++attempt) {
        const Vec2 at{rng.range(bounds.left() + inset, bounds.right() - inset),
                      rng.range(bounds.top() + inset, bounds.bottom() - inset)};
        // Open ground the body fits on (up to kCustomSpawnFitRadius of it):
        // the generator's walls, water and crystals are as solid to a design
        // as to anything.
        if (terrain.blocked(at, kCustomRealm)) continue;
        if (distanceSq(terrain.resolveCircle(at, fit, kCustomRealm), at) >= 1.0) continue;
        if (nearPlayer(kCustomRealm, at, kArenaSpawnPlayerGap + radius)) continue;
        if (nearMob(world, grid, kCustomRealm, at, radius, kArenaSpawnMobGap)) continue;
        out = at;
        return true;
    }
    return false;
}

// Run the custom.
// Time O(items + T), space O(S).
void ModeSpawner::runCustom(World& world, const Terrain& terrain, const ContentRegistry& content,
                            SpawnSystem& spawner, const SpatialGrid& grid, Rng& rng, double nowMillis) {
    if (customPool_.empty()) return;
    const int target = std::min(kCustomMaxMobs, census_.customPlayers * kCustomMobsPerPlayer);
    const int needed = std::min(kCustomSpawnsPerPass, target - census_.customMobs);
    for (int i = 0; i < needed; ++i) {
        const std::uint16_t mobIndex = pickWeighted(customPool_, rng);
        if (mobIndex == kInvalidIndex) break;
        const Rarity tier = rollCustomTier(rng);
        Vec2 at;
        // A design too big for any opening this pass is simply skipped.
        if (!customSpot(world, terrain, grid, rng, content.mobStats(mobIndex, tier).radius, at)) {
            continue;
        }
        if (spawner.spawnMob(world, terrain, content, mobIndex, tier, at, kCustomRealm, nowMillis,
                             rng) != NULL_ENTITY) {
            ++census_.customMobs;
        }
    }

    // The apex clock: started by the first flower in, then every five
    // minutes. Not the biome boss clock (clockGated false): this is its own.
    if (nextCustomApexMillis_ <= 0.0) nextCustomApexMillis_ = nowMillis + kCustomApexIntervalMillis;
    if (nowMillis < nextCustomApexMillis_) return;
    if (census_.customApex >= kCustomMaxApex) {
        nextCustomApexMillis_ = nowMillis + kCustomApexIntervalMillis;
        return;
    }
    const std::uint16_t apex = pickWeighted(customPool_, rng);
    if (apex == kInvalidIndex) return;
    Vec2 at;
    // No room this pass: tried again on the next, the clock still due.
    if (!customSpot(world, terrain, grid, rng, content.mobStats(apex, Rarity::Apex).radius, at)) {
        return;
    }
    if (spawner.spawnMob(world, terrain, content, apex, Rarity::Apex, at, kCustomRealm, nowMillis, rng,
                         /*clockGated=*/false) != NULL_ENTITY) {
        ++census_.customApex;
        nextCustomApexMillis_ = nowMillis + kCustomApexIntervalMillis;
    }
}

// Run the maze.
// Time O(items + T), space O(S).
void ModeSpawner::runMaze(World& world, const Terrain& terrain, const ContentRegistry& content,
                          SpawnSystem& spawner, const SpatialGrid& grid, Rng& rng, double nowMillis) {
    if (mazePool_.empty()) return;
    const Maze& maze = activeMaze();
    const int dim = maze.gridDim();
    if (dim <= 0) return;

    const int needed = std::min(kMazeSpawnsPerPass, census_.mazeTarget - census_.mazeMobs);
    for (int i = 0; i < needed; ++i) {
        const std::uint16_t mobIndex = pickWeighted(mazePool_, rng);
        if (mobIndex == kInvalidIndex) break;
        // Placed at the common size and re-checked at the tier's: higher tiers
        // are much bigger than the estimate the placement was made with.
        const double commonRadius = content.mobStats(mobIndex, Rarity::Common).radius;

        for (int attempt = 0; attempt < kMazeSpawnAttempts; ++attempt) {
            const int gx = static_cast<int>(rng.below(static_cast<std::uint32_t>(dim)));
            const int gy = static_cast<int>(rng.below(static_cast<std::uint32_t>(dim)));
            if (maze.cellValue(gx, gy) != 1) continue; // plain floor cells only
            const Vec2 at{kMazeOriginX + (gx + 0.2 + rng.unit() * 0.6) * kMazeCellSize,
                          kMazeOriginY + (gy + 0.2 + rng.unit() * 0.6) * kMazeCellSize};
            if (!mazeBodyFits(maze, at, commonRadius)) continue;
            if (nearPlayer(Realm::Maze, at, kMazeSpawnPlayerGap + commonRadius)) continue;
            if (nearMob(world, grid, Realm::Maze, at, commonRadius, kMazeSpawnMobGap)) continue;

            // Depth zone -> tier, with a little jitter either way. Never above
            // mythic: the maze's own ladder stops there, and its one ultra is
            // the boss room's (see below), not something a depth zone rolls.
            const int zone = maze.zoneOfCell(gx, gy);
            if (zone < 0) continue;
            int tierIndex = zone;
            const double roll = rng.unit();
            if (roll < kMazeTierUpChance)
                tierIndex = std::min(kMazeZoneCount - 1, tierIndex + 1);
            else if (roll < kMazeTierUpChance + kMazeTierDownChance)
                tierIndex = std::max(0, tierIndex - 1);
            const Rarity tier = clampRarity(tierIndex);

            const double tierRadius = content.mobStats(mobIndex, tier).radius;
            if (tierRadius > commonRadius && !mazeBodyFits(maze, at, tierRadius)) continue;

            if (spawner.spawnMob(world, terrain, content, mobIndex, tier, at, Realm::Maze, nowMillis,
                                 rng) != NULL_ENTITY) {
                ++census_.mazeMobs;
            }
            break;
        }
    }
}

// Run the maze bosses.
// Time O(points * mobs + T), space O(S).
void ModeSpawner::runMazeBosses(World& world, const Terrain& terrain, const ContentRegistry& content,
                                SpawnSystem& spawner, Rng& rng, double nowMillis) {
    if (mazePool_.empty()) return;
    const Maze& maze = activeMaze();
    int toSpawn = kMazeBossCount - census_.mazeBosses;
    if (toSpawn <= 0) return;

    for (const Vec2 spot : maze.bossSpots()) {
        if (toSpawn <= 0) break;
        // Never on someone's head, and one boss per room.
        if (nearPlayer(Realm::Maze, spot, kMazeBossPlayerGap)) continue;
        bool bossHere = false;
        Query<MobTag, Transform, MobType> mobs{world};
        mobs.without<Dead, Pet>();
        // Process each mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, Transform& transform, MobType& type) {
            if (bossHere || transform.realm != Realm::Maze) return;
            if (rarityIndex(type.rarity) < rarityIndex(Rarity::Ultra)) return;
            if (world.has<BodySegment>(e) && !world.get<BodySegment>(e).head) return;
            if (distanceSq(transform.position, spot) < kMazeBossRoomRadius * kMazeBossRoomRadius) {
                bossHere = true;
            }
        });
        if (bossHere) continue;

        const std::uint16_t mobIndex = pickWeighted(mazePool_, rng);
        if (mobIndex == kInvalidIndex) break;
        // spawnMob lays a centipede's body out behind its head by itself.
        if (spawner.spawnMob(world, terrain, content, mobIndex, Rarity::Ultra, spot, Realm::Maze,
                             nowMillis, rng) == NULL_ENTITY) {
            continue;
        }
        ++census_.mazeBosses;
        --toSpawn;
    }
}

// Clear the maze.
// Time O(entities + mobs), space O(1).
void ModeSpawner::clearMaze(World& world, CommandBuffer& commands) {
    doomed_.clear();
    Query<MobTag, Transform> mobs{world};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity e, MobTag&, Transform& transform) {
        if (transform.realm == Realm::Maze) doomed_.push_back(e);
    });
    // Destroyed, not killed: a mob removed by the rotation was not fought, so
    // it pays out nothing.
    for (const Entity e : doomed_)
        commands.destroy(e);
    mazePoolReady_ = false;
}

} // namespace flix
