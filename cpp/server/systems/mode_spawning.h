#pragma once
// Populating the two realms that are not an authored map.
//
// spawning.h populates a MAP, and it does it from the spawn bands its author
// drew: ground no band covers grows nothing there. That rule cannot reach the
// arena or the maze, because neither is authored -- both are GENERATED, they
// carry no object layer, and there is nowhere to draw a band. They are bounded
// rooms, and the reference populates them WHOLE
// (src/server/pvpArenaSpawner.ts, src/server/mazeSpawner.ts): the arena holds
// a fixed crowd that scales with the flowers fighting in it, and the maze
// carries the reference density across every corridor at once, so exploring
// deeper always finds something rather than a bubble around wherever the
// player happened to walk in.
//
// So this system is deliberately exempt from "no band, no mobs". If a realm
// here ever became a hand-authored map, its population would move to bands and
// this file would stop covering it.
//
// This system decides WHAT goes WHERE and WHEN; building the entity is still
// SpawnSystem::spawnMob's job, which is what keeps a maze mob the same object
// an overworld one is -- same components, same drops, same AI. The mobs it
// makes carry AmbientMob like any other, and SpawnSystem's census keeps them
// for as long as anyone is in their realm, then lets them drain.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <array>
#include <cstdint>
#include <vector>

#include "server/systems/spawning.h"
#include "shared/core/types.h"
#include "shared/core/world.h"
#include "shared/game/config.h"
#include "shared/game/rarity.h"
#include "shared/game/realm.h"
#include "shared/game/spatial.h"
#include "shared/game/terrain.h"

