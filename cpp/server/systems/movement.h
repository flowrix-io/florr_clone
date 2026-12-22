#pragma once
// The movement phase: velocity in, position out, for everything that moves.
//
// Players are the reason this file is careful. A flower is simulated here and
// nowhere else -- desiredVelocity() and integrateVelocity() out of
// constants.h, then the step below -- and the client runs no movement of its
// own: it eases every flower toward what it is sent (client/interpolation.h).
// Whatever this step does, a stall against a wall or a slide along one, is
// exactly what every screen shows.
//
// Mobs share the collision half of that path and differ only in where their
// velocity came from. Projectiles take the same step with terrain collision
// switched off: a shot flies through walls, and only the edge of the world
// stops it -- except a carrot's (Projectile::bouncesOffWalls), which meets
// walls as a body does and comes back off them.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "shared/core/types.h"
#include "shared/core/world.h"
#include "shared/game/components.h"
#include "shared/game/spatial.h"
#include "shared/game/map_elements.h"
#include "shared/game/terrain.h"
#include "server/systems/observers.h"

namespace flix {

class ContentRegistry;

/// Water costs a mob less than it costs a player.
///
/// A player picks their route and can see the bank; a mob is steered by a
/// heading and has no way to walk around a river, so slowing it as hard as a
/// player turns every stream into a place where mobs go to be shot for free.
/// Water stays a real player advantage at 0.8 without disarming the AI.
inline constexpr double kMobWaterSpeedScale = 0.8;

/// What is left of a mob's knockback after one twentieth of a second.
///
/// gardn delivers a shove as velocity (Collision.cc _deal_knockback) that its
/// 1/3 friction spends over the following ticks, so a struck mob recoils and
/// slows to a stop. Taken in one step instead, the whole shove lands between
/// two snapshots and the client -- which replays a mob's samples exactly --
/// draws it as a jump. The pass spends `1 - kKnockbackSpendDecay^(dt * 20)` of
/// what is owed each tick: the same total distance, about a third of a second
/// to deliver 95% of it.
inline constexpr double kKnockbackSpendDecay = 2.0 / 3.0;
inline constexpr double kKnockbackSpendRate = 20.0;

/// Below this a mob's owed knockback is dropped rather than spent forever.
inline constexpr double kKnockbackSettleDistance = 0.05;

// -- mob separation -----------------------------------------------------------
//
// Mobs push each other apart so a spawn wave, an escort group or a chasing
// pack spreads into a ring instead of collapsing onto one point. The push is
// radius-driven and symmetric; mass plays no part in it. The gap, the per-pair
// cap and the Jacobi headroom are shared constants; what is local to this pass
// is the grid it buckets into.

/// Broad-phase cell size for the separation pass. Its own grid rather than the
/// tick's shared one, exactly as in the reference: this pass must see pets,
/// and the shared broadphase holds whatever the systems that build it needed.
inline constexpr double kMobCollisionCellSize = 512.0;

/// Coordinates past this make cell-range loops non-terminating, so a body
/// carrying one sits the pass out entirely.
/// Past the far edge of an endless realm (about +-2.7e11).
inline constexpr double kMaxSaneWorldCoord = 1e12;

// -- integration safety rails -------------------------------------------------
//
// The failure this file exists to prevent is a body crossing a wall between
// two samples of the tile grid, and the failure the rails prevent is the fix
// for it becoming an unbounded loop. A corrupt velocity is a bug somewhere
// else; it must cost that entity a slow tick and never cost the server one.

/// Longest a single collision substep may be.
///
/// Half a tile is NOT the right number, which is why this subtracts. The
/// resolver ejects an embedded centre through the tile's NEAREST face, so a
/// substep that carries the centre past a tile's midline flips that ejection
/// to the FAR face, which is a teleport through the wall. Detection reaches
/// the scan buffer beyond the tile's rectangle, so the midline that matters
/// sits that much inside the geometric one. TypeScript's `MAX_STEP_HARD` in
/// stepPlayerMovement (src/constants.ts) subtracted its drawn outline's
/// protrusion as well; the outline is tileset artwork now and a tile collides
/// as its flat rectangle, so only the buffer is left. It only ever binds on
/// bodies wider than half a tile -- a super-tier mob, or a flower stacked with
/// size petals.
inline constexpr double kMaxSubstepLength = kTileSize * 0.5 - kCollisionScanBuffer;

/// The substep a body's REACH is measured in when its radius is smaller than
/// this; see kMaxSubstepCount. A zero-radius projectile -- or a NaN one --
/// would otherwise be given no reach at all.
inline constexpr double kMinSubstepLength = 24.0;

/// How far past its own hull one substep may carry a body's centre.
///
/// A body pressed against a wall rests one hull off the face, so a substep
/// drives the centre that much less than its length into what it walks into.
/// Past half the wall's thickness the resolver's nearest face is the FAR one
/// and the body comes out the other side. The thinnest wall authored is the
/// sewers grate's 14-unit rail, and this keeps the centre short of its middle.
/// It shortens the substep only for hulls under kMinSubstepLength minus this --
/// a mob, which meets walls as a point (kMobWallRadius), and not a flower.
inline constexpr double kMaxSubstepPenetration = 6.5;

/// Cap on a tick's travel, counted in substeps of kMinSubstepLength or the
/// body's radius, whichever is longer. Reached only by a velocity that should
/// not exist; the body is moved that far and the rest of the tick's
/// displacement is dropped. Taking LONGER substeps instead is precisely how a
/// body ends up on the far side of a wall. A body whose substeps
/// kMaxSubstepPenetration shortens takes more of them over the same reach.
inline constexpr int kMaxSubstepCount = 16;

/// How far a bubble pop carries the flower: gardn's bubble, the same at every
/// rarity and for every bubble -- the petal, the magic one and the bubble mob.
///
/// gardn adds `PLAYER_ACCELERATION * 0.56` = 1.4 to the flower's velocity and
/// moves it `velocity * 125 * (1 - damping)` a tick while damping it, which
/// sums to 125 units per unit of velocity: 175 in all. Its damping (0.992 per
/// millisecond, an e-fold every 0.125 s) is this server's friction to within
/// a percent, so the same reach spent through shoveSpeed glides the same way.
inline constexpr double kBubblePopDistance = 175.0;

/// How far past a popping bubble MOB's skin its blast reaches, edge to edge.
/// Everything within it takes the full kBubblePopDistance (over its mass);
/// nothing past it is touched.
inline constexpr double kBubblePopReach = 100.0;

/// A flower is also caught when its own petal ring reaches the bubble: the
/// ring's radius past the flower's edge plus this much for the petal's own
/// size and its lag behind the ring point. Without it a petal swung on the
/// attacking ring (gap 100, more with a third eye) pops a bubble that sits
/// just past kBubblePopReach of the flower, and nothing happens.
inline constexpr double kBubblePopRingSlack = 40.0;

/// How far a popping bubble MOB's blast shoves a mass-1 flower in reach (a
/// heavier body goes this over its mass): what a bubble petal throws one.
inline constexpr double kBubbleMobPopDistance = kBubblePopDistance;

/// The most ground one tick of a pop may cover, however many bubbles went off
/// at once.
///
/// Two ceilings, and this is the lower: stepCollide carries a body at most
/// `substepLength * kMaxSubstepCount` in a tick and TRUNCATES the rest, so a
/// stacked pop past that is reach the flower is charged for and never travels;
/// and the client stops easing a flower that moved more than 600 units between
/// snapshots and snaps it instead, which is the teleport the bubble was
/// rewritten to stop being. Written from the substep FLOOR rather than the
/// flower's own radius so a grown flower -- whose budget is larger -- is held
/// to the same smoothness the client can still draw.
inline constexpr double kMaxPopTickTravel = kMinSubstepLength * kMaxSubstepCount;

/// Speed ceiling applied to every entity before it is integrated, so one
/// arithmetic accident upstream cannot put a body 1e30 units away.
inline constexpr double kMaxMovementSpeed = 20000.0;

/// Radii above this are clamped: collision resolution is a per-tile scan, and
/// nothing in the game is four tiles wide.
inline constexpr double kMaxCollisionRadius = kTileSize * 4.0;

/// Hull given to a body with no radius of its own. A true point has nothing
/// for the tile push-out to act on, so it can come to rest exactly ON a wall
/// tile's edge and read as inside the wall from then on. Half a unit is
/// invisible and makes the push-out well defined for every body.
inline constexpr double kMinCollisionRadius = 0.5;

/// The radius a mob meets walls with: none. Its Body radius is what it fights
/// and is shoved by; against terrain only its centre counts, so a mob against
/// a wall overlaps it, and goes through any gap its centre fits through.
/// Every mob-versus-wall resolution -- its step, a shove, separation, a trailing
/// segment, a spawn -- uses this and never the Body radius, and so does every
/// NPC's, an NPC being a mob standing on the players' map.
inline constexpr double kMobWallRadius = kMinCollisionRadius;

// ---------------------------------------------------------------------------
// The step
// ---------------------------------------------------------------------------

struct StepOutcome {
    /// What the body actually achieved, which is not `velocity * dt` once a
    /// wall, the map edge or the substep cap has had its say.
    Vec2 displacement;
    /// True when tile collision or the world clamp moved the body off the
    /// path it asked for. Callers use it to rebuild velocity, so that pushing
    /// into a wall bleeds speed instead of storing it up.
    bool blocked = false;
};

/// Advances `position` by `velocity * dt`, substepped so that a fast body
/// samples the tile grid often enough never to cross a wall, and clamped to
/// the world. Free rather than a member so tests can drive it without a World.
///
/// `refuseWallCrossing` adds the reference's player containment guard: a
/// substep whose wall ejection would carry the CENTRE across solid is thrown
/// away and the body stops where it started. Off by default because the
/// reference only guards flowers: a mob's own step takes the resolver's word
/// for it, and only a bouncing shot collides with terrain at all. The few
/// other moves that opt in -- a mob's knockback being spent, a loose petal's
/// contact push, a coasting moon -- say so where they are made.
/// Move the body and resolve collisions along its path.
/// Time O(steps + T), space O(S).
StepOutcome stepCollide(const Terrain& terrain, Realm realm, Vec2& position, Vec2 velocity,
                        double radius, double dt, bool collideTerrain = true,
                        bool refuseWallCrossing = false);

/// Total, non-throwing sanitisers. Every one of them maps NaN to a safe value,
/// which is why they are written as failed `>` tests rather than `<=` ones.
/// Sanitize the collision radius.
/// Time O(1), space O(1).
double sanitizeCollisionRadius(double radius);
// Sanitize the movement velocity.
// Time O(1), space O(1).
Vec2 sanitizeMovementVelocity(Vec2 velocity);

/// Whether a shove leaves this mob where it stands.
///
/// gardn weighs a stationary mob at ten thousand times its mass, which at any
/// shove a petal deals is "never". Here that is the mobs that cannot walk: a
/// nest, a rock, a cactus, the target dummy. Nothing would ever walk one of
/// them back, so a ring that nudged a nest would leave it wherever the fight
/// ended, and in time inside a wall.
/// Check the anchored against knockback.
/// Time O(1), space O(1).
bool anchoredAgainstKnockback(World& world, const ContentRegistry& registry, Entity e);

// ---------------------------------------------------------------------------
// MovementSystem
// ---------------------------------------------------------------------------

class MovementSystem {
  public:
    /// Every staged map's annotation layer, or null when the server has none.
    ///
    /// Set once rather than passed per tick: a teleporter pad is a fixture of
    /// the map, not of the frame. Null leaves the pads inert, which is what a
    /// focused test or a bench that never loads a map wants.
    const WorldMaps* worldMaps = nullptr;

