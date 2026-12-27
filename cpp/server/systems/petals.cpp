// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/systems/petals.h"

#include "server/cluster/link.h"
#include "server/systems/shot_range.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>

#include "server/replication.h"
#include "server/systems/combat.h"
#include "server/systems/movement.h"
#include "server/systems/spawning.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/predicates.h"
#include "shared/ecs/prefabs/effect.h"
#include "shared/ecs/prefabs/mob.h"
#include "shared/ecs/prefabs/petal.h"
#include "shared/ecs/prefabs/projectile.h"
#include "shared/game/petal_effects.h"
#include "shared/game/gambling_petals.h"
#include "shared/game/hel.h"
#include "shared/game/terrain.h"

namespace flix {
namespace {
/// How near a hurt flower must be for a full flower's rose to fly to it.
constexpr double kHealShareRange = 800.0;
}  // namespace

namespace {

/// A pollen puff is stated as 12 x the petal's size across, and the field takes
/// half of that. Stated against `size` rather than against the petal's radius:
/// dividing the radius back out is what hid the halved petal scale.
constexpr double kPollenRadiusPerSize = 6.0;

constexpr double kWebThrowDistance = 620.0;
constexpr double kPollenLifetimeSeconds = 5.0;

/// How long the ring takes to fly across when what it is laid out around
/// changes -- a moon coming out, or breaking and handing the ring back to the
/// flower. The centre jumps by the whole distance between the two in one
/// tick, and the ring step across a gap that wide flings the ring past it; the
/// glide carries it over without the overshoot.
constexpr double kRingAnchorSwitchGlideMillis = 300.0;

/// Live summons one player may hold, counting every slot's squad together --
/// and every segment of a summoned centipede, which is a body in the world
/// like any other.
///
/// Eggs of one type stack (maintainPets), so this is what bounds a row of
/// them: the reference records a full row of eggs hatching multi-entity pets
/// putting hundreds of mobs in the world per player and stalling the tick loop
/// until the proxy answered 502.
constexpr int kMaxPetEntitiesPerPlayer = 30;

// -- scripted behaviours -----------------------------------------------------
//
// A handful of petals do something beyond orbiting and hurting what they touch:
// they strike, detonate, heal on a threshold or hand out a shield. The
// reference keeps them in one table rather than in the stat block, because what
// they do is code and not a number, and because each of them fires at a
// different moment in a petal's life.

/// A flat positional shove, undivided by the victim's mass: the reference
/// writes it straight onto the mob rather than routing it through the
/// mass-scaled push a petal's own knockback stat takes.
constexpr double kExplosionKnockback = 20.0;
/// Explosions drawn (and shoving) per tick across the whole server; past it a
/// blast still deals its damage, unseen.
constexpr std::size_t kMaxDrawnExplosionsPerTick = 8;

/// The shield petal grants a flat amount at spawn, on break and on its own
/// interval. Not rarity-scaled.
constexpr double kBehaviourShieldAmount = 50.0;
constexpr double kBehaviourShieldIntervalMillis = 10000.0;
constexpr double kBehaviourHealIntervalMillis = 2000.0;
constexpr double kBehaviourExplodeIntervalMillis = 3000.0;

/// A blast is a petal hitting things, so it climbs the same ladder a petal's
/// damage does and takes the Damage talent on top, as a lightning strike
/// does. It used to be flat below Admin: a mythic bomb hit for a common's 30.
/// Get the blast damage.
/// Time O(1), space O(1).
double blastDamage(const World& world, Entity player, double scaledDamage) {
    const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(player);
    const double talent = modifiers != nullptr ? modifiers->petalDamageScale : 1.0;
    return scaledDamage * talent;
}

/// How close a yggdrasil has to pass to a corpse to raise it.
constexpr double kYggdrasilRevivalRange = 80.0;

/// A compass's needle wobble, florr's: +-0.1 rad, at 0.01 rad of phase a
/// millisecond.
constexpr double kCompassWobble = 0.1;
constexpr double kCompassWobbleRate = 0.01;
/// How often a compass looks again for its quarry.
constexpr double kCompassScanIntervalMillis = 500.0;
/// A needle with nothing to find spins: each spell at a rate drawn between
/// these (rad/s, either way round), held for a spell drawn between these.
constexpr double kCompassSpinMinRate = 1.5;
constexpr double kCompassSpinMaxRate = 9.0;
constexpr double kCompassSpinSpellMinMillis = 300.0;
constexpr double kCompassSpinSpellMaxMillis = 1500.0;

enum class PetalBehaviourKind : std::uint8_t {
    None,
    Lightning,
    BloodLeaf,
    BloodStinger,
    Bomb,
    Shield,
    Healing,
    TestExplosive,
};

struct PetalBehaviour {
    PetalBehaviourKind kind = PetalBehaviourKind::None;
    /// The instance runs nothing at spawn and parks until it touches a mob.
    bool waitsForCollision = false;
    /// That contact also destroys it, which is what stops the break effect
    /// from running a second time on the way out.
    bool breaksSelfOnCollision = false;
    /// Period of the repeating effect, or 0 for a petal that has none.
    double intervalMillis = 0;
};

/// Petal id -> what it does. `explosive` is `bomb` under an admin-only name and
/// `test_explosive` is the repeating version of the same blast. The glitch
/// lightning is the lightning's strike; what makes it a glitch strike (green
/// bolts, rolled hits) is asked of the registry, not of this table.
///
/// The two lightnings part on one point. The plain petal is florr's: its
/// strike is spent on the first mob it touches, so it strikes once a reload
/// and lands on its tier + 2 nearest mobs (lightningStrikeTargets) -- the
/// `breaksSelfOnCollision` below is what tells runBehaviour so. The glitch form
/// keeps the older strike: it stays out after striking, strikes again when it
/// breaks, and lands on everything in reach.
/// Get the behaviour.
/// Time O(1), space O(1).
PetalBehaviour behaviourOf(const std::string& id) {
    if (id == "lightning") return {PetalBehaviourKind::Lightning, true, true, 0.0};
    if (id == "glitch_lightning") return {PetalBehaviourKind::Lightning, true, false, 0.0};
    if (id == "blood_leaf") return {PetalBehaviourKind::BloodLeaf, false, false, 0.0};
    if (id == "blood_stinger") return {PetalBehaviourKind::BloodStinger, false, false, 0.0};
    if (id == "bomb" || id == "explosive") return {PetalBehaviourKind::Bomb, true, true, 0.0};
    if (id == "shield") {
        return {PetalBehaviourKind::Shield, false, false, kBehaviourShieldIntervalMillis};
    }
    if (id == "healing") {
        return {PetalBehaviourKind::Healing, false, false, kBehaviourHealIntervalMillis};
    }
    if (id == "test_explosive") {
        return {PetalBehaviourKind::TestExplosive, false, false, kBehaviourExplodeIntervalMillis};
    }
    return {};
}

/// How many charges a petal arrives holding. Only the battery and the nazar
/// have any, and they are asked by id, as the lightning cutter is, rather than
/// given a petals.json key: one petal's quirk is not worth a schema field.
/// Find the charges.
/// Time O(1), space O(1).
std::uint8_t chargesFor(const PetalConfig& config) {
    if (petalWardsHits(config)) return kNazarCharges;
    return config.id == "battery" ? kBatteryCharges : 0;
}

/// A cooldown of zero is a config that forgot to say how long, not a petal that
/// returns the instant it breaks.
///
/// `scale` is the Reload talent, which only ever shortens: 29% of the petal's
/// own reload at eternal, the top of the branch -- and the bar's golden leaves,
/// which a petal may ignore (ReloadScale::apply). Floored at the contact pace
/// (kContactPaceMillis, a 20 Hz tick), because a cooldown shorter than that is
/// no cooldown at all -- the slot would be ready again on the same frame it
/// broke -- and a floor in ticks would let a faster server reload faster.
/// Find the reload time in milliseconds.
/// Time O(1), space O(1).
double reloadMillisFor(const PetalStats& stats, const ReloadScale& scale) {
    const double base = stats.reloadMillis > 0.0 ? stats.reloadMillis : kDefaultPetalReloadMillis;
    return std::max(scale.apply(stats, base), kContactPaceMillis);
}

// Use the ordinary random loot pool. A form must be able to come out and
// break on its own, even on a bar with no mana or another copy equipped.
bool terminalCanBecome(const ContentRegistry& registry, std::uint16_t index, Rarity rarity,
                       StatScaling scaling) {
    if (!petalIsMobLoot(registry, index)) return false;
    const PetalConfig& config = registry.petal(index);
    // Eggs, sticks and wands summon directly. Spaceship summons on impact,
    // Flower cracks open into a squad, and Divider creates extra mobs.
    if (config.hatchesPets() || config.projectile.summonMobIndex != kInvalidIndex ||
        config.id == "flower" || petalDividesMobs(config)) return false;
    if (config.id == kTerminalPetalId || petalMimicsLeft(config) || !petalComesAt(config, rarity) ||
        config.noPhysics || config.ignoresMobs || petalIsClickToUse(config) ||
        petalOnlyBestCopyCounts(config) || config.maxEquipped > 0) return false;
    const auto& stats = registry.petalStats(index, rarity, scaling);
    if (!stats.breakable || !std::isfinite(stats.health) || std::round(stats.health) <= 0 ||
        stats.count <= 0 || stats.reloadMillis <= 0 || stats.requiredMana > 0) return false;
    // Mobs bite loose bodies directly. A ring petal loses health on its own
    // swing, and a damage cooldown exempts it from that cost.
    return petalIsLooseBody(config) ||
           (stats.damageIntervalMillis <= 0.0 && petalCanSwing(config, stats));
}

// Reservoir sampling gives every eligible form the same chance without
// allocating a list or retrying a roll that came up the same.
std::uint16_t rollTerminal(const ContentRegistry& registry, const LoadoutSlot& slot,
                           StatScaling scaling, Rng& rng) {
    std::uint16_t choice = slot.terminalForm;
    std::uint32_t candidates = 0;
    for (std::size_t i = 0; i < registry.filePetalCount(); ++i) {
        const auto index = static_cast<std::uint16_t>(i);
        if (index == slot.terminalForm || !terminalCanBecome(registry, index, slot.rarity, scaling))
            continue;
        if (rng.below(++candidates) == 0) choice = index;
    }
    return choice;
}

/// What the golden leaves on `loadout`'s active row take off a reload.
/// Get the bar reload cut.
/// Time O(items * bytes), space O(bytes).
double barReloadCutOf(const ContentRegistry& registry, const Loadout& loadout) {
    // Look up the petal equipped in this slot.
    // Callback time O(items * bytes), space O(bytes).
    return barReloadCut(registry, [&](int i) { return equippedPetal(registry, loadout, i); });
}

/// What every reload on `player`'s ring is multiplied by: the Reload talent
/// and the golden leaves on its bar. A flower with no tree at all reads as
/// neutral rather than as an error: the ring runs on entities, and not every
/// entity carrying a loadout came from an account.
/// Get the reload scale.
/// Time O(items * bytes), space O(bytes).
ReloadScale reloadScaleOf(World& world, const ContentRegistry& registry, Entity player) {
    const PlayerSkillTree* tree = world.tryGet<PlayerSkillTree>(player);
    const Loadout* loadout = world.tryGet<Loadout>(player);
    return ReloadScale(tree ? tree->skills.reloadScale() : 1.0,
                       loadout ? barReloadCutOf(registry, *loadout) : 0.0);
}

/// `range` is a multiple of the ring radius. The JSON leaves it out for every
/// ordinary petal and writes 0 for the ones that sit on the flower -- and those
/// are all noPhysics, which is what placement actually keys off.
/// Get the range multiplier.
/// Time O(1), space O(1).
double rangeMultiplier(const PetalConfig& config) {
    return config.range > 0.0 ? config.range : 1.0;
}

/// How far a petal is thrown OUTSIDE the ring by its own lunge, `ageMillis`
/// after it spawned. The wing is the only petal with one, and it lunges only
/// while the flower is attacking -- exactly as gardn does it, and exactly what
/// "It comes and goes" describes.
///
/// Asked by id rather than read out of petals.json for the reason `chargesFor`
/// is: one petal's quirk is not worth a schema field. gardn spells the same
/// thing as `petal.petal_id == PetalID::kWing`.
/// Get the lunge reach.
/// Time O(1), space O(1).
double lungeReach(const PetalConfig& config, double ageMillis) {
    if (config.id != "wing") return 0.0;
    const double wave = std::sin(std::max(0.0, ageMillis) * 0.001 * kWingOrbitLungeRate);
    return kWingOrbitLungeReach * wave * wave;
}

/// Whether this petal leaves the ring while its flower attacks. The pearl, and
/// nothing else -- asked by id for the reason lungeReach is.
/// Derive the throws from the orbit.
/// Time O(1), space O(1).
bool throwsFromOrbit(const PetalConfig& config) {
    return config.id == "pearl";
}

/// The normal combat pass lands each bounce; this only steers the real petal.
/// The first two targets have no distance leash; subsequent bounces and the
/// return are bounded. Queries never create entities, so references stay valid.
/// Check the fly ricochet petal.
/// Time O(T), space O(1) (including ricochetTarget()).
bool flyRicochetPetal(World& world, Entity petal, PetalInstance& instance, Transform& transform,
                      Vec2 orbit, Vec2 flower, double reloadMillis, double nowMillis, double dt) {
    auto& flight = instance.ricochet;
    if (!flight.enabled || !flight.active) return false;
    if (!flight.returning) {
        const Entity previous = flight.target;
        flight.target = CombatSystem::ricochetTarget(world, petal, nowMillis);
        if (flight.target != previous) {
            flight.arrivedAtMillis = 0;
            flight.targetDeadlineMillis = 0;
        }
        if (flight.target != NULL_ENTITY && flight.targetDeadlineMillis == 0)
            flight.targetDeadlineMillis = nowMillis + 1000.0;
        const bool overdueArrival =
            flight.arrivedAtMillis > 0 && nowMillis - flight.arrivedAtMillis >= 1000.0;
        if (flight.target == NULL_ENTITY || overdueArrival ||
            (flight.hits >= 2 && (nowMillis >= flight.deadlineMillis ||
                                  distanceSq(transform.position, flower) > 450.0 * 450.0))) {
            flight.returning = true;
            flight.deadlineMillis = nowMillis + 1000.0;
        } else if (flight.hits < 2) {
            // Preserve the second target at any distance, with at most one
            // second of travel. Arrival still needs a real combat hit.
            flight.deadlineMillis = flight.targetDeadlineMillis + 1000.0;
            flight.protectSecondHit = true;
        }
    }
    if (flight.returning) flight.protectSecondHit = false;
    const Vec2 destination = flight.returning ? orbit : world.get<Transform>(flight.target).position;
    const Vec2 offset = destination - transform.position;
    const double distance = offset.length();
    const double elapsed = std::max(0.0, dt);
    double step = 900.0 * elapsed;
    if (!flight.returning) {
        const double remaining = (flight.targetDeadlineMillis - nowMillis) * 0.001;
        // Recompute toward moving targets without extending the deadline.
        if (remaining <= elapsed)
            step = distance;
        else
            step = std::max(step, distance * elapsed / remaining);
    }
    // Stop on the target rather than tunnelling past it at low tick rates.
    transform.position += distance > step && distance > 1e-9 ? offset * (step / distance) : offset;
    if (!flight.returning) {
        if (distance <= step && flight.arrivedAtMillis == 0)
            flight.arrivedAtMillis = nowMillis;
        else if (distance > step)
            flight.arrivedAtMillis = 0;
    }
    if (distance > 1e-9) instance.facingAngle = transform.angle = offset.angle();
    instance.ringVelocity = Vec2{};
    instance.attractedTo = NULL_ENTITY;
    if (flight.returning && (distance <= step || nowMillis >= flight.deadlineMillis)) {
        transform.position = orbit;
        flight.active = false;
        flight.returning = false;
        flight.target = NULL_ENTITY;
        flight.hits = 0;
        flight.protectSecondHit = false;
        flight.arrivedAtMillis = 0;
        flight.targetDeadlineMillis = 0;
        flight.readyAtMillis =
            nowMillis + std::max(instance.rarity == Rarity::Admin ? 1250.0 : 2500.0, reloadMillis);
        flight.returnedAtMillis = nowMillis;
    }
    return true;
}

/// Whether hits aimed at the flower land on this petal first. Cotton's, by id
/// for the same reason; combat reads the answer off PetalInstance.
/// Get the soaks owner damage.
/// Time O(1), space O(1).
bool soaksOwnerDamage(const PetalConfig& config) {
    return config.id == "cotton";
}

/// Below this a sliding pearl has come to rest. Exponential friction never
/// reaches zero on its own, and a pearl creeping a hundredth of a unit a tick
/// is one the snapshot keeps re-sending for nothing.
constexpr double kPearlRestSpeed = 1.0;

/// Fly a pearl for one tick: shoot it off the ring when its place on the ring
/// extends, let it slide to rest on the ground and keep it inside its leash
/// while the ring stays extended, and hand it back to the ring the moment the
/// ring draws back in.
///
/// True when the petal has been placed here and the ring step must leave it
/// alone. False when it is on the ring -- including the tick it is recalled,
/// which arms the glide the ring pass then flies it home on.
///
/// `flower` is where the flower is NOW, which is what the throw leaves from and
/// what the leash is measured to; `bearing` is the pearl's place on the ring,
/// used when it is too close to the flower to have a bearing of its own.
/// Check the fly thrown petal.
/// Time O(1), space O(1).
bool flyThrownPetal(PetalInstance& instance, Transform& transform, Vec2 flower, double bearing,
                    double leash, bool extending, double nowMillis, double dt) {
    if (!extending) {
        if (!instance.thrown) return false;
        // Back to the ring. The glide rather than the ring step, because the
        // pearl may be a leash away and the step across that gap is a jump.
        instance.thrown = false;
        instance.flightVelocity = Vec2{};
        instance.glideUntilMillis = nowMillis + kPearlRecallGlideMillis;
        return false;
    }

    if (!instance.thrown) {
        // Straight out along its bearing from the flower. Nothing sideways:
        // the ring's sweep is what the pearl is leaving behind.
        const Vec2 offset = transform.position - flower;
        const double outward = offset.lengthSq() > 1e-12 ? offset.angle() : bearing;
        instance.flightVelocity = Vec2::fromAngle(outward, kPearlLaunchSpeed);
        instance.thrown = true;
        // Whatever the ring was doing with it is over: it is not drawn to a
        // mob, and it is not gliding anywhere.
        instance.attractedTo = NULL_ENTITY;
        instance.glideUntilMillis = 0.0;
    }

    // The slide, integrated exactly rather than stepped: the distance a pearl
    // covers comes out the same at any tick length, so a catch-up frame does
    // not throw it further than three ordinary ones would.
    const double step = std::max(0.0, dt);
    const double decay = std::exp(-kPearlGroundFriction * step);
    transform.position += instance.flightVelocity * ((1.0 - decay) / kPearlGroundFriction);
    instance.flightVelocity *= decay;
    if (instance.flightVelocity.lengthSq() < kPearlRestSpeed * kPearlRestSpeed) {
        instance.flightVelocity = Vec2{};
    }

    // The leash. Only ever a pull: a pearl inside it is on the ground and is
    // not touched, and one the flower has walked away from is dragged back to
    // it, losing whatever of its slide was carrying it further out.
    const Vec2 fromFlower = transform.position - flower;
    const double distance = fromFlower.length();
    if (distance > leash && distance > 1e-9) {
        const Vec2 out = fromFlower / distance;
        transform.position = flower + out * leash;
        const double away = instance.flightVelocity.x * out.x + instance.flightVelocity.y * out.y;
        if (away > 0.0) instance.flightVelocity -= out * away;
    }

    // A pearl stranded at NaN is invisible and unkillable. Hand it back to the
    // ring rather than leave it there.
    if (!std::isfinite(transform.position.x) || !std::isfinite(transform.position.y)) {
        transform.position = flower;
        instance.thrown = false;
        instance.flightVelocity = Vec2{};
        return false;
    }

    // Facing outward from the flower, as a petal on the ring does.
    const Vec2 facing = transform.position - flower;
    if (facing.lengthSq() > 1e-12) {
        transform.angle = wrapAngle(facing.angle());
        instance.facingAngle = transform.angle;
    }
    // The ring step has nothing to pick up from a pearl it did not fly.
    instance.ringVelocity = Vec2{};
    return true;
}

/// Heals every pet of `player`'s that a petal of `radius` at `at` touches by
/// `amount`, up to the pet's full health and never through a dandelion's
/// lockout. True if it touched any.
/// Heal the own pets touching.
/// Time O(pets), space O(1).
bool healOwnPetsTouching(World& world, Entity player, Realm realm, Vec2 at, double radius,
                         double amount, double nowMillis) {
    const PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    if (state == nullptr) return false;
    bool touched = false;
    for (const PetalSlotState::Slot& slot : state->slots) {
        for (const Entity pet : slot.pets) {
            if (!world.isAlive(pet) || world.has<Dead>(pet)) continue;
            const Transform* where = world.tryGet<Transform>(pet);
            const Body* body = world.tryGet<Body>(pet);
            Health* health = world.tryGet<Health>(pet);
            if (where == nullptr || body == nullptr || health == nullptr) continue;
            if (where->realm != realm || health->current <= 0.0) continue;
            const double reach = radius + body->radius;
            if ((where->position - at).lengthSq() > reach * reach) continue;
            touched = true;
            if (CombatSystem::healingBlocked(world, pet, nowMillis)) continue;
            health->current = std::min(health->max, health->current + amount);
        }
    }
    return touched;
}

// Check for the timed action.
// Time O(1), space O(1).
bool hasTimedAction(const PetalConfig& config, const PetalStats& stats) {
    return config.projectile.present || stats.heal > 0.0 || stats.shield > 0.0 ||
           config.radiation.present || config.hatchesPets() ||
           behaviourOf(config.id).intervalMillis > 0.0;
}

// Check for the non projectile action.
// Time O(1), space O(1).
bool hasNonProjectileAction(const PetalConfig& config, const PetalStats& stats) {
    return stats.heal > 0.0 || stats.shield > 0.0 || config.radiation.present || config.hatchesPets() ||
           behaviourOf(config.id).intervalMillis > 0.0;
}

/// The gap between two of a petal's actions. A petal may declare more than one
/// kind (dahlia both heals and clumps); the slowest wins, so a petal never acts
/// more often than its longest declared gap. The tick floor keeps a config with
/// a one-millisecond cooldown from becoming a per-tick emitter.
/// Get the action interval time in milliseconds.
/// Time O(1), space O(1).
/// An egg is used up by its hatch and goes into its reload (user's rule,
/// 2026-12-15). Sticks are the exception: a stick keeps its sandstorms out
/// from the ring, and the timed and rolled summoners (magic stick, magic wand)
/// pay for theirs in mana instead.
bool eggBreaksOnHatch(const PetalConfig& config) {
    return config.hatchesPets() && !config.petMobRandom && config.petLifetimeMillis <= 0.0 &&
           config.id != "stick";
}

double actionIntervalMillis(const PetalConfig& config, const PetalStats& stats, Rarity rarity) {
    double interval = 0;
    if (stats.heal > 0.0 || stats.shield > 0.0) {
        interval = std::max(interval, stats.healChargeMillis);
    }
    if (config.radiation.present)
        interval =
            std::max(interval, config.radiation.intervalMillis * (rarity == Rarity::Admin ? 0.5 : 1.0));
    if (config.hatchesPets()) {
        interval = std::max(interval, stats.reloadMillis * config.petSummonIntervalScale);
    }
    interval = std::max(interval,
                        behaviourOf(config.id).intervalMillis * (rarity == Rarity::Admin ? 0.5 : 1.0));
    return std::max(interval, kContactPaceMillis);
}

/// A petal the reaper has not got to yet is already gone as far as the ring is
/// concerned, so its remaining health reads as none.
/// Get the instance health.
/// Time O(1), space O(1).
double instanceHealth(World& world, Entity petal) {
    if (world.has<Dead>(petal)) return 0.0;
    const Health* health = world.tryGet<Health>(petal);
    return health ? health->current : 0.0;
}

/// How much of a slot is still standing, for the loadout bar's tile fill.
///
/// Two different quantities wear the same name here. A shared pool is ONE
/// health bar the whole cluster mirrors, so it is read straight off the pool; a
/// clump is `count` separate ones, and a grain that is off the field counts as
/// zero rather than as absent -- three grains of four is a tile three quarters
/// full, which is also what makes a partly broken clump legible at a glance.
/// Get the slot health fraction.
/// Time O(entities), space O(1).
double slotHealthFraction(World& world, const PetalSlotState::Slot& state, const PetalStats& stats,
                          int count, const std::vector<Entity>& live) {
    if (!stats.breakable || count <= 0) return 1.0;
    if (!state.independent) {
        if (state.poolMax <= 0.0) return 1.0;
        return clamp(state.poolHealth / state.poolMax, 0.0, 1.0);
    }
    if (stats.health <= 0.0) return 1.0;
    double standing = 0;
    for (const Entity petal : live)
        standing += std::max(0.0, instanceHealth(world, petal));
    return clamp(standing / (stats.health * count), 0.0, 1.0);
}

/// Pays `cost` out of the flower's pool, all of it or none of it.
///
/// All-or-none because a spawn is: a petal that took what mana there was and
/// came back anyway is a petal with no cost, and one that took the mana and did
/// not come back is a petal that eats the pool. The caller acts only on true.
/// Spend the mana.
/// Time O(1), space O(1).
bool spendMana(World& world, Entity player, double cost) {
    if (!std::isfinite(cost)) return false;
    if (!(cost > 0.0)) return true;
    ManaPool* pool = world.tryGet<ManaPool>(player);
    if (pool == nullptr || !pool->canAfford(cost)) return false;
    if (pool->infinite) {
        pool->current = pool->max;
        return true;
    }
    pool->current -= cost;
    return true;
}

/// Whether the flower could pay `cost` right now, without taking it.
///
/// Separate from spendMana because a grain is charged only once it really
/// exists: the test decides whether to TRY, the payment is made after the spawn
/// succeeds. Collapsing the two would bill a clump for a grain the world
/// refused to create.
/// Check whether the player has enough mana.
/// Time O(1), space O(1).
bool canAffordMana(World& world, Entity player, double cost) {
    if (!std::isfinite(cost)) return false;
    if (!(cost > 0.0)) return true;
    const ManaPool* pool = world.tryGet<ManaPool>(player);
    return pool != nullptr && pool->canAfford(cost);
}

/// A magic stick's storm rather than a member of its type's squad. See
/// Pet::expiresAtMillis.
/// Check for a timed pet.
/// Time O(1), space O(1).
bool isTimedPet(World& world, Entity pet) {
    const Pet* tag = world.tryGet<Pet>(pet);
    return tag != nullptr && tag->expiresAtMillis > 0.0;
}

/// Puts `amount` back, up to the pool's ceiling. Silently does nothing on a
/// flower with no pool -- an orb worn without anything granting one restores
/// mana into a bar that cannot hold it.
/// Restore the mana.
/// Time O(1), space O(1).
void restoreMana(World& world, Entity player, double amount) {
    if (!(amount > 0.0)) return;
    ManaPool* pool = world.tryGet<ManaPool>(player);
    if (pool == nullptr || pool->max <= 0.0) return;
    if (const auto* modifiers = world.tryGet<PlayerModifiers>(player)) {
        amount *= 1.0 + modifiers->manaRestoreBonus;
    }
    pool->current = std::min(pool->max, pool->current + amount);
}

// Heal the player.
// Time O(1), space O(1).
void healPlayer(World& world, Entity player, double amount, double nowMillis) {
    if (amount <= 0.0) return;
    // A dandelion's lockout. Asked here rather than at each caller -- the
    // flower's passive regeneration and a rose coming home -- for the reason
    // CombatSystem::healingBlocked exists: a heal that forgot to ask would be
    // the one hole the petal has.
    if (CombatSystem::healingBlocked(world, player, nowMillis)) return;
    Health* health = world.tryGet<Health>(player);
    // Healing a corpse is a respawn, and that decision is not a petal's.
    if (!health || !health->alive()) return;
    CombatSystem::landHeal(world, player, *health, amount);
}

// Monstera's wearer is in range by the same rule as every other flower.
// Time O(players), space O(1).
void healNearbyFlowers(World& world, const std::vector<Entity>& players, Entity owner,
                       const Transform& petal, double radius, double amount, double nowMillis) {
    if (const auto* tree = world.tryGet<PlayerSkillTree>(owner)) {
        amount *= tree->skills.effectScale(SkillId::Healing);
    }
    for (const Entity flower : players) {
        if (!world.has<PlayerTag>(flower) || !isStanding(world, flower)) continue;
        const Transform& at = world.get<Transform>(flower);
        if (at.realm != petal.realm) continue;
        const double gapSq = distanceSq(at.position, petal.position);
        if (gapSq >= radius * radius || CombatSystem::burrowed(world, flower) ||
            CombatSystem::canDamage(world, owner, flower)) continue;
        healPlayer(world, flower, amount * (1.0 - std::sqrt(gapSq) / radius), nowMillis);
    }
}

/// The velocity a bubble drops into the flower to carry it `distance`.
///
/// gardn's bubble is an IMPULSE, not a displacement: it adds to the flower's
/// velocity (`player.velocity += v`) and lets the same friction that governs
/// walking spend it over the next half second. That is the whole difference
/// between a pop that reads as a launch and one that reads as a jump cut --
/// this used to walk the flower to the far end of the pop inside a single
/// tick, which arrives on the client as a teleport however smoothly the ease
/// then chases it.
///
/// Delivering the same reach as momentum means inverting the decay. An impulse
/// `v` left alone travels `v * dt * (d + d^2 + ...)` = `v * dt * d / (1 - d)`
/// before it dies, where `d` is `integrateVelocity`'s per-tick decay -- the
/// first power rather than the zeroth because the ring is stepped AFTER
/// movement, so the tick that spends the impulse has already decayed it once.
/// Walls need no special care any more: the impulse is spent through
/// stepCollide like every other velocity, which substeps and refuses a wall
/// crossing, and it was tunnelling out of sealed rooms that made the old
/// teleport walk itself out by hand in the first place.
/// Get the pop impulse.
/// Time O(1), space O(1).
double popImpulse(double distance, double dt) {
    if (!(dt > 0.0) || !(distance > 0.0)) return 0.0;
    const double decay = std::pow(1.0 - kMoveFriction, dt * kFrictionReferenceRate);
    const double travelPerUnitSpeed = dt * decay / (1.0 - decay);
    // A decay of exactly 1 (dt of zero) or of zero (a step long enough to kill
    // the impulse outright) leaves nothing to invert.
    if (!(travelPerUnitSpeed > 1e-9)) return 0.0;
    return distance / travelPerUnitSpeed;
}

/// A flower that is no longer standing (isStanding). Every caller has
/// already asked isAlive, so for them this is exactly "marked Dead, or out of
/// health".
/// Check the player is down.
/// Time O(1), space O(1).
bool playerIsDown(World& world, Entity player) {
    return !isStanding(world, player);
}

/// Two bodies of one person: a splitter's halves share a connection. Combat's
/// oneConnection, for the one question this system asks of it -- whether a
/// crown's wearer is lending to itself. A bot's connection is 0 and two bots
/// are two people.
/// Check one connection.
/// Time O(1), space O(1).
bool oneConnection(World& world, Entity a, Entity b) {
    const PlayerAccount* first = world.tryGet<PlayerAccount>(a);
    const PlayerAccount* second = world.tryGet<PlayerAccount>(b);
    return first != nullptr && second != nullptr && first->connection != 0 &&
           first->connection == second->connection;
}

/// A live petal's stats, with the reload a mimic's copy pays in place of its
/// own tier's.
/// Get the instance stats.
/// Time O(1), space O(1).
PetalStats instanceStats(const ContentRegistry& registry, const PetalInstance& instance) {
    return equippedPetalStats(registry,
                              EquippedPetal{instance.configIndex, instance.rarity,
                                            instance.mimicked ? instance.reloadRarity : instance.rarity,
                                            instance.scaling});
}

} // namespace

// Get the live moon slot.
// Time O(items * bytes), space O(bytes).
int liveMoonSlotOf(const ContentRegistry& registry, const Loadout& loadout) {
    return bestCopySlot(registry.petalIndex(kMoonPetalId),
                        // Look up the petal equipped in this slot.
                        // Callback time O(items * bytes), space O(bytes).
                        [&](int i) { return equippedPetal(registry, loadout, i); });
}

// Get the champion crown tier.
// Time O(items * bytes), space O(bytes).
bool championCrownTier(const ContentRegistry& registry, const Loadout& loadout, Rarity& tier) {
    bool worn = false;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        // Resolved, so a mimic beside a crown is a crown at the mimic's tier.
        const EquippedPetal slot = equippedPetal(registry, loadout, i);
        if (slot.empty() || !petalLendsBasic(registry.petal(slot.configIndex))) continue;
        if (!worn || rarityIndex(slot.rarity) > rarityIndex(tier)) tier = slot.rarity;
        worn = true;
    }
    return worn;
}

