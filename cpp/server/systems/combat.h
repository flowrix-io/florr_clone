#pragma once
// Route hits through applyDamage so team checks, immunity, damage credit,
// effects and death all agree. Heals, revives and pool adjustments have
// their own rules.
//
// Collect targets before applying damage. Adding Dead moves a victim to
// another archetype and can invalidate every pointer in Query::each.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <array>
#include <unordered_set>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "server/replication.h"
#include "server/squads.h"
#include "shared/core/types.h"
#include "shared/ecs/command_buffer.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/effect.h"
#include "shared/ecs/world.h"
#include "shared/game/config.h"
#include "shared/game/rarity.h"
#include "shared/game/spatial.h"
#include "shared/game/tick_rate.h"

namespace flix {

class Terrain;
class WorldMaps;

/// How long a hit keeps the client's white flash lit. Short: it reads as an
/// impact rather than a status, and it is refreshed by every landed hit, so a
/// sustained beating stays lit without anything having to track that.
inline constexpr double kHurtFlashMillis = 120.0;

/// How far one duellist's swing shoves the other flower, in world units,
/// delivered as momentum (see shoveSpeed). Not mass-scaled.
inline constexpr double kMobContactKnockback = 25.0;

/// gardn's flower-off-mob bounce (Collision.cc _cancel_movement), in units a
/// second added to the flower's velocity: a kick of PLAYER_ACCELERATION plus
/// twice the closing speed, the closing speed floored at half an acceleration
/// and capped at twenty-five. gardn's figures are per 20 Hz tick; the kick and
/// the floor land on EVERY tick the pair overlaps, so they are restated for
/// this server's tick rate to push as hard per second (gardn's own at 20 Hz).
/// The reflection is a one-off -- once it lands the pair is parting -- and is
/// not rescaled.
inline constexpr double kGardnBounceKick = tickrate::everyTickPerTick(5.0 * 20.0, 20);
inline constexpr double kGardnBounceMinClosing = tickrate::everyTickPerTick(2.5 * 20.0, 20);
inline constexpr double kGardnBounceMaxClosing = 125.0 * 20.0;

/// What a gardn-motion mob (MobStats::gardnMotion) is knocked back by when its
/// body touches a flower, units a second added to its carried velocity,
/// before the mass split below.
///
/// gardn's _deal_knockback puts 20 units a tick into the mob's velocity and 10
/// more into its collision push, which under its 1/3 friction carries the mob
/// 60 units per unit of mass share. A kick of this size decays through
/// gardnStep() over the same 60. The mob takes the flower's share of the
/// pair's mass (Body::mass against the flower's 1): a common ladybug 0.31 of
/// it, a mythic one 0.13. The flower's half of the touch is the bounce above.
inline constexpr double kGardnContactRecoil = 560.0;

/// How long a petal waits between swings at the SAME flower.
///
/// Against a mob an ordinary petal is not throttled at all; against a duellist
/// it is, and per victim rather than per petal, so one petal can reach two
/// flowers in a tick but neither of them twice. A petal that declares its own
/// `damageCooldown` uses that instead.
inline constexpr double kPvpPetalHitIntervalMillis = 250.0;

/// What a swing at another flower costs the petal: a flat point, never the
/// victim's damage stat. A flower's body damage would shatter a common ring on
/// the first hit, which is why the reference charges a fixed number here and
/// the mob's own damage against a mob.
inline constexpr double kPvpPetalSelfDamage = 1.0;

/// How long a ground effect's slow outlives standing in it. Refreshed every
/// tick while inside, so this is only the tail after walking out -- long
/// enough that the debuff does not strobe at the boundary, short enough that
/// escaping a web means something.
inline constexpr double kGroundEffectSlowLingerMillis = 250.0;
/// What every hit on a flower leaves it untouchable for, and all that paces a
/// mob resting on it. Stated in contact bites: the reference's 50 ms at 30 Hz
/// spans one chance to bite but not two, so resting contact bites every other
/// one. Held at a bite and a half so it still does, whatever the tick rate --
/// 50 ms, 15 bites a second, the reference's own -- where a figure in ticks
/// would shrink with the tick and bite more often the faster the server ran.
/// Two bites landing on the same tick are each judged at their own time
/// (ContactClock::agoMillis), so the second of them is refused by the first's
/// window and the one after that is not.
inline constexpr double kPostHitInvulnerabilityMillis = 1.5 * kContactBiteMillis;
/// A shield's exponential time constant (gardn's 15 s): left alone it keeps
/// about 37% of itself after this long. Below kShieldDropBelow it is gone.
inline constexpr double kShieldDecaySeconds = 15.0;
inline constexpr double kShieldDropBelow = 0.5;

/// How long a bur's armour strip lasts after the last hit that refreshed it.
///
/// Long enough to survive a reload -- a bur's own cooldown is 2000 ms, and a
/// debuff that lapsed inside that would be a petal that never has its effect
/// up when the rest of the ring lands -- and short enough that a boss somebody
/// grazed and walked away from is whole again by the time it is found.
inline constexpr double kArmorShredMillis = 5000.0;

/// Slack added to every broadphase query, in world units.
///
/// The exact circle test decides what was hit. This slack also covers bodies
/// whose own radius is not represented in a point-centred field query and
/// protects focused tests that intentionally build a minimal broadphase.
inline constexpr double kBroadphasePad = 24.0;

/// What paces a lightning strike when neither the strike nor the mob carrying
/// it states a gap.
///
/// A firefly ships `cooldown: 0` -- it has no volley and no attack cadence to
/// state -- and an unpaced contact strike would fire on all thirty ticks a
/// flower spends walking through one, which is thirty shocks a second.
inline constexpr double kDefaultLightningCooldownMillis = 1000.0;

/// Ticks between HitCooldowns sweeps. The entries are only a correctness
/// concern while they are in the future; the sweep exists so a petal that has
/// grazed ten thousand mobs is not still carrying all ten thousand.
inline constexpr int kCooldownPruneTicks = 50;

/// Depth limit when resolving a petal/pet/projectile back to the player behind
/// it. A cycle in the owner links would otherwise hang the tick, and this is
/// a wire-fed graph -- it is not allowed to be able to.
inline constexpr int kMaxOwnerHops = 8;

/// Why damage is being applied, which decides how the client hears about it.
///
/// The reference narrates damage on exactly two channels -- `enemiesDamaged`
/// for mobs, `playerDamaged` for flowers -- and both carry a number for a
/// poison tick and for a sponge repayment exactly as they do for a petal hit.
/// What the kind actually decides is the white flash, which is also the signal
/// a neutral mob retaliates on, and the colour the number is drawn in.
enum class DamageKind : std::uint8_t {
    Direct = 0,   ///< a landed hit: flashes, and so provokes a neutral mob
    Periodic = 1, ///< a drip, reported in the ordinary colour
    Poison = 2,   ///< a drip the client tints purple and offsets sideways
    /// A lightning strike. A direct hit with a cyan number that bypasses
    /// mob and Poker Chip evasion.
    Lightning = 3,
    /// What a petal pays for a hit it landed: the struck mob's body damage,
    /// billed back to the petal. Silent like a drip -- the reference charges
    /// it without flashing the ring -- but a discrete blow as far as ARMOUR is
    /// concerned, which is the whole of bone: its armour is there to blunt
    /// exactly this.
    Recoil = 4,
    /// The share of a hit a salt deals back to whoever landed it. Flashes like
    /// the hit it answers. A fly can dodge it, but it cannot trigger another
    /// reflection between two salted duellists.
    Reflect = 5,
    /// A glitch petal's hit or shot. Like Lightning, a landed hit in every
    /// respect the simulation can see, whose floating number is green. The
    /// amount is rolled before it gets here (rollGlitchDamage).
    Glitch = 6,
    /// A map's standing glitch drain (MapData::glitchDamagePerSecond): a drip
    /// in every respect, exactly as Periodic is, whose number is green.
    GlitchDrip = 7,
    /// The Universal's phase-three entry wave. A discrete lethal encounter
    /// hit, respecting Shovel, Bandage and the encounter's Second Chance save.
    UniversalDomain = 8,
    UniversalLaser = 9, ///< rotating encounter beam, using the same defenses
};

/// Whether this kind is a landed hit rather than a drip. Everything in
/// applyDamage that used to ask `kind == Direct` asks this.
/// Check for a direct hit.
/// Time O(1), space O(1).
inline constexpr bool isDirectHit(DamageKind kind) {
    return kind == DamageKind::Direct || kind == DamageKind::Lightning || kind == DamageKind::Glitch ||
           kind == DamageKind::UniversalDomain || kind == DamageKind::UniversalLaser;
}

/// Whether the victim's Armor comes off this kind. Every landed hit, and the
/// recoil a petal pays for one; never a drip, where a flat subtraction from
/// each sliver would be immunity rather than a tax.
/// Check the armor blunts.
/// Time O(1), space O(1).
inline constexpr bool armorBlunts(DamageKind kind) {
    return isDirectHit(kind) || kind == DamageKind::Recoil;
}

/// A swing can spend the petal's health even when it only applies a status or
/// knockback. A high-tier Glitch heals its own pets and never swings at mobs.
inline bool petalCanSwing(const PetalConfig& config, const PetalStats& stats) {
    if (stats.healsOwnPets) return false;
    return stats.damage > 0.0 || stats.critDamage > 0.0 || stats.poisonPerSecond > 0.0 ||
           stats.slowFactor < 1.0 || stats.knockback > 0.0 || stats.armorReduction > 0.0 ||
           stats.noHealDurationMillis > 0.0 || stats.extraPoisonMillis > 0.0 ||
           petalDividesMobs(config) || config.damageFromMobBody || stats.reflectionSpeedMultiplier > 0.0;
}

/// A glitch petal's hit is unreliable: a quarter land at half damage, 40% land
/// at +76.25%, and the remaining 35% land at the petal's ordinary damage. That
/// averages 118% of it (0.25 * 0.5 + 0.40 * 1.7625 + 0.35 = 1.18), which is the
/// figure to keep when tuning any of these.
inline constexpr double kGlitchWeakChance = 0.25;
inline constexpr double kGlitchWeakScale = 0.5;
inline constexpr double kGlitchStrongChance = 0.40;
inline constexpr double kGlitchStrongScale = 1.7625;

/// What a glitch hit's damage is multiplied by, for a roll in [0, 1).
/// Calculate the glitch damage scale.
/// Time O(1), space O(1).
inline constexpr double glitchDamageScale(double roll) {
    if (roll < kGlitchWeakChance) return kGlitchWeakScale;
    if (roll < kGlitchWeakChance + kGlitchStrongChance) return kGlitchStrongScale;
    return 1.0;
}

struct DamageResult {
    double applied = 0;   ///< health actually removed, after clamping to what was left
    bool killed = false;  ///< this application is the one that marked Dead
    bool refused = false; ///< nothing happened: invulnerable, same side, already dead
    /// The victim's evasion roll made this hit miss. Not a refusal: the swing
    /// was legitimate and spends whatever pacing a landed one would, but it
    /// touched nothing, so a caller lands none of its riders on the victim.
    bool dodged = false;
};

/// A summoning shot (ProjectileSpec::summonMobIndex) that landed on a mob this
/// tick. Combat only sees it land; the summon is the ring's business, and the
/// server hands the list over once combat is done (PetalSystem::landShots).
struct ShotLanding {
    Entity owner = NULL_ENTITY;
    std::uint8_t slot = kLoadoutSlots;
    std::uint16_t petalIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
    Realm realm = Realm::Overworld;
    /// The point on the shot's path closest to the mob it hit.
    Vec2 at;
};

/// A mob a petal turned this tick: a C++ a yin yang landed on, which becomes
/// a C-- (petalInvertsCpp). Combat only sees the hit; the swap is the
/// spawner's, made once combat is done (SpawnSystem::convertMob).
struct MobConversion {
    Entity mob = NULL_ENTITY;
    std::uint16_t into = kInvalidIndex;
};

/// A mob a divider landed on this tick (petalDividesMobs). Combat only sees the
/// hit; the pieces are the spawner's, made once combat is done
/// (SpawnSystem::divideMob), and the slot named here breaks only if they are.
struct MobDivision {
    Entity mob = NULL_ENTITY;
    int pieces = 0;
    Entity petal = NULL_ENTITY;
    Entity owner = NULL_ENTITY;
    std::uint8_t slot = 0;
};

/// A shot's velocity after bouncing off a round body, mirror-fashion: the
/// part into the body turned round, the part along it kept. `toBody` points
/// from where the shot met it to the body's centre. A carrot's.
/// Get the bounce off body.
/// Time O(1), space O(1).
Vec2 bounceOffBody(Vec2 velocity, Vec2 toBody);

class CombatSystem {
  public:
    // Initialize the combat system.
    // Time O(1), space O(1).
    CombatSystem();
    // Release resources held by the combat system.
    // Time O(1), space O(1).
    ~CombatSystem();
    CombatSystem(const CombatSystem&) = delete;
    CombatSystem& operator=(const CombatSystem&) = delete;

