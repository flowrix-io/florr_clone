#pragma once
// The client and server assign indices in sorted key order and verify
// their content hashes before play. Resolve references, colours and AI
// names while loading so each tick can read ready-to-use values.
//
// Map and item files can contain missing fields, unexpected units and
// non-finite numbers. Keep warnings useful to the author and substitute
// safe defaults before a value reaches the simulation.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <unordered_map>
#include <vector>

#include "shared/game/elements.h"

#include "shared/core/json.h"
#include "shared/core/types.h"
#include "shared/ecs/components/loadout.h"
#include "shared/game/constants.h"
#include "shared/game/npc.h"
#include "shared/game/realm.h"
#include "shared/game/rarity.h"
#include "shared/game/skin_format.h"

namespace flix {

/// The skin studio's designs have namespaces of their own, apart from the
/// files' ids (and from the `petal_` bag keys those make): a Mob design is
/// `custom_mob:<skin id>` and a Petal design `custom_petal:<skin id>`, which is
/// also its whole bag key. mobIndex()/petalIndex() resolve them through the
/// designs' own tables. The entire custom_ namespace is reserved.
inline constexpr const char* kCustomMobPrefix = "custom_mob:";
inline constexpr const char* kCustomPetalPrefix = "custom_petal:";
// Check for a custom ID.
// Time O(bytes), space O(1).
inline bool isCustomId(std::string_view id) {
    return id.rfind("custom_", 0) == 0;
}
// Check for a design skin ID.
// Time O(bytes), space O(1).
inline bool isDesignSkinId(std::string_view id) {
    return !id.empty() && id.find(':') == std::string_view::npos;
}
// Check for a custom mob ID.
// Time O(bytes), space O(bytes).
inline bool isCustomMobId(std::string_view id) {
    constexpr std::string_view prefix = kCustomMobPrefix;
    return id.rfind(prefix, 0) == 0 && isDesignSkinId(id.substr(prefix.size()));
}
// Check for a custom petal ID.
// Time O(bytes), space O(bytes).
inline bool isCustomPetalId(std::string_view id) {
    constexpr std::string_view prefix = kCustomPetalPrefix;
    return id.rfind(prefix, 0) == 0 && isDesignSkinId(id.substr(prefix.size()));
}

// ---------------------------------------------------------------------------
// Shared sub-structures
// ---------------------------------------------------------------------------

/// A packed 0xRRGGBBAA colour. Alpha is carried because the `bubble` petal
/// ships a fully transparent `rgba(...)` fill and means it.
using Rgba = std::uint32_t;

inline constexpr Rgba kOpaqueWhite = 0xFFFFFFFFu;

/// Gap between the shots of a burst for a config that names a `burstCount` and
/// no interval, at the common tier. Three server ticks, so the shots leave as a
/// readable string of separate projectiles rather than as one clump.
inline constexpr double kDefaultBurstIntervalMillis = 100.0;

/// One thing an assembler makes: `inputs` for `outputs`, every petal at the
/// assembler's own tier, never a roll. From the `npc.recipes` list of an
/// assembler's mobs.json entry -- `{ "from": ["mimic", "ram"], "to":
/// "sawblade" }`, or with counts, florr's `{ "from": [{ "petal": "honey",
/// "count": 3 }], "to": "wax" }` -- each in the order the window seats them.
struct AssemblyRecipe {
    struct Stack {
        std::uint16_t petal = kNoPetal;
        std::int64_t count = 1;
    };
    std::vector<Stack> inputs;
    std::vector<Stack> outputs;
    /// A selectable extra at every eligible station, beside its rolled recipe.
    bool availableAtEveryStation = false;
    Rarity minRarity = Rarity::Common;
    Rarity maxRarity = Rarity::Apex;
    /// Empty means any map. Explicit ids include prestige maps separately.
    std::vector<std::string> maps;

    // Check availability at the requested time.
    // Time O(bytes + maps), space O(1).
    bool availableAt(Rarity rarity, const std::string& mapId) const {
        return rarityIndex(rarity) >= rarityIndex(minRarity) &&
               rarityIndex(rarity) <= rarityIndex(maxRarity) &&
               (maps.empty() || std::find(maps.begin(), maps.end(), mapId) != maps.end());
    }

    /// How many of `petalIndex` one run of the recipe takes.
    /// Get the takes.
    /// Time O(inputs), space O(1).
    std::int64_t takes(std::uint16_t petalIndex) const {
        std::int64_t n = 0;
        for (const Stack& input : inputs)
            n += input.petal == petalIndex ? input.count : 0;
        return n;
    }

    // Get the makes.
    // Time O(items), space O(1).
    std::int64_t makes(std::uint16_t petalIndex) const {
        std::int64_t n = 0;
        for (const Stack& output : outputs)
            n += output.petal == petalIndex ? output.count : 0;
        return n;
    }
};

/// What a mob is when a map (or `spawn_npc`) puts it down as an NPC, from its
/// `npc` block. `present` is what makes the mob one at all; see
/// shared/game/npc.h for what an NPC is.
struct NpcSpec {
    bool present = false;
    /// What it does for a flower that walks up to it. None is legal: a target
    /// dummy offers nothing but something to hit.
    NpcService service = NpcService::None;
    /// Whose side it stands on. The players' own NPCs cannot be hit at all; an
    /// NPC on any other side takes every hit and loses nothing from any of them.
    Team team = Team::Players;
    /// The petals it wears, one loadout slot each, in a ring that orbits it
    /// exactly as a flower's does -- spawned, placed, broken and reloaded by
    /// the petal system, at `petalRarity`. Empty for an NPC that wears none,
    /// which is every NPC but the titan. One that wears any FIGHTS like a
    /// flower: its ring and its body hit whatever its side may hit.
    std::vector<std::uint16_t> petals;
    Rarity petalRarity = Rarity::Universal;
    /// An assembler's recipes, in the order its window pages through them.
    /// Empty for every other NPC.
    std::vector<AssemblyRecipe> recipes;
    /// Completely still: it never cruises, whatever its mob's `bee_ai`, and
    /// never turns to watch a flower -- it faces east, its drawing's own pose,
    /// from the moment it is put down. A machine, not a creature.
    bool still = false;

    // Check the wears petals.
    // Time O(1), space O(1).
    bool wearsPetals() const { return !petals.empty(); }
};

/// A volley. `present` is what distinguishes "fires nothing" from "fires a
/// projectile whose fields all happen to be zero".
/// What a projectile petal waits on the ring before its first shot when its
/// entry names no `armDelay`. See ProjectileSpec::armMillis.
inline constexpr double kDefaultProjectileArmMillis = 500.0;

struct ProjectileSpec {
    bool present = false;
    int count = 1;
    double distance = 0; ///< units travelled before it expires
    /// Units per second, AT EVERY CALIBRE. Nothing scales it: a shot twice the
    /// size flies at this number too, so a grown flower's pea is a stock pea
    /// drawn bigger rather than a different weapon, and this file is the only
    /// place anything says how fast a shot travels. The cost is that a big
    /// shot leaves less clear air behind it than a stock one does at the same
    /// `burstIntervalMillis` or `spreadAngle` -- tune those, here, where the
    /// change is visible.
    double speed = 0;
    /// Angular STEP between adjacent projectiles, RADIANS -- not the total fan
    /// width, and not degrees however large it looks. `flower` ships 72, which
    /// is 72 radians: the five shots wrap to a lopsided pattern rather than the
    /// clean 72-degree star the number suggests, and the reference fires it
    /// that way. Reinterpreting it as degrees is a different weapon.
    double spreadAngle = 0.2;
    /// Optional full angle from the first shot to the last, in radians.
    std::optional<double> fanAngle;
    // Get the shot spacing.
    // Time O(1), space O(1).
    double shotSpacing(int shotCount) const {
        if (shotCount <= 1) return 0.0;
        return fanAngle ? *fanAngle / (shotCount - 1) : spreadAngle;
    }
    double seekRange = 0; ///< 0 for a projectile that does not home
    /// Half-angle around the FIRING bearing that a seeking shot will re-aim
    /// within, radians. Applied once, at launch: the shot then flies straight,
    /// which is what keeps the client's dead reckoning exact.
    double seekCone = kPi * 0.25;

    /// Shots in a BURST -- volleys fired one after another off a single
    /// cooldown, which is a different thing from `count` (the shots that leave
    /// together, fanned by `spreadAngle`). A mantis fires three peas in a row
    /// down one bearing, so it is `count` 1 and `burstCount` 3, not the other
    /// way round: three at once would be a shotgun.
    ///
    /// 1 -- the default -- is a mob with no burst at all, and every existing
    /// shooter keeps the cadence it had.
    int burstCount = 1;
    /// Gap between the shots WITHIN a burst, milliseconds. It fires exactly as
    /// written -- not scaled by tier, not capped against the cadence; see
    /// fireVolley, which is also where the reason lives. Since `speed` does not
    /// grow with the calibre either, a burst does tighten as the shots get
    /// bigger: widen the gap here if an apex shooter's burst reads as a blob.
    ///
    /// The full cooldown then runs from the LAST shot of a burst, so a burst
    /// costs `(burstCount - 1)` gaps on top of the mob's stated cadence rather
    /// than being squeezed inside it.
    double burstIntervalMillis = 0;

    /// A mob fires a named petal as ammunition; a petal fires itself and
    /// leaves this empty.
    std::string ammoPetalId;
    std::uint16_t ammoPetalIndex = kInvalidIndex;

    /// A shot that SUMMONS where it lands on a mob -- the spaceship's glitch
    /// flowers. Each landing hatches one more of the owner's pets there while
    /// fewer than `summonMax` are out, counted across the whole flower; at the
    /// cap it moves the one placed longest ago there instead
    /// (PetalSystem::landShots). Petals only: a mob's shot summons nothing.
    std::string summonMobId;
    std::uint16_t summonMobIndex = kInvalidIndex;
    int summonMax = 0;

    /// A petal's SECOND timer, milliseconds (petals.json `armDelay`): once it
    /// is back on the ring it orbits this long before it may shoot, however
    /// hard its flower attacks -- so a ring held out still shows its missiles
    /// for a moment (0.5 s by default) rather than spitting each out the tick it reappears. The
    /// card reads it after the reload, as an egg's hatch time is ("2s + 1s").
    /// Flat at every tier. Mobs ignore it; their cadence is their own.
    double armMillis = kDefaultProjectileArmMillis;
};

/// A petal that returns an incoming mob projectile intact. These are the
/// common-tier values; buildPetalStats applies the speed and reload curves.
struct ProjectileReflectionSpec {
    bool present = false;
    double speedMultiplier = 1.5;
    double speedMultiplierPerRarity = 0.25;
    double damageMultiplier = 0.1;
    double damageMultiplierPerRarity = 0.1;
    /// The most one hit of the petal's may deal at common -- a returned shot
    /// or a copied body hit, after the multiplier above. It climbs the petal
    /// damage ladder (petalStrengthScale). Zero leaves the petal uncapped.
    double damageCap = 0.0;
    /// Optional exact multipliers override the linear curve, including values
    /// above 1 that amplify damage (finite, up to 1000x). Special tiers use
    /// Apex's multiplier.
    std::array<std::optional<double>, kLadderRarityCount> damageMultiplierByRarity{};
    /// What a copied mob-BODY hit is multiplied by, per tier, where it should
    /// differ from the returned-shot share above (unset: the same share). A
    /// body hit is read at the prism's own tier (CombatSystem), so this is the
    /// prism's melee strength on the rarity ladder; a returned shot keeps the
    /// share above.
    std::array<std::optional<double>, kLadderRarityCount> bodyDamageMultiplierByRarity{};
    double reloadDivisorPerRarity = 1.35;
    /// Positive milliseconds subtracted after the reload curve, with a 1 ms
    /// minimum (the runtime treats zero as an unspecified reload).
    /// Exact rarity keys only: Universal/Admin do not inherit Apex's value.
    /// The ordinary Admin reload multiplier still applies afterward.
    std::array<double, kRarityCount> reloadReductionMillisByRarity{};
};

/// A mob that throws lightning.
///
/// Two triggers, because the two mobs that have one are nothing alike: a
/// jellyfish shocks anything that comes inside `strikeRange` without having to
/// reach it, and a firefly shocks on the tick its body touches a flower. A mob
/// may declare either, or both.
///
/// Nothing here fires when the MOB is hit. That is deliberate and is the
/// difference between a firefly and a thorn: swatting one with a petal ring is
/// exactly the case that must not discharge, or a ranged loadout would take
/// the strike it kept its distance to avoid.
struct LightningSpec {
    bool present = false;

    /// How far the shock travels PAST THE MOB'S OWN BODY. Every flower inside
    /// that reach takes `damage` and has an arm drawn to it.
    ///
    /// Past the body, not from the centre, because a mob's body is the one
    /// length here that already scales with rarity -- 1.5x a common's at
    /// common, 43x at apex. Measured from the centre, a flat radius is eaten by
    /// the mob that threw it: an ultra jellyfish's 300 units sit entirely
    /// inside its own 315-unit body and reach nobody at all, and a flower
    /// standing ON an ultra firefly is 277 units from its centre and so outside
    /// a 250-unit disc. Stated against the skin, a strike always reaches
    /// whatever is touching the mob, at every tier, and grows with it.
    double radius = 0;

    /// What one strike takes off. 0 means the mob's own `damage` stat for its
    /// tier, which is what makes a mythic jellyfish's shock worth more than a
    /// common one's without a second ladder in the JSON.
    double damage = 0;

    /// How close a flower has to come before the mob strikes at it, measured
    /// from the body's edge like `radius`. 0 means the mob never strikes at
    /// range and `onContact` is its only trigger.
    ///
    /// Separate from `radius` because they answer different questions -- when
    /// to throw, and what the throw covers -- though a mob that states only
    /// `radius` gets them equal, which is the shape a shock wants. A mob that
    /// names `onContact` and no `range` gets zero instead: it has already said
    /// what its trigger is.
    double strikeRange = 0;

    /// Strike when this mob's body collides with a flower.
    bool onContact = false;