// ---------------------------------------------------------------------------
// Tick
// ---------------------------------------------------------------------------

// Update equipped petals and their effects.
// Time O(players + entities * items + T), space O(players + entities + S) (amortized).
void PetalSystem::run(World& world, const ContentRegistry& registry, double nowMillis, double dt,
                      CommandBuffer& commands, const Terrain* terrain, EventQueue* events) {
    bindTo(world);
    events_ = events;
    terrain_ = terrain;
    paceClock_.advance();
    // A snapshot of handles, not a live query: everything this system does --
    // spawning a petal, breaking one, firing a volley -- is structural, and
    // none of it may happen while a query holds column pointers. Taking the
    // snapshot first is what makes the direct create/destroy calls below legal,
    // and is why the phase's CommandBuffer goes unused here.
    (void)commands;
    players_->collect(playerList_);
    // A ring-wearing NPC goes through every step below as a flower does. Its
    // Health never moves (an NPC's pool is fixed), so it is never "down".
    ringNpcs_->collect(ringNpcList_);
    playerList_.insert(playerList_.end(), ringNpcList_.begin(), ringNpcList_.end());
    // Once for the tick, before any petal is placed: every player's ring reads
    // the same set of mob positions, as the reference's does.
    rebuildAttractionGrid(world);
    gatherCrownLenders(world, registry);

    for (const Entity player : playerList_) {
        if (!world.isAlive(player)) continue;
        // Per-player, and never carried between two of them: a scripted effect
        // queued for one flower must not fire out of the next one's ring.
        pendingSpawns_.clear();
        pendingBreaks_.clear();
        // Served standing, underground or down alike: it is a plain clock.
        if (PlayerVisuals* visuals = world.tryGet<PlayerVisuals>(player);
            visuals != nullptr && visuals->corruptionHarmless &&
            nowMillis >= visuals->corruptionHarmlessUntilMillis) {
            visuals->corruptionHarmless = false;
        }
        if (playerIsDown(world, player)) {
            clearRing(world, player);
            // A corpse is not underground: it comes back up with the flower.
            if (Afflictions* afflictions = world.tryGet<Afflictions>(player)) {
                afflictions->burrowed = false;
            }
            // The bank dies with the flower. It is armour a standing flower
            // accumulated, not a possession like the loadout, and carrying it
            // through the death card would hand a respawn ten free hits'
            // worth of it at the moment it is most protected anyway.
            if (ArmorStackState* armor = world.tryGet<ArmorStackState>(player)) {
                *armor = ArmorStackState{};
            }
            // So are a totem's stacks: a respawn has killed nothing yet.
            if (PetalSlotState* state = world.tryGet<PetalSlotState>(player)) {
                state->killHealStacks.clear();
            }
            continue;
        }
        // Before the slot pass, because retiring a pet puts the petal that
        // hatched it back on cooldown and the slot pass is what serves that.
        // Back up once the shovel's time is out -- its last stretch held, as
        // every tick of it was, up to the instant it ended.
        if (Afflictions* afflictions = world.tryGet<Afflictions>(player);
            afflictions != nullptr && afflictions->burrowed &&
            nowMillis >= afflictions->burrowedUntilMillis) {
            holdReloads(world, player, afflictions->burrowedUntilMillis);
            afflictions->burrowed = false;
        }
        if (CombatSystem::burrowed(world, player)) {
            // Underground (a popped shovel): the whole ring goes, pets and
            // all, and comes back when the flower does. Nothing on the bar
            // reloads meanwhile, the shovel that was popped included: every
            // reload is held where it stood, first, so a slot charged below
            // (the shovel's own) starts held.
            holdReloads(world, player, nowMillis);
            // Once, on the first tick down: reconcileSlots first, so the
            // shovel spent last tick is charged its reload, then the field is
            // cleared as a corpse's is -- every other slot keeps its state and
            // is back out the tick the flower surfaces. Nothing else on the
            // ring runs meanwhile.
            if (const Loadout* loadout = world.tryGet<Loadout>(player);
                loadout != nullptr && !loadout->spawned.empty()) {
                reconcileSlots(world, registry, player, nowMillis);
                clearRing(world, player);
            }
            const Aggregate aggregate = recomputeModifiers(world, registry, player);
            applyPassiveHeal(world, player, aggregate, nowMillis, dt);
            updateManaPool(world, player, aggregate, dt);
            continue;
        }
        retireDistantPets(world, registry, player, nowMillis);
        expireTimedPets(world, player, nowMillis);
        runPetBroods(world, registry, player, nowMillis);
        carryLoosePetalsAcrossRealms(world, player);
        reconcileSlots(world, registry, player, nowMillis);
        serveLentPetal(world, registry, player, nowMillis);
        const Aggregate aggregate = recomputeModifiers(world, registry, player);
        tickArmorStacks(world, player, aggregate, dt);
        applyPassiveHeal(world, player, aggregate, nowMillis, dt);
        updateManaPool(world, player, aggregate, dt);
        applyRaindropAura(world, registry, player, world.get<PetalSlotState>(player), aggregate,
                          nowMillis);
        strikeWornLightning(world, registry, player, nowMillis);
        strikeMagicEye(world, registry, player, nowMillis);
        updateRing(world, player, aggregate, dt);
        placePetals(world, registry, player, aggregate, nowMillis, dt, terrain);
        runActions(world, registry, player, nowMillis, dt);
        updateCorruptionBeetles(world, registry, player);
        dischargeCapacitors(world, registry, player, dt);
        // Last, so a battery that goes flat is taken off the ring AFTER this
        // tick's placement rather than being flown to an orbit point it is
        // about to be reaped from.
        strikeBatteries(world, registry, player, nowMillis);
        retireSpentNazars(world, registry, player, nowMillis);
    }
    placeBrambles(world);

    // Not left dangling between ticks, for the reason CombatSystem states: the
    // queue is cleared once the snapshot has carried it, and a stray strike
    // from a later system or a test must not write into it afterwards.
    events_ = nullptr;
    terrain_ = nullptr;
}

// Combine the modifiers.
// Time O(entities + players + T), space O(players + S) (including recomputeModifiers()).
void PetalSystem::foldModifiers(World& world, const ContentRegistry& registry) {
    bindTo(world);
    players_->collect(playerList_);
    for (const Entity player : playerList_) {
        // A corpse keeps the modifiers it died with: run() clears its ring
        // rather than recomputing, and respawn re-folds from the live loadout.
        if (!world.isAlive(player) || playerIsDown(world, player)) continue;
        recomputeModifiers(world, registry, player);
    }
}

// Bind to the requested address.
// Time O(1), space O(1).
void PetalSystem::bindTo(World& world) {
    // A Query caches archetype indices, and those belong to one world. A test
    // that reuses the system across worlds must not inherit the old cache.
    if (bound_ == &world && players_) return;
    bound_ = &world;
    players_ = std::make_unique<Query<PlayerTag, Transform, Loadout, PetalRing>>(world);
    brambles_ = std::make_unique<Query<BrambleLatch, Transform>>(world);
    brambles_->without<Dead>();
    ringNpcs_ = std::make_unique<Query<NpcTag, Transform, Loadout, PetalRing>>(world);
    mobs_ = std::make_unique<Query<MobTag, Transform, Body>>(world);
    // Pets are excluded at the source rather than at each call site: no strike,
    // blast or contact trigger in the reference ever sees a summon, because the
    // grid it queries does not file them. Nor an intangible mob, which
    // nothing may touch: a petal bending toward one would chase a ghost.
    mobs_->without<Dead, Pet, Intangible>();
    npcs_ = std::make_unique<Query<NpcTag, Transform, Body, Faction>>(world);
}

// Rebuild the attraction grid.
// Time O(mobs + entities + T), space O(S).
void PetalSystem::rebuildAttractionGrid(World& world) {
    bindTo(world);
    attractionGrid_.clear();
    // Filed under the mob's own radius, so a boss whose edge reaches a petal
    // is a candidate for it even though its centre is cells away.
    // Add the mob to the spatial grid.
    // Callback time O(cells + newSlots), space O(S) (including insert()).
    mobs_->each([&](Entity mob, MobTag&, Transform& transform, Body& body) {
        attractionGrid_.insert(mob, transform.realm, transform.position, body.radius);
    });
    // A hostile NPC reaches for petals like the mob it is built from. The
    // players' own NPCs stay out: a petal bending toward the oracle would be
    // reaching for something it can never hit.
    // Add the NPC to the spatial grid.
    // Callback time O(cells + newSlots), space O(S) (including insert()).
    npcs_->each([&](Entity npc, NpcTag&, Transform& transform, Body& body, Faction& faction) {
        if (faction.team == Team::Players) return;
        attractionGrid_.insert(npc, transform.realm, transform.position, body.radius);
    });
}

// Get the attractor.
// Time O(candidates + cells + entries), space O(hits).
Entity PetalSystem::attractor(World& world, Vec2 orbit, Realm realm, double radius, Entity holding) {
    if (!(radius > 0.0)) return NULL_ENTITY;
    attractionGrid_.query(realm, orbit, radius, attractionCandidates_);

    Entity nearest = NULL_ENTITY;
    double nearestClear = radius;
    for (const Entity mob : attractionCandidates_) {
        // The grid is last tick's; a mob an earlier petal killed is still in it.
        if (!world.isAlive(mob) || world.has<Dead>(mob)) continue;
        const Transform* transform = world.tryGet<Transform>(mob);
        const Body* body = world.tryGet<Body>(mob);
        if (transform == nullptr || body == nullptr) continue;
        // Off the BODY's edge -- the circle the hit test uses, per-spawn size
        // jitter and all.
        const double edge = body->radius > 0.0 ? body->radius : kMobBaseRadius;
        const double clear = (transform->position - orbit).length() - edge;
        if (clear >= radius) continue;
        if (mob == holding) return mob;
        if (clear < nearestClear) {
            nearest = mob;
            nearestClear = clear;
        }
    }
    return nearest;
}

// ---------------------------------------------------------------------------
// Slots: spawning, breaking, reloading
// ---------------------------------------------------------------------------

// Capture the ring.
// Time O(entities + entries), space O(1) (amortized).
std::vector<cluster::RingSlot> PetalSystem::captureRing(World& world, const ContentRegistry& registry,
                                                        Entity player, double nowMillis) {
    std::vector<cluster::RingSlot> ring;
    const Loadout* worn = world.tryGet<Loadout>(player);
    const PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    if (worn == nullptr || state == nullptr) return ring;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const LoadoutSlot& slot = worn->slots[static_cast<std::size_t>(i)];
        const PetalSlotState::Slot& held = state->slots[static_cast<std::size_t>(i)];
        cluster::RingSlot carried;
        carried.petal = slot.configIndex;
        carried.rarity = static_cast<std::uint8_t>(slot.rarity);
        carried.broken = slot.broken;
        carried.reloadLeft = std::max(0.0, slot.reloadReadyAtMillis - nowMillis);
        carried.gamblingRoll = held.gamblingRoll;
        carried.terminalForm = slot.terminalForm;
        carried.terminalDeployed = held.terminalDeployed;
        // The pool as the last fold left it, less what has landed since: the
        // instances hold the newer figure.
        double taken = 0.0;
        if (!held.independent && held.populated && !slot.broken) {
            for (const Entity petal : worn->spawned) {
                const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
                if (instance == nullptr || instance->slot != i) continue;
                taken += std::max(0.0, held.syncedHealth - instanceHealth(world, petal));
            }
        }
        carried.health =
            held.poolMax > 0.0 ? clamp((held.poolHealth - taken) / held.poolMax, 0.0, 1.0) : 1.0;
        if (held.independent) {
            for (const double ready : held.instanceReadyAtMillis) {
                carried.grainsLeft.push_back(static_cast<float>(std::max(0.0, ready - nowMillis)));
            }
        }
        ring.push_back(std::move(carried));
    }
    (void)registry;
    return ring;
}

// Restore the ring.
// Time O(slots * entries + T), space O(S) (including reconcileSlots() and equippedPetal()).
void PetalSystem::restoreRing(World& world, const ContentRegistry& registry, Entity player,
                              const std::vector<cluster::RingSlot>& ring, double nowMillis) {
    bindTo(world);
    // Build the right pool and clump timers before restoring their values.
    if (Loadout* loadout = world.tryGet<Loadout>(player)) {
        for (std::size_t i = 0; i < ring.size() && i < kLoadoutActiveSlots; ++i) {
            const auto& carried = ring[i];
            auto& slot = loadout->slots[i];
            if (carried.terminalForm != kNoPetal && slot.configIndex == carried.petal &&
                static_cast<std::uint8_t>(slot.rarity) == carried.rarity &&
                registry.petal(slot.configIndex).id == kTerminalPetalId &&
                terminalCanBecome(registry, carried.terminalForm, slot.rarity, loadout->scaling))
                slot.terminalForm = carried.terminalForm;
        }
    }
    // Every slot built, each owing its whole reload; then the ones that came
    // across as they were.
    reconcileSlots(world, registry, player, nowMillis);
    Loadout* worn = world.tryGet<Loadout>(player);
    PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    if (worn == nullptr || state == nullptr) return;
    for (std::size_t i = 0; i < ring.size() && i < kLoadoutActiveSlots; ++i) {
        const cluster::RingSlot& carried = ring[i];
        LoadoutSlot& slot = worn->slots[i];
        PetalSlotState::Slot& held = state->slots[i];
        if (slot.empty() || slot.configIndex != carried.petal || slot.terminalForm != carried.terminalForm ||
            static_cast<std::uint8_t>(slot.rarity) != carried.rarity) {
            continue;
        }
        const EquippedPetal equipped = equippedPetal(registry, *worn, static_cast<int>(i));
        if (held.terminal) held.terminalDeployed = carried.terminalDeployed;
        const std::string& id = registry.petal(equipped.configIndex).id;
        if (validGamblingRoll(id, carried.gamblingRoll)) {
            held.gamblingRoll = carried.gamblingRoll;
            held.poolMax = std::round(held.poolMax * gamblingHealthScale(id, held.gamblingRoll));
        }
        if (held.independent) {
            for (std::size_t k = 0; k < held.instanceReadyAtMillis.size(); ++k) {
                const double left = k < carried.grainsLeft.size() ? carried.grainsLeft[k] : 0.0;
                // Pieces already out at transfer spawn on the first fold.
                // Preserve zero for those so Terminal sees no reload event.
                held.instanceReadyAtMillis[k] =
                    held.terminal && !carried.broken && left == 0 ? 0 : nowMillis + left;
            }
            continue;
        }
        slot.broken = carried.broken;
        slot.reloadReadyAtMillis = carried.broken ? nowMillis + carried.reloadLeft : 0.0;
        if (!carried.broken) {
            // Never to nothing: a slot that arrives standing arrives with a
            // petal on it, and the next hit takes it as it would have.
            held.poolHealth = std::max(held.poolMax * carried.health, std::min(held.poolMax, 0.01));
            held.syncedHealth = held.poolHealth;
        }
    }
}

// Clear the ring.
// Time O(slots + pets), space O(1).
void PetalSystem::clearRing(World& world, Entity player) {
    // The field only. A corpse's LOADOUT is left exactly as it was -- which
    // petal is in which slot, what health it had, how much of its reload is
    // still to run -- because that is all a downed flower is in the reference:
    // a player the ring pass steps over, not one whose slots are reset. It
    // matters because a corpse can be raised: a yggdrasil hands the flower back
    // the ring it went down with, rather than eight slots' worth of fresh
    // reload. A respawn pays those reloads regardless, because it arrives on a
    // brand new entity whose slot state has never seen a petal.
    if (Loadout* loadout = world.tryGet<Loadout>(player)) {
        for (const Entity petal : loadout->spawned)
            removePetal(world, petal);
        loadout->spawned.clear();
    }
    if (PetalSlotState* state = world.tryGet<PetalSlotState>(player)) {
        for (PetalSlotState::Slot& slot : state->slots) {
            recallPets(world, slot);
            // Not "these petals were just destroyed": an empty ring on the tick
            // after a revive would otherwise charge every missing instance to
            // the shared pool and break the whole loadout at once.
            slot.populated = false;
            // The bar's number goes with the ring. A corpse is stepped over by
            // reconcileSlots, so whatever it was holding would otherwise FREEZE
            // on the death card -- and a sponge's stored damage on a body that
            // will never repay it is a number about nothing. A revive
            // republishes it on the next tick from the state it kept.
            slot.counter = -1;
        }
        // The flower may come back somewhere else entirely, and the ring is
        // laid out from where it was LAST tick: keeping the corpse's centre
        // would fly the ring in from the place it went down.
        state->ringCentreValid = false;
        // A loan is a standing flower's. Its petal went with the ring above;
        // one made to the flower once it is up again starts from scratch,
        // reload and all.
        state->lent = PetalSlotState::Lent{};
    }
}

// Hold the reloads.
// Time O(slots * entities), space O(1).
void PetalSystem::holdReloads(World& world, Entity player, double uptoMillis) {
    Afflictions* afflictions = world.tryGet<Afflictions>(player);
    if (afflictions == nullptr) return;
    const double from = afflictions->reloadsHeldAtMillis;
    if (uptoMillis <= from) return;
    afflictions->reloadsHeldAtMillis = uptoMillis;
    const double held = uptoMillis - from;
    Loadout* loadout = world.tryGet<Loadout>(player);
    if (loadout == nullptr) return;
    PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    for (std::size_t i = 0; i < loadout->slots.size(); ++i) {
        LoadoutSlot& slot = loadout->slots[i];
        PetalSlotState::Slot* live = state != nullptr ? &state->slots[i] : nullptr;
        // Only a reload still running at the last hold: one already out is
        // not put back on a clock.
        if (slot.reloadReadyAtMillis > from) slot.reloadReadyAtMillis += held;
        if (live == nullptr) continue;
        for (double& ready : live->instanceReadyAtMillis) {
            if (ready > from) ready += held;
        }
    }
}

// Reconcile the slots.
// Time O(n + T), space O(n + S) (amortized).
void PetalSystem::reconcileSlots(World& world, const ContentRegistry& registry, Entity player,
                                 double nowMillis) {
    if (!world.has<Loadout>(player)) return;
    // ensure() can relocate the player, so it happens before any pointer into
    // its columns is taken. After this line nothing moves the player between
    // archetypes: a petal carries PetalTag and a player carries PlayerTag, so
    // no petal can ever land in the player's archetype and spawning or
    // destroying one cannot touch the columns held below.
    PetalSlotState& state = world.ensure<PetalSlotState>(player);
    Loadout& loadout = world.get<Loadout>(player);
    const Realm realm = world.get<Transform>(player).realm;
    // Resolve all Terminals before reading any bar-wide effects or Mimics.
    // A form lasts through its cooldown. When it expires the new form has
    // already paid for this reload, unlike a freshly equipped Terminal.
    std::array<bool, kLoadoutActiveSlots> terminalReload{};
    for (std::size_t i = 0; i < loadout.slots.size(); ++i) {
        LoadoutSlot& slot = loadout.slots[i];
        if (!slot.empty() && !registry.petalAllowedIn(slot.configIndex, realm)) slot = {};
        if (i >= kLoadoutActiveSlots || slot.empty() ||
            registry.petal(slot.configIndex).id != kTerminalPetalId) {
            slot.terminalForm = kNoPetal;
            continue;
        }
        const auto& held = state.slots[i];
        if (slot.terminalForm != kNoPetal && held.terminalDeployed) {
            terminalReload[i] = slot.broken && nowMillis >= slot.reloadReadyAtMillis;
            if (held.independent) {
                // A cluster is one Terminal. The first returning piece changes
                // the whole form, including any pieces still on the ring.
                terminalReload[i] = std::any_of(held.instanceReadyAtMillis.begin(),
                                                held.instanceReadyAtMillis.end(), [&](double due) {
                                                    return due > 0 && nowMillis >= due;
                                                });
            }
        }
        if (slot.terminalForm == kNoPetal || terminalReload[i])
            slot.terminalForm = rollTerminal(registry, slot, loadout.scaling, rng_);
    }
    const PlayerSkillTree* tree = world.tryGet<PlayerSkillTree>(player);
    const bool undead = world.has<Undead>(player);
    const double petalHealthScale = tree ? tree->skills.healthScale(SkillId::PetalHealth) : 1.0;
    const ReloadScale reloadScale = reloadScaleOf(world, registry, player);
    const SkillSet* skills = tree ? &tree->skills : nullptr;

    // What every sponge on the bar is still holding. One figure for the whole
    // flower, because the stored hits are the FLOWER's -- combat defers a hit
    // against the player, not against the petal that earned the deferral --
    // so two sponges print the same number rather than a share each.
    double storedSpongeDamage = 0.0;
    if (const SpongeDamageState* sponge = world.tryGet<SpongeDamageState>(player)) {
        for (const SpongeDamageEffect& effect : sponge->effects) {
            storedSpongeDamage += std::max(0.0, effect.remainingDamage);
        }
    }

    // And what a root has banked, on the same footing and for the same reason:
    // the stacks are the flower's, so two roots print one figure rather than
    // half of it each.
    double bankedArmorStacks = 0.0;
    if (const ArmorStackState* armor = world.tryGet<ArmorStackState>(player)) {
        bankedArmorStacks = armor->stacks;
    }

    // And how many kills a totem is still healing for, by the test the heal
    // itself applies (applyPassiveHeal), so the number and the healing agree.
    double activeKillHeals = 0.0;
    for (const double until : state.killHealStacks) {
        if (until > nowMillis) activeKillHeals += 1.0;
    }

    // The moon does not stack: one slot's comes out, and every other moon on
    // the bar is built holding nothing.
    const int moonSlot = liveMoonSlotOf(registry, loadout);

    // Bucket the live petals by slot, dropping the handles the world has
    // already reaped and the ones combat killed this tick. Both count as
    // instances lost, which the health fold below charges to the pool.
    for (auto& bucket : bySlot_)
        bucket.clear();
    std::size_t kept = 0;
    for (const Entity petal : loadout.spawned) {
        const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        if (!instance) continue;
        // Keep a just-killed independent instance in its slot bucket for one
        // fold so its sub-index can start the correct per-instance reload.
        // It is omitted from spawned immediately, because the ring/combat must
        // already treat it as gone.
        if (instance->slot < kLoadoutSlots) bySlot_[instance->slot].push_back(petal);
        if (world.has<Dead>(petal)) continue;
        loadout.spawned[kept++] = petal;
    }
    loadout.spawned.resize(kept);

    // Only the primary row is equipped. Slots 10..19 are the storage the bar's
    // second row shows: they hold a petal, they never spawn one.
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const auto index = static_cast<std::size_t>(i);
        const auto slotId = static_cast<std::uint8_t>(i);
        LoadoutSlot& slot = loadout.slots[index];
        PetalSlotState::Slot& slotState = state.slots[index];
        std::vector<Entity>& live = bySlot_[index];

        if (slot.empty()) {
            if (slotState.configIndex != kNoPetal) {
                destroySlotPetals(world, loadout, slotId);
                recallPets(world, slotState);
                slotState = PetalSlotState::Slot{};
                slot.broken = false;
                slot.reloadReadyAtMillis = 0;
                live.clear();
            }
            continue;
        }

        // What the slot really fields: itself, or for a mimic the petal to its
        // left at the mimic's tier and the left slot's reload. Everything below
        // -- the pool, the count, the reload, the spawned instances -- is sized
        // from this rather than from what the bar shows.
        const EquippedPetal equipped = equippedPetal(registry, loadout, i);
        const PetalConfig& config = registry.petal(equipped.configIndex);
        PetalStats stats = equippedPetalStats(registry, equipped);
        // The Petal Health talent is folded in HERE, before the pool is sized,
        // rather than at each of the four places a pool figure is written. A
        // petal's health reaches the field through poolMax, poolHealth,
        // syncedHealth and spawnHealth; scaling one of them and not the rest is
        // how a talent turns into a petal that reloads to more than its own max.
        //
        // Rounded, as the reference rounds it at every one of the three places
        // it recomputes a petal's max. Left fractional, a pool that lands just
        // above an integer survives the exact run of hits that empties it: a
        // rare stinger under the epic talent would hold 24.3 rather than 24,
        // and survive the fourth 6-damage hit that ought to break it.
        stats.health = std::round(stats.health * petalHealthScale);
        // A moon that is not the live one is a slot of zero copies: it serves
        // its equip reload like any other, then holds nothing. Counted rather
        // than skipped, so that the count changing -- the live moon taken off,
        // a better one put on -- rebuilds the slot through the one path that
        // already knows how, full reload included.
        //
        // A petal its flower's Undead switches off (a splitter while the
        // bandage is running, petalDisabledWhileUndead) is the same: zero
        // copies, for the same reasons.
        // And so is a copy past its petal's build limit.
        const bool heldBack = (undead && petalDisabledWhileUndead(config)) ||
                              petalPastLimit(registry, loadout, i);
        const int count = (petalAnchorsRing(config) && i != moonSlot) || heldBack
                              ? 0
                              : petalCopies(std::max(0, stats.count), skills);
        const double reload = reloadMillisFor(stats, reloadScale);

        const bool terminal = slot.terminalForm != kNoPetal;
        if (slotState.terminal != terminal || slotState.configIndex != equipped.configIndex ||
            slotState.rarity != equipped.rarity ||
            slotState.reloadRarity != equipped.reloadRarity || slotState.count != count) {
            destroySlotPetals(world, loadout, slotId);
            recallPets(world, slotState);
            live.clear();
            slotState = PetalSlotState::Slot{};
            slotState.terminal = terminal;
            slotState.configIndex = equipped.configIndex;
            slotState.rarity = equipped.rarity;
            slotState.reloadRarity = equipped.reloadRarity;
            slotState.count = count;
            // `clumped` alone is enough: a four-grain clump of sand is four
            // petals that break and reload one at a time, not one health bar
            // shared four ways. `independentHealth` is the second, rarer way
            // the same thing is declared (light, whose grains orbit apart).
            // `perPieceStats` is the third: its health is one piece's, so a
            // pool shared by the cluster would be the wrong size.
            slotState.independent =
                (config.independentHealth || config.clumped || config.perPieceStats) && count > 1;
            slotState.poolMax = stats.health;
            slotState.poolHealth = stats.health;
            slotState.syncedHealth = stats.health;
            // A petal serves its full reload BEFORE it appears, every time the
            // slot's contents change. The reference puts a newly equipped petal
            // on cooldown at the moment it is equipped, and rebuilds a saved
            // loadout the same way -- so a ring is never handed back whole: it
            // fills in one slot at a time, on login as well as on a swap. The
            // free reload this used to grant was also a way to dodge one, by
            // dragging a spare into the slot of a petal that had just broken.
            //
            // A clump too, each grain on its own timer. The reference builds a
            // clump's per-instance cooldowns EMPTY, so sand and light came back
            // the instant they were swapped onto the bar; the user asked for
            // swaps to reload (2026-10-04), so this deliberately departs from
            // it. The slot-level flag stays down: for a clump it is derived
            // from the grains further on.
            const double readyAt = terminalReload[index] ? nowMillis : nowMillis + reload;
            slotState.instanceReadyAtMillis.assign(static_cast<std::size_t>(count),
                                                   slotState.independent ? readyAt : 0.0);
            slot.broken = !slotState.independent;
            slot.reloadReadyAtMillis = slot.broken ? readyAt : 0.0;
        }

        // Pure modifiers and emitters have no health pool at all, so neither
        // break path below applies to them. An equip reload still has to run
        // out, though -- the reference puts the slot on cooldown whether or not
        // the petal has health -- so the flag is left for the expiry to clear.
        const bool hasPool = stats.breakable && count > 0;
        // A mirror phases through ordinary mob contact like glass, but combat
        // still spends it after a reflection. With no health pool there is no
        // damage to fold: observe the lost/Dead instance itself, including one
        // already removed by the end-of-tick reaper, and pay the same reload.
        if (!stats.breakable && config.projectileReflection.present && count > 0 &&
            !slotState.independent && !slot.broken && slotState.populated &&
            (static_cast<int>(live.size()) < count ||
             std::any_of(live.begin(), live.end(),
                         // Check whether the entry matches.
                         // Callback time O(1), space O(1).
                         [&](Entity petal) { return world.has<Dead>(petal); }))) {
            for (const Entity petal : live) {
                if (world.has<Dead>(petal)) removePetal(world, petal);
            }
            destroySlotPetals(world, loadout, slotId);
            live.clear();
            slotState.populated = false;
            slot.broken = true;
            slot.reloadReadyAtMillis = nowMillis + reload;
        }
        if (hasPool && slotState.independent) {
            // Each instance owns its health: the ones at zero go, alone, and
            // start their own timer. The slot as a whole only reads as broken
            // when nothing of it is left on the field.
            std::size_t survivors = 0;
            for (const Entity petal : live) {
                if (instanceHealth(world, petal) > 0.0) {
                    live[survivors++] = petal;
                    continue;
                }
                const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
                if (instance && instance->subIndex < slotState.instanceReadyAtMillis.size()) {
                    slotState.instanceReadyAtMillis[instance->subIndex] = nowMillis + reload;
                }
                queueBreakBehaviour(world, registry, petal);
                removePetal(world, petal);
            }
            live.resize(survivors);
        } else if (hasPool && !slot.broken && slotState.populated) {
            // Fold the cluster's damage back into the shared pool. Every
            // instance was left holding syncedHealth at the end of the last
            // tick, so whatever is missing from one now is damage combat dealt.
            double taken = 0;
            for (const Entity petal : live) {
                taken += std::max(0.0, slotState.syncedHealth - instanceHealth(world, petal));
            }
            const int missing = count - static_cast<int>(live.size());
            if (missing > 0) taken += slotState.syncedHealth * missing;
            slotState.poolHealth -= taken;

            if (slotState.poolHealth <= 0.0) {
                slotState.poolHealth = 0;
                // Once for the SLOT, not once per grain: the reference puts the
                // whole slot on cooldown the moment its first instance breaks,
                // and every later instance in the same pass reads as already
                // reloading and runs nothing.
                if (!live.empty()) queueBreakBehaviour(world, registry, live.front());
                for (const Entity petal : live) {
                    if (world.isAlive(petal) && world.has<Dead>(petal)) removePetal(world, petal);
                }
                destroySlotPetals(world, loadout, slotId);
                live.clear();
                // The summons stay. An egg can break in combat while its pet is
                // still fighting, and the reference recalls a squad only when
                // the slot's petal actually CHANGES -- its reload then finds
                // the pet still out and hatches nothing. Recalling here deleted
                // a player's pet the instant something killed the egg.
                slotState.populated = false;
                slot.broken = true;
                slot.reloadReadyAtMillis = nowMillis + reload;
            }
        }

        // A petal with a mana price comes back only once it is paid, and
        // the slot waits broken until then rather than coming back empty:
        // the fold above would charge an absent instance as a full loss and
        // break it again on the next tick.
        if (slot.broken && !slotState.independent && nowMillis >= slot.reloadReadyAtMillis &&
            spendMana(world, player, stats.requiredMana)) {
            if (petalRollsOnReload(config.id)) {
                slotState.gamblingRoll =
                    static_cast<std::uint8_t>(rng_.below(config.id == "domino" ? 49 : 4));
                slotState.poolMax =
                    std::round(stats.health * gamblingHealthScale(config.id, slotState.gamblingRoll));
            }
            slot.broken = false;
            slot.reloadReadyAtMillis = 0;
            slotState.poolHealth = slotState.poolMax;
            slotState.syncedHealth = slotState.poolMax;
        }

        // Which cluster members are on the field. count is capped at 64 by the
        // config loader, so one word is enough and the loop below stays linear.
        std::uint64_t present = 0;
        for (const Entity petal : live) {
            const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
            if (instance && instance->subIndex < 64) present |= 1ull << instance->subIndex;
        }

        // A grain can leave the field without the fold above ever seeing it
        // go. Combat marks the petal it kills Dead, as do the actions that
        // spend one -- a heal delivered, a web laid, a bomb gone off -- and the
        // reaper destroys it at the end of that same tick, so by this pass its
        // handle names nothing and the grain is simply absent. The shared pool
        // already charges an absent instance as a full loss (`missing`,
        // above); an independent slot has to as well, or the grain reads as
        // never having broken and is respawned just below with no reload at
        // all -- a clump that came back faster than one petal of the same kind.
        //
        // A grain on the field holds a ready time of zero. One that broke in
        // view of the fold already holds its deadline and is left alone.
        if (slotState.independent && slotState.populated) {
            for (int k = 0; k < count && k < 64; ++k) {
                if ((present & (1ull << k)) != 0) continue;
                double& ready = slotState.instanceReadyAtMillis[static_cast<std::size_t>(k)];
                if (ready <= 0.0) ready = nowMillis + reload;
            }
        }

        const double spawnHealth =
            stats.breakable ? (slotState.independent ? stats.health : slotState.poolHealth) : 0.0;
        for (int k = 0; k < count && k < 64; ++k) {
            if ((present & (1ull << k)) != 0) continue;
            // Gated on the cooldown, not on whether the petal can break: an
            // unbreakable petal cannot have been destroyed, but it can have
            // been equipped a moment ago and still owe its reload.
            if (slotState.independent) {
                const double ready = slotState.instanceReadyAtMillis[static_cast<std::size_t>(k)];
                // Read before the slot has ever populated as well: that is
                // exactly when an equip reload is owed.
                if (nowMillis < ready) continue;
                // Each grain is its own reload and its own payment. One that
                // is due and cannot be paid for keeps its lapsed deadline, so
                // it returns the moment the pool can cover it.
                if (!canAffordMana(world, player, stats.requiredMana)) continue;
            } else if (slot.broken) {
                continue;
            }
            const Entity petal = spawnPetal(
                world, player, loadout, slotId, static_cast<std::uint8_t>(k),
                static_cast<std::uint8_t>(count), config, stats, equipped, spawnHealth, nowMillis);
            if (petal == NULL_ENTITY) continue;
            // Paid once the grain exists, never before it.
            if (slotState.independent) spendMana(world, player, stats.requiredMana);
            live.push_back(petal);
            present |= 1ull << k;
            if (slotState.independent) {
                slotState.instanceReadyAtMillis[static_cast<std::size_t>(k)] = 0.0;
            }
        }
        // Sticky: once a slot has actually put petals on the field, an empty
        // ring means "they are all down", never "they have not spawned yet".
        // Only a rebuild or a shared-pool break clears it.
        if (!live.empty()) slotState.populated = true;
        if (terminal && !live.empty()) slotState.terminalDeployed = true;

        if (stats.breakable && count > 0 && slotState.independent) {
            // Derived, not stored: the slot is on cooldown exactly while none
            // of its instances are out, and it comes back with the first one.
            int alive = 0;
            double earliest = 0;
            for (int k = 0; k < count && k < 64; ++k) {
                if ((present & (1ull << k)) != 0) {
                    ++alive;
                    continue;
                }
                const double ready = slotState.instanceReadyAtMillis[static_cast<std::size_t>(k)];
                if (earliest == 0 || ready < earliest) earliest = ready;
            }
            slot.broken = alive == 0;
            slot.reloadReadyAtMillis = slot.broken ? earliest : 0;
        }

        // Mirror the pool onto every instance so combat can damage whichever
        // grain it reaches and the fold above still adds up to one health bar.
        if (stats.breakable && !slotState.independent && !slot.broken) {
            slotState.syncedHealth = slotState.poolHealth;
            for (const Entity petal : live) {
                if (Health* health = world.tryGet<Health>(petal)) {
                    health->max = slotState.poolMax;
                    health->current = slotState.poolHealth;
                }
            }
        }

        // Last, so it reads the pool this tick's damage has already been folded
        // into and the instances this tick's respawns have already put back.
        slotState.healthFraction = slotHealthFraction(world, slotState, stats, count, live);

        // The bar's number for this slot. Four petals have one: a sponge
        // prints what it absorbed and has yet to pay back, a root how many
        // armour stacks are in hand, a totem how many kills it is healing for,
        // a crown how many of its Basics are out. All but the crown are asked
        // of the STATS rather than of the petal's id, so a petal that grows
        // one of those behaviours in petals.json grows the number with it.
        //
        // Reported even while the body is broken: a sponge's stored hits go on
        // draining whether or not the sponge survived taking them, and a root
        // banks on the flower's timer rather than on its petal being out. A
        // number that vanished at the moment it mattered most would read as
        // the effect having been cancelled.
        if (stats.spongeDamageDurationMillis > 0.0)
            slotState.counter = storedSpongeDamage;
        else if (stats.armorPerStack > 0.0)
            slotState.counter = bankedArmorStacks;
        else if (stats.killHealPerSecond > 0.0)
            slotState.counter = activeKillHeals;
        else if (petalLendsBasic(config))
            slotState.counter = crownLoansOutOf(player);
        else if (validGamblingRoll(config.id, slotState.gamblingRoll) && !slot.broken)
            slotState.counter = gamblingDamageScale(config.id, slotState.gamblingRoll);
        else
            slotState.counter = -1.0;
    }

    // Instances destroyed above are still named by the loadout's list. Dropping
    // them here keeps the invariant that everything in `spawned` is a live
    // petal, which placement and the action pass both rely on this same tick.
    kept = 0;
    for (const Entity petal : loadout.spawned) {
        if (!world.isAlive(petal)) continue;
        loadout.spawned[kept++] = petal;
    }
    loadout.spawned.resize(kept);
}

