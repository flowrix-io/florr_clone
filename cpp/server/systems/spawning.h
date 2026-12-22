#pragma once
// Map authors draw spawn bands. Each band's area and difficulty determine
// what lives there. Ground outside the bands stays empty.
//
// Keep distant mobs as LatentMob records. promoteLatent wakes them as a
// player approaches, and takeCensus puts them back to sleep where they
// stand. Bosses and target dummies stay awake. Only live mobs count
// toward the simulation cap.
//
// A kill reserves a replacement near the spot where the mob died. Moving
// that slot elsewhere would gradually empty busy corners of the map.
// Removed mobs get their slots back immediately. Kills have a delay.
//
// ModeSpawner handles the arena and maze separately.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "server/replication.h"
#include "server/systems/spawn_census.h"
#include "shared/core/types.h"
#include "shared/core/world.h"
#include "shared/game/components.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"
#include "shared/game/difficulty.h"
#include "shared/game/map_elements.h"
#include "shared/game/rarity.h"
#include "shared/game/terrain.h"

namespace flix {

// ---------------------------------------------------------------------------
// Components owned by this system
// ---------------------------------------------------------------------------

/// Bookkeeping for a mob the population controller owns.
///
/// Carrying it is what makes a mob "ambient". A pet, a boss placed by a
/// script, or anything else spawned outside this system has none, so it is
/// neither counted against the caps nor recycled out from under its owner.
struct AmbientMob {
    /// Last time the mob was inside any player's buffered viewport. Stamped at
    /// spawn, so a mob placed into an empty world still gets the full grace period rather
    /// than being recycled on the very next pass.
    double lastNearPlayerMillis = 0;
    /// The spawn band that owns this mob, or kInvalidIndex when nothing does.
    ///
    /// It is what makes a live mob and a latent record the same thing seen in
    /// two states: the band counts both against its target, and a mob nobody
    /// has been near goes back into THIS band's records rather than
    /// disappearing. kInvalidIndex is everything a band did not place -- a
    /// nest's escorts, a centipede's body, the arena and maze populations, a
    /// mob an operator conjured -- and such a mob is recycled the old way,
    /// destroyed outright, because no band is keeping a slot for it.
    std::uint16_t zone = kInvalidIndex;
    /// When this mob appeared relative to every other, counting up from one.
    /// What "the extra one" means when a biome holds two eternals (or two
    /// apexes): the later of them is the one that goes. A sequence rather
    /// than a time, because a band stocks dozens in one tick.
    std::uint64_t spawnOrder = 0;
};

/// A nest working through the escalating `spawn_waves` list in its config.
///
/// Distinct from Spawner, which repeats ONE child type on a timer: a wave is a
/// heterogeneous group and the list gets harder as it goes. Kept as its own
/// component rather than widened into Spawner because two mobs in the whole
/// data set have waves, and every other nest would carry the empty vector.
struct NestWaves {
    std::uint16_t mobIndex = 0; ///< the nest's own config, where the list lives
    /// The health the nest had when its bands were last weighed.
    ///
    /// A wave is released by DAMAGE, never by a clock: the band is a pure
    /// function of how much health is left, so an untouched hole stays silent
    /// and one big hit fires every band it crossed at once. That is the whole
    /// shape of the ant-hole fight.
    double previousHealth = 0;
    /// Deepest band released so far. Nothing is scheduled from it -- the band
    /// is recomputed from current health on every drop -- it is the nest's
    /// phase, for anything reporting on a hole.
    std::uint16_t nextWave = 0;
    /// The nest's damage ledger as it stood when it was last weighed, so the
    /// player who landed THIS tick's hit can be told apart from everyone who
    /// has ever chipped at it. A neutral mob the wave sends out turns straight
    /// on that player rather than waiting to be hit itself.
    std::vector<Bounty::Share> ledgerSeen;
    /// Live escorts from previous waves, pruned as they die. Holding handles
    /// rather than a count is what makes the brood survive a mob dying: a stale
    /// counter would leak the slot forever.
    std::vector<Entity> children;
};

// ---------------------------------------------------------------------------
// The latent population
// ---------------------------------------------------------------------------

/// A mob that EXISTS but is not simulated.
///
/// All but the handful of mobs somebody can actually see are one of these. It
/// is the whole reason the map can be full everywhere: the far side of the
/// world costs a few dozen bytes per mob and one distance test per population
/// pass, instead of an entity in every query the tick runs.
///
/// It holds what a record has to remember to become the same mob later, and
/// deliberately no more. The size jitter, the health, the wounds and the
/// aggro are NOT among them: a promoted record arrives whole and freshly
/// rolled, exactly as the mob it replaced used to when the recycler destroyed
/// it and the band grew another. The realm and the band are not stored either
/// -- a record lives inside the band that owns it, which knows both.
struct LatentMob {
    Vec2 position;
    /// Earliest time this record may come to life.
    ///
    /// Zero for the vast majority: a record placed where nobody was looking is
    /// ready the instant it exists, which is what makes an unvisited band full
    /// the moment somebody walks into it. It is only the replacement for a mob
    /// killed IN somebody's view that waits, and the wait is what stops a
    /// cleared screen refilling in front of the player who cleared it.
    double readyMillis = 0;
    std::uint16_t mobIndex = kInvalidIndex;
    Rarity rarity = Rarity::Common;
};

// ---------------------------------------------------------------------------
// Tuning
// ---------------------------------------------------------------------------

/// The DEFAULT buffered viewport: half a default screen (kViewportWidth x
/// kViewportHeight, gardn's 1920x1080 at camera zoom 0.9) plus 500 units of
/// buffer on each side. It is the box a mob has to be inside to count as seen,
/// and it is what decides which bands are worth waking.
///
/// A default, for a player whose client reported no viewport at all. The
/// reference sizes the keep-alive box off each client's OWN reported viewport
/// (src/server/playerState.ts:1041), so an ultrawide flower keeps a wider strip
/// of the map alive around it.
inline constexpr double kSpawnViewportHalfWidth = kViewportWidth * 0.5 + kViewportBuffer;
inline constexpr double kSpawnViewportHalfHeight = kViewportHeight * 0.5 + kViewportBuffer;

/// How far past the buffered viewport a latent mob is woken. It covers the
/// population pass's own cadence: a flower crosses a few hundred units between
/// passes, and a mob has to be alive before it is on screen rather than as it
/// arrives there. Anything faster than walking -- a bubble, a teleporter -- is
/// woken round between passes instead (SpawnSystem::wakeAhead).
inline constexpr double kLatentWakeMargin = 700.0;

/// How far past the WAKE box a live mob still counts as seen.
///
/// The hysteresis of the scheme, and it has to point this way round: the box
/// that keeps a mob awake is BIGGER than the box that wakes it, so nothing
/// woken is already outside it. It used to be the other way round. Every mob
/// woken in the strip between the two was put back to sleep at the end of its
/// grace period and woken again on the very next pass. A long grace period
/// hid that; a short one cannot.
inline constexpr double kLatentSleepMargin = 500.0;

/// The one hard ceiling: what a full server actually costs to SIMULATE. Every
/// path that creates an entity tests it, so a hundred bands in view cannot
/// between them put more than this in the world.
///
/// It says nothing about how many mobs the world holds: the map is stocked to
/// its own area whatever this is, and the rest of that population is latent.
///
/// 6000, up from 3000: at 3000 a busy server ran into it, and once it binds
/// nothing new wakes anywhere -- the zones players were standing in (the fire
/// ant and termite hells, the garden's ladybug pocket) read as empty. An
/// operator can still lower it live with `/admin set_max_enemies`.
inline constexpr int kMaxLiveMobs = 6000;

/// Every escort -- a hole's or a server's guard and waves, a queen's soldiers
/// -- comes up out of the CENTRE of whatever spawned it, this far off it on a
/// bearing of its own. Never zero: separation has no line between two mobs on
/// the same point, and a pair stacked exactly would chase the same flower as
/// one body for good. The child passes through its parent until it is clear
/// of it (HoleTether::emerging), so a queen is not shoved by her own brood.
inline constexpr double kEscortSpawnScatter = 1.0;

/// No spawn lands closer than this to ANY player, not just the one whose view
/// of the band made it fill. Two players standing together would otherwise
/// spawn into each other's laps.
///
/// Measured EDGE TO EDGE -- between the flower's hitbox and the body the mob
/// will grow -- rather than centre to centre. A centre gap that reads as
/// comfortable for an ant is nothing at all for an ultra whose body is a
/// hundred units across, and a mob that materialises already touching a flower
/// deals it body damage on the tick it appears, which is the whole complaint
/// this number answers. "The body it will grow" is the LARGEST its size roll
/// can give it, since the roll comes after the test; for a centipede it is the
/// whole body as well, laid out behind the head -- which is turned to face the
/// nearest flower when the bearing it rolled would lay the body across a lap.
///
/// Sized off the SCREEN rather than off the hitboxes: half a viewport is 540
/// units tall, so this is a little under half of that -- far enough that a mob
/// waking beside a flower is something the player sees coming and near enough
/// that the neighbourhood they are standing in still fills.
///
/// It is enforced at the moment an ENTITY appears, not only when the record
/// that will become one is written down: a replacement record waits seconds
/// before it may wake (kInViewRespawnMinMillis) and a flower covers 300 units
/// a second, so the distance the record was placed at says nothing about the
/// distance it wakes at.
// Raised from 250 (2026-12-21): mobs were still waking close enough to land
// on a flower before it could react.
inline constexpr double kMinSpawnDistance = 400.0;

/// A flower whose movement input has not changed for this long is AFK, and
/// gives up its lap: kMinSpawnDistance -- and the arena's and the maze's own
/// stand-offs -- stop counting it, so a band can put a mob down right on top
/// of it. That is what stops a parked flower farming a biome through its
/// petals: everything the band would otherwise only ever have walked into
/// range now also lands in it, at full size, without a gap to grow into.
///
/// Only the gap. A replacement in somebody's view still waits out its delay
/// (kInViewRespawnMinMillis), and an AFK flower still wakes, stocks and
/// charges luck like any other: it is the lap alone it has stopped earning.
/// One touch of the movement controls restores it (PlayerInput::stillMillis).
inline constexpr double kAfkMillis = 5.0 * 60.0 * 1000.0;

// Check the AFK for spawns.
// Time O(1), space O(1).
inline bool afkForSpawns(const PlayerInput& input) {
    return input.stillMillis >= kAfkMillis;
}

inline constexpr double kMinMobSpawnSpacing = 80.0;
inline constexpr double kPreliminarySpawnRadius = 20.0;

/// How long a mob NO BAND holds a slot for -- a nest's escort, an operator's
/// spawn, an arena or maze mob in an empty realm -- survives with nobody near
/// before it is destroyed. Destroyed is for good, so this is generous.
inline constexpr double kMobDespawnDelayMillis = 30000.0;

/// How long a BAND mob survives with nobody near before it goes back to being
/// a record where it stands.
///
/// Short, because nothing is lost: the record wakes as the same mob in the
/// same place the moment anyone comes back. Every second of it is paid in live
/// mobs nobody can see. A flower walking at 300 units a second leaves a trail
/// of everything it passed, and at 30 seconds a dozen roaming bots, or one
/// flower wearing a wide-view antennae, kept enough of those trails awake to
/// fill kMaxLiveMobs on their own.
inline constexpr double kLatentSleepDelayMillis = 3000.0;

/// The census runs on its own cadence rather than every tick: it is
/// O(mobs x players), and at the tick rate nothing about the population changes fast
/// enough to need it more often than this. The promotion pass rides with it,
/// which is what kLatentWakeMargin is sized against; between passes only a
/// flower that has outrun that margin is woken round (SpawnSystem::wakeAhead).
///
/// So does stocking: census, then top-up, then wake, all in one pass. A band
/// that is short -- a cold start, or an operator's killall -- is therefore
/// full again, and awake wherever somebody is looking, within one pass. There
/// is no per-pass allowance on either half: the first player onto an empty
/// server sees every band full on the first tick, rather than mobs trickling
/// in over half a minute.
inline constexpr double kPopulationIntervalMillis = 500.0;

/// Cadence a wave nest used to send on. Nothing in the server reads it any
/// more: a wave follows the hole's health, not a clock (see NestWaves). The
/// tests wait several of it out to show that a hole nobody is hitting sends
/// nothing however long it stands there.
inline constexpr double kNestWaveIntervalMillis = 15000.0;

/// Escorts one wave-nest is expected to have out at once. A hole is capped
/// nowhere -- every band it crosses fires in full -- so this bounds nothing in
/// the server; the tests use it as the slack a population bound allows for a
/// nest's brood on top of what the bands placed.
inline constexpr int kMaxNestChildren = 12;

/// How deep nesting may go. A nest whose escorts are themselves nests is legal
/// data and would otherwise recurse until the world ran out of memory.
inline constexpr int kMaxNestDepth = 2;

/// How far from where a mob was lost its replacement is placed.
///
/// The band's population is returned TO THE PLACE IT WAS TAKEN FROM, which is
/// what keeps the density even rather than merely the total right. Spread the
/// deficit uniformly over the outline instead -- these bands are tens of
/// millions of square units and a viewport is six -- and a player farming one
/// spot strips it while the far side of the same band quietly goes over
/// density: the map says it is full and the screen says it is empty.
///
/// About half a screen, so a replacement is near enough to restore the
/// neighbourhood and far enough not to appear on the exact spot the last one
/// died on.
inline constexpr double kRespawnScatter = 900.0;

/// How long a replacement for a mob killed inside somebody's viewport waits
/// before it may appear, rolled per record.
///
/// This is the old wave-and-trickle rhythm, restated where it belongs: the
/// window over which a cleared screen seeps back rather than snapping back.
/// It is the ONLY wait there is. A top-up -- a cold start, a killall -- is
/// ready the moment it is written wherever it lands, on screen or off,
/// because the map does not wait to be full.
///
/// It is the one number that trades the map's stated density against how a
/// fight feels, and the trade is arithmetic rather than taste: a screen holds
/// about five mobs at this density, and a player killing one every ten seconds
/// keeps (kill rate x mean delay) of its slots waiting at any moment. At the
/// old band's 4..45 seconds that was half the screen permanently empty. Kept
/// short enough that the dip is a dip rather than the normal state, and long
/// enough that nothing appears in the hole the last kill left.
///
/// 1..4 seconds, a third of the old 3..12: zones read as thin, and the wait
/// is the one knob that refills a cleared screen faster without stocking a
/// band past the density its area buys.
inline constexpr double kInViewRespawnMinMillis = 1000.0;
inline constexpr double kInViewRespawnMaxMillis = 4000.0;

/// Attempts allowed per placement before it gives up on this pass. A point in
/// a lake, in a wall or in somebody's lap is thrown away rather than nudged, so
/// this is what decides how thin a band over bad terrain goes.
inline constexpr int kZonePlacementAttempts = 60;

/// The density a full band is aimed at: the reference's 9000 mobs over its
/// 60000-unit square, which is what a band's target population is derived from
/// (and what mode_spawning.h sizes a maze corridor by), so a stocked band reads
/// as ordinary ground rather than as a pit.
inline constexpr double kTargetMobDensity = 9000.0 / (kWorldSize * kWorldSize);

/// The ground a mob can stand on inside an outline, in square world units:
/// every tile whose centre is inside it and open (Terrain::blocked), the same
/// test a band's placement makes. An empty `polygon` is `bounds` itself.
/// Open the ground area.
/// Time O(rows * columns + T), space O(S) (including zoneContains() and blocked()).
double openGroundArea(const Terrain& terrain, Realm realm, const Rect& bounds,
                      const std::vector<Vec2>& polygon);

/// How much more crowded the endless realm's sections of one biome stand than
/// the field's density alone makes them: the ant nests' tunnels are meant to
/// swarm. 1 for every other biome. Keyed by worldgen::BiomeInfo::id.
/// Get the endless biome crowding.
/// Time O(1), space O(1).
double endlessBiomeCrowding(const std::string& sectionBiome);

/// The population an ENDLESS section's band is aimed at: kTargetMobDensity
/// over its open ground, not over its outline. A generated section is cut by
/// biome, not drawn round where mobs can go, and in a tunnel biome most of
/// it is solid -- a fire ant hell's is about 8% open -- so sizing it by its
/// outline crammed the whole population into the tunnels at a dozen times
/// the density of ordinary ground. Rounded up, and zero only for a section
/// with no open tile at all, which could place nothing anyway.
///
/// `density` is the section's own multiplier on that (GeneratedSection::
/// density, 0.8 to 2): the realm's second noise field, thin ground and rare
/// swarms.
/// Get the endless band target.
/// Time O(T), space O(S) (including openGroundArea()).
int endlessBandTarget(const Terrain& terrain, Realm realm, const Rect& bounds,
                      const std::vector<Vec2>& polygon, double density = 1.0);

/// The tier at which a spawn is worth telling the whole server about, and at
/// which a mob is simulated wherever it stands. Supers, eternals and apexes are
/// events; everything below is scenery.
///
/// There is no boss PASS any more -- supers come from band difficulty, and a
/// difficulty-200 band is full of supers by design -- so this is a property of
/// the spawn that happened rather than of a scheduler.
inline constexpr Rarity kAnnouncedRarity = Rarity::Super;

/// A super is news only where supers are rare (user, 2026-11-13). On ground
/// where more than this share of spawns comes out a boss -- a band's chance of
/// rolling super or above at neutral luck, spawnChanceAtLeast(difficulty,
/// kAnnouncedRarity) -- a super is the band's ordinary stock and appears and
/// dies without a line in chat. The deep Ant Hell bands (102.5, 105, 130) are
/// the shipped ground past it; a difficulty-100 band is 2% and still announces.
///
/// Supers only. An eternal or apex is its biome's clock's to hand out, at most
/// one per cooldown however steep the band, so it is announced wherever it
/// stands. Ground no band covers rolls nothing and reads as 0%, so a console
/// super there, or in a map-less realm, still announces.
inline constexpr double kQuietBossChance = 0.03;

/// A boss whose spawn was not announced (kQuietBossChance), so its defeat is
/// not either: chat never mourns a boss nobody was told about. Set once at the
/// spawn and carried to whatever the mob turns or divides into, so the answer
/// is the ground it was born on, not the ground it happens to die on.
struct QuietBoss {};

/// The two tiers above super are not band difficulty's to hand out: a band's
/// roll stops at super, and a wild eternal or apex is a super spawn that a
/// BIOME'S CLOCK upgraded. Each biome keeps one clock per tier, and while a
/// clock is ready every super that biome spawns has kBossUpgradeChance of
/// coming out at that tier instead -- which starts the clock again. So these
/// are the least time between two of one biome's wild eternals (or apexes), not
/// a schedule: a ready clock waits for the biome's next super, and a biome
/// nobody is killing anything in spawns no supers to upgrade.
///
/// An APEX's wait has an end, though. The pass that first finds its clock ready
/// with no apex standing draws a window of kApexOverdueMin..MaxMillis, and a
/// biome still without one when that runs out is given one outright
/// (spawnOverdueApexes). An apex standing closes the window, so one that
/// outlives its own cooldown is not replaced the moment it dies: a fresh window
/// opens then. The window is kept in the database with the clock.
///
/// A mob placed any other way -- a console spawn, a nest's escorts -- is not a
/// band's super and is never upgraded. It is still HELD to the clock, though:
/// an eternal or apex that would appear in a biome while that biome's clock for
/// its tier is cooling down is refused outright, before it is an entity
/// (SpawnSystem::bossCooldownLeft, asked in spawnMobAt). The clock's own
/// upgrade only asks while it is ready, so the rule never stands in its way.
/// spawnMob itself charges nothing; the operator's console, alone among the
/// other paths, spends the clock for a boss it places (chargeBossClock), so an
/// admin's eternal counts as that biome's eternal for the next cooldown.
///
/// A biome holds at most ONE live eternal and ONE live apex, however they got
/// there. A clock whose tier is already standing in its biome does not roll
/// at all (it stays ready for when that one dies), and if two ever do stand
/// in one biome -- an operator's spawn on top of a wild one, say -- the one
/// that appeared later is despawned on the next population pass. Counted per
/// ANIMAL: a centipede's body segments share its tier and are not more of it,
/// and a player's pets are not wild at all.
///
/// An eternal's cooldown is fixed. An apex's is drawn afresh each time its clock
/// starts, uniformly between the two bounds below -- the upper one shortened by
/// glitchCompassApexCutMillis for every glitch compass worn in the biome at
/// that moment (SpawnSystem::apexCooldownMaxMillis), and never below the lower.
inline constexpr double kEternalSpawnCooldownMillis = 20.0 * 60.0 * 1000.0;
inline constexpr double kApexSpawnCooldownMinMillis = 1.5 * 60.0 * 60.0 * 1000.0;
inline constexpr double kApexSpawnCooldownMaxMillis = 2.5 * 60.0 * 60.0 * 1000.0;
/// What one worn glitch compass takes off its biome's longest apex wait: a
/// second at common, and a second more for each tier above (ten at apex).
inline constexpr double kGlitchCompassApexCutStepMillis = 1000.0;
// Get the glitch compass apex cut time in milliseconds.
// Time O(1), space O(1).
inline constexpr double glitchCompassApexCutMillis(Rarity rarity) {
    return kGlitchCompassApexCutStepMillis * static_cast<double>(rarityIndex(rarity) + 1);
}
inline constexpr double kBossUpgradeChance = 0.10;
inline constexpr double kApexOverdueMinMillis = 3.0 * 60.0 * 60.0 * 1000.0;
inline constexpr double kApexOverdueMaxMillis = 6.0 * 60.0 * 60.0 * 1000.0;

/// The sacrifice (petalIsSacrifice): what a flower that dies wearing one
/// summons, and where it will not.
///
/// florr's rule is "Cannot be used in low mob rarity areas". Here that is the
/// band under the corpse: one whose difficulty reads EPIC or above -- the tier
/// the band mostly spawns, which is the tier the minimap paints it
/// (dominantTierForDifficulty) -- takes the sacrifice, and anything gentler
/// turns it away and leaves the petal on the bar. Random ground such as Hel's
/// reads as its spread's mean, a shade past uncommon, so it is gentle. Ground
/// no band covers has nothing to summon from either.
inline constexpr Rarity kSacrificeGroundRarity = Rarity::Epic;

// Check the ground takes sacrifice.
// Time O(1), space O(1).
inline bool groundTakesSacrifice(double difficulty) {
    return rarityIndex(dominantTierForDifficulty(difficulty)) >= rarityIndex(kSacrificeGroundRarity);
}

/// A mob group member weighted under this in its own group is one of the
/// group's rare finds: C++ (0.01), C-- (0.0001), the shiny ladybug, the golden
/// leafbug, the sun, the tomb... Every ordinary member weighs 0.15 or more. A
/// band that says `noRareMobs` (the Infinite, worldgen::BiomeInfo) never rolls
/// one out of a group; naming one outright still does.
inline constexpr double kRareGroupWeight = 0.1;

// ---------------------------------------------------------------------------
// SpawnSystem
// ---------------------------------------------------------------------------

/// The most mobs the Custom realm ever holds, by any path: its crowd
/// (ModeSpawner, kCustomMaxMobs), the apexes, and every brood, summon and
/// death spawn its player-written designs bring with them.
inline constexpr int kCustomRealmMobCeiling = 400;

class SpawnSystem {
  public:
    /// What the last population pass saw. Read by tests and by anything that
    /// wants to report server load; the controller itself keeps no other state
    /// about the world, because the world is the state.
    struct Census {
        int mobs = 0;         ///< ambient mobs alive
        int latent = 0;       ///< stocked but not simulated
        int spawnedTotal = 0; ///< cumulative, since construction
        int despawnedTotal = 0;
        int promotedTotal = 0; ///< records brought to life
        int demotedTotal = 0;  ///< live mobs put back to records
    };

