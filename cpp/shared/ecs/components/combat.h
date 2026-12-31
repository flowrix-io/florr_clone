#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "shared/core/types.h"
#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"
#include "shared/game/constants.h"
#include "shared/game/elements.h"

namespace flix {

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

/// Mob dodge chance, 0..1, set at spawn. Only poison and lightning bypass it.
///
/// A flower's chance is not here: it moves with the loadout, and lives on
/// PlayerModifiers::evasion with the rest of what the petal pass folds.
struct Evasion {
    double chance = 0;
    /// Poker Chip dodges only direct hits, glitch hits and contact recoil.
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
    /// "/mod invis": a moderator walking the map unseen. Everything a burrow
    /// does (CombatSystem::burrowed: no mob targets it or touches it, nothing
    /// it owns deals or takes damage, the ring is put away) for as long as it
    /// is on, plus double speed, and the flower is streamed only to staff.
    /// Copied onto the body from Session::modInvisible before every snapshot
    /// pass (GameServer::applyModInvisible), so a respawn keeps it.
    bool modInvisible = false;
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

} // namespace flix

FLIX_COMPONENT(flix::Faction);
FLIX_COMPONENT(flix::Health);
FLIX_COMPONENT(flix::Armor);
FLIX_COMPONENT(flix::Evasion);
FLIX_COMPONENT(flix::ContactDamage);
FLIX_COMPONENT(flix::HitCooldowns);
FLIX_COMPONENT(flix::ElementalStatus);
FLIX_COMPONENT(flix::Afflictions);
FLIX_COMPONENT(flix::Undead);