    /// Gap between two strikes from the same mob. 0 means the mob's own
    /// `cooldown`, and a mob with neither waits kDefaultLightningCooldownMillis
    /// -- a firefly ships `cooldown: 0`, and an unpaced strike would fire on
    /// all thirty ticks a flower spends walking through one.
    double cooldownMillis = 0;
};

/// A mob that leaves webs behind it, as gardn's spider does (Ai.cc: an
/// `alloc_web` every second of the mob's life, whatever it is doing).
///
/// Each web is a ground field on the spot the mob was standing on: it holds
/// still, lasts `lifetimeMillis`, and slows whatever of the OTHER side stands
/// in it -- flowers included, which is the one way a mob's web differs from a
/// Web petal's. See GroundEffect::slowsFlowers.
struct WebSpec {
    bool present = false;
    double intervalMillis = 0;
    double lifetimeMillis = 0;
    /// The web's radius as a multiple of the mob's OWN body radius, the way a
    /// petal ring's `orbitScale` is stated. gardn's spider is 15 across and
    /// lays a 25-unit web; stating that as a ratio keeps the web the same size
    /// against the spider at every tier, and a mythic spider leaves a mythic
    /// web (~/gardn's `25 * mob_radius_mult(rarity)`).
    double radiusScale = 0;
    /// What the web leaves of a victim's speed. gardn's speed_ratio of 0.5.
    double slowFactor = 1.0;
    /// The lowest tier that lays any. A spider below it is an ordinary chaser.
    Rarity minRarity = Rarity::Common;
};

/// A petal a mob DROPS behind it on a clock (`dropProjectile`): a real
/// projectile, built like any volley's shot and graded at the dropper's tier,
/// that is born at a standstill and lies where it fell until `lifetimeMs` runs
/// out or something breaks it. The bumble bee's pollen trail.
///
/// Not a `projectile` block with no speed: that block is an aimed WEAPON --
/// the standoff, the stinger wind-up and the pets' prey hunt all key off it --
/// and a trail is laid whether or not anything is there to aim at.
struct DropProjectileSpec {
    bool present = false;
    std::string petalId;
    std::uint16_t petalIndex = kInvalidIndex;
    double intervalMillis = 0;
    double lifetimeMillis = 0;
};

/// A mob that mends itself when it is low (`recover`): the starfish's. Once
/// its health falls below `belowFraction` of its max it heals back to full,
/// and runs from what it was fighting until it is there.
///
/// The rate is fixed on the tick it starts -- the missing health over
/// `durationMillis` -- so a starfish nobody touches is whole again in exactly
/// that long, and a hit taken on the way costs it time rather than being
/// quietly healed along with the rest. Every heal passes the heal gate, so a
/// dandelion's lockout stops it for as long as the lockout runs.
struct RecoverSpec {
    bool present = false;
    double belowFraction = 0;
    double durationMillis = 0;
};

/// A mob that fights in jumps (`jump`): the shell's. Off a target it holds
/// perfectly still -- no hop, no turn. On one it jumps `distance` units
/// straight at it, lands, sits `pauseMillis` facing it, and jumps again.
///
/// A jumper publishes its own velocity rather than riding gardn's integrator
/// (MobStats::gardnMotion), which would smear the jump into a glide. See
/// MobAiSystem's jump notes.
struct JumpSpec {
    bool present = false;
    double distance = 0;
    double pauseMillis = 0;
};

/// A ring of petals a mob carries, as a flower does.
/// A ring that names no `petalType` but has a `face` is a FACE alone: a flower
/// mob with no petals round it (the Lurker), present for its face and leaves.
struct PetalRingSpec {
    bool present = false;
    std::string petalId;
    std::uint16_t petalIndex = kInvalidIndex;
    int count = 0;
    // A combat ring has real orbiting, breakable petals rather than decoration.
    bool combatOrbit = false;
    int countPerRarity = 0;
    int maxCount = 64;
    std::vector<std::uint16_t> petalIndices;
    double orbitSpeed = 1.5;
    double reloadMillis = 2500;
    // Count the entries at this position.
    // Time O(1), space O(1).
    int countAt(Rarity rarity) const {
        return std::min(maxCount, count + countPerRarity * ladderIndex(rarity));
    }
    /// Where the ring sits, as a multiple of the mob's own radius. The glitch
    /// flower's 2.4 is the default because it was the only ring in the game
    /// when this became a knob; a dandelion wears its seeds much closer in.
    double orbitScale = kMobPetalRingOrbitScale;
    /// DECORATIVE rings only: a petal's drawn size, as a multiple of the mob's
    /// own radius -- the BOX the artwork is fitted into. An AMMUNITION ring
    /// ignores this, because its seeds are entities and are drawn from the
    /// radius the server gave them, which is `hitScale` below.
    double petalScale = kMobPetalRingPetalScale;
    /// AMMUNITION rings only: one seed's RADIUS, as a multiple of the mob's
    /// own. It is the seed's whole size -- what it collides at, what it is
    /// drawn at, and what it keeps when it is shot off -- so there is one
    /// number rather than a drawn one and a hit one that can disagree.
    double hitScale = kMobPetalRingHitScale;
    /// The ring turns. A decorative ring spins like a flower's; a ring that is
    /// part of the body -- a dandelion's seed head -- is ATTACHED and holds
    /// still, so its petals stay on the mob rather than sweeping past it.
    ///
    /// An AMMUNITION ring must declare `"spin": false`. Its seats are where
    /// the server places real bodies and where a shed seed leaves from, and
    /// neither is knowable for a ring whose phase is a viewer's own clock.
    /// The loader refuses the combination rather than leaving it to be found.
    bool spins = true;
    /// DECORATIVE rings only: each petal is turned to face OUTWARD along its
    /// own radius, which is gardn's kFollowRot (Server/Process/Petal.cc: a
    /// petal's angle is the bearing from its owner to itself). False leaves
    /// the artwork upright, which is what the glitch flower's squares want.
    ///
    /// An AMMUNITION ring has no say: its seeds are entities, and an entity
    /// sitting on a body faces out of it. There is nothing to configure.
    bool followRotation = false;
    /// Draw the body as a flower FACE rather than as the mob's own artwork.
    ///
    /// Stated rather than inferred from "has no artwork": the glitch flower
    /// ships an SVG it deliberately does not use, so a rule that preferred the
    /// artwork whenever one existed would change the one mob this branch was
    /// written for.
    bool flowerFace = false;
    /// That face's body, as 0xRRGGBB, and the eyes it wears. Both default to
    /// what the glitch flower has always drawn, so a ring that says neither
    /// draws exactly as it did before either was a knob.
    std::uint32_t faceColor = 0xFFE763u;
    bool squareEyes = true;
    /// That face is covered in this many leaves (`leaves`): drawn on the
    /// flower itself, half behind its rim and half over it, rather than
    /// orbiting it. Zero for a bare face. Art only.
    int leaves = 0;

    /// The ring is AMMUNITION: a hit knocks one petal off and fires it at
    /// whoever landed the hit. A ring without this is pure decoration, which
    /// is what the glitch flower's is (see MobPetalRing in shared/ecs/components/mob.h).
    ///
    /// A shed petal never comes back. The ring is what the mob was BUILT with,
    /// so stripping one bare is progress a fight keeps rather than something
    /// that heals back between attempts -- the same reason its health does not
    /// regenerate.
    bool shootOnHit = false;
    /// Units per second, at every tier -- nothing scales it, as with
    /// `ProjectileSpec::speed`. 0 falls back to the default.
    double shotSpeed = 0;
    double shotDistance = 0; ///< reach in world units, before the tier scale
};

/// A nest that keeps producing escorts.
struct PeriodicSpawnSpec {
    bool present = false;
    std::string mobId;
    std::uint16_t mobIndex = kInvalidIndex;
    double intervalMillis = 0;
    double lifetimeMillis = 0; ///< 0 = the escort never expires on its own
    int maxAlive = 0;
    /// Tiers relative to the parent, so a rare queen fields uncommon soldiers.
    int rarityOffset = 0;
};

/// What a mob may let out when it dies (`death_spawn`): `count` of `mobId`
/// at the dead mob's tier, with probability `chance`. The tomb's mummy.
struct DeathSpawnSpec {
    bool present = false;
    std::string mobId;
    std::uint16_t mobIndex = kInvalidIndex;
    double chance = 0;
    int count = 0;
};

/// A nest a flower walks INTO (`dungeon`): touching it carries the flower into
/// a private copy of the map `mapId` (a manifest entry with `copies`), filled
/// with `brood` -- and the nest falls, paying out like any kill, on the tick
/// the last thing in there dies. The termite mound.
struct DungeonSpec {
    bool present = false;
    /// The map's file stem; every realm loaded from it is one instance.
    std::string mapId;
    struct Entry {
        std::string mobId;
        std::uint16_t mobIndex = kInvalidIndex;
        int count = 0;
        /// The map door (player spawn) the entry is put down in. Empty means
        /// the map's own front door.
        std::string door;
    };
    std::vector<Entry> brood;
};

/// A nest that keeps its whole brood underground until a flower comes right up
/// to it, then sends every one of them out at once (`ambush`). The fire ant
/// hole. Nothing is spawned with the nest and nothing follows the first burst:
/// the brood IS the fight, and the nest falls with the last of it (see
/// AmbushNest).
struct AmbushSpec {
    bool present = false;
    std::string mobId;
    std::uint16_t mobIndex = kInvalidIndex;
    int count = 0;
    /// How close a flower has to come to spring it, EDGE to edge, in the
    /// nest's own body radii: the gap between the flower's hitbox and the
    /// nest's body is this many times the nest's radius. Measured from the
    /// edge so a big hole doesn't go off the moment a flower is a body-width
    /// from its centre; scaled by the radius so the gap grows with the hole,
    /// and a super hole springs from as far off, for its size, as a common.
    double triggerRadiusScale = 0;
};

/// A mob that passes for another one until it is struck (`disguise`): the
/// Lurker, a bush creeping up on a flower until a petal lands on it, when it
/// throws the act off for good and comes at the flower as what it really is.
///
/// While disguised the mob is DRAWN as mob `as` is (its picture, colour and
/// visual scale, at the disguised mob's own size and tier) without the ring
/// its true form wears, moves at `speed` -- pursuing included -- and turns
/// upright if `hideRotation` says so. Everything else -- health, damage, aggro,
/// the name on its plate -- is its own throughout. The first hit that is not
/// dodged ends it, whoever landed it (MobAi::disguised, replicated as
/// net::StateDisguised).
///
/// Refused on a mob with a projectile: net::StateDisguised shares its bit with
/// net::StateUnloaded, which a shooter sets.
struct DisguiseSpec {
    bool present = false;
    std::string mobId; ///< `as`
    std::uint16_t mobIndex = kInvalidIndex;
    double speed = 0; ///< config units, as MobConfig::speed
    bool hideRotation = false;
};

/// A radiation pulse (uranium). Every `intervalMillis` the petal lays a cloud
/// of `radius` where it stands, and every mob and flower in it takes one hit
/// of the petal's damage, at full strength on the petal and falling off
/// steeply to nothing at the rim (radiationStrength). A flower takes a quarter
/// of that.
struct RadiationSpec {
    bool present = false;
    double radius = 0;
    double intervalMillis = 0;
    /// How long the wearer's bite lasts (see selfPoisonScale). Zero puts no
    /// bite on the wearer.
    double poisonDurationMillis = 0;
    /// The wearer is poisoned too, at this multiple of the pulse per second,
    /// for poisonDurationMillis, anywhere in the cloud's realm -- not only
    /// inside it, and at full strength wherever it stands. Not while the
    /// petal orbits a moon: a uranium on a moon never bites its wearer.
    double selfPoisonScale = 0;
};

/// Passive bonuses a petal grants its holder, exactly as the JSON writes them.
///
/// Some of these are multipliers around a neutral 1.0 and some are additive
/// amounts in world units. They are kept apart here rather than normalised
/// because rarity scales the two kinds differently -- see petalStats().
struct PetalModifiers {
    // Multiplicative, neutral at 1.0.
    double maxHealth = 1.0;
    double speed = 1.0;
    double rotationSpeed = 1.0; ///< ring spin; negative reverses it
    double playerRadius = 1.0;
    double damage = 1.0;
    /// Multiplies how far a mob notices the holder from: below 1 it shrinks
    /// (poo), above 1 it grows (bulb), and a neutral mob notices a holder it
    /// grows. Compounds per tier -- see petalAggroRangeScale.
    double aggroRange = 1.0;

    // Additive, neutral at 0.
    /// How much further out the ring is thrown while ATTACKING, in world units
    /// on top of gardn's `+ 100` -- gardn's third eye `extra_range`. Never
    /// moves the resting or defending ring, and does not stack: the best one
    /// on the bar counts, as gardn sets the figure rather than adding to it.
    /// Authored at the petal's lowest tier (`minRarity`) and stepped up from
    /// there -- see petalAttackRange.
    double attackRange = 0.0;
    double luck = 0.0;
    double magnetism = 0.0;             ///< extra pickup radius, units
    double aggroRadius = 0.0;           ///< extra mob notice range, units
    double petalAttractionRadius = 0.0; ///< pulls loose petals in, units
    double poisonArmor = 0.0;           ///< poison damage absorbed per second
    /// Chance, 0..1, that a direct hit on the holder misses. Grows by the
    /// authored figure every tier -- see petalEvasionScale.
    double evasion = 0.0;
    /// Fraction, 0..1, of what a direct hit takes off the holder that is dealt
    /// back to whoever is behind it, when the attacker is the SALT'S OWN
    /// rarity. Flat across the tiers: what rarity buys is the ladder
    /// reflectionScale() puts under it at the moment of the hit, since that
    /// depends on the attacker as much as on the salt.
    double damageReflection = 0.0;
};

// ---------------------------------------------------------------------------
// MobConfig
// ---------------------------------------------------------------------------

/// One mob's place in one group: which group, and how heavily it is weighted
/// inside it. Read from either side -- a MobConfig lists the groups it is in,
/// and a MobGroup lists the mobs in it -- because a spawn rolls over a group
/// and a tool asks about a mob.
struct MobGroupMember {
    std::uint16_t group = 0; ///< index into ContentRegistry::mobGroups()
    std::uint16_t mob = 0;   ///< index into ContentRegistry::mob()
    double weight = 1.0;
};

/// One entry of mobs.json, at its base (common) tier. Rarity is applied by
/// mobStats(); nothing here is pre-scaled.
/// A summon's body against the wild animal's at the same tier: sized on the
/// old, smaller mob ladder (kPetSizeScale) rather than the wild one, then on
/// the reference's pet ramp -- the same size at common, a third of it by eternal.
/// Get the pet body scale.
/// Time O(1), space O(1).
inline double petBodyScale(Rarity rarity) {
    const std::size_t tier = static_cast<std::size_t>(ladderIndex(clampRarity(rarityIndex(rarity))));
    return kPetSizeScale[tier] / kMobSizeScale[tier] * mobSizeRamp(rarity, kPetSizeScaleAtEternal);
}

struct MobConfig {
    std::string id; ///< the JSON key, e.g. "soldier_ant"
    std::string name;
    std::string description;
    std::string color; ///< as written, for tooling and tooltips
    Rgba colorRgba = kOpaqueWhite;
    /// Inline SVG source; or `$name`, a painter in mob_art.h; or
    /// `$petal:<id>`, which draws the mob as petal <id> is drawn at the mob's
    /// tier, repaints and all -- the square, which is its petal's picture.
    std::string image;

    double damage = 0;
    double health = 1;
    /// Flat damage subtracted from every direct hit, at the COMMON tier;
    /// mobStats() applies kMobArmorScale on top. One is the default rather
    /// than zero -- every mob in the game is armoured, and mobs.json states
    /// only the exceptions (leafbug's 10).
    double armor = 1.0;
    /// Chance, 0..1, that a direct hit on this mob misses. Flat across the
    /// tiers: the fly's 0.9 dodges nine hits in ten at common and at apex.
    double evasion = 0.0;
    double size = 1;           ///< body diameter in "size units"; see mobStats()
    double speed = 0;          ///< config units; mobStats() converts to units/s
    double cooldownMillis = 0; ///< gap between attacks
    double range = 0;          ///< aggro range, world units
    double visualScale = 1.0;  ///< art only; never touches the hitbox
    /// Slides the artwork off the body centre, art only like visualScale.
    /// Measured in the art's own frame (+X is the way the drawing faces) and
    /// in multiples of the DRAWN radius -- unlike a petal's, which is in world
    /// units -- so the same point of the drawing stays on the hitbox whatever
    /// the tier, the visual_scale or the death pop makes the sprite's size.
    double visualOffsetX = 0;
    double visualOffsetY = 0;

    AiKind ai = AiKind::Neutral;

    /// The groups this mob belongs to, and how heavily it is weighted inside
    /// each one.
    ///
    /// A group is whatever mobs.json says it is -- `garden`, `desert`,
    /// `sewers`, `boss_rush`, anything an author types. There is no fixed list
    /// and no fixed count: the groups ARE the union of the names the mobs use,
    /// which is what lets a map's spawn band name one without a second file
    /// having to agree that it exists.
    ///
    /// The weight is per group on purpose. A hornet that is common in the
    /// garden and rare in the jungle is one mob with two weights, and a single
    /// `spawn_weight` could only say one of those.
    std::vector<MobGroupMember> groups;

    /// The weight a group membership takes when it does not state one of its
    /// own, from `spawn_weight`. Also what the maze pool weights by.
    double spawnWeight = 1.0;

    /// The mob does not exist below this tier: mobStats() reports it as
    /// non-ambient for anything lower, which is the single place every spawner
    /// already looks.
    Rarity minRarity = Rarity::Common;

    /// The chance, per tier, that a spawn band's roll comes out as THIS mob
    /// instead of whatever it rolled (`replace_chance`) -- gardn's square, one
    /// in 100,000 of every mob and one in 10,000 from super up. Written like
    /// rarityFills, `{"common": 0.00001, "super": 0.0001}`: the highest entry
    /// at or below the rolled tier wins, and a tier below every entry is never
    /// replaced. Resolved to one figure per rung at load; zero for a mob that
    /// replaces nothing, which is most of them. It is the ONLY way such a mob
    /// reaches a band, so one of these usually names no `groups`.
    std::array<double, kLadderRarityCount> replaceChance{};
    // Check the replaces mobs.
    // Time O(items), space O(1).
    bool replacesMobs() const {
        return std::any_of(replaceChance.begin(), replaceChance.end(),
                           // Check whether the entry matches.
                           // Callback time O(1), space O(1).
                           [](double chance) { return chance > 0.0; });
    }
    /// The biomes `replaceChance` holds in (`replace_biomes`), by the name a
    /// map files itself under; empty is everywhere, which is the square. A
    /// prestige twin stands in its plain map's biome.
    std::vector<std::string> replaceBiomes;
    // Check whether the replacement applies in this realm.
    // Time O(bytes + biomes), space O(1).
    bool replacesIn(const std::string& biome) const {
        return replaceBiomes.empty() ||
               std::find(replaceBiomes.begin(), replaceBiomes.end(), biome) != replaceBiomes.end();
    }