    /// Called when a pad fires: the flower goes to another MAP, and only the
    /// server can move a body between realms and tell its client.
    ///
    /// A callback rather than something this system does itself, because the
    /// move is not physics: the destination realm's tile grid has to reach
    /// that player's client before its next snapshot, and the connection
    /// layer is the only thing that can send it.
    std::function<void(Entity, Realm, Vec2)> onTeleport;

    /// Which flowers a pad may take at all. Null means every flower; the
    /// server answers false for its bots, whose controller only knows the
    /// overworld. A flower this refuses is neither pulled nor charged by a
    /// pad, so it walks over one as over open ground.
    std::function<bool(Entity)> takesTeleporters;

    /// Convenience entry point used by focused tests.
    /// Move players, mobs and projectiles.
    /// Time O(bodies + cells + candidates + T), space O(bodies + cells + S) (including collision checks).
    void run(World& world, const Terrain& terrain, double nowMillis, double dt);

    /// TypeScript advances flowers and their post-movement petal pipeline
    /// before mob AI. The server loop calls these two phases separately to
    /// preserve that ordering while this class still owns all integration.
    /// Move players and check teleporters.
    /// Time O(players + anchors + T), space O(players + S) (including terrain and teleporter checks).
    void runPlayerPhase(World& world, const Terrain& terrain, double nowMillis, double dt);
    // Move world objects and resolve collisions.
    // Time O(bodies + cells + candidates + T), space O(bodies + cells + S) (including collision checks).
    void runWorldPhase(World& world, const Terrain& terrain, double nowMillis, double dt);