    /// Who ranks together when a mob's XP is shared out. Null means nobody is
    /// squadded, which is the ordinary case; the loot system reads the same
    /// table so the two payouts cannot disagree about who earned the kill.
    const SquadEntityIndex* squads = nullptr;

    /// Universal events count actual HP removed, attributed through petals,
    /// pets and reflected shots to their player. Called only for the event's
    /// root; overkill, healing and rejected hits never enter this ledger.
    std::function<void(Entity, Entity, double)> onUniversalDamage;
    /// Every hit that takes health off a mob, as (victim, credited player,
    /// share): the weekly board's damage. The server filters what counts.
    std::function<void(Entity, Entity, double)> onPlayerDamage;

    /// The walls a mob's bump shoves a flower against. Null in a focused
    /// simulation with no map, where the shove is a plain displacement; the
    /// runtime MUST point it at the server's terrain, or a big mob walking
    /// into a flower that stands against a wall pushes it into the wall --
    /// through a thin one, and into a thick one deep enough to be stuck there.
    const Terrain* terrain = nullptr;

    /// The maps, for a realm's standing damage (tickRealmDamage). Null in a
    /// focused simulation, where no realm drains anyone.
    const WorldMaps* worldMaps = nullptr;
    /// The rarity a realm's standing damage scales by, as a mob's damage does
    /// (mobDamageScale): a dungeon copy's is its nest's. False -- and unset,
    /// in a focused simulation -- leaves the map's figure as it is.
    std::function<bool(Realm, Rarity&)> realmRarity;

    /// One complete combat tick. Kept for focused simulations; GameServer uses
    /// the three phase methods below so flower/petal contact can happen before
    /// mob movement while projectiles and ground effects happen after it.
    /// Resolve combat for this tick.
    /// Time O(entities + candidates + T), space O(entities + S) (including hit checks and effects).
    void run(World& world, const SpatialGrid& grid, const ContentRegistry& content, double nowMillis,
             double dt, CommandBuffer& commands, EventQueue& events);

    /// Opens a combat tick and applies poison/status expiry. Call exactly once.
    /// Start the tick.
    /// Time O(n + T), space O(S).
    void beginTick(World& world, double nowMillis, double dt, EventQueue& events);

    /// Resolves body and petal contact from the pre-mob-movement world, which
    /// is where the TypeScript player pipeline performs those collisions.
    /// Run the contact phase.
    /// Time O(entities + candidates + T), space O(entities + S) (including hit checks and effects).
    void runContactPhase(World& world, const SpatialGrid& grid, const ContentRegistry& content,
                         double nowMillis);

    /// Resolves post-movement projectiles/ground fields and closes the tick.
    /// Called with a name after each step of runWorldPhase, so the server's
    /// per-phase tick timing (the debug panel's rows) can split the world
    /// phase -- projectiles, clouds, lightning -- instead of one "combat".
    /// The name must be a string literal: it is kept by pointer.
    std::function<void(const char*)> onPhase;
    /// Work in the last projectile pass, before the exact collision tests.
    std::size_t projectileCount() const { return shots_.size(); }
    std::uint64_t projectileCandidates() const { return projectileCandidates_; }
    // Run the world phase.
    // Time O(entities + candidates + T), space O(entities + S) (including hit checks and effects).
    void runWorldPhase(World& world, const SpatialGrid& grid, const ContentRegistry& content,
                       double nowMillis, double dt);

    /// The single damage path. Returns what actually landed.
    ///
    /// `source` is whatever dealt the hit -- a mob, a petal, a projectile, a
    /// ground effect -- not necessarily a player; the player to credit is
    /// resolved from it. NULL_ENTITY is a legitimate source and means the
    /// environment, which no faction rule protects anyone from.
    ///
    /// Not const-safe against iteration: see the structural trap above.
    /// Apply damage and trigger hit effects.
    /// Time O(targets + T), space O(depth + S) (including triggered effects).
    DamageResult applyDamage(World& world, Entity victim, Entity source, double amount,
                             double nowMillis, DamageKind kind = DamageKind::Direct,
                             ElementalHit elemental = {});

    /// The phase-three entry wave: one lethal hit to each flower in this
    /// realm and radius. Called after beginTick so deaths and cues are kept.
    /// Update the universal domain wave.
    /// Time O(entities + players + T), space O(S) (including applyDamage()).
    void universalDomainWave(World& world, Entity root, Vec2 centre, Realm realm, double radius,
                             double nowMillis);

    // Update the universal lasers.
    // Time O(entities + targets + T), space O(S) (including applyDamage()).
    void universalLasers(World& world, Entity root, double visualScale, double fromMillis,
                         double nowMillis);

    /// One lightning strike thrown BY A MOB: every flower whose centre is
    /// inside `radius` of `at` takes `damage` as DamageKind::Lightning, and the
    /// client is sent the arms to draw.
    ///
    /// Damage lands here and now rather than through the one-tick damage field
    /// a petal's strike leaves behind. Two reasons. The field pass runs after
    /// the contact pass, so a firefly's touch and the shock it triggers would
    /// arrive in the same tick with the shock second -- and the touch's own
    /// 50 ms window would swallow it, which is a firefly that never shocks
    /// anybody. And a field damages mobs; making it damage flowers instead
    /// would mean a second victim rule inside a loop that already carries one.
    ///
    /// Public because it is a weapon, and tests fire weapons directly.
    /// Strike the lightning.
    /// Time O(n + T), space O(items + S) (amortized).
    void strikeLightning(World& world, const SpatialGrid& grid, Entity source, Vec2 at, Realm realm,
                         double radius, double damage, double nowMillis, int maxTargets = 0);