namespace flix {

// ---------------------------------------------------------------------------
// Arena tuning (src/server/pvpArenaSpawner.ts)
// ---------------------------------------------------------------------------

/// Garden-themed mobs plus the spider, which is deliberately the rarest -- it
/// is the standout threat in the ring.
struct ArenaMobEntry {
    const char* id;
    double weight;
};
inline constexpr std::array<ArenaMobEntry, 7> kArenaMobPool = {{
    {"bee", 3},
    {"ladybug", 3},
    {"rock", 2},
    {"dandelion", 2},
    {"soldier_ant", 2},
    {"hornet", 1},
    {"spider", 1},
}};
inline constexpr std::array<double, 6> kArenaTierWeights = {{0.40, 0.30, 0.18, 0.08, 0.03, 0.01}};

inline constexpr int kArenaMobsPerPlayer = 12;
inline constexpr int kArenaMaxMobs = 60;
inline constexpr double kArenaSpawnPlayerGap = 300.0;
inline constexpr double kArenaSpawnMobGap = 80.0;
/// Mobs stay fully inside the ring: this much off the boundary on top of the
/// body's own radius.
inline constexpr double kArenaSpawnEdgeMargin = 40.0;
inline constexpr int kArenaSpawnsPerPass = 3;

// ---------------------------------------------------------------------------
// Maze tuning (src/server/mazeSpawner.ts)
// ---------------------------------------------------------------------------

/// Mobs per floor cell: the reference density (kTargetMobDensity, which is
/// also what a map's bands are sized by) over one cell's area, so a corridor
/// carries exactly a stocked band's mobs per walkable unit.
inline constexpr double kMazeMobsPerFloorCell = kTargetMobDensity * kMazeCellSize * kMazeCellSize;
/// Runaway guard above the derived target.
inline constexpr int kMazeMaxMobs = 1500;
/// No spawn lands on screen: farther than a viewport from every maze flower.
inline constexpr double kMazeSpawnPlayerGap = 1200.0;
inline constexpr double kMazeSpawnMobGap = 100.0;
inline constexpr int kMazeSpawnsPerPass = 40;
inline constexpr int kMazeSpawnAttempts = 40;
/// Ultras are the maze bosses, kept alive in the deepest rooms.
inline constexpr int kMazeBossCount = 2;
inline constexpr double kMazeBossPlayerGap = 1200.0;
inline constexpr double kMazeBossRoomRadius = 2000.0;
/// The chance the depth tier drifts one up, and one down, per spawn.
inline constexpr double kMazeTierUpChance = 0.08;
inline constexpr double kMazeTierDownChance = 0.20;

/// Types that never spawn in the maze whatever their biome's mob group says:
/// wave spawners would flood the corridors, and the utility mobs make no sense
/// there. Centipede bodies are excluded by structure -- a body only ever
/// follows a head.
inline constexpr std::array<const char*, 6> kMazeExcludedMobs = {{
    "ant_hole",
    "fire_ant_hole",
    "termite_mound",
    "target_dummy",
    "item_spawner",
    "garbage",
}};

// ---------------------------------------------------------------------------
// Custom mode tuning
// ---------------------------------------------------------------------------

/// The Custom mode's ground (kCustomRealm, four times the arena across) is
/// filled the arena's way -- a crowd that scales with the flowers in it,
/// anywhere open on the square -- but only with the skin studio's mob designs
/// (ContentRegistry::putCreationMob), every one that is not retired equally
/// likely, at every tier from common to ultra (kCustomTierWeights).
inline constexpr int kCustomMobsPerPlayer = 30;
inline constexpr int kCustomMaxMobs = 160;
inline constexpr int kCustomSpawnsPerPass = 6;
/// Common to ultra, by index (Rarity::Common .. Rarity::Ultra): the low tiers
/// most often, an ultra now and then.
inline constexpr std::array<double, 7> kCustomTierWeights = {{30, 24, 18, 12, 8, 5, 3}};
/// And an apex design, every five minutes somebody is playing, wherever there
/// is room -- at most kCustomMaxApex of them standing at once, so a mode
/// nobody is fighting in does not fill with them.
inline constexpr double kCustomApexIntervalMillis = 5.0 * 60.0 * 1000.0;
inline constexpr int kCustomMaxApex = 3;
/// And a Petal design on the ground, of a tier from common to apex, every
/// thirty seconds somebody is playing (GameServer::runCustomPetalDrops).
inline constexpr double kCustomPetalDropIntervalMillis = 30.0 * 1000.0;
/// Kept clear of the square's edge, past the mob's own radius.
inline constexpr double kCustomSpawnEdgeMargin = 200.0;
/// The most of a body that must find open ground where it is placed: an apex
/// design is several tiles across, and the generator's ground seldom opens
/// that wide. A bigger body is put where this much fits, and the walls push
/// the rest of it out as they push any mob.
inline constexpr double kCustomSpawnFitRadius = 1.5 * 256.0;

/// Both passes run on the population cadence: the arena's crowd and the
/// maze's corridors are counted, and topped up by a handful, twice a second.
inline constexpr double kModeSpawnIntervalMillis = kPopulationIntervalMillis;

class ModeSpawner {
  public:
    /// `players` is every connected flower with a body, in whatever realm; the
    /// pass keeps the ones in the arena and the maze. `laps` is the same list
    /// less the AFK ones (kAfkMillis): those still keep a realm populated, but
    /// nothing keeps its distance from them. `grid` is the tick's broadphase,
    /// for the too-close checks -- at maze density a linear scan per placement
    /// attempt is what made the reference's fill quadratic.
    /// Spawn mobs for the current game mode.
    /// Time O(T), space O(S) (including resolvePools() and runArena()).
    void run(World& world, const Terrain& terrain, const ContentRegistry& content, SpawnSystem& spawner,
             const SpatialGrid& grid, const std::vector<RealmPoint>& players,
             const std::vector<RealmPoint>& laps, Rng& rng, double nowMillis);

    /// When the Custom mode's next apex design is due (0 until somebody has
    /// played it), and a way to move that: the tests' handle on a five-minute
    /// clock.
    /// Get next custom apex time in milliseconds.
    /// Time O(1), space O(1).
    double nextCustomApexMillis() const { return nextCustomApexMillis_; }
    // Schedule the custom apex.
    // Time O(1), space O(1).
    void scheduleCustomApex(double atMillis) { nextCustomApexMillis_ = atMillis; }

    /// Destroys every mob in the maze. Called on rotation: yesterday's mobs
    /// would be standing inside today's walls.
    /// Clear the maze.
    /// Time O(entities + mobs), space O(1).
    void clearMaze(World& world, CommandBuffer& commands);