    bool hideRotation = false; ///< draw upright regardless of heading
    bool noEggDrop = false;
    /// A skin-studio mob design, added at run time rather than loaded from
    /// mobs.json (ContentRegistry::putCreationMob). Such a mob spawns only in
    /// the Custom mode, is left out of the gallery, the collection and every
    /// pool built from the file's mobs, and lays no egg. `creationSkinId` is
    /// the catalogue id it was made from.
    bool creation = false;
    std::string creationSkinId;
    /// The design was deleted: what is already standing stays a valid mob,
    /// but no more of it spawn.
    bool creationRetired = false;
    /// A design's drop table, a mob_drops.json row each (CreationDrop),
    /// resolved by the server's DropTables like the file's rows.
    std::vector<CreationDrop> creationDrops;
    bool reversed = false; ///< art is mirrored horizontally
    bool noMobCollision = false;
    /// Exception to noMobCollision (`collides_with_own_kind`): this mob still
    /// pushes and is pushed by other mobs of the same type on the same team,
    /// and by nothing else.
    bool collidesWithOwnKind = false;
    /// A hole in the ground (`hole`): drawn beneath every other mob, so what
    /// comes out of it stands on top of it rather than vanishing under it.
    /// gardn's `attributes.hole`, and a matter of draw order only (the client
    /// also lays any nest with `spawn_waves` down in that same first pass).
    bool hole = false;
    /// Nothing in the world touches this mob (`intangible`): no petal, shot,
    /// body, aura or strike lands on it, it deals no contact damage, it pushes
    /// nothing and nothing pushes it. It cannot be hurt, so it can only die
    /// some other way -- the fire ant hole falls with its brood. Implies
    /// noMobCollision.
    bool intangible = false;

    /// The mob shoots over its TAIL: it keeps its rear on whatever it is
    /// aiming at and holds the volley until it has come round, rather than
    /// firing out of its face the instant the cooldown is up.
    ///
    /// The two mobs that have one -- hornet and wasp -- draw their stinger at
    /// the back of the sprite, so a shot leaving the front is a shot leaving
    /// the wrong end of the animal.
    bool stingerShooter = false;

    /// Off a target the mob cruises on the bee's weaving line rather than
    /// hopping like something that walks. From `bee_ai`, either value.
    bool beeFlight = false;

    /// ...and keeps weaving while it chases, swaying across its bearing at
    /// full closing speed instead of a straight line. `bee_ai: "always"`;
    /// `"idle"` is the stingers, which cruise like bees but close straight.
    bool beeChaseWeave = false;

    /// How fast the bee cruise flies, in the same flower-top-speed units as
    /// `speed` (`cruiseSpeed`). Zero -- unstated, and every mob but the bumble
    /// bee -- is the flat kBeeCruiseSpeed every cruiser shares, pulse and all.
    /// A stated one sets the cruise's thrust as well as its ceiling, and flies
    /// steadily at that speed with no pulse; see beeCruiseDrive().
    double cruiseSpeed = 0;

    /// How fast the mob PURSUES, in the same flower-top-speed units as
    /// `speed` (`chase_speed`). gardn's chase factor for the mobs it has --
    /// 0.975 for every neutral, 0.95 for most hostiles, 1.2 for a scorpion.
    /// Zero -- unstated -- chases at `speed`.
    double chaseSpeed = 0;

    /// Fights the way gardn's crab does (`crab_ai`): sidesteps round its
    /// target, holding a ring, then charges it in a straight line on a locked
    /// heading. See MobAiSystem::steerCrab.
    bool crabStrafe = false;

    /// Crawls the way gardn's centipedes do (`centipede_ai`): off a target the
    /// chain head never stops, walking on a heading that bends a little one
    /// way and then the other, and turns off the walls it meets. Only a chain
    /// head reads it. See MobAiSystem::crawl.
    bool centipedeCrawl = false;

    /// Fights the way gardn's digger does (`digger_ai`): off a target it roams
    /// on one heading for five seconds at a time instead of hopping, and at a
    /// tenth of its health or less it runs from what it is fighting rather
    /// than closing on it. A pet keeps the run and hops near its owner. See
    /// MobAiSystem::roam.
    bool diggerAi = false;

    /// Circles its target while it holds its standoff, the way gardn's hornet
    /// does (`hornet_ai`), instead of hanging still in the air. Only a mob
    /// with a projectile has a standoff to circle on. See
    /// MobAiSystem::pursueTarget.
    bool hornetStrafe = false;

    /// Moves the way gardn's walkers do (`gardn_ai`): one velocity carried
    /// between ticks under gardn's per-tick friction, so a pursuit accelerates
    /// into its speed and swings wide on a turn instead of snapping to it; an
    /// idle hop of gardn's fixed stride rather than one scaled by `speed`; and
    /// a recoil off every flower it touches. See MobAiSystem's gardn notes.
    bool gardnMotion = false;

    /// The mob never appears in a GROUP roll -- a band or a region naming a
    /// group never produces it. `target_dummy` declares no
    /// spawn_weight and would otherwise inherit the default 1.0 and take its
    /// share of every group it belongs to; it only reaches the world through
    /// a band that names it outright, which is how the dummy plots work.
    bool neverAmbient = false;

    /// Touching this mob -- body, ring or shot -- leaves the flower glitched
    /// until it next logs in. A property of the family rather than of the
    /// contact path, so every path infects at once.
    bool glitchInfecting = false;

    /// A chain head -- a centipede or a leech: `segmentCount` body mobs of type
    /// `segmentBodyIndex` trail it. Both are derived from the id at load,
    /// because the reference expresses the head->body link as a naming rule
    /// rather than a JSON field and every spawn path would otherwise have to
    /// repeat it.
    std::uint16_t segmentBodyIndex = kInvalidIndex;
    int segmentCount = 0;

    /// The chain is ONE animal rather than a string of them: every segment
    /// reads the same health pool, a hit anywhere takes it off that pool, and
    /// emptying it kills the whole body at once. A leech; a centipede is the
    /// other kind, where each bead is its own mob and cutting one in half
    /// leaves two live halves.
    ///
    /// Derived from the id beside the chain link above, for the same reason
    /// that is: which family a mob belongs to is a naming rule here, not a
    /// JSON field, and a spawner reading it per tick wants a bool rather than
    /// a string compare.
    bool sharedSegmentHealth = false;

    /// One of a COLONY (`colony`): a hit on one colony mob is split evenly
    /// over every colony mob connected to it -- within 100 units of it at
    /// common, growing with rarity like a body does, and never through a
    /// neighbour (combat.cpp, kColonyLinkRange). Each share is the attacker's
    /// own hit on that mob: credited to them, and it provokes a neutral one. Termites, anywhere: in a mound's
    /// dungeon or out in the jungle alike. Spawned mobs carry ColonyMember.
    bool colony = false;

    /// A TRAILING body of a shared chain, rather than the head that tows it:
    /// it shares a pool but leads no chain of its own. The renderer asks this
    /// to decide who wears the animal's name plate -- one plate on the head,
    /// not ten identical ones a radius apart -- and it lives here beside the
    /// two fields it reads so the rule cannot be spelled two ways.
    /// Check the shared chain body.
    /// Time O(1), space O(1).
    bool sharedChainBody() const { return sharedSegmentHealth && segmentCount == 0; }

    /// A centipede's chain -- the head and its beads, of all three kinds --
    /// collides the way gardn's does (Collision.cc, Segment.cc). Each bead is
    /// an ordinary body: it sits exactly touching the one ahead of it
    /// (kGardnSegmentGap), it collides with every bead of its own animal but
    /// the two it is joined to, and a flower that walks into it pushes it by
    /// its share of the overlap. The chain pass then pulls it back to its
    /// spacing, so a push swings the body about its joints rather than
    /// stretching it. A leech keeps its overlapping tube.
    ///
    /// Derived from the id beside the chain link, for the reason that is.
    bool gardnChain = false;

    /// How far a segment of `radius` holds behind a leader of `leaderRadius`
    /// in one of this mob's chains: touching for a gardn chain, the drawn
    /// tube's kSegmentSpacingPerRadius for any other.
    /// Get the segment spacing.
    /// Time O(1), space O(1).
    double segmentSpacing(double leaderRadius, double radius) const {
        return gardnChain ? leaderRadius + radius + kGardnSegmentGap
                          : radius * kSegmentSpacingPerRadius;
    }

    /// Some chain head's body type -- a centipede's bead or a leech's trailing
    /// tube, of either family. Set from the head's link once every mob is
    /// loaded, since the body cannot see its own name in anyone's link. The
    /// animal is announced by its head: a boss's screen-top bar and the
    /// "has been defeated" line in chat both skip these, or a super centipede
    /// would fill the top of the screen with eleven bars and chat with eleven
    /// deaths.
    bool chainBody = false;

    /// What this mob is as an NPC, from its `npc` block: absent for every
    /// ordinary mob. Having one changes nothing about the mob itself -- an
    /// admin's `spawn` still puts a hostile one in the world with the stats
    /// above. See shared/game/npc.h.
    NpcSpec npc;

    /// Applied when this mob is SUMMONED rather than spawned wild. Only the
    /// digger is nerfed, and only as a pet: a wild digger keeps its full stats.
    double petHealthScale = 1.0;
    double petDamageScale = 1.0;

    /// Per-spawn size jitter, multiplying `size`. Equal bounds means none.
    double randomSizeMin = 1.0;
    double randomSizeMax = 1.0;

    /// One spawn's `random_size` roll, as a multiplier on the nominal size.
    ///
    /// The JSON range is an ABSOLUTE size rather than a factor, so the
    /// reference divides it by the config's own `size`: a cactus (size 1.5,
    /// random_size [1, 2]) comes out between 0.667x and 1.333x, not between 1x
    /// and 2x. Wild mobs and pets both roll it (src/mobs.ts getEnemySizeScale).
    /// Get the roll random size.
    /// Time O(1), space O(1).
    double rollRandomSize(Rng& rng) const {
        if (!(randomSizeMax > randomSizeMin) || !(size > 0.0)) return randomSizeMin;
        return rng.range(randomSizeMin, randomSizeMax) / size;
    }
    /// How much smaller a permanent fixture is than the wild mob of its tier.
    ///
    /// A common dummy matches a common mob exactly; by eternal it is pulled
    /// down to three quarters of a wild eternal, so the practice target does
    /// not become an enormous wall at the top rarities (src/mobs.ts
    /// DUMMY_SIZE_SCALE_AT_UNIQUE). Applies however the dummy got there: a
    /// band's fixture and a map's NPC both read it.
    /// Build the test size scale.
    /// Time O(1), space O(1).
    double fixtureSizeScale(Rarity rarity) const {
        if (!neverAmbient) return 1.0;
        constexpr double kScaleAtEternal = 0.75;
        return mobSizeRamp(rarity, kScaleAtEternal);
    }
    /// The largest factor rollRandomSize() can return: what anything that has
    /// to stay clear of a body it has not rolled yet must allow for.
    /// Get the maximum random size.
    /// Time O(1), space O(1).
    double maxRandomSize() const {
        if (!(randomSizeMax > randomSizeMin) || !(size > 0.0)) return randomSizeMin;
        return randomSizeMax / size;
    }

    /// Escorts placed the moment the nest spawns, and the waves it sends
    /// afterwards. Both are already resolved to mob indices.
    std::vector<std::uint16_t> initialSpawns;
    std::vector<std::vector<std::uint16_t>> spawnWaves;
    /// The nest's queen (`queen`): the FIRST child of this type the nest sends
    /// out, by any path -- its opening guard, a wave, its ambush brood, its
    /// dungeon -- comes out at the nest's OWN tier, not held to ultra the way
    /// a minion is, and past its biome's boss clock. One per nest.
    std::uint16_t queenIndex = kInvalidIndex;

    ProjectileSpec projectile;
    PetalRingSpec petalRing;
    PeriodicSpawnSpec periodicSpawn;
    DeathSpawnSpec deathSpawn;
    /// How long what is left of this mob lies where it died (`remains_ms`):
    /// florr's opened tomb. Zero for every mob that just goes.
    double remainsMillis = 0;
    /// How long a SUPER of this mob stands Undead when struck down before it
    /// dies (`undead_ms`): the mummy beetle's. Every other tier scales on a
    /// line through it -- see mobUndeadMillis. Zero for a mob that just dies.
    double undeadMillis = 0;
    /// How long a COMMON one does (`undead_common_ms`), the line's other
    /// point. Absent, an eighth of `undead_ms`: the line then meets zero one
    /// tier below Common.
    double undeadCommonMillis = 0;
    AmbushSpec ambush;
    DungeonSpec dungeon;
    LightningSpec lightning;
    WebSpec web;
    DropProjectileSpec dropProjectile;
    RecoverSpec recover;
    JumpSpec jump;
    DisguiseSpec disguise;

    /// Poison the mob's touch applies. Stored per second, converted from the
    /// per-millisecond figure the JSON uses.
    double poisonPerSecond = 0;
    double poisonDurationMillis = 0;

    bool emissive = false;
    std::string lightColor;
    Rgba lightColorRgba = kOpaqueWhite;
    double lightRadius = 0;

    /// XP awarded per tier, from the mob's mandatory `xp` table in mobs.json.
    /// Common through eternal are written there; apex is derived as 3x eternal.
    /// One per ladder rung: no mob is universal.
    std::array<double, kLadderRarityCount> xp{};
};

// ---------------------------------------------------------------------------
// PetalConfig
// ---------------------------------------------------------------------------

/// One entry of petals.json, at its base (common) tier.
struct PetalConfig {
    std::string id;
    std::string name;
    std::string description;
    std::string color;
    Rgba colorRgba = kOpaqueWhite;
    std::string image;

    /// The artwork repainted from a tier up: every fill in `image` becomes
    /// `fill`, and every stroke the outline the client derives from it, so
    /// petals.json names one colour rather than a second drawing. Written
    /// `"rarityFills": {"super": "#8AFF69"}`; the highest entry at or below
    /// a petal's tier wins, and a tier below every entry keeps `image` as it
    /// is. Sorted ascending by `from` at load. Art only -- the server never
    /// reads it.
    struct RarityFill {
        Rarity from = Rarity::Common;
        std::string fill;
        Rgba fillRgba = kOpaqueWhite;
    };
    std::vector<RarityFill> rarityFills;

    /// `"rarityCounts": {"rare": 2, "eternal": 3}`: how many copies the petal
    /// fields from a tier up, the highest entry at or below the tier winning
    /// and `count` below the first. The copies share the slot's damage, and
    /// any copies past `count` share its health too (buildPetalStats). Sorted
    /// by tier.
    struct RarityCount {
        Rarity from = Rarity::Common;
        int count = 1;
    };
    std::vector<RarityCount> rarityCounts;

    /// Balance buffs from a tier up, applied by buildPetalStats after every
    /// other rule for the petal: `"rarityBuffs": {"eternal": {"damage": 1.3},
    /// "apex": {"extraPets": 2}}`. Each entry covers its tier and every tier
    /// above it (universal and Admin included), and the entries a tier
    /// reaches all apply, the multipliers compounding -- so an apex petal
    /// with an eternal and an apex entry takes both. Multipliers default to
    /// 1; `reloadMs` replaces the reload outright (0 leaves it), and a later
    /// entry's replaces an earlier one's.
    struct RarityBuff {
        Rarity from = Rarity::Common;
        double damage = 1.0;
        double health = 1.0;
        double critDamage = 1.0;      ///< a claw's clawCritDamage
        double heal = 1.0;            ///< burst and passive heal
        double mana = 1.0;            ///< burst and passive mana
        double poisonArmor = 1.0;     ///< the poisonArmor modifier (lotus)
        double attractionRange = 1.0; ///< the petalAttractionRadius modifier (lentil)
        double reloadMillis = 0.0;
        int extraPets = 0; ///< added to the squad after the tier's multiple
        /// Glitch: contact stops healing enemy mobs and heals the wearer's
        /// own pets instead.
        bool healsOwnPets = false;
    };
    std::vector<RarityBuff> rarityBuffs;

    double damage = 0;
    /// Normal melee copies the struck mob's body damage instead of this
    /// petal's fixed damage. Projectile reflection keeps its separate curve.
    bool damageFromMobBody = false;
    double health = 0;
    double size = 1; ///< diameter in "size units"; see petalStats()
    /// Art only, exactly as MobConfig::visualScale is: it multiplies the drawn
    /// petal everywhere the world paints one, and never the `size` the
    /// simulation reaches, hits and orbits with.
    double visualScale = 1.0;
    /// `world_scale`: a further multiplier on the artwork in the world only
    /// (on a flower, a mob's ring, the ground, in flight). Item tiles and
    /// icons ignore it, and like visualScale it never touches the hitbox.
    double worldScale = 1.0;
    /// `icon_scale`: a multiplier on the petal's picture in item tiles (the
    /// cards on the bar, in the inventory and on the ground) only.
    double iconScale = 1.0;
    /// `icon_ring`: a multiplier on how far a multi-copy petal's icons sit
    /// from the middle of an item tile. Below 1 draws the copies closer.
    double iconRing = 1.0;
    double cooldownMillis = kDefaultPetalReloadMillis; ///< reload after breaking
    int count = 1;                                     ///< petals spawned per equipped slot

