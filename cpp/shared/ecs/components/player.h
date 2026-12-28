#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "shared/core/types.h"
#include "shared/ecs/component.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/entity.h"
#include "shared/game/constants.h"
#include "shared/game/player_flags.h"
#include "shared/game/rarity.h"
#include "shared/game/realm.h"
#include "shared/game/skills.h"
#include "shared/net/protocol.h"

namespace flix {

struct PlayerTag {};

struct PlayerInput {
    net::InputFrame current;
    // Server-only state. Not read from InputFrame or replicated to clients.
    double petalSpinFraction = 1.0; ///< /rot-speed setting within the base speed range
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

    /// Steering moves here from `other`, a half of the same person's flower: the
    /// controls held and the AFK clock come along, so a switch is no movement.
    /// Take over the controls.
    /// Time O(1), space O(1).
    void takeOver(const PlayerInput& other) {
        current.moveAngle = other.current.moveAngle;
        current.moveStrength = other.current.moveStrength;
        stillMillis = other.stillMillis;
        stillMoveAngle = other.stillMoveAngle;
        stillMoveStrength = other.stillMoveStrength;
    }

    /// The half nobody is steering is still for as long as its person is.
    /// Share the AFK clock.
    /// Time O(1), space O(1).
    void restWith(const PlayerInput& steered) {
        stillMillis = steered.stillMillis;
        stillMoveStrength = 0;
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
    /// Stardust keeps adding speed beyond the usual movement limit.
    bool hasStardust = false;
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

/// Which squad a flower is in, for egg wars: a hash of the squad id, or 0 for
/// none. Kept up to date by the game server every tick.
struct SquadBadge {
    std::uint64_t squad = 0;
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

/// Per-(player, victim) throttle for the raindrop petal's aura.
///
/// A separate component from HitCooldowns even though the shape is identical:
/// the flower already carries one of those for its own body contact, on a
/// different clock, and the two must not share entries.
struct AuraCooldowns {
    HitCooldowns hits;
};

/// The rotating Trial Grounds blessing attached to its participant.
struct TrialBuff {
    std::uint8_t kind = 0;
    double projectileCritReadyAtMillis = 0.0;
};

} // namespace flix

FLIX_COMPONENT(flix::PlayerTag);
FLIX_COMPONENT(flix::PlayerInput);
FLIX_COMPONENT(flix::PlayerAccount);
FLIX_COMPONENT(flix::PlayerSkillTree);
FLIX_COMPONENT(flix::ArenaScore);
FLIX_COMPONENT(flix::PlayerProgress);
FLIX_COMPONENT(flix::PlayerVisuals);
FLIX_COMPONENT(flix::PlayerModifiers);
FLIX_COMPONENT(flix::PlayerLocation);
FLIX_COMPONENT(flix::SquadBadge);
FLIX_COMPONENT(flix::SecondChance);
FLIX_COMPONENT(flix::Unrevivable);
FLIX_COMPONENT(flix::ShieldState);
FLIX_COMPONENT(flix::ManaPool);
FLIX_COMPONENT(flix::ArmorStackState);
FLIX_COMPONENT(flix::SpongeDamageState);
FLIX_COMPONENT(flix::AuraCooldowns);
FLIX_COMPONENT(flix::TrialBuff);