    /// The maze's live population target for the active layout.
    /// Get the maze population target.
    /// Time O(values), space O(1).
    static int mazePopulationTarget();

  private:
    /// What the current pass counted; the arena and maze passes top up
    /// against it.
    struct Census {
        int arenaPlayers = 0;
        int arenaMobs = 0;
        int mazePlayers = 0;
        int mazeMobs = 0;
        int mazeBosses = 0;
        int mazeTarget = 0;
        int customPlayers = 0;
        int customMobs = 0;
        int customApex = 0;
    };

    struct PoolEntry {
        std::uint16_t mobIndex = 0;
        double weight = 1.0;
    };

    // Resolve the pools.
    // Time O(n^2), space O(bytes) (amortized).
    void resolvePools(const ContentRegistry& content);
    // Pick the weighted.
    // Time O(entries), space O(1).
    std::uint16_t pickWeighted(const std::vector<PoolEntry>& pool, Rng& rng) const;

    // Count the entries in the mode spawner.
    // Time O(players + mobs + values), space O(1).
    void count(World& world, const std::vector<RealmPoint>& players,
               const std::vector<RealmPoint>& laps);
    // Run the arena.
    // Time O(items + T), space O(S).
    void runArena(World& world, const Terrain& terrain, const ContentRegistry& content,
                  SpawnSystem& spawner, const SpatialGrid& grid, Rng& rng, double nowMillis);
    // Run the custom.
    // Time O(items + T), space O(S).
    void runCustom(World& world, const Terrain& terrain, const ContentRegistry& content,
                   SpawnSystem& spawner, const SpatialGrid& grid, Rng& rng, double nowMillis);
    // Run the maze.
    // Time O(items + T), space O(S).
    void runMaze(World& world, const Terrain& terrain, const ContentRegistry& content,
                 SpawnSystem& spawner, const SpatialGrid& grid, Rng& rng, double nowMillis);
    // Run the maze bosses.
    // Time O(points * mobs + T), space O(S).
    void runMazeBosses(World& world, const Terrain& terrain, const ContentRegistry& content,
                       SpawnSystem& spawner, Rng& rng, double nowMillis);

    // Check the near player.
    // Time O(items), space O(1).
    bool nearPlayer(Realm realm, Vec2 at, double gap) const;
    // Check the near mob.
    // Time O(candidates + cells + entries), space O(hits).
    bool nearMob(World& world, const SpatialGrid& grid, Realm realm, Vec2 at, double radius,
                 double gap);
    /// The centre and four compass points all on floor: the reference's
    /// mazeBodyFits.
    /// Check the maze body fits.
    /// Time O(1), space O(1).
    static bool mazeBodyFits(const Maze& maze, Vec2 at, double radius);
    // Get the roll arena tier.
    // Time O(1), space O(1).
    Rarity rollArenaTier(Rng& rng) const;

    std::vector<PoolEntry> arenaPool_;
    std::vector<PoolEntry> mazePool_;
    /// The designs, rebuilt whenever one is put or retired.
    std::vector<PoolEntry> customPool_;
    std::uint32_t customPoolRevision_ = 0;
    bool customPoolReady_ = false;
    /// When the next apex design is due; 0 until somebody first plays.
    double nextCustomApexMillis_ = 0.0;

    // Get the roll custom tier.
    // Time O(1), space O(1).
    Rarity rollCustomTier(Rng& rng) const;
    /// A random open point on the Custom square a body of `radius` fits at,
    /// clear of the flowers and the mobs; false when none turned up.
    /// Check the custom spot.
    /// Time O(T), space O(S) (including blocked() and resolveCircle()).
    bool customSpot(World& world, const Terrain& terrain, const SpatialGrid& grid, Rng& rng,
                    double radius, Vec2& out);
    bool arenaPoolReady_ = false;
    MazeBiome mazePoolBiome_ = MazeBiome::Garden;
    bool mazePoolReady_ = false;

    /// The flowers a placement keeps its distance from: `laps` from run().
    std::vector<RealmPoint> laps_;
    std::vector<Entity> candidates_;
    std::vector<Entity> doomed_;
    Census census_;
    double nextPassMillis_ = 0;
};

} // namespace flix