    /// Replicator::viewportReach: how far past the drawn screen a flower's
    /// streamed box -- and so what it "sees" -- extends. See observers.h.
    double observerReach = kObserverViewportReach;

    /// Fits the separation grid to the maps, as GameServer fits its own (see
    /// SpatialGrid::sizeToRealms). Until then every map realm but the
    /// overworld is ONE cell, and each mob's neighbour query returns every mob
    /// in its biome: separation goes quadratic in a biome's population.
    /// Size to realms.
    /// Time O(realms + rows), space O(rows).
    void sizeToRealms(const Terrain& terrain) { separationGrid_.sizeToRealms(terrain); }
    /// Only tests read it: how they check that sizing reached this grid.
    /// Get the separation grid.
    /// Time O(1), space O(1).
    const SpatialGrid& separationGrid() const { return separationGrid_; }

  private:
    /// Queries are cached because rebuilding one per tick throws away the
    /// matched-archetype list that makes iteration free. They cannot be built
    /// in the constructor: the system is created before any World exists and
    /// is handed one per call. So they are built on first use and REBOUND when
    /// the World changes -- a cached archetype list belongs to the world it
    /// was built against, and reusing it against another reads freed storage.
    struct Queries {
        // Initialize the queries.
        // Time O(1), space O(1).
        explicit Queries(World& world);

