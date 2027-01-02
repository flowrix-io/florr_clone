// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/systems/mob_ai.h"

#include "server/systems/combat.h"
#include "server/systems/movement.h"
#include "server/systems/spawning.h"
#include "server/universal_petals.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"
#include "shared/ecs/predicates.h"
#include "shared/ecs/prefabs/effect.h"
#include "shared/ecs/prefabs/projectile.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"
#include "shared/game/rarity.h"
#include "shared/game/realm.h"
#include "shared/game/spider_geometry.h"
#include "shared/game/universal_phase.h"
#include "shared/game/universal_laser.h"

#include <algorithm>
#include <cmath>

namespace flix {
namespace {

/// A mob's ammunition at its tier, on the ladders of the realm it is fired
/// in. On the Rift (the Custom mode) its damage takes the Rift's ladder, as
/// every petal there does, and its health that ladder to the 1.3 -- florr's
/// Rift missile health (client.wasm, pow(rift, 1.3) where its own table
/// would be read).
/// Get the ammo stats.
/// Time O(1), space O(1).
PetalStats ammoStats(const ContentRegistry& registry, std::uint16_t petalIndex, Rarity rarity,
                     Realm realm) {
    const StatScaling scaling = scalingIn(realm);
    PetalStats ammo = registry.petalStats(petalIndex, rarity, scaling);
    if (scaling == StatScaling::Rift) {
        const double rung = riftScale(rarity);
        if (rung > 0.0) ammo.health = ammo.health / rung * std::pow(rung, 1.3);
    }
    return ammo;
}

} // namespace

namespace {

/// Below this a vector carries no usable direction and normalising it would
/// produce a heading out of pure rounding noise.
constexpr double kDirectionEpsilonSq = 1e-9;

// Get the universal attack.
// Time O(1), space O(1).
UniversalAttack universalAttackOf(const World& world, Entity mob) {
    const auto* event = world.tryGet<UniversalEvent>(mob);
    const auto* type = world.tryGet<MobType>(mob);
    if (event == nullptr || type == nullptr || type->rarity != Rarity::Universal) return {};
    const auto* boss = world.tryGet<UniversalBoss>(event->root);
    if (boss == nullptr || world.has<Dead>(event->root)) return {};
    return {event->root, boss->phase};
}

/// A pet's owner counts as standing still below this, in units per second.
/// Friction leaves a residual after the keys are released, and a sandstorm pet
/// shadowing that residual would creep away from a motionless flower.
constexpr double kOwnerMovingSpeed = 1.0;

/// How often the provocation watermarks are swept for mobs that have since
/// died. Nothing tells this system a mob was reaped, and a per-tick scan of
/// the whole table would cost far more than the handful of stale doubles it
/// reclaims -- ten seconds of them is a few dozen entries.
constexpr std::uint64_t kLedgerSweepTicks = 300;

/// Whether a flower is wearing something that makes it MORE conspicuous -- a
/// bulb's glow -- rather than less (poo) or neither. Only such a flower is
/// noticed by a neutral mob; see steerAggressive.
/// Check the aggro raised.
/// Time O(1), space O(1).
bool aggroRaised(const PlayerModifiers& mods) {
    return mods.aggroRadiusBonus > 0.0 || mods.aggroRangeScale > 1.0;
}

/// Where a worn cursor sends a pet of `petRarity`: true when the owner wears
/// one of the SAME tier or higher (user's rule, 2026-12-02; it used to take a
/// higher one), with `pointer` the owner's pointer in the world.
///
/// Held to the screen the owner claims (PlayerLocation, which the server has
/// already clamped), not to the pet's own view box: a zoomed-out player can
/// point past that box, and the pointer is wherever they can see. The claim is
/// also what keeps a client from naming a point across the map.
/// Check the pet pointer.
/// Time O(1), space O(1).
bool petPointer(World& world, Entity owner, Rarity petRarity, Vec2 ownerPosition, Vec2& pointer) {
    const PlayerModifiers* mods = world.tryGet<PlayerModifiers>(owner);
    if (mods == nullptr || !mods->controlsPets || petRarity > mods->petControlRarity) {
        return false;
    }
    const PlayerInput* input = world.tryGet<PlayerInput>(owner);
    if (input == nullptr) return false;
    const PlayerLocation* location = world.tryGet<PlayerLocation>(owner);
    const Vec2 half =
        (location != nullptr ? location->viewport : Vec2{kViewportWidth, kViewportHeight}) * 0.5;
    // The screen's own middle, measured from the flower.
    const Vec2 middle = location != nullptr ? location->viewOffset : Vec2{};
    const Vec2 offset = Vec2::fromAngle(input->current.aimAngle, input->current.aimDistance);
    pointer = ownerPosition + Vec2{clamp(offset.x, middle.x - half.x, middle.x + half.x),
                                   clamp(offset.y, middle.y - half.y, middle.y + half.y)};
    return true;
}

/// What a web, a honey pool or a pincer leaves of a mob's speed this tick.
///
/// A slow changes what the mob ASKS for, not how physics answers it, so it is
/// folded into the desired speed here rather than into the movement
/// integrator -- applied in both places it would land twice on one tick.
/// Get the slow factor.
/// Time O(1), space O(1).
double slowFactorOf(World& world, Entity self, double nowMillis, double topSpeed) {
    const Afflictions* afflictions = world.tryGet<Afflictions>(self);
    double factor = afflictions != nullptr && afflictions->slowed(nowMillis)
                        ? clamp(afflictions->slowFactor, 0.0, 1.0)
                        : 1.0;
    const ElementalStatus* status = world.tryGet<ElementalStatus>(self);
    if (status == nullptr) return factor;
    for (const auto& reaction : status->reactions) {
        if (reaction.until <= nowMillis) continue;
        const bool deep = reaction.damage == ElementalDamage::DeepFreeze;
        if (!deep && reaction.damage != ElementalDamage::Freeze) continue;
        const MobType* mob = world.tryGet<MobType>(self);
        if (topSpeed <= (deep ? 180.0 : 120.0) ||
            (mob != nullptr && mob->rarity <= (deep ? Rarity::Epic : Rarity::Rare))) {
            return 0.0;
        }
        factor = std::min(factor, deep ? 0.3 : 0.55);
    }
    return factor;
}

/// Whether a stinger shooter has its tail on the bearing closely enough to let
/// the volley go. Measured off the nose's OFFSET from the bearing, so it does
/// not care which side of the wrap the mob's absolute angle landed on.
/// Check the stinger aimed.
/// Time O(1), space O(1).
bool stingerAimed(double bearing, double current) {
    return kPi - std::fabs(angleDelta(bearing, current)) <= kStingerAimTolerance;
}

/// Where a stinger shooter points at the end of THIS tick -- one step of a
/// swing, already rate-limited, so the caller adopts it outright.
///
/// Worked as an OFFSET from the bearing rather than as an absolute heading,
/// and only the offset's magnitude ever changes. That is what makes the second
/// leg retrace the first instead of carrying on round: steering an ordinary
/// shortest-path turn from exactly tail-on back to nose-on is a coin flip --
/// the two directions are the same half turn to the radian -- and the coin
/// lands the same way it landed on the way out, which spins the mob through a
/// full revolution per shot. Keeping the SIDE and unwinding the magnitude
/// takes it back the way it came.
///
/// `side` is the mob's own, carried between ticks, and that is load-bearing:
/// at the top of the swing the offset is within a hair of +/-pi, and which of
/// the two an angleDelta reports depends on whichever way the bearing has just
/// drifted. Re-derived each tick, a flower strafing the opposite way to the
/// swing flips it at exactly the moment it matters and the mob unwinds the far
/// way round -- the whole bug this function exists to prevent, only now
/// invisible against a flower that happens to stand still.
/// Get the stinger facing.
/// Time O(1), space O(1).
double stingerFacing(double bearing, double current, bool winding, double step, std::int8_t& side) {
    const double offset = angleDelta(bearing, current);
    // Magnitude off the live offset, so the swing still tracks a flower that
    // moves: the sign may have wrapped, but |offset| is continuous across the
    // tail and the step below stays a step.
    const double magnitude = std::fabs(offset);
    // Chosen while the mob is still near nose-on, where the two sides really
    // are a choice, and held for the rest of the swing. Inside the deadzone it
    // is the same side every time rather than the sign of a resting mob's
    // fraction of a degree of lag; outside it the mob is already wound and
    // keeps its wind. See kStingerSideDeadzone.
    if (side == 0) side = (offset < 0.0 && magnitude > kStingerSideDeadzone) ? -1 : 1;
    const double want = winding ? std::min(kPi, magnitude + step) : std::max(0.0, magnitude - step);
    // Home. The next swing picks its side afresh rather than inheriting this
    // one, so a mob is never committed to a direction it chose a volley ago.
    if (!(want > 0.0)) {
        side = 0;
        return wrapAngle(bearing);
    }
    return wrapAngle(bearing + side * want);
}

/// One projectile, resolved where the mob decided to shoot and assembled at
/// flush time. Creating the entity from inside the mob walk would relocate the
/// very columns that walk is holding.
struct VolleyShot {
    Vec2 from;
    double angle = 0;
    double speed = 0;
    double radius = 0;
    double distance = 0;
    double damage = 0;
    /// The pool that makes the shot penetrate rather than being eaten by the
    /// first thing it touches.
    double health = kProjectileDefaultHealth;
    /// The shooter's own velocity at the moment of firing, added to the launch
    /// vector. A mob strafing across a flower leads its own volley.
    Vec2 inherited;
    /// The shooter's realm; the shot is born into the same space.
    Realm realm = Realm::Overworld;
    Entity owner = NULL_ENTITY;
    Entity creditTo = NULL_ENTITY;
    Faction faction;
    double seekRange = 0;
    double seekCone = 0;
    /// A weaving shot; zero amplitude is the straight one every other mob fires.
    double waveAmplitude = 0;
    double waveFrequency = 0;
    std::uint16_t petalIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
    std::uint32_t netId = 0;
    bool identified = false;
    UniversalAttack universal;
    /// Whether touching the shot glitches a flower; see Projectile.
    bool glitchInfecting = false;
    /// How long the shot lasts, when that is not its range restated as a
    /// flight time: a dropped shot never moves, so only this can end it.
    double lifetimeSeconds = 0;
    double customDeadline = 0;
};

// All three custom firing paths share the same slots, including stationary
// drops and seeds. A very low speed can otherwise buy hours of flight.
int reserveVolley(VolleyShot& shot, int count, CustomSpawnLimits* limits) {
    const double flight = shot.lifetimeSeconds > 0.0 ? shot.lifetimeSeconds
                                                     : shot.distance / shot.speed;
    shot.lifetimeSeconds = std::min(kCustomShotLifetimeSeconds, flight);
    if (!limits) return count;
    shot.customDeadline = limits->nowMillis() + kCustomShotLifetimeSeconds * 1000.0;
    return limits->reserveShots(shot.owner, count, kCustomShotsPerMob);
}

/// The same archetype a petal's shot is built with -- a mob's projectile is
/// the same object fired by the other side, and combat resolves both through
/// one path.
/// Spawn the shot.
/// Time O(1), space O(1).
void spawnShot(World& world, const VolleyShot& shot) {
    // A phase change can happen after the volley was queued this tick.
    if (shot.universal.root != NULL_ENTITY) {
        const auto* boss = world.tryGet<UniversalBoss>(shot.universal.root);
        if (!boss) return;
    }
    Projectile projectile;
    projectile.owner = shot.owner;
    projectile.creditTo = shot.creditTo;
    projectile.damage = shot.damage;
    // A divided mob's piece fires its share of the shot, as it bites for its
    // share of the bite.
    if (const DividedMob* divided = world.tryGet<DividedMob>(shot.owner)) {
        projectile.damage /= divided->pieces;
    }
    projectile.remainingDistance = shot.distance;
    projectile.petalConfigIndex = shot.petalIndex;
    projectile.rarity = shot.rarity;
    projectile.seekRange = shot.seekRange;
    projectile.seekCone = shot.seekCone;
    projectile.waveAmplitude = shot.waveAmplitude;
    projectile.waveFrequency = shot.waveFrequency;
    projectile.glitchInfecting = shot.glitchInfecting;
    // A dropped shot has no flight distance and supplies its own lifetime.
    const Lifetime lifetime{shot.lifetimeSeconds > 0.0 ? shot.lifetimeSeconds
                                                       : shot.distance / shot.speed};
    const Motion motion{Vec2::fromAngle(shot.angle, shot.speed) + shot.inherited};
    const Entity e = prefab::projectile(world, projectile, Transform{shot.from, shot.angle, shot.realm},
                                        motion, shot.faction, shot.radius, shot.health, lifetime);
    if (shot.customDeadline > 0.0) {
        world.add<CustomSpawn>(e, CustomSpawn{CustomSpawn::Kind::Shot, shot.owner, shot.customDeadline});
    }
    if (shot.universal.root != NULL_ENTITY) world.add<UniversalAttack>(e, shot.universal);
    if (shot.identified) world.add<NetId>(e, NetId{shot.netId});
}

/// One web, resolved where the mob decided to lay it and built at flush time,
/// for the reason a volley is.
struct WebDrop {
    Vec2 at;
    /// Only what the web is DRAWN turned by: gardn rolls one per web so a trail
    /// of them does not read as one stamp repeated.
    double angle = 0;
    Realm realm = Realm::Overworld;
    Entity owner = NULL_ENTITY;
    /// A copy of the layer's side, so the web keeps it after the spider is
    /// gone -- an orphaned field with no side hurts everything (see teamOf).
    Faction faction;
    double radius = 0;
    double slowFactor = 1.0;
    double lifetimeSeconds = 0;
    double customDeadline = 0;
    Rarity rarity = Rarity::Common;
    std::uint32_t netId = 0;
    bool identified = false;
};

/// The same archetype a Web petal's field is built with (emitGroundEffect),
/// plus the Faction above and the flag that lets it catch a flower.
/// Spawn the web.
/// Time O(1), space O(1).
void spawnWeb(World& world, const WebDrop& web) {
    GroundEffect effect;
    effect.kind = GroundEffectKind::Web;
    effect.owner = web.owner;
    effect.radius = web.radius;
    effect.slowFactor = web.slowFactor;
    effect.rarity = web.rarity;
    effect.slowsFlowers = true;
    const Entity e = prefab::groundEffect(world, effect, Transform{web.at, web.angle, web.realm},
                                          Lifetime{web.lifetimeSeconds});
    if (web.customDeadline > 0.0) {
        world.add<CustomSpawn>(e, CustomSpawn{CustomSpawn::Kind::Field, web.owner, web.customDeadline});
    }
    world.add<Faction>(e, web.faction);
    if (web.identified) world.add<NetId>(e, NetId{web.netId});
}

} // namespace

// ---------------------------------------------------------------------------
// Facing
// ---------------------------------------------------------------------------

// Steer the facing.
// Time O(1), space O(1).
double steerFacing(double current, Vec2 travel, bool hideRotation, bool reversed, double maxTurn) {
    // Drawn upright whatever it is doing: a hole and a sandstorm have no front.
    if (hideRotation) return 0.0;
    // No heading to adopt -- hold the last one. Falling back to zero here is
    // what would make a mob snap east every time it stopped.
    if (!(travel.lengthSq() > kDirectionEpsilonSq)) return wrapAngle(current);

    double want = travel.angle();
    if (reversed) want = wrapAngle(want + kPi);
    // Written as a failed > so a NaN step turns nothing rather than poisoning
    // the angle for the rest of the entity's life.
    if (!(maxTurn > 0.0)) return wrapAngle(current);

    const double delta = angleDelta(current, want);
    return wrapAngle(current + clamp(delta, -maxTurn, maxTurn));
}

// ---------------------------------------------------------------------------
// Standoff
// ---------------------------------------------------------------------------

// Get the shooter standoff.
// Time O(1), space O(1).
double shooterStandoff(double shotReach, double ownRadius, double targetRadius) {
    // What the reference holds, measured from the two skins so the number
    // means the same thing at every tier.
    const double wanted = kShooterStandoffGap + ownRadius + targetRadius;
    // What the weapon can actually cross. Without this a mob whose authored
    // `distance` is short would back out of its own range and plink missiles
    // into the dirt for the rest of the engagement.
    const double usable = (shotReach + targetRadius) * kShooterStandoffReachFraction;
    return std::min(wanted, std::max(0.0, usable));
}

// Check the shot can reach.
// Time O(1), space O(1).
bool shotCanReach(double gap, double shotReach, double targetRadius) {
    return gap <= shotReach + targetRadius;
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

// Initialize the mob AI system.
// Time O(1), space O(1).
MobAiSystem::MobAiSystem(World& world, std::uint64_t seed)
    : mobs_(world), pets_(world), segments_(world), nests_(world), rings_(world), seeds_(world),
      playerModifiers_(world), players_(world), rng_(seed) {
    // A pet is not a wild mob with a different target list: it follows an
    // owner, pops back to them and is retired off their screen, so it runs its
    // own pass below. Dead mobs still exist until the reaper runs, and a corpse
    // must not keep steering.
    mobs_.without<Dead, Pet>();
    pets_.without<Dead>();
    segments_.without<Dead>();
    playerModifiers_.without<Dead>();
    // The body grid's own filter (fileBodies), so the list holds exactly the
    // flowers a grid query could have returned.
    players_.without<ProjectileTag, Intangible>();
    // nests_ deliberately keeps Dead spawners: a dying nest is exactly when its
    // brood has to be released.
    rings_.without<Dead>();
    // seeds_ deliberately keeps Dead ones OUT but nothing else: an orphan has
    // to be found whatever state its mob left it in.
    seeds_.without<Dead>();
}

// ---------------------------------------------------------------------------
// Content
// ---------------------------------------------------------------------------

// Find the drive.
// Time O(items), space O(items).
MobAiSystem::Drive MobAiSystem::driveFor(std::uint16_t configIndex, Rarity rarity) {
    const ContentRegistry& registry = content();

    // Content is immutable once loaded, so the per-tier numbers can be cached
    // for the life of the process; a hot reload changes the hash and throws the
    // whole table away rather than leaving one stale row behind.
    // A skin-studio design edited in place (creationRevision) is a changed
    // row as much as a reload is.
    if (registry.contentHash() != drivesHash_ || registry.creationRevision() != drivesRevision_) {
        drives_.clear();
        drivesHash_ = registry.contentHash();
        drivesRevision_ = registry.creationRevision();
    }

    // An index from outside the tables gets an inert Drive and is never given a
    // row: sizing the cache from an arbitrary u16 would reserve half a million
    // entries for one corrupt mob.
    if (configIndex >= registry.mobCount()) return Drive{};

    const std::size_t tier = static_cast<std::size_t>(ladderIndex(clampRarity(rarityIndex(rarity))));
    const std::size_t key = static_cast<std::size_t>(configIndex) * kLadderRarityCount + tier;
    if (key >= drives_.size()) drives_.resize(registry.mobCount() * kLadderRarityCount);

    Drive& drive = drives_[key];
    if (!drive.valid) {
        const MobConfig& config = registry.mob(configIndex);
        const MobStats stats = registry.mobStats(configIndex, rarity);
        drive.speed = stats.speed;
        drive.chaseSpeed = stats.chaseSpeed > 0.0 ? stats.chaseSpeed : stats.speed;
        drive.attackCooldownMillis = stats.attackCooldownMillis;
        drive.ai = stats.ai;
        drive.hideRotation = config.hideRotation;
        drive.reversed = config.reversed;
        // mobs.json's `bee_ai`. gardn runs hornets and wasps on
        // tick_bee_passive as well as the bee: the stingers are bees that
        // shoot, and off a target they cruise and weave rather than hopping
        // like something that walks -- but they close on a flower straight.
        drive.beeFlight = config.beeFlight;
        drive.cruise = beeCruiseDrive(stats.speed, stats.cruiseSpeed);
        drive.beeChaseWeave = config.beeChaseWeave;
        drive.hasFlyInvulnerability = config.hasFlyInvulnerability(rarity);
        drive.crabStrafe = config.crabStrafe;
        // Read only by a chain head (steerIdle), so the flag goes on the body
        // too: a piece cut off the chain is a head of its own, and crawls as
        // gardn's does.
        drive.centipedeCrawl = config.centipedeCrawl;
        drive.diggerAi = config.diggerAi;
        drive.hornetStrafe = config.hornetStrafe;
        drive.jumps = config.jump.present;
        drive.jumpDistance = config.jump.distance;
        drive.jumpPauseMillis = config.jump.pauseMillis;
        drive.gardnMotion = stats.gardnMotion;
        drive.shoots = config.projectile.present && config.projectile.ammoPetalIndex != kInvalidIndex;
        drive.combatOrbit = config.petalRing.combatOrbit;
        // Stated in COMMON-TIER units: `distance` IS the reach a common shooter
        // gets, and a higher tier reaches further in proportion to its body.
        // See kProjectileReachReferenceScale. Deliberately the tier scale and
        // not the mob's own authored size (which the shot's CALIBRE uses): two
        // same-tier mobs of different sizes shoot equally far, they just fire
        // different-calibre shots.
        drive.shotReach = drive.shoots ? config.projectile.distance * kMobSizeScale[tier] /
                                             kProjectileReachReferenceScale
                                       : 0.0;
        // Only meaningful for something that actually shoots, and only for
        // something with a heading to turn: the flag decides which way a VOLLEY
        // leaves, a mob with no volley would spend its life flying backwards
        // for nothing, and a mob drawn upright has no tail to bring round --
        // the aim gate would simply never open and it would never fire.
        drive.stingerShooter = drive.shoots && config.stingerShooter && !config.hideRotation;
        // Custom designs can also carry a tail weapon. The special attack
        // belongs to these three species alone.
        drive.canSpinStinger = drive.stingerShooter && isBossRarity(rarity) &&
                               (config.id == "hornet" || config.id == "wasp" || config.id == "hel_wasp");
        drive.laysWeb = config.web.present && rarityIndex(rarity) >= rarityIndex(config.web.minRarity);
        if (drive.laysWeb && isBossRarity(rarity) &&
            (config.id == "spider" || config.id == "hel_spider")) {
            drive.spinWebRadiusScale = kSpiderSpinWebVisualScale *
                spiderVisualRadiusScale(config.id == "hel_spider", config.visualScale);
        }
        drive.dropsProjectile = config.dropProjectile.present;
        drive.recovers = config.recover.present;
        drive.recoverBelow = config.recover.belowFraction;
        drive.recoverMillis = config.recover.durationMillis;
        drive.disguiseSpeed = stats.disguiseSpeed;
        drive.disguiseHideRotation = config.disguise.hideRotation;
        drive.valid = true;
    }
    return drive;
}

// Look up the mob's movement behavior.
// Time O(items), space O(items).
MobAiSystem::Drive MobAiSystem::driveOf(World& world, Entity self, const MobType& type) {
    Drive drive = driveFor(type.configIndex, type.rarity);
    const MobAi* ai = world.tryGet<MobAi>(self);
    if (ai != nullptr && ai->disguised) drive = drive.disguised();
    // Scale only this encounter's copy, never the cached Apex drive.
    // Ordinary mobs, pets and NPCs retain their normal pace.
    const UniversalAttack attack = universalAttackOf(world, self);
    if (attack.root != NULL_ENTITY) {
        const auto phase = universalPhaseStats(attack.phase);
        drive.movementScale = kUniversalMobSpeedScale;
        drive.speed *= drive.movementScale;
        drive.chaseSpeed *= drive.movementScale;
        drive.cruise.thrust *= drive.movementScale;
        drive.cruise.ceiling *= drive.movementScale;
        drive.jumpDistance *= drive.movementScale;
        drive.attackCooldownMillis /= phase.fireRateScale;
    }
    if (const auto* ring = world.tryGet<MobPetalRing>(self); ring && !ring->encounterPetals.empty())
        drive.combatOrbit = true;
    return drive;
}

// Equip the behaviour.
// Time O(1), space O(1).
void MobAiSystem::equipBehaviour(World& world, Entity self, const Drive& drive, double nowMillis) {
    // What the mob is ACTUALLY running, which is what decides the components it
    // needs: a summon or a test may hand a mob a behaviour its config never
    // asked for. Read out by value up front because the adds below relocate the
    // row it comes from.
    const MobAi* brain = world.tryGet<MobAi>(self);
    const AiKind kind = brain != nullptr ? brain->kind : drive.ai;

    // Only a mob that can move idles: a hole has nothing to drift with, and
    // giving it the columns costs an archetype per nest for no behaviour.
    if (drive.speed > 0.0 && drive.ai != AiKind::Stationary) {
        if (!world.has<PassiveMotion>(self)) {
            world.add<PassiveMotion>(self, PassiveMotion{PassiveState::Idle, nowMillis, Vec2{0, 0}});
        }
        if (drive.beeFlight && !world.has<Wobble>(self)) {
            // The phase is per-bee so a field of them weaves out of step with
            // itself rather than moving as one body.
            world.add<Wobble>(self, Wobble{rng_.angle()});
        }
        // The two movers that walk to a POINT rather than hopping on a
        // heading: a chain head, whose turns have to stay long enough for the
        // body to trace, and a storm, which blows toward one.
        if ((world.has<BodySegment>(self) || kind == AiKind::Sandstorm) &&
            !world.has<WanderTarget>(self)) {
            world.add<WanderTarget>(self);
        }
    }
    // Due at once: gardn lays on `lifetime % TPS == 0`, which a mob first
    // passes on the tick it is born.
    if (drive.laysWeb && !world.has<WebClock>(self)) {
        world.add<WebClock>(self, WebClock{nowMillis});
    }
    // Due at once too, as a web is.
    if (drive.dropsProjectile && !world.has<DropClock>(self)) {
        world.add<DropClock>(self, DropClock{nowMillis});
    }
}

// Lay a spider's trail or attack web.
// Time O(T), space O(S).
void MobAiSystem::layWeb(World& world, Entity self, double nowMillis, CommandBuffer& commands,
                         double spinWebRadiusScale) {
    const bool spinAttack = spinWebRadiusScale > 0.0;
    WebClock* clock = world.tryGet<WebClock>(self);
    if (clock == nullptr || (!spinAttack && nowMillis < clock->nextMillis)) return;
    const MobType* type = world.tryGet<MobType>(self);
    const Transform* transform = world.tryGet<Transform>(self);
    const Body* body = world.tryGet<Body>(self);
    const Faction* faction = world.tryGet<Faction>(self);
    if (type == nullptr || transform == nullptr || body == nullptr || faction == nullptr) return;
    const WebSpec& spec = content().mob(type->configIndex).web;
    if (!spec.present) return;

    if (!spinAttack) {
        // Keep the trail on its own schedule. Skip a drop during the spin so
        // two webs never land on the same spot as part of one attack.
        clock->nextMillis += spec.intervalMillis;
        if (clock->nextMillis <= nowMillis) clock->nextMillis = nowMillis + spec.intervalMillis;
        if (world.get<MobAi>(self).webSpinTicksLeft > 0) return;
    }

    WebDrop web;
    web.at = transform->position;
    web.angle = rng_.angle();
    web.realm = transform->realm;
    web.owner = self;
    web.faction = *faction;
    // Off the body that is actually there, so a big roll or a big tier lays a
    // web in proportion to the animal that laid it.
    web.radius = body->radius * (spinAttack ? spinWebRadiusScale : spec.radiusScale);
    web.slowFactor = spec.slowFactor;
    web.lifetimeSeconds = spec.lifetimeMillis / 1000.0;
    if (content().mob(type->configIndex).creation) {
        web.lifetimeSeconds = std::min(kCustomFieldLifetimeSeconds, web.lifetimeSeconds);
        if (customSpawns) {
            if (!customSpawns->reserveField(self)) return;
            web.customDeadline = nowMillis + kCustomFieldLifetimeSeconds * 1000.0;
        }
    }
    web.rarity = type->rarity;
    web.identified = static_cast<bool>(allocateNetId);
    web.netId = web.identified ? allocateNetId() : 0;
    // Apply the queued change to the world.
    // Callback time O(1), space O(1).
    commands.defer([web](World& deferred) { spawnWeb(deferred, web); });
}

// Drop the projectile.
// Time O(T), space O(S).
void MobAiSystem::dropProjectile(World& world, Entity self, double nowMillis, CommandBuffer& commands) {
    DropClock* clock = world.tryGet<DropClock>(self);
    if (clock == nullptr || nowMillis < clock->nextMillis) return;
    const MobType* type = world.tryGet<MobType>(self);
    const Transform* transform = world.tryGet<Transform>(self);
    const Body* body = world.tryGet<Body>(self);
    if (type == nullptr || transform == nullptr || body == nullptr) return;
    const ContentRegistry& registry = content();
    const MobConfig& config = registry.mob(type->configIndex);
    const DropProjectileSpec& spec = config.dropProjectile;
    if (!spec.present) return;

    // Stepped from the deadline, as a web's clock is.
    const UniversalAttack attack = universalAttackOf(world, self);
    if (attack.root != NULL_ENTITY && universalUsesLasers(config, attack.phase)) return;
    const auto phase = universalPhaseStats(attack.phase);
    const double interval =
        spec.intervalMillis /
        (attack.root != NULL_ENTITY ? universalProjectileFireRate(attack.phase) : 1.0);
    clock->nextMillis += interval;
    if (clock->nextMillis <= nowMillis) clock->nextMillis = nowMillis + interval;

    // Graded at the DROPPER's tier, as a volley's ammunition is.
    const PetalStats ammo =
        ammoStats(registry, spec.petalIndex, attack.root != NULL_ENTITY ? Rarity::Apex : type->rarity,
                  transform != nullptr ? transform->realm : Realm::Overworld);
    // The petal as it looks on a flower's ring, grown with the body that
    // dropped it -- not fireVolley's calibre ladder, which is a THROWN shot's
    // size and would make the pollen a third of the petal it is.
    const double ownerScale = std::max(0.05, body->radius / kMobBaseRadius);

    // Out of the tail: behind where the mob is going, or behind where it
    // faces when it is not going anywhere.
    const Motion* motion = world.tryGet<Motion>(self);
    const double heading = motion != nullptr && motion->velocity.lengthSq() > kDirectionEpsilonSq
                               ? motion->velocity.angle()
                               : transform->angle;

    VolleyShot shot;
    shot.from = transform->position - Vec2::fromAngle(heading, body->radius);
    shot.angle = wrapAngle(heading);
    shot.realm = transform->realm;
    shot.radius = std::max(1.0, ammo.radius * ownerScale);
    // Born still and never pushed (combat does not shove a shot), so the
    // range is never spent and only the lifetime below ends it.
    shot.speed = 0.0;
    shot.distance = kWorldSize;
    shot.lifetimeSeconds = spec.lifetimeMillis / 1000.0;
    shot.damage = ammo.damage * (attack.root != NULL_ENTITY ? phase.projectileDamageScale : 1.0);
    shot.universal = attack;
    shot.health = ammo.breakable && ammo.health > 0.0 ? ammo.health : kProjectileDefaultHealth;
    shot.owner = self;
    // A pet's drop answers to its player, exactly as its volley does.
    const Pet* pet = world.tryGet<Pet>(self);
    shot.creditTo = pet != nullptr ? pet->owner : self;
    const Faction* own = world.tryGet<Faction>(self);
    shot.faction = own != nullptr ? *own : Faction{Team::Hostiles, false};
    shot.petalIndex = spec.petalIndex;
    shot.rarity = type->rarity;
    shot.glitchInfecting = config.glitchInfecting;
    if (config.creation && !reserveVolley(shot, 1, customSpawns)) return;
    shot.identified = static_cast<bool>(allocateNetId);
    shot.netId = shot.identified ? allocateNetId() : 0;
    // Apply the queued change to the world.
    // Callback time O(1), space O(1).
    commands.defer([shot](World& deferred) { spawnShot(deferred, shot); });
}

// Recover the mob AI system.
// Time O(1), space O(1).
void MobAiSystem::recover(World& world, Entity self, const Drive& drive, double nowMillis, double dt) {
    MobAi* ai = world.tryGet<MobAi>(self);
    Health* health = world.tryGet<Health>(self);
    if (ai == nullptr || health == nullptr || !health->alive() || !(health->max > 0.0)) return;
    if (!(ai->recoverPerSecond > 0.0)) {
        if (health->current >= health->max * drive.recoverBelow) return;
        // Fixed here and not re-derived each tick: a rate that chased the
        // deficit would mend every hit taken on the way as well, and finish on
        // time however hard the mob was being hit.
        ai->recoverPerSecond = (health->max - health->current) / (drive.recoverMillis / 1000.0);
    }
    // A dandelion's lockout holds the heal without ending it: the mob keeps
    // running, and picks up where it left off once the lockout lapses.
    if (!CombatSystem::healingBlocked(world, self, nowMillis)) {
        CombatSystem::landHeal(world, self, *health, ai->recoverPerSecond * dt);
    }
    if (health->current >= health->max) ai->recoverPerSecond = 0.0;
}

// ---------------------------------------------------------------------------
// Targeting
// ---------------------------------------------------------------------------

namespace {

/// A Universal going through Hel's walls sees through them too.
/// Check the sees through phased walls.
/// Time O(1), space O(1).
bool seesThroughPhasedWalls(const MobAi* ai, Vec2 target) {
    (void)target;
    return ai != nullptr && ai->phasesWalls;
}

} // namespace

// Acquire the target.
// Time O(n log n + T), space O(log candidates + S) (including segmentBlocked()).
Entity MobAiSystem::acquireTarget(World& world, const Terrain& terrain, Entity self, Vec2 from,
                                  Realm realm, double range, bool raisedOnly, const MobType* selfType) {
    ++stats_.targetScans;

    // Every flower, not a broadphase query: there are a few dozen at most,
    // and a query out to the aggro reach returns every mob and petal in it as
    // well. No reach prefilter is needed -- the circle test below is the
    // whole rule, and every flower inside its own circle (range * scale +
    // bonus) passed the grid's reach prefilter too, so the set is exactly
    // what the grid used to hand over.
    candidates_.clear();
    for (const Flower& flower : flowerList_) {
        if (flower.entity == self) continue;
        if (flower.realm != realm) continue;
        if (CombatSystem::burrowed(world, flower.entity)) continue;

        // Each flower is noticed inside its own circle: poo shrinks the range
        // and a bulb grows it, and a raised aggro radius then adds on top. How far inside that
        // circle the flower stands is one number for both "is anyone in range"
        // and "who is the most conspicuous". All of it is measured from the
        // mob's centre, the point it meets the world with (kMobWallRadius),
        // so poo shrinks the whole circle -- the body under it included.
        if (raisedOnly && !flower.raised) continue;
        // A flower passing for this mob's own kind, in a petal above its tier,
        // is not sought out: the mob is neutral to it, and a neutral mob
        // notices a glow and nothing else. Provocation does not come through
        // here (freshProvoker), so hurting the mob still turns it on the flower.
        if (selfType != nullptr && !flower.raised && flower.disguiseMob == selfType->configIndex &&
            PlayerVisuals::foolsTier(selfType->rarity, flower.disguisePetalRarity)) {
            continue;
        }
        const double gap = distance(from, flower.position);
        if (gap > kMobTargetRetainRadius) continue;
        const double score = gap - (range * flower.aggroScale + flower.aggroBonus);
        if (score > 0.0) continue;
        candidates_.push_back(Candidate{flower.entity, flower.position, score});
    }

    std::sort(candidates_.begin(), candidates_.end(),
              // Compare candidates by score.
              // Callback time O(1), space O(1).
              [](const Candidate& a, const Candidate& b) { return a.score < b.score; });

    // Nearest-first, stopping at the first one actually visible. Raycasting
    // every candidate is what turns a crowded spawn into a quadratic tick, so
    // the walk is capped -- past the cap the mob simply notices nobody this
    // decision and looks again on the next one.
    const std::size_t rays =
        std::min<std::size_t>(candidates_.size(), static_cast<std::size_t>(kTargetLosRayCap));
    const MobAi* selfAi = world.tryGet<MobAi>(self);
    for (std::size_t i = 0; i < rays; ++i) {
        if (seesThroughPhasedWalls(selfAi, candidates_[i].position) ||
            !terrain.segmentBlocked(from, candidates_[i].position, realm)) {
            return candidates_[i].entity;
        }
    }
    return NULL_ENTITY;
}

// Identify the source of the disguised.
// Time O(entities * contributors), space O(1).
bool MobAiSystem::disguisedFrom(World& world, Entity self, const MobType& selfType, Entity target) {
    const PlayerVisuals* visuals = world.tryGet<PlayerVisuals>(target);
    if (visuals == nullptr || !visuals->fools(selfType.configIndex, selfType.rarity)) {
        return false;
    }
    if (const PlayerModifiers* mods = world.tryGet<PlayerModifiers>(target)) {
        if (aggroRaised(*mods)) return false;
    }
    // Held for as long as a neutral mob would hold it: for good, once the
    // flower has hurt any part of the animal. The ledger is the mob's whole
    // life, which is gardn's neutral rule too -- what hurt it is chased.
    collectChain(world, self, chainScratch_);
    for (const Entity part : chainScratch_) {
        const Bounty* bounty = world.tryGet<Bounty>(part);
        if (bounty == nullptr) continue;
        for (const Bounty::Share& share : bounty->contributors()) {
            if (share.player == target && share.damage > 0.0) return false;
        }
    }
    return true;
}

// Acquire the pet target.
// Time O(n log n + T), space O(log candidates + S) (including segmentBlocked()).
Entity MobAiSystem::acquirePetTarget(const Terrain& terrain, Entity self, Vec2 from, Realm realm,
                                     double range) {
    if (petList_.empty()) return NULL_ENTITY;

    // Not counted as a target scan: the stat exists to report what the
    // broadphase cost, and this is a walk over a list a player's summons fit
    // in twice over.
    const double reachSq = range * range;
    candidates_.clear();
    for (const Candidate& pet : petList_) {
        if (pet.entity == self) continue;
        if (pet.realm != realm) continue;
        // Strictly inside, and with no aggro bonus applied: a bonus is
        // something a FLOWER carries to make itself conspicuous, and a summon
        // carries none of it.
        const double gapSq = distanceSq(from, pet.position);
        if (!(gapSq < reachSq)) continue;
        candidates_.push_back(Candidate{pet.entity, pet.position, gapSq});
    }

    // Squared distance sorts in the same order the distance does, so the scan
    // never takes a square root it does not have to.
    std::sort(candidates_.begin(), candidates_.end(),
              // Compare candidates by score.
              // Callback time O(1), space O(1).
              [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
    const std::size_t rays =
        std::min<std::size_t>(candidates_.size(), static_cast<std::size_t>(kTargetLosRayCap));
    for (std::size_t i = 0; i < rays; ++i) {
        if (!terrain.segmentBlocked(from, candidates_[i].position, realm)) return candidates_[i].entity;
    }
    return NULL_ENTITY;
}

// Find the nearest attacker.
// Time O(contributors), space O(1).
Entity MobAiSystem::nearestAttacker(World& world, Entity self, Vec2 from, Realm realm,
                                    double radius) const {
    // Bounty is the ledger combat already keeps of who hurt this mob, so
    // working out who to turn on is a walk over a handful of entries rather
    // than another broadphase query -- which is what lets retaliation happen on
    // the tick the hit lands.
    const Bounty* bounty = world.tryGet<Bounty>(self);
    if (bounty == nullptr) return NULL_ENTITY;

    Entity best = NULL_ENTITY;
    double bestSq = radius * radius;
    for (const Bounty::Share& share : bounty->contributors()) {
        if (share.damage <= 0.0) continue;
        if (!isStanding(world, share.player)) continue;
        if (CombatSystem::burrowed(world, share.player)) continue;
        const Transform* transform = world.tryGet<Transform>(share.player);
        if (transform == nullptr) continue;
        if (transform->realm != realm) continue;
        const double gapSq = distanceSq(from, transform->position);
        // Nearest rather than biggest contributor: the ledger accumulates over
        // the mob's entire life, so the heaviest hitter is often someone who
        // left minutes ago, while whoever is standing next to it is who a
        // player expects it to round on.
        if (gapSq <= bestSq) {
            bestSq = gapSq;
            best = share.player;
        }
    }
    return best;
}

// Hold the target.
// Time O(T), space O(S) (including segmentBlocked()).
bool MobAiSystem::holdTarget(World& world, const Terrain& terrain, Entity self, Vec2 from, Realm realm,
                             MobAi& ai, double range, double nowMillis) const {
    const Entity target = ai.target;
    if (!isStanding(world, target)) return false;
    // A flower that has gone underground is let go of at once.
    if (CombatSystem::burrowed(world, target)) return false;
    const Transform* transform = world.tryGet<Transform>(target);
    if (transform == nullptr) return false;
    // Another map is gone for good, as it is over there.
    if (transform->realm != realm) return false;
    const double gapSq = distanceSq(from, transform->position);

    // gardn's neutral AI (tick_default_neutral) has no lose clause at all:
    // what hurt it is chased until it dies, walls or no walls. The five
    // viewports stand in for gardn's culling, which is what ends that chase
    // over there -- a mob nobody can see forgets its target.
    if (ai.kind == AiKind::Neutral) {
        return gapSq <= kMobTargetRetainRadius * kMobTargetRetainRadius;
    }

    // gardn's _focus_lose_clause: a hostile mob lets go past half as far again
    // as the circle it noticed the target in. The circle is the one
    // acquireTarget() measured -- the flower's own, bulb and poo included -- so
    // nothing it can acquire is let go of on the next tick.
    //
    // Poo shrinks the circle a mob NOTICES a flower in, never the leash of a
    // chase already under way (user's report, 2026-12-15): a poo that came
    // back from its reload used to cut the leash to three quarters mid-chase,
    // and every hostile mob after the flower let go at once. A bulb's larger
    // circle still lengthens the leash.
    double noticed = range;
    if (!world.has<Pet>(target)) {
        if (const PlayerModifiers* mods = world.tryGet<PlayerModifiers>(target)) {
            noticed = range * std::max(1.0, mods->aggroRangeScale) + mods->aggroRadiusBonus;
        }
    }
    const double leash = std::min(noticed * kMobTargetLeashScale, kMobTargetRetainRadius);
    if (gapSq > leash * leash) return false;

    // ...and once a wall has hidden it for kMobSightGraceMillis straight, not
    // on the first ray that hits one: dropping at once made hugging a wall a
    // free escape from every mob in the game.
    if (seesThroughPhasedWalls(&ai, transform->position) ||
        !terrain.segmentBlocked(from, transform->position, realm)) {
        ai.unseenTarget = NULL_ENTITY;
        return true;
    }
    if (ai.unseenTarget != target) {
        ai.unseenTarget = target;
        ai.unseenSinceMillis = nowMillis;
    }
    return nowMillis - ai.unseenSinceMillis < kMobSightGraceMillis;
}

// Collect the chain.
// Time O(1), space O(1) (expected, amortized).
void MobAiSystem::collectChain(World& world, Entity self, std::vector<Entity>& out) const {
    out.clear();
    out.push_back(self);
    if (!world.has<BodySegment>(self)) return;

    // Bounded by the number of links that exist rather than by reaching the
    // tail: repairChains() cuts cycles in the pass AFTER this one, so a chain
    // that closed on itself this tick must not be walked forever.
    Entity ahead = self;
    for (std::size_t links = followerOf_.size(); links > 0; --links) {
        const auto next = followerOf_.find(ahead);
        if (next == followerOf_.end()) return;
        out.push_back(next->second);
        ahead = next->second;
    }
}

// Get the fresh provoker.
// Time O(entities * contributors), space O(1) (expected).
Entity MobAiSystem::freshProvoker(World& world, Entity self, Vec2 from, Realm realm) {
    collectChain(world, self, chainScratch_);

    double total = 0.0;
    for (const Entity part : chainScratch_) {
        const Bounty* bounty = world.tryGet<Bounty>(part);
        if (bounty == nullptr) continue;
        for (const Bounty::Share& share : bounty->contributors())
            total += share.damage;
    }
    if (!(total > 0.0)) return NULL_ENTITY;

    // No watermark means this mob has never been looked at, and it is looked
    // at on the first tick of its life, so anything already on the ledger got
    // there since it was born and counts as fresh.
    const auto seen = ledgerSeen_.find(self);
    const double before = seen != ledgerSeen_.end() ? seen->second : 0.0;
    if (seen != ledgerSeen_.end())
        seen->second = total;
    else
        ledgerSeen_.emplace(self, total);
    if (!(total > before)) return NULL_ENTITY;

    // Nearest contributor rather than whichever share grew: the ledger records
    // how much each player has taken off the animal, never who took it last,
    // and with one attacker -- which is nearly every fight -- they are the same
    // player anyway. The radius is a cost bound and not a rule: the reference
    // provokes from any distance at all, and a provocation from further out
    // than this is dropped by the retention test on the very same tick.
    Entity best = NULL_ENTITY;
    double bestSq = kMobTargetRetainRadius * kMobTargetRetainRadius;
    for (const Entity part : chainScratch_) {
        const Entity found = nearestAttacker(world, part, from, realm, kMobTargetRetainRadius);
        if (found == NULL_ENTITY) continue;
        const Transform* at = world.tryGet<Transform>(found);
        if (at == nullptr) continue;
        const double gapSq = distanceSq(from, at->position);
        if (gapSq <= bestSq) {
            bestSq = gapSq;
            best = found;
        }
    }
    return best;
}

// Record the attack.
// Time O(entries), space O(1).
void MobAiSystem::stampAttack(World& world, Entity self, MobAi& ai, double nowMillis,
                              const Drive& drive) {
    double cooldown = drive.attackCooldownMillis;
    if (!(cooldown > 0.0)) {
        const ContactDamage* contact = world.tryGet<ContactDamage>(self);
        cooldown = contact != nullptr ? contact->intervalMillis : kMobHitIntervalMillis;
    }
    if (nowMillis - ai.lastAttackMillis < cooldown) return;

    // Combat owns the per-victim ledger; the AI only reads it, so the two can
    // never disagree about whether this victim has already been hit.
    const HitCooldowns* hits = world.tryGet<HitCooldowns>(self);
    if (hits != nullptr && !hits->ready(ai.target, nowMillis)) return;

    ai.lastAttackMillis = nowMillis;
    ++stats_.attacks;
}

// Fire the volley.
// Time O(commands + T), space O(S).
void MobAiSystem::fireVolley(World& world, Entity shooter, const MobType& type, MobAi& ai,
                             const Drive& drive, Vec2 from, double aimAngle, Vec2 shooterVelocity,
                             double nowMillis, CommandBuffer& commands) {
    const ContentRegistry& registry = content();
    const ProjectileSpec& spec = registry.mob(type.configIndex).projectile;
    if (!spec.present || spec.ammoPetalIndex == kInvalidIndex) return;
    const UniversalAttack attack = universalAttackOf(world, shooter);
    if (attack.root != NULL_ENTITY &&
        universalUsesLasers(registry.mob(type.configIndex), attack.phase)) {
        ai.burstRemaining = 0;
        return;
    }
    const auto phase = universalPhaseStats(attack.phase);
    const double fireRate =
        attack.root != NULL_ENTITY ? universalProjectileFireRate(attack.phase) : 1.0;

    // The mob's own cadence. Two thousand milliseconds is the fallback for a
    // config that states none, not the rate every shooter fires at.
    const double cadenceRatio = attack.root != NULL_ENTITY ? phase.fireRateScale / fireRate : 1.0;
    const double cooldown = drive.attackCooldownMillis > 0.0 ? drive.attackCooldownMillis * cadenceRatio
                                                             : kDefaultVolleyCooldownMillis / fireRate;

    // A BURST is several volleys off one cooldown -- a mantis's three peas --
    // and the only difference it makes here is which clock the next shot is
    // gated on: the burst's own gap while it runs, the mob's full cadence to
    // start a new one.
    //
    // The authored gap fires AS WRITTEN. Not scaled by the tier, not capped
    // against the cadence, not floored by how big the shots have grown -- all
    // three were tried and all three are the same mistake, which is an engine
    // that quietly fires a number other than the one in the data. The failure
    // is silent and it is infuriating: the author edits mobs.json, nothing
    // moves, and there is nothing on screen to say why.
    //
    // The thing those adjustments were reaching for is real -- a shot's calibre
    // grows with the shooter's body, so at the very top of the ladder an apex
    // mantis's peas are wider than the gap a short interval leaves between
    // them and the burst can arrive as one blob. That is still the author's to
    // fix, in `burstIntervalMillis`, where they can see it: speed is stated in
    // the file and no longer grows with the shot (see below), so nothing here
    // silently compensates. The interval fires as written.
    const int burst = std::max(1, spec.burstCount);
    const double burstInterval = spec.burstIntervalMillis / fireRate;

    // The staleness test is what keeps a burst from outliving the engagement
    // that started it. A mob whose target walks out of range mid-burst stops
    // being asked to fire at all, so its remainder would otherwise sit there
    // and go off the instant something wandered back in -- two peas with no
    // wind-up, from a mob that had been idle for a minute.
    //
    // Measured against the burst's OWN gap and not against the cooldown: those
    // are different clocks, a burst is perfectly entitled to fire slower than
    // the mob re-arms, and a window tied to the cadence would silently cut a
    // burst short the moment a config asked for a gap that long.
    const bool inBurst = ai.burstRemaining > 0 &&
                         nowMillis - ai.lastProjectileMillis < burstInterval * kBurstStaleFactor;
    if (!inBurst) ai.burstRemaining = 0;
    const double gate = inBurst ? burstInterval : cooldown;
    // A spin schedules its own volleys by angle. Only the last one starts
    // the normal reload, so the tail stays armed for the whole barrage.
    const bool spinning = ai.stingerSpinTick > 0;
    if (!spinning && nowMillis - ai.lastProjectileMillis < gate) return;

    // Replace a ready volley with the warning. Rolling after the firing gate
    // gives each attack one chance, even when the tail has held aim for many ticks.
    if (!spinning && drive.canSpinStinger && nowMillis >= ai.stingLoadedAtMillis &&
        rng_.chance(kStingerSpinChance)) {
        ai.stingerSpinRarity =
            usesBossAttacks(world, shooter, type, worldMaps) ? Rarity::Ultra : Rarity::Mythic;
        ai.stingerSpinTick = -kStingerShakeTicks;
        ai.stingerSide = 0;
        return;
    }

    const std::size_t tier =
        static_cast<std::size_t>(ladderIndex(clampRarity(rarityIndex(type.rarity))));
    const double scaling = kMobSizeScale[tier];

    // The spin's fixed grade applies to the actual stats and the projectile
    // clients see, even when the shooter is a Universal encounter.
    const Transform* shooterAt = world.tryGet<Transform>(shooter);
    const Rarity rarity = spinning ? ai.stingerSpinRarity : type.rarity;
    const bool encounterStats = !spinning && attack.root != NULL_ENTITY;
    const PetalStats ammo = ammoStats(registry, spec.ammoPetalIndex,
                                      encounterStats ? Rarity::Apex : rarity,
                                      shooterAt != nullptr ? shooterAt->realm : Realm::Overworld);

    const double speed = spec.speed > 0.0 ? spec.speed : kDefaultProjectileSpeed;
    // The same number the standoff is measured against -- taken off the Drive
    // rather than recomputed, so a mob can never hold a gap its own missiles
    // cannot cross. See Drive::shotReach.
    const double reach = drive.shotReach;
    if (!(reach > 0.0) || !(speed > 0.0)) return;

    // How much bigger than a stock body this shooter is. It carries BOTH the
    // rarity step and the mob's own authored `size`, which is the difference
    // from the bare tier scale it replaces: a hornet is a size-1.3 mob, and
    // its missiles are now 1.3x an ordinary shooter's rather than identical to
    // them. For a size-1 mob this is exactly kMobSizeScale[tier] and nothing
    // about its volley moves.
    const Body* shooterBody = world.tryGet<Body>(shooter);
    const double ownerScale = shooterBody != nullptr ? mobShotOwnerScale(shooterBody->radius) : scaling;

    VolleyShot shot;
    if (const Transform* shooterAt = world.tryGet<Transform>(shooter)) shot.realm = shooterAt->realm;
    // The shot's calibre comes off the ammunition petal's `size` stat, then is
    // scaled by the SHOOTER's body on its own divisor -- reach and size grow at
    // different rates with rarity. Off `size` and not off the ammunition's
    // radius, matching the reference (`petalStats.size * scaling / 3` into a
    // `size * 20 / 2` body): a hornet's missile is the same calibre it always
    // was however the petal it is made of collides.
    //
    // The stock calibre -- the same shot off a size-1 common shooter -- is kept
    // beside it because the weave is stated against it.
    const double stockRadius = mobShotRadius(ammo.size, 1.0);
    shot.radius = mobShotRadius(ammo.size, ownerScale);
    // A stinger shooter has already turned its tail onto the target (see
    // steerAggressive), so the shot leaves the tail end of the sprite, from
    // where the client has been drawing it loaded. Everything else fires from
    // its centre, as the reference does. A fan of stings (the hel wasp's) is
    // loaded one per bearing, so each shot leaves from its own point on the
    // tail, the muzzle distance out along its own angle -- set in the loop.
    // Keep large encounter shots visible at the outer edge of the boss.
    const double muzzle =
        attack.root != NULL_ENTITY && shooterBody != nullptr
            ? shooterBody->radius * std::max(1.0, registry.mob(type.configIndex).visualScale) +
                  shot.radius * 1.25
        : drive.stingerShooter && shooterBody != nullptr
            ? stingerMuzzleDistance(shooterBody->radius, shot.radius)
            : 0.0;
    shot.from = from;
    // SPEED does NOT ride the calibre. `speed` in mobs.json is what a shot of
    // this mob flies at whatever size it came out, so an apex missile is a
    // common one drawn bigger rather than a faster weapon, and the file stays
    // the only authority on how fast anything travels.
    //
    // What that costs is real and is accepted: a big shot is wider than the
    // clear air a short `burstInterval` leaves between shots of stock size, so
    // a burst tightens as the ladder climbs, and a reach that grows with the
    // tier now takes proportionally longer to cross. Both are the author's to
    // tune in mobs.json -- the engine firing a speed nobody wrote is worse
    // than either.
    //
    // The calibre is still needed for the weave below.
    const double calibreScale = shot.radius / stockRadius;
    shot.speed = speed;
    shot.distance = reach;
    shot.damage = ammo.damage * (encounterStats ? phase.projectileDamageScale : 1.0);
    shot.universal = attack;
    // Graded alongside the damage.
    shot.health = ammo.breakable && ammo.health > 0.0 ? ammo.health : kProjectileDefaultHealth;
    // The shooter's own travel, carried into the volley.
    shot.inherited = shooterVelocity;
    shot.owner = shooter;
    // A pet's shot is fired by the pet and answerable to the player, so a kill
    // it lands credits the flower that summoned it.
    const Pet* pet = world.tryGet<Pet>(shooter);
    shot.creditTo = pet != nullptr ? pet->owner : shooter;
    const Faction* own = world.tryGet<Faction>(shooter);
    shot.faction = own != nullptr ? *own : Faction{Team::Hostiles, false};
    // Poison, knockback and the slow are NOT stamped on the shot: combat
    // resolves them from the ammunition index and the tier it was fired at, so
    // the two sides of a hit can never disagree about what the tier means.
    shot.seekRange = spec.seekRange;
    shot.seekCone = spec.seekCone;
    // The weave belongs to the AMMUNITION, not to the shooter: a wasp missile
    // snakes whoever throws it. Amplitude is stated against the shot's own
    // radius, so it needs no tier scaling of its own -- the calibre above
    // already carries the whole ladder.
    //
    // The PITCH has to ride the same ladder or the weave is not a shape: a
    // wavelength is speed over frequency, and what the weave wants is a
    // wavelength proportional to the calibre, so that an apex missile draws a
    // common missile's curve at four times the size instead of swinging four
    // times as wide between crossings spaced for a smaller shot.
    //
    // Speed is the same at every size, so the pitch is the only place that
    // growth can come from: the authored frequency over the calibre.
    const PetalConfig& ammoConfig = registry.petal(spec.ammoPetalIndex);
    shot.waveAmplitude = ammoConfig.waveAmplitude * shot.radius;
    shot.waveFrequency = ammoConfig.waveFrequency / calibreScale;
    shot.petalIndex = spec.ammoPetalIndex;
    shot.rarity = rarity;
    // The reference stamps the shooter's TYPE on every shot so the player
    // hook can ask isGlitchInfectingType() of it later; the answer to that
    // question is all this side needs.
    shot.glitchInfecting = registry.mob(type.configIndex).glitchInfecting;

    ai.lastProjectileMillis = nowMillis;
    // Counted down from the shot that OPENS the burst, so `burstRemaining` is
    // what is still owed after this one and a burstless mob never leaves zero.
    ai.burstRemaining = inBurst ? static_cast<std::uint8_t>(ai.burstRemaining - 1)
                                : static_cast<std::uint8_t>(burst - 1);
    // A stinger's sting IS the missile, so it has just left and the mob is
    // bare until the next one is due. Its own clock, not lastProjectileMillis:
    // the wind-up rewinds that one to telegraph an opening shot, and a sting
    // read off it would vanish from a mob that has not fired at all.
    if ((!spinning || ai.stingerSpinTick == kStingerSpinTicks) &&
        (drive.stingerShooter ||
         (attack.root != NULL_ENTITY && registry.mob(type.configIndex).stingerShooter))) {
        ai.stingLoadedAtMillis = nowMillis + (ai.burstRemaining > 0 ? burstInterval : cooldown);
    }

    int count = std::max(1, spec.count);
    if (registry.mob(type.configIndex).creation) {
        count = reserveVolley(shot, count, customSpawns);
        if (count == 0) return;
    }
    const double spacing = spec.shotSpacing(count);
    for (int i = 0; i < count; ++i) {
        shot.angle = wrapAngle(aimAngle + (i - (count - 1) * 0.5) * spacing);
        shot.from = from + Vec2::fromAngle(shot.angle, muzzle);
        shot.identified = static_cast<bool>(allocateNetId);
        shot.netId = shot.identified ? allocateNetId() : 0;
        // Apply the queued change to the world.
        // Callback time O(1), space O(1).
        commands.defer([shot](World& deferred) { spawnShot(deferred, shot); });
    }

    // Recoil. The whole volley's momentum, repaid to the shooter at a small
    // fraction and capped low: this game's kick is a rock backwards on the
    // shot, not diep.io's reverse thruster, and it is the reason a firing mob
    // reads as firing at all when its missile is off-screen.
    //
    // Written straight to the position and not to Knockback, which holds one
    // pending shove that the next petal hit replaces: a mob firing into a ring
    // would lose its kick to it. FLOWERS
    // get none of this at all: their movement is eased from the wire with no
    // prediction, so a server-side kick arrives as a rubber-band rather than
    // as recoil.
    if (Transform* transform = world.tryGet<Transform>(shooter)) {
        // Re-fetched rather than reusing shooterBody: the defers above only
        // queue work, but a component pointer held across anything that could
        // touch the world is the bug this file is one archetype away from.
        const double mass = bodyMass(world.tryGet<Body>(shooter));
        const double kick = std::min(kProjectileMaxRecoil,
                                     kProjectileRecoilScale * count *
                                         projectilePush(projectileMass(shot.radius), speed, mass));
        if (kick > 0.0) transform->position -= Vec2::fromAngle(aimAngle, kick);
    }
}

// ---------------------------------------------------------------------------
// Behaviours
// ---------------------------------------------------------------------------

// Get the gardn step.
// Time O(1), space O(1).
Vec2 gardnStep(Vec2 velocity, Vec2 terminal, double dt) {
    // gardn applies (1 - friction) once per 20 Hz tick; this is the same decay
    // spread over whatever step the caller takes, so the mob covers the same
    // ground per second at any tick rate.
    const double decay = std::pow(1.0 - kGardnFriction, dt * kGardnTicksPerSecond);
    return velocity * decay + terminal * (1.0 - decay);
}

// Drift the passive.
// Time O(1), space O(1).
void MobAiSystem::driftPassive(World& world, Entity self, Motion& motion, MobAi& ai, const Drive& drive,
                               double slow, double nowMillis, double dt) {
    const double speed = drive.speed * slow;
    PassiveMotion* passive = world.tryGet<PassiveMotion>(self);
    // An immobile mob never drifts, and one that was never given the machine
    // has nothing to run: either way it holds still rather than coasting on
    // whatever it was doing before.
    if (passive == nullptr || !(speed > 0.0)) {
        motion.velocity = Vec2{0, 0};
        return;
    }

    if (const Wobble* wobble = world.tryGet<Wobble>(self)) {
        // Bees do not hop. They cruise -- see stepBeeCruise -- and the cruise's
        // state lives in the mob's own components: the heading in the AI, the
        // clock in the drift machine, the phase in the Wobble.
        BeeCruise cruise{ai.wanderAngle, passive->stateStartMillis, passive->velocity, wobble->phase};
        // The slow scales the thrust, which for an unstated cruise is
        // exactly `speed` above.
        passive->velocity = stepBeeCruise(cruise, drive.cruise.thrust * slow, drive.cruise.ceiling,
                                          nowMillis, dt, rng_, drive.movementScale);
        ai.wanderAngle = cruise.heading;
        passive->stateStartMillis = cruise.headingPickedMillis;
        motion.velocity = passive->velocity;
        return;
    }

    // Where the ramp stands this tick, as r - r^2: zero while idle and while
    // coasting, peaking at a quarter halfway through the ramp.
    double ramp = 0.0;
    const double elapsed = nowMillis - passive->stateStartMillis;
    if (passive->state == PassiveState::Idle) {
        if (elapsed >= kPassiveIdleMillis) {
            // The heading is drawn at the transition, so the mob turns to face
            // it while still standing still and only then sets off.
            ai.wanderAngle = rng_.angle();
            passive->state = PassiveState::Moving;
            passive->stateStartMillis = nowMillis;
        }
    } else if (elapsed >= kPassiveMoveMillis) {
        passive->state = PassiveState::Idle;
        passive->stateStartMillis = nowMillis;
    } else if (elapsed >= kPassiveCoastMillis) {
        // Half a second of coasting on friction alone -- the mob is in the
        // Moving state but is not being pushed yet -- then a parabolic ramp
        // peaking halfway through the two seconds after it.
        const double r = (elapsed - kPassiveCoastMillis) / kPassiveRampMillis;
        ramp = r - r * r;
    }

    if (drive.gardnMotion) {
        // gardn's hop: neither the mob's speed nor its size plays any part, so
        // a ladybug covers the ground an ant does and a mythic covers what a
        // common does. Integrated on the mob's one carried velocity, so a
        // chase that has just ended coasts out through the idle second instead
        // of stopping dead -- and a recoil off a flower carries into the drift.
        const double terminal = kGardnHopPeakSpeed * drive.movementScale * 4.0 * ramp * slow;
        motion.velocity = gardnStep(motion.velocity, Vec2::fromAngle(ai.wanderAngle, terminal), dt);
        passive->velocity = motion.velocity;
        return;
    }

    // Distance per hop is the sum of the accelerations divided by the friction,
    // so the authored speed is what sets how far a hop carries; the mob's size
    // plays no part.
    const double accel = speed * kPassiveAccelScale;
    const Vec2 push = Vec2::fromAngle(ai.wanderAngle, accel * 2.0 * ramp);

    // Friction is per TICK, not per second: this is a fixed-step integrator and
    // spreading it over dt changes how far every idle mob in the world travels.
    passive->velocity = (passive->velocity * (1.0 - kPassiveFriction) + push)
                            .clampedLength(kMaxWanderSpeed * drive.movementScale);
    motion.velocity = passive->velocity;
}

// Steer the crab.
// Time O(1), space O(1).
Vec2 steerCrab(MobAi& ai, Vec2 toTarget, double ownRadius, double strafeSpeed, double nowMillis,
               Vec2& facing) {
    // Just engaged: begin sidling.
    if (ai.crabPhase == CrabPhase::None) {
        ai.crabPhase = CrabPhase::Strafe;
        ai.crabPhaseMillis = nowMillis;
    }
    const double elapsed = nowMillis - ai.crabPhaseMillis;

    if (ai.crabPhase == CrabPhase::Charge) {
        if (elapsed >= kCrabChargeMillis) {
            ai.crabPhase = CrabPhase::Strafe;
            ai.crabPhaseMillis = nowMillis;
        } else {
            // Locked in: along the heading chosen at the commit, wherever the
            // flower has gone since.
            facing = Vec2::fromAngle(ai.crabHeading);
            return facing * (strafeSpeed * kCrabChargeScale);
        }
    }

    if (ai.crabPhase == CrabPhase::Strafe && elapsed >= kCrabStrafeMillis) {
        // Commit to the charge: the heading toward the flower right now.
        ai.crabPhase = CrabPhase::Charge;
        ai.crabPhaseMillis = nowMillis;
        ai.crabHeading = toTarget.angle();
        facing = Vec2::fromAngle(ai.crabHeading);
        return facing * (strafeSpeed * kCrabChargeScale);
    }

    const double gap = toTarget.length();
    if (!(gap > 0.0)) return Vec2{0, 0};
    // Face the flower while walking sideways across it.
    const Vec2 toward = toTarget * (1.0 / gap);
    facing = toward;
    const double sign =
        static_cast<long long>(std::floor((nowMillis - ai.crabPhaseMillis) / kCrabSegmentMillis)) % 2 ==
                0
            ? 1.0
            : -1.0;
    const Vec2 side{-toward.y * sign, toward.x * sign};
    // Positive closes the gap, negative backs off.
    const double radial = std::clamp((gap - ownRadius - kCrabStrafeGap) / kCrabRadialEase,
                                     -kCrabRadialClamp, kCrabRadialClamp);
    const Vec2 walk = side + toward * radial;
    const double length = walk.length();
    return length > 0.0 ? walk * (strafeSpeed / length) : Vec2{0, 0};
}

// Steer the jump.
// Time O(1), space O(1).
Vec2 steerJump(MobAi& ai, Vec2 toTarget, double distance, double pauseMillis, double slow,
               double nowMillis, double dt, Vec2& facing) {
    // Landed and rested: take off at where the target is now. Standing right
    // on it, there is no heading to jump along, so it waits.
    if (!(ai.jumpRemaining > 0.0) && nowMillis - ai.jumpStartMillis >= kMobJumpMillis + pauseMillis &&
        toTarget.lengthSq() > kDirectionEpsilonSq) {
        ai.jumpStartMillis = nowMillis;
        ai.jumpHeading = toTarget.angle();
        ai.jumpRemaining = distance;
    }
    if (ai.jumpRemaining > 0.0) {
        // In the air it goes where it was aimed, wherever the target has gone.
        facing = Vec2::fromAngle(ai.jumpHeading);
        return jumpFlight(ai, distance, slow, nowMillis, dt);
    }
    // On the ground it sits still, turned toward the target.
    facing = toTarget;
    return Vec2{0, 0};
}

// Turn off walls.
// Time O(T), space O(S) (including resolveWall()).
double turnOffWalls(const Terrain& terrain, Vec2 at, Realm realm, double heading) {
    const Vec2 ahead = Vec2::fromAngle(heading);
    const Vec2 probe = at + ahead * kWallProbeDistance;
    // As a point, the way a mob meets the world (kMobWallRadius). The way the
    // resolver pushes the probe back out is the wall's normal there.
    const Terrain::WallResolution hit = terrain.resolveWall(probe, kMobWallRadius, realm);
    if (!hit.collided) return heading;
    const Vec2 push = hit.position - probe;
    if (!(push.lengthSq() > kDirectionEpsilonSq)) return heading;
    const Vec2 normal = push.normalized();
    const double into = ahead.x * normal.x + ahead.y * normal.y;
    // Already turning away -- a corner it reflected off last tick, or a probe
    // a thin wall pushed out through its far face.
    if (!(into < 0.0)) return heading;
    return (ahead - normal * (2.0 * into)).angle();
}

// Get the jump flight.
// Time O(1), space O(1).
Vec2 jumpFlight(MobAi& ai, double distance, double slow, double nowMillis, double dt) {
    if (!(ai.jumpRemaining > 0.0) || !(dt > 0.0)) return Vec2{0, 0};
    // Where the ease-out stands at the END of this tick: what is left of the
    // jump falls as (1 - t)^2. Booked against what was left rather than
    // against last tick's time, so the steps add up to `distance` exactly
    // even when the server's step and its clock disagree.
    const double rest =
        1.0 - std::min((nowMillis - ai.jumpStartMillis + dt * 1000.0) / kMobJumpMillis, 1.0);
    const double left = std::min(ai.jumpRemaining, distance * rest * rest);
    const double step = ai.jumpRemaining - left;
    ai.jumpRemaining = left;
    return Vec2::fromAngle(ai.jumpHeading, step * slow / dt);
}

// Get the bee cruise drive.
// Time O(1), space O(1).
BeeCruiseDrive beeCruiseDrive(double speed, double cruiseSpeed) {
    if (!(cruiseSpeed > 0.0)) return BeeCruiseDrive{speed, kBeeCruiseSpeed};
    const double ceiling = std::min(cruiseSpeed, kMaxWanderSpeed);
    return BeeCruiseDrive{ceiling / (kBeeCruiseTerminalPerSpeed * kBeePulseScale), ceiling};
}

// Advance the bee cruise.
// Time O(1), space O(1).
Vec2 stepBeeCruise(BeeCruise& cruise, double speed, double ceiling, double nowMillis, double dt,
                   Rng& rng, double movementScale) {
    const double accel = speed * kPassiveAccelScale;
    // The heading sways at 1.5 rad/s scaled by sin(2t) -- which integrates to
    // the +-0.75 rad weave of the flight line -- around a base heading
    // re-picked every five seconds.
    if (nowMillis - cruise.headingPickedMillis >= kBeeHeadingMillis) {
        cruise.heading = rng.angle();
        cruise.headingPickedMillis = nowMillis;
    }
    const double t = nowMillis / 1000.0 + cruise.phase;
    cruise.heading = wrapAngle(cruise.heading + kBeeWobbleRate * std::sin(2.0 * t) * dt);

    // Sustained rather than ramped, and pulsed down for the first third of
    // every window, which is what gives the cruise its beat.
    double magnitude = accel * kBeeCruiseAccelScale;
    if (std::fmod(t * 1000.0, kBeePulsePeriodMillis) < kBeePulseMillis) {
        magnitude *= kBeePulseScale;
    }
    const Vec2 push = Vec2::fromAngle(cruise.heading, magnitude);
    // The hop's ceiling, and the cruise's own tighter one under it; see
    // kBeeCruiseSpeed. Friction is per TICK, as it is for the hop.
    const double limit = std::min(kMaxWanderSpeed * movementScale, ceiling);
    cruise.velocity = (cruise.velocity * (1.0 - kPassiveFriction) + push).clampedLength(limit);
    return cruise.velocity;
}

// Get the wander to point.
// Time O(1), space O(1).
Vec2 MobAiSystem::wanderToPoint(WanderTarget& wander, Vec2 from, double speed, double nowMillis,
                                double movementScale) {
    if (wander.pickedAtMillis <= 0.0 || nowMillis - wander.pickedAtMillis > kWanderRepickMillis) {
        const double range = kEnemyWanderRange;
        wander.destination = from + Vec2{rng_.range(-range, range), rng_.range(-range, range)};
        wander.pickedAtMillis = nowMillis;
    }
    if (!(speed > 0.0)) return Vec2{0, 0};

    const Vec2 offset = wander.destination - from;
    const double gap = offset.length();
    // Arrived: stop rather than jitter across the last unit of it.
    if (!(gap > kWanderArriveDistance)) return Vec2{0, 0};
    return offset * (std::min(speed * kMobWanderSpeedScale, kMaxWanderSpeed * movementScale) / gap);
}

// Get the crawl.
// Time O(T), space O(S) (including turnOffWalls()).
Vec2 MobAiSystem::crawl(const Terrain& terrain, const Transform& transform, MobAi& ai,
                        const Drive& drive, double speed, double dt) {
    // Bent from where the head POINTS, as gardn bends its angle: a chase that
    // has just ended carries straight on into the crawl instead of snapping
    // back to whatever heading the crawl last held.
    double heading =
        drive.hideRotation ? ai.wanderAngle : transform.angle + (drive.reversed ? kPi : 0.0);
    if (ai.crawlTurn == 0) ai.crawlTurn = rng_.chance(0.5) ? 1 : -1;
    if (rng_.chance(dt / kCentipedeFlipSeconds)) ai.crawlTurn = static_cast<std::int8_t>(-ai.crawlTurn);
    heading += ai.crawlTurn * kCentipedeTurnRate * dt;
    if (!ai.phasesWalls) {
        heading = wrapAngle(turnOffWalls(terrain, transform.position, transform.realm, heading));
    }
    ai.wanderAngle = heading;
    if (!(speed > 0.0)) return Vec2{0, 0};
    return Vec2::fromAngle(
        heading, std::min(speed * kMobWanderSpeedScale, kMaxWanderSpeed * drive.movementScale));
}

// Build the roam.
// Time O(T), space O(S) (including turnOffWalls()).
void MobAiSystem::roam(const Terrain& terrain, const Transform& transform, Motion& motion, MobAi& ai,
                       const Drive& drive, double speed, double nowMillis, double dt) {
    if (nowMillis >= ai.nextHeadingMillis) {
        ai.nextHeadingMillis = nowMillis + kDiggerRoamMillis;
        ai.wanderAngle = rng_.angle();
    }
    if (!ai.phasesWalls) {
        ai.wanderAngle =
            wrapAngle(turnOffWalls(terrain, transform.position, transform.realm, ai.wanderAngle));
    }
    const Vec2 push = Vec2::fromAngle(
        ai.wanderAngle, std::min(std::max(speed, 0.0), kMaxWanderSpeed * drive.movementScale));
    motion.velocity = drive.gardnMotion ? gardnStep(motion.velocity, push, dt) : push;
}

// Check the runs low.
// Time O(1), space O(1).
bool MobAiSystem::runsLow(World& world, Entity self, const Drive& drive) {
    if (!drive.diggerAi) return false;
    const Health* health = world.tryGet<Health>(self);
    return health != nullptr && health->max > 0.0 && health->current <= health->max * kDiggerFleeBelow;
}

// Steer the idle.
// Time O(T), space O(S) (including crawl() and roam()).
Vec2 MobAiSystem::steerIdle(World& world, const Terrain& terrain, Entity self,
                            const Transform& transform, Motion& motion, MobAi& ai, const Drive& drive,
                            double slow, double nowMillis, double dt) {
    // A chain head never hops: a chain that stopped dead every second would
    // read as a broken animal rather than a crawling one, and the head is what
    // the whole body traces. A centipede crawls on gardn's bending heading;
    // any other chain keeps the destination wander.
    if (world.has<BodySegment>(self)) {
        if (drive.centipedeCrawl) {
            motion.velocity = crawl(terrain, transform, ai, drive, drive.speed * slow, dt);
            return Vec2::fromAngle(ai.wanderAngle);
        }
        if (WanderTarget* wander = world.tryGet<WanderTarget>(self)) {
            motion.velocity = wanderToPoint(*wander, transform.position, drive.speed * slow, nowMillis,
                                            drive.movementScale);
            return motion.velocity;
        }
    }
    // A jumper holds still and keeps its heading: no hop, no turn. A jump
    // already in the air when the target was lost lands first.
    if (drive.jumps) {
        motion.velocity = jumpFlight(ai, drive.jumpDistance, slow, nowMillis, dt);
        return motion.velocity;
    }
    // A wild digger roams the map. A pet one hops where its owner stands, as
    // every pet does: five seconds on one heading would walk it off its
    // owner's screen and back on every cycle.
    if (drive.diggerAi && !world.has<Pet>(self)) {
        roam(terrain, transform, motion, ai, drive, drive.speed * slow, nowMillis, dt);
        return Vec2::fromAngle(ai.wanderAngle);
    }

    driftPassive(world, self, motion, ai, drive, slow, nowMillis, dt);
    // Facing follows the HEADING rather than the velocity here: the machine
    // turns the mob when it picks a direction, while it is still at rest, and
    // accelerates along it afterwards.
    return Vec2::fromAngle(ai.wanderAngle);
}

// Steer the sandstorm.
// Time O(entities + cells + entries), space O(hits).
Vec2 MobAiSystem::steerSandstorm(World& world, const SpatialGrid& grid, Entity self,
                                 const MobType& type, const Transform& transform, MobAi& ai,
                                 double speed, double nowMillis, double dt) {
    // It never had a target and never will; clearing it means nothing that
    // reads MobAi can mistake a sandstorm for something that is hunting.
    ai.target = NULL_ENTITY;

    WanderTarget* wander = world.tryGet<WanderTarget>(self);
    // Nothing to blow toward yet -- equipBehaviour hands the storm one on the
    // first tick it thinks -- and a storm holding still for a tick is better
    // than one blowing along a heading it never picked.
    if (wander == nullptr) return Vec2{0, 0};

    // Re-rolled OUTRIGHT, three times a second, on the storm's own clock.
    // Swinging the previous heading instead is what turns this into a cloud on
    // a course: the reference's storm doubles back on itself constantly and
    // covers a fraction of the ground per second that a drifting one does.
    if (nowMillis >= ai.nextHeadingMillis) {
        ai.nextHeadingMillis = nowMillis + kSandstormHeadingMillis;
        ai.wanderAngle = rng_.angle();
        wander->destination =
            transform.position + Vec2::fromAngle(ai.wanderAngle, kSandstormWanderRange);
        wander->pickedAtMillis = nowMillis;
    }

    Vec2 blow{0, 0};
    const Vec2 offset = wander->destination - transform.position;
    const double gap = offset.length();
    // Weather travels at its FULL speed, not the stroll a mob walks a wander
    // destination at.
    if (speed > 0.0 && gap > kWanderArriveDistance) blow = offset * (speed / gap);

    // Measured from where the storm ENDS this tick, which is the order the
    // reference resolves the two in: it takes its own step and then drags.
    if (rarityIndex(type.rarity) >= rarityIndex(kSandstormSuckRarity)) {
        pullSandstormTargets(world, grid, transform.position + blow * dt, transform.realm, dt, false);
    }
    return blow;
}

// Time O(entities + cells + entries), space O(hits).
void MobAiSystem::pullSandstormTargets(World& world, const SpatialGrid& grid, Vec2 from, Realm realm,
                                       double dt, bool pet) {
    grid.query(realm, from, kSandstormSuckRange, gridScratch_);
    for (const Entity candidate : gridScratch_) {
        if (pet ? !isWildMob(world, candidate) || world.has<Intangible>(candidate)
                : !world.has<PlayerTag>(candidate)) continue;
        if (!isStanding(world, candidate)) continue;
        Transform* at = world.tryGet<Transform>(candidate);
        if (at == nullptr || at->realm != realm) continue;

        const Vec2 offset = from - at->position;
        const double gap = offset.length();
        if (!(gap > 0.0) || !(gap < kSandstormSuckRange)) continue;

        // Written straight into the position: the drag is not a force the
        // flower gets to fight with its own movement, and it does not stop at
        // walls either -- which is the whole threat of standing near a storm.
        // Two overlapping storms compound within the tick, because the second
        // reads the position the first just wrote.
        const double pull = kSandstormSuckSpeed * (1.0 - gap / kSandstormSuckRange) * dt;
        at->position += offset * (pull / gap);
    }
}

// Walk the home.
// Time O(1), space O(1).
bool MobAiSystem::walkHome(World& world, Entity self, const Transform& transform, MobAi& ai,
                           double chaseSpeed, double nowMillis, Vec2& desired,
                           CommandBuffer& commands) {
    HoleTether* tether = world.tryGet<HoleTether>(self);
    if (tether == nullptr) return false;
    // Movement still needs the launch distance if the parent dies mid-flight.
    if (tether->launchRemaining.lengthSq() > 0.0) return false;

    // The nest is gone, so there is nothing left to defend: the child is
    // unparented and roams free from here on rather than guarding a hole that
    // no longer exists. Deferred, because dropping a component relocates the
    // very rows the mob walk above is holding.
    if (!isStanding(world, tether->hole)) {
        tether->hole = NULL_ENTITY;
        tether->returning = false;
        commands.removeComponent<HoleTether>(self);
        return false;
    }

    const Transform* nest = world.tryGet<Transform>(tether->hole);
    // Read live rather than remembered, because a queen carries her brood's
    // home around with her; the spawn point is only the fallback for a parent
    // with no position of its own.
    const Vec2 home = nest != nullptr ? nest->position : tether->home;
    const Vec2 offset = home - transform.position;
    const double gap = offset.length();
    // Both distances are measured from the nest's RIM, not its centre. A
    // size-3 server is 630 units across the radius at ultra, so a leash
    // measured from the middle lies inside its own body: every escort it
    // spawned marched straight back into it and could never leave again.
    const Body* nestBody = world.tryGet<Body>(tether->hole);
    const double rim = nestBody != nullptr ? nestBody->radius : 0.0;

    if (!tether->returning && gap > rim + kSummonRetreatRadius) {
        // The target is DROPPED, not merely ignored for the walk: an escort
        // that kept it would turn round and resume the chase the moment it got
        // home, which is the kiting this leash exists to stop.
        ai.target = NULL_ENTITY;
        tether->returning = true;
    }
    if (!tether->returning) return false;

    if (gap < rim + kSummonArriveDistance) {
        tether->returning = false;
        // Home, and idling from a standing start rather than partway through
        // whatever hop the machine was in when it was dragged away.
        if (PassiveMotion* passive = world.tryGet<PassiveMotion>(self)) {
            passive->state = PassiveState::Idle;
            passive->stateStartMillis = nowMillis;
        }
        return false;
    }

    // Home at the pace it would chase at: the walk back is a march, and an
    // escort that ambled would be picked off on the way.
    desired = offset * (chaseSpeed / gap);
    return true;
}

// Steer the aggressive.
// Time O(entities + T), space O(S).
bool MobAiSystem::steerAggressive(World& world, const Terrain& terrain, const SpatialGrid& grid,
                                  Entity self, const MobType& type, const Transform& transform,
                                  const Body& body, MobAi& ai, const Drive& drive, double chaseSpeed,
                                  double nowMillis, double dt, Vec2& desired, Vec2& facing,
                                  CommandBuffer& commands) {
    // Measured from the mob's CENTRE, the point it meets the world with
    // (kMobWallRadius), not from the skin of its body. That leaves no big mob
    // blind: the range grows on the same size ladder as the body, so a mob's
    // circle reaches the same multiple of its own radius at every tier -- a
    // super wasp's is 3,355 units against a 436-unit body.
    const double range = ai.aggroRange > 0.0 ? ai.aggroRange : kEnemyChaseRange;

    // Wild Diggers hunt from their own position, with no owner to follow.
    if (drive.diggerAi && onPlayerTeam(world, self)) {
        ai.target = acquirePetPrey(world, terrain, grid, self, transform.position, transform.realm,
                                   ai, false, {}, range);
        ai.fleeing = ai.target != NULL_ENTITY && runsLow(world, self, drive);
        if (ai.target == NULL_ENTITY) return false;
        if (ai.fleeing) return fleeTarget(world, transform, ai, chaseSpeed, desired);
        return pursueTarget(world, self, type, transform, body, ai, drive, chaseSpeed, nowMillis, dt,
                            desired, facing, commands);
    }

    // Gamblers fight living creatures on either faction, but never chase their
    // own ring or friendly NPC services. A spatial query bounds this to their
    // ordinary awareness circle; visibility still controls target acquisition.
    if (drive.combatOrbit) {
        if (ai.target != NULL_ENTITY && (!CombatSystem::canDamage(world, self, ai.target) ||
                                         !holdTarget(world, terrain, self, transform.position,
                                                     transform.realm, ai, range, nowMillis)))
            ai.target = NULL_ENTITY;
        if (ai.target == NULL_ENTITY) {
            grid.query(transform.realm, transform.position, range, gridScratch_);
            double nearest = range * range;
            for (Entity candidate : gridScratch_) {
                if (candidate == self ||
                    (!world.has<MobTag>(candidate) && !world.has<PlayerTag>(candidate)))
                    continue;
                if (!isStanding(world, candidate) || CombatSystem::burrowed(world, candidate) ||
                    !CombatSystem::canDamage(world, self, candidate))
                    continue;
                if (disguisedFrom(world, self, type, candidate)) continue;
                const auto* at = world.tryGet<Transform>(candidate);
                if (!at || at->realm != transform.realm) continue;
                const double gap = distanceSq(transform.position, at->position);
                if (gap >= nearest ||
                    terrain.segmentBlocked(transform.position, at->position, transform.realm))
                    continue;
                nearest = gap;
                ai.target = candidate;
            }
        }
        if (ai.target == NULL_ENTITY) return false;
        return pursueTarget(world, self, type, transform, body, ai, drive, chaseSpeed, nowMillis, dt,
                            desired, facing, commands);
    }

    // Provocation first, which is where gardn has it: over there it happens in
    // the damage phase (inflict_damage targets the attacker of any mob with no
    // live target) and the AI merely validates what it left behind, so a
    // hostile mob sniped from past its leash loses the target again on this
    // very tick. Asked every tick, not only while the mob is free, so the
    // ledger's watermark keeps up: a hit taken DURING a chase provokes nothing
    // over there, and must not provoke a fresh chase here once that one ends.
    const Entity provoker = freshProvoker(world, self, transform.position, transform.realm);
    if (ai.target == NULL_ENTITY) ai.target = provoker;

    // Both halves run every tick. Keeping a target is a pointer chase, a
    // distance and one ray; gaining one is a broadphase query and a fan of
    // rays, and is much the more expensive -- but the reference pays it per
    // mob per tick, and a mob that only looks on a clock ignores a player who
    // walks up to it for as long as the clock says, which reads as the whole
    // field lagging behind the flower. The seen gate is what bounds this.
    if (ai.target != NULL_ENTITY &&
        !holdTarget(world, terrain, self, transform.position, transform.realm, ai, range, nowMillis)) {
        ai.target = NULL_ENTITY;
        // A later chase of the same flower gets a grace of its own.
        ai.unseenTarget = NULL_ENTITY;
    }
    // A hostile mob hunting a flower that has since put on a disguise that
    // fools it loses it, unless the flower is what it is angry at. Only the
    // hostile half: a neutral mob holds nothing it was not given cause to.
    if (ai.kind == AiKind::Hostile && ai.target != NULL_ENTITY &&
        disguisedFrom(world, self, type, ai.target)) {
        ai.target = NULL_ENTITY;
        ai.unseenTarget = NULL_ENTITY;
    }
    // Honey: a lured mob goes after the flower that lured it, over anything
    // else, until the lure runs out or that flower is gone.
    if (Afflictions* lure = world.tryGet<Afflictions>(self);
        lure != nullptr && lure->luredBy != NULL_ENTITY) {
        const Transform* at = world.isAlive(lure->luredBy) ? world.tryGet<Transform>(lure->luredBy)
                                                           : nullptr;
        if (nowMillis < lure->luredUntilMillis && at != nullptr && at->realm == transform.realm &&
            isStanding(world, lure->luredBy) && CombatSystem::canDamage(world, self, lure->luredBy)) {
            ai.target = lure->luredBy;
            ai.unseenTarget = NULL_ENTITY;
        } else {
            lure->luredBy = NULL_ENTITY;
        }
    }
    // A neutral mob goes looking for one thing only: a flower whose glow it can
    // see. A bulb draws it in inside the same circle a hostile mob notices that
    // flower from, and a bare or stinking flower walks past it as ever -- its
    // only other target is the one that hurt it. No pets: a summon carries no
    // glow. Skipped outright while nobody glows, so a world without a bulb in
    // it never pays a neutral mob's broadphase query.
    if (ai.kind == AiKind::Neutral && ai.target == NULL_ENTITY && anyAggroRaised_) {
        ai.target = acquireTarget(world, terrain, self, transform.position, transform.realm, range,
                                  /*raisedOnly=*/true);
    }
    if (ai.kind == AiKind::Hostile) {
        // The player scan runs even while a pet is being chased: a flower
        // outranks a summon, so it takes the mob over the moment one comes
        // into range rather than waiting for the pet to die or walk off.
        if (ai.target == NULL_ENTITY || world.has<Pet>(ai.target) ||
            (world.has<MobTag>(ai.target) && onPlayerTeam(world, ai.target))) {
            const Entity player = acquireTarget(world, terrain, self, transform.position,
                                                transform.realm, range, /*raisedOnly=*/false, &type);
            if (player != NULL_ENTITY) ai.target = player;
        }
        // A pet is what is left when no player is in range, which is what lets
        // a summon soak the aggro it was sent out to soak.
        if (ai.target == NULL_ENTITY) {
            ai.target = acquirePetTarget(terrain, self, transform.position, transform.realm, range);
        }
    }
    if (ai.target == NULL_ENTITY) {
        // The next target is engaged from the top of a sidle, as gardn's crab
        // engages from a passive state.
        ai.crabPhase = CrabPhase::None;
        ai.fleeing = false;
        return false;
    }
    // Picked and held exactly as a chase would be, so a mending mob -- or a
    // digger on its last tenth -- runs from whatever it would otherwise be
    // fighting, the flower that hurt it included, and lets go at the same
    // leash. gardn's digger runs at the speed it chased at.
    ai.fleeing = runsLow(world, self, drive);
    if (ai.recoverPerSecond > 0.0 || ai.fleeing) {
        return fleeTarget(world, transform, ai, chaseSpeed, desired);
    }
    return pursueTarget(world, self, type, transform, body, ai, drive, chaseSpeed, nowMillis, dt,
                        desired, facing, commands);
}

// Check the flee target.
// Time O(1), space O(1).
bool MobAiSystem::fleeTarget(World& world, const Transform& transform, MobAi& ai, double chaseSpeed,
                             Vec2& desired) {
    const Transform* threat = world.tryGet<Transform>(ai.target);
    if (threat == nullptr) {
        ai.target = NULL_ENTITY;
        ai.crabPhase = CrabPhase::None;
        return false;
    }
    // A crab that turns tail mid-charge re-engages from the top of a sidle.
    ai.crabPhase = CrabPhase::None;
    const Vec2 away = transform.position - threat->position;
    const double gap = away.length();
    // Standing exactly on its target, any way out is away from it.
    desired = gap > 0.0 ? away * (chaseSpeed / gap) : Vec2::fromAngle(transform.angle, chaseSpeed);
    return true;
}

bool MobAiSystem::usePursuitAbility(World& world, Entity self, MobAi& ai, const Drive& drive,
                                    double radius, double gap, double targetRadius, double nowMillis) {
    if (drive.spinWebRadiusScale > 0.0 && gap <= radius * drive.spinWebRadiusScale + targetRadius) {
        WebClock& clock = world.get<WebClock>(self);
        if (nowMillis >= clock.spinReadyMillis) {
            clock.spinReadyMillis = nowMillis + kSpiderSpinCooldownMillis;
            ai.webSpinTicksLeft = kSpiderSpinTicks + kSpiderSpinHoldTicks;
            // Start from the current bearing, even if the target just moved.
            world.get<Motion>(self).velocity = {};
            return true;
        }
    }

    if (drive.hasFlyInvulnerability && nowMillis >= ai.flyInvulnerabilityReadyMillis) {
        if (Health* health = world.tryGet<Health>(self)) {
            health->invulnerableUntilMillis =
                std::max(health->invulnerableUntilMillis, nowMillis + kFlyInvulnerabilityMillis);
            ai.flyInvulnerabilityReadyMillis = nowMillis + drive.attackCooldownMillis;
        }
    }
    return false;
}

// Check the pursue target.
// Time O(T), space O(S) (including stampAttack() and fireVolley()).
bool MobAiSystem::pursueTarget(World& world, Entity self, const MobType& type,
                               const Transform& transform, const Body& body, MobAi& ai,
                               const Drive& drive, double chaseSpeed, double nowMillis, double dt,
                               Vec2& desired, Vec2& facing, CommandBuffer& commands) {
    const Transform* threat = world.tryGet<Transform>(ai.target);
    if (threat == nullptr) {
        ai.target = NULL_ENTITY;
        ai.crabPhase = CrabPhase::None;
        return false;
    }

    // Taken BEFORE the mob moves, and the volley is aimed along it: a shot led
    // by one tick of the shooter's own travel is a different weapon.
    const Vec2 toTarget = threat->position - transform.position;
    const double gap = toTarget.length();
    const Body* threatBody = world.tryGet<Body>(ai.target);
    const double threatRadius = threatBody != nullptr ? threatBody->radius : 0.0;
    const double reach = body.radius + threatRadius + kMobContactSlack;
    if (gap <= reach) stampAttack(world, self, ai, nowMillis, drive);

    if (usePursuitAbility(world, self, ai, drive, body.radius, gap, threatRadius, nowMillis)) {
        return true;
    }

    if (drive.combatOrbit) {
        const auto* ring = world.tryGet<MobPetalRing>(self);
        const double orbit = ring ? ring->orbit : body.radius * 2.8;
        const double wanted = orbit + threatRadius * .7;
        const double tolerance = body.radius * .25;
        const Vec2 direction = gap > 0 ? toTarget / gap : Vec2::fromAngle(transform.angle);
        desired = gap > wanted + tolerance   ? direction * chaseSpeed
                  : gap < wanted - tolerance ? direction * (-chaseSpeed * .65)
                                             : Vec2{};
        facing = direction;
        return true;
    }

    if (drive.crabStrafe) {
        desired = steerCrab(ai, toTarget, body.radius, chaseSpeed, nowMillis, facing);
        return true;
    }
    if (drive.jumps) {
        desired =
            steerJump(ai, toTarget, drive.jumpDistance, drive.jumpPauseMillis,
                      slowFactorOf(world, self, nowMillis, std::max(drive.speed, drive.chaseSpeed)),
                      nowMillis, dt, facing);
        return true;
    }

    desired = gap > 0.0 ? toTarget * (chaseSpeed / gap) : Vec2{0, 0};
    // A `bee_ai: "always"` mob weaves across its bearing rather than flying a
    // straight line at the flower, off the same per-mob phase so a swarm on
    // one flower weaves out of step with itself. The sideways part is sized
    // off the pursuit so the heading swings the cruise's full angle however
    // fast the mob is going, and never takes from the closing rate; see
    // kBeeChaseWeave. Off the SLOWED chase speed, so a web slows both at once
    // and a stuck bee is not left shaking on the spot.
    if (drive.beeChaseWeave && gap > 0.0) {
        if (const Wobble* wobble = world.tryGet<Wobble>(self)) {
            const double t = nowMillis / 1000.0 + wobble->phase;
            const double sway = -kBeeChaseWeave * std::cos(2.0 * t);
            const Vec2 side{-toTarget.y / gap, toTarget.x / gap};
            desired += side * (chaseSpeed * std::tan(sway));
        }
    }
    // Look where you are going, unless the weapon is at the other end.
    facing = desired;
    if (drive.shoots) {
        const double bearing = toTarget.angle();
        // A mob with a gun closes to its standoff and then HOLDS -- it keeps
        // facing the flower, it keeps firing, and it stops travelling. What it
        // never does is give ground: there is no branch here for "too close",
        // and adding one is how a shooter becomes something a flower can never
        // reach. Walking into it is the counterplay, and this is the line that
        // leaves that counterplay in the game.
        //
        // Held even while the target is a pet, and held whatever the mob's
        // chase speed is: the gap is the behaviour, not a consequence of being
        // slower than what it is shooting at.
        const double standoff = shooterStandoff(drive.shotReach, body.radius, threatRadius);
        // How far into the hold the mob is: 0 out past the ease band, 1 on or
        // inside the ring.
        double held = 0.0;
        if (gap <= standoff) {
            desired = Vec2{0, 0};
            held = 1.0;
        } else if (gap < standoff + kShooterStandoffEase) {
            // Settling onto the ring rather than slamming into it; see
            // kShooterStandoffEase.
            desired *= (gap - standoff) / kShooterStandoffEase;
            held = 1.0 - (gap - standoff) / kShooterStandoffEase;
        }
        // gardn's hornet circles where it holds, always the same way round:
        // its push is the bearing turned a quarter, {-y, x}. Faded in across
        // the ease band, as the closing speed fades out, so the hold does not
        // switch between a dive and a sidestep from one tick to the next.
        if (drive.hornetStrafe && held > 0.0 && gap > 0.0) {
            const Vec2 side{-toTarget.y / gap, toTarget.x / gap};
            desired += side * (chaseSpeed * kHornetStrafeScale * held);
        }
        // Off the BEARING and not off `desired`, which is now zero whenever the
        // mob is holding its ground: a shooter at its standoff still points at
        // the flower, and a zero facing would hand it to the fallback in
        // steerMob and leave it aimed wherever it last walked.
        if (gap > 0.0) facing = toTarget * (1.0 / gap);
        // What the volley carries is the shooter's real travel this tick: on
        // gardn's integrator that is the carried velocity easing toward
        // `desired`, not `desired` itself.
        Vec2 travel = desired;
        if (drive.gardnMotion) {
            if (const Motion* motion = world.tryGet<Motion>(self)) {
                travel = gardnStep(motion->velocity, desired, dt);
            }
        }
        // Out of the weapon's range: close first. Returning before the volley
        // cycle also keeps a stinger shooter from spending the approach
        // swinging its tail at something it cannot hit yet -- it flies nose-on
        // like anything else and starts the wind-up once in range.
        if (!shotCanReach(gap, drive.shotReach, threatRadius)) return true;
        if (!drive.stingerShooter) {
            fireVolley(world, self, type, ai, drive, transform.position, bearing, travel, nowMillis,
                       commands);
            return true;
        }
        // Outside a spin the stingers aim their tails on the normal volley clock.
        //
        //   * WIND UP, from a swing's worth of time plus a hold before the
        //     volley is due: turn the rear onto the flower, sit there while
        //     the client's ease catches up, and fire the moment BOTH the
        //     cooldown and the alignment allow it. Starting early is what
        //     keeps the mob's real cadence the one its config asks for AND
        //     what puts the missile out of a mob the player can see is
        //     pointing the right way.
        //   * RECOVER, the rest of the time: retrace the swing back to nose-on
        //     at the same rate, and sit there until the next wind-up.
        //
        // The alignment gate is the whole behaviour. Firing on the tick the
        // aim is decided would put the missile out before the client had drawn
        // any of the swing -- the client eases a mob's facing rather than
        // replaying it -- and the mob would read as shooting out of its face
        // after all.
        facing = stingerVolley(world, self, type, ai, drive, transform, bearing, travel, nowMillis, dt,
                               commands);
    }
    return true;
}

// Once committed, finish the spin even if the target moves.
bool MobAiSystem::steerSpin(World& world, Entity self, const MobType& type, MobAi& ai,
                            const Drive& drive, Transform& transform, Motion& motion,
                            double nowMillis, CommandBuffer& commands) {
    if (ai.webSpinTicksLeft > 0) {
        motion.velocity = {};
        if (--ai.webSpinTicksLeft >= kSpiderSpinHoldTicks) {
            transform.angle = wrapAngle(transform.angle + kSpiderSpinStep);
            if (ai.webSpinTicksLeft == kSpiderSpinHoldTicks)
                layWeb(world, self, nowMillis, commands, drive.spinWebRadiusScale);
        }
        return true;
    }
    if (ai.stingerSpinTick == 0) return false;

    motion.velocity = {};
    // Hold the last bearing briefly so the next aiming swing reads as a
    // separate move. Reload is already running from the last shot.
    if (ai.stingerSpinTick == kStingerSpinTicks) {
        if (nowMillis - ai.lastProjectileMillis < kStingerAimHoldMillis) return true;
        ai.stingerSpinTick = 0;
        return true;
    }
    if (++ai.stingerSpinTick < 0) return true;
    if (ai.stingerSpinTick == 0) ai.stingerSpinTick = 1;
    transform.angle = wrapAngle(transform.angle + kStingerSpinStep);
    if (ai.stingerSpinTick % kStingerSpinVolleyTicks == 0) {
        fireVolley(world, self, type, ai, drive, transform.position, transform.angle + kPi, {},
                   nowMillis, commands);
    }
    return true;
}

// Get the stinger volley.
// Time O(T), space O(S) (including fireVolley()).
Vec2 MobAiSystem::stingerVolley(World& world, Entity self, const MobType& type, MobAi& ai,
                                const Drive& drive, const Transform& transform, double bearing,
                                Vec2 travel, double nowMillis, double dt, CommandBuffer& commands) {
    const UniversalAttack attack = universalAttackOf(world, self);
    const double ratio = attack.root != NULL_ENTITY ? universalPhaseStats(attack.phase).fireRateScale /
                                                          universalProjectileFireRate(attack.phase)
                                                    : 1.0;
    const double cooldown = drive.attackCooldownMillis > 0.0 ? drive.attackCooldownMillis * ratio
                                                             : kDefaultVolleyCooldownMillis;
    // A mob idle for longer than its cooldown is due a volley the instant it
    // comes round, so the OPENING shot of an engagement would leave a mob
    // the client has not finished turning -- the one shot a player is most
    // likely to be looking straight at. Defer readiness to the end of a
    // full wind-up and hold instead, so the first missile is telegraphed
    // like every other one. `stingerSide` is what says the mob is at rest
    // rather than part way through a swing, and the clock only ever moves
    // FORWARD from one that had already expired, so this can neither grant
    // a shot early nor accumulate across ticks.
    if (ai.stingerSide == 0 && nowMillis - ai.lastProjectileMillis > cooldown) {
        ai.lastProjectileMillis = nowMillis - cooldown + kStingerWindupMillis + kStingerAimHoldMillis;
    }
    // A burst still owing shots counts as wound up whatever the clock says:
    // the mob is already rear-on with the flower in its sights, and sending
    // it back through a full swing between two shots of the same burst
    // would be a different weapon -- three separate volleys, not a burst.
    const bool winding =
        ai.burstRemaining > 0 ||
        nowMillis - ai.lastProjectileMillis >= cooldown - kStingerWindupMillis - kStingerAimHoldMillis;
    // Off the mob's own angle and the bearing, never off `desired`: a mob
    // slowed to a standstill by a web still has a flower to swing about,
    // and a zero desired would hand it to the fallback in steerMob.
    const Vec2 facing = Vec2::fromAngle(
        stingerFacing(bearing, transform.angle, winding, kStingerTurnRate * dt, ai.stingerSide));
    // fireVolley re-checks the cooldown, so a mob that comes round early
    // simply holds the pose until its volley is due.
    if (winding && stingerAimed(bearing, transform.angle)) {
        fireVolley(world, self, type, ai, drive, transform.position, bearing, travel, nowMillis,
                   commands);
    }
    return facing;
}

// ---------------------------------------------------------------------------
// Level of detail
// ---------------------------------------------------------------------------

// Check the steps this tick.
// Time O(views), space O(1).
bool MobAiSystem::stepsThisTick(Vec2 position, double radius, Realm realm, Rarity rarity,
                                const std::vector<ViewBox>& views) const {
    // A boss (super and up) is always loaded: announced to the whole server,
    // raided, and sent bots at, it keeps living wherever it stands.
    if (isBossRarity(rarity)) return true;
    // Nor anything on the waves disc. A wave ends when its disc is clear, so
    // every mob on it is somebody's business, and its hunters spawn spread
    // over the whole disc: frozen until seen, the far side never arrives.
    if (realm == kWavesRealm) return true;
    return seenByAny(position, radius, realm, views);
}

// Hold the unseen.
// Time O(1), space O(1).
void MobAiSystem::holdUnseen(World& world, Entity self) {
    if (Motion* motion = world.tryGet<Motion>(self)) motion->velocity = Vec2{0, 0};
}

// ---------------------------------------------------------------------------
// One mob
// ---------------------------------------------------------------------------

// Steer the mob.
// Time O(T), space O(S) (including steerSandstorm() and steerAggressive()).
void MobAiSystem::steerMob(World& world, const Terrain& terrain, const SpatialGrid& grid, Entity self,
                           Transform& transform, Motion& motion, const Body& body, const MobType& type,
                           MobAi& ai, const Drive& drive, double nowMillis, double dt,
                           CommandBuffer& commands) {
    // The ten player-speed chasers never read `speed` while pursuing, so the
    // slow has to reach the override as well or a web slows every mob in the
    // game except the ones it is for.
    const double factor = slowFactorOf(world, self, nowMillis, std::max(drive.speed, drive.chaseSpeed));
    if (factor == 0.0) {
        motion.velocity = {};
        return;
    }
    if (steerSpin(world, self, type, ai, drive, transform, motion, nowMillis, commands)) return;
    const double speed = drive.speed * factor;
    const double chaseSpeed = drive.chaseSpeed * factor;

    Vec2 desired{0, 0};
    // Where the mob points, when that is not simply where it is going. Only a
    // stinger shooter ever separates the two, and it reports a heading already
    // stepped for this tick; for everything else the pursuit branch reports
    // `desired` and nothing below can tell the difference.
    Vec2 facing{0, 0};
    // True when the mob is actively holding a velocity of its own -- a pursuit,
    // weather, a march home. False hands both the velocity and the heading to
    // the idle machines.
    bool driven = false;

    // Ahead of everything else, exactly where the reference tests it: a child
    // dragged too far from the nest that made it abandons what it was chasing,
    // and a tick spent walking home is spent on nothing else.
    if (walkHome(world, self, transform, ai, chaseSpeed, nowMillis, desired, commands)) {
        motion.velocity = drive.gardnMotion ? gardnStep(motion.velocity, desired, dt) : desired;
        transform.angle =
            steerFacing(transform.angle, desired, drive.hideRotation, drive.reversed, kPi);
        return;
    }

    switch (ai.kind) {
        case AiKind::Stationary:
            // Never moves, and the velocity is CLEARED rather than merely left
            // untargeted: easing toward zero would let a nest slide for half a
            // second after a knockback, and a hole that drifts is a hole that ends
            // up inside a wall.
            motion.velocity = Vec2{0, 0};
            ai.target = NULL_ENTITY;
            transform.angle =
                steerFacing(transform.angle, Vec2{0, 0}, drive.hideRotation, drive.reversed, kPi);
            return;

        case AiKind::Sandstorm:
            desired = steerSandstorm(world, grid, self, type, transform, ai, speed, nowMillis, dt);
            driven = true;
            break;

        case AiKind::Passive:
            // Honey draws in the ones that never hunt, too.
            if (const Afflictions* lure = world.tryGet<Afflictions>(self);
                lure != nullptr && lure->luredBy != NULL_ENTITY &&
                nowMillis < lure->luredUntilMillis) {
                driven = steerAggressive(world, terrain, grid, self, type, transform, body, ai, drive,
                                         chaseSpeed, nowMillis, dt, desired, facing, commands);
                break;
            }
            // Nothing to hunt, and nothing to run from either: the reference has no
            // mob flee state at all, so a passive mob being hit keeps hopping about
            // on the idle machine and stays where the player's petals can reach it
            // rather than bolting. The target is cleared because only something
            // else writing one could have put it there.
            ai.target = NULL_ENTITY;
            break;

        case AiKind::Neutral:
        case AiKind::Hostile:
            driven = steerAggressive(world, terrain, grid, self, type, transform, body, ai, drive,
                                     chaseSpeed, nowMillis, dt, desired, facing, commands);
            break;
    }

    // A digger that loses its target picks a fresh heading to roam on, as
    // gardn's drops to kIdle, rather than finishing the old one.
    if (driven && drive.diggerAi) ai.nextHeadingMillis = 0.0;

    if (driven && drive.gardnMotion) {
        // `desired` is what gardn's acceleration settles at; the velocity
        // builds into it and keeps its momentum through a turn, so a pursuit
        // arcs round a dodging flower rather than pivoting on the spot.
        motion.velocity = gardnStep(motion.velocity, desired, dt);
        // gardn drops a mob that loses its target to a standing start of the
        // idle clock, so it drifts to a stop and pauses before it hops rather
        // than lurching into whatever phase the clock reached mid-chase.
        if (PassiveMotion* passive = world.tryGet<PassiveMotion>(self)) {
            passive->state = PassiveState::Idle;
            passive->stateStartMillis = nowMillis;
        }
    } else if (driven) {
        motion.velocity = desired;
    } else {
        desired = steerIdle(world, terrain, self, transform, motion, ai, drive, factor, nowMillis, dt);
    }

    // Facing follows what the mob is TRYING to do, falling back to what it is
    // actually doing: a mob pinned against a wall or mid-knockback keeps facing
    // its target rather than spinning to face the shove.
    //
    // Adopted outright, with no turn limit: the reference assigns the angle
    // from this tick's movement vector, so a mob that picks a new heading is
    // already pointing along it. Easing there instead leaves the sprite aimed
    // at where the mob used to be going for a third of a second, which is most
    // of a hop and the whole of a turn onto a target that came up behind it.
    // A pursuit's aim outranks both, for the one mob family whose weapon is
    // not at the front. Adopted outright like every other heading -- a stinger
    // shooter's swing is rate-limited where it is computed, a step at a time,
    // rather than by clamping the turn here.
    const bool aimed = facing.lengthSq() > kDirectionEpsilonSq;
    const Vec2 heading = desired.lengthSq() > kDirectionEpsilonSq ? desired : motion.velocity;
    const Vec2 travel = aimed ? facing : heading;
    transform.angle = steerFacing(transform.angle, travel, drive.hideRotation, drive.reversed, kPi);
}

// ---------------------------------------------------------------------------
// Pets
// ---------------------------------------------------------------------------

// Acquire the pet prey.
// Time O(n log n + T), space O(log candidates + S) (including query() and segmentBlocked()).
Entity MobAiSystem::acquirePetPrey(World& world, const Terrain& terrain, const SpatialGrid& grid,
                                   Entity self, Vec2 from, Realm realm, MobAi& ai, bool hasOwner,
                                   Vec2 ownerPosition, double range) {
    // With a living owner the pet sees exactly what the owner's SCREEN shows,
    // not what its own aggro range reaches. An ownerless pet has no screen to
    // be clipped to and falls back to that range.
    // Check whether the mob AI is visible.
    // Callback time O(1), space O(1).
    const auto visible = [&](Vec2 at, double gapSq) {
        if (!hasOwner) return gapSq < range * range;
        return std::abs(at.x - ownerPosition.x) <= kPetViewHalfWidth &&
               std::abs(at.y - ownerPosition.y) <= kPetViewHalfHeight;
    };

    // Scanned every tick rather than held: the pet is there to guard its
    // owner, so the moment something gets closer to the flower than what the
    // pet is fighting, that is the fight. The margin is what keeps two mobs
    // about as close from splitting its attention.
    ++stats_.targetScans;
    // Centred on whatever the clip is stated against, and wide enough to reach
    // the corner of it: a pet running ahead of its owner must still see
    // everything the owner can.
    const Vec2 centre = hasOwner ? ownerPosition : from;
    const double reach =
        hasOwner
            ? std::sqrt(kPetViewHalfWidth * kPetViewHalfWidth + kPetViewHalfHeight * kPetViewHalfHeight)
            : range;
    grid.query(realm, centre, reach, gridScratch_);
    candidates_.clear();
    for (const Entity candidate : gridScratch_) {
        if (candidate == self) continue;
        // Wild mobs, and the hostiles' NPCs -- a target dummy, which is there
        // to be hit and whose DPS line counts a pet's bites like any other.
        // Not other pets: pets do not fight each other, and a pet chasing its
        // owner's other summon is a squad that never reaches anything.
        // Check the hostile NPC.
        // Callback time O(1), space O(1).
        const bool hostileNpc = [&] {
            if (!world.has<NpcTag>(candidate)) return false;
            const Faction* faction = world.tryGet<Faction>(candidate);
            return faction != nullptr && faction->team == Team::Hostiles;
        }();
        if (!hostileNpc && !isWildMob(world, candidate)) continue;
        if (!isStanding(world, candidate)) continue;
        const Transform* at = world.tryGet<Transform>(candidate);
        if (at == nullptr) continue;
        if (!visible(at->position, distanceSq(from, at->position))) continue;
        // Nearest the OWNER: the mob closest to the flower is the one the pet
        // takes on, wherever the pet itself happens to be standing.
        double score = (at->position - centre).length();
        if (candidate == ai.target) score -= kPetRetargetMargin;
        candidates_.push_back(Candidate{candidate, at->position, score});
    }

    std::sort(candidates_.begin(), candidates_.end(),
              // Compare candidates by score.
              // Callback time O(1), space O(1).
              [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
    // Sight is the PET's: it goes for what it can reach, and a mob behind a
    // wall from it falls to the next nearest the owner.
    const std::size_t rays =
        std::min<std::size_t>(candidates_.size(), static_cast<std::size_t>(kTargetLosRayCap));
    for (std::size_t i = 0; i < rays; ++i) {
        if (!terrain.segmentBlocked(from, candidates_[i].position, realm)) return candidates_[i].entity;
    }
    return NULL_ENTITY;
}

// Teleport the pet to owner.
// Time O(T), space O(S) (including blocked() and segmentBlocked()).
bool MobAiSystem::teleportPetToOwner(const Terrain& terrain, Transform& transform, Vec2 ownerPosition) {
    // Eight positions around the owner, taken in order, so a pet recovered from
    // behind a wall lands in a predictable place rather than wherever a roll
    // put it.
    for (int i = 0; i < 8; ++i) {
        const Vec2 at = ownerPosition + Vec2::fromAngle(kPi * 0.25 * i, kPetTeleportDistance);
        if (terrain.blocked(at, transform.realm)) continue;
        if (terrain.segmentBlocked(at, ownerPosition, transform.realm)) continue;
        transform.position = at;
        return true;
    }
    // Nothing on the ring was clear: the owner's own tile will do, and if even
    // that is blocked the pet stays where it is and tries again next tick.
    if (!terrain.blocked(ownerPosition, transform.realm)) {
        transform.position = ownerPosition;
        return true;
    }
    return false;
}

// Steer the sandstorm pet.
// Time O(T), space O(S) (including segmentBlocked() and teleportPetToOwner()).
Vec2 MobAiSystem::steerSandstormPet(World& world, const Terrain& terrain, Transform& transform,
                                    MobAi& ai, Entity owner, Vec2 ownerPosition, double speed,
                                    double slow) {
    ai.target = NULL_ENTITY;
    const Motion* ownerMotion = world.tryGet<Motion>(owner);
    const double ownerSpeed = ownerMotion != nullptr ? ownerMotion->velocity.length() : 0.0;
    const Vec2 toOwner = ownerPosition - transform.position;
    const double gap = toOwner.length();
    const double slack = kSandstormPetLeash - kSandstormPetShoveRange;
    if (gap > std::max(kSandstormPetLeash, ai.petCrowd + slack)) {
        ai.petReturning = true;
    } else if (gap < std::max(kSandstormPetHomeDistance, ai.petCrowd * kSandstormPetCrowdHome)) {
        ai.petReturning = false;
    }

    if (ai.petReturning) {
        // Leashed rather than retired: past the leash it heads straight home,
        // and a wall in the way puts it back on the ring around its owner.
        if (terrain.segmentBlocked(transform.position, ownerPosition, transform.realm)) {
            if (teleportPetToOwner(terrain, transform, ownerPosition)) ai.petReturning = false;
        } else if (speed > 0.0 && gap > 0.0) {
            const double homing =
                std::max(ownerSpeed, kPlayerMaxSpeed) * kSandstormPetReturnSpeedFactor * slow;
            return toOwner * (homing / gap);
        }
    } else if (speed > 0.0 && ownerSpeed > kOwnerMovingSpeed) {
        // Shadows the owner's heading slightly faster than the owner moves, so
        // it steadily pulls ahead until the leash turns it.
        return ownerMotion->velocity * kSandstormPetSpeedFactor;
    }
    return Vec2{0, 0};
}

// Get the volley in place.
// Time O(T), space O(S) (including fireVolley() and stingerVolley()).
Vec2 MobAiSystem::volleyInPlace(World& world, Entity self, const MobType& type, MobAi& ai,
                                const Drive& drive, const Transform& transform, Vec2 travel,
                                double nowMillis, double dt, CommandBuffer& commands) {
    if (ai.target == NULL_ENTITY) return Vec2{0, 0};
    const Transform* prey = world.tryGet<Transform>(ai.target);
    if (prey == nullptr) return Vec2{0, 0};
    const Vec2 toPrey = prey->position - transform.position;
    const Body* preyBody = world.tryGet<Body>(ai.target);
    const double preyRadius = preyBody != nullptr ? preyBody->radius : 0.0;
    if (!shotCanReach(toPrey.length(), drive.shotReach, preyRadius)) return Vec2{0, 0};
    if (!drive.stingerShooter) {
        fireVolley(world, self, type, ai, drive, transform.position, toPrey.angle(), travel, nowMillis,
                   commands);
        return Vec2{0, 0};
    }
    if (toPrey.lengthSq() <= kDirectionEpsilonSq) return Vec2{0, 0};
    return stingerVolley(world, self, type, ai, drive, transform, toPrey.angle(), travel, nowMillis, dt,
                         commands);
}

// Walk to owner.
// Time O(T), space O(S) (including segmentBlocked()).
bool MobAiSystem::walkToOwner(World& world, const Terrain& terrain, Entity self,
                              const Transform& transform, MobAi& ai, Vec2 ownerPosition,
                              double returnSpeed, double nowMillis, Vec2& desired) {
    const Vec2 toOwner = ownerPosition - transform.position;
    const double gap = toOwner.length();
    if (!ai.petReturning) {
        if (std::abs(toOwner.x) <= kPetViewHalfWidth && std::abs(toOwner.y) <= kPetViewHalfHeight) {
            return false;
        }
        // Off the owner's screen. The fight is DROPPED, not paused: a pet that
        // kept it would turn round the moment it got home and walk straight
        // back off the screen after it.
        ai.petReturning = true;
        ai.target = NULL_ENTITY;
        ai.crabPhase = CrabPhase::None;
        ai.petBestGap = gap;
        ai.petProgressMillis = nowMillis;
    }

    if (gap < kPetHomeDistance) {
        ai.petReturning = false;
        // Home, and idling from a standing start, as a nest's escort is.
        if (PassiveMotion* passive = world.tryGet<PassiveMotion>(self)) {
            passive->state = PassiveState::Idle;
            passive->stateStartMillis = nowMillis;
        }
        return false;
    }

    if (terrain.segmentBlocked(transform.position, ownerPosition, transform.realm)) {
        // Behind a wall it keeps walking at its owner and the wall holds it
        // there. That is stuck, not trapped: the clock starts over, and only
        // getting way too far (kPetRecallDistance) retires it.
        ai.petBestGap = gap;
        ai.petProgressMillis = nowMillis;
    } else if (gap < ai.petBestGap - kPetProgressStep) {
        ai.petBestGap = gap;
        ai.petProgressMillis = nowMillis;
    } else if (nowMillis - ai.petProgressMillis >= kPetTrappedMillis) {
        // In plain sight of its owner and getting no closer: trapped. The
        // petal system retires it and charges its egg the reload.
        ai.petRecall = true;
    }

    desired = gap > 0.0 && returnSpeed > 0.0 ? toOwner * (returnSpeed / gap) : Vec2{0, 0};
    return true;
}

// Steer the pet.
// Time O(T), space O(S) (including acquirePetPrey() and volleyInPlace()).
void MobAiSystem::steerPet(World& world, const Terrain& terrain, const SpatialGrid& grid, Entity self,
                           Transform& transform, Motion& motion, const Body& body, const MobType& type,
                           MobAi& ai, Entity owner, bool ownerAlive, const Drive& drive,
                           double nowMillis, double dt, CommandBuffer& commands) {
    const double slow = slowFactorOf(world, self, nowMillis, std::max(drive.speed, drive.chaseSpeed));
    if (slow == 0.0) {
        motion.velocity = {};
        return;
    }
    if (steerSpin(world, self, type, ai, drive, transform, motion, nowMillis, commands)) return;
    const double speed = drive.speed * slow;
    const double chaseSpeed = drive.chaseSpeed * slow;

    // A tamed neutral has nothing left to be neutral ABOUT -- it fights for its
    // owner -- so neutral and hostile run the same pet AI. Passive stays
    // passive, and a sandstorm keeps drifting.
    const bool attacks = drive.ai == AiKind::Hostile || drive.ai == AiKind::Neutral;
    // From the centre, as the wild mob's range is: a pet meets the world with
    // the same point, and its range rides the same ladder as its body.
    const double range = ai.aggroRange > 0.0 ? ai.aggroRange : kEnemyChaseRange;

    Vec2 desired{0, 0};
    Vec2 facing{0, 0};
    // Only the fight below runs; every other branch is doing something else.
    ai.fleeing = false;

    if (!ownerAlive) {
        // Owner dead or gone: wander, straight at the destination.
        ai.target = NULL_ENTITY;
        if (attacks && drive.shoots && speed > 0.0) {
            ai.target = acquirePetPrey(world, terrain, grid, self, transform.position, transform.realm,
                                       ai, false, Vec2{0, 0}, range);
        }
        if (WanderTarget* wander = world.tryGet<WanderTarget>(self)) {
            desired = wanderToPoint(*wander, transform.position, speed, nowMillis, drive.movementScale);
        }
        motion.velocity = desired;
        if (desired.lengthSq() > kDirectionEpsilonSq) facing = desired;
        // It still shoots what wanders into range, the way a wild one does.
        const Vec2 aim = volleyInPlace(world, self, type, ai, drive, transform, motion.velocity,
                                       nowMillis, dt, commands);
        if (aim.lengthSq() > kDirectionEpsilonSq) facing = aim;
        transform.angle = steerFacing(transform.angle, facing, drive.hideRotation, drive.reversed, kPi);
        return;
    }

    const Transform* ownerTransform = world.tryGet<Transform>(owner);
    if (ownerTransform == nullptr) {
        // An owner with no position is nothing to follow, and a pet left
        // holding last tick's velocity would sail off on its own.
        motion.velocity = Vec2{0, 0};
        return;
    }
    const Vec2 ownerPosition = ownerTransform->position;

    // A worn cursor above the pet's tier takes it out of its own hands: it
    // walks to the owner's pointer and stays there, ahead of the leash, the
    // walk home and its own choice of fight -- all of which are about where
    // the pet should be, and the pointer has answered that. A melee pet hurts
    // what it is walked into, as any pet does on contact; a shooter still
    // fires at what is in reach of where it stands, as an ownerless one does.
    Vec2 pointer;
    if (petPointer(world, owner, type.rarity, ownerPosition, pointer)) {
        ai.petReturning = false;
        ai.crabPhase = CrabPhase::None;
        ai.target = NULL_ENTITY;
        // The cursor chooses travel, but a nearby enemy can still trigger a
        // fly's shield or a spider's spin just as it can trigger a volley.
        if (attacks && (drive.shoots || drive.hasFlyInvulnerability || drive.spinWebRadiusScale > 0.0)) {
            ai.target = acquirePetPrey(world, terrain, grid, self, transform.position, transform.realm,
                                       ai, true, ownerPosition, range);
            if (ai.target != NULL_ENTITY && !drive.shoots) {
                const auto& prey = world.get<Transform>(ai.target);
                const auto* targetBody = world.tryGet<Body>(ai.target);
                if (usePursuitAbility(world, self, ai, drive, body.radius,
                                      distance(transform.position, prey.position),
                                      targetBody ? targetBody->radius : 0.0, nowMillis)) return;
            }
        }
        const Vec2 toPointer = pointer - transform.position;
        const double gap = toPointer.length();
        const double pace = std::max(chaseSpeed, speed);
        // Full pace until it is close, then in proportion, so it settles on
        // the pointer rather than orbiting it.
        desired = gap > 1e-6 && pace > 0.0
                      ? toPointer * (pace * std::min(1.0, gap / kPetPointerSlowDistance) / gap)
                      : Vec2{0, 0};
        motion.velocity = drive.gardnMotion ? gardnStep(motion.velocity, desired, dt) : desired;
        // Released from a standing start, as a pet that walked home is.
        if (PassiveMotion* passive = world.tryGet<PassiveMotion>(self)) {
            passive->state = PassiveState::Idle;
            passive->stateStartMillis = nowMillis;
        }
        facing = volleyInPlace(world, self, type, ai, drive, transform, motion.velocity, nowMillis, dt,
                               commands);
        const bool aimed = facing.lengthSq() > kDirectionEpsilonSq;
        const Vec2 heading = desired.lengthSq() > kDirectionEpsilonSq ? desired : motion.velocity;
        transform.angle = steerFacing(transform.angle, aimed ? facing : heading, drive.hideRotation,
                                      drive.reversed, kPi);
        return;
    }

    if (drive.ai == AiKind::Sandstorm) {
        desired = steerSandstormPet(world, terrain, transform, ai, owner, ownerPosition, speed, slow);
        motion.velocity = desired;
        transform.angle =
            steerFacing(transform.angle, desired, drive.hideRotation, drive.reversed, kPi);
        return;
    }

    // Off the owner's screen, it walks back before anything else: at the pace
    // it would chase at, as a nest's escort marches home.
    bool driven = walkToOwner(world, terrain, self, transform, ai, ownerPosition,
                              std::max(chaseSpeed, speed), nowMillis, desired);
    if (!driven) {
        if (attacks) {
            ai.target = acquirePetPrey(world, terrain, grid, self, transform.position, transform.realm,
                                       ai, true, ownerPosition, range);
            // Then it fights exactly as the wild one does: the same chase, the
            // same weave, the same standoff and volley -- and the same run
            // once a digger is down to its last tenth.
            ai.fleeing = ai.target != NULL_ENTITY && runsLow(world, self, drive);
            if (ai.fleeing) {
                driven = fleeTarget(world, transform, ai, chaseSpeed, desired);
            } else if (ai.target != NULL_ENTITY) {
                driven = pursueTarget(world, self, type, transform, body, ai, drive, chaseSpeed,
                                      nowMillis, dt, desired, facing, commands);
            } else {
                ai.crabPhase = CrabPhase::None;
            }
        } else {
            ai.target = NULL_ENTITY;
        }
    }

    // And with nothing to do it idles exactly as the wild one does, where it
    // stands, until its owner walks far enough to take it off their screen.
    // The rest is steerMob's tail, for the same reasons.
    if (driven && drive.gardnMotion) {
        motion.velocity = gardnStep(motion.velocity, desired, dt);
        if (PassiveMotion* passive = world.tryGet<PassiveMotion>(self)) {
            passive->state = PassiveState::Idle;
            passive->stateStartMillis = nowMillis;
        }
    } else if (driven) {
        motion.velocity = desired;
    } else {
        desired = steerIdle(world, terrain, self, transform, motion, ai, drive, slow, nowMillis, dt);
    }

    const bool aimed = facing.lengthSq() > kDirectionEpsilonSq;
    const Vec2 heading = desired.lengthSq() > kDirectionEpsilonSq ? desired : motion.velocity;
    transform.angle =
        steerFacing(transform.angle, aimed ? facing : heading, drive.hideRotation, drive.reversed, kPi);
}

// Steer the pets.
// Time O(entities + pets + T), space O(pets + S).
void MobAiSystem::steerPets(World& world, const Terrain& terrain, const SpatialGrid& grid,
                            double nowMillis, double dt, CommandBuffer& commands) {
    // Deliberately not gated on being seen: a pet belongs to a player, and a player is by
    // definition somewhere someone is looking.
    pets_.collect(stepList_);
    for (const Entity self : stepList_) {
        if (!world.isAlive(self) || world.tryGet<Dead>(self) != nullptr) continue;

        // A summoned centipede's body is carried by the chain pass, exactly as
        // a wild one's is; only the head steers.
        const BodySegment* segment = world.tryGet<BodySegment>(self);
        if (segment != nullptr && !segment->head) continue;

        const MobType* type = world.tryGet<MobType>(self);
        const Pet* pet = world.tryGet<Pet>(self);
        if (type == nullptr || pet == nullptr) continue;
        const Drive drive = driveFor(type->configIndex, type->rarity);
        const Entity owner = pet->owner;
        const bool ownerAlive = isStanding(world, owner);

        // Structural, so it happens before any component pointer is taken: only
        // an ownerless pet needs somewhere to walk to.
        if (!ownerAlive && !world.has<WanderTarget>(self)) world.add<WanderTarget>(self);
        // The same kit a wild one is handed: the idle machine it hops on, and
        // a spider's webs or a bumble bee's pollen, laid on its owner's side.
        equipBehaviour(world, self, drive, nowMillis);

        Transform* transform = world.tryGet<Transform>(self);
        Motion* motion = world.tryGet<Motion>(self);
        const Body* body = world.tryGet<Body>(self);
        const MobType* kind = world.tryGet<MobType>(self);
        MobAi* ai = world.tryGet<MobAi>(self);
        if (transform == nullptr || motion == nullptr || body == nullptr || kind == nullptr ||
            ai == nullptr) {
            continue;
        }

        steerPet(world, terrain, grid, self, *transform, *motion, *body, *kind, *ai, owner, ownerAlive,
                 drive, nowMillis, dt, commands);
        if (drive.ai == AiKind::Sandstorm && kind->rarity >= kSandstormSuckRarity) {
            pullSandstormTargets(world, grid, transform->position + motion->velocity * dt,
                                 transform->realm, dt, true);
        }
        if (drive.laysWeb) layWeb(world, self, nowMillis, commands);
        if (drive.dropsProjectile) dropProjectile(world, self, nowMillis, commands);
    }
}

// ---------------------------------------------------------------------------
// Segmented bodies
// ---------------------------------------------------------------------------

// Update the repair chains.
// Time O(pets + entities + segments), space O(1) (expected, amortized).
void MobAiSystem::repairChains(World& world) {
    followerOf_.clear();
    chainHeads_.clear();

    severedPets_.clear();
    // Collect matching segments.
    // Callback time O(1), space O(1) (expected, amortized).
    segments_.each([&](Entity self, BodySegment& segment, Transform&) {
        if (segment.ahead != NULL_ENTITY &&
            (!world.isAlive(segment.ahead) || world.tryGet<Dead>(segment.ahead) != nullptr)) {
            // Losing a link also dismisses the rest of a summoned pet.
            if (world.has<Pet>(self)) {
                severedPets_.push_back(self);
                return;
            }
            // Cut in half: the piece behind the wound becomes its own animal.
            // Entity handles carry a generation, so a recycled slot reads as
            // dead here rather than splicing an unrelated mob into the chain.
            segment.ahead = NULL_ENTITY;
            ++stats_.promotions;
        }
        // `head` is derived, never trusted: the link is the truth and the flag
        // is a cache of it for everyone downstream.
        segment.head = segment.ahead == NULL_ENTITY;
        if (segment.head) {
            chainHeads_.push_back(self);
            return;
        }
        if (!followerOf_.emplace(segment.ahead, self).second) {
            // Two segments claiming the same leader would make the chain a
            // tree. The first keeps the link; this one starts a chain of its own.
            segment.ahead = NULL_ENTITY;
            segment.head = true;
            chainHeads_.push_back(self);
            ++stats_.promotions;
        }
    });
    // Each segment has at most one follower. Follow the cut ends before
    // destroying anything so a detached tail can't become a new head.
    for (std::size_t i = 0; i < severedPets_.size(); ++i) {
        const auto next = followerOf_.find(severedPets_[i]);
        if (next != followerOf_.end()) severedPets_.push_back(next->second);
    }
    for (const Entity severed : severedPets_)
        world.destroy(severed);
}

// Follow the chains.
// Time O(entities * items + segments + T), space O(S) (including stepsThisTick() and placeFollower()).
void MobAiSystem::followChains(World& world, const Terrain& terrain,
                               const std::vector<ViewBox>& views) {
    visited_.clear();

    for (const Entity head : chainHeads_) {
        const Transform* headTransform = world.tryGet<Transform>(head);
        // The chain is still WALKED when nobody sees it -- only the placement
        // is skipped. Walking is what marks the segments visited, and a segment
        // the walk never reached is indistinguishable from one in a cycle.
        //
        // Placement rides the HEAD's verdict, so the body moves on exactly the
        // ticks the head did: an unseen head stands still and its body with it.
        const Body* headBody = world.tryGet<Body>(head);
        const MobType* headType = world.tryGet<MobType>(head);
        const bool active =
            headTransform != nullptr && headType != nullptr &&
            stepsThisTick(headTransform->position, headBody != nullptr ? headBody->radius : 0.0,
                          headTransform->realm, headType->rarity, views);

        visited_.insert(head);
        Entity ahead = head;
        for (;;) {
            const auto link = followerOf_.find(ahead);
            if (link == followerOf_.end()) {
                if (BodySegment* tail = world.tryGet<BodySegment>(ahead)) tail->behind = NULL_ENTITY;
                break;
            }
            const Entity self = link->second;
            if (!visited_.insert(self).second) {
                // A cycle in the follower graph. Walking it spins the tick at
                // 100% CPU, which stops the server logging as well as serving,
                // so the link is cut instead of followed.
                if (BodySegment* looped = world.tryGet<BodySegment>(self)) {
                    looped->ahead = NULL_ENTITY;
                    looped->head = true;
                    ++stats_.promotions;
                }
                break;
            }
            if (BodySegment* leader = world.tryGet<BodySegment>(ahead)) leader->behind = self;
            if (active) placeFollower(world, terrain, self, ahead);
            ahead = self;
        }
    }

    // Anything still naming a live leader that no walk reached sits in a cycle
    // with no head at all, so there is no root to have started from. Promote it
    // and next tick has one.
    // Count matching segments.
    // Callback time O(1), space O(1) (expected).
    segments_.each([&](Entity self, BodySegment& segment, Transform&) {
        if (segment.ahead == NULL_ENTITY) return;
        if (visited_.count(self) != 0) return;
        segment.ahead = NULL_ENTITY;
        segment.head = true;
        ++stats_.promotions;
    });
}

// Place the follower.
// Time O(T), space O(S) (including resolveCircle() and driveFor()).
void MobAiSystem::placeFollower(World& world, const Terrain& terrain, Entity self, Entity ahead) {
    const Transform* leader = world.tryGet<Transform>(ahead);
    Transform* transform = world.tryGet<Transform>(self);
    const BodySegment* segment = world.tryGet<BodySegment>(self);
    if (leader == nullptr || transform == nullptr || segment == nullptr) return;

    const Body* body = world.tryGet<Body>(self);
    const double radius = body != nullptr ? body->radius : 0.0;
    const double spacing =
        segment->spacing > 0.0 ? segment->spacing : radius * kSegmentSpacingPerRadius;

    const Vec2 back = transform->position - leader->position;
    // Exactly coincident with its leader there is no trailing direction left to
    // keep, so the chain unfolds behind the leader's facing rather than
    // dividing by zero and placing the segment at NaN.
    const Vec2 direction = back.lengthSq() > kDirectionEpsilonSq ? back.normalized()
                                                                 : Vec2::fromAngle(leader->angle + kPi);

    // A segment lives in its leader's space, whatever it was born into.
    transform->realm = leader->realm;
    // A segment of a Universal going through Hel's walls goes through too.
    const Vec2 wanted = leader->position + direction * spacing;
    // The event's root decides: segments may never take their own movement step.
    const UniversalEvent* event = world.tryGet<UniversalEvent>(self);
    const MobAi* rootAi = event != nullptr ? world.tryGet<MobAi>(event->root) : nullptr;
    const Vec2 placed = rootAi != nullptr && rootAi->phasesWalls
                            ? wanted
                            : terrain.resolveCircle(wanted, kMobWallRadius, leader->realm);
    transform->position = placed;
    // The follower is carried, not driven. Leaving a velocity on it would have
    // the movement phase integrate it a second time this tick.
    if (Motion* motion = world.tryGet<Motion>(self)) motion->velocity = Vec2{0, 0};

    Drive drive;
    if (const MobType* type = world.tryGet<MobType>(self))
        drive = driveFor(type->configIndex, type->rarity);

    // A segment points ALONG its joint, with no turn limit: there is no inertia
    // here to justify a lag, and a segment lagging its own link is exactly what
    // makes a centipede look broken.
    const Vec2 forward = leader->position - placed;
    transform->angle = steerFacing(transform->angle, forward, drive.hideRotation, drive.reversed, kPi);
}

// ---------------------------------------------------------------------------
// Nests
// ---------------------------------------------------------------------------

// Remove stale the broods.
// Time O(mobs + entities * children), space O(children).
void MobAiSystem::pruneBroods(World& world) {
    // Deliberately not gated on being seen: SpawnSystem::runNests, which is what spawns
    // escorts, counts this list against maxAlive wherever the nest stands.
    // Count matching nests.
    // Callback time O(children), space O(children).
    nests_.each([&](Entity self, Spawner& nest, Transform&, MobType&) {
        // Pruned unconditionally, and of corpses as well as of the gone: a
        // nest that went on counting corpses would hold a slot for every
        // escort that died this tick. runNests' own pass, later in the tick,
        // drops only children that no longer exist, and a corpse still does
        // until the reaper has run.
        std::size_t kept = 0;
        for (const Entity child : nest.children) {
            if (world.isAlive(child) && world.tryGet<Dead>(child) == nullptr) {
                nest.children[kept++] = child;
            }
        }
        nest.children.resize(kept);

        if (world.tryGet<Dead>(self) != nullptr) {
            // The nest is dying; its escorts are not. They were spawned into
            // the world and go on living without it, so the list is RELEASED
            // rather than destroyed.
            nest.children.clear();
        }
    });
}

// ---------------------------------------------------------------------------
// Ammunition rings
// ---------------------------------------------------------------------------

// Fire the ring petal.
// Time O(T), space O(S).
void MobAiSystem::fireRingPetal(World& world, Entity self, const PetalRingSpec& spec,
                                const MobType& type, Vec2 from, double orbit, double seedRadius,
                                Realm realm, double aim, CommandBuffer& commands) {
    const ContentRegistry& registry = content();

    // Graded at the SHOOTER's tier, not at the tier the ring's config names,
    // for the reason fireVolley states: an apex dandelion sheds apex seeds.
    const UniversalAttack attack = universalAttackOf(world, self);
    const auto phase = universalPhaseStats(attack.phase);
    const PetalStats ammo = ammoStats(registry, spec.petalIndex,
                                      attack.root != NULL_ENTITY ? Rarity::Apex : type.rarity, realm);

    VolleyShot shot;
    // The seed leaves at THE SIZE IT WAS ON THE RING, which is the whole point
    // of a ring that is ammunition: the player watches a particular seed go,
    // and a shot that were half the size of the thing that vanished would read
    // as a different object entirely.
    //
    // So NOT fireVolley's calibre ladder (the ammunition petal's `size` over
    // kProjectileSizeDivisor). That ladder answers "how big is a missile this
    // mob throws"; here the answer is already on the mob, drawn and collided
    // with, and it is `hitScale`. The two disagreed by a factor of two.
    shot.radius = std::max(1.0, seedRadius);
    // `shotSpeed` is what a seed sheds at, at every tier -- the same rule
    // fireVolley now follows: the file is the only authority on how fast
    // anything travels, and a seed that is bigger because its dandelion is
    // bigger is not thereby a faster seed.
    //
    // REACH still rides the tier ladder, because that is a distance and an
    // apex dandelion is throwing across a proportionally larger field. The two
    // no longer cancel, so an apex seed is in the air longer than a common
    // one: that is the honest reading of a longer throw at a stated speed.
    const std::size_t tier =
        static_cast<std::size_t>(ladderIndex(clampRarity(rarityIndex(type.rarity))));
    const double tierScale = kMobSizeScale[tier] / kProjectileReachReferenceScale;
    const double speed = spec.shotSpeed > 0.0 ? spec.shotSpeed : kDefaultProjectileSpeed;
    shot.speed = speed;
    const double reach = spec.shotDistance > 0.0 ? spec.shotDistance : kDefaultRingShotDistance;
    shot.distance = reach * tierScale;
    shot.angle = wrapAngle(aim);
    // Off the RING, not off the centre: the seed is a petal that was orbiting
    // out there, and a shot born in the middle of the body reads as the mob
    // spitting rather than as the ring losing one.
    shot.from = from + Vec2::fromAngle(shot.angle, orbit);
    shot.realm = realm;
    shot.damage = ammo.damage * (attack.root != NULL_ENTITY ? phase.projectileDamageScale : 1.0);
    shot.universal = attack;
    shot.health = ammo.breakable && ammo.health > 0.0 ? ammo.health : kProjectileDefaultHealth;
    shot.owner = self;
    // A wild mob answers for its own shot. A dandelion summoned as somebody's
    // pet credits its owner, exactly as fireVolley does.
    const Pet* pet = world.tryGet<Pet>(self);
    shot.creditTo = pet != nullptr ? pet->owner : self;
    const Faction* own = world.tryGet<Faction>(self);
    shot.faction = own != nullptr ? *own : Faction{Team::Hostiles, false};
    // The seed carries the petal's own riders -- which for a dandelion is the
    // healing lockout -- because combat resolves them from this index and the
    // tier it was fired at. Nothing has to be stamped on the shot for that.
    shot.petalIndex = spec.petalIndex;
    shot.rarity = type.rarity;
    if (registry.mob(type.configIndex).creation && !reserveVolley(shot, 1, customSpawns)) return;
    shot.identified = static_cast<bool>(allocateNetId);
    shot.netId = shot.identified ? allocateNetId() : 0;
    // Apply the queued change to the world.
    // Callback time O(1), space O(1).
    commands.defer([shot](World& deferred) { spawnShot(deferred, shot); });
}

// Update the petal rings.
// Time O(n^2 + T), space O(seeds + rings + S).
void MobAiSystem::tickPetalRings(World& world, CommandBuffer& commands, double nowMillis) {
    // Once a tick: the seeds a ring owes are paid one a go of the contact pace.
    shedClock_.advance();

    // Orphans first, and from the SEED's side.
    //
    // A seed is a piece of an animal and goes when the animal does -- but the
    // animal cannot be relied on to say so. It leaves by two roads: it DIES,
    // which tags it Dead and excludes it from every query below (including the
    // ring walk that would have torn its seats down), and it DESPAWNS, which
    // destroys it outright with no tag at all and no chance to run anything.
    // A ring cleaned up by its owner leaks on both, and a leaked seat is a
    // hitbox standing in an empty field, damaging and being drawn, for the
    // rest of the server's life.
    //
    // Asking the seed to watch its owner is the only arrangement that survives
    // a teardown path nobody remembered to hook -- including one added later.
    seeds_.collect(seedList_);
    for (const Entity seed : seedList_) {
        const MobRingPetal* petal = world.tryGet<MobRingPetal>(seed);
        if (petal == nullptr) continue;
        const bool ownerExists = world.isAlive(petal->mob);
        if (ownerExists && world.tryGet<Dead>(petal->mob) == nullptr) continue;
        // The seed leaves the way its mob left. A mob that DIED is marked and
        // reaped, and the reaper announces it, so the ring pops with the body
        // it was part of. A mob that DESPAWNED was destroyed with nothing said
        // about it -- it is scenery being recycled, not a kill -- so its seeds
        // go just as quietly rather than throwing ten death puffs across an
        // empty field.
        if (ownerExists)
            world.add<Dead>(seed);
        else
            commands.destroy(seed);
    }

    // Collected rather than walked in place: marking a seed Dead and queueing
    // a shot both change the world under an each().
    rings_.collect(stepList_);
    for (const Entity self : stepList_) {
        MobPetalRing* ring = world.tryGet<MobPetalRing>(self);
        if (ring == nullptr || ring->seats.empty()) continue;

        // `rings_` excludes Dead, so anything here is a live animal.
        const Transform* transform = world.tryGet<Transform>(self);
        const MobType* type = world.tryGet<MobType>(self);
        if (transform == nullptr || type == nullptr) continue;
        const bool encounterRing = !ring->encounterPetals.empty();
        const PetalRingSpec spec = encounterRing ? universalPetalRingSpec(ring->encounterPetals)
                                                 : content().mob(type->configIndex).petalRing;
        const UniversalAttack universal = universalAttackOf(world, self);
        const auto phaseStats = universalPhaseStats(universal.phase);
        const double fireRate = universal.root != NULL_ENTITY
                                    ? (spec.shootOnHit ? universalProjectileFireRate(universal.phase)
                                                       : phaseStats.fireRateScale)
                                    : 1.0;
        if (ring->orbiting) ring->phase = std::fmod(nowMillis * .001 * spec.orbitSpeed, kTau);

        // Sweep first, and unconditionally. A seed is an entity like any
        // other: a flower's petals can break it, and the reaper destroys it
        // without telling this system. A seat still naming a corpse would be
        // placed, shot and counted forever.
        for (std::size_t i = 0; i < ring->seats.size(); ++i) {
            const Entity seed = ring->seats[i];
            if (seed == NULL_ENTITY) continue;
            if (!world.isAlive(seed) || world.tryGet<Dead>(seed) != nullptr) {
                ring->seats[i] = NULL_ENTITY;
                if (ring->orbiting) {
                    const double reload =
                        encounterRing ? content()
                                            .petalStats(ring->encounterPetals[i], Rarity::Universal)
                                            .reloadMillis
                                      : spec.reloadMillis / fireRate;
                    ring->reloadAtMillis[i] = nowMillis + reload;
                }
                continue;
            }
            // Carried, not eased: the seat is a rigid offset from the mob, so
            // the ring follows the body exactly rather than trailing it.
            if (Transform* at = world.tryGet<Transform>(seed)) {
                at->position = transform->position + ring->seat(i);
                at->angle = ring->bearing(i);
                at->realm = transform->realm;
            }
        }

        if (ring->orbiting) {
            ring->pending = 0;
            bool reload = false;
            for (std::size_t i = 0; i < ring->seats.size(); ++i)
                reload =
                    reload || (ring->seats[i] == NULL_ENTITY && nowMillis >= ring->reloadAtMillis[i]);
            if (reload) {
                const auto rarity = type->rarity;
                auto stats =
                    rarity == Rarity::Universal
                        ? content().universalMobStats(type->configIndex)
                        : content().mobStats(type->configIndex, rarity, scalingIn(transform->realm));
                const auto nextId = allocateNetId;
                // Apply the queued change to the world.
                // Callback time O(T), space O(S) (including spawnMobRingSeeds()).
                commands.defer([self, spec, stats, rarity, nextId, nowMillis](World& deferred) {
                    if (!isStanding(deferred, self)) return;
                    spawnMobRingSeeds(deferred, content(), self, spec, stats.damage, stats.mass, rarity,
                                      nextId, nowMillis);
                });
            }
            continue;
        }

        if (universal.root != NULL_ENTITY &&
            universalUsesLasers(content().mob(type->configIndex), universal.phase)) {
            ring->pending = 0;
            continue;
        }
        if (ring->pending <= 0) continue;

        // ONE seed per go of the contact pace (kContactPacePerSecond) however
        // many hits landed. A ring meeting a flower is tens of contacts a
        // second, and paying every one of them off in the tick it arrived
        // would empty a ten-petal dandelion in a moment and put ten shots on
        // the same pixel. On the pace rather than every tick, so a faster
        // server does not shed faster.
        if (!shedClock_.bites()) continue;

        for (int emitted = 0; emitted < static_cast<int>(fireRate) && ring->pending > 0; ++emitted) {

            // The outermost live seat goes first, so a ring empties in a readable
            // order instead of at random.
            std::size_t seat = ring->seats.size();
            for (std::size_t i = ring->seats.size(); i-- > 0;) {
                if (ring->seats[i] != NULL_ENTITY) {
                    seat = i;
                    break;
                }
            }
            if (seat == ring->seats.size()) {
                // A bald dandelion owes nothing, and nothing grows back, so the
                // debt is dropped rather than carried for a magazine that will
                // never be refilled.
                ring->pending = 0;
                continue;
            }
            --ring->pending;

            // The seed leaves along the bearing it was SITTING on, which is also
            // the way it was drawn facing: a dandelion sprays outward rather than
            // aiming, and the seat the player watched empty is the one that flew.
            const Entity seed = ring->seats[seat];
            const double aim = wrapAngle(ring->bearing(seat));
            ring->seats[seat] = NULL_ENTITY;
            // The seat's own entity is retired and a projectile takes its place.
            // Not the same object promoted: a seed on the ring is a body that
            // collides and breaks, and a shot is a body that flies, penetrates and
            // expires. One set of components cannot be both without a flag on
            // every pass that walks either.
            if (world.isAlive(seed)) world.add<Dead>(seed);

            fireRingPetal(world, self, spec, *type, transform->position, ring->orbit, ring->seedRadius,
                          transform->realm, aim, commands);
        }
    }
}

// ---------------------------------------------------------------------------
// The tick
// ---------------------------------------------------------------------------

// Choose the mobs' actions for this tick.
// Time O(n + T), space O(mobs + S) (expected).
void MobAiSystem::run(World& world, const Terrain& terrain, const SpatialGrid& grid,
                      const std::vector<ViewBox>& views, double nowMillis, double dt,
                      CommandBuffer& commands) {
    stats_ = Stats{};
    // Written as a failed > so a NaN step takes this branch too. A zero step
    // has nothing to integrate and would hand every mob an infinite turn.
    if (!(dt > 0.0) || !std::isfinite(dt)) return;
    ++tick_;

    anyAggroRaised_ = false;
    // Process each player modifier.
    // Callback time O(1), space O(1).
    playerModifiers_.each([&](Entity, PlayerTag&, PlayerModifiers& mods) {
        anyAggroRaised_ = anyAggroRaised_ || aggroRaised(mods);
    });

    // Snapshotted after the contact phase's deaths, which is when the grid it
    // replaces was filed (the broadphase). Exact for the whole pass: nothing
    // below moves, hurts or kills a flower -- see flowerList_.
    flowerList_.clear();
    // Collect matching players.
    // Callback time O(1), space O(1) (amortized).
    players_.each([&](Entity flower, PlayerTag&, Transform& transform, Body&) {
        if (!isStanding(world, flower)) return;
        // Burrow immunity is checked per attacker: phase-four Apex guardians
        // can still notice this flower.
        Flower entry{flower, transform.position, transform.realm};
        if (const PlayerModifiers* mods = world.tryGet<PlayerModifiers>(flower)) {
            entry.raised = aggroRaised(*mods);
            entry.aggroBonus = mods->aggroRadiusBonus;
            entry.aggroScale = mods->aggroRangeScale;
        }
        if (const PlayerVisuals* visuals = world.tryGet<PlayerVisuals>(flower)) {
            entry.disguiseMob = visuals->disguiseMob;
            entry.disguisePetalRarity = visuals->disguisePetalRarity;
        }
        flowerList_.push_back(entry);
    });

    // Watermarks belong to mobs, and mobs are reaped without telling this
    // system, so the table is swept rather than pruned on death.
    if (tick_ % kLedgerSweepTicks == 0) {
        for (auto it = ledgerSeen_.begin(); it != ledgerSeen_.end();) {
            if (world.isAlive(it->first))
                ++it;
            else
                it = ledgerSeen_.erase(it);
        }
    }

    repairChains(world);

    // Snapshotted before anything moves, which is where the reference builds
    // it: a wild mob hunts a pet from where it stood at the top of the tick,
    // not from wherever the pet pass below has since carried it.
    petList_.clear();
    // Collect matching pets.
    // Callback time O(1), space O(1) (amortized).
    stormRoom_.clear();
    pets_.each([&](Entity self, Pet& pet, Transform& transform, Motion&, Body& body, MobType&, MobAi& ai) {
        if (!isStanding(world, self)) return;
        petList_.push_back(Candidate{self, transform.position, 0.0, transform.realm});
        if (ai.kind == AiKind::Sandstorm) stormRoom_[pet.owner] += body.radius * body.radius;
    });
    if (!stormRoom_.empty()) {
        // Tell each storm how much room it and the rest take.
        // Callback time O(1), space O(1) (expected).
        pets_.each([&](Entity, Pet& pet, Transform&, Motion&, Body&, MobType&, MobAi& ai) {
            if (ai.kind != AiKind::Sandstorm) return;
            const auto room = stormRoom_.find(pet.owner);
            ai.petCrowd = room == stormRoom_.end()
                              ? 0.0
                              : std::min(kSandstormPetCrowdMax, std::sqrt(room->second / kSandstormPetCrowdFill));
        });
    }

    // Collected rather than walked in place: a mob is handed the behaviour
    // components its type calls for on the first tick it thinks, and that --
    // like a volley -- is a structural change, which relocates the very
    // columns an in-place walk would be holding.
    // Independent allies are fallback targets for hostiles, alongside pets.
    stepList_.clear();
    mobs_.each([&](Entity self, Transform& at, Motion&, Body&, MobType&, MobAi&) {
        stepList_.push_back(self);
        if (onPlayerTeam(world, self) && isStanding(world, self)) {
            petList_.push_back(Candidate{self, at.position, 0.0, at.realm});
        }
    });
    for (const Entity self : stepList_) {
        if (!world.isAlive(self) || world.tryGet<Dead>(self) != nullptr) continue;
        ++stats_.considered;

        // A trailing segment is carried by the chain pass; only the head steers.
        const BodySegment* segment = world.tryGet<BodySegment>(self);
        if (segment != nullptr && !segment->head) continue;

        const Transform* at = world.tryGet<Transform>(self);
        const MobType* type = world.tryGet<MobType>(self);
        if (at == nullptr || type == nullptr) continue;
        const Drive drive = driveOf(world, self, *type);
        // Ahead of the seen gate, which it is not subject to; see recover().
        if (drive.recovers) recover(world, self, drive, nowMillis, dt);
        const Body* atBody = world.tryGet<Body>(self);
        if (!stepsThisTick(at->position, atBody != nullptr ? atBody->radius : 0.0, at->realm,
                           type->rarity, views)) {
            ++stats_.skipped;
            holdUnseen(world, self);
            continue;
        }

        equipBehaviour(world, self, drive, nowMillis);

        // Re-fetched: equipBehaviour may have moved the mob to another
        // archetype, and every pointer taken before it with the old rows.
        Transform* transform = world.tryGet<Transform>(self);
        Motion* motion = world.tryGet<Motion>(self);
        const Body* body = world.tryGet<Body>(self);
        const MobType* kind = world.tryGet<MobType>(self);
        MobAi* ai = world.tryGet<MobAi>(self);
        if (transform == nullptr || motion == nullptr || body == nullptr || kind == nullptr ||
            ai == nullptr) {
            continue;
        }
        steerMob(world, terrain, grid, self, *transform, *motion, *body, *kind, *ai, drive, nowMillis,
                 dt, commands);
        if (drive.laysWeb) layWeb(world, self, nowMillis, commands);
        if (drive.dropsProjectile) dropProjectile(world, self, nowMillis, commands);
    }

    steerPets(world, terrain, grid, nowMillis, dt, commands);
    pruneBroods(world);
}

// Place the chains.
// Time O(T), space O(S) (including followChains()).
void MobAiSystem::placeChains(World& world, const Terrain& terrain, const std::vector<ViewBox>& views) {
    followChains(world, terrain, views);
}

} // namespace flix