    /// Stars for one at the COMMON tier -- shopPrice() in shop.h runs the
    /// rarity ladder up from here. Mandatory in petals.json; a generated
    /// `<mob>_egg`, which no file names, derives it from the mob's XP.
    double price = 0;

    bool isAdminPetal = false;
    bool ownSource = false;
    /// `"faceOutward": true`: on a flower's ring the artwork's TOP (its -Y
    /// end) always points away from the flower, turning with the orbit -- a
    /// hammer's head out, its handle in. Drawing only.
    bool faceOutward = false;
    /// `"forgesInto": "<petal id>"`: what the titan makes of five apex of this
    /// petal -- that petal's universal rather than this one's. Empty for
    /// "itself", which is every petal but a few. See titanForgeProduct.
    std::string forgesInto;
    /// The lowest tier this petal comes at: nothing drops it, and the shop
    /// does not sell it, below this. One already held below it is still an
    /// item -- it crafts up like any other -- but its tier gives it nothing to
    /// do (the third eye's reach starts here; see petalAttackRange).
    Rarity minRarity = Rarity::Common;
    /// Whether a trader NPC takes this petal for a coin. On unless petals.json
    /// says `"tradable": false` -- the basic petal, and the coin itself, which
    /// would otherwise trade for itself.
    bool tradable = true;

    PetalModifiers modifiers;

    /// Mirrors the web game's default: petals without an explicit knockback
    /// field still push for 5.  Zero is reserved for petals that opt out.
    double knockback = 5;
    ProjectileSpec projectile;
    ProjectileReflectionSpec projectileReflection;
    double range = 0; ///< reach for the petals that have one
    /// Armour this petal STRIPS from what it touches, before rarity. Only bur
    /// has one. Stated at the common tier like every other petal stat.
    double armorReduction = 0;
    /// Armour one of root's stacks absorbs, before rarity. A petal that
    /// states this is a root: the flower wearing it collects a stack every
    /// kArmorStackIntervalMillis and spends one to blunt each direct hit.
    ///
    /// Stated at the common tier and scaled on the DAMAGE ladder, for the
    /// reason Armor in shared/ecs/components/combat.h gives: both it and mob damage triple per
    /// tier, so one figure holds the same proportion at every matched tier
    /// instead of quietly becoming immunity or dead weight at the ends.
    double armorPerStack = 0;
    /// Armour this petal WEARS, before rarity: a flat amount off every hit the
    /// petal itself takes, exactly as a mob's `armor` comes off every hit the
    /// mob takes. Bone's "Sturdy". Stated at the common tier and scaled on
    /// petalStatScale, the full 3x ladder, with no cap.
    double petalArmor = 0;
    /// A summoner's pets hit for this times what the animal would: how a
    /// stick, a wand or a spaceship is tuned without touching the mob it
    /// calls (whose own egg keeps the mob's figure). 1 for every other petal.
    double petDamageScale = 1.0;
    /// petals.json `flatHealth`: the petal's health is the same at every tier
    /// (florr's Stinger, Fang, Coral and Bubble: 1 from common to eternal).
    bool flatHealth = false;
    /// What a claw adds to its swing while the victim is still above
    /// kClawCritHealthFraction of its health, before rarity. A flat figure
    /// on the petal damage ladder, added to `damage` rather than replacing it.
    double clawCritDamage = 0;
    /// A mob group (mobs.json `groups`) this petal's ring hits harder, and by
    /// how much: Paperclip's x against the computer mobs. The multiplier
    /// lands on every direct ring hit on a mob in that group, whatever its
    /// weight there. Empty -- every other petal -- changes nothing; a name no
    /// mob lists is refused at load.
    std::string bonusMobGroup;
    double bonusMobGroupDamage = 1.0;
    /// The fraction of the damage this petal actually deals that comes back
    /// to its flower as health. Fang's. Flat across the ladder: the damage it
    /// is a fraction OF already climbs it.
    double lifesteal = 0;
    /// What a worn cutter adds to the flower's BODY damage, before rarity.
    /// Scaled on the damage ladder, so it is stated at the common tier like
    /// every other damage figure. Not `damage` itself: nothing about this
    /// petal touches a mob, and putting it there would make every tooltip and
    /// drop call it a weapon.
    double bodyDamage = 0;
    std::uint16_t equipFlags = EquipNone;

    double poisonPerSecond = 0;
    double poisonDurationMillis = 0;
    /// How many milliseconds of the victim's EXISTING poison a hit from this
    /// petal deals at once, each live stack at its own rate: privet's "Extra
    /// Poison: 0.2s", the "extra Poison damage based on the existing Poison
    /// damage per second". Damage, not time: the poison runs no longer. A
    /// victim nobody has poisoned gains nothing.
    /// Flat across the ladder, as florr's is (its builder passes one constant
    /// at every tier); the privet climbs on its reload instead. A hit pays on
    /// every petal's stack the wearer has there, so a per-tier climb on top
    /// (x5 at apex, from when a player had one poison on a mob) put a blue
    /// iris and privet ring level with C--.
    double extraPoisonMillis = 0;

    /// How long a hit from this petal stops the victim healing. gardn's
    /// dandelion, and nothing else: `dandy_ticks` is a flat ten seconds at
    /// every tier over there, so this is NOT on the rarity ladder -- an apex
    /// dandelion locks healing for exactly as long as a common one.
    double noHealDurationMillis = 0;

    /// How long popping this petal keeps its flower underground (Burrowed):
    /// florr's shovel, "Becomes untargetable but unable to use petals for a
    /// limited time". Flat across the ladder; the shovel climbs on its reload.
    /// The petal pops on defend once it has been on the ring this long too.
    double burrowMillis = 0;

    double speed = 0;        ///< orbit speed for the petals that override it
    bool noPhysics = false;  ///< no body, no collision: a pure modifier
    bool defendOnly = false; ///< only acts while the ring is pulled in
    /// Nothing a mob does touches this petal -- its body, a seat on its ring,
    /// its shots, its fields -- and the petal touches none of them (basil's,
    /// user's rule). Flowers are not mobs: its PvP is untouched.
    bool ignoresMobs = false;
    bool clumped = false; ///< a count > 1 spawns as one cluster
    /// A clump's grains are drawn pointing at the clump's centre rather than
    /// spinning in step with the rest of the ring. Only means anything for a
    /// clumped petal at a count above 1; the stinger's triangles are the case.
    bool clumpFacesInward = false;
    /// How far out from its clump's centre each grain sits in the world, as a
    /// multiple of the petal's own radius. World only: the item tile lays out
    /// its icon by its own rules. Oranges spread theirs well past the default
    /// because their artwork is drawn half again bigger than their body.
    double clumpSpacing = 1.0;
    /// The clump hangs off the ring instead of straddling it: its centre sits
    /// one clumpSpacing outside the orbit, so one grain rides the orbit itself
    /// and the rest fan out beyond it. World only, like clumpSpacing.
    bool clumpOutsideRing = false;
    bool independentHealth = false; ///< each petal of a cluster breaks alone
    /// petals.json `perPieceStats`: for a petal that fields several pieces,
    /// `damage`, `poison` and `health` are what ONE piece has, not what the
    /// whole cluster shares. Nothing is divided by the count -- not the damage
    /// and poison every multi-piece petal otherwise splits, nor the health the
    /// pieces a tier adds otherwise share -- so the slot hits for the figure
    /// times the count. Each piece then owns that health and breaks alone, as
    /// with `independentHealth`: a pool shared across the cluster would make
    /// the authored health the cluster's again.
    bool perPieceStats = false;
    bool wallCollide = false;
    bool emissive = false;

    double burstHeal = 0;
    double burstHealChargeMillis = 0;
    double passiveHeal = 0; ///< per second, before rarity
    /// Monstera heals allies from the live petal, fading linearly to zero
    /// at this distance. Zero keeps the usual wearer-only regeneration.
    double passiveHealRadius = 0;
    /// The passive heal counts only while the flower is actually blocking:
    /// defend held and attack not. Yucca's rule. Unlike `defendOnly` it moves
    /// nothing on the ring -- the petal still lunges with the rest of it.
    bool passiveHealDefendOnly = false;
    /// The passive heal counts only while the flower is below this fraction of
    /// its max health; 0 means always. Starfish's 0.75: a steady regen that
    /// runs until the bar is back over three quarters, then stops.
    double passiveHealBelow = 0;
    /// Healing per second, before rarity, that a kill buys the wearer for
    /// `killHealDurationMillis` afterwards: the totem's. florr's Heal per
    /// second is on the heal ladder and its Duration is flat across tiers.
    double killHeal = 0;
    double killHealDurationMillis = 0;
    double burstShield = 0;

    // --- mana ---------------------------------------------------------------
    //
    // The magic petals' own resource. A flower has no mana at all until
    // something it is wearing grants a pool, which is why every figure here
    // defaults to zero rather than to a base the game would have to subtract
    // back out: a bar with no orb and no magic flower on it is not a flower
    // with an empty pool, it is a flower with no pool.

    /// Mana this petal adds to the wearer's POOL while it is equipped, before
    /// rarity. Summed over the bar: two magic flowers are two pools' worth.
    double baseMaxMana = 0;
    /// Mana returned in one delivery, on the same charge-and-home path a rose
    /// heals on. Before rarity.
    double burstMana = 0;
    double burstManaChargeMillis = 0;
    /// Mana per second while equipped, before rarity. Summed over the bar.
    double passiveMana = 0;
    /// What bringing one of this petal onto the ring costs, before rarity.
    /// Paid on SPAWN -- the equip reload and every reload after a break alike
    /// -- never on use: a magic missile fires, and a magic bubble pops, for
    /// free once it is out. A petal whose reload has run out and cannot be
    /// paid for stays off the ring until the pool can cover it, then returns
    /// at once. Charged per grain, so a clump of four is four payments.
    double requiredMana = 0;
    /// What `requiredMana` multiplies by per tier, in place of the mana ladder's
    /// doubling. 0 keeps the ladder.
    double manaCostGrowth = 0;
    /// The share of its damage a shooter deals by touch, still on the ring. The
    /// shot itself always deals all of it.
    double unshotDamage = 1.0;
    /// The most copies on the active row that work at once, mimics of it
    /// counted; the rest, from the right, put nothing on the ring
    /// (petalPastLimit). 0 is no limit.
    int maxEquipped = 0;
    /// Every hit this petal lands -- its body and its shots alike -- is
    /// lightning damage (DamageKind::Lightning), with no strike attached: the
    /// one victim touched, nothing chained. Blueberries.
    bool lightningDamage = false;
    ElementalDamage element = ElementalDamage::None;
    /// Base elemental hit damage at Common, before rarity, talents and reactions.
    /// If absent, a typed hit uses its regular damage and the default elemental scale.
    std::optional<double> elementalDamage;
    // Get the elemental hit.
    // Time O(1), space O(1).
    ElementalHit elementalHit() const {
        if (element == ElementalDamage::None) return {};
        if (elementalDamage) return {element};
        const double balance = element == ElementalDamage::Glitch ? 1.0 : kElementalDamageReduction;
        return {element, balance * elementalPetalScale(requiredMana > 0.0)};
    }

    /// Held at a fixed angle instead of orbiting. `has` distinguishes the
    /// petals pinned to 0 radians from the ones that simply orbit.
    bool hasFixedDirection = false;
    double fixedDirection = 0;

    /// Draw offset in the petal's own rotated frame. Both axes, because the
    /// reference translates by both after the rotation and a petal that
    /// declares only an X offset would otherwise be drawn on the ring centre.
    double visualOffsetX = 0;
    double visualOffsetY = 0;
    /// The petal is not drawn at all. Three entries express this in the JSON
    /// with a visualOffsetY of -1e100, which is a way of shoving the sprite
    /// off the world rather than a number anything should compute with.
    bool hidden = false;

    /// The `damageCooldown` key, or kPetalHitIntervalMillis (zero) when the
    /// petal declares none. Non-zero therefore means exactly what truthiness
    /// means in the reference: this petal is throttled -- per INSTANCE unless
    /// `damageCooldownPerMob` below says per victim.
    double damageIntervalMillis = kPetalHitIntervalMillis;
    /// The `damageCooldownPerMob` key: the `damageCooldown` window is kept
    /// per MOB rather than per petal instance, so one instance hits each mob
    /// it touches at most once a window but every mob of a clump in the same
    /// tick. Glass. Without it (glasss, infinity, prism) one instance lands
    /// one hit a window however many mobs it is sitting on.
    bool damageCooldownPerMob = false;

    double cameraZoom = 1.0; ///< < 1 zooms out
    double lightRadius = 0;
    std::string lightColor;
    Rgba lightColorRgba = kOpaqueWhite;

    /// A summoned mob. `petCount` is how many one petal keeps alive.
    std::string petMobId;
    std::uint16_t petMobIndex = kInvalidIndex;
    /// Parsed, and an unknown name warned about, but read by nothing: a pet
    /// takes the EQUIPPED petal's tier (PetalSystem::maintainPets), and no
    /// spawn path in the reference read this either.
    Rarity petMobRarity = Rarity::Common;
    int petCount = 1;
    /// A ROLLED summon: instead of naming a mob, each summon draws `petCount`
    /// to `petCountMax` pets, every one its own mob out of
    /// ContentRegistry::randomPetMobs(). Without a lifetime it is a squad as
    /// an egg's is, but one rolled whole, and rolled afresh only once the last
    /// of it is gone. The magic wand.
    bool petMobRandom = false;
    int petCountMax = 0;
    /// A TIMED summon: non-zero, each action hatches `petCount` fresh pets that
    /// last this long, on top of any still out, instead of keeping one squad
    /// topped up. Uncounted against the squad cap a plain egg has -- what
    /// limits them is `petManaCost` and the reload. It does not stack: only
    /// the best copy on the bar (bestCopySlot) summons. The magic stick.
    double petLifetimeMillis = 0;
    /// Mana one timed summon costs, before rarity: on the same doubling ladder
    /// as requiredMana. A summon that cannot be paid for is skipped until the
    /// next action; the petal itself still goes on the ring for free.
    double petManaCost = 0;
    /// The summon's own timer -- its "secondary reload" -- as a share of the
    /// petal's reload: how often a summoning petal on the ring hatches, which
    /// is not how long the petal takes to come back once broken. 1 (the
    /// default) keeps the two the same; the magic stick hatches four times a
    /// reload.
    double petSummonIntervalScale = 1.0;
    /// Flower extra health growth a tier (`maxHealthGrowth`). 0 keeps the usual
    /// passive curve; above 0, the common bonus (playerModifiers.maxHealth - 1)
    /// is multiplied by this once per tier: soil, cactus and poison cactus.
    double maxHealthGrowth = 0.0;
    /// Whether this petal summons anything, by name or by roll.
    /// Check the hatches pets.
    /// Time O(1), space O(1).
    bool hatchesPets() const { return petMobRandom || petMobIndex != kInvalidIndex; }
    /// What a rolled petal's next summon comes to, before its tier's multiples.
    /// Get the roll pet count.
    /// Time O(1), space O(1).
    int rollPetCount(Rng& rng) const {
        const int least = std::max(0, petCount);
        const int most = std::max(least, petCountMax);
        return least + static_cast<int>(rng.below(static_cast<std::uint32_t>(most - least + 1)));
    }

    double slowFactor = 1.0; ///< multiplies the victim's speed; 1 = none
    double slowDurationMillis = 0;

    double spongeDamageDurationMillis = 0;
    double attractionForce = 0;
    double webRadius = 0;
    RadiationSpec radiation;