    /// Queue the TypeScript petal/projectile mob push: direction times
    /// `strength / victimMass`. This REPLACES a prior queued push, matching
    /// `setMobKnockback()` rather than accumulating momentum.
    /// Apply the knockback.
    /// Time O(1), space O(1).
    void applyKnockback(World& world, Entity victim, Vec2 offset, double strength);

    /// The momentum a shot transfers into a MOB it hits, owed to the victim's
    /// Knockback::carry, which the movement pass spends through the wall
    /// resolver (a mob with no Knockback component is displaced at once).
    ///
    /// Flowers are excluded: a shot moves them through applyKnockback, which
    /// movement drains. A mob takes this INSTEAD of a queued knockback, so the
    /// momentum is the whole of the shove and is not replaced by the next hit.
    /// Push from impact.
    /// Time O(items), space O(items).
    void pushFromImpact(World& world, Entity victim, Vec2 offset, double shotMass, double shotSpeed);

    /// A mob holds one poison stack per poisoning PLAYER and every one of them
    /// ticks, so two flowers biting the same boss deal both their rates and
    /// each is credited its own share. A refresh from a source that already
    /// holds a stack takes over only when it would OUTLAST the live one, and
    /// then it replaces the RATE as well -- a weaker but longer bite dilutes,
    /// and a shorter one is ignored however strong it is.
    ///
    /// A flower is different on purpose: it carries exactly one bite, replaced
    /// outright by the next one even when that shortens it.
    /// Apply the poison.
    /// Time O(items + stacks), space O(stacks) (amortized).
    void applyPoison(World& world, Entity victim, Entity source, double perSecond,
                     double durationMillis, double nowMillis, ElementalHit elemental = {});

    /// Deals `millis` worth of the poison `source`'s player already has on
    /// `victim` at once, at its own rate: privet's "extra Poison damage based
    /// on the existing Poison damage per second". Only that player's: another
    /// flower's poison on the same mob is theirs to drip. The poison's length
    /// is untouched. Nothing of theirs live, nothing happens -- this never
    /// poisons. Each hit pays again, so privets stack.
    /// Apply the extra poison.
    /// Time O(stacks + items + T), space O(stacks + S) (including applyDamage()).
    void applyExtraPoison(World& world, Entity victim, Entity source, double millis, double nowMillis);

    /// A slow never weakens while it is live: the deeper factor wins and the
    /// expiry never comes closer, so a common petal grazing a mob cannot wipe
    /// the mythic stall already on it.
    ///
    /// Only a MOB can be slowed. applyMobSlow() is the reference's single slow
    /// implementation -- the petal bridge and the web field both resolve to it
    /// -- and it opens by refusing anything that is not a mob, so no web, honey
    /// petal or pincer has ever taken a flower's speed away. A MOB's web is the
    /// exception, and reaches a flower through slowFlower() below instead.
    /// Apply the slow.
    /// Time O(1), space O(1).
    void applySlow(World& world, Entity victim, double factor, double durationMillis,
                   Rarity sourceRarity, double nowMillis);

    /// The one slow a FLOWER takes: a mob's web (GroundEffect::slowsFlowers).
    /// Same deepest-wins, never-shortened rule as applySlow(), written to
    /// Afflictions::webbedFactor -- the field player movement reads -- and
    /// refused for anything that is not a flower, which applySlow() covers.
    /// Slow the flower.
    /// Time O(1), space O(1).
    void slowFlower(World& world, Entity victim, double factor, double durationMillis,
                    double nowMillis);

    /// A bur strips `amount` of armour off `victim` for kArmorShredMillis.
    ///
    /// The DEEPEST live strip wins and its expiry never comes closer, the rule
    /// applySlow() already runs on: a ring of five burs is one debuff at the
    /// strength of one of them, not five, and the common bur a second player
    /// happens to be carrying cannot wipe the mythic strip already on the mob.
    ///
    /// Only a mob can be stripped -- a flower has no armour to take.
    /// Apply the armor shred.
    /// Time O(1), space O(1).
    void applyArmorShred(World& world, Entity victim, double amount, double nowMillis);

    /// A dandelion's lockout: `victim` heals from nothing for `durationMillis`.
    ///
    /// The LONGEST live lockout wins and the expiry never comes closer -- the
    /// rule applySlow() and applyArmorShred() already run on -- so a ring of
    /// five dandelions is one ten-second lockout rather than five, and the
    /// common dandelion a second player happens to be carrying cannot cut the
    /// one already running short.
    ///
    /// Flowers AND mobs, unlike the slow above: gardn keeps `dandy_ticks` on
    /// the entity rather than on the flower, and a lifesteal leech that could
    /// not be stopped from healing is the whole point of the petal.
    /// Apply the no heal.
    /// Time O(1), space O(1).
    void applyNoHeal(World& world, Entity victim, double durationMillis, double nowMillis);

    /// Whether `entity` may be healed at all right now.
    ///
    /// Static and public because every healing path in the game has to ask,
    /// and most of them live in the petal system rather than here. One
    /// function so that a new heal cannot quietly become the one the lockout
    /// does not cover.
    /// Check whether the healing is blocked.
    /// Time O(1), space O(1).
    static bool healingBlocked(const World& world, Entity entity, double nowMillis);

    /// Whether `player` is a flower a shovel has put underground. Nothing a
    /// mob does reaches it and no mob picks it as a target, and nothing it
    /// owns -- ring, shots, pets' work credited to it -- deals or takes
    /// damage until it comes back up.
    /// Check whether the mob is underground.
    /// Time O(1), space O(1).
    static bool burrowed(const World& world, Entity player);

    /// Puts `amount`, grown by a worn basil's bonus (PlayerModifiers::
    /// healBonus), onto `health` -- `entity`'s own -- never past its max, and
    /// turns the share of whatever spilled past it that a worn amulet names
    /// (PlayerModifiers::overhealShield) into shield, capped at the flower's
    /// max health as a shell's is. Every heal lands through here, for
    /// the reason healingBlocked is one function. Asks no gate itself: the
    /// caller has already decided the heal is allowed.
    /// Land the heal.
    /// Time O(1), space O(1).
    static void landHeal(World& world, Entity entity, Health& health, double amount);

    /// What `victim` actually subtracts from a direct hit right now: its armour
    /// less whatever a bur has stripped. Negative means the strip out-ran the
    /// armour and the victim takes EXTRA, which is bur's whole purpose. A mob
    /// in the Custom mode wears none: there only the strip counts.
    /// Get the effective armor.
    /// Time O(1), space O(1).
    static double effectiveArmor(const World& world, Entity victim, double nowMillis);

    /// The chance, 0..1, that `victim` dodges this kind of damage.
    /// Get the evasion.
    /// Time O(1), space O(1).
    static double evasionOf(const World& world, Entity victim, DamageKind kind = DamageKind::Direct);

    /// Who a salt on `victim` pays back for a hit from `source`: gardn's
    /// `base_entity` -- the mob behind a shot, the flower behind a petal, the
    /// owner behind a pet. NULL_ENTITY when that is nobody who can be hurt: the
    /// environment, or a shot whose mob is already gone.
    /// Get the reflection target.
    /// Time O(1), space O(1).
    static Entity reflectionTarget(const World& world, Entity source);

    /// The PLAYER answerable for what `source` does: through Projectile::
    /// creditTo, Pet::owner, PetalInstance::owner and GroundEffect::owner,
    /// transitively. NULL_ENTITY when nothing player-owned is behind it, which
    /// is the normal answer for a wild mob.
    /// Get the credited player.
    /// Time O(1), space O(1).
    static Entity creditedPlayer(const World& world, Entity source);

    /// Whether `source` is allowed to hurt `victim` at all: different sides,
    /// or the same side with friendly fire on. Two things resolving to the
    /// same player never hurt each other, which is what stops a flower's own
    /// petals and pets from killing it the moment PvP is enabled.
    /// Check whether the attacker can damage the target.
    /// Time O(1), space O(1).
    static bool canDamage(const World& world, Entity source, Entity victim);

    /// canDamage() plus the victim's own state: alive, not already Dead, and
    /// past its respawn invulnerability. Shared with the contact path so that
    /// a refused hit consumes no cooldown and lands no poison either.
    /// Check whether the target can be hit.
    /// Time O(T), space O(1) (including universalDefenses()).
    static bool canHit(const World& world, Entity victim, Entity source, double nowMillis,
                       DamageKind kind = DamageKind::Direct);

    /// Keep a valid held target, or select the closest unvisited enemy within
    /// bounce range. Shared by flight steering and the first-hit survival gate.
    /// Get the ricochet target.
    /// Time O(mobs + T), space O(1).
    static Entity ricochetTarget(World& world, Entity petal, double nowMillis);

