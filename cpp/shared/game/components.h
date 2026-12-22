#pragma once
// Systems query entities by the components they carry. Adding or removing
// a component moves the entire entity between archetypes. Use a field
// for values that change often and tags for stable roles.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "shared/core/component.h"
#include "shared/core/entity.h"
#include "shared/core/types.h"
#include "shared/core/world.h"
#include "shared/game/bounty.h"
#include "shared/game/constants.h"
#include "shared/game/elements.h"
#include "shared/game/npc.h"
#include "shared/game/rarity.h"
#include "shared/game/realm.h"
#include "shared/game/skills.h"
#include "shared/net/protocol.h"

namespace flix {

// ---------------------------------------------------------------------------
// Kind tags -- exactly one per entity, fixed for its lifetime
// ---------------------------------------------------------------------------

struct PlayerTag {};
struct MobTag {};
struct PetalTag {};
struct ProjectileTag {};
struct DropTag {};
struct GroundEffectTag {};
/// An NPC. Deliberately NOT a MobTag entity, although it wears a mob's config:
/// see shared/game/npc.h for everything that buys.
struct NpcTag {};

/// Marks an entity as finished. The reaper destroys these at the end of the
/// tick, so a death that happens mid-system is visible to every later system
/// in the same tick instead of vanishing underneath it.
struct Dead {
    Entity killer = NULL_ENTITY;
};

// ---------------------------------------------------------------------------
// Spatial
// ---------------------------------------------------------------------------

struct Transform {
    Vec2 position;
    double angle = 0; ///< facing, radians
    /// Which coordinate space `position` is in. Copied from whatever an entity
    /// is spawned by -- a petal from its flower, a drop from its mob -- so a
    /// thing never appears in a realm other than the one that made it.
    Realm realm = Realm::Overworld;
};

struct Motion {
    Vec2 velocity; ///< units per second
};

struct Body {
    double radius = 10;
    /// Resistance to being pushed, in collision and knockback: gardn's
    /// `1 + radius / 25` (bodyMassForRadius), linear in the radius rather
    /// than the area, so a boss shrugs off what launches a ladybug -- and
    /// kAnchoredMassScale times that for a mob that never moves.
    double mass = 1;
};

/// What a body weighs in a momentum split -- a knockback, a contact push, a
/// shot's recoil: its own mass, or a flower's 1 when it has no Body or one
/// whose mass was never set. The floor is what keeps every division by it
/// finite.
/// Get the body mass.
/// Time O(1), space O(1).
inline double bodyMass(const Body* body) {
    return body != nullptr && body->mass > 1e-6 ? body->mass : 1.0;
}

/// One pending positional displacement from a knockback-producing hit.
///
/// This intentionally is not momentum. A hit writes the x/y offset here and
/// the next movement pass takes it, leaving ordinary velocity untouched. A
/// later hit replaces the previous value rather than launching a mob with an
/// accumulated volley.
///
/// A MOB does not take it in one step: the movement pass moves it into
/// `carry` and spends that over the next few ticks on gardn's friction decay
/// (see kKnockbackSpendDecay), so the same total shove arrives as a recoil
/// rather than a one-tick jump the client can only replay as a teleport.
/// `carry` accumulates -- it is distance already owed, not a pending hit.
struct Knockback {
    Vec2 impulse;
    Vec2 carry;
};

// ---------------------------------------------------------------------------
// Combat
// ---------------------------------------------------------------------------

/// Who an entity will not hurt. Players and their pets share a team; every
/// wild mob is on the hostile team. PvP swaps players onto distinct teams.
enum class Team : std::uint8_t { Players = 0, Hostiles = 1, Neutral = 2 };

struct Faction {
    Team team = Team::Hostiles;
    /// In PvP, players are hostile to each other; elsewhere they are not.
    bool friendlyFireEnabled = false;
    // Hosted-event side only; independent of the mob/player faction.
    std::uint8_t hostedTeam = 0;
};

struct Health {
    double current = 1;
    double max = 1;
    /// When the white damage flash ends. Purely visual, but it lives here so
    /// the networking layer can derive StateHurt without a second lookup.
    double flashUntilMillis = 0;
    /// Damage is refused entirely before this time -- respawn protection.
    /// Infinity is the admin console's `god`, which never runs out.
    double invulnerableUntilMillis = 0;
    /// The brief window every landed hit buys a flower
    /// (kPostHitInvulnerabilityMillis), which is all that paces mob contact.
    /// Refuses damage exactly as invulnerableUntilMillis does, but it is not
    /// replicated as StateInvulnerable: a health bar that turned the spawn
    /// shield's yellow on every bite would flash for the whole fight.
    double hitCooldownUntilMillis = 0;

    /// Whether either window is refusing damage at `nowMillis`.
    /// Check whether a shield is active.
    /// Time O(1), space O(1).
    bool shielded(double nowMillis) const {
        return nowMillis < invulnerableUntilMillis || nowMillis < hitCooldownUntilMillis;
    }

    // Get the fraction.
    // Time O(1), space O(1).
    double fraction() const { return max > 0 ? clamp(current / max, 0.0, 1.0) : 0.0; }
    // Check whether the target is alive.
    // Time O(1), space O(1).
    bool alive() const { return current > 0; }
};

/// Flat damage subtracted from every DIRECT hit this entity takes.
///
/// Mobs carry one, and so does a petal whose config states `petalArmor`
/// (bone) -- where it also blunts the mob's bite the petal pays for every hit
/// it lands (DamageKind::Recoil). It is a stat in the same sense health and
/// contact damage are: derived from the config and the tier at spawn and never
/// touched again, which is what lets applyDamage() read it without the
/// registry.
///
/// A flat reduction rather than a percentage on purpose. Both the armour ladder
/// and the petal damage ladder are 3x per tier, so a flat number holds the same
/// proportion at every tier when the two are matched -- and turns lopsided in
/// the direction the tier gap points, which is the whole reason to grade a mob.
/// A percentage would be identical at every tier and say nothing.
///
/// NEGATIVE IS LEGAL and is the point of the bur petal: effective armour is
/// this less whatever has been stripped off it (Afflictions::armorShred), and
/// below zero it ADDS to every hit instead. Nothing clamps it, so a stripped
/// mob is a mob that takes extra -- see effectiveArmor() in combat.
struct Armor {
    double amount = 0;
};

/// Chance, 0..1, that a DIRECT hit on this mob misses outright -- the fly's
/// 0.9. Derived from the config at spawn like Armor, and added only to a mob
/// that has some, so every other mob keeps the archetype it had.
///
/// A flower's chance is not here: it moves with the loadout, and lives on
/// PlayerModifiers::evasion with the rest of what the petal pass folds.
struct Evasion {
    double chance = 0;
    /// Poker Chip can avoid its own contact recoil, but lightning pierces it.
    /// Other evasion sources retain their ordinary direct-hit rules.
    bool chipRules = false;
};

/// Damage dealt by touching this entity.
struct ContactDamage {
    double amount = 0;
    /// Minimum gap between two hits on the same victim.
    double intervalMillis = kMobHitIntervalMillis;
};

/// Recent hits, so a damage source that stays in contact does not deal its
/// damage every tick.
///
/// A flat vector rather than a map: the list is a handful of entries and is
/// scanned linearly, which beats hashing at this size and keeps the component
/// relocatable without allocating a node per hit.
struct HitCooldowns {
    struct Entry {
        Entity victim = NULL_ENTITY;
        double readyAtMillis = 0;
    };
    std::vector<Entry> entries;

    // Check whether the hit cooldown has expired.
    // Time O(entries), space O(1).
    bool ready(Entity victim, double nowMillis) const {
        for (const Entry& e : entries) {
            if (e.victim == victim) return nowMillis >= e.readyAtMillis;
        }
        return true;
    }

    /// Whether `victim` has an entry at all, ready or not: a body this source
    /// has met within the last sweep, as against one it has only just reached.
    /// Check whether the target has a recorded cooldown.
    /// Time O(entries), space O(1).
    bool knows(Entity victim) const {
        for (const Entry& e : entries) {
            if (e.victim == victim) return true;
        }
        return false;
    }

    // Arm the hit cooldowns.
    // Time O(entries), space O(1) (amortized).
    void arm(Entity victim, double readyAtMillis) {
        for (Entry& e : entries) {
            if (e.victim == victim) {
                e.readyAtMillis = readyAtMillis;
                return;
            }
        }
        entries.push_back({victim, readyAtMillis});
    }

    /// ready() and arm() in one pass, for a source that hits many victims a
    /// tick: true, with `victim` stamped until `readyAtMillis`, when it may
    /// hit now; false, untouched, when it is still waiting on that victim.
    ///
    /// A new victim takes the slot of an entry that has already run out
    /// rather than growing the list, so the list stays as long as the number
    /// of victims hit within the last window -- what is actually touching the
    /// petal -- and not however many it has met since the last prune().
    /// Try to arm the effect.
    /// Time O(entries), space O(1) (amortized).
    bool tryArm(Entity victim, double nowMillis, double readyAtMillis) {
        Entry* spare = nullptr;
        for (Entry& e : entries) {
            if (e.victim == victim) {
                if (nowMillis < e.readyAtMillis) return false;
                e.readyAtMillis = readyAtMillis;
                return true;
            }
            if (spare == nullptr && nowMillis >= e.readyAtMillis) spare = &e;
        }
        if (spare != nullptr)
            *spare = {victim, readyAtMillis};
        else
            entries.push_back({victim, readyAtMillis});
        return true;
    }