    /// One player's neighbourhood, as this system has to see it.
    ///
    /// The runtime hands the pass positions, and two of the reference's rules
    /// need more than a coordinate: the box that keeps a mob alive is the size
    /// the CLIENT reported (src/server/playerState.ts:1041), and the tier a
    /// band rolls is biased by the nearest flower's luck
    /// (src/server/enemySpawner.ts:855-869). Both live on the flower's own
    /// entity, so each position is paired back up with the player standing on
    /// it. A position matching no player -- a harness driving the spawner with
    /// bare coordinates -- keeps the reference's defaults, which is the
    /// 1920x1080 flower it assumes.
    struct Viewer {
        Vec2 position;
        /// The realm this flower is standing in. Two maps' coordinates overlap
        /// numerically, and a viewer filed under the wrong one would wake a
        /// second map because somebody was standing at the same numbers in the
        /// first.
        Realm realm = Realm::Overworld;
        /// Half the reported viewport plus the spawn buffer, per axis: the box
        /// a mob has to be inside to count as seen.
        Vec2 half{kSpawnViewportHalfWidth, kSpawnViewportHalfHeight};
        /// The middle of that box, from the flower (PlayerLocation::viewOffset).
        Vec2 viewOffset;
        Vec2 viewCentre() const { return position + viewOffset; }
        double luck = kNeutralSpawnLuck;
        /// The flower's own hitbox, which equipped size modifiers grow by up
        /// to several times. The spawn clearance is measured from its EDGE, so
        /// a giant flower keeps every spawn the same visible distance away as
        /// a small one rather than having them appear inside it.
        double radius = kPlayerBaseRadius;
        /// Gone kAfkMillis without touching its movement: no spawn keeps any
        /// distance from it. Still a viewer in every other respect.
        bool afk = false;
    };