    /// A shot of this petal WEAVES instead of flying straight: it is carried
    /// sideways about the bearing it was launched on, `waveFrequency` times a
    /// second, by `waveAmplitude` multiplied by the shot's OWN RADIUS. Zero
    /// amplitude is a straight shot, which is every petal but the wasp's
    /// missile.
    ///
    /// Stated against the shot's radius rather than in world units so that one
    /// number holds across the rarity ladder: an apex wasp's missile is four
    /// times the calibre of a common one and weaves four times as wide, which
    /// is the same picture at a different size. A figure in world units would
    /// read as a twitch at the top of the ladder.
    ///
    /// `waveFrequency` is the rate at the petal's STOCK calibre. A wavelength is
    /// speed over frequency, and the shape wants one proportional to the
    /// calibre: left to itself the frequency would hold the crossings where a
    /// common missile puts them while the amplitude grew past them, and the
    /// four-times-wider apex missile would buzz rather than draw the same curve
    /// larger. `ProjectileSpec::speed` is the same at every calibre, so the
    /// firing site divides this rate by the calibre to supply that growth.
    double waveAmplitude = 0;
    double waveFrequency = 0;

    /// False when the JSON gave no health pool at all. Such a petal is a pure
    /// modifier or an emitter and can never be broken; it is NOT a petal with
    /// zero health, which would break on the first tick.
    bool breakable = true;

    /// A skin-studio petal design, added at run time rather than loaded from
    /// petals.json (ContentRegistry::putCreationPetal). It is only ever
    /// obtained from a mob design's drop rows in the Custom mode: it is left
    /// out of the catalogue order and so of the gallery, the shop, the daily
    /// reward and every random-petal pool. `creationSkinId` is the catalogue
    /// id it was made from.
    bool creation = false;
    std::string creationSkinId;
    /// The design was deleted: copies already held still work, but no more
    /// of it drop.
    bool creationRetired = false;
};

// ---------------------------------------------------------------------------
// Derived per-rarity stats
// ---------------------------------------------------------------------------

/// A mob at one tier. Computed on demand: the whole table is a few multiplies,
/// and a precomputed mobs x tiers grid would only be a cache the loader has
/// to keep coherent.
struct MobStats {
    double health = 1;
    double damage = 0;
    /// Flat reduction applied to every direct hit this mob takes. Negative is
    /// legal and means the opposite -- see Armor in shared/ecs/components/combat.h.
    double armor = 0;
    double evasion = 0; ///< dodge chance, 0..1; see Evasion in shared/ecs/components/combat.h
    double radius = 0;  ///< world units
    double mass = 1;    ///< gardn's 1 + radius / 25; see bodyMassForRadius
    double speed = 0;   ///< world units per second
    /// Speed used ONLY while pursuing a target: MobConfig::chaseSpeed, or
    /// `speed` when the config states none. The mob still WANDERS at its
    /// authored speed -- folding the chase into `speed` makes an idle bee cross
    /// the screen. A slow scales `speed`, so a chase that bypasses it has to
    /// re-derive the same ratio.
    double chaseSpeed = 0;
    /// The stated bee cruise, world units per second; zero when the config
    /// states none. See MobConfig::cruiseSpeed.
    double cruiseSpeed = 0;
    /// What the mob moves at, wandering and pursuing alike, while it still
    /// wears its disguise (MobConfig::disguise); zero for a mob without one.
    double disguiseSpeed = 0;
    double xp = 1;
    double aggroRange = 0;
    double attackCooldownMillis = 0;
    double poisonPerSecond = 0;
    double poisonDurationMillis = 0;
    double visualScale = 1.0;
    double spawnWeight = 1.0;
    /// Some mob behaviours change by rarity (for example rare bees become
    /// neutral/retaliatory). This is derived alongside the numeric stats.
    AiKind ai = AiKind::Neutral;

    /// Moves on gardn's inertial integrator at THIS tier: the config's
    /// `gardn_ai`, or any neutral or hostile mob that walks. gardn runs every
    /// mob it has (tick_default_neutral, tick_default_aggro and the shooters)
    /// on that integrator, and a mob published raw goes from its drift to full
    /// chase speed in one tick and pivots on the spot. Derived per tier because
    /// the AI kind is: a rare bee is neutral and a common one passive. Chains
    /// are left out -- the head tows the body and keeps its own walk -- and so
    /// is a jumper (JumpSpec), whose jump is a fixed distance of its own.
    bool gardnMotion = false;

    /// True when an ambient group roll may produce this mob AT THIS TIER.
    ///
    /// False below `min_rarity`, which is how that rule is enforced everywhere
    /// at once: a spawner asks this and never has to know the rule exists.
    bool ambient = false;