    /// A cooldown that names no victim.
    ///
    /// A petal with a `damageCooldown` is throttled on the petal INSTANCE
    /// alone: one infinity or prism lands one hit per window no matter how
    /// many mobs it is touching, because the reference keys the throttle on
    /// `${player}_${slot}_${instance}` with the victim left out entirely
    /// (src/server/playerState.ts:2729). A petal that also names
    /// `damageCooldownPerMob` (glass) keeps per-victim entries instead.
    double nextHitAtMillis = 0;

    // Check whether the global is ready.
    // Time O(1), space O(1).
    bool globalReady(double nowMillis) const { return nowMillis >= nextHitAtMillis; }
    // Arm the global.
    // Time O(1), space O(1).
    void armGlobal(double readyAtMillis) { nextHitAtMillis = readyAtMillis; }

    /// Drops expired entries. Called on a slow cadence: without it a petal
    /// that has grazed a thousand mobs carries all thousand forever.
    /// Remove stale the hit cooldowns.
    /// Time O(entries), space O(entries).
    void prune(double nowMillis) {
        std::size_t out = 0;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].readyAtMillis > nowMillis) entries[out++] = entries[i];
        }
        entries.resize(out);
    }
};

/// One poisoner's hold on one victim, tracked separately for authored elements.
///
/// `source` is the credited PLAYER, never the petal: a flower carrying five
/// blue_iris still owns exactly one stack, while three flowers biting the same
/// boss own three and their damage ADDS. Keying on the petal would triple a
/// solo player's poison and keying on the victim alone -- which is what a
/// single scalar does -- throws away everyone but the strongest poisoner, both
/// in damage and in the kill credit that decides who gets loot.
/// The most poison stacks one PLAYER keeps on one mob at once (see
/// Afflictions). Enough for a full ring of fast poisoners; per player, so a
/// crowd on one target never evicts anyone's bites for someone else's.
inline constexpr std::size_t kMaxPoisonStacks = 64;
/// And the bound on one mob's whole list, so a crowd still cannot grow a
/// boss's list without limit.
inline constexpr std::size_t kMaxPoisonStacksTotal = 512;

struct PoisonStack {
    Entity source = NULL_ENTITY;
    double perSecond = 0;
    double untilMillis = 0;
    ElementalHit elemental;
    /// The petal, shot or mob whose bite this is. One biter holds ONE stack on
    /// a mob: its next bite refreshes that stack instead of adding another
    /// (see CombatSystem::applyPoison). NULL for an unattributed field.
    Entity biter = NULL_ENTITY;
};

// Allocated only after a target is hit by a reactive element.
struct ElementalStatus {
    std::array<double, 5> marksUntil{};
    double lastToxoApplication = -1.0;
    Entity lastToxoSource = NULL_ENTITY;
    struct Reaction {
        ElementalDamage damage = ElementalDamage::None;
        double until = 0;
        double tickDamage = 0;
        double nextTick = 0;
        Entity source = NULL_ENTITY;
    };
    std::array<Reaction, 9> reactions{};
    /// The damage-over-time reactions (Burning, Extreme Cold, Venom) tick
    /// PER PLAYER: each flower that sets one off on this mob gets its own
    /// pulse, at its own strength and to its own credit, for as long as its
    /// own hits keep it going. `reactions` above still says the mob is
    /// burning -- the multiplier every hit on it gets -- but one owner's
    /// entry there used to be the whole burn, so a second player's sticks
    /// could neither start nor feed it while the first player's ran.
    struct Dot {
        std::uint8_t rule = 0; ///< index into the reaction rules
        ElementalDamage damage = ElementalDamage::None;
        Entity source = NULL_ENTITY;
        double tickDamage = 0;
        double nextTick = 0;
        double until = 0;
    };
    std::vector<Dot> dots;
};

/// Damage-over-time and movement debuffs.
///
/// One component rather than one per affliction: they are read together every
/// tick, and splitting them would mean three archetype moves every time a mob
/// is poisoned, slowed and then recovers.
struct Afflictions {
    double poisonPerSecond = 0;
    double poisonUntilMillis = 0;
    Entity poisonSource = NULL_ENTITY;
    ElementalHit poisonElement;

    /// A mob's poison: one stack PER BITE, every one ticking at once, so ten
    /// irises on a ring poison ten times as hard as one and a privet's extra
    /// time stretches all of them (user's rule, 2026-12-02 -- a bite used to
    /// replace its player's last one). Held to kMaxPoisonStacks; a bite that
    /// would go past it displaces the stack with the least damage left in it,
    /// or is dropped when it has less than that itself.
    std::vector<PoisonStack> poisonStacks;

    double slowFactor = 1.0; ///< multiplies speed; 1 = unaffected
    double slowUntilMillis = 0;

    /// Honey's lure: until `luredUntilMillis` the mob goes after `luredBy`
    /// (the flower whose honey hit it) whatever else is near
    /// (MobAiSystem::steerAggressive).
    Entity luredBy = NULL_ENTITY;
    double luredUntilMillis = 0;

    /// A MOB's web holding a flower. gardn's web halves the speed of anything
    /// on the other side that walks into it, flowers included, where the slow
    /// above is a mob affliction only and nothing ever reads it off a flower.
    /// Kept apart so the one field a flower's movement reads has exactly one
    /// writer -- CombatSystem::slowFlower -- and no petal slow can reach it.
    double webbedFactor = 1.0;
    double webbedUntilMillis = 0;

    /// A popped shovel holding the flower underground until
    /// `burrowedUntilMillis`: florr's "untargetable but unable to use petals".
    /// The flag is what everything asks (CombatSystem::burrowed), so no rule
    /// needs the clock; PetalSystem sets it and clears it when the time runs
    /// out or the flower goes down.
    bool burrowed = false;
    double burrowedUntilMillis = 0;
    /// How far the ring's reloads have been held for the burrow: every
    /// reload still running at this instant has already been pushed back by
    /// the time underground up to it (PetalSystem::holdReloads). Nothing on
    /// the bar reloads underground, the shovel that was popped included.
    double reloadsHeldAtMillis = 0;

    /// Armour a bur has stripped, and when it grows back. Subtracted from
    /// Armor::amount while live, which is what takes a mob's effective armour
    /// below zero when the bur out-tiers what it hit.
    ///
    /// ONE debuff, and the deepest one wins for as long as it lasts, exactly
    /// as a slow does two lines up. Accumulating instead would run away: a ring
    /// touching a mob strips on every contact, and thirty contacts a second
    /// against a number nothing clamps is an unbounded damage multiplier rather
    /// than a counter to armour.
    double armorShred = 0;
    double armorShredUntilMillis = 0;

    /// While this is in the future, nothing may add health to the victim.
    ///
    /// gardn's `dandy_ticks`, and the same shape: one timer, refreshed by the
    /// next dandelion hit and never stacked, carried by flowers and mobs
    /// alike. It is a lockout rather than a rate, so there is nothing to sum.
    double noHealUntilMillis = 0;

    // Check whether the target is poisoned.
    // Time O(1), space O(1).
    bool poisoned(double nowMillis) const {
        return nowMillis < poisonUntilMillis && poisonPerSecond > 0;
    }
    // Check whether the target is slowed.
    // Time O(1), space O(1).
    bool slowed(double nowMillis) const { return nowMillis < slowUntilMillis && slowFactor < 1.0; }
    // Check whether the target is caught in a web.
    // Time O(1), space O(1).
    bool webbed(double nowMillis) const { return nowMillis < webbedUntilMillis && webbedFactor < 1.0; }
    // Heal the blocked.
    // Time O(1), space O(1).
    bool healBlocked(double nowMillis) const { return nowMillis < noHealUntilMillis; }

    /// Armour currently stripped off, or zero once the debuff has lapsed.
    /// Get the shred.
    /// Time O(1), space O(1).
    double shred(double nowMillis) const {
        return nowMillis < armorShredUntilMillis ? armorShred : 0.0;
    }

    /// The stack this poisoner already has here, or nullptr: by connection,
    /// so it is one per PLAYER whichever body bit, else by source.
    /// Identify the source of the stack.
    /// Time O(stacks), space O(1).
    /// The first live stack owned by `source` carrying `element`, or nullptr.
    PoisonStack* stackFrom(Entity source, ElementalDamage element = ElementalDamage::None) {
        for (PoisonStack& s : poisonStacks) {
            if (s.source == source && s.elemental.damage == element) return &s;
        }
        return nullptr;
    }

    /// Drops lapsed stacks. Without this a boss accumulates one entry per
    /// player who has ever poisoned it.
    /// Remove stale the stacks.
    /// Time O(stacks), space O(stacks).
    /// bite it has ever taken.
    void pruneStacks(double nowMillis) {
        std::size_t out = 0;
        for (std::size_t i = 0; i < poisonStacks.size(); ++i) {
            if (poisonStacks[i].untilMillis > nowMillis) poisonStacks[out++] = poisonStacks[i];
        }
        poisonStacks.resize(out);
    }
};

/// A killing blow the Second Chance talent turned into 1 HP.
///
/// Only the lockout is stored: the tier (and therefore the invulnerability
/// window and the lockout length) is read from the player's own skill tree at
/// the moment the blow lands. Skills are disabled inside the PvP arena, so the
/// revive must not fire there either.
struct SecondChance {
    double readyAtMillis = 0;
};

/// A flower a worn bandage kept standing through a killing blow, or a mob
/// that rises from one (RisesUndead): florr's Undead. It holds at 1 HP
/// whatever hits it, nothing heals it, and its body hits for
/// `bodyDamageScale` of its damage. At `untilMillis` it dies after all, to
/// whoever struck the blow it was spared (CombatSystem::tickUndead), and a
/// flower is then Unrevivable for `unrevivableMillis`. Once a life: the body
/// that dies is the body that carried this.
struct Undead {
    double untilMillis = 0;
    Entity killer = NULL_ENTITY;
    double unrevivableMillis = 0;
    double bodyDamageScale = 1.0;
};