    /// The live-mob ceiling this pass will not spawn past.
    ///
    /// A variable rather than kMaxLiveMobs directly because the admin console
    /// can raise or lower it at runtime (`/admin set_max_enemies`), which is
    /// the one knob an operator reaches for when a box is struggling. Every
    /// path that creates an entity tests it, so lowering it stops new mobs
    /// immediately and lets the existing population drain rather than culling
    /// anything. It does not shrink the map's population, only how much of it
    /// is awake at once.
    int mobCap = kMaxLiveMobs;

    /// Assigns the wire id for every entity this system creates.
    ///
    /// Null in a unit test, where nothing replicates. The runtime MUST point it
    /// at the server's one allocator: a mob without a NetId is simulated
    /// correctly and is invisible to every client, which is the most confusing
    /// possible failure.
    NetIdAllocator* netIds = nullptr;

    /// Every staged map's annotation layer, or null.
    ///
    /// Spawn bands are geography, and they are the only source of ambient mobs
    /// there is: every map is populated entirely by the bands its author drew.
    ///
    /// Null in a unit test and in any harness with no map to read -- and with
    /// no maps there are no bands, so such a harness gets an EMPTY world.
    /// Anything that wants mobs hands this a map with a band on it, or places
    /// them itself through spawnMob().
    const WorldMaps* worldMaps = nullptr;
    /// Which realms are stocked. Null stocks every one; a server of a sharded
    /// game stocks only the biomes it was given.
    const HostedRealms* hosted = nullptr;
    /// Forgets every record a realm's bands hold -- what sleeps in them, what
    /// the last census counted, what is owed back. The realm has just gone to
    /// another server, which stocks it from nothing.
    /// Forget the realm.
    /// Time O(items + zones * mobs + T), space O(S) (including removeIf()).
    void forgetRealm(Realm realm);

    /// A boss the last pass admitted, for whoever owns the chat channel.
    ///
    /// Every path that creates a mob reports through here -- a band stocking
    /// itself, a nest, the arena, an operator's console -- so there is exactly
    /// one place a boss can come from as far as the rest of the server is
    /// concerned, and no way to add a spawn path that quietly appears without
    /// a word. The reference announces supers and eternals with a per-player
    /// line whose wording depends on where that player is standing; this
    /// system has no view of the socket list, so it reports rather than
    /// broadcasts. Anything below kAnnouncedRarity -- an ultra included -- is
    /// deliberately silent and never appears here.
    struct BossSpawn {
        /// The boss itself, so the runtime can hand the bot controller
        /// something it can follow rather than a coordinate that is already
        /// stale. Alive when it is queued; check before use, because a boss
        /// can die before the queue is drained.
        Entity entity = NULL_ENTITY;
        std::uint16_t mobIndex = 0;
        Rarity rarity = Rarity::Super;
        Vec2 position;
        /// The map it appeared on. A band on ANY staged world map announces --
        /// difficulty is what makes bosses now, and every map has difficulty --
        /// so `position` is only comparable with a player's after this matches.
        Realm realm = Realm::Overworld;
    };
    /// Drained by the runtime. Bounded rather than unbounded, so a server that
    /// never drains it keeps the newest announcements instead of growing.
    std::vector<BossSpawn> bossSpawns;

    /// `players` is every flower with a body -- bots included, because a bot
    /// standing in a band is something the band has to be awake for. The
    /// BANDS do not care: every band is stocked to its full population whether
    /// or not anybody is anywhere near it. What the list decides is which of
    /// that population is awake, and the census keeps a mob in another realm
    /// alive for as long as anyone is in that realm at all -- the arena and the
    /// maze are populated by ModeSpawner, whole, not by viewport and not by
    /// band.
    /// Update spawn zones and populate visible areas.
    /// Time O(zones + mobs * viewers + T), space O(mobs + zones + S) (on census ticks, including spawning).
    void run(World& world, const Terrain& terrain, const ContentRegistry& content,
             const std::vector<RealmPoint>& players, Rng& rng, double nowMillis, double dt,
             CommandBuffer& commands);

    /// What this tick's dead mobs leave behind, read before the reaper takes
    /// them: a `death_spawn` mob, at the dead one's tier, rolled at its
    /// chance (the tomb's mummy), and a mob's `remains_ms` -- its opened
    /// shell, lying where it fell for that long. Also ages the remains already
    /// lying about and clears the ones whose time is up.
    /// Update the answer deaths.
    /// Time O(entities * items + mobs + T), space O(S).
    void answerDeaths(World& world, const Terrain& terrain, const ContentRegistry& content,
                      const std::vector<Entity>& dead, Rng& rng, double nowMillis, double dt,
                      CommandBuffer& commands);