// Gather the crown lenders.
// Time O(n^3), space O(items + offers + bytes) (amortized).
void PetalSystem::gatherCrownLenders(World& world, const ContentRegistry& registry) {
    // Flowers on both ends. A ring-wearing NPC lends nothing and is lent
    // nothing: florr's crown gives to "flowers around you".
    crownWearers_.clear();
    int people = 0;
    for (const Entity player : playerList_) {
        if (!world.isAlive(player) || !world.has<PlayerTag>(player)) continue;
        if (playerIsDown(world, player)) continue;
        const Loadout* loadout = world.tryGet<Loadout>(player);
        Rarity tier = Rarity::Common;
        if (loadout == nullptr || !championCrownTier(registry, *loadout, tier)) continue;
        // A splitter's halves are one person, with one allowance between them.
        int person = people;
        for (const CrownWearer& earlier : crownWearers_) {
            if (oneConnection(world, earlier.entity, player)) {
                person = earlier.person;
                break;
            }
        }
        if (person == people) ++people;
        crownWearers_.push_back({player, tier, person});
    }
    crownLoansOut_.assign(static_cast<std::size_t>(people), 0);
    crownLoansMade_.assign(static_cast<std::size_t>(people), 0);
    // Get the wearer index.
    // Callback time O(width), space O(1).
    const auto wearerIndex = [&](Entity entity) {
        for (std::size_t w = 0; w < crownWearers_.size(); ++w) {
            if (crownWearers_[w].entity == entity) return static_cast<int>(w);
        }
        return -1;
    };

    crownOffers_.clear();
    const double reachSq = kCrownLendRadius * kCrownLendRadius;
    for (const Entity player : playerList_) {
        if (!world.isAlive(player) || !world.has<PlayerTag>(player)) continue;
        // Last tick's loan, read before it is wiped for this tick's.
        Entity holding = NULL_ENTITY;
        if (PetalSlotState* state = world.tryGet<PetalSlotState>(player)) {
            const PetalSlotState::Lent& lent = state->lent;
            if (lent.active) holding = lent.lender;
            // The counter: a lent Basic standing on the field now, entered
            // under the person whose crown lent it.
            const int lender = wearerIndex(lent.lender);
            if (lender >= 0 && lent.petal != NULL_ENTITY && world.isAlive(lent.petal) &&
                !world.has<Dead>(lent.petal)) {
                ++crownLoansOut_[static_cast<std::size_t>(crownWearers_[lender].person)];
            }
            state->lent.lender = NULL_ENTITY;
        }
        if (crownWearers_.empty() || playerIsDown(world, player)) continue;

        const Transform& at = world.get<Transform>(player);
        const std::size_t first = crownOffers_.size();
        for (std::size_t w = 0; w < crownWearers_.size(); ++w) {
            const Entity wearer = crownWearers_[w].entity;
            const bool self = wearer == player;
            if (!self && oneConnection(world, wearer, player)) continue;
            const Transform& from = world.get<Transform>(wearer);
            if (from.realm != at.realm) continue;
            const double gapSq = self ? 0.0 : distanceSq(from.position, at.position);
            // The edge of the reach counts.
            if (gapSq > reachSq) continue;
            // A wearer's own crown lends to it before anyone else.
            crownOffers_.push_back({player, w, self ? 0 : 2, gapSq});
        }
        // The nearest crown, the first found of equals, already lending to
        // this flower: it keeps the loan ahead of every newcomer, so a full
        // crown never trades a lent Basic back and forth between two flowers
        // at the edge of its count, each loan restarting the reload.
        std::size_t nearest = first;
        for (std::size_t o = first; o < crownOffers_.size(); ++o) {
            if (crownOffers_[o].gapSq < crownOffers_[nearest].gapSq) nearest = o;
        }
        if (nearest < crownOffers_.size() && crownOffers_[nearest].rank == 2 &&
            crownWearers_[crownOffers_[nearest].wearer].entity == holding) {
            crownOffers_[nearest].rank = 1;
        }
    }

    // Allotted in rank order, then nearest first. Stable, so of two pairings
    // equally near, the first found keeps the loan.
    std::stable_sort(crownOffers_.begin(), crownOffers_.end(),
                     // Compare crown offers by rank and gap squared.
                     // Callback time O(1), space O(1).
                     [](const CrownOffer& a, const CrownOffer& b) {
                         if (a.rank != b.rank) return a.rank < b.rank;
                         return a.gapSq < b.gapSq;
                     });
    for (const CrownOffer& offer : crownOffers_) {
        const CrownWearer& wearer = crownWearers_[offer.wearer];
        int& made = crownLoansMade_[static_cast<std::size_t>(wearer.person)];
        if (made >= kCrownMaxLoans) continue;
        if (const PetalSlotState* state = world.tryGet<PetalSlotState>(offer.flower);
            state != nullptr && state->lent.lender != NULL_ENTITY) {
            continue;
        }
        ++made;
        // ensure() only where there is a loan to write: it can move the
        // flower to another archetype, and a flower the slot pass has not yet
        // given a state has no loan to end either.
        PetalSlotState::Lent& lent = world.ensure<PetalSlotState>(offer.flower).lent;
        lent.lender = wearer.entity;
        // The crown's tier decides which crown lends; the Basic it lends is
        // at crownLentRarity of it (a universal crown's at apex).
        lent.lenderRarity = crownLentRarity(wearer.tier);
    }
}

// Get the crown loans out.
// Time O(items), space O(1).
int PetalSystem::crownLoansOutOf(Entity player) const {
    for (const CrownWearer& wearer : crownWearers_) {
        if (wearer.entity == player) {
            return crownLoansOut_[static_cast<std::size_t>(wearer.person)];
        }
    }
    return 0;
}

// Serve the lent petal.
// Time O(bytes + T), space O(bytes + S).
void PetalSystem::serveLentPetal(World& world, const ContentRegistry& registry, Entity player,
                                 double nowMillis) {
    PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    Loadout* loadout = world.tryGet<Loadout>(player);
    if (state == nullptr || loadout == nullptr) return;
    PetalSlotState::Lent& lent = state->lent;
    const std::uint16_t lentIndex = registry.petalIndex(kCrownLentPetalId);
    if (lent.lender == NULL_ENTITY || lentIndex == kInvalidIndex) {
        // The loan is over: the flower walked out of reach, the crown came
        // off, went down or left the realm, or a full crown kept its place
        // for a flower it already lends to. Its petal goes at once and
        // unbroken, and the next loan serves a full reload of its own.
        if (lent.active) destroySlotPetals(world, *loadout, kLentPetalSlot);
        lent = PetalSlotState::Lent{};
        return;
    }

    // At the crown's tier. It is a petal on THIS flower's ring, though, so
    // this flower's talents shape it as they shape every other one there:
    // Petal Health, rounded as reconcileSlots rounds it, and Reload -- which
    // takes its golden leaf too.
    const Rarity rarity = lent.lenderRarity;
    const Loadout* bar = world.tryGet<Loadout>(player);
    PetalStats stats =
        registry.petalStats(lentIndex, rarity, bar != nullptr ? bar->scaling : StatScaling::Normal);
    if (const PlayerSkillTree* tree = world.tryGet<PlayerSkillTree>(player)) {
        stats.health = std::round(stats.health * tree->skills.healthScale(SkillId::PetalHealth));
    }
    const double reload = reloadMillisFor(stats, reloadScaleOf(world, registry, player));

    // A new loan, or one now made at another tier -- the wearer swapped
    // crowns, or a nearer crown of another tier took it over: a different
    // petal, which serves its reload before it appears, as a slot whose tier
    // changes does.
    if (!lent.active || lent.rarity != rarity) {
        if (lent.petal != NULL_ENTITY) destroySlotPetals(world, *loadout, kLentPetalSlot);
        lent.active = true;
        lent.rarity = rarity;
        lent.petal = NULL_ENTITY;
        lent.readyAtMillis = nowMillis + reload;
    }
    // Broken. Combat marks the petal it kills Dead, and the slot pass has
    // already dropped that from the ring's list; one whose health ran out
    // some other way is taken off here.
    if (lent.petal != NULL_ENTITY &&
        (!world.isAlive(lent.petal) || (stats.breakable && instanceHealth(world, lent.petal) <= 0.0))) {
        if (world.isAlive(lent.petal) && !world.has<Dead>(lent.petal)) {
            destroySlotPetals(world, *loadout, kLentPetalSlot);
        }
        lent.petal = NULL_ENTITY;
        lent.readyAtMillis = nowMillis + reload;
    }
    if (lent.petal == NULL_ENTITY && nowMillis >= lent.readyAtMillis) {
        const EquippedPetal equipped{lentIndex, rarity, rarity};
        lent.petal =
            spawnPetal(world, player, *loadout, kLentPetalSlot, 0, 1, registry.petal(lentIndex), stats,
                       equipped, stats.breakable ? stats.health : 0.0, nowMillis);
        if (lent.petal != NULL_ENTITY) lent.readyAtMillis = 0;
    }
    // Every tick rather than once at the spawn: the nearest crown can change
    // while the petal is out, and the next hit is entered under the new one.
    if (lent.petal != NULL_ENTITY) {
        if (PetalInstance* instance = world.tryGet<PetalInstance>(lent.petal)) {
            instance->creditTo = lent.lender;
        }
    }
}

// Spawn the petal.
// Time O(T), space O(S) (including petalIsLooseBody() and loosePetalRestPoint()).
Entity PetalSystem::spawnPetal(World& world, Entity player, Loadout& loadout, std::uint8_t slot,
                               std::uint8_t subIndex, std::uint8_t subCount, const PetalConfig& config,
                               const PetalStats& stats, const EquippedPetal& equipped, double health,
                               double nowMillis) {
    const std::uint16_t configIndex = equipped.configIndex;
    const Rarity rarity = equipped.rarity;
    const Transform* ownerTransform = world.tryGet<Transform>(player);
    if (!ownerTransform) return NULL_ENTITY;
    // The ring's centre, not the flower's live position: placement this same
    // tick steps from the previous committed centre, and starting the petal
    // anywhere else would give it a tick of velocity it never earned.
    const PetalSlotState* ringState = world.tryGet<PetalSlotState>(player);
    const Vec2 origin = ringState != nullptr && ringState->ringCentreValid ? ringState->ringCentre
                                                                           : ownerTransform->position;
    const Faction* ownerFaction = world.tryGet<Faction>(player);
    const Faction faction = ownerFaction ? *ownerFaction : Faction{Team::Players, false};

    // A loose petal is not flown out to anywhere: it is put down where it will
    // stay, behind the flower and clear of it, so that it neither lands on the
    // flower -- which it would then shove -- nor in the path it is walking.
    const bool loose = petalIsLooseBody(config);
    const Vec2 position =
        loose ? loosePetalRestPoint(world, player, *ownerTransform, stats.radius) : origin;
    // And it lands at a random rotation, which it keeps: nothing turns a
    // slab once it is down, so every wax on the ground sits at its own angle.
    // Rolled only for a loose petal, so no other petal's spawn draws from the
    // stream.
    const double restAngle = loose ? rng_.angle() : 0.0;

    PetalInstance instance;
    instance.owner = player;
    instance.configIndex = configIndex;
    instance.rarity = rarity;
    instance.mimicked = equipped.reloadRarity != equipped.rarity;
    instance.reloadRarity = equipped.reloadRarity;
    instance.scaling = equipped.scaling;
    instance.slot = slot;
    instance.subIndex = subIndex;
    instance.subCount = std::max<std::uint8_t>(1, subCount);
    // TypeScript's absent `lastShotTime` reads as zero against an epoch clock,
    // so a newly equipped projectile is ready immediately when attack extends
    // the ring. Its cooldown begins only after an actual shot.
    // Its second timer: a shooter orbits armDelay before it may fire.
    instance.nextProjectileMillis =
        config.projectile.present ? nowMillis + config.projectile.armMillis : 0.0;
    instance.spawnedAtMillis = nowMillis;
    if (ringState != nullptr && slot < kLoadoutSlots) {
        instance.gamblingDamageScale =
            gamblingDamageScale(config.id, ringState->slots[slot].gamblingRoll);
    }
    // What the client is sent to draw it at (replicatedAngle), and for a loose
    // petal nothing ever rewrites it: placePetals skips one.
    instance.facingAngle = restAngle;
    // No fly-out of its own: it starts at rest on the ring's centre and the
    // ring step carries it out, overshooting its place a little as gardn's
    // petals do.
    // A non-projectile action waits out a full interval after the petal
    // arrives.
    instance.nextActionMillis = hasNonProjectileAction(config, stats)
                                    ? nowMillis + actionIntervalMillis(config, stats, rarity)
                                    : 0.0;
    // A reload hands back a FULL battery: the charges ride the instance, and
    // the instance is new. Ready at once, unlike the action gate above -- the
    // petal has just served its whole cooldown to get here, and a slam it is
    // already standing in should discharge.
    instance.charges =
        static_cast<std::uint8_t>(chargesFor(config) * (rarity == Rarity::Admin ? 3 : 1));
    instance.soaksOwnerDamage = soaksOwnerDamage(config);
    instance.soaksOwnerLightning = petalSoaksLightning(config);
    instance.wardsOwnerHits = petalWardsHits(config);
    instance.ignoresMobs = config.ignoresMobs;
    instance.ricochet.enabled = config.id == "icosahedron";
    instance.ricochet.maxHits = static_cast<std::uint8_t>(icosahedronMaxHits(rarity));

    const Entity petal = prefab::petal(
        world, instance, Transform{position, restAngle, ownerTransform->realm}, faction, loose);
    if (!config.noPhysics) {
        world.add<Body>(petal, Body{stats.radius, petalAnchorsRing(config) ? rarityMass(rarity)
                                                 : loose               ? kLoosePetalMass
                                                                       : 1.0});
        world.add<ContactDamage>(
            petal, ContactDamage{stats.damage, std::max(0.0, stats.damageIntervalMillis)});
        world.add<HitCooldowns>(petal);
    }
    if (health > 0.0) world.add<Health>(petal, Health{health, stats.health, 0.0, 0.0});
    // Bone's armour is the same component a mob's is, so every hit the damage
    // path lands on the petal is blunted by the one rule that blunts a mob's.
    // Only on a petal that has some, so every other petal keeps its archetype.
    if (stats.petalArmor > 0.0) world.add<Armor>(petal, Armor{stats.petalArmor});
    if (config.id == "chip") world.add<Evasion>(petal, Evasion{kChipEvasion, true});
    if (petalLatchesOntoMobs(config)) world.add<BrambleLatch>(petal);
    // The moon: the ring's centre while it is out, and the only petal with
    // momentum -- a bubble popped on its ring throws it, and the movement pass
    // spends that the way it spends a flower's.
    if (petalAnchorsRing(config)) {
        world.add<RingAnchor>(petal);
        world.add<Motion>(petal);
    }

    assignNetId(world, petal);

    // Deferred rather than run here: a scripted spawn effect may add a
    // component to the FLOWER, and the slot pass that called this is holding
    // the flower's columns open. The action pass drains it, from the flower's
    // own position -- which is where the reference builds the spawn context.
    if (behaviourOf(config.id).kind != PetalBehaviourKind::None) pendingSpawns_.push_back(petal);

    loadout.spawned.push_back(petal);
    return petal;
}

// Update the destroy slot petals.
// Time O(slots), space O(slots).
void PetalSystem::destroySlotPetals(World& world, Loadout& loadout, std::uint8_t slot) {
    std::size_t kept = 0;
    for (const Entity petal : loadout.spawned) {
        const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        if (instance && instance->slot == slot) {
            removePetal(world, petal);
            continue;
        }
        loadout.spawned[kept++] = petal;
    }
    loadout.spawned.resize(kept);
}

// Remove the petal.
// Time O(1), space O(1).
void PetalSystem::removePetal(World& world, Entity petal) {
    if (!world.isAlive(petal)) return;
    // Outside a tick there is no queue to cue it on, and it simply goes.
    const NetId* id = world.tryGet<NetId>(petal);
    const Transform* transform = world.tryGet<Transform>(petal);
    // A petal that was fired became its shot: it simply goes, with no death
    // for the client to fade out on the ring.
    const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
    const bool launched = instance != nullptr && instance->launched;
    if (events_ != nullptr && id != nullptr && transform != nullptr && !launched) {
        events_->killed(id->value, transform->position, transform->realm);
    }
    world.destroy(petal);
}

// Spend the slot.
// Time O(items * bytes + slots + pets), space O(bytes + slots).
bool PetalSystem::spendSlot(World& world, const ContentRegistry& registry, Entity player,
                            std::uint8_t slot, double nowMillis, bool recallSummons) {
    if (slot >= kLoadoutActiveSlots) return false;
    Loadout* loadout = world.tryGet<Loadout>(player);
    PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    if (loadout == nullptr || state == nullptr) return false;
    LoadoutSlot& entry = loadout->slots[slot];
    if (entry.empty() || entry.broken) return false;

    PetalSlotState::Slot& slotState = state->slots[slot];
    // An independent slot has no single `broken` flag to read, so "already
    // spent" is asked of its grains: one still out means the slot can act.
    if (slotState.independent) {
        const bool anyOut =
            std::any_of(slotState.instanceReadyAtMillis.begin(), slotState.instanceReadyAtMillis.end(),
                        // Check whether the entry matches.
                        // Callback time O(1), space O(1).
                        [](double ready) { return ready <= 0.0; });
        if (!anyOut) return false;
    }

    const PetalStats stats = equippedPetalStats(registry, equippedPetal(registry, *loadout, slot));
    const double reload = reloadMillisFor(stats, reloadScaleOf(world, registry, player));
    destroySlotPetals(world, *loadout, slot);
    if (recallSummons) recallPets(world, slotState);
    // Not "the cluster was just destroyed": left set, the fold at the top of
    // the next tick charges every missing instance to the shared pool and
    // breaks a slot that is already serving this reload.
    slotState.populated = false;
    for (double& ready : slotState.instanceReadyAtMillis)
        ready = nowMillis + reload;
    entry.broken = true;
    entry.reloadReadyAtMillis = nowMillis + reload;
    return true;
}

// Get the break slot.
// Time O(items * bytes + slots + pets), space O(bytes + slots).
bool PetalSystem::breakSlot(World& world, const ContentRegistry& registry, Entity player,
                            std::uint8_t slot, double nowMillis, EventQueue& events) {
    events_ = &events;
    const bool broke = spendSlot(world, registry, player, slot, nowMillis, false);
    events_ = nullptr;
    return broke;
}

// Recall the pets.
// Time O(pets), space O(1).
void PetalSystem::recallPets(World& world, PetalSlotState::Slot& state) {
    // Destroyed, not marked Dead: a recalled summon has not been killed, so it
    // must not raise a death event, award XP or drop anything.
    for (const Entity pet : state.pets) {
        if (world.isAlive(pet)) world.destroy(pet);
    }
    state.pets.clear();
}

// Assign the petal a network ID.
// Time O(T), space O(S).
void PetalSystem::assignNetId(World& world, Entity e) {
    if (allocateNetId) world.add<NetId>(e, NetId{allocateNetId()});
}

// ---------------------------------------------------------------------------
// Modifiers and ring geometry
// ---------------------------------------------------------------------------