/// A mob that is not killed by the blow that empties it but stands Undead
/// for `millis` first, and dies then: mobs.json's `undead_ms`, scaled to the
/// mob's tier (mobUndeadMillis). Put on at spawn, so the hit that empties it
/// needs no content to know.
struct RisesUndead {
    double millis = 0;
};

/// A corpse no yggdrasil can raise before `untilMillis`: what dying out of
/// Undead leaves behind (florr's Unrevivable).
struct Unrevivable {
    double untilMillis = 0;

    // Check whether the unrevivable is active.
    // Time O(1), space O(1).
    bool active(double nowMillis) const { return nowMillis < untilMillis; }
};

/// A temporary pool of extra HP over the flower's own (shell, shield petal).
/// Every kind of damage drains it before the health bar. A shell ADDS to it,
/// capped at the flower's max health, as a rose adds to health; the shield
/// petal tops it up to its flat figure instead. No timer: it shrinks
/// exponentially as gardn's does (CombatSystem::tickShieldDecay).
struct ShieldState {
    double amount = 0;

    // Check whether the shield state is active.
    // Time O(1), space O(1).
    bool active() const { return amount > 0.0; }
};

/// The magic petals' resource: what a flower has to spend, and how much of it
/// it can hold.
///
/// The POOL is not the flower's own. It is republished from the loadout every
/// tick (`max` is the sum of what the worn petals grant) and is zero for the
/// overwhelming majority of bars, which is what "this flower has no mana"
/// looks like -- there is no base pool to subtract back out. `current` is the
/// one number that is genuinely the flower's: it survives a loadout edit,
/// clamped down to whatever the new bar can hold, so swapping one orb for
/// another does not hand the player a refill.
struct ManaPool {
    double current = 0;
    double max = 0;
    // Infinite use is a rule, never an IEEE infinity in saved/wire numbers.
    bool infinite = false;

    // Check whether the mana pool has the requested entry.
    // Time O(1), space O(1).
    bool has() const { return max > 0.0; }
    // Check whether the player can afford the cost.
    // Time O(1), space O(1).
    bool canAfford(double cost) const {
        return std::isfinite(cost) && (cost <= 0.0 || infinite || current >= cost);
    }
};

/// Root's armour, which a flower COLLECTS and SPENDS.
///
/// Unlike the flat Armor a mob carries, this is ammunition: a stack arrives
/// every kArmorStackIntervalMillis while a root is worn, and each direct hit
/// spends one to blunt itself by `perStack`. That is what makes root a petal
/// you bank between fights rather than a permanent damage reduction -- a
/// flower that has just been swarmed is out of stacks and takes the next hit
/// whole.
///
/// The petal system owns the growth and `perStack` (it is the only thing that
/// knows what is worn); combat owns the spending. Only flowers carry one, and
/// only while a root is equipped -- taking the petal off zeroes it rather than
/// leaving the stacks banked for the next time it goes on.
struct ArmorStackState {
    /// Stacks in hand, never above kMaxArmorStacks.
    int stacks = 0;
    /// What one stack absorbs, republished from the loadout every tick.
    double perStack = 0;
    /// Milliseconds since the last stack arrived. Runs on whether or not the
    /// flower is at the cap, so a stack spent while full is replaced on the
    /// timer's own cadence rather than restarting it.
    double chargeMillis = 0;
};

struct SpongeDamageEffect {
    double remainingDamage = 0;
    double damagePerSecond = 0;
    Entity source = NULL_ENTITY;
};

/// Direct hits accepted while a live sponge is equipped are paid back over
/// time. Effects stack independently, exactly like ServerPlayer.spongeDamageEffects.
struct SpongeDamageState {
    std::vector<SpongeDamageEffect> effects;
};

// ---------------------------------------------------------------------------
// Players
// ---------------------------------------------------------------------------

/// One equipped petal type. An empty slot has `configIndex == kNoPetal`.
inline constexpr std::uint16_t kNoPetal = 0xFFFF;

struct LoadoutSlot {
    std::uint16_t configIndex = kNoPetal;
    Rarity rarity = Rarity::Common;

    /// When a broken slot comes back. Held on the slot rather than the petal
    /// entity because the petal entity is destroyed while it is broken.
    double reloadReadyAtMillis = 0;
    bool broken = false;

    // Check whether the loadout slot is empty.
    // Time O(1), space O(1).
    bool empty() const { return configIndex == kNoPetal; }
};

struct Loadout {
    std::array<LoadoutSlot, kLoadoutSlots> slots{};
    /// The rarity ladders every petal of this bar is figured on: the Rift's
    /// while the flower is in the Custom mode (scalingIn), set wherever the
    /// account is applied to the body. Read through equippedPetal().
    StatScaling scaling = StatScaling::Normal;
    /// Petal entities currently spawned for each slot. A slot may own several
    /// (clumped petals such as sand spawn as a cluster).
    std::vector<Entity> spawned;
};

/// The orbiting ring's live geometry. On the player, not on each petal, so all
/// of a flower's petals necessarily agree about where the ring is.
struct PetalRing {
    double radius = kPlayerBaseRadius + kPetalOrbitRestGap;
    double spin = 0; ///< current ring rotation, radians
    /// Where the clumps' grains point: turned at kPetalClumpSpinShare of the
    /// ring's rate. Its own accumulator, because `spin` is wrapped to a turn
    /// and a fifth of a wrapped angle would jump every time it wrapped.
    double clumpSpin = 0;
    /// How far past the flower's edge the ring sits: one of gardn's three
    /// states (kPetalOrbitRestGap). Set straight from the buttons, as gardn
    /// sets its range: the petals themselves are what travel, on the ring step.
    double gap = kPetalOrbitRestGap;
};

struct PlayerInput {
    net::InputFrame current;
    // Server-only state. Not read from InputFrame or replicated to clients.
    bool adminPhase = false;
    Vec2 phaseSafePosition;
    Realm phaseSafeRealm = Realm::Overworld;

    /// The AFK clock: how long the MOVEMENT half of `current` -- moveAngle and
    /// moveStrength -- has gone without changing, in milliseconds. It counts
    /// from the moment the body appears, so a flower nobody ever steers has
    /// been still since it joined.
    ///
    /// Input rather than position, because the flower this is aimed at is not
    /// standing still: it is parked in a mob biome being knocked about by
    /// everything its petals are farming, and a position test would restart
    /// on every bump. The input is what its owner stopped touching. Held keys
    /// against a wall and a mouse left resting off the flower are constant
    /// input too -- the camera follows the flower, so a still mouse sends the
    /// same bearing however far the flower is shoved.
    double stillMillis = 0;
    /// The movement `stillMillis` is measuring against.
    double stillMoveAngle = 0;
    double stillMoveStrength = 0;

    /// One tick of the AFK clock. Any change of movement restarts it, except
    /// the angle of a flower that is not walking: it means nothing (see
    /// InputFrame::moveAngle), and a resting client may send anything there.
    /// Track the stillness.
    /// Time O(1), space O(1).
    void trackStillness(double dtMillis) {
        const bool resting = !(current.moveStrength > 0.0) && !(stillMoveStrength > 0.0);
        if (resting ||
            (current.moveStrength == stillMoveStrength && current.moveAngle == stillMoveAngle)) {
            stillMillis += dtMillis;
            return;
        }
        stillMillis = 0;
        stillMoveAngle = current.moveAngle;
        stillMoveStrength = current.moveStrength;
    }
};

/// Account-scoped identity. Cold: read on join, on save, and when someone
/// types in chat.
struct PlayerAccount {
    std::string userId;
    /// What the nameplate says: the flower's typed name, or the account's.
    std::string username;
    net::ConnectionId connection = 0;
    bool admin = false;
    /// The ACCOUNT's name, which every flower wears over its head as
    /// "@name". Empty for a body no account plays (a bot).
    std::string handle;
};

/// The talent tree as the simulation sees it.
///
/// A copy of the account's tree rather than a pointer into the database: the
/// tick must not reach into storage, and a tree only changes when the player
/// buys a tier, at which point the owner writes this component too.
struct PlayerSkillTree {
    SkillSet skills;
};

/// The arena scoreboard. Only a flower fighting in the PVP ring carries one:
/// the score is the XP it has earned since it walked in, plus whatever a
/// flower it killed had built up (src/server/playerManager.ts:929,
/// src/server/playerState.ts:1354). It is what the arena leaderboard ranks.
struct ArenaScore {
    double score = 0;
};

struct PlayerProgress {
    double totalXp = 0;
    int level = 1;
    /// The star balance, as a double for the same reason `totalXp` is one: the
    /// reference keeps it in a JS number and the database stores it as a JSON
    /// number, so an int is a 32-bit cliff in the middle of a pipeline that is
    /// otherwise exact to 2^53. A code minted for more than 2.1 billion, or a
    /// shop price above it, used to wrap or trap on the cast rather than
    /// costing what it said. Integral in practice -- nothing awards a
    /// fraction of a star -- but never truncated on the way through.
    double stars = 0;
};