    /// Places one mob, with its nest escorts if it has any, and returns it.
    /// NULL_ENTITY when `mobIndex` names nothing, or when it is an eternal or an
    /// apex its biome's clock is not ready for (bossCooldownLeft).
    ///
    /// `position` is a request, not a promise: it is pushed out of the terrain
    /// before use, so a caller may hand over a point in a wall and still get a
    /// mob standing somewhere legal.
    ///
    /// A boss placed this way announces itself like any other, which is what
    /// makes "every boss is announced" a property of the system rather than of
    /// each caller.
    ///
    /// `clockGated` false lets an eternal or apex past a cooling biome clock: a
    /// dungeon's queen (DungeonSystem::populate) is her nest's, not the biome's.
    /// Spawn the mob.
    /// Time O(T), space O(S) (including spawnMobAt()).
    Entity spawnMob(World& world, const Terrain& terrain, const ContentRegistry& content,
                    std::uint16_t mobIndex, Rarity rarity, Vec2 position, Realm realm, double nowMillis,
                    Rng& rng, bool clockGated = true, std::optional<double> facing = std::nullopt,
                    MobSpawnOptions options = {});

    struct UniversalCandidate {
        std::uint16_t mobIndex = kInvalidIndex;
        Realm realm = Realm::Overworld;
    };
    /// Native mobs in regular biomes with Ultra ground, regardless of the
    /// process's hosted mask or the mob's usual band. The controller filters
    /// reachable realms and mobs with Eternal reward pools.
    /// Get the universal candidates.
    /// Time O(n^3 + T), space O(zones * types + S) (amortized).
    std::vector<UniversalCandidate> universalCandidates(const ContentRegistry& content);
    /// The only entry point that admits a Universal mob. Chooses open ground
    /// in the native biome's Ultra zone (the dominant difficulty tier, as on
    /// the minimap), or fails without falling back to another band. The
    /// controller owns permission and cooldown.
    /// Spawn the universal mob.
    /// Time O(zones^2 + zones * types + T), space O(zones + S) (amortized).
    Entity spawnUniversalMob(World& world, const Terrain& terrain, const ContentRegistry& content,
                             std::uint16_t mobIndex, Realm realm, double nowMillis, Rng& rng);
    /// Authorized operator placement at the server-held flower position.
    /// Spawn the universal mob here.
    /// Time O(T), space O(S) (including rebuildZones() and spawnMobAt()).
    Entity spawnUniversalMobHere(World& world, const Terrain& terrain, const ContentRegistry& content,
                                 std::uint16_t mobIndex, Vec2 position, Realm realm, double nowMillis,
                                 Rng& rng);
    /// One designated Eternal helper of the root's own species. Unlike a
    /// natural nest escort it is not held to Ultra and never owns rewards.
    /// Spawn the universal helper.
    /// Time O(T), space O(S) (including spawnMobAt()).
    Entity spawnUniversalHelper(World& world, const Terrain& terrain, const ContentRegistry& content,
                                Entity root, Vec2 position, double nowMillis, Rng& rng);

    /// Turns `mob` into an `into` where it stands: a C++ a yin yang landed on
    /// becomes a C-- (CombatSystem::conversions). The old body is destroyed,
    /// not killed, so it pays out nothing; the new one is the same animal
    /// carried on -- its tier, place, facing and share of health, its damage
    /// ledger (whoever hit it is still owed its loot, and is who it turns
    /// on), its band slot and place in the spawn order, a dungeon's claim on
    /// it -- and is never announced, as the boss it was already was.
    ///
    /// NULL_ENTITY, with `mob` left as it was, when it is dead or gone, or is
    /// more than one body: a chain, a ring of seeds or a nest's brood would be
    /// left with nothing to answer to.
    /// Convert the mob.
    /// Time O(items + spawns + T), space O(items + spawns + S).
    Entity convertMob(World& world, const Terrain& terrain, const ContentRegistry& content, Entity mob,
                      std::uint16_t into, double nowMillis, Rng& rng);

    /// Splits `mob` into `pieces` mobs where it stands: what a divider does
    /// (CombatSystem::divisions). Every piece is the same mob at the same tier,
    /// holding its share of the whole (DividedMob), standing clear of the
    /// others. The mob that was hit is one of them, so its band slot and net id
    /// carry on; the rest hold no slot, and are never announced, as the boss it
    /// was already was.
    ///
    /// False, with `mob` left as it was, for a mob that is dead or gone, a pet
    /// or a piece already, more than one body (a chain, a ring of seeds, a
    /// nest), a fixture, an eternal or an apex (a biome holds one of each, and
    /// cullExtraTopBosses would take the extras and their health with them), or
    /// when the pieces would pass mobCap.
    /// Divide the mob.
    /// Time O(n^2 + T), space O(items + pieces + S) (amortized).
    bool divideMob(World& world, const Terrain& terrain, const ContentRegistry& content, Entity mob,
                   int pieces, double nowMillis, Rng& rng);

    /// What came of a sacrifice. Anything but Summoned placed nothing and
    /// spent nothing: the petal stays on its flower's bar.
    enum class SacrificeOutcome : std::uint8_t {
        Summoned,
        NoBand,    ///< no band covers the spot: nothing lives here to answer
        LowGround, ///< the band cannot roll kSacrificeGroundRarity (a Universal: not Ultra)
        Taken,     ///< an eternal/apex of that tier already stands in the biome
        NoMob,     ///< the band names nothing that can be summoned
        Prestige,  ///< an eternal/apex asked for in a prestige biome
    };
    struct Sacrifice {
        SacrificeOutcome outcome = SacrificeOutcome::NoBand;
        Entity mob = NULL_ENTITY;
        /// What will be summoned, once planned: the mob and its tier.
        std::uint16_t mobIndex = kInvalidIndex;
        Rarity rarity = Rarity::Common;
    };

    /// The first half of summonSacrifice: every check, and the roll for which
    /// mob, with nothing placed and no clock spent. Summoned here means "will
    /// summon `mobIndex` at `rarity`". The ritual uses this at the flower's
    /// death and summons the mob kSacrificeRitualMillis later.
    /// Plan the sacrifice.
    /// Time O(zones + types + T), space O(S).
    Sacrifice planSacrifice(World& world, const ContentRegistry& content, Rarity rarity, Vec2 at,
                            Realm realm, Rng& rng);

    /// The second half: places a planned summon, past a cooling clock, and
    /// spends that clock. NULL_ENTITY if it could not be placed.
    /// Spawn the sacrifice.
    /// Time O(T), space O(S) (including spawnMobAt()).
    Entity spawnSacrifice(World& world, const Terrain& terrain, const ContentRegistry& content,
                          const Sacrifice& plan, Vec2 at, Realm realm, double nowMillis, Rng& rng);

    /// A sacrifice spent at `at`: one mob of the band covering that spot,
    /// rolled from the band's own distribution, at `rarity` (held to the
    /// ladder, so a universal sacrifice summons an apex), placed where the
    /// flower fell.
    ///
    /// The one path past a cooling boss clock: the petal itself is the
    /// rationing, Hel handing out one at a time. It still keeps the biome to
    /// one eternal and one apex -- refused while one of that tier stands -- and
    /// it spends the clock as the console's spawn does, so the summon counts
    /// as the biome's boss for the next cooldown.
    /// Summon the sacrifice.
    /// Time O(T), space O(S) (including planSacrifice() and spawnSacrifice()).
    Sacrifice summonSacrifice(World& world, const Terrain& terrain, const ContentRegistry& content,
                              Rarity rarity, Vec2 at, Realm realm, double nowMillis, Rng& rng);

    /// What a Disguise petal makes a flower look like: one mob of the band
    /// covering `at`, as that band's own spawn would roll it -- the tier off
    /// the band's difficulty at neutral luck and stopped at super, a prestige
    /// twin's a tier up, the type from the band's table at that tier, raised
    /// to the mob's own floor. Never a permanent fixture or a stand-in.
    /// kInvalidIndex in `mobIndex` when no band covers `at` or it names
    /// nothing at the tier rolled. Places nothing and spends no clock.
    struct Disguise {
        std::uint16_t mobIndex = kInvalidIndex;
        Rarity rarity = Rarity::Common;
    };
    // Roll for the disguise.
    // Time O(zones + T), space O(1).
    Disguise rollDisguise(const ContentRegistry& content, Vec2 at, Realm realm, Rng& rng);

    /// The apex endless section biome `biome` fields, or kInvalidIndex: the
    /// first stand-in that exists only at apex (`min_rarity: apex`), has an
    /// apex `replace_chance` -- the chance a ready clock's apex comes out as
    /// it -- and whose `replace_biomes` names `biome` outright. A stand-in of
    /// a lower floor (the magician, the folder) or one that replaces
    /// everywhere (the square) claims nothing, so the rest of an endless
    /// realm keeps no apex.
    /// Get the endless apex mob.
    /// Time O(mobs + T), space O(1) (including replacesIn()).
    static std::uint16_t endlessApexMob(const ContentRegistry& content, const std::string& biome);

    /// A random open point inside one of `realm`'s bands -- ground mobs live
    /// on, and so ground a flower can reach. False when the realm has no band
    /// or every try landed in a wall. Where Hel's sacrifice is put down.
    /// Choose a random band point.
    /// Time O(zones + T), space O(S) (including zoneContains() and blocked()).
    bool randomBandPoint(const Terrain& terrain, Realm realm, Rng& rng, Vec2& out) const;

    /// What triggerSpawn did, and why not when it did nothing.
    struct TriggeredSpawn {
        enum class Outcome : std::uint8_t {
            Placed,
            /// None of the realms has a band this process runs.
            NoBand,
            /// An eternal or apex already stands in the biome; a second would
            /// only be culled (cullExtraTopBosses).
            BossStanding,
            /// An eternal or apex asked of a prestige twin.
            Prestige,
            /// Every band tried was crowded, walled in or under a flower.
            NoRoom,
        };
        Outcome outcome = Outcome::NoBand;
        Entity entity = NULL_ENTITY;
        std::uint16_t mobIndex = kInvalidIndex;
        Rarity rarity = Rarity::Common;
        Realm realm = Realm::Overworld;
        Vec2 at;
    };
    /// For the console (`/admin triggerspawn`): one `rarity` mob placed now by
    /// a band of one of `realms` (one biome's maps), as that band's own spawn
    /// would place it -- the band drawn by how much of that tier it grows, a
    /// point in its outline clear of every flower, the band's own mob for the
    /// tier (its super's, above super). Unlike a band's spawn it is awake at
    /// once, over and above the band's population and the mob cap, and past
    /// a cooling boss clock; an eternal or apex restarts that clock as a wild
    /// one does. Never a square or magician stand-in: the operator asked for
    /// the biome's own mob.
    /// Trigger the spawn.
    /// Time O(zones + bands + T), space O(zones + S) (amortized).
    TriggeredSpawn triggerSpawn(World& world, const Terrain& terrain, const ContentRegistry& content,
                                const std::vector<Realm>& realms, Rarity rarity, Rng& rng,
                                double nowMillis);