// Recompute the modifiers.
// Time O(slots + pieces + T), space O(S) (including stat calculations).
PetalSystem::Aggregate PetalSystem::recomputeModifiers(World& world, const ContentRegistry& registry,
                                                       Entity player) {
    Aggregate aggregate;
    aggregate.modifiers.magnetism = kBaseMagnetism;
    aggregate.modifiers.luck = 1.0;
    // Every living flower regenerates one health per second even with an empty
    // loadout. Petal healing is added below and talent-scaled separately.
    aggregate.modifiers.passiveHealPerSecond = 1.0;
    // Where the bar stands, for a passive heal that only runs under a line
    // (passiveHealBelow). Read once as a number: nothing below should hold a
    // component pointer across the loop.
    double healthFraction = 1.0;
    if (const Health* health = world.tryGet<Health>(player); health != nullptr && health->max > 0.0) {
        healthFraction = health->current / health->max;
    }
    std::uint16_t equipFlags = EquipNone;
    // Whether the ring is physically pulled in, by updateRing's rule rather
    // than runActions': with both keys held the ring LUNGES, so a flower doing
    // that is not blocking. This is rysteria's `kDefending && !kAttacking`.
    const PlayerInput* input = world.tryGet<PlayerInput>(player);
    const bool blocking = input != nullptr && input->current.defending() && !input->current.attacking();
    // The strongest worn poo and the strongest worn bulb; see the aggro pair
    // in the loop below.
    bool adminSpin = false;
    double spinScale = 1.0;
    int yinYangs = 0;
    double aggroCut = 1.0;
    double aggroBoost = 1.0;
    // Health and mana bonuses stack separately, each folded after the loop.
    std::array<double, kLoadoutActiveSlots> healBonuses{};
    std::size_t healBonusCount = 0;
    std::array<double, kLoadoutActiveSlots> manaBonuses{};
    std::size_t manaBonusCount = 0;

    // Add every Stardust bonus to the strongest Powder. Soil slows still
    // multiply the combined speed once per equipped slot.
    double bestSpeedBoost = 1.0;
    double stardustBonus = 0.0;

    if (const Loadout* loadout = world.tryGet<Loadout>(player)) {
        // Storage grants nothing: the browser breaks out of this same sum at
        // PRIMARY_LOADOUT_SLOTS, so a stashed clover is not a worn one.
        for (int i = 0; i < kLoadoutActiveSlots; ++i) {
            const LoadoutSlot& slot = loadout->slots[static_cast<std::size_t>(i)];
            // A mimic grants what the petal it copies grants, at its own tier.
            const EquippedPetal equipped = equippedPetal(registry, *loadout, i);
            if (!equipped.empty()) {
                // Equipment is worn for the whole loadout, including while a
                // petal is reloading; this is the same rule as tickBroadcast.
                equipFlags |= registry.petal(equipped.configIndex).equipFlags;
            }
            // TypeScript derives modifiers from equipped loadout entries, not
            // from their onCooldown flag. A broken body leaves a ring gap but
            // its equipment modifier and passive heal remain equipped -- all
            // but the aggro pair, which is gated below.
            if (equipped.empty()) continue;
            const PetalStats stats = equippedPetalStats(registry, equipped);
            const PetalModifiers& mods = stats.modifiers;

            // ONE contribution per SLOT. A four-grain clump of sand is one
            // equipped petal, not four; summing per instance would make `count`
            // the strongest stat in the game.
            // Flower health ADDS across slots: seven +500% cacti are +3500%,
            // not 6^7 times the pool (which let a row of them reach trillions).
            aggregate.modifiers.maxHealthScale += mods.maxHealth - 1.0;
            if (mods.speed <= 1.0) {
                aggregate.modifiers.speedScale *= mods.speed;
            } else if (registry.petal(equipped.configIndex).id == "stardust") {
                stardustBonus += mods.speed - 1.0;
            } else {
                bestSpeedBoost = std::max(bestSpeedBoost, mods.speed);
            }
            aggregate.modifiers.adminSpeed = aggregate.modifiers.adminSpeed ||
                                             (equipped.rarity == Rarity::Admin && mods.speed > 1.0);
            aggregate.modifiers.damageScale *= mods.damage;
            aggregate.modifiers.sizeScale *= mods.playerRadius;
            // Not summed: gardn sets its third eye's reach rather than
            // adding to it, so the best one on the bar is the one that counts.
            aggregate.modifiers.attackRange =
                std::max(aggregate.modifiers.attackRange, mods.attackRange);
            // Camera zoom is deliberately not summed. It is the CLIENT's
            // (loadoutCameraZoom): the smallest cameraZoom over the active bar
            // wins and two of them never stack, and nothing puts it on the
            // wire. The server works out the same figure only to bound the
            // viewport a client may report, which is not a modifier either.

            // Rotation bonuses also stack additively:
            // `rotationSpeed += modifier - 1`.
            spinScale += mods.rotationSpeed - 1.0;
            adminSpin = adminSpin || (equipped.rarity == Rarity::Admin && mods.rotationSpeed != 1.0);
            // Counted worn, broken or not: gardn tallies the loadout, not the
            // ring.
            if (petalCyclesRingSpin(registry.petal(equipped.configIndex))) ++yinYangs;

            aggregate.modifiers.luck += mods.luck;
            aggregate.modifiers.magnetism += mods.magnetism;
            // Aggro is the exception to the rule above: a bulb glows and a poo
            // smells only while it is out on the ring. A broken one, or one
            // still serving the reload an equip starts, does nothing -- the
            // same test the sponge below is held to.
            if (!slot.broken) {
                aggregate.modifiers.aggroRadiusBonus += mods.aggroRadius;
                // The strongest one, not the product: the tier curve already
                // compounds 0.75 per step, so two common poos multiplied would
                // be an uncommon one, and a bar of commons would reach apex.
                // A bulb's 1.33 compounds the same way, so it is held to the
                // same rule from the other side -- and a poo and a bulb worn
                // together are one cut and one boost, multiplied.
                aggroCut = std::min(aggroCut, mods.aggroRange);
                aggroBoost = std::max(aggroBoost, mods.aggroRange);
            }
            aggregate.modifiers.petalAttractionRadius += mods.petalAttractionRadius;
            // A yucca pays only while the flower blocks. Gated on the stance
            // alone, not on the body: a broken one heals like a broken leaf
            // does, per the rule at the top of this loop.
            //
            // A starfish pays only while the flower is under its line (75% of
            // max): a steady regen that stops once the bar is back over it.
            const PetalConfig& healer = registry.petal(equipped.configIndex);
            const bool underLine =
                !(healer.passiveHealBelow > 0.0) || healthFraction < healer.passiveHealBelow;
            // A radius delivers the heal from the live petal in runActions,
            // including the wearer's share. Never grant it again here.
            if (healer.passiveHealRadius == 0.0 && (!healer.passiveHealDefendOnly || blocking) &&
                underLine) {
                aggregate.modifiers.passiveHealPerSecond += stats.passiveHealPerSecond;
            }
            // Totem, worn like the leaf above and summed like it: a second
            // totem is a second share of every stack's heal. A kill still
            // earns one stack, for the longest Duration on the bar.
            aggregate.modifiers.killHealPerSecond += stats.killHealPerSecond;
            aggregate.modifiers.killHealDurationMillis =
                std::max(aggregate.modifiers.killHealDurationMillis, stats.killHealDurationMillis);
            // Summed, not maximised: an orb and a magic flower are two
            // grants of pool, and two orbs are two of them. Mana is the one
            // thing a magic build spends, so stacking the supply is the
            // decision the bar is there to make -- unlike lotus's poison
            // armour just below, which is a threshold a second copy cannot
            // raise.
            if (equipped.rarity == Rarity::Admin &&
                registry.petal(equipped.configIndex).id == "magic_orb")
                aggregate.modifiers.infiniteMana = true;
            aggregate.modifiers.maxMana += stats.maxMana;
            aggregate.modifiers.passiveManaPerSecond += stats.passiveManaPerSecond;
            aggregate.modifiers.poisonArmor =
                std::max(aggregate.modifiers.poisonArmor, mods.poisonArmor);
            // Neither summed nor maximised: each talisman is its own roll, and
            // a hit has to get past all of them. Summed, a bar of apex
            // talismans would be a flower no attack can land on.
            aggregate.modifiers.evasion =
                1.0 - (1.0 - aggregate.modifiers.evasion) * (1.0 - mods.evasion);
            // Root, maximised for the reason lotus is: the stacks are the
            // FLOWER's one bank, so a second root makes the bank stronger
            // rather than giving the flower a second one to spend.
            //
            // Counted whether or not the body is standing, unlike the sponge
            // two lines down. A sponge has to be out to catch a hit, but root
            // banks on a timer the flower runs -- and a petal that stopped
            // earning the moment it broke would stop precisely while the
            // flower is being hit, which is when the armour is for.
            aggregate.modifiers.armorPerStack =
                std::max(aggregate.modifiers.armorPerStack, stats.armorPerStack);
            // A cutter is worn, not swung: it deals no contact damage of its
            // own and instead adds to the flower's body slam, as gardn's
            // `BASE_BODY_DAMAGE + 20` does. Maximised rather than summed --
            // two blades are still one bonus, and the better one wins.
            aggregate.modifiers.bodyDamageBonus =
                std::max(aggregate.modifiers.bodyDamageBonus, stats.bodyDamage);
            // Rubber, summed: its knockback is the price of the lightning it
            // soaks, and a second rubber soaks more, so it pays again. Worn
            // rather than out, like the cutter above -- the flower is light
            // because of what it is wearing, not because the petal is up.
            aggregate.modifiers.knockbackTakenScale += stats.flowerKnockback;
            // Amulet, worn like the rubber and maximised like the lotus: a
            // second amulet is a spare, not a second share of the same heal.
            aggregate.modifiers.overhealShield =
                std::max(aggregate.modifiers.overhealShield, stats.overhealShield);
            // Basil, worn like the amulet, but it stacks: see the fold below.
            if (stats.healBonus > 0.0) healBonuses[healBonusCount++] = stats.healBonus;
            if (stats.manaRestoreBonus > 0.0) manaBonuses[manaBonusCount++] = stats.manaRestoreBonus;
            // Disc, worn like the rubber and maximised like the amulet: it does
            // not stack (user's rule), so a second disc is a spare and the
            // best one alone sets the cut.
            aggregate.modifiers.collisionDamageTakenScale =
                std::min(aggregate.modifiers.collisionDamageTakenScale, 1.0 - stats.collisionResist);
            // Bandage, worn and maximised like the disc: the longest Undead
            // alone counts, and a second bandage is a spare.
            if (stats.undeadMillis > aggregate.modifiers.undeadMillis) {
                aggregate.modifiers.undeadMillis = stats.undeadMillis;
                aggregate.modifiers.unrevivableMillis = stats.unrevivableMillis;
                aggregate.modifiers.undeadBodyDamageScale = 1.0 - stats.undeadBodyDamageCut;
            }
            // A relic is worn, never out: it has no body to break.
            if (petalSharesFlowerDamage(registry.petal(equipped.configIndex))) {
                aggregate.modifiers.sharesDamage = true;
            }
            // A cursor is worn too, and it does not stack: the best one sets
            // the tier a pet has to be below to answer the pointer.
            if (petalControlsPets(registry.petal(equipped.configIndex))) {
                PlayerModifiers& out = aggregate.modifiers;
                if (!out.controlsPets || equipped.rarity > out.petControlRarity) {
                    out.petControlRarity = equipped.rarity;
                }
                out.controlsPets = true;
            }
            // Counted worn, broken or not, unlike the duration just below: a
            // sponge reloading its body is still equipped, and must not read as
            // destroyed and dump its stored damage. Only leaving the active row
            // -- swapped to the second row or taken off -- clears this.
            if (stats.spongeDamageDurationMillis > 0.0) {
                aggregate.modifiers.hasSponge = true;
            }
            if (!slot.broken) {
                aggregate.modifiers.spongeDamageDurationMillis = std::max(
                    aggregate.modifiers.spongeDamageDurationMillis, stats.spongeDamageDurationMillis);
                // Salt, held to the sponge's test: gardn only reflects for a
                // salt that is out on the ring (`already_spawned`). The best
                // one alone, because gardn's "does not stack with itself" -- a
                // second salt is a spare, not another share of every hit.
                //
                // Best is measured against one attacker for both, which puts
                // the tier ladder in: a higher-rarity salt repays more from
                // every mob there is, whatever mob that turns out to be.
                PlayerModifiers& out = aggregate.modifiers;
                if (mods.damageReflection * reflectionScale(slot.rarity, Rarity::Common) >
                    out.damageReflection *
                        reflectionScale(out.damageReflectionRarity, Rarity::Common)) {
                    out.damageReflection = mods.damageReflection;
                    out.damageReflectionRarity = slot.rarity;
                }
            }
        }
    }
    // gardn's yin yang (Server/Process/Flower.cc): the count worn, mod 3,
    // turns the ring with its spin, against it, or not at all, at any tier --
    // and a bar of nothing else spins it five times over.
    if (yinYangs == kLoadoutActiveSlots)
        spinScale *= 5.0;
    else if (yinYangs % 3 == 1)
        spinScale = -spinScale;
    else if (yinYangs % 3 == 2)
        spinScale = 0.0;
    // High angular frequencies collapse the spring-followed petals toward
    // the hub. Bound the finished Admin ring, including stacked Faster petals.
    if (adminSpin) spinScale = std::clamp(spinScale, -6.0, 6.0);
    // The lower limit applies to the base rate. Yin Yang can still stop or reverse the ring.
    aggregate.spinRate = basePetalSpinRate(input ? input->petalSpinFraction : 1.0) * spinScale;
    aggregate.modifiers.hasStardust = stardustBonus > 0.0;
    aggregate.modifiers.speedScale *= bestSpeedBoost + stardustBonus;
    aggregate.modifiers.aggroRangeScale = aggroCut * aggroBoost;
    // Basils stack harmonically (user's rule): best first, and the n-th best
    // adds 1/n of its bonus -- so each one more is worth having, and a bar
    // full of them still grows by less every time.
    // Get the harmonic bonus.
    // Callback time O(items), space O(1).
    const auto harmonicBonus = [](auto& bonuses, std::size_t count) {
        const auto end = bonuses.begin() + static_cast<std::ptrdiff_t>(count);
        std::sort(bonuses.begin(), end, std::greater<double>{});
        double total = 0.0;
        for (std::size_t i = 0; i < count; ++i) {
            total += bonuses[i] / static_cast<double>(i + 1);
        }
        return total;
    };
    aggregate.modifiers.healBonus = harmonicBonus(healBonuses, healBonusCount);
    aggregate.modifiers.manaRestoreBonus = harmonicBonus(manaBonuses, manaBonusCount);
    aggregate.modifiers.passiveManaPerSecond *= 1.0 + aggregate.modifiers.manaRestoreBonus;

    // Talents multiply what the loadout already produces, so they are applied
    // to the finished aggregate: a tree bonus is one factor over the whole
    // build, never a per-slot bonus that a five-petal loadout collects five
    // times over.
    if (const PlayerSkillTree* tree = world.tryGet<PlayerSkillTree>(player)) {
        aggregate.modifiers.damageScale *= tree->skills.statScale(SkillId::Damage);
        // The SAME talent, on a different curve. The reference scales a body
        // slam on the stat table and everything a petal does -- ring contact,
        // a shot, a pollen puff, a radiation pulse -- on the steeper effect
        // table, and it folds no petal `playerModifiers.damage` into the petal
        // side at all. Collapsing the two costs an apex-talented ring 2.5x its
        // damage, so the two factors are published separately.
        aggregate.modifiers.petalDamageScale = tree->skills.effectScale(SkillId::Damage);
        aggregate.modifiers.poisonScale = tree->skills.poisonScale();
        aggregate.modifiers.maxHealthScale *= tree->skills.statScale(SkillId::PlayerHealth);
        const double petalHealing = aggregate.modifiers.passiveHealPerSecond - 1.0;
        aggregate.modifiers.passiveHealPerSecond =
            1.0 + petalHealing * tree->skills.effectScale(SkillId::Healing);
        aggregate.modifiers.killHealPerSecond *= tree->skills.effectScale(SkillId::Healing);
        // Reach is added, not multiplied: a flower with no magnet petal has
        // nothing for a factor to scale.
        aggregate.modifiers.magnetism += tree->skills.magnetismBonus();
    }

    // Written wholesale. The component is never edited in place on equip: an
    // incremental version has to unwind exactly what it applied, and one missed
    // unwind is a stat the player keeps for the rest of the session.
    if (PlayerModifiers* out = world.tryGet<PlayerModifiers>(player)) *out = aggregate.modifiers;
    // Everything below is a FLOWER's body -- its size, pool and bite by level
    // -- and an NPC wearing a ring keeps its mob's, at its own tier.
    if (!world.has<PlayerTag>(player)) return aggregate;
    const PlayerProgress* progress = world.tryGet<PlayerProgress>(player);
    const Transform* standing = world.tryGet<Transform>(player);
    // The level the body's stats are figured at: level 1 where levels do
    // not count (the Custom mode).
    const int level = statLevel(standing != nullptr ? standing->realm : Realm::Overworld,
                                progress ? progress->level : 1);
    double sizeScale = aggregate.modifiers.sizeScale;
    if (!(sizeScale > 0.0) || !std::isfinite(sizeScale)) sizeScale = 1.0;
    sizeScale = std::min(sizeScale, kMaxPlayerSizeScale);
    if (Body* body = world.tryGet<Body>(player)) {
        body->radius = playerRadiusForLevel(level) * sizeScale;
    }
    if (Health* health = world.tryGet<Health>(player)) {
        // In the ring the pool is flat and no petal or talent moves it
        // (src/server/playerManager.ts:823); everywhere else the level's pool
        // takes the petal scale.
        const Transform* at = world.tryGet<Transform>(player);
        const bool arena = at != nullptr && at->realm == Realm::Arena;
        const double newMax = arena ? kArenaMaxHealth
                                    : std::round(maxHealthForLevel(level) *
                                                 std::max(0.1, aggregate.modifiers.maxHealthScale));
        if (newMax > 0.0 && newMax != health->max) {
            const double fraction = health->max > 0.0 ? health->current / health->max : 1.0;
            health->max = newMax;
            health->current = std::round(newMax * clamp(fraction, 0.0, 1.0));
            // A flower that was alive stays alive: a sliver of a big pool --
            // the 1 HP Second Chance or Undead leaves -- rounds to 0 here, and
            // a pool at 0 is a corpse that never died. Nothing kills it (a
            // hit on an empty pool is refused as one on the dead), its petals
            // stop, and the talent's window has made it untouchable besides.
            if (fraction > 0.0 && health->current < 1.0) health->current = std::min(1.0, newMax);
        }
    }
    if (ContactDamage* contact = world.tryGet<ContactDamage>(player)) {
        contact->amount = bodyDamageForLevel(level) + aggregate.modifiers.bodyDamageBonus;
        contact->intervalMillis = 0.0;
    }
    if (PlayerVisuals* visuals = world.tryGet<PlayerVisuals>(player)) {
        visuals->equipFlags = equipFlags;
        if (CombatSystem::burrowed(world, player)) visuals->equipFlags |= EquipUnderground;
    }
    return aggregate;
}

// Update the armor stacks.
// Time O(1), space O(1).
void PetalSystem::tickArmorStacks(World& world, Entity player, const Aggregate& aggregate, double dt) {
    const double perStack = aggregate.modifiers.armorPerStack;
    if (perStack <= 0.0) {
        // Zeroed rather than left alone: taking the root off spends nothing,
        // and a bank that survived the swap would let a player carry ten
        // stacks into a fight on a loadout with no root in it at all. The
        // component is left on the flower -- it is three numbers, and adding
        // and removing it would relocate the entity every time a root goes on
        // or comes off.
        if (ArmorStackState* state = world.tryGet<ArmorStackState>(player)) {
            *state = ArmorStackState{};
        }
        return;
    }

    ArmorStackState& state = world.ensure<ArmorStackState>(player);
    // Republished every tick, so upgrading the petal upgrades the stacks
    // already banked. They are the FLOWER's armour rather than an inventory of
    // the individual hits the old petal would have blunted.
    state.perStack = perStack;
    state.chargeMillis += dt * 1000.0;
    // Served on the NEAREST tick rather than the first one past the deadline.
    // Two seconds is sixty ticks of 33.333..., which sums to a hair under
    // 2000 -- so an exact comparison would make every stack take sixty-one
    // ticks and put the petal permanently 1.7% slower than the figure it is
    // authored with.
    if (state.chargeMillis + net::kTickMillis * 0.5 < kArmorStackIntervalMillis) return;
    // Reset rather than subtract, and the timer runs at the cap too: gardn
    // cycles the counter whether or not a stack is owed, so a stack spent
    // while full comes back on the next crossing rather than a full interval
    // after the hit.
    state.chargeMillis = 0.0;
    if (state.stacks < kMaxArmorStacks) ++state.stacks;
}

// Apply the passive heal.
// Time O(stacks), space O(1).
void PetalSystem::applyPassiveHeal(World& world, Entity player, const Aggregate& aggregate,
                                   double nowMillis, double dt) {
    // Applied here, once per player, rather than per petal: the aggregate has
    // already summed every slot's contribution, and healing again per instance
    // would pay a clump its bonus `count` times.
    double perSecond = aggregate.modifiers.passiveHealPerSecond;
    // A totem heals once per kill still inside its Duration (creditKill).
    if (PetalSlotState* state = world.tryGet<PetalSlotState>(player)) {
        std::vector<double>& stacks = state->killHealStacks;
        stacks.erase(std::remove_if(stacks.begin(), stacks.end(),
                                    // Identify expired stacks.
                                    // Callback time O(1), space O(1).
                                    [&](double until) { return until <= nowMillis; }),
                     stacks.end());
        perSecond += aggregate.modifiers.killHealPerSecond * static_cast<double>(stacks.size());
    }
    healPlayer(world, player, perSecond * dt, nowMillis);
}

// Update the mana pool.
// Time O(1), space O(1).
void PetalSystem::updateManaPool(World& world, Entity player, const Aggregate& aggregate, double dt) {
    const bool infinite = aggregate.modifiers.infiniteMana;
    const double max = std::max(infinite ? 1.0 : 0.0, aggregate.modifiers.maxMana);
    ManaPool* pool = world.tryGet<ManaPool>(player);
    // Nothing on the bar grants a pool and the flower has never carried one:
    // the overwhelmingly common case, and it must not put a component on every
    // flower in the world just to write a zero into it.
    if (pool == nullptr && max <= 0.0) return;
    if (pool == nullptr) {
        // A flower's FIRST pool arrives full. The petal granting it has to be
        // worn to grant it, so a bar that has just had an orb put on it is one
        // the player means to cast from; an empty pool would make the first
        // thing a magic kit does be a twenty-second wait.
        //
        // The component's existence is what makes this once-ever rather than
        // once-per-equip: taking the orb off drops `max` to zero and spills
        // what was in the pool, and putting it back on refills nothing. A
        // version keyed on `max` rising from zero would make the refill a
        // two-keystroke loop.
        pool = &world.ensure<ManaPool>(player);
        pool->current = max;
    }

    pool->max = max;
    pool->infinite = infinite;
    if (infinite) {
        pool->current = max;
        return;
    }
    pool->current += aggregate.modifiers.passiveManaPerSecond * dt;
    // Clamped DOWN as well as up: taking a magic flower off shrinks the pool,
    // and mana it can no longer hold is spilled rather than banked against the
    // next time one goes on.
    pool->current = clamp(pool->current, 0.0, pool->max);
}

// Update the ring.
// Time O(slots), space O(1).
void PetalSystem::updateRing(World& world, Entity player, const Aggregate& aggregate, double dt) {
    PetalRing* ring = world.tryGet<PetalRing>(player);
    if (!ring) return;
    // A ring laid out around a moon sits the distance off ITS edge that it
    // would sit off a flower's, so it grows with the moon's tier the way it
    // grows with a flower's size.
    const Entity anchor = ringAnchorOf(world, player);
    const Body* body = world.tryGet<Body>(anchor != NULL_ENTITY ? anchor : player);
    const PlayerInput* input = world.tryGet<PlayerInput>(player);
    const double playerRadius = body ? body->radius : kPlayerBaseRadius;

    // Attack wins over defend: gardn tests the attack button first and
    // reaches the defend branch only when it is up, so a player holding both
    // lunges rather than blocks.
    double gap = kPetalOrbitRestGap;
    if (input) {
        if (input->current.attacking())
            gap = kPetalOrbitAttackGap;
        else if (input->current.defending())
            gap = kPetalOrbitDefendGap;
    }

    // At once, as gardn sets its range: nothing eases the ring itself, and the
    // petals' own step is the only thing carrying them out to it or back in.
    ring->gap = gap;

    // Both are published: the gap is what a defendOnly petal clamps, and the
    // radius is what every other petal's orbit point is measured from. The
    // third eye's reach goes on the attacking ring only, as gardn adds its
    // `extra_range` there and nowhere else.
    const double attackRange =
        gap == kPetalOrbitAttackGap ? std::max(0.0, aggregate.modifiers.attackRange) : 0.0;
    ring->radius = playerRadius + ring->gap + attackRange;
    ring->spinRate = aggregate.spinRate;
    const double turn = ring->spinRate * dt;
    ring->spin = wrapAngle(ring->spin + turn);
    ring->clumpSpin = wrapAngle(ring->clumpSpin + turn * kPetalClumpSpinShare);
}

// Get the ring anchor.
// Time O(slots), space O(1).
Entity PetalSystem::ringAnchorOf(World& world, Entity player) const {
    const Loadout* loadout = world.tryGet<Loadout>(player);
    const Transform* owner = world.tryGet<Transform>(player);
    if (loadout == nullptr || owner == nullptr) return NULL_ENTITY;
    for (const Entity petal : loadout->spawned) {
        // A moon combat broke this tick is gone already, as it is to the
        // movement pass; the ring goes back to the flower on the same tick.
        if (!world.has<RingAnchor>(petal) || world.has<Dead>(petal)) continue;
        const Transform* transform = world.tryGet<Transform>(petal);
        if (transform == nullptr || transform->realm != owner->realm) continue;
        if (!std::isfinite(transform->position.x) || !std::isfinite(transform->position.y)) continue;
        return petal;
    }
    return NULL_ENTITY;
}

// Place the petals.
// Time O(slots + T), space O(S).
void PetalSystem::placePetals(World& world, const ContentRegistry& registry, Entity player,
                              const Aggregate& aggregate, double nowMillis, double dt,
                              const Terrain* terrain) {
    const Transform* ownerTransform = world.tryGet<Transform>(player);
    const PetalRing* ring = world.tryGet<PetalRing>(player);
    const Loadout* loadout = world.tryGet<Loadout>(player);
    if (!ownerTransform || !ring || !loadout) return;

    // The ring orbits where the flower WAS at the end of the last tick, not
    // where movement has just put it. That one tick of lag is what makes the
    // ring trail a sprinting flower instead of being welded to it, and the
    // reference is emphatic that it is deliberate. Nothing here may be
    // "fixed" to the live centre.
    //
    // With a moon out, every word of that is about the MOON: the ring is laid
    // out around where it stood at the end of the last tick. Worn petals stay
    // on the flower's own lagged centre, which is what they rode before.
    PetalSlotState* ringState = world.tryGet<PetalSlotState>(player);
    const Entity anchor = ringAnchorOf(world, player);
    const Vec2 committedFlower = ownerTransform->position;
    const Vec2 committed =
        anchor != NULL_ENTITY ? world.get<Transform>(anchor).position : committedFlower;
    const bool hadCentre = ringState != nullptr && ringState->ringCentreValid;
    // The ring changing hands -- a moon coming out, or breaking -- moves its
    // centre the whole way at once: the ring is laid out around the new one
    // straight away and flown over to it on a glide.
    const bool anchorSwitched = hadCentre && ringState->ringAnchor != anchor;
    const Vec2 centre = hadCentre && !anchorSwitched ? ringState->ringCentre : committed;
    const Vec2 wornCentre = hadCentre ? ringState->wornCentre : committedFlower;
    if (ringState != nullptr) {
        ringState->ringCentre = committed;
        ringState->wornCentre = committedFlower;
        ringState->ringAnchor = anchor;
        ringState->ringCentreValid = true;
    }

    const double facing = ownerTransform->angle;
    const double ringRadius = ring->radius;
    const double spin = ring->spin;
    // The body the ring is laid out around: the moon's, while one is out.
    const Body* ownerBody = world.tryGet<Body>(anchor != NULL_ENTITY ? anchor : player);
    const double playerRadius = ownerBody ? ownerBody->radius : kPlayerBaseRadius;
    // A defendOnly petal never flies out on attack but still pulls in on
    // defend: gardn leaves it on the resting range when the attack branch
    // skips it, which is the gap clamped at rest -- and no third eye.
    const double defendOnlyGap = std::min(ring->gap, kPetalOrbitRestGap);
    const double defendOnlyRadius = playerRadius + defendOnlyGap;
    // Whether the wing lunges: read off the buttons, as gardn gates it.
    const PlayerInput* input = world.tryGet<PlayerInput>(player);
    const bool attacking = input != nullptr && input->current.attacking();
    // Grown with the body the way the ring's rest radius is, so the leash
    // leaves the same reach past the flower's edge at any size.
    const double pearlLeash = kPearlMaxDistance + playerRadius - kPlayerBaseRadius;
    const double attractionRadius = std::max(0.0, aggregate.modifiers.petalAttractionRadius);

    // The ring is shared out among INSTANCES, not among slots. A clump counts
    // once because its grains share one point on the circle; every other
    // multi-count petal -- light, pollen -- takes a ring place per instance, so
    // a five-count pollen next to a basic is six petals evenly spread rather
    // than a fan of five and a lone sixth opposite it. The walk over the
    // loadout is what fixes both the divisor and each instance's place in it.
    //
    // Counted from the LOADOUT rather than from the live petals: a broken slot
    // keeps its share of the circle, so its gap stays open instead of making
    // the rest of the ring lurch round to close it.
    // Duplicator's extra copies take their ring places like any other copy.
    const PlayerSkillTree* tree = world.tryGet<PlayerSkillTree>(player);
    const SkillSet* skills = tree ? &tree->skills : nullptr;
    std::array<int, kLoadoutActiveSlots> ordinal{};
    int occupied = 0;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        ordinal[static_cast<std::size_t>(i)] = occupied;
        const EquippedPetal slot = equippedPetal(registry, *loadout, i);
        if (slot.empty()) continue;
        const PetalConfig& config = registry.petal(slot.configIndex);
        // A noPhysics petal -- the cutters, third eye, antennae, observer -- is
        // worn on the flower, not carried on the ring, so it leaves no gap in
        // it. Any other count of zero still occupies one place, as the
        // reference's `stats.count || 1` does. A loose petal is not on the
        // ring at all, so it leaves no gap in it either.
        if (config.noPhysics || petalIsLooseBody(config)) continue;
        const int count =
            std::max(1, petalCopies(registry.petalStats(slot.configIndex, slot.rarity).count, skills));
        occupied += config.clumped ? 1 : count;
    }
    // A crown's loan takes the place after the bar's last, and keeps it open
    // while the lent petal reloads, as a broken slot keeps its own.
    const int lentOrdinal = occupied;
    if (ringState != nullptr && ringState->lent.active) ++occupied;
    // A bar of nothing but worn petals leaves the ring empty, but anything
    // they did spawn still has to be pinned to the flower below.
    const double wedge = occupied > 0 ? kTau / occupied : 0.0;

    for (const Entity petal : loadout->spawned) {
        PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        Transform* transform = world.tryGet<Transform>(petal);
        if (!instance || !transform) continue;
        const bool lent = instance->slot == kLentPetalSlot;
        // Bounded by the ACTIVE row, not the loadout: `ordinal` is only that
        // wide, and nothing outside it was ever spawned -- but a lent petal.
        if (!lent && instance->slot >= kLoadoutActiveSlots) continue;
        const PetalConfig& config = registry.petal(instance->configIndex);
        // Ground petals have no orbit. A latched Bramble follows its mob separately.
        if (petalIsLooseBody(config)) continue;
        const int subCount = std::max<int>(1, instance->subCount);
        // Worn on the flower rather than carried on the ring, and so never
        // laid out around a moon.
        const bool worn = config.noPhysics || config.hasFixedDirection;
        if (anchorSwitched && !worn) {
            instance->glideUntilMillis =
                std::max(instance->glideUntilMillis, nowMillis + kRingAnchorSwitchGlideMillis);
        }

        // A clumped slot's grains all sit on its one ring place and fan out
        // around it below; every other instance owns the next place along.
        const int ringSlot =
            lent ? lentOrdinal : ordinal[instance->slot] + (config.clumped ? 0 : instance->subIndex);
        const double offset = wedge * ringSlot;

        // A fixed-direction petal is pinned to the flower's facing and does not
        // travel with the ring.
        const double angle = config.hasFixedDirection ? wrapAngle(facing + config.fixedDirection)
                                                      : wrapAngle(spin + offset);
        // noPhysics petals are pure modifiers and emitters: they ride on the
        // flower instead of taking a place on the ring.
        // An egg holds the resting ring like a defendOnly petal: it hatches
        // pets, it does not swing, so a Third Eye or attacking does not carry
        // it out to the mobs (nor does a Lentil draw it, below).
        const bool holdsRing = config.defendOnly || isEggPetalId(config.id);
        const double base = holdsRing ? defendOnlyRadius : ringRadius;
        double reach = config.noPhysics ? 0.0 : base * rangeMultiplier(config);
        // The lunge rides ON TOP of the extended ring and only while the
        // button is down, which is where gardn puts it: a wing held at rest
        // sits in the ring with everything else, and only a swing makes it
        // come and go. Added rather than multiplied so it stays the same
        // distance for a giant flower as for a new one.
        if (attacking && reach > 0.0) {
            reach += lungeReach(config, nowMillis - instance->spawnedAtMillis);
        }

        Vec2 orbit = (worn ? wornCentre : centre) + Vec2::fromAngle(angle, reach);
        double facingAngle = angle;
        if (config.clumped && subCount > 1) {
            // Cluster spacing is a multiple of the petal's own radius, 1 unless
            // petals.json says otherwise. The reference states it as
            // `size * 20 * 0.5`, which is exactly the 10 x size a petal's body
            // already is, so by default the grains sit one radius out from the
            // slot centre -- and gardn authors the same figure as a flat
            // `clump_radius` of 10.
            const Body* body = world.tryGet<Body>(petal);
            const double spacing = (body ? body->radius : 0.0) * config.clumpSpacing;
            // gardn's grains: their first one points along the ring's clump
            // heading, the same bearing for every clump on the ring, which
            // turns at a fifth of the ring's own rate (kPetalClumpSpinShare).
            //
            // A clump that hangs off the ring is ours, not gardn's: it moves
            // its centre one spacing out and turns its first grain back toward
            // the flower, which lands that grain on the orbit and fans the
            // rest out past it.
            double first = ring->clumpSpin;
            if (config.clumpOutsideRing) {
                orbit += Vec2::fromAngle(angle, spacing);
                first = angle + kPi;
            }
            // The grain sits out along this bearing from the clump centre, so
            // this is the way it faces -- and the way its volley goes.
            const double sub = first + kTau * instance->subIndex / subCount;
            orbit += Vec2::fromAngle(sub, spacing);
            facingAngle = wrapAngle(sub);
        }
        transform->angle = angle;
        if (petalAimsNeedle(config)) {
            facingAngle = compassBearing(world, registry, *instance, transform->position,
                                         transform->realm, nowMillis);
        }
        instance->facingAngle = facingAngle;

        // Three position modes, as the reference has them. A petal with no
        // physics -- and every fixed-direction petal is one -- is snapped onto
        // its point and keeps no state: giving it the step would let it lag
        // behind the flower it is supposed to be painted on.
        //
        // A pearl is a fourth while its place on the ring is extended: off the
        // ring entirely, on the ground where it was shot to, and handed back to
        // the ring the tick it is recalled. "Extended" is the ring's actual
        // state as THIS petal rides it -- its gap, clamped for a defendOnly
        // petal as its radius is above -- rather than which buttons are down,
        // so the pearl goes out and comes in with the ring: attack and defend
        // held together is an extended ring, and so an extended pearl.
        const bool extended = (holdsRing ? defendOnlyGap : ring->gap) > kPetalOrbitRestGap;
        // A defendOnly petal stays in its place on the ring. Attraction would
        // draw it out toward a mob, which is the swing it never makes -- and a
        // petal that ignores mobs has no business being drawn to one either.
        // With a radius of zero it is drawn to nothing.
        // Nor a Heaviest, which holds its place and moves the mob instead.
        const double petalAttraction =
            holdsRing || config.ignoresMobs || petalShovesMobs(config) ? 0.0
                                                                                : attractionRadius;
        if (instance->ricochet.active &&
            flyRicochetPetal(world, petal, *instance, *transform, orbit, committedFlower,
                             instanceStats(registry, *instance).reloadMillis, nowMillis, dt)) {
            // Flight placement is complete; the usual wall resolution below still applies.
        } else if (config.noPhysics || config.hasFixedDirection) {
            transform->position = orbit;
        } else if (!(throwsFromOrbit(config) && flyThrownPetal(*instance, *transform, committed, angle,
                                                               pearlLeash, extended, nowMillis, dt))) {
            stepPetalPhysics(world, registry, *instance, *transform, wornCentre, orbit, petalAttraction,
                             aggregate.spinRate * ring->radius, nowMillis, dt);
        }

        // A petal that collides with the world is pushed back out of it, in
        // every one of the three modes: the reference resolves the finished
        // position rather than the orbit point, so a bulb dragged into a rock
        // slides along its face instead of orbiting through it. The velocity
        // into the wall goes with it, or the step drives the petal straight
        // back inside on the next tick.
        if (config.wallCollide && terrain != nullptr) {
            const double radius = registry.petalStats(instance->configIndex, instance->rarity).radius;
            const Vec2 resolved = terrain->resolveCircle(transform->position, radius, transform->realm);
            if (!(resolved == transform->position)) {
                transform->position = resolved;
                instance->ringVelocity = Vec2{};
            }
        }

        if (petalShovesMobs(config) && terrain != nullptr) {
            shoveMobsOffPetal(world, *terrain, registry, *instance, *transform);
        }
    }
}