/// Player body presentation that is not implied by a generic entity state.
///
/// `faceFlags` holds persistent/special-case bits (dandelion, square eyes and
/// corruption); poison, attack, defend and death are layered on by snapshot
/// construction. `equipFlags` is recomputed from the loadout by PetalSystem.
/// `glitched` is transient and is ORed into renderFlags for the wire, matching
/// TypeScript's effectiveRenderFlags() rather than persisting an affliction.
struct PlayerVisuals {
    std::uint8_t faceFlags = FaceNone;
    std::uint16_t equipFlags = EquipNone;
    std::uint32_t renderFlags = PlayerRenderNone;
    /// A user-created skin worn on this body, by catalog id; empty for none.
    ///
    /// Replicated as the id rather than as its shapes: the whole catalog is
    /// broadcast to every client on authentication precisely so a wearer costs
    /// one short string, and so a republished skin changes on everyone's
    /// screen without anyone respawning. It is drawn in place of the default
    /// flower; the glitch bit in `renderFlags` composes over either.
    std::string equippedSkinId;
    bool glitched = false;
    /// Set by the Flower petal's 5% break outcome. Distinct from `glitched`:
    /// corruption turns the flower hostile to everyone rather than only
    /// marking it, which is why it rides faceFlags and not renderFlags.
    bool corrupted = false;
    Rarity equippedCorruption = Rarity::Common;
    bool corruptionNearby = false;
    // Check whether the player is corrupted.
    // Time O(1), space O(1).
    bool isCorrupted() const {
        return corrupted || equippedCorruption != Rarity::Common || corruptionNearby;
    }
    /// The first kCorruptionHarmlessMillis of a Flower petal's corruption: the
    /// flower, and everything credited to it, cannot damage another player,
    /// and its health bar is red. The flag is what everything asks, so no rule
    /// needs the clock; PetalSystem sets it and clears it when the time is out.
    bool corruptionHarmless = false;
    double corruptionHarmlessUntilMillis = 0;
    /// The tag of the guild this body's player is in, without its brackets;
    /// empty for none. Not account data copied on at spawn: the guild table is
    /// the authority, and GameServer::refreshGuildBodies re-reads it onto every
    /// playing body before each snapshot pass.
    std::string guildTag;
    /// The name style this body's player wears (shared/game/name_styles.h):
    /// 0 for the plain name, else 1 + the kAchievements index that paid it.
    /// Account data, copied on at spawn and whenever the player changes it.
    std::uint8_t nameStyle = 0;
    /// The mob a worn Disguise petal makes this flower look like, and the tier
    /// it is shown at; kNoDisguise while no disguise is up. Rolled once, from
    /// the band the flower stood in, and kept until the petal leaves the
    /// active bar (GameServer::serviceDisguises). That mob's kind does not seek
    /// the flower out (MobAiSystem::acquireTarget) -- below the petal's own
    /// tier only: see fools().
    static constexpr std::uint16_t kNoDisguise = 0xFFFF;
    std::uint16_t disguiseMob = kNoDisguise;
    Rarity disguiseRarity = Rarity::Common;
    /// The tier of the best Disguise petal on the active bar, kept up to date
    /// every tick, so upgrading the petal strengthens the disguise already up.
    Rarity disguisePetalRarity = Rarity::Common;
    // Check whether the player is disguised.
    // Time O(1), space O(1).
    bool disguised() const { return disguiseMob != kNoDisguise; }
    /// The highest tier a disguise can take in, whatever the petal's own: a
    /// super or above sees through every one (user's rule, 2026-12-10). Past
    /// ultra, a better petal buys a shorter reload instead (petals.json).
    static constexpr Rarity kTopFooledRarity = Rarity::Ultra;
    /// Whether a `mobRarity` mob is taken in by a `petalRarity` disguise of
    /// its kind: below the petal's own tier, and no higher than ultra.
    /// Get the fools tier.
    /// Time O(1), space O(1).
    static bool foolsTier(Rarity mobRarity, Rarity petalRarity) {
        return rarityIndex(mobRarity) < rarityIndex(petalRarity) &&
               rarityIndex(mobRarity) <= rarityIndex(kTopFooledRarity);
    }
    /// Whether a `mobRarity` mob of kind `mobIndex` is taken in: the disguise
    /// is of its kind and foolsTier. A mob of the petal's own tier or above,
    /// or above ultra, sees through it (user's rule, 2026-12-10).
    /// Check whether the disguise fools this viewer.
    /// Time O(1), space O(1).
    bool fools(std::uint16_t mobIndex, Rarity mobRarity) const {
        return disguised() && disguiseMob == mobIndex && foolsTier(mobRarity, disguisePetalRarity);
    }
};

/// Passive bonuses summed from equipped petals each tick.
///
/// Recomputed from scratch rather than applied incrementally on equip: an
/// incremental version has to unwind exactly what it applied, and a single
/// missed unwind is a permanent stat the player keeps forever.
struct PlayerModifiers {
    double maxHealthScale = 1.0;
    double speedScale = 1.0;
    /// The flower's BODY damage: equipped petal damage modifiers times the
    /// Damage talent on the gentle STAT curve (1.0 -> 1.9).
    double damageScale = 1.0;
    /// What a petal, a pollen puff, a radiation pulse or a projectile is
    /// multiplied by. A different quantity from `damageScale`: the reference
    /// puts petal output on the steep EFFECT curve (1.0 -> 4.8) and folds in
    /// NO petal damage modifier at all, so collapsing the two costs a fully
    /// talented ring roughly two and a half times its damage.
    double petalDamageScale = 1.0;
    /// What the poison this flower's petals leave -- ring contact and shots
    /// -- is multiplied by, per second: the Poison talent. Read at each hit,
    /// as petalDamageScale is, so a respec lands on the next one.
    double poisonScale = 1.0;
    /// Flat addition to the level's body damage, granted by a worn cutter.
    /// Published here rather than recomputed at each impact so that the
    /// level-up path can rebuild the same figure the petal pass wrote.
    double bodyDamageBonus = 0.0;
    double sizeScale = 1.0;
    double luck = 1.0;      ///< TypeScript's neutral luck value
    double magnetism = 0.0; ///< adds to pickup radius
    double aggroRadiusBonus = 0.0;
    /// What a mob's aggro range is multiplied by against this flower: the
    /// strongest worn poo times the strongest worn bulb; 1.0 is noticed as
    /// usual.
    double aggroRangeScale = 1.0;
    double petalAttractionRadius = 30.0; ///< base loose-petal attraction radius
    /// Extra attack reach, world units: the best attackRange on the bar.
    double attackRange = 0.0;
    double cameraZoom = 1.0;
    double passiveHealPerSecond = 0.0;
    /// Worn totems: what this flower heals per second on top of the above for
    /// each kill still inside its Duration (PetalSlotState::killHealStacks),
    /// summed over them and talent-scaled, and that Duration, the longest of
    /// them. Zero without one.
    double killHealPerSecond = 0.0;
    double killHealDurationMillis = 0.0;
    /// The mana pool the worn bar grants, summed over its slots, and what
    /// refills it per second. Published here for the same reason the heal is:
    /// the petal pass is the only thing that knows what is equipped, and the
    /// pool itself (ManaPool) is written from these two.
    double maxMana = 0.0;
    double passiveManaPerSecond = 0.0;
    double manaRestoreBonus = 0.0; ///< Magic Basil's harmonic bonus to mana recovery
    bool infiniteMana = false;     // Server-resolved Admin Orb equipped.
    /// Flat poison DPS absorbed. Multiple lotus petals use the strongest one,
    /// rather than stacking.
    double poisonArmor = 0.0;
    /// Chance, 0..1, that a direct hit on this flower misses. Several
    /// talismans are independent rolls -- 1 - (1-a)(1-b) -- so a stack of them
    /// closes on a sure dodge without ever reaching one.
    double evasion = 0.0;
    /// Fraction of each direct hit's health loss dealt back to an attacker of
    /// `damageReflectionRarity`, and the tier of the salt it came from; combat
    /// scales it by reflectionScale() for the attacker actually in front of
    /// it. Several salts use the strongest one -- gardn's "does not stack with
    /// itself" -- rather than summing toward a flower that cannot be hit.
    double damageReflection = 0.0;
    Rarity damageReflectionRarity = Rarity::Common;
    /// What one of root's armour stacks absorbs. Multiple roots use the
    /// strongest one rather than summing, as lotus does one line up: two
    /// roots are one bank of stacks, at the better petal's strength.
    double armorPerStack = 0.0;
    double spongeDamageDurationMillis = 0.0;
    /// Whether a sponge is worn in the active row at all -- broken body or not,
    /// which `spongeDamageDurationMillis` is not (that drops to zero while the
    /// body reloads). The moment this goes false with damage still stored, the
    /// sponge counts as destroyed and the pile is paid all at once.
    bool hasSponge = false;
    /// What the knockback this flower TAKES is multiplied by: 1 plus every
    /// worn rubber's figure. A mob's bounce and a duellist's shove both.
    double knockbackTakenScale = 1.0;
    /// The share of every heal past max health that becomes shield: the best
    /// worn amulet's figure. Zero without one.
    double overhealShield = 0.0;
    /// What every heal this flower receives is scaled up by, less one: every
    /// worn basil's Heal Bonus, stacked harmonically (best + second / 2 +
    /// third / 3 ...). Zero without one.
    double healBonus = 0.0;
    /// What a body collision -- a mob's, a mob ring seat's, a hostile NPC's --
    /// costs this flower, as a multiple of the hit: the best worn disc's
    /// 1 - resist (discs do not stack). 1 without one.
    double collisionDamageTakenScale = 1.0;
    /// A worn bandage: how long a killing blow leaves this flower Undead
    /// before it dies after all, and how long it then cannot be revived. The
    /// best bandage's figures (they do not stack); zero without one.
    double undeadMillis = 0.0;
    double unrevivableMillis = 0.0;
    /// What this flower's body hits for while it is Undead, as a multiple of
    /// its body damage: the bandage's 1 - reduction.
    double undeadBodyDamageScale = 1.0;
    /// A relic is worn: the damage this flower takes is split with the other
    /// wearers in its squad.
    bool sharesDamage = false;
    /// A cursor is worn, and the best tier among them: this flower's pets
    /// BELOW that tier walk to its pointer (MobAiSystem::steerPet).
    bool controlsPets = false;
    Rarity petControlRarity = Rarity::Common;
    /// Set only by server-resolved Admin speed equipment, never client input.
    bool adminSpeed = false;
};

