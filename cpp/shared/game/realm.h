#pragma once
// Realms: the game's separate coordinate systems.
//
// The overworld, the PVP arena and the daily maze are three different places,
// and each one has its own coordinate space with its own origin at (0, 0). An
// entity carries WHICH space its position is in (Transform::realm), and nothing
// in one realm can see, touch, target, push or pick up anything in another:
// the broadphase keeps one grid per realm, replication only streams a viewer
// its own realm, and every terrain question is asked about a realm.
//
// The reference put the arena at (150000, 150000) and the maze at
// (200000, 200000) inside ONE world space, and lived with what that costs: a
// world clamp that drags a maze body back to the map's edge unless every
// clamp remembers the exception, a section lookup that answers nonsense for
// a far-off point, a minimap that has nothing to draw, f32 positions on the
// wire losing precision past 2^17, and a broadphase whose border cells collect
// everything outside the map. Separate spaces make all of that structurally
// impossible rather than individually guarded against.

#include <array>
#include <cstdint>

#include "shared/core/types.h"
#include "shared/game/rarity.h"

namespace flix {

enum class Realm : std::uint8_t {
    Overworld = 0, ///< the first entry of maps/maps.json (garden.tmj today)
    Arena = 1,     ///< the PVP ring
    Maze = 2,      ///< the daily maze
    // 3 and up are the OTHER world maps, one realm each, in the order
    // WorldMaps loaded them. See worldRealm() below.
};

/// How many realms can exist at once, and therefore how long every per-realm
/// array is. A cap rather than a count: the world maps are discovered at
/// runtime, and a fixed-size array indexed by realm is what keeps the
/// broadphase and the terrain grids allocation-free per tick.
///
/// At most 256, because the realm travels as a byte. Sixty-five: the shipped
/// manifest fills every one of the kMaxWorldMaps map slots (its maps, their
/// prestige twins -- see shared/game/prestige.h -- and the termite mound's
/// copies), and the Custom mode's realm was added on top of them rather than
/// taken from them. Raising it costs one broadphase Layer and one tile grid
/// header per realm, and nothing on the wire; a realm nothing was staged for
/// keeps a one-cell layer and an empty grid.
inline constexpr int kMaxRealms = 65;

/// How many world MAPS can be staged: every realm that is not the arena, the
/// maze, the waves or a hosted game.
// Trial Grounds use private generated realms. Reserving a pool keeps every
// run structurally isolated: replication, collision, AI targeting and loot
// can never cross from one player's chamber into another's.
inline constexpr int kTrialRealmCount = 24;
inline constexpr int kMaxWorldMaps = kMaxRealms - 5 - kTrialRealmCount;
inline constexpr Realm kFirstTrialRealm = static_cast<Realm>(kMaxWorldMaps + 2);
// Last realm is reserved for admin-hosted games, never a manifest slot.
inline constexpr Realm kAdminArenaRealm = static_cast<Realm>(kMaxRealms - 1);
inline constexpr const char* kAdminArenaSpawnChoice = "admin_arena";
// The one below it is the wave survival mode's (shared/game/waves.h), reached
// through a rift and never from the picker. Generated like the arena: a disc
// of open floor with no grid and no map file.
inline constexpr Realm kWavesRealm = static_cast<Realm>(kMaxRealms - 2);
inline constexpr const char* kWavesBiomeId = "waves";
// And the one below that is the Custom mode's: PVP ground baked by the
// endless realm's generator (shared/game/generated_map.h), but bounded -- a
// square kCustomReachTiles each way from the generator's origin -- and
// populated only with the mobs players designed in the skin studio
// (server/custom_mode.cpp). No map file: WorldMaps makes its world.
inline constexpr Realm kCustomRealm = static_cast<Realm>(kMaxRealms - 3);
inline constexpr const char* kCustomSpawnChoice = "custom";
/// How far the Custom realm runs from (0, 0) on every side, in tiles: 40
/// tiles of 256 units, so the square is 20480 units across -- four times
/// the PVP arena's ring (kArenaRadius, 5000 across).
inline constexpr int kCustomReachTiles = 40;
/// The Custom mode plays as florr's Rift does (its maps' disable_levels and
/// disable_talents): a flower's level and talent tree count for nothing
/// there, so everybody fights on the same footing.
/// Check whether levels count in this mode.
/// Time O(1), space O(1).
inline constexpr bool levelsCountIn(Realm realm) {
    return realm != kCustomRealm;
}
// Check whether talents count in this mode.
// Time O(1), space O(1).
inline constexpr bool talentsCountIn(Realm realm) {
    return realm != kCustomRealm;
}
/// The level a flower's health and body damage are figured at in `realm`:
/// its own, or level 1 where levels do not count.
/// Get the stat level.
/// Time O(1), space O(1).
inline constexpr int statLevel(Realm realm, int level) {
    return levelsCountIn(realm) ? level : 1;
}
/// The rarity ladders petal and mob stats are figured on in `realm`: the
/// Rift's in the Custom mode, florr's flattened ones (shared/game/rarity.h
/// kRiftScale), the game's everywhere else.
/// Look up the stat scaling for this realm.
/// Time O(1), space O(1).
inline constexpr StatScaling scalingIn(Realm realm) {
    return realm == kCustomRealm ? StatScaling::Rift : StatScaling::Normal;
}

/// A byte off the wire or out of a file, made safe.
/// Derive the realm from the byte.
/// Time O(1), space O(1).
inline constexpr Realm realmFromByte(std::uint8_t value) {
    return value < static_cast<std::uint8_t>(kMaxRealms) ? static_cast<Realm>(value) : Realm::Overworld;
}

// Get the realm index.
// Time O(1), space O(1).
inline constexpr std::size_t realmIndex(Realm realm) {
    return static_cast<std::size_t>(realm);
}

// Check for a trial realm.
// Time O(1), space O(1).
inline constexpr bool isTrialRealm(Realm realm) {
    const int value = static_cast<int>(realm);
    return value >= static_cast<int>(kFirstTrialRealm) &&
           value < static_cast<int>(kFirstTrialRealm) + kTrialRealmCount;
}
// Get the trial realm index.
// Time O(1), space O(1).
inline constexpr int trialRealmIndex(Realm realm) {
    return isTrialRealm(realm) ? static_cast<int>(realm) - static_cast<int>(kFirstTrialRealm) : -1;
}
// Get the trial realm.
// Time O(1), space O(1).
inline constexpr Realm trialRealm(int index) {
    return static_cast<Realm>(static_cast<int>(kFirstTrialRealm) + index);
}

/// The realm a world map occupies, by the slot WorldMaps loaded it into.
///
/// Slot 0 is the overworld and keeps realm 0, because that is the default a
/// Transform is born with and the value every test and every legacy record
/// already carries. The rest start after the two special realms.
/// Get the world realm.
/// Time O(1), space O(1).
inline constexpr Realm worldRealm(int mapSlot) {
    return mapSlot <= 0 ? Realm::Overworld : static_cast<Realm>(mapSlot + 2);
}

/// The map slot behind a realm, or -1 for the arena and the maze -- the two
/// realms that are generated rather than authored and have no map file.
/// Get the world map slot.
/// Time O(1), space O(1).
inline constexpr int worldMapSlot(Realm realm) {
    if (realm == Realm::Overworld) return 0;
    if (realm == Realm::Arena || realm == Realm::Maze || realm == kWavesRealm ||
        realm == kCustomRealm || realm == kAdminArenaRealm || isTrialRealm(realm))
        return -1;
    return static_cast<int>(realm) - 2;
}

/// True when a realm is one of the authored maps, i.e. has a tile grid and an
/// annotation layer of its own.
/// Check for a world realm.
/// Time O(1), space O(1).
inline constexpr bool isWorldRealm(Realm realm) {
    return worldMapSlot(realm) >= 0;
}

/// True when a realm's ground is a TILE MAP -- a grid with Tiled layers and
/// authored collision shapes behind it: every world map, and the admin arena,
/// whose map is built at run time rather than staged (shared/game/admin_arena.h).
/// What terrain and movement ask; isWorldRealm() stays the question of which
/// realms are manifest slots, with bands, doors and NPCs of their own.
/// Check for the tile map.
/// Time O(1), space O(1).
inline constexpr bool hasTileMap(Realm realm) {
    return isWorldRealm(realm) || realm == kAdminArenaRealm;
}

/// Which realms this process simulates.
///
/// Every one of them, unless the game is sharded (cpp/docs/ARCHITECTURE.md,
/// "Sharding"): then each server is given some biomes and stocks, moves and
/// fights in only those. Read by whatever would otherwise populate a realm
/// nobody here can stand in -- the spawn bands, the maps' NPCs, the bots.
struct HostedRealms {
    bool all = true;
    std::array<bool, kMaxRealms> realm{};