// Time O(brambles), space O(1).
void PetalSystem::placeBrambles(World& world) {
    bindTo(world);
    brambles_->each([&](Entity petal, BrambleLatch& latch, Transform& at) {
        const Entity mob = latch.mob;
        if (mob == NULL_ENTITY) return;
        const auto [target, body] = world.tryGetPair<Transform, Body>(mob);
        if (!target || !body || target->realm != at.realm || !isStanding(world, mob) ||
            !world.has<MobTag>(mob) || world.has<Pet>(mob) || world.has<Intangible>(mob) ||
            !CombatSystem::canDamage(world, petal, mob)) {
            // Stay where the mob left it, ready to catch another.
            latch.mob = NULL_ENTITY;
            return;
        }
        at.position = target->position + latch.direction * body->radius;
    });
}

// Shove the mobs off petal.
// Time O(candidates + T), space O(S) (including query() and resolveCircle()).
void PetalSystem::shoveMobsOffPetal(World& world, const Terrain& terrain,
                                    const ContentRegistry& registry, const PetalInstance& instance,
                                    const Transform& transform) {
    const double radius = registry.petalStats(instance.configIndex, instance.rarity).radius;
    if (!(radius > 0.0)) return;
    // The attraction grid: every standing wild mob, filed under its own
    // radius, so a boss whose edge reaches the petal is found. It also files
    // the hostile NPCs, which never move and are left alone here.
    attractionGrid_.query(transform.realm, transform.position, radius, attractionCandidates_);
    for (const Entity mob : attractionCandidates_) {
        if (!world.isAlive(mob) || world.has<Dead>(mob) || !world.has<MobTag>(mob)) continue;
        if (!world.has<Motion>(mob)) continue; // a nest, a cactus: rooted
        Transform* at = world.tryGet<Transform>(mob);
        const Body* body = world.tryGet<Body>(mob);
        if (at == nullptr || body == nullptr || at->realm != transform.realm) continue;
        const Vec2 offset = at->position - transform.position;
        // A unit short of flush, so the pair still TOUCHES for the contact
        // pass and the Heaviest keeps hitting what it holds off.
        const double reach = radius + body->radius - 1.0;
        if (!(reach > 0.0)) continue;
        const double gapSq = offset.lengthSq();
        if (gapSq >= reach * reach) continue;
        const double gap = std::sqrt(gapSq);
        const Vec2 out = gap > 1e-9 ? offset * (1.0 / gap) : Vec2{1.0, 0.0};
        // Out to the Heaviest's edge and no further, and never into a wall:
        // a mob pinned against one stays where the wall lets it.
        const Vec2 moved = at->position + out * (reach - gap);
        at->position = terrain.resolveCircle(moved, kMobWallRadius, at->realm);
    }
}

// Advance the petal physics.
// Time O(n), space O(hits).
void PetalSystem::stepPetalPhysics(World& world, const ContentRegistry& registry,
                                   PetalInstance& instance, Transform& transform, Vec2 home, Vec2 orbit,
                                   double attractionRadius, double spinSpeed, double nowMillis,
                                   double dt) {
    Vec2 target = orbit;

    if (instance.homing) {
        // Rose, shell and orb fly home to deliver their burst, as gardn's burst
        // heal and shield do: aimed at the flower instead of the ring, and
        // pushed there flat-out rather than pulled (kPetalHomingPush), fast
        // enough to catch a running flower. The landing window in runActions
        // still pays out a dive that a wall holds off.
        target = home;
        // A heal given away flies to the flower it was given to.
        if (instance.homingTo != NULL_ENTITY && world.isAlive(instance.homingTo)) {
            if (const Transform* to = world.tryGet<Transform>(instance.homingTo)) target = to->position;
        }
    }

    // The scripted flights: a recalled pearl, the ring changing hands. Nothing
    // pulls a petal on one.
    if (instance.glideUntilMillis != 0.0 && nowMillis < instance.glideUntilMillis) {
        instance.attractedTo = NULL_ENTITY;
        const double approach = 1.0 - std::exp(-kPetalGlideRate * std::max(0.0, dt));
        const Vec2 glided = transform.position + (target - transform.position) * approach;
        // The glide still writes a velocity, so the step picks up the motion
        // already under way when the window closes instead of starting cold.
        instance.ringVelocity = dt > 0.0 ? (glided - transform.position) / dt : Vec2{};
        transform.position = glided;
        return;
    }
    instance.glideUntilMillis = 0.0;

    // Attraction -- ours; gardn has none. A mob in reach of the petal's place
    // on the ring takes it: the target becomes a point on the mob's edge, at
    // the petal's own bearing from it when the mob took it, so the petal is
    // drawn straight in. From there it slides along the edge after its place
    // on the ring, held back by friction, until its place is out of reach or
    // the mob dies.
    const Entity mob = instance.homing
                           ? NULL_ENTITY
                           : attractor(world, orbit, transform.realm, attractionRadius,
                                       instance.attractedTo);
    if (mob != NULL_ENTITY) {
        const Vec2 centre = world.get<Transform>(mob).position;
        const double radius = world.get<Body>(mob).radius;
        const double edge = radius > 0.0 ? radius : kMobBaseRadius;
        if (mob != instance.attractedTo) {
            const Vec2 from = transform.position - centre;
            instance.attractedBearing = std::atan2(from.y, from.x);
        } else {
            // Then it slides along the edge toward its place on the ring,
            // against friction (kPetalMobFriction): the share of the pull that
            // presses it into the mob holds it back, and it rides along as
            // the mob moves.
            const Vec2 normal = Vec2::fromAngle(instance.attractedBearing, 1.0);
            const Vec2 tangent{-normal.y, normal.x};
            const Vec2 pull = orbit - (centre + normal * edge);
            const double along = pull.x * tangent.x + pull.y * tangent.y;
            const double pressing = std::max(0.0, -(pull.x * normal.x + pull.y * normal.y));
            const double free = std::max(0.0, std::fabs(along) - kPetalMobFriction * pressing);
            // Capped by how fast the ring turns either way -- a yin yang turns
            // it backwards, and a stopped ring still lets it slide.
            const double cap = std::max(std::fabs(spinSpeed), kPetalMobSlideMinSpeed);
            const double slide = std::min(free * kPetalMobSlideRate, cap) * std::max(0.0, dt);
            instance.attractedBearing =
                wrapAngle(instance.attractedBearing + std::copysign(slide, along) / edge);
        }
        target = centre + Vec2::fromAngle(instance.attractedBearing, edge);
    }
    instance.attractedTo = mob;

    // gardn's step, once per tick that has passed: keep a share of the
    // velocity, add a share of the gap -- or, homing, the flat push -- and move
    // by the velocity. In gardn's units, distance per tick, and run as whole
    // ticks rather than stretched to a long one, because stretching it is not
    // stable: a 0.1 s catch-up tick scaled up in one go flings the petal off.
    // The ordinary tick is one step.
    const double elapsedTicks = std::max(0.0, dt) / net::kTickSeconds;
    const int steps = dt > 0.0 ? std::clamp(static_cast<int>(std::lround(elapsedTicks)), 1, 4) : 0;
    Vec2 perTick = instance.ringVelocity * net::kTickSeconds;
    // A petal a mob has is flown there at no more than kAttractedPetalMaxSpeed.
    const double maxPerTick =
        mob != NULL_ENTITY
            ? std::min(std::max(kAttractedPetalMaxSpeed, 2.0 * spinSpeed),
                       kAttractedPetalTopSpeed) * net::kTickSeconds
            : 0.0;
    for (int step = 0; step < steps; ++step) {
        const Vec2 gap = target - transform.position;
        Vec2 acceleration = gap * kPetalPull;
        if (instance.homing) {
            const double distance = gap.length();
            acceleration = distance > 0.0 ? gap * (kPetalHomingPush / distance) : Vec2{};
        }
        perTick = perTick * kPetalFriction + acceleration;
        if (maxPerTick > 0.0 && perTick.lengthSq() > maxPerTick * maxPerTick) {
            perTick = perTick * (maxPerTick / perTick.length());
        }
        transform.position += perTick;
    }
    instance.ringVelocity = perTick / net::kTickSeconds;

    // Defence in depth. If the integrator ever does go non-finite, a petal
    // stranded at NaN is invisible and unkillable forever; snapping it back on
    // its target costs one frame of motion.
    if (!std::isfinite(transform.position.x) || !std::isfinite(transform.position.y)) {
        transform.position = target;
        instance.ringVelocity = Vec2{};
    }
}

// ---------------------------------------------------------------------------
// Per-petal actions
// ---------------------------------------------------------------------------

// Run the actions.
// Time O(entities + T), space O(S).
void PetalSystem::runActions(World& world, const ContentRegistry& registry, Entity player,
                             double nowMillis, double dt) {
    world.ensure<ShieldState>(player);
    // Ahead of every pointer into the flower's columns, because a scripted
    // effect is allowed to write to the flower and the queues were filled while
    // the slot pass held those columns open.
    drainBehaviourQueues(world, registry, player, nowMillis);

    const Loadout* loadout = world.tryGet<Loadout>(player);
    if (!loadout || !world.has<PetalSlotState>(player)) return;
    const PlayerInput* input = world.tryGet<PlayerInput>(player);
    const bool defending = input && input->current.defending();
    const bool attacking = input && input->current.attacking() && !defending;

    // Snapshotted because an action creates entities, and a petal's slot state
    // is reached through the player's columns while that happens.
    actionList_ = loadout->spawned;

    // Where this tick's bubble pops have already thrown the flower.
    //
    // A ring of bubbles all pop on the same tick, and each one shoves the
    // flower clear of ITSELF -- so read every bearing off the same standing
    // centre and a symmetric ring cancels to nothing. It did not cancel while
    // the pop was a teleport: each dash moved the flower before the next petal
    // was looked at, so the second bubble found itself behind a flower already
    // on its way out and pushed it further along. That chain is the stacking
    // players have, and it survives the move to momentum by carrying the
    // displacement the pops have BOUGHT rather than the ground they have
    // covered -- the flower itself does not move until movement spends the
    // impulse next tick.
    Vec2 popDisplacement{0, 0};
    // What a pop throws: the moon, while the ring is laid out around one.
    // Looked up once -- nothing in this loop puts a moon out or takes one in --
    // and every pop reads its bearing off it, as it would off the flower.
    // Check the thrown body.
    // Callback time O(slots), space O(1).
    const Entity thrownBody = [&] {
        const Entity anchor = ringAnchorOf(world, player);
        return anchor != NULL_ENTITY ? anchor : player;
    }();

    for (const Entity petal : actionList_) {
        PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        const Transform* transform = world.tryGet<Transform>(petal);
        if (!instance || !transform || instance->slot >= kLoadoutSlots) continue;

        const PetalConfig& config = registry.petal(instance->configIndex);
        const PetalStats stats = instanceStats(registry, *instance);

        if (config.passiveHealRadius > 0.0 && stats.passiveHealPerSecond > 0.0) {
            healNearbyFlowers(world, playerList_, player, *transform, config.passiveHealRadius,
                              stats.passiveHealPerSecond * dt, nowMillis);
        }

        // Scripted behaviour comes first: a petal that parks until it touches
        // something is armed by contact rather than by a timer, and lightning
        // has no timed action at all to reach the gate further down.
        const PetalBehaviour behaviour = behaviourOf(config.id);
        if (behaviour.waitsForCollision && !instance->collisionFired &&
            touchesMob(world, transform->realm, transform->position, stats.radius)) {
            // Armed BEFORE firing: the effect is allowed to destroy this very
            // petal, which moves the instance out from under the pointer.
            instance->collisionFired = true;
            runBehaviour(world, registry, player, petal, instance->configIndex, stats, instance->rarity,
                         transform->position, PetalTrigger::Collision, nowMillis);
            continue;
        }

        // The flower cracks open on the first mob it brushes, whatever that
        // mob's damage was. The reference does it inside the contact loop, one
        // line after the hit it just dealt, so the crack costs the petal
        // nothing it had already earned: zeroing its health hands the slot to
        // the ordinary break path and the 50-second reload with it.
        if (config.id == "flower" && !instance->collisionFired &&
            touchesMob(world, transform->realm, transform->position, stats.radius)) {
            // Armed before the crack, which may summon and therefore may move
            // the instance out from under this pointer.
            instance->collisionFired = true;
            crackFlowerPetal(world, registry, player, petal, instance->slot, instance->rarity,
                             transform->position, nowMillis);
            continue;
        }

        // Yggdrasil raises a corpse it is carried over, and is spent doing it.
        // Not gated on PvP, on extension or on any action window: the reference
        // runs this for every live instance, every tick.
        if (config.id == "yggdrasil" &&
            revivePlayerNear(world, player, transform->realm, transform->position, nowMillis,
                             instance->rarity)) {
            // Zeroed rather than destroyed, as the reference does it, so the
            // slot's ordinary break path pays the reload: a revive costs the
            // petal exactly what a mob killing it would.
            if (Health* health = world.tryGet<Health>(petal)) health->current = 0.0;
            continue;
        }

        // A glitch from eternal up heals its wearer's own pets on contact,
        // with the heal its negative damage used to hand enemy mobs, on its
        // ordinary hit interval. Not gated on extension: a glitch never swings
        // out, and the pets it meets are the ones near the flower.
        // With no interval of its own it heals on the contact pace
        // (kContactPacePerSecond), not once a tick. A heal, not damage, so
        // not on the damage clock (kContactBitesPerSecond).
        const bool healPaced = stats.damageIntervalMillis > 0.0;
        if (stats.healsOwnPets && stats.damage < 0.0 && nowMillis >= instance->nextActionMillis &&
            (healPaced || paceClock_.bites())) {
            const Body* body = world.tryGet<Body>(petal);
            const double reach = body != nullptr ? body->radius : stats.radius;
            if (healOwnPetsTouching(world, player, transform->realm, transform->position, reach,
                                    -stats.damage, nowMillis)) {
                instance->nextActionMillis =
                    nowMillis +
                    (healPaced ? std::max(stats.damageIntervalMillis, kContactPaceMillis) : 0.0);
            }
        }

        // Extension consumes web and pollen immediately. Web stays at its
        // neutral orbit while attacking and is thrown 620 units along its own
        // bearing; defending plants it where the pulled-in ring put it.
        if (attacking || defending) {
            if (stats.webRadius > 0.0) {
                Vec2 at = transform->position;
                if (attacking)
                    at += Vec2::fromAngle(transform->angle,
                                          kWebThrowDistance * adminReachScale(instance->rarity));
                emitGroundEffect(
                    world, player, at, GroundEffectKind::Web, stats.webRadius, 0.0,
                    instance->rarity == Rarity::Admin ? kAdminWebSlowFactor : kWebSlowFactor,
                    instance->rarity, kWebLifetimeSeconds * adminReachScale(instance->rarity));
                world.add<Dead>(petal, Dead{player});
                continue;
            }
            if (config.id == "pollen") {
                double damage = stats.damage;
                if (const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(player)) {
                    damage *= modifiers->petalDamageScale;
                }
                // One hit per mob for the puff's whole life, so a grain is
                // worth its listed damage. The old 500 ms re-bite made each
                // grain hit up to ten times, and with a fresh puff every
                // reload stacked under the flower, a mob on it took ~7x the
                // listed damage per grain.
                const double lifetimeSeconds =
                    kPollenLifetimeSeconds * adminReachScale(instance->rarity);
                // It lands with the health the grain had in orbit -- its tier's
                // and the Petal Health talent's, less anything already taken
                // -- and the mobs it bites wear that down (CombatSystem's
                // field pass). It used to be a field nothing could touch.
                const Health* grain = world.tryGet<Health>(petal);
                const double health = grain != nullptr ? grain->current : stats.health;
                const Entity puff = emitGroundEffect(
                    world, player, transform->position, GroundEffectKind::Poison,
                    stats.size * kPollenRadiusPerSize * adminReachScale(instance->rarity), 0.0, 1.0,
                    instance->rarity, lifetimeSeconds, damage, lifetimeSeconds * 1000.0);
                if (puff != NULL_ENTITY) {
                    GroundEffect& field = world.get<GroundEffect>(puff);
                    field.elemental = config.elementalHit();
                    if (health > 0.0) field.health = health;
                }
                world.add<Dead>(petal, Dead{player});
                continue;
            }
        }

        // Rose and shell charge in orbit, fly home only when useful, deliver
        // on body contact, and are consumed into the normal reload path.
        if (stats.heal > 0.0 || stats.shield > 0.0 || stats.mana > 0.0) {
            // Re-read per petal rather than held across the loop: raising a
            // corpse moves that flower into the living archetype, and every
            // column the player owns can move with it.
            ShieldState& shield = world.get<ShieldState>(player);
            const Health* ownerHealth = world.tryGet<Health>(player);
            // A locked flower does not even CALL its rose home: gardn refuses
            // the charge itself (Process/Petal.cc asks `dandy_ticks == 0`
            // beside the health test), so the petal stays in orbit and is
            // still there when the lockout lapses rather than being spent on
            // a heal that lands nothing.
            //
            // A full bar is still worth a dive to a flower wearing an amulet:
            // the whole burst spills and part of it lands as shield
            // (CombatSystem::landHeal), so the rose is useful for as long as
            // that shield is below the cap landHeal tops it up to.
            const PlayerModifiers* ownerModifiers = world.tryGet<PlayerModifiers>(player);
            const bool overhealUseful = ownerHealth && ownerModifiers &&
                                        ownerModifiers->overhealShield > 0.0 &&
                                        shield.amount < ownerHealth->max;
            const bool wantsHeal = stats.heal > 0.0 && ownerHealth && ownerHealth->alive() &&
                                   (ownerHealth->current < ownerHealth->max || overhealUseful) &&
                                   !CombatSystem::healingBlocked(world, player, nowMillis);
            // Absorbed as a rose is: a shell flies home whenever the shield is
            // below the flower's max health, and ADDS its figure on delivery,
            // capped at that max (gardn Process/Petal.cc).
            const double shieldCap = ownerHealth ? ownerHealth->max : 0.0;
            const bool wantsShield =
                stats.shield > 0.0 && ownerHealth && ownerHealth->alive() && shield.amount < shieldCap;
            // Mana is delivered on the same path for the same reason healing
            // is: an orb that flew home on a full pool would spend itself and
            // reload for nothing. A flower with no pool at all never wants it,
            // which is what keeps an orb worn without a magic flower orbiting
            // rather than cycling.
            const ManaPool* pool = world.tryGet<ManaPool>(player);
            const bool wantsMana =
                stats.mana > 0.0 && pool != nullptr && pool->max > 0.0 && pool->current < pool->max;
            // A full flower's heal goes to a hurt flower near it instead: the
            // nearest living one within kHealShareRange that the flower is not
            // fighting, whose healing is not blocked. Kept while it still
            // needs it, so the rose does not swap mid-dive.
            Entity giftTo = NULL_ENTITY;
            if (stats.heal > 0.0 && !wantsHeal && !wantsShield && !wantsMana && ownerHealth &&
                ownerHealth->alive() && ownerHealth->current >= ownerHealth->max) {
                const Transform* self = world.tryGet<Transform>(player);
                auto needs = [&](Entity other) {
                    if (other == player || !world.isAlive(other) || !world.has<PlayerTag>(other)) return false;
                    const Health* h = world.tryGet<Health>(other);
                    const Transform* at = world.tryGet<Transform>(other);
                    if (!h || !h->alive() || h->current >= h->max || !at || !self) return false;
                    if (at->realm != self->realm ||
                        distanceSq(at->position, self->position) > kHealShareRange * kHealShareRange) {
                        return false;
                    }
                    return !CombatSystem::canDamage(world, player, other) &&
                           !CombatSystem::healingBlocked(world, other, nowMillis);
                };
                if (instance->homingTo != NULL_ENTITY && needs(instance->homingTo)) {
                    giftTo = instance->homingTo;
                } else if (self) {
                    double nearest = kHealShareRange * kHealShareRange;
                    for (const Entity other : playerList_) {
                        if (!needs(other)) continue;
                        const double gap = distanceSq(world.get<Transform>(other).position, self->position);
                        if (gap <= nearest) { nearest = gap; giftTo = other; }
                    }
                }
            }
            instance->homingTo = giftTo;
            const double charge = std::max(
                0.0, stats.mana > 0.0 ? stats.manaChargeMillis : stats.healChargeMillis);
            const bool wasHoming = instance->homing;
            instance->homing = nowMillis - instance->spawnedAtMillis >= charge &&
                               (wantsHeal || wantsShield || wantsMana || giftTo != NULL_ENTITY);
            // The dive's own clock, started on the tick it begins. A petal
            // that gives up homing -- the flower was healed by something else,
            // the pool filled -- goes back to the ring and starts a fresh
            // window next time it is called in.
            if (!instance->homing) {
                instance->homingSinceMillis = 0.0;
            } else if (!wasHoming) {
                instance->homingSinceMillis = nowMillis;
            }
            if (instance->homing) {
                const Entity receiver = giftTo != NULL_ENTITY ? giftTo : player;
                const Transform* owner = world.tryGet<Transform>(receiver);
                const Body* ownerBody = world.tryGet<Body>(receiver);
                // Body to body, so the petal's own radius counts -- measuring
                // only to the flower's centre left the dive a petal-radius
                // short of contact. A homing petal chasing a running flower
                // settles at a standing lag (a first-order glide never quite
                // arrives at a moving target), and that shortfall put the
                // flower's edge just outside the test: the burst then never
                // landed on contact and had to wait out the timeout below, so
                // every heal on the move came a beat late or, if the bar
                // filled in that beat, not at all. Counting the petal's body
                // closes the gap and it lands the moment the two touch.
                const double contact =
                    (ownerBody ? ownerBody->radius : kPlayerBaseRadius) + stats.radius;
                const bool touched =
                    owner && distanceSq(transform->position, owner->position) <= contact * contact;
                // Absorbed anyway. Contact is the normal way a burst is
                // spent, but a wall can hold the petal off for as long as
                // the flower stands behind it, and then the petal
                // would be stranded mid-dive forever -- no heal, and a slot
                // that never reloads because the petal never died. Waiting
                // out the window is the same delivery without the touch.
                const bool overdue =
                    nowMillis - instance->homingSinceMillis >= kPetalHomingTimeoutMillis;
                if (touched || overdue) {
                    if (giftTo != NULL_ENTITY) {
                        const PlayerSkillTree* tree = world.tryGet<PlayerSkillTree>(player);
                        const double scale = tree ? tree->skills.effectScale(SkillId::Healing) : 1.0;
                        healPlayer(world, giftTo, stats.heal * scale, nowMillis);
                    } else if (wantsHeal) {
                        const PlayerSkillTree* tree = world.tryGet<PlayerSkillTree>(player);
                        const double scale = tree ? tree->skills.effectScale(SkillId::Healing) : 1.0;
                        healPlayer(world, player, stats.heal * scale, nowMillis);
                    } else if (wantsShield) {
                        shield.amount = std::min(shield.amount + stats.shield, shieldCap);
                    } else if (wantsMana) {
                        restoreMana(world, player, stats.mana);
                    }
                    world.add<Dead>(petal, Dead{player});
                }
                continue;
            }
        }

        // A shovel goes off as soon as the ring is pulled in, as a bubble
        // does, and takes its flower underground for its (flat) time: florr's
        // "Becomes untargetable but unable to use petals for a limited time".
        // Spent into the ordinary reload.
        if (petalBurrows(config) && defending) {
            if (Afflictions* afflictions = world.tryGet<Afflictions>(player)) {
                afflictions->burrowed = true;
                afflictions->burrowedUntilMillis =
                    std::max(afflictions->burrowedUntilMillis, nowMillis + stats.burrowMillis);
                // The ring's reloads stop here (holdReloads), this shovel's
                // own included: it starts reloading when the flower surfaces.
                afflictions->reloadsHeldAtMillis = nowMillis;
                const std::uint8_t popped = instance->slot;
                world.add<Dead>(petal, Dead{player});
                // Every other petal on the bar is spent with it: the flower
                // surfaces with the whole loadout to reload, and none of it --
                // a second shovel least of all -- is left loaded to act the
                // moment it is up. A slot already reloading keeps what it had
                // left. Each reload is held underground (holdReloads), so it
                // runs from the moment the flower surfaces.
                for (int i = 0; i < kLoadoutActiveSlots; ++i) {
                    if (i == popped) continue;
                    spendSlot(world, registry, player, static_cast<std::uint8_t>(i), nowMillis, false);
                }
                // The rest of the ring goes underground with the flower: it
                // is cleared next tick (run), so nothing else acts now.
                break;
            }
            continue;
        }

        // Bubble pops as soon as the ring is pulled in and propels the flower,
        // then pays its rarity-scaled reload.
        if ((config.id == "bubble" || config.id == "magic_bubble") && defending) {
            // Its secondary reload: a fresh plain bubble sits on the ring a
            // beat before it may pop.
            if (config.id == "bubble" &&
                nowMillis - instance->spawnedAtMillis < bubbleArmMillis(instance->rarity)) {
                continue;
            }
            // The body the burst throws: the flower, or the moon its ring is
            // laid out around -- the user's rule: a moon is boosted in the
            // flower's place.
            Transform* owner = world.tryGet<Transform>(thrownBody);

            // Where the burst throws the flower, and the one thing that is not
            // shared between the two petals.
            //
            // A plain bubble is a thing that went off: it shoves the flower
            // clear of ITSELF, so the bearing is read off the ring and a player
            // steers it by choosing which side of the ring to pop from.
            //
            // The magic one is STEERED. It throws the flower the way the
            // player is already asking to go, which makes it a dash rather
            // than a shove -- and with no direction asked for there is nothing
            // to steer, so the burst is held rather than spent on a bearing
            // the player did not choose. Held, not wasted: the petal stays in
            // the ring at full charge, and goes the instant a key is pressed.
            // The pop itself is free; its mana was paid when it spawned.
            Vec2 push;
            if (config.id == "magic_bubble") {
                const double strength = input != nullptr ? input->current.moveStrength : 0.0;
                if (!(strength > 0.0)) continue;
                // The bearing alone, never the strength: a dash is a fixed
                // distance, and scaling it by how far an analogue stick
                // happens to be pushed would make the same petal a different
                // petal on a controller.
                push = Vec2::fromAngle(input->current.moveAngle, 1.0);
            } else if (owner != nullptr) {
                push = owner->position + popDisplacement - transform->position;
            }

            Motion* motion = world.tryGet<Motion>(thrownBody);
            if (owner != nullptr && motion != nullptr && push.lengthSq() > 0.0) {
                // gardn's reach at every tier: a better bubble reloads faster
                // and throws no further.
                const double reach = kBubblePopDistance * adminReachScale(instance->rarity);
                const Vec2 bearing = push.normalized();
                // Added to the velocity the flower already has, as the
                // reference adds it: a pop taken while running carries the run
                // with it, and one taken into the run's own heading is the
                // faster for it.
                motion->velocity += bearing * popImpulse(reach, dt);
                // Capped as it accumulates rather than once at the end: the
                // ring's bubbles pop one after another in this loop, and the
                // chain above reads the flower's heading off what the previous
                // ones bought.
                if (dt > 0.0) {
                    motion->velocity = motion->velocity.clampedLength(kMaxPopTickTravel / dt);
                }
                popDisplacement += bearing * reach;
            }
            world.add<Dead>(petal, Dead{player});
            continue;
        }

        if (!hasTimedAction(config, stats)) continue;

        // A projectile is asked before the defend-only gate below, because a
        // defend-only shooter fires on EITHER input: peas and grapes split on
        // attack and on defend alike. Defend-only is what keeps them from
        // swinging out with the ring -- gardn's `defend_only` -- not what
        // decides when they shoot. Every other shooter fires on attack only.
        const bool shooting = attacking || (config.defendOnly && defending);
        if (config.projectile.present && shooting && nowMillis >= instance->nextProjectileMillis) {
            // No mana is asked here: a magic missile paid for itself when it
            // spawned, and the shot it is spent on is free.
            //
            // The same cooldown the break path pays, on the same talent: a
            // missile petal's reload IS its rate of fire, so a tree that halves
            // one and leaves the other would cap the ring at the slower of two
            // numbers that are meant to be one.
            instance->nextProjectileMillis =
                nowMillis + reloadMillisFor(stats, reloadScaleOf(world, registry, player));
            // Read before the volley: firing is structural, and spending the
            // petal below moves the instance out from under the pointer.
            const std::uint8_t firedSlot = instance->slot;
            const std::uint8_t firedSub = instance->subIndex;
            if (fireProjectiles(world, player, petal, config, stats, instance->configIndex,
                                instance->rarity)) {
                // The shot IS the petal leaving the ring: firing spends it, the
                // same way being thrown spends web and pollen, and the
                // reference launches the petal ITSELF as the missile. So it
                // leaves without a death fade (PetalInstance::launched).
                if (PetalInstance* launched = world.tryGet<PetalInstance>(petal)) {
                    launched->launched = true;
                }
                spendPetal(world, registry, player, petal, firedSlot, firedSub, stats, nowMillis);
                continue;
            }
        }

        // Other defend-only actions (notably web) fire only while pulled in.
        // Burst heal/shield was handled above because it homes when useful,
        // independently of the current input, as in the reference ring.
        if (config.defendOnly && !defending) continue;
        if (!hasNonProjectileAction(config, stats)) continue;
        if (nowMillis < instance->nextActionMillis) continue;

        // Armed before acting: the actions below create entities, and the
        // instance pointer is not worth carrying across that.
        instance->nextActionMillis = nowMillis + actionIntervalMillis(config, stats, instance->rarity);
        const Vec2 at = transform->position;
        const Rarity rarity = instance->rarity;
        const auto slot = instance->slot;
        const std::uint16_t configIndex = instance->configIndex;

        if (config.radiation.present) {
            // The field is re-laid at the petal's feet every interval rather
            // than parented to it: a ground effect has no transform to follow,
            // and a patch that expires on the interval tracks the ring for free.
            //
            // The pulse is one blow, dealt the tick the cloud is laid, to every
            // mob and flower in it, weaker the further it stands from the
            // petal (see tickGroundEffects). No drip: what stands for the rest
            // of the cloud's life is the glow and the wearer's own bite.
            const double interval = std::max(config.radiation.intervalMillis, kContactPaceMillis);
            double pulse = stats.damage;
            if (const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(player)) {
                pulse *= modifiers->petalDamageScale;
            }
            const Entity cloud = emitGroundEffect(world, player, at, GroundEffectKind::Radiation,
                                                  config.radiation.radius * adminReachScale(rarity),
                                                  0.0, 1.0, rarity, interval / 1000.0, pulse, interval);
            if (GroundEffect* field = world.tryGet<GroundEffect>(cloud)) {
                field->elemental = config.elementalHit();
                // The same boosted pulse is what the wearer is poisoned
                // against: a stronger uranium is stronger both ways.
                //
                // Except while a moon is out: the ring, this petal with it,
                // orbits the moon rather than the flower, and a uranium on a
                // moon puts no bite on its wearer. A worn petal still rides
                // the flower, so it is not on the moon.
                const bool onMoon =
                    thrownBody != player && !config.noPhysics && !config.hasFixedDirection;
                field->poisonDurationMillis =
                    config.radiation.poisonDurationMillis * adminEffectScale(rarity);
                field->ownerPoisonPerSecond =
                    rarity == Rarity::Admin || onMoon ? 0.0 : pulse * config.radiation.selfPoisonScale;
            }
        }
        if (config.hatchesPets()) {
            // Read before any hatch: a hatch is a create, and may move the
            // instance's column out from under `instance`.
            const std::uint8_t eggSub = instance->subIndex;
            // Looked up here rather than carried down the loop: raising a
            // corpse moves a flower between archetypes, and the player's
            // columns move with it.
            if (config.petLifetimeMillis > 0.0) {
                // A timed summon does not stack: only the best copy on the bar
                // (bestCopySlot) hatches, and every other magic stick is a
                // plain petal on the ring. Without this, a bar of sticks would
                // pour out a storm per stick per action.
                const Loadout* worn = world.tryGet<Loadout>(player);
                // Look up the petal equipped in this slot.
                // Callback time O(items * bytes), space O(bytes).
                const bool summons = worn != nullptr && bestCopySlot(configIndex, [&](int i) {
                                                            return equippedPetal(registry, *worn, i);
                                                        }) == static_cast<int>(slot);
                if (summons) {
                    summonTimedPets(world, registry, player, slot, config, stats, rarity,
                                    world.get<PetalSlotState>(player), nowMillis);
                }
            } else if (maintainPets(world, registry, player, slot, config, stats, rarity,
                                    world.get<PetalSlotState>(player)) &&
                       eggBreaksOnHatch(config)) {
                // The egg is used up by the hatch (user's rule, 2026-12-15):
                // it breaks into its ordinary reload while the pet is out,
                // rather than sitting on the ring as one more petal. Its pets
                // stay -- a broken egg never recalls them.
                spendPetal(world, registry, player, petal, slot, eggSub, stats, nowMillis);
            }
        }
        if (behaviour.intervalMillis > 0.0) {
            runBehaviour(world, registry, player, petal, configIndex, stats, rarity, at,
                         PetalTrigger::Interval, nowMillis);
        }
    }
}

