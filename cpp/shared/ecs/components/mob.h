#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "shared/core/types.h"
#include "shared/ecs/component.h"
#include "shared/ecs/components/bounty.h"
#include "shared/ecs/entity.h"
#include "shared/game/constants.h"
#include "shared/game/rarity.h"
#include "shared/game/realm.h"

namespace flix {

struct MobTag {};

struct MobSpawnOptions {
    double sizeScale = 1.0;
    double speedScale = 1.0;
    bool invisible = false;
};

struct MobType {
    std::uint16_t configIndex = 0;
    Rarity rarity = Rarity::Common;
    /// Per-spawn size multiplier on the tier's nominal size: the config's
    /// `random_size` roll, times the fixture ramp that keeps a high-rarity
    /// target dummy from becoming a wall. One number because the reference
    /// resolves both in one function (src/mobs.ts getEnemySizeScale) and
    /// everything downstream multiplies by exactly that.
    double sizeJitter = 1.0;
    MobSpawnOptions spawnOptions;
};

/// Where a crab (MobConfig::crabStrafe) stands in its fight: not fighting,
/// sidestepping round its target, or charging it.
enum class CrabPhase : std::uint8_t { None = 0, Strafe, Charge };

struct MobAi {
    AiKind kind = AiKind::Neutral;
    Entity target = NULL_ENTITY;
    /// Set by the movement phase each tick: this mob goes through walls where
    /// it stands (a Universal on Hel), so it sees through them, its wander
    /// does not turn off them and a body segment is not pushed out of them.
    bool phasesWalls = false;
    double aggroRange = 0;
    double wanderAngle = 0;
    /// A heading clock for the two movers that re-pick their heading on a
    /// timer rather than on a hop: the sandstorm, three times a second
    /// (kSandstormHeadingMillis), and a roaming digger, every five
    /// (kDiggerRoamMillis).
    double nextHeadingMillis = 0;
    /// Which way a crawling centipede head is bending: +1, -1, or 0 for one
    /// that has not crawled yet and picks a side on its first step. See
    /// MobAiSystem::crawl.
    std::int8_t crawlTurn = 0;
    /// Set while a `digger_ai` mob is low enough to run from its target
    /// rather than fight it, so the client does not draw it hunting.
    bool fleeing = false;
    double lastAttackMillis = 0;
    /// Independent of contact attacks and retained across target changes.
    double flyInvulnerabilityReadyMillis = 0;
    /// The target a wall is hiding, and since when -- the grace a hostile mob
    /// gives it before letting go (kMobSightGraceMillis). NULL_ENTITY while
    /// the target is in sight.
    Entity unseenTarget = NULL_ENTITY;
    double unseenSinceMillis = 0;
    /// A crab's fight: which phase, since when, and the heading a charge was
    /// locked onto when it began.
    CrabPhase crabPhase = CrabPhase::None;
    double crabPhaseMillis = 0;
    double crabHeading = 0;
    /// A jumper's (MobConfig::jump) last take-off, the heading it was locked
    /// onto, and how much of that jump is still to cover -- zero once landed.
    double jumpStartMillis = 0;
    double jumpHeading = 0;
    double jumpRemaining = 0;
    /// Set while the mob is fleeing after being hurt (passive mobs).
    double fleeUntilMillis = 0;
    /// Still passing for another mob (MobConfig::disguise): set at spawn for a
    /// mob that has a disguise and cleared, for good, by the first hit that
    /// lands on it (CombatSystem). Read by the AI for the disguised speed and
    /// replicated as net::StateDisguised.
    bool disguised = false;
    /// Health a mob with a `recover` block is mending per second, and runs
    /// from its target while it does; zero while it is not. See RecoverSpec.
    double recoverPerSecond = 0;
    /// When this mob last let a volley go. Kept apart from `lastAttackMillis`,
    /// which paces contact damage: a hornet shoots on its config cooldown the
    /// whole way in and touches on a different clock once it arrives.
    double lastProjectileMillis = 0;
    /// When a stinger shooter's next missile is loaded -- in the past for one
    /// that is loaded now. Set only when a volley actually leaves, and
    /// replicated as net::StateUnloaded so the client can draw the sting
    /// growing back out of the tail and none at all just after a shot.
    double stingLoadedAtMillis = 0;
    /// Shots still owed on the burst in progress -- 0 for a mob at rest, and
    /// always 0 for the shooters that fire one volley per cooldown.
    ///
    /// Only the REMAINDER is stored, not the position in the burst: the gate in
    /// fireVolley is "another shot is owed and the burst has not gone stale", and
    /// nothing downstream cares whether a mantis is on its second pea or its
    /// third. A burst left hanging by a target walking out of range is dropped
    /// rather than resumed -- see fireVolley -- so this can never hand a mob a
    /// free volley on re-acquisition.
    std::uint8_t burstRemaining = 0;
    /// Which way round a stinger shooter is part way through swinging: +1, -1,
    /// or 0 for a mob sitting nose-on with no swing in progress.
    ///
    /// Stored rather than re-derived because the two ends of the swing are the
    /// SAME ANGLE. A mob with its tail on the flower sits at an offset of
    /// exactly +/-pi from the bearing, and which of the two an angleDelta
    /// reports is decided by whichever way the bearing last drifted -- so a
    /// mob that wound up anticlockwise around a flower strafing the other way
    /// would read as wound clockwise and unwind the long way round, through a
    /// full revolution. Choosing the side once, while the mob is still near
    /// nose-on and the two sides are a real choice, is what makes the second
    /// leg retrace the first.
    std::int8_t stingerSide = 0;
    /// Negative ticks count up through the warning, positive ticks through
    /// three turns. Zero leaves the ordinary stinger volley in control.
    std::int16_t stingerSpinTick = 0;
    Rarity stingerSpinRarity = Rarity::Mythic;
    /// Two full turns followed by a short hold on the original bearing.
    std::uint8_t webSpinTicksLeft = 0;
    /// Set while a pet is heading back to its owner. A sandstorm turns for
    /// home past kSandstormPetLeash and stops inside kSandstormPetHomeDistance;
    /// every other pet turns when it leaves its owner's screen and stops inside
    /// kPetHomeDistance. Stored for the gap between the two: a pet that only
    /// came back while it was past the line would hover on it.
    bool petReturning = false;
    /// How far out its owner's sandstorm pets reach with each one beside the
    /// next, for one of those: its leash and its home grow with that.
    double petCrowd = 0;
    /// The closest a returning (non-sandstorm) pet has come to its owner, and
    /// when it last closed by kPetProgressStep on that. A pet in sight of its
    /// owner that has not closed for kPetTrappedMillis is trapped.
    double petBestGap = 0;
    double petProgressMillis = 0;
    /// Set by the AI on a trapped pet. The petal system retires it and charges
    /// the reload to the egg that hatched it (PetalSystem::retireDistantPets).
    bool petRecall = false;
};

/// Where a mob is walking to, when it walks to a POINT rather than steering on
/// a heading.
///
/// Only three movers use this -- chain heads that do not crawl (the leech),
/// sandstorms and ownerless pets. A centipede head carries one but crawls on a
/// heading instead (MobConfig::centipedeCrawl), and every other mob with no
/// target runs the stop-and-go passive machine below, which has no
/// destination at all.
struct WanderTarget {
    Vec2 destination;
    double pickedAtMillis = 0;
};

/// The two phases of the idle drift machine.
enum class PassiveState : std::uint8_t { Idle = 0, Moving };

/// The gardn stop-and-go drift every idle mob runs.
///
/// Not a wander heading held at constant speed: the mob sits still for a
/// second, picks a heading, coasts for half a second under friction alone, then
/// accelerates through a two-second parabolic ramp and stops. The mob's size
/// plays no part: a mythic's hop covers the ground its common's does.
struct PassiveMotion {
    PassiveState state = PassiveState::Idle;
    double stateStartMillis = 0;
    /// Drift velocity. Deliberately its own field rather than Motion: this
    /// integrator owns it, applies its own per-tick friction and its own clamp,
    /// and nothing else may write it.
    Vec2 velocity;
};

/// Per-mob phase offset for the bee cruise, so a field of bees weaves out of
/// step with itself instead of moving as one body.
struct Wobble {
    double phase = 0;
};

/// A child a nest (or a queen) put into the world, and its leash.
///
/// Dragged more than the retreat radius from its parent, the child forgets its
/// target and walks home at full chase speed, so a hole cannot be stripped of
/// its defenders by kiting them away. The parent is held as an entity rather
/// than a point because a queen moves.
struct HoleTether {
    Entity hole = NULL_ENTITY;
    /// Where to walk back to when the parent is gone but the tether has not
    /// been cleared yet.
    Vec2 home;
    bool returning = false;
    /// Still climbing out of its parent. A child is spawned at the parent's
    /// centre, and until the two no longer overlap they do not push each
    /// other -- otherwise every soldier a queen lays would shove her half a
    /// body aside. Cleared by the separation pass the first time it finds the
    /// pair apart, and never set again.
    bool emerging = false;
    /// Outward travel left for a stationary copy launched from a boss.
    Vec2 launchRemaining{};
};

/// A mob nothing in the world can touch -- the config's `intangible`.
///
/// Kept off every broadphase and every "which mobs are near" walk rather than
/// refused hit by hit, so a petal does not bend toward it, a shot does not
/// stop on it, a flower walks straight over it and no new attack path can
/// forget to ask. combat's canHit() refuses it as well, for anything that
/// reaches a victim some other way.
struct Intangible {};

/// A nest with an `ambush`: its brood waits underground until a flower comes
/// close, then all of it comes out at once.
///
/// The nest itself cannot be hurt (it is Intangible), so the brood stands in
/// for its health: every swing a player lands on one of them is credited to
/// the nest's ledger as well, scaled so that clearing the whole brood is worth
/// the nest's full health, and the nest dies -- loot, XP, gallery and all --
/// on the tick its last defender does (CombatSystem::collapseClearedNest).
struct AmbushNest {
    /// The brood is out. A nest whose brood all vanished WITHOUT being killed
    /// -- recycled, destroyed by an operator -- is re-armed instead of left
    /// standing as an untouchable stone forever.
    bool released = false;
    /// Who came out, pruned of the dead as the spawner walks it.
    std::vector<Entity> brood;
    /// The brood's summed max health at release: what a swing on one of them
    /// is measured against when it is forwarded to the nest's ledger.
    double broodHealth = 0;
};

/// A nest a flower walks into (MobConfig::dungeon): the termite mound.
///
/// Like an ambush nest it cannot be hurt -- it is Intangible -- and its brood
/// stands in for its health: every swing on something inside its dungeon is
/// credited to the nest's ledger too, scaled so clearing the whole brood is
/// worth the nest's full health. The DungeonSystem owns the rest: which
/// instance realm the nest has claimed, who is inside, and the nest's fall.
struct DungeonEntrance {
    /// The instance realm this nest has claimed, while `claimed`.
    Realm realm = Realm::Overworld;
    bool claimed = false;
    /// The brood's summed max health when it was put down: what a swing on
    /// one of them is measured against when it is forwarded to the ledger.
    double broodHealth = 0;
    /// Movement runs the regular teleporter interaction for these entrances.
    bool portal = false;
    /// The portal itself caps at Ultra. The boss inherits the original Key.
    std::optional<Rarity> keyRarity;
};

/// A mob that lives inside a dungeon, and the nest whose dungeon it is.
struct DungeonDweller {
    Entity entrance = NULL_ENTITY;
};

/// One of a COLONY (MobConfig::colony): a termite. A hit on one is shared
/// with every colony mob connected to it by distance, wherever it stands (see
/// CombatSystem::applyDamage).
struct ColonyMember {};

/// Never put to sleep or despawned for being out of everyone's sight. What
/// keeps a dungeon's brood alive while its party is in another corner of it,
/// and a nest standing in the overworld while its dungeon is occupied.
struct KeepAwake {};

/// A nest's queen or a dungeon's boss inherits the full tier of its nest or
/// Key. It bypasses the biome's boss clock and one-per-biome limit without
/// spending or holding an Eternal or Apex slot.
struct NestQueen {};

/// On a nest whose queen has come out: the next child of her type is a
/// minion again. Taken off when an ambush nest re-arms with a fresh brood.
struct QueenLaid {};

/// One piece of a mob a divider split (SpawnSystem::divideMob), and how many
/// pieces it came apart into. Each is worth that share of the whole: its
/// health, size, bite, XP and ledger were cut when it was made, its shots are
/// cut as they leave (spawnShot), and each of its drops comes up one time in
/// `pieces` (LootSystem::awardDeaths). A mob divides once: a piece stays a piece.
struct DividedMob {
    int pieces = 1;
};

/// A mob summoned by a player, which fights for them and does not drop loot.
struct Pet {
    Entity owner = NULL_ENTITY;
    /// Slot index of the petal that summoned it, so a broken petal can recall
    /// exactly the pets it owns.
    std::uint8_t slot = 0;
    /// When a TIMED summon (PetalConfig::petLifetimeMillis) runs out; zero for
    /// a squad member, which lasts until something kills or recalls it. A
    /// timed pet is no part of its type's squad: it is not counted toward a
    /// squad's size and a squad being replaced does not recall it.
    double expiresAtMillis = 0;
    bool corruptedBeetle = false;
    /// Hatched from an Egg petal, or by one whose summons fight like an egg's
    /// (PetalMechanics::petsFight, the sticks). Egg wars: two players' egg pets
    /// that touch fight each other unless their flowers share a squad (SquadBadge).
    bool fromEgg = false;
};

/// A summoned mob whose config spawns minions on a clock (`periodic_spawn` --
/// the queen ant). The wild one's Spawner is SpawnSystem's and fields WILD
/// escorts; a pet's brood is hatched by PetalSystem as more of its owner's
/// pets instead, so a summoned queen's soldiers fight for the same flower.
struct PetBrood {
    double nextSpawnMillis = 0; ///< 0: due on the first tick, as a wild queen is
    std::vector<Entity> children;
};

/// A segmented body (centipedes). Each segment follows the one ahead.
struct BodySegment {
    Entity ahead = NULL_ENTITY;
    Entity behind = NULL_ENTITY;
    /// Distance this segment holds behind the one in front.
    double spacing = 0;
    bool head = false;
    /// The whole chain draws on ONE health pool -- a leech. Every hit lands on
    /// the pool wherever it was thrown, every segment shows the same bar, and
    /// emptying it kills the animal whole. A centipede leaves this false and
    /// keeps a pool per segment, which is what lets it be cut in half.
    ///
    /// Carried per SEGMENT rather than looked up from the head's config on
    /// every hit, because the damage path must answer this without the content
    /// registry -- and because a severed half must keep answering the same way
    /// as the head it no longer has.
    bool sharedHealth = false;
    /// The chain's head, carried by every segment INCLUDING the head itself.
    /// Two segments of one centipede must not push each other apart, and that
    /// test has to be a field compare rather than a walk up the chain.
    Entity chainHead = NULL_ENTITY;
    /// 0 for the head, 1..n back along the body.
    int segmentIndex = 0;
};

/// A mob's own ring of petals, when the ring is AMMUNITION rather than decor.
///
/// The seeds are REAL ENTITIES -- one per seat, each with its own body, health
/// and contact damage (see MobRingPetal). This component is the mob's half:
/// where the seats are and which entity is sitting in each.
///
/// Making them entities is what buys everything a seed is expected to be. It
/// can be shot off one at a time, it draws its own debug hitbox, a flower's
/// petals collide with it because it is a body like any other, and the client
/// anchors it to its mob exactly as it anchors a flower's ring to a flower.
/// The three bespoke mechanisms that stood in for those -- a per-seat contact
/// pass, a reach test bolted onto the melee loop, and a replicated count --
/// are all gone.
///
/// Only a mob whose config asks for `shootOnHit` carries one: the glitch
/// flower's five petals are painted by the client and simulate nothing.
struct MobPetalRing {
    /// The entity sitting in each seat, NULL_ENTITY where one has been shot
    /// off or destroyed. Sized to the ring the mob was BUILT with, so the
    /// seats never respace: a gap stays a gap, and index i is always the same
    /// bearing.
    std::vector<Entity> seats;
    /// Hits this mob has taken that have not yet been answered with a seed.
    int pending = 0;
    /// Seat orbit and seed radius, in WORLD units, resolved at spawn from the
    /// config and this mob's own body.
    double orbit = 0;
    double seedRadius = 0;
    bool orbiting = false;
    double phase = 0;
    std::vector<double> reloadAtMillis;
    // Encounter-only ring: fixed random selection, each petal uses its own stats.
    std::vector<std::uint16_t> encounterPetals;