    /// Deaths marked during the last run(), oldest first. The loot system
    /// reads the ledger off the corpse itself (Bounty survives until the
    /// reaper runs at the end of the tick); this is for the server and for
    /// tests that want the list without a query.
    struct DeathRecord {
        Entity entity = NULL_ENTITY;
        Entity killer = NULL_ENTITY;
        bool wasPlayer = false;
        /// `killer` landed the blow that did it: through its own body,
        /// petals, shots or fields, or a pet's (the kill resolves to the
        /// owner). False for a body that went down WITH another one -- a
        /// shared chain's segments, a nest under its cleared brood or dungeon
        /// -- and for anything felled with no blow at all. A totem pays for
        /// struck kills only.
        bool struck = false;
    };
    // Get the deaths.
    // Time O(1), space O(1).
    const std::vector<DeathRecord>& deaths() const { return deaths_; }

    /// Summoning shots that landed on a mob during the last run(), in the
    /// order they landed.
    /// Get the shot landings.
    /// Time O(1), space O(1).
    const std::vector<ShotLanding>& shotLandings() const { return shotLandings_; }

    /// Mobs a petal turned into another during the last run(), each once, in
    /// the order they were hit.
    /// Get the conversions.
    /// Time O(1), space O(1).
    const std::vector<MobConversion>& conversions() const { return conversions_; }

    /// Mobs a divider landed on during the last run(), once per petal and mob,
    /// in the order they were hit. More than one may name the same petal or the
    /// same mob: which of them comes to anything is the spawner's to say.
    /// Get the divisions.
    /// Time O(1), space O(1).
    const std::vector<MobDivision>& divisions() const { return divisions_; }
    /// How many times unthrottled contact bites on the tick begun last
    /// (kContactBitesPerSecond): one or two at a 20 Hz tick.
    /// Get the contact bites.
    /// Time O(1), space O(1).
    int contactBites() const { return contactClock_.bites(); }

    /// Pays `xp` onto `player`'s live PlayerProgress and, when that crosses a
    /// level, applies the level-up at once: the new level's health (full) and
    /// body damage. Every XP the world pays goes through here -- a kill's,
    /// and an absorb's -- so a level gained either way lands the same.
    /// False, and nothing paid, for an entity with no PlayerProgress.
    /// Grant the XP.
    /// Time O(items), space O(1).
    static bool grantXp(World& world, Entity player, double xp);

    /// Kills a mob nothing struck -- a dungeon's nest, on the tick its last
    /// dweller dies -- exactly as a killing blow would: marked Dead for
    /// `killer`, recorded in deaths() and paid off its ledger (XP now, drops
    /// in the loot pass). No-op on anything already dead.
    ///
    /// `struck` when the death is a blow's that was put off, as an Undead
    /// body's is (DeathRecord::struck).
    /// Build the fell.
    /// Time O(T), space O(S) (including awardBounty()).
    void fell(World& world, Entity victim, Entity killer, bool struck = false);

  private:
    /// A touching body about to be tested against everything near it. Mob
    /// bodies, flower bodies and petals all reduce to this, so there is one
    /// overlap-and-cooldown loop rather than three that drift apart.
    struct MeleeSource {
        Entity attacker = NULL_ENTITY;
        Vec2 position;
        double radius = 0;
        double damage = 0;
        /// Mirror the struck mob's live body damage instead of this base.
        bool damageFromMobBody = false;
        double hitIntervalMillis = kMobHitIntervalMillis;
        /// A petal's `hitIntervalMillis` is kept per victim, not per instance
        /// (PetalConfig::damageCooldownPerMob). Every non-petal source already
        /// keys on the victim.
        bool hitIntervalPerVictim = false;
        double knockback = 0;
        /// A Jelly: its shove does nothing to an Apex (people were bouncing
        /// apex mobs into other flowers with it).
        bool fromJelly = false;
        /// A Honey: does not slow what it hits. It lures the mobs round its
        /// flower instead (lureToHoney).
        bool fromHoney = false;
        /// A jelly: against a mob, its shove is a distance set by its own tier
        /// and gated by rarity (jellyMobShove) instead of `knockback` / mass.
        bool rarityShove = false;
        double poisonPerSecond = 0;
        double poisonDurationMillis = 0;
        double slowFactor = 1.0;
        double slowDurationMillis = 0;
        /// How much longer a hit keeps the victim's existing poison going.
        /// Privet, and nothing else.
        double extraPoisonMillis = 0;
        /// The hit that lands spends the petal, whatever health it has left.
        /// Privet, and nothing else (petalSpentOnHit).
        bool spentOnHit = false;
        /// How long a hit from this body stops the victim healing. Dandelion,
        /// and nothing else.
        double noHealDurationMillis = 0;
        /// Armour this body strips on contact. Bur, and nothing else.
        double armorReduction = 0;
        /// Added to `damage` while the victim is above kClawCritHealthFraction.
        /// Claw, and nothing else; already on the flower's petal curve.
        double critDamage = 0;
        /// Chance a swing lands at the configured multiplier;
        /// the owner's luck already folded in.
        double diceChance = 0;
        double diceMultiplier = 1;
        /// Fraction of what a hit actually took off that heals `owner`. Fang.
        double lifesteal = 0;
        /// The flower a petal belongs to -- who a fang heals. NULL_ENTITY for
        /// every body that is not a petal.
        Entity owner = NULL_ENTITY;
        Rarity rarity = Rarity::Common;
        /// What kind of body this is, decided once in the gather rather than
        /// re-derived per candidate. The throttle, the reciprocal petal bleed,
        /// the pet/wild contact gap and the one-mob-per-tick body rule all key
        /// off these.
        bool isPetal = false;
        /// A petal that is a body on the ground -- the moon -- rather than a
        /// place on the ring. It hits mobs as a ring petal does, but leaves
        /// flowers alone, meets mobs with the slack a loose victim gets, and
        /// pays no recoil: mobs already bite it on their own contact clock.
        bool isLoose = false;
        bool isMobBody = false;
        /// A seat on a mob's own ring (MobRingPetal). Neither a mob nor a
        /// petal: a piece of the animal's body that happens to be breakable,
        /// so it bumps and is paced exactly as the hull is.
        bool isMobRing = false;
        /// An NPC off the players' side (only those carry ContactDamage). It
        /// bumps and bites a flower exactly as a mob body does, but it is not
        /// a MobTag, so it never takes the pet/wild contact gap.
        bool isNpcBody = false;
        bool isPet = false;
        bool isPlayerBody = false;
        /// A wild `gardn_ai` mob body: touching a flower knocks it back as
        /// well as the flower (see kGardnContactRecoil). Resolved from the
        /// config in the gather.
        bool gardnRecoil = false;
        /// A mob body that walks, so a flower it bumps can push it back:
        /// whatever of the flower's share of the overlap a wall refuses, this
        /// body takes (bounceOffMob). False for a nest or a cactus, which
        /// nothing moves, and for an NPC, which never gives way.
        bool givesWay = false;
        /// A bead of a gardn chain (MobConfig::gardnChain) that gives way: a
        /// flower touching it pushes it by the flower's share of the overlap,
        /// gardn's _deal_push, and the chain pass turns that into a swing.
        bool yieldsToFlower = false;
        /// A glitch-family mob body: its touch marks the flower (see
        /// markGlitched). Resolved from the config in the gather, where the
        /// registry is at hand.
        bool glitchInfecting = false;
        /// What this body's hit is multiplied by against a shot or a petal.
        /// A plank's 20; 1 for everything else.
        double shotDamageScale = 1.0;
        /// A Prism Mirror sends hostile shots back instead of damaging them.
        double reflectionSpeedMultiplier = 0.0;
        double reflectionDamageMultiplier = 1.0;
        /// The share of a mob's body damage a copied body hit deals.
        double reflectionBodyMultiplier = 1.0;
        /// The most one of its returned shots or copied body hits may deal.
        /// Zero: uncapped.
        double reflectionDamageCap = 0.0;
        /// A yin yang's: a `convertsFrom` mob it lands on becomes a
        /// `convertsInto` (MobConversion). kInvalidIndex for every other body.
        std::uint16_t convertsFrom = kInvalidIndex;
        std::uint16_t convertsInto = kInvalidIndex;
        /// A divider's: how many pieces a mob it lands on comes apart into
        /// (MobDivision). Zero for every other body.
        int dividesInto = 0;
        /// A paperclip's: its hit on a mob in mob group `bonusGroup` is
        /// multiplied by `bonusGroupScale`. kInvalidIndex for every other body.
        std::uint16_t bonusGroup = kInvalidIndex;
        double bonusGroupScale = 1.0;
        /// A mob whose touch throws lightning -- both fireflies. Zero radius
        /// means it does not, which is every other body in the game. Resolved
        /// in the gather beside the glitch flag and for the same reason.
        ///
        /// This is the CONTACT trigger only. A mob that strikes at RANGE is
        /// gathered separately (see LightningSource): it needs no collision,
        /// and hanging it off a melee source would mean a jellyfish could only
        /// shock a flower it was already touching.
        double lightningRadius = 0;
        double lightningDamage = 0;
        double lightningCooldownMillis = 0;
        /// How this body's own hit is reported. Lightning for a petal whose
        /// config says `lightningDamage` (blueberries), Direct for the rest.
        /// Unrelated to the strike above: this is the one victim touched.
        DamageKind hitKind = DamageKind::Direct;
        ElementalHit elemental;
        /// The space the body is in; the broadphase is asked about this one.
        Realm realm = Realm::Overworld;
    };