    // Check whether the mob can spawn.
    // Time O(1), space O(1).
    bool spawnable() const { return ambient; }
};

/// A petal at one tier.
struct PetalStats {
    double damage = 0;
    double health = 0;
    /// Body damage granted to the wearer, scaled for this tier.
    double bodyDamage = 0;
    /// Armour stripped from the victim per hit, scaled for this tier.
    double armorReduction = 0;
    /// What one of this petal's armour stacks absorbs, scaled for this tier.
    /// Zero for every petal but root, and what marks a slot as one that
    /// prints a stack count on the loadout bar.
    double armorPerStack = 0;
    /// Armour the petal itself wears, scaled for this tier on petalStatScale.
    double petalArmor = 0;
    /// A claw's bonus against a victim above kClawCritHealthFraction, scaled
    /// for this tier.
    double critDamage = 0;
    /// Fraction of dealt damage healed back to the flower; flat by tier.
    double lifesteal = 0;
    double reloadMillis = kDefaultPetalReloadMillis;
    /// Zero for ordinary petals. A reflecting petal multiplies the incoming
    /// projectile's speed by this value while reversing its direction.
    double reflectionSpeedMultiplier = 0;
    /// Multiplier applied to reflected projectile and copied mob-body damage.
    /// Exact rarity overrides can exceed one. Zero for ordinary petals.
    double reflectionDamageMultiplier = 0;
    /// The share of a mob's body damage a copied body hit deals (Prism
    /// Mirror's melee): bodyDamageMultiplierByRarity, else the shot share.
    double reflectionBodyMultiplier = 0;
    /// The most one reflected shot or copied body hit may deal, on the petal
    /// damage ladder. Zero: uncapped (and every ordinary petal).
    double reflectionDamageCap = 0;
    double poisonPerSecond = 0;
    double poisonDurationMillis = 0;
    /// Flat across the ladder; see PetalConfig::extraPoisonMillis.
    double extraPoisonMillis = 0;
    /// Flat across the ladder; see PetalConfig::noHealDurationMillis.
    double noHealDurationMillis = 0;
    /// Flat across the ladder; see PetalConfig::burrowMillis.
    double burrowMillis = 0;
    double heal = 0; ///< burst heal per charge
    double healChargeMillis = 0;
    double passiveHealPerSecond = 0;
    /// A totem's: what its flower heals per second, this tier, for
    /// `killHealDurationMillis` after each mob it kills. Zero for every other
    /// petal.
    double killHealPerSecond = 0;
    double killHealDurationMillis = 0;
    /// Mana added to the wearer's pool while this petal is worn, this tier.
    double maxMana = 0;
    double mana = 0; ///< burst mana per charge
    double manaChargeMillis = 0;
    double passiveManaPerSecond = 0;
    /// What one spawn of this petal costs, this tier. See PetalConfig.
    double requiredMana = 0;
    /// What one timed summon costs, this tier. See PetalConfig::petManaCost.
    double petManaCost = 0;
    double knockback = 0;
    /// What this petal adds to the knockback its FLOWER takes, as a fraction:
    /// rubber's +0.3 a tier. Zero for every other petal.
    double flowerKnockback = 0;
    /// The share of every heal past its flower's max health that this petal
    /// turns into shield: amulet's +5% a tier. Zero for every other petal.
    double overhealShield = 0;
    /// What this petal adds to every heal its flower receives, as a share of
    /// the heal: basil's +20% at common and 5% more a tier. Zero for every
    /// other petal.
    double healBonus = 0;
    double manaRestoreBonus = 0; ///< Magic Basil's bonus to mana recovery
    /// The share a golden leaf takes off the reload of every petal on its
    /// bar, itself included: 2.5% a tier. Zero for every other petal. See
    /// barReloadCut.
    double reloadCut = 0;
    /// The shortest the Reload talent may take this petal's reload, 0 for
    /// none: a shovel below apex reloads slower than it keeps its flower
    /// underground. The bar's golden leaves still cut below it (ReloadScale).
    double minReloadMillis = 0;
    /// Pets added to the squad on top of the tier's multiple (rarityBuffs).
    int extraPets = 0;
    /// Glitch from eternal up: heals its wearer's pets on contact and no
    /// longer heals enemy mobs (rarityBuffs).
    bool healsOwnPets = false;
    /// The share a disc takes off every body collision its flower suffers:
    /// florr's 1 - 0.91^(tier+1), 9% at common. Zero for every other petal.
    double collisionResist = 0;
    /// A bandage's Undead: how long a killing blow leaves its flower standing
    /// before it dies after all -- florr's 1.5 s x 1.4^tier, 8.07 s at mythic
    /// -- and how long it then cannot be revived (florr's flat 30 s), and the
    /// share its body damage loses meanwhile (florr's flat 75%). Zero for
    /// every other petal.
    double undeadMillis = 0;
    double unrevivableMillis = 0;
    double undeadBodyDamageCut = 0;
    double shield = 0;
    double slowFactor = 1.0;
    double slowDurationMillis = 0;
    double webRadius = 0; ///< rarity-scaled field radius
    double spongeDamageDurationMillis = 0;
    double attractionForce = 0;
    double radius = 0; ///< world units
    /// The petal's `size` stat as authored. Several derived reaches are stated
    /// against it rather than against `radius` -- a projectile is half the
    /// firing petal's radius, a pollen puff is 6 x size, a wall resolve uses
    /// 20 x size -- and deriving them by dividing `radius` back out is how the
    /// two halved by the wrong scale went unnoticed.
    double size = 1;
    double visualScale = 1.0; ///< art only; flat across rarities
    double damageIntervalMillis = kPetalHitIntervalMillis;
    int count = 1;
    bool breakable = true;
    double cameraZoom = 1.0;
    PetalModifiers modifiers; ///< already scaled for this tier
};

/// The petal that splits its wearer in two, by id.
///
/// Named once here because three layers have to agree about it: the server's
/// splitter service, the client's loadout bar (which turns a click on the
/// slot into a UsePetal), and the tooltip that says so. The reference
/// identifies its special petals by id too -- see behaviourOf() in
/// server/systems/petals.cpp -- rather than by a flag in the JSON, because the
/// mechanic lives in code and a flag would only be a second place to forget.
inline constexpr const char* kSplitterPetalId = "splitter";

/// Whether this petal DOES something when its slot is clicked on the bar.
///
/// The TypeScript build reached the same action with a U+slot chord; this
/// client puts it on the tile itself, so the question "is this slot
/// clickable" has to be answerable on both ends of the wire -- the bar to know
/// whether a click is a use or the start of a drag, and the server to refuse a
/// UsePetal that names a slot holding an ordinary petal.
/// Check the petal is click to use.
/// Time O(bytes), space O(1).
inline bool petalIsClickToUse(const PetalConfig& config) {
    return config.id == kSplitterPetalId;
}

/// The petal that is put down on the ground instead of carried, by id.
inline constexpr const char* kWaxPetalId = "wax";

/// The petal the rest of the ring orbits instead of the flower, by id.
inline constexpr const char* kMoonPetalId = "moon";

/// Bramble waits on the ground until it lands a hit, then rides that mob.
inline bool petalLatchesOntoMobs(const PetalConfig& config) {
    return config.id == "bramble";
}

/// Whether this petal is a LOOSE BODY rather than a place on the ring.
///
/// A loose petal is spawned beside its flower and left there: it takes no
/// place on the ring, and is never sprung toward an orbit point or bent toward
/// a mob. Wax swings at nothing, the moon hits mobs pressed against it, and
/// Bramble can catch one mob at a time. Mobs that touch a loose petal bite it
/// on their own contact clock.
///
/// By id for the reason petalIsClickToUse is: the server, the wire and the
/// client's renderer all have to agree about it, and petals.json was shared
/// verbatim with the TypeScript build when this was written.
///
/// Only wax and the moon grow 30 units a tier (kLoosePetalRadiusPerTier).
/// Check the petal is loose body.
/// Time O(bytes), space O(1).
inline bool petalIsLooseBody(const PetalConfig& config) {
    return config.id == kWaxPetalId || config.id == kMoonPetalId || petalLatchesOntoMobs(config);
}

/// Whether this petal is the body its flower's RING orbits -- the moon.
///
/// A loose body (above) that the rest of the ring is laid out around in place
/// of the flower: every carried petal orbits it at the distance it would
/// orbit a flower that size, and a bubble popped on that ring throws it
/// rather than the flower. Worn petals (`noPhysics`) stay on the flower, and
/// a petal flying home to deliver a heal flies to the flower.
///
/// It does not stack: one flower has one moon however many are on the bar.
/// The highest tier among them is the one that comes out (the leftmost of
/// equals) and the others hold nothing (liveMoonSlotOf in
/// server/systems/petals.cpp).
/// Check the petal anchors ring.
/// Time O(bytes), space O(1).
inline bool petalAnchorsRing(const PetalConfig& config) {
    return config.id == kMoonPetalId;
}

/// Heaviest: the one petal a mob cannot push. Every other petal is drawn to a
/// mob near its place on the ring and rides its edge (attraction), so a mob
/// walking into the ring looks like it shoves the petals aside. Heaviest does
/// the opposite: it is never drawn off its place, and a mob that overlaps it
/// is moved out to its edge -- just far enough that the Heaviest is not
/// inside it; no knockback, unlike a jelly. By id for petalIsClickToUse's
/// reason.
inline constexpr const char* kHeaviestPetalId = "heaviest";
/// The magic form of Third Eye. Saves from before the rename hold it as
/// "magic_eye", which petalIndex() still resolves (kLegacyMagicEyePetalId).
inline constexpr const char* kMagicEyePetalId = "magic_third_eye";
inline constexpr const char* kLegacyMagicEyePetalId = "magic_eye";
// Check the petal shoves mobs.
// Time O(bytes), space O(1).
inline bool petalShovesMobs(const PetalConfig& config) {
    return config.id == kHeaviestPetalId;
}

/// The petal that becomes whatever is equipped to its left, by id.
inline constexpr const char* kMimicPetalId = "mimic";

/// The Universal awarded to the leader in Custom mode.
inline constexpr const char* kTerminalPetalId = "terminal";

/// Whether this petal copies the slot to its left rather than being itself.
/// By id for the reason petalIsClickToUse is.
/// Check the petal mimics left.
/// Time O(bytes), space O(1).
inline bool petalMimicsLeft(const PetalConfig& config) {
    return config.id == kMimicPetalId;
}

/// RAM's secret use: a mimic copying it comes out as a sawblade.
inline constexpr const char* kRamPetalId = "ram";
inline constexpr const char* kSawbladePetalId = "sawblade";

// The termite petals. Each one's rule lives in code, asked by id for the
// reason petalIsClickToUse is; the figures are florr's own, read out of its
// client (the tooltip builder and the petal classes' vtables).

/// What a plank's hit is multiplied by against a shot or another petal --
/// "Does 20x damage vs projectiles and petals".
inline constexpr double kPlankShotDamageScale = 20.0;
/// florr's dice (petal id 67): "Has a 5% chance of dealing 35x damage.
/// Chance increases by 4% per point in luck." Rolled per swing, per victim.
/// A luck point is luck above the neutral 1.0 (kNeutralSpawnLuck).
inline constexpr double kDiceChance = 0.05;
inline constexpr double kDiceChancePerLuck = 0.04;
inline constexpr double kDiceDamageScale = 35.0;
// Check the petal rolls dice.
// Time O(1), space O(1).
inline bool petalRollsDice(const PetalConfig& config) {
    return config.id == "dice";
}

/// florr's bean: "Deals more damage if there are no allied flowers around
/// you." An allied flower is another player within your view distance (the
/// user's rule, 2026-11-22): any other standing flower in your realm inside
/// the view rectangle your client reports (PlayerLocation::viewport, clamped
/// by the server), centred on you. Your own splitter half is you, not another
/// player. The x2 is a guess: florr settles the bonus on its server, so it is
/// not in its client (which gives the bean radius 7, health 12, a flat 2 s
/// reload -- and a client-side damage of 0).
inline constexpr double kBeanAloneDamageScale = 2.0;
// Check the petal hits harder alone.
// Time O(1), space O(1).
inline bool petalHitsHarderAlone(const PetalConfig& config) {
    return config.id == "bean";
}

// Check the petal shreds shots.
// Time O(1), space O(1).
inline bool petalShredsShots(const PetalConfig& config) {
    return config.id == "plank";
}

/// A carrot is a missile whose shot bounces off walls instead of flying over
/// them.
/// Check the petal shot bounces.
/// Time O(1), space O(1).
inline bool petalShotBounces(const PetalConfig& config) {
    return config.id == "carrot";
}

/// A tomato's hit grows the longer it has been out: florr's tooltip states it
/// as a range, 5 ~ 70 at common (14x), and the class carries a one-second
/// secondary period, which is the step it grows by here -- one more base hit
/// a second, so it is full grown 13 s after it spawned.
inline constexpr double kTomatoGrowthStepMillis = 1000.0;
inline constexpr double kTomatoMaxGrowth = 14.0;

// Get the petal grows over time.
// Time O(1), space O(1).
inline bool petalGrowsOverTime(const PetalConfig& config) {
    return config.id == "tomato";
}

/// What a tomato `ageMillis` old hits for, as a multiple of its base damage.
/// Get the tomato growth.
/// Time O(1), space O(1).
inline double tomatoGrowth(double ageMillis) {
    if (!(ageMillis > 0.0)) return 1.0;
    const double steps = std::floor(ageMillis / kTomatoGrowthStepMillis);
    return steps + 1.0 < kTomatoMaxGrowth ? steps + 1.0 : kTomatoMaxGrowth;
}

/// Rubber soaks the lightning aimed at its flower, as cotton soaks every hit.
/// Check the petal soaks lightning.
/// Time O(1), space O(1).
inline bool petalSoaksLightning(const PetalConfig& config) {
    return config.id == "rubber";
}

/// A relic's wearer shares the damage it takes with the other wearers in its
/// squad.
/// Get the petal shares flower damage.
/// Time O(1), space O(1).
inline bool petalSharesFlowerDamage(const PetalConfig& config) {
    return config.id == "relic";
}

/// An amulet turns part of its flower's overheal into shield.
/// Check the petal converts overheal.
/// Time O(1), space O(1).
inline bool petalConvertsOverheal(const PetalConfig& config) {
    return config.id == "amulet";
}

/// A basil makes every heal its flower receives land bigger -- florr's
/// "Increases all healing received".
/// Check the petal boosts healing.
/// Time O(1), space O(1).
inline bool petalBoostsHealing(const PetalConfig& config) {
    return config.id == "basil";
}

/// A golden leaf shortens the reload of every petal on its bar -- florr's
/// "seems to allow you to use your other petals even more", and its tooltip's
/// "Reload: -X%". Its own and other golden leaves' too (user's rule).
/// Check the petal cuts reload.
/// Time O(1), space O(1).
inline bool petalCutsReload(const PetalConfig& config) {
    return config.id == "golden_leaf";
}

/// A disc blunts the collisions its flower takes -- florr's "Reduces damage
/// taken from collisions with mobs and flowers". Worn, never out: florr gives
/// it no body on the ring, as it gives the relic none.
/// Check the petal resists collisions.
/// Time O(1), space O(1).
inline bool petalResistsCollisions(const PetalConfig& config) {
    return config.id == "disc";
}

/// How long a `rarity` mob of `config` stands Undead when struck down: a
/// straight line through `undead_common_ms` at Common and `undead_ms` at
/// Super, carried on past Super (user, 2026-10-22, the mummy beetle: "1
/// second at common and 30 seconds at super. The scaling is linear"; its
/// Super figure cut to 8 seconds 2026-10-23). Zero for a mob that names no
/// `undead_ms`.
/// Get the mob undead time in milliseconds.
/// Time O(1), space O(1).
double mobUndeadMillis(const MobConfig& config, Rarity rarity);

/// A bandage turns its flower Undead on a killing blow instead of letting it
/// die -- florr's "Delays death until expiration". Worn, never out: florr
/// gives it no body on the ring.
/// Check the petal delays death.
/// Time O(1), space O(1).
inline bool petalDelaysDeath(const PetalConfig& config) {
    return config.id == "bandage";
}

/// Whether a petal is switched off while its flower is Undead (a bandage
/// carrying it past a killing blow). The user's rule (2026-11-23, replacing
/// the 2026-11-11 one that held a splitter back whenever a bandage was merely
/// worn beside it): a splitter works beside a bandage as ever, but while the
/// bandage's effect is running the splitter fields nothing, cannot be
/// clicked, and a split flower is merged back -- the other half despawned --
/// so a bandage can never leave a spare body standing behind a dying one.
/// Check the petal disabled while undead.
/// Time O(bytes), space O(1).
inline bool petalDisabledWhileUndead(const PetalConfig& config) {
    return config.id == kSplitterPetalId;
}

/// A nazar takes most of a hit off its flower and pays a charge for it --
/// florr's "When the flower receives damage, reduces it by 98% and consumes a
/// charge". Out on the ring, unlike the worn family above: florr gives it a
/// reload, and the last charge is what sends it there. It has no health pool
/// and no damage (florr's tooltip hides both rows, slot 42), so charges are
/// the only thing that ever retires one.
/// Check the petal wards hits.
/// Time O(1), space O(1).
inline bool petalWardsHits(const PetalConfig& config) {
    return config.id == "nazar";
}

/// A privet is spent by the hit it lands, whatever it hit: florr gives it
/// no health pool and no damage (its object's +0x24/+0x28 are 0, and its
/// tooltip prints neither row), only a reload that shortens 0.7x a tier --
/// the bubble's shape, a petal whose whole cost is its reload. Here it keeps
/// a flat 1-point pool, so anything that touches it breaks it, and its
/// landing charges it the rest (CombatSystem::resolveMelee).
/// Check the petal spent on hit.
/// Time O(1), space O(1).
inline bool petalSpentOnHit(const PetalConfig& config) {
    return config.id == "privet";
}

/// What a petal's extra poison (privet's "Extra Poison: 0.2s") is multiplied
/// by at each tier, Common first. Gentle through super (+10% a rung, a little
/// more at ultra and super), then eternal and apex are the big jumps.
/// Universal and admin read the last entry.
inline constexpr double kExtraPoisonTierScale[] = {
    1.0, 1.1, 1.2, 1.3, 1.4, 1.5, 1.65, 1.8, 3.0, 5.0,
};
// Calculate the extra poison tier scale.
// Time O(1), space O(1).
/// A shovel puts its flower underground (Burrowed) when popped. florr's
/// slot 14 runs 15 s at common down to 2 s at tier 8, 1.625 s a tier.
/// Check the petal burrows.
/// Time O(1), space O(1).
inline bool petalBurrows(const PetalConfig& config) {
    return config.burrowMillis > 0.0;
}
inline constexpr double kShovelReloadMillis = 15000.0;
inline constexpr double kShovelReloadStepMillis = 1625.0;
/// The least a shovel below apex keeps its flower above ground between two
/// burrows, whatever its Reload talent: the talent never takes its reload under
/// its burrow time plus this (golden leaves still cut it). Apex has no floor.
inline constexpr double kShovelSurfaceMillis = 1000.0;
/// florr's Petal/Attribute/Charges, flat at every tier.
inline constexpr std::uint8_t kNazarCharges = 3;
/// What a warded hit still costs: florr's 98% off.
inline constexpr double kNazarHitScale = 0.02;

/// A yin yang turns its flower's ring by how many of them are worn, not by a
/// multiplier (PetalSystem::recomputeModifiers, after gardn's Flower.cc).
/// Check the petal cycles ring spin.
/// Time O(1), space O(1).
inline bool petalCyclesRingSpin(const PetalConfig& config) {
    return config.id == "yin_yang";
}

/// A yin yang that lands on a C++ turns it into a C-- (user's rule,
/// 2026-11-01). Combat sees the hit (CombatSystem::conversions); the spawner
/// makes the swap (SpawnSystem::convertMob).
/// Check the petal inverts cpp.
/// Time O(1), space O(1).
inline bool petalInvertsCpp(const PetalConfig& config) {
    return config.id == "yin_yang";
}
inline constexpr const char* kCppMobId = "c++";
inline constexpr const char* kCMinusMobId = "c--";

/// A divider that lands on a mob splits it. Combat sees the hit
/// (CombatSystem::divisions); the spawner makes the pieces
/// (SpawnSystem::divideMob), and the petal breaks only if it made them.
/// Check the petal divides mobs.
/// Time O(1), space O(1).
inline bool petalDividesMobs(const PetalConfig& config) {
    return config.id == "divider";
}

/// How many pieces a divider of this tier makes: "into two unless Apex rarity,
/// which divides into four". The tier is the PETAL'S, and the tiers above apex
/// divide as apex does.
/// Get the divider pieces.
/// Time O(1), space O(1).
inline int dividerPieces(Rarity tier) {
    return rarityIndex(tier) >= rarityIndex(Rarity::Apex) ? 4 : 2;
}

/// A divider divides mobs up to its own tier (user's rule, 2026-11-03). On
/// anything above, its hit is a shove like any other and the petal stays out.
/// Check the divider reaches.
/// Time O(1), space O(1).
inline bool dividerReaches(Rarity petalTier, Rarity mobTier) {
    return rarityIndex(mobTier) <= rarityIndex(petalTier);
}

/// A compass's needle points at the nearest apex mob in its realm (a map is
/// one biome, so that is the apex of the biome you are in), and holds still
/// while there is none (PetalSystem::compassBearing).
/// Check the petal is compass.
/// Time O(1), space O(1).
inline bool petalIsCompass(const PetalConfig& config) {
    return config.id == "compass";
}

/// A glitch compass's needle points at the nearest Square in its realm, or
/// failing that at the band whose roll runs luckiest. Each one worn also takes
/// glitchCompassApexCutMillis(rarity) off its biome's longest apex wait.
/// Check the petal is glitch compass.
/// Time O(1), space O(1).
inline bool petalIsGlitchCompass(const PetalConfig& config) {
    return config.id == "glitch_compass";
}

/// Either needle: aimed by the server, drawn unspun by the client.
/// Check the petal aims needle.
/// Time O(1), space O(1).
inline bool petalAimsNeedle(const PetalConfig& config) {
    return petalIsCompass(config) || petalIsGlitchCompass(config);
}

/// A cursor walks its flower's pets of its own tier or lower to the pointer instead of
/// letting them fight on their own (MobAiSystem::steerPet).
/// Check the petal controls pets.
/// Time O(1), space O(1).
inline bool petalControlsPets(const PetalConfig& config) {
    return config.id == "cursor";
}

/// The disguise. Worn on the active bar, it makes its flower look like one mob
/// rolled from the spawn band the flower stood in when the petal took effect
/// (GameServer::serviceDisguises, SpawnSystem::rollDisguise), and that mob's
/// own kind leaves the flower alone unless the flower hurts it first
/// (MobAiSystem) -- if the mob is of a lower tier than the petal, and ultra at
/// most. One of the petal's tier or above, or any super or higher, sees
/// through it (PlayerVisuals::fools). It takes effect once the petal has
/// served the reload an equip starts: 20 s, down to 1 s at universal. The look stays until the petal leaves the active bar or the
/// flower dies, wherever the flower goes in the meantime.
/// Check the petal disguises.
/// Time O(1), space O(1).
inline bool petalDisguises(const PetalConfig& config) {
    return config.id == "disguise";
}

/// The sacrifice: florr's "On death, summons a mob to fight again". Worn on
/// the active bar, it is spent when its flower dies on ground rough enough to
/// answer it, and a mob of that ground is summoned where the flower fell, at
/// the petal's tier (GameServer::offerSacrifice, SpawnSystem::summonSacrifice).
///
/// It comes from nowhere but the ground of Hel, one Apex at a time
/// (GameServer::serviceSacrificeSpawn): no mob drops it, a `random` drop row
/// never names it and the shop never sells it, because a sacrifice at a tier
/// the market deals in would be a super boss for a handful of stars.
inline constexpr const char* kSacrificePetalId = "sacrifice";
// Check the petal is sacrifice.
// Time O(bytes), space O(1).
inline bool petalIsSacrifice(const PetalConfig& config) {
    return config.id == kSacrificePetalId;
}

/// The Champion's Crown: florr's "Gives flowers around you a Super Basic. You
/// receive credit for damage dealt using it." Worn on the head (EquipCrown),
/// it takes no place on its wearer's ring and lends one Basic of the crown's
/// own tier to its wearer and to every flower within kCrownLendRadius, up to
/// kCrownMaxLoans in all, on that flower's own ring, for as long as it stays
/// in reach (PetalSystem::serveLentPetal). Whatever the lent petal takes off a
/// mob is entered in the mob's ledger under the crown's wearer -- the loot,
/// the XP and the mob's grudge are the wearer's -- while the fight itself, its
/// side and its floating numbers stay with the flower carrying it. The crown's
/// slot counts the lent Basics that are out.
///
/// florr keeps it in a battle royale castle, one per match. It is the
/// sacrifice's kind of petal here: no mob drops it, a `random` drop row never
/// names it and the shop never sells it (petalHasOwnSource).
inline constexpr const char* kChampionCrownPetalId = "champion_crown";
// Check the petal lends basic.
// Time O(bytes), space O(1).
inline bool petalLendsBasic(const PetalConfig& config) {
    return config.id == kChampionCrownPetalId;
}

/// What the crown lends. At the crown's own tier, by the user's rule
/// (2026-10-13) -- florr names a Super Basic outright, but has the crown at
/// eternal alone.
inline constexpr const char* kCrownLentPetalId = "basic";

/// The tier a crown of `crown` lends its Basic at: its own, except that the
/// Universal crown -- the one there is -- lends Apex ones (the user's rule,
/// 2026-11-26). The petal system serves this and the tooltip's {rarity}
/// names it.
/// Get the crown lent rarity.
/// Time O(1), space O(1).
inline Rarity crownLentRarity(Rarity crown) {
    return crown == Rarity::Universal ? Rarity::Apex : crown;
}

/// Whether the titan forges five apex of this petal into its universal.
/// The crown only drops and Terminal belongs to the Custom leader.
/// Check the titan may forge.
/// Time O(bytes), space O(1).
inline bool titanMayForge(const PetalConfig& config) {
    return !petalLendsBasic(config) && config.id != kTerminalPetalId;
}

/// How far a flower may stand from the crown's wearer, centre to centre, and
/// still be lent one. florr's figure is not in its client; this is a guess --
/// about half a screen, so "the flowers around you" are the ones in view.
inline constexpr double kCrownLendRadius = 600.0;

/// How many Basics one crown has out on loan at once, its wearer's own
/// included (the user's rule, 2026-10-13). A splitter's two halves are one
/// person and share the one allowance.
inline constexpr int kCrownMaxLoans = 25;

/// A petal the world hands out by a rule of its own, which every catalogue a
/// player could otherwise reach it through has to leave out: the shop, the
/// `random` drop rows, and the gallery's mirror of them.
/// Check the petal has own source.
/// Time O(bytes), space O(1).
inline bool petalHasOwnSource(const PetalConfig& config) {
    return config.ownSource || petalIsSacrifice(config) || petalLendsBasic(config);
}

/// The drop-row sentinel (mob_drops.json `itemType`) that hands out one
/// elemental stick, drawn per copy from every petal petalIsElementalStick
/// accepts. The magician's.
inline constexpr const char* kElementalStickDropId = "elemental_stick";

/// An `<element>_stick` -- fire_stick, water_stick, ... -- the petals an
/// `elemental_stick` drop row may become. They carry an element and are
/// ownSource, so that row is the one place a mob hands them out: a `random`
/// row and the shop still never name them. The Magic Stick has an element
/// too, but is an ordinary summoner and no ownSource petal, so it is not one.
/// Check the petal is elemental stick.
/// Time O(bytes), space O(1).
inline bool petalIsElementalStick(const PetalConfig& config) {
    static constexpr std::string_view kSuffix = "_stick";
    return config.ownSource && config.element != ElementalDamage::None &&
           config.id.size() > kSuffix.size() &&
           config.id.compare(config.id.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0;
}

/// Whether the world hands this petal out at this tier: at or above its
/// `minRarity`. What a drop, a `random` row, the shop and the gallery's
/// mirror of the drops all ask before they put one in front of a player.
/// Check whether the petal exists at this rarity.
/// Time O(1), space O(1).
inline bool petalComesAt(const PetalConfig& config, Rarity rarity) {
    return rarityIndex(rarity) >= rarityIndex(config.minRarity);
}

/// Whether every copy of this petal but the best one on the bar
/// (bestCopySlot) does nothing at all, and is drawn there as not loaded.
///
/// The moon, which would come out but is held back, and the worn petals whose
/// every effect is the best one's alone: a disc's cut, a bandage's Undead, a
/// crown's loans, a cutter's slam and a lightning cutter's strike, an
/// observer's zoom. A petal that does not stack but still comes out -- salt,
/// amulet, cursor, lotus, root -- is on the ring blocking and reloading all
/// the same, and is not one; nor is a worn petal with a share that stacks
/// (antennae's magnetism, a relic's health), nor the sacrifice, whose second
/// copy is the next death's.
///
/// By id for the reason petalIsClickToUse is.
/// Check the petal only best copy counts.
/// Time O(bytes), space O(1).
inline bool petalOnlyBestCopyCounts(const PetalConfig& config) {
    return petalAnchorsRing(config) || petalResistsCollisions(config) || petalDelaysDeath(config) ||
           petalLendsBasic(config) || config.id == "cutter" || config.id == "lightning_cutter" ||
           config.id == "observer";
}

// ---------------------------------------------------------------------------
// ContentRegistry
// ---------------------------------------------------------------------------

/// One mob group, as the mobs themselves define it.
///
/// Built by the loader out of every `groups` entry in mobs.json: the groups
/// are the union of the names used, in first-mention order, and a group's
/// members are the mobs that named it with the weight each gave.
struct MobGroup {
    std::string id;
    std::vector<MobGroupMember> members;
};

class ContentRegistry {
  public:
    /// Loads `mobs.json` and `petals.json` from one directory, and folds the
    /// directory's `mob_drops.json` and its maps -- `maps.json` and every map
    /// it names -- into contentHash(), so a client whose staged drop table or
    /// maps differ from the server's (a re-weighted drop, a moved pad, a
    /// renamed door) is refused at the handshake rather than showing what the
    /// server does not have. A directory with no drop table or no manifest
    /// folds nothing for it.
    ///
    /// On failure `errorOut` says what went wrong and the registry keeps
    /// whatever it already held -- a bad hot reload must not leave a running
    /// server with no content.
    /// Load the content registry.
    /// Time O(T), space O(S) (including loadFiles() and joinPath()).
    bool load(const std::string& dataDir, std::string& errorOut);

    /// The same, with both paths given explicitly and no maps folded in.
    ///
    /// Fails, rather than filling in a default, when an entry omits something
    /// mandatory: a mob's `xp` table or a petal's `price`. Both used to live
    /// outside these files -- XP in cpp/data/mob_xp.json, prices in a table in
    /// shop.h -- where an entry could simply be missing, and the fallback that
    /// covered for it (1 XP a tier, 10 stars) was indistinguishable from a
    /// number somebody chose.
    /// Load the files.
    /// Time O(n^2 + T), space O(n + S) (expected, amortized).
    bool loadFiles(const std::string& mobsPath, const std::string& petalsPath, std::string& errorOut);

    /// An out-of-range index yields a shared placeholder rather than undefined
    /// behaviour: these indices arrive from the wire, and a corrupt one must
    /// cost a wrong-looking mob, not the process.
    /// Look up the mob.
    /// Time O(1), space O(1).
    const MobConfig& mob(std::uint16_t index) const;
    // Look up the petal.
    // Time O(1), space O(1).
    const PetalConfig& petal(std::uint16_t index) const;

    // Get the mob index.
    // Time O(bytes), space O(bytes) (expected).
    std::uint16_t mobIndex(const std::string& id) const;
    // Get the petal index.
    // Time O(bytes), space O(bytes) (expected).
    std::uint16_t petalIndex(const std::string& id) const;

    // Get the mob count.
    // Time O(1), space O(1).
    std::size_t mobCount() const { return mobs_.size(); }
    // Get the petal count.
    // Time O(1), space O(1).
    std::size_t petalCount() const { return petals_.size(); }

    /// Every petal index in CATALOGUE order: petals.json's own key order, then
    /// the generated eggs in mobs.json's order. This is what the browser's
    /// `Object.keys(PETAL_CONFIG)` yields, and what any surface that lists
    /// petals must walk -- the indices themselves are sorted so that the wire
    /// stays stable, which is a different order and the wrong one to paint.
    /// Get the petal display order.
    /// Time O(1), space O(1).
    const std::vector<std::uint16_t>& petalDisplayOrder() const { return petalOrder_; }

    /// What a rolled summon (PetalConfig::petMobRandom) draws from, in the mob
    /// file's order: every mob whose egg can drop, as that egg hatches it.
    /// Whether one will fight is left to the summon to ask, because that moves
    /// with the tier -- a bee is passive at common and neutral from rare up.
    /// Choose a random pet mobs.
    /// Time O(1), space O(1).
    const std::vector<std::uint16_t>& randomPetMobs() const { return randomPetMobs_; }
    /// randomPetMobs() cut to the ones that fight at `rarity`. A passive pet
    /// will not, and it would hold a squad that is only rolled again once it
    /// has died.
    /// Choose a random pet fighters.
    /// Time O(mobs), space O(mobs) (amortized).
    std::vector<std::uint16_t> randomPetFighters(Rarity rarity) const;

    /// FNV-1a folded over the raw bytes of every content file both sides
    /// read, in a fixed order: mobs.json, petals.json, then (from load())
    /// mob_drops.json and the maps. Compared in the connect handshake.
    /// Get the content hash.
    /// Time O(1), space O(1).
    std::uint32_t contentHash() const { return hash_; }

    /// Everything the loader had to repair, one line each. Empty on clean
    /// data; the shipped data is not clean.
    /// Get the warnings.
    /// Time O(1), space O(1).
    const std::vector<std::string>& warnings() const { return warnings_; }

    // Check whether the content registry has loaded.
    // Time O(1), space O(1).
    bool loaded() const { return !mobs_.empty(); }

    /// Read out of a table worked out once at load, as petalStats() is: a mob
    /// at a tier is a page of ladders and id compares, and the server asks it
    /// for every mob body every tick (combat's contact gather alone).
    /// Get the mob stats.
    /// Time O(1), space O(1).
    const MobStats& mobStats(std::uint16_t index, Rarity r) const;
    /// On a chosen set of ladders: the Rift's for the Custom mode
    /// (scalingIn()), where a tier counts for far less.
    /// Get the mob stats.
    /// Time O(1), space O(1).
    const MobStats& mobStats(std::uint16_t index, Rarity r, StatScaling scaling) const;
    /// Initial Universal boss stats: ten times Apex health, twice its damage,
    /// and its ordinary size and speed. Later phases are per-entity state.
    /// Get the universal mob stats.
    /// Time O(1), space O(1).
    MobStats universalMobStats(std::uint16_t index) const;
    /// Read out of a table worked out once at load: what a petal fields at a
    /// tier is a page of ladders, pow()s and id compares, and the server asks
    /// it a few thousand times a tick -- each worn slot twice over just to
    /// fold the flower's modifiers.
    /// Get the petal stats.
    /// Time O(1), space O(1) (after fallback initialization).
    const PetalStats& petalStats(std::uint16_t index, Rarity r) const;
    // Get the petal stats.
    // Time O(1), space O(1) (after fallback initialization).
    const PetalStats& petalStats(std::uint16_t index, Rarity r, StatScaling scaling) const;

    /// The mob groups, in first-mention order. A map's spawn band names one of
    /// these, or a mob id; the group is looked up first, so a group and a mob
    /// sharing a name resolves to the group.
    /// Get the mob groups.
    /// Time O(1), space O(1).
    const std::vector<MobGroup>& mobGroups() const { return mobGroups_; }
    // Get the mob group count.
    // Time O(1), space O(1).
    std::size_t mobGroupCount() const { return mobGroups_.size(); }

    /// What this petal becomes in the hands of a flower wearing a magic orb,
    /// or kInvalidIndex for a petal with no magic form.
    ///
    /// Derived from the ids at load rather than authored anywhere: a petal
    /// called `magic_X` is the magic form of `X`. The one pairing the ids
    /// cannot state is the orb itself, which is what a ROSE becomes -- the two
    /// are the same petal on two different resources, a burst that charges in
    /// orbit and flies home, healing in one case and refilling the pool in the
    /// other. Adding a `magic_X` to petals.json is therefore all it takes to
    /// make X convert.
    /// Get the magic form.
    /// Time O(1), space O(1).
    std::uint16_t magicFormOf(std::uint16_t index) const {
        return index < magicForm_.size() ? magicForm_[index] : kInvalidIndex;
    }

    /// Whether this petal is some other petal's magic form -- a petal that is
    /// only ever OBTAINED by converting one, never dropped on its own.
    /// Check for a magic form.
    /// Time O(1), space O(1).
    bool isMagicForm(std::uint16_t index) const {
        return index < magicSource_.size() && magicSource_[index] != kInvalidIndex;
    }

    /// The ordinary petal this one is the magic form OF, or kInvalidIndex.
    /// The inverse of magicFormOf(), and what lets a surface that has measured
    /// the ordinary petal reuse the measurement: a magic petal is the same
    /// picture in another colour, down to the viewBox.
    /// Get the magic source.
    /// Time O(1), space O(1).
    std::uint16_t magicSourceOf(std::uint16_t index) const {
        return index < magicSource_.size() ? magicSource_[index] : kInvalidIndex;
    }

    /// The glitch orb's half of the same table: `glitch_X` is the glitch form
    /// of `X`, and `glitch_orb` is what a rose becomes. Adding a `glitch_X` to
    /// petals.json is all it takes to make X convert.
    /// Get the glitch form.
    /// Time O(1), space O(1).
    std::uint16_t glitchFormOf(std::uint16_t index) const {
        return index < glitchForm_.size() ? glitchForm_[index] : kInvalidIndex;
    }

    /// Whether this petal is some other petal's glitch form. As isMagicForm().
    /// Check for a glitch form.
    /// Time O(1), space O(1).
    bool isGlitchForm(std::uint16_t index) const {
        return index < glitchSource_.size() && glitchSource_[index] != kInvalidIndex;
    }

    /// The ordinary petal this one is the glitch form OF, or kInvalidIndex.
    /// Get the glitch source.
    /// Time O(1), space O(1).
    std::uint16_t glitchSourceOf(std::uint16_t index) const {
        return index < glitchSource_.size() ? glitchSource_[index] : kInvalidIndex;
    }

    /// Every mob with a `replace_chance` (MobConfig::replaceChance), in index
    /// order: what a band's roll may come out as instead of what it rolled.
    /// Listed once here so the spawner never walks the whole roster per spawn.
    /// Get the stand-in mobs.
    /// Time O(1), space O(1).
    const std::vector<std::uint16_t>& standInMobs() const { return standIns_; }

    /// The group `id` names, or kInvalidIndex.
    /// Get the mob group index.
    /// Time O(bytes), space O(1) (expected).
    std::uint16_t mobGroupIndex(const std::string& id) const;

    // --- Skin-studio mob designs ------------------------------------------
    //
    // The Custom mode's mobs are the Mob designs players publish in the skin
    // studio. Each one becomes a real mob type -- indexed, with stats at every
    // tier, drawn from its own SVG -- appended after the file's mobs, so every
    // system that takes a mob index takes one of these unchanged. They are
    // not content: no file holds them and they are not in contentHash(). The
    // server adds them as the catalogue changes and tells every client the
    // index each landed on (ServerMessage::CreationMobs), and the client puts
    // them at the same index, so both ends agree without the handshake.

    /// Puts design `skinId` at `index`: kInvalidIndex appends it, an index
    /// already holding a design replaces that one in place (an edit), and an
    /// index past the end pads the gap with retired blanks first (a client
    /// that missed a message). `entry` is creationEntry()'s mobs.json shape;
    /// its `groups` are ignored, so a design never joins a map's bands.
    /// Returns the index, or kInvalidIndex -- with `errorOut` -- for an entry
    /// that does not parse, a full table (kMaxCreationMobs), or an index that
    /// holds one of the file's mobs. A design already at another index is
    /// refused too, unless `relocate`: a client that met it under a server
    /// since restarted, which numbers them afresh -- the old index then
    /// becomes a retired blank. (A client never clears the designs instead:
    /// on the offline page it shares this registry with the server.)
    ///
    /// Every mob the entry names must be a live design (kCustomMobPrefix):
    /// the file's mobs are not linked. A design named before it was put --
    /// one published later, a mob a petal names (petals are put first) -- is
    /// linked when it is: every live design whose entry names the one put is
    /// parsed again in place (relinkCreations), on both ends alike.
    /// Store the creation mob.
    /// Time O(n + T), space O(bytes + nodes + S) (expected, amortized).
    std::uint16_t putCreationMob(std::uint16_t index, const std::string& skinId, const Json& entry,
                                 bool retired, std::vector<CreationDrop> drops, std::string& errorOut,
                                 bool relocate = false);
    /// Marks the design at `index` retired, or brings it back.
    /// Retire the creation mob.
    /// Time O(mobs * bytes), space O(bytes).
    void retireCreationMob(std::uint16_t index, bool retired);
    /// The index design `skinId` is at, or kInvalidIndex.
    /// Get the creation mob index.
    /// Time O(bytes), space O(1) (expected).
    std::uint16_t creationMobIndex(const std::string& skinId) const;
    /// How many mobs came from the files; designs are at this index and up.
    /// Count the mob types loaded from files.
    /// Time O(1), space O(1).
    std::size_t fileMobCount() const { return fileMobCount_; }
    /// What the reader warned about in the last design put (a key it
    /// ignored, a mob id it could not link), for the designer to hear.
    /// Get last creation warnings.
    /// Time O(1), space O(1).
    const std::vector<std::string>& lastCreationWarnings() const { return creationWarnings_; }
    /// Moves every time a design is put or retired, so a cache built per mob
    /// (the AI's drives, the drop tables) knows to rebuild.
    /// Get the creation revision.
    /// Time O(1), space O(1).
    std::uint32_t creationRevision() const { return creationRevision_; }

    /// The mob id a design is filed under: never one the files can use.
    /// Get the creation mob ID.
    /// Time O(bytes), space O(bytes).
    static std::string creationMobId(const std::string& skinId) { return kCustomMobPrefix + skinId; }

    /// putCreationMob's twin for a Petal design: the entry is creationEntry()'s
    /// petals.json shape, and the petal joins no catalogue order (see
    /// PetalConfig::creation). Same index rules, same refusals, same
    /// `relocate`; the table holds kMaxCreationPetals.
    /// Store the creation petal.
    /// Time O(n + T), space O(bytes + nodes + S) (expected, amortized).
    std::uint16_t putCreationPetal(std::uint16_t index, const std::string& skinId, const Json& entry,
                                   bool retired, std::string& errorOut, bool relocate = false);
    // Retire the creation petal.
    // Time O(T), space O(S) (including padCreationPetalBlanks()).
    void retireCreationPetal(std::uint16_t index, bool retired);
    // Get the creation petal index.
    // Time O(bytes), space O(1) (expected).
    std::uint16_t creationPetalIndex(const std::string& skinId) const;
    /// How many petals came from the files (eggs included); designs are at
    /// this index and up.
    /// Count the petal types loaded from files.
    /// Time O(1), space O(1).
    std::size_t filePetalCount() const { return filePetalCount_; }
    /// File content works in every realm. Only Custom may use a studio design,
    /// and only under its own kind's namespace. Retired copies already held in
    /// Custom remain usable, while blank slots never are.
    /// Check whether the mob is allowed in this realm.
    /// Time O(bytes), space O(bytes).
    bool mobAllowedIn(std::uint16_t index, Realm realm) const;
    // Check whether the petal is allowed in this realm.
    // Time O(bytes), space O(bytes).
    bool petalAllowedIn(std::uint16_t index, Realm realm) const;
    /// The petal id a design is filed under, what a drop row names it by, and
    /// its bag key.
    /// Get the creation petal ID.
    /// Time O(bytes), space O(bytes).
    static std::string creationPetalId(const std::string& skinId) {
        return kCustomPetalPrefix + skinId;
    }

    /// An out-of-range index yields a shared empty group, for the same reason
    /// mob() yields a placeholder: these indices come out of map files.
    /// Get the mob group.
    /// Time O(1), space O(1).
    const MobGroup& mobGroup(std::uint16_t index) const;

  private:
    std::vector<MobConfig> mobs_;
    std::vector<MobGroup> mobGroups_;
    std::unordered_map<std::string, std::uint16_t> mobGroupIds_;
    std::vector<PetalConfig> petals_;
    std::unordered_map<std::string, std::uint16_t> mobIds_;
    std::unordered_map<std::string, std::uint16_t> petalIds_;
    std::vector<std::uint16_t> petalOrder_;
    std::vector<std::uint16_t> randomPetMobs_;
    /// Petal index -> its magic form, or kInvalidIndex. See magicFormOf().
    std::vector<std::uint16_t> magicForm_;
    /// The reverse: a magic petal -> the ordinary one it is the form of.
    std::vector<std::uint16_t> magicSource_;
    /// As magicForm_ and magicSource_, for the glitch orb. See glitchFormOf().
    std::vector<std::uint16_t> glitchForm_;
    std::vector<std::uint16_t> glitchSource_;
    /// See standInMobs().
    std::vector<std::uint16_t> standIns_;
    /// Petal index -> petalStats() at every tier. See there.
    std::vector<std::array<PetalStats, kRarityCount>> petalStats_;
    /// Mob index -> mobStats() at every tier. See there.
    std::vector<std::array<MobStats, kRarityCount>> mobStats_;
    /// The same two tables on the Rift's ladders (StatScaling::Rift), kept in
    /// step with them everywhere they are written.
    std::vector<std::array<PetalStats, kRarityCount>> riftPetalStats_;
    std::vector<std::array<MobStats, kRarityCount>> riftMobStats_;
    std::vector<std::string> warnings_;
    std::uint32_t hash_ = 0;
    /// The designs' own id tables, by skin id: see kCustomMobPrefix.
    std::unordered_map<std::string, std::uint16_t> creationMobIds_;
    std::unordered_map<std::string, std::uint16_t> creationPetalIds_;
    /// Each design's entry as it was put, by index, and as compact text: what
    /// relinkCreations parses again, and searches for an id.
    struct CreationSource {
        Json entry;
        std::string text;
    };
    std::unordered_map<std::uint16_t, CreationSource> creationMobSources_;
    std::unordered_map<std::uint16_t, CreationSource> creationPetalSources_;
    std::size_t fileMobCount_ = 0;
    std::size_t filePetalCount_ = 0;
    std::uint32_t creationRevision_ = 0;

    /// Appends retired blank designs until there are `size` mobs: see
    /// putCreationMob.
    /// Pad the creation blanks.
    /// Time O(mobs * bytes), space O(bytes) (amortized).
    void padCreationBlanks(std::size_t size);
    /// What a design's entry may link to: the live mob designs (never the
    /// file's mobs), and every petal, the live petal designs included.
    /// `selfMob` / `selfIndex` add the design being put under its own id.
    /// Get the creation link mobs.
    /// Time O(ids * bytes), space O(bytes) (expected).
    std::unordered_map<std::string, std::uint16_t> creationLinkMobs(const std::string& selfMob,
                                                                    std::uint16_t selfIndex) const;
    // Get the creation link petals.
    // Time O(items + ids * bytes), space O(items + bytes) (expected).
    std::unordered_map<std::string, std::uint16_t> creationLinkPetals(const std::string& selfPetal,
                                                                      std::uint16_t selfIndex) const;
    /// A design's entry through the file's reader: false, with `errorOut`,
    /// for one that does not parse.
    /// Parse the creation mob.
    /// Time O(n + T), space O(nodes + bytes + S).
    bool parseCreationMob(std::uint16_t index, const std::string& skinId, const Json& entry,
                          MobConfig& out, std::string& errorOut,
                          std::vector<std::string>* warnings = nullptr) const;
    // Parse the creation petal.
    // Time O(bytes + T), space O(bytes + S).
    bool parseCreationPetal(std::uint16_t index, const std::string& skinId, const Json& entry,
                            PetalConfig& out, std::string& errorOut,
                            std::vector<std::string>* warnings = nullptr) const;
    std::vector<std::string> creationWarnings_;
    /// Parses again, in place, every live design other than `except` whose
    /// entry names `id`: see putCreationMob.
    /// Relink the creations.
    /// Time O(n^3 + T), space O(bytes + S).
    void relinkCreations(const std::string& id, std::uint16_t exceptMob, std::uint16_t exceptPetal);
    /// The same for petals: see putCreationPetal.
    /// Pad the creation petal blanks.
    /// Time O(petals * bytes + T), space O(bytes + S) (including petalPage()).
    void padCreationPetalBlanks(std::size_t size);

    /// The maps half of load(): see there.
    /// Combine the maps into hash.
    /// Time O(n^3 + T), space O(bytes + S).
    void foldMapsIntoHash(const std::string& dataDir);
};

/// The petal whose universal the titan forges out of five apex of
/// `petalIndex`: the one its `forgesInto` names (five apex Fragments make the
/// Universal Mjolnir), or itself. Both sides read it -- the server to forge,
/// the titan's panel to show what comes out and who holds it now.
/// Get the titan forge product.
/// Time O(bytes), space O(bytes).
inline std::uint16_t titanForgeProduct(const ContentRegistry& registry, std::uint16_t petalIndex) {
    if (petalIndex >= registry.petalCount()) return petalIndex;
    const std::string& into = registry.petal(petalIndex).forgesInto;
    if (into.empty()) return petalIndex;
    const std::uint16_t product = registry.petalIndex(into);
    return product < registry.petalCount() ? product : petalIndex;
}

/// The camera multiplier one worn petal asks for at `rarity`: below 1 pulls
/// the camera out, 1 leaves it alone. Ordinary zoom petals keep the browser's
/// 0.3 floor, so no tier can take the figure through zero and invert the
/// camera; antennae's explicit vision-range table reaches 10x (0.1) and is
/// exempt from it.
///
/// Shared because both sides have to agree about it. The client draws the
/// world this far out, and the server lets the client claim a viewport this
/// much bigger than the default one -- and streams, and wakes the spawn bands
/// for, exactly that much world. If the server has a different idea from the
/// client, it culls mobs the client is drawing.
/// Get the petal camera zoom.
/// Time O(1), space O(1).
double petalCameraZoom(const ContentRegistry& registry, std::uint16_t petalIndex, Rarity rarity);

/// What one bar slot actually equips: the petal it puts on the field, the tier
/// it is that petal at, and the tier whose reload it pays.
///
/// Terminal fields its current roll. A mimic is the petal to its LEFT
/// (including a rolled Terminal) at the mimic's own tier, reloading
/// on the left slot's reload -- so a legendary mimic beside a common rose is a
/// legendary rose that comes back as often as the common one does. A mimic
/// with nothing to its left (the row's first slot, or an empty neighbour) is
/// just a mimic.
struct EquippedPetal {
    std::uint16_t configIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
    Rarity reloadRarity = Rarity::Common;
    /// The ladders it is figured on (Loadout::scaling).
    StatScaling scaling = StatScaling::Normal;

    // Check whether the equipped petal is empty.
    // Time O(1), space O(1).
    bool empty() const { return configIndex == kNoPetal; }
};

/// Resolves slot `slot` of a bar. `slotAt(i)` returns slot i AS STORED -- its
/// petal index (kNoPetal for empty) and rarity, `reloadRarity` ignored -- or an
/// empty one for an index the bar does not have.
///
/// A template over the accessor because the server's Loadout and the client's
/// Profile hold the bar in two different shapes, and the rule must be one rule
/// on both: the server spawns and reloads by it, the client sweeps the slot's
/// reload wedge by it.
///
/// A run of mimics copies through: each is the first non-mimic to its left, at
/// its own tier, on that petal's reload. A run that reaches an empty slot or the
/// row's edge copies its leftmost mimic, which is itself. Bounded by the row,
/// so a mimic in the first column never reaches back into the row above it.
///
/// A mimic copying RAM is a sawblade instead, still at the mimic's tier and
/// reloading at RAM's -- the sawblade's reload at that tier, as a mimic pays
/// the reload of what it fields. Content with no sawblade leaves it a RAM.
/// Resolve the equipped petal.
/// Time O(items * bytes), space O(bytes).
template <class SlotAt>
EquippedPetal resolveEquippedPetal(const ContentRegistry& registry, int slot, SlotAt&& slotAt) {
    EquippedPetal self = slotAt(slot);
    self.reloadRarity = self.rarity;
    if (self.empty() || !petalMimicsLeft(registry.petal(self.configIndex))) return self;
    const int rowStart = slot - slot % kLoadoutActiveSlots;
    EquippedPetal source = self;
    for (int i = slot - 1; i >= rowStart; --i) {
        const EquippedPetal left = slotAt(i);
        if (left.empty()) break;
        source = left;
        if (!petalMimicsLeft(registry.petal(left.configIndex))) break;
    }
    std::uint16_t copied = source.configIndex;
    if (registry.petal(copied).id == kRamPetalId) {
        const std::uint16_t sawblade = registry.petalIndex(kSawbladePetalId);
        if (sawblade != kInvalidIndex) copied = sawblade;
    }
    return EquippedPetal{copied, self.rarity, source.rarity, self.scaling};
}

/// The triangle, which grows with every copy of itself on the active row
/// (triangleStackScale). Asked by id, as the other one-petal quirks are.
/// Check the petal stacks with copies.
/// Time O(1), space O(1).
inline bool petalStacksWithCopies(const PetalConfig& config) {
    return config.id == "triangle";
}

/// Slot `slot` of a flower's `loadout` as it is actually equipped. Every gameplay
/// read of the bar goes through this, so a mimic is the petal it copies to the
/// ring, the modifiers, the auras and the camera alike.
/// Get the equipped petal.
/// Time O(items * bytes), space O(bytes).
inline EquippedPetal equippedPetal(const ContentRegistry& registry, const Loadout& loadout, int slot) {
    // Look up the petal equipped in this slot.
    // Callback time O(1), space O(1).
    return resolveEquippedPetal(registry, slot, [&](int i) {
        if (i < 0 || i >= kLoadoutSlots) return EquippedPetal{};
        const LoadoutSlot& at = loadout.slots[static_cast<std::size_t>(i)];
        const auto index = at.terminalForm != kNoPetal ? at.terminalForm : at.configIndex;
        return EquippedPetal{index, at.rarity, at.rarity, loadout.scaling};
    });
}

/// Whether active slot `slot` holds a copy past its petal's limit
/// (PetalConfig::maxEquipped), counted from the left. Such a slot is worn like
/// any other but puts nothing on the ring.
/// Time O(items * items), space O(1).
inline bool petalPastLimit(const ContentRegistry& registry, const Loadout& loadout, int slot) {
    const EquippedPetal self = equippedPetal(registry, loadout, slot);
    if (self.empty()) return false;
    const int limit = registry.petal(self.configIndex).maxEquipped;
    if (limit <= 0) return false;
    int before = 0;
    for (int i = 0; i < slot; ++i) {
        if (equippedPetal(registry, loadout, i).configIndex == self.configIndex) ++before;
    }
    return before >= limit;
}

/// How many of the active row's slots field `configIndex`, as equipped -- a
/// mimic copying it counts, and so does one still reloading: it is worn.
/// Get the equipped copies.
/// Time O(items * bytes), space O(bytes).
inline int equippedCopiesOf(const ContentRegistry& registry, const Loadout& loadout,
                            std::uint16_t configIndex) {
    int copies = 0;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const EquippedPetal slot = equippedPetal(registry, loadout, i);
        if (!slot.empty() && slot.configIndex == configIndex) ++copies;
    }
    return copies;
}

/// The stats a resolved slot fields: the petal's at its tier, with the reload
/// taken from the tier it pays (resolveEquippedPetal).
/// Get the equipped petal stats.
/// Time O(1), space O(1).
inline PetalStats equippedPetalStats(const ContentRegistry& registry, const EquippedPetal& petal) {
    PetalStats stats = registry.petalStats(petal.configIndex, petal.rarity, petal.scaling);
    if (petal.reloadRarity != petal.rarity) {
        stats.reloadMillis =
            registry.petalStats(petal.configIndex, petal.reloadRarity, petal.scaling).reloadMillis;
    }
    return stats;
}

/// The share the golden leaves on a bar take off every reload on it, 0 when
/// it wears none. `equippedAt(i)` is active slot i as equipped (equippedPetal), so a
/// mimic beside a golden leaf is one too, at the mimic's tier.
///
/// They stack, each taking its share off what the others left -- 1 -
/// (1-a)(1-b), as talismans' evasion does -- so a bar of them closes on an
/// instant reload without ever reaching one. Worn rather than out, like the
/// amulet -- a broken leaf still cuts, so the bar's reloads do not change
/// under it as it breaks.
///
/// A template over the accessor for the reason resolveEquippedPetal is one:
/// the server sizes every reload by it and the client sweeps the bar's wedge
/// by it.
/// Get the bar reload cut.
/// Time O(1), space O(1).
template <class EquippedAt>
double barReloadCut(const ContentRegistry& registry, EquippedAt&& equippedAt) {
    double cut = 0.0;
    bool adminLeaf = false;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const EquippedPetal petal = equippedAt(i);
        if (petal.empty() || !petalCutsReload(registry.petal(petal.configIndex))) continue;
        adminLeaf = adminLeaf || petal.rarity == Rarity::Admin;
        cut =
            1.0 - (1.0 - cut) * (1.0 - registry.petalStats(petal.configIndex, petal.rarity).reloadCut);
    }
    // Admin petals already reload twice as fast. Their leaves share a
    // ceiling so stacking them cannot erase the remaining cooldown.
    return adminLeaf ? std::min(cut, 0.5) : cut;
}