    /// The weighted type roll over ONE mob group: each member's weight, over
    /// the members that exist at this tier.
    ///
    /// kInvalidIndex when the group is empty, unknown, or admits nothing at
    /// this tier -- all three are "no spawn this attempt" rather than a
    /// fallback, because a fallback here would put one map's mobs on another.
    ///
    /// `noRare` leaves out the members weighted under kRareGroupWeight.
    /// Choose the group mob.
    /// Time O(members), space O(1).
    std::uint16_t chooseGroupMob(const ContentRegistry& content, std::uint16_t group, Rarity rarity,
                                 Rng& rng, bool noRare = false) const;

    /// The rarity one mob spawns at on difficulty-`difficulty` ground: the
    /// difficulty curve's own roll (shared/game/difficulty.h), then raised to
    /// the mob's own min_rarity floor.
    ///
    /// The floor is the mob's, not the ground's: `evil_centipede` does not
    /// exist below rare, so asking difficulty 0 for one still gets a rare.
    /// Get the roll rarity.
    /// Time O(1), space O(1).
    static Rarity rollRarity(const MobConfig& config, double difficulty, double luck, Rng& rng);

    /// How dangerous the ground at `at` is: the difficulty of the first band
    /// covering it, and zero anywhere else.
    ///
    /// Zero is not "the default tier of open ground" -- open ground grows
    /// nothing at all now -- it is the answer for a point no band claims, which
    /// is the honest reading of "nothing here was ever rolled". The band fill
    /// does not call this (it has its band in hand and reads its difficulty
    /// directly); it is the query anything JUDGING a mob against the ground it
    /// stands on asks.
    /// Look up the difficulty at the given position.
    /// Time O(zones * vertices), space O(1).
    double difficultyAt(Realm realm, Vec2 at) const;

    // Get the census.
    // Time O(1), space O(1).
    const Census& census() const { return census_; }

    /// How many mobs stand on the map without being simulated, and what and
    /// where they are.
    ///
    /// The world is not the whole state any more -- most of the population is
    /// in here -- so anything asserting on how full the map is, or reporting
    /// it to an operator, has to read both. `latentAt` walks every band, which
    /// is a diagnostic price, not a tick price.
    /// Get the number of latents.
    /// Time O(zones), space O(1).
    int latentCount() const;
    /// Every record in `realm`, appended to `out` with the band it belongs to.
    struct LatentSite {
        Vec2 position;
        std::uint16_t mobIndex = kInvalidIndex;
        Rarity rarity = Rarity::Common;
        double difficulty = 0.0;
    };
    // Update the latent sites.
    // Time O(zones * mobs), space O(zones * mobs) (amortized).
    void latentSites(Realm realm, std::vector<LatentSite>& out) const;

    /// One biome's two boss clocks: the earliest server time a super it spawns
    /// may be upgraded to an eternal, and to an apex. See
    /// kEternalSpawnCooldownMillis.
    ///
    /// Keyed by the map's `biome`, not by realm, so two maps filed under one
    /// biome share one clock. The ready times are meaningless until
    /// `scattered`: a biome's clocks are dealt out on the first pass that sees
    /// it (scatterBossClocks), because that pass is where the time is known.
    ///
    /// `eternalStanding` / `apexStanding`: a whole wild animal of that tier is
    /// alive in the biome, or a sacrifice of that tier is still drawing its
    /// pentagram there, as of the last noteStandingBosses. What the save
    /// reads to hand a cooldown back when a restart is about to take that
    /// boss away unkilled.
    ///
    /// `apexDueMillis`: when a ready apex clock stops waiting for a super and
    /// the biome is given its apex. Zero while no window is open -- the clock
    /// is cooling, or an apex stands. See kApexOverdueMinMillis.
    struct BiomeBossClock {
        std::string biome;
        double eternalReadyMillis = 0;
        double apexReadyMillis = 0;
        double apexDueMillis = 0;
        bool scattered = false;
        bool eternalStanding = false;
        bool apexStanding = false;
    };
    /// Every staged map's biome, in map order. Mutable so a test or an
    /// operator can wind a clock on; the list itself is the system's.
    /// Get the boss clocks.
    /// Time O(1), space O(1).
    const std::vector<BiomeBossClock>& bossClocks() const { return bossClocks_; }
    // Get the boss clocks.
    // Time O(1), space O(1).
    std::vector<BiomeBossClock>& bossClocks() { return bossClocks_; }

    /// How long a `rarity` mob must still wait before it may appear in
    /// `realm`'s biome: what is left on that biome's clock for an eternal or an
    /// apex. Zero for every other tier, for a ready clock, and for a realm no
    /// staged map claims -- the arena, the maze, a harness with no maps --
    /// which is not a biome and keeps no clock. Anything above zero is a spawn
    /// spawnMobAt refuses.
    /// Get the boss cooldown left.
    /// Time O(1), space O(1).
    double bossCooldownLeft(Rarity rarity, Realm realm, double nowMillis) const;

    /// True when `realm` is a prestige twin, where no eternal or apex may
    /// stand by any path (spawnMobAt refuses one outright).
    /// Check the prestige realm.
    /// Time O(1), space O(1).
    bool prestigeRealm(Realm realm) const;
    /// Whether `realm` is an endless realm (shared/game/generated_map.h).
    /// Check the endless realm.
    /// Time O(1), space O(1).
    bool endlessRealm(Realm realm) const;

    /// The centre of the band in `realm` whose roll runs luckiest: its
    /// difficulty's tier value plus the drift the luck it is charged to adds
    /// (the flower nearest its centre, as a band's spawn is charged). The one
    /// nearest `from` on a tie. False when `realm` has no band. What a glitch
    /// compass with no Square to find points at.
    /// Get the luckiest band centre.
    /// Time O(zones * viewers), space O(1).
    bool luckiestBandCentre(Realm realm, Vec2 from, Vec2& out) const;

    /// The longest apex wait `slot`'s biome draws right now: the plain
    /// kApexSpawnCooldownMaxMillis, less glitchCompassCutMillis, never under
    /// the minimum.
    /// Get the apex cooldown maximum time in milliseconds.
    /// Time O(1), space O(1).
    double apexCooldownMaxMillis(std::uint16_t slot) const;

    /// What the glitch compasses worn (equipped in the active row) by flowers
    /// standing in `slot`'s biome take off its longest apex wait, as of the
    /// last pass: glitchCompassApexCutMillis of each one's rarity, summed.
    /// Get the glitch compass cut time in milliseconds.
    /// Time O(1), space O(1).
    double glitchCompassCutMillis(std::uint16_t slot) const {
        return slot < glitchCompassCut_.size() ? glitchCompassCut_[slot] : 0.0;
    }

    /// Starts `realm`'s biome clock for `rarity` over from `nowMillis`, exactly
    /// as the clock's own upgrade does once the boss it made is standing. For
    /// the console: an admin's eternal or apex spends the clock a wild one
    /// would have. Nothing for any other tier or for a realm with no clock.
    /// Charge the boss clock.
    /// Time O(1), space O(1).
    void chargeBossClock(Rarity rarity, Realm realm, double nowMillis);

    /// Sets every clock's `eternalStanding` / `apexStanding` from the live
    /// population and the sacrifice rituals still drawing their pentagram.
    /// The population pass does this every half second, and every database
    /// save again, so what reaches the disk is never half a second stale. A
    /// boss or ritual already queued on `commands` for destruction is gone.
    /// Note the standing bosses.
    /// Time O(n^2), space O(1).
    void noteStandingBosses(World& world, const CommandBuffer& commands);

    /// Seeds the stream the boss clocks are scattered and rolled from. Theirs
    /// alone, so an upgrade roll never moves what the world's own stream hands
    /// every other spawn.
    /// Set up the boss clocks.
    /// Time O(1), space O(1).
    void seedBossClocks(std::uint64_t seed) { bossRng_.reseed(seed); }

    /// Hands `biome` the ready times a previous run left in the database, in
    /// THIS run's server clock. Such a clock is never scattered: it carries on
    /// from where it stood, ready or cooling, rather than being dealt a fresh
    /// wait. Held until the biome's slot is made if no zone has asked for it
    /// yet, so a biome no staged map names never gains a slot from here. A zero
    /// `apexDueMillis` is no window: one opens on the first pass that wants it.
    /// Restore the boss clock.
    /// Time O(clocks * bytes), space O(bytes) (amortized).
    void restoreBossClock(const std::string& biome, double eternalReadyMillis, double apexReadyMillis,
                          double apexDueMillis = 0);

  private:
    /// Whether the Custom realm holds fewer than kCustomRealmMobCeiling mobs.
    /// Find the custom room.
    /// Time O(mobs), space O(1).
    bool customRoomFor(World& world, double nowMillis);
    int customAlive_ = 0;
    double customCountedAt_ = -1.0;