        Query<PlayerTag, Transform, Motion, Body, PlayerInput> players;
        Query<MobTag, Transform, Motion, Body> mobs;
        Query<ProjectileTag, Transform, Motion, Projectile> projectiles;
        Query<MobTag, Transform, Faction, Health> mobTargets;
        /// NPCs a guided shot may lock onto: the ones not on the players' side.
        Query<NpcTag, Transform, Faction> npcTargets;
        /// The separation pass wants every mob that has a place and a size,
        /// whether or not it is a mover: a nest still occupies its ground.
        Query<MobTag, Transform, Body, MobType> mobBodies;
        /// The NPCs a flower cannot walk through.
        Query<NpcTag, Transform, Body> npcBodies;
        /// The petals that are solid bodies on the ground -- wax, the moon.
        Query<LoosePetal, Transform, Body> looseBodies;
        /// The loose petals that carry momentum -- the moon, which a bubble
        /// throws.
        Query<RingAnchor, Transform, Motion, Body> ringAnchors;
    };

    /// One NPC's body, flattened out of the ECS once per player pass: a handful
    /// of them, each tested against every flower.
    struct NpcDisc {
        Vec2 position;
        double radius = 0;
        Realm realm = Realm::Overworld;
    };

    /// One loose petal, flattened out of the ECS for the passes that shove it.
    /// Unlike an NpcDisc it MOVES during the pass -- every flower or mob that
    /// pushes it leaves it somewhere new for the next one -- so the position
    /// is worked on here and written back to the Transform once at the end.
    struct LooseDisc {
        Entity entity = NULL_ENTITY;
        Vec2 position;
        double radius = 0;
        double mass = 1;
        Realm realm = Realm::Overworld;
        /// A moon. Flowers walk through it (it is the thing their ring orbits,
        /// and getting shoved by your own moon only got in the way), and it is
        /// SOLID to wild mobs rather than soft: see collideLooseBodies.
        bool ringAnchor = false;
    };