    /// The bearing of seat `index` -- and, because the ring holds still, the
    /// direction a seed shot from it flies.
    /// Get the bearing.
    /// Time O(1), space O(1).
    double bearing(std::size_t index) const {
        return phase + (seats.empty() ? 0.0 : index * (kTau / static_cast<double>(seats.size())));
    }
    /// Where seat `index` sits, relative to the mob's centre.
    /// Get the seat.
    /// Time O(1), space O(1).
    Vec2 seat(std::size_t index) const { return Vec2::fromAngle(bearing(index), orbit); }
};

/// One seed of a mob's ring: the entity half of MobPetalRing.
///
/// It is NOT a PetalInstance. That component means "a petal of a flower's
/// loadout" and drags the whole ring pipeline behind it -- slots, reloads,
/// PvP resolution against its owner. A seed is closer to a detached piece of
/// the mob's body: it hurts what it touches, it can be broken, and that is
/// all.
struct MobRingPetal {
    /// The mob this seat belongs to. The seed dies with it.
    Entity mob = NULL_ENTITY;
    /// Which seat, so the mob can clear the slot when this one dies.
    std::size_t seat = 0;
    /// The riders the ring's PETAL carries, resolved at spawn. gatherContact
    /// stamps them onto the contact source: a dandelion's seed head locks
    /// healing exactly as its loose seeds and a flower's own dandelion do.
    double noHealDurationMillis = 0;
};

/// A mob whose ring is made of petals that hatch pets (PetalConfig::
/// hatchesPets): the magician's wands. The ring is still decoration, painted by
/// the client on its own clock. This is the summoning half, one squad per wand:
/// as on a flower's loadout, a wand rolls a squad and rolls again only once the
/// last of that squad is gone.
struct MobWandRing {
    std::vector<std::vector<Entity>> squads;
    /// The wand whose turn it is, and when. One clock over the whole ring, so
    /// each wand still comes round on its petal's reload but the five do not
    /// all go off on the tick the mob notices somebody.
    std::size_t nextWand = 0;
    double nextRollMillis = 0;
};

/// Something a MobWandRing conjured, on every body of the animal: a wild mob
/// hostile to flowers, with a pet's body and health. It carries no Bounty, so it
/// pays nothing however often its caster replaces it, and it goes with its
/// caster, the way that caster went.
struct WandSummon {
    Entity caster = NULL_ENTITY;
};

/// A nest that periodically produces escorts, up to a live cap.
struct Spawner {
    std::uint16_t childConfigIndex = 0;
    int rarityOffset = 0;
    double intervalMillis = 2000;
    double nextSpawnMillis = 0;
    double childLifetimeMillis = 0;
    int maxAlive = 5;
    std::vector<Entity> children;
    /// The spawner's damage ledger as it stood last tick, and the player whose
    /// share grew most recently. A neutral child comes out already on that
    /// player: a timer has no hit of its own to answer, so it answers the last.
    std::vector<Bounty::Share> ledgerSeen;
    Entity lastAttacker = NULL_ENTITY;
};

/// A mob that is not killed by the blow that empties it but stands Undead
/// for `millis` first, and dies then: mobs.json's `undead_ms`, scaled to the
/// mob's tier (mobUndeadMillis). Put on at spawn, so the hit that empties it
/// needs no content to know.
struct RisesUndead {
    double millis = 0;
};

/// When a mob last threw a lightning strike.
///
/// Its own component rather than a field on MobAi, because combat owns both
/// triggers -- the reach and the touch -- and mob_ai.cpp owns nothing about
/// either; and because a strike is paced separately from the body's contact
/// clock, or a flower standing inside a jellyfish would suppress the shock it
/// is standing inside.
///
/// Added the first time a mob strikes, so a world of mobs that never do costs
/// no column.
struct LightningClock {
    /// Far enough back that the first strike is never on cooldown, whatever
    /// the server's clock reads at the moment a mob is spawned.
    double lastStrikeMillis = -1e18;