    /// One `spawn` shape, its population, and the part of that population that
    /// is not currently a mob.
    struct SpawnZone {
        /// The outline's bounding box: what the viewport test and the point
        /// sampler both work in.
        Rect bounds;
        /// The outline itself, or empty when the zone is a plain rectangle.
        /// Copied off the map element rather than pointed at it, because these
        /// zones outlive nothing but they are rebuilt from a MapData the system
        /// does not own.
        std::vector<Vec2> polygon;
        /// How dangerous this band is; what every spawn inside it is rolled
        /// against. See shared/game/difficulty.h.
        double difficulty = 0.0;
        /// Which map this band belongs to. Bands are gathered from every
        /// staged map, so this is what keeps one map's band from stocking
        /// another's identical coordinates.
        Realm realm = Realm::Overworld;
        /// What this band spawns: the element's weighted `mobs` rows resolved
        /// to indices, in the same order -- a group index when the name is a
        /// group, a mob index when it is a mob, and kInvalidIndex when the
        /// content defines neither. Empty when the band names nothing:
        /// chooseRegionMobAt then decides (the region under the point, then
        /// the map's `defaultMobGroup`).
        ///
        /// Resolved once when the zones are built rather than per spawn: the
        /// lookup is a hash probe per row and a busy band rolls several times
        /// a second.
        struct ResolvedRow {
            std::uint16_t group = kInvalidIndex;
            std::uint16_t mob = kInvalidIndex;
            double weight = 1.0;
        };
        std::vector<ResolvedRow> resolved;
        /// The population this band is aimed at: kTargetMobDensity over the
        /// area of its own outline, or exactly ONE when the band is singular.
        /// `latent.size() + liveMobs` is measured against it, and the band
        /// stocks itself until they meet.
        int targetMobs = 1;
        /// This band holds one mob however big it is drawn, and rolls that
        /// mob's position over the whole outline again when it dies rather
        /// than handing the slot back where it fell. See MapElement::singular:
        /// the shape is one creature's range, not a patch of ground.
        bool singular = false;
        /// MapElement::respawnMillis: the in-view wait for a killed mob's
        /// replacement, or negative for the usual roll.
        double respawnMillis = -1.0;
        /// Index into bossClocks_: the biome of the map this band is drawn on.
        /// kInvalidIndex on a prestige twin, which keeps no clock.
        std::uint16_t biome = kInvalidIndex;
        /// The name of that biome, which a twin has as well: it keeps no
        /// clock, but it is still the place it is (MobConfig::replacesIn).
        std::string biomeName;
        /// Drawn on a prestige twin (shared/game/prestige.h): every roll
        /// comes out a tier higher, never past super, and is never upgraded.
        bool prestige = false;
        /// A band of an ENDLESS realm (shared/game/generated_map.h), whose
        /// supers are its stock, as a prestige twin's are: each one sleeps when
        /// nobody is near like any band mob, is never announced (nor its
        /// defeat), and is never upgraded into an eternal. Unlike a twin,
        /// nothing is rolled a tier higher. The realm's one boss clock hands
        /// out only the apexes `apexMob` names.
        bool supersAreStock = false;
        /// An endless band's own section biome (worldgen::BiomeInfo::id,
        /// "jungle"), where `biomeName` is the realm's ("infinite"). Empty
        /// for a band drawn on a map.
        std::string sectionBiome;
        /// The apex an endless band fields, or kInvalidIndex: the stand-in
        /// that claims its section biome BY NAME (SpawnSystem::endlessApexMob;
        /// the Lurker, in the Infinite's Jungle). Such a band's super may come
        /// out that mob, at apex, when the realm's apex clock is ready -- or
        /// overdue -- as a biome's super comes out its apex; every other
        /// endless band's supers stay stock.
        std::uint16_t apexMob = kInvalidIndex;
        /// No rare finds here: a group row leaves out its members weighted
        /// under kRareGroupWeight, and no stand-in takes a roll's place.
        /// GeneratedSection::noRareMobs -- the Infinite's sections.
        bool noRareMobs = false;
        /// A section of an ENDLESS realm (shared/game/generated_map.h): its
        /// GeneratedSection::key, or 0 for a band drawn on a map. Such a band
        /// exists only while somebody is near it (refreshEndlessZones).
        std::uint64_t endlessKey = 0;
        /// An endless band's slot nobody is near any more: no outline, no
        /// population, skipped by everything, waiting to be reused.
        bool retired = false;
        /// This band's share of the world that is not simulated. Held HERE
        /// rather than in one flat list because both hot questions are per
        /// band: "is this band worth walking at all" is one rectangle test
        /// against the viewports, and "is this band full" is a size().
        std::vector<LatentMob> latent;
        /// Live mobs this band placed, as of the last census. Stale by up to
        /// one census between passes, which self-corrects: an over-count
        /// delays a replacement by half a second, an under-count is spent on a
        /// record the next census absorbs.
        int liveMobs = 0;
    };

    // Bind the spawn system to the world.
    // Time O(1), space O(1).
    void bind(World& world);

    // Get the universal mob types.
    // Time O(regions + mobs + T), space O(S).
    std::vector<std::uint16_t> universalMobTypes(const ContentRegistry& content, const SpawnZone& zone,
                                                 const Vec2* position = nullptr);

    /// Pairs each position the caller handed over with the flower standing on
    /// it. The list stays the caller's -- it decides WHO the population is
    /// kept awake for -- and this only fills in what a bare coordinate cannot
    /// say.
    /// Gather the viewers.
    /// Time O(players * viewers + bodies), space O(players) (amortized).
    void gatherViewers(World& world, const std::vector<RealmPoint>& players);
    /// Fills glitchCompassCut_: what the glitch compasses each biome's flowers
    /// wear this pass take off its longest apex wait.
    /// Count the glitch compasses.
    /// Time O(clocks + bodies + bytes), space O(clocks + bytes).
    void countGlitchCompasses(World& world, const ContentRegistry& content);

    /// Counts what is alive, refreshes every mob's "last seen by somebody"
    /// stamp, and puts the ones nobody has been near for the grace period back
    /// into their band's records. It also rebuilds the placement record the
    /// stocking pass spaces itself against, which is why it runs before one,
    /// and notes the band mobs that have VANISHED since the last census (see
    /// returnVanished).
    /// Count the mobs in each spawn band.
    /// Time O(mobs * viewers + cellRefs + T), space O(mobs + cellRefs + S) (including placement checks).
    void takeCensus(World& world, const ContentRegistry& content, const std::vector<Viewer>& viewers,
                    double nowMillis, CommandBuffer& commands);
    // Run the nests.
    // Time O(n^3 + T), space O(entities + S) (amortized).
    void runNests(World& world, const Terrain& terrain, const ContentRegistry& content, Rng& rng,
                  double nowMillis);
    /// What a mob's wands do (MobWandRing): each squad rolled afresh once the
    /// last of it is gone, and whatever a caster leaves behind sent after it.
    /// Run the wand rings.
    /// Time O(n^3 + T), space O(n^2 + S) (amortized).
    void runWandRings(World& world, const Terrain& terrain, const ContentRegistry& content, Rng& rng,
                      double nowMillis, CommandBuffer& commands);
    // Expire the escorts.
    // Time O(entities), space O(1).
    void expireEscorts(double dt, CommandBuffer& commands);

    /// Tops every spawn band up to the population its own area buys, wherever
    /// it is and whoever is looking, in ONE pass however much it is short.
    /// THE ONLY ambient spawn path there is: a point no band covers is never
    /// sampled by anything, so it never grows a mob.
    /// Stock the spawn zones.
    /// Time O(zones * items + T), space O(S) (including stockZone()).
    void stockSpawnZones(World& world, const Terrain& terrain, const ContentRegistry& content,
                         const std::vector<Viewer>& viewers, Rng& rng, double nowMillis);

    /// Why a band is placing a mob, which decides where it goes and when it
    /// may wake.
    enum class Slot : std::uint8_t {
        /// The band is short: anywhere in its outline, ready at once. A cold
        /// start, and whatever a returned slot could not place.
        TopUp,
        /// A mob was KILLED at `lostAt`: back within kRespawnScatter of that
        /// point, waiting out kInViewRespawnMin..Max if somebody can see where
        /// it lands.
        Killed,
        /// A mob was REMOVED at `lostAt` without dying -- a killall: back
        /// within kRespawnScatter of that point, ready at once.
        Vanished,
        /// The biome's apex is overdue: an apex, anywhere in the outline, over
        /// and above the band's population and the mob cap. It is no band's
        /// mob, so its death is not a slot to refill.
        OverdueApex,
    };

    /// One mob's worth of population added to `zone` -- a record, or an entity
    /// when the roll came out at a tier that has to be awake. False when the
    /// band's outline had nowhere to put it, which ends the pass for that band.
    /// A singular band takes its one mob back anywhere in its outline, whatever
    /// the slot.
    /// Stock the zone.
    /// Time O(T), space O(S) (including zoneContains() and blocked()).
    bool stockZone(World& world, const Terrain& terrain, const ContentRegistry& content,
                   SpawnZone& zone, std::uint16_t zoneIndex, const std::vector<Viewer>& viewers,
                   Rng& rng, double nowMillis, Slot slot = Slot::TopUp, Vec2 lostAt = Vec2{});

    /// Gives each band back the population that died in it, where it died.
    ///
    /// The counterpart to takeCensus's sleep path: a mob that was KILLED
    /// leaves no record behind it, so without this its slot would be refilled
    /// by the band-wide top-up -- somewhere else entirely, in a band the size
    /// of a district. A corpse is claimed exactly once, by clearing the band
    /// it belonged to off it.
    /// Bank the casualties.
    /// Time O(items + entities + T), space O(S) (including stockZone()).
    void bankCasualties(World& world, const Terrain& terrain, const ContentRegistry& content,
                        const std::vector<Viewer>& viewers, Rng& rng, double nowMillis);

    /// The same for a band mob that went away WITHOUT dying: destroyed by an
    /// operator's killall, or culled as a biome's second eternal. Nothing marks
    /// such a mob on its way out, so the census notices it by its absence, and
    /// its slot goes back where it was last counted (Slot::Vanished).
    /// Return the vanished.
    /// Time O(mobs + T), space O(S) (including stockZone()).
    void returnVanished(World& world, const Terrain& terrain, const ContentRegistry& content,
                        const std::vector<Viewer>& viewers, Rng& rng, double nowMillis);

    /// Files a band mob that has just become an entity: in the placement
    /// record the rest of this pass spaces itself against, and on the list the
    /// next census looks for it on.
    /// Note the live band mob.
    /// Time O(cells + newSlots), space O(S) (including add()).
    void noteLiveBandMob(World& world, Entity e, std::uint16_t zone);