    /// A homing candidate, flattened out of the ECS once per tick. Projectiles
    /// are few and targets are many, so one pass to collect beats one query
    /// walk per projectile.
    struct SeekTarget {
        Entity entity = NULL_ENTITY;
        Vec2 position;
        Team team = Team::Hostiles;
    };

    /// One mob in the separation pass, flattened out of the ECS.
    ///
    /// Every field is read once per neighbour tested, so the pass pays for the
    /// component lookups once rather than once per pair.
    struct SeparationEntry {
        Entity entity = NULL_ENTITY;
        Vec2 position;
        Realm realm = Realm::Overworld;
        double radius = 0;
        /// The centipede this mob belongs to, NULL_ENTITY for anything else.
        Entity chainHead = NULL_ENTITY;
        /// The two segments this one is joined to, which the chain pass holds
        /// at their spacing.
        Entity ahead = NULL_ENTITY;
        Entity behind = NULL_ENTITY;
        /// A gardn chain (MobConfig::gardnChain): collides with its own
        /// animal everywhere but at its joints.
        bool gardnChain = false;
        /// The config's `no_mob_collision`: neither pushes nor is pushed.
        bool noCollision = false;
        /// The config's `collides_with_own_kind`: a noCollision mob that still
        /// pushes and is pushed by the same mob type on the same team.
        bool collidesWithOwnKind = false;
        std::uint16_t configIndex = 0;
        Team team = Team::Hostiles;
        /// rarityMass() of the mob's tier: the lighter of a pair gives way more.
        double mass = 1.0;
        /// The parent this mob is still climbing out of (HoleTether::emerging),
        /// NULL_ENTITY once it is clear. The pair does not push each other.
        Entity emergingFrom = NULL_ENTITY;
        /// Found still overlapping that parent on this pass.
        bool insideParent = false;
        /// Accumulated push, applied after every pair has been evaluated.
        Vec2 push;
        /// A flower's summon. A pet and a wild mob are solid to each other:
        /// their overlap is resolved whole, every tick, rather than eased
        /// out at the capped crowd rate -- which a charging mob outran, and
        /// walked straight through the pet. See hardPush.
        bool pet = false;
        /// The pet-against-wild share of the push: uncapped, on top of `push`.
        Vec2 hardPush;
    };

    /// Not an index into the set. Fills the slot table for every entity that
    /// is not in this pass.
    static constexpr std::uint32_t kNoSeparationEntry = 0xFFFFFFFFu;