/// What a flower's reloads are sized by: the Reload talent's multiplier,
/// floored at the petal's own minReloadMillis (the shovel), then the share its
/// bar's golden leaves take off (barReloadCut) -- which the server's slots,
/// the client's wedge and the tooltip must all agree on.
struct ReloadScale {
    double talent = 1.0;
    double barCut = 0.0;

    // Initialize the reload scale.
    // Time O(1), space O(1).
    ReloadScale(double talentScale = 1.0, double cut = 0.0) : talent(talentScale), barCut(cut) {}

    /// What `millis` of `stats`'s reload comes to. The floor bounds the
    /// talent only: the leaves cut after it, so they always shorten a
    /// shovel, even one whose reload already sits on its floor.
    /// Apply the reload multiplier.
    /// Time O(1), space O(1).
    double apply(const PetalStats& stats, double millis) const {
        return std::max(millis * talent, stats.minReloadMillis) * (1.0 - barCut);
    }
};

/// The slot holding the best copy of petal `configIndex` on the active row, or
/// -1 for a row with none. `equippedAt(i)` is active slot i as equipped
/// (equippedPetal), so a mimic copying the petal is a copy at the mimic's tier
/// and competes like any other.
///
/// The highest tier wins and the leftmost of equals breaks the tie, so the
/// answer depends on the bar alone -- not on which happened to reload first --
/// and does not move while the bar does not. For a petal that does not stack
/// (petalOnlyBestCopyCounts) it is the one copy that counts.
///
/// A template over the accessor for the reason barReloadCut is one: the server
/// lets only this moon out (liveMoonSlotOf), and the client draws every other
/// copy of such a petal as not loaded.
/// Get the best copy slot.
/// Time O(1), space O(1).
template <class EquippedAt>
int bestCopySlot(std::uint16_t configIndex, EquippedAt&& equippedAt) {
    int best = -1;
    Rarity held = Rarity::Common;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const EquippedPetal petal = equippedAt(i);
        if (petal.empty() || petal.configIndex != configIndex) continue;
        // Strictly higher, so the leftmost of equal tiers keeps it.
        if (best < 0 || rarityIndex(petal.rarity) > rarityIndex(held)) {
            best = i;
            held = petal.rarity;
        }
    }
    return best;
}