    /// Only wild Super+ jellyfish schedule waves. Ordinary lightning never
    /// changes this deadline, even during the tentacle shake.
    double nextWaveMillis = 0;

    bool shakingTentacles(double nowMillis) const {
        return nowMillis < nextWaveMillis && nextWaveMillis - nowMillis <= kJellyfishWindupMillis;
    }
};

/// When a web-laying mob lays its next web. See WebSpec.
///
/// Its own component for the reason LightningClock is: added the first time
/// the mob thinks, so a world of mobs that lay nothing carries no column.
struct WebClock {
    double nextMillis = 0;
    /// The close-range attack has its own cooldown, independent of the trail.
    double spinReadyMillis = 0;
};

/// When a mob with a `dropProjectile` drops its next one. See
/// DropProjectileSpec; its own component for the reason WebClock is.
struct DropClock {
    double nextMillis = 0;
};

/// A Trial Grounds enemy. Its only payout is the controlled floor reward.
struct TrialMob {};

} // namespace flix

FLIX_COMPONENT(flix::MobTag);
FLIX_COMPONENT(flix::MobType);
FLIX_COMPONENT(flix::MobAi);
FLIX_COMPONENT(flix::WanderTarget);
FLIX_COMPONENT(flix::PassiveMotion);
FLIX_COMPONENT(flix::Wobble);
FLIX_COMPONENT(flix::HoleTether);
FLIX_COMPONENT(flix::Intangible);
FLIX_COMPONENT(flix::AmbushNest);
FLIX_COMPONENT(flix::DungeonEntrance);
FLIX_COMPONENT(flix::DungeonDweller);
FLIX_COMPONENT(flix::ColonyMember);
FLIX_COMPONENT(flix::KeepAwake);
FLIX_COMPONENT(flix::NestQueen);
FLIX_COMPONENT(flix::QueenLaid);
FLIX_COMPONENT(flix::DividedMob);
FLIX_COMPONENT(flix::Pet);
FLIX_COMPONENT(flix::PetBrood);
FLIX_COMPONENT(flix::BodySegment);
FLIX_COMPONENT(flix::MobPetalRing);
FLIX_COMPONENT(flix::MobRingPetal);
FLIX_COMPONENT(flix::MobWandRing);
FLIX_COMPONENT(flix::WandSummon);
FLIX_COMPONENT(flix::Spawner);
FLIX_COMPONENT(flix::RisesUndead);
FLIX_COMPONENT(flix::LightningClock);
FLIX_COMPONENT(flix::WebClock);
FLIX_COMPONENT(flix::DropClock);
FLIX_COMPONENT(flix::TrialMob);