    // Bind the movement system to the world.
    // Time O(1), space O(1).
    void bind(World& world);
    /// Spends whatever a bubble threw a moon with: its velocity decays under
    /// the friction a flower's does with no input asking for any, and the
    /// body is stepped through the walls as a flower is. That shared decay is
    /// what lets popImpulse aim a pop at the moon with the flower's numbers.
    /// Run at the head of the player phase, where a flower spends ITS pop.
    /// Update the coast ring anchors.
    /// Time O(entities + T), space O(S).
    void coastRingAnchors(World& world, const Terrain& terrain, double dt);
    // Move the players.
    // Time O(players + T), space O(S).
    void movePlayers(World& world, const Terrain& terrain, double nowMillis, double dt);
    /// Flowers are solid to one another (user's rule, 2026-12-15): two that
    /// overlap are eased apart by mass, a share of the overlap a tick so the
    /// push reads as a shove rather than a snap. A dead, burrowed or phasing
    /// flower takes no part.
    void separatePlayers(World& world, const Terrain& terrain);
    struct PlayerDisc {
        Transform* transform = nullptr;
        double radius = 0.0;
        double mass = 1.0;
        Realm realm{};
    };
    std::vector<PlayerDisc> playerDiscs_;
    /// The teleporter pads: the suction well, the dwell and the jump.
    ///
    /// Part of the player pipeline rather than a system of its own because it
    /// is the last thing the reference does to a flower's position, after
    /// everything else that tick has had its say.
    /// Advance the teleporters.
    /// Time O(players + T), space O(S).
    void stepTeleporters(World& world, double nowMillis, double dt);
    /// Puts a flower back outside every NPC body it has walked into. NPCs are
    /// solid to flowers, and they do not give way: the flower is moved, the
    /// NPC stays on its mark.
    /// Push out of NPCs.
    /// Time O(items + T), space O(S) (including resolveCircle()).
    void pushOutOfNpcs(const Terrain& terrain, Transform& transform, double radius,
                       bool phase = false) const;
    /// Rebuilds npcDiscs_. NPCs do not move between the two movement phases
    /// of one tick, but either phase may be the first to run in a test.
    /// Collect the NPC discs.
    /// Time O(bodies), space O(bodies).
    void collectNpcDiscs();
    /// Rebuilds looseDiscs_ from the live transforms, and writes it back.
    /// Collect the loose discs.
    /// Time O(bodies), space O(bodies).
    void collectLooseDiscs(World& world);
    // Store the loose discs.
    // Time O(bodies), space O(1).
    void storeLooseDiscs(World& world) const;
    /// A flower walking into a loose petal: half the overlap is taken back
    /// this tick (softLooseContact in movement.cpp), the petal giving way by
    /// the flower's mass over both and no further than the walls let it, and
    /// the flower by the rest. Soft like a mob, not flush like an NPC.
    /// Shove the loose bodies.
    /// Time O(items + T), space O(S) (including softLooseContact()).
    void shoveLooseBodies(const Terrain& terrain, Transform& transform, const Body& body,
                          bool phase = false);
    /// The loose petals against everything the world phase moved, just as
    /// softly: mobs (by mass, a stationary one never giving way), NPCs (which
    /// never do), and each other (by mass). Runs after separation, so it sees
    /// the mobs where they finally stand this tick.
    /// Resolve collisions for the loose bodies.
    /// Time O(items * candidates + items^2 + T), space O(S).
    /// never do), and each other (by mass). A moon and a wild mob are not
    /// soft: half the overlap each, whole, every tick, as a pet's is. Runs
    /// after separation, so it sees the mobs where they finally stand.
    void collideLooseBodies(World& world, const Terrain& terrain);
    // Move the mobs.
    // Time O(mobs + T), space O(S).
    void moveMobs(World& world, const Terrain& terrain, double nowMillis, double dt);
    /// Whether this mob goes through walls where it stands: a Universal
    /// encounter anywhere on Hel (movement.cpp).
    /// Check the universal phases walls.
    /// Time O(1), space O(1).
    bool universalPhasesWalls(const World& world, const Terrain& terrain, Entity e,
                              const Transform& transform) const;
    // Move the projectiles.
    // Time O(projectiles + T), space O(S).
    void moveProjectiles(World& world, const Terrain& terrain, double dt);