// ---------------------------------------------------------------------------
// Process-wide content
// ---------------------------------------------------------------------------

/// The loaded content. Reachable from anywhere so that a system does not have
/// to thread a registry reference through every call it makes; content is
/// immutable after load, so there is nothing to synchronise -- apart from the
/// skin-studio designs, which the game thread adds between ticks or messages
/// through mutableContent() (ContentRegistry::putCreationMob).
/// Get the content.
/// Time O(1), space O(1).
const ContentRegistry& content();
// Get the mutable content.
// Time O(1), space O(1).
ContentRegistry& mutableContent();

/// How many mob designs the registry holds at most. Room for them is reserved
/// at load, so adding one never moves a MobConfig a caller holds.
inline constexpr std::size_t kMaxCreationMobs = 2048;
/// How many petal designs the registry holds room for.
inline constexpr std::size_t kMaxCreationPetals = 1024;

/// Whether a mob may drop this petal through an ordinary drop row -- what a
/// `random` row draws from: no admin petal, no cutter, nothing handed out by a
/// rule of its own, no magic or glitch form, no egg of a mob that lays none,
/// and no skin-studio petal design.
/// Check the petal is mob loot.
/// Time O(bytes), space O(bytes).
bool petalIsMobLoot(const ContentRegistry& content, std::uint16_t petalIndex);
/// What a mob design's drop row may name: petalIsMobLoot(), or a petal design
/// that has not been deleted.
/// Check the petal is design drop.
/// Time O(bytes), space O(bytes).
bool petalIsDesignDrop(const ContentRegistry& content, std::uint16_t petalIndex);

/// Loads (or reloads) the process-wide registry. False leaves the previous
/// content in place and fills `errorOut`.
/// Load the content.
/// Time O(T), space O(S) (including load()).
bool loadContent(const std::string& dataDir, std::string& errorOut);

} // namespace flix