    /// A flower's raindrop field, resolved once per tick.
    ///
    /// Raindrop is not an orbiting petal that happens to hurt: it projects a
    /// damaging circle from the flower itself, so it has no petal entity to
    /// hang a MeleeSource on and its own reach rather than the ring's.
    struct AuraSource {
        Entity player = NULL_ENTITY;
        Vec2 position;
        double radius = 0;
        double damage = 0;
        Realm realm = Realm::Overworld;
        ElementalHit elemental;
        double intervalMs = 0;
    };

    /// A mob that shocks whatever comes near it, resolved once per tick.
    ///
    /// Gathered rather than struck in place for the usual reason every pass
    /// here is split in two: a strike marks flowers Dead, which relocates rows,
    /// and the walk that found the strikers would be walking those rows.
    struct LightningSource {
        Entity mob = NULL_ENTITY;
        Vec2 position;
        double radius = 0;
        double damage = 0;
        /// How close a flower has to come. Always at least `radius` in
        /// practice; the two are separate numbers in the config.
        double strikeRange = 0;
        double cooldownMillis = 0;
        double waveBellRadius = 0; ///< Positive only for a Super+ jellyfish.
        Realm realm = Realm::Overworld;
    };

    /// A released wave stays at its origin even if the jellyfish moves or dies.
    struct JellyfishWave {
        Vec2 origin;
        Realm realm;
        double bellRadius;
        double startedMillis;
        /// A pet wave stalls wild mobs at the summon's tier. A wild wave locks flowers.
        std::optional<Rarity> petRarity;
        double previousRadius = 0;
        std::unordered_set<Entity> crossed;
    };

    struct FieldSource {
        Entity effect = NULL_ENTITY;
        GroundEffectKind kind = GroundEffectKind::Poison;
        /// How the field's discrete chip is REPORTED. Direct for a pollen puff,
        /// Lightning for the one-tick burst a strike leaves behind, which is
        /// what paints its number cyan. Read off the effect in the gather so
        /// the resolve never has to ask the world what a field is.
        DamageKind hitKind = DamageKind::Direct;
        Vec2 position;
        double radius = 0;
        double damagePerSecond = 0;
        double slowFactor = 1.0;
        Rarity rarity = Rarity::Common;
        double damagePerHit = 0;
        double damageIntervalMillis = 0;
        Realm realm = Realm::Overworld;
        bool slowsFlowers = false;
        Entity owner = NULL_ENTITY;
        double poisonDurationMillis = 0;
        double ownerPoisonPerSecond = 0;
        /// A capped strike's burst: it lands only on the victims its
        /// LightningBurst names, which the resolve reads back off the effect.
        bool listedVictims = false;
        ElementalHit elemental;
        /// GroundEffect::oneShot: resolved on this pass, then marked Dead.
        bool oneShot = false;
    };

    struct ShotSource {
        Entity entity = NULL_ENTITY;
        Vec2 position;
        /// Where the shot was before this tick's movement. `position` is the
        /// head of the segment it flew and this is the tail; the overlap test
        /// is against the whole segment, so a shot faster than its own reach
        /// cannot step over a body between one tick and the next.
        Vec2 from;
        double radius = 0;
        /// Momentum, for the shove a hit delivers and the recoil it repays.
        double mass = 1;
        double speed = 0;
        Realm realm = Realm::Overworld;
    };

    /// One body a shot is overlapping this tick, resolved BEFORE any damage is
    /// dealt.
    ///
    /// A penetrating shot hits several bodies in one pass, and applyDamage()
    /// can mark any of them Dead -- which relocates its row and invalidates
    /// every Transform/Body pointer the broadphase handed out. Copying the two
    /// numbers each impact needs is what lets the hit loop run to the end.
    struct ShotImpact {
        Entity victim = NULL_ENTITY;
        Vec2 offset;
        double distanceSquared = 0;
        /// Distance flown before first touching this victim, for impact order.
        double travel = 0;
        double reflectionSpeedMultiplier = 0;
        double reflectionDamageMultiplier = 1.0;
        double reflectionDamageCap = 0;
        /// The point on the shot's path closest to the victim.
        Vec2 at;
    };

    struct PoisonTick {
        Entity victim = NULL_ENTITY;
        Entity source = NULL_ENTITY;
        double amount = 0;
        ElementalHit elemental;
    };
    struct ReactionTick {
        Entity victim;
        Entity source;
        double damage;
        ElementalDamage reaction;
    };
    std::vector<ReactionTick> reactionTicks_;
    // Update the elemental reactions.
    // Time O(ticks + targets + T), space O(S).
    void tickElementalReactions(World&, double nowMillis);

    struct Queries;

    /// Queries cache the archetypes they match, so they are built once and
    /// reused. The world is not known until the first run(), and a test may
    /// hand over a different one, hence the rebind rather than a member.
    /// Bind the combat system to the world.
    /// Time O(1), space O(1).
    void bind(World& world);

    // Update the afflictions.
    // Time O(items + entities + T), space O(S).
    void tickAfflictions(World& world, double nowMillis, double dt);
    // Update the sponge damage.
    // Time O(ticks + entities + T), space O(S).
    void tickSpongeDamage(World& world, double nowMillis, double dt);
    /// Every living flower in a map with a glitchDamagePerSecond loses that
    /// much a second -- times mobDamageScale of the realm's rarity, when it
    /// has one -- as a green drip with no source.
    /// Update the realm damage.
    /// Time O(ticks + flowers + T), space O(S).
    void tickRealmDamage(World& world, double nowMillis, double dt);
    /// Every shield shrinks by the same share of itself each second.
    /// Update the shield decay.
    /// Time O(entities), space O(1).
    void tickShieldDecay(World& world, double dt);
    /// Ends every Undead whose time is up: the flower dies to the blow it was
    /// spared, and cannot be revived for the bandage's while.
    /// Update the undead.
    /// Time O(entities + T), space O(S).
    void tickUndead(World& world, double nowMillis);
    /// Takes the registry because a pollen puff reaches for the victim's
    /// CONFIG radius rather than the body it actually spawned with.
    /// Apply active ground effects.
    /// Time O(effects + cells + candidates + T), space O(peakCandidates + S) (totals across area queries).
    void tickGroundEffects(World& world, const SpatialGrid& grid, const ContentRegistry& content,
                           double nowMillis, double dt);
    /// A uranium cloud's bite on the flower wearing it. Sourceless, because
    /// the flower's own side could never hurt it; and it never weakens a
    /// stronger live bite, since a flower carries only one and a common
    /// uranium must not be a cure for a mythic mob's poison.
    /// Update the poison field owner.
    /// Time O(items + stacks), space O(stacks).
    void poisonFieldOwner(World& world, const FieldSource& field, double nowMillis);
    /// The strongest equipped raindrop on every live flower, and the mobs its
    /// field chips. Split in two for the usual reason: resolving a hit can
    /// mark a mob Dead, which relocates the row the gather is walking.
    /// Gather the auras.
    /// Time O(n^3), space O(bytes).
    void gatherAuras(World& world, const ContentRegistry& content, double nowMillis);
    // Apply auras to nearby targets.
    // Time O(effects + cells + candidates + T), space O(peakCandidates + S) (totals across area queries).
    void resolveAuras(World& world, const SpatialGrid& grid, double nowMillis);
    // Gather the contact.
    // Time O(archetypes + chunks * rows), space O(1).
    void gatherContact(World& world, const ContentRegistry& content);
    /// One pass of lightning at RANGE: which mobs are charged and have somebody
    /// in reach, and the strikes they throw. Runs in the world phase, after
    /// movement. The CONTACT trigger is not here -- it fires inside
    /// resolveMelee, where the collision it needs has just been resolved.
    /// Update the mob lightning.
    /// Time O(T), space O(S) (including gatherMobLightning() and resolveMobLightning()).
    void tickMobLightning(World& world, const SpatialGrid& grid, const ContentRegistry& content,
                          double nowMillis);
    /// The two halves of it. Split for the reason the header of LightningSource
    /// gives.
    /// Gather the mob lightning.
    /// Time O(items + mobs), space O(1).
    void gatherMobLightning(World& world, const ContentRegistry& content);
    // Resolve the mob lightning.
    // Time O(items + T), space O(S) (including targetWithin() and strikeLightning()).
    void resolveMobLightning(World& world, const SpatialGrid& grid, double nowMillis);
    void tickJellyfishWaves(World& world, const SpatialGrid& grid, double nowMillis);
    /// Whether anything this mob could actually hurt is inside `range` -- a
    /// flower, or for a pet a wild mob (strikesAt). The trigger for a strike
    /// at range, kept apart from the strike itself so a mob with nobody near
    /// it costs one broadphase query and no bolt.
    /// Check the target within.
    /// Time O(candidates + T), space O(S) (including query() and canHit()).
    bool targetWithin(World& world, const SpatialGrid& grid, Entity mob, Vec2 at, Realm realm,
                      double range, double nowMillis);
    /// What a mob's shock is aimed at: a wild mob's at flowers, a pet's at
    /// wild mobs, never at its owner or another pet.
    /// Look up the strikes at the given position.
    /// Time O(1), space O(1).
    static bool strikesAt(World& world, Entity source, Entity victim);
    /// A contact striker's (the firefly's) shock, on its cooldown.
    /// Discharge on contact.
    /// Time O(T), space O(S) (including strikeLightning()).
    void dischargeOnContact(World& world, const SpatialGrid& grid, const MeleeSource& source,
                            double nowMillis);
    // Gather the petals.
    // Time O(entities + petals + T), space O(S).
    void gatherPetals(World& world, const ContentRegistry& content, double nowMillis);
    // Resolve close-range hits.
    // Time O(sources + cells + candidates + T), space O(peakCandidates + S) (totals across melee queries).
    void resolveMelee(World& world, const SpatialGrid& grid, const ContentRegistry& content,
                      double nowMillis);
    /// A petal swinging at another flower, which is a different collision from
    /// the petal-vs-mob one beside it: gated by the arena/corruption rule
    /// rather than by the faction alone, throttled per victim, costing the
    /// petal a flat point, and shoving the victim away from the FLOWER rather
    /// than away from the petal. It carries neither poison nor slow.
    /// Resolve the petal PvP.
    /// Time O(petals + candidates + T), space O(peakCandidates + S) (including contact checks).
    void resolvePetalPvp(World& world, const MeleeSource& source, Entity victim, Vec2 victimPosition,
                         double victimRadius, double nowMillis);
    // Advance projectiles and resolve hits.
    // Time O(shots + cells + candidates log candidates + T), space O(peakCandidates + S).
    // Totals across shot queries.
    void tickProjectiles(World& world, const SpatialGrid& grid, const ContentRegistry& content,
                         double nowMillis);
    /// Transfers the existing shot and spends the mirror's ordinary reload.
    /// The returned shot deals at most `damageCap` (zero: uncapped).
    /// Check the reflect projectile.
    /// Time O(T), space O(S) (including fileShots()).
    bool reflectProjectile(World& world, Entity mirror, Entity shot, double speedMultiplier,
                           double damageMultiplier, double damageCap, Vec2 at, bool swept);