    /// Brings every record `seers` can now see to life, all in the same pass,
    /// and none of them in any of `viewers`' laps. The cheap half is the
    /// rejection: a band whose box no viewport touches is one rectangle test.
    /// `seers` is every viewer on the population pass and, between passes,
    /// only those that have outrun what was woken for them (wakeAhead).
    /// Promote the latent.
    /// Time O(records * viewers + candidates log candidates + T), space O(candidates + S).
    /// Including spawn attempts.
    void promoteLatent(World& world, const Terrain& terrain, const ContentRegistry& content,
                       const std::vector<Viewer>& seers, const std::vector<Viewer>& viewers, Rng& rng,
                       double nowMillis);
    /// Between passes: wakes round every viewer that has moved further than
    /// half of kLatentWakeMargin from everywhere a wake was last done from.
    /// Wake the ahead.
    /// Time O(viewers * items + T), space O(S) (including promoteLatent()).
    void wakeAhead(World& world, const Terrain& terrain, const ContentRegistry& content, Rng& rng,
                   double nowMillis);

    /// True when a `neverAmbient` fixture of this type and tier already
    /// stands in `realm` -- in `section` of it when the realm is the
    /// overworld, anywhere on the map otherwise (the section grid is the
    /// overworld's alone).
    ///
    /// Only asked about `neverAmbient` mobs, which is the target dummy: it
    /// never despawns and is effectively unkillable, so a duplicate that slips
    /// through is permanent. One of each rarity per section, checked against
    /// the FINAL tier after the mob's own floor (src/server/enemySpawner.ts:112).
    /// Check the permanent fixture exists.
    /// Time O(mobs), space O(1).
    bool permanentFixtureExists(World& world, std::uint16_t mobIndex, Rarity rarity, Realm realm,
                                int section);

    /// Queues one boss for whoever owns the chat channel, when the spawn was
    /// notable enough to be worth one: kAnnouncedRarity and up, and never a
    /// permanent fixture (a super target dummy is a DPS post, not an event).
    /// A super on ground past kQuietBossChance is tagged QuietBoss instead.
    /// `zone` is the band that placed it, or kInvalidIndex for the ground
    /// under `position`.
    /// Announce if notable.
    /// Time O(spawns + zones * vertices), space O(1) (amortized).
    void announceIfNotable(World& world, const ContentRegistry& content, Entity entity,
                           std::uint16_t mobIndex, Rarity rarity, Vec2 position, Realm realm,
                           std::uint16_t zone);

    /// The chance one band spawn comes out a boss (kAnnouncedRarity or above)
    /// on the ground a boss appeared on: `zone`'s difficulty when a band placed
    /// it, otherwise the band under `at` (difficultyAt). Neutral luck: the
    /// ground's odds, not the nearest flower's.
    /// Look up the boss chance at the given position.
    /// Time O(zones * vertices), space O(1).
    double bossChanceAt(Realm realm, Vec2 at, std::uint16_t zone) const;

    // Rebuild the zones.
    // Time O(zones + maps + elements + T), space O(zones + S) (including map element conversion).
    void rebuildZones(const ContentRegistry& content);
    /// Fills a band's resolved rows from its `mobs` rows, warning once about
    /// a name the content does not define.
    /// Resolve the zone rows.
    /// Time O(n^2 log n), space O(rows + bytes) (amortized).
    void resolveZoneRows(SpawnZone& zone, const std::vector<ZoneMobEntry>& rows,
                         const std::string& mapId, const ContentRegistry& content);
    /// The endless realms' bands: a band for every section near a viewer, and
    /// the slots of the ones nobody is near any more (and that hold no live
    /// mob) retired for reuse. After the census, which is what says a slot
    /// holds no live mob.
    /// Refresh the endless zones.
    /// Time O(maps * viewers + sections + T), space O(sections + S) (including nearby zone queries).
    void refreshEndlessZones(const ContentRegistry& content, const Terrain& terrain);

    /// The clock slot for `biome`, added unscattered if the biome is new.
    /// Survives a zone rebuild, so a reload does not reset anybody's wait.
    /// Find the boss clock.
    /// Time O(clocks * bytes + clocks^2), space O(bytes) (amortized).
    std::uint16_t bossClockFor(const std::string& biome);

    /// Deals every not-yet-scattered biome's clocks out over one cooldown,
    /// evenly spaced in a random order from a random phase, so no two biomes
    /// come ready together and none is ready the moment the server starts.
    /// Scatter the boss clocks.
    /// Time O(clocks + items), space O(clocks) (amortized).
    void scatterBossClocks(double nowMillis);
    /// Opens, closes and serves every biome's apex window: places the apex of
    /// each biome whose window has run out. A placement that finds no room is
    /// tried again on the next pass.
    /// Spawn the overdue apexes.
    /// Time O(clocks + T), space O(S) (including overdueApexBand() and stockZone()).
    void spawnOverdueApexes(World& world, const Terrain& terrain, const ContentRegistry& content,
                            const std::vector<Viewer>& viewers, Rng& rng, double nowMillis);
    /// The band clock `slot`'s overdue apex is placed in, or kInvalidIndex for
    /// a biome with no band: drawn by how much of the biome's supers each band
    /// spawns, or of its best tier in a biome too gentle for supers.
    /// Get the overdue apex band.
    /// Time O(zones), space O(1).
    std::uint16_t overdueApexBand(std::uint16_t slot);
    /// Restarts clock `slot`'s `rarity` cooldown from `nowMillis`; a slot past
    /// the list, or a tier no clock owns, is left alone.
    /// Restart the boss clock.
    /// Time O(1), space O(1).
    void restartBossClock(std::uint16_t slot, Rarity rarity, double nowMillis);

    /// What a band's SUPER comes out as: the same super, or an eternal or an
    /// apex when its biome's clock for that tier is ready, the biome has none
    /// of that tier standing, and the upgrade roll lands. Apex is asked first.
    /// Starts nothing -- the clock is only charged once the upgraded mob is
    /// actually standing in the world.
    /// Roll for the boss upgrade.
    /// Time O(entities), space O(1).
    Rarity rollBossUpgrade(World& world, const SpawnZone& zone, double nowMillis);

    /// What two realms are compared by when the question is "the same biome":
    /// the biome's clock slot, or the realm itself for a realm no staged map
    /// claims (a harness with no maps).
    /// Get the biome key.
    /// Time O(1), space O(1).
    std::uint32_t biomeKey(Realm realm) const;

    /// True when a live wild `rarity` animal already stands anywhere in
    /// `realm`'s biome. Walks the live population, which is fine: it is only
    /// asked when a clock is ready and a super was just rolled.
    /// Check the top boss taken.
    /// Time O(entities), space O(1).
    bool topBossTaken(World& world, Rarity rarity, Realm realm);

    /// Despawns every eternal or apex that is not the FIRST of its tier in its
    /// biome, with its body if it has one. Destroyed, not killed: no loot and
    /// no XP for a mob that should never have been there.
    /// Update the cull extra top bosses.
    /// Time O(n^2), space O(log bosses) (amortized).
    void cullExtraTopBosses(World& world, CommandBuffer& commands);

    /// Sets `biome`'s standing flag for `rarity` (eternal or apex); nothing for
    /// a key past every clock slot or any other tier.
    /// Mark the standing.
    /// Time O(1), space O(1).
    void markStanding(std::uint32_t biome, Rarity rarity);

    /// The mob a band should place: the band's own distribution when it
    /// declares one, and otherwise whatever `at` would grow anyway -- the
    /// region under it, then the map's default.
    /// Choose the zone mob type.
    /// Time O(T), space O(1) (including chooseRegionMobAt() and rollResolvedRows()).
    std::uint16_t chooseZoneMobType(const ContentRegistry&, const SpawnZone&, Vec2 at, Rarity, Rng&);

    /// What a band STOCKS: chooseZoneMobType, then steered back toward the
    /// band's own table by what the band already holds.
    ///
    /// A slot is handed back where a mob was killed, and a fresh roll for it
    /// is the table's odds -- but what gets killed is not. A tanky mob nobody
    /// bothers with (a termite mound) outlives every termite around it, so a
    /// plain re-roll ratchets the band toward whatever survives. This picks
    /// among the table's mobs by how far each is BELOW its share of the band
    /// (latent records and live mobs, every tier), which holds the band at
    /// the table however unevenly it is hunted. A band that is empty, or
    /// exactly on its table, rolls exactly as chooseZoneMobType would.
    ///
    /// Only for a band with its own `mobs` table: a band that defers to the
    /// region under each point has no single table to count against.
    /// Choose the band mob type.
    /// Time O(items + mobs + T), space O(S).
    std::uint16_t chooseBandMobType(const ContentRegistry&, const SpawnZone&, std::uint16_t zoneIndex,
                                    Vec2 at, Rarity, Rng&);

    /// The distribution `at` grows, ignoring difficulty bands: the mob region
    /// covering it, or the map's `defaultMobGroup`. kInvalidIndex when neither
    /// names anything the content has.
    ///
    /// Only ever asked about a point INSIDE a band -- a band with no `mobs` of
    /// its own falls through to here -- which is what makes a region a
    /// statement about which roster belongs where rather than a second
    /// population driver.
    /// Look up the choose region mob at the given position.
    /// Time O(regions + T), space O(1).
    std::uint16_t chooseRegionMobAt(const ContentRegistry&, Realm, Vec2 at, Rarity, Rng&);

    /// One weighted roll over already-resolved rows, shared by bands and
    /// regions: both hold the same table and mean the same thing by it.
    /// Roll for the resolved rows.
    /// Time O(rows + members), space O(1).
    std::uint16_t rollResolvedRows(const ContentRegistry&,
                                   const std::vector<SpawnZone::ResolvedRow>& rows, Rarity, Rng&,
                                   bool noRare = false) const;

    /// Each mob a table can roll at `rarity` and its share of a roll, groups
    /// opened into their members, into `bandShares_`. Shares need not sum to
    /// one: a group row that admits nothing at this tier is left out.
    /// Flatten the resolved rows.
    /// Time O(items + rows * members), space O(items).
    void flattenResolvedRows(const ContentRegistry&, const std::vector<SpawnZone::ResolvedRow>& rows,
                             Rarity, bool noRare = false);
    struct BandShare {
        std::uint16_t mob = kInvalidIndex;
        double share = 0.0;
        int count = 0;
    };
    std::vector<BandShare> bandShares_;
    std::vector<int> shareByMob_;

    // Check nearby live mobs across bands and sleeping mobs in this band.
    // Check for nearby mobs at the proposed spawn point.
    // Time O(cells + entries + latent), space O(candidates).
    bool crowdedAt(Realm realm, Vec2 position, double halfSize, double extraGap,
                   const SpawnZone& zone) const;