// Spend the petal.
// Time O(items * bytes), space O(bytes).
void PetalSystem::spendPetal(World& world, const ContentRegistry& registry, Entity player, Entity petal,
                             std::uint8_t slotId, std::uint8_t subIndex, const PetalStats& stats,
                             double nowMillis) {
    if (Health* health = world.tryGet<Health>(petal)) {
        // Zeroed rather than destroyed, exactly as yggdrasil's revive spends
        // its petal: the slot's ordinary break path is then what takes the
        // instance off the ring and pays the reload, and that path is already
        // the one that reloads an independent clump per grain -- each pea on
        // its own shot -- and a shared pool once for the slot.
        //
        // Not Dead: the server reaps a Dead entity at the END of this tick, so
        // the grain would be gone before the fold that stamps its timer ever
        // saw it, and it would come back with no reload at all.
        health->current = 0.0;
        return;
    }

    // A petal with no health pool at all -- gas and rainbow, whose JSON health
    // is null -- has no break path to fall through. Nothing would take it off
    // the ring and nothing would stamp its slot, so it would stand there and
    // fire again the moment its shot timer came round. Do both by hand.
    world.add<Dead>(petal, Dead{player});
    Loadout* loadout = world.tryGet<Loadout>(player);
    PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    if (loadout == nullptr || state == nullptr || slotId >= kLoadoutActiveSlots) return;
    PetalSlotState::Slot& slotState = state->slots[slotId];
    const double reload = reloadMillisFor(stats, reloadScaleOf(world, registry, player));
    if (slotState.independent) {
        // One grain at a time, on the same array the break path stamps.
        if (subIndex < slotState.instanceReadyAtMillis.size()) {
            slotState.instanceReadyAtMillis[subIndex] = nowMillis + reload;
        }
        return;
    }
    LoadoutSlot& slot = loadout->slots[slotId];
    slot.broken = true;
    slot.reloadReadyAtMillis = nowMillis + reload;
}

// Fire the projectiles.
// Time O(items + T), space O(S) (including assignNetId()).
bool PetalSystem::fireProjectiles(World& world, Entity player, Entity petal, const PetalConfig& config,
                                  const PetalStats& stats, std::uint16_t configIndex, Rarity rarity) {
    const ProjectileSpec& spec = config.projectile;
    // A shot with no speed or no reach is not a volley, it is an entity that
    // expires where it was born.
    if (spec.speed <= 0.0 || spec.distance <= 0.0) return false;

    const Transform* origin = world.tryGet<Transform>(petal);
    if (!origin) return false;
    const Vec2 from = origin->position;
    // The INSTANCE's facing, not the slot's: the grains of a clump each sit out
    // on their own sub-bearing and each fires down it, so four peas leave in
    // four directions instead of stacking on one. Reported by the ring step
    // rather than recomputed here, so the two cannot drift apart.
    const PetalInstance* shooter = world.tryGet<PetalInstance>(petal);
    const double heading = shooter != nullptr ? shooter->facingAngle : origin->angle;
    const Faction* ownerFaction = world.tryGet<Faction>(player);
    const Faction faction = ownerFaction ? *ownerFaction : Faction{Team::Players, false};
    // Baked in at spawn because a shot outlives the ring that fired it: the
    // reference stamps the flower's petal-damage multiplier onto the volley
    // when it leaves, and nothing re-reads the shooter afterwards.
    const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(player);
    const double damage = stats.damage * (modifiers ? modifiers->petalDamageScale : 1.0);

    // A shot is a scale model of the flower that fired it. The petal states
    // the shot's size at a STOCK flower, and a flower that has grown -- a
    // level, a size-changing petal -- fires proportionally bigger ones. Stated
    // against the body radius rather than against the modifier that produced
    // it so that every future way of growing a flower is inherited for free.
    //
    // The shot's own calibre comes off the petal's `size` stat and not off its
    // radius, which is what the reference does and what keeps a volley where
    // it was when the petal's body changed scale.
    const Body* ownerBody = world.tryGet<Body>(player);
    const double ownerScale = ownerBody != nullptr && kPlayerBaseRadius > 0.0
                                  ? std::max(0.05, ownerBody->radius / kPlayerBaseRadius)
                                  : 1.0;
    const double shotRadius = std::max(1.0, stats.size * kProjectileRadiusPerSize * ownerScale);
    // The same calibre at a stock flower. The weave is stated against it, so a
    // grown shot draws the stock shot's curve at a larger size.
    const double stockShotRadius = std::max(1.0, stats.size * kProjectileRadiusPerSize);
    const double calibreScale = shotRadius / stockShotRadius;
    // Speed does NOT ride the calibre. `speed` in petals.json is what the shot
    // flies at, full stop: a grown flower fires a wider pea at the same pace,
    // not a faster one. Size and speed are separate knobs and the file is the
    // only authority on the second.
    // Both through shot_range.h, which the wall and the mob a carrot meets
    // read as well: a flower's shot flies kPlayerShotRangeScale times its
    // petal's authored reach.
    const double shotSpeed = petalShotSpeed(spec, rarity);
    const double shotDistance = petalShotRange(spec, rarity);

    // The flower's own motion is NOT carried into the volley. A shot leaves
    // along the bearing its petal was pointing down, at the speed the petal
    // states, whatever the flower was doing: adding the flower's velocity bent
    // every volley toward wherever the player happened to be walking, so a
    // carrot thrown forward while strafing went off at an angle no petal was
    // aiming at.
    const Transform* ownerAt = world.tryGet<Transform>(player);
    const Realm realm = ownerAt != nullptr ? ownerAt->realm : Realm::Overworld;

    // The pool that makes a shot penetrate. It is the petal's own health,
    // graded at the tier it was fired at, so nothing new has to be tuned: a
    // petal that survives a mob's bite survives shooting through the same mob.
    const double shotHealth =
        stats.breakable && stats.health > 0.0 ? stats.health : kProjectileDefaultHealth;

    const int count =
        rarity == Rarity::Admin ? std::min(32, std::max(1, spec.count) * 3) : std::max(1, spec.count);
    const double spacing = spec.shotSpacing(count);
    const double first = heading - spacing * (count - 1) * 0.5;

    for (int i = 0; i < count; ++i) {
        const double angle = wrapAngle(first + spacing * i);
        Projectile projectile;
        projectile.owner = player;
        projectile.creditTo = player;
        projectile.damage = damage;
        projectile.remainingDistance = shotDistance;
        projectile.petalConfigIndex = configIndex;
        projectile.rarity = rarity;
        if (shooter != nullptr) projectile.slot = shooter->slot;
        projectile.seekRange = spec.seekRange;
        projectile.seekCone = spec.seekCone;
        // A petal that fires ITSELF is its own ammunition, so the weave comes
        // off the same config either way. Stated against the shot's radius,
        // which is where the flower's own growth already landed.
        //
        // The wavelength has to grow with the calibre the same way, or a grown
        // shot swings a bigger amplitude between crossings spaced for a stock
        // one -- a buzz rather than the same curve at a larger size. Wavelength
        // is speed over frequency and speed no longer grows with the shot, so
        // the pitch is what has to carry it: dividing the authored frequency by
        // the calibre is what keeps the shape.
        projectile.waveAmplitude = config.waveAmplitude * shotRadius;
        projectile.waveFrequency = config.waveFrequency / calibreScale;
        projectile.bouncesOffWalls = petalShotBounces(config);
        const Entity shot = prefab::projectile(
            world, projectile, Transform{from, angle, realm}, Motion{Vec2::fromAngle(angle, shotSpeed)},
            faction, shotRadius, shotHealth, Lifetime{shotDistance / shotSpeed});
        assignNetId(world, shot);
    }
    return true;
}

// Emit the ground effect.
// Time O(T), space O(S) (including assignNetId()).
Entity PetalSystem::emitGroundEffect(World& world, Entity player, Vec2 at, GroundEffectKind kind,
                                     double radius, double damagePerSecond, double slowFactor,
                                     Rarity rarity, double lifetimeSeconds, double damagePerHit,
                                     double damageIntervalMillis) {
    if (radius <= 0.0 || lifetimeSeconds <= 0.0) return NULL_ENTITY;
    const Transform* ownerAt = world.tryGet<Transform>(player);
    const Transform position{at, 0.0, ownerAt != nullptr ? ownerAt->realm : Realm::Overworld};
    GroundEffect field;
    field.kind = kind;
    field.owner = player;
    field.radius = radius;
    field.damagePerSecond = damagePerSecond;
    field.slowFactor = slowFactor;
    field.rarity = rarity;
    field.damagePerHit = damagePerHit;
    field.damageIntervalMillis = damageIntervalMillis;
    const Entity effect = prefab::groundEffect(world, field, position, Lifetime{lifetimeSeconds});
    assignNetId(world, effect);
    return effect;
}

// ---------------------------------------------------------------------------
// Scripted behaviours
// ---------------------------------------------------------------------------

// Drain the behaviour queues.
// Time O(items + spawns + T), space O(S) (including runBehaviour()).
void PetalSystem::drainBehaviourQueues(World& world, const ContentRegistry& registry, Entity player,
                                       double nowMillis) {
    // A break effect runs before a spawn effect for the same reason the
    // reference's does: the petal that broke is already gone, and the one that
    // replaces it has not been armed yet.
    for (const PendingBreak& broken : pendingBreaks_) {
        const PetalStats stats = registry.petalStats(broken.configIndex, broken.rarity, broken.scaling);
        runBehaviour(world, registry, player, NULL_ENTITY, broken.configIndex, stats, broken.rarity,
                     broken.at, PetalTrigger::Break, nowMillis);
    }
    pendingBreaks_.clear();

    // The flower's position, not the ring point: the reference builds a spawn
    // context before the petal has been placed, so a blood leaf that detonates
    // the moment it appears does so on top of the flower.
    const Transform* ownerTransform = world.tryGet<Transform>(player);
    const Vec2 origin = ownerTransform ? ownerTransform->position : Vec2{};
    for (const Entity petal : pendingSpawns_) {
        const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        if (instance == nullptr) continue;
        const std::uint16_t configIndex = instance->configIndex;
        const Rarity rarity = instance->rarity;
        const PetalStats stats = registry.petalStats(configIndex, rarity, instance->scaling);
        runBehaviour(world, registry, player, petal, configIndex, stats, rarity, origin,
                     PetalTrigger::Spawn, nowMillis);
    }
    pendingSpawns_.clear();
}

// Queue the break behaviour.
// Time O(1), space O(1) (amortized).
void PetalSystem::queueBreakBehaviour(World& world, const ContentRegistry& registry, Entity petal) {
    const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
    const Transform* transform = world.tryGet<Transform>(petal);
    if (instance == nullptr || transform == nullptr) return;
    const PetalBehaviour behaviour = behaviourOf(registry.petal(instance->configIndex).id);
    if (behaviour.kind == PetalBehaviourKind::None) return;
    // A petal that detonated itself on contact is already spent. The reference
    // puts it straight on cooldown, and a slot on cooldown never reaches the
    // break branch -- which is what stops a bomb exploding twice for one hit.
    if (behaviour.breaksSelfOnCollision && instance->collisionFired) return;
    pendingBreaks_.push_back(
        {instance->configIndex, instance->rarity, transform->position, instance->scaling});
}

// Run the behaviour.
// Time O(items + T), space O(S) (including strikeLightning() and explodePetal()).
void PetalSystem::runBehaviour(World& world, const ContentRegistry& registry, Entity player,
                               Entity petal, std::uint16_t configIndex, const PetalStats& stats,
                               Rarity rarity, Vec2 at, PetalTrigger trigger, double nowMillis) {
    const PetalConfig& config = registry.petal(configIndex);
    const PetalBehaviour behaviour = behaviourOf(config.id);
    // Get the blast.
    // Callback time O(1), space O(1).
    const auto blast = [&](double defaultDamage) {
        return blastDamage(world, player,
                           config.elementalDamage ? stats.damage
                                                  : defaultDamage * petalStrengthScale(rarity));
    };
    // A break fires every effect the petal has, unconditionally: the reference
    // ran the same script in an "immediate mode" that skipped every guard, so
    // a blood leaf bursts on the way out whether or not the ring was held out,
    // and a parked bomb detonates when something else destroys it.
    const bool guarded = trigger != PetalTrigger::Break;

    switch (behaviour.kind) {
        case PetalBehaviourKind::None:
            return;

        case PetalBehaviourKind::Lightning: {
            // Parked at spawn, so only a contact or a break strikes.
            if (trigger == PetalTrigger::Spawn || trigger == PetalTrigger::Interval) return;
            // The plain lightning (see behaviourOf): capped at its tier + 2
            // nearest mobs, and used up by the strike, as a bomb is by its
            // blast -- which is what puts the slot on its reload, keeps its
            // body from also landing a hit, and (queueBreakBehaviour) stops
            // the break from striking a second time. A plain one that breaks
            // before it ever touched a mob still strikes once, on the way out.
            const bool spent = behaviour.breaksSelfOnCollision;
            // A glitch form's strike is a glitch petal's hit: each mob it
            // lands on rolls its own amount and shows it green, and the bolts
            // are drawn green.
            if (!config.elementalDamage || stats.damage > 0.0) {
                strikeLightning(world, player, at, stats.damage, rarity,
                                registry.isGlitchForm(configIndex),
                                spent ? lightningStrikeTargets(rarity) : 0, config.elementalHit());
            }
            if (spent && trigger == PetalTrigger::Collision && world.isAlive(petal)) {
                world.add<Dead>(petal, Dead{player});
            }
            return;
        }

        case PetalBehaviourKind::BloodLeaf: {
            if (trigger == PetalTrigger::Collision || trigger == PetalTrigger::Interval) return;
            if (guarded) {
                // `memory:player:extended`: the leaf only opens while the ring
                // is held out.
                const PlayerInput* input = world.tryGet<PlayerInput>(player);
                const bool extended =
                    input != nullptr && input->current.attacking() && !input->current.defending();
                if (!extended) return;
            }
            // On the strength ladder like a bomb's blast. It used to be a flat
            // 100 at every tier below Admin, so a high tier's leaf paid ever
            // more of its flower's health for a blast that scratched nothing.
            explodePetal(world, player, at, stats.size * adminReachScale(rarity),
                         blast(kBloodLeafBlastDamage), nowMillis, config.elementalHit());
            healFromBehaviour(world, player, -1.0, rarity, nowMillis);
            return;
        }

        case PetalBehaviourKind::BloodStinger: {
            // Spawn only, and paid by the flower rather than here: the hit has
            // to go down combat's damage path to land as a mob's does, and
            // that path is not this system's (applySelfDamage). One payment
            // per flower per tick, so a clump that grows back together costs
            // its price once, not once per stinger.
            if (trigger != PetalTrigger::Spawn) return;
            if (rarity == Rarity::Admin) return;
            for (const PendingSelfDamage& pending : pendingSelfDamage_) {
                if (pending.player == player) return;
            }
            pendingSelfDamage_.push_back(
                {player, kBloodStingerSelfDamage * petalStrengthScale(rarity)});
            return;
        }

        case PetalBehaviourKind::Bomb:
            if (trigger == PetalTrigger::Spawn || trigger == PetalTrigger::Interval) return;
            explodePetal(world, player, at, stats.size * adminReachScale(rarity),
                         blast(kBombBlastDamage), nowMillis, config.elementalHit());
            // Consumed by its own blast, which is what puts the slot on its
            // reload; the break effect above is guarded against firing again.
            if (trigger == PetalTrigger::Collision && world.isAlive(petal)) {
                world.add<Dead>(petal, Dead{player});
            }
            return;

        case PetalBehaviourKind::Shield: {
            if (trigger == PetalTrigger::Collision) return;
            // Flat, and neither rarity- nor talent-scaled. Tops up rather than
            // stacks, exactly as a second shell's burst does -- and never
            // lowers a bigger shield that is still up.
            ShieldState& shield = world.ensure<ShieldState>(player);
            const double grant = kBehaviourShieldAmount * adminEffectScale(rarity) *
                                 (rarity == Rarity::Admin ? petalHealScale(rarity) : 1.0);
            shield.amount = std::max(shield.amount, grant);
            return;
        }

        case PetalBehaviourKind::Healing:
            if (trigger == PetalTrigger::Collision) return;
            healFromBehaviour(world, player, 20.0, rarity, nowMillis);
            return;

        case PetalBehaviourKind::TestExplosive:
            if (trigger == PetalTrigger::Collision) return;
            explodePetal(world, player, at, stats.size * adminReachScale(rarity),
                         blast(kTestExplosiveBlastDamage), nowMillis, config.elementalHit());
            return;
    }
}

// Emit the damage burst.
// Time O(1), space O(1).
void PetalSystem::emitDamageBurst(World& world, Entity player, Vec2 at, double radius, double damage,
                                  bool lightning, bool glitch, std::vector<Entity> targets,
                                  ElementalHit elemental) {
    if (radius <= 0.0 || damage <= 0.0) return;
    // An instantaneous area hit, expressed as a damage field that lives for a
    // single tick.
    //
    // The reference walks the mobs itself and damages each one, but the one
    // damage path here belongs to combat -- it is what credits the kill, pays
    // the bounty and raises the death -- and this system runs before it. So the
    // strike leaves behind exactly the thing combat already knows how to
    // resolve: a per-hit field, which carries the same "every non-pet mob whose
    // centre is inside, once" rule the strike and the blast both want. It is
    // one-shot (GroundEffect::oneShot): resolved on this tick's field pass and
    // gone after it. It used to be a Lifetime of 1.5 ticks, which combat pays
    // in the tick's dt -- so on a slow server, whose smoothed step runs past
    // 1.5 ticks, the burst expired before its pass and the strike, battery
    // discharge or blast dealt nothing.
    //
    // The burst entity itself is deliberately NOT replicated: it is a poison
    // field standing in for an instant hit, and streaming it would draw a
    // purple cloud that is not there. What the client sees of a strike is the
    // Lightning event reportLightning sends, which describes the strike
    // itself.
    const Transform* ownerAt = world.tryGet<Transform>(player);
    const Transform position{at, 0.0, ownerAt != nullptr ? ownerAt->realm : Realm::Overworld};
    GroundEffect effect;
    effect.kind = GroundEffectKind::Poison;
    effect.owner = player;
    effect.radius = radius;
    effect.damagePerHit = damage;
    effect.elemental = elemental;
    const Entity burst = prefab::damageBurst(world, effect, position);
    // Nothing about the field changes -- same reach rule, same rim rule, same
    // one chip per victim. The tag says only that the number combat reports for
    // it is a strike's cyan rather than an ordinary hit's red -- or, for a
    // glitch strike, that each victim's hit is rolled and green. A capped
    // strike also names the only victims it may land on.
    if (lightning) world.add<LightningBurst>(burst, LightningBurst{glitch, std::move(targets)});
}

// Strike the lightning.
// Time O(T), space O(S) (including reportLightning() and collectStrikeTargets()).
void PetalSystem::strikeLightning(World& world, Entity player, Vec2 at, double damage, Rarity rarity,
                                  bool glitch, int maxTargets, ElementalHit elemental) {
    // A strike is a petal hitting something, so it is paid at the PETAL rate --
    // the steep effect table getDamageMultiplier() puts a puff, a pulse and a
    // shot on, not the gentle stat table a body slam takes. The reference hands
    // the raw stat over instead; that is a bug there, and it is the one thing
    // a fully talented flower could do that its Damage talent did not touch.
    //
    // Applied here rather than at each of the three callers, so the lightning
    // petal's strike, the cutter's and the battery's discharge cannot drift
    // apart: they are one strike with three triggers.
    const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(player);
    const double scale = modifiers != nullptr ? modifiers->petalDamageScale : 1.0;
    // `damage` arrives already up the rarity ladder -- it is stats.damage, and
    // petalStats multiplied it. The fallback has not been anywhere, so it is
    // put on the SAME ladder here rather than landing a common's number on an
    // apex petal.
    const double base = damage > 0.0 ? damage : kLightningFallbackDamage * petalStrengthScale(rarity);
    const double radius = kLightningRadius * adminReachScale(rarity);
    if (maxTargets <= 0) {
        emitDamageBurst(world, player, at, radius, base * scale, true, glitch, {}, elemental);
        reportLightning(world, player, at, radius, glitch);
        return;
    }

    // Capped: the victims are picked once, here, and the burst and the bolts
    // both take that one list -- so what is drawn is exactly what is hit. An
    // empty pick throws nothing: an empty list on the burst means "uncapped".
    const Transform* ownerAt = world.tryGet<Transform>(player);
    const Realm realm = ownerAt != nullptr ? ownerAt->realm : Realm::Overworld;
    std::vector<Entity> chosen;
    collectStrikeTargets(world, realm, at, radius, maxTargets, chosen);
    if (chosen.empty()) return;
    reportLightning(world, player, at, radius, glitch, &chosen);
    emitDamageBurst(world, player, at, radius, base * scale, true, glitch, std::move(chosen),
                    elemental);
}

// Collect the strike targets.
// Time O(entities + mobs + items log items), space O(entities + items) (amortized).
void PetalSystem::collectStrikeTargets(World& world, Realm realm, Vec2 at, double radius, int count,
                                       std::vector<Entity>& out) {
    bindTo(world);
    out.clear();
    strikeRanking_.clear();
    // The field's own reach rule (CombatSystem::tickGroundEffects): the body
    // overlaps the disc, strictly. Ranked by the gap to the body's EDGE, so a
    // boss the petal is touching outranks a small mob whose centre is nearer.
    // Evaluate this candidate.
    // Callback time O(1), space O(1) (amortized).
    const auto consider = [&](Entity e, const Transform& transform, const Body& body) {
        if (transform.realm != realm || world.has<Dead>(e)) return;
        const double reach = radius + body.radius;
        const double gapSq = distanceSq(transform.position, at);
        if (gapSq >= reach * reach) return;
        strikeRanking_.emplace_back(std::sqrt(gapSq) - body.radius, e);
    };
    // Check the matching mob.
    // Callback time O(1), space O(1).
    mobs_->each([&](Entity e, MobTag&, Transform& transform, Body& body) {
        if (world.has<Pet>(e)) return;
        consider(e, transform, body);
    });
    // Check the matching NPC.
    // Callback time O(1), space O(1).
    npcs_->each([&](Entity e, NpcTag&, Transform& transform, Body& body, Faction& faction) {
        if (faction.team == Team::Players) return;
        consider(e, transform, body);
    });
    const std::size_t keep =
        std::min(strikeRanking_.size(), static_cast<std::size_t>(std::max(count, 0)));
    // Ties broken on the entity, so two mobs at one distance always resolve
    // the same way rather than in whatever order the archetypes hold.
    std::partial_sort(strikeRanking_.begin(),
                      strikeRanking_.begin() + static_cast<std::ptrdiff_t>(keep), strikeRanking_.end());
    out.reserve(keep);
    for (std::size_t i = 0; i < keep; ++i)
        out.push_back(strikeRanking_[i].second);
}

// Report the lightning.
// Time O(n log n), space O(targets + items) (amortized).
void PetalSystem::reportLightning(World& world, Entity player, Vec2 at, double radius, bool glitch,
                                  const std::vector<Entity>* chosen) {
    if (events_ == nullptr) return;
    const Transform* ownerAt = world.tryGet<Transform>(player);
    const Realm realm = ownerAt != nullptr ? ownerAt->realm : Realm::Overworld;

    // The bolts are worked out HERE rather than left to the client, and they
    // are worked out AGAIN rather than read off the burst: the burst is a
    // damage field that combat resolves a tick later, by which time the mobs it
    // killed have been destroyed and the client has been told to forget them.
    // A bolt to a mob that is already gone is exactly the bolt the strike
    // should draw.
    //
    // Centres inside the disc, which is the STRICTER half of the field's own
    // rule: the field adds the victim's radius and so also catches a boss whose
    // edge alone is in reach. Erring this way means every arm drawn belongs to
    // a mob that was certainly hit, and the one it can miss is a body already
    // wider than the flash.
    //
    // A capped strike hands its own victims over instead: those are exactly
    // the mobs it lands on.
    if (chosen == nullptr) collectMobsNear(world, realm, at, radius, mobScratch_);
    const std::vector<Entity>& struck = chosen != nullptr ? *chosen : mobScratch_;
    lightningTargets_.clear();
    lightningTargets_.reserve(struck.size());
    for (const Entity mob : struck) {
        const Transform* transform = world.tryGet<Transform>(mob);
        if (transform == nullptr) continue;
        lightningTargets_.push_back(transform->position);
    }
    if (lightningTargets_.empty()) return;

    // Drawn to the nearest of them when there are more than fit: the queue
    // trims (EventQueue::lightning).
    const PlayerAccount* striker = world.tryGet<PlayerAccount>(player);
    events_->lightning(at, radius, realm, lightningTargets_,
                       glitch ? std::uint8_t{net::DamageGlitch} : std::uint8_t{0},
                       striker != nullptr ? player : NULL_ENTITY,
                       striker != nullptr ? striker->connection : 0);
}

// Explode the petal.
// Time O(entities + items + mobs), space O(1) (amortized).
void PetalSystem::explodePetal(World& world, Entity player, Vec2 at, double petalSize, double damage,
                               double nowMillis, ElementalHit elemental) {
    // Every blast lands its damage. It used to be one explosion per tick for
    // the whole server, so a bomb that went off beside another was spent on
    // nothing -- a ring of bombs lost most of its blasts. What stays throttled
    // is what costs: the drawn explosion and its shove, one per flower per
    // tick and kMaxDrawnExplosionsPerTick in all.
    const double radius = petalSize * kExplosionRadiusPerSize;
    emitDamageBurst(world, player, at, radius, damage, false, false, {}, elemental);

    if (nowMillis != explodedTickMillis_) {
        explodedTickMillis_ = nowMillis;
        explodedThisTick_.clear();
    }
    if (explodedThisTick_.size() >= kMaxDrawnExplosionsPerTick ||
        std::find(explodedThisTick_.begin(), explodedThisTick_.end(), player) !=
            explodedThisTick_.end()) {
        return;
    }
    explodedThisTick_.push_back(player);

    // The burst is an unreplicated field, so without this the blast lands its
    // numbers and nothing else: the event is the explosion the client draws.
    const Transform* ownerAt = world.tryGet<Transform>(player);
    const Realm realm = ownerAt != nullptr ? ownerAt->realm : Realm::Overworld;
    if (events_ != nullptr) {
        const PlayerAccount* account = world.tryGet<PlayerAccount>(player);
        events_->explosion(at, radius, realm, player, account != nullptr ? account->connection : 0);
    }

    // Knockback is dealt here rather than left to the field, because a field
    // has no direction to push along. Collected first: writing the impulse adds
    // a component, which moves the mob between archetypes. In the owner's
    // realm, as the burst itself is.
    collectMobsNear(world, realm, at, radius, mobScratch_);
    for (const Entity mob : mobScratch_) {
        const Transform* transform = world.tryGet<Transform>(mob);
        if (transform == nullptr) continue;
        const Vec2 away = transform->position - at;
        if (away.lengthSq() <= 0.0) continue; // exactly co-located: no direction to push along
        world.ensure<Knockback>(mob).impulse = away.normalized() * kExplosionKnockback;
    }
}

// Heal from behaviour.
// Time O(1), space O(1).
void PetalSystem::healFromBehaviour(World& world, Entity player, double amount, Rarity rarity,
                                    double nowMillis) {
    Health* health = world.tryGet<Health>(player);
    if (health == nullptr || !health->alive()) return;
    if (rarity == Rarity::Admin && amount < 0.0) return;
    // A scripted `heal -1` is SELF-DAMAGE and must still land: the lockout
    // stops healing, it does not grant immunity to a petal that hurts its own
    // flower. Only the positive half is refused.
    if (amount > 0.0 && CombatSystem::healingBlocked(world, player, nowMillis)) return;
    const PlayerSkillTree* tree = world.tryGet<PlayerSkillTree>(player);
    const double talent = tree ? tree->skills.effectScale(SkillId::Healing) : 1.0;
    const double scaled =
        amount * std::pow(std::sqrt(3.0), ladderIndex(rarity)) * talent * kBehaviourHealScale;
    if (scaled > 0.0) {
        CombatSystem::landHeal(world, player, *health,
                               rarity == Rarity::Admin ? std::max(scaled, health->max - health->current)
                                                       : scaled);
    } else {
        health->current = std::min(health->max, health->current + scaled);
    }
    // A scripted `heal -1` is self-damage, and it stops one point short of
    // lethal: taking a flower to zero raises a death, and the death notice
    // belongs to the combat path this system cannot reach.
    if (health->current < 1.0) health->current = 1.0;
}

// Apply the self damage.
// Time O(items + T), space O(S) (including applyDamage()).
void PetalSystem::applySelfDamage(World& world, CombatSystem& combat, double nowMillis) {
    for (const PendingSelfDamage& pending : pendingSelfDamage_) {
        const Health* health = world.tryGet<Health>(pending.player);
        if (health == nullptr || !health->alive() || world.has<Dead>(pending.player)) continue;
        // Non-lethal: capped one point short of what the bar holds before
        // anything blunts it. Armour, a nazar and a shield only take off from
        // there, so whatever lands leaves the flower standing.
        const double amount = std::min(pending.amount, health->current - 1.0);
        if (amount <= 0.0) continue;
        // Past the post-hit window: a mob that just landed does not spare
        // the flower its stinger's price, and the price does not buy the
        // flower a window against the mobs either. So the window is lifted
        // for this one hit and put back as it was, whatever applyDamage set.
        // The spawn invulnerability is not touched.
        const double window = health->hitCooldownUntilMillis;
        world.get<Health>(pending.player).hitCooldownUntilMillis = 0.0;
        // From nobody, as a landed hit: the same dodge, armour, root stack,
        // shield, sponge, cotton, flash and number a mob's contact gets. A
        // source of its own flower would be refused as the same side.
        combat.applyDamage(world, pending.player, NULL_ENTITY, amount, nowMillis, DamageKind::Direct);
        // Re-fetched: a hit can add components to the flower, moving its row.
        if (Health* after = world.tryGet<Health>(pending.player)) {
            after->hitCooldownUntilMillis = window;
        }
    }
    pendingSelfDamage_.clear();
}