    /// Files every projectile in the shot index, and resolves the flower each
    /// one is answerable to. Run at the top of both phases, at the same points the
    /// server rebuilds its main grid, so the two describe the same world.
    /// File the shots.
    /// Time O(n + T), space O(items + cells + S).
    void fileShots(World& world);
    struct FiledShot;
    /// `e`'s entry if it is a projectile fileShots() filed this phase.
    /// Get the filed shot.
    /// Time O(1), space O(1).
    const FiledShot* filedShot(Entity e) const;
    // Check for a filed shot.
    // Time O(1), space O(1).
    bool isFiledShot(Entity e) const { return filedShot(e) != nullptr; }
    /// The flower a filed shot is answerable to, or NULL_ENTITY for a shot
    /// with none (a wild mob's) and for anything that is not a filed shot.
    /// Get the filed shot player.
    /// Time O(1), space O(1).
    Entity filedShotPlayer(Entity e) const;
    /// creditedPlayer() of any entity, worked out once a phase and then read
    /// back: a flower's own ring is in reach of most of its fresh shots, and
    /// walking each petal up to its flower for every one of them was a large
    /// share of a heavy volley's hit tests. Exact for the same reason the
    /// filed shots' answers are: nothing in a combat phase destroys an entity,
    /// tags a flower or hands anything to a new owner.
    /// Get the phase credit.
    /// Time O(items), space O(items).
    Entity phaseCredit(const World& world, Entity e);
    /// Whether canDamage(source, victim) is certain to refuse on its side
    /// rules alone -- one flower behind both, or one side with no friendly
    /// fire and no corruption -- read off the phase's memo rather than walked.
    /// Every rule canDamage() has above those only ever refuses, so a `true`
    /// here is a refusal canDamage() would give; `false` decides nothing.
    /// The memo is exact for phaseCredit()'s reason, and a side changes only
    /// on an admin command or a respawn, neither of which runs inside a phase.
    /// Check the phase sides refuse.
    /// Time O(items), space O(items).
    bool phaseSidesRefuse(const World& world, Entity source, Entity victim);
    /// Every body a pass that may hit a PROJECTILE has to consider: the main
    /// broadphase's candidates plus combat's own shots. The passes that only
    /// ever want flowers or mobs query the main grid directly and never pay
    /// for the shots at all.
    ///
    /// `skip`, when given, leaves out the shots it names (see ShotSkip) a run
    /// of them at a time rather than one candidate at a time.
    ///
    /// `overlapping` asks the grid for only the bodies whose filed circle
    /// overlaps the disc (SpatialGrid::queryOverlapping) instead of its whole
    /// cells. For a caller whose victims need overlap with a disc that holds
    /// its whole reach, and that sorts what it finds -- the projectile pass;
    /// not a field, whose reach is not the filed radius and which spends
    /// itself in candidate order.
    struct ShotSkip;
    // Query the bodies.
    // Time O(n^2), space O(hits + newRefs + rows * iterations).
    void queryBodies(const SpatialGrid& grid, Realm realm, Vec2 center, double radius,
                     std::vector<Entity>& out, const ShotSkip* skip = nullptr,
                     bool overlapping = false);
    /// Appends every filed shot that could overlap the circle -- candidates,
    /// as a grid query returns, for the caller's exact test -- less those
    /// `skip` names. What it does append comes in the order it would without
    /// the skip.
    /// Query the shots.
    /// Time O(rows * iterations), space O(rows * iterations) (amortized).
    void queryShots(Realm realm, Vec2 center, double radius, std::vector<Entity>& out,
                    const ShotSkip* skip = nullptr) const;
    /// Which filed shots `shot` (a filed shot itself) can never land on this
    /// phase, for queryShots(): its own flower's, and every group's in its
    /// realm that canDamage() refuses whichever of their shots meet. Prepares
    /// the realm's sides and trades on its first call there in a phase.
    struct ShotSkip {
        const FiledShot* source = nullptr;
        /// The asking group's row of its realm's table, one flag per group,
        /// or nullptr where there is none (a realm with too many groups).
        const std::uint8_t* groups = nullptr;
        std::uint32_t groupCount = 0;
        /// Every shot in the realm is one to skip: nothing to read at all.
        bool everything = false;
    };
    // Get the shot skip.
    // Time O(T), space O(S) (including prepareShotTrades()).
    ShotSkip shotSkip(World& world, const FiledShot& shot);
    /// Works out, once a phase, the sides of every shot in `realm` (ShotSide).
    /// Group projectiles by the sides they fight for.
    /// Time O(shotRefs * sides), space O(sides) (constant once prepared).
    void prepareShotSides(World& world, std::size_t realm);
    /// Works out, once a phase, which of `realm`'s groups can trade hits. See
    /// ShotRealm.
    /// Determine which projectile groups can hit each other.
    /// Time O(groups^2 * sides + groups * sides^2 + T), space O(groups^2 + sides + S).
    /// Including side preparation and damage checks.
    void prepareShotTrades(World& world, std::size_t realm);
    /// Whether `attacker` can damage any shot of `group` in `realm`:
    /// canDamage() asked of one shot for each of the group's sides.
    /// Check whether the attacker can hit this group of projectiles.
    /// Time O(shotRefs * sides), space O(sides).
    bool canDamageShotGroup(World& world, Entity attacker, std::size_t realm, std::uint32_t group);
    /// Spread a shared chain's pool across the bodies that draw on it: every
    /// segment behind `owner` is given the owner's health FRACTION and its
    /// flash, and -- when the hit was fatal -- the same death.
    ///
    /// Display and disposal only. The pool itself is one number on one entity
    /// and applyDamage is still the only thing that writes it; this is what
    /// makes ten health bars agree about it. No-op for anything that is not a
    /// shared chain.
    ///
    /// Not const-safe against iteration: it adds Dead.
    /// Mirror the shared chain.
    /// Time O(entities), space O(1) (amortized).
    void mirrorSharedChain(World& world, Entity owner, bool fatal, Entity killer);

    /// `fallen` was one of an ambush nest's brood: when it was the last of
    /// them standing, the nest dies too, credited to `killer`, and pays out
    /// off the ledger its brood's swings were forwarded to. No-op for anything
    /// else. Adds Dead, so not safe against iteration either.
    /// Update the collapse cleared nest.
    /// Time O(entities + T), space O(S) (including awardBounty()).
    void collapseClearedNest(World& world, Entity fallen, Entity killer);

    /// Every bubble mob that died this tick pops: a blast from its skin shoves
    /// every flower and mob within kBubblePopReach of it away, at full
    /// strength, divided by mass (kBubbleMobPopDistance for a flower).
    /// Run once the tick's deaths are all in.
    /// Update the pop bubbles.
    /// Time O(n^2 + T), space O(deaths + S) (including query()).
    void popBubbles(World& world, const SpatialGrid& grid, const ContentRegistry& content);

    // Award the bounty.
    // Time O(recipients + T), space O(S).
    void awardBounty(World& world, Entity victim);