    // Check whether the server hosts this realm.
    // Time O(1), space O(1).
    bool hosts(Realm r) const { return all || realm[realmIndex(r)]; }
};

/// A position that knows which space it is in. What the per-tick player lists
/// carry, so a distance test between a mob and "the players" can never pair a
/// maze mob with an overworld flower that happens to share its numbers.
struct RealmPoint {
    Vec2 position;
    Realm realm = Realm::Overworld;
};

/// The spawn-picker id each realm is asked for by name. The overworld has
/// none: any other string names a biome inside it.
inline constexpr const char* kArenaSpawnChoice = "pvp";
inline constexpr const char* kMazeSpawnChoice = "maze";

// ---------------------------------------------------------------------------
// The arena
// ---------------------------------------------------------------------------
//
// A disc, as the reference's is (PVP_ARENA_RADIUS 2500), sitting in its own
// space with a margin of void around it so every coordinate stays positive.
// The margin is what the client paints dark around the ring.

inline constexpr double kArenaRadius = 2500.0;
inline constexpr double kArenaMargin = 500.0;
inline constexpr Vec2 kArenaCentre{kArenaRadius + kArenaMargin, kArenaRadius + kArenaMargin};
/// The square the arena space spans; what its broadphase grid is sized to.
inline constexpr double kArenaWorldSize = 2.0 * (kArenaRadius + kArenaMargin);
/// Where a flower joining the arena appears: 1500 east of the centre, as the
/// reference's PVP_ARENA_SPAWN is.
inline constexpr Vec2 kArenaSpawn{kArenaCentre.x + 1500.0, kArenaCentre.y};

/// True inside the ring, edge inclusive -- the reference's isInPvpArena.
/// Check the inside arena.
/// Time O(1), space O(1).
inline constexpr bool insideArena(Vec2 p) {
    return distanceSq(p, kArenaCentre) <= kArenaRadius * kArenaRadius;
}

// ---------------------------------------------------------------------------
// The waves disc
// ---------------------------------------------------------------------------
//
// flooooio's wave map is a disc of radius 1500 (wave_room.go MapRadius), and
// here it grows with each wave (waveRadius in shared/game/waves.h), so how big
// it is now is Terrain::wavesRadius. The space is laid out for the largest it
// can get, with the same margin of void as the arena: growing moves nothing.

inline constexpr double kWavesStartRadius = 1500.0;
inline constexpr double kWavesMaxRadius = 8000.0;
inline constexpr double kWavesMargin = 500.0;
inline constexpr Vec2 kWavesCentre{kWavesMaxRadius + kWavesMargin, kWavesMaxRadius + kWavesMargin};
inline constexpr double kWavesWorldSize = 2.0 * (kWavesMaxRadius + kWavesMargin);

/// A realm whose whole terrain is one disc of open floor.
struct RealmDisc {
    Vec2 centre;
    double radius = 0.0;
};
// Check for a disc realm.
// Time O(1), space O(1).
inline constexpr bool isDiscRealm(Realm realm) {
    return realm == Realm::Arena || realm == kWavesRealm || isTrialRealm(realm);
}

/// The reference's PVP rules that are numbers: a flat 100 max health for
/// everyone in the ring (PVP_MAX_HEALTH), and a quarter of what was looted
/// there surviving the walk out (PVP_INVENTORY_KEEP_RATIO).
inline constexpr double kArenaMaxHealth = 100.0;
inline constexpr double kArenaInventoryKeepRatio = 0.25;

} // namespace flix
