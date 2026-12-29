#pragma once
// Dungeons: the nests a flower walks INTO.
//
// A mob whose config carries a `dungeon` (the termite mound) is a door. A
// flower that stands on it for a moment is carried into a private copy of the
// dungeon's map -- one of the realms a `copies` entry in maps.json loads that
// file into -- and the first flower in fills it with the nest's brood. Every
// flower that walks into the same nest afterwards joins that same copy; two
// nests are two copies, and nobody from one ever sees the other.
//
// The nest itself cannot be hurt (it is Intangible). Its dungeon stands in for
// its health: a swing on anything in there is credited to the nest's ledger
// too (combat's creditSwing), and on the tick the last thing in the dungeon
// dies the nest falls where it stands in the overworld -- loot, XP, gallery
// and all, to the players whose swings fill its ledger. Everyone inside is
// carried back out beside it a few seconds later, which is long enough to
// collect what the last of the brood dropped.
//
// The colony (MobConfig::colony, the ColonyMember tag spawnMobAt puts on a
// termite) is combat's business, not this system's: applyDamage shares a hit
// on one colony mob with every colony mob connected to it by distance, in a
// dungeon or out.
//
// A copy nobody is in for a minute is cleaned out and given back, and its nest
// goes back to being an ordinary unclaimed one -- the next flower to walk in
// finds a fresh brood.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <array>
#include <functional>
#include <string>
#include <vector>

#include "shared/core/types.h"
#include "shared/ecs/command_buffer.h"
#include "shared/ecs/world.h"
#include "shared/game/config.h"
#include "shared/game/map_elements.h"
#include "shared/game/realm.h"
#include "shared/game/terrain.h"

namespace flix {

class CombatSystem;
class SpawnSystem;

/// How long a flower stands on a nest before it is taken in. Long enough that
/// walking across one is not a trip inside.
inline constexpr double kDungeonEnterDwellMillis = 600.0;
/// How long a cleared dungeon keeps its party before carrying them back out:
/// time to pick up what the last of the brood dropped.
inline constexpr double kDungeonClearedLingerMillis = 5000.0;
/// How long a copy may stand empty before it is cleaned out and given back.
inline constexpr double kDungeonAbandonMillis = 60000.0;
/// How far outside its nest's rim a flower coming out is put down.
inline constexpr double kDungeonExitGap = 80.0;

class DungeonSystem {
  public:
    /// The staged maps. Null leaves the system idle: no copies to claim.
    const WorldMaps* worldMaps = nullptr;
    /// Carries a player into another realm -- GameServer::moveEntityToRealm.
    std::function<void(Entity, Realm, Vec2)> moveToRealm;
    /// Whether this flower may be taken in at all. Bots may not: their
    /// controller only knows the overworld.
    std::function<bool(Entity)> admits;

    /// A Key is spent only if a usable entrance could be placed.
    Entity spawnKeyEntrance(World& world, const Terrain& terrain, const ContentRegistry& content,
                            SpawnSystem& spawning, Rng& rng, double nowMillis, Entity player,
                            std::uint16_t mobIndex, Rarity rarity);

    /// Join the entrance's instance or populate one on first entry.
    void enter(World& world, const Terrain& terrain, const ContentRegistry& content,
               SpawnSystem& spawning, Rng& rng, double nowMillis, Entity player, Entity entrance);

    // Advance active dungeons.
    // Time O(n^2 + T), space O(S).
    void run(World& world, const Terrain& terrain, const ContentRegistry& content,
             SpawnSystem& spawning, CombatSystem& combat, Rng& rng, double nowMillis,
             CommandBuffer& commands);

    /// True when `realm` is one of the dungeon copies.
    /// Check for an instance.
    /// Time O(1), space O(1).
    bool isInstance(Realm realm) const;

    /// Where a flower leaving the copy `realm` by its own pad comes out:
    /// beside its nest, rather than wherever the pad's `targetMap` says. False
    /// when `realm` is not a copy somebody's nest has claimed.
    /// Find the exit.
    /// Time O(1), space O(1).
    bool exitFor(Realm realm, Rng& rng, double bodyRadius, Realm& outRealm, Vec2& out) const;

    /// The rarity of the nest whose copy `realm` is. False for a realm that is
    /// not a copy, or a copy nobody's nest has claimed.
    /// Get the rarity.
    /// Time O(1), space O(1).
    bool rarityOf(Realm realm, Rarity& out) const;

  private:
    struct Instance {
        Realm realm = Realm::Overworld;
        std::string mapId;
        bool live = false;
        Entity entrance = NULL_ENTITY;
        /// The nest's own tier, kept for as long as the copy is live: the
        /// nest itself can die while flowers are still inside.
        Rarity rarity = Rarity::Common;
        Realm returnRealm = Realm::Overworld;
        Vec2 returnAt;
        double returnRadius = 0;
        double clearedAtMillis = -1;
        double emptySinceMillis = -1;
        int dwellers = 0;
        int players = 0;
    };
    struct Approach {
        Entity player = NULL_ENTITY;
        Entity entrance = NULL_ENTITY;
        double sinceMillis = 0;
    };

    // Look up the index in the dungeon system.
    // Time O(n^3), space O(items + bytes + maps) (amortized).
    void index(const ContentRegistry& content);
    // Claim the dungeon instance.
    // Time O(items * bytes), space O(1).
    Instance* claim(const std::string& mapId);
    // Populate the dungeon system.
    // Time O(n^3 + T), space O(entries^2 + S) (amortized).
    bool populate(World& world, const Terrain& terrain, const ContentRegistry& content,
                  SpawnSystem& spawning, Rng& rng, double nowMillis, Instance& instance,
                  Entity entrance);
    // Get the arrival point.
    // Time O(T), space O(S) (including defaultSpawn()).
    Vec2 arrivalPoint(const Instance& instance, Rng& rng, const Terrain& terrain) const;
    // Get the exit point.
    // Time O(1), space O(1).
    Vec2 exitPoint(const Instance& instance, Rng& rng, double bodyRadius) const;
    // Evict the dungeon system.
    // Time O(entities + players + T), space O(S).
    void evict(World& world, Instance& instance, Rng& rng);
    // Release the dungeon system.
    // Time O(entities + contributors), space O(contributors).
    void release(World& world, Instance& instance, CommandBuffer& commands);

    bool indexed_ = false;
    std::vector<Instance> instances_;
    /// Realm -> index into instances_, or -1.
    std::array<int, kMaxRealms> byRealm_{};
    std::vector<Approach> approaches_;
};

} // namespace flix