/// What a player's replication is cut to. Which space the player is in is
/// Transform::realm; this only holds the view the client reports.
struct PlayerLocation {
    /// Viewport in world units, reported by the client, used to decide what to
    /// replicate. Clamped server-side -- a client claiming a 40000-unit
    /// viewport is asking to see the whole map.
    Vec2 viewport{kViewportWidth, kViewportHeight};
    /// Where the middle of that screen is, measured from the flower: zero
    /// until the camera locks at a side of the map (Terrain::cameraCentre).
    /// Rewritten every tick (GameServer::lockCameras); never from the wire.
    Vec2 viewOffset;
    /// Super, Eternal and Apex mobs this flower has damaged and the damage
    /// board has not picked up yet. Combat appends, GameServer::
    /// sendMobDamageBoard drains it into the session's own list.
    std::vector<Entity> damagedBoardMobs;
};

/// Progress toward a teleporter jump.
///
/// A pad has to be held, not crossed: the flower is sucked in from well beyond
/// the pad, has to stay on it for a full second, and is then locked out of
/// every pad -- suction included -- for five, so it does not bounce straight
/// back through the one it arrived on.
struct TeleporterState {
    /// Index into MapData's element list, or -1 when standing on no pad.
    int pad = -1;
    double enteredAtMillis = 0;
    double cooldownUntilMillis = 0;
    /// Set by a jump. Paired pads arrive ON their partner, and a flower left
    /// standing there must not be charging it -- idle on the pad it came out
    /// of and it would be thrown back the moment the cooldown ran out. The pad
    /// it lands on stays inert until it has stepped off; landing on no pad at
    /// all clears this on the next tick.
    bool arriving = false;
    /// Charging an open rift (GameServer::stepRiftPortal), which is no element
    /// of any map and so has no `pad` index to hold.
    bool chargingRift = false;
};

/// Per-(player, victim) throttle for the raindrop petal's aura.
///
/// A separate component from HitCooldowns even though the shape is identical:
/// the flower already carries one of those for its own body contact, on a
/// different clock, and the two must not share entries.
struct AuraCooldowns {
    HitCooldowns hits;
};

// ---------------------------------------------------------------------------
// Mobs
// ---------------------------------------------------------------------------

struct MobSpawnOptions {
    double sizeScale = 1.0;
    double speedScale = 1.0;
    bool invisible = false;
};

/// The one controlled Universal encounter and everything it summons. Only
/// `root == entity` owns an event reward; helpers and body segments never do.
/// These fields are server state, not client-selectable spawn options.
struct UniversalEvent {
    Entity root = NULL_ENTITY;
    /// Geometry already applied to this Universal body, never to its Apex helpers.
    std::uint8_t appliedPhase = 1;
};

/// Persistent state of the encounter's one root. Time is the server clock.
struct UniversalBoss {
    bool petalRingActivated = false;
    std::uint8_t phase = 1;
    double spawnedAtMillis = 0;
    double phaseStartedAtMillis = 0;
    bool announced = false;
    bool domainWavePending = false;
    Vec2 domainWavePosition;
    double domainWaveRadius = 0;
    /// Primary mobs of the current surrounding cohort. They orbit the boss;
    /// each lost guardian is replaced in its own position.
    std::vector<Entity> helpers;
    /// Includes their initial Apex body-chain segments, which may remain
    /// alive after a head dies; retired when that guardian is replaced.
    std::vector<Entity> helperCohort;
    double helperRetryAtMillis = 0;
    double helperOrbitAngle = 0;
    double helperOrbitAtMillis = 0;
    double laserCheckedAtMillis = 0;
};

/// A projectile remembers the phase in which it was fired. Reflections change
/// its side, so combat additionally checks that it is still a hostile attack.
struct UniversalAttack {
    Entity root = NULL_ENTITY;
    std::uint8_t phase = 1;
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

enum class AiKind : std::uint8_t {
    Passive = 0, ///< never attacks; flees when hurt
    Neutral,     ///< retaliates, but does not seek
    Hostile,     ///< seeks players within its range
    Sandstorm,   ///< drifts on its own heading, ignoring players
    Stationary,  ///< a nest or hole: never moves, spawns escorts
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
    /// Set while a pet is heading back to its owner. A sandstorm turns for
    /// home past kSandstormPetLeash and stops inside kSandstormPetHomeDistance;
    /// every other pet turns when it leaves its owner's screen and stops inside
    /// kPetHomeDistance. Stored for the gap between the two: a pet that only
    /// came back while it was past the line would hover on it.
    bool petReturning = false;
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

/// The whole state of one bee cruise, for a mover that is not a mob -- an NPC
/// -- and so carries none of the mob components the AI keeps it in. The step
/// itself is stepBeeCruise() in server/systems/mob_ai.h, the same one a bee's
/// idle drift runs.
struct BeeCruise {
    /// The base heading the weave swings about, and when it was last re-picked.
    double heading = 0;
    double headingPickedMillis = 0;
    /// The drift store: friction and the clamp are applied to it each step.
    Vec2 velocity;
    /// This cruiser's offset into the weave, so two are never in step.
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

/// A nest's queen (MobConfig::queenIndex): out at the nest's own tier, which
/// may be above ultra, and past the boss clock. She belongs to her nest, not
/// to her biome, so she neither spends nor holds that biome's eternal or apex
/// slot: noteStandingBosses and topBossTaken skip her, and the
/// one-per-biome cull leaves her standing.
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
    /// Hatched from an Egg petal. Egg wars: two players' egg pets that touch
    /// fight each other unless their flowers share a squad (SquadBadge).
    bool fromEgg = false;
};

/// Which squad a flower is in, for egg wars: a hash of the squad id, or 0 for
/// none. Kept up to date by the game server every tick.
struct SquadBadge {
    std::uint64_t squad = 0;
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

/// What makes an NpcTag entity an NPC: which mob it wears, and where it lives.
///
/// The mob config and tier are here rather than in a MobType because an NPC is
/// not a mob, and MobType is what several systems read to decide that
/// something IS one. Replicated carries the same two numbers to the client.
struct Npc {
    std::uint16_t configIndex = 0;
    Rarity rarity = Rarity::Common;
    NpcService service = NpcService::None;
    /// Where it was put down. An NPC has no Motion and nothing moves it, so
    /// this is also where it stands; it is kept apart from the Transform so
    /// that a respawn puts it back on its mark whatever the Transform says.
    Vec2 home;
    /// When its idle glance next moves on. Only read by an NPC that stands
    /// still, and only while no flower is inside kNpcWatchRange -- with one
    /// there, it looks at the nearest. One that cruises looks where it goes.
    double nextGlanceMillis = 0;
    double nextMarketGiftMillis = 0;
    /// Whether it cruises about its home the way a bee does, and on what
    /// thrust and under what ceiling (units a second): its mob's `bee_ai`,
    /// `speed` and `cruiseSpeed`, resolved at spawn through beeCruiseDrive().
    /// An NPC whose mob does not fly like a bee stands still -- a target dummy
    /// that wandered off would not be one.
    bool cruises = false;
    double speed = 0;
    double cruiseCeiling = 0;
    BeeCruise cruise;
    /// Its mob's `npc.still`: it neither cruises nor turns to watch anybody,
    /// facing east -- its drawing's own pose -- where it was put down.
    bool still = false;
    /// An assembler's one recipe: an index into its mob's `npc.recipes`,
    /// rolled when it is put down, as florr's assemblers each offer one.
    /// Replicated with the NPC, so the window shows the recipe this one
    /// makes. 0 for every other NPC.
    /// A recipe this one station is made to offer on top of its hourly one
    /// (assemblerRecipe) -- kNoAssemblerRecipe (0xFF) unless a test sets it.
    std::uint8_t recipe = 0xFF;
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

// ---------------------------------------------------------------------------
// Petals and projectiles
// ---------------------------------------------------------------------------

struct PetalInstance {
    /// Server-only Icosahedron flight state; positions use ordinary petal replication.
    struct Ricochet {
        bool enabled = false;
        bool active = false;
        bool returning = false;
        Entity target = NULL_ENTITY;
        std::array<Entity, 32> visited{};
        std::uint8_t maxHits = 4;
        double arrivedAtMillis = 0;
        double targetDeadlineMillis = 0;
        // Only while travelling to a valid second mob; no distance leash.
        // Ends on the second hit, loss of valid targets, or return.
        bool protectSecondHit = false;
        std::uint8_t hits = 0;
        double deadlineMillis = 0;
        double readyAtMillis = 0;
        // Suppress contact only on the return tick, not throughout the chain
        // cooldown: on the ring this is still a normal damage-dealing petal.
        double returnedAtMillis = -1;