    /// Turns a killing blow on a flower into 1 HP plus the talent's own
    /// invulnerability, or leaves it lethal. It lives behind applyDamage so
    /// that body contact, a petal ring, a poison tick and a sponge repayment
    /// are all covered by one lookup rather than by five call sites that each
    /// have to remember.
    /// Try to trigger a second chance.
    /// Time O(1), space O(1).
    bool trySecondChance(World& world, Entity victim, double nowMillis);

    /// A worn bandage's Undead: turns a killing blow on a flower into 1 HP
    /// held until the bandage's time runs out -- the first such blow starts
    /// the clock, every later one is held too -- or leaves it lethal. Behind
    /// applyDamage for the reason Second Chance is, and asked after it.
    /// Try to trigger the undead effect.
    /// Time O(1), space O(1).
    bool tryUndead(World& world, Entity victim, Entity source, double nowMillis);

    /// Each encounter allows one use of each worn/ready save per life.
    /// Returns false after both are spent, including while already Undead.
    /// Try to activate the Universal defense.
    /// Time O(T), space O(1) (including universalDefenses() and storeUniversalDefenses()).
    bool tryUniversalDefense(World& world, Entity victim, Entity root, double nowMillis);

    /// Rolls `victim`'s evasion against one hit. True means it missed;
    /// a flower that dodges is given the post-hit window a landed hit buys.
    /// Behind applyDamage, and asked directly only for a swing of zero, which
    /// applyDamage refuses before it would roll.
    /// Roll for the dodge.
    /// Time O(1), space O(1).
    bool rollDodge(World& world, Entity victim, double nowMillis, DamageKind kind);
    /// `amount` after a glitch petal's roll (glitchDamageScale). Rolled once per
    /// swing by whoever makes the swing, never inside applyDamage: a colony or a
    /// relic squad re-enters applyDamage once per share, and each share rolling
    /// for itself would break one hit into different amounts.
    /// Get the roll glitch damage.
    /// Time O(1), space O(1).
    double rollGlitchDamage(double amount);
    /// A dice's 35x, drawn only when `chance` is above zero.
    /// Get the roll dice damage.
    /// Time O(1), space O(1).
    double rollDiceDamage(double amount, double chance, double multiplier);

    /// The colony's and the relic's split: `amount` shared evenly over `group`
    /// plus `victim`, each share going back through applyDamage as that body's
    /// own hit while `guard` is raised, so no share is shared again. Sums what
    /// landed, is refused only when every share was, and carries the struck
    /// victim's own death and dodge.
    /// Get the share hit.
    /// Time O(entities + T), space O(S) (including applyDamage()).
    DamageResult shareHit(World& world, std::vector<Entity> group, Entity victim, Entity source,
                          double amount, double nowMillis, DamageKind kind, bool& guard,
                          ElementalHit elemental);

    /// Spends one charge off the first nazar on `flower`'s ring that has any.
    /// Returns the remaining damage fraction, 1 when the hit lands whole.
    /// Spend the ward charge.
    /// Time O(slots), space O(1).
    double spendWardCharge(World& world, Entity flower);

    /// Cotton: land `amount` of any damage aimed at `flower` -- the last step
    /// before its health bar, behind the shield and the sponge -- on the
    /// flower's live cottons first, each taking up to what it has left, and return the
    /// overflow that still reaches the flower. `amount` itself when the flower
    /// is wearing none. Its rubbers catch LIGHTNING the same way.
    ///
    /// Behind applyDamage, and through it: each cotton takes its share as an
    /// ordinary hit, so it flashes, it breaks, and the slot reloads by the one
    /// path every other petal does. Not const-safe against iteration.
    /// Get the soak into cotton.
    /// Time O(slots + entities + T), space O(S) (including applyDamage()).
    double soakIntoCotton(World& world, Entity flower, Entity source, double amount, double nowMillis,
                          DamageKind kind);

    /// Reports a hit on a body the game puts no number over -- a flower's
    /// petal, a seed on a mob's ring, a shot -- so the client flashes it: a
    /// Damage event marked net::DamageFlashOnly, for `share` of its own pool.
    /// A petal worn in a loadout slot also flashes its tile on the wearer's
    /// bar (WireEvent::wornBy). A `fatal` blow is reported only for such a
    /// tile, and only to its wearer: a broken petal or a spent shot vanishes
    /// on the next snapshot, and a flash on it would be bytes for nothing.
    /// No-op for a body with no net id, or with no queue to report to.
    /// Flash the struck.
    /// Time O(1), space O(1).
    void flashStruck(World& world, Entity body, double amount, double share, bool fatal);

    std::unique_ptr<Queries> queries_;
    World* boundWorld_ = nullptr;
    EventQueue* events_ = nullptr;

    std::vector<MeleeSource> melee_;
    /// Which flowers stand alone this tick (no other player inside their
    /// view), asked only for a flower wearing a bean and kept for
    /// the rest of the gather. Cleared at the top of gatherPetals.
    std::vector<std::pair<Entity, bool>> standsAlone_;
    // Check the stands alone.
    // Time O(entities + flowers), space O(1) (amortized).
    bool standsAlone(World& world, Entity flower);
    std::vector<AuraSource> auras_;
    /// A flower with a Honey out, and how far it draws mobs in from.
    struct HoneySource {
        Entity player = NULL_ENTITY;
        Vec2 position;
        double radius = 0;
        Realm realm = Realm::Overworld;
    };
    std::vector<HoneySource> honeys_;
    double nextHoneySweepMillis_ = 0;
    /// Sends every mob round a flower with a Honey out after that flower.
    void lureToHoney(World&, const SpatialGrid&, const ContentRegistry&, double nowMillis);
    std::vector<LightningSource> strikers_;
    std::vector<JellyfishWave> jellyfishWaves_;
    std::vector<FieldSource> fields_;
    std::vector<ShotSource> shots_;
    std::uint64_t projectileCandidates_ = 0;
    std::vector<ShotImpact> impacts_;
    std::vector<PoisonTick> poison_;
    std::vector<PoisonTick> spongeTicks_;
    std::vector<PoisonTick> realmTicks_;

    std::vector<Entity> candidates_;