// Check the touches mob.
// Time O(mobs + entities), space O(1).
bool PetalSystem::touchesMob(World& world, Realm realm, Vec2 at, double radius) {
    bindTo(world);
    bool touching = false;
    // A linear sweep: the broadphase is rebuilt after this system runs, so what
    // it holds here is last tick's world. Asked by the petals that park for a
    // contact (until their first), by the flower petal until it cracks, and by
    // a charged battery on every tick it is ready.
    // Process each mob.
    // Callback time O(1), space O(1).
    mobs_->each([&](Entity, MobTag&, Transform& transform, Body& body) {
        if (touching) return;
        if (transform.realm != realm) return;
        const double reach = radius + body.radius;
        const double gap = distanceSq(transform.position, at);
        // `> 0` as the reference has it: a mob exactly on the petal is a
        // degenerate overlap with no direction, not a hit.
        if (gap < reach * reach && gap > 0.0) touching = true;
    });
    // Process each NPC.
    // Callback time O(1), space O(1).
    npcs_->each([&](Entity, NpcTag&, Transform& transform, Body& body, Faction& faction) {
        if (touching || faction.team == Team::Players) return;
        if (transform.realm != realm) return;
        const double reach = radius + body.radius;
        const double gap = distanceSq(transform.position, at);
        if (gap < reach * reach && gap > 0.0) touching = true;
    });
    return touching;
}

// Get the collect mobs.
// Time O(mobs + entities), space O(1).
void PetalSystem::collectMobsNear(World& world, Realm realm, Vec2 at, double radius,
                                  std::vector<Entity>& out) {
    bindTo(world);
    out.clear();
    const double reachSq = radius * radius;
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs_->each([&](Entity e, MobTag&, Transform& transform, Body&) {
        if (transform.realm != realm) return;
        if (distanceSq(transform.position, at) <= reachSq) out.push_back(e);
    });
    // Collect matching NPCs.
    // Callback time O(1), space O(1) (amortized).
    npcs_->each([&](Entity e, NpcTag&, Transform& transform, Body&, Faction& faction) {
        if (faction.team == Team::Players || transform.realm != realm) return;
        if (distanceSq(transform.position, at) <= reachSq) out.push_back(e);
    });
}

// Get the revive player.
// Time O(entities + T), space O(S).
bool PetalSystem::revivePlayerNear(World& world, Entity reviver, Realm realm, Vec2 at, double nowMillis,
                                   Rarity rarity) {
    for (const Entity other : playerList_) {
        if (other == reviver || !world.isAlive(other)) continue;
        if (!playerIsDown(world, other)) continue;
        // A flower its bandage carried through Undead stays down a while.
        if (const Unrevivable* lock = world.tryGet<Unrevivable>(other)) {
            if (rarity != Rarity::Admin && lock->active(nowMillis)) continue;
        }
        const Transform* transform = world.tryGet<Transform>(other);
        if (transform == nullptr) continue;
        // A corpse at the same numbers on another map is not within reach of
        // anything.
        if (transform->realm != realm) continue;
        if (distanceSq(transform->position, at) > kYggdrasilRevivalRange * kYggdrasilRevivalRange *
                                                      adminReachScale(rarity) *
                                                      adminReachScale(rarity)) {
            continue;
        }
        Health* health = world.tryGet<Health>(other);
        if (health == nullptr) continue;
        health->current = health->max;
        health->invulnerableUntilMillis = nowMillis + kRespawnInvulnerabilitySeconds * 1000.0;
        // Written before the tag comes off: removing a component moves the
        // flower to another archetype and `health` goes with it.
        if (rarity == Rarity::Admin && world.has<Unrevivable>(other)) world.remove<Unrevivable>(other);
        if (world.has<Dead>(other)) world.remove<Dead>(other);
        if (onPlayerRevived) onPlayerRevived(other, reviver);
        // One corpse per petal. The reference breaks out of its scan here, so a
        // yggdrasil carried through a pile raises one body per reload.
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// The flower's own aura
// ---------------------------------------------------------------------------

// Apply the raindrop aura.
// Time O(items * bytes), space O(bytes).
void PetalSystem::applyRaindropAura(World& world, const ContentRegistry& registry, Entity player,
                                    PetalSlotState& state, const Aggregate& aggregate,
                                    double nowMillis) {
    if (nowMillis < state.raindropReadyAtMillis) return;
    const Loadout* loadout = world.tryGet<Loadout>(player);
    const Transform* transform = world.tryGet<Transform>(player);
    if (loadout == nullptr || transform == nullptr) return;

    double bestDamage = 0;
    double bestRadius = 0;
    ElementalHit elemental;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        // A reloading raindrop projects nothing, as an on-cooldown one does not
        // in the reference.
        if (loadout->slots[static_cast<std::size_t>(i)].broken) continue;
        const EquippedPetal slot = equippedPetal(registry, *loadout, i);
        if (slot.empty()) continue;
        if (registry.petal(slot.configIndex).id != "raindrop") continue;
        elemental = registry.petal(slot.configIndex).elementalHit();
        // Maximised INDEPENDENTLY: a wide common raindrop next to a narrow
        // mythic one projects the common's reach at the mythic's damage.
        bestDamage = std::max(bestDamage,
                              registry.petalStats(slot.configIndex, slot.rarity, slot.scaling).damage);
        bestRadius = std::max(bestRadius, (kRaindropAuraBaseRadius +
                                           ladderIndex(slot.rarity) * kRaindropAuraRadiusPerRarity) *
                                              adminReachScale(slot.rarity));
    }
    if (bestDamage <= 0.0 || bestRadius <= 0.0) return;

    // Armed before the pulse: emitting creates an entity, and nothing after
    // this line may depend on the flower's columns staying put.
    state.raindropReadyAtMillis = nowMillis + kRaindropAuraDamageIntervalMillis;
    emitDamageBurst(world, player, transform->position, bestRadius,
                    bestDamage * aggregate.modifiers.petalDamageScale, false, false, {}, elemental);
}

// Strike the magic eye.
// Time O(slots + bytes + T), space O(bytes + S).
void PetalSystem::strikeMagicEye(World& world, const ContentRegistry& registry, Entity player,
                                 double nowMillis) {
    const auto eyeIndex = registry.petalIndex(kMagicEyePetalId);
    const auto* input = world.tryGet<PlayerInput>(player);
    const auto* loadout = world.tryGet<Loadout>(player);
    const auto* at = world.tryGet<Transform>(player);
    auto* pool = world.tryGet<ManaPool>(player);
    auto* state = world.tryGet<PetalSlotState>(player);
    if (eyeIndex == kInvalidIndex || !input || !input->current.attacking() || !loadout || !at ||
        !pool || !state || !(pool->current > 0.0) || !std::isfinite(pool->current) ||
        nowMillis < state->nextMagicEyeMillis)
        return;

    int best = -1;
    Rarity tier = Rarity::Common;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const EquippedPetal slot = equippedPetal(registry, *loadout, i);
        if (slot.configIndex != eyeIndex || !petalComesAt(registry.petal(eyeIndex), slot.rarity))
            continue;
        if (best < 0 || rarityIndex(slot.rarity) > rarityIndex(tier)) {
            best = i;
            tier = slot.rarity;
        }
    }
    if (best < 0 || loadout->slots[best].broken) return;
    Entity eye = NULL_ENTITY;
    std::uint8_t subIndex = 0;
    for (Entity petal : loadout->spawned) {
        const auto* instance = world.tryGet<PetalInstance>(petal);
        if (instance && instance->slot == best && instance->configIndex == eyeIndex &&
            !world.has<Dead>(petal)) {
            eye = petal;
            subIndex = instance->subIndex;
            break;
        }
    }
    // The best copy must finish its normal equip/reload; weaker copies never
    // fill the gap while it is spent, so extra eyes cannot multiply output.
    if (eye == NULL_ENTITY) return;
    const Vec2 origin = at->position;
    const double radius = kLightningRadius * adminReachScale(tier);
    std::vector<Entity> targets;
    collectStrikeTargets(world, at->realm, origin, radius, kMagicEyeTargets, targets);
    if (targets.empty()) return; // Holding attack in empty space costs nothing.
    const double spent = pool->current * .5;
    const auto* mods = world.tryGet<PlayerModifiers>(player);
    const double damage = spent * magicEyeDamagePerMana(tier) * (mods ? mods->petalDamageScale : 1.0);
    pool->current -= spent;
    const auto stats = registry.petalStats(eyeIndex, tier);
    state->nextMagicEyeMillis =
        nowMillis + reloadMillisFor(stats, reloadScaleOf(world, registry, player));
    // Everything referenced above is copied before creating the burst or
    // moving the petal to a different archetype.
    spendPetal(world, registry, player, eye, static_cast<std::uint8_t>(best), subIndex, stats,
               nowMillis);
    reportLightning(world, player, origin, radius, false, &targets);
    emitDamageBurst(world, player, origin, radius, damage, true, false, std::move(targets));
}

// Strike the worn lightning.
// Time O(T), space O(S) (including equippedPetal() and strikeLightning()).
void PetalSystem::strikeWornLightning(World& world, const ContentRegistry& registry, Entity player,
                                      double nowMillis) {
    PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    if (state == nullptr || nowMillis < state->nextLightningMillis) return;
    const Loadout* loadout = world.tryGet<Loadout>(player);
    const Transform* transform = world.tryGet<Transform>(player);
    if (loadout == nullptr || transform == nullptr) return;

    // The strongest blade strikes, once. The cutter is worn rather than spawned
    // -- there is no ring instance to hang a timer off -- so the loadout is
    // what drives this, and the flower's own limiter is what paces it.
    double damage = 0;
    // The tier that produced `damage`, carried along so a cutter with no damage
    // stat at all falls back onto the ladder at its OWN tier rather than at
    // common's.
    Rarity tier = Rarity::Common;
    bool worn = false;
    ElementalHit elemental;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const EquippedPetal slot = equippedPetal(registry, *loadout, i);
        if (slot.empty()) continue;
        const PetalConfig& config = registry.petal(slot.configIndex);
        if (config.id != "lightning_cutter") continue;
        const double bladeDamage =
            registry.petalStats(slot.configIndex, slot.rarity, slot.scaling).damage;
        if (config.elementalDamage && bladeDamage <= 0.0) continue;
        worn = true;
        elemental = config.elementalHit();
        damage = std::max(damage, bladeDamage);
        // Maximised independently of the damage, as the raindrop aura maximises
        // its reach: two cutters are one strike, and it is thrown at the best
        // of everything the flower is wearing.
        if (rarityIndex(slot.rarity) > rarityIndex(tier)) tier = slot.rarity;
    }
    if (!worn) return;

    // Armed before the strike: emitting creates an entity, and nothing after
    // this line may depend on the flower's columns staying put.
    state->nextLightningMillis = nowMillis + kLightningCutterIntervalMillis;
    strikeLightning(world, player, transform->position, damage, tier, false, 0, elemental);
}

// Strike the batteries.
// Time O(slots + entities + T), space O(S) (amortized).
void PetalSystem::strikeBatteries(World& world, const ContentRegistry& registry, Entity player,
                                  double nowMillis) {
    const Loadout* loadout = world.tryGet<Loadout>(player);
    const Transform* transform = world.tryGet<Transform>(player);
    const Body* body = world.tryGet<Body>(player);
    if (loadout == nullptr || transform == nullptr || body == nullptr) return;

    // Which batteries could fire at all, before anything is asked about the
    // world: the sweep below is linear in the mobs on the field, and a loadout
    // with no battery -- which is nearly every loadout -- must not pay for it.
    batteryList_.clear();
    for (const Entity petal : loadout->spawned) {
        const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        if (instance == nullptr || instance->charges == 0) continue;
        if (nowMillis < instance->nextChargeMillis) continue;
        if (registry.petal(instance->configIndex).id != "battery") continue;
        batteryList_.push_back(petal);
    }
    if (batteryList_.empty()) return;

    // The FLOWER's body, not the petal's. A battery is discharged by ramming
    // something, so a mob the ring happens to sweep across is not a trigger and
    // a mob wedged against the flower is one whatever the ring is doing --
    // which is also what makes the charge worth spending while the ring is
    // pulled in and the petals are nowhere near the mob.
    const Vec2 at = transform->position;
    if (!touchesMob(world, transform->realm, at, body->radius)) return;

    // Each battery pays its own charge on the same slam: they are separate
    // petals holding separate charges, and one cell going flat says nothing
    // about the next.
    for (const Entity petal : batteryList_) {
        PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        if (instance == nullptr) continue;
        // Everything the strike needs is read, and the charge is spent, BEFORE
        // the strike is thrown: emitting creates entities and spending the
        // petal moves it between archetypes, so nothing past this block may
        // reach back through `instance`.
        const Rarity batteryRarity = instance->rarity;
        const PetalStats stats =
            registry.petalStats(instance->configIndex, batteryRarity, instance->scaling);
        const std::uint8_t slotId = instance->slot;
        const std::uint8_t subIndex = instance->subIndex;
        instance->nextChargeMillis = nowMillis + kBatteryStrikeIntervalMillis;
        const bool flat = --instance->charges == 0;
        const PetalConfig& config = registry.petal(instance->configIndex);

        const double strike =
            config.elementalDamage
                ? stats.damage
                : (stats.damage > 0.0 ? stats.damage
                                      : kLightningFallbackDamage * petalStrengthScale(batteryRarity)) *
                      kBatteryStrikeScale;
        if (strike > 0.0) {
            strikeLightning(world, player, at, strike, batteryRarity, false, 0, config.elementalHit());
        }
        // The last charge retires the petal. spendPetal finds no Health on it
        // and takes the by-hand path: off the ring now, back on the slot's own
        // cooldown, holding three again.
        if (flat) spendPetal(world, registry, player, petal, slotId, subIndex, stats, nowMillis);
    }
}

// Retire the spent nazars.
// Time O(n^3), space O(bytes) (amortized).
void PetalSystem::retireSpentNazars(World& world, const ContentRegistry& registry, Entity player,
                                    double nowMillis) {
    const Loadout* loadout = world.tryGet<Loadout>(player);
    if (loadout == nullptr) return;

    // Gathered before the first is spent: spending adds Dead, which relocates
    // rows while the ring's list would still be walked.
    spentNazars_.clear();
    for (const Entity petal : loadout->spawned) {
        const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        if (instance == nullptr || !instance->wardsOwnerHits || instance->charges != 0) continue;
        if (!world.has<Dead>(petal)) spentNazars_.push_back(petal);
    }
    for (const Entity petal : spentNazars_) {
        const PetalInstance& instance = world.get<PetalInstance>(petal);
        const PetalStats stats =
            registry.petalStats(instance.configIndex, instance.rarity, instance.scaling);
        const std::uint8_t slotId = instance.slot;
        const std::uint8_t subIndex = instance.subIndex;
        // No health pool, so spendPetal's by-hand path: off the ring now, back
        // on the slot's own cooldown, holding three again.
        spendPetal(world, registry, player, petal, slotId, subIndex, stats, nowMillis);
    }
}

// Discharge the capacitors.
// Time O(slots + entities + T), space O(S) (amortized).
void PetalSystem::dischargeCapacitors(World& world, const ContentRegistry& registry, Entity player,
                                      double dt) {
    const Loadout* loadout = world.tryGet<Loadout>(player);
    if (loadout == nullptr) return;

    // Snapshotted for the reason the batteries are: a strike creates entities,
    // and the loadout's own list must not be walked while that happens.
    capacitorList_.clear();
    for (const Entity petal : loadout->spawned) {
        const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        if (instance == nullptr || world.has<Dead>(petal)) continue;
        if (registry.petal(instance->configIndex).id != "capacitor") continue;
        capacitorList_.push_back(petal);
    }
    if (capacitorList_.empty()) return;

    for (const Entity petal : capacitorList_) {
        PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        const Transform* transform = world.tryGet<Transform>(petal);
        if (instance == nullptr || transform == nullptr) continue;
        const Rarity rarity = instance->rarity;
        const PetalStats stats = registry.petalStats(instance->configIndex, rarity, instance->scaling);
        const Vec2 at = transform->position;
        const PetalConfig& config = registry.petal(instance->configIndex);

        const bool touching = touchesGridMob(world, transform->realm, at, stats.radius);
        if (touching) instance->contactMillis += dt * 1000.0;
        // Thirty ticks of 1000/30 ms can sum to a hair under a second in
        // floating point, so the window closes with a tolerance rather than
        // running a tick long.
        const bool windowOver = instance->contactMillis >= kCapacitorWindowMillis - 1e-6;
        if (instance->contactMillis <= 0.0 || (touching && !windowOver)) continue;

        // Everything the strike needs is read and the clock is reset BEFORE it
        // is thrown, because the strike creates entities and nothing past this
        // point may reach back through `instance`.
        const double charge =
            std::min(instance->contactMillis * kCapacitorChargePerMillis, kCapacitorMaxCharge);
        instance->contactMillis = 0.0;
        const double strike = config.elementalDamage ? stats.damage * (charge / kCapacitorMaxCharge)
                                                     : charge * petalStrengthScale(rarity);
        if (strike > 0.0) {
            strikeLightning(world, player, at, strike, rarity, false, 0, config.elementalHit());
        }
    }
}

// Check the touches grid mob.
// Time O(candidates + cells + entries), space O(hits).
bool PetalSystem::touchesGridMob(World& world, Realm realm, Vec2 at, double radius) {
    // The attraction grid rather than touchesMob's linear sweep: a capacitor
    // asks every tick for as long as it is on the ring, not once per life. The
    // grid was filed at the top of this tick, after movement, so it is where
    // the mobs are now.
    attractionGrid_.query(realm, at, radius, attractionCandidates_);
    for (const Entity mob : attractionCandidates_) {
        if (!world.isAlive(mob) || world.has<Dead>(mob)) continue;
        const Transform* transform = world.tryGet<Transform>(mob);
        const Body* body = world.tryGet<Body>(mob);
        if (transform == nullptr || body == nullptr) continue;
        const double reach = radius + body->radius;
        const double gap = distanceSq(transform->position, at);
        // touchesMob's rule exactly, degenerate centre-on-centre case included.
        if (gap < reach * reach && gap > 0.0) return true;
    }
    return false;
}

// Get the compass bearing.
// Time O(mobs + T + bytes), space O(S + bytes) (including mobIndex()).
double PetalSystem::compassBearing(World& world, const ContentRegistry& registry,
                                   PetalInstance& compass, Vec2 at, Realm realm, double nowMillis) {
    // florr's needle is never still: it swings 0.1 rad either side, once
    // every 2*pi/0.01 ms (the ultra branch of its render).
    const double wobble =
        kCompassWobble * std::sin((nowMillis - compass.spawnedAtMillis) * kCompassWobbleRate);

    // Magnets do not turn it. florr's compass is "Affected by Magnets", and
    // this one used to point at a magnet on its own ring -- which, worn
    // across the ring from it, aimed the needle through the flower's centre
    // whatever was out there to find.

    // The quarry is re-chosen on a clock rather than every tick: a sweep of
    // every mob in the realm per compass per tick is the cost of a whole
    // system, and the nearest apex does not change thirty times a second. A
    // quarry that died or left the realm is looked for again at once.
    const bool glitch = petalIsGlitchCompass(registry.petal(compass.configIndex));
    const Entity held = compass.compassTarget;
    const Transform* heldAt = held != NULL_ENTITY && world.isAlive(held) && !world.has<Dead>(held)
                                  ? world.tryGet<Transform>(held)
                                  : nullptr;
    if (heldAt != nullptr && heldAt->realm != realm) heldAt = nullptr;
    const bool lost = held != NULL_ENTITY && heldAt == nullptr;
    if (lost || nowMillis >= compass.compassScanAtMillis) {
        compass.compassScanAtMillis = nowMillis + kCompassScanIntervalMillis;
        compass.compassAimsAtPoint = false;
        const std::uint16_t square = glitch ? registry.mobIndex("square") : kInvalidIndex;
        Entity best = NULL_ENTITY;
        double bestGap = 0.0;
        // Process each mob.
        // Callback time O(1), space O(1).
        mobs_->each([&](Entity mob, MobTag&, Transform& transform, Body&) {
            if (transform.realm != realm || world.has<NpcTag>(mob) || world.has<Dead>(mob)) return;
            const MobType* type = world.tryGet<MobType>(mob);
            const Faction* side = world.tryGet<Faction>(mob);
            if (type == nullptr || (side != nullptr && side->team == Team::Players)) return;
            const bool quarry = glitch ? (square != kInvalidIndex && type->configIndex == square)
                                       : type->rarity == Rarity::Apex;
            if (!quarry) return;
            const double gap = distanceSq(transform.position, at);
            if (best == NULL_ENTITY || gap < bestGap) {
                best = mob;
                bestGap = gap;
            }
        });
        compass.compassTarget = best;
        heldAt = best != NULL_ENTITY ? world.tryGet<Transform>(best) : nullptr;
        // No Square anywhere in the realm: a glitch compass settles for the
        // ground that rolls luckiest instead.
        if (best == NULL_ENTITY && glitch && luckiestBand) {
            compass.compassAimsAtPoint = luckiestBand(realm, at, compass.compassPoint);
        }
    }

    Vec2 toward{};
    if (heldAt != nullptr) {
        toward = heldAt->position - at;
    } else if (compass.compassAimsAtPoint) {
        toward = compass.compassPoint - at;
    }
    if (toward.lengthSq() < 1e-9) {
        // Nothing to find: a plain compass holds still where it last pointed
        // (user's rule, 2026-12-02 -- it used to spin at random); a glitch
        // compass keeps its spin.
        if (!glitch) {
            compass.compassSpinning = false;
            return compass.facingAngle;
        }
        return spinNeedle(compass, nowMillis);
    }
    compass.compassSpinning = false;
    return wrapAngle(toward.angle() + wobble);
}

// Get the spin needle.
// Time O(1), space O(1).
double PetalSystem::spinNeedle(PetalInstance& compass, double nowMillis) {
    // A spin picks up from wherever the needle last pointed, so losing the
    // quarry does not snap it round first.
    if (!compass.compassSpinning) {
        compass.compassSpinning = true;
        compass.compassSpin = compass.facingAngle;
        compass.compassSpinLastMillis = nowMillis;
        compass.compassSpinTurnAtMillis = nowMillis;
    }
    if (nowMillis >= compass.compassSpinTurnAtMillis) {
        const double rate = rng_.range(kCompassSpinMinRate, kCompassSpinMaxRate);
        compass.compassSpinRate = rng_.chance(0.5) ? rate : -rate;
        compass.compassSpinTurnAtMillis =
            nowMillis + rng_.range(kCompassSpinSpellMinMillis, kCompassSpinSpellMaxMillis);
    }
    const double elapsed = std::clamp(nowMillis - compass.compassSpinLastMillis, 0.0, 250.0);
    compass.compassSpinLastMillis = nowMillis;
    compass.compassSpin = wrapAngle(compass.compassSpin + compass.compassSpinRate * elapsed / 1000.0);
    return compass.compassSpin;
}

// Retire the distant pets.
// Time O(pets + T), space O(pets + S).
void PetalSystem::retireDistantPets(World& world, const ContentRegistry& registry, Entity player,
                                    double nowMillis) {
    PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    Loadout* loadout = world.tryGet<Loadout>(player);
    const Transform* ownerTransform = world.tryGet<Transform>(player);
    if (state == nullptr || loadout == nullptr || ownerTransform == nullptr) return;

    for (PetalSlotState::Slot& slotState : state->slots) {
        std::size_t kept = 0;
        for (const Entity pet : slotState.pets) {
            if (!world.isAlive(pet)) continue;
            const MobAi* ai = world.tryGet<MobAi>(pet);
            const Transform* transform = world.tryGet<Transform>(pet);
            // A summon something killed is not one that got lost: it keeps its
            // handle for maintainPets to prune, and its egg reloads on the
            // ordinary schedule rather than this one. A sandstorm is leashed
            // to its owner by MobAiSystem::steerPet instead, and is never
            // retired for distance.
            const bool candidate = ai != nullptr && transform != nullptr && !world.has<Dead>(pet) &&
                                   ai->kind != AiKind::Sandstorm;
            // Way too far -- a wall between them or not -- or trapped in sight
            // of the owner (MobAi::petRecall, which the AI sets).
            const bool lost =
                candidate && (ai->petRecall || transform->realm != ownerTransform->realm ||
                              distanceSq(transform->position, ownerTransform->position) >
                                  kPetRecallDistance * kPetRecallDistance);
            if (!lost) {
                slotState.pets[kept++] = pet;
                continue;
            }

            const MobType* type = world.tryGet<MobType>(pet);
            const std::uint16_t mobIndex = type ? type->configIndex : kInvalidIndex;
            const Pet* tag = world.tryGet<Pet>(pet);
            const bool timed = tag != nullptr && tag->expiresAtMillis > 0.0;
            const std::uint8_t hatchedBy = tag != nullptr ? tag->slot : 0;
            // Destroyed rather than killed: a summon that got lost has not
            // died, so it raises no death event and drops nothing.
            world.destroy(pet);
            // Its egg hatches a fresh one on the reload. A timed summon was
            // paid for in mana, one at a time, and is simply gone.
            if (!timed) {
                reloadEggForPet(world, registry, *state, *loadout, hatchedBy, mobIndex,
                                reloadScaleOf(world, registry, player), nowMillis);
            }
        }
        slotState.pets.resize(kept);
    }
}

// Get the loose petal rest point.
// Time O(T), space O(S) (including resolveCircle()).
Vec2 PetalSystem::loosePetalRestPoint(World& world, Entity player, const Transform& owner,
                                      double radius) const {
    const Body* ownerBody = world.tryGet<Body>(player);
    const double ownerRadius = ownerBody != nullptr ? ownerBody->radius : kPlayerBaseRadius;
    Vec2 position =
        owner.position - Vec2::fromAngle(owner.angle, ownerRadius + radius + kLoosePetalSpawnGap);
    // Walls win, as they do for every body. A flower backed into one gets its
    // slab put down beside the wall instead, and shoves it out of the way on
    // the next tick if it is in the way.
    if (terrain_ != nullptr) {
        position = terrain_->resolveCircle(position, radius, owner.realm);
        position = terrain_->clampInside(position, radius, owner.realm);
    }
    return position;
}

// Carry the loose petals across realms.
// Time O(slots + T), space O(S) (including loosePetalRestPoint()).
void PetalSystem::carryLoosePetalsAcrossRealms(World& world, Entity player) {
    const Loadout* loadout = world.tryGet<Loadout>(player);
    const Transform* ownerTransform = world.tryGet<Transform>(player);
    if (loadout == nullptr || ownerTransform == nullptr) return;
    // Distance is deliberately NOT a reason to touch it: a wax stays wherever
    // it was left on its map, however far its flower walks (the user's rule).
    // Only a slab its flower can never get back to is moved -- one in another
    // realm, or at a coordinate that is not a place at all.
    for (const Entity petal : loadout->spawned) {
        if (!world.has<LoosePetal>(petal) || world.has<Dead>(petal)) continue;
        Transform* transform = world.tryGet<Transform>(petal);
        if (transform == nullptr) continue;
        const bool stranded = transform->realm != ownerTransform->realm ||
                              !std::isfinite(transform->position.x) ||
                              !std::isfinite(transform->position.y);
        if (!stranded) continue;
        const Body* body = world.tryGet<Body>(petal);
        if (auto* latch = world.tryGet<BrambleLatch>(petal)) latch->mob = NULL_ENTITY;
        transform->realm = ownerTransform->realm;
        transform->position =
            loosePetalRestPoint(world, player, *ownerTransform, body != nullptr ? body->radius : 0.0);
        // A moon still coasting on a pop arrives standing, as the flower does
        // off a teleporter -- and the ring it anchors is laid out around where
        // it landed from this tick on, not flown in from the realm it left.
        if (Motion* motion = world.tryGet<Motion>(petal)) motion->velocity = Vec2{};
        if (world.has<RingAnchor>(petal)) {
            if (PetalSlotState* state = world.tryGet<PetalSlotState>(player)) {
                state->ringCentreValid = false;
            }
        }
    }
}

// Reload the hatcher.
// Time O(items * bytes + slots), space O(bytes + slots).
void PetalSystem::reloadHatcher(World& world, const ContentRegistry& registry, Entity pet,
                                double nowMillis) {
    const Pet* tag = world.tryGet<Pet>(pet);
    const MobType* type = world.tryGet<MobType>(pet);
    if (tag == nullptr || type == nullptr || !world.isAlive(tag->owner)) return;
    PetalSlotState* state = world.tryGet<PetalSlotState>(tag->owner);
    Loadout* loadout = world.tryGet<Loadout>(tag->owner);
    if (state == nullptr || loadout == nullptr) return;
    reloadEggForPet(world, registry, *state, *loadout, tag->slot, type->configIndex,
                    reloadScaleOf(world, registry, tag->owner), nowMillis);
}

// Reload the egg for pet.
// Time O(items * bytes + slots), space O(bytes + slots).
void PetalSystem::reloadEggForPet(World& world, const ContentRegistry& registry, PetalSlotState& state,
                                  Loadout& loadout, std::uint8_t hatchedBy, std::uint16_t mobIndex,
                                  const ReloadScale& reloadScale, double nowMillis) {
    if (mobIndex == kInvalidIndex || hatchedBy >= kLoadoutActiveSlots) return;
    // The egg the pet was filed under, and only that one: eggs of one type
    // stack, so a second stick's pair is no business of the first stick's.
    // Nothing is charged when that slot is already reloading, or no longer
    // holds an egg of this mob -- a cracked flower's squad, or a queen's
    // soldiers, cost the ring nothing at all.
    const int i = hatchedBy;
    const auto index = static_cast<std::size_t>(i);
    LoadoutSlot& slot = loadout.slots[index];
    if (slot.empty() || slot.broken) return;
    const EquippedPetal equipped = equippedPetal(registry, loadout, i);
    const PetalConfig& egg = registry.petal(equipped.configIndex);
    if (!egg.petMobRandom && egg.petMobIndex != mobIndex) return;

    const PetalStats stats = equippedPetalStats(registry, equipped);
    const double reload = reloadMillisFor(stats, reloadScale);
    PetalSlotState::Slot& slotState = state.slots[index];
    destroySlotPetals(world, loadout, hatchedBy);
    // Not "the cluster was just destroyed": left set, the fold at the top
    // of the next tick would charge every missing instance to the shared
    // pool and break a slot that is already serving its reload.
    slotState.populated = false;
    if (slotState.independent) {
        for (double& ready : slotState.instanceReadyAtMillis)
            ready = nowMillis + reload;
    }
    slot.broken = true;
    slot.reloadReadyAtMillis = nowMillis + reload;
}