        // Check the visited mob.
        // Time O(hits), space O(1).
        bool visitedMob(Entity mob) const {
            for (std::uint8_t i = 0; i < hits; ++i) {
                if (visited[i] == mob) return true;
            }
            return false;
        }
        // Check the allows hit.
        // Time O(hits), space O(1).
        bool allowsHit(Entity victim, double nowMillis) const {
            return !enabled || (!active && nowMillis > returnedAtMillis) ||
                   (active && !returning && target == victim && !visitedMob(victim));
        }
        // Build the landed.
        // Time O(hits), space O(1).
        void landed(Entity victim, double nowMillis) {
            if (!enabled || returning || nowMillis < readyAtMillis || visitedMob(victim)) return;
            if (!active) {
                active = true;
                hits = 0;
                deadlineMillis = nowMillis + 2000.0;
            }
            if (hits < visited.size()) visited[hits++] = victim;
            if (hits >= 2) protectSecondHit = false;
            target = NULL_ENTITY;
            deadlineMillis = nowMillis + 2000.0;
            arrivedAtMillis = 0;
            targetDeadlineMillis = 0;
            if (hits >= std::clamp<int>(maxHits, 2, static_cast<int>(visited.size()))) {
                returning = true;
                deadlineMillis = nowMillis + 1000.0;
            }
        }
    } ricochet;
    Entity owner = NULL_ENTITY;
    /// The player a mob's ledger enters this petal's damage under, when that is
    /// not `owner`: the wearer of the Champion's Crown that LENT it (see
    /// petalLendsBasic). NULL_ENTITY on every petal a flower equipped itself.
    /// Nothing else follows it -- the petal fights on its owner's side and
    /// orbits its owner's ring.
    Entity creditTo = NULL_ENTITY;
    std::uint16_t configIndex = 0;
    Rarity rarity = Rarity::Common;
    std::uint8_t slot = 0;
    /// Index within a clumped slot, used to fan the cluster out around its
    /// shared ring position.
    std::uint8_t subIndex = 0;
    std::uint8_t subCount = 1;
    /// This petal was just fired as a shot: it leaves the ring by BECOMING the
    /// shot, so it goes without a death -- no Killed cue, so the client does
    /// not fade a copy of it out on the ring while the shot flies off.
    bool launched = false;
    /// The direction this INSTANCE faces, refreshed by the ring step. It is the
    /// slot's bearing for a lone petal, and the outward sub-bearing that places
    /// the grain inside its cluster for a clumped one -- so a clump of four
    /// peas faces four ways. `Transform::angle` stays the slot bearing because
    /// that is what the clump is placed against; anything a grain LAUNCHES goes
    /// down this instead. It is also the angle the petal is REPLICATED at, so
    /// the client can turn a grain in towards its clump's centre.
    double facingAngle = 0;
    /// Projectile firing has its own attack-gated clock. Keeping it separate
    /// means an idle ring does not spend a shot cooldown, and an aura on the
    /// same petal cannot delay its projectile.
    double nextProjectileMillis = 0;
    double spawnedAtMillis = 0;
    /// Domino/Card's roll for this reload. Applied before ordinary talents.
    double gamblingDamageScale = 1.0;
    bool homing = false;
    /// The flower a homing heal is flying to when it is not its own: a rose
    /// whose flower is already full gives its burst to a hurt flower nearby.
    /// NULL_ENTITY: home, the flower that wears it.
    Entity homingTo = NULL_ENTITY;
    /// When the dive home began, so a burst that cannot reach the flower is
    /// still delivered. Zero whenever `homing` is false.
    ///
    /// The petal is spent on contact, and contact is not guaranteed: the glide
    /// home trails a sprinting flower rather than catching it, and a wall the
    /// petal is pushed back out of can hold it off for as long as the flower
    /// stands behind it. Either way the burst would be left undelivered and
    /// the slot would never reload -- the rose simply stops working. The dive
    /// is given a window to land in and pays out regardless once it lapses.
    double homingSinceMillis = 0;
    /// Next time this petal may heal, emit a field, or maintain summons.
    double nextActionMillis = 0;

    /// Ring physics. The petal is carried toward its orbit point by gardn's
    /// step (kPetalFriction) rather than pinned to it, so `Transform::position`
    /// is the integrated position and this is the velocity carrying it there,
    /// in units per second.
    Vec2 ringVelocity;
    /// While this has not passed the petal eases toward its target with a
    /// first-order approach instead of the step: a pearl flying home from the
    /// ground, and the ring changing hands to or from a moon.
    double glideUntilMillis = 0;
    /// The mob this petal is orbiting, or NULL_ENTITY.
    Entity attractedTo = NULL_ENTITY;
    /// Where on that mob's edge it is headed: the bearing from the mob's
    /// centre, turning with the ring.
    double attractedBearing = 0;

    /// A pearl that has left the ring: shot out onto the ground, where it
    /// stays -- leashed to its flower -- for as long as the ring is extended,
    /// and returns to its orbit point when the ring draws back in. Only the
    /// pearl ever sets it.
    bool thrown = false;
    /// How fast a thrown petal is still sliding, in the world frame. Kept apart
    /// from `ringVelocity`, which the spring owns and would otherwise hand a
    /// recalled pearl a slide it never had.
    Vec2 flightVelocity;

    /// Hits aimed at this petal's FLOWER land on this petal first, up to what
    /// it has left, and only the overflow reaches the flower. Cotton's, and set
    /// at spawn so the damage path -- which has no registry to ask -- can find
    /// the flower's cotton by walking its ring.
    bool soaksOwnerDamage = false;
    /// The same, for LIGHTNING aimed at the flower and nothing else. Rubber's.
    bool soaksOwnerLightning = false;
    /// A hit on this petal's FLOWER spends one of `charges` to land at
    /// kNazarHitScale. A nazar's, set at spawn for the reason soaksOwnerDamage
    /// is.
    bool wardsOwnerHits = false;
    /// PetalConfig::ignoresMobs, set at spawn for the same reason: canDamage,
    /// which refuses every pair of this petal and a mob's doing, has no
    /// registry to ask.
    bool ignoresMobs = false;

    /// A compass's quarry: the mob its needle points at, and when it next
    /// looks for a better one. NULL_ENTITY between finds, and on every other
    /// petal.
    Entity compassTarget = NULL_ENTITY;
    double compassScanAtMillis = 0;
    /// A glitch compass with no Square to find points at a place instead:
    /// the centre of the luckiest band in its realm.
    Vec2 compassPoint{};
    bool compassAimsAtPoint = false;
    /// The needle's free spin while there is nothing to point at: its angle,
    /// its rate in rad/s, when the rate is next redrawn, and the last tick it
    /// turned (so a spin picks up from wherever the needle last pointed).
    double compassSpin = 0;
    double compassSpinRate = 0;
    double compassSpinTurnAtMillis = 0;
    double compassSpinLastMillis = 0;
    bool compassSpinning = false;

    /// Set once this petal has run a behaviour that waits for its first mob
    /// contact -- lightning's strike, a bomb's detonation, the flower petal
    /// cracking open. Without it the behaviour fires on every overlapping tick
    /// instead of once per life.
    bool collisionFired = false;

    /// Shots left on a petal that is spent by BEING USED rather than by being
    /// killed: the battery's three discharges, a nazar's three warded hits.
    /// Zero on every other petal, and zero for the one tick a spent one spends
    /// waiting to be reaped.
    ///
    /// Per instance rather than per slot because the charges belong to the
    /// petal that is carrying them: the count comes back full with the petal a
    /// reload hands over, and a second battery in another slot has its own.
    std::uint8_t charges = 0;
    /// Next time a charge may be spent. Not nextActionMillis: that gate is the
    /// action pass's, driven by a timer, and a charge is armed by a collision
    /// the flower walks into -- a battery declares no timed action and never
    /// reaches that gate at all.
    double nextChargeMillis = 0;
    /// The capacitor's contact clock: how long this petal has spent against a
    /// mob since it last discharged. Its shock is one point per millisecond of
    /// this, capped, and is let go when the contact ends. Zero on every other
    /// petal.
    double contactMillis = 0;