    /// PROJECTILES' OWN BROADPHASE. The server's main grid does not file shots
    /// at all: a flower on a full loadout of gas keeps over a thousand of them
    /// in the air around itself, and in a 600-unit grid every one of them was
    /// a candidate for every mob's aggro scan, every petal's swing and -- the
    /// quadratic part -- every other shot's hit test. Only the three passes
    /// that can actually strike a shot (melee, ground fields and shot against
    /// shot) look here, through queryBodies(), at cells sized to a shot rather
    /// than to a mob's aggro range.
    ///
    /// Not a SpatialGrid: cells this small over every map realm would be
    /// megabytes of empty buckets. Instead every filed shot goes in ONE list,
    /// counting-sorted by realm, row, column and then filing order, and each
    /// realm keeps a table of where each of its cells starts in that list --
    /// over the box its own shots span, and nowhere else. A query reads the
    /// start and end of each row it crosses straight out of the table: no
    /// search, and nothing at all where there are no shots. Each shot is filed
    /// under the cell its CENTRE is in, once, and a query widens itself by the
    /// largest shot filed instead -- so there are no duplicates to strip.
    static constexpr double kShotCellSize = 64.0;
    /// What one realm's table may cost: the larger of a flat floor and a few
    /// cells a shot. A realm whose shots span more than that -- two bots at
    /// opposite corners of a biome -- is filed at doubled cells until it fits
    /// (ShotRealm::shift), so a handful of shots never buys a table the size
    /// of the map. A dense cloud fits at the finest cells.
    static constexpr std::uint64_t kShotCellFloor = 256;
    static constexpr std::uint64_t kShotCellsPerShot = 4;
    struct ShotCell {
        std::uint32_t slot = 0;
        /// One past the last entry of the RUN this one is in: the consecutive
        /// entries of the same cell whose shots answer to the same flower
        /// or, when there is none, the same combat owner.
        /// A shot's hit test never wants its own flower's shots, and a dense
        /// volley is nothing else -- a cell of one flower's spray is a single
        /// run, stepped over in one jump. Without it every shot walked every
        /// sibling near it, and a few thousand of them made the combat phase
        /// quadratic in the size of the cloud.
        std::uint32_t runEnd = 0;
        /// A separate run can span many owners on one non-duelling side.
        std::uint32_t alliedEnd = 0;
    };
    /// Every filed shot with a finite position, in cell order.
    std::vector<ShotCell> shotCells_;
    /// Each realm's cell table, laid end to end: for its cell `c`, the index in
    /// shotCells_ its shots start at is shotCellStart_[base + c], and the next
    /// entry is where they end -- a realm's table has one entry more than it
    /// has cells, so the last cell has an end too. Cells run row by row, so
    /// the shots of any span of one row are one contiguous range.
    std::vector<std::uint32_t> shotCellStart_;
    /// The counting sort's write cursor, kept between phases for its capacity.
    std::vector<std::uint32_t> shotCellCursor_;
    /// Each filed shot's cell, by slot, from gathering to the sort.
    struct ShotPlace {
        bool filed = false;
        std::uint8_t realm = 0;
        std::uint32_t row = 0;
        std::uint32_t column = 0;
    };
    std::vector<ShotPlace> shotPlaces_;
    double maxShotRadius_ = 0;
    /// One realm's part of the index. A query is clamped to its own realm's box
    /// before it reads anything: a realm with no shots -- every biome nobody is
    /// shooting in -- answers at once, a body far from the shots reads no rows,
    /// and a query with an absurd radius walks the rows that exist rather than
    /// millions. Per realm, because with flowers spread over the biomes the
    /// rows spanned by EVERY realm's shots cover most of a map, and about two
    /// thousand bodies ask each tick.
    struct ShotRealm {
        std::uint32_t shots = 0;
        /// Cells here are kShotCellSize << shift across. The bounds below are
        /// in those cells once fileShots() has picked it, and in 64-unit cells
        /// while it is still gathering.
        std::uint32_t shift = 0;
        std::uint32_t rowMin = 0;
        std::uint32_t rowMax = 0;
        std::uint32_t columnMin = 0;
        std::uint32_t columnMax = 0;
        std::uint32_t width = 0;
        /// Where this realm's table starts in shotCellStart_.
        std::uint32_t base = 0;
        /// SHOT AGAINST SHOT. A realm's shots are put in GROUPS, one per flower
        /// they answer to (and one for the shots that answer to none, a wild
        /// mob's). Most groups can never hurt each other's shots -- two
        /// flowers outside the ring are on one side -- and a hit test that
        /// knew it could step over the other group's runs as it steps over
        /// its own. Two players with heavy volleys standing together put tens
        /// of thousands of shots in reach of each other, and each pair used to
        /// be refused by canDamage() one at a time.
        ///
        /// `groupPlayers` is filled while filing. The table is worked out the
        /// first time a hit test asks in this realm in a phase
        /// (prepareShotTrades), and only where there are two groups or more:
        /// for one group its row is just "its own flower's".
        std::vector<Entity> groupPlayers;
        /// More groups than kMaxShotGroups: only owner and side runs apply.
        bool crowded = false;
        bool prepared = false;
        /// Its shots' sides are shotSides_[sidesBegin, sidesEnd) once `sided`.
        bool sided = false;
        std::uint32_t sidesBegin = 0;
        std::uint32_t sidesEnd = 0;
        /// Row `a` is groupCount + 1 flags: [b] whether group a's shots can
        /// never land on group b's, and [groupCount] whether that is every
        /// group here.
        std::vector<std::uint8_t> skips;
    };
    std::array<ShotRealm, kMaxRealms> shotRealms_{};
    /// Past this many groups a realm gets no table: the pairs to settle grow
    /// as its square. The owner and side runs still work without it.
    static constexpr std::uint32_t kMaxShotGroups = 64;
    static constexpr std::uint32_t kNoShotGroup = 0xFFFFFFFFu;
    struct FiledShot {
        Entity entity = NULL_ENTITY;
        /// creditedPlayer() of the shot, resolved once when it is filed.
        Entity player = NULL_ENTITY;
        /// Where it was filed and how big. Nothing in a combat phase moves or
        /// resizes a shot -- they fly in movement, and every shove combat
        /// deals is to a flower or a mob -- so these ARE its Transform and
        /// Body for the rest of the phase, read without a lookup.
        Vec2 position;
        double radius = 0;
        /// Its group in its realm (ShotRealm), or kNoShotGroup for a shot no
        /// query can reach or a realm too crowded to group.
        std::uint32_t group = kNoShotGroup;
        std::uint8_t realm = 0;
        /// A known team with neither friendly fire nor corruption. Two such
        /// shots on the same side cannot hit each other, even without a player.
        std::optional<Team> alliedSide;
        Entity owner = NULL_ENTITY;
    };
    /// Everything canDamage() reads off a SHOT, as opposed to off the flowers
    /// behind it: the side teamOf() walks to, and the two mob rules. Two shots
    /// of one group and one side are interchangeable to it, so a group's
    /// sides, each with one shot to stand for it, are all the table needs.
    struct ShotSide {
        std::uint32_t group = 0;
        Team team = Team::Neutral;
        bool friendlyFire = false;
        bool known = false;
        bool ignoresMobs = false;
        bool mobsDoing = false;
        /// canDamage() refuses a players'-side NPC's doing a flower's side.
        bool npcsDoing = false;
        Entity example = NULL_ENTITY;
    };
    std::vector<ShotSide> shotSides_;
    std::vector<FiledShot> filedShots_;
    /// filedShots_ slot by entity INDEX, or kNoShotSlot. The handle stored in
    /// the slot is compared on every read, because the world recycles indices.
    static constexpr std::uint32_t kNoShotSlot = 0xFFFFFFFFu;
    std::vector<std::uint32_t> shotSlot_;
    /// phaseCredit()'s answers by entity INDEX, each good for the phase it was
    /// written in and for the handle it was written for. fileShots() starts a
    /// new phase, so nothing is ever cleared.
    struct PhaseCredit {
        Entity entity = NULL_ENTITY;
        Entity player = NULL_ENTITY;
        std::uint64_t phase = 0;
        /// teamOf(), filled with the rest only when phaseSide() asks.
        Team team = Team::Neutral;
        bool friendlyFire = false;
        bool known = false;
        bool sided = false;
    };
    // Get the phase entry.
    // Time O(items), space O(items).
    PhaseCredit& phaseEntry(const World& world, Entity e);
    // Get the phase side.
    // Time O(items), space O(items).
    const PhaseCredit& phaseSide(const World& world, Entity e);
    std::vector<PhaseCredit> phaseCredits_;
    std::uint64_t creditPhase_ = 0;

    /// A strike's own broadphase answer and the two lists it builds from it.
    /// Separate from candidates_ because a contact strike is thrown from INSIDE
    /// the loop that is walking candidates_, and one shared scratch buffer
    /// would have the strike delete the list it was called from.
    std::vector<Entity> strikeCandidates_;
    std::vector<Entity> strikeVictims_;
    /// Where the bolts end, for the wire, of which the event queue draws the
    /// net::kMaxLightningTargets nearest (EventQueue::lightning).
    /// strikeVictims_ is never trimmed, because every flower inside the disc
    /// is hit whether or not an arm was drawn to it.
    std::vector<Vec2> strikeArms_;
    /// TypeScript stops after the first legitimate mob body-contact for a
    /// player each tick. Reused rather than allocated in resolveMelee().
    std::unordered_set<Entity> mobContactedPlayers_;

    /// How many times unthrottled contact bites on this tick, and when
    /// (kContactBitesPerSecond). Advanced once a tick, by beginTick().
    ContactClock contactClock_;
    /// What paces gardn's recoil kick off a flower (kContactPacePerSecond):
    /// physics, not damage. Advanced once a tick, by beginTick().
    ContactPaceClock paceClock_;

    /// Which bodies the contact phase has moved since the grid filed them
    /// (bounceOffMob, yieldToFlower, shoveFlower), by entity index, stamped
    /// with movedEpoch_. resolveMelee rejects a far candidate off the grid's
    /// filed circle instead of looking its Transform and Body up -- exact for
    /// every body NOT stamped here, whose filed circle is still where it is.
    std::vector<std::uint32_t> movedStamp_;
    std::uint32_t movedEpoch_ = 0;
    // Mark the moved.
    // Time O(items), space O(items).
    void markMoved(Entity e) {
        if (e == NULL_ENTITY) return;
        const std::uint32_t idx = entityIndex(e);
        if (idx >= movedStamp_.size())
            movedStamp_.resize(std::max<std::size_t>(idx + 1, movedStamp_.size() * 2), 0);
        movedStamp_[idx] = movedEpoch_;
    }
    // Check the moved this phase.
    // Time O(1), space O(1).
    bool movedThisPhase(Entity e) const {
        const std::uint32_t idx = entityIndex(e);
        return idx < movedStamp_.size() && movedStamp_[idx] == movedEpoch_;
    }
    std::vector<DeathRecord> deaths_;
    std::vector<ShotLanding> shotLandings_;
    std::vector<MobConversion> conversions_;
    std::vector<MobDivision> divisions_;
    /// The segments behind a shared chain's pool owner, gathered before any of
    /// them is touched. A member so a hit on a leech allocates nothing.
    std::vector<Entity> chainScratch_;
    /// The colony a hit is about to be shared over, and whether one is being
    /// shared right now (the shares come back through applyDamage).
    std::vector<Entity> colonyScratch_;
    bool sharingColonyHit_ = false;
    /// The relic's split, the same shape as the colony's: the other wearers
    /// a hit is being shared with, and the guard that stops a share from
    /// being shared again.
    std::vector<Entity> relicScratch_;
    bool sharingRelicHit_ = false;
    /// The cottons a hit is about to land on, gathered off the flower's ring
    /// before the first of them is struck.
    std::vector<Entity> cottonScratch_;

    /// Evasion's and glitch petals' rolls, and nothing else. Combat's own
    /// stream for the reason the bots have theirs: drawing from the world's
    /// would move every spawn and drop roll the moment a talisman was worn. It
    /// is only drawn from when a victim has a chance to dodge or a glitch petal
    /// swings, so a fight with neither in it rolls nothing.
    Rng rng_;

    std::uint64_t tick_ = 0;
};

} // namespace flix