// Maintain the pets.
// Time O(pets + T), space O(pets + S).
bool PetalSystem::maintainPets(World& world, const ContentRegistry& registry, Entity player,
                               std::uint8_t slot, const PetalConfig& config,
                               const PetalStats& stats, Rarity rarity, PetalSlotState& state) {
    PetalSlotState::Slot& slotState = state.slots[static_cast<std::size_t>(slot)];
    std::size_t kept = 0;
    for (const Entity pet : slotState.pets) {
        if (world.isAlive(pet) && !world.has<Dead>(pet)) slotState.pets[kept++] = pet;
    }
    slotState.pets.resize(kept);

    // The EQUIPPED petal's rarity is the pet's tier. `petMobRarity` is written
    // in the JSON but no spawn path in the reference reads it, and taking it
    // instead pinned every summon to common: mob stats scale by 3 per tier, so
    // an egg above common was worth nothing.
    const bool apex = ladderRarity(rarity) == Rarity::Apex;
    const Rarity petRarity = apex ? Rarity::Eternal : rarity;
    const int multiple =
        (apex ? apexPetCountFor(config.id, rarity) : 1) * (rarity == Rarity::Admin ? 3 : 1);

    if (config.petMobRandom) {
        // Held until the last of it is gone. A squad of one mob can be topped
        // back up to what it was; a roll has nothing to top up to, and
        // re-rolling on every loss would swap survivors out from under a fight.
        // A queen's soldiers are timed and do not hold it.
        for (const Entity pet : slotState.pets) {
            if (!isTimedPet(world, pet)) return false;
        }
        const Transform* owner = world.tryGet<Transform>(player);
        if (owner == nullptr) return false;
        // At the cap the roll would land nothing, so it is not paid for.
        if (countOwnedPets(world, state) >= kMaxPetEntitiesPerPlayer) return false;
        // Paid per pet rolled -- the magic wand's petManaCost is the magic
        // stick's, for each one -- and the same roll is kept until it can be
        // paid. The apex trio and the admin triple ride on the one payment,
        // as a timed summon's do.
        const int roll = slotState.pendingPetRoll > 0 ? slotState.pendingPetRoll
                                                      : config.rollPetCount(rng_);
        if (roll <= 0) return false;
        if (!spendMana(world, player, stats.petManaCost * roll)) {
            slotState.pendingPetRoll = roll;
            return false;
        }
        slotState.pendingPetRoll = 0;
        summonRandomPets(world, registry, player, slot, petRarity,
                         roll * multiple + stats.extraPets, owner->position, state,
                         strengthBoost(rarity));
        return false;
    }

    const int wanted = std::max(0, config.petCount) * multiple + stats.extraPets;
    if (wanted <= 0) return false;

    // Counted per SLOT: eggs of one type stack, so a second stick hatches a
    // pair of its own beside the first one's. The reference counts per mob
    // type across the owner, which made every egg past the first dead weight;
    // the entity cap (kMaxPetEntitiesPerPlayer) is what bounds a full row.
    const int current = countPetsOfType(world, state, slot, config.petMobIndex);
    if (current >= wanted) return false;
    // A squad the cap cut short stays as it is: rebuilding it would recall
    // and re-hatch the same few every tick, since the cap is what is missing,
    // not the pets.
    const int room = kMaxPetEntitiesPerPlayer - (countOwnedPets(world, state) - current);
    if (room <= current) return false;

    const Transform* ownerTransform = world.tryGet<Transform>(player);
    if (!ownerTransform) return false;
    const Vec2 ownerPosition = ownerTransform->position;

    // A squad REPLACES its predecessor rather than joining it: the slot's
    // pets of the type are cleared before summoning, so a squad rebuilt after
    // one of its members died comes back whole rather than as a mixture. Only
    // this slot's -- another egg's squad is its own.
    // An apex egg is five separate eggs (a universal one ten): only the ones whose pet is gone
    // hatch again, and the survivors stay where they are.
    if (apex && isEggPetalId(config.id)) {
        const int missing = std::min(wanted, room) - current;
        if (missing > 0) {
            summonPets(world, registry, player, slot, config.petMobIndex, petRarity, missing,
                       ownerPosition, state, strengthBoost(rarity));
        }
        return missing > 0;
    }
    recallPetsOfType(world, state, slot, config.petMobIndex);
    summonPets(world, registry, player, slot, config.petMobIndex, petRarity, wanted, ownerPosition,
               state, strengthBoost(rarity));
    return true;
}

// Count the pets of type.
// Time O(pets), space O(1).
int PetalSystem::countPetsOfType(World& world, const PetalSlotState& state, std::uint8_t slot,
                                 std::uint16_t mobIndex) {
    if (mobIndex == kInvalidIndex) return 0;
    int count = 0;
    for (const Entity pet : state.slots[static_cast<std::size_t>(slot)].pets) {
        if (!world.isAlive(pet) || world.has<Dead>(pet) || isTimedPet(world, pet)) continue;
        const MobType* type = world.tryGet<MobType>(pet);
        if (type != nullptr && type->configIndex == mobIndex) ++count;
    }
    return count;
}

// Count the owned pets.
// Time O(pets), space O(1).
int PetalSystem::countOwnedPets(World& world, const PetalSlotState& state) {
    int count = 0;
    for (const PetalSlotState::Slot& slot : state.slots) {
        for (const Entity pet : slot.pets) {
            if (world.isAlive(pet) && !world.has<Dead>(pet)) ++count;
        }
    }
    return count;
}

// Recall the pets of type.
// Time O(pets + entities), space O(pets) (amortized).
void PetalSystem::recallPetsOfType(World& world, PetalSlotState& state, std::uint8_t slot,
                                   std::uint16_t mobIndex) {
    if (mobIndex == kInvalidIndex) return;
    std::vector<Entity>& pets = state.slots[static_cast<std::size_t>(slot)].pets;
    // A magic stick's storms outlive a stick's squad being replaced: they were
    // paid for one at a time and run out on their own clock.
    // Check whether the pet was recalled.
    // Callback time O(1), space O(1).
    const auto recalled = [&](Entity pet) {
        const MobType* type = world.tryGet<MobType>(pet);
        return type != nullptr && type->configIndex == mobIndex && !isTimedPet(world, pet);
    };
    // A recalled centipede's body goes with its head, in the same pass, so
    // the replacement is not held back by a body still counted to the cap.
    // Check the body of recalled.
    // Callback time O(1), space O(1).
    const auto bodyOfRecalled = [&](Entity pet) {
        const BodySegment* segment = world.tryGet<BodySegment>(pet);
        return segment != nullptr && segment->chainHead != pet && world.isAlive(segment->chainHead) &&
               recalled(segment->chainHead);
    };
    std::vector<Entity> doomed;
    std::size_t kept = 0;
    for (std::size_t i = 0; i < pets.size(); ++i) {
        const Entity pet = pets[i];
        // A summon the world has already reaped leaves its handle behind.
        // Dropping it here is the only prune a slot whose petal summons
        // nothing itself -- the flower's -- ever gets.
        if (!world.isAlive(pet)) continue;
        if (recalled(pet) || bodyOfRecalled(pet)) {
            doomed.push_back(pet);
            continue;
        }
        pets[kept++] = pet;
    }
    pets.resize(kept);
    // Destroyed after the walk, heads last, so every body could still find
    // its head above. Destroyed, not marked Dead: a recalled summon has not
    // been killed, so it must not raise a death event or drop anything.
    // Keep active pets ahead of recalled pets.
    // Callback time O(1), space O(1).
    std::stable_partition(doomed.begin(), doomed.end(), [&](Entity pet) { return !recalled(pet); });
    for (const Entity pet : doomed)
        world.destroy(pet);
}

// Summon the timed pets.
// Time O(T), space O(S) (including countOwnedPets() and summonRandomPets()).
void PetalSystem::summonTimedPets(World& world, const ContentRegistry& registry, Entity player,
                                  std::uint8_t slot, const PetalConfig& config, const PetalStats& stats,
                                  Rarity rarity, PetalSlotState& state, double nowMillis) {
    const Transform* ownerTransform = world.tryGet<Transform>(player);
    if (ownerTransform == nullptr) return;
    // The same apex rule as a squad: the eternal trio, for the one payment.
    const bool apex = ladderRarity(rarity) == Rarity::Apex;
    const Rarity petRarity = apex ? Rarity::Eternal : rarity;
    const int rolled = config.petMobRandom ? config.rollPetCount(rng_) : std::max(0, config.petCount);
    const int count =
        rolled * (apex ? apexPetCountFor(config.id, rarity) : 1) * (rarity == Rarity::Admin ? 3 : 1) +
        stats.extraPets;
    // At the cap the summon would land nothing, so it is not paid for either.
    if (count <= 0 || countOwnedPets(world, state) >= kMaxPetEntitiesPerPlayer) return;
    if (!spendMana(world, player, stats.petManaCost)) return;
    const double expiresAtMillis = nowMillis + config.petLifetimeMillis * adminReachScale(rarity);
    if (config.petMobRandom) {
        summonRandomPets(world, registry, player, slot, petRarity, count, ownerTransform->position,
                         state, strengthBoost(rarity), expiresAtMillis);
    } else {
        summonPets(world, registry, player, slot, config.petMobIndex, petRarity, count,
                   ownerTransform->position, state, strengthBoost(rarity), expiresAtMillis);
    }
}

// Expire the timed pets.
// Time O(pets), space O(pets).
void PetalSystem::expireTimedPets(World& world, Entity player, double nowMillis) {
    PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    if (state == nullptr) return;
    for (PetalSlotState::Slot& slot : state->slots) {
        std::size_t kept = 0;
        for (const Entity pet : slot.pets) {
            if (!world.isAlive(pet)) continue;
            const Pet* tag = world.tryGet<Pet>(pet);
            if (tag != nullptr && tag->expiresAtMillis > 0.0 && nowMillis >= tag->expiresAtMillis &&
                !world.has<Dead>(pet)) {
                // Destroyed, not killed, as an escort that runs out of time
                // is: the storm blowing itself out is not a death.
                world.destroy(pet);
                continue;
            }
            slot.pets[kept++] = pet;
        }
        slot.pets.resize(kept);
    }
}

// Update the corruption beetles.
// Time O(pets + T + bytes), space O(S + bytes) (including mobIndex()).
void PetalSystem::updateCorruptionBeetles(World& world, const ContentRegistry& registry,
                                          Entity player) {
    const auto* visuals = world.tryGet<PlayerVisuals>(player);
    const auto* state = world.tryGet<PetalSlotState>(player);
    if (!visuals || !state) return;
    const bool corrupting = visuals->equippedCorruption != Rarity::Common;
    const auto beetle = registry.mobIndex("beetle");
    const auto helBeetle = registry.mobIndex("hel_beetle");
    if (beetle == kInvalidIndex || helBeetle == kInvalidIndex) return;

    for (const auto& slot : state->slots) {
        for (const Entity entity : slot.pets) {
            auto* pet = world.tryGet<Pet>(entity);
            auto* type = world.tryGet<MobType>(entity);
            if (!pet || !type || world.has<Dead>(entity) || pet->corruptedBeetle == corrupting ||
                type->configIndex != (corrupting ? beetle : helBeetle))
                continue;

            const std::uint16_t next = corrupting ? helBeetle : beetle;
            const MobConfig& before = registry.mob(type->configIndex);
            const MobConfig& after = registry.mob(next);
            const MobStats stats = registry.mobStats(next, type->rarity);
            // Update the existing pet, preserving its health fraction,
            // summoned strength, owner, and expiry.
            if (auto* health = world.tryGet<Health>(entity)) {
                const double ratio =
                    after.health * after.petHealthScale / (before.health * before.petHealthScale);
                health->current *= ratio;
                health->max *= ratio;
            }
            if (auto* damage = world.tryGet<ContactDamage>(entity)) {
                damage->amount *=
                    after.damage * after.petDamageScale / (before.damage * before.petDamageScale);
            }
            if (auto* armor = world.tryGet<Armor>(entity)) armor->amount = stats.armor;
            if (auto* body = world.tryGet<Body>(entity)) {
                body->radius = stats.radius * type->sizeJitter;
                body->mass = stats.mass;
            }
            type->configIndex = next;
            pet->corruptedBeetle = corrupting;
            if (auto* replicated = world.tryGet<Replicated>(entity)) replicated->typeIndex = next;
            // A snapshot sends the mob type only with a new network ID.
            if (auto* id = world.tryGet<NetId>(entity); id && allocateNetId) {
                id->value = allocateNetId();
            }
        }
    }
}

// Get the hatch pet body.
// Time O(slots + T), space O(slots + S).
Entity PetalSystem::hatchPetBody(World& world, const ContentRegistry& registry, Entity player,
                                 std::uint8_t slot, std::uint16_t mobIndex, Rarity rarity, Vec2 at,
                                 double angle, Realm realm, double radius, double sizeJitter,
                                 double strength, double expiresAtMillis) {
    const Faction* ownerFaction = world.tryGet<Faction>(player);
    const Faction faction = ownerFaction ? *ownerFaction : Faction{Team::Players, false};
    const MobConfig& config = registry.mob(mobIndex);
    MobStats mob = registry.mobStats(mobIndex, rarity, scalingIn(realm));
    // Health and damage climb the PETAL ladder, not the mob one. A pet comes
    // out of an egg worn in the loadout, so a tier of egg is worth what a tier
    // of any other petal is worth: 3x. The wild health ladder is superlinear on
    // purpose, to make each tier a wall, and an eternal pet on it carried over a
    // thousand times what this gives it. Damage is 3x a tier on both ladders
    // up to eternal, the top a pet reaches, so taking it from here is what
    // keeps the two in step rather than a change in what a pet hits for.
    // The Rift's ladder in the Custom mode, as every petal there is on.
    const double ladder =
        scalingIn(realm) == StatScaling::Rift ? riftScale(rarity) : petalStatScale(rarity);
    // The summoned-only nerf (MobConfig::petHealthScale/petDamageScale), on
    // top of the ladder: the digger's wild line is tuned for a mob that crawls
    // out of a dying ant hole, and as a permanent escort it outclassed every
    // other egg at the same tier. Every other mob's scales are 1.
    mob.health = config.health * ladder * config.petHealthScale * strength;
    mob.damage = config.damage * ladder * config.petDamageScale * strength;
    // The summoning petal's own pet damage scale (PetalConfig::petDamageScale),
    // read off the slot as equipped so a mimic's pets are its copy's.
    if (const Loadout* loadout = world.tryGet<Loadout>(player);
        loadout != nullptr && slot < kLoadoutSlots) {
        const EquippedPetal summoner = equippedPetal(registry, *loadout, slot);
        if (!summoner.empty() && summoner.configIndex < registry.petalCount()) {
            mob.damage *= registry.petal(summoner.configIndex).petDamageScale;
        }
    }
    // The Pet Health talent is the Petal Health talent for the squad: the same
    // curve, and on this pool alone. Read at the hatch, as the petal talent is
    // read when the slot's pool is sized, so a tier bought while the squad is
    // out reaches the next one summoned.
    if (const PlayerSkillTree* tree = world.tryGet<PlayerSkillTree>(player)) {
        mob.health *= tree->skills.healthScale(SkillId::PetHealth);
    }
    // Zero means "unstated", and an unstated range reads as the default chase
    // range wherever a pet's target acquisition consumes it -- so the bonus is
    // added first and the fallback only covers a pet that still has none.
    const double range = mob.aggroRange + rarityIndex(rarity) * kPetAggroRangePerRarity;
    const double aggroRange = range > 0.0 ? range : kEnemyChaseRange;

    MobAi ai;
    // Whatever the mob is in the wild, at this tier. The reference is
    // explicit that taming overrides nothing: a hostile or neutral mob
    // fights for its owner, a passive one still will not, and a sandstorm
    // still drifts, on a leash to its owner.
    ai.kind = mob.ai;
    ai.aggroRange = aggroRange;
    const Entity pet =
        prefab::mob(world, MobType{mobIndex, rarity, sizeJitter, {}}, Transform{at, angle, realm},
                    Body{radius, mob.mass}, faction, Health{mob.health, mob.health}, Armor{mob.armor},
                    ai, Pet{player, slot, expiresAtMillis});
    if (mob.evasion > 0.0) world.add<Evasion>(pet, Evasion{mob.evasion});
    // An undead summon rises from a killing blow just like its wild counterpart.
    if (const double undead = mobUndeadMillis(config, rarity); undead > 0.0) {
        world.add<RisesUndead>(pet, RisesUndead{undead});
    }
    world.add<ContactDamage>(pet, ContactDamage{mob.damage, kMobHitIntervalMillis});
    if (const Loadout* worn = world.tryGet<Loadout>(player); worn != nullptr && slot < worn->slots.size()) {
        const std::uint16_t from = worn->slots[slot].configIndex;
        if (from < registry.petalCount() && isEggPetalId(registry.petal(from).id)) {
            world.get<Pet>(pet).fromEgg = true;
        }
    }

    assignNetId(world, pet);

    // An AMMUNITION ring, fitted and stocked at the hatch as a wild one is at
    // its spawn: a summoned dandelion sheds seeds when it is hit, and they hit
    // for what the pet hits for. Last, because the seeds are creates.
    if (config.petalRing.present && config.petalRing.shootOnHit &&
        config.petalRing.petalIndex != kInvalidIndex && config.petalRing.count > 0) {
        MobPetalRing ring;
        ring.seats.assign(static_cast<std::size_t>(config.petalRing.count), NULL_ENTITY);
        ring.orbit = radius * config.petalRing.orbitScale;
        ring.seedRadius = radius * config.petalRing.hitScale;
        world.add<MobPetalRing>(pet, ring);
        spawnMobRingSeeds(world, registry, pet, config.petalRing, mob.damage, mob.mass, rarity,
                          allocateNetId);
    }
    return pet;
}

// Summon the pets.
// Time O(items * entities + T), space O(S) (amortized).
void PetalSystem::summonPets(World& world, const ContentRegistry& registry, Entity player,
                             std::uint8_t slot, std::uint16_t mobIndex, Rarity rarity, int count,
                             Vec2 at, PetalSlotState& state, double strength, double expiresAtMillis) {
    if (mobIndex == kInvalidIndex || count <= 0) return;
    PetalSlotState::Slot& slotState = state.slots[static_cast<std::size_t>(slot)];

    const MobConfig& config = registry.mob(mobIndex);
    const MobStats mob = registry.mobStats(mobIndex, rarity);
    // Smaller than the wild animal. Mass stays the tier's, exactly as a wild
    // mob's does whatever body it rolled.
    const double petSizeScale = petBodyScale(rarity);
    const Transform* ownerAt = world.tryGet<Transform>(player);
    const Realm realm = ownerAt != nullptr ? ownerAt->realm : Realm::Overworld;
    if (!registry.mobAllowedIn(mobIndex, realm) || config.creationRetired) return;
    // A centipede or a leech arrives whole, as a wild one does: the head and
    // its body, every segment one more of the owner's pets.
    const bool chain = config.segmentCount > 0 &&
                       registry.mobAllowedIn(config.segmentBodyIndex, realm) &&
                       !registry.mob(config.segmentBodyIndex).creationRetired;

    // Counted once and carried, because the summons below are what change it.
    int owned = countOwnedPets(world, state);
    for (int i = 0; i < count; ++i) {
        // Checked per summon, as the reference checks it: a squad that runs
        // into the ceiling lands the members it had room for.
        if (owned >= kMaxPetEntitiesPerPlayer) return;
        const double sizeJitter = config.rollRandomSize(rng_) * petSizeScale;
        const double radius = mob.radius * sizeJitter;
        const Vec2 spawnAt = at + rng_.insideCircle(radius * 2.0 + kPlayerBaseRadius);
        const double angle = rng_.angle();
        const Entity pet = hatchPetBody(world, registry, player, slot, mobIndex, rarity, spawnAt, angle,
                                        realm, radius, sizeJitter, strength, expiresAtMillis);
        slotState.pets.push_back(pet);
        ++owned;

        // The queen's soldiers: her own clock, hatched as more of the owner's
        // pets (runPetBroods) rather than as the wild escorts a Spawner fields.
        if (config.periodicSpawn.present && config.periodicSpawn.mobIndex != kInvalidIndex) {
            world.add<PetBrood>(pet);
        }

        if (!chain) continue;
        BodySegment headLink;
        headLink.head = true;
        headLink.chainHead = pet;
        headLink.sharedHealth = config.sharedSegmentHealth;
        world.add<BodySegment>(pet, headLink);

        // Laid straight back from the head, at the head's tier and the pet's
        // scale, as SpawnSystem::spawnBodyChain lays a wild one.
        const MobStats bodyStats = registry.mobStats(config.segmentBodyIndex, rarity);
        const double bodyRadius = bodyStats.radius * petSizeScale;
        if (!(bodyRadius > 0.0)) continue;
        const Body* headBody = world.tryGet<Body>(pet);
        double leaderRadius = headBody != nullptr ? headBody->radius : bodyRadius;
        const Vec2 back = Vec2::fromAngle(angle + kPi);
        Entity ahead = pet;
        Vec2 place = spawnAt;
        for (int s = 1; s <= config.segmentCount && owned < kMaxPetEntitiesPerPlayer; ++s) {
            const double spacing = config.segmentSpacing(leaderRadius, bodyRadius);
            leaderRadius = bodyRadius;
            place = place + back * spacing;
            const Entity segment =
                hatchPetBody(world, registry, player, slot, config.segmentBodyIndex, rarity, place,
                             angle, realm, bodyRadius, petSizeScale, strength, expiresAtMillis);
            BodySegment link;
            link.ahead = ahead;
            link.spacing = spacing;
            link.chainHead = pet;
            link.segmentIndex = s;
            link.sharedHealth = config.sharedSegmentHealth;
            world.add<BodySegment>(segment, link);
            if (BodySegment* leader = world.tryGet<BodySegment>(ahead)) leader->behind = segment;
            slotState.pets.push_back(segment);
            ++owned;
            ahead = segment;
        }
    }
}

// Summon the random pets.
// Time O(items + T), space O(S) (including randomPetFighters() and summonPets()).
void PetalSystem::summonRandomPets(World& world, const ContentRegistry& registry, Entity player,
                                   std::uint8_t slot, Rarity rarity, int count, Vec2 at,
                                   PetalSlotState& state, double strength, double expiresAtMillis) {
    const std::vector<std::uint16_t> fighters = registry.randomPetFighters(rarity);
    if (fighters.empty()) return;
    const auto choices = static_cast<std::uint32_t>(fighters.size());
    for (int i = 0; i < count; ++i) {
        summonPets(world, registry, player, slot, fighters[rng_.below(choices)], rarity, 1, at, state,
                   strength, expiresAtMillis);
    }
}

// Run the pet broods.
// Time O(n^2 + T), space O(entities + S) (including summonPets()).
void PetalSystem::runPetBroods(World& world, const ContentRegistry& registry, Entity player,
                               double nowMillis) {
    PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    if (state == nullptr) return;
    // Snapshotted first: every hatch below is a create, and the slot lists it
    // appends to are the ones being walked.
    broodScratch_.clear();
    for (std::size_t s = 0; s < state->slots.size(); ++s) {
        for (const Entity pet : state->slots[s].pets) {
            if (world.isAlive(pet) && !world.has<Dead>(pet) && world.has<PetBrood>(pet)) {
                broodScratch_.push_back({pet, static_cast<std::uint8_t>(s)});
            }
        }
    }

    for (const auto& [queen, slot] : broodScratch_) {
        PetBrood* brood = world.tryGet<PetBrood>(queen);
        const MobType* type = world.tryGet<MobType>(queen);
        const Transform* transform = world.tryGet<Transform>(queen);
        if (brood == nullptr || type == nullptr || transform == nullptr) continue;

        std::size_t live = 0;
        for (const Entity child : brood->children) {
            if (world.isAlive(child) && !world.has<Dead>(child)) brood->children[live++] = child;
        }
        brood->children.resize(live);

        if (nowMillis < brood->nextSpawnMillis) continue;
        const PeriodicSpawnSpec& spec = registry.mob(type->configIndex).periodicSpawn;
        brood->nextSpawnMillis = nowMillis + std::max(1.0, spec.intervalMillis);
        if (static_cast<int>(live) >= spec.maxAlive) continue;

        // The wild queen's rule for her soldiers' tier: hers, offset, and held
        // to ultra like every minion. Timed on the spec's lifetime, which also
        // keeps them out of a soldier egg's squad count.
        const Rarity childRarity =
            minionRarity(clampLadderRarity(rarityIndex(type->rarity) + spec.rarityOffset));
        const double expires = spec.lifetimeMillis > 0.0 ? nowMillis + spec.lifetimeMillis : 0.0;
        const Vec2 from = transform->position;
        PetalSlotState* current = world.tryGet<PetalSlotState>(player);
        if (current == nullptr) return;
        const std::size_t before = current->slots[slot].pets.size();
        summonPets(world, registry, player, slot, spec.mobIndex, childRarity, 1, from, *current, 1.0,
                   expires);
        if (current->slots[slot].pets.size() > before) {
            const Entity child = current->slots[slot].pets[before];
            if (PetBrood* again = world.tryGet<PetBrood>(queen)) again->children.push_back(child);
        }
    }
}

// Corrupt the flower.
// Time O(1), space O(1).
void PetalSystem::corruptFlower(World& world, Entity player, double nowMillis) {
    PlayerVisuals* visuals = world.tryGet<PlayerVisuals>(player);
    if (visuals == nullptr || visuals->corrupted) return;
    visuals->corrupted = true;
    visuals->corruptionHarmless = true;
    visuals->corruptionHarmlessUntilMillis = nowMillis + kCorruptionHarmlessMillis;
}

// Crack the flower petal.
// Time O(bytes + T), space O(bytes + S).
void PetalSystem::crackFlowerPetal(World& world, const ContentRegistry& registry, Entity player,
                                   Entity petal, std::uint8_t slot, Rarity rarity, Vec2 at,
                                   double nowMillis) {
    // Zeroed rather than destroyed, exactly as the reference zeroes the
    // instance: the slot's ordinary break path then pays the reload, so a
    // cracked flower comes back on its cooldown like any other spent petal.
    if (Health* health = world.tryGet<Health>(petal)) health->current = 0.0;

    // One crack in twenty is the glitch itself, and it takes the flower that
    // was carrying the petal instead of opening onto a squad.
    if (rarity != Rarity::Admin && rng_.chance(kFlowerCorruptChance)) {
        // The reference corrupts the splitter half alongside this one. This
        // server has a splitter too (server/splitter.cpp), but halves are a
        // session's business and this system has no view of sessions, so only
        // the half that cracked the petal is corrupted: a known gap, not a rule.
        corruptFlower(world, player, nowMillis);
        return;
    }

    const std::uint16_t mobIndex = registry.mobIndex(kFlowerPetMobId);
    if (mobIndex == kInvalidIndex) return;
    PetalSlotState* state = world.tryGet<PetalSlotState>(player);
    if (state == nullptr) return;
    // Apex is clamped here rather than left to the summon's own apex rule,
    // which would turn the three this petal promises into nine. Universal
    // with it, its 3x carried as strength.
    const Rarity petRarity = ladderRarity(rarity) == Rarity::Apex ? Rarity::Eternal : rarity;
    recallPetsOfType(world, *state, slot, mobIndex);
    // At the PETAL, not at the flower: the squad lands on the mob that broke
    // it, which is the whole point of the petal.
    summonPets(world, registry, player, slot, mobIndex, petRarity, kFlowerPetCount, at, *state,
               strengthBoost(rarity));
}

// Credit the kills.
// Time O(deaths), space O(1).
void PetalSystem::creditKills(World& world, const CombatSystem& combat, double nowMillis) {
    for (const CombatSystem::DeathRecord& death : combat.deaths()) {
        // Struck, so a leech's segments going down with their pool are one
        // kill and not one per bead, and a nest handed to its top damager is
        // nobody's. A pet's blow is already its owner's (Dead::killer).
        if (!death.struck || death.wasPlayer || death.killer == NULL_ENTITY) continue;
        if (!world.isAlive(death.killer) || !world.has<MobTag>(death.entity)) continue;
        creditKill(world, death.killer, nowMillis);
    }
}

// Credit the kill.
// Time O(1), space O(1) (amortized).
void PetalSystem::creditKill(World& world, Entity killer, double nowMillis) {
    // Read off the modifiers this tick's petal pass published, so it is the
    // bar the flower was wearing when it landed the blow.
    const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(killer);
    if (modifiers == nullptr || modifiers->killHealDurationMillis <= 0.0) return;
    PetalSlotState* state = world.tryGet<PetalSlotState>(killer);
    if (state == nullptr) return;
    state->killHealStacks.push_back(nowMillis + modifiers->killHealDurationMillis);
}

// Land the shots.
// Time O(items * entities + items^2 + T), space O(S) (amortized).
void PetalSystem::landShots(World& world, const ContentRegistry& registry,
                            const std::vector<ShotLanding>& landings, const Terrain* terrain) {
    // Placed rather than moved, so the rescue that movement must never use is
    // the right call here: a shot flies over walls, and where it touched a mob
    // hugging one can be inside it.
    // Store down.
    // Callback time O(T), space O(S) (including resolveCircle()).
    const auto putDown = [&](Entity pet, Vec2 at, Realm realm) {
        Transform* transform = world.tryGet<Transform>(pet);
        if (transform == nullptr) return;
        const Body* body = world.tryGet<Body>(pet);
        transform->position = terrain != nullptr && body != nullptr
                                  ? terrain->resolveCircle(at, body->radius, realm)
                                  : at;
    };

    for (const ShotLanding& landing : landings) {
        if (landing.petalIndex == kNoPetal || landing.slot >= kLoadoutActiveSlots) continue;
        const ProjectileSpec& spec = registry.petal(landing.petalIndex).projectile;
        const std::uint16_t mobIndex = spec.summonMobIndex;
        if (mobIndex == kInvalidIndex || spec.summonMax <= 0) continue;
        if (!world.isAlive(landing.owner) || world.has<Dead>(landing.owner)) continue;
        PetalSlotState* state = world.tryGet<PetalSlotState>(landing.owner);
        const Transform* ownerAt = world.tryGet<Transform>(landing.owner);
        if (state == nullptr || ownerAt == nullptr) continue;
        // A shot outlives the ring that fired it. One that lands after its
        // petal came off has nothing left to file a summon under -- filed
        // under whatever replaced it, the summon would outlast every recall
        // meant to take it -- and one that lands after the flower left the
        // realm would summon where the flower is not.
        PetalSlotState::Slot& slotState = state->slots[landing.slot];
        if (slotState.configIndex != landing.petalIndex || ownerAt->realm != landing.realm) {
            continue;
        }

        // A recalled, killed or retired summon leaves its handle behind.
        std::vector<Entity>& summons = state->shotSummons;
        summons.erase(
            std::remove_if(summons.begin(), summons.end(),
                           // Choose which summons to remove.
                           // Callback time O(1), space O(1).
                           [&](Entity pet) { return !world.isAlive(pet) || world.has<Dead>(pet); }),
            summons.end());
        // Find a petal of the specified type.
        // Callback time O(1), space O(1).
        const auto ofType = [&](Entity pet) {
            const MobType* type = world.tryGet<MobType>(pet);
            return type != nullptr && type->configIndex == mobIndex;
        };
        const int out = static_cast<int>(std::count_if(summons.begin(), summons.end(), ofType));

        if (out < spec.summonMax) {
            // The flower petal's rule for the tier: apex is clamped to eternal
            // rather than left to multiply the one summon this landing buys.
            const Rarity petRarity =
                ladderRarity(landing.rarity) == Rarity::Apex ? Rarity::Eternal : landing.rarity;
            const std::size_t before = slotState.pets.size();
            summonPets(world, registry, landing.owner, landing.slot, mobIndex, petRarity, 1, landing.at,
                       *state, strengthBoost(landing.rarity));
            if (slotState.pets.size() > before) {
                const Entity pet = slotState.pets[before];
                putDown(pet, world.get<Transform>(pet).position, landing.realm);
                summons.push_back(pet);
                continue;
            }
            // The pet cap had no room for another: the ones out answer by
            // moving instead.
        }

        const auto oldest = std::find_if(summons.begin(), summons.end(), ofType);
        if (oldest == summons.end()) continue;
        const Entity pet = *oldest;
        const Transform* petAt = world.tryGet<Transform>(pet);
        if (petAt == nullptr || petAt->realm != landing.realm) continue;
        putDown(pet, landing.at, landing.realm);
        // Whatever it was doing where it was, as an admin teleport drops it.
        if (Motion* motion = world.tryGet<Motion>(pet)) motion->velocity = {0, 0};
        if (Knockback* knockback = world.tryGet<Knockback>(pet)) *knockback = Knockback{};
        // Placed now, so it is the newest: the next landing at the cap moves
        // the one that has stood longest instead of this one again.
        summons.erase(oldest);
        summons.push_back(pet);
    }
}

} // namespace flix