    /// Set on a petal a MIMIC fielded: it is the petal to the mimic's left at
    /// the mimic's tier, but it pays the reload of `reloadRarity` -- the left
    /// slot's tier -- wherever a reload is read off the instance (its rate of
    /// fire, a spent shot, a pet's hatch cycle). See resolveEquippedPetal.
    bool mimicked = false;
    Rarity reloadRarity = Rarity::Common;
    /// The ladders its stats are read on: its flower's when it was fielded
    /// (Loadout::scaling), the Rift's in the Custom mode.
    StatScaling scaling = StatScaling::Normal;
};

/// A petal that is a body on the ground rather than a place on the ring --
/// wax. See petalIsLooseBody() in config.h for what that buys.
///
/// A tag on the petal, beside PetalInstance, so that the movement pass can
/// find the solid ones without a registry and the combat pass can let a mob's
/// bite through to them. It is fixed for the entity's life: a petal is loose
/// from the moment it spawns until it is destroyed.
struct LoosePetal {};

/// The loose petal its flower's ring is laid out around -- the moon. See
/// petalAnchorsRing() in config.h.
///
/// A tag rather than a registry lookup for LoosePetal's reason: the ring pass
/// finds its centre among the flower's spawned petals without a config read,
/// and so does the bubble that throws it. A ring anchor also carries a Motion,
/// which no other petal has: a bubble pop is momentum, and the movement pass
/// spends it the way it spends a flower's (MovementSystem::coastRingAnchors).
struct RingAnchor {};

struct Projectile {
    Entity owner = NULL_ENTITY;
    /// The player credited with any kill, which is not the owner when the
    /// shooter was a pet.
    Entity creditTo = NULL_ENTITY;
    double damage = 0;
    double remainingDistance = 0;
    std::uint16_t petalConfigIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
    /// The loadout slot of the petal that fired it, kLoadoutSlots for a shot
    /// no ring fired. What a summoning shot files its summon under, so taking
    /// the petal off recalls what its shots brought in.
    std::uint8_t slot = kLoadoutSlots;
    /// Homing cone and range, both zero for a dumb projectile.
    double seekRange = 0;
    double seekCone = 0;
    /// A WEAVING shot: it is carried `waveAmplitude` units to either side of
    /// the bearing it was launched on, `waveFrequency` times a second. Zero
    /// amplitude is a straight shot, which is nearly all of them.
    ///
    /// The phase lives here rather than being derived from the shot's age
    /// because the age is not a thing the movement pass has: `remainingDistance`
    /// is a budget that a slowed or blocked shot spends unevenly, and a weave
    /// driven off it would stall whenever the shot did.
    double waveAmplitude = 0;
    double waveFrequency = 0;
    double wavePhase = 0;
    /// Where the shot stood when this tick's movement began -- the tail of the
    /// segment it just flew. Combat tests that SEGMENT against a victim rather
    /// than the endpoint alone, because a fast shot covers more ground in a
    /// tick than its own hit reach is wide: an endpoint
    /// test would let it step over a flower from one side to the other without
    /// ever overlapping it. Seeded to the spawn position so the shot's first
    /// tick tests a degenerate segment rather than a line from the origin.
    Vec2 lastPosition{};
    /// Actual velocity of the last flight step, including a wasp's sideways
    /// weave. Server-only: a complete reflection reverses the arriving path,
    /// not merely the launch axis stored in Motion. Zero before the first step.
    Vec2 lastStepVelocity{};
    /// A wall changed Motion after that step. Contact before the next move
    /// sees the outgoing bounce; a swept hit earlier on the step does not.
    bool lastStepBounced = false;
    /// Fired by a glitch-family mob: touching this shot leaves the flower
    /// glitched. Stamped at spawn from the shooter's config, as the reference
    /// stamps `sourceType`, so a shot still infects after its shooter is gone
    /// and never asks a recycled entity id what it was.
    bool glitchInfecting = false;
    /// The shot is turned back by walls, mirror-fashion, where every other
    /// shot flies over them. A carrot's. The map edge turns it too.
    bool bouncesOffWalls = false;
};

struct Lifetime {
    double remainingSeconds = 0;
};

// ---------------------------------------------------------------------------
// Drops and ground effects
// ---------------------------------------------------------------------------

/// One claim on a drop: a body, and the CONNECTION that owned it.
///
/// Keyed by the owner and not only by the body because a flower is DESTROYED
/// AND REBUILT on every death. A reservation held against the corpse is one
/// its owner can never collect: they respawn as a new entity, walk back to
/// the item their squad just earned, and stand on it. The reference keys its
/// recipients by account for the same reason.
///
/// The connection rather than the account id: it is four bytes instead of a
/// string on every drop in the world, it is stable across a death, and the
/// one thing it does not survive -- a reconnect -- is a new session, which
/// already forfeits everything else the old body was owed. Zero means nobody
/// owns it (a bot, a harness), and then the body is the whole of the claim.
struct LootClaim {
    Entity body = NULL_ENTITY;
    net::ConnectionId owner = 0;

    // Get the loot claim.
    // Time O(1), space O(1).
    LootClaim() = default;
    // Implicit on purpose: every caller that reserved a drop for a list of
    // bodies still reads as one.
    // Initialize the loot claim.
    // Time O(1), space O(1).
    LootClaim(Entity claimant) : body(claimant) {} // NOLINT(google-explicit-constructor)
    // Initialize the loot claim.
    // Time O(1), space O(1).
    LootClaim(Entity claimant, net::ConnectionId connection) : body(claimant), owner(connection) {}