    /// True when `position` is inside somebody's viewport, grown by `margin`.
    /// Check whether a viewer can see the position.
    /// Time O(viewers), space O(1).
    bool seenBy(const std::vector<Viewer>& viewers, Realm realm, Vec2 position, double margin) const;

    /// `facing` is the way the mob faces when it appears, and so the way a
    /// chain head's body trails away behind it; unset, it is rolled. The roll
    /// is drawn either way, so asking for a facing never shifts the stream
    /// every later spawn is rolled from.
    ///
    /// `clockGated` false lets an eternal or apex past a cooling biome clock:
    /// summonSacrifice and a nest's queen ask.
    /// Look up the spawn mob at the given position.
    /// Time O(n + T), space O(slots + squads + S).
    Entity spawnMobAt(World& world, const Terrain& terrain, const ContentRegistry& content,
                      std::uint16_t mobIndex, Rarity rarity, Vec2 position, Realm realm,
                      double nowMillis, Rng& rng, int depth, std::uint16_t zone,
                      std::optional<double> facing = std::nullopt, bool clockGated = true,
                      MobSpawnOptions options = {}, bool universalEvent = false,
                      Entity universalRoot = NULL_ENTITY, bool exactEternalHelper = false,
                      bool universalHere = false);

    /// Lays a centipede's body out behind its head, each segment linked to the
    /// one in front. Driven from spawnMobAt so that every path to a head --
    /// band fill, nest, script, pet -- gets the chain, which is why no caller
    /// can produce a lone head.
    ///
    /// The chain trails off whatever shape placed the head, and a long animal
    /// routinely reaches over its band's edge. That is not a mob spawned
    /// outside a band; it is the rest of one spawned inside it.
    /// Spawn the body chain.
    /// Time O(items + T), space O(S) (including spawnMobAt()).
    void spawnBodyChain(World& world, const Terrain& terrain, const ContentRegistry& content,
                        Entity head, const MobConfig& config, Rarity rarity, Vec2 headPosition,
                        Realm realm, double headAngle, double nowMillis, Rng& rng, int depth,
                        MobSpawnOptions options);

    /// The seeds of a mob's ammunition ring, one entity per seat.
    ///
    /// Each is a body of its own -- Transform, Body, Health, Faction and
    /// ContactDamage -- and nothing else: no AI, no bounty, no MobTag. It is a
    /// piece of the mob that can be broken off, not a mob, so it drops nothing
    /// and is worth no XP.
    /// Spawn the ring petals.
    /// Time O(T), space O(S) (including spawnMobRingSeeds()).
    void spawnRingPetals(World& world, const ContentRegistry& content, Entity mob,
                         const PetalRingSpec& spec, const MobStats& stats, Rarity rarity);

    /// One escort at an already-chosen spot, leashed to `parent`. Where that
    /// spot is belongs to the caller: a hole's guards and its waves stand off
    /// it on a bearing of their own, while a queen's soldiers come out
    /// directly behind her.
    /// Spawn the escort.
    /// Time O(T), space O(S) (including spawnMobAt()).
    Entity spawnEscort(World& world, const Terrain& terrain, const ContentRegistry& content,
                       std::uint16_t childIndex, Rarity nestRarity, Vec2 at, Realm realm, Entity parent,
                       double nowMillis, Rng& rng, int depth, Entity universalRoot = NULL_ENTITY);

    World* boundWorld_ = nullptr;
    std::optional<Query<MobTag, Transform, Body, MobType, AmbientMob>> ambient_;
    /// The corpses, which the pass above steps over: a band's own dead are the
    /// population it has to put back.
    std::optional<Query<MobTag, Transform, AmbientMob, Dead>> casualties_;
    std::optional<Query<AmbientMob, Lifetime>> escorts_;
    /// Every living mob, for the census to find the bodies and escorts that go
    /// to sleep with their head or nest.
    std::optional<Query<MobTag, AmbientMob>> dependents_;
    std::optional<Query<Transform, MobType, Spawner>> spawners_;
    std::optional<Query<Transform, MobType, MobAi, MobWandRing>> wandRings_;
    std::optional<Query<WandSummon>> wandSummons_;
    std::optional<Query<Transform, MobType, NestWaves>> waveNests_;
    std::optional<Query<Transform, Body, MobType, AmbushNest>> ambushNests_;
    /// The flowers an ambush can be sprung by: standing, not lying there.
    std::optional<Query<PlayerTag, Transform, Body, Health>> livingFlowers_;
    /// Sacrifice rituals, whose boss counts as standing while its pentagram is
    /// still being drawn (noteStandingBosses).
    std::optional<Query<SacrificeRitual, Transform>> rituals_;
    /// Every mob, ambient or not: the boss census counts what is alive in the
    /// world, and a boss placed by a script is still a boss.
    std::optional<Query<MobTag, Transform, MobType>> allMobs_;
    /// The flowers themselves, for the viewport and the luck a position does
    /// not carry.
    std::optional<Query<PlayerTag, Transform>> playerBodies_;

    Census census_;
    double nextPopulationMillis_ = 0;

    /// Rebuilt when `worldMaps` or the content changes, which in the server is
    /// once. Bands from EVERY staged map, each tagged with its realm, each
    /// holding its own share of the world's latent population.
    std::vector<SpawnZone> zones_;
    /// The endless bands' slots in zones_, by section key, and the retired
    /// slots free for the next one.
    std::unordered_map<std::uint64_t, std::uint16_t> endlessSlots_;
    std::vector<std::uint16_t> freeEndlessSlots_;
    /// The mob regions, in map order. Same shape as a band and rebuilt beside
    /// them, but kept apart because they own no population: a region says which
    /// ROSTER belongs to a patch of map, and a band standing on it with no
    /// `mobs` of its own asks it what to grow. Drawing a region over empty
    /// ground spawns nothing -- which is the whole difference between "this
    /// ground is dangerous" and "this ground is the desert".
    std::vector<SpawnZone> regions_;
    /// Names a band asked for that the content defines neither a group nor a
    /// mob for, so each is reported once rather than on every attempt.
    std::set<std::string> unknownZoneMobs_;
    std::vector<BiomeBossClock> bossClocks_;
    /// Per bossClocks_ slot: the glitch compasses' cut, in milliseconds.
    std::vector<double> glitchCompassCut_;
    /// restoreBossClock's entries still waiting for their biome's slot.
    std::vector<BiomeBossClock> restoredBossClocks_;
    Rng bossRng_{0xB0551E5C0CC1ull};
    /// Each realm's slot in bossClocks_, or kInvalidIndex. Rebuilt with the
    /// zones.
    /// Get the realm biome.
    /// Callback time O(1), space O(1).
    std::array<std::uint16_t, kMaxRealms> realmBiome_ = [] {
        std::array<std::uint16_t, kMaxRealms> slots{};
        slots.fill(kInvalidIndex);
        return slots;
    }();
    /// The next AmbientMob::spawnOrder handed out.
    std::uint64_t nextSpawnOrder_ = 1;
    /// Scratch for cullExtraTopBosses, kept so the pass does not allocate.
    struct TopBoss {
        std::uint32_t biome = 0;
        Rarity rarity = Rarity::Eternal;
        std::uint64_t order = 0;
        Entity entity = NULL_ENTITY;
    };
    std::vector<TopBoss> topBosses_;
    std::vector<Entity> culled_;
    const WorldMaps* zoneMaps_ = nullptr;
    std::uint32_t zoneContentHash_ = 0;

    /// The players, the placement record and the despawn list, kept as members
    /// so the pass does not allocate once it has run a few times.
    std::vector<Viewer> viewers_;
    std::vector<Viewer> worldViewers_;
    /// Where waking has been done from since the last population pass, and
    /// the viewers wakeAhead() picked out this tick. See there.
    std::vector<Viewer> wokenFrom_;
    std::vector<Viewer> wakeSeers_;
    /// Whether anyone at all stands in each realm this pass. What keeps an
    /// arena or maze mob alive: those realms are populated whole, so "near a
    /// player" there means "someone is in here".
    std::array<bool, kMaxRealms> realmOccupied_{};
    SpawnSpacing spacing_;
    /// Where each of this pass's dead fell, and which band is owed it.
    /// Collected before any of it is spent, because spending it creates
    /// entities and that moves the very rows the walk is holding.
    struct Casualty {
        Entity entity = NULL_ENTITY;
        Vec2 position;
        std::uint16_t zone = kInvalidIndex;
    };
    std::vector<Casualty> casualtyList_;
    using CensusMob = BandCensus::Entry;
    BandCensus censusMobs_;
    std::vector<CensusMob> vanished_;
    /// Band mobs this census put back to sleep, for their bodies and escorts
    /// to follow (takeCensus).
    std::vector<Entity> sleepers_;
    /// A record promoteLatent may wake this pass, and how far it is from the
    /// nearest flower: when mobCap binds, the nearest are woken first, so what
    /// stays asleep is the far edge of the widest view rather than whichever
    /// band happens to be listed last.
    struct WakeCandidate {
        std::uint16_t zone = kInvalidIndex;
        std::uint32_t index = 0;
        double distanceSq = 0.0;
        std::optional<double> facing;
    };
    std::vector<WakeCandidate> wakeList_;
    std::vector<Entity> doomed_;
    std::vector<Entity> scratchChildren_;
};

/// Creates the seeds of an AMMUNITION ring already fitted to `mob`
/// (MobPetalRing, seats sized), one per seat, on the mob's side. Shared by the
/// wild spawn and the pet hatch: a summoned dandelion wears the same ring.
/// `contactDamage` is what a seed hits for -- the mob's own -- and `nextNetId`
/// hands out network ids (0 or an empty function: none).
/// Spawn the mob ring seeds.
/// Time O(items + T), space O(items + S).
void spawnMobRingSeeds(World& world, const ContentRegistry& content, Entity mob,
                       const PetalRingSpec& spec, double contactDamage, double mass, Rarity rarity,
                       const std::function<std::uint32_t()>& nextNetId, double nowMillis = 0);

} // namespace flix

FLIX_COMPONENT(flix::AmbientMob);
FLIX_COMPONENT(flix::NestWaves);
FLIX_COMPONENT(flix::QuietBoss);