    /// Pushes overlapping mobs apart. Runs once everything has moved, so a
    /// shove is never undone by the mover it was computed against.
    /// Push overlapping mobs apart.
    /// Time O(mobs + cells + candidates), space O(mobs + candidates).
    /// Quadratic time if every mob overlaps.
    void separateMobs(World& world, const Terrain& terrain);
    /// Flattens the eligible mobs into `separationSet_` and files them in
    /// `separationGrid_`.
    /// Build the separation set.
    /// Time O(n^2), space O(S).
    void buildSeparationSet(World& world);
    /// The seen gate (observers.h): false for a mob no flower's streamed box
    /// reaches. Such a mob neither moves nor collides this tick.
    /// Check the mob seen.
    /// Time O(views), space O(1).
    bool mobSeen(World& world, Entity e, Vec2 position, double radius, Realm realm) const;

    /// Collected lazily: a tick with no seeking projectile pays nothing.
    /// Collect the seek targets.
    /// Time O(targets), space O(1).
    void collectSeekTargets();
    // Find the seek target.
    // Time O(targets), space O(1).
    Entity findSeekTarget(Entity self, const Projectile& projectile, Team team, Vec2 position,
                          double heading) const;
    /// The one-shot launch correction. Returns the velocity the shot leaves
    /// with, which is `velocity` itself when nothing was in the cone.
    /// Aim at launch.
    /// Time O(targets), space O(1).
    Vec2 aimAtLaunch(World& world, Entity self, Vec2 position, const Projectile& projectile,
                     Vec2 velocity);

    /// Flowers to run the pads against, collected before any of them is
    /// touched: a flower that has never stood on a pad acquires its
    /// TeleporterState here, and adding a component moves the entity to
    /// another archetype -- which is not something a query walk survives.
    std::vector<Entity> teleportPlayers_;
    /// The terrain the current phase is running against, so the teleporter
    /// pass can place an arrival in the DESTINATION map without the whole
    /// system having to hold a Terrain of its own.
    const Terrain* teleportTerrain_ = nullptr;
    /// The stream a teleporter's arrival point is sampled from. Its own, and
    /// not the world's: an arrival must not consume draws from the simulation
    /// stream, or every mob spawned after somebody took a pad would differ.
    Rng teleportRng_{0x7E1E907E1EULL};

    /// Projectiles whose distance budget ended, or that reached the world's
    /// edge, this tick.
    /// Collected during the query walk and marked Dead afterwards: adding a
    /// component relocates an entity between archetypes, so doing it inline
    /// would invalidate the columns moveProjectiles is iterating.
    std::vector<Entity> spentProjectiles_;

    World* boundWorld_ = nullptr;
    std::optional<Queries> queries_;
    std::vector<SeekTarget> seekTargets_;
    /// Rebuilt at the top of every player pass. See pushOutOfNpcs().
    std::vector<NpcDisc> npcDiscs_;
    /// Rebuilt at the top of each pass that shoves loose petals.
    std::vector<LooseDisc> looseDiscs_;
    bool seekTargetsReady_ = false;

    /// Separation scratch, reused every tick so a steady state allocates
    /// nothing. `separationSlot_` is keyed by entity INDEX, which is how a
    /// grid candidate gets back to its entry in O(1).
    /// Every flower's streamed box, rebuilt at the top of each world phase.
    std::vector<ViewBox> observers_;
    std::vector<SeparationEntry> separationSet_;
    std::vector<std::uint32_t> separationSlot_;
    std::vector<Entity> separationCandidates_;
    SpatialGrid separationGrid_{kMobCollisionCellSize, SpatialGrid::Storage::CandidatesOnly};
};

} // namespace flix