    // Check for a matching loot claim.
    // Time O(1), space O(1).
    bool matches(Entity claimant, net::ConnectionId connection) const {
        if (owner != 0 && connection != 0) return owner == connection;
        return body == claimant;
    }
};

// Check whether the reward has been claimed.
// Time O(claims), space O(1).
inline bool claimed(const std::vector<LootClaim>& claims, Entity body, net::ConnectionId owner) {
    for (const LootClaim& claim : claims) {
        if (claim.matches(body, owner)) return true;
    }
    return false;
}

struct DropItem {
    std::uint16_t configIndex = 0;
    Rarity rarity = Rarity::Common;
    /// Only these players may pick it up. Each eligible player receives one
    /// copy; the world entity remains for the others until all have collected.
    std::vector<LootClaim> eligible;
    std::vector<LootClaim> pickedUpBy;
    /// One copy in all, to whoever reaches it first, rather than one per
    /// eligible player (or one per player, with nobody eligible). Hel's
    /// sacrifice, which is one petal on the ground for the whole server.
    bool singleCopy = false;
    /// Bots walk past it: a petal the whole server is racing for is not a
    /// bot's to take.
    bool humansOnly = false;
    /// When a magnet may start pulling it in, on the loot clock: half a
    /// second after it lands (kMagnetPickupDelayMillis), so a kill's loot is seen on
    /// the ground before a magnet takes it. Until then only a flower's own
    /// reach -- walking over it -- picks it up.
    double magnetReadyAtMillis = 0.0;
    /// Rolled off an Eternal or Apex (or a Universal event): the farming
    /// boost does not multiply it.
    bool fromBoss = false;
    /// Where the wall push last left it (LootSystem::maintainDrops), so a
    /// drop that has not moved since -- nearly all of them, nearly always --
    /// is not resolved against the terrain again every tick.
    bool settled = false;
    Vec2 settledAt;
};

/// `Sacrifice` is not a field at all -- nothing reads a GroundEffect for it --
/// but it rides the Effect wire kind with the others: see SacrificeRitual.
enum class GroundEffectKind : std::uint8_t {
    Poison = 0,
    Web = 1,
    Radiation = 2,
    Sacrifice = 3,
    /// What is left of a tomb once it is broken open: see MobRemains.
    OpenTomb = 4,
};

/// What is left lying where a mob with `remains_ms` died -- florr's opened
/// tomb, its lid gone and its insides dark. Nothing touches it and it
/// touches nothing: streamed as an Effect of kind OpenTomb at `radius` (the
/// dead mob's DRAWN radius) and its last facing, until its Lifetime runs out.
struct MobRemains {
    double radius = 0;
};

/// A sacrifice being answered: the ritual laid where a flower died wearing one.
///
/// Streamed as an Effect of kind Sacrifice at `radius`, turned to a random
/// angle. The client draws a grey star of that radius -- five times the
/// mob's -- that turns everything under it grey but flowers, petals and the
/// summoned mob itself (net::SpawnSacrificed), and over it a pentagram in
/// legendary red the size of the mob, traced over kSacrificeRitualMillis. When
/// the tracing is done the server summons the mob at the centre, and the
/// ritual stands until that mob is dead.
struct SacrificeRitual {
    std::uint16_t mobIndex = 0;
    Rarity rarity = Rarity::Common;
    double summonAtMillis = 0;
    /// The grey star's: kSacrificeRitualRadiusScale times the summoned mob's
    /// radius, the nominal one until it stands, then its body's.
    double radius = 0;
    /// The mob, once summoned. NULL_ENTITY while the pentagram is being drawn.
    Entity mob = NULL_ENTITY;
    /// Who spent it, for the notices: their connection, or 0.
    std::uint32_t ownerConnection = 0;
};

/// How long the pentagram takes to draw before the mob is summoned.
inline constexpr double kSacrificeRitualMillis = 5000.0;
/// The grey star's radius over the summoned mob's. The red pentagram is the
/// mob's own size: the star's radius over this.
inline constexpr double kSacrificeRitualRadiusScale = 5.0;
/// The grey star's inner corners over its points: where a pentagram's lines
/// cross, the golden-ratio inset 1 / phi^2.
inline constexpr double kSacrificeStarInner = 0.38196601125;

/// Whether `point` lies inside the grey star of a ritual at `centre`, turned
/// to `facing` (point 0 along it) with its points at `radius` -- the shape the
/// client fills, not its circle. The star is drawn round its centre, so the
/// point is inside exactly when it is on the centre's side of the one edge
/// whose wedge it falls in.
/// Check the inside sacrifice star.
/// Time O(1), space O(1).
inline bool insideSacrificeStar(Vec2 centre, double facing, double radius, Vec2 point) {
    const Vec2 offset = point - centre;
    if (!(offset.lengthSq() <= radius * radius)) return false;
    constexpr double kStep = kTau / 10.0;
    double along = std::fmod(offset.angle() - facing, kTau);
    if (along < 0.0) along += kTau;
    const int corner = std::min(9, static_cast<int>(along / kStep));
    // Look up the entry at these coordinates.
    // Callback time O(1), space O(1).
    const auto at = [&](int k) {
        return Vec2::fromAngle(facing + k * kStep, k % 2 == 0 ? radius : radius * kSacrificeStarInner);
    };
    const Vec2 a = at(corner);
    const Vec2 edge = at(corner + 1) - a;
    // Get the cross.
    // Callback time O(1), space O(1).
    const auto cross = [&](Vec2 v) { return edge.x * v.y - edge.y * v.x; };
    return cross(offset - a) * cross(-a) >= 0.0;
}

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
};

/// Marks a one-tick damage field as a LIGHTNING strike's, so the hit it
/// resolves is reported in the strike's own cyan rather than as an ordinary
/// petal hit.
///
/// A tag beside the effect rather than a fourth GroundEffectKind: the kind
/// decides how a field is drawn, how wide it reaches for its victim and which
/// side of the rim counts as inside, and a strike wants every one of those to
/// stay exactly what the burst already had. All it wants is a different colour
/// on the number.
///
/// `glitch` is a glitch form's strike (glitch_lightning): each victim's hit is
/// rolled as a glitch petal's is and reported green instead of cyan.
struct LightningBurst {
    bool glitch = false;
    /// The only victims this strike may land on, picked when it was thrown
    /// (the plain lightning petal's tier + 2 nearest). Empty is the uncapped
    /// strike: everything the field's reach covers, as before.
    std::vector<Entity> targets;
};

struct GroundEffect {
    GroundEffectKind kind = GroundEffectKind::Poison;
    Entity owner = NULL_ENTITY;
    double radius = 0;
    double damagePerSecond = 0;
    double slowFactor = 1.0;
    Rarity rarity = Rarity::Common;
    /// A field with an interval deals one discrete hit per victim on that
    /// cadence; pollen sets it to its whole lifetime, so once each. A uranium
    /// cloud deals it once, the tick it is laid, scaled down with each
    /// victim's distance from the petal, and then zeroes it (see
    /// CombatSystem::tickGroundEffects).
    double damagePerHit = 0;
    double damageIntervalMillis = 0;
    /// The slow lands on flowers too. Set on the web a MOB lays (gardn's
    /// alloc_web), whose whole job is to catch the flower chasing through it;
    /// a Web petal's field keeps the reference's rule and slows mobs only.
    bool slowsFlowers = false;
    /// How long the bite a uranium cloud puts on its wearer lasts. See
    /// RadiationSpec.
    double poisonDurationMillis = 0;
    /// Uranium poisons its wearer as well: `owner` at this rate, for
    /// poisonDurationMillis, every tick the field stands, anywhere in its realm.
    double ownerPoisonPerSecond = 0;
    /// What a dropped pollen has left to take: every mob it bites hits it
    /// back for its own damage, as any petal pays to land a hit, and the puff
    /// is gone once this runs out. Zero for a field nothing can break -- a
    /// web, a uranium cloud, a bumble bee's trail.
    double health = 0;
    ElementalHit elemental;
    /// An instant area hit standing in as a field (PetalSystem::emitDamageBurst
    /// -- a lightning strike, a battery's discharge, a blast, a raindrop
    /// pulse): resolved on exactly one field pass, the first, and then gone.
    /// Not a Lifetime, which is paid in the tick's dt: once a slow server's
    /// smoothed step passed the 1.5 ticks such a burst was given, it expired
    /// before the pass that should have landed it, and a strike did nothing.
    bool oneShot = false;
};

/// The share of a uranium pulse that lands `gap` from the petal in a cloud of
/// `radius`: all of it on the petal and none at the rim, with most of it
/// close in -- (1 - gap/radius)^3, so a quarter of the way out takes 42% and
/// half way out an eighth. The server scales the pulse's damage by it and
/// the client draws the cloud's glow on it, so what you see is what lands.
/// Get the radiation strength.
/// Time O(1), space O(1).
inline double radiationStrength(double gap, double radius) {
    if (!(radius > 0.0)) return 0.0;
    const double left = std::fmin(1.0, std::fmax(0.0, 1.0 - gap / radius));
    return left * left * left;
}

/// When a web-laying mob lays its next web. See WebSpec.
///
/// Its own component for the reason LightningClock is: added the first time
/// the mob thinks, so a world of mobs that lay nothing carries no column.
struct WebClock {
    double nextMillis = 0;
};

/// When a mob with a `dropProjectile` drops its next one. See
/// DropProjectileSpec; its own component for the reason WebClock is.
struct DropClock {
    double nextMillis = 0;
};

/// A Trial Grounds enemy. Its only payout is the controlled floor reward.
struct TrialMob {};

/// The rotating Trial Grounds blessing attached to its participant.
struct TrialBuff {
    std::uint8_t kind = 0;
    double projectileCritReadyAtMillis = 0.0;
};

// ---------------------------------------------------------------------------
// Networking
// ---------------------------------------------------------------------------

/// A stable id for an entity on the wire.
///
/// Distinct from Entity: an Entity handle encodes a slot that gets recycled,
/// and a client that missed a removal would otherwise apply an update meant
/// for a new entity to the corpse of the old one. Net ids are never reused
/// within a session.
struct NetId {
    std::uint32_t value = 0;
};

/// What the client needs in order to draw this entity, and what changed.
struct Replicated {
    net::EntityKind kind = net::EntityKind::Mob;
    std::uint8_t state = 0;      ///< net::EntityState bits, rebuilt each tick
    std::uint16_t typeIndex = 0; ///< index into the mob or petal config table
    Rarity rarity = Rarity::Common;
    std::uint8_t spawnFlags = 0;
};

} // namespace flix

// Component registration. Global scope, once per type.
FLIX_COMPONENT(flix::PlayerTag);
FLIX_COMPONENT(flix::MobTag);
FLIX_COMPONENT(flix::PetalTag);
FLIX_COMPONENT(flix::ProjectileTag);
FLIX_COMPONENT(flix::DropTag);
FLIX_COMPONENT(flix::GroundEffectTag);
FLIX_COMPONENT(flix::NpcTag);
FLIX_COMPONENT(flix::Npc);
FLIX_COMPONENT(flix::Dead);
FLIX_COMPONENT(flix::Transform);
FLIX_COMPONENT(flix::Motion);
FLIX_COMPONENT(flix::Body);
FLIX_COMPONENT(flix::Knockback);
FLIX_COMPONENT(flix::Faction);
FLIX_COMPONENT(flix::Health);
FLIX_COMPONENT(flix::Armor);
FLIX_COMPONENT(flix::Evasion);
FLIX_COMPONENT(flix::ArmorStackState);
FLIX_COMPONENT(flix::ContactDamage);
FLIX_COMPONENT(flix::HitCooldowns);
FLIX_COMPONENT(flix::Afflictions);
FLIX_COMPONENT(flix::ShieldState);
FLIX_COMPONENT(flix::ManaPool);
FLIX_COMPONENT(flix::SpongeDamageState);
FLIX_COMPONENT(flix::SecondChance);
FLIX_COMPONENT(flix::Undead);
FLIX_COMPONENT(flix::Unrevivable);
FLIX_COMPONENT(flix::RisesUndead);
FLIX_COMPONENT(flix::Bounty);
FLIX_COMPONENT(flix::Loadout);
FLIX_COMPONENT(flix::PetalRing);
FLIX_COMPONENT(flix::PlayerInput);
FLIX_COMPONENT(flix::PlayerAccount);
FLIX_COMPONENT(flix::PlayerSkillTree);
FLIX_COMPONENT(flix::PlayerProgress);
FLIX_COMPONENT(flix::ArenaScore);
FLIX_COMPONENT(flix::PlayerVisuals);
FLIX_COMPONENT(flix::PlayerModifiers);
FLIX_COMPONENT(flix::PlayerLocation);
FLIX_COMPONENT(flix::TeleporterState);
FLIX_COMPONENT(flix::AuraCooldowns);
FLIX_COMPONENT(flix::MobType);
FLIX_COMPONENT(flix::UniversalEvent);
FLIX_COMPONENT(flix::UniversalBoss);
FLIX_COMPONENT(flix::UniversalAttack);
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
FLIX_COMPONENT(flix::SquadBadge);
FLIX_COMPONENT(flix::PetBrood);
FLIX_COMPONENT(flix::BodySegment);
FLIX_COMPONENT(flix::Spawner);
FLIX_COMPONENT(flix::MobWandRing);
FLIX_COMPONENT(flix::WandSummon);
FLIX_COMPONENT(flix::MobPetalRing);
FLIX_COMPONENT(flix::MobRingPetal);
FLIX_COMPONENT(flix::PetalInstance);
FLIX_COMPONENT(flix::LoosePetal);
FLIX_COMPONENT(flix::RingAnchor);
FLIX_COMPONENT(flix::Projectile);
FLIX_COMPONENT(flix::Lifetime);
FLIX_COMPONENT(flix::DropItem);
FLIX_COMPONENT(flix::SacrificeRitual);
FLIX_COMPONENT(flix::MobRemains);
FLIX_COMPONENT(flix::GroundEffect);
FLIX_COMPONENT(flix::LightningBurst);
FLIX_COMPONENT(flix::LightningClock);
FLIX_COMPONENT(flix::WebClock);
FLIX_COMPONENT(flix::DropClock);
FLIX_COMPONENT(flix::TrialMob);
FLIX_COMPONENT(flix::TrialBuff);
FLIX_COMPONENT(flix::ElementalStatus);
FLIX_COMPONENT(flix::NetId);
FLIX_COMPONENT(flix::Replicated);

namespace flix {

/// Whether `e` is still a standing body: in the world, not yet marked Dead
/// for the reaper, and -- if it has a pool at all -- with health left in it.
/// The one answer to "is this still somebody", which a mob asks of its
/// target, a nest of whoever last hit it, a dungeon of its brood, the petal
/// pass of each flower and the splitter of both halves. Below the
/// registrations, because it names Dead and Health to the World.
/// Check the player's standing.
/// Time O(1), space O(1).
inline bool isStanding(const World& world, Entity e) {
    if (!world.isAlive(e) || world.has<Dead>(e)) return false;
    const Health* health = world.tryGet<Health>(e);
    return health == nullptr || health->alive();
}

/// Whether `e` belongs to a Trial Grounds chamber: tagged as one of its
/// mobs, or simply standing in a trial realm. The realm half is what catches
/// what a chamber mob makes of itself -- a pharaoh beetle's summons, a
/// divider's pieces -- which never went through spawnTrialWave. Nothing in a
/// trial pays out loot, XP or kills; only the floor reward does.
/// Check whether the player is in the trial grounds.
/// Time O(1), space O(1).
inline bool inTrialGrounds(const World& world, Entity e) {
    if (world.has<TrialMob>(e)) return true;
    const Transform* at = world.tryGet<Transform>(e);
    return at != nullptr && isTrialRealm(at->realm);
}

} // namespace flix
