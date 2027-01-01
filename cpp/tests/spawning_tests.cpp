// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"
#include "shared/ecs/components/digger.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"

#include "server/loot_eligibility.h"
#include "server/squads.h"
#include "server/systems/combat.h"
#include "server/systems/dungeons.h"
#include "server/systems/loot.h"
#include "server/systems/mob_ai.h"
#include "server/systems/movement.h"
#include "server/systems/spawning.h"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "fixture_content.h"
#include "pickup_fixture.h"
#include "test_data.h"

using namespace flix;

namespace {

// Load the shipped game data.
// Time O(T), space O(S) (including shippedContent()).
const ContentRegistry& shipped() { return testsupport::shippedContent(); }

/// The shipped drop table, loaded by path from the staged directory and linked
/// against shipped().
///
/// Neither DropTables nor LootSystem has to be told where the table is: left
/// unloaded, the first link() looks for data/mob_drops.json relative to the
/// WORKING directory (DropTables::loadDefault) and settles for the generated
/// eggs alone when there is none. That made every loot test here a function
/// of where the binary was started -- a build directory or the source tree
/// found a copy, anywhere else ran the very same assertions against tables
/// holding nothing but eggs. So everything below that rolls or reads the
/// table is handed it.
/// Load the shipped tables.
/// Time O(bytes + T), space O(S).
DropTables shippedTables() {
    DropTables tables;
    std::string error;
    if (!tables.load(shipped(), testsupport::dataFile("mob_drops.json"), error)) {
        std::printf("    (the shipped drop table did not load: %s)\n", error.c_str());
    }
    return tables;
}

/// A LootSystem holding that same table, for the same reason.
struct ShippedLoot : LootSystem {
    // Initialize the shipped loot.
    // Time O(bytes + T), space O(S).
    ShippedLoot() {
        std::string error;
        if (!loadTables(shipped(), testsupport::dataFile("mob_drops.json"), error)) {
            std::printf("    (the shipped drop table did not load: %s)\n", error.c_str());
        }
    }
};

/// A registry over five invented mobs, so the weighted roll can be measured
/// against numbers a test chose rather than against whatever the shipped data
/// happens to say this week.
/// Get the synthetic.
/// Time O(T), space O(S).
const ContentRegistry& synthetic() {
    // Load the shared content registry.
    // Callback time O(T), space O(S) (including loadFixtureContent() and tempDir()).
    static const ContentRegistry registry = [] {
        ContentRegistry r;
        std::string error;
        test::loadFixtureContent(r, testsupport::tempDir("flix_spawning_tests"), R"({
            "alpha": {"name":"Alpha","health":10,"damage":1,"size":1,"speed":0.2,
                      "groups":{"meadow":1}},
            "beta":  {"name":"Beta","health":10,"damage":1,"size":1,"speed":0.2,
                      "groups":{"meadow":3}},
            "gamma": {"name":"Gamma","health":10,"damage":1,"size":1,"speed":0.2,
                      "groups":{"meadow":6}},
            "delta": {"name":"Delta","health":10,"damage":1,"size":1,"speed":0.2,
                      "groups":{"dunes":100}},
            "ghost": {"name":"Ghost","health":10,"damage":1,"size":1,"speed":0.2,
                      "groups":{"meadow":0}}
        })",
                                 R"({
            "basic": {"name":"Basic","damage":5,"health":5,"size":1,"cooldown":1000,"count":1}
        })",
                                 error);
        return r;
    }();
    return registry;
}

/// The staged maps, as the server would load them. Defined with the band
/// tests further down; declared here because the fill test wants them too.
/// Load the shipped maps.
/// Time O(T), space O(S).
const WorldMaps& shippedMaps();

/// The AUTHORED fixture map -- bands of several difficulties and a region,
/// written by this file. Defined with the band tests for the same reason. See
/// its definition for why it is written here rather than read off the shipped
/// maps.
/// Get the authored map.
/// Time O(T), space O(S).
const MapData& authoredMap();
// Get the authored maps.
// Time O(T), space O(S).
const WorldMaps& authoredMaps();

/// Fills `out` with a one-map overworld carrying nothing but `bands`: one
/// `difficulty` band per rectangle, each naming `mobs`.
///
/// Every test below that wants ambient mobs at all needs one of these. A Sim
/// with no map has no bands, and a world with no bands grows NOTHING -- that
/// is the invariant this file pins further down, and the reason a population
/// test can no longer just stand a viewer on open ground and wait.
/// Create the banded world.
/// Time O(bands * bytes + T), space O(bytes + S).
void makeBandedWorld(WorldMaps& out, const std::vector<Rect>& bands, const std::string& mobs,
                     double difficulty = 0.0);

/// The same, with two bee bands of their own difficulty.
/// Create two band world.
/// Time O(bytes + T), space O(bytes + S).
void makeTwoBandWorld(WorldMaps& out, const Rect& first, double firstDifficulty,
                      const Rect& second, double secondDifficulty);

/// The difficulty at which `chance` (0..1, exclusive) of a band's spawns come
/// out a boss: the ultra/super blend, read off the curve rather than written
/// down, so retuning the anchors moves it too. spawnTierWeight leans the blend
/// toward ultra, so the fraction is un-leaned first.
/// Get the ground with boss chance.
/// Time O(1), space O(1).
double groundWithBossChance(double chance) {
    const double low = spawnTierWeight(clampRarity(rarityIndex(kAnnouncedRarity) - 1));
    const double high = spawnTierWeight(kAnnouncedRarity);
    const double fraction = chance * low / (chance * low + (1.0 - chance) * high);
    return difficultyForTierValue(static_cast<double>(rarityIndex(kAnnouncedRarity)) - 1.0 +
                                  fraction);
}

/// The same, with ONE band and the `singular` flag on it: a band that holds a
/// single mob however large it is drawn. See MapElement::singular.
/// Create the singular band world.
/// Time O(bytes + T), space O(S).
void makeSingularBandWorld(WorldMaps& out, const Rect& band, const std::string& mobs,
                           double difficulty = 0.0);

/// The same, with `respawnSeconds` on its one band: how long a mob killed in
/// somebody's view waits for its replacement. See MapElement::respawnMillis.
/// Create the breeding band world.
/// Time O(bytes + T), space O(bytes + S) (amortized).
void makeBreedingBandWorld(WorldMaps& out, const Rect& band, const std::string& mobs,
                           double seconds);

/// The population a band of these bounds is stocked to: the same figure
/// SpawnSystem derives from kTargetMobDensity, so a test can say "its target"
/// rather than write a number down.
/// Get the band target.
/// Time O(1), space O(1).
int bandTarget(const Rect& bounds);

/// The centre of the first spawn band on `map`.
///
/// Where a test that wants the SHIPPED map to grow something has to stand its
/// viewer: only a band somebody can see is stocked, and the author moves the
/// bands as the map is balanced, so the spot is read out of the file rather
/// than written down here.
/// Get the first band centre.
/// Time O(elements), space O(1).
Vec2 firstBandCentre(const MapData& map);

/// The centre of section 4, comfortably away from every section border.
const Vec2 kCentre{30000.0, 30000.0};

/// A world plus everything the spawner needs to be driven one tick at a time.
struct Sim {
    World world;
    CommandBuffer commands{world};
    Terrain terrain;
    SpawnSystem spawner;
    Rng rng{0xC0FFEEu};
    double now = 0;

    Entity spawnAtCentre(std::uint16_t index, Rarity rarity) {
        if (rarity == Rarity::Universal) {
            return spawner.spawnUniversalMobHere(world, terrain, shipped(), index, kCentre,
                                                  Realm::Overworld, now, rng);
        }
        return spawner.spawnMob(world, terrain, shipped(), index, rarity, kCentre,
                                Realm::Overworld, now, rng);
    }

    /// The tests speak in bare overworld coordinates; the system wants to know
    /// which realm each one is in.
    /// Get the overworld.
    /// Time O(players), space O(players) (amortized).
    static std::vector<RealmPoint> overworld(const std::vector<Vec2>& players) {
        std::vector<RealmPoint> points;
        points.reserve(players.size());
        for (const Vec2 p : players) points.push_back({p, Realm::Overworld});
        return points;
    }

    // Advance the simulation by one tick.
    // Time O(T), space O(S) (including run() and shipped()).
    void tick(const std::vector<Vec2>& players) {
        spawner.run(world, terrain, shipped(), overworld(players), rng, now, net::kTickSeconds,
                    commands);
        commands.flush();
        now += net::kTickMillis;
    }

    /// Advances the clock without simulating the gap. Used to reach a timeout
    /// without paying for the thousand ticks in between.
    /// Build the jump.
    /// Time O(T), space O(S) (including run() and shipped()).
    void jump(double millis, const std::vector<Vec2>& players) {
        now += millis;
        spawner.run(world, terrain, shipped(), overworld(players), rng, now, 0.0, commands);
        commands.flush();
    }

    // Get the mob count.
    // Time O(archetypes), space O(1).
    int mobCount() {
        Query<MobTag> mobs{world};
        return static_cast<int>(mobs.count());
    }

    // Get the mobs within.
    // Time O(mobs), space O(1).
    int mobsWithin(Vec2 centre, double radius) {
        Query<MobTag, Transform> mobs{world};
        int n = 0;
        const double r2 = radius * radius;
        // Count matching mobs.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, Transform& t) {
            if (distanceSq(t.position, centre) <= r2) ++n;
        });
        return n;
    }

    /// Every record the bands are holding in `realm`.
    ///
    /// The world is not the whole population any more. A band stocks itself to
    /// its full target wherever it is and whoever is looking, and only the
    /// part of it somebody's viewport reaches is an entity; a test that counts
    /// MobTags and stops there is measuring the viewport rather than the map.
    /// Get the latent.
    /// Time O(zones * mobs), space O(zones * mobs).
    std::vector<SpawnSystem::LatentSite> latent(Realm realm = Realm::Overworld) {
        std::vector<SpawnSystem::LatentSite> out;
        spawner.latentSites(realm, out);
        return out;
    }

    /// The whole population standing inside `bounds`, awake or not: what a
    /// band's target is stated against.
    /// Find the population in the selected area.
    /// Time O(items + zones * mobs), space O(zones * mobs).
    int populationIn(const Rect& bounds) {
        int n = mobsIn(bounds);
        for (const SpawnSystem::LatentSite& site : latent()) {
            if (bounds.contains(site.position)) ++n;
        }
        return n;
    }

    /// Mobs standing inside `bounds`, whatever put them there.
    /// Find the mobs in the selected area.
    /// Time O(mobs), space O(1).
    int mobsIn(const Rect& bounds) {
        Query<MobTag, Transform> mobs{world};
        int n = 0;
        // Inspect each mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, Transform& t) { n += bounds.contains(t.position) ? 1 : 0; });
        return n;
    }

    /// Mobs inside `bounds` that a band fill PLACED: the escorts and body
    /// segments their parents brought with them are left out, because they are
    /// not spawns the band asked for and are not counted against its target.
    /// Find the band placed in the selected area.
    /// Time O(mobs), space O(1).
    int bandPlacedIn(const Rect& bounds) {
        Query<MobTag, Transform> mobs{world};
        int n = 0;
        // Count matching mobs.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, Transform& t) {
            if (bounds.contains(t.position) && !isChildOfAPlacedMob(e)) ++n;
        });
        return n;
    }

    /// True when this mob is the CHILD of something a band placed rather than
    /// a spawn of its own: a nest's escort or a wave, leashed to its parent,
    /// or a centipede's body segment trailing its head. Both are laid out on
    /// their parent's geometry and legitimately reach over a band's edge, so
    /// both are exempt from "every ambient mob stands inside a band".
    /// Check whether a placed mob spawned this entity.
    /// Time O(1), space O(1).
    bool isChildOfAPlacedMob(Entity e) {
        if (world.has<HoleTether>(e)) return true;
        const BodySegment* link = world.tryGet<BodySegment>(e);
        return link != nullptr && !link->head;
    }
};

// Rebuild the grid.
// Time O(bodies + T), space O(S).
void rebuildGrid(World& world, SpatialGrid& grid) {
    grid.clear();
    Query<Transform, Body> bodies{world};
    // Add the body to the spatial grid.
    // Callback time O(cells + newSlots), space O(S) (including insert()).
    bodies.each([&](Entity e, Transform& t, Body& b) { grid.insert(e, Realm::Overworld, t.position, b.radius); });
}

// Create the player.
// Time O(1), space O(1).
Entity makePlayer(World& world, Vec2 position, double magnetism = 0.0, std::uint32_t netId = 0) {
    const Entity e = world.create();
    world.add<PlayerTag>(e);
    world.add<Transform>(e, Transform{position, 0.0});
    world.add<Body>(e, Body{kPlayerBaseRadius, 1.0});
    world.add<Health>(e, Health{100.0, 100.0, 0.0, 0.0});
    PlayerModifiers mods;
    mods.magnetism = magnetism;
    world.add<PlayerModifiers>(e, mods);
    if (netId != 0) world.add<NetId>(e, NetId{netId});
    return e;
}

/// A mob standing at `at`, already dead, with `contributors` credited.
/// Create the corpse.
/// Time O(contributors), space O(1).
Entity makeCorpse(World& world, std::uint16_t mobIndex, Rarity rarity, Vec2 at, Entity killer,
                  const std::vector<Entity>& contributors) {
    const Entity e = world.create();
    world.add<MobTag>(e);
    world.add<Transform>(e, Transform{at, 0.0});
    world.add<MobType>(e, MobType{mobIndex, rarity, 1.0});
    Bounty bounty;
    for (const Entity c : contributors) bounty.credit(c, 10.0);
    world.add<Bounty>(e, std::move(bounty));
    world.add<Dead>(e, Dead{killer});
    return e;
}

// Get the live drops.
// Time O(drops), space O(drops).
std::vector<Entity> liveDrops(World& world) {
    Query<DropTag, DropItem> drops{world};
    return drops.collect();
}

} // namespace

// ---------------------------------------------------------------------------
// Content sanity -- everything below is meaningless without it
// ---------------------------------------------------------------------------

// Check that spawning tests have content.
// Time O(T), space O(S) (including shipped() and synthetic()).
TEST(spawning_tests_have_content) {
    CHECK(shipped().loaded());
    CHECK(synthetic().loaded());
    CHECK_EQ(synthetic().mobCount(), std::size_t(5));
}

// ---------------------------------------------------------------------------
// Type and tier selection
// ---------------------------------------------------------------------------

// Check that weighted choice matches the configured weights.
// Time O(T), space O(S) (including synthetic() and mobIndex()).
TEST(weighted_choice_matches_the_configured_weights) {
    const ContentRegistry& content = synthetic();
    SpawnSystem spawner;
    Rng rng(4242);

    const std::uint16_t alpha = content.mobIndex("alpha");
    const std::uint16_t beta = content.mobIndex("beta");
    const std::uint16_t gamma = content.mobIndex("gamma");
    const std::uint16_t ghost = content.mobIndex("ghost");

    constexpr int kSamples = 60000;
    int counts[3] = {0, 0, 0};
    int ghostCount = 0;
    for (int i = 0; i < kSamples; ++i) {
        const std::uint16_t picked =
            spawner.chooseGroupMob(content, content.mobGroupIndex("meadow"), Rarity::Common, rng);
        if (picked == alpha) ++counts[0];
        else if (picked == beta) ++counts[1];
        else if (picked == gamma) ++counts[2];
        else if (picked == ghost) ++ghostCount;
    }

    // 1 : 3 : 6 out of a total of 10.
    CHECK_NEAR(counts[0] / double(kSamples), 0.10, 0.01);
    CHECK_NEAR(counts[1] / double(kSamples), 0.30, 0.015);
    CHECK_NEAR(counts[2] / double(kSamples), 0.60, 0.015);
    // A zero spawn_weight is how the data says "never rolled" -- that is what
    // keeps centipede body segments from spawning as loose mobs.
    CHECK_EQ(ghostCount, 0);
}

// Check that a group with nothing in it yields no mob type.
// Time O(T), space O(S) (including synthetic() and chooseGroupMob()).
TEST(a_group_with_nothing_in_it_yields_no_mob_type) {
    const ContentRegistry& content = synthetic();
    SpawnSystem spawner;
    Rng rng(1);
    // The two groups the fixture defines are the only two that exist: a group
    // is the union of the names the mobs use, so there is no third to be empty.
    CHECK_EQ(content.mobGroupCount(), std::size_t(2));
    CHECK_EQ(spawner.chooseGroupMob(content, content.mobGroupIndex("dunes"), Rarity::Common, rng),
             content.mobIndex("delta"));
    // A name nothing claims is answered, not asserted on: it comes off a map
    // file, where a typo must cost a band its mobs rather than the process.
    CHECK_EQ(content.mobGroupIndex("sewers"), kInvalidIndex);
    CHECK_EQ(spawner.chooseGroupMob(content, kInvalidIndex, Rarity::Common, rng), kInvalidIndex);
    CHECK_EQ(spawner.chooseGroupMob(content, 9999, Rarity::Common, rng), kInvalidIndex);
}

// ---------------------------------------------------------------------------
// The difficulty curve
// ---------------------------------------------------------------------------
//
// THE INVARIANT these replaced: a spawn's rarity is a function of the GROUND'S
// DIFFICULTY, not of a global "natural spread" table and not of a tier a band
// names outright. A difficulty maps to a continuous tier value through the
// anchor table in shared/game/difficulty.h, and the spawn is a blend of the two
// tiers either side of it. The four anchors below are the design statement the
// user wrote, so they are asserted as stated -- over a big sample, because a
// blend is a distribution and not a value.

namespace {

/// The measured share of each rarity over `samples` rolls of one difficulty at
/// neutral luck.
/// Get the rolled spread.
/// Time O(samples), space O(1).
std::array<double, kRarityCount> rolledSpread(double difficulty, int samples,
                                              std::uint64_t seed = 4242) {
    Rng rng(seed);
    std::array<int, kRarityCount> counts{};
    for (int i = 0; i < samples; ++i) {
        ++counts[static_cast<std::size_t>(
            rarityIndex(rollSpawnRarity(difficulty, kNeutralSpawnLuck, rng)))];
    }
    std::array<double, kRarityCount> shares{};
    for (std::size_t i = 0; i < counts.size(); ++i) {
        shares[i] = static_cast<double>(counts[i]) / static_cast<double>(samples);
    }
    return shares;
}

/// The expected tier index of a difficulty, straight off the pure blend.
/// Get the expected tier.
/// Time O(1), space O(1).
double expectedTier(double difficulty) {
    const TierMix mix = tierMixForDifficulty(difficulty);
    return rarityIndex(mix.lower) * (1.0 - mix.upperChance) +
           rarityIndex(mix.upper) * mix.upperChance;
}

} // namespace

// Check that the difficulty curve hits the four authored anchors.
// Time O(samples), space O(1).
TEST(the_difficulty_curve_hits_the_four_authored_anchors) {
    // Difficulty 0 is FULLY common: no drift up, no drift down, nothing else in
    // it at all. "Fully common means fully common" is why there is no downward
    // drift in the curve and why the luck nudge is zero at neutral luck.
    const auto zero = rolledSpread(0.0, 200000);
    CHECK_NEAR(zero[rarityIndex(Rarity::Common)], 1.0, 1e-12);

    // 100 -> the curve's 98% ultra / 2% super, with ultra's quadrupled spawn
    // weight leaning it to 3.92 : 0.02 -- about 99.5% ultra, 0.5% super.
    const auto hundred = rolledSpread(100.0, 200000);
    CHECK_NEAR(hundred[rarityIndex(Rarity::Ultra)], 3.92 / 3.94, 0.005);
    CHECK_NEAR(hundred[rarityIndex(Rarity::Super)], 0.02 / 3.94, 0.005);

    // 200 -> nothing but supers.
    const auto twoHundred = rolledSpread(200.0, 200000);
    CHECK_NEAR(twoHundred[rarityIndex(Rarity::Super)], 1.0, 1e-12);

    // 300 -> 95% eternal, 5% apex.
    const auto threeHundred = rolledSpread(300.0, 200000);
    CHECK_NEAR(threeHundred[rarityIndex(Rarity::Eternal)], 0.95, 0.005);
    CHECK_NEAR(threeHundred[rarityIndex(Rarity::Apex)], 0.05, 0.005);

    // And the pure blend agrees with the sample, so everything below can be
    // asserted without paying for two hundred thousand rolls.
    CHECK_NEAR(tierValueForDifficulty(0.0), 0.00, 1e-12);
    CHECK_NEAR(tierValueForDifficulty(100.0), 6.02, 1e-12);
    CHECK_NEAR(tierValueForDifficulty(200.0), 7.00, 1e-12);
    CHECK_NEAR(tierValueForDifficulty(300.0), 8.05, 1e-12);
}

// Check that safe ground is ground that cannot roll a rare.
// Time O(samples), space O(1).
TEST(safe_ground_is_ground_that_cannot_roll_a_rare) {
    // kDangerousGroundDifficulty is the line a door, a bot's birthplace and the
    // beginner-band fallback all stay under, so what matters is what the blend
    // JUST UNDER it can contain -- not what the blend AT it mostly is.
    //
    // The bug this pins: stating the line at t = 2 ("rare") reads as "the
    // ground is rare here", but on a blended curve t = 1.99 is already 98.7%
    // rare, and every one of those difficulties counted as SAFE. The line
    // belongs at the top of pure uncommon instead.
    const TierMix justUnder = tierMixForDifficulty(std::nextafter(
        kDangerousGroundDifficulty, 0.0));
    CHECK(rarityIndex(justUnder.lower) < rarityIndex(Rarity::Rare));
    CHECK(rarityIndex(justUnder.upper) < rarityIndex(Rarity::Rare));
    CHECK_NEAR(tierValueForDifficulty(kDangerousGroundDifficulty), 1.0, 1e-9);

    // And a hair above it, a rare is on the table. If it were not, the line
    // would simply be too low and safe ground would be needlessly small.
    const TierMix justOver = tierMixForDifficulty(std::nextafter(
        kDangerousGroundDifficulty, 1000.0));
    CHECK(rarityIndex(justOver.upper) >= rarityIndex(Rarity::Rare));

    // Sampled, so the claim is about what actually spawns and not only about
    // the arithmetic: nothing rare comes out of the last safe difficulty.
    const auto spread = rolledSpread(std::nextafter(kDangerousGroundDifficulty, 0.0), 50000);
    for (int tier = rarityIndex(Rarity::Rare); tier < kRarityCount; ++tier) {
        CHECK_NEAR(spread[static_cast<std::size_t>(tier)], 0.0, 1e-12);
    }
}

// Check that a higher difficulty never spawns a lower tier.
// Time O(bytes), space O(bytes).
TEST(a_higher_difficulty_never_spawns_a_lower_tier) {
    // Monotonicity, over the whole authored range and past the end of it. A
    // curve that dipped anywhere would make a stretch of a map's progression
    // run backwards, which is the one thing a difficulty scale must not do.
    //
    // From zero up, because that is the scale: a NEGATIVE difficulty is the
    // random-spread sentinel and not a point on this curve at all, so it is no
    // more "gentler than zero" than a colour is. See the test below.
    double previous = -1.0;
    for (double difficulty = 0.0; difficulty <= 600.0; difficulty += 0.25) {
        const double expected = expectedTier(difficulty);
        if (expected < previous - 1e-12) {
            ::testing::reportFailure(__FILE__, __LINE__,
                                     "expected tier fell at difficulty " +
                                         std::to_string(difficulty));
            break;
        }
        previous = expected;
        // And the two tiers of a blend are always adjacent, so a difficulty
        // never produces something two tiers from what it says.
        const TierMix mix = tierMixForDifficulty(difficulty);
        CHECK(rarityIndex(mix.upper) - rarityIndex(mix.lower) <= 1);
    }
}

// Check that a negative difficulty rolls the whole natural spread.
// Time O(samples), space O(1).
TEST(a_negative_difficulty_rolls_the_whole_natural_spread) {
    // The ONE difficulty that is not a point on the curve. -1 means "don't
    // grade this ground": roll the reference's own unbanded distribution
    // (ENEMY_TIERS, src/constants.ts) -- 40/30/15/10/4/1 over common..mythic --
    // so one band holds every tier at once instead of a two-tier blend.
    //
    // The bug this pins is the one it was written for: a negative difficulty
    // used to CLAMP, so a `-1` band grew nothing but commons and an author had
    // no way at all to ask for a mixed one.
    const auto spread = rolledSpread(kRandomDifficulty, 200000);
    for (std::size_t tier = 0; tier < kNaturalRaritySpread.size(); ++tier) {
        CHECK_NEAR(spread[tier], kNaturalRaritySpread[tier], 0.01);
    }
    // Every tier the table names actually comes up, and no tier it zeroes ever
    // does: a random band is not a lottery for a boss.
    for (std::size_t tier = 0; tier < kNaturalRaritySpread.size(); ++tier) {
        if (kNaturalRaritySpread[tier] > 0.0) {
            CHECK(spread[tier] > 0.0);
        } else {
            CHECK_EQ(spread[tier], 0.0);
        }
    }
    CHECK(hardestNaturalRarity() == Rarity::Mythic);

    // Any negative number is the sentinel, not a typo that clamps.
    for (const double difficulty : {-1.0, -2.0, -50.0}) {
        CHECK(isRandomDifficulty(difficulty));
        Rng rng(11);
        bool sawAboveCommon = false;
        for (int i = 0; i < 1000; ++i) {
            if (rollSpawnRarity(difficulty, kNeutralSpawnLuck, rng) != Rarity::Common) {
                sawAboveCommon = true;
            }
        }
        CHECK(sawAboveCommon);
    }

    // Appraised at the spread's MEAN wherever one number is all there is room
    // for -- the minimap's colour, a bot sizing up a band. An average, not a
    // roll.
    CHECK_NEAR(tierValueForDifficulty(kRandomDifficulty), 1.16, 1e-12);

    // And it is never beginner ground, however far below zero it sorts: the
    // spread reaches mythic, so a door and a newborn bot both refuse it.
    CHECK(isDangerousGround(kRandomDifficulty));
    CHECK(!isDangerousGround(0.0));
    CHECK(isDangerousGround(kDangerousGroundDifficulty));

    // Luck buys the same thing here as on the curve: a hundredth of a tier per
    // point, spent as that much chance of one tier up.
    double plainMean = 0.0, luckyMean = 0.0;
    for (std::size_t tier = 0; tier < spread.size(); ++tier) {
        plainMean += spread[tier] * static_cast<double>(tier);
    }
    {
        Rng rng(99);
        std::array<int, kRarityCount> counts{};
        const double luck = kNeutralSpawnLuck + 100.0;
        for (int i = 0; i < 200000; ++i) {
            ++counts[static_cast<std::size_t>(rarityIndex(rollNaturalRarity(luck, rng)))];
        }
        for (std::size_t tier = 0; tier < counts.size(); ++tier) {
            luckyMean += static_cast<double>(counts[tier]) / 200000.0 * static_cast<double>(tier);
        }
    }
    // A hundred points of luck is a whole tier of expected gain.
    CHECK_NEAR(luckyMean - plainMean, 1.0, 0.05);
}

// Check that difficulty ramps past three hundred.
// Time O(1), space O(1).
TEST(difficulty_ramps_past_three_hundred) {
    // Above 300 CONTINUES the 200-to-300 slope instead of behaving like 300: a
    // bigger number must always mean at least as dangerous, and eventually
    // means apex. On the shipped anchors the slope is 0.0105 tiers per point,
    // so apex is reached at difficulty 390.48 and never before it.
    CHECK(tierValueForDifficulty(350.0) > tierValueForDifficulty(300.0));
    CHECK_NEAR(tierValueForDifficulty(350.0), 8.05 + 50.0 * 0.0105, 1e-12);
    CHECK(tierValueForDifficulty(389.0) < kMaxTierValue);
    CHECK_NEAR(tierValueForDifficulty(400.0), kMaxTierValue, 1e-12);
    CHECK_NEAR(tierValueForDifficulty(1e6), kMaxTierValue, 1e-12);

    // At the top the blend is apex alone rather than an apex/nothing pair.
    const TierMix top = tierMixForDifficulty(500.0);
    CHECK(top.lower == Rarity::Apex);
    CHECK(top.upper == Rarity::Apex);
    CHECK_EQ(top.upperChance, 0.0);
    Rng rng(7);
    for (int i = 0; i < 1000; ++i) {
        CHECK(rollSpawnRarity(500.0, kNeutralSpawnLuck, rng) == Rarity::Apex);
    }
}

// Check that luck shifts the curve upward and never down.
// Time O(samples), space O(1).
TEST(luck_shifts_the_curve_upward_and_never_down) {
    // Neutral luck is exactly the anchors -- asserted above -- so the only
    // thing left is that luck moves UP and only up. A clover buys a hundredth
    // of a tier per point, which at difficulty zero is the chance of an
    // uncommon rather than a common.
    CHECK_EQ(luckTierDrift(kNeutralSpawnLuck), 0.0);
    CHECK_EQ(luckTierDrift(0.0), 0.0);            // cursed is not punished
    CHECK_EQ(luckTierDrift(-100.0), 0.0);
    CHECK(luckTierDrift(kNeutralSpawnLuck + 1.0) > 0.0);

    Rng rng(11);
    int uncommons = 0;
    const int samples = 200000;
    for (int i = 0; i < samples; ++i) {
        const Rarity r = rollSpawnRarity(0.0, kNeutralSpawnLuck + 1.0, rng);
        CHECK(rarityIndex(r) <= rarityIndex(Rarity::Uncommon));
        if (r == Rarity::Uncommon) ++uncommons;
    }
    // One point of luck, one hundredth of a tier.
    CHECK_NEAR(static_cast<double>(uncommons) / samples, 0.01, 0.003);

    // A luck-free roll at the same difficulty stays fully common, so the shift
    // above is luck and not noise.
    const auto neutral = rolledSpread(0.0, 20000);
    CHECK_NEAR(neutral[rarityIndex(Rarity::Common)], 1.0, 1e-12);
}

// Check that min rarity still floors a named mob whatever the ground says.
// Time O(T), space O(S) (including shipped() and mobIndex()).
TEST(min_rarity_still_floors_a_named_mob_whatever_the_ground_says) {
    // The queen ant: one of the shipped mobs that carries a floor (the evil
    // centipede this was first written against has since lost its own). The
    // premise is checked rather than assumed, and the floor is whatever tier
    // the file gives her.
    const ContentRegistry& content = shipped();
    const MobConfig& queen = content.mob(content.mobIndex("queen_ant"));
    const Rarity lowest = queen.minRarity;
    CHECK(rarityIndex(lowest) > rarityIndex(Rarity::Common));

    // Difficulty zero is fully common ground, and a queen still cannot exist
    // below her floor: the floor is a property of the MOB, which is why
    // min_rarity survived the removal of the rarity-zone scheme.
    Rng rng(77);
    for (int i = 0; i < 5000; ++i) {
        CHECK(SpawnSystem::rollRarity(queen, 0.0, kNeutralSpawnLuck, rng) == lowest);
    }
    // A mob with no floor takes the ground's answer unchanged.
    const MobConfig& bee = content.mob(content.mobIndex("bee"));
    for (int i = 0; i < 5000; ++i) {
        CHECK(SpawnSystem::rollRarity(bee, 0.0, kNeutralSpawnLuck, rng) == Rarity::Common);
        CHECK(SpawnSystem::rollRarity(bee, 200.0, kNeutralSpawnLuck, rng) == Rarity::Super);
    }
}

// Check that a direct spawn below min rarity is raised to it.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_direct_spawn_below_min_rarity_is_raised_to_it) {
    // The queen ant again, as the floored mob the shipped data has.
    Sim sim;
    const std::uint16_t queen = shipped().mobIndex("queen_ant");
    const Rarity lowest = shipped().mob(queen).minRarity;
    CHECK(rarityIndex(lowest) > rarityIndex(Rarity::Common));
    CHECK(rarityIndex(lowest) < rarityIndex(Rarity::Legendary));
    const Entity e = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), queen, Rarity::Common,
                                          kCentre, Realm::Overworld, 0.0, sim.rng);
    CHECK(e != NULL_ENTITY);
    if (e == NULL_ENTITY) return;
    CHECK_EQ(sim.world.get<MobType>(e).rarity, lowest);
    // ...and a tier above it is left alone.
    const Entity high = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), queen,
                                             Rarity::Legendary, kCentre, Realm::Overworld, 0.0, sim.rng);
    CHECK(high != NULL_ENTITY);
    if (high == NULL_ENTITY) return;
    CHECK_EQ(sim.world.get<MobType>(high).rarity, Rarity::Legendary);
}

// Check that a stand in takes the place of band rolls at the chance its tier states.
// Time O(items + T), space O(S).
TEST(a_stand_in_takes_the_place_of_band_rolls_at_the_chance_its_tier_states) {
    // The square's rule on invented figures big enough to measure: a quarter
    // of every roll below super, and every super. The stand-in is in no group
    // and no band names it, so this rule is the only way it reaches the map.
    ContentRegistry content;
    std::string error;
    CHECK(test::loadFixtureContent(content, testsupport::tempDir("flix_stand_in_tests"), R"({
        "plain":  {"name":"Plain","health":10,"damage":1,"size":1,"speed":0.2},
        "pillar": {"name":"Pillar","health":10,"damage":1,"size":1,"speed":0.2,
                   "min_rarity":"super"},
        "square": {"name":"Square","health":10,"damage":1,"size":1,"speed":0,
                   "replace_chance":{"common":0.25,"super":1}}
    })",
                                   R"({
        "basic": {"name":"Basic","damage":5,"health":5,"size":1,"cooldown":1000,"count":1}
    })",
                                   error));
    const std::uint16_t plain = content.mobIndex("plain");
    const std::uint16_t square = content.mobIndex("square");

    // Every mob a band holds, awake or asleep, by type and tier. Nobody is
    // connected: the bands stock themselves anyway, the commons stay records,
    // and the supers -- bosses -- stand as live mobs.
    struct Stocked {
        std::uint16_t type;
        Rarity rarity;
    };
    // Populate a test world with spawn bands.
    // Callback time O(items + entities + T), space O(items + S) (amortized).
    const auto stock = [&](const Rect& band, const std::string& mobs) {
        WorldMaps maps;
        makeBandedWorld(maps, {band}, mobs);
        Sim sim;
        sim.spawner.worldMaps = &maps;
        for (int i = 0; i < 40; ++i) {
            sim.spawner.run(sim.world, sim.terrain, content, {}, sim.rng, sim.now,
                            net::kTickSeconds, sim.commands);
            sim.commands.flush();
            sim.now += net::kTickMillis;
        }
        std::vector<Stocked> out;
        for (const SpawnSystem::LatentSite& site : sim.latent()) {
            out.push_back({site.mobIndex, site.rarity});
        }
        Query<MobTag, MobType> live{sim.world};
        // Collect matching mobs.
        // Callback time O(1), space O(1) (amortized).
        live.each([&](Entity, MobTag&, MobType& type) {
            out.push_back({type.configIndex, type.rarity});
        });
        return out;
    };

    // Difficulty zero is all commons: about a quarter of them squares, and a
    // square keeps the tier of the roll it took the place of.
    const Rect wide{kCentre.x - 6000.0, kCentre.y - 6000.0, 12000.0, 12000.0};
    const std::vector<Stocked> commons = stock(wide, "plain 100%");
    CHECK(static_cast<int>(commons.size()) >= bandTarget(wide) * 3 / 4);
    int squares = 0;
    for (const Stocked& mob : commons) {
        CHECK(mob.type == plain || mob.type == square);
        CHECK(mob.rarity == Rarity::Common);
        if (mob.type == square) ++squares;
    }
    // 360 rolls at a quarter: 90 expected, and these bounds are five standard
    // deviations either side.
    CHECK(squares > 50);
    CHECK(squares < 130);

    // Every super is a square, at super or the boss tier a ready clock made of it.
    const Rect small{kCentre.x - 1000.0, kCentre.y - 1000.0, 2000.0, 2000.0};
    const std::vector<Stocked> supers = stock(small, "pillar 100%");
    CHECK(!supers.empty());
    for (const Stocked& mob : supers) {
        CHECK(mob.type == square);
        CHECK(rarityIndex(mob.rarity) >= rarityIndex(Rarity::Super));
    }
}

// Check that a stand in keeps to the biomes it names.
// Time O(T), space O(S) (including test setup).
TEST(a_stand_in_keeps_to_the_biomes_it_names) {
    // The magician's rule on invented figures: the same roll that always comes
    // out the stand-in inside its biomes never does outside them. The fixture
    // world files itself under its own id, "banded".
    // Look up the supers.
    // Callback time O(bytes + entities + T), space O(bytes + S).
    const auto supersIn = [](const char* biomes) {
        ContentRegistry content;
        std::string error;
        CHECK(test::loadFixtureContent(content, testsupport::tempDir("flix_stand_in_biomes"),
                                       std::string(R"({
            "pillar": {"name":"Pillar","health":10,"damage":1,"size":1,"speed":0.2,
                       "min_rarity":"super"},
            "local":  {"name":"Local","health":10,"damage":1,"size":1,"speed":0,
                       "replace_chance":{"super":1},"replace_biomes":)") + biomes + "}\n}",
                                       R"({
            "basic": {"name":"Basic","damage":5,"health":5,"size":1,"cooldown":1000,"count":1}
        })",
                                       error));
        WorldMaps maps;
        const Rect small{kCentre.x - 1000.0, kCentre.y - 1000.0, 2000.0, 2000.0};
        makeBandedWorld(maps, {small}, "pillar 100%");
        Sim sim;
        sim.spawner.worldMaps = &maps;
        for (int i = 0; i < 40; ++i) {
            sim.spawner.run(sim.world, sim.terrain, content, {}, sim.rng, sim.now,
                            net::kTickSeconds, sim.commands);
            sim.commands.flush();
            sim.now += net::kTickMillis;
        }
        int locals = 0;
        int pillars = 0;
        const std::uint16_t local = content.mobIndex("local");
        Query<MobTag, MobType> live{sim.world};
        // Count matching mobs.
        // Callback time O(1), space O(1).
        live.each([&](Entity, MobTag&, MobType& type) {
            if (type.configIndex == local) ++locals;
            else ++pillars;
        });
        return std::pair<int, int>{locals, pillars};
    };

    const std::pair<int, int> inside = supersIn(R"(["garden", "banded"])");
    CHECK(inside.first > 0);
    CHECK_EQ(inside.second, 0);
    const std::pair<int, int> outside = supersIn(R"(["garden"])");
    CHECK_EQ(outside.first, 0);
    CHECK(outside.second > 0);
}

namespace {

/// A caster and what its wands can hatch, written here: the rule under test
/// is the ring's, whatever the shipped magician and magic wand say.
/// Get the wand content.
/// Time O(T), space O(S).
const ContentRegistry& wandContent() {
    // Load the shared content registry.
    // Callback time O(bytes + T), space O(S) (including loadFixtureContent() and tempDir()).
    static const ContentRegistry registry = [] {
        ContentRegistry r;
        std::string error;
        if (!test::loadFixtureContent(r, testsupport::tempDir("flix_wand_ring"), R"({
            "caster":  {"name":"Caster","health":400,"damage":30,"size":0.6667,"speed":0.48,
                        "ai_type":"hostile","range":700,"noEggDrop":true,
                        "petal_ring":{"petalType":"wand","count":5}},
            "dressed": {"name":"Dressed","health":400,"damage":30,"size":0.6667,"speed":0.48,
                        "ai_type":"hostile","range":700,"noEggDrop":true,
                        "petal_ring":{"petalType":"plain","count":5}},
            "fighter": {"name":"Fighter","health":50,"damage":5,"size":1,"speed":0.5,
                        "ai_type":"hostile","range":100},
            "guard":   {"name":"Guard","health":50,"damage":5,"size":1,"speed":0.5,
                        "ai_type":"neutral","range":100},
            "idler":   {"name":"Idler","health":50,"damage":5,"size":1,"speed":0.5,
                        "ai_type":"passive","range":100}
        })",
                                      R"({
            "wand":  {"name":"Wand","damage":0,"size":1,"cooldown":1500,"count":1,
                      "petMobRandom":true,"petCount":1,"petCountMax":3},
            "plain": {"name":"Plain","damage":5,"health":5,"size":1,"cooldown":1000,"count":1}
        })",
                                      error)) {
            std::printf("    (the wand fixture did not load: %s)\n", error.c_str());
        }
        return r;
    }();
    return registry;
}

/// The same caster, whose wands can only hatch a centipede.
/// Get the chain wand content.
/// Time O(T), space O(S).
const ContentRegistry& chainWandContent() {
    // Load the shared content registry.
    // Callback time O(bytes + T), space O(S) (including loadFixtureContent() and tempDir()).
    static const ContentRegistry registry = [] {
        ContentRegistry r;
        std::string error;
        if (!test::loadFixtureContent(r, testsupport::tempDir("flix_chain_wand_ring"), R"({
            "caster":              {"name":"Caster","health":400,"damage":30,"size":0.6667,
                                    "speed":0.48,"ai_type":"hostile","range":700,"noEggDrop":true,
                                    "petal_ring":{"petalType":"wand","count":5}},
            "evil_centipede":      {"name":"Evil","health":25,"damage":10,"size":1,"speed":1,
                                    "ai_type":"hostile","range":500,"centipede_ai":true},
            "evil_centipede_body": {"name":"Evil","health":25,"damage":10,"size":1,"speed":1,
                                    "ai_type":"hostile","centipede_ai":true,"noEggDrop":true}
        })",
                                      R"({
            "wand": {"name":"Wand","damage":0,"size":1,"cooldown":1500,"count":1,
                     "petMobRandom":true,"petCount":1,"petCountMax":3}
        })",
                                      error)) {
            std::printf("    (the chain wand fixture did not load: %s)\n", error.c_str());
        }
        return r;
    }();
    return registry;
}

/// A caster at super with a flower to look at, and the spawner driven against
/// the rig's own content. MobAiSystem is not running here: the caster has a
/// target when the test says it does.
struct WandRig {
    const ContentRegistry& content;
    Sim sim;
    Entity caster = NULL_ENTITY;
    Entity flower = NULL_ENTITY;
    double reload = 0.0;

    // Initialize the wand rig.
    // Time O(bytes + T), space O(bytes + S) (including spawnMob() and mobIndex()).
    explicit WandRig(const ContentRegistry& loaded, const char* id = "caster") : content(loaded) {
        caster = sim.spawner.spawnMob(sim.world, sim.terrain, content, content.mobIndex(id),
                                      Rarity::Super, kCentre, Realm::Overworld, 0.0, sim.rng);
        flower = makePlayer(sim.world, kCentre + Vec2{300.0, 0.0});
        reload = content.petalStats(content.mob(content.mobIndex(id)).petalRing.petalIndex,
                                    Rarity::Super)
                     .reloadMillis;
    }
    // Advance the wand rig by one tick.
    // Time O(ticks + T), space O(S).
    void tick(int ticks = 1) {
        for (int i = 0; i < ticks; ++i) {
            sim.spawner.run(sim.world, sim.terrain, content, Sim::overworld({kCentre}), sim.rng,
                            sim.now, net::kTickSeconds, sim.commands);
            sim.commands.flush();
            sim.now += net::kTickMillis;
        }
    }
    /// Enough ticks for every wand to have come round once.
    /// Build the lap.
    /// Time O(T), space O(S) (including tick()).
    void lap() { tick(static_cast<int>(std::ceil(reload / net::kTickMillis)) + 2); }
    // Aim the wand rig.
    // Time O(1), space O(1).
    void aim() { sim.world.get<MobAi>(caster).target = flower; }
    // Get the squads.
    // Time O(1), space O(1).
    const std::vector<std::vector<Entity>>& squads() {
        return sim.world.get<MobWandRing>(caster).squads;
    }
    // Get the summons.
    // Time O(entities), space O(1).
    std::vector<Entity> summons() {
        std::vector<Entity> out;
        Query<WandSummon> all{sim.world};
        // Collect matching entities.
        // Callback time O(1), space O(1) (amortized).
        all.each([&](Entity e, WandSummon&) { out.push_back(e); });
        return out;
    }
};

} // namespace

// Check that a wand is raised only at somebody.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_wand_is_raised_only_at_somebody) {
    // A boss stays awake with nobody near, and a squad standing in an empty
    // field would only be replaced for ever by the next.
    WandRig rig(wandContent());
    CHECK_EQ(rig.squads().size(), std::size_t(5));
    rig.lap();
    rig.lap();
    CHECK(rig.summons().empty());

    rig.aim();
    rig.tick();
    CHECK(!rig.summons().empty());
    // And with the target gone, nothing more comes out.
    rig.sim.world.get<MobAi>(rig.caster).target = NULL_ENTITY;
    const std::size_t out = rig.summons().size();
    rig.lap();
    CHECK_EQ(rig.summons().size(), out);
}

// Check that each wand rolls a squad of its own one wand at a time.
// Time O(setup + ticks * tickCost), space O(state).
TEST(each_wand_rolls_a_squad_of_its_own_one_wand_at_a_time) {
    WandRig rig(wandContent());
    rig.aim();
    // Get the rolled.
    // Callback time O(squads), space O(1).
    const auto rolled = [&] {
        std::size_t count = 0;
        for (const std::vector<Entity>& squad : rig.squads()) count += squad.empty() ? 0 : 1;
        return count;
    };

    // The first on the tick the caster has somebody, and not all five with it.
    rig.tick();
    CHECK_EQ(rolled(), std::size_t(1));
    // The next a fifth of the reload later, so each comes round on the reload.
    const int slice = static_cast<int>(rig.reload / 5.0 / net::kTickMillis);
    rig.tick(slice - 1);
    CHECK_EQ(rolled(), std::size_t(1));
    rig.tick(2);
    CHECK_EQ(rolled(), std::size_t(2));
    rig.lap();
    CHECK_EQ(rolled(), std::size_t(5));

    const std::uint16_t fighter = rig.content.mobIndex("fighter");
    const std::uint16_t guard = rig.content.mobIndex("guard");
    World& world = rig.sim.world;
    std::size_t counted = 0;
    for (const std::vector<Entity>& squad : rig.squads()) {
        // The wand's own count, as a flower's wand rolls it.
        CHECK(squad.size() >= 1 && squad.size() <= 3);
        counted += squad.size();
        for (const Entity pet : squad) {
            // Only what fights: never the passive mob, never another caster.
            const MobType& type = world.get<MobType>(pet);
            CHECK(type.configIndex == fighter || type.configIndex == guard);
            // Held to ultra, as a nest's minion is: never a boss of its own.
            CHECK(type.rarity == Rarity::Ultra);
            // Nothing to farm, and leashed to what conjured it.
            CHECK(!world.has<Bounty>(pet));
            CHECK_EQ(world.get<WandSummon>(pet).caster, rig.caster);
            CHECK_EQ(world.get<HoleTether>(pet).hole, rig.caster);
            // On the caster's target from the start, whatever it is in the
            // wild, and seeing as far as the caster sees.
            const MobAi& mind = world.get<MobAi>(pet);
            CHECK(mind.kind == AiKind::Hostile);
            CHECK_EQ(mind.target, rig.flower);
            CHECK(mind.aggroRange >= world.get<MobAi>(rig.caster).aggroRange);
            // Out of the caster's middle.
            CHECK(distance(world.get<Transform>(pet).position, kCentre) < 2.0);
            // A pet's body and health at that tier, not a wild ultra's, and
            // the bite both ladders agree on.
            const MobConfig& config = rig.content.mob(type.configIndex);
            const MobStats wild = rig.content.mobStats(type.configIndex, Rarity::Ultra);
            const double ladder = petalStatScale(Rarity::Ultra);
            CHECK_NEAR(world.get<Body>(pet).radius, wild.radius * petBodyScale(Rarity::Ultra), 1e-9);
            CHECK(world.get<Body>(pet).radius < wild.radius);
            CHECK_NEAR(world.get<Body>(pet).mass, wild.mass, 1e-9);
            CHECK_NEAR(world.get<MobType>(pet).sizeJitter, petBodyScale(Rarity::Ultra), 1e-9);
            CHECK_NEAR(world.get<Health>(pet).max, config.health * ladder, 1e-9);
            CHECK_NEAR(world.get<Health>(pet).current, config.health * ladder, 1e-9);
            CHECK(world.get<Health>(pet).max < wild.health);
            CHECK_NEAR(world.get<ContactDamage>(pet).amount, wild.damage, 1e-6);
        }
    }
    CHECK_EQ(rig.summons().size(), counted);
}

// Check that a wand rolls again only once the last of its squad is gone.
// Time O(width + squads * items + T), space O(items + S).
TEST(a_wand_rolls_again_only_once_the_last_of_its_squad_is_gone) {
    WandRig rig(wandContent());
    rig.aim();
    rig.lap();
    World& world = rig.sim.world;
    const std::vector<std::vector<Entity>> first = rig.squads();

    // Standing squads stay exactly as they are, lap after lap.
    rig.lap();
    rig.lap();
    CHECK(rig.squads() == first);

    // A corpse is gone as far as the wand is concerned, and the rest of the
    // squad still holds it.
    const std::size_t wand = 2;
    for (std::size_t i = 1; i < first[wand].size(); ++i) world.add<Dead>(first[wand][i]);
    rig.lap();
    CHECK(rig.squads()[wand] == std::vector<Entity>{first[wand][0]});

    // The last of it goes: this wand rolls within a lap, and no other does.
    world.destroy(first[wand][0]);
    rig.lap();
    CHECK(!rig.squads()[wand].empty());
    for (const Entity pet : rig.squads()[wand]) {
        CHECK(std::find(first[wand].begin(), first[wand].end(), pet) == first[wand].end());
    }
    for (std::size_t w = 0; w < first.size(); ++w) {
        if (w != wand) CHECK(rig.squads()[w] == first[w]);
    }
}

// Check that what a wand conjured goes the way its caster went.
// Time O(setup + ticks * tickCost), space O(state).
TEST(what_a_wand_conjured_goes_the_way_its_caster_went) {
    // Killed: the lot pop with it.
    {
        WandRig rig(wandContent());
        rig.aim();
        rig.lap();
        const std::vector<Entity> out = rig.summons();
        CHECK(!out.empty());
        rig.sim.world.add<Dead>(rig.caster);
        rig.tick();
        for (const Entity pet : out) CHECK(rig.sim.world.has<Dead>(pet));
    }
    // Despawned: destroyed with no chance to run anything, and they follow
    // without a corpse between them.
    {
        WandRig rig(wandContent());
        rig.aim();
        rig.lap();
        const std::vector<Entity> out = rig.summons();
        CHECK(!out.empty());
        rig.sim.world.destroy(rig.caster);
        rig.tick();
        for (const Entity pet : out) CHECK(!rig.sim.world.isAlive(pet));
    }
}

// Check that a centipede out of a wand pays for no part of itself.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_centipede_out_of_a_wand_pays_for_no_part_of_itself) {
    WandRig rig(chainWandContent());
    rig.aim();
    rig.lap();
    World& world = rig.sim.world;
    const std::uint16_t head = rig.content.mobIndex("evil_centipede");
    for (const std::vector<Entity>& squad : rig.squads()) {
        CHECK(!squad.empty());
        // Every bead is the squad's, or a wand would roll again with a body
        // still crawling, and each is free of the bounty it was born with.
        CHECK_EQ(squad.size() % (static_cast<std::size_t>(kCentipedeSegmentCount) + 1),
                 std::size_t(0));
        for (const Entity bead : squad) {
            CHECK(world.has<BodySegment>(bead));
            CHECK(!world.has<Bounty>(bead));
            CHECK_EQ(world.get<WandSummon>(bead).caster, rig.caster);
        }
        CHECK_EQ(world.get<MobType>(squad.front()).configIndex, head);
        // Closed up on the head at the pet's size, not strung out at the wild
        // animal's.
        for (const Entity bead : squad) {
            const BodySegment& link = world.get<BodySegment>(bead);
            if (link.head) continue;
            const double reach = link.spacing;
            CHECK(reach > 0.0);
            CHECK_NEAR(distance(world.get<Transform>(bead).position,
                                world.get<Transform>(link.ahead).position),
                       reach, 1e-6);
            const double beadRadius =
                rig.content.mobStats(world.get<MobType>(bead).configIndex, Rarity::Ultra).radius;
            const double leaderRadius = link.segmentIndex == 1
                                            ? rig.content.mobStats(head, Rarity::Ultra).radius
                                            : beadRadius;
            CHECK_NEAR(reach,
                       rig.content.mob(head).segmentSpacing(leaderRadius, beadRadius) *
                           petBodyScale(Rarity::Ultra),
                       1e-9);
        }
    }
    // And every bead goes with the caster, though only the heads are leashed.
    const std::vector<Entity> out = rig.summons();
    world.destroy(rig.caster);
    rig.tick();
    for (const Entity bead : out) CHECK(!world.isAlive(bead));
}

// Check that neither a caster nor its summons can be divided or turned.
// Time O(setup + ticks * tickCost), space O(state).
TEST(neither_a_caster_nor_its_summons_can_be_divided_or_turned) {
    // A summon turned or divided would come out carrying the bounty it was
    // stripped of, and a caster's squads are not a thing a piece could inherit.
    WandRig rig(wandContent());
    rig.aim();
    rig.tick();
    const std::vector<Entity> out = rig.summons();
    CHECK(!out.empty());
    if (out.empty()) return;
    World& world = rig.sim.world;
    const std::uint16_t into = rig.content.mobIndex("fighter");
    for (const Entity mob : {rig.caster, out.front()}) {
        CHECK_EQ(rig.sim.spawner.convertMob(world, rig.sim.terrain, rig.content, mob, into,
                                            rig.sim.now, rig.sim.rng),
                 NULL_ENTITY);
        CHECK(!rig.sim.spawner.divideMob(world, rig.sim.terrain, rig.content, mob, 2, rig.sim.now,
                                         rig.sim.rng));
    }
}

// Check that a ring of petals that hatch nothing summons nothing.
// Time O(T), space O(S) (including wandContent() and lap()).
TEST(a_ring_of_petals_that_hatch_nothing_summons_nothing) {
    // The glitch flower's kind of ring: drawn, and that is all.
    WandRig rig(wandContent(), "dressed");
    CHECK(!rig.sim.world.has<MobWandRing>(rig.caster));
    rig.aim();
    rig.lap();
    CHECK(rig.summons().empty());
}

// Check that the pyramid beetles stand undead on a line through their super figure.
// Time O(items + T), space O(S).
TEST(the_pyramid_beetles_stand_undead_on_a_line_through_their_super_figure) {
    // User, 2026-10-21: "It should stay undead for 30 seconds at super, and
    // linear scaling for rarities" -- the mummy beetle first, then "Also do
    // for pharoah beetle". User, 2026-10-22: "Mummy beetles should stay
    // undead for 1 second at common and 30 seconds at super. The scaling is
    // linear." User, 2026-10-23: "The mummy beetle undead time should be
    // changed to 8 seconds at super" -- Common stays 1 second, so a second a
    // tier. The pharaoh keeps the first line, an eighth of its 30-second
    // Super figure a tier.
    Sim sim;
    const std::uint16_t mummy = shipped().mobIndex("mummy_beetle");
    const std::uint16_t pharaoh = shipped().mobIndex("pharaoh_beetle");
    CHECK(mummy != kInvalidIndex);
    CHECK(pharaoh != kInvalidIndex);
    if (mummy == kInvalidIndex || pharaoh == kInvalidIndex) return;
    {
        const MobConfig& config = shipped().mob(mummy);
        const double perTier = 7000.0 / 7.0;
        CHECK_NEAR(mobUndeadMillis(config, Rarity::Common), 1000.0, 1e-9);
        CHECK_NEAR(mobUndeadMillis(config, Rarity::Uncommon), 1000.0 + perTier, 1e-9);
        CHECK_NEAR(mobUndeadMillis(config, Rarity::Rare), 1000.0 + 2.0 * perTier, 1e-9);
        CHECK_NEAR(mobUndeadMillis(config, Rarity::Ultra), 1000.0 + 6.0 * perTier, 1e-9);
        CHECK_NEAR(mobUndeadMillis(config, Rarity::Super), 8000.0, 1e-9);
        CHECK_NEAR(mobUndeadMillis(config, Rarity::Eternal), 1000.0 + 8.0 * perTier, 1e-9);
    }
    {
        const MobConfig& config = shipped().mob(pharaoh);
        CHECK_NEAR(mobUndeadMillis(config, Rarity::Super), 30000.0, 1e-9);
        CHECK_NEAR(mobUndeadMillis(config, Rarity::Common), 3750.0, 1e-9);
        CHECK_NEAR(mobUndeadMillis(config, Rarity::Rare), 11250.0, 1e-9);
        CHECK_NEAR(mobUndeadMillis(config, Rarity::Ultra), 26250.0, 1e-9);
        CHECK_NEAR(mobUndeadMillis(config, Rarity::Eternal), 33750.0, 1e-9);
    }
    // Nothing else in the shipped content rises.
    for (std::uint16_t i = 0; i < shipped().mobCount(); ++i) {
        if (i == mummy || i == pharaoh) continue;
        CHECK_NEAR(mobUndeadMillis(shipped().mob(i), Rarity::Super), 0.0, 1e-12);
    }
    // And a spawned one carries its tier's time.
    const Entity e = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), mummy, Rarity::Epic,
                                          kCentre, Realm::Overworld, sim.now, sim.rng);
    CHECK(e != NULL_ENTITY);
    if (e == NULL_ENTITY) return;
    CHECK(sim.world.has<RisesUndead>(e));
    if (const RisesUndead* rises = sim.world.tryGet<RisesUndead>(e)) {
        CHECK_NEAR(rises->millis, 4000.0, 1e-9);
    }
}

// Check that a broken tomb lies open a while and lets a mummy out a third of the time.
// Time O(entities + mobs + T), space O(S).
TEST(a_broken_tomb_lies_open_a_while_and_lets_a_mummy_out_a_third_of_the_time) {
    // The tomb (2026-10-21, user): when it is broken it lies there opened for a
    // while, and one time in three a mummy beetle comes out of it.
    Sim sim;
    const std::uint16_t tomb = shipped().mobIndex("tomb");
    const std::uint16_t mummy = shipped().mobIndex("mummy_beetle");
    CHECK(tomb != kInvalidIndex);
    CHECK(mummy != kInvalidIndex);
    if (tomb == kInvalidIndex || mummy == kInvalidIndex) return;
    const MobConfig& config = shipped().mob(tomb);
    CHECK(config.deathSpawn.present);
    CHECK_EQ(config.deathSpawn.mobIndex, mummy);
    CHECK_NEAR(config.deathSpawn.chance, 1.0 / 3.0, 1e-3);
    CHECK(config.remainsMillis > 0.0);
    // Nothing comes out of a tomb that is merely being hit any more.
    CHECK(config.spawnWaves.empty());

    // Get the mummies.
    // Callback time O(mobs), space O(1).
    const auto mummies = [&] {
        int n = 0;
        Query<MobType> mobs{sim.world};
        // Count matching mobs.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobType& type) {
            if (type.configIndex == mummy) {
                ++n;
                CHECK_EQ(type.rarity, Rarity::Rare);
            }
        });
        return n;
    };
    constexpr int kTombs = 300;
    for (int i = 0; i < kTombs; ++i) {
        const Entity e = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), tomb, Rarity::Rare,
                                              kCentre, Realm::Overworld, sim.now, sim.rng);
        CHECK(e != NULL_ENTITY);
        if (e == NULL_ENTITY) return;
        sim.world.add<Dead>(e, Dead{NULL_ENTITY});
        sim.spawner.answerDeaths(sim.world, sim.terrain, shipped(), {e}, sim.rng, sim.now, 0.0,
                                 sim.commands);
        sim.commands.flush();
        sim.world.destroy(e);
    }
    const int out = mummies();
    CHECK(out >= kTombs / 3 - 30);
    CHECK(out <= kTombs / 3 + 30);

    // One opened shell per tomb, drawn at the tomb's own size, and only for as
    // long as remains_ms says.
    std::vector<Entity> shells;
    Query<MobRemains, Replicated> remains{sim.world};
    // Collect matching remains.
    // Callback time O(1), space O(1) (amortized).
    remains.each([&](Entity e, MobRemains& shell, Replicated& replicated) {
        shells.push_back(e);
        CHECK(shell.radius > 0.0);
        CHECK(replicated.kind == net::EntityKind::Effect);
        CHECK_EQ(replicated.typeIndex, static_cast<std::uint16_t>(GroundEffectKind::OpenTomb));
    });
    CHECK_EQ(shells.size(), static_cast<std::size_t>(kTombs));
    const double lifetime = config.remainsMillis / 1000.0;
    sim.spawner.answerDeaths(sim.world, sim.terrain, shipped(), {}, sim.rng, sim.now,
                             lifetime - 0.1, sim.commands);
    sim.commands.flush();
    for (const Entity e : shells) CHECK(sim.world.isAlive(e));
    sim.spawner.answerDeaths(sim.world, sim.terrain, shipped(), {}, sim.rng, sim.now, 0.2,
                             sim.commands);
    sim.commands.flush();
    for (const Entity e : shells) CHECK(!sim.world.isAlive(e));
}

// Check that a mob asked for at universal spawns an apex.
// Time O(T), space O(S) (including spawnMob() and shipped()).
TEST(a_mob_asked_for_at_universal_spawns_an_apex) {
    // Universal is a petal tier. An operator's `spawn bee universal`, or a
    // nest offset past the top, comes out at the top of the ladder.
    Sim sim;
    const Entity e = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(),
                                          shipped().mobIndex("bee"), Rarity::Universal, kCentre,
                                          Realm::Overworld, 0.0, sim.rng);
    CHECK(e != NULL_ENTITY);
    if (e == NULL_ENTITY) return;
    CHECK_EQ(sim.world.get<MobType>(e).rarity, Rarity::Apex);
}

// Check that a spawned mob wears its tiers armor.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_spawned_mob_wears_its_tiers_armor) {
    Sim sim;
    const std::uint16_t leafbug = shipped().mobIndex("leafbug");
    const Entity common = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), leafbug,
                                               Rarity::Common, kCentre, Realm::Overworld, 0.0,
                                               sim.rng);
    CHECK_NEAR(sim.world.get<Armor>(common).amount, 10.0, 1e-9);

    // The cap: ultra and apex wear the same 729x, so a leafbug tops out at
    // 7290 rather than running the damage ladder to the end of the table.
    const Entity apex = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), leafbug,
                                             Rarity::Apex, kCentre, Realm::Overworld, 0.0,
                                             sim.rng);
    CHECK_NEAR(sim.world.get<Armor>(apex).amount, 7290.0, 1e-9);

    // A mob that states nothing wears the default 1 at common.
    const Entity bee = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(),
                                            shipped().mobIndex("bee"), Rarity::Common, kCentre,
                                            Realm::Overworld, 0.0, sim.rng);
    CHECK_NEAR(sim.world.get<Armor>(bee).amount, 1.0, 1e-9);
}

// Check that an unknown mob index spawns nothing.
// Time O(T), space O(S) (including spawnMob() and shipped()).
TEST(an_unknown_mob_index_spawns_nothing) {
    Sim sim;
    CHECK_EQ(sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), kInvalidIndex, Rarity::Common,
                                  kCentre, Realm::Overworld, 0.0, sim.rng),
             NULL_ENTITY);
    CHECK_EQ(sim.world.size(), std::size_t(0));
}

// ---------------------------------------------------------------------------
// Population control
// ---------------------------------------------------------------------------
//
// THE INVARIANT these tests are written against: every ambient mob in the
// world stands inside a spawn BAND, or is the escort or body segment of one
// that does. There is no second population driver behind the bands -- the
// per-viewer density fill that used to stock the ground an author had not
// drawn on is gone -- so a viewer on open ground is owed nothing, and a test
// that wants mobs has to put a band under them.

// Check that a band converges to the population its own area buys.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_band_converges_to_the_population_its_own_area_buys) {
    // What "converges" means now. A band's target is kTargetMobDensity over
    // the area of its outline; it stocks itself to that whoever is looking,
    // and then holds. The number is derived here the same way the spawner
    // derives it, so a change to the density is a change to both.
    //
    // POPULATION, not entities. A band is the size of several screens, so most
    // of what it holds is latent at any moment and counting MobTags would be
    // counting the flower's viewport.
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "garden 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{kCentre};

    for (int i = 0; i < 400; ++i) sim.tick(players);

    const int target = bandTarget(band);
    CHECK(target > 20);   // a band worth measuring convergence against
    // Most of the way there rather than exactly there: stocking is drained a
    // chunk per pass and a sample in somebody's lap is thrown away.
    CHECK(sim.populationIn(band) >= target * 3 / 4);
    // And never past it. The bound is on what the BAND placed: a hole's brood
    // and a centipede's body are children of a mob the band asked for rather
    // than spawns the band asked for, and a garden roster is full of both.
    CHECK(sim.bandPlacedIn(band) + static_cast<int>(sim.latent().size()) <= target);

    // Some of it is awake, because somebody is standing in the middle of it.
    // A band that stocked itself and woke none of it would satisfy every
    // count above and be an empty field to play in.
    CHECK(sim.mobsIn(band) > 0);

    // It holds: a converged population does not keep creeping upward. The
    // whole world this time, escorts included, because a nest going on
    // producing forever is exactly what this would catch.
    const int settled = sim.mobCount() + static_cast<int>(sim.latent().size());
    for (int i = 0; i < 400; ++i) sim.tick(players);
    CHECK(sim.mobCount() + static_cast<int>(sim.latent().size()) <=
          settled + kMaxNestChildren);
}

// Check that the whole map is stocked whether or not anybody is looking.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_whole_map_is_stocked_whether_or_not_anybody_is_looking) {
    // The rule this file is built around. A band holds the population its own
    // area buys wherever it is drawn: nobody has to be near it, nobody has to
    // have visited it, and the flower below never goes anywhere near the
    // second one.
    const Rect near{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    const Rect away{kCentre.x + 12000.0, kCentre.y + 12000.0, 6000.0, 6000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {near, away}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{kCentre};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    // A dozen screens away, never seen, and full.
    CHECK(sim.populationIn(away) >= bandTarget(away) * 3 / 4);
    // And not one unit of that costs the tick anything: there is no entity in
    // it at all. That is the whole trade -- the map is the size of its area,
    // the simulation is the size of the viewports.
    CHECK_EQ(sim.mobsIn(away), 0);

    // The band under the flower is just as full, and some of it is awake.
    CHECK(sim.populationIn(near) >= bandTarget(near) * 3 / 4);
    CHECK(sim.mobsIn(near) > 0);
    // Awake means the part they can SEE, not the whole band: a 6000-unit band
    // is several screens across.
    CHECK(sim.mobsIn(near) < sim.populationIn(near));
}

// Check that a mob nobody is near becomes a record again and comes back.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_nobody_is_near_becomes_a_record_again_and_comes_back) {
    // The other direction, and what makes the population stable rather than
    // churning: walking away does not DESTROY the mobs behind you, it puts
    // them back to sleep where they stand. Walk back and the same band is
    // still full.
    const Rect band{kCentre.x - 1500.0, kCentre.y - 1500.0, 3000.0, 3000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    int arrivals = 0;
    sim.spawner.onSpawn = [&](std::uint16_t, Rarity, Realm) { ++arrivals; };
    const std::vector<Vec2> here{kCentre};
    for (int i = 0; i < 400; ++i) sim.tick(here);

    const int awake = sim.mobsIn(band);
    const int population = sim.populationIn(band);
    CHECK(awake > 0);

    // Off to the other side of the map, and wait out the grace period. Twice,
    // because a mob that was still in view on the pass the flower left gets
    // its full period from then.
    const std::vector<Vec2> elsewhere{Vec2{5000.0, 5000.0}};
    sim.tick(elsewhere);
    sim.jump(kMobDespawnDelayMillis + 1000.0, elsewhere);
    sim.jump(kMobDespawnDelayMillis + 1000.0, elsewhere);

    // Nothing there is simulated any more, and nothing was LOST: the same
    // population is standing there, all of it asleep.
    CHECK_EQ(sim.mobsIn(band), 0);
    CHECK(sim.populationIn(band) >= population - 5);
    CHECK(sim.spawner.census().demotedTotal >= awake);

    // Walk back. It is awake again within a population pass or two, and it did
    // not have to be spawned from nothing to get there.
    const int promotedBefore = sim.spawner.census().promotedTotal;
    const int arrivalsBefore = arrivals;
    CHECK(arrivalsBefore > 0);
    for (int i = 0; i < 60; ++i) sim.tick(here);
    CHECK(sim.mobsIn(band) > 0);
    CHECK(sim.spawner.census().promotedTotal > promotedBefore);
    CHECK_EQ(arrivals, arrivalsBefore);
}

// Check that ground a player has just cleared does not refill in front of them.
// Time O(setup + ticks * tickCost), space O(state).
TEST(ground_a_player_has_just_cleared_does_not_refill_in_front_of_them) {
    // The map is full everywhere and tops itself up the moment anything dies,
    // so something has to stop the replacements appearing on the screen of the
    // player who just cleared it. That is what a record's ready time is for:
    // a kill's replacement placed where nobody was looking is awake at once,
    // and one placed inside a live viewport waits out
    // kInViewRespawnMin..Max first.
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{kCentre};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    const Rect screen{kCentre.x - kSpawnViewportHalfWidth, kCentre.y - kSpawnViewportHalfHeight,
                      kSpawnViewportHalfWidth * 2.0, kSpawnViewportHalfHeight * 2.0};
    const int cleared = sim.mobsIn(screen);
    CHECK(cleared > 2);

    // Kill everything the flower can see, the way a player would: marked Dead
    // for the spawner to bank, then reaped. Destroying them outright is what
    // an operator's killall does, and that is refilled AT ONCE -- see
    // an_operators_killall_refills_the_screen_it_cleared_within_a_second.
    std::vector<Entity> doomed;
    Query<MobTag, Transform> mobs{sim.world};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity e, MobTag&, Transform& transform) {
        if (screen.contains(transform.position)) doomed.push_back(e);
    });
    for (const Entity e : doomed) sim.world.add<Dead>(e, Dead{NULL_ENTITY});
    sim.tick(players);
    for (const Entity e : doomed) {
        if (sim.world.isAlive(e)) sim.world.destroy(e);
    }
    CHECK_EQ(sim.mobsIn(screen), 0);

    // Two seconds later the band has already replaced them in its books --
    // the map does not wait to be full -- and the flower's own screen has not.
    for (int i = 0; i < 60; ++i) sim.tick(players);
    CHECK(sim.populationIn(band) >= (bandTarget(band) * 3) / 4);
    CHECK(sim.mobsIn(screen) <= cleared / 2);
}

// Check that nothing ever wakes in a flower's lap.
// Time O(setup + ticks * tickCost), space O(state).
TEST(nothing_ever_wakes_in_a_flowers_lap) {
    // The report this pins: "a mob spawned on top of me and killed me".
    //
    // The placement test a record was written under was made against where the
    // players were AT THE TIME. A replacement then waits out its in-view delay
    // -- up to twelve seconds -- and a flower moves 300 units a second, so by
    // the time the record may wake, the player who cleared that ground can be
    // standing exactly on it. Waking it there materialises a body already
    // touching the flower, and body damage is dealt on the very next tick.
    //
    // So the clearance is re-tested at the moment the ENTITY appears, and a
    // record that fails it is left asleep rather than woken or thrown away.
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;

    // Stock it cold, from the far side of the map: every one of these records
    // is ready the instant it exists, so nothing below is waiting on a delay.
    const std::vector<Vec2> away{Vec2{kCentre.x + 40000.0, kCentre.y + 40000.0}};
    for (int i = 0; i < 400; ++i) sim.tick(away);
    const std::vector<SpawnSystem::LatentSite> stocked = sim.latent();
    CHECK(stocked.size() > 10);

    // Now stand a flower ON one of them -- the worst case the moving player
    // above arrives at -- and leave it there.
    const Vec2 underfoot = stocked.front().position;
    const std::vector<Vec2> standing{underfoot};
    for (int i = 0; i < 200; ++i) sim.tick(standing);

    // The band woke: this is not a test that passes because nothing happened.
    CHECK(sim.mobsWithin(underfoot, kSpawnViewportHalfWidth) > 0);
    // And not one of them is in the flower's lap.
    CHECK_EQ(sim.mobsWithin(underfoot, kMinSpawnDistance), 0);

    // Held asleep, not dropped: the record is still the band's, and it comes
    // to life as soon as the flower takes a step away from it.
    bool held = false;
    for (const SpawnSystem::LatentSite& site : sim.latent()) {
        if (distance(site.position, underfoot) < kMinSpawnDistance) held = true;
    }
    CHECK(held);
    const std::vector<Vec2> stepped{underfoot + Vec2{kMinSpawnDistance + 400.0, 0.0}};
    for (int i = 0; i < 200; ++i) sim.tick(stepped);
    CHECK(sim.mobsWithin(underfoot, kMinSpawnDistance) > 0);
}

// Check that an afk flower has no lap.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_afk_flower_has_no_lap) {
    // The anti-AFK rule: a flower nobody has steered for kAfkMillis gives up
    // the clearance above, and the band wakes a mob right on top of it.
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;

    const std::vector<Vec2> away{Vec2{kCentre.x + 40000.0, kCentre.y + 40000.0}};
    for (int i = 0; i < 400; ++i) sim.tick(away);
    const std::vector<SpawnSystem::LatentSite> stocked = sim.latent();
    CHECK(stocked.size() > 10);

    // A real flower this time, since AFK is read off its PlayerInput, standing
    // on a record a moment short of the line: it still has its lap.
    const Vec2 underfoot = stocked.front().position;
    const Entity flower = makePlayer(sim.world, underfoot);
    PlayerInput input;
    input.stillMillis = kAfkMillis - 1.0;
    sim.world.add<PlayerInput>(flower, input);
    const std::vector<Vec2> standing{underfoot};
    for (int i = 0; i < 200; ++i) sim.tick(standing);
    CHECK(sim.mobsWithin(underfoot, kSpawnViewportHalfWidth) > 0);
    CHECK_EQ(sim.mobsWithin(underfoot, kMinSpawnDistance), 0);

    // Over it, the records under its feet wake where they are.
    sim.world.get<PlayerInput>(flower).stillMillis = kAfkMillis;
    for (int i = 0; i < 200; ++i) sim.tick(standing);
    CHECK(sim.mobsWithin(underfoot, kMinSpawnDistance) > 0);

    // One touch of the controls and it has its lap back: nothing new wakes in
    // it. (What already did is the band's now, and stays.)
    sim.world.get<PlayerInput>(flower).stillMillis = 0.0;
    const int inLap = sim.mobsWithin(underfoot, kMinSpawnDistance);
    for (int i = 0; i < 200; ++i) sim.tick(standing);
    CHECK(sim.mobsWithin(underfoot, kMinSpawnDistance) <= inLap);
}

namespace {

/// Records inside the rectangle `half` around `centre`, leaving out the ones
/// held asleep because they are in the flower's lap there.
/// Get the asleep in view.
/// Time O(items + zones * mobs), space O(zones * mobs).
int asleepInView(Sim& sim, Vec2 centre, Vec2 half) {
    int asleep = 0;
    for (const SpawnSystem::LatentSite& site : sim.latent()) {
        const Vec2 offset = site.position - centre;
        if (std::abs(offset.x) > half.x || std::abs(offset.y) > half.y) continue;
        // Generous for a bee: the lap is kMinSpawnDistance plus both bodies.
        if (distance(site.position, centre) < kMinSpawnDistance + 200.0) continue;
        ++asleep;
    }
    return asleep;
}

} // namespace

// Check that a cold band is full and awake on its first pass.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_cold_band_is_full_and_awake_on_its_first_pass) {
    // The first player onto an empty server sees a FULL band on the first
    // tick, rather than mobs trickling in over the next half minute. Nothing
    // rations it: no allowance per pass on stocking, none on waking, and no
    // wait on a fresh record because it landed on somebody's screen.
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{kCentre};

    sim.tick(players);

    CHECK(sim.populationIn(band) >= bandTarget(band) - 1);
    const Rect screen{kCentre.x - kSpawnViewportHalfWidth, kCentre.y - kSpawnViewportHalfHeight,
                      kSpawnViewportHalfWidth * 2.0, kSpawnViewportHalfHeight * 2.0};
    CHECK(sim.mobsIn(screen) > 5);
    CHECK_EQ(asleepInView(sim, kCentre, {kSpawnViewportHalfWidth, kSpawnViewportHalfHeight}), 0);
}

// Check that a flower that jumps across a band lands on a waking screen.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_that_jumps_across_a_band_lands_on_a_waking_screen) {
    // The report this pins: "when I bubble, it takes a while for mobs to
    // appear". A bubble covers thousands of units in a moment, which no wake
    // margin sized for walking covers, and waking only on the population pass
    // left the screen it landed on empty until the next one.
    const Rect band{kCentre.x - 6000.0, kCentre.y - 3000.0, 12000.0, 6000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const Vec2 before{kCentre.x - 4000.0, kCentre.y};
    const Vec2 after{kCentre.x + 4000.0, kCentre.y};

    // The first tick is a population pass: everything round `before` wakes,
    // and nothing round `after`, which is far outside its wake margin.
    sim.tick({before});
    const Rect landing{after.x - kSpawnViewportHalfWidth, after.y - kSpawnViewportHalfHeight,
                       kSpawnViewportHalfWidth * 2.0, kSpawnViewportHalfHeight * 2.0};
    CHECK_EQ(sim.mobsIn(landing), 0);

    // One tick later -- well inside the pass's half second -- the flower is
    // across the band, and the screen it landed on is awake on that tick.
    sim.tick({after});
    CHECK(sim.mobsIn(landing) > 5);
    CHECK_EQ(asleepInView(sim, after, {kSpawnViewportHalfWidth, kSpawnViewportHalfHeight}), 0);
}

// Check that a camera petal's wide view is awake from edge to edge.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_camera_petals_wide_view_is_awake_from_edge_to_edge) {
    // Eternal antennae draws ten default screens of world. The band has to be
    // awake across ALL of it -- the flower's own reported viewport is the box,
    // not a default one with the band empty outside a patch around the flower.
    const Rect band{kCentre.x - 10000.0, kCentre.y - 6000.0, 20000.0, 12000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const Vec2 drawn{kViewportWidth * 10.0, kViewportHeight * 10.0};
    const Entity flower = makePlayer(sim.world, kCentre);
    sim.world.add<PlayerLocation>(flower, PlayerLocation{drawn});
    const std::vector<Vec2> players{kCentre};

    sim.tick(players);

    const Rect screen{kCentre.x - drawn.x * 0.5, kCentre.y - drawn.y * 0.5, drawn.x, drawn.y};
    CHECK(sim.mobsIn(screen) > bandTarget(band) / 2);
    CHECK_EQ(asleepInView(sim, kCentre, drawn * 0.5), 0);
}

// Check that a band mob nobody is near goes back to sleep within seconds.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_band_mob_nobody_is_near_goes_back_to_sleep_within_seconds) {
    // Sleeping loses nothing -- the record wakes as the same mob in the same
    // place -- so it happens a few seconds after the last flower leaves, not
    // half a minute. Thirty seconds of every roaming flower's trail kept awake
    // was what filled mobCap.
    const Rect band{kCentre.x - 1500.0, kCentre.y - 1500.0, 3000.0, 3000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    for (int i = 0; i < 30; ++i) sim.tick({kCentre});
    const int population = sim.populationIn(band);
    CHECK(sim.mobsIn(band) > 0);

    const std::vector<Vec2> elsewhere{Vec2{5000.0, 5000.0}};
    const int ticks =
        static_cast<int>((kLatentSleepDelayMillis + 2.0 * kPopulationIntervalMillis) / net::kTickMillis);
    for (int i = 0; i < ticks; ++i) sim.tick(elsewhere);
    CHECK_EQ(sim.mobsIn(band), 0);
    CHECK_EQ(sim.populationIn(band), population);
}

// Check that a flower standing still puts nothing to sleep.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_standing_still_puts_nothing_to_sleep) {
    // The box that keeps a mob awake is BIGGER than the box that wakes it, so
    // nothing is woken already outside it. The other way round, every mob
    // woken in the strip between the two was put back to sleep at the end of
    // its grace period and woken again on the next pass, for as long as
    // anybody stood there. (This harness runs no AI: nothing walks away.)
    const Rect band{kCentre.x - 4000.0, kCentre.y - 4000.0, 8000.0, 8000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{kCentre};
    for (int i = 0; i < 30; ++i) sim.tick(players);
    const int awake = sim.mobCount();
    const int promoted = sim.spawner.census().promotedTotal;
    CHECK(awake > 10);

    for (int i = 0; i < 4; ++i) sim.jump(kMobDespawnDelayMillis + 1000.0, players);
    CHECK_EQ(sim.spawner.census().demotedTotal, 0);
    CHECK_EQ(sim.spawner.census().promotedTotal, promoted);
    CHECK_EQ(sim.mobCount(), awake);
}

// Check that a centipedes body goes to sleep with its head.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_centipedes_body_goes_to_sleep_with_its_head) {
    // The head holds the band's slot; the body holds none, and on its own
    // clock it would outlive the head by up to half a minute -- counted
    // against the cap, and with its first bead promoted to a head of its own.
    const Rect band{kCentre.x - 1500.0, kCentre.y - 1500.0, 3000.0, 3000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "centipede 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    for (int i = 0; i < 30; ++i) sim.tick({kCentre});
    int segments = 0;
    Query<MobTag, BodySegment> links{sim.world};
    // Inspect each link.
    // Callback time O(1), space O(1).
    links.each([&](Entity, MobTag&, BodySegment& link) { segments += link.head ? 0 : 1; });
    CHECK(segments > 0);

    const std::vector<Vec2> elsewhere{Vec2{5000.0, 5000.0}};
    sim.tick(elsewhere);
    sim.jump(kLatentSleepDelayMillis + 1000.0, elsewhere);
    sim.jump(kPopulationIntervalMillis, elsewhere);
    CHECK_EQ(sim.mobCount(), 0);
}

// Check that when the cap binds the nearest records wake first.
// Time O(setup + ticks * tickCost), space O(state).
TEST(when_the_cap_binds_the_nearest_records_wake_first) {
    // mobCap is the one ceiling, and when it binds the ORDER decides what
    // stays asleep: the far edge of the view, never the ground the flower is
    // standing on -- not whichever band happens to be listed last.
    const Rect band{kCentre.x - 6000.0, kCentre.y - 6000.0, 12000.0, 12000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    sim.spawner.mobCap = 12;
    sim.tick({kCentre});

    CHECK_EQ(sim.mobCount(), 12);
    double farthestAwake = 0.0;
    Query<MobTag, Transform> mobs{sim.world};
    // Inspect each mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity, MobTag&, Transform& transform) {
        farthestAwake = std::max(farthestAwake, distance(transform.position, kCentre));
    });
    const Vec2 wake{kSpawnViewportHalfWidth + kLatentWakeMargin,
                    kSpawnViewportHalfHeight + kLatentWakeMargin};
    double nearestAsleep = std::numeric_limits<double>::infinity();
    for (const SpawnSystem::LatentSite& site : sim.latent()) {
        const Vec2 offset = site.position - kCentre;
        if (std::abs(offset.x) > wake.x || std::abs(offset.y) > wake.y) continue;
        // Held for the flower's lap, which is a different rule.
        if (distance(site.position, kCentre) < kMinSpawnDistance + 200.0) continue;
        nearestAsleep = std::min(nearestAsleep, distance(site.position, kCentre));
    }
    CHECK(std::isfinite(nearestAsleep));
    CHECK(farthestAwake <= nearestAsleep);
}

// Check that an operators killall refills the screen it cleared within a second.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_operators_killall_refills_the_screen_it_cleared_within_a_second) {
    // A killall DESTROYS: no corpse, nothing for the band to bank. The band
    // notices the slots by their absence and hands each one back where its mob
    // was last counted, at once -- so the screen the operator cleared is full
    // again within a second, rather than its share of a band-wide top-up
    // going everywhere else.
    //
    // The share that comes back AWAKE is summed over several streams. Each
    // slot is scattered about where it was lost, so some land out of sight and
    // wait as records, and one stream comes back anywhere from about 0.7 to
    // 0.9 of what was cleared: on a single seed the bar below was a coin toss
    // that any change to the spawn stream -- one roll more or less -- could
    // flip either way.
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    const Rect screen{kCentre.x - kSpawnViewportHalfWidth, kCentre.y - kSpawnViewportHalfHeight,
                      kSpawnViewportHalfWidth * 2.0, kSpawnViewportHalfHeight * 2.0};
    const std::vector<Vec2> players{kCentre};
    int awakeTotal = 0;
    int refilledTotal = 0;
    for (const std::uint32_t seed : {0xC0FFEEu, 1u, 2u, 3u, 4u, 5u}) {
        WorldMaps maps;
        makeBandedWorld(maps, {band}, "bee 100%");
        Sim sim;
        sim.rng = Rng(seed);
        sim.spawner.worldMaps = &maps;
        for (int i = 0; i < 400; ++i) sim.tick(players);

        const int awake = sim.mobCount();
        const int onScreen = sim.mobsIn(screen);
        CHECK(onScreen > 5);

        Query<MobTag> mobs{sim.world};
        for (const Entity e : mobs.collect()) sim.world.destroy(e);
        CHECK_EQ(sim.mobCount(), 0);

        for (int i = 0; i < net::kTicksPerSecond; ++i) sim.tick(players);

        CHECK(sim.populationIn(band) >= bandTarget(band) - 1);
        // A uniform top-up would put a sixth of the refill on this box.
        CHECK(sim.mobsIn(screen) >= onScreen / 2);
        awakeTotal += awake;
        refilledTotal += sim.mobCount();
    }
    CHECK(refilledTotal >= awakeTotal * 3 / 4);
}

// Check that a mob turned into another is the same animal in the same bands slot.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_turned_into_another_is_the_same_animal_in_the_same_bands_slot) {
    // What a yin yang does to a C++ (SpawnSystem::convertMob). A band names
    // no C++ -- it comes out of the computer group -- so a band's bee stands
    // in for one: what is pinned is the swap, whatever the two mobs are.
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{kCentre};
    for (int i = 0; i < 400; ++i) sim.tick(players);
    // Get the population.
    // Callback time O(archetypes + zones * mobs), space O(zones * mobs).
    const auto population = [&] { return sim.mobCount() + static_cast<int>(sim.latent().size()); };
    const int stocked = population();

    Entity bee = NULL_ENTITY;
    Query<MobTag, AmbientMob> mobs{sim.world};
    // Check the matching mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobTag&, AmbientMob& ambient) {
        if (bee == NULL_ENTITY && ambient.zone != kInvalidIndex) bee = e;
    });
    CHECK(bee != NULL_ENTITY);
    if (bee == NULL_ENTITY) return;
    const Entity flower = makePlayer(sim.world, kCentre);
    sim.world.get<Bounty>(bee).credit(flower, 42.0);
    Health& wounds = sim.world.get<Health>(bee);
    wounds.current = wounds.max * 0.25;
    const Rarity tier = sim.world.get<MobType>(bee).rarity;
    const Vec2 at = sim.world.get<Transform>(bee).position;
    const AmbientMob slot = sim.world.get<AmbientMob>(bee);

    const std::uint16_t cMinus = shipped().mobIndex("c--");
    CHECK(cMinus != kInvalidIndex);
    const Entity turned =
        sim.spawner.convertMob(sim.world, sim.terrain, shipped(), bee, cMinus, sim.now, sim.rng);
    CHECK(turned != NULL_ENTITY);
    if (turned == NULL_ENTITY) return;
    CHECK(!sim.world.isAlive(bee));
    CHECK_EQ(sim.world.get<MobType>(turned).configIndex, cMinus);
    CHECK(sim.world.get<MobType>(turned).rarity == tier);
    CHECK_NEAR(distance(sim.world.get<Transform>(turned).position, at), 0.0, 1e-9);
    CHECK_NEAR(sim.world.get<Health>(turned).fraction(), 0.25, 1e-9);
    const std::vector<Bounty::Share>& ledger = sim.world.get<Bounty>(turned).contributors();
    CHECK_EQ(ledger.size(), std::size_t(1));
    if (ledger.size() == 1) {
        CHECK_EQ(ledger[0].player, flower);
        CHECK_NEAR(ledger[0].damage, 42.0, 1e-9);
    }
    CHECK_EQ(sim.world.get<AmbientMob>(turned).zone, slot.zone);
    CHECK_EQ(sim.world.get<AmbientMob>(turned).spawnOrder, slot.spawnOrder);

    // The band does not read the bee as one that vanished and refill it: the
    // C-- holds its slot.
    for (int i = 0; i < net::kTicksPerSecond; ++i) sim.tick(players);
    CHECK_EQ(population(), stocked);

    // Nothing to turn once it is gone.
    CHECK_EQ(sim.spawner.convertMob(sim.world, sim.terrain, shipped(), bee, cMinus, sim.now,
                                    sim.rng),
             NULL_ENTITY);
}

namespace {

/// Every piece of a divided mob standing in `world`.
/// Get the divided pieces.
/// Time O(entities), space O(1).
std::vector<Entity> dividedPieces(World& world) {
    std::vector<Entity> pieces;
    Query<MobTag, DividedMob> all{world};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    all.each([&](Entity e, MobTag&, DividedMob&) { pieces.push_back(e); });
    return pieces;
}

} // namespace

// Check that a divided mob comes apart into pieces holding a share each.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_divided_mob_comes_apart_into_pieces_holding_a_share_each) {
    // What a divider does to a mob (SpawnSystem::divideMob).
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{kCentre};
    for (int i = 0; i < 400; ++i) sim.tick(players);
    // Get the population.
    // Callback time O(archetypes + zones * mobs), space O(zones * mobs).
    const auto population = [&] { return sim.mobCount() + static_cast<int>(sim.latent().size()); };
    const int stocked = population();

    Entity bee = NULL_ENTITY;
    Query<MobTag, AmbientMob> mobs{sim.world};
    // Check the matching mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobTag&, AmbientMob& ambient) {
        if (bee == NULL_ENTITY && ambient.zone != kInvalidIndex) bee = e;
    });
    CHECK(bee != NULL_ENTITY);
    if (bee == NULL_ENTITY) return;
    const Entity flower = makePlayer(sim.world, kCentre);
    sim.world.get<Bounty>(bee).credit(flower, 40.0);
    Health& wounds = sim.world.get<Health>(bee);
    wounds.current = wounds.max * 0.5;
    const Health before = wounds;
    const MobType type = sim.world.get<MobType>(bee);
    const Body body = sim.world.get<Body>(bee);
    const double xp = sim.world.get<Bounty>(bee).xp;
    const double bite = sim.world.get<ContactDamage>(bee).amount;
    const Vec2 at = sim.world.get<Transform>(bee).position;
    const AmbientMob slot = sim.world.get<AmbientMob>(bee);
    Afflictions& afflictions = sim.world.get<Afflictions>(bee);
    afflictions.poisonPerSecond = 8.0;
    afflictions.poisonStacks.push_back(PoisonStack{flower, 8.0, sim.now + 5000.0});

    CHECK(sim.spawner.divideMob(sim.world, sim.terrain, shipped(), bee, 2, sim.now, sim.rng));
    // The bee that was hit is one of the two.
    CHECK(sim.world.isAlive(bee));
    const std::vector<Entity> pieces = dividedPieces(sim.world);
    CHECK_EQ(pieces.size(), std::size_t(2));
    if (pieces.size() != 2) return;
    for (const Entity piece : pieces) {
        CHECK_EQ(sim.world.get<DividedMob>(piece).pieces, 2);
        CHECK_EQ(sim.world.get<MobType>(piece).configIndex, type.configIndex);
        CHECK(sim.world.get<MobType>(piece).rarity == type.rarity);
        const Health& health = sim.world.get<Health>(piece);
        CHECK_NEAR(health.max, before.max * 0.5, 1e-9);
        CHECK_NEAR(health.current, before.current * 0.5, 1e-9);
        // Half the size, not half the area.
        const double radius = sim.world.get<Body>(piece).radius;
        CHECK_NEAR(radius, body.radius * 0.5, 1e-9);
        CHECK_NEAR(sim.world.get<Body>(piece).mass,
                   body.mass * bodyMassForRadius(radius) / bodyMassForRadius(body.radius), 1e-9);
        CHECK_NEAR(sim.world.get<MobType>(piece).sizeJitter, type.sizeJitter * 0.5, 1e-9);
        CHECK_NEAR(sim.world.get<ContactDamage>(piece).amount, bite * 0.5, 1e-9);
        const Bounty& pay = sim.world.get<Bounty>(piece);
        CHECK_NEAR(pay.xp, xp * 0.5, 1e-9);
        CHECK_EQ(pay.contributors().size(), std::size_t(1));
        if (pay.contributors().size() == 1) {
            CHECK_EQ(pay.contributors()[0].player, flower);
            CHECK_NEAR(pay.contributors()[0].damage, 20.0, 1e-9);
        }
        const Afflictions& ailing = sim.world.get<Afflictions>(piece);
        CHECK_NEAR(ailing.poisonPerSecond, 4.0, 1e-9);
        CHECK_EQ(ailing.poisonStacks.size(), std::size_t(1));
        if (ailing.poisonStacks.size() == 1) {
            CHECK_NEAR(ailing.poisonStacks[0].perSecond, 4.0, 1e-9);
        }
    }
    // Either side of where it stood, far enough that they just touch.
    const Vec2 one = sim.world.get<Transform>(pieces[0]).position;
    const Vec2 two = sim.world.get<Transform>(pieces[1]).position;
    CHECK_NEAR(distance(one, two), body.radius, 1e-6);
    CHECK_NEAR(distance((one + two) * 0.5, at), 0.0, 1e-6);

    // The slot stays with the bee that holds it, and the piece holds none.
    const Entity piece = pieces[0] == bee ? pieces[1] : pieces[0];
    CHECK_EQ(sim.world.get<AmbientMob>(bee).zone, slot.zone);
    CHECK_EQ(sim.world.get<AmbientMob>(bee).spawnOrder, slot.spawnOrder);
    CHECK_EQ(sim.world.get<AmbientMob>(piece).zone, std::uint16_t(kInvalidIndex));

    // A mob divides once, either of them.
    CHECK(!sim.spawner.divideMob(sim.world, sim.terrain, shipped(), bee, 2, sim.now, sim.rng));
    CHECK(!sim.spawner.divideMob(sim.world, sim.terrain, shipped(), piece, 2, sim.now, sim.rng));
    CHECK_EQ(dividedPieces(sim.world).size(), std::size_t(2));

    // The band does not read either of them as a gap to fill.
    for (int i = 0; i < net::kTicksPerSecond; ++i) sim.tick(players);
    CHECK_EQ(population(), stocked + 1);

    // Everyone gone: the bee sleeps back into the record it held, which wakes
    // whole, and the piece, which holds no slot, is gone for good.
    const std::vector<Vec2> elsewhere{kCentre + Vec2{15000.0, 15000.0}};
    const int grace = static_cast<int>(kMobDespawnDelayMillis / net::kTickMillis) + 40;
    for (int i = 0; i < grace; ++i) sim.tick(elsewhere);
    CHECK(!sim.world.isAlive(bee));
    CHECK(!sim.world.isAlive(piece));
    CHECK_EQ(population(), stocked);
}

// Check that a mob divided four ways holds a quarter each and stands in a ring.
// Time O(n^2 + T), space O(bytes + pieces + S) (amortized).
TEST(a_mob_divided_four_ways_holds_a_quarter_each_and_stands_in_a_ring) {
    // A rock as well as a bee: no shove moves a rock, and two bodies on one
    // exact spot have no direction for separation to push them along.
    for (const char* id : {"bee", "rock"}) {
        Sim sim;
        const std::uint16_t type = shipped().mobIndex(id);
        const Entity mob = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), type,
                                                Rarity::Rare, kCentre, Realm::Overworld, 0.0,
                                                sim.rng);
        const Health before = sim.world.get<Health>(mob);
        const double radius = sim.world.get<Body>(mob).radius;
        CHECK(sim.spawner.divideMob(sim.world, sim.terrain, shipped(), mob, 4, 0.0, sim.rng));
        const std::vector<Entity> pieces = dividedPieces(sim.world);
        CHECK_EQ(pieces.size(), std::size_t(4));
        if (pieces.size() != 4) return;
        std::vector<Vec2> places;
        for (const Entity piece : pieces) {
            CHECK_EQ(sim.world.get<DividedMob>(piece).pieces, 4);
            CHECK_NEAR(sim.world.get<Health>(piece).max, before.max * 0.25, 1e-9);
            CHECK_NEAR(sim.world.get<Body>(piece).radius, radius * 0.25, 1e-9);
            places.push_back(sim.world.get<Transform>(piece).position);
        }
        // No two on top of each other: the closest are just touching.
        double closest = 1e18;
        for (std::size_t i = 0; i < places.size(); ++i) {
            for (std::size_t j = i + 1; j < places.size(); ++j) {
                closest = std::min(closest, distance(places[i], places[j]));
            }
        }
        CHECK_NEAR(closest, radius * 0.5, 1e-6);
    }
}

// Check that what cannot come apart stays whole when divided.
// Time O(items + T), space O(S).
TEST(what_cannot_come_apart_stays_whole_when_divided) {
    Sim sim;
    // Spawn the requested entity.
    // Callback time O(T), space O(S) (including spawnMob() and shipped()).
    const auto spawn = [&](std::uint16_t type, Rarity rarity) {
        return sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), type, rarity, kCentre,
                                    Realm::Overworld, 0.0, sim.rng);
    };
    // Build the refused.
    // Callback time O(T), space O(S) (including mobCount() and divideMob()).
    const auto refused = [&](Entity mob) {
        CHECK(mob != NULL_ENTITY);
        if (mob == NULL_ENTITY) return;
        const double max = sim.world.get<Health>(mob).max;
        const int mobs = sim.mobCount();
        CHECK(!sim.spawner.divideMob(sim.world, sim.terrain, shipped(), mob, 2, 0.0, sim.rng));
        CHECK(!sim.world.has<DividedMob>(mob));
        CHECK_NEAR(sim.world.get<Health>(mob).max, max, 1e-9);
        CHECK_EQ(sim.mobCount(), mobs);
    };

    const std::uint16_t bee = shipped().mobIndex("bee");
    // A biome holds one of each, and would cull the rest.
    refused(spawn(bee, Rarity::Eternal));
    refused(spawn(bee, Rarity::Apex));
    // A pet is its owner's; a nest, a chain and a mob that leaves something
    // behind are more than one body.
    const Entity pet = spawn(bee, Rarity::Common);
    sim.world.add<Pet>(pet);
    refused(pet);
    refused(spawn(shipped().mobIndex("fire_ant_hole"), Rarity::Epic));
    refused(spawn(shipped().mobIndex("tomb"), Rarity::Epic));
    for (std::size_t i = 0; i < shipped().mobCount(); ++i) {
        const MobConfig& config = shipped().mob(static_cast<std::uint16_t>(i));
        if (config.segmentCount > 0 && config.segmentBodyIndex != kInvalidIndex) {
            refused(spawn(static_cast<std::uint16_t>(i), Rarity::Common));
            break;
        }
    }

    // Nothing to divide once it is dead or gone.
    const Entity corpse = spawn(bee, Rarity::Common);
    sim.world.add<Dead>(corpse, Dead{NULL_ENTITY});
    CHECK(!sim.spawner.divideMob(sim.world, sim.terrain, shipped(), corpse, 2, 0.0, sim.rng));
    const Entity gone = spawn(bee, Rarity::Common);
    sim.world.destroy(gone);
    CHECK(!sim.spawner.divideMob(sim.world, sim.terrain, shipped(), gone, 2, 0.0, sim.rng));

    // At the cap there is no room for a second one.
    const Entity crowded = spawn(bee, Rarity::Common);
    const int cap = sim.spawner.mobCap;
    sim.spawner.mobCap = sim.spawner.census().mobs;
    refused(crowded);
    sim.spawner.mobCap = cap;

    // A super is below that line: it comes apart, and was announced once.
    const Entity super = spawn(bee, Rarity::Super);
    const std::size_t announced = sim.spawner.bossSpawns.size();
    CHECK(sim.spawner.divideMob(sim.world, sim.terrain, shipped(), super, 2, 0.0, sim.rng));
    CHECK_EQ(sim.spawner.bossSpawns.size(), announced);
}

// Check that a piece of a divided mob has its share of every drop rate.
// Time O(items + T), space O(S).
TEST(a_piece_of_a_divided_mob_has_its_share_of_every_drop_rate) {
    World world;
    SpatialGrid grid;
    CommandBuffer commands{world};
    ShippedLoot loot;
    EventQueue events;
    Rng rng(4242);
    const std::uint16_t bee = shipped().mobIndex("bee");
    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    // What each of 600 kills left.
    // Find the left edge.
    // Callback time O(drops + T), space O(S) (amortized).
    const auto left = [&](int pieces) {
        std::vector<int> kills;
        for (int i = 0; i < 600; ++i) {
            const Entity corpse = makeCorpse(world, bee, Rarity::Rare, kCentre, player, {player});
            if (pieces > 0) world.add<DividedMob>(corpse, DividedMob{pieces});
            loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
            commands.flush();
            const std::vector<Entity> drops = liveDrops(world);
            kills.push_back(static_cast<int>(drops.size()));
            for (const Entity drop : drops) world.destroy(drop);
        }
        return kills;
    };
    // Get the total.
    // Callback time O(kills), space O(1).
    const auto total = [](const std::vector<int>& kills) {
        int sum = 0;
        for (const int n : kills) sum += n;
        return sum;
    };
    const std::vector<int> whole = left(0);
    const int full = total(whole);
    CHECK(full > 0);
    CHECK_NEAR(total(left(2)) / static_cast<double>(full), 0.5, 0.1);
    CHECK_NEAR(total(left(4)) / static_cast<double>(full), 0.25, 0.05);

    // Item by item, not all or nothing: a mob that leaves several things leaves
    // some of them as a piece, and that takes a mob leaving more than one.
    const int most = *std::max_element(whole.begin(), whole.end());
    CHECK(most >= 2);
    const std::vector<int> halves = left(2);
    CHECK(std::any_of(halves.begin(), halves.end(),
                      // Check whether the entry matches.
                      // Callback time O(1), space O(1).
                      [&](int n) { return n > 0 && n < most; }));
}

// Check that no part of a waking animal lands in a flower's lap.
// Time O(setup + ticks * tickCost), space O(state).
TEST(no_part_of_a_waking_animal_lands_in_a_flowers_lap) {
    // The lap test has to measure what actually appears. Not the nominal
    // radius -- the size roll comes after the test -- and not the head alone:
    // a centipede brings nine more bodies trailing behind it, and laid out at
    // a random bearing they cross whatever flower is standing beside the head.
    const Rect band{kCentre.x - 2000.0, kCentre.y - 2000.0, 4000.0, 4000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "centipede 100%", 100.0);
    Sim sim;
    sim.spawner.worldMaps = &maps;

    // Stocked cold from far off, so every record is ready the moment a
    // flower arrives; then a crowd of flowers spread over the band.
    const std::vector<Vec2> away{Vec2{kCentre.x + 40000.0, kCentre.y + 40000.0}};
    sim.tick(away);
    // A super is placed live wherever it rolled and never sleeps, so the
    // flowers below can be standing on one that was there first. That is the
    // flowers arriving, not a mob appearing; only what wakes afterwards counts.
    Query<MobTag> before{sim.world};
    const std::vector<Entity> alreadyThere = before.collect();
    std::vector<Vec2> crowd;
    for (int gx = -1; gx <= 1; ++gx) {
        for (int gy = -1; gy <= 1; ++gy) {
            const Vec2 at = kCentre + Vec2{gx * 1300.0, gy * 1300.0};
            makePlayer(sim.world, at);
            crowd.push_back(at);
        }
    }
    for (int i = 0; i < 60; ++i) sim.tick(crowd);

    int woke = 0;
    int inALap = 0;
    Query<MobTag, Transform, Body> mobs{sim.world};
    // Inspect each mob.
    // Callback time O(points + items), space O(1).
    mobs.each([&](Entity e, MobTag&, Transform& transform, Body& body) {
        if (std::find(alreadyThere.begin(), alreadyThere.end(), e) != alreadyThere.end()) return;
        ++woke;
        for (const Vec2 flower : crowd) {
            const double edgeGap =
                distance(transform.position, flower) - body.radius - kPlayerBaseRadius;
            if (edgeGap < kMinSpawnDistance - 1e-6) ++inALap;
        }
    });
    CHECK(woke > 20);
    CHECK_EQ(inALap, 0);
}

// Check that a killed mob is replaced where it died rather than anywhere in its band.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_killed_mob_is_replaced_where_it_died_rather_than_anywhere_in_its_band) {
    // The difference between a band that is evenly full and one that is full
    // on paper. These bands are millions of square units and a viewport is a
    // few: hand a casualty's slot back to the band at large and a player
    // farming one corner strips it while the far side of the same band quietly
    // goes over density. The map would still report itself full the whole
    // time, which is exactly the failure that is hard to see.
    const Rect band{kCentre.x - 6000.0, kCentre.y - 6000.0, 12000.0, 12000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;

    // One corner of it, a long way from the middle. The watched box is the
    // kill radius plus the scatter, so every honest replacement lands inside
    // it -- and it is about a seventh of the band, so a band-wide replacement
    // seldom does.
    //
    // The kill radius is wide because this harness runs no AI. Nothing walks
    // back into a circle the flower keeps clearing; it only gets back the
    // replacements that happen to land inside it. At 900 units the circle ran
    // dry within two or three rounds, and the kill count swung from 2 to 24
    // with the random seed.
    const Vec2 corner{band.x + 2000.0, band.y + 2000.0};
    constexpr double kKillRadius = 1500.0;
    const double watchedHalf = kKillRadius + kRespawnScatter + 100.0;
    const Rect watched{corner.x - watchedHalf, corner.y - watchedHalf, watchedHalf * 2.0,
                       watchedHalf * 2.0};

    const std::vector<Vec2> visiting{corner};
    for (int i = 0; i < 300; ++i) sim.tick(visiting);
    const int before = sim.populationIn(watched);
    CHECK(before > 3);

    // Farm it, the way a player does: marked Dead so the spawner meets them as
    // casualties rather than as mobs that simply vanished, then reaped as the
    // runtime reaps them.
    int killed = 0;
    for (int round = 0; round < 8; ++round) {
        std::vector<Entity> doomed;
        Query<MobTag, Transform> mobs{sim.world};
        // Collect matching mobs.
        // Callback time O(1), space O(1) (amortized).
        mobs.each([&](Entity e, MobTag&, Transform& transform) {
            if (sim.world.has<Dead>(e)) return;
            if (distance(transform.position, corner) > kKillRadius) return;
            doomed.push_back(e);
        });
        // Marked outside the walk: adding a component moves the entity to
        // another archetype, which relocates the rows the walk is holding.
        for (const Entity e : doomed) sim.world.add<Dead>(e, Dead{NULL_ENTITY});
        killed += static_cast<int>(doomed.size());
        sim.tick(visiting);
        for (const Entity e : doomed) {
            if (sim.world.isAlive(e)) sim.world.destroy(e);
        }
        // Long enough for the replacements to come back: they wait out
        // kInViewRespawnMin..Max first, because this is somebody's screen.
        for (int i = 0; i < 500; ++i) sim.tick(visiting);
    }
    CHECK(killed > 15);

    // Every one of those slots came back to this corner. Spread over the band
    // instead, they would have gone to a hundred and forty million square
    // units of somewhere else and left the corner permanently thin.
    CHECK(sim.populationIn(watched) >= before - 3);
}

// Check that a band with respawn seconds refills a cleared screen that fast.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_band_with_respawn_seconds_refills_a_cleared_screen_that_fast) {
    // The fire ant hell's top zones breed: a mob killed on somebody's screen
    // is back in half a second rather than the usual 1..4. Cleared, then
    // looked at 1.2 seconds on -- after the half second and two population
    // passes, before most of the usual rolls are up.
    const Rect band{kCentre.x - 900.0, kCentre.y - 500.0, 1800.0, 1000.0};
    int recovered[2] = {0, 0};
    int cleared[2] = {0, 0};
    for (int breeds = 0; breeds < 2; ++breeds) {
        WorldMaps maps;
        // Dense enough to have a crowd in a screen-sized band.
        if (breeds) makeBreedingBandWorld(maps, band, "bee 100%", 0.5);
        else makeBandedWorld(maps, {band}, "bee 100%");
        Sim sim;
        sim.spawner.worldMaps = &maps;
        const std::vector<Vec2> viewer{kCentre};
        for (int round = 0; round < 6; ++round) {
            for (int i = 0; i < 300; ++i) sim.tick(viewer);
            std::vector<Entity> doomed;
            Query<MobTag, Transform> mobs{sim.world};
            // Collect matching mobs.
            // Callback time O(1), space O(1) (amortized).
            mobs.each([&](Entity e, MobTag&, Transform& at) {
                if (!sim.world.has<Dead>(e) && band.contains(at.position)) doomed.push_back(e);
            });
            for (const Entity e : doomed) sim.world.add<Dead>(e, Dead{NULL_ENTITY});
            cleared[breeds] += static_cast<int>(doomed.size());
            sim.tick(viewer);
            for (const Entity e : doomed) {
                if (sim.world.isAlive(e)) sim.world.destroy(e);
            }
            for (int i = 0; i < static_cast<int>(1200.0 / net::kTickMillis); ++i) {
                sim.tick(viewer);
            }
            recovered[breeds] += sim.mobsIn(band);
        }
    }
    std::printf("cleared %d/%d, back after 1.2s: usual %d, breeding %d\n", cleared[0],
                cleared[1], recovered[0], recovered[1]);
    CHECK(cleared[0] > 10 && cleared[1] > 10);
    // Every slot of a breeding band is back; the usual roll has most still
    // waiting.
    CHECK(recovered[1] * 10 >= cleared[1] * 8);
    CHECK(recovered[0] * 2 < recovered[1]);
}

// Check that the fire ant hells mythic and ultra zones breed.
// Time O(n^3 + T), space O(bytes + S) (including shippedMaps()).
TEST(the_fire_ant_hells_mythic_and_ultra_zones_breed) {
    // Its prestige twin is the same map, zones and all, so it breeds too;
    // counted here on the plain one.
    int breeding = 0;
    for (const MapData& map : shippedMaps().maps()) {
        if (map.prestige()) continue;
        for (const MapElement& element : map.elements()) {
            if (element.respawnMillis < 0.0) continue;
            ++breeding;
            CHECK_EQ(map.id(), std::string("ant_hell"));
            CHECK_NEAR(element.respawnMillis, 500.0, 1e-9);
            CHECK(element.difficulty >= 80.0);
        }
    }
    CHECK_EQ(breeding, 2);
}

// Check that a band hunted for one mob keeps its tables mix.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_band_hunted_for_one_mob_keeps_its_tables_mix) {
    // What gets killed is not what the table rolls. A tanky mob nobody
    // bothers with (a termite mound) outlives every termite round it, and if
    // each kill's slot were re-rolled at the table's odds the band would
    // ratchet toward whatever survives. Here only ladybugs die, and the band
    // has to stay half ladybugs anyway.
    const Rect band{kCentre.x - 6000.0, kCentre.y - 6000.0, 12000.0, 12000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 50% ladybug 50%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::uint16_t ladybug = shipped().mobIndex("ladybug");
    const std::uint16_t bee = shipped().mobIndex("bee");

    // Mix the next value into the result.
    // Callback time O(items + zones * mobs), space O(zones * mobs).
    const auto mix = [&](int& bees, int& ladybugs) {
        bees = ladybugs = 0;
        // Count the matches.
        // Callback time O(1), space O(1).
        const auto count = [&](std::uint16_t type) {
            if (type == bee) ++bees;
            if (type == ladybug) ++ladybugs;
        };
        for (const SpawnSystem::LatentSite& site : sim.latent()) count(site.mobIndex);
        Query<MobTag, MobType> mobs{sim.world};
        // Check the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, MobType& type) {
            if (!sim.world.has<Dead>(e)) count(type.configIndex);
        });
    };

    // Wander the band so many screens' worth of it get hunted.
    int killed = 0;
    for (int round = 0; round < 40; ++round) {
        const Vec2 at{band.x + 1500.0 + (round % 5) * 2200.0,
                      band.y + 1500.0 + ((round / 5) % 5) * 2200.0};
        const std::vector<Vec2> visiting{at};
        for (int i = 0; i < 40; ++i) sim.tick(visiting);
        std::vector<Entity> doomed;
        Query<MobTag, MobType> mobs{sim.world};
        // Collect matching mobs.
        // Callback time O(1), space O(1) (amortized).
        mobs.each([&](Entity e, MobTag&, MobType& type) {
            if (type.configIndex == ladybug && !sim.world.has<Dead>(e)) doomed.push_back(e);
        });
        for (const Entity e : doomed) sim.world.add<Dead>(e, Dead{NULL_ENTITY});
        killed += static_cast<int>(doomed.size());
        sim.tick(visiting);
        for (const Entity e : doomed) {
            if (sim.world.isAlive(e)) sim.world.destroy(e);
        }
    }
    // Let the last replacements land.
    for (int i = 0; i < 400; ++i) sim.tick({kCentre});

    int bees = 0;
    int ladybugs = 0;
    mix(bees, ladybugs);
    CHECK(killed > bandTarget(band) / 2);
    const double share = static_cast<double>(ladybugs) / static_cast<double>(bees + ladybugs);
    CHECK(share > 0.42);
    CHECK(share < 0.58);
}

// Check that a singular band holds one mob however large it is drawn.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_singular_band_holds_one_mob_however_large_it_is_drawn) {
    // The one band whose SIZE says nothing about its population. An ordinary
    // band is stocked to its area times a density, which is the right rule for
    // ground and the wrong one for a creature there is meant to be one of: the
    // queen's band is drawn over the whole hell because she may be anywhere in
    // it, not because the hell should hold a hundred queens.
    //
    // Stated against bandTarget() rather than against a bare 1, because that
    // is the number the flag has to beat: a band this size is worth dozens of
    // mobs, so "exactly one" would also be what a band the spawner had simply
    // failed to fill looks like.
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    CHECK(bandTarget(band) > 20);

    WorldMaps maps;
    makeSingularBandWorld(maps, band, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{kCentre};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    // POPULATION, awake or not: most of a band this size is latent at any
    // moment, and counting entities would be counting the flower's viewport.
    CHECK_EQ(sim.populationIn(band), 1);
    // And it holds there rather than creeping up by a mob a pass.
    for (int i = 0; i < 400; ++i) sim.tick(players);
    CHECK_EQ(sim.populationIn(band), 1);
}

// Check that a singular bands one mob comes back anywhere in it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_singular_bands_one_mob_comes_back_anywhere_in_it) {
    // The counterpoint to the scatter rule above. A casualty's slot is handed
    // back within kRespawnScatter of the corpse, which is what keeps a band the
    // size of a district evenly full -- and a band of ONE has no evenness to
    // keep. Hand its slot back where it fell and the next queen is always in
    // the room the last one died in, which turns a hunt across the map into a
    // farm at one coordinate.
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    WorldMaps maps;
    makeSingularBandWorld(maps, band, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;

    // Where the band's one mob is, awake or not. A record is not an entity, so
    // this is the only question that can be asked between kills.
    // Get the where.
    // Callback time O(zones * mobs), space O(zones * mobs).
    const auto where = [&]() -> Vec2 {
        Vec2 at{};
        bool found = false;
        Query<MobTag, Transform> mobs{sim.world};
        // Find the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, Transform& transform) {
            if (!found) { at = transform.position; found = true; }
        });
        if (found) return at;
        const std::vector<SpawnSystem::LatentSite> records = sim.latent();
        return records.empty() ? Vec2{} : records.front().position;
    };

    for (int i = 0; i < 400; ++i) sim.tick(std::vector<Vec2>{kCentre});

    double furthest = 0;
    for (int round = 0; round < 8; ++round) {
        // Walk to it -- to a step away from it, not onto it. One mob in a
        // band this size is latent almost everywhere, and a record nobody is
        // near is never an entity to kill; a record somebody is STANDING ON is
        // deliberately held asleep rather than woken into their lap, which is
        // what kMinSpawnDistance means at wake time.
        const std::vector<Vec2> visiting{where() + Vec2{kMinSpawnDistance + 400.0, 0.0}};
        Entity target = NULL_ENTITY;
        for (int i = 0; i < 600 && target == NULL_ENTITY; ++i) {
            sim.tick(visiting);
            Query<MobTag> mobs{sim.world};
            // Find the matching mob.
            // Callback time O(1), space O(1).
            mobs.each([&](Entity e, MobTag&) {
                if (target == NULL_ENTITY && !sim.world.has<Dead>(e)) target = e;
            });
        }
        if (target == NULL_ENTITY) {
            std::fprintf(stderr, "[test] the singular band never woke its mob\n");
            CHECK(false);
            return;
        }

        // Killed the way a player kills it: marked Dead so the spawner meets a
        // casualty rather than a mob that vanished, then reaped.
        const Vec2 died = sim.world.get<Transform>(target).position;
        sim.world.add<Dead>(target, Dead{NULL_ENTITY});
        sim.tick(visiting);
        if (sim.world.isAlive(target)) sim.world.destroy(target);
        // Past the in-view wait its replacement was given: this is somebody's
        // screen, so the slot does not come back on the next tick.
        for (int i = 0; i < 500; ++i) sim.tick(visiting);

        CHECK_EQ(sim.populationIn(band), 1);
        furthest = std::max(furthest, distance(where(), died));
    }

    // Rolled over the whole outline, so across eight kills it turns up a long
    // way from where it was killed at least once -- which under the scatter
    // rule it could not, by construction.
    CHECK(furthest > kRespawnScatter * 2.0);
}

// Check that a boss is a live mob wherever it rolled and never sleeps.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_boss_is_a_live_mob_wherever_it_rolled_and_never_sleeps) {
    // Supers and up are the exception: they are placed as entities whatever
    // corner of the map their band is in, they are never put back to sleep,
    // and they are never recycled. A boss is an event -- chat was told, the
    // bots were sent -- so it has to be standing there when somebody arrives.
    const Rect band{kCentre.x + 12000.0, kCentre.y + 12000.0, 1500.0, 1500.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%", 200.0);   // difficulty 200: all supers
    Sim sim;
    sim.spawner.worldMaps = &maps;
    // A flower on the far side of the map: the band is never in anyone's view.
    const std::vector<Vec2> players{Vec2{5000.0, 5000.0}};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    CHECK(sim.mobsIn(band) > 0);
    // Not one of them is a record. A boss the spawner had quietly filed away
    // is a boss the announcement promised and the raid cannot find.
    for (const SpawnSystem::LatentSite& site : sim.latent()) {
        CHECK(rarityIndex(site.rarity) < rarityIndex(kAnnouncedRarity));
    }

    // And they outlast the grace period with nobody anywhere near them.
    const int standing = sim.mobsIn(band);
    sim.jump(kMobDespawnDelayMillis + 1000.0, players);
    sim.jump(kMobDespawnDelayMillis + 1000.0, players);
    CHECK_EQ(sim.mobsIn(band), standing);
}

// Check that a boss announces itself whatever placed it.
// Time O(spawns + T), space O(S).
TEST(a_boss_announces_itself_whatever_placed_it) {
    // Not just a band stocking itself: the arena, a nest, a script and the
    // operator console all reach the world through spawnMob, and the
    // announcement is made THERE. That is what makes "every boss is announced"
    // a property of the spawner rather than a thing each caller has to
    // remember.
    Sim sim;
    const std::uint16_t bee = shipped().mobIndex("bee");
    CHECK(bee != kInvalidIndex);

    const Entity boss = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), bee, Rarity::Super,
                                             kCentre, Realm::Overworld, sim.now, sim.rng);
    CHECK(boss != NULL_ENTITY);
    CHECK_EQ(sim.spawner.bossSpawns.size(), std::size_t(1));
    if (!sim.spawner.bossSpawns.empty()) {
        const SpawnSystem::BossSpawn& announced = sim.spawner.bossSpawns.front();
        // The entity rides with it, so the runtime can hand the bot controller
        // something it can follow rather than a coordinate that is already
        // stale by the time the raid sets off.
        CHECK_EQ(announced.entity, boss);
        CHECK(announced.rarity == Rarity::Super);
        CHECK(announced.mobIndex == bee);
    }

    // Everything below the line is scenery and says nothing, an ultra
    // included.
    sim.spawner.bossSpawns.clear();
    sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), bee, Rarity::Ultra,
                         kCentre + Vec2{500, 0}, Realm::Overworld, sim.now, sim.rng);
    CHECK(sim.spawner.bossSpawns.empty());
}

// ---------------------------------------------------------------------------
// Boss clocks: a wild eternal or apex is an upgraded super
// ---------------------------------------------------------------------------

namespace {

/// Mobs of `rarity` standing in the world, whatever placed them.
/// Get the mobs of rarity.
/// Time O(mobs), space O(1).
int mobsOfRarity(World& world, Rarity rarity) {
    Query<MobTag, MobType> mobs{world};
    int n = 0;
    // Inspect each mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity, MobTag&, MobType& type) { n += type.rarity == rarity ? 1 : 0; });
    return n;
}

/// The one biome clock of a single-map fixture world.
/// Find the only clock.
/// Time O(1), space O(1).
SpawnSystem::BiomeBossClock& onlyClock(Sim& sim) {
    CHECK_EQ(sim.spawner.bossClocks().size(), std::size_t(1));
    return sim.spawner.bossClocks().front();
}

/// A difficulty-200 bee band -- every roll a super -- big enough that a tenth
/// of its stock is several mobs, driven until it is full.
struct SuperBand {
    Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    WorldMaps maps;
    Sim sim;
    /// Far enough off that nothing in the band is refused for a player's lap.
    std::vector<Vec2> players{Vec2{5000.0, 5000.0}};

    // Initialize the super band.
    // Time O(T), space O(S) (including makeBandedWorld()).
    explicit SuperBand(double difficulty = 200.0) {
        makeBandedWorld(maps, {band}, "bee 100%", difficulty);
        sim.spawner.worldMaps = &maps;
    }
    /// Every boss announced during fill(), by tier. Counted as they come:
    /// the queue keeps only the newest few, and ninety supers go through it.
    std::array<int, kRarityCount> announced{};

    /// One pass, so the clocks exist and have been dealt. That pass also
    /// stocks the WHOLE band on the dealt clocks, which are still in the
    /// future, so it is cleared again: the test sets the clocks, and fill()
    /// watches the band stock itself a second time on them.
    /// Build the deal.
    /// Time O(mobs + items + T), space O(mobs + S).
    void deal() {
        sim.spawner.run(sim.world, sim.terrain, shipped(), Sim::overworld(players), sim.rng,
                        sim.now, 0.0, sim.commands);
        sim.commands.flush();
        Query<MobTag> mobs{sim.world};
        for (const Entity e : mobs.collect()) sim.world.destroy(e);
        drainAnnouncements();
        std::fill(announced.begin(), announced.end(), 0);
    }
    // Fill the super band.
    // Time O(T), space O(S) (including tick() and drainAnnouncements()).
    void fill() {
        for (int i = 0; i < 300; ++i) {
            sim.tick(players);
            drainAnnouncements();
        }
    }
    // Drain the announcements.
    // Time O(spawns), space O(1).
    void drainAnnouncements() {
        for (const SpawnSystem::BossSpawn& boss : sim.spawner.bossSpawns) {
            ++announced[rarityIndex(boss.rarity)];
        }
        sim.spawner.bossSpawns.clear();
    }
};

} // namespace

// Check that every biome gets its own boss clocks scattered over one cooldown.
// Time O(setup + ticks * tickCost), space O(state).
TEST(every_biome_gets_its_own_boss_clocks_scattered_over_one_cooldown) {
    // One clock per BIOME, not per band or per map, and dealt out so that no
    // two biomes come ready together and none is ready the moment the server
    // starts -- which is when every band is stocking cold and placing supers
    // by the dozen.
    Sim sim;
    sim.spawner.worldMaps = &shippedMaps();
    sim.now = 50000.0;
    const double start = sim.now;
    sim.tick({});

    std::set<std::string> biomes;
    // An endless realm keeps one too, for the apexes its stand-ins claim
    // (SpawnZone::apexMob), though its supers are stock.
    for (const MapData& map : shippedMaps().maps()) biomes.insert(map.biome());
    const auto& clocks = sim.spawner.bossClocks();
    CHECK(biomes.size() > 1);
    CHECK_EQ(clocks.size(), biomes.size());

    // Build the spacing.
    // Callback time O(n^2 log n), space O(clocks + log items) (amortized).
    const auto spacing = [&](double cooldown, bool apex) {
        std::vector<double> ready;
        for (const SpawnSystem::BiomeBossClock& clock : clocks) {
            CHECK(clock.scattered);
            CHECK(biomes.count(clock.biome) == 1);
            ready.push_back(apex ? clock.apexReadyMillis : clock.eternalReadyMillis);
        }
        std::sort(ready.begin(), ready.end());
        // Every one of them still to come, and all within one cooldown.
        CHECK(ready.front() > start);
        CHECK(ready.back() < start + cooldown);
        // Evenly spaced: a whole slot between neighbours, never two at once.
        const double slot = cooldown / static_cast<double>(ready.size());
        for (std::size_t i = 1; i < ready.size(); ++i) {
            CHECK_NEAR(ready[i] - ready[i - 1], slot, 1e-6);
        }
    };
    spacing(kEternalSpawnCooldownMillis, false);
    spacing(kApexSpawnCooldownMaxMillis, true);
}

// Check that a cooling biome spawns supers and nothing above them.
// Time O(T), space O(S) (including deal() and fill()).
TEST(a_cooling_biome_spawns_supers_and_nothing_above_them) {
    // Both clocks well in the future: every roll of an all-super band stays a
    // super. And a band steeper than super -- difficulty 300 is 95% eternal on
    // the curve -- is held to super too, or it would hand out eternals far
    // faster than any clock allows.
    for (const double difficulty : {200.0, 300.0}) {
        SuperBand world(difficulty);
        world.deal();
        SpawnSystem::BiomeBossClock& clock = onlyClock(world.sim);
        clock.eternalReadyMillis = world.sim.now + kEternalSpawnCooldownMillis;
        clock.apexReadyMillis = world.sim.now + kApexSpawnCooldownMaxMillis;
        world.fill();

        CHECK(mobsOfRarity(world.sim.world, Rarity::Super) > 20);
        CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Eternal), 0);
        CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Apex), 0);
    }
}

// Check that a ready clock upgrades one super and then cools down.
// Time O(T), space O(S) (including deal() and fill()).
TEST(a_ready_clock_upgrades_one_super_and_then_cools_down) {
    // A ready clock gives each super kBossUpgradeChance of coming out a tier
    // above -- and the first one that does starts the clock again, so the
    // sixty-odd supers a band stocks at once after deal() get ONE eternal, not
    // six.
    SuperBand world;
    world.deal();
    SpawnSystem::BiomeBossClock& clock = onlyClock(world.sim);
    clock.eternalReadyMillis = 0.0;
    clock.apexReadyMillis = world.sim.now + kApexSpawnCooldownMaxMillis;
    const double apexWas = clock.apexReadyMillis;
    world.fill();

    CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Eternal), 1);
    CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Apex), 0);
    CHECK(mobsOfRarity(world.sim.world, Rarity::Super) > 20);
    // Charged from the moment it appeared, and the apex clock left alone.
    const SpawnSystem::BiomeBossClock& after = onlyClock(world.sim);
    CHECK(after.eternalReadyMillis > world.sim.now + kEternalSpawnCooldownMillis - 20000.0);
    CHECK(after.eternalReadyMillis <= world.sim.now + kEternalSpawnCooldownMillis);
    CHECK_EQ(after.apexReadyMillis, apexWas);

    // It is announced like any other boss: an upgrade is a spawn, not a
    // relabel after the fact.
    CHECK_EQ(world.announced[rarityIndex(Rarity::Eternal)], 1);
}

// Check that both clocks ready gives one apex and one eternal.
// Time O(T), space O(S) (including deal() and fill()).
TEST(both_clocks_ready_gives_one_apex_and_one_eternal) {
    SuperBand world;
    world.deal();
    SpawnSystem::BiomeBossClock& clock = onlyClock(world.sim);
    clock.eternalReadyMillis = 0.0;
    clock.apexReadyMillis = 0.0;
    world.fill();

    CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Apex), 1);
    CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Eternal), 1);
    CHECK_EQ(world.announced[rarityIndex(Rarity::Apex)], 1);
    CHECK_EQ(world.announced[rarityIndex(Rarity::Eternal)], 1);
    const SpawnSystem::BiomeBossClock& after = onlyClock(world.sim);
    CHECK(after.apexReadyMillis > world.sim.now + kApexSpawnCooldownMinMillis - 20000.0);
    CHECK(after.eternalReadyMillis > world.sim.now + kEternalSpawnCooldownMillis - 20000.0);
}

namespace {

/// A flower at `at` wearing a glitch compass of each of `worn` in its active
/// row, and an apex one in storage that must not count.
/// Wear the glitch compasses.
/// Time O(slots + T), space O(S) (including petalIndex() and shipped()).
Entity wearGlitchCompasses(World& world, Vec2 at, const std::vector<Rarity>& worn) {
    const Entity flower = makePlayer(world, at);
    const std::uint16_t glitch = shipped().petalIndex("glitch_compass");
    Loadout loadout;
    for (std::size_t i = 0; i < worn.size() && i < kLoadoutActiveSlots; ++i) {
        loadout.slots[i] = LoadoutSlot{glitch, worn[i]};
    }
    loadout.slots[kLoadoutActiveSlots] = LoadoutSlot{glitch, Rarity::Apex};
    world.add<Loadout>(flower, loadout);
    return flower;
}

} // namespace

// Check that each worn glitch compass takes a second per tier off its biomes longest apex wait.
// Time O(setup + ticks * tickCost), space O(state).
TEST(each_worn_glitch_compass_takes_a_second_per_tier_off_its_biomes_longest_apex_wait) {
    // A second at common, a second more per tier above.
    CHECK_EQ(glitchCompassApexCutMillis(Rarity::Common), 1000.0);
    CHECK_EQ(glitchCompassApexCutMillis(Rarity::Uncommon), 2000.0);
    CHECK_EQ(glitchCompassApexCutMillis(Rarity::Apex), 10000.0);
    if (shipped().petalIndex("glitch_compass") == kInvalidIndex) return;
    SuperBand world;
    world.deal();
    CHECK_EQ(world.sim.spawner.glitchCompassCutMillis(0), 0.0);
    CHECK_EQ(world.sim.spawner.apexCooldownMaxMillis(0), kApexSpawnCooldownMaxMillis);

    // 1 + 2 + 4 seconds.
    wearGlitchCompasses(world.sim.world, world.players[0],
                        {Rarity::Common, Rarity::Uncommon, Rarity::Epic});
    world.sim.tick(world.players);
    CHECK_EQ(world.sim.spawner.glitchCompassCutMillis(0), 7000.0);
    CHECK_EQ(world.sim.spawner.apexCooldownMaxMillis(0), kApexSpawnCooldownMaxMillis - 7000.0);
}

// Check that glitch compasses never cut the apex wait below its minimum.
// Time O(setup + ticks * tickCost), space O(state).
TEST(glitch_compasses_never_cut_the_apex_wait_below_its_minimum) {
    if (shipped().petalIndex("glitch_compass") == kInvalidIndex) return;
    SuperBand world;
    world.deal();
    // Enough apex compasses to cut the whole hour between the bounds, and more.
    const std::vector<Rarity> row(kLoadoutActiveSlots, Rarity::Apex);
    const double perFlower = kLoadoutActiveSlots * glitchCompassApexCutMillis(Rarity::Apex);
    for (double cut = 0.0; cut <= kApexSpawnCooldownMaxMillis - kApexSpawnCooldownMinMillis;
         cut += perFlower) {
        wearGlitchCompasses(world.sim.world, world.players[0], row);
    }
    world.sim.tick(world.players);
    CHECK_EQ(world.sim.spawner.apexCooldownMaxMillis(0), kApexSpawnCooldownMinMillis);

    // So the next apex's clock is drawn at exactly the minimum.
    SpawnSystem::BiomeBossClock& clock = onlyClock(world.sim);
    clock.eternalReadyMillis = world.sim.now + kEternalSpawnCooldownMillis;
    clock.apexReadyMillis = 0.0;
    world.fill();
    CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Apex), 1);
    const SpawnSystem::BiomeBossClock& after = onlyClock(world.sim);
    CHECK(after.apexReadyMillis > world.sim.now + kApexSpawnCooldownMinMillis - 20000.0);
    CHECK(after.apexReadyMillis <= world.sim.now + kApexSpawnCooldownMinMillis);
}

// Check that the luckiest band is the hardest one until a lucky flower stands by another.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_luckiest_band_is_the_hardest_one_until_a_lucky_flower_stands_by_another) {
    const Rect gentle{kCentre.x - 6000.0, kCentre.y - 2000.0, 4000.0, 4000.0};
    const Rect harder{kCentre.x + 2000.0, kCentre.y - 2000.0, 4000.0, 4000.0};
    const Vec2 gentleCentre{gentle.x + gentle.w * 0.5, gentle.y + gentle.h * 0.5};
    const Vec2 harderCentre{harder.x + harder.w * 0.5, harder.y + harder.h * 0.5};
    WorldMaps maps;
    makeTwoBandWorld(maps, gentle, 0.0, harder, 67.0);
    Sim sim;
    sim.spawner.worldMaps = &maps;
    // A flower by each band, so each is charged its own flower's luck.
    const std::vector<Vec2> players{gentleCentre, harderCentre};
    const Entity flower = makePlayer(sim.world, gentleCentre);
    makePlayer(sim.world, harderCentre);
    sim.tick(players);

    Vec2 found{};
    CHECK(sim.spawner.luckiestBandCentre(Realm::Overworld, gentleCentre, found));
    CHECK_NEAR(found.x, harderCentre.x, 1e-6);
    CHECK_NEAR(found.y, harderCentre.y, 1e-6);
    CHECK(!sim.spawner.luckiestBandCentre(Realm::Arena, gentleCentre, found));

    // Luck enough to lift the gentle band's roll past the harder one's.
    sim.world.get<PlayerModifiers>(flower).luck =
        kNeutralSpawnLuck + (tierValueForDifficulty(67.0) + 0.5) / kTierValuePerLuckPoint;
    sim.tick(players);
    CHECK(sim.spawner.luckiestBandCentre(Realm::Overworld, harderCentre, found));
    CHECK_NEAR(found.x, gentleCentre.x, 1e-6);
    CHECK_NEAR(found.y, gentleCentre.y, 1e-6);
}

// Check that an apex nobody rolled is placed when its window runs out.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_apex_nobody_rolled_is_placed_when_its_window_runs_out) {
    // Two bands too gentle for a super, so no clock could ever upgrade one.
    const Rect gentle{kCentre.x - 6000.0, kCentre.y - 2000.0, 4000.0, 4000.0};
    const Rect harder{kCentre.x + 2000.0, kCentre.y - 2000.0, 4000.0, 4000.0};
    WorldMaps maps;
    makeTwoBandWorld(maps, gentle, 0.0, harder, 67.0);
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{Vec2{5000.0, 5000.0}};
    sim.tick(players);
    SpawnSystem::BiomeBossClock& clock = onlyClock(sim);
    CHECK_EQ(clock.apexDueMillis, 0.0);

    // The window opens on the first pass past the cooldown, three to six
    // hours long.
    sim.jump(kApexSpawnCooldownMaxMillis, players);
    CHECK(clock.apexDueMillis >= sim.now + kApexOverdueMinMillis);
    CHECK(clock.apexDueMillis < sim.now + kApexOverdueMaxMillis);
    CHECK_NEAR(kApexOverdueMinMillis, 3.0 * 3600000.0, 1e-6);
    CHECK_NEAR(kApexOverdueMaxMillis, 6.0 * 3600000.0, 1e-6);
    const double due = clock.apexDueMillis;
    const int population = sim.populationIn(harder);
    const int others = sim.populationIn(gentle);

    sim.jump(due - 1000.0 - sim.now, players);
    CHECK_EQ(clock.apexDueMillis, due);
    CHECK_EQ(mobsOfRarity(sim.world, Rarity::Apex), 0);

    sim.spawner.bossSpawns.clear();
    sim.jump(1500.0, players);
    CHECK_EQ(mobsOfRarity(sim.world, Rarity::Apex), 1);
    Entity apex = NULL_ENTITY;
    Query<MobTag, MobType> mobs{sim.world};
    // Check the matching mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobTag&, MobType& type) {
        if (type.rarity == Rarity::Apex) apex = e;
    });
    CHECK(apex != NULL_ENTITY);
    if (apex == NULL_ENTITY) return;
    // In the harder band, over and above what it holds, announced, and the
    // cooldown starts over.
    CHECK(harder.contains(sim.world.get<Transform>(apex).position));
    CHECK_EQ(sim.populationIn(harder), population + 1);
    CHECK_EQ(sim.populationIn(gentle), others);
    CHECK_EQ(sim.spawner.bossSpawns.size(), std::size_t(1));
    CHECK_EQ(clock.apexDueMillis, 0.0);
    CHECK(clock.apexReadyMillis >= sim.now + kApexSpawnCooldownMinMillis);
    CHECK(clock.apexReadyMillis < sim.now + kApexSpawnCooldownMaxMillis);

    // It stands past its cooldown and every window after: never a second.
    sim.jump(kApexSpawnCooldownMaxMillis, players);
    sim.jump(kApexOverdueMaxMillis, players);
    sim.jump(kApexOverdueMaxMillis, players);
    CHECK(sim.world.isAlive(apex));
    CHECK_EQ(mobsOfRarity(sim.world, Rarity::Apex), 1);
    CHECK_EQ(clock.apexDueMillis, 0.0);

    // Dead, it is not replaced at once: a fresh window opens, and its band is
    // not handed a slot it never gave.
    sim.world.destroy(apex);
    sim.jump(kPopulationIntervalMillis, players);
    CHECK_EQ(mobsOfRarity(sim.world, Rarity::Apex), 0);
    CHECK(clock.apexDueMillis >= sim.now + kApexOverdueMinMillis);
    CHECK_EQ(sim.populationIn(harder), population);
    sim.jump(kApexOverdueMaxMillis, players);
    CHECK_EQ(mobsOfRarity(sim.world, Rarity::Apex), 1);
}

// Check that an apex that comes by itself closes the window.
// Time O(T), space O(S) (including deal() and fill()).
TEST(an_apex_that_comes_by_itself_closes_the_window) {
    SuperBand world;
    world.deal();
    SpawnSystem::BiomeBossClock& clock = onlyClock(world.sim);
    clock.apexReadyMillis = 0.0;
    clock.apexDueMillis = world.sim.now + kApexOverdueMinMillis;
    world.fill();
    CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Apex), 1);
    CHECK_EQ(clock.apexDueMillis, 0.0);
}

namespace {

/// Every live mob leashed to `nest`: its opening guard, its waves, its
/// soldiers.
/// Get the minion tiers.
/// Time O(mobs), space O(1).
std::vector<Rarity> minionTiers(World& world, Entity nest) {
    std::vector<Rarity> tiers;
    Query<MobTag, MobType, HoleTether> minions{world};
    minions.without<Dead>();
    // Collect matching minions.
    // Callback time O(1), space O(1) (amortized).
    minions.each([&](Entity, MobTag&, MobType& type, HoleTether& tether) {
        if (tether.hole == nest) tiers.push_back(type.rarity);
    });
    return tiers;
}

/// Live whole animals of `rarity` -- centipede segments not counted.
/// Get the animals of rarity.
/// Time O(mobs), space O(1).
std::vector<Entity> animalsOfRarity(World& world, Rarity rarity) {
    std::vector<Entity> out;
    Query<MobTag, MobType> mobs{world};
    mobs.without<Dead>();
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity e, MobTag&, MobType& type) {
        if (type.rarity != rarity) return;
        const BodySegment* link = world.tryGet<BodySegment>(e);
        if (link == nullptr || link->chainHead == e) out.push_back(e);
    });
    return out;
}

} // namespace

/// The live queens leashed to `nest`, and the tiers of everything else it sent.
struct Brood {
    std::vector<Entity> queens;
    std::vector<Rarity> queenTiers;
    std::vector<Rarity> minions;
};
// Get the brood.
// Time O(members), space O(1).
Brood broodOf(World& world, Entity nest) {
    Brood out;
    Query<MobTag, MobType, HoleTether> members{world};
    members.without<Dead>();
    // Collect matching members.
    // Callback time O(1), space O(1) (amortized).
    members.each([&](Entity e, MobTag&, MobType& type, HoleTether& tether) {
        if (tether.hole != nest) return;
        if (world.has<NestQueen>(e)) {
            out.queens.push_back(e);
            out.queenTiers.push_back(type.rarity);
        } else {
            out.minions.push_back(type.rarity);
        }
    });
    return out;
}

// Check the actual brood, including the queen's stats and encounter ownership.
// Time O(setup + ticks * tickCost), space O(state).
TEST(nest_queens_match_their_parent_at_every_rarity) {
    for (const char* id : {"ant_hole", "fire_ant_hole", "server", "termite_mound", "folder"}) {
        const auto index = shipped().mobIndex(id);
        const MobConfig& config = shipped().mob(index);
        CHECK(config.queenIndex != kInvalidIndex);
        for (int i = rarityIndex(config.minRarity); i <= rarityIndex(Rarity::Universal); ++i) {
            Sim sim;
            const auto tier = static_cast<Rarity>(i);
            const Entity nest = sim.spawnAtCentre(index, tier);
            CHECK(nest != NULL_ENTITY);
            if (nest == NULL_ENTITY) continue;
            if (config.dungeon.present) {
                DungeonSystem dungeons;
                dungeons.worldMaps = &shippedMaps();
                const Entity player = makePlayer(sim.world, kCentre);
                dungeons.enter(sim.world, sim.terrain, shipped(), sim.spawner, sim.rng, sim.now,
                               player, nest);
            } else if (config.ambush.present) {
                makePlayer(sim.world, kCentre);
                sim.tick({kCentre});
                const Brood brood = broodOf(sim.world, nest);
                CHECK_EQ(static_cast<int>(brood.minions.size()), config.ambush.count - 1);
                // Common is the only tier with no lower rung for the rest of the brood.
                const Rarity expected = std::min(downgradeRarity(tier), Rarity::Ultra);
                for (const Rarity r : brood.minions) CHECK_EQ(r, expected);
            } else {
                const Brood guard = broodOf(sim.world, nest);
                CHECK(!guard.minions.empty());
                sim.world.get<Health>(nest).current *= 0.1;
                sim.tick({});
                const Brood all = broodOf(sim.world, nest);
                CHECK(all.minions.size() > guard.minions.size());
                for (const Rarity r : all.minions) CHECK_EQ(r, std::min(tier, Rarity::Ultra));
            }

            Query<NestQueen, MobType, Health> queens{sim.world};
            CHECK_EQ(queens.count(), std::size_t(1));
            queens.each([&](Entity e, NestQueen&, MobType& type, Health& hp) {
                CHECK_EQ(type.configIndex, config.queenIndex);
                CHECK_EQ(type.rarity, tier);
                const auto stats = tier == Rarity::Universal
                    ? shipped().universalMobStats(config.queenIndex)
                    : shipped().mobStats(config.queenIndex, tier);
                CHECK_EQ(hp.max, stats.health);
                if (tier == Rarity::Apex) {
                    // One announcement for the nest and one for its queen.
                    const auto& news = sim.spawner.bossSpawns;
                    CHECK_EQ(news.size(), std::size_t(2));
                    CHECK_EQ(std::count_if(news.begin(), news.end(), [&](const auto& spawn) {
                        return spawn.entity == e && spawn.mobIndex == config.queenIndex &&
                               spawn.rarity == tier && spawn.realm == sim.world.get<Transform>(e).realm;
                    }), 1);
                }
                if (tier == Rarity::Universal) {
                    const auto* event = sim.world.tryGet<UniversalEvent>(e);
                    CHECK(event && event->root == nest);
                    CHECK(!sim.world.has<UniversalBoss>(e));
                }
            });
        }
    }
}

TEST(a_key_dungeon_has_one_boss_at_the_keys_full_rarity_for_the_whole_party) {
    const auto& data = shipped();
    const auto entrance = data.petal(data.petalIndex(kDungeonKeyPetalId)).mechanics.dungeonOnEquip;
    for (int i = 0; i < kRarityCount; ++i) {
        Sim sim;
        sim.rng.reseed(600 + i);
        sim.spawner.worldMaps = &shippedMaps();
        DungeonSystem dungeons;
        dungeons.worldMaps = &shippedMaps();
        World& world = sim.world;
        const auto tier = static_cast<Rarity>(i);
        const Entity first = makePlayer(world, kCentre);
        const Entity door = dungeons.spawnKeyEntrance(world, sim.terrain, data, sim.spawner, sim.rng,
                                                      sim.now, first, entrance, tier);
        CHECK(door != NULL_ENTITY);
        if (door == NULL_ENTITY) continue;
        CHECK_EQ(world.get<MobType>(door).rarity, minionRarity(tier));
        dungeons.enter(world, sim.terrain, data, sim.spawner, sim.rng, sim.now, first, door);
        const auto bosses = Query<NestQueen>{world}.collect();
        CHECK_EQ(bosses.size(), std::size_t{1});
        if (bosses.empty()) continue;
        const Entity boss = bosses.front();
        const auto& type = world.get<MobType>(boss);
        CHECK_EQ(type.rarity, tier);
        CHECK(world.has<KeepAwake>(boss));
        CHECK_EQ(world.get<DungeonDweller>(boss).entrance, door);
        const auto stats = tier == Rarity::Universal ? data.universalMobStats(type.configIndex)
                                                     : data.mobStats(type.configIndex, tier);
        CHECK_EQ(world.get<Health>(boss).max, stats.health);
        const auto residents = Query<DungeonDweller>{world}.collect();
        CHECK(residents.size() > 1);
        for (const Entity mob : residents) {
            if (mob != boss) CHECK_EQ(world.get<MobType>(mob).rarity, minionRarity(tier));
        }
        const Entity second = makePlayer(world, kCentre);
        dungeons.enter(world, sim.terrain, data, sim.spawner, sim.rng, sim.now, second, door);
        CHECK(Query<NestQueen>{world}.collect() == bosses);
        CHECK_EQ(Query<DungeonDweller>{world}.count(), residents.size());
    }
}

// Check that a nest sends one queen at its own tier past the boss clock.
// Time O(items + T), space O(S).
TEST(a_nest_sends_one_queen_at_its_own_tier_past_the_boss_clock) {
    // A fixture hole whose queen is the grub, guarded by three grubs. The
    // first grub is the queen, at the hole's own tier even with the biome's
    // clocks cooling; the rest are ultra minions. She takes no eternal slot
    // from the biome either, so the one-per-biome cull leaves her be.
    ContentRegistry content;
    std::string error;
    CHECK(test::loadFixtureContent(content, testsupport::tempDir("flix_nest_queen_tests"), R"({
        "grub": {"name":"Grub","health":10,"damage":1,"size":1,"speed":0.2,
                 "ai_type":"passive"},
        "hole": {"name":"Hole","health":100,"damage":1,"size":1,"speed":0,
                 "ai_type":"passive","no_mob_collision":true,"hole":true,
                 "queen":"grub","initial_spawns":["grub","grub","grub"]}
    })",
                                   R"({
        "basic": {"name":"Basic","damage":5,"health":5,"size":1,"cooldown":1000,"count":1}
    })",
                                   error));
    const std::uint16_t hole = content.mobIndex("hole");
    const std::uint16_t grub = content.mobIndex("grub");
    CHECK_EQ(content.mob(hole).queenIndex, grub);

    WorldMaps maps;
    makeBandedWorld(maps, {Rect{kCentre.x + 12000.0, kCentre.y + 12000.0, 500.0, 500.0}},
                    "grub 100%");
    for (const Rarity tier : {Rarity::Super, Rarity::Eternal}) {
        Sim sim;
        sim.spawner.worldMaps = &maps;
        sim.spawner.run(sim.world, sim.terrain, content, {}, sim.rng, sim.now, 0.05,
                        sim.commands);
        sim.commands.flush();
        // An eternal hole needs its clock ready; spent straight after, so the
        // queen comes out past a COOLING clock.
        if (tier == Rarity::Eternal) onlyClock(sim).eternalReadyMillis = 0.0;
        const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, content, hole, tier,
                                                 kCentre, Realm::Overworld, sim.now, sim.rng);
        CHECK(nest != NULL_ENTITY);
        onlyClock(sim).eternalReadyMillis = sim.now + kEternalSpawnCooldownMillis;
        const Brood brood = broodOf(sim.world, nest);
        CHECK_EQ(brood.queens.size(), std::size_t(1));
        CHECK(brood.queenTiers.front() == tier);
        CHECK_EQ(brood.minions.size(), std::size_t(2));
        for (const Rarity r : brood.minions) CHECK(r == Rarity::Ultra);
        CHECK(sim.world.has<QueenLaid>(nest));

        // The population pass culls a biome's extra eternals; she is not one.
        const Entity queen = brood.queens.front();
        for (int i = 0; i < 3; ++i) {
            sim.now += 600.0;
            sim.spawner.run(sim.world, sim.terrain, content, {}, sim.rng, sim.now, 0.0,
                            sim.commands);
            sim.commands.flush();
        }
        CHECK(sim.world.isAlive(queen));
        CHECK(sim.world.isAlive(nest));
    }
}

// Check that a queen ant above ultra fields ultra soldiers.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_queen_ant_above_ultra_fields_ultra_soldiers) {
    // Her soldiers come out one tier under her -- and never above ultra, so a
    // eternal or apex queen fields ultras rather than supers or eternals.
    for (const Rarity tier : {Rarity::Eternal, Rarity::Apex}) {
        Sim sim;
        const std::uint16_t queen = shipped().mobIndex("queen_ant");
        CHECK(queen != kInvalidIndex);
        const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), queen, tier,
                                                 kCentre, Realm::Overworld, sim.now, sim.rng);
        CHECK(nest != NULL_ENTITY);
        for (int i = 0; i < 200; ++i) sim.tick({});
        const std::vector<Rarity> soldiers = minionTiers(sim.world, nest);
        CHECK(!soldiers.empty());
        for (const Rarity r : soldiers) CHECK(r == Rarity::Ultra);
    }
}

// Check that the minion cap never raises a minion.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_minion_cap_never_raises_a_minion) {
    // Below the cap the old rule stands untouched: a mythic queen's soldiers
    // are legendary, one under her, and a mythic hole's guard is mythic.
    Sim sim;
    const Entity queen = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(),
                                              shipped().mobIndex("queen_ant"), Rarity::Mythic,
                                              kCentre, Realm::Overworld, sim.now, sim.rng);
    const Entity hole = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(),
                                             shipped().mobIndex("ant_hole"), Rarity::Mythic,
                                             kCentre + Vec2{3000.0, 0.0}, Realm::Overworld,
                                             sim.now, sim.rng);
    for (int i = 0; i < 200; ++i) sim.tick({});
    const std::vector<Rarity> soldiers = minionTiers(sim.world, queen);
    CHECK(!soldiers.empty());
    for (const Rarity r : soldiers) CHECK(r == Rarity::Legendary);
    const std::vector<Rarity> guard = minionTiers(sim.world, hole);
    CHECK(!guard.empty());
    for (const Rarity r : guard) CHECK(r == Rarity::Mythic);
}

// Check that a biome keeps only its first eternal and its first apex.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_biome_keeps_only_its_first_eternal_and_its_first_apex) {
    // However two got there -- here spawnMob called while both clocks stand
    // ready, which is the one moment the console may place either tier (and
    // spawnMob itself charges nothing) -- the one that appeared LATER is
    // despawned on the next population pass, per tier: one eternal and one
    // apex may stand together.
    WorldMaps maps;
    makeBandedWorld(maps, {Rect{kCentre.x + 12000.0, kCentre.y + 12000.0, 500.0, 500.0}}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    sim.tick({});   // the zones, and with them the biome of each realm
    onlyClock(sim).eternalReadyMillis = 0.0;
    onlyClock(sim).apexReadyMillis = 0.0;

    const std::uint16_t bee = shipped().mobIndex("bee");
    // Spawn the requested entity.
    // Callback time O(T), space O(S) (including spawnMob() and shipped()).
    const auto spawn = [&](Rarity tier, double dx) {
        return sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), bee, tier,
                                    kCentre + Vec2{dx, 0.0}, Realm::Overworld, sim.now, sim.rng);
    };
    const Entity firstEternal = spawn(Rarity::Eternal, 0.0);
    const Entity firstApex = spawn(Rarity::Apex, 1500.0);
    const Entity secondEternal = spawn(Rarity::Eternal, 3000.0);
    const Entity secondApex = spawn(Rarity::Apex, 4500.0);
    const Entity thirdEternal = spawn(Rarity::Eternal, 6000.0);
    sim.jump(kPopulationIntervalMillis, {});

    CHECK(sim.world.isAlive(firstEternal));
    CHECK(sim.world.isAlive(firstApex));
    CHECK(!sim.world.isAlive(secondEternal));
    CHECK(!sim.world.isAlive(secondApex));
    CHECK(!sim.world.isAlive(thirdEternal));
    CHECK_EQ(animalsOfRarity(sim.world, Rarity::Eternal).size(), std::size_t(1));
    CHECK_EQ(animalsOfRarity(sim.world, Rarity::Apex).size(), std::size_t(1));

    // Despawned, not killed: nothing died, so nothing pays out.
    Query<MobTag, Dead> corpses{sim.world};
    CHECK_EQ(corpses.count(), std::size_t(0));
}

// Check that an extra eternal centipede goes with its whole body.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(an_extra_eternal_centipede_goes_with_its_whole_body) {
    // Counted per animal: one eternal centipede is one eternal, not a head and
    // a dozen more. And the extra one leaves nothing behind -- its segments
    // are bosses too, and a boss is never recycled, so a body left standing
    // would stand there for good.
    Sim sim;
    const std::uint16_t centipede = shipped().mobIndex("centipede");
    CHECK(centipede != kInvalidIndex);
    const Entity first = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), centipede,
                                              Rarity::Eternal, kCentre, Realm::Overworld, sim.now,
                                              sim.rng);
    sim.jump(kPopulationIntervalMillis, {});
    CHECK(sim.world.isAlive(first));   // alone, it is not an extra

    const Entity second = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), centipede,
                                               Rarity::Eternal, kCentre + Vec2{0.0, 4000.0},
                                               Realm::Overworld, sim.now, sim.rng);
    // Look up the body.
    // Callback time O(segments), space O(1).
    const auto bodyOf = [&](Entity head) {
        int n = 0;
        Query<BodySegment> segments{sim.world};
        // Count matching segments.
        // Callback time O(1), space O(1).
        segments.each([&](Entity e, BodySegment& link) {
            if (e != head && link.chainHead == head) ++n;
        });
        return n;
    };
    CHECK(bodyOf(first) > 0);
    CHECK(bodyOf(second) > 0);
    const int firstBody = bodyOf(first);
    sim.jump(kPopulationIntervalMillis, {});

    CHECK(sim.world.isAlive(first));
    CHECK_EQ(bodyOf(first), firstBody);
    CHECK(!sim.world.isAlive(second));
    CHECK_EQ(bodyOf(second), 0);
}

// Check that a ready clock waits while its tier is standing in the biome.
// Time O(T), space O(S) (including deal() and spawnMob()).
TEST(a_ready_clock_waits_while_its_tier_is_standing_in_the_biome) {
    // An eternal already in the biome: the ready clock does not roll at all,
    // so no super comes out an eternal only to be despawned, and the clock is
    // still ready for the first super after that eternal is gone.
    SuperBand world;
    world.deal();
    // Ready BEFORE the eternal is placed: a cooling clock would refuse it.
    SpawnSystem::BiomeBossClock& clock = onlyClock(world.sim);
    clock.eternalReadyMillis = 0.0;
    clock.apexReadyMillis = world.sim.now + kApexSpawnCooldownMaxMillis;
    const Entity standing = world.sim.spawner.spawnMob(
        world.sim.world, world.sim.terrain, shipped(), shipped().mobIndex("bee"), Rarity::Eternal,
        Vec2{world.band.x + world.band.w * 0.5, world.band.y + world.band.h * 0.5},
        Realm::Overworld, world.sim.now, world.sim.rng);
    CHECK(standing != NULL_ENTITY);
    world.fill();

    CHECK(world.sim.world.isAlive(standing));
    CHECK_EQ(animalsOfRarity(world.sim.world, Rarity::Eternal).size(), std::size_t(1));
    CHECK(mobsOfRarity(world.sim.world, Rarity::Super) > 20);
    CHECK_EQ(onlyClock(world.sim).eternalReadyMillis, 0.0);
}

// Check that an eternal or apex asked for during its cooldown never appears.
// Time O(spawns + T), space O(S).
TEST(an_eternal_or_apex_asked_for_during_its_cooldown_never_appears) {
    // However it is asked for -- here the path the console and every script
    // take -- an eternal or an apex that would appear while its biome's clock
    // for that tier is cooling down is refused before it is an entity:
    // nothing stands, nothing is announced, and a centipede leaves no body
    // behind. Per tier, so a ready eternal clock lets an eternal through while
    // the apex clock still turns an apex away.
    SuperBand world;
    world.deal();
    SpawnSystem::BiomeBossClock& clock = onlyClock(world.sim);
    clock.eternalReadyMillis = world.sim.now + kEternalSpawnCooldownMillis;
    clock.apexReadyMillis = world.sim.now + kApexSpawnCooldownMaxMillis;
    world.sim.spawner.bossSpawns.clear();

    const std::uint16_t bee = shipped().mobIndex("bee");
    const std::uint16_t centipede = shipped().mobIndex("centipede");
    CHECK(centipede != kInvalidIndex);
    const Vec2 at{world.band.x + world.band.w * 0.5, world.band.y + world.band.h * 0.5};
    // Spawn the requested entity.
    // Callback time O(T), space O(S) (including spawnMob() and shipped()).
    const auto spawn = [&](std::uint16_t mob, Rarity tier) {
        return world.sim.spawner.spawnMob(world.sim.world, world.sim.terrain, shipped(), mob,
                                          tier, at, Realm::Overworld, world.sim.now,
                                          world.sim.rng);
    };
    // Get the announced above.
    // Callback time O(spawns), space O(1).
    const auto announcedAbove = [&](Rarity floor) {
        int n = 0;
        for (const SpawnSystem::BossSpawn& boss : world.sim.spawner.bossSpawns) {
            n += rarityIndex(boss.rarity) > rarityIndex(floor) ? 1 : 0;
        }
        return n;
    };

    CHECK(spawn(bee, Rarity::Eternal) == NULL_ENTITY);
    CHECK(spawn(bee, Rarity::Apex) == NULL_ENTITY);
    CHECK(spawn(centipede, Rarity::Eternal) == NULL_ENTITY);
    CHECK(spawn(centipede, Rarity::Apex) == NULL_ENTITY);
    CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Eternal), 0);
    CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Apex), 0);
    CHECK_EQ(announcedAbove(Rarity::Super), 0);
    // Only the two tiers the clocks own: a super is not theirs to refuse.
    CHECK(spawn(bee, Rarity::Super) != NULL_ENTITY);

    // The eternal clock runs down; the apex one has not.
    clock.eternalReadyMillis = world.sim.now;
    const Entity eternal = spawn(bee, Rarity::Eternal);
    CHECK(eternal != NULL_ENTITY);
    CHECK(spawn(bee, Rarity::Apex) == NULL_ENTITY);
    CHECK_EQ(animalsOfRarity(world.sim.world, Rarity::Eternal).size(), std::size_t(1));
    CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Apex), 0);
    CHECK_EQ(announcedAbove(Rarity::Super), 1);
    // Let in, but not charged by spawnMob: the clock's own upgrade, and the
    // console through chargeBossClock, are what start it again.
    CHECK_EQ(onlyClock(world.sim).eternalReadyMillis, world.sim.now);
}

// Time O(setup + ticks * tickCost), space O(state).
TEST(a_target_dummy_bypasses_the_boss_clock_and_leaves_the_boss_slot_free) {
    SuperBand band;
    band.deal();
    Sim& sim = band.sim;
    const auto dummy = shipped().mobIndex("target_dummy");
    for (const Rarity tier : {Rarity::Eternal, Rarity::Apex}) {
        CHECK(sim.spawner.bossCooldownLeft(tier, Realm::Overworld, sim.now) > 0.0);
        const Entity post = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), dummy, tier,
                                                 kCentre, Realm::Overworld, sim.now, sim.rng);
        CHECK(post != NULL_ENTITY);
        const auto boss = sim.spawner.triggerSpawn(sim.world, sim.terrain, shipped(),
                                                   {Realm::Overworld}, tier, sim.rng, sim.now);
        CHECK_EQ(boss.outcome, SpawnSystem::TriggeredSpawn::Outcome::Placed);
        sim.jump(kPopulationIntervalMillis, {});
        CHECK(sim.world.isAlive(post));
        CHECK(sim.world.isAlive(boss.entity));
    }
}

// Check that charging a clock restarts only that tier in that biome.
// Time O(T), space O(S) (including SuperBand() and deal()).
TEST(charging_a_clock_restarts_only_that_tier_in_that_biome) {
    // What the console calls after placing an admin's boss: that tier's
    // clock starts a whole cooldown over from now, as the band's own upgrade
    // would, and the other tier's clock is left where it was. Nothing for a
    // tier no clock owns, nor for a realm that keeps no clock.
    SuperBand world;
    world.deal();
    SpawnSystem::BiomeBossClock& clock = onlyClock(world.sim);
    clock.eternalReadyMillis = 0.0;
    clock.apexReadyMillis = 0.0;
    const double now = world.sim.now;

    world.sim.spawner.chargeBossClock(Rarity::Super, Realm::Overworld, now);
    world.sim.spawner.chargeBossClock(Rarity::Eternal, Realm::Arena, now);
    CHECK_EQ(onlyClock(world.sim).eternalReadyMillis, 0.0);
    CHECK_EQ(onlyClock(world.sim).apexReadyMillis, 0.0);

    world.sim.spawner.chargeBossClock(Rarity::Eternal, Realm::Overworld, now);
    CHECK_EQ(onlyClock(world.sim).eternalReadyMillis, now + kEternalSpawnCooldownMillis);
    CHECK_EQ(onlyClock(world.sim).apexReadyMillis, 0.0);
    CHECK(world.sim.spawner.bossCooldownLeft(Rarity::Eternal, Realm::Overworld, now) > 0.0);

    world.sim.spawner.chargeBossClock(Rarity::Apex, Realm::Overworld, now);
    // An apex's cooldown is drawn afresh every time, anywhere from 1.5 to 2.5
    // hours: never outside the two, and spread across the whole of them.
    CHECK_NEAR(kApexSpawnCooldownMinMillis, 1.5 * 3600000.0, 1e-6);
    CHECK_NEAR(kApexSpawnCooldownMaxMillis, 2.5 * 3600000.0, 1e-6);
    double shortest = 1e300;
    double longest = 0.0;
    double total = 0.0;
    constexpr int kCharges = 2000;
    for (int i = 0; i < kCharges; ++i) {
        world.sim.spawner.chargeBossClock(Rarity::Apex, Realm::Overworld, now);
        const double wait = onlyClock(world.sim).apexReadyMillis - now;
        shortest = std::min(shortest, wait);
        longest = std::max(longest, wait);
        total += wait;
    }
    CHECK(shortest >= kApexSpawnCooldownMinMillis);
    CHECK(longest < kApexSpawnCooldownMaxMillis);
    CHECK_NEAR(shortest, kApexSpawnCooldownMinMillis, 60000.0);
    CHECK_NEAR(longest, kApexSpawnCooldownMaxMillis, 60000.0);
    CHECK_NEAR(total / kCharges, 2.0 * 3600000.0, 120000.0);
}

// Check that a triggered spawn is the bands own mob past a cooling clock.
// Time O(T), space O(S) (including deal() and mobIndex()).
TEST(a_triggered_spawn_is_the_bands_own_mob_past_a_cooling_clock) {
    // The console's `triggerspawn`: the biome spawns now what its band would,
    // inside the band and awake, at the tier asked for -- an apex past a clock
    // that is still cooling, which it then restarts as a wild one does. A
    // second apex while the first stands is refused, not placed for the
    // population pass to cull; a realm with no band places nothing.
    SuperBand world;
    world.deal();
    SpawnSystem::BiomeBossClock& clock = onlyClock(world.sim);
    clock.apexReadyMillis = world.sim.now + kApexSpawnCooldownMinMillis;
    const double cooling = clock.apexReadyMillis;
    const std::uint16_t bee = shipped().mobIndex("bee");
    using Outcome = SpawnSystem::TriggeredSpawn::Outcome;
    // Trigger the requested spawn.
    // Callback time O(T), space O(S) (including triggerSpawn() and shipped()).
    const auto trigger = [&](Rarity rarity, Realm realm = Realm::Overworld) {
        return world.sim.spawner.triggerSpawn(world.sim.world, world.sim.terrain, shipped(),
                                              {realm}, rarity, world.sim.rng, world.sim.now);
    };

    const SpawnSystem::TriggeredSpawn rare = trigger(Rarity::Rare);
    CHECK(rare.outcome == Outcome::Placed);
    CHECK(rare.entity != NULL_ENTITY);
    CHECK_EQ(rare.mobIndex, bee);
    CHECK(rare.rarity == Rarity::Rare);
    CHECK(world.band.contains(rare.at));

    const SpawnSystem::TriggeredSpawn apex = trigger(Rarity::Apex);
    CHECK(apex.outcome == Outcome::Placed);
    CHECK_EQ(apex.mobIndex, bee);
    CHECK(apex.rarity == Rarity::Apex);
    CHECK(world.band.contains(apex.at));
    CHECK_EQ(animalsOfRarity(world.sim.world, Rarity::Apex).size(), std::size_t(1));
    world.drainAnnouncements();
    CHECK_EQ(world.announced[rarityIndex(Rarity::Apex)], 1);
    // Restarted from now, not left where it was.
    CHECK(onlyClock(world.sim).apexReadyMillis != cooling);
    CHECK(onlyClock(world.sim).apexReadyMillis >= world.sim.now + kApexSpawnCooldownMinMillis);

    CHECK(trigger(Rarity::Apex).outcome == Outcome::BossStanding);
    CHECK_EQ(animalsOfRarity(world.sim.world, Rarity::Apex).size(), std::size_t(1));
    CHECK(trigger(Rarity::Rare, Realm::Arena).outcome == Outcome::NoBand);
}

// Check that a biome with no clock refuses no eternal.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_biome_with_no_clock_refuses_no_eternal) {
    // The arena, the maze and a harness with no maps are not biomes and keep
    // no clock, so nothing there is refused on the clock's account.
    Sim sim;
    const std::uint16_t bee = shipped().mobIndex("bee");
    CHECK(sim.spawner.bossCooldownLeft(Rarity::Eternal, Realm::Overworld, sim.now) == 0.0);
    CHECK(sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), bee, Rarity::Apex, kCentre,
                               Realm::Overworld, sim.now, sim.rng) != NULL_ENTITY);

    SuperBand world;
    world.deal();
    onlyClock(world.sim).eternalReadyMillis = world.sim.now + kEternalSpawnCooldownMillis;
    CHECK(world.sim.spawner.bossCooldownLeft(Rarity::Eternal, Realm::Overworld, world.sim.now) >
          0.0);
    CHECK(world.sim.spawner.bossCooldownLeft(Rarity::Eternal, Realm::Arena, world.sim.now) == 0.0);
    CHECK(world.sim.spawner.bossCooldownLeft(Rarity::Eternal, Realm::Maze, world.sim.now) == 0.0);
    CHECK(world.sim.spawner.bossCooldownLeft(Rarity::Super, Realm::Overworld, world.sim.now) ==
          0.0);
}

// ---------------------------------------------------------------------------
// The sacrifice: a flower's death summons a mob of the ground it fell on
// ---------------------------------------------------------------------------

// Check that a sacrifice summons a mob of its band at its tier past a cooling clock.
// Time O(spawns + T), space O(S).
TEST(a_sacrifice_summons_a_mob_of_its_band_at_its_tier_past_a_cooling_clock) {
    // The petal is the rationing, so the apex clock cooling down does not
    // turn the summon away -- and the summon then spends that clock, as the
    // console's apex does.
    SuperBand world;
    world.deal();
    SpawnSystem::BiomeBossClock& clock = onlyClock(world.sim);
    clock.apexReadyMillis = world.sim.now + kApexSpawnCooldownMaxMillis * 0.5;
    world.sim.spawner.bossSpawns.clear();

    const Vec2 at{world.band.x + world.band.w * 0.5, world.band.y + world.band.h * 0.5};
    const SpawnSystem::Sacrifice result = world.sim.spawner.summonSacrifice(
        world.sim.world, world.sim.terrain, shipped(), Rarity::Apex, at, Realm::Overworld,
        world.sim.now, world.sim.rng);
    CHECK(result.outcome == SpawnSystem::SacrificeOutcome::Summoned);
    CHECK(result.mob != NULL_ENTITY);
    const MobType& type = world.sim.world.get<MobType>(result.mob);
    CHECK(type.rarity == Rarity::Apex);
    CHECK(type.configIndex == shipped().mobIndex("bee"));
    CHECK_NEAR(distance(world.sim.world.get<Transform>(result.mob).position, at), 0.0, 1.0);
    // Announced like every boss, and the biome's apex clock starts over.
    CHECK_EQ(world.sim.spawner.bossSpawns.size(), std::size_t(1));
    CHECK(onlyClock(world.sim).apexReadyMillis >= world.sim.now + kApexSpawnCooldownMinMillis);
    CHECK(onlyClock(world.sim).apexReadyMillis < world.sim.now + kApexSpawnCooldownMaxMillis);

    // A universal sacrifice is no apex one: it brings a Universal encounter,
    // and only on the Ultra ground an encounter stands on -- so this super
    // band turns it away (see universal_spawning_tests for one answered).
    SuperBand other;
    other.deal();
    const SpawnSystem::Sacrifice universal = other.sim.spawner.summonSacrifice(
        other.sim.world, other.sim.terrain, shipped(), Rarity::Universal, at, Realm::Overworld,
        other.sim.now, other.sim.rng);
    CHECK(universal.outcome == SpawnSystem::SacrificeOutcome::LowGround);
    CHECK(universal.mob == NULL_ENTITY);
}

// Check that a sacrifice is turned away by low ground by no ground and by a standing apex.
// Time O(T), space O(S) (including deal() and summonSacrifice()).
TEST(a_sacrifice_is_turned_away_by_low_ground_by_no_ground_and_by_a_standing_apex) {
    // Ground below epic -- a gentle band, and random ground such as Hel's --
    // and ground no band covers summon nothing.
    for (const double difficulty : {30.0, kRandomDifficulty}) {
        SuperBand world(difficulty);
        world.deal();
        const Vec2 at{world.band.x + world.band.w * 0.5, world.band.y + world.band.h * 0.5};
        const SpawnSystem::Sacrifice result = world.sim.spawner.summonSacrifice(
            world.sim.world, world.sim.terrain, shipped(), Rarity::Apex, at, Realm::Overworld,
            world.sim.now, world.sim.rng);
        CHECK(result.outcome == SpawnSystem::SacrificeOutcome::LowGround);
        CHECK(result.mob == NULL_ENTITY);
        CHECK_EQ(mobsOfRarity(world.sim.world, Rarity::Apex), 0);
    }
    // Epic is where the band mostly spawns epics: difficulty ~41.5 on the
    // curve.
    CHECK(!groundTakesSacrifice(40.0));
    CHECK(groundTakesSacrifice(45.0));
    CHECK(groundTakesSacrifice(100.0));

    SuperBand world;
    world.deal();
    const Vec2 outside{world.band.x - 500.0, world.band.y - 500.0};
    CHECK(world.sim.spawner
              .summonSacrifice(world.sim.world, world.sim.terrain, shipped(), Rarity::Apex,
                               outside, Realm::Overworld, world.sim.now, world.sim.rng)
              .outcome == SpawnSystem::SacrificeOutcome::NoBand);

    // One apex to a biome, however it came: a second summon waits for the
    // first to die.
    const Vec2 at{world.band.x + world.band.w * 0.5, world.band.y + world.band.h * 0.5};
    CHECK(world.sim.spawner
              .summonSacrifice(world.sim.world, world.sim.terrain, shipped(), Rarity::Apex, at,
                               Realm::Overworld, world.sim.now, world.sim.rng)
              .outcome == SpawnSystem::SacrificeOutcome::Summoned);
    CHECK(world.sim.spawner
              .summonSacrifice(world.sim.world, world.sim.terrain, shipped(), Rarity::Apex, at,
                               Realm::Overworld, world.sim.now, world.sim.rng)
              .outcome == SpawnSystem::SacrificeOutcome::Taken);
    CHECK_EQ(animalsOfRarity(world.sim.world, Rarity::Apex).size(), std::size_t(1));
}

// Check that Hel has open band ground to lay a sacrifice on.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hel_has_open_band_ground_to_lay_a_sacrifice_on) {
    // Where the server puts Hel's sacrifice down: inside Hel's band, on open
    // ground -- with the real tiles, so a wall is a wall.
    Sim sim;
    WorldMaps maps;
    std::string error;
    CHECK(maps.load(testsupport::dataDir(), &sim.terrain, error));
    sim.spawner.worldMaps = &maps;
    sim.tick({});
    bool found = false;
    const Realm hel = maps.realmOfId("hel", found);
    CHECK(found);
    for (int i = 0; i < 20; ++i) {
        Vec2 at;
        CHECK(sim.spawner.randomBandPoint(sim.terrain, hel, sim.rng, at));
        CHECK(!sim.terrain.blocked(at, hel));
        // Hel has a west-to-east rarity progression. Sacrifice placement
        // still accepts any open band, including its Common entry chamber.
        const double difficulty = sim.spawner.difficultyAt(hel, at);
        CHECK(difficulty >= 0 && difficulty <= 100);
    }
}

// Check that a disguise is a mob of the band under the flower.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_disguise_is_a_mob_of_the_band_under_the_flower) {
    // The Disguise petal's look: the band's own mob, at a tier its ground
    // grows, and nothing at all on ground no band covers.
    const Rect band{kCentre.x - 1000.0, kCentre.y - 1000.0, 2000.0, 2000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    sim.tick({});
    const std::uint16_t bee = shipped().mobIndex("bee");
    for (int i = 0; i < 20; ++i) {
        const SpawnSystem::Disguise disguise =
            sim.spawner.rollDisguise(shipped(), kCentre, Realm::Overworld, sim.rng);
        CHECK_EQ(disguise.mobIndex, bee);
        // Difficulty 0 grows commons, and the disguise blends in with them.
        CHECK(disguise.rarity == Rarity::Common);
    }
    const SpawnSystem::Disguise outside = sim.spawner.rollDisguise(
        shipped(), kCentre + Vec2{5000.0, 0.0}, Realm::Overworld, sim.rng);
    CHECK_EQ(outside.mobIndex, kInvalidIndex);
}

// Check that a disguise rolled on boss ground stops at super.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_disguise_rolled_on_boss_ground_stops_at_super) {
    // A band steep enough to roll eternals grows supers, and so does its
    // disguise: the tiers above belong to the biome's clocks.
    const Rect band{kCentre.x - 1000.0, kCentre.y - 1000.0, 2000.0, 2000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%", 400.0);
    Sim sim;
    sim.spawner.worldMaps = &maps;
    sim.tick({});
    for (int i = 0; i < 20; ++i) {
        const SpawnSystem::Disguise disguise =
            sim.spawner.rollDisguise(shipped(), kCentre, Realm::Overworld, sim.rng);
        CHECK_EQ(disguise.mobIndex, shipped().mobIndex("bee"));
        CHECK(disguise.rarity == Rarity::Super);
    }
}

// Check that a band stocks its own outline and never the open ground beside it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_band_stocks_its_own_outline_and_never_the_open_ground_beside_it) {
    // This replaces "ambient mobs spawn inside the buffered viewport". The
    // viewport decides WHETHER a band fills, not WHERE its mobs land: the band
    // here sits off to one side of the flower, well inside their viewport, and
    // the open ground between the two stays empty because nothing fills it.
    //
    // `bee 100%` on purpose: bees nest nothing and tow no body chain, so every
    // mob in the world is a spawn this pass placed and the bound is exact.
    const Rect band{kCentre.x + 800.0, kCentre.y - 1000.0, 2000.0, 2000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "bee 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{kCentre};
    for (int i = 0; i < 200; ++i) sim.tick(players);

    Query<MobTag, Transform> mobs{sim.world};
    int checked = 0;
    // Check each mob against the expected state.
    // Callback time O(bytes), space O(bytes).
    mobs.each([&](Entity, MobTag&, Transform& t) {
        ++checked;
        if (!band.contains(t.position)) {
            ::testing::reportFailure(__FILE__, __LINE__,
                                     "a mob stands outside the only band on the map, at " +
                                         std::to_string(t.position.x) + "," +
                                         std::to_string(t.position.y));
        }
        // Still nobody's lap, whoever the band filled for.
        CHECK(distance(t.position, kCentre) >= kMinSpawnDistance);
    });
    CHECK(checked > 0);
    // The rest of the viewport -- the same screen, one step outside the band --
    // is empty ground and stays that way.
    CHECK_EQ(sim.mobsIn(Rect{kCentre.x - 1400.0, kCentre.y - 1000.0, 2000.0, 2000.0}), 0);
}

// Check that a crowd of players cannot exceed the global cap.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_crowd_of_players_cannot_exceed_the_global_cap) {
    // Sixty-four flowers standing apart, each with a band of their own. The
    // global cap is the one ceiling left above the bands, and it is what stops
    // a full server from multiplying the population by the number of people on
    // it.
    std::vector<Vec2> players;
    std::vector<Rect> bands;
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            const Vec2 at{3500.0 + x * 7500.0, 3500.0 + y * 7500.0};
            players.push_back(at);
            bands.push_back(Rect{at.x - 3000.0, at.y - 3000.0, 6000.0, 6000.0});
        }
    }
    WorldMaps maps;
    makeBandedWorld(maps, bands, "garden 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    // The cap the spawner holds to, set the way `/admin set_max_enemies` sets
    // it: what is under test is that the cap binds, not kMaxLiveMobs' value.
    constexpr int kCap = 3000;
    sim.spawner.mobCap = kCap;
    // Between them the bands want more than the server will allow.
    CHECK(static_cast<int>(bands.size()) * bandTarget(bands.front()) > kCap);

    for (int i = 0; i < 600; ++i) sim.tick(players);

    CHECK(sim.mobCount() <= kCap + kMaxNestChildren);
    // And the cap is what stopped it, not an empty world.
    CHECK(sim.spawner.census().mobs > kCap / 2);
}

// Check that mobs nobody has been near stop being entities.
// Time O(setup + ticks * tickCost), space O(state).
TEST(mobs_nobody_has_been_near_stop_being_entities) {
    // The recycler, which is where a mob STOPS being simulated. What happens
    // to it then depends on whether a band is holding a slot for it -- a band
    // mob goes back to being a record where it stands, an escort or a fixture
    // is simply gone -- and that half is
    // a_mob_nobody_is_near_becomes_a_record_again_and_comes_back's business.
    // This one pins the timing: the grace period, and that an empty viewer
    // list is permissive rather than a purge.
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "garden 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{kCentre};
    for (int i = 0; i < 200; ++i) sim.tick(players);
    const int populated = sim.mobsWithin(kCentre, 4000.0);
    CHECK(populated > 0);
    const int despawnedBefore = sim.spawner.census().despawnedTotal;

    // An EMPTY viewer list is permissive, not a purge. The reference's
    // near-a-player test answers TRUE for every point when it saw no player at
    // all, so an unattended server keeps its population rather than emptying
    // itself and handing the next arrival a barren map.
    const std::vector<Vec2> nobody;
    sim.jump(kMobDespawnDelayMillis + 1000.0, nobody);
    sim.jump(kMobDespawnDelayMillis + 1000.0, nobody);
    CHECK_EQ(sim.mobsWithin(kCentre, 4000.0), populated);
    CHECK_EQ(sim.spawner.census().despawnedTotal, despawnedBefore);

    // A player who WALKS AWAY is what starts the clock: every flower's own
    // viewport box is tested, and a mob outside all of them stops being an
    // entity once it has been unseen for the grace period.
    const std::vector<Vec2> elsewhere{Vec2{90000.0, 90000.0}};
    sim.tick(elsewhere);
    CHECK_EQ(sim.mobsWithin(kCentre, 4000.0), populated);   // not immediately

    // Twice: nests are ticked before the census, so a nest on the way out can
    // still have placed one escort this pass, and that escort's own grace
    // period starts now.
    sim.jump(kMobDespawnDelayMillis + 1000.0, elsewhere);
    sim.jump(kMobDespawnDelayMillis + 1000.0, elsewhere);
    CHECK_EQ(sim.mobsWithin(kCentre, 4000.0), 0);
    CHECK(sim.spawner.census().despawnedTotal >= despawnedBefore + populated);
}

// Check that the shipped map grows its own biomes roster.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_shipped_map_grows_its_own_biomes_roster) {
    // The shape of the game's own data: garden.tmj draws art, a door and its
    // bands, and declares no map properties at all -- so the map's
    // biome falls back to its id and its default mob group falls back to its
    // biome. That group is what a band with no `mobs` of its own asks for, and
    // it is also what the bands the author HAS written name. A map that
    // resolved to an empty group would stand a player in an empty world,
    // silently, which is what this pins.
    if (!shippedMaps().forRealm(Realm::Overworld)) {
        ::testing::reportFailure(__FILE__, __LINE__, "the shipped maps did not load");
        return;
    }
    const MapData& world = *shippedMaps().forRealm(Realm::Overworld);
    CHECK_EQ(world.defaultMobGroup(), std::string("garden"));
    const std::uint16_t garden = shipped().mobGroupIndex(world.defaultMobGroup());
    CHECK(garden != kInvalidIndex);
    // The author adds bands, and gives some of them rosters of their own, as
    // the map is balanced. What every band owes is that each row it names is
    // something the content actually defines: a group, or a mob id. A row that
    // resolves to neither is a typo the fill would answer with an empty band.
    for (const MapElement& element : world.elements()) {
        if (!element.isSpawnBand() && !element.isMobRegion()) continue;
        for (const ZoneMobEntry& row : element.mobDistribution) {
            if (shipped().mobGroupIndex(row.name) == kInvalidIndex &&
                shipped().mobIndex(row.name) == kInvalidIndex) {
                ::testing::reportFailure(__FILE__, __LINE__,
                                         "a band on the shipped map names \"" + row.name +
                                             "\", which is neither a mob group nor a mob");
            }
        }
    }

    Sim sim;
    sim.spawner.worldMaps = &shippedMaps();
    // Standing where the author drew a band, because a band is the only thing
    // that spawns anything: elsewhere on this map there is nothing to measure.
    // The Sim's terrain is its own flat grid, so this is about which GROUP the
    // band asks for, not about walls.
    const Vec2 at = firstBandCentre(world);
    const std::vector<Vec2> players{at};
    for (int i = 0; i < 300; ++i) sim.tick(players);

    int checked = 0;
    Query<MobTag, MobType, Transform> mobs{sim.world};
    // Inspect each mob.
    // Callback time O(groups + bytes + T), space O(bytes + S) (including shipped()).
    mobs.each([&](Entity e, MobTag&, MobType& type, Transform& transform) {
        // An escort is not an ambient spawn. `ant_hole` IS a garden mob, and
        // what it puts in the world is a hell of ants that are in no garden
        // group at all -- the band chose the hole, the hole chose them. Same
        // exemption the hard-band test makes, and for the same reason.
        if (sim.isChildOfAPlacedMob(e)) return;
        ++checked;
        const MobConfig& config = shipped().mob(type.configIndex);
        bool member = false;
        for (const MobGroupMember& entry : config.groups) member |= entry.group == garden;
        // Body segments follow their head into the world and belong to no
        // group of their own; everything else answers for itself.
        if (config.id.find("_body") == std::string::npos && !member) {
            ::testing::reportFailure(__FILE__, __LINE__,
                                     "not a garden mob: " + config.id);
        }
    });
    CHECK(checked > 0);
}

// Check that the region under a spawn decides its group.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_region_under_a_spawn_decides_its_group) {
    // Authored here rather than read out of the shipped maps: their regions
    // are the author's to move, and this is a test of the SPAWNER, not of the
    // game's art. See authoredMap().
    if (!authoredMap().loaded()) {
        ::testing::reportFailure(__FILE__, __LINE__, "the authored fixture map did not load");
        return;
    }
    Sim sim;
    sim.spawner.worldMaps = &authoredMaps();
    const std::vector<Vec2> players{kCentre};
    for (int i = 0; i < 300; ++i) sim.tick(players);

    // The band over kCentre names no mobs of its own, so it asks the ground
    // under it -- and the region covering the whole map answers with the ant
    // hell's roster. Only that band is judged: the map also carries the dummy
    // row and a hornet band, both of which name their own rows and asked this
    // region for nothing.
    const std::uint16_t antHell = shipped().mobGroupIndex("ant_hell");
    CHECK(antHell != kInvalidIndex);
    const Rect regionBand{24000.0, 24000.0, 12000.0, 12000.0};
    Query<MobTag, MobType, Transform> mobs{sim.world};
    int checked = 0;
    // Inspect each mob.
    // Callback time O(groups + bytes + T), space O(bytes + S) (including shipped()).
    mobs.each([&](Entity, MobTag&, MobType& type, Transform& transform) {
        if (!regionBand.contains(transform.position)) return;
        ++checked;
        const MobConfig& config = shipped().mob(type.configIndex);
        bool member = false;
        for (const MobGroupMember& entry : config.groups) member |= entry.group == antHell;
        // Body segments follow their head into the world and belong to no
        // group of their own; everything else answers for itself.
        if (config.id.find("_body") == std::string::npos && !member) {
            ::testing::reportFailure(__FILE__, __LINE__,
                                     "not an ant hell mob: " + config.id + " " +
                                         rarityName(type.rarity) + " at " +
                                         std::to_string(transform.position.x) + "," +
                                         std::to_string(transform.position.y));
        }
    });
    CHECK(checked > 0);
}

// Check that no mob is placed inside a wall.
// Time O(setup + ticks * tickCost), space O(state).
TEST(no_mob_is_placed_inside_a_wall) {
    const Vec2 player = Terrain::tileCenter(100, 100);
    // A band over the flower, because nothing else places a mob any more, and a
    // solid block of wall inside that band. Solid rather than scattered so the
    // test asserts the invariant instead of the push-out solver's tolerance for
    // pathological geometry.
    const Rect band{player.x - 3000.0, player.y - 3000.0, 6000.0, 6000.0};
    WorldMaps maps;
    makeBandedWorld(maps, {band}, "garden 100%");
    Sim sim;
    sim.spawner.worldMaps = &maps;
    for (int ty = 96; ty <= 104; ++ty) {
        for (int tx = 103; tx <= 109; ++tx) sim.terrain.setTile(tx, ty, Tile::Solid);
    }
    const std::vector<Vec2> players{player};

    for (int i = 0; i < 300; ++i) sim.tick(players);

    Query<MobTag, Transform> mobs{sim.world};
    int checked = 0;
    // Count matching mobs.
    // Callback time O(T), space O(S) (including blocked()).
    mobs.each([&](Entity, MobTag&, Transform& t) {
        ++checked;
        CHECK(!sim.terrain.blocked(t.position, Realm::Overworld));
    });
    CHECK(checked > 0);

    // The same holds for a caller that asks for a spot in the middle of the
    // wall: a request is a request, not a promise.
    const std::uint16_t ant = shipped().mobIndex("soldier_ant");
    for (int i = 0; i < 100; ++i) {
        const Vec2 inWall = Terrain::tileCenter(106, 100) + sim.rng.insideCircle(200.0);
        const Entity e = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), ant,
                                              Rarity::Common, inWall, Realm::Overworld, 0.0, sim.rng);
        CHECK(e != NULL_ENTITY);
        CHECK(!sim.terrain.blocked(sim.world.get<Transform>(e).position, Realm::Overworld));
    }
}

// Check that a spawned mob carries everything the simulation needs.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_spawned_mob_carries_everything_the_simulation_needs) {
    Sim sim;
    const std::uint16_t bee = shipped().mobIndex("bee");
    const Entity e = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), bee, Rarity::Rare,
                                          kCentre, Realm::Overworld, 1234.0, sim.rng);
    CHECK(e != NULL_ENTITY);
    CHECK(sim.world.has<MobTag>(e));
    CHECK(sim.world.has<Motion>(e));
    CHECK(sim.world.has<Knockback>(e));
    CHECK(sim.world.has<HitCooldowns>(e));
    CHECK(sim.world.has<Afflictions>(e));
    CHECK(sim.world.has<AmbientMob>(e));

    const MobStats stats = shipped().mobStats(bee, Rarity::Rare);
    CHECK_NEAR(sim.world.get<Health>(e).max, stats.health, 1e-9);
    CHECK_NEAR(sim.world.get<Health>(e).current, stats.health, 1e-9);
    CHECK_NEAR(sim.world.get<Body>(e).radius, stats.radius, 1e-9);
    CHECK_NEAR(sim.world.get<Bounty>(e).xp, stats.xp, 1e-9);
    CHECK_EQ(sim.world.get<Replicated>(e).kind, net::EntityKind::Mob);
    CHECK_EQ(sim.world.get<Replicated>(e).typeIndex, bee);
    // No allocator wired up: the mob simulates and simply is not replicated.
    CHECK(!sim.world.has<NetId>(e));
    CHECK_NEAR(sim.world.get<AmbientMob>(e).lastNearPlayerMillis, 1234.0, 1e-9);
}

// Check that a leech reaches the world as a whole animal.
// Time O(segments + T), space O(S).
TEST(a_leech_reaches_the_world_as_a_whole_animal) {
    Sim sim;
    // The leech is the second family built out of a head and a trailing body,
    // and the head->body link is resolved from the ID rather than from a field
    // -- so a leech spawning as a lone head is exactly what a typo in that rule
    // looks like, and nothing else in the game would complain about it.
    const std::uint16_t leech = shipped().mobIndex("leech");
    const std::uint16_t body = shipped().mobIndex("leech_body");
    const Entity head = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), leech,
                                             Rarity::Rare, kCentre, Realm::Overworld, 0.0, sim.rng);
    CHECK(head != NULL_ENTITY);
    CHECK(sim.world.get<BodySegment>(head).head);

    // Collected by the link back to the head, which is the one the spawner
    // builds the chain along.
    std::vector<Entity> chain(kCentipedeSegmentCount + 1, NULL_ENTITY);
    Query<BodySegment> segments{sim.world};
    // Check each segment against the expected state.
    // Callback time O(1), space O(1).
    segments.each([&](Entity e, BodySegment& link) {
        if (link.chainHead != head || link.head) return;
        CHECK(link.segmentIndex >= 1 && link.segmentIndex <= kCentipedeSegmentCount);
        if (link.segmentIndex >= 1 && link.segmentIndex <= kCentipedeSegmentCount) {
            CHECK_EQ(chain[static_cast<std::size_t>(link.segmentIndex)], NULL_ENTITY);
            chain[static_cast<std::size_t>(link.segmentIndex)] = e;
        }
    });

    // Every segment is a leech_body at the HEAD's tier, each trailing the one
    // in front of it at the spacing the chain pass will hold it to.
    const double bodyRadius = shipped().mobStats(body, Rarity::Rare).radius;
    chain[0] = head;
    for (int i = 1; i <= kCentipedeSegmentCount; ++i) {
        const Entity e = chain[static_cast<std::size_t>(i)];
        CHECK(e != NULL_ENTITY);
        if (e == NULL_ENTITY) continue;
        CHECK_EQ(sim.world.get<BodySegment>(e).ahead, chain[static_cast<std::size_t>(i - 1)]);
        CHECK_EQ(sim.world.get<Replicated>(e).typeIndex, body);
        CHECK_NEAR(sim.world.get<Body>(e).radius, bodyRadius, 1e-9);
        CHECK_NEAR(sim.world.get<BodySegment>(e).spacing,
                   bodyRadius * kSegmentSpacingPerRadius, 1e-9);
        // Joined BOTH ways from birth, and sharing one pool. The damage path
        // walks the chain forwards from the head to spread the pool, and a
        // leech shot on the tick it spawned -- before the chain pass has ever
        // run -- must be as whole an animal as one that has been crawling for
        // a minute.
        CHECK_EQ(sim.world.get<BodySegment>(chain[static_cast<std::size_t>(i - 1)]).behind, e);
        CHECK(sim.world.get<BodySegment>(e).sharedHealth);
    }
    CHECK(sim.world.get<BodySegment>(head).sharedHealth);
    CHECK_EQ(sim.world.get<BodySegment>(chain[kCentipedeSegmentCount]).behind, NULL_ENTITY);
}

// Check that a shipped leech dies whole when its tail is finished.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_shipped_leech_dies_whole_when_its_tail_is_finished) {
    Sim sim;
    // The shipped animal, spawned by the real path and killed through the real
    // one: the synthetic chains in combat_tests prove the rule, and this proves
    // the leech in the ocean is wired to it.
    const std::uint16_t leech = shipped().mobIndex("leech");
    const Entity head = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), leech,
                                             Rarity::Common, kCentre, Realm::Overworld, 0.0,
                                             sim.rng);
    CHECK(head != NULL_ENTITY);

    Entity tail = head;
    for (int i = 0; i < kCentipedeSegmentCount; ++i) {
        const Entity next = sim.world.get<BodySegment>(tail).behind;
        CHECK(next != NULL_ENTITY);
        if (next == NULL_ENTITY) break;
        tail = next;
    }

    const Entity player = sim.world.create();
    sim.world.add<Transform>(player, Transform{kCentre, 0.0});
    sim.world.add<PlayerTag>(player);
    sim.world.add<Faction>(player, Faction{Team::Players, false});

    // Half the animal's health, thrown at the very last body. One pool, so the
    // head's bar moves and the tail is still standing.
    CombatSystem combat;
    const double pool = sim.world.get<Health>(head).max;
    CHECK(pool > 0.0);
    // Measured off what the hit actually took: the leech wears the tier's
    // armour, and this test is about where the health went, not how much of it
    // a common leech's armour turns away.
    const DamageResult first = combat.applyDamage(sim.world, tail, player, pool * 0.5, 0.0);
    CHECK(first.applied > 0.0);
    const double left = pool - first.applied;
    CHECK_NEAR(sim.world.get<Health>(head).current, left, 1e-9);
    CHECK_NEAR(sim.world.get<Health>(tail).current,
               sim.world.get<Health>(tail).max * (left / pool), 1e-9);
    CHECK(!sim.world.has<Dead>(head));

    // The rest of it finishes the animal, not the bead.
    combat.applyDamage(sim.world, tail, player, pool, 100.0);
    CHECK_EQ(combat.deaths().size(), std::size_t(kCentipedeSegmentCount + 1));
    Entity at = head;
    for (int i = 0; i <= kCentipedeSegmentCount; ++i) {
        CHECK(sim.world.has<Dead>(at));
        CHECK_EQ(sim.world.get<Dead>(at).killer, player);
        // One ledger for the whole leech: the bodies pay no XP of their own,
        // reserve no loot slot and enter no kill gallery.
        if (i > 0) CHECK(sim.world.get<Bounty>(at).contributors().empty());
        at = sim.world.get<BodySegment>(at).behind;
    }
    CHECK_EQ(sim.world.get<Bounty>(head).contributors().size(), std::size_t(1));
}

// Check that random size jitters the body and nothing else.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(random_size_jitters_the_body_and_nothing_else) {
    Sim sim;
    // `cactus` ships random_size [1.3333, 2] -- florr's cactus, radius 40 to 60.
    const std::uint16_t cactus = shipped().mobIndex("cactus");
    const MobConfig& config = shipped().mob(cactus);
    CHECK(config.randomSizeMax > config.randomSizeMin);

    const MobStats stats = shipped().mobStats(cactus, Rarity::Common);
    // `random_size` is an ABSOLUTE size range, not a factor, so the reference
    // divides the roll by the config's own nominal `size` before using it as a
    // multiplier. The cactus is size 1.6667 with a [1.3333, 2] range, so its
    // bodies come out between 0.8x and 1.2x -- not between 1.33x and 2x.
    const double lowest = config.randomSizeMin / config.size;
    const double highest = config.randomSizeMax / config.size;
    CHECK_NEAR(lowest, 1.3333 / 1.6667, 1e-12);
    CHECK_NEAR(highest, 2.0 / 1.6667, 1e-12);

    bool sawSmall = false;
    bool sawLarge = false;
    for (int i = 0; i < 200; ++i) {
        const Entity e = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), cactus,
                                              Rarity::Common, kCentre, Realm::Overworld, 0.0, sim.rng);
        const double jitter = sim.world.get<MobType>(e).sizeJitter;
        CHECK(jitter >= lowest);
        CHECK(jitter <= highest);
        CHECK_NEAR(sim.world.get<Body>(e).radius, stats.radius * jitter, 1e-9);
        // Mass is NOT jittered. It is derived from the config size and the
        // rarity step alone (gardn's `1 + radius / 25` off the stat table's
        // radius, not the jittered one), so a
        // cactus that rolled a big body is exactly as easy to knock back as
        // one that rolled a small one.
        CHECK_NEAR(sim.world.get<Body>(e).mass, stats.mass, 1e-9);
        sawSmall = sawSmall || jitter < 0.85;
        sawLarge = sawLarge || jitter > 1.15;
    }
    CHECK(sawSmall);
    CHECK(sawLarge);

    // A mob with no random_size gets exactly its configured size.
    const Entity bee = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(),
                                            shipped().mobIndex("bee"), Rarity::Common, kCentre, Realm::Overworld,
                                            0.0, sim.rng);
    CHECK_NEAR(sim.world.get<MobType>(bee).sizeJitter, 1.0, 1e-12);
}

// ---------------------------------------------------------------------------
// Nests
// ---------------------------------------------------------------------------

// Check that a nest places its initial escorts.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_nest_places_its_initial_escorts) {
    Sim sim;
    const std::uint16_t hole = shipped().mobIndex("ant_hole");
    const MobConfig& config = shipped().mob(hole);
    CHECK(config.initialSpawns.size() == std::size_t(6));

    const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), hole,
                                             Rarity::Common, kCentre, Realm::Overworld, 0.0, sim.rng);
    CHECK(nest != NULL_ENTITY);
    CHECK_EQ(sim.mobCount(), 1 + static_cast<int>(config.initialSpawns.size()));
    CHECK(sim.world.has<NestWaves>(nest));
    // The nest itself is still addressable after spawning six escorts, which is
    // the archetype-relocation trap this ordering exists to avoid.
    CHECK_EQ(sim.world.get<MobType>(nest).configIndex, hole);
}

// Check that a nest sends its waves as it is worn down and holds at the last.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_nest_sends_its_waves_as_it_is_worn_down_and_holds_at_the_last) {
    Sim sim;
    const std::uint16_t hole = shipped().mobIndex("ant_hole");
    const std::size_t waveCount = shipped().mob(hole).spawnWaves.size();
    CHECK(waveCount > 1);
    const int lastWave = static_cast<int>(waveCount) - 1;

    const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), hole,
                                             Rarity::Common, kCentre, Realm::Overworld, 0.0, sim.rng);
    const std::vector<Vec2> players{kCentre};
    // Counted off the nest rather than off the world, so a band fill running
    // beside it could never be mistaken for one of this hole's waves.
    // Get the number of escorts.
    // Callback time O(1), space O(1).
    const auto escortCount = [&] {
        return sim.world.get<NestWaves>(nest).children.size();
    };
    const std::size_t afterInitial = escortCount();

    // A hole answers DAMAGE, not a clock. Each wave hangs off an HP threshold
    // (gardn's kAntHole) and every band crossed on the way down fires, so a
    // hole nobody is hitting sends nothing however long it stands there.
    sim.now += kNestWaveIntervalMillis * 5.0;
    sim.tick(players);
    CHECK_EQ(escortCount(), afterInitial);
    CHECK_EQ(sim.world.get<NestWaves>(nest).nextWave, 0);

    // Half its health off releases every band it crossed on the way there.
    sim.world.get<Health>(nest).current = sim.world.get<Health>(nest).max * 0.5;
    sim.now += net::kTickMillis;
    sim.tick(players);
    const int halfway = static_cast<int>(sim.world.get<NestWaves>(nest).nextWave);
    CHECK(halfway > 0);
    CHECK(halfway < lastWave);
    CHECK(escortCount() > afterInitial);
    // Every one of them is tethered to the hole that sent it, so leading them
    // away cannot strip it of its defenders.
    for (const Entity escort : sim.world.get<NestWaves>(nest).children) {
        CHECK(sim.world.has<HoleTether>(escort));
        CHECK_EQ(sim.world.get<HoleTether>(escort).hole, nest);
    }

    // Healing only moves the mark: a rise in health sends nothing, which is
    // what stops a regenerating hole from emptying its list into the world.
    const std::size_t beforeHeal = escortCount();
    sim.world.get<Health>(nest).current = sim.world.get<Health>(nest).max;
    sim.now += net::kTickMillis;
    sim.tick(players);
    CHECK_EQ(escortCount(), beforeHeal);
    CHECK_EQ(static_cast<int>(sim.world.get<NestWaves>(nest).nextWave), halfway);

    // Worn to nothing in one blow. The band index is clamped at both ends, so
    // an overkill that drives health far negative sends the rest of the list
    // once rather than spinning millions of skipped iterations.
    const std::vector<Entity> escorts = sim.world.get<NestWaves>(nest).children;
    for (const Entity escort : escorts) sim.world.destroy(escort);
    sim.world.get<Health>(nest).current = -1e6;
    sim.now += net::kTickMillis;
    sim.tick(players);
    CHECK_EQ(static_cast<int>(sim.world.get<NestWaves>(nest).nextWave), lastWave);
    CHECK(escortCount() > 0);
    // The queen came out before the heal. Crossing her wave again must
    // not produce another Queen Ant at the ordinary minion tier.
    for (const Entity escort : sim.world.get<NestWaves>(nest).children) {
        CHECK(sim.world.get<MobType>(escort).configIndex != shipped().mobIndex("queen_ant"));
    }
}

// Only bosses answer damage, with one Ultra copy per Ant Hole health band.
// Time O(setup + tiers * tickCost), space O(state).
TEST(bubbles_and_rocks_release_ultra_copies_only_at_super_and_above) {
    for (const char* id : {"bubble", "rock"}) {
        const auto index = shipped().mobIndex(id);
        for (int i = 0; i <= rarityIndex(Rarity::Universal); ++i) {
            Sim sim;
            const Rarity tier = static_cast<Rarity>(i);
            const Entity parent = sim.spawnAtCentre(index, tier);
            CHECK(parent != NULL_ENTITY);
            if (parent == NULL_ENTITY) continue;
            sim.tick({kCentre});
            CHECK_EQ(sim.mobCount(), 1);
            const double full = sim.world.get<Health>(parent).max;
            sim.world.get<Health>(parent).current = full * 0.99;
            sim.tick({kCentre});
            if (tier < Rarity::Super) {
                CHECK(!sim.world.has<NestWaves>(parent));
                CHECK_EQ(sim.mobCount(), 1);
                continue;
            }
            CHECK_EQ(sim.mobCount(), 2);
            sim.world.get<Health>(parent).current = full * 0.5;
            sim.tick({kCentre});
            CHECK_EQ(sim.mobCount(), 6);
            const auto* waves = sim.world.tryGet<NestWaves>(parent);
            CHECK(waves && waves->children.size() == 5);
            if (!waves) continue;
            for (const Entity child : waves->children) {
                CHECK_EQ(sim.world.get<MobType>(child).configIndex, index);
                CHECK_EQ(sim.world.get<MobType>(child).rarity, Rarity::Ultra);
                CHECK_EQ(sim.world.get<HoleTether>(child).hole, parent);
                CHECK(!sim.world.has<NestWaves>(child));
                sim.world.get<Health>(child).current *= 0.5;
            }
            sim.world.get<Health>(parent).current = full;
            sim.tick({kCentre});
            CHECK_EQ(sim.mobCount(), 6);
        }
    }
}

// The launch must move a zero-speed mob out of its parent, then stop.
// Time O(setup + ticks * tickCost), space O(state).
TEST(bubbles_and_rocks_shoot_their_copies_clear_even_if_the_parent_dies) {
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    if (!error.empty()) return;
    for (const bool orphan : {false, true}) {
        Sim sim;
        MobAiSystem ai(sim.world);
        MovementSystem movement;
        SpatialGrid grid;
        const auto index = shipped().mobIndex(orphan ? "rock" : "bubble");
        const Entity parent = sim.spawnAtCentre(index, Rarity::Super);
        CHECK(parent != NULL_ENTITY);
        if (parent == NULL_ENTITY) continue;
        const Entity flower = makePlayer(sim.world, kCentre);
        sim.world.add<Faction>(flower, Faction{Team::Players, false});
        CombatSystem combat;
        const double armor = CombatSystem::effectiveArmor(sim.world, parent, sim.now);
        CHECK(combat.applyDamage(sim.world, parent, flower, armor + 1.0, sim.now).applied > 0.0);
        sim.tick({kCentre});
        const auto* waves = sim.world.tryGet<NestWaves>(parent);
        CHECK(waves && waves->children.size() == 1);
        if (!waves || waves->children.empty()) continue;
        const Entity child = waves->children.front();
        const double clearance = sim.world.get<Body>(parent).radius + sim.world.get<Body>(child).radius;
        const auto gap = [&] { return distance(kCentre, sim.world.get<Transform>(child).position); };
        CHECK(gap() <= kEscortSpawnScatter + 1e-9);
        if (orphan) sim.world.destroy(parent);
        for (int tick = 0; tick < ticksFor(1.0); ++tick) {
            ai.run(sim.world, sim.terrain, grid, {}, sim.now, net::kTickSeconds, sim.commands);
            movement.runWorldPhase(sim.world, sim.terrain, sim.now, net::kTickSeconds);
            sim.commands.flush();
            sim.now += net::kTickMillis;
            if (tick == 0) CHECK(gap() > kEscortSpawnScatter && gap() < clearance);
        }
        CHECK(gap() > clearance);
        const double restingGap = gap();
        movement.runWorldPhase(sim.world, sim.terrain, sim.now, net::kTickSeconds);
        CHECK_NEAR(gap(), restingGap, 1e-9);
        if (orphan) CHECK(!sim.world.has<HoleTether>(child));
        else CHECK(!sim.world.get<HoleTether>(child).emerging);
    }
}

// Check that every nest sends its escorts up out of its centre.
// Time O(setup + ticks * tickCost), space O(state).
TEST(every_nest_sends_its_escorts_up_out_of_its_centre) {
    // A hole and a server alike: the opening guard and the waves both. The
    // fire ant hole has neither -- it is an ambush, and its brood is held to
    // the same rule in a_fire_ant_hole_waits_for_a_flower_then_sends_its_whole_brood.
    for (const char* id : {"ant_hole", "server"}) {
        Sim sim;
        const std::uint16_t type = shipped().mobIndex(id);
        const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), type,
                                                 Rarity::Legendary, kCentre, Realm::Overworld,
                                                 0.0, sim.rng);
        const Vec2 mouth = sim.world.get<Transform>(nest).position;

        // The opening guard: everything in the world but the nest is one of them.
        int guard = 0;
        Query<MobTag, Transform> mobs{sim.world};
        // Count matching mobs.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, Transform& t) {
            if (e == nest) return;
            ++guard;
            CHECK(distance(t.position, mouth) <= kEscortSpawnScatter + 1e-9);
        });
        CHECK_EQ(guard, static_cast<int>(shipped().mob(type).initialSpawns.size()));

        // And a wave, which is what a player digging into it actually watches.
        sim.world.get<Health>(nest).current = sim.world.get<Health>(nest).max * 0.5;
        sim.tick({kCentre});
        const std::vector<Entity> wave = sim.world.get<NestWaves>(nest).children;
        CHECK(!wave.empty());
        for (const Entity escort : wave) {
            const double gap = distance(sim.world.get<Transform>(escort).position, mouth);
            CHECK(gap <= kEscortSpawnScatter + 1e-9);
            // Off dead centre, or two of them would never separate.
            CHECK(gap > 0.0);
            // And free to climb out of it without the two shoving each other.
            CHECK(sim.world.get<HoleTether>(escort).emerging);
        }
    }
}

// Check that a queen lays her soldiers out of her centre.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_queen_lays_her_soldiers_out_of_her_centre) {
    Sim sim;
    const Entity queen = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(),
                                              shipped().mobIndex("queen_ant"), Rarity::Rare,
                                              kCentre, Realm::Overworld, 0.0, sim.rng);
    // Due on the tick she appears.
    sim.tick({kCentre});
    const std::vector<Entity> brood = sim.world.get<Spawner>(queen).children;
    CHECK_EQ(brood.size(), std::size_t(1));
    for (const Entity soldier : brood) {
        const double gap = distance(sim.world.get<Transform>(soldier).position,
                                    sim.world.get<Transform>(queen).position);
        CHECK(gap <= kEscortSpawnScatter + 1e-9);
        CHECK(sim.world.get<HoleTether>(soldier).emerging);
    }
}

// ---------------------------------------------------------------------------
// The fire ant hole: an ambush
// ---------------------------------------------------------------------------

namespace {

/// How far from a nest's centre a base-size flower stands when it is `margin`
/// outside the ambush's trigger gap (negative: inside it).
/// Get the ambush stand off.
/// Time O(1), space O(1).
double ambushStandOff(World& world, Entity nest, const AmbushSpec& spec, double margin) {
    return world.get<Body>(nest).radius * (1.0 + spec.triggerRadiusScale) + kPlayerBaseRadius +
           margin;
}

// Create the fighter.
// Time O(1), space O(1).
Entity makeFighter(World& world, Vec2 at) {
    const Entity flower = makePlayer(world, at);
    world.add<Faction>(flower, Faction{Team::Players, false});
    return flower;
}

} // namespace

// Check that a fire ant hole waits for a flower then sends its whole brood.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_fire_ant_hole_waits_for_a_flower_then_sends_its_whole_brood) {
    Sim sim;
    const std::uint16_t type = shipped().mobIndex("fire_ant_hole");
    const AmbushSpec& spec = shipped().mob(type).ambush;
    CHECK(spec.present);
    CHECK(spec.count > 0);
    const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), type,
                                             Rarity::Legendary, kCentre, Realm::Overworld, 0.0,
                                             sim.rng);
    CHECK(nest != NULL_ENTITY);
    // Nothing comes up with it.
    CHECK_EQ(sim.mobCount(), 1);
    const Vec2 mouth = sim.world.get<Transform>(nest).position;

    // Just outside the trigger gap, for a good while: still nothing.
    const Entity flower = makePlayer(
        sim.world, mouth + Vec2{ambushStandOff(sim.world, nest, spec, 5.0), 0.0});
    for (int i = 0; i < 30; ++i) sim.tick({kCentre});
    CHECK_EQ(sim.mobCount(), 1);
    CHECK(!sim.world.get<AmbushNest>(nest).released);

    // A step inside it: every one of them, at once, and every one a soldier
    // fire ant climbing out of the middle of the hole.
    sim.world.get<Transform>(flower).position =
        mouth + Vec2{ambushStandOff(sim.world, nest, spec, -5.0), 0.0};
    sim.tick({kCentre});
    const std::vector<Entity> brood = sim.world.get<AmbushNest>(nest).brood;
    CHECK_EQ(static_cast<int>(brood.size()), spec.count);
    CHECK_EQ(sim.mobCount(), 1 + spec.count);
    for (const Entity ant : brood) {
        CHECK_EQ(sim.world.get<MobType>(ant).configIndex, shipped().mobIndex("soldier_fire_ant"));
        const double gap = distance(sim.world.get<Transform>(ant).position, mouth);
        CHECK(gap <= kEscortSpawnScatter + 1e-9);
        CHECK(gap > 0.0);
        CHECK_EQ(sim.world.get<HoleTether>(ant).hole, nest);
        CHECK(sim.world.get<HoleTether>(ant).emerging);
    }

    // One burst and no more, however long the flower stands there.
    for (int i = 0; i < 30; ++i) sim.tick({kCentre});
    CHECK_EQ(sim.mobCount(), 1 + spec.count);
}

// Check that a bigger fire ant hole springs from further off.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bigger_fire_ant_hole_springs_from_further_off) {
    // The gap is in the hole's own radii: a flower standing where a common
    // hole would never notice it is already inside a mythic's reach.
    const std::uint16_t type = shipped().mobIndex("fire_ant_hole");
    const AmbushSpec& spec = shipped().mob(type).ambush;
    CHECK(spec.triggerRadiusScale > 0.0);

    Sim small;
    const Entity common = small.spawner.spawnMob(small.world, small.terrain, shipped(), type,
                                                 Rarity::Common, kCentre, Realm::Overworld, 0.0,
                                                 small.rng);
    CHECK(common != NULL_ENTITY);
    const double commonGap = small.world.get<Body>(common).radius * spec.triggerRadiusScale;

    Sim sim;
    const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), type,
                                             Rarity::Mythic, kCentre, Realm::Overworld, 0.0,
                                             sim.rng);
    CHECK(nest != NULL_ENTITY);
    const Vec2 mouth = sim.world.get<Transform>(nest).position;
    const double rim = sim.world.get<Body>(nest).radius + kPlayerBaseRadius;
    makePlayer(sim.world, mouth + Vec2{rim + commonGap + 10.0, 0.0});
    sim.tick({kCentre});
    CHECK(sim.world.get<AmbushNest>(nest).released);
    CHECK_EQ(sim.mobCount(), 1 + spec.count);
}

// Check that a corpse at the rim does not spring a fire ant hole.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_corpse_at_the_rim_does_not_spring_a_fire_ant_hole) {
    Sim sim;
    const std::uint16_t type = shipped().mobIndex("fire_ant_hole");
    const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), type,
                                             Rarity::Rare, kCentre, Realm::Overworld, 0.0, sim.rng);
    const Vec2 mouth = sim.world.get<Transform>(nest).position;
    const Entity corpse = makePlayer(sim.world, mouth + Vec2{0.0, 1.0});
    sim.world.add<Dead>(corpse, Dead{NULL_ENTITY});
    // In another realm at the same numbers is nobody here either.
    const Entity elsewhere = makePlayer(sim.world, mouth);
    sim.world.get<Transform>(elsewhere).realm = Realm::Arena;
    for (int i = 0; i < 10; ++i) sim.tick({kCentre});
    CHECK_EQ(sim.mobCount(), 1);
    CHECK(!sim.world.get<AmbushNest>(nest).released);
}

// Check that a fire ant hole cannot be touched.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_fire_ant_hole_cannot_be_touched) {
    Sim sim;
    const std::uint16_t type = shipped().mobIndex("fire_ant_hole");
    const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), type,
                                             Rarity::Legendary, kCentre, Realm::Overworld, 0.0,
                                             sim.rng);
    CHECK(sim.world.has<Intangible>(nest));
    // No touch to hurt a flower with, and nothing for another mob to push.
    CHECK(!sim.world.has<ContactDamage>(nest));
    CHECK(shipped().mob(type).noMobCollision);

    const Entity flower = makeFighter(sim.world, sim.world.get<Transform>(nest).position);
    CHECK(!CombatSystem::canHit(sim.world, nest, flower, 0.0));
}

// Check that a fire ant hole falls with its last ant and pays everyone who fought.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_fire_ant_hole_falls_with_its_last_ant_and_pays_everyone_who_fought) {
    // Super: the brood is held to ultra, so its ants carry a sliver of the
    // hole's own health and the forwarded ledger has to be scaled to it.
    Sim sim;
    const std::uint16_t type = shipped().mobIndex("fire_ant_hole");
    const AmbushSpec& spec = shipped().mob(type).ambush;
    CHECK(spec.count >= 2);
    const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), type,
                                             Rarity::Super, kCentre, Realm::Overworld, 0.0,
                                             sim.rng);
    CHECK(nest != NULL_ENTITY);
    const Vec2 mouth = sim.world.get<Transform>(nest).position;
    const Entity helper = makeFighter(sim.world, mouth + Vec2{0.0, 1.0});
    const Entity finisher = makeFighter(sim.world, mouth + Vec2{1.0, 0.0});
    sim.tick({kCentre});
    const std::vector<Entity> brood = sim.world.get<AmbushNest>(nest).brood;
    CHECK_EQ(static_cast<int>(brood.size()), spec.count);
    if (brood.size() < 2) return;

    CombatSystem combat;
    // Deal enough damage to kill the test mob.
    // Callback time O(T), space O(S) (including applyDamage()).
    const auto kill = [&](Entity ant, Entity by) {
        // Exactly what it has, through its armour: the helper's whole
        // contribution is one ant.
        const double swing = sim.world.get<Health>(ant).max +
                             std::max(0.0, CombatSystem::effectiveArmor(sim.world, ant, sim.now));
        combat.applyDamage(sim.world, ant, by, swing, sim.now);
        CHECK(sim.world.has<Dead>(ant));
    };

    kill(brood[0], helper);
    for (std::size_t i = 1; i + 1 < brood.size(); ++i) {
        kill(brood[i], finisher);
        CHECK(!sim.world.has<Dead>(nest));
    }
    CHECK(!sim.world.has<Dead>(nest));

    // The last of them takes the hole with it, killed by whoever finished it.
    kill(brood.back(), finisher);
    CHECK(sim.world.has<Dead>(nest));
    CHECK_EQ(sim.world.get<Dead>(nest).killer, finisher);
    bool recorded = false;
    for (const CombatSystem::DeathRecord& death : combat.deaths()) {
        if (death.entity == nest) recorded = true;
    }
    CHECK(recorded);
    // Its health bar never moved: the hole was never hit.
    CHECK_NEAR(sim.world.get<Health>(nest).current, sim.world.get<Health>(nest).max, 1e-9);

    // The ledger is the brood's fight, scaled to the hole: both flowers clear
    // the loot floor, the helper with one ant of ten. Unscaled, one ultra ant
    // is under 1% of a super hole and the helper would get nothing.
    const Bounty& bounty = sim.world.get<Bounty>(nest);
    std::vector<Bounty::Share> ranked = bounty.contributors();
    std::stable_sort(ranked.begin(), ranked.end(),
                     // Compare ranked by damage.
                     // Callback time O(1), space O(1).
                     [](const Bounty::Share& a, const Bounty::Share& b) {
                         return a.damage > b.damage;
                     });
    // The whole brood is worth the whole hole -- a little over, by the armour
    // each swing had to get through, since the ledger books the swing.
    double total = 0;
    for (const Bounty::Share& share : ranked) total += share.damage;
    CHECK(total >= sim.world.get<Health>(nest).max * (1.0 - 1e-9));
    CHECK(total <= sim.world.get<Health>(nest).max * 1.05);
    std::vector<Entity> paid;
    selectLootRecipients(ranked, lootSlotsForRarity(Rarity::Super), nullptr, paid,
                         lootDamageFloor(sim.world.get<Health>(nest).max, Rarity::Super));
    CHECK(std::find(paid.begin(), paid.end(), helper) != paid.end());
    CHECK(std::find(paid.begin(), paid.end(), finisher) != paid.end());

    // And the loot pass treats it as the corpse it is: the hole's drops land.
    // The flowers step back first, or they would pick them up the same tick.
    sim.world.get<Transform>(helper).position = mouth + Vec2{5000.0, 0.0};
    sim.world.get<Transform>(finisher).position = mouth + Vec2{-5000.0, 0.0};
    ShippedLoot loot;
    EventQueue events;
    SpatialGrid grid;
    rebuildGrid(sim.world, grid);
    loot.run(sim.world, grid, shipped(), sim.rng, sim.now, net::kTickSeconds, sim.commands,
             events);
    sim.commands.flush();
    CHECK(!liveDrops(sim.world).empty());
}

// Check that a fire ant hole whose brood vanished unbeaten is armed again.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_fire_ant_hole_whose_brood_vanished_unbeaten_is_armed_again) {
    Sim sim;
    const std::uint16_t type = shipped().mobIndex("fire_ant_hole");
    const AmbushSpec& spec = shipped().mob(type).ambush;
    const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), type,
                                             Rarity::Epic, kCentre, Realm::Overworld, 0.0, sim.rng);
    const Vec2 mouth = sim.world.get<Transform>(nest).position;
    const Entity flower = makeFighter(sim.world, mouth + Vec2{1.0, 0.0});
    sim.tick({kCentre});
    const std::vector<Entity> brood = sim.world.get<AmbushNest>(nest).brood;
    CHECK_EQ(static_cast<int>(brood.size()), spec.count);

    // One of them dented, then all of them taken away rather than killed.
    CombatSystem combat;
    combat.applyDamage(
        sim.world, brood.front(), flower,
        1.0 + std::max(0.0, CombatSystem::effectiveArmor(sim.world, brood.front(), sim.now)),
        sim.now);
    CHECK(!sim.world.has<Dead>(brood.front()));
    CHECK(!sim.world.get<Bounty>(nest).contributors().empty());
    for (const Entity ant : brood) sim.world.destroy(ant);
    sim.tick({kCentre});
    CHECK(!sim.world.has<Dead>(nest));
    CHECK(!sim.world.get<AmbushNest>(nest).released);
    CHECK(sim.world.get<Bounty>(nest).contributors().empty());

    // Still standing at the rim, so the next pass sends a fresh brood.
    sim.tick({kCentre});
    CHECK(sim.world.get<AmbushNest>(nest).released);
    CHECK_EQ(static_cast<int>(sim.world.get<AmbushNest>(nest).brood.size()), spec.count);
    const Brood fresh = broodOf(sim.world, nest);
    CHECK_EQ(fresh.queens.size(), std::size_t(1));
    for (const Rarity tier : fresh.queenTiers) CHECK_EQ(tier, Rarity::Epic);
    for (const Rarity tier : fresh.minions) CHECK_EQ(tier, Rarity::Rare);
}

// Check that a holes neutral ants come up after whoever hit it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_holes_neutral_ants_come_up_after_whoever_hit_it) {
    Sim sim;
    const std::uint16_t hole = shipped().mobIndex("ant_hole");
    const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), hole,
                                             Rarity::Common, kCentre, Realm::Overworld, 0.0,
                                             sim.rng);
    // Look up the flower.
    // Callback time O(1), space O(1).
    const auto flower = [&](Vec2 at) {
        const Entity e = sim.world.create();
        sim.world.add<Transform>(e, Transform{at, 0.0, Realm::Overworld});
        sim.world.add<Health>(e, Health{100.0, 100.0, 0.0, 0.0});
        return e;
    };
    // The one standing closest is NOT the one who hit it this time: an old
    // chip from `bystander` is already on the ledger, and weighed, before
    // `digger` lands the blow that crosses the bands.
    const Entity bystander = flower(kCentre + Vec2{40.0, 0.0});
    const Entity digger = flower(kCentre + Vec2{200.0, 0.0});
    sim.world.get<Bounty>(nest).credit(bystander, 500.0);
    sim.tick({kCentre});
    CHECK(sim.world.get<NestWaves>(nest).children.empty());

    // The opening guard is nobody's: it was there before anyone hit anything.
    Query<MobTag, MobAi> guard{sim.world};
    // Check each guard against the expected state.
    // Callback time O(1), space O(1).
    guard.each([&](Entity, MobTag&, MobAi& ai) { CHECK_EQ(ai.target, NULL_ENTITY); });

    sim.world.get<Bounty>(nest).credit(digger, 100.0);
    sim.world.get<Health>(nest).current = sim.world.get<Health>(nest).max * 0.5;
    sim.tick({kCentre});

    int neutral = 0;
    for (const Entity ant : sim.world.get<NestWaves>(nest).children) {
        const MobAi& ai = sim.world.get<MobAi>(ant);
        if (ai.kind == AiKind::Neutral) {
            ++neutral;
            CHECK_EQ(ai.target, digger);
        } else {
            // Hostile ants pick their own; passive ones never take one.
            CHECK_EQ(ai.target, NULL_ENTITY);
        }
    }
    CHECK(neutral > 0);

    // Damage nobody is credited for -- no hitter on the ledger this tick --
    // sends ants that are angry with no one.
    for (const Entity ant : std::vector<Entity>(sim.world.get<NestWaves>(nest).children)) {
        sim.world.destroy(ant);
    }
    sim.world.get<Health>(nest).current = sim.world.get<Health>(nest).max * 0.1;
    sim.tick({kCentre});
    CHECK(!sim.world.get<NestWaves>(nest).children.empty());
    for (const Entity ant : sim.world.get<NestWaves>(nest).children) {
        CHECK_EQ(sim.world.get<MobAi>(ant).target, NULL_ENTITY);
    }
}

// Check that a spawners neutral child comes out after whoever last hit it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_spawners_neutral_child_comes_out_after_whoever_last_hit_it) {
    Sim sim;
    const Entity queen = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(),
                                              shipped().mobIndex("queen_ant"), Rarity::Rare,
                                              kCentre, Realm::Overworld, 0.0, sim.rng);
    // The shipped queen lays hostile soldiers, which find their own target. A
    // NEUTRAL child is what the rule is about, so this one lays workers.
    sim.world.get<Spawner>(queen).childConfigIndex = shipped().mobIndex("worker_ant");
    const Entity hitter = sim.world.create();
    sim.world.add<Transform>(hitter, Transform{kCentre + Vec2{150.0, 0.0}, 0.0, Realm::Overworld});
    sim.world.add<Health>(hitter, Health{100.0, 100.0, 0.0, 0.0});
    // Get the brood.
    // Callback time O(items), space O(items).
    const auto brood = [&] { return sim.world.get<Spawner>(queen).children; };

    // Nobody has touched her: the first worker is angry with no one.
    sim.tick({kCentre});
    CHECK_EQ(brood().size(), std::size_t(1));
    CHECK_EQ(sim.world.get<MobAi>(brood().front()).target, NULL_ENTITY);

    // Hit once, then left alone for the rest of an interval: a timer has no
    // hit of its own to answer, so the next worker answers the last one.
    sim.world.get<Bounty>(queen).credit(hitter, 50.0);
    for (int i = 0; i < 100 && brood().size() < 2; ++i) sim.tick({kCentre});
    CHECK_EQ(brood().size(), std::size_t(2));
    CHECK_EQ(sim.world.get<MobAi>(brood().back()).target, hitter);
}

// Check that a periodic nest holds its escort cap and expires them.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_periodic_nest_holds_its_escort_cap_and_expires_them) {
    Sim sim;
    const std::uint16_t queen = shipped().mobIndex("queen_ant");
    const PeriodicSpawnSpec& spec = shipped().mob(queen).periodicSpawn;
    CHECK(spec.present);
    CHECK(spec.maxAlive > 0);
    CHECK(spec.lifetimeMillis > 0);

    const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), queen,
                                             Rarity::Rare, kCentre, Realm::Overworld, 0.0, sim.rng);
    CHECK(sim.world.has<Spawner>(nest));
    const std::vector<Vec2> players{kCentre};

    // Long enough for many intervals; the cap must hold regardless.
    for (int i = 0; i < 1500; ++i) sim.tick(players);
    const int live = static_cast<int>(sim.world.get<Spawner>(nest).children.size());
    CHECK(live <= spec.maxAlive);
    CHECK(live > 0);

    // Escorts carry a lifetime, and it is this system that runs it down.
    Query<Pet> pets{sim.world};
    CHECK_EQ(pets.count(), std::size_t(0));
    Query<AmbientMob, Lifetime> timed{sim.world};
    CHECK(timed.count() > 0);
}

// Check that a dead nest stops producing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dead_nest_stops_producing) {
    Sim sim;
    const std::uint16_t queen = shipped().mobIndex("queen_ant");
    const Entity nest = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), queen,
                                             Rarity::Rare, kCentre, Realm::Overworld, 0.0, sim.rng);
    sim.world.add<Dead>(nest, Dead{NULL_ENTITY});

    const std::vector<Vec2> players{kCentre};
    const int before = sim.mobCount();
    for (int i = 0; i < 200; ++i) sim.tick(players);
    // The ambient roll keeps working, but the corpse spawned none of it: its
    // own escort list never grew.
    CHECK_EQ(sim.world.get<Spawner>(nest).children.size(), std::size_t(0));
    CHECK(sim.mobCount() >= before);
}

// ---------------------------------------------------------------------------
// Drop tables
// ---------------------------------------------------------------------------

// Check that the drop table links cleanly against the shipped content.
// Time O(n^3 + T), space O(bytes + S) (amortized).
TEST(the_drop_table_links_cleanly_against_the_shipped_content) {
    DropTables tables = shippedTables();
    // Every id in the table is one the content defines. A line that does not
    // resolve is a data bug, not something to discover at runtime.
    if (!tables.unresolved().empty()) {
        std::printf("    (unresolved: %s)\n", tables.unresolved().front().c_str());
    }
    CHECK(tables.unresolved().empty());

    // Every mob's rows are its authored lines, in the order they are written,
    // behind the Common egg the engine generates for every mob
    // that lays one -- even a mob with no authored table at all. Read off the
    // file rather than counted here, so the table can be rebalanced without
    // this test having to be told.
    const Json& authored = testsupport::shippedJson("mob_drops.json");
    CHECK(authored.size() > 0);
    for (std::uint16_t i = 0; i < shipped().mobCount(); ++i) {
        const MobConfig& mob = shipped().mob(i);
        // A `consumable` line is not a drop at all: mobs drop none.
        std::vector<Json> lines;
        std::vector<Json> bonusLines;
        for (const Json& line : authored[mob.id]["drops"].items()) {
            if (line["type"].asString() == "consumable") continue;
            // A bonus line is its own roll, held apart from the table.
            (line["bonus"].asBool(false) ? bonusLines : lines).push_back(line);
        }
        const std::vector<DropTables::Entry>& bonus = tables.bonusForMob(i);
        CHECK_EQ(bonus.size(), bonusLines.size());
        for (std::size_t k = 0; k < std::min(bonus.size(), bonusLines.size()); ++k) {
            CHECK(bonus[k].bonus);
            CHECK_EQ(bonus[k].petalIndex,
                     shipped().petalIndex(bonusLines[k]["itemType"].asString()));
        }
        const bool pet = mob.id.size() >= 4 && mob.id.compare(mob.id.size() - 4, 4, "_pet") == 0;
        const std::uint16_t egg = shipped().petalIndex(mob.id + "_egg");
        // A Common egg the author wrote down supplies the egg row itself.
        bool authoredEgg = false;
        for (const Json& line : lines) {
            if (line["itemType"].asString() == mob.id + "_egg" &&
                line["rarity"].asString() == "common") {
                authoredEgg = true;
            }
        }
        const bool generated = !mob.noEggDrop && !pet && egg != kInvalidIndex && !authoredEgg;
        const std::size_t first = generated ? 1 : 0;
        const std::vector<DropTables::Entry>& rows = tables.forMob(i);
        if (rows.size() != lines.size() + first) {
            std::printf("    (%s: %zu rows for %zu authored lines)\n", mob.id.c_str(), rows.size(),
                        lines.size());
            CHECK(false);
            continue;
        }
        if (generated) {
            CHECK_EQ(rows.front().petalIndex, egg);
            CHECK_EQ(rows.front().rarityOffset, rarityIndex(Rarity::Common));
            CHECK(rows.front().mobEgg);
            CHECK_NEAR(rows.front().probability, mobEggDropChance(mob), 1e-12);
        }
        for (std::size_t k = 0; k < lines.size(); ++k) {
            // A `random` or `elemental_stick` line names no petal of its own.
            const std::string item = lines[k]["itemType"].asString();
            const bool named = item != "random" && item != kElementalStickDropId;
            CHECK_EQ(rows[first + k].petalIndex, named ? shipped().petalIndex(item) : kNoPetal);
        }
    }
    // Only an index off the end has no table at all.
    CHECK(tables.forMob(kInvalidIndex).empty());
    CHECK(tables.guaranteedForMob(kInvalidIndex).empty());

    CHECK(tables.linkedTo(shipped()));
    tables.link(shipped());   // idempotent
    CHECK(tables.unresolved().empty());
}

TEST(mob_egg_chance_tracks_how_often_the_species_spawns) {
    MobConfig mob;
    CHECK_NEAR(mobEggDropChance(mob), 0.25, 1e-12);
    mob.spawnWeight = 0.1;
    CHECK_NEAR(mobEggDropChance(mob), 0.50, 1e-12);
    mob.groups = {{0, 0, 0.001}, {1, 0, 0.01}};
    CHECK_NEAR(mobEggDropChance(mob), 0.75, 1e-12);
    mob.minRarity = Rarity::Rare;
    CHECK(mobEggDropChance(mob) > 0.75);
    mob.replaceChance.fill(0.00001);
    CHECK_NEAR(mobEggDropChance(mob), 1.0, 1e-12);

    const DropTables tables = shippedTables();
    const auto chance = [&](const char* id) {
        for (const auto& row : tables.forMob(shipped().mobIndex(id)))
            if (row.mobEgg) return row.probability;
        CHECK(false);
        return 0.0;
    };
    CHECK(chance("ladybug") < chance("centipede"));
    CHECK(chance("centipede") < chance("shiny_ladybug"));
    CHECK(chance("shiny_ladybug") < chance("c++"));
    CHECK(chance("c++") < chance("square"));
}

TEST(mobs_roll_their_own_egg_once_per_kill_even_above_common) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(9284);
    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    loot.universalRecipients = [&](Entity) { return std::vector<Entity>{player}; };
    constexpr int kills = 1200;
    for (const char* id : {"ladybug", "shiny_ladybug"}) {
        const auto mob = shipped().mobIndex(id);
        const auto egg = shipped().petalIndex(std::string(id) + "_egg");
        const double chance = mobEggDropChance(shipped().mob(mob));
        for (const auto tier : {Rarity::Common, Rarity::Uncommon, Rarity::Rare, Rarity::Apex,
                                Rarity::Universal}) {
            const int copies = tier == Rarity::Universal ? kUniversalDropCopies
                               : tier == Rarity::Apex    ? kApexDropCopies
                                                         : 1;
            int hits = 0;
            for (int i = 0; i < kills; ++i) {
                const Entity corpse = makeCorpse(world, mob, tier, kCentre, player, {player});
                if (tier == Rarity::Universal) world.add<UniversalEvent>(corpse, UniversalEvent{corpse});
                loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
                commands.flush();
                int eggs = 0;
                for (const Entity drop : liveDrops(world)) {
                    if (world.get<DropItem>(drop).configIndex == egg) ++eggs;
                    world.destroy(drop);
                }
                CHECK(eggs == 0 || eggs == copies);
                if (eggs) ++hits;
                world.destroy(corpse);
                events.clear();
            }
            CHECK_NEAR(hits / double(kills), chance, 0.05);
        }
    }
}

// Check that the icosahedron uses the original garbage drop rules.
// Time O(items + drops + T), space O(S).
TEST(icosahedron_uses_the_original_garbage_drop_rules) {
    const auto tables = shippedTables();
    const auto mob = shipped().mobIndex("garbage");
    const auto petal = shipped().petalIndex("icosahedron");
    bool found = false;
    for (const auto& row : tables.forMob(mob)) {
        if (row.petalIndex != petal) continue;
        found = true;
        CHECK_NEAR(row.probability, 0.19, 1e-12);
    }
    CHECK(found);
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(1919);
    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    for (int tier = 1; tier < kLadderRarityCount; ++tier) {
        makeCorpse(world, mob, clampRarity(tier), kCentre, player, {player});
        loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
        commands.flush();
        bool dropped = false;
        for (const Entity drop : liveDrops(world)) {
            dropped = dropped || world.get<DropItem>(drop).configIndex == petal;
            world.destroy(drop);
        }
        CHECK(dropped);
    }
}

// Check that the three eggs drop florrs ant egg and the termite one an amulet.
// Time O(bytes + T), space O(bytes + S).
TEST(the_three_eggs_drop_florrs_ant_egg_and_the_termite_one_an_amulet) {
    // florr's own tables: its one Ant Egg petal (here the soldier ant egg) at
    // a quarter from every egg, and an amulet at 5% from the termite's. An
    // egg mob drops no egg of its own (noEggDrop), so these are the only rows.
    DropTables tables = shippedTables();
    const std::uint16_t antEgg = shipped().petalIndex("soldier_ant_egg");
    const std::uint16_t amulet = shipped().petalIndex("amulet");
    CHECK(antEgg != kInvalidIndex);
    CHECK(amulet != kInvalidIndex);
    for (const char* id : {"ant_egg", "fire_ant_egg", "termite_egg"}) {
        const std::uint16_t mob = shipped().mobIndex(id);
        CHECK(mob != kInvalidIndex);
        if (mob == kInvalidIndex) continue;
        CHECK(shipped().mob(mob).noEggDrop);
        const std::vector<DropTables::Entry>& rows = tables.forMob(mob);
        const bool termite = std::string(id) == "termite_egg";
        CHECK_EQ(rows.size(), std::size_t(termite ? 2 : 1));
        if (rows.empty()) continue;
        CHECK_EQ(rows[0].petalIndex, antEgg);
        CHECK_NEAR(rows[0].probability, 0.25, 1e-12);
        if (termite && rows.size() == 2) {
            CHECK_EQ(rows[1].petalIndex, amulet);
            CHECK_NEAR(rows[1].probability, 0.05, 1e-12);
        }
    }
}

// Check that the queen ant drops florrs basil.
// Time O(entries + T), space O(S).
TEST(the_queen_ant_drops_florrs_basil) {
    // florr's ant queen table gives basil at 30%. What a basil does at each
    // tier is config_tests' (on a basil of its own), and that a floor holds
    // on a drop is a_spider_never_drops_a_third_eye_below_legendary's.
    DropTables tables = shippedTables();
    const std::uint16_t basil = shipped().petalIndex("basil");
    const std::uint16_t queen = shipped().mobIndex("queen_ant");
    CHECK(basil != kInvalidIndex);
    CHECK(queen != kInvalidIndex);
    if (basil == kInvalidIndex || queen == kInvalidIndex) return;
    bool found = false;
    for (const DropTables::Entry& row : tables.forMob(queen)) {
        if (row.petalIndex != basil) continue;
        found = true;
        CHECK_NEAR(row.probability, 0.3, 1e-12);
    }
    CHECK(found);
}

TEST(bushes_can_drop_monstera_from_legendary_up) {
    const auto tables = shippedTables();
    const auto bush = shipped().mobIndex("bush");
    const auto monstera = shipped().petalIndex("monstera");
    CHECK(bush != kInvalidIndex && monstera != kInvalidIndex);
    if (bush == kInvalidIndex || monstera == kInvalidIndex) return;
    CHECK_EQ(shipped().petal(monstera).minRarity, Rarity::Legendary);
    for (Rarity tier : {Rarity::Epic, Rarity::Legendary, Rarity::Ultra}) {
        const auto& rows = tables.guaranteedForMob(bush, tier);
        const auto row = std::find_if(rows.begin(), rows.end(), [&](const auto& entry) {
            return entry.petalIndex == monstera;
        });
        CHECK_EQ(row != rows.end(), tier != Rarity::Epic);
        if (row != rows.end()) CHECK_NEAR(row->probability, 0.25, 1e-12);
    }
}

// Check that the tomb drops florrs totem.
// Time O(entries + T), space O(S).
TEST(the_tomb_drops_florrs_totem) {
    // florr's tomb table gives totem at 25% (beside an ankh this game lacks).
    // What a totem does at each tier is config_tests' (on a totem of its own).
    DropTables tables = shippedTables();
    const std::uint16_t totem = shipped().petalIndex("totem");
    const std::uint16_t tomb = shipped().mobIndex("tomb");
    CHECK(totem != kInvalidIndex);
    CHECK(tomb != kInvalidIndex);
    if (totem == kInvalidIndex || tomb == kInvalidIndex) return;
    bool found = false;
    for (const DropTables::Entry& row : tables.forMob(tomb)) {
        if (row.petalIndex != totem) continue;
        found = true;
        CHECK_NEAR(row.probability, 0.25, 1e-12);
    }
    CHECK(found);
}

// Check that the merged view holds one row per drop type.
// Time O(entries + bytes + T), space O(bytes + S).
TEST(the_merged_view_holds_one_row_per_drop_type) {
    // What every mob above common drops from: the same table with one row per
    // drop TYPE. A petal written on two lines -- common 0.5 and uncommon 0.1,
    // the shape the shipped ladybug's rose had once -- is one drop, and a rare
    // ladybug leaves one rose, not two. The table is this test's own, so the
    // numbers are chosen ones rather than whatever the shipped table says
    // this week.
    const std::string path = testsupport::tempDir("flix_spawning_tests") + "/merged_drops.json";
    CHECK(testsupport::writeText(path, R"({
        "ladybug": {"drops": [
            {"type": "petal", "itemType": "rose", "rarity": "common", "probability": 0.5},
            {"type": "petal", "itemType": "rose", "rarity": "uncommon", "probability": 0.1},
            {"type": "petal", "itemType": "light", "rarity": "common", "probability": 0.5}]},
        "bee": {"drops": [
            {"type": "petal", "itemType": "stinger", "rarity": "common", "probability": 0.3},
            {"type": "petal", "itemType": "pollen", "rarity": "common", "probability": 0.8}]}
    })"));
    DropTables tables;
    std::string error;
    CHECK(tables.load(shipped(), path, error));
    if (!error.empty()) std::printf("    (%s)\n", error.c_str());

    // Three authored lines behind the generated egg; one row a type merged.
    const std::uint16_t ladybug = shipped().mobIndex("ladybug");
    CHECK_EQ(tables.forMob(ladybug).size(), std::size_t(4));
    CHECK_EQ(tables.guaranteedForMob(ladybug).size(), std::size_t(3));
    const std::uint16_t rose = shipped().petalIndex("rose");
    int roseRows = 0;
    double roseProbability = 0.0;
    for (const DropTables::Entry& row : tables.guaranteedForMob(ladybug)) {
        if (row.petalIndex != rose) continue;
        ++roseRows;
        roseProbability = row.probability;
    }
    CHECK_EQ(roseRows, 1);
    // Either authored line firing: 1 - 0.5*0.9.
    CHECK(std::abs(roseProbability - 0.55) < 1e-9);
    // A mob whose rows name different items is untouched by the merge.
    const std::uint16_t bee = shipped().mobIndex("bee");
    CHECK_EQ(tables.forMob(bee).size(), std::size_t(3));
    CHECK_EQ(tables.guaranteedForMob(bee).size(), std::size_t(3));
}

// Check that mobs drop no consumables.
// Time O(bytes + T), space O(bytes + S).
TEST(mobs_drop_no_consumables) {
    // A `consumable` row is skipped at load: the mob's table is its petal rows
    // alone, so no kill can roll one.
    const std::string path = testsupport::tempDir("flix_spawning_tests") + "/consumable_drops.json";
    CHECK(testsupport::writeText(path, R"({
        "bee": {"drops": [
            {"type": "consumable", "itemType": "speed_boost", "rarity": "common", "probability": 0.4},
            {"type": "petal", "itemType": "stinger", "rarity": "common", "probability": 0.3},
            {"type": "consumable", "itemType": "shield", "rarity": "epic", "probability": 0.1}]}
    })"));
    DropTables tables;
    std::string error;
    CHECK(tables.load(shipped(), path, error));
    if (!error.empty()) std::printf("    (%s)\n", error.c_str());
    CHECK(tables.unresolved().empty());

    // The one petal line behind the generated egg.
    const std::uint16_t bee = shipped().mobIndex("bee");
    const std::vector<DropTables::Entry>& rows = tables.forMob(bee);
    CHECK_EQ(rows.size(), std::size_t(2));
    if (rows.size() != 2) return;
    CHECK(rows[1].kind == DropTables::Kind::Petal);
    CHECK_EQ(rows[1].petalIndex, shipped().petalIndex("stinger"));
    CHECK_EQ(tables.guaranteedForMob(bee).size(), std::size_t(2));
}

// Check that drop rarity uses authored rows for common and uncommon mobs.
// Time O(1), space O(1).
TEST(drop_rarity_uses_authored_rows_for_common_and_uncommon_mobs) {
    // Neither tier has a weighted draw to reproduce, so every row they hand
    // out is graded, and graded means the authored rarity plus the mutually
    // exclusive upgrade/downgrade roll around it.
    Rng rng(31337);
    for (int i = 0; i < 40000; ++i) {
        const Rarity r = LootSystem::rollDropRarity(Rarity::Rare, Rarity::Common, rng);
        const int delta = rarityIndex(r) - rarityIndex(Rarity::Rare);
        CHECK(delta >= -1 && delta <= 1);
        const Rarity uncommon = LootSystem::rollDropRarity(Rarity::Common, Rarity::Uncommon, rng);
        CHECK(rarityIndex(uncommon) >= rarityIndex(Rarity::Common));
        CHECK(rarityIndex(uncommon) <= rarityIndex(Rarity::Uncommon));
    }
}

// Check that drop rarity applies mob floors and the apex item cap.
// Time O(1), space O(1).
TEST(drop_rarity_applies_mob_floors_and_the_apex_item_cap) {
    Rng rng(5);
    for (int i = 0; i < 2000; ++i) {
        const Rarity rare = LootSystem::rollDropRarity(Rarity::Common, Rarity::Rare, rng);
        CHECK(rarityIndex(rare) >= rarityIndex(Rarity::Uncommon));
        CHECK(rarityIndex(rare) <= rarityIndex(Rarity::Rare));

        // An apex grades off its own table: ultra, super or eternal, never
        // anything below ultra and never an apex petal.
        const Rarity apex = LootSystem::rollDropRarity(Rarity::Apex, Rarity::Apex, rng);
        CHECK(rarityIndex(apex) >= rarityIndex(Rarity::Ultra));
        CHECK(rarityIndex(apex) <= rarityIndex(Rarity::Eternal));
    }
}

// Check that an apex grades thirty percent eternal and twenty percent ultra.
// Time O(1), space O(1).
TEST(an_apex_grades_thirty_percent_eternal_and_twenty_percent_ultra) {
    // Of an apex's graded drops 30% come out eternal and a fifth ultra; the
    // rest are super.
    Rng rng(909);
    constexpr int kRuns = 200000;
    std::array<int, kRarityCount> counts{};
    for (int i = 0; i < kRuns; ++i) {
        ++counts[static_cast<std::size_t>(
            rarityIndex(LootSystem::rollDropRarity(Rarity::Common, Rarity::Apex, rng)))];
    }
    // Get the share.
    // Callback time O(1), space O(1).
    const auto share = [&](Rarity r) {
        return counts[static_cast<std::size_t>(rarityIndex(r))] / double(kRuns);
    };
    CHECK_NEAR(share(Rarity::Eternal), kApexEternalDropChance, 0.005);
    CHECK_NEAR(share(Rarity::Ultra), kApexUltraDropChance, 0.005);
    CHECK_NEAR(share(Rarity::Super), 1.0 - kApexEternalDropChance - kApexUltraDropChance, 0.005);
    CHECK_NEAR(kApexEternalDropChance, 0.30, 1e-12);
    CHECK_NEAR(kApexUltraDropChance, 0.20, 1e-12);
}

// Check that an apex copy never quotes less eternal than an eternal mob.
// Time O(1), space O(1).
TEST(an_apex_copy_never_quotes_less_eternal_than_an_eternal_mob) {
    // The gallery quotes one copy of an apex's graded drop beside an eternal
    // mob's one graded drop; the apex's eternal share must not be the lower.
    Rng rng(4242);
    constexpr int kRuns = 200000;
    int eternal = 0;
    for (int i = 0; i < kRuns; ++i) {
        if (LootSystem::rollDropRarity(Rarity::Common, Rarity::Eternal, rng) == Rarity::Eternal) ++eternal;
    }
    CHECK(kApexEternalDropChance >= eternal / double(kRuns));
}

// Check that crafting past ultra loses a tenth of a point a tier.
// Time O(1), space O(1).
TEST(crafting_past_ultra_loses_a_tenth_of_a_point_a_tier) {
    // Halving up to ultra -> super's 1%, then 0.9% for super -> eternal and
    // 0.5% for eternal -> apex.
    CHECK_NEAR(craftSuccessChance(Rarity::Common), 0.64, 1e-12);
    CHECK_NEAR(craftSuccessChance(Rarity::Mythic), 0.02, 1e-12);
    CHECK_NEAR(craftSuccessChance(Rarity::Ultra), 0.01, 1e-12);
    CHECK_NEAR(craftSuccessChance(Rarity::Super), 0.009, 1e-12);
    CHECK_NEAR(craftSuccessChance(Rarity::Eternal), 0.005, 1e-12);
    // The drop rolls keep the halving ladder: retuning the forge does not
    // move a single drop rate.
    CHECK_NEAR(dropLadderChance(Rarity::Super), 0.005, 1e-12);
    CHECK_NEAR(dropLadderChance(Rarity::Eternal), 0.0025, 1e-12);
}

// Check that an apex hits three times an eternal and lasts eighty times as long.
// Time O(1), space O(1).
TEST(an_apex_hits_three_times_an_eternal_and_lasts_eighty_times_as_long) {
    CHECK_NEAR(kMobHealthScale[rarityIndex(Rarity::Apex)], 8e8, 1e-3);
    // 3x eternal, like every other step (2026-12-13; it was 50x).
    CHECK_NEAR(kMobDamageScale[rarityIndex(Rarity::Apex)], 6561.0 * 3.0, 1e-6);
    // Eternal is untouched.
    CHECK_NEAR(kMobHealthScale[rarityIndex(Rarity::Eternal)], 1e7, 1e-6);
    CHECK_NEAR(kMobDamageScale[rarityIndex(Rarity::Eternal)], 6561.0, 1e-9);
}

// Check that a super mob leaves more ultras and fewer mythics.
// Time O(1), space O(1).
TEST(a_super_mob_leaves_more_ultras_and_fewer_mythics) {
    // 90% of graded drops start at ultra; half of those climb to super and the
    // rest never slip. The other 10% start at the authored common row and are
    // floored at ultra. So: 45% super, 55% ultra, no mythic.
    Rng rng(7272);
    constexpr int kRuns = 200000;
    int mythic = 0, ultra = 0, super = 0;
    for (int i = 0; i < kRuns; ++i) {
        const Rarity r = LootSystem::rollDropRarity(Rarity::Common, Rarity::Super, rng);
        if (r == Rarity::Mythic) ++mythic;
        if (r == Rarity::Ultra) ++ultra;
        if (r == Rarity::Super) ++super;
    }
    CHECK_NEAR(super / double(kRuns), 0.45, 0.01);
    CHECK_NEAR(ultra / double(kRuns), 0.55, 0.01);
    CHECK_EQ(mythic, 0);
    CHECK_NEAR(dropDowngradeMultiplier(Rarity::Super), 0.0, 1e-12);
    CHECK_NEAR(dropDowngradeMultiplier(Rarity::Ultra), 1.0, 1e-12);
}

// Check that an ultra mob still leaves mythics.
// Time O(1), space O(1).
TEST(an_ultra_mob_still_leaves_mythics) {
    // The upgrade is capped (kMaxDropUpgradeChance) so the tier under a mob
    // always drops too: 90% of graded drops start at mythic, 25% of those stay
    // there, and 80% of what stays dodges the downgrade -- about 18%.
    Rng rng(5150);
    constexpr int kRuns = 200000;
    int mythic = 0;
    for (int i = 0; i < kRuns; ++i) {
        if (LootSystem::rollDropRarity(Rarity::Common, Rarity::Ultra, rng) == Rarity::Mythic) {
            ++mythic;
        }
    }
    CHECK_NEAR(mythic / double(kRuns), 0.9 * 0.25 * 0.8, 0.01);
}

// Check that a mob leaves its own rarity at the pre guaranteed drop rate.
// Time O(1), space O(1).
TEST(a_mob_leaves_its_own_rarity_at_the_pre_guaranteed_drop_rate) {
    // The whole point of the split. Guaranteed drops multiplied what a kill
    // pays out; grading exactly one row keeps the rate that decides how fast
    // anyone climbs the ladder at what it was before they existed. The
    // figures are 90% * the upgrade chance one tier under the mob, times the
    // mob's upgrade multiplier (5x rare..legendary, 51x mythic, 112.5x ultra,
    // 150x super, 180x eternal) -- written out rather than recomputed, so a
    // change
    // to either half of the pipeline has to come and edit this list on
    // purpose.
    struct Case { Rarity mob; double ownTier; };
    const Case cases[] = {
        {Rarity::Rare, 0.480},        {Rarity::Epic, 0.240},
        {Rarity::Legendary, 0.120},   {Rarity::Mythic, 0.612},
        {Rarity::Ultra, 0.675},       {Rarity::Super, 0.450},
        {Rarity::Eternal, 0.270},
    };

    Rng rng(4242);
    constexpr int kRuns = 400000;
    for (const Case& c : cases) {
        int own = 0;
        for (int i = 0; i < kRuns; ++i) {
            if (LootSystem::rollDropRarity(Rarity::Common, c.mob, rng) == c.mob) ++own;
        }
        CHECK_NEAR(own / double(kRuns), c.ownTier, std::max(0.0005, c.ownTier * 0.05));
    }

    // Apex is the one tier that cannot leave its own rarity at all.
    int apex = 0;
    for (int i = 0; i < kRuns; ++i) {
        if (LootSystem::rollDropRarity(Rarity::Common, Rarity::Apex, rng) == Rarity::Apex) ++apex;
    }
    CHECK_EQ(apex, 0);
}

// Check that an uncommon mob upgrades its common rows at twice the base chance.
// Time O(1), space O(1).
TEST(an_uncommon_mob_upgrades_its_common_rows_at_twice_the_base_chance) {
    // 2x the common upgrade chance (0.64 / 3), not the 5x the tiers above
    // get: 5x would be over 100% and turn every drop uncommon.
    Rng rng(2026);
    constexpr int kRuns = 400000;
    int uncommon = 0;
    for (int i = 0; i < kRuns; ++i) {
        if (LootSystem::rollDropRarity(Rarity::Common, Rarity::Uncommon, rng) == Rarity::Uncommon) {
            ++uncommon;
        }
    }
    CHECK_NEAR(uncommon / double(kRuns), 0.64 / 3.0 * 2.0, 0.005);
}

// Check that chaff is flat two tiers below the mob.
// Time O(1), space O(1).
TEST(chaff_is_flat_two_tiers_below_the_mob) {
    // Not rolled and not floored: the rows a mob hands out on top of its one
    // graded drop are the bottom of its band, every time. Running them
    // through finishDropRarity instead would let a rare mob's floor lift
    // them all back to uncommon, which is exactly the inflation the graded
    // row exists to hold back.
    Rng rng(99);
    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        const Rarity mob = clampRarity(tier);
        if (mob == Rarity::Super) continue;
        CHECK_EQ(rarityIndex(LootSystem::chaffDropRarity(mob, rng)), std::max(0, tier - 2));
    }
    // A super's is an ultra 60% of the time and a mythic otherwise.
    constexpr int kRuns = 100000;
    int ultra = 0;
    for (int i = 0; i < kRuns; ++i) {
        const Rarity r = LootSystem::chaffDropRarity(Rarity::Super, rng);
        CHECK(r == Rarity::Ultra || r == Rarity::Mythic);
        if (r == Rarity::Ultra) ++ultra;
    }
    CHECK_NEAR(ultra / double(kRuns), 0.6, 0.01);
}

// Check that a kill above unusual grades exactly one of its rows.
// Time O(drops + T), space O(S).
TEST(a_kill_above_unusual_grades_exactly_one_of_its_rows) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(808);

    // A RARE ladybug separates the two cleanly: its graded drop floors at
    // uncommon and its chaff is common, so counting the non-common items
    // counts the graded ones. Exactly one is graded whether the egg drops or not.
    const std::uint16_t ladybug = shipped().mobIndex("ladybug");
    const auto egg = shipped().petalIndex("ladybug_egg");
    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    const int rows = static_cast<int>(shippedTables().guaranteedForMob(ladybug).size());
    // More than one, or there is nothing for the one graded row to stand out
    // from.
    CHECK(rows > 1);

    for (int i = 0; i < 400; ++i) {
        makeCorpse(world, ladybug, Rarity::Rare, kCentre, player, {player});
        loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
        commands.flush();

        int graded = 0;
        int regular = 0;
        for (const Entity drop : liveDrops(world)) {
            if (world.get<DropItem>(drop).configIndex != egg) ++regular;
            if (world.get<DropItem>(drop).rarity != Rarity::Common) ++graded;
            world.destroy(drop);
        }
        CHECK_EQ(regular, rows - 1);
        CHECK_EQ(graded, 1);
    }
}

/// The third eye comes at legendary and up (its minRarity): a spider whose
/// roll lands it lower drops none -- not one lifted to legendary -- and one
/// rare enough to roll legendary drops it there.
/// Check that a spider never drops a third eye below legendary.
/// Time O(drops + bytes + T), space O(bytes + S).
TEST(a_spider_never_drops_a_third_eye_below_legendary) {
    // On content of its own: a third eye floored at legendary, on a spider's
    // table as it was balanced. Which shipped petals have a floor, and where,
    // is the author's to change; that a floor holds is the loot system's.
    ContentRegistry content;
    std::string error;
    CHECK(test::loadFixtureContent(content, testsupport::tempDir("flix_floor_drop_tests"), R"({
        "spider": {"name":"Spider","health":60,"damage":15,"size":0.8333,"speed":0.95}
    })",
                                   R"({
        "third_eye": {"name":"Third Eye","damage":0,"size":1,"cooldown":1,"count":0,
                      "noPhysics":true,"minRarity":"legendary"},
        "faster":    {"name":"Faster","damage":10,"health":10,"size":1,"cooldown":1000,"count":1},
        "web":       {"name":"Web","damage":5,"health":10,"size":1.2,"cooldown":3000,"count":1}
    })",
                                   error));
    const std::string path = testsupport::tempDir("flix_floor_drop_tests") + "/mob_drops.json";
    CHECK(testsupport::writeText(path, R"({
        "spider": {"guaranteed": true, "drops": [
            {"type": "petal", "itemType": "third_eye", "rarity": "common", "probability": 0.05},
            {"type": "petal", "itemType": "faster", "rarity": "common", "probability": 0.5},
            {"type": "petal", "itemType": "web", "rarity": "common", "probability": 0.37}]}
    })"));
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    LootSystem loot;
    CHECK(loot.loadTables(content, path, error));
    EventQueue events;
    Rng rng(4242);

    const std::uint16_t spider = content.mobIndex("spider");
    const std::uint16_t thirdEye = content.petalIndex("third_eye");
    CHECK(spider != kInvalidIndex);
    CHECK(thirdEye != kInvalidIndex);
    CHECK(content.petal(thirdEye).minRarity == Rarity::Legendary);
    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});

    int legendaryOrBetter = 0;
    for (int tier = 0; tier <= rarityIndex(Rarity::Ultra); ++tier) {
        for (int i = 0; i < 200; ++i) {
            makeCorpse(world, spider, clampRarity(tier), kCentre, player, {player});
            loot.run(world, grid, content, rng, 0.0, net::kTickSeconds, commands, events);
            commands.flush();
            for (const Entity drop : liveDrops(world)) {
                const DropItem& item = world.get<DropItem>(drop);
                if (item.configIndex == thirdEye) {
                    CHECK(rarityIndex(item.rarity) >= rarityIndex(Rarity::Legendary));
                    ++legendaryOrBetter;
                }
                world.destroy(drop);
            }
        }
    }
    // An ultra spider's chaff alone is legendary, so they do still come.
    CHECK(legendaryOrBetter > 0);
}

// Check that which row is graded is drawn by probability.
// Time O(n log n + T), space O(S).
TEST(which_row_is_graded_is_drawn_by_probability) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(909);

    // An egg that drops has its original weight of one. On a miss the
    // regular rows split the full draw between them.
    const std::uint16_t ladybug = shipped().mobIndex("ladybug");
    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    const DropTables tables = shippedTables();
    const std::vector<DropTables::Entry>& rows = tables.guaranteedForMob(ladybug);
    double weight = 0.0;
    double eggChance = 0.0;
    for (const DropTables::Entry& row : rows) {
        // One petal a row, each a different one: that is what the merge made.
        CHECK(row.kind == DropTables::Kind::Petal && row.petalIndex != kNoPetal);
        if (row.mobEgg) eggChance = row.probability;
        else weight += row.probability;
    }
    CHECK(rows.size() > 1);
    CHECK(weight > 0.0);

    constexpr int kKills = 8000;
    std::map<std::uint16_t, int> graded;
    for (int i = 0; i < kKills; ++i) {
        makeCorpse(world, ladybug, Rarity::Rare, kCentre, player, {player});
        loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
        commands.flush();
        for (const Entity drop : liveDrops(world)) {
            const DropItem& item = world.get<DropItem>(drop);
            if (item.rarity != Rarity::Common) ++graded[item.configIndex];
            world.destroy(drop);
        }
    }

    for (const DropTables::Entry& row : rows) {
        const double withEgg = (row.mobEgg ? 1.0 : row.probability) / (weight + 1.0);
        const double withoutEgg = row.mobEgg ? 0.0 : row.probability / weight;
        CHECK_NEAR(graded[row.petalIndex] / double(kKills),
                   eggChance * withEgg + (1.0 - eggChance) * withoutEgg, 0.02);
    }
}

// ---------------------------------------------------------------------------
// Loot: drops, eligibility, pickup, expiry
// ---------------------------------------------------------------------------

// Check that a squadmate between lives still gets their share.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_squadmate_between_lives_still_gets_their_share) {
    // The bug report: two squadmates kill an apex, one of them died to it and
    // is on the title screen (or loading back in) when it falls. That member
    // used to be dropped from the squad -- the survivor was paid alone, and
    // the fallen member's own drops went to a body nobody could claim them
    // as. Now they are filed by their last body and paid by their connection,
    // so the body they come back in can see and pick the drops up. A member
    // who was away before the fight and never hit the mob is still not paid.
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(4343);

    const std::uint16_t starfish = shipped().mobIndex("starfish");
    const Entity fighter = makePlayer(world, kCentre + Vec2{5000, 0});
    const Entity fallen = makePlayer(world, kCentre + Vec2{5000, 0});
    const Entity idle = makePlayer(world, kCentre + Vec2{5000, 0});
    constexpr net::ConnectionId kFallen = 2;
    constexpr net::ConnectionId kIdle = 3;

    // Both bodies are gone by the time the mob dies.
    const Entity corpse =
        makeCorpse(world, starfish, Rarity::Uncommon, kCentre, fighter, {fighter, fallen});
    (void)corpse;
    world.destroy(fallen);
    world.destroy(idle);

    SquadEntityIndex squads;
    squads.group[fighter] = 0;
    squads.group[fallen] = 0;
    squads.group[idle] = 0;
    squads.groups.push_back(
        {SquadBody{fighter, 1}, SquadBody{fallen, kFallen, true}, SquadBody{idle, kIdle, true}});
    loot.squads = &squads;
    // Find the owner of a removed body.
    // Callback time O(1), space O(1).
    loot.ownerOfGoneBody = [&](Entity body) -> net::ConnectionId {
        if (body == fallen) return kFallen;
        if (body == idle) return kIdle;
        return 0;
    };

    loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    const std::vector<Entity> drops = liveDrops(world);
    CHECK(!drops.empty());
    if (drops.empty()) return;
    // Claimed by CONNECTION: the body they come back in is a new entity.
    const Entity newBody = world.create();
    // Check the paid connection.
    // Callback time O(drops * claims), space O(1).
    const auto paidConnection = [&](net::ConnectionId connection) {
        for (const Entity drop : drops) {
            if (claimed(world.get<DropItem>(drop).eligible, newBody, connection)) return true;
        }
        return false;
    };
    CHECK(paidConnection(kFallen));
    CHECK(!paidConnection(kIdle));
}

// Check that a squads drops are reserved for every member.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_squads_drops_are_reserved_for_every_member) {
    // What a party is FOR. One member kills a starfish; every member of the
    // squad is paid, including the one who never touched it. Each paid
    // flower rolls the table, and picks up whatever its roll came out as.
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(4242);

    const std::uint16_t starfish = shipped().mobIndex("starfish");
    const Entity fighter = makePlayer(world, kCentre + Vec2{5000, 0});
    const Entity passenger = makePlayer(world, kCentre + Vec2{5000, 0});
    const Entity stranger = makePlayer(world, kCentre + Vec2{5000, 0});

    SquadEntityIndex squads;
    squads.group[fighter] = 0;
    squads.group[passenger] = 0;
    squads.groups.push_back({SquadBody{fighter, 1}, SquadBody{passenger, 2}});
    loot.squads = &squads;

    // Only the fighter is in the tally; the stranger hit it too, so the
    // corpse has somebody outside the squad to rank against.
    makeCorpse(world, starfish, Rarity::Uncommon, kCentre, fighter, {fighter, stranger});
    loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    const std::vector<Entity> drops = liveDrops(world);
    CHECK(!drops.empty());
    if (drops.empty()) return;
    // Check whether the reward was paid.
    // Callback time O(drops * claims), space O(1).
    const auto paid = [&](Entity who) {
        for (const Entity drop : drops) {
            if (claimed(world.get<DropItem>(drop).eligible, who, 0)) return true;
        }
        return false;
    };
    CHECK(paid(fighter));
    CHECK(paid(passenger));   // the whole point: a squad shares
    CHECK(paid(stranger));    // and it does not take anyone else's slot
}

// Check that each paid flower rolls the table on its own.
// Time O(drops + items log items + T), space O(drops + log items + S) (amortized).
TEST(each_paid_flower_rolls_the_table_on_its_own) {
    // Two flowers share forty kills. Each is paid every time, but from a roll
    // of its own: what they walk away with is NOT one list handed to both.
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(77);

    const std::uint16_t starfish = shipped().mobIndex("starfish");
    const Entity first = makePlayer(world, kCentre + Vec2{5000, 0});
    const Entity second = makePlayer(world, kCentre + Vec2{-5000, 0});
    for (int i = 0; i < 40; ++i) {
        makeCorpse(world, starfish, Rarity::Rare, kCentre, first, {first, second});
    }
    loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    std::vector<std::pair<std::uint16_t, int>> firstGot;
    std::vector<std::pair<std::uint16_t, int>> secondGot;
    for (const Entity drop : liveDrops(world)) {
        const DropItem& item = world.get<DropItem>(drop);
        const std::pair<std::uint16_t, int> got{item.configIndex, rarityIndex(item.rarity)};
        if (claimed(item.eligible, first, 0)) firstGot.push_back(got);
        if (claimed(item.eligible, second, 0)) secondGot.push_back(got);
    }
    CHECK(!firstGot.empty());
    CHECK(!secondGot.empty());
    std::sort(firstGot.begin(), firstGot.end());
    std::sort(secondGot.begin(), secondGot.end());
    CHECK(firstGot != secondGot);
}

// Check that a crowded kill shares the drops its rolls agree on.
// Time O(bytes + T), space O(S).
TEST(a_crowded_kill_shares_the_drops_its_rolls_agree_on) {
    // Twenty-five flowers paid for one kill each roll the table, but rolls
    // that came out the same are ONE drop on the ground: the server carries a
    // handful more drops than a solo kill would, not twenty-five times as
    // many.
    // Look up the ground.
    // Callback time O(flowers + entities * drops + T), space O(flowers + S) (amortized).
    const auto groundAfter = [](int flowers, Rarity mobRarity, int& claims) {
        World world;
        CommandBuffer commands{world};
        SpatialGrid grid;
        ShippedLoot loot;
        EventQueue events;
        Rng rng(2026);
        std::vector<Entity> paid;
        for (int i = 0; i < flowers; ++i) {
            paid.push_back(makePlayer(world, kCentre + Vec2{5000.0 + i, 0}));
        }
        makeCorpse(world, shipped().mobIndex("starfish"), mobRarity, kCentre, paid.front(), paid);
        loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
        commands.flush();
        const std::vector<Entity> drops = liveDrops(world);
        claims = 0;
        // A crowd can roll eggs that the solo player missed. Even so, each
        // distinct item and rarity occupies at most one batch on the ground.
        const int copies = mobRarity == Rarity::Apex ? kApexDropCopies : 1;
        const auto egg = shipped().petalIndex("starfish_egg");
        int eggClaims = 0;
        std::map<std::pair<std::uint16_t, Rarity>, int> counts;
        for (const Entity drop : drops) {
            const auto& item = world.get<DropItem>(drop);
            const int count = static_cast<int>(item.eligible.size());
            claims += count;
            if (item.configIndex == egg) eggClaims += count;
            CHECK(++counts[std::make_pair(item.configIndex, item.rarity)] <= copies);
        }
        if (flowers > 1) CHECK(eggClaims > 0 && eggClaims < flowers * copies);
        // Every flower was paid something.
        for (const Entity flower : paid) {
            bool any = false;
            for (const Entity drop : drops) {
                any = any || claimed(world.get<DropItem>(drop).eligible, flower, 0);
            }
            CHECK(any);
        }
        return static_cast<int>(drops.size());
    };
    for (const Rarity rarity : {Rarity::Eternal, Rarity::Apex}) {
        int soloClaims = 0;
        int crowdClaims = 0;
        const int solo = groundAfter(1, rarity, soloClaims);
        const int crowd = groundAfter(25, rarity, crowdClaims);
        std::printf("[loot] %s: solo %d drops, 25 flowers %d drops for %d claims\n",
                    rarityName(rarity), solo, crowd, crowdClaims);
        CHECK(solo > 0);
        CHECK(crowdClaims >= 25 * solo / 2);
        CHECK(crowd * 4 <= crowdClaims);
    }
}

// Check that apex magician elemental sticks grade at three percent eternal per copy.
// Time O(items + drops + T), space O(S).
TEST(apex_magician_elemental_sticks_grade_at_three_percent_eternal_per_copy) {
    const auto& data = shipped();
    const auto magician = data.mobIndex("magician");
    ShippedLoot loot;
    const auto& table = loot.dropTables().guaranteedForMob(magician);
    double totalWeight = 0.0;
    double stickWeight = 0.0;
    for (const auto& row : table) {
        totalWeight += row.probability;
        if (row.kind == DropTables::Kind::ElementalStick) stickWeight += row.probability;
    }
    CHECK(totalWeight > 0.0);
    CHECK_NEAR(stickWeight / totalWeight * kApexEternalDropChance, 0.03, 1e-12);
    CHECK_EQ(loot.dropTables().elementalSticks().size(), std::size_t{6});

    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    EventQueue events;
    Rng rng(3814);
    const Entity player = makePlayer(world, kCentre + Vec2{5000.0, 0});
    std::vector<int> byStick(data.petalCount(), 0);
    constexpr int kills = 5000;
    int eternalCopies = 0;
    for (int i = 0; i < kills; ++i) {
        const Entity corpse = makeCorpse(world, magician, Rarity::Apex, kCentre, player, {player});
        loot.run(world, grid, data, rng, 1000.0, net::kTickSeconds, commands, events);
        commands.flush();
        int stickCopies = 0;
        for (Entity drop : liveDrops(world)) {
            const auto& item = world.get<DropItem>(drop);
            if (petalIsElementalStick(data.petal(item.configIndex))) {
                ++byStick[item.configIndex];
                ++stickCopies;
                if (item.rarity == Rarity::Eternal) ++eternalCopies;
            }
            world.destroy(drop);
        }
        CHECK_EQ(stickCopies, 10);
        world.destroy(corpse);
        events.clear();
    }
    CHECK_NEAR(static_cast<double>(eternalCopies) / (10 * kills), 0.03, 0.005);
    for (auto stick : loot.dropTables().elementalSticks()) CHECK(byStick[stick] > 0);
}

TEST(every_sixth_apex_across_players_drops_a_dungeon_key_for_one_random_looter) {
    const auto& data = shipped();
    const auto key = data.petalIndex(kDungeonKeyPetalId);
    CHECK(key != kInvalidIndex);
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(637);
    const Entity earlier = makePlayer(world, kCentre + Vec2{4999, 0});
    const Entity first = makePlayer(world, kCentre + Vec2{5000, 0});
    const Entity second = makePlayer(world, kCentre + Vec2{5001, 0});
    const Entity otherHalf = makePlayer(world, kCentre + Vec2{5002, 0});
    const Entity bot = makePlayer(world, kCentre + Vec2{5003, 0});
    world.add<PlayerAccount>(earlier, PlayerAccount{"old", "Old", 40, false, "old"});
    world.add<PlayerAccount>(first, PlayerAccount{"one", "One", 41, false, "one"});
    world.add<PlayerAccount>(otherHalf, PlayerAccount{"one", "One", 41, false, "one"});
    world.add<PlayerAccount>(second, PlayerAccount{"two", "Two", 42, false, "two"});
    world.add<PlayerAccount>(bot, PlayerAccount{});
    loot.universalRecipients = [&](Entity) { return std::vector<Entity>{first, second}; };

    int firstWins = 0;
    const auto kill = [&](const char* id, Rarity tier, const std::vector<Entity>& players) {
        const Entity corpse = makeCorpse(world, data.mobIndex(id), tier, kCentre, players.front(),
                                         players);
        if (tier == Rarity::Universal) world.add<UniversalEvent>(corpse, UniversalEvent{corpse});
        loot.run(world, grid, data, rng, 0.0, net::kTickSeconds, commands, events);
        commands.flush();
        int keys = 0;
        for (const Entity drop : liveDrops(world)) {
            const auto& item = world.get<DropItem>(drop);
            if (item.configIndex == key) {
                ++keys;
                CHECK(item.fromBoss);
                CHECK_EQ(item.eligible.size(), std::size_t{1});
                const bool won = LootSystem::mayPickUp(item, first, 41);
                CHECK_EQ(LootSystem::mayPickUp(item, otherHalf, 41), won);
                CHECK_EQ(LootSystem::mayPickUp(item, second, 42), !won);
                CHECK(!LootSystem::mayPickUp(item, earlier, 40));
                CHECK(!LootSystem::mayPickUp(item, bot, 0));
                if (won) ++firstWins;
                CHECK(item.rarity == Rarity::Apex);
            }
            world.destroy(drop);
        }
        return keys;
    };

    // Garbage and Glitch can both trigger the sixth-kill reward. The sixth
    // fight has entirely different looters from the first five.
    constexpr std::array<const char*, 3> sixth = {"garbage", "glitch", "ladybug"};
    constexpr int cycles = 256;
    for (int cycle = 0; cycle < cycles; ++cycle) {
        for (const char* mob : {"bee", "garbage", "starfish", "glitch", "bee"})
            CHECK_EQ(kill(mob, Rarity::Apex, {earlier}), 0);
        if (cycle == 0) {
            CHECK_EQ(kill("bee", Rarity::Eternal, {earlier}), 0);
            CHECK_EQ(kill("bee", Rarity::Universal, {earlier}), 0);
            makeCorpse(world, data.mobIndex("bee"), Rarity::Apex, kCentre, NULL_ENTITY, {});
        }
        CHECK_EQ(kill(sixth[cycle % sixth.size()], Rarity::Apex, {first, otherHalf, second, bot}), 1);
    }
    // Two players, even though one has two bodies contributing damage.
    CHECK_NEAR(double(firstWins) / cycles, 0.5, 0.10);
}

// Check that each flower paid for an apex rolls the universal crown on its own.
// Time O(bytes + T), space O(bytes + S) (amortized).
TEST(each_flower_paid_for_an_apex_rolls_the_universal_crown_on_its_own) {
    // Ordinary mobs roll a tenth of a percent per looter, only off an apex.
    // Universal events have their own crown rate and eligibility path.
    CHECK_NEAR(kApexUniversalCrownChance, 0.001, 1e-12);
    const std::uint16_t crown = shipped().petalIndex(kChampionCrownPetalId);
    CHECK(crown < shipped().petalCount());

    // The crowns `flowers` paid for one kill leave, with the roll made certain
    // and `may` deciding who is allowed it.
    // Look up the crowns.
    // Callback time O(drops + T), space O(drops + S) (amortized).
    const auto crownsAfter = [&](Rarity mobRarity, std::function<bool(Entity)> may,
                                 std::vector<Entity>& paid) {
        World world;
        CommandBuffer commands{world};
        SpatialGrid grid;
        ShippedLoot loot;
        EventQueue events;
        Rng rng(1001);
        loot.universalCrownChance = 1.0;
        loot.mayFindUniversalCrown = std::move(may);
        paid = {makePlayer(world, kCentre + Vec2{5000.0, 0}),
                makePlayer(world, kCentre + Vec2{5001.0, 0})};
        makeCorpse(world, shipped().mobIndex("starfish"), mobRarity, kCentre, paid.front(), paid);
        loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
        commands.flush();
        std::vector<DropItem> crowns;
        for (const Entity drop : liveDrops(world)) {
            const DropItem& item = world.get<DropItem>(drop);
            // Nothing else a kill leaves comes at universal.
            if (item.rarity == Rarity::Universal) CHECK_EQ(item.configIndex, crown);
            if (item.configIndex == crown && item.rarity == Rarity::Universal) {
                crowns.push_back(item);
            }
        }
        return crowns;
    };

    // Both rolled it: ONE crown on the ground, for whichever of them takes it
    // first -- there is only ever one.
    std::vector<Entity> paid;
    std::vector<DropItem> crowns = crownsAfter(Rarity::Apex, nullptr, paid);
    CHECK_EQ(crowns.size(), std::size_t{1});
    if (crowns.size() == 1) {
        DropItem& item = crowns.front();
        CHECK(item.singleCopy);
        CHECK(claimed(item.eligible, paid[0], 0));
        CHECK(claimed(item.eligible, paid[1], 0));
        CHECK(LootSystem::mayPickUp(item, paid[1], 0));
        item.pickedUpBy.push_back(LootClaim{paid[1], 0});
        CHECK(!LootSystem::mayPickUp(item, paid[0], 0));
    }

    // A flower refused the roll (a bot, a run, a flower already holding it)
    // has no share of it.
    // (`paid` is filled before the kill is rolled, so the hook can read it.)
    // Exclude the second recipient from the crown count.
    // Callback time O(1), space O(1).
    crowns = crownsAfter(Rarity::Apex, [&](Entity e) { return e != paid[1]; }, paid);
    CHECK_EQ(crowns.size(), std::size_t{1});
    if (crowns.size() == 1) {
        CHECK(claimed(crowns.front().eligible, paid[0], 0));
        CHECK(!claimed(crowns.front().eligible, paid[1], 0));
    }

    // Below apex there is no roll at all, however certain it is made.
    for (const Rarity tier : {Rarity::Eternal, Rarity::Super, Rarity::Common}) {
        CHECK(crownsAfter(tier, nullptr, paid).empty());
    }
}

// Check both sides of the cutoff on a single offscreen boss kill.
// Time O(loot + events + T), space O(S).
TEST(offscreen_pickup_credits_only_eternal_and_higher_petals) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    LootSystem loot;
    CHECK(testsupport::loadPickupDrops(loot, shipped()));
    loot.creditOffScreen = true;
    EventQueue events;
    Rng rng(11);
    NetIdAllocator ids;
    loot.netIds = &ids;

    const Vec2 far = kCentre + Vec2{5000, 0};
    const Entity player = makePlayer(world, far, 0.0, 77);
    makeCorpse(world, shipped().mobIndex("sponge"), Rarity::Apex, kCentre, player, {player});
    loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    std::multiset<Rarity> ground, credited;
    for (const Entity drop : liveDrops(world)) {
        const DropItem& item = world.get<DropItem>(drop);
        CHECK(LootSystem::mayPickUp(item, player, 0));
        ground.insert(item.rarity);
    }
    for (const LootSystem::Pickup& pickup : loot.pickups()) {
        CHECK_EQ(pickup.player, player);
        credited.insert(pickup.rarity);
    }
    CHECK(ground == std::multiset<Rarity>({Rarity::Common, Rarity::Super}));
    CHECK(credited == std::multiset<Rarity>({Rarity::Eternal, Rarity::Apex}));
    // Each with the cue its client counts and animates, played at the flower.
    std::size_t cues = 0;
    for (const WireEvent& event : events.events()) {
        if (event.kind != net::EventKind::PickedUp) continue;
        ++cues;
        CHECK_EQ(event.otherNetId, 77u);
        CHECK(event.netId != 0u);
        CHECK_NEAR(event.position.x, far.x, 1e-9);
        CHECK_NEAR(event.position.y, far.y, 1e-9);
    }
    CHECK_EQ(cues, credited.size());
}

// Only the watcher still needs to collect the two higher tiers.
static void checkSharedPickup(World& world, const LootSystem& loot, Entity watching, Entity first,
                              Entity second) {
    const auto drops = liveDrops(world);
    CHECK_EQ(drops.size(), 4u);
    for (const Entity drop : drops) {
        const DropItem& item = world.get<DropItem>(drop);
        CHECK(claimed(item.eligible, watching, 0));
        CHECK_EQ(claimed(item.eligible, first, 0), item.rarity <= Rarity::Super);
        CHECK_EQ(claimed(item.eligible, second, 0), item.rarity <= Rarity::Super);
    }
    std::map<Entity, std::multiset<Rarity>> credited;
    for (const auto& pickup : loot.pickups()) credited[pickup.player].insert(pickup.rarity);
    CHECK_EQ(credited.size(), 2u);
    for (Entity player : {first, second}) {
        CHECK(credited[player] == std::multiset<Rarity>({Rarity::Eternal, Rarity::Apex}));
    }
}

// Time O(drops + loot + T), space O(S).
TEST(offscreen_pickup_keeps_lower_tier_claims_across_screens_and_maps) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    LootSystem loot;
    CHECK(testsupport::loadPickupDrops(loot, shipped()));
    loot.creditOffScreen = true;
    EventQueue events;
    Rng rng(11);

    // On its screen, but well out of its reach.
    const Entity watching = makePlayer(world, kCentre + Vec2{400, 0});
    const Entity away = makePlayer(world, kCentre + Vec2{5000, 0});
    // The same spot on another map is not the corpse's spot.
    const Entity elsewhere = makePlayer(world, kCentre + Vec2{400, 0});
    world.get<Transform>(elsewhere).realm = Realm::Maze;
    makeCorpse(world, shipped().mobIndex("sponge"), Rarity::Uncommon, kCentre, watching,
               {watching, away, elsewhere});
    loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    checkSharedPickup(world, loot, watching, away, elsewhere);
}

// Time O(n + T), space O(S).
TEST(downed_and_departed_players_auto_pick_up_only_eternal_and_higher_petals) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    LootSystem loot;
    CHECK(testsupport::loadPickupDrops(loot, shipped()));
    loot.creditOffScreen = true;
    std::vector<Entity> asked;
    // Check whether to bank drops for a fallen player.
    // Callback time O(1), space O(1) (amortized).
    loot.banksDownedBody = [&](Entity body, Realm) {
        asked.push_back(body);
        return true;
    };
    EventQueue events;
    Rng rng(11);

    const Entity watching = makePlayer(world, kCentre + Vec2{400, 0});
    const Entity dying = makePlayer(world, kCentre + Vec2{400, 0});
    world.add<Dead>(dying);
    const Entity gone = makePlayer(world, kCentre + Vec2{400, 0});
    makeCorpse(world, shipped().mobIndex("sponge"), Rarity::Apex, kCentre, watching,
               {watching, dying, gone});
    world.destroy(gone);
    loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    checkSharedPickup(world, loot, watching, dying, gone);
    // Never asked about a flower that is up.
    CHECK(std::find(asked.begin(), asked.end(), watching) == asked.end());
}

// Check that a down looter the server will not bank keeps its ground drop.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_down_looter_the_server_will_not_bank_keeps_its_ground_drop) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    LootSystem loot;
    CHECK(testsupport::loadPickupDrops(loot, shipped()));
    loot.creditOffScreen = true;
    // Check whether to bank drops for a fallen player.
    // Callback time O(1), space O(1).
    loot.banksDownedBody = [](Entity, Realm) { return false; };
    EventQueue events;
    Rng rng(11);

    const Entity dying = makePlayer(world, kCentre + Vec2{400, 0});
    world.add<Dead>(dying);
    makeCorpse(world, shipped().mobIndex("sponge"), Rarity::Apex, kCentre, dying, {dying});
    loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    CHECK(loot.pickups().empty());
    CHECK_EQ(liveDrops(world).size(), 4u);
}

// Check that a kill pays its looters when its top hitter has left.
// Time O(drops + T), space O(S).
TEST(a_kill_pays_its_looters_when_its_top_hitter_has_left) {
    // Finished by nobody's hit -- a poison tick, a mob -- while the biggest
    // hitter is gone. Everyone else who earned a share is still paid.
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(11);

    const std::uint16_t starfish = shipped().mobIndex("starfish");
    const Entity top = makePlayer(world, kCentre + Vec2{400, 0});
    const Entity helper = makePlayer(world, kCentre + Vec2{400, 0});
    const Entity corpse =
        makeCorpse(world, starfish, Rarity::Uncommon, kCentre, NULL_ENTITY, {top, helper});
    world.get<Bounty>(corpse).credit(top, 50.0);
    world.destroy(top);
    loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    const std::vector<Entity> drops = liveDrops(world);
    CHECK(!drops.empty());
    bool helperPaid = false;
    for (const Entity drop : drops) {
        if (claimed(world.get<DropItem>(drop).eligible, helper, 0)) helperPaid = true;
    }
    CHECK(helperPaid);
}

// Check that a kill nobody left can receive pays nothing.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_kill_nobody_left_can_receive_pays_nothing) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(11);

    const std::uint16_t starfish = shipped().mobIndex("starfish");
    const Entity top = makePlayer(world, kCentre + Vec2{400, 0});
    const Entity helper = makePlayer(world, kCentre + Vec2{400, 0});
    makeCorpse(world, starfish, Rarity::Uncommon, kCentre, NULL_ENTITY, {top, helper});
    world.destroy(top);
    world.destroy(helper);
    loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    CHECK(liveDrops(world).empty());
    CHECK(loot.pickups().empty());
}

// Check that a killed mob drops from its own table.
// Time O(drops + T), space O(S).
TEST(a_killed_mob_drops_from_its_own_table) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(11);

    const std::uint16_t starfish = shipped().mobIndex("starfish");
    const std::uint16_t starfishPetal = shipped().petalIndex("starfish");
    const std::uint16_t starfishEgg = shipped().petalIndex("starfish_egg");
    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    const std::size_t rows = shippedTables().guaranteedForMob(starfish).size();

    for (int i = 0; i < 40; ++i) {
        makeCorpse(world, starfish, Rarity::Uncommon, kCentre, player, {player});
    }
    loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    const std::vector<Entity> drops = liveDrops(world);
    // Every authored row drops. Each corpse can add one egg.
    int petals = 0;
    int eggs = 0;
    for (const Entity drop : drops) {
        const DropItem& item = world.get<DropItem>(drop);
        if (item.configIndex == starfishPetal) ++petals;
        if (item.configIndex == starfishEgg) ++eggs;
        CHECK_EQ(item.eligible.size(), std::size_t(1));
        CHECK_EQ(item.eligible.front().body, player);
        CHECK(item.pickedUpBy.empty());
        const Vec2 offset = world.get<Transform>(drop).position - kCentre;
        CHECK(std::abs(offset.x) <= 50.0);
        CHECK(std::abs(offset.y) <= 50.0);
        CHECK(world.has<DropTag>(drop));
        CHECK_EQ(world.get<Replicated>(drop).kind, net::EntityKind::Drop);
    }
    CHECK_EQ(petals, 40);
    CHECK(eggs > 0 && eggs < 40);
    CHECK_EQ(drops.size(), 40 * (rows - 1) + eggs);
}

// Check that a mob pays out exactly once however long its corpse lingers.
// Time O(T), space O(S) (including makeCorpse() and mobIndex()).
TEST(a_mob_pays_out_exactly_once_however_long_its_corpse_lingers) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(12);

    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    makeCorpse(world, shipped().mobIndex("starfish"), Rarity::Uncommon, kCentre, player, {player});

    loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
    commands.flush();
    // Uncommon guarantees the starfish petal regardless of the egg roll.
    const std::size_t first = liveDrops(world).size();
    CHECK(first >= 1);
    CHECK(first <= shippedTables().forMob(shipped().mobIndex("starfish")).size());

    for (int i = 0; i < 5; ++i) {
        loot.run(world, grid, shipped(), rng, 40.0 * i, net::kTickSeconds, commands, events);
        commands.flush();
    }
    CHECK_EQ(liveDrops(world).size(), first);
}

// Check that two corpses on two maps each drop on their own.
// Time O(drops + T), space O(S).
TEST(two_corpses_on_two_maps_each_drop_on_their_own) {
    // Marking a corpse LootAwarded moves it out of its archetype row, and the
    // last corpse of that archetype is swapped into the row it left. The realm
    // used to be read through the corpse's Transform pointer AFTER the mark,
    // so it named the OTHER corpse's map, and the first one's drops landed
    // there: reserved for players who could never reach them. Two of one mob,
    // dying on one tick on two maps, is all it takes.
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(14);

    const std::uint16_t starfish = shipped().mobIndex("starfish");
    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    const Vec2 arenaAt = kCentre + Vec2{2000, 0};
    makeCorpse(world, starfish, Rarity::Uncommon, kCentre, player, {player});
    const Entity inArena = makeCorpse(world, starfish, Rarity::Uncommon, arenaAt, player, {player});
    world.get<Transform>(inArena).realm = Realm::Arena;

    loot.run(world, grid, shipped(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    // The scatter is +-50 on each axis, so every drop is plainly one corpse's.
    int overworld = 0;
    int arena = 0;
    for (const Entity drop : liveDrops(world)) {
        const Transform& at = world.get<Transform>(drop);
        const bool fromArena = distanceSq(at.position, arenaAt) < distanceSq(at.position, kCentre);
        CHECK(at.realm == (fromArena ? Realm::Arena : Realm::Overworld));
        if (fromArena) {
            ++arena;
        } else {
            ++overworld;
        }
    }
    // Both corpses have guaranteed regular drops.
    CHECK(overworld > 0);
    CHECK(arena > 0);
}

// Check that a pet dying is not loot.
// Time O(T), space O(S) (including makeCorpse() and mobIndex()).
TEST(a_pet_dying_is_not_loot) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(13);

    const Entity owner = makePlayer(world, kCentre);
    const Entity pet = makeCorpse(world, shipped().mobIndex("starfish"), Rarity::Common, kCentre,
                                  owner, {owner});
    world.add<Pet>(pet, Pet{owner, 0});

    loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
    commands.flush();
    CHECK_EQ(liveDrops(world).size(), std::size_t(0));
}

// Check that common mobs roll each drop row at most once.
// Time O(drops + T), space O(S).
TEST(common_mobs_roll_each_drop_row_at_most_once) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(14);

    const std::uint16_t flower = shipped().mobIndex("glitch_flower");
    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    const DropTables tables = shippedTables();
    // Its table rows and its bonus rows, each one roll at most.
    const int rowCount =
        static_cast<int>(tables.forMob(flower).size() + tables.bonusForMob(flower).size());

    int mostSeen = 0;
    for (int i = 0; i < 300; ++i) {
        makeCorpse(world, flower, Rarity::Common, kCentre, player, {player});
        loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
        commands.flush();
        const int produced = static_cast<int>(liveDrops(world).size());
        mostSeen = std::max(mostSeen, produced);
        CHECK(produced <= rowCount);
        for (const Entity drop : liveDrops(world)) world.destroy(drop);
    }
    CHECK_EQ(mostSeen, rowCount);
}

// Check that every mob above common leaves one of each of its regular drops.
// Time O(n log n + T), space O(n + S) (amortized).
TEST(every_mob_above_common_leaves_one_of_each_of_its_regular_drops) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(15);

    const DropTables tables = shippedTables();
    const std::uint16_t scorpion = shipped().mobIndex("scorpion");
    const auto egg = shipped().petalIndex("scorpion_egg");
    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});

    // One of each row of its merged table. The scorpion authors its pincer
    // twice -- common and uncommon -- so a mob that simply dropped every
    // authored row would leave two pincers: the merge is what makes "one of
    // each" mean one. That is the premise, so it is checked first.
    std::vector<std::uint16_t> expected;
    for (const DropTables::Entry& row : tables.guaranteedForMob(scorpion)) {
        if (row.petalIndex != egg) expected.push_back(row.petalIndex);
    }
    std::sort(expected.begin(), expected.end());
    CHECK(std::adjacent_find(expected.begin(), expected.end()) == expected.end());
    CHECK(tables.forMob(scorpion).size() > expected.size() + 1);

    for (int tier = rarityIndex(Rarity::Uncommon); tier <= rarityIndex(Rarity::Mythic); ++tier) {
        for (int i = 0; i < 20; ++i) {
            makeCorpse(world, scorpion, clampRarity(tier), kCentre, player, {player});
            loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
            commands.flush();

            std::vector<std::uint16_t> got;
            for (const Entity drop : liveDrops(world)) {
                const auto item = world.get<DropItem>(drop).configIndex;
                if (item != egg) got.push_back(item);
                world.destroy(drop);
            }
            std::sort(got.begin(), got.end());
            CHECK(got == expected);
        }
    }
}

// ---------------------------------------------------------------------------
// The magic orb's conversion
// ---------------------------------------------------------------------------

namespace {

/// The orb's world, on content of its own: a leafbug that drops a leaf and a
/// root, the leaf's magic form, and the rose with its orb. Which shipped
/// petals have a magic form, and what a shipped leafbug drops, are the
/// author's to change; the conversion is the loot system's.
/// Get the orb content.
/// Time O(T), space O(S).
const ContentRegistry& orbContent() {
    // Load the shared content registry.
    // Callback time O(bytes + T), space O(S) (including loadFixtureContent() and tempDir()).
    static const ContentRegistry registry = [] {
        ContentRegistry r;
        std::string error;
        if (!test::loadFixtureContent(r, testsupport::tempDir("flix_orb_tests"), R"({
            "leafbug": {"name":"Leafbug","health":10,"damage":1,"size":1,"speed":0.2},
            "glitch":  {"name":"Glitch","health":10,"damage":1,"size":1,"speed":0.2}
        })",
                                      R"({
            "egg":       {"name":"Egg","damage":10,"health":10,"size":1,"cooldown":1000,"count":1},
            "leaf":      {"name":"Leaf","damage":10,"health":10,"size":1,"cooldown":1000,"count":1},
            "magic_leaf":{"name":"Magic Leaf","damage":10,"health":10,"size":1,"cooldown":1000,"count":1},
            "root":      {"name":"Root","damage":10,"health":10,"size":1,"cooldown":1000,"count":1},
            "rose":      {"name":"Rose","damage":5,"health":5,"size":1,"cooldown":3500,"count":1},
            "magic_orb": {"name":"Magic Orb","damage":5,"health":5,"size":1,"cooldown":3500,"count":1},
            "glitch_orb": {"name":"Glitch Orb","damage":5,"health":5,"size":1,"cooldown":3500,"count":1},
            "glitch_leaf": {"name":"Glitch Leaf","damage":10,"health":10,"size":1,"cooldown":1000,"count":1},
            "thorn":     {"name":"Thorn","damage":10,"health":10,"size":1,"cooldown":1000,"count":1},
            "glitch_thorn": {"name":"Glitch Thorn","damage":10,"health":10,"size":1,"cooldown":1000,"count":1},
            "glitch":    {"name":"Glitch","damage":10,"health":10,"size":1,"cooldown":1000,"count":1}
        })",
                                      error)) {
            std::printf("    (the orb fixture did not load: %s)\n", error.c_str());
        }
        return r;
    }();
    return registry;
}

/// A LootSystem holding the leafbug's table against orbContent(): a leaf
/// every time and a root half the time.
struct OrbLoot : LootSystem {
    // Initialize the orb loot.
    // Time O(bytes + T), space O(bytes + S).
    OrbLoot() {
        const std::string path = testsupport::tempDir("flix_orb_tests") + "/mob_drops.json";
        std::string error;
        if (!testsupport::writeText(path, R"({
                "leafbug": {"guaranteed": true, "drops": [
                    {"type": "petal", "itemType": "leaf", "rarity": "common", "probability": 1},
                    {"type": "petal", "itemType": "root", "rarity": "common", "probability": 0.5}]}
            })") ||
            !loadTables(orbContent(), path, error)) {
            std::printf("    (the orb drop table did not load: %s)\n", error.c_str());
        }
    }
};

/// Puts one petal in the flower's first ACTIVE slot.
/// Wear the spawning.
/// Time O(bytes + T), space O(bytes + S) (including petalIndex() and orbContent()).
void wear(World& world, Entity player, const char* id, Rarity rarity, int slot = 0) {
    Loadout& loadout = world.ensure<Loadout>(player);
    loadout.slots[static_cast<std::size_t>(slot)] =
        LoadoutSlot{orbContent().petalIndex(id), rarity, 0.0, false};
}

/// Forty uncommon leafbugs, which drop every authored row: a leaf and a root.
/// Returns what was left on the ground.
/// Get the farm leafbugs.
/// Time O(T), space O(S) (including makeCorpse() and mobIndex()).
std::vector<Entity> farmLeafbugs(World& world, LootSystem& loot, CommandBuffer& commands,
                                 SpatialGrid& grid, EventQueue& events, Rng& rng, Entity player) {
    for (int i = 0; i < 40; ++i) {
        makeCorpse(world, orbContent().mobIndex("leafbug"), Rarity::Uncommon, kCentre, player,
                   {player});
    }
    loot.run(world, grid, orbContent(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();
    return liveDrops(world);
}

} // namespace

// Check that the magic form table is derived from the petal IDs.
// Time O(T), space O(S) (including orbContent() and petalIndex()).
TEST(the_magic_form_table_is_derived_from_the_petal_ids) {
    // magic_X is the magic form of X, and the orb is the rose's.
    const ContentRegistry& r = orbContent();
    CHECK(r.petalIndex("magic_leaf") != kInvalidIndex);
    CHECK(r.petalIndex("magic_orb") != kInvalidIndex);
    CHECK_EQ(r.magicFormOf(r.petalIndex("leaf")), r.petalIndex("magic_leaf"));
    CHECK_EQ(r.magicFormOf(r.petalIndex("rose")), r.petalIndex("magic_orb"));

    // A petal with no magic counterpart converts into nothing, and a magic
    // petal is a destination rather than a source.
    CHECK_EQ(r.magicFormOf(r.petalIndex("root")), kInvalidIndex);
    CHECK_EQ(r.magicFormOf(r.petalIndex("magic_leaf")), kInvalidIndex);
}

TEST(dungeon_key_is_excluded_from_named_random_and_studio_mob_drops) {
    const auto& data = shipped();
    const auto key = data.petalIndex(kDungeonKeyPetalId);
    CHECK(key != kInvalidIndex);
    CHECK(!petalIsDesignDrop(data, key));
    CHECK(!garbagePetalEligible(data, key));
    const auto tables = shippedTables();
    for (std::uint16_t mob = 0; mob < data.mobCount(); ++mob) {
        CHECK(!mobAllowsDropRow(data, data.mob(mob).id, key));
    }
    for (const char* id : {"garbage", "glitch"}) {
        const auto mob = data.mobIndex(id);
        CHECK(mob != kInvalidIndex);
        const auto& pool = tables.droppablePetals(mob);
        CHECK(!pool.empty());
        CHECK(std::find(pool.begin(), pool.end(), key) == pool.end());
    }
}

TEST(garbage_only_drops_obtainable_petals) {
    ContentRegistry data;
    const auto dir = testsupport::tempDir("garbage_drops");
    std::string error;
    CHECK(test::loadFixtureContent(data, dir, R"({
        "garbage":{"health":10}, "source":{"health":10,"noEggDrop":true}
    })", R"({
        "gas":{}, "ordinary":{"minRarity":"rare"}, "unlisted":{},
        "disabled":{"obtainable":false}, "unfinished":{"inDevelopment":true},
        "garbage_egg":{"unobtainable":true}, "admin":{"isAdminPetal":true}
    })", error));
    const auto path = dir + "/mob_drops.json";
    CHECK(testsupport::writeText(path, R"({
        "garbage":{"drops":[
            {"itemType":"gas","rarity":"common","probability":1},
            {"itemType":"random","rarity":"common","probability":1},
            {"itemType":"disabled","rarity":"common","probability":1},
            {"itemType":"admin","rarity":"common","probability":1},
            {"itemType":"unfinished","rarity":"common","probability":1,"bonus":true}
        ]},
        "source":{"drops":[
            {"itemType":"ordinary","rarity":"rare","probability":1},
            {"itemType":"disabled","rarity":"common","probability":1}
        ]}
    })"));
    DropTables tables;
    CHECK(tables.load(data, path, error));
    const auto garbage = data.mobIndex("garbage");
    CHECK(tables.bonusForMob(garbage).empty());
    const auto& rows = tables.forMob(garbage);
    CHECK_EQ(rows.size(), std::size_t{2});
    if (rows.size() != 2) return;
    CHECK_EQ(rows[0].petalIndex, data.petalIndex("gas"));
    CHECK(rows[1].kind == DropTables::Kind::RandomPetal);
    Rng rng(42);
    CHECK_EQ(tables.petalFor(rows[1], rng, Rarity::Common), kNoPetal);
    CHECK_EQ(tables.petalFor(rows[1], rng, Rarity::Rare), data.petalIndex("ordinary"));
}

TEST(random_drops_require_another_mob_or_an_explicit_opt_in) {
    ContentRegistry data;
    const auto dir = testsupport::tempDir("random_drop_sources");
    std::string error;
    CHECK(test::loadFixtureContent(data, dir, R"({
        "roller":{"health":10},
        "source":{"health":10},
        "vendor":{"health":10,"npc":{"service":"trader"}}
    })", R"({
        "ordinary":{}, "bonus":{}, "shared":{}, "exclusive":{}, "unlisted":{},
        "allowed":{"obtainable":true}, "disabled":{"obtainable":false},
        "unfinished":{"inDevelopment":true,"obtainable":true},
        "blocked":{"unobtainable":true}, "special":{"ownSource":true,"obtainable":true},
        "operator":{"isAdminPetal":true,"obtainable":true}, "never":{}
    })", error));
    const auto path = dir + "/mob_drops.json";
    CHECK(testsupport::writeText(path, R"({
        "roller":{"drops":[
            {"itemType":"random","rarity":"common","probability":1},
            {"itemType":"exclusive","rarity":"common","probability":1},
            {"itemType":"exclusive","rarity":"rare","probability":1,"bonus":true},
            {"itemType":"shared","rarity":"common","probability":1}
        ]},
        "source":{"drops":[
            {"itemType":"ordinary","rarity":"common","probability":1},
            {"itemType":"bonus","rarity":"common","probability":0.25,"bonus":true},
            {"itemType":"shared","rarity":"common","probability":1},
            {"itemType":"disabled","rarity":"common","probability":1},
            {"itemType":"unfinished","rarity":"common","probability":1},
            {"itemType":"blocked","rarity":"common","probability":1},
            {"itemType":"never","rarity":"common","probability":0,"bonus":true}
        ]}
    })"));
    DropTables tables;
    CHECK(tables.load(data, path, error));
    const auto roller = data.mobIndex("roller");
    const std::vector<std::uint16_t> expected = {
        data.petalIndex("ordinary"), data.petalIndex("bonus"), data.petalIndex("shared"),
        data.petalIndex("allowed"), data.petalIndex("source_egg")
    };
    CHECK(tables.droppablePetals(roller) == expected);
    // A studio mob can name the unlisted petal without making it available
    // to other mobs through random drops.
    Json design = Json::object();
    design["xp"] = test::neutralXp();
    const auto custom = data.putCreationMob(kInvalidIndex, "sk_source", design, false,
                                            {CreationDrop{"unlisted", 1.0}}, error);
    CHECK(custom != kInvalidIndex);
    tables.link(data);
    CHECK_EQ(tables.forMob(custom).size(), std::size_t{1});
    CHECK(tables.droppablePetals(roller) == expected);

    const auto& rows = tables.guaranteedForMob(roller);
    const auto random = std::find_if(rows.begin(), rows.end(), [](const DropTables::Entry& row) {
        return row.kind == DropTables::Kind::RandomPetal;
    });
    CHECK(random != rows.end());
    if (random == rows.end()) return;
    Rng rng(83);
    for (int i = 0; i < 200; ++i) {
        const auto pick = tables.petalFor(*random, rng, Rarity::Common);
        CHECK(std::find(expected.begin(), expected.end(), pick) != expected.end());
    }
}

TEST(random_drops_never_fall_back_to_an_unlisted_basic) {
    ContentRegistry data;
    const auto dir = testsupport::tempDir("random_drop_empty");
    std::string error;
    CHECK(test::loadFixtureContent(data, dir, R"({
        "roller":{"health":10,"noEggDrop":true},
        "source":{"health":10,"noEggDrop":true}
    })", R"({"basic":{}, "late":{"minRarity":"epic"}})", error));
    const auto path = dir + "/mob_drops.json";
    CHECK(testsupport::writeText(path, R"({
        "roller":{"drops":[{"itemType":"random","rarity":"common","probability":1}]},
        "source":{"drops":[{"itemType":"late","rarity":"epic","probability":1}]}
    })"));
    DropTables tables;
    CHECK(tables.load(data, path, error));
    Rng rng(87);
    const auto roller = data.mobIndex("roller");
    CHECK_EQ(tables.randomPetal(rng, Rarity::Common, roller), kNoPetal);
    CHECK_EQ(tables.randomPetal(rng, Rarity::Epic, roller), data.petalIndex("late"));
    CHECK(testsupport::writeText(path, R"({"roller":{"drops":[
        {"itemType":"random","rarity":"common","probability":1}
    ]}})"));
    CHECK(tables.load(data, path, error));
    CHECK_EQ(tables.randomPetal(rng, Rarity::Epic, roller), kNoPetal);
    CHECK(tables.universalPetals(roller).empty());
}

// Check that a magic petal is never in the random drop pool.
// Time O(petals + T), space O(S).
TEST(a_magic_petal_is_never_in_the_random_drop_pool) {
    const DropTables tables = shippedTables();
    // The gate would be for nothing if a `random` row could hand out an apex
    // magic leaf to a flower wearing a common orb.
    for (const std::uint16_t index : tables.droppablePetals()) {
        CHECK(!shipped().isMagicForm(index));
    }
    CHECK(orbContent().isMagicForm(orbContent().petalIndex("magic_orb")));
    CHECK(!orbContent().isMagicForm(orbContent().petalIndex("rose")));
}

// Check that no random drop row turns into a sacrifice.
// Time O(petals + T), space O(S).
TEST(no_random_drop_row_turns_into_a_sacrifice) {
    // No `random` row turns into one (the shop's half is in menu_tests).
    const DropTables tables = shippedTables();
    for (const std::uint16_t index : tables.droppablePetals()) {
        CHECK(!petalIsSacrifice(shipped().petal(index)));
    }
}

// Check that without an orb a mob drops exactly what its table says.
// Time O(events + T), space O(S).
TEST(without_an_orb_a_mob_drops_exactly_what_its_table_says) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    OrbLoot loot;
    EventQueue events;
    Rng rng(41);

    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    const std::uint16_t leaf = orbContent().petalIndex("leaf");
    int leaves = 0;
    for (const Entity drop : farmLeafbugs(world, loot, commands, grid, events, rng, player)) {
        if (world.get<DropItem>(drop).configIndex == leaf) ++leaves;
    }
    CHECK_EQ(leaves, 40);
}

// Check that a worn orb converts every drop that has a magic form.
// Time O(events + T), space O(S).
TEST(a_worn_orb_converts_every_drop_that_has_a_magic_form) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    OrbLoot loot;
    EventQueue events;
    Rng rng(42);

    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    wear(world, player, "magic_orb", Rarity::Ultra);

    const std::uint16_t leaf = orbContent().petalIndex("leaf");
    const std::uint16_t magicLeaf = orbContent().petalIndex("magic_leaf");
    const std::uint16_t root = orbContent().petalIndex("root");
    int magic = 0;
    int roots = 0;
    for (const Entity drop : farmLeafbugs(world, loot, commands, grid, events, rng, player)) {
        const DropItem& item = world.get<DropItem>(drop);
        // Not one ordinary leaf gets through.
        CHECK(item.configIndex != leaf);
        if (item.configIndex == magicLeaf) ++magic;
        // Root has no magic form, so the orb leaves it alone: the conversion
        // is a table, not a blanket.
        if (item.configIndex == root) ++roots;
    }
    CHECK_EQ(magic, 40);
    CHECK(roots > 0);
}

// Check that a common orb gatekeeps every conversion to common.
// Time O(events + T), space O(S).
TEST(a_common_orb_gatekeeps_every_conversion_to_common) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    OrbLoot loot;
    EventQueue events;
    Rng rng(43);

    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    wear(world, player, "magic_orb", Rarity::Common);

    const std::uint16_t magicLeaf = orbContent().petalIndex("magic_leaf");
    const std::uint16_t root = orbContent().petalIndex("root");
    int aboveCommonRoots = 0;
    for (const Entity drop : farmLeafbugs(world, loot, commands, grid, events, rng, player)) {
        const DropItem& item = world.get<DropItem>(drop);
        if (item.configIndex == magicLeaf) {
            // Common magic leaf and nothing else, however the roll went.
            CHECK_EQ(rarityIndex(item.rarity), rarityIndex(Rarity::Common));
        }
        if (item.configIndex == root && rarityIndex(item.rarity) > 0) ++aboveCommonRoots;
    }
    // The cap is the ORB's, not a flattening of the whole table: an unconverted
    // petal still rolls its upgrades on this very mob.
    CHECK(aboveCommonRoots > 0);
}

// Check that a better orb lets a better conversion through.
// Time O(events + T), space O(S).
TEST(a_better_orb_lets_a_better_conversion_through) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    OrbLoot loot;
    EventQueue events;
    Rng rng(43);

    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    wear(world, player, "magic_orb", Rarity::Ultra);

    const std::uint16_t magicLeaf = orbContent().petalIndex("magic_leaf");
    int aboveCommon = 0;
    for (const Entity drop : farmLeafbugs(world, loot, commands, grid, events, rng, player)) {
        const DropItem& item = world.get<DropItem>(drop);
        if (item.configIndex == magicLeaf && rarityIndex(item.rarity) > 0) ++aboveCommon;
    }
    // Same mob, same seed, same rolls -- the only thing that changed is the
    // tier of the orb standing in front of them.
    CHECK(aboveCommon > 0);
}

// Check that a stashed orb converts nothing.
// Time O(events + T), space O(S).
TEST(a_stashed_orb_converts_nothing) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    OrbLoot loot;
    EventQueue events;
    Rng rng(44);

    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    // The first secondary slot: held, not worn, exactly as it grants no
    // modifier and draws no petal.
    wear(world, player, "magic_orb", Rarity::Ultra, kLoadoutActiveSlots);

    const std::uint16_t leaf = orbContent().petalIndex("leaf");
    int leaves = 0;
    for (const Entity drop : farmLeafbugs(world, loot, commands, grid, events, rng, player)) {
        if (world.get<DropItem>(drop).configIndex == leaf) ++leaves;
    }
    CHECK_EQ(leaves, 40);
}

// Check that an orb converts only its wearers drops.
// Time O(drops + T), space O(S).
TEST(an_orb_converts_only_its_wearers_drops) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    OrbLoot loot;
    EventQueue events;
    Rng rng(45);

    // The orb wearer lands the kill and the most damage; the other contributor
    // wears nothing. Each must still get their OWN copy of every drop.
    const Entity wearer = makePlayer(world, kCentre + Vec2{5000, 0});
    const Entity plain = makePlayer(world, kCentre + Vec2{-5000, 0});
    wear(world, wearer, "magic_orb", Rarity::Common);
    for (int i = 0; i < 40; ++i) {
        const Entity corpse = makeCorpse(world, orbContent().mobIndex("leafbug"), Rarity::Uncommon,
                                         kCentre, wearer, {wearer, plain});
        world.get<Bounty>(corpse).credit(wearer, 10.0);
    }
    loot.run(world, grid, orbContent(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    const std::uint16_t leaf = orbContent().petalIndex("leaf");
    const std::uint16_t magicLeaf = orbContent().petalIndex("magic_leaf");
    const std::uint16_t root = orbContent().petalIndex("root");
    int wearerMagic = 0;
    int plainLeaves = 0;
    int wearerRoots = 0;
    int plainRoots = 0;
    for (const Entity drop : liveDrops(world)) {
        const DropItem& item = world.get<DropItem>(drop);
        const bool forWearer = claimed(item.eligible, wearer, 0);
        const bool forPlain = claimed(item.eligible, plain, 0);
        if (item.configIndex == magicLeaf) {
            CHECK(forWearer && !forPlain);
            CHECK_EQ(rarityIndex(item.rarity), rarityIndex(Rarity::Common));
            ++wearerMagic;
        }
        if (item.configIndex == leaf) {
            CHECK(forPlain && !forWearer);
            ++plainLeaves;
        }
        // No magic form: unconverted, each flower's root from its own roll,
        // shared where the two rolls agreed.
        if (item.configIndex == root) {
            if (forWearer) ++wearerRoots;
            if (forPlain) ++plainRoots;
        }
    }
    CHECK_EQ(wearerMagic, 40);
    CHECK_EQ(plainLeaves, 40);
    CHECK(wearerRoots > 0);
    CHECK(plainRoots > 0);
}

namespace {

const char* const kGlitchDrops = R"({
    "glitch": {"drops": [
        {"type": "petal", "itemType": "glitch", "rarity": "common", "probability": 1}]},
    "leafbug": {"guaranteed": true, "drops": [
        {"type": "petal", "itemType": "leaf", "rarity": "common", "probability": 1},
        {"type": "petal", "itemType": "root", "rarity": "common", "probability": 1},
        {"type": "petal", "itemType": "thorn", "rarity": "common", "probability": 1}]}
})";

/// A leafbug for the glitch orb: a leaf (a magic and a glitch form), a root
/// (neither) and a thorn (a glitch form only), all three every kill.
struct GlitchLoot : LootSystem {
    // Initialize the glitch loot.
    // Time O(bytes + T), space O(bytes + S).
    GlitchLoot() {
        const std::string path = testsupport::tempDir("flix_orb_tests") + "/glitch_drops.json";
        std::string error;
        if (!testsupport::writeText(path, kGlitchDrops) ||
            !loadTables(orbContent(), path, error)) {
            std::printf("    (the glitch drop table did not load: %s)\n", error.c_str());
        }
    }
};

/// How many of each petal `drops` holds, and the highest tier of each.
struct DropTally {
    std::map<std::string, int> count;
    std::map<std::string, int> best;
    // Find the corresponding drop tally.
    // Time O(bytes * log strings), space O(1).
    int of(const char* id) const {
        const auto found = count.find(id);
        return found == count.end() ? 0 : found->second;
    }
    // Get the best.
    // Time O(bytes * log strings), space O(1).
    int bestOf(const char* id) const {
        const auto found = best.find(id);
        return found == best.end() ? -1 : found->second;
    }
};

// Get the tally.
// Time O(n^2 log n + T), space O(S) (including orbContent()).
DropTally tally(World& world, const std::vector<Entity>& drops) {
    DropTally out;
    for (const Entity drop : drops) {
        const DropItem& item = world.get<DropItem>(drop);
        const std::string& id = orbContent().petal(item.configIndex).id;
        ++out.count[id];
        const auto found = out.best.find(id);
        const int tier = rarityIndex(item.rarity);
        if (found == out.best.end() || tier > found->second) out.best[id] = tier;
    }
    return out;
}

} // namespace

// Check that the glitch form table is derived from the petal IDs.
// Time O(T), space O(S) (including orbContent() and petalIndex()).
TEST(the_glitch_form_table_is_derived_from_the_petal_ids) {
    // glitch_X is the glitch form of X, and the glitch orb is the rose's.
    const ContentRegistry& r = orbContent();
    CHECK_EQ(r.glitchFormOf(r.petalIndex("leaf")), r.petalIndex("glitch_leaf"));
    CHECK_EQ(r.glitchSourceOf(r.petalIndex("glitch_leaf")), r.petalIndex("leaf"));
    CHECK_EQ(r.glitchFormOf(r.petalIndex("rose")), r.petalIndex("glitch_orb"));
    CHECK(r.isGlitchForm(r.petalIndex("glitch_orb")));
    CHECK(!r.isGlitchForm(r.petalIndex("rose")));

    // No counterpart, nothing to convert into; a form is not itself a source.
    CHECK_EQ(r.glitchFormOf(r.petalIndex("root")), kInvalidIndex);
    CHECK_EQ(r.glitchFormOf(r.petalIndex("glitch_leaf")), kInvalidIndex);
    // The petal called just `glitch` is a petal, not a form of anything.
    CHECK(!r.isGlitchForm(r.petalIndex("glitch")));
    // And the egg generated for the mob called `glitch` only looks like one.
    CHECK(r.petalIndex("glitch_egg") != kInvalidIndex);
    CHECK(!r.isGlitchForm(r.petalIndex("glitch_egg")));
    CHECK_EQ(r.glitchFormOf(r.petalIndex("egg")), kInvalidIndex);

    // The magic table does not pick the glitch forms up, nor the reverse.
    CHECK_EQ(r.magicFormOf(r.petalIndex("thorn")), kInvalidIndex);
    CHECK_EQ(r.magicFormOf(r.petalIndex("leaf")), r.petalIndex("magic_leaf"));
    CHECK_EQ(r.glitchSourceOf(r.petalIndex("magic_leaf")), kInvalidIndex);
}

// Check that a glitch petal is never in the random drop pool.
// Time O(bytes + T), space O(bytes + S).
TEST(a_glitch_petal_is_never_in_the_random_drop_pool) {
    const std::string path = testsupport::tempDir("flix_orb_tests") + "/glitch_pool.json";
    std::string error;
    CHECK(testsupport::writeText(path, kGlitchDrops));
    DropTables tables;
    CHECK(tables.load(orbContent(), path, error));
    const std::vector<std::uint16_t>& pool = tables.droppablePetals();
    // Get the in pool.
    // Callback time O(items + bytes + T), space O(bytes + S) (including petalIndex() and orbContent()).
    const auto inPool = [&](const char* id) {
        return std::find(pool.begin(), pool.end(), orbContent().petalIndex(id)) != pool.end();
    };
    CHECK(inPool("leaf"));
    CHECK(inPool("glitch"));
    CHECK(inPool("glitch_egg"));
    CHECK(!inPool("glitch_leaf"));
    CHECK(!inPool("glitch_orb"));
}

// Check that a worn glitch orb converts every drop that has a glitch form.
// Time O(T), space O(S) (including wear() and tally()).
TEST(a_worn_glitch_orb_converts_every_drop_that_has_a_glitch_form) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    GlitchLoot loot;
    EventQueue events;
    Rng rng(46);

    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    wear(world, player, "glitch_orb", Rarity::Ultra);

    const DropTally drops =
        tally(world, farmLeafbugs(world, loot, commands, grid, events, rng, player));
    CHECK_EQ(drops.of("glitch_leaf"), 40);
    CHECK_EQ(drops.of("glitch_thorn"), 40);
    CHECK_EQ(drops.of("leaf"), 0);
    CHECK_EQ(drops.of("thorn"), 0);
    CHECK_EQ(drops.of("magic_leaf"), 0);
    // A table, not a blanket.
    CHECK_EQ(drops.of("root"), 40);
}

// Check that a common glitch orb gatekeeps every conversion to common.
// Time O(T), space O(S) (including wear() and tally()).
TEST(a_common_glitch_orb_gatekeeps_every_conversion_to_common) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    GlitchLoot loot;
    EventQueue events;
    Rng rng(47);

    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    wear(world, player, "glitch_orb", Rarity::Common);

    const DropTally drops =
        tally(world, farmLeafbugs(world, loot, commands, grid, events, rng, player));
    CHECK_EQ(drops.of("glitch_leaf"), 40);
    CHECK_EQ(drops.bestOf("glitch_leaf"), rarityIndex(Rarity::Common));
    CHECK_EQ(drops.bestOf("glitch_thorn"), rarityIndex(Rarity::Common));
    // The cap is the orb's: an unconverted petal still rolls its upgrades.
    CHECK(drops.bestOf("root") > rarityIndex(Rarity::Common));
}

// Check that a stashed glitch orb converts nothing.
// Time O(T), space O(S) (including wear() and tally()).
TEST(a_stashed_glitch_orb_converts_nothing) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    GlitchLoot loot;
    EventQueue events;
    Rng rng(48);

    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    wear(world, player, "glitch_orb", Rarity::Ultra, kLoadoutActiveSlots);

    const DropTally drops =
        tally(world, farmLeafbugs(world, loot, commands, grid, events, rng, player));
    CHECK_EQ(drops.of("leaf"), 40);
    CHECK_EQ(drops.of("thorn"), 40);
    CHECK_EQ(drops.of("glitch_leaf"), 0);
    CHECK_EQ(drops.of("glitch_thorn"), 0);
}

// Check that each flower gets its own orbs form of a shared kill.
// Time O(entities + T), space O(S).
TEST(each_flower_gets_its_own_orbs_form_of_a_shared_kill) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    GlitchLoot loot;
    EventQueue events;
    Rng rng(49);

    const Entity glitched = makePlayer(world, kCentre + Vec2{5000, 0});
    const Entity magical = makePlayer(world, kCentre + Vec2{-5000, 0});
    const Entity plain = makePlayer(world, kCentre + Vec2{0, 5000});
    wear(world, glitched, "glitch_orb", Rarity::Ultra);
    wear(world, magical, "magic_orb", Rarity::Ultra);
    for (int i = 0; i < 40; ++i) {
        const Entity corpse = makeCorpse(world, orbContent().mobIndex("leafbug"), Rarity::Uncommon,
                                         kCentre, glitched, {glitched, magical, plain});
        world.get<Bounty>(corpse).credit(glitched, 10.0);
    }
    loot.run(world, grid, orbContent(), rng, 1000.0, net::kTickSeconds, commands, events);
    commands.flush();

    const std::vector<Entity> left = liveDrops(world);
    const DropTally drops = tally(world, left);
    CHECK_EQ(drops.of("glitch_leaf"), 40);
    CHECK_EQ(drops.of("magic_leaf"), 40);
    CHECK_EQ(drops.of("leaf"), 40);
    CHECK_EQ(drops.of("glitch_thorn"), 40);
    // What each flower is owed, counted by claim: a drop two rolls agreed on
    // is one drop, reserved for both.
    // Get the owed.
    // Callback time O(entities * bytes + T), space O(S) (including orbContent() and claimed()).
    const auto owed = [&](Entity who, const char* id) {
        int count = 0;
        for (const Entity drop : left) {
            const DropItem& item = world.get<DropItem>(drop);
            if (orbContent().petal(item.configIndex).id == id &&
                claimed(item.eligible, who, 0)) {
                ++count;
            }
        }
        return count;
    };
    // The thorn has no magic form, so the magic orb's wearer and the plain
    // flower each get an ordinary thorn.
    CHECK_EQ(owed(magical, "thorn"), 40);
    CHECK_EQ(owed(plain, "thorn"), 40);
    // Nothing to convert: a root in every roll.
    CHECK_EQ(owed(glitched, "root"), 40);
    CHECK_EQ(owed(magical, "root"), 40);
    CHECK_EQ(owed(plain, "root"), 40);

    for (const Entity drop : left) {
        const DropItem& item = world.get<DropItem>(drop);
        const std::string& id = orbContent().petal(item.configIndex).id;
        const bool forGlitched = claimed(item.eligible, glitched, 0);
        const bool forMagical = claimed(item.eligible, magical, 0);
        const bool forPlain = claimed(item.eligible, plain, 0);
        if (id == "glitch_leaf" || id == "glitch_thorn") {
            CHECK(forGlitched && !forMagical && !forPlain);
        } else if (id == "magic_leaf") {
            CHECK(!forGlitched && forMagical && !forPlain);
        } else if (id == "leaf") {
            CHECK(!forGlitched && !forMagical && forPlain);
        } else if (id == "thorn") {
            CHECK(!forGlitched && (forMagical || forPlain));
        } else if (id == "root") {
            CHECK(forGlitched || forMagical || forPlain);
        }
    }
}

// Check that wearing both orbs the better one decides and a tie is glitch.
// Time O(T), space O(S) (including bestOf()).
TEST(wearing_both_orbs_the_better_one_decides_and_a_tie_is_glitch) {
    // Get the farm.
    // Callback time O(T), space O(S) (including wear() and tally()).
    const auto farm = [](Rarity magicTier, Rarity glitchTier, std::uint64_t seed) {
        World world;
        CommandBuffer commands{world};
        SpatialGrid grid;
        GlitchLoot loot;
        EventQueue events;
        Rng rng(seed);
        const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
        wear(world, player, "magic_orb", magicTier, 0);
        wear(world, player, "glitch_orb", glitchTier, 1);
        return tally(world, farmLeafbugs(world, loot, commands, grid, events, rng, player));
    };

    const DropTally magicBetter = farm(Rarity::Ultra, Rarity::Common, 50);
    CHECK_EQ(magicBetter.of("magic_leaf"), 40);
    CHECK_EQ(magicBetter.of("glitch_leaf"), 0);
    // The thorn has only a glitch form: the weaker orb still converts it, at
    // its own tier.
    CHECK_EQ(magicBetter.of("glitch_thorn"), 40);
    CHECK_EQ(magicBetter.bestOf("glitch_thorn"), rarityIndex(Rarity::Common));

    const DropTally glitchBetter = farm(Rarity::Common, Rarity::Ultra, 51);
    CHECK_EQ(glitchBetter.of("glitch_leaf"), 40);
    CHECK_EQ(glitchBetter.of("magic_leaf"), 0);

    const DropTally tied = farm(Rarity::Rare, Rarity::Rare, 52);
    CHECK_EQ(tied.of("glitch_leaf"), 40);
    CHECK_EQ(tied.of("magic_leaf"), 0);
}

// Check that a non contributor can never take an eligible players drop.
// Time O(T), space O(S) (including spawnDrop() and petalIndex()).
TEST(a_non_contributor_can_never_take_an_eligible_players_drop) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(15);

    const Entity fighter = makePlayer(world, kCentre + Vec2{4000, 0}, 0.0, 1);
    const Entity bystander = makePlayer(world, kCentre, 0.0, 2);
    (void)bystander;
    const Entity drop = loot.spawnDrop(world, shipped().petalIndex("rose"), Rarity::Rare, kCentre, Realm::Overworld,
                                       {fighter});
    CHECK(drop != NULL_ENTITY);

    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 100.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(0));
    CHECK(world.isAlive(drop));

    // Eligibility never turns into a timed free-for-all.
    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 1e9, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(0));
    CHECK(world.isAlive(drop));
}

// Check that a contributor may take a reserved drop at once.
// Time O(T), space O(S) (including spawnDrop() and petalIndex()).
TEST(a_contributor_may_take_a_reserved_drop_at_once) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(16);
    NetIdAllocator ids;
    loot.netIds = &ids;

    const Entity fighter = makePlayer(world, kCentre, 0.0, 7);
    const Entity drop = loot.spawnDrop(world, shipped().petalIndex("rose"), Rarity::Common,
                                       kCentre, Realm::Overworld, {fighter});
    // A wired allocator is what makes a drop visible to a client at all.
    CHECK(world.has<NetId>(drop));
    const std::uint32_t dropNetId = world.get<NetId>(drop).value;

    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 10.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(1));
    CHECK_EQ(loot.pickups().front().player, fighter);
    // The event carries both ids so the client can fly the item to the flower.
    CHECK_EQ(events.events().size(), std::size_t(1));
    if (!events.events().empty()) {
        CHECK_EQ(events.events().front().kind, net::EventKind::PickedUp);
        CHECK_EQ(events.events().front().netId, dropNetId);
        CHECK_EQ(events.events().front().otherNetId, 7u);
    }
}

// Check that a reservation survives the owners death.
// Time O(T), space O(S) (including spawnDrop() and petalIndex()).
TEST(a_reservation_survives_the_owners_death) {
    // A flower's body is destroyed and rebuilt on every death, so a
    // reservation held against the CORPSE is one its owner can never collect:
    // they walk back to the item their squad earned and stand on it.
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(4711);

    const Entity died = makePlayer(world, kCentre);
    world.add<PlayerAccount>(died, PlayerAccount{"acct-1", "player", 42, false});
    loot.spawnDrop(world, shipped().petalIndex("rose"), Rarity::Common, kCentre,
                   Realm::Overworld, {died});

    // Death and respawn: the same account, the same connection, a new body.
    world.destroy(died);
    const Entity reborn = makePlayer(world, kCentre);
    world.add<PlayerAccount>(reborn, PlayerAccount{"acct-1", "player", 42, false});

    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 10.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(1));
    if (!loot.pickups().empty()) CHECK_EQ(loot.pickups().front().player, reborn);
}

// Check that an unreserved drop is free for anyone.
// Time O(T), space O(S) (including spawnDrop() and petalIndex()).
TEST(an_unreserved_drop_is_free_for_anyone) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(17);

    const Entity passerby = makePlayer(world, kCentre);
    loot.spawnDrop(world, shipped().petalIndex("rose"), Rarity::Common, kCentre, Realm::Overworld, {});
    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 0.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(1));
    CHECK_EQ(loot.pickups().front().player, passerby);
    CHECK(world.isAlive(liveDrops(world).front()));
}

// Check that each player can take an unrestricted drop once.
// Time O(T), space O(S) (including spawnDrop() and petalIndex()).
TEST(each_player_can_take_an_unrestricted_drop_once) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(18);

    makePlayer(world, kCentre, 0.0, 1);
    makePlayer(world, kCentre, 0.0, 2);
    loot.spawnDrop(world, shipped().petalIndex("rose"), Rarity::Common, kCentre, Realm::Overworld, {});

    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 0.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(2));
    CHECK_EQ(liveDrops(world).size(), std::size_t(1));

    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 1.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(0));
}

// Check that a single copy drop goes to the first human and no bot.
// Time O(T), space O(S) (including spawnDrop() and petalIndex()).
TEST(a_single_copy_drop_goes_to_the_first_human_and_no_bot) {
    // Hel's sacrifice: one petal for the whole server. A bot standing on it
    // leaves it, and of two players reaching it on the same tick only one
    // gets it.
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(19);

    const Entity bot = makePlayer(world, kCentre, 0.0, 1);
    const Entity drop = loot.spawnDrop(world, shipped().petalIndex("sacrifice"), Rarity::Apex,
                                       kCentre, Realm::Overworld, {});
    world.get<DropItem>(drop).singleCopy = true;
    world.get<DropItem>(drop).humansOnly = true;

    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 0.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(0));
    CHECK(world.isAlive(drop));
    world.destroy(bot);

    const Entity first = makePlayer(world, kCentre, 0.0, 2);
    world.add<PlayerAccount>(first, PlayerAccount{"acct-1", "one", 41, false});
    const Entity second = makePlayer(world, kCentre, 0.0, 3);
    world.add<PlayerAccount>(second, PlayerAccount{"acct-2", "two", 42, false});
    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 1.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(1));
    CHECK(!world.isAlive(drop));
}

// Check that magnetism widens the pickup radius without moving the drop.
// Time O(T), space O(S) (including spawnDrop() and petalIndex()).
TEST(magnetism_widens_the_pickup_radius_without_moving_the_drop) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(19);

    const Vec2 dropAt = kCentre + Vec2{300.0, 0.0};
    const Entity player = makePlayer(world, kCentre, 0.0);
    const Entity drop = loot.spawnDrop(world, shipped().petalIndex("rose"), Rarity::Common, dropAt, Realm::Overworld,
                                       {player});
    CHECK(300.0 > kDropPickupRadius);

    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 0.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(0));
    // Out of reach and untouched: nothing dragged it toward the player.
    CHECK(world.get<Transform>(drop).position == dropAt);

    world.get<PlayerModifiers>(player).magnetism = 400.0;
    // A magnet waits a second after the drop landed before it reaches for it:
    // a kill's loot is seen on the ground first.
    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, kMagnetPickupDelayMillis - 1.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(0));
    CHECK(world.isAlive(drop));

    // Then it comes in -- and loot that was already lying there when the
    // magnet went on comes in at once, with no second wait of its own.
    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, kMagnetPickupDelayMillis, 0.0, commands, events);
    // Still where it was dropped at the moment it was claimed -- the destroy is
    // deferred, so this reads the drop as the pickup left it.
    CHECK(world.get<Transform>(drop).position == dropAt);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(1));
    CHECK(!world.isAlive(drop));
}

// Check that a sacrifice ignores magnetism but can be collected by walking over it.
// Time O(bytes + T), space O(bytes + S).
TEST(a_sacrifice_ignores_magnetism_but_can_be_collected_by_walking_over_it) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(20);

    const Vec2 dropAt = kCentre + Vec2{300.0, 0.0};
    const Entity player = makePlayer(world, kCentre, 5000.0, 1);
    world.add<PlayerAccount>(player, PlayerAccount{"acct-1", "one", 41, false});
    const Entity bot = makePlayer(world, dropAt, 5000.0, 2);
    const auto sacrificeIndex = shipped().petalIndex(kSacrificePetalId);
    const auto roseIndex = shipped().petalIndex("rose");
    CHECK(sacrificeIndex != kNoPetal);
    const Entity sacrifice = loot.spawnDrop(world, sacrificeIndex, Rarity::Apex,
                                             dropAt, Realm::Overworld, {});
    const Entity rose = loot.spawnDrop(world, roseIndex, Rarity::Common,
                                      dropAt, Realm::Overworld, {});
    // Public loot uses these flags too: Sacrifice alone loses magnet reach.
    for (const Entity drop : {sacrifice, rose}) {
        world.get<DropItem>(drop).singleCopy = true;
        world.get<DropItem>(drop).humansOnly = true;
    }

    // Well past the fresh-drop delay, the ordinary drop is collected from
    // afar. Sacrifice remains, even with a bot standing directly over it.
    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 10 * kMagnetPickupDelayMillis, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(1));
    if (!loot.pickups().empty()) {
        CHECK_EQ(loot.pickups().front().player, player);
        CHECK_EQ(loot.pickups().front().petalIndex, roseIndex);
    }
    CHECK(!world.isAlive(rose));
    CHECK(world.isAlive(sacrifice));
    if (world.isAlive(sacrifice)) CHECK(world.get<Transform>(sacrifice).position == dropAt);
    world.destroy(bot);

    // Walking into ordinary body reach takes the one shared copy; the large
    // magnet does not prevent direct pickup or create another copy next tick.
    world.get<Transform>(player).position = dropAt;
    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 11 * kMagnetPickupDelayMillis, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(1));
    if (!loot.pickups().empty()) {
        CHECK_EQ(loot.pickups().front().player, player);
        CHECK_EQ(loot.pickups().front().petalIndex, sacrificeIndex);
    }
    CHECK(!world.isAlive(sacrifice));
    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 12 * kMagnetPickupDelayMillis, 0.0, commands, events);
    commands.flush();
    CHECK(loot.pickups().empty());
}

// Check that a fresh drop under the flower is taken at once magnet or not.
// Time O(T), space O(S) (including spawnDrop() and petalIndex()).
TEST(a_fresh_drop_under_the_flower_is_taken_at_once_magnet_or_not) {
    // The magnet's wait is about REACH: walking over a drop takes it at once.
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(21);

    const Entity player = makePlayer(world, kCentre, 0.0);
    world.get<PlayerModifiers>(player).magnetism = 400.0;
    const Entity drop = loot.spawnDrop(world, shipped().petalIndex("rose"), Rarity::Common,
                                       kCentre + Vec2{5.0, 0.0}, Realm::Overworld, {player});
    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 0.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(1));
    CHECK(!world.isAlive(drop));
}

// Check that a dead player picks nothing up.
// Time O(T), space O(S) (including spawnDrop() and petalIndex()).
TEST(a_dead_player_picks_nothing_up) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(20);

    const Entity player = makePlayer(world, kCentre);
    world.get<Health>(player).current = 0.0;
    loot.spawnDrop(world, shipped().petalIndex("rose"), Rarity::Common, kCentre, Realm::Overworld, {});

    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 0.0, 0.0, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(0));
}

// Check that drops expire.
// Time O(T), space O(S) (including spawnDrop() and petalIndex()).
TEST(drops_expire) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(21);

    const Entity drop = loot.spawnDrop(world, shipped().petalIndex("rose"), Rarity::Common, kCentre, Realm::Overworld,
                                       {});
    constexpr double lifetime = kDropLifetimeByRarity[rarityIndex(Rarity::Common)];
    CHECK_NEAR(world.get<Lifetime>(drop).remainingSeconds, lifetime, 1e-12);

    double now = 0.0;
    const int ticks = static_cast<int>(lifetime * net::kTicksPerSecond) - 2;
    for (int i = 0; i < ticks; ++i) {
        loot.run(world, grid, shipped(), rng, now, net::kTickSeconds, commands, events);
        commands.flush();
        now += net::kTickMillis;
    }
    CHECK(world.isAlive(drop));

    for (int i = 0; i < 4; ++i) {
        loot.run(world, grid, shipped(), rng, now, net::kTickSeconds, commands, events);
        commands.flush();
        now += net::kTickMillis;
    }
    CHECK(!world.isAlive(drop));
}

// Check that a drop is collectable on the tick it was created in.
// Time O(T), space O(S) (including makeCorpse() and mobIndex()).
TEST(a_drop_is_collectable_on_the_tick_it_was_created_in) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(22);

    // The player is standing on the corpse, with magnetism to spare.
    const Entity player = makePlayer(world, kCentre, 500.0, 1);
    makeCorpse(world, shipped().mobIndex("starfish"), Rarity::Uncommon, kCentre, player, {player});
    rebuildGrid(world, grid);

    loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
    commands.flush();
    // Taken on the spot. The reference rolls a mob's drops inside the very
    // player step that then tests pickups -- resolvePlayerPetals kills it and
    // resolvePlayerItemPickups runs a few lines later in the same function --
    // so a magnet flower standing on its own kill collects the item before any
    // snapshot could have carried it. Holding the drop back for a tick would
    // be a different game: it is the pickup CUE, which carries the drop's
    // position and look, that gives the client something to animate.
    CHECK(!loot.pickups().empty());
    CHECK_EQ(liveDrops(world).size(), std::size_t(0));

    // ...and it is taken exactly once: the second pass finds nothing left.
    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 40.0, net::kTickSeconds, commands, events);
    commands.flush();
    CHECK_EQ(loot.pickups().size(), std::size_t(0));
}

// Check that a fresh drop is not taken from another map.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_fresh_drop_is_not_taken_from_another_map) {
    // The fresh pass walks this tick's drops directly rather than through the
    // broadphase, which files every drop under its realm -- so the realm is
    // tryCollect's own test to make. Without it, a contributor standing at
    // the corpse's coordinates on ANOTHER map (one who changed map on the
    // tick of the kill) took its copy from there.
    const std::uint16_t starfish = shipped().mobIndex("starfish");
    // Kill the once.
    // Callback time O(T), space O(S) (including makeCorpse() and run()).
    const auto killOnce = [&](Realm flowerRealm, std::size_t& pickups, std::size_t& left) {
        World world;
        CommandBuffer commands{world};
        SpatialGrid grid;
        ShippedLoot loot;
        EventQueue events;
        Rng rng(23);
        const Entity player = makePlayer(world, kCentre, 500.0, 1);
        world.get<Transform>(player).realm = flowerRealm;
        // Uncommon guarantees something to take.
        makeCorpse(world, starfish, Rarity::Uncommon, kCentre, player, {player});
        loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
        commands.flush();
        pickups = loot.pickups().size();
        left = liveDrops(world).size();
    };

    std::size_t pickups = 0;
    std::size_t left = 0;
    killOnce(Realm::Arena, pickups, left);
    CHECK_EQ(pickups, std::size_t(0));
    CHECK(left > 0);

    // The control: the same flower on the corpse's own map collects on the
    // spot, so it was the map, and only the map, that stopped it above.
    killOnce(Realm::Overworld, pickups, left);
    CHECK(pickups > 0);
}

// Check that the pickup cue carries the drops look not just its ID.
// Time O(events + T), space O(S).
TEST(the_pickup_cue_carries_the_drops_look_not_just_its_id) {
    // The cue is the ONLY thing a same-tick pickup leaves behind: the entity
    // is created and destroyed inside one tick, so no snapshot ever carried
    // it and the client has never heard of that net id. A cue naming only the
    // id is unplayable for exactly the flowers that collect the most -- an
    // apex observer alone reaches 437 units -- and an unplayable cue is what
    // "mobs stopped dropping loot" looks like from the seat.
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(2201);
    NetIdAllocator ids;
    loot.netIds = &ids;

    const Entity player = makePlayer(world, kCentre, 500.0, 7);
    (void)player;
    const std::uint16_t rose = shipped().petalIndex("rose");
    const Entity drop =
        loot.spawnDrop(world, rose, Rarity::Epic, kCentre, Realm::Overworld, {});
    CHECK(drop != NULL_ENTITY);
    const std::uint32_t dropNetId = world.get<NetId>(drop).value;
    rebuildGrid(world, grid);

    loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
    commands.flush();

    const WireEvent* cue = nullptr;
    for (const WireEvent& event : events.events()) {
        if (event.kind == net::EventKind::PickedUp) cue = &event;
    }
    CHECK(cue != nullptr);
    if (cue == nullptr) return;
    CHECK_EQ(cue->netId, dropNetId);
    CHECK_EQ(cue->otherNetId, std::uint32_t(7));
    CHECK_EQ(cue->position.x, kCentre.x);
    CHECK_EQ(cue->position.y, kCentre.y);
    // The look: the petal index in `amount` and the tier in `flag`, the two
    // fixed fields this kind has no other use for.
    CHECK_EQ(static_cast<std::uint16_t>(cue->amount), rose);
    CHECK_EQ(static_cast<int>(cue->flag), rarityIndex(Rarity::Epic));
}

// Check that the pickup callback sees what the list sees.
// Time O(T), space O(S) (including spawnDrop() and petalIndex()).
TEST(the_pickup_callback_sees_what_the_list_sees) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(23);

    std::vector<LootSystem::Pickup> seen;
    // Respond to the pickup event.
    // Callback time O(1), space O(1) (amortized).
    loot.onPickup = [&](const LootSystem::Pickup& p) { seen.push_back(p); };

    const Entity player = makePlayer(world, kCentre);
    loot.spawnDrop(world, shipped().petalIndex("rose"), Rarity::Epic, kCentre, Realm::Overworld, {});
    rebuildGrid(world, grid);
    loot.run(world, grid, shipped(), rng, 0.0, 0.0, commands, events);
    commands.flush();

    CHECK_EQ(seen.size(), std::size_t(1));
    CHECK_EQ(seen.front().player, player);
    CHECK_EQ(seen.front().rarity, Rarity::Epic);
    CHECK_EQ(loot.pickups().size(), seen.size());

    // The list is per-run, not cumulative: a runtime that drains it every tick
    // must never be handed yesterday's pickups again.
    loot.run(world, grid, shipped(), rng, 40.0, 0.0, commands, events);
    CHECK_EQ(loot.pickups().size(), std::size_t(0));
}

// Check that a dead contributor is still credited but a non player is not.
// Time O(drops + T), space O(S).
TEST(a_dead_contributor_is_still_credited_but_a_non_player_is_not) {
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    ShippedLoot loot;
    EventQueue events;
    Rng rng(24);

    const Entity player = makePlayer(world, kCentre + Vec2{5000, 0});
    const Entity turret = world.create();   // something that damages but is not a player
    world.add<MobTag>(turret);

    const Entity corpse = makeCorpse(world, shipped().mobIndex("starfish"), Rarity::Uncommon, kCentre,
                                     player, {player, turret});
    (void)corpse;
    loot.run(world, grid, shipped(), rng, 0.0, net::kTickSeconds, commands, events);
    commands.flush();

    // Every drop is reserved for the player alone.
    const std::vector<Entity> drops = liveDrops(world);
    CHECK(!drops.empty());
    for (const Entity drop : drops) {
        CHECK_EQ(world.get<DropItem>(drop).eligible.size(), std::size_t(1));
        CHECK_EQ(world.get<DropItem>(drop).eligible.front().body, player);
    }
}

// ---------------------------------------------------------------------------
// Bands that name their mobs
// ---------------------------------------------------------------------------
//
// The map does not only say which TIER belongs where. A band may name a mob
// outright, and that is the only way the SPAWNER puts down a mob the group
// roll refuses: `target_dummy` is in no group and is marked neverAmbient, so in
// the fixture world below the dummy bands are the whole of its existence. (In
// the shipped world the jungle's DPS row is map NPCs instead, and the console
// can place one with spawn_npc or spawn.) A parser that keeps the tier and
// drops the name leaves the DPS row unbuilt and nothing else about the world
// looks wrong.

namespace {

// Load the shipped maps.
// Time O(T), space O(S).
const WorldMaps& shippedMaps() {
    // Get the maps.
    // Callback time O(bytes + T), space O(S) (including dataDir() and load()).
    static const WorldMaps maps = [] {
        WorldMaps m;
        std::string error;
        // The staged directory: the only one that has the maps in it, and the
        // one the server loads them from (test_data.h finds it by its manifest).
        const std::string& dir = testsupport::dataDir();
        if (!m.load(dir, nullptr, error)) {
            std::fprintf(stderr, "[test] the shipped maps did not load: %s\n", error.c_str());
        }
        return m;
    }();
    return maps;
}

// ---------------------------------------------------------------------------
// An AUTHORED map, written here
// ---------------------------------------------------------------------------
//
// The shipped maps carry bands and regions of their own, but those are the
// author's to rebalance, and a spawner test that read its coverage out of them
// would move every time the author did. So the bands these tests need are
// authored here instead, in the same Tiled shape a map file has.
//
// They started as a port: world.tmj once carried two hundred bands, nine
// regions and nine target-dummy rows, and every test below read its coverage
// out of the game's own content. Everything those tests pinned is still true
// of the SPAWNER. The map is a single cell and its objects are laid out over
// sixty thousand units, because MapData reads the annotations and the Sim
// brings its own flat terrain -- the tile layer is a formality.

/// Writes `body` to `name` in this process's own scratch directory (see
/// test_data.h), with the minimal tileset every map must name beside it, and
/// returns the path. The directory is left behind, a handful of small files,
/// so a failed run can be read back.
/// Write the Tiled fixture.
/// Time O(bytes + iterations), space O(bytes).
std::string writeTiledFixture(const std::string& name, const std::string& body) {
    const std::string dir =
        testsupport::tempDir("flix-spawn-fixture-" + std::to_string(::getpid()));
    testsupport::writeText(dir + "/fixture.tsj", R"({"name": "fixture", "type": "tileset", "version": "1.10",
 "tilewidth": 300, "tileheight": 300, "tilecount": 1, "columns": 0,
 "grid": {"orientation": "orthogonal", "width": 300, "height": 300},
 "tiles": [{"id": 0, "image": "tiles/grass_c_0.svg", "imagewidth": 300, "imageheight": 300}]})");
    const std::string path = dir + "/" + name;
    testsupport::writeText(path, body);
    return path;
}

/// The 1x1 map body every fixture here shares: one empty cell, one tileset,
/// whatever `spawns` objects the caller wrote, and whatever MAP properties it
/// wants (a `defaultMobGroup`, for the tests about a band with no roster of
/// its own).
/// Build the test map body.
/// Time O(bytes), space O(bytes).
std::string fixtureMapBody(const std::string& spawns, const std::string& properties = {}) {
    std::string out = R"({
      "type": "map", "orientation": "orthogonal", "infinite": false,
      "width": 1, "height": 1, "tilewidth": 256, "tileheight": 256,)";
    if (!properties.empty()) out += "\n      \"properties\": [" + properties + "],";
    out += R"(
      "tilesets": [{"firstgid": 1, "source": "fixture.tsj"}], "layers": [
        {"type": "tilelayer", "name": "ground", "width": 1, "height": 1, "data": [0]},
        {"type": "objectgroup", "name": "spawns", "objects": [)" + spawns + R"(]}
      ]})";
    return out;
}

/// One `spawn` object: a rectangle, an optional DIFFICULTY, and a distribution.
/// No difficulty makes it a mob REGION rather than a band -- difficulty zero is
/// a band of commons, which is why the marker for "no difficulty" is a missing
/// property rather than a zero.
/// Spawn the object.
/// Time O(bytes), space O(bytes).
std::string spawnObject(int id, double x, double y, double w, double h, bool hasDifficulty,
                        double difficulty, const std::string& mobs, bool singular = false) {
    std::string out = "{\"id\": " + std::to_string(id) + ", \"class\": \"spawn\", \"x\": " +
                      std::to_string(x) + ", \"y\": " + std::to_string(y) + ", \"width\": " +
                      std::to_string(w) + ", \"height\": " + std::to_string(h) +
                      ", \"properties\": [";
    if (hasDifficulty) {
        out += "{\"name\": \"difficulty\", \"type\": \"float\", \"value\": " +
               std::to_string(difficulty) + "},";
    }
    // Written the way Tiled writes a checkbox, and only when it is ticked: the
    // loader reads the flag by presence-then-value, so a fixture that always
    // emitted `false` would not exercise the same path as an authored map.
    if (singular) out += "{\"name\": \"singular\", \"type\": \"bool\", \"value\": true},";
    out += "{\"name\": \"mobs\", \"type\": \"string\", \"value\": \"" + mobs + "\"}]}";
    return out;
}

/// The DPS row's difficulties: the one difficulty per tier at which that tier
/// is EXACTLY what the ground grows (an integer tier value, so the blend is one
/// tier with no fraction in it). Nine rungs, common through eternal -- apex is
/// the top of the curve and a tenth dummy would need a difficulty past the
/// clamp.
inline constexpr int kDummyRowRungs = 9;
// Get the dummy row difficulties.
// Time O(1), space O(1).
const std::array<double, kDummyRowRungs>& dummyRowDifficulties() {
    // Check the database table.
    // Callback time O(1), space O(1).
    static const std::array<double, kDummyRowRungs> table = [] {
        std::array<double, kDummyRowRungs> out{};
        for (int i = 0; i < kDummyRowRungs; ++i) {
            out[static_cast<std::size_t>(i)] = difficultyForTierValue(i);
        }
        return out;
    }();
    return table;
}
/// A `spawn` object with no difficulty: a mob region.
/// Get the region object.
/// Time O(bytes), space O(bytes).
std::string regionObject(int id, double x, double y, double w, double h,
                         const std::string& mobs) {
    return spawnObject(id, x, y, w, h, false, 0.0, mobs);
}

/// A `spawn` object WITH a difficulty: a band.
/// Get the band object.
/// Time O(bytes), space O(bytes).
std::string bandObject(int id, double x, double y, double w, double h, double difficulty,
                       const std::string& mobs) {
    return spawnObject(id, x, y, w, h, true, difficulty, mobs);
}

// Create the singular band world.
// Time O(bytes + T), space O(S).
void makeSingularBandWorld(WorldMaps& out, const Rect& band, const std::string& mobs,
                           double difficulty) {
    const std::string path = writeTiledFixture(
        "flix_singular_world.tmj",
        fixtureMapBody(spawnObject(1, band.x, band.y, band.w, band.h, true, difficulty, mobs,
                                   true)));
    MapData map;
    map.setId("singular");
    std::string error;
    if (!map.loadTiled(path, error)) {
        std::fprintf(stderr, "[test] the singular fixture world did not load: %s\n",
                     error.c_str());
    }
    std::remove(path.c_str());
    out.adoptSingle(map);
}

// Create the breeding band world.
// Time O(bytes + T), space O(bytes + S) (amortized).
void makeBreedingBandWorld(WorldMaps& out, const Rect& band, const std::string& mobs,
                           double seconds) {
    std::string object = spawnObject(1, band.x, band.y, band.w, band.h, true, 0.0, mobs);
    const std::size_t at = object.find("{\"name\": \"mobs\"");
    object.insert(at, "{\"name\": \"respawnSeconds\", \"type\": \"float\", \"value\": " +
                          std::to_string(seconds) + "},");
    const std::string path =
        writeTiledFixture("flix_breeding_world.tmj", fixtureMapBody(object));
    MapData map;
    map.setId("breeding");
    std::string error;
    if (!map.loadTiled(path, error)) {
        std::fprintf(stderr, "[test] the breeding fixture world did not load: %s\n",
                     error.c_str());
    }
    std::remove(path.c_str());
    out.adoptSingle(map);
}

// Create two band world.
// Time O(bytes + T), space O(bytes + S).
void makeTwoBandWorld(WorldMaps& out, const Rect& first, double firstDifficulty,
                      const Rect& second, double secondDifficulty) {
    const std::string objects =
        bandObject(1, first.x, first.y, first.w, first.h, firstDifficulty, "bee 100%") + "," +
        bandObject(2, second.x, second.y, second.w, second.h, secondDifficulty, "bee 100%");
    const std::string path = writeTiledFixture("flix_two_band_world.tmj", fixtureMapBody(objects));
    MapData map;
    map.setId("two_bands");
    std::string error;
    if (!map.loadTiled(path, error)) {
        std::fprintf(stderr, "[test] the two-band fixture world did not load: %s\n",
                     error.c_str());
    }
    std::remove(path.c_str());
    out.adoptSingle(map);
}

// Create the banded world.
// Time O(bands * bytes + T), space O(bytes + S).
void makeBandedWorld(WorldMaps& out, const std::vector<Rect>& bands, const std::string& mobs,
                     double difficulty) {
    std::string objects;
    int id = 1;
    for (const Rect& band : bands) {
        if (!objects.empty()) objects += ",";
        objects += bandObject(id++, band.x, band.y, band.w, band.h, difficulty, mobs);
    }
    const std::string path = writeTiledFixture("flix_banded_world.tmj", fixtureMapBody(objects));
    MapData map;
    map.setId("banded");
    std::string error;
    if (!map.loadTiled(path, error)) {
        std::fprintf(stderr, "[test] the banded fixture world did not load: %s\n", error.c_str());
    }
    std::remove(path.c_str());
    out.adoptSingle(map);
}

// Get the band target.
// Time O(1), space O(1).
int bandTarget(const Rect& bounds) {
    // Parenthesised exactly as SpawnSystem::rebuildZones has it -- density
    // times AREA -- because the two associations round differently: a 6000-unit
    // square comes out 90 one way and 90.000000000000014 (so 91 after the
    // ceiling) the other, and this figure is compared against a live count.
    return std::max(1, static_cast<int>(std::ceil(kTargetMobDensity * (bounds.w * bounds.h))));
}

// Get the first band centre.
// Time O(elements), space O(1).
Vec2 firstBandCentre(const MapData& map) {
    for (const MapElement& element : map.elements()) {
        if (!element.isSpawnBand()) continue;
        return {element.bounds.x + element.bounds.w * 0.5,
                element.bounds.y + element.bounds.h * 0.5};
    }
    return {};
}

/// The authored overworld the band tests run against.
///
///   * a mob REGION over the whole world, naming the ant hell's roster;
///   * a big difficulty-0 band in the top-left, with one target-dummy band per
///     rung nested inside it -- the DPS row, which is the one thing on the map
///     that is spawned because a band NAMES it rather than because a group
///     rolled it;
///   * a difficulty-66 hornet band (legendary ground), so a named row exists at
///     a tier the difficulty-0 ground around it would never produce;
///   * a difficulty-83 and a difficulty-100 plot -- mythic and ultra ground --
///     well away from the region test's viewer, so one test's high-tier mobs
///     are not another's neighbourhood.
/// Get the authored map.
/// Time O(T), space O(S).
const MapData& authoredMap() {
    // Get the map.
    // Callback time O(bytes + T), space O(bytes + S).
    static const MapData map = [] {
        std::string objects = regionObject(1, 0, 0, 60000, 60000, "ant_hell 100%");
        objects += "," + bandObject(2, 1000, 1000, 16000, 16000, 0.0, "");
        // One dummy band per rung of the ladder, in a row inside the band
        // above. The difficulties are the curve's own:
        // dummyRowDifficulties()[i] is the difficulty whose tier value is
        // exactly i, so that band grows nothing but tier i.
        int id = 10;
        for (int i = 0; i < kDummyRowRungs; ++i) {
            objects += "," + bandObject(id++, 1500.0 + i * 1600.0, 1500.0, 1200.0, 1200.0,
                                        dummyRowDifficulties()[static_cast<std::size_t>(i)],
                                        "target_dummy 100%");
        }
        objects += "," + bandObject(30, 2000, 8000, 6000, 6000,
                                    difficultyForTierValue(rarityIndex(Rarity::Legendary)),
                                    "hornet 100%");
        // kCentre (30000, 30000) is inside the first of these, so the
        // neighbourhood tests have a band over them.
        objects += "," + bandObject(40, 24000, 24000, 12000, 12000,
                                    difficultyForTierValue(rarityIndex(Rarity::Mythic)), "");
        objects += "," + bandObject(41, 46000, 2000, 10000, 10000, 100.0, "");

        const std::string path = writeTiledFixture("authored.tmj", fixtureMapBody(objects));
        MapData out;
        out.setId("authored");
        std::string error;
        if (!out.loadTiled(path, error)) {
            std::fprintf(stderr, "[test] the authored fixture map did not load: %s\n",
                         error.c_str());
        }
        std::remove(path.c_str());
        return out;
    }();
    return map;
}

// Get the authored maps.
// Time O(T), space O(S).
const WorldMaps& authoredMaps() {
    // Get the maps.
    // Callback time O(T), space O(S) (including adoptSingle() and authoredMap()).
    static const WorldMaps maps = [] {
        WorldMaps m;
        m.adoptSingle(authoredMap());
        return m;
    }();
    return maps;
}

/// Every band row that names a mob, so the test asserts against the map
/// rather than against a hard-coded list that the map is free to outgrow.
struct NamedRow {
    Rect bounds;
    double difficulty = 0.0;
    std::string mobType;
};

// Get the named band rows.
// Time O(n^3 + T), space O(elements * mobs + bytes + S) (amortized).
std::vector<NamedRow> namedBandRows() {
    std::vector<NamedRow> rows;
    for (const MapElement& element : authoredMap().elements()) {
        if (!element.isSpawnBand()) continue;
        for (const ZoneMobEntry& entry : element.mobDistribution) {
            // A row is a group or a mob; only the mobs are of interest here.
            if (shipped().mobGroupIndex(entry.name) != kInvalidIndex) continue;
            rows.push_back(NamedRow{element.bounds, element.difficulty, entry.name});
        }
    }
    return rows;
}

} // namespace

// Check that a band keeps the mob it names.
// Time O(rows + T), space O(S) (including authoredMap() and namedBandRows()).
TEST(a_band_keeps_the_mob_it_names) {
    if (!authoredMap().loaded()) {
        ::testing::reportFailure(__FILE__, __LINE__, "the authored fixture map did not load");
        return;
    }
    const std::vector<NamedRow> rows = namedBandRows();
    // Nine dummy rows plus the legendary-ground hornets. A parser that drops
    // the name leaves this at zero, which is exactly the bug this guards.
    CHECK(rows.size() >= 10);

    int dummyRows = 0;
    for (const NamedRow& row : rows) {
        if (row.mobType == "target_dummy") ++dummyRows;
    }
    CHECK_EQ(dummyRows, 9);
}

// Check that the dummy bands actually build the DPS row.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_dummy_bands_actually_build_the_dps_row) {
    if (!authoredMap().loaded()) {
        ::testing::reportFailure(__FILE__, __LINE__, "the authored fixture map did not load");
        return;
    }
    const std::uint16_t dummy = shipped().mobIndex("target_dummy");
    CHECK(dummy != kInvalidIndex);
    // The premise of the whole mechanism: the group roll will never produce
    // one, so if the band does not, nothing does.
    CHECK(shipped().mob(dummy).neverAmbient);
    CHECK(shipped().mob(dummy).groups.empty());

    Sim sim;
    sim.spawner.worldMaps = &authoredMaps();

    // Standing in the common dummy band, which sits inside the big common
    // spawn band: two bands over one square, and the inner one has to be the
    // one that answers for what grows there.
    // Get the band.
    // Callback time O(rows + T), space O(S) (including namedBandRows()).
    const Rect band = [&] {
        for (const NamedRow& row : namedBandRows()) {
            if (row.mobType == "target_dummy") return row.bounds;
        }
        return Rect{};
    }();
    const Vec2 at{band.x + band.w * 0.5, band.y + band.h * 0.5};

    const std::vector<Vec2> players{at};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    int dummies = 0;
    std::vector<Rarity> tiers;
    std::vector<Vec2> where;
    Query<MobTag, MobType, Transform> mobs{sim.world};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity, MobTag&, MobType& type, Transform& transform) {
        if (type.configIndex != dummy) return;
        ++dummies;
        tiers.push_back(type.rarity);
        where.push_back(transform.position);
    });
    CHECK(dummies > 0);
    CHECK_EQ(dummyRowDifficulties().size(), std::size_t{kDummyRowRungs});

    // Permanent and unkillable, so a duplicate would stand there forever: one
    // of each rarity per section, no more.
    for (std::size_t i = 0; i < tiers.size(); ++i) {
        for (std::size_t j = i + 1; j < tiers.size(); ++j) {
            if (tiers[i] == tiers[j]) {
                ::testing::reportFailure(__FILE__, __LINE__,
                                         std::string("two ") + rarityName(tiers[i]) +
                                             " dummies: " + std::to_string(where[i].x) + "," +
                                             std::to_string(where[i].y) + " and " +
                                             std::to_string(where[j].x) + "," +
                                             std::to_string(where[j].y));
            }
        }
    }

    // And every tier is one a dummy band's DIFFICULTY actually produces. The
    // dummy bands between them cover common..eternal and the viewport sampled
    // above overlaps several, so the set is wider than one band -- but a tier
    // no band's difficulty can reach would fall outside it, and each of these
    // bands sits on an exact rung of the curve, so its blend is one tier with
    // no fraction in it.
    std::vector<Rarity> declared;
    for (const NamedRow& row : namedBandRows()) {
        if (row.mobType != "target_dummy") continue;
        const TierMix mix = tierMixForDifficulty(row.difficulty);
        declared.push_back(mix.lower);
        if (mix.upperChance > 0.0) declared.push_back(mix.upper);
    }
    for (const Rarity tier : tiers) {
        CHECK(std::find(declared.begin(), declared.end(), tier) != declared.end());
    }
}

// Check that a target dummy is smaller than the wild mob of its tier.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_target_dummy_is_smaller_than_the_wild_mob_of_its_tier) {
    const std::uint16_t dummy = shipped().mobIndex("target_dummy");
    if (dummy == kInvalidIndex) return;

    // A common dummy matches a common mob exactly; by eternal it is three
    // quarters of one. Straight tier scaling turns the top of the DPS row into
    // a wall, which is why the reference ramps it (src/mobs.ts:212).
    Sim sim;
    Rng rng(99);
    const Entity common =
        sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), dummy, Rarity::Common,
                             kCentre, Realm::Overworld, 0.0, rng);
    const Entity eternal =
        sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), dummy, Rarity::Eternal,
                             kCentre + Vec2{4000.0, 0.0}, Realm::Overworld, 0.0, rng);
    CHECK(common != NULL_ENTITY);
    CHECK(eternal != NULL_ENTITY);

    CHECK_NEAR(sim.world.get<MobType>(common).sizeJitter, 1.0, 1e-12);
    CHECK_NEAR(sim.world.get<MobType>(eternal).sizeJitter, 0.75, 1e-12);
    CHECK_NEAR(sim.world.get<Body>(eternal).radius,
               shipped().mobStats(dummy, Rarity::Eternal).radius * 0.75, 1e-9);
}

// ---------------------------------------------------------------------------
// Zone mob distributions
// ---------------------------------------------------------------------------
//
// A zone says WHAT it spawns as weighted rows of section presets and named
// mobs. These drive the whole path -- the authored string, through the Tiled
// map, into MapData, into a running spawn pass -- because the parser agreeing
// with itself proves nothing about which mobs come out.

namespace {

/// Writes a one-zone Tiled map whose spawn polygon covers a 14000-unit square,
/// carrying `distribution` verbatim as its `mobs` property. Difficulty 0, so
/// every mob it grows is a common and these tests are about WHICH mob. Same one-cell
/// shape as fixtureMapBody() above -- a map must name a tileset and carry a
/// tile layer to be a map, and the Sim brings its own flat terrain.
/// Write the zone map.
/// Time O(bytes + iterations), space O(bytes).
std::string writeZoneMap(const std::string& name, const std::string& distribution) {
    const std::string polygon =
        R"({"id": 1, "class": "spawn", "x": 2000, "y": 2000,
            "polygon": [{"x":0,"y":0},{"x":14000,"y":0},{"x":14000,"y":14000},{"x":0,"y":14000}],
            "properties": [
              {"name": "difficulty", "type": "int", "value": 0},
              {"name": "mobs", "type": "string", "value": ")" + distribution + R"("}
            ]})";
    return writeTiledFixture(name, fixtureMapBody(polygon));
}

/// Every ambient mob a band has put on the map, by config id: the entities and
/// the records alike. Which of the two a given mob is right now is a fact about
/// where the flower is standing, not about what the band grows.
/// Get the spawned mob IDs.
/// Time O(items + mobs + T), space O(items + S) (amortized).
std::vector<std::string> spawnedMobIds(Sim& sim) {
    std::vector<std::string> ids;
    Query<MobTag, MobType> mobs{sim.world};
    // Collect matching mobs.
    // Callback time O(T), space O(S) (including shipped()).
    mobs.each([&](Entity, MobTag&, MobType& type) {
        ids.push_back(shipped().mob(type.configIndex).id);
    });
    for (const SpawnSystem::LatentSite& site : sim.latent()) {
        ids.push_back(shipped().mob(site.mobIndex).id);
    }
    return ids;
}

} // namespace

// Check that a zone that names a mob spawns only that mob.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_zone_that_names_a_mob_spawns_only_that_mob) {
    const std::string path = writeZoneMap("flix_zone_named.tmj", "hornet 100%");
    MapData map;
    std::string error;
    if (!map.loadTiled(path, error) || map.elements().size() != 1) {
        std::fprintf(stderr, "[test] %s did not load: %s\n", path.c_str(), error.c_str());
        CHECK(false);
        return;
    }
    CHECK(map.elements()[0].mobDistribution.size() == 1);

    Sim sim;
    WorldMaps maps;
    maps.adoptSingle(map);
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{{9000, 9000}};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    const std::vector<std::string> ids = spawnedMobIds(sim);
    CHECK(!ids.empty());
    for (const std::string& id : ids) CHECK_EQ(id, std::string("hornet"));
    std::remove(path.c_str());
}

// Check that a zone group borrows another biomes roster.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_zone_group_borrows_another_biomes_roster) {
    // The zone sits in the top-left corner, and asks for the Ocean. This is
    // the whole point of a group: mobs.json's groups are a palette a band can
    // draw from, rather than nine places the mobs are stuck in.
    const std::string path = writeZoneMap("flix_zone_group.tmj", "ocean 100%");
    MapData map;
    std::string error;
    if (!map.loadTiled(path, error) || map.elements().empty()) {
        std::fprintf(stderr, "[test] %s did not load: %s\n", path.c_str(), error.c_str());
        CHECK(false);
        return;
    }
    CHECK_EQ(map.elements()[0].mobDistribution[0].name, std::string("ocean"));
    const std::uint16_t ocean = shipped().mobGroupIndex("ocean");
    CHECK(ocean != kInvalidIndex);

    Sim sim;
    WorldMaps maps;
    maps.adoptSingle(map);
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{{9000, 9000}};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    const std::vector<std::string> ids = spawnedMobIds(sim);
    CHECK(!ids.empty());
    // Ocean's roster, and none of the Garden's -- a bee here would mean the
    // group was ignored and something else rolled instead.
    for (const std::string& id : ids) {
        const std::uint16_t index = shipped().mobIndex(id);
        CHECK(index != kInvalidIndex);
        bool member = false;
        for (const MobGroupMember& entry : shipped().mob(index).groups) member |= entry.group == ocean;
        CHECK(member);
    }
    std::remove(path.c_str());
}

// Check that a distribution splits in roughly the authored proportion.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_distribution_splits_in_roughly_the_authored_proportion) {
    // 80/20, over enough spawns that a working split cannot look like a broken
    // one. The bound is loose on purpose: this is asserting that the weights
    // are honoured at all, not pinning the RNG.
    const std::string path = writeZoneMap("flix_zone_split.tmj", "hornet 80% bee 20%");
    MapData map;
    std::string error;
    if (!map.loadTiled(path, error) || map.elements().empty()) {
        std::fprintf(stderr, "[test] %s did not load: %s\n", path.c_str(), error.c_str());
        CHECK(false);
        return;
    }

    Sim sim;
    WorldMaps maps;
    maps.adoptSingle(map);
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{{9000, 9000}};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    int hornets = 0;
    int bees = 0;
    for (const std::string& id : spawnedMobIds(sim)) {
        if (id == "hornet") ++hornets;
        else if (id == "bee") ++bees;
        else CHECK_EQ(id, std::string("hornet"));   // nothing else may appear
    }
    CHECK(hornets + bees > 20);
    CHECK(hornets > bees);
    std::remove(path.c_str());
}

// ---------------------------------------------------------------------------
// Realm isolation
// ---------------------------------------------------------------------------
//
// Every map is its own coordinate space. A band on a biome map is stocked for
// the flower standing on THAT map, through that map's own walls, and the
// overworld's own census never reads another map's numbers as its own. Each of these pins one place the spawner used to compare positions
// across realms.

namespace {

/// writeZoneMap()'s band -- one common band naming hornets over
/// (2000,2000)-(16000,16000) -- loaded as `realm`.
/// Load the hornet band with the chosen settings.
/// Time O(bytes + T), space O(S) (including writeZoneMap() and loadTiled()).
bool loadHornetBandAs(const std::string& name, Realm realm, MapData& out) {
    const std::string path = writeZoneMap(name, "hornet 100%");
    std::string error;
    const bool ok = out.loadTiled(path, error, realm) && out.elements().size() == 1;
    if (!ok) std::fprintf(stderr, "[test] %s did not load: %s\n", path.c_str(), error.c_str());
    std::remove(path.c_str());
    return ok;
}

/// A flat, open `side`-tile grid installed as `realm`'s map.
/// Install the open grid.
/// Time O(T), space O(S) (including setTiles()).
void installOpenGrid(Terrain& terrain, Realm realm, int side) {
    std::vector<std::uint8_t> tiles(static_cast<std::size_t>(side) * side,
                                    static_cast<std::uint8_t>(Tile::Open));
    CHECK(terrain.setTiles(tiles, side, side, realm));
}

// Get the mobs in realm.
// Time O(mobs), space O(1).
int mobsInRealm(World& world, Realm realm) {
    int n = 0;
    Query<MobTag, Transform> mobs{world};
    // Inspect each mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity, MobTag&, Transform& t) { n += t.realm == realm ? 1 : 0; });
    return n;
}

} // namespace

// Check that the border band is measured against the maps own extent.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_border_band_is_measured_against_the_maps_own_extent) {
    // The band of ground along the map edge is off limits to spawning: a mob
    // standing in it is half inside the boundary wall. It is a fraction of the
    // MAP's size, and the map says what that is.
    //
    // This used to be measured against a compile-time 60000-unit square, which
    // was the overworld's size when there was only ever one shape of overworld.
    // The shipped map was 19200 units across then, so the right and bottom
    // bands sat forty thousand units outside the world and never rejected
    // anything -- mobs spawned flush against those two walls while the left
    // and top were correctly refused. A small map makes it obvious: here the
    // whole map is 24 tiles, so the far band is most of the way across an old
    // constant's idea of the world.
    Sim sim;
    const int side = 24;
    installOpenGrid(sim.terrain, Realm::Overworld, side);
    const Vec2 extent = sim.terrain.realmExtent(Realm::Overworld);
    CHECK_NEAR(extent.x, side * kTileSize, 1e-6);

    // One band over the whole little map, so there is something to place at
    // all: the question here is WHERE a band fill may put a mob, not what.
    WorldMaps maps;
    makeBandedWorld(maps, {Rect{0.0, 0.0, extent.x, extent.y}}, "garden 100%");
    sim.spawner.worldMaps = &maps;

    // Flowers hugging the FAR two walls, which is the half of the band an
    // oversized constant stops guarding -- the near walls are refused either
    // way and are the control.
    std::vector<Vec2> players;
    for (int i = 1; i <= 3; ++i) {
        players.push_back({extent.x - 150.0, extent.y * i / 4.0});
        players.push_back({extent.x * i / 4.0, extent.y - 150.0});
    }
    for (int i = 0; i < 600; ++i) sim.tick(players);

    int placed = 0;
    int inNearBand = 0;
    int inFarBand = 0;
    // Build the judge.
    // Callback time O(1), space O(1).
    const auto judge = [&](Vec2 at) {
        ++placed;
        if (at.x < kWorldBoundaryThreshold || at.y < kWorldBoundaryThreshold) ++inNearBand;
        if (at.x > extent.x - kWorldBoundaryThreshold ||
            at.y > extent.y - kWorldBoundaryThreshold) {
            ++inFarBand;
        }
    };
    Query<MobTag, Transform> mobs{sim.world};
    // Inspect each mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity e, MobTag&, Transform& transform) {
        if (transform.realm != Realm::Overworld) return;
        // What the BAND placed. A nest's escorts ring the nest and a long mob's
        // segments trail its head, so neither is a point this pass ever sampled
        // -- and a centipede reversing into the edge wall is movement, not
        // placement.
        if (sim.isChildOfAPlacedMob(e)) return;
        judge(transform.position);
    });
    // The records too, and they are the larger half: the rule under test is
    // about where a band may SAMPLE, and most of what it samples never becomes
    // an entity while one flower stands there.
    for (const SpawnSystem::LatentSite& site : sim.latent()) judge(site.position);
    // Enough mobs that an empty far band means the rule held rather than that
    // nothing was placed at all.
    CHECK(placed >= 40);
    CHECK_EQ(inNearBand, 0);
    CHECK_EQ(inFarBand, 0);

}

// Check that a band on another map is stocked through that maps own terrain.
// Time O(rows * columns + mobs + T), space O(S) (amortized).
TEST(a_band_on_another_map_is_stocked_through_that_maps_own_terrain) {
    // Two maps with the SAME band at the SAME numbers: the overworld's and a
    // second map's. The flower stands on the second map; only its band may
    // fill, and it must fill through the second map's grid -- the overworld
    // is walled over under those numbers, which used to starve it.
    const Realm other = worldRealm(1);
    MapData overworld;
    MapData second;
    if (!loadHornetBandAs("flix_band_realm0.tmj", Realm::Overworld, overworld) ||
        !loadHornetBandAs("flix_band_realm1.tmj", other, second)) {
        CHECK(false);
        return;
    }
    std::vector<MapData> maps;
    maps.push_back(std::move(overworld));
    maps.push_back(std::move(second));
    WorldMaps worldMaps;
    worldMaps.adoptMaps(std::move(maps));
    CHECK(worldMaps.forRealm(other) != nullptr);

    Sim sim;
    sim.spawner.worldMaps = &worldMaps;
    // The band is the square 2000..16000 on each axis (writeZoneMap). The
    // second map is open ground a little over 18000 units across, so the band
    // fits inside it with room to spare -- counted in tiles of whatever size a
    // tile is, so a change of cell size cannot shrink the map under the band.
    installOpenGrid(sim.terrain, other, static_cast<int>(std::ceil(18000.0 / kTileSize)));
    // The overworld under the whole band is solid: every tile from the one
    // holding the band's near edge to the one past its far edge, so no strip
    // of open overworld is left under it for a fill that sampled the wrong
    // map's grid to find.
    const int firstWall = static_cast<int>(std::floor(2000.0 / kTileSize));
    const int lastWall = static_cast<int>(std::ceil(16000.0 / kTileSize));
    for (int ty = firstWall; ty <= lastWall; ++ty) {
        for (int tx = firstWall; tx <= lastWall; ++tx) {
            sim.terrain.setTile(tx, ty, Tile::Solid, Realm::Overworld);
        }
    }
    CHECK(sim.terrain.blocked({9000, 9000}, Realm::Overworld));
    CHECK(!sim.terrain.blocked({9000, 9000}, other));

    const std::vector<RealmPoint> players{{{9000, 9000}, other}};
    for (int i = 0; i < 400; ++i) {
        sim.spawner.run(sim.world, sim.terrain, shipped(), players, sim.rng, sim.now,
                        net::kTickSeconds, sim.commands);
        sim.commands.flush();
        sim.now += net::kTickMillis;
    }

    // Stocked on the second map, and nowhere else: the overworld's band at
    // the same numbers has nobody looking at it.
    CHECK(mobsInRealm(sim.world, other) > 0);
    CHECK_EQ(mobsInRealm(sim.world, Realm::Overworld), 0);

    // Every one on that map's own open ground, inside the band, and spaced
    // against the others placed in the same pass -- the placement record has
    // to carry the realm for that.
    const Rect band = worldMaps.forRealm(other)->elements()[0].bounds;
    std::vector<Vec2> placed;
    Query<MobTag, Transform, Body> mobs{sim.world};
    // Collect matching mobs.
    // Callback time O(points + T), space O(S) (including blocked()).
    mobs.each([&](Entity, MobTag&, Transform& t, Body& body) {
        CHECK(t.realm == other);
        CHECK(!sim.terrain.blocked(t.position, other));
        CHECK(band.contains(t.position));
        for (const Vec2 earlier : placed) {
            CHECK(distance(earlier, t.position) >= body.radius);   // never stacked
        }
        placed.push_back(t.position);
    });

    // And the flower's own presence keeps them: nobody on the overworld means
    // nothing there to recycle, and the band's mobs are near their viewer.
    sim.spawner.run(sim.world, sim.terrain, shipped(), players, sim.rng,
                    sim.now + kMobDespawnDelayMillis + 1000.0, 0.0, sim.commands);
    sim.commands.flush();
    CHECK(mobsInRealm(sim.world, other) > 0);
}


// Check that two biomes may each hold an eternal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(two_biomes_may_each_hold_an_eternal) {
    // The rule is one per BIOME. An eternal in the garden says nothing about
    // the desert, just as each biome's clocks run on their own.
    const Realm other = worldRealm(1);
    MapData overworld;
    MapData second;
    overworld.setId("garden_like");
    second.setId("desert_like");
    if (!loadHornetBandAs("flix_biome_realm0.tmj", Realm::Overworld, overworld) ||
        !loadHornetBandAs("flix_biome_realm1.tmj", other, second)) {
        CHECK(false);
        return;
    }
    CHECK(overworld.biome() != second.biome());
    std::vector<MapData> maps;
    maps.push_back(std::move(overworld));
    maps.push_back(std::move(second));
    WorldMaps worldMaps;
    worldMaps.adoptMaps(std::move(maps));

    Sim sim;
    sim.spawner.worldMaps = &worldMaps;
    installOpenGrid(sim.terrain, other, 60);
    sim.tick({});
    // Both eternal clocks ready, or the spawns below are refused outright.
    CHECK_EQ(sim.spawner.bossClocks().size(), std::size_t(2));
    for (SpawnSystem::BiomeBossClock& clock : sim.spawner.bossClocks()) {
        clock.eternalReadyMillis = 0.0;
    }

    const std::uint16_t bee = shipped().mobIndex("bee");
    const Entity here = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), bee,
                                             Rarity::Eternal, {17000, 17000}, Realm::Overworld,
                                             sim.now, sim.rng);
    const Entity there = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), bee,
                                              Rarity::Eternal, {17000, 17000}, other, sim.now,
                                              sim.rng);
    sim.jump(kPopulationIntervalMillis, {});
    CHECK(sim.world.isAlive(here));
    CHECK(sim.world.isAlive(there));

    // A second one on the SAME map is still the extra.
    const Entity extra = sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), bee,
                                              Rarity::Eternal, {15000, 15000}, other, sim.now,
                                              sim.rng);
    sim.jump(kPopulationIntervalMillis, {});
    CHECK(sim.world.isAlive(here));
    CHECK(sim.world.isAlive(there));
    CHECK(!sim.world.isAlive(extra));
}

// Check that a flower on another map does not stock the overworld at its numbers.
// Time O(T), space O(S) (including loadHornetBandAs() and adoptMaps()).
TEST(a_flower_on_another_map_does_not_stock_the_overworld_at_its_numbers) {
    // The overworld's band alone, and a flower standing at the band's numbers
    // on a map that has no band at all: nothing may spawn anywhere.
    MapData overworld;
    if (!loadHornetBandAs("flix_band_only_realm0.tmj", Realm::Overworld, overworld)) {
        CHECK(false);
        return;
    }
    const Realm other = worldRealm(1);
    std::vector<MapData> maps;
    maps.push_back(std::move(overworld));
    maps.push_back(MapData{});
    WorldMaps worldMaps;
    worldMaps.adoptMaps(std::move(maps));

    Sim sim;
    sim.spawner.worldMaps = &worldMaps;
    installOpenGrid(sim.terrain, other, 60);
    const std::vector<RealmPoint> players{{{9000, 9000}, other}};
    for (int i = 0; i < 200; ++i) {
        sim.spawner.run(sim.world, sim.terrain, shipped(), players, sim.rng, sim.now,
                        net::kTickSeconds, sim.commands);
        sim.commands.flush();
        sim.now += net::kTickMillis;
    }
    CHECK_EQ(sim.mobCount(), 0);
}

// Check that a hard band is where every boss in the world comes from.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_hard_band_is_where_every_boss_in_the_world_comes_from) {
    // THE INVARIANT that replaced the boss pass. There is no scheduler keeping
    // one ultra alive in the world and one super per section any more: a band's
    // DIFFICULTY is the only thing that produces a high-tier mob, so a
    // difficulty-200 band is full of supers and a map with no hard band has no
    // bosses at all. Those two rules cannot coexist with a pass that rations
    // one ultra to the whole world, which is why the pass is gone.
    //
    // Also checks what became of the ANNOUNCEMENT: a band that grows nothing
    // but supers grows them as stock, so not one of them is queued for chat
    // (kQuietBossChance), and each carries the tag that keeps its defeat as
    // quiet. a_super_is_announced_only_where_supers_are_rare has the other side.
    const std::string path = writeTiledFixture(
        "flix_hard_band.tmj",
        fixtureMapBody(bandObject(1, 2000, 2000, 14000, 14000, 200.0, "hornet 100%")));
    MapData map;
    std::string error;
    if (!map.loadTiled(path, error) || map.elements().size() != 1) {
        std::fprintf(stderr, "[test] %s did not load: %s\n", path.c_str(), error.c_str());
        CHECK(false);
        return;
    }
    CHECK(map.elements()[0].isSpawnBand());
    CHECK_NEAR(map.elements()[0].difficulty, 200.0, 1e-9);

    Sim sim;
    WorldMaps maps;
    maps.adoptSingle(map);
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{{9000, 9000}};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    int mobs = 0;
    Query<MobTag, MobType> live{sim.world};
    // Inspect each mob.
    // Callback time O(bytes), space O(bytes).
    live.each([&](Entity, MobTag&, MobType& type) {
        ++mobs;
        // Difficulty 200 is the super anchor: nothing else may come out of it.
        if (type.rarity != Rarity::Super) {
            ::testing::reportFailure(__FILE__, __LINE__,
                                     std::string("a difficulty-200 band spawned a ") +
                                         rarityName(type.rarity));
        }
    });
    CHECK(mobs > 0);
    CHECK(sim.spawner.bossSpawns.empty());
    // Check each mob against the expected state.
    // Callback time O(1), space O(1).
    live.each([&](Entity e, MobTag&, MobType&) { CHECK(sim.world.has<QuietBoss>(e)); });
    std::remove(path.c_str());
}

// Check that an announced boss carries the map it spawned on.
// Time O(spawns + bytes + T), space O(S) (amortized).
TEST(an_announced_boss_carries_the_map_it_spawned_on) {
    // The chat line is personalised: a player in the boss's own SECTION is told
    // it spawned, everyone else that it spawned somewhere. A section is the
    // OVERWORLD's grid, so the boss's position only means anything once its
    // realm is known -- and since the boss pass was deleted, a band on ANY
    // staged map can queue one. Without the realm, a super filling a band on
    // map two was announced as "here" to flowers standing at the same numbers
    // on the overworld, which they cannot even reach.
    //
    // Ground where supers are still rare enough to be news (half
    // kQuietBossChance): a difficulty-200 band's supers are not announced.
    const Realm other = worldRealm(1);
    const std::string path = writeTiledFixture(
        "flix_hard_band_realm1.tmj",
        fixtureMapBody(bandObject(1, 2000, 2000, 14000, 14000,
                                  groundWithBossChance(kQuietBossChance * 0.5), "hornet 100%")));
    MapData second;
    std::string error;
    if (!second.loadTiled(path, error, other) || second.elements().size() != 1) {
        std::fprintf(stderr, "[test] %s did not load: %s\n", path.c_str(), error.c_str());
        CHECK(false);
        return;
    }
    std::vector<MapData> maps;
    maps.push_back(MapData{});   // an empty overworld: no band, no bosses
    maps.push_back(std::move(second));
    WorldMaps worldMaps;
    worldMaps.adoptMaps(std::move(maps));

    Sim sim;
    sim.spawner.worldMaps = &worldMaps;
    installOpenGrid(sim.terrain, other, 60);
    const std::vector<RealmPoint> players{{{9000, 9000}, other}};
    for (int i = 0; i < 400; ++i) {
        sim.spawner.run(sim.world, sim.terrain, shipped(), players, sim.rng, sim.now,
                        net::kTickSeconds, sim.commands);
        sim.commands.flush();
        sim.now += net::kTickMillis;
    }
    CHECK(mobsInRealm(sim.world, other) > 0);
    CHECK(!sim.spawner.bossSpawns.empty());
    for (const SpawnSystem::BossSpawn& boss : sim.spawner.bossSpawns) {
        CHECK(boss.realm == other);
    }
    std::remove(path.c_str());
}

// Check that a soft band announces nothing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_soft_band_announces_nothing) {
    // The other half of the announcement rule: ordinary ground is silent, so
    // the chat line still means something. Difficulty 0 is fully common.
    const std::string path = writeTiledFixture(
        "flix_soft_band.tmj",
        fixtureMapBody(bandObject(1, 2000, 2000, 14000, 14000, 0.0, "hornet 100%")));
    MapData map;
    std::string error;
    if (!map.loadTiled(path, error)) {
        CHECK(false);
        return;
    }
    Sim sim;
    WorldMaps maps;
    maps.adoptSingle(map);
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{{9000, 9000}};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    int mobs = 0;
    Query<MobTag, MobType> live{sim.world};
    // Count matching mobs.
    // Callback time O(1), space O(1).
    live.each([&](Entity, MobTag&, MobType& type) {
        ++mobs;
        CHECK(type.rarity == Rarity::Common);
    });
    CHECK(mobs > 0);
    CHECK(sim.spawner.bossSpawns.empty());
    std::remove(path.c_str());
}

// Check that a super is announced only where supers are rare.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_super_is_announced_only_where_supers_are_rare) {
    // User rule (2026-11-13): where more than kQuietBossChance of a band's
    // spawns come out a boss, a super is that band's stock and appears without
    // a line in chat. The chance is the GROUND's, at neutral luck, wherever the
    // super came from -- the band's own fill or the console's spawnMob. Eternals
    // and apexes, which only the biome's clock hands out, announce anyway.
    const double rare = groundWithBossChance(kQuietBossChance * 0.5);
    const double steep = groundWithBossChance(std::min(0.99, kQuietBossChance * 2.0));
    CHECK(spawnChanceAtLeast(rare, kAnnouncedRarity) <= kQuietBossChance);
    CHECK(spawnChanceAtLeast(steep, kAnnouncedRarity) > kQuietBossChance);
    // Random ground never rolls a boss at all.
    CHECK(spawnChanceAtLeast(kRandomDifficulty, kAnnouncedRarity) <= kQuietBossChance);

    const Rect rareBand{kCentre.x - 6000.0, kCentre.y - 1500.0, 3000.0, 3000.0};
    const Rect steepBand{kCentre.x + 3000.0, kCentre.y - 1500.0, 3000.0, 3000.0};
    const std::string path = writeTiledFixture(
        "flix_quiet_boss_bands.tmj",
        fixtureMapBody(bandObject(1, rareBand.x, rareBand.y, rareBand.w, rareBand.h, rare,
                                  "bee 100%") +
                       "," +
                       bandObject(2, steepBand.x, steepBand.y, steepBand.w, steepBand.h, steep,
                                  "bee 100%")));
    MapData map;
    map.setId("banded");
    std::string error;
    if (!map.loadTiled(path, error)) {
        std::fprintf(stderr, "[test] %s did not load: %s\n", path.c_str(), error.c_str());
        CHECK(false);
        return;
    }
    WorldMaps maps;
    maps.adoptSingle(map);
    Sim sim;
    sim.spawner.worldMaps = &maps;
    // One pass builds the bands and deals the clock; a flower far from both.
    const std::vector<Vec2> players{Vec2{kCentre.x, kCentre.y + 9000.0}};
    sim.tick(players);
    sim.spawner.bossSpawns.clear();

    const std::uint16_t hornet = shipped().mobIndex("hornet");
    const std::uint16_t bee = shipped().mobIndex("bee");
    CHECK(hornet != kInvalidIndex && bee != kInvalidIndex);
    // Look up the centre.
    // Callback time O(1), space O(1).
    const auto centreOf = [](const Rect& r) { return Vec2{r.x + r.w * 0.5, r.y + r.h * 0.5}; };
    // Spawn the requested entity.
    // Callback time O(T), space O(S) (including spawnMob() and shipped()).
    const auto spawn = [&](Rarity tier, Vec2 at) {
        return sim.spawner.spawnMob(sim.world, sim.terrain, shipped(), hornet, tier, at,
                                    Realm::Overworld, sim.now, sim.rng);
    };
    // Check whether the spawning is queued.
    // Callback time O(spawns), space O(1).
    const auto queued = [&](Entity e) {
        for (const SpawnSystem::BossSpawn& boss : sim.spawner.bossSpawns) {
            if (boss.entity == e) return true;
        }
        return false;
    };

    const Entity news = spawn(Rarity::Super, centreOf(rareBand));
    const Entity stock = spawn(Rarity::Super, centreOf(steepBand));
    CHECK(news != NULL_ENTITY && stock != NULL_ENTITY);
    CHECK(queued(news));
    CHECK(!sim.world.has<QuietBoss>(news));
    CHECK(!queued(stock));
    CHECK(sim.world.has<QuietBoss>(stock));
    // Below the line nothing is announced or tagged, steep ground or not.
    const Entity ultra = spawn(Rarity::Ultra, centreOf(steepBand) + Vec2{600.0, 0.0});
    CHECK(ultra != NULL_ENTITY);
    CHECK(!queued(ultra));
    CHECK(!sim.world.has<QuietBoss>(ultra));

    // An eternal on the steep ground is still news.
    CHECK_EQ(sim.spawner.bossClocks().size(), std::size_t(1));
    if (!sim.spawner.bossClocks().empty()) {
        sim.spawner.bossClocks().front().eternalReadyMillis = sim.now;
    }
    const Entity eternal = spawn(Rarity::Eternal, centreOf(steepBand) + Vec2{0.0, 900.0});
    CHECK(eternal != NULL_ENTITY);
    CHECK(queued(eternal));
    CHECK(!sim.world.has<QuietBoss>(eternal));

    // What a super turns or divides into keeps the answer it was born with:
    // its spawn line (or the lack of one) is the one chat already has.
    sim.spawner.bossSpawns.clear();
    const Entity turnedStock =
        sim.spawner.convertMob(sim.world, sim.terrain, shipped(), stock, bee, sim.now, sim.rng);
    const Entity turnedNews =
        sim.spawner.convertMob(sim.world, sim.terrain, shipped(), news, bee, sim.now, sim.rng);
    CHECK(turnedStock != NULL_ENTITY && turnedNews != NULL_ENTITY);
    CHECK(sim.world.has<QuietBoss>(turnedStock));
    CHECK(!sim.world.has<QuietBoss>(turnedNews));
    CHECK(sim.spawner.bossSpawns.empty());

    CHECK(sim.spawner.divideMob(sim.world, sim.terrain, shipped(), turnedStock, 3, sim.now,
                                sim.rng));
    int quietPieces = 0;
    Query<MobTag, DividedMob> pieces{sim.world};
    // Inspect each piece.
    // Callback time O(1), space O(1).
    pieces.each([&](Entity e, MobTag&, DividedMob&) {
        quietPieces += sim.world.has<QuietBoss>(e) ? 1 : 0;
    });
    CHECK_EQ(quietPieces, 3);
    std::remove(path.c_str());
}

// Check that the shipped map never spawns above the difficulty its ground declares.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_shipped_map_never_spawns_above_the_difficulty_its_ground_declares) {
    // The SHIPPED data, end to end. The bands the author has brushed on are the
    // only ground that grows anything at all, and each one may only be as hard
    // as its own difficulty says. This is the sanity check on the whole curve:
    // the band over the one door is difficulty 0, so a fresh flower walks out
    // into commons.
    //
    // The ceiling is computed FROM THE FILE for each mob's own position, rather
    // than written down here, so an author raising a band's difficulty does not
    // make this test wrong -- it makes it check the new number.
    if (!shippedMaps().forRealm(Realm::Overworld)) {
        ::testing::reportFailure(__FILE__, __LINE__, "the shipped maps did not load");
        return;
    }
    const MapData& world = *shippedMaps().forRealm(Realm::Overworld);

    Sim sim;
    sim.spawner.worldMaps = &shippedMaps();
    // Standing on one of the map's own bands; the Sim brings its own flat
    // terrain, so this is about the tier, not about walls.
    const std::vector<Vec2> players{firstBandCentre(world)};
    for (int i = 0; i < 300; ++i) sim.tick(players);

    // The hardest ground the file declares anywhere, and the ceiling that buys.
    // Nothing in the world may exceed it, wherever it has since wandered to.
    // Zero when the map carries no band at all -- which would also mean no
    // mobs, and the loop below would have nothing to walk.
    double hardest = 0.0;
    for (const MapElement& element : world.elements()) {
        if (element.isSpawnBand()) hardest = std::max(hardest, element.difficulty);
    }
    const int worldCeiling = rarityIndex(tierMixForDifficulty(hardest).upper);

    // How far a mob may have walked since it was placed. A mob is judged
    // against its OWN square only when it is this far inside that square's
    // ground -- otherwise it may have been born under a band and strolled out,
    // and the square it is standing on now never chose it.
    const double kWanderMargin = 4000.0;
    // Clear the of every band.
    // Callback time O(elements), space O(1).
    const auto clearOfEveryBand = [&](Vec2 at) {
        for (const MapElement& element : world.elements()) {
            if (!element.isSpawnBand()) continue;
            if (element.bounds.x - kWanderMargin < at.x && at.x < element.bounds.right() + kWanderMargin &&
                element.bounds.y - kWanderMargin < at.y && at.y < element.bounds.bottom() + kWanderMargin) {
                return false;
            }
        }
        return true;
    };

    int mobs = 0;
    int onDefaultGround = 0;
    int onBandedGround = 0;
    Query<MobTag, MobType, Transform> live{sim.world};
    // Inspect each mob.
    // Callback time O(bytes + T), space O(bytes + S).
    live.each([&](Entity e, MobTag&, MobType& type, Transform& transform) {
        // An escort is not an ambient spawn, and the ground it stands on did not
        // choose it: a nest is placed by a band at that band's tier, and its
        // brood comes up at the nest's own centre (escortSpawnPoint) and walks
        // out from there, routinely over the band's edge onto ground no band
        // covers. The nest answers for the tier; where the children wander is
        // theirs. Same exemption -- and the same reason -- as the roster test
        // above.
        if (sim.world.has<HoleTether>(e)) return;
        const double difficulty = sim.spawner.difficultyAt(transform.realm, transform.position);
        const MobConfig& config = shipped().mob(type.configIndex);
        // A body segment is the rest of the same animal as its head, laid out
        // along it and over whatever ground that reaches; the head was judged on
        // its own square.
        if (config.id.find("_body") != std::string::npos) return;
        ++mobs;
        // A mob's own min_rarity still floors it above the map's ceiling --
        // that is the mob's property, not the ground's.
        if (rarityIndex(type.rarity) > std::max(worldCeiling, rarityIndex(config.minRarity))) {
            ::testing::reportFailure(__FILE__, __LINE__,
                                     "the shipped map spawned a " + std::string(rarityName(type.rarity)) +
                                         " " + config.id + ", above anything the hardest ground on "
                                         "the map (difficulty " + std::to_string(hardest) + ") can roll");
        }
        if (difficulty != 0.0 || !clearOfEveryBand(transform.position)) {
            ++onBandedGround;
            return;
        }
        ++onDefaultGround;
        // Well away from every band, so whatever put this mob here, it is not
        // standing on ground that could have rolled it anything but a common.
        // Difficulty zero is FULLY common: not "mostly", and not "common unless
        // something drifted it".
        if (rarityIndex(type.rarity) > rarityIndex(config.minRarity)) {
            ::testing::reportFailure(__FILE__, __LINE__,
                                     "the shipped map spawned a " + std::string(rarityName(type.rarity)) +
                                         " " + config.id + " on difficulty-zero ground");
        }
    });
    CHECK(mobs > 0);
    // Every live mob was judged against a difficulty rather than skipped by a
    // lookup that found nothing. WHICH arm each fell into is the author's
    // business -- a mob born in a difficulty-0 band and one that wandered clear
    // of every band are both "difficulty zero" here.
    CHECK_EQ(onDefaultGround + onBandedGround, mobs);
    // The announcement queue. Whether the map is hard enough to announce
    // ANYTHING is the author's decision -- a band at difficulty 100 is ultras
    // with a couple of supers in it, and the super is the announcement -- so
    // what is pinned is the rule rather than the outcome: a line is queued only
    // for a rarity that both clears the announcement threshold and is one the
    // hardest ground on the map could actually roll. A queue with something
    // below kAnnouncedRarity in it is chat spam; one with something above
    // worldCeiling in it is a mob that came from nowhere on this map.
    if (worldCeiling < rarityIndex(kAnnouncedRarity)) {
        CHECK(sim.spawner.bossSpawns.empty());
    }
    for (const SpawnSystem::BossSpawn& announced : sim.spawner.bossSpawns) {
        CHECK(rarityIndex(announced.rarity) >= rarityIndex(kAnnouncedRarity));
        if (rarityIndex(announced.rarity) > worldCeiling) {
            ::testing::reportFailure(__FILE__, __LINE__,
                                     "the shipped map announced a " +
                                         std::string(rarityName(announced.rarity)) + " " +
                                         shipped().mob(announced.mobIndex).id +
                                         ", above anything its hardest ground (difficulty " +
                                         std::to_string(hardest) + ") can roll");
        }
    }
}

// Check that a band is the only ground that grows anything.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_band_is_the_only_ground_that_grows_anything) {
    // THE RULE, stated on one map. Its `defaultMobGroup` says garden, and one
    // difficulty-0 band is drawn on it. Inside the band: commons, from the
    // map's default group -- the band names no roster of its own, which is the
    // "difficulty and distribution are orthogonal" half of the rule. Outside
    // it, on ground the author drew nothing on: NOTHING, however long a flower
    // stands there.
    //
    // This test used to be `a_bands_difficulty_beats_the_maps_default`: the map
    // carried a `defaultDifficulty` of 100 and the second half asserted that
    // the open ground around the band grew ultras. That property is gone --
    // after the density fill was deleted nothing rolled against it, so a number
    // for "the ground no band covers" configured nothing -- and what the second
    // half pins now is that the same ground grows no mob at all.
    const std::string properties =
        R"({"name": "defaultMobGroup", "type": "string", "value": "garden"})";
    const std::string band = bandObject(1, 20000, 20000, 6000, 6000, 0.0, "");
    const std::string path =
        writeTiledFixture("flix_one_band.tmj", fixtureMapBody(band, properties));
    MapData map;
    std::string error;
    if (!map.loadTiled(path, error)) {
        std::fprintf(stderr, "[test] %s did not load: %s\n", path.c_str(), error.c_str());
        CHECK(false);
        return;
    }
    CHECK_EQ(map.defaultMobGroup(), std::string("garden"));
    CHECK(map.elements().size() == 1);
    CHECK(map.elements()[0].isSpawnBand());
    std::remove(path.c_str());

    WorldMaps maps;
    maps.adoptSingle(map);
    const std::uint16_t garden = shipped().mobGroupIndex("garden");
    CHECK(garden != kInvalidIndex);

    // Inside the band: commons, and drawn from the map's default group, because
    // the band names nothing of its own.
    {
        Sim sim;
        sim.spawner.worldMaps = &maps;
        const std::vector<Vec2> players{{23000, 23000}};
        for (int i = 0; i < 400; ++i) sim.tick(players);
        int mobs = 0;
        Query<MobTag, MobType, Transform> live{sim.world};
        // Inspect each mob.
        // Callback time O(groups + bytes + T), space O(bytes + S) (including contains() and shipped()).
        live.each([&](Entity e, MobTag&, MobType& type, Transform& t) {
            if (!map.elements()[0].contains(t.position)) return;
            ++mobs;
            const MobConfig& config = shipped().mob(type.configIndex);
            if (rarityIndex(type.rarity) > rarityIndex(config.minRarity)) {
                ::testing::reportFailure(__FILE__, __LINE__,
                                         "a difficulty-0 band grew a " +
                                             std::string(rarityName(type.rarity)) + " " +
                                             config.id);
            }
            // The default group answered for the roster. An escort is the
            // hole's choice rather than the group's, and a body segment is in
            // no group at all.
            if (sim.isChildOfAPlacedMob(e) ||
                config.id.find("_body") != std::string::npos) {
                return;
            }
            bool member = false;
            for (const MobGroupMember& entry : config.groups) member |= entry.group == garden;
            if (!member) {
                ::testing::reportFailure(__FILE__, __LINE__,
                                         "a band with no roster of its own grew " + config.id +
                                             ", which is not in the map's default group");
            }
        });
        CHECK(mobs > 0);
    }

    // Outside every band, on the same map, for as long as the band took to
    // fill: nothing. Not commons, not one stray -- nothing samples this ground.
    {
        Sim sim;
        sim.spawner.worldMaps = &maps;
        const std::vector<Vec2> players{{40000, 40000}};
        for (int i = 0; i < 400; ++i) sim.tick(players);
        CHECK_EQ(sim.mobCount(), 0);
        CHECK_EQ(sim.spawner.census().spawnedTotal, 0);
    }
}

// Check that a harness with no map at all grows nothing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_harness_with_no_map_at_all_grows_nothing) {
    // The `worldMaps == nullptr` contract, pinned. No maps means no bands, and
    // no bands means no mobs -- a bare-Terrain harness gets an EMPTY world and
    // has to place what it wants itself through spawnMob().
    //
    // Worth its own test because the opposite used to be true: the deleted
    // density fill reached chooseRegionMobAt with no map in hand and rolled
    // over every mob group so that such a harness got mobs anyway. A test
    // written against that behaviour now measures an empty world and passes
    // vacuously, so this is the one that states which way round it is.
    Sim sim;
    CHECK(sim.spawner.worldMaps == nullptr);
    const std::vector<Vec2> players{{9000, 9000}, {30000, 30000}};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    CHECK_EQ(sim.mobCount(), 0);
    CHECK_EQ(sim.spawner.census().spawnedTotal, 0);
}

// Check that a map with no band at all grows nothing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_map_with_no_band_at_all_grows_nothing) {
    // The consequence stated on its own, because it is the one that looks like
    // a bug: a map an author has drawn no band on is EMPTY. Not thinly
    // populated -- empty. The map here has everything else a map can have to
    // say about its mobs (a default group, and a mob region drawn over the
    // whole of it) and still grows nothing, because a region owns no population
    // and there is no longer a pass that fills the ground beside a band.
    const std::string properties =
        R"({"name": "defaultMobGroup", "type": "string", "value": "garden"})";
    const std::string region = regionObject(1, 0, 0, 60000, 60000, "garden 100%");
    const std::string path =
        writeTiledFixture("flix_no_band.tmj", fixtureMapBody(region, properties));
    MapData map;
    std::string error;
    if (!map.loadTiled(path, error)) {
        std::fprintf(stderr, "[test] %s did not load: %s\n", path.c_str(), error.c_str());
        CHECK(false);
        return;
    }
    std::remove(path.c_str());
    CHECK_EQ(map.defaultMobGroup(), std::string("garden"));
    CHECK(map.elements().size() == 1);
    CHECK(map.elements()[0].isMobRegion());
    bool anyBand = false;
    for (const MapElement& element : map.elements()) anyBand |= element.isSpawnBand();
    CHECK(!anyBand);
    // The load report has to say it out loud, because an empty world reads as a
    // broken spawner rather than as an unfinished map. This is the line the
    // author sees at boot and the only warning they get, so it is pinned here
    // rather than trusted: bandSummary() is exactly what the `[map]` line
    // prints for the bands clause.
    CHECK_EQ(map.bandSummary(), std::string("NO SPAWN BANDS -- no mobs will spawn on this map"));

    WorldMaps maps;
    maps.adoptSingle(map);
    Sim sim;
    sim.spawner.worldMaps = &maps;
    // Three flowers spread over the map, long enough for many fill passes.
    const std::vector<Vec2> players{{9000, 9000}, {30000, 30000}, {48000, 12000}};
    for (int i = 0; i < 600; ++i) sim.tick(players);

    CHECK_EQ(sim.mobCount(), 0);
    CHECK_EQ(sim.spawner.census().mobs, 0);
    CHECK_EQ(sim.spawner.census().spawnedTotal, 0);
}

// Check that every ambient mob on the shipped map stands inside a band.
// Time O(setup + ticks * tickCost), space O(state).
TEST(every_ambient_mob_on_the_shipped_map_stands_inside_a_band) {
    // THE INVARIANT, driven over the game's own data with the real spawn pass.
    //
    // Every mob in the world is inside one of the bands the author drew, or is
    // the escort or body segment of one that is -- a hole's brood climbs out
    // of the hole's centre and walks out around it, and a centipede's body
    // trails its head, and both legitimately reach over the band's edge onto
    // ground nothing fills. There is no third case:
    // "somewhere else entirely" is what the deleted density fill used to
    // produce, and this is the test that would catch it coming back.
    if (!shippedMaps().forRealm(Realm::Overworld)) {
        ::testing::reportFailure(__FILE__, __LINE__, "the shipped maps did not load");
        return;
    }
    const MapData& world = *shippedMaps().forRealm(Realm::Overworld);

    // Every band, in map order. The author moves them; this reads them.
    std::vector<const MapElement*> bands;
    for (const MapElement& element : world.elements()) {
        if (element.isSpawnBand()) bands.push_back(&element);
    }
    if (bands.empty()) {
        // A legitimate state for the data to be in -- and then the map grows
        // nothing, which the bandless test above already pins. Nothing to
        // measure here.
        return;
    }

    Sim sim;
    sim.spawner.worldMaps = &shippedMaps();
    // One flower on each band, so every one of them is in view and fills.
    std::vector<Vec2> players;
    for (const MapElement* band : bands) {
        players.push_back({band->bounds.x + band->bounds.w * 0.5,
                           band->bounds.y + band->bounds.h * 0.5});
    }
    for (int i = 0; i < 400; ++i) sim.tick(players);

    int inABand = 0;
    int children = 0;
    int loose = 0;
    Query<MobTag, Transform> live{sim.world};
    // Inspect each mob.
    // Callback time O(bytes + bands * vertices), space O(bytes).
    live.each([&](Entity e, MobTag&, Transform& transform) {
        bool covered = false;
        for (const MapElement* band : bands) covered |= band->contains(transform.position);
        if (covered) {
            ++inABand;
            return;
        }
        if (sim.isChildOfAPlacedMob(e)) {
            ++children;
            return;
        }
        ++loose;
        ::testing::reportFailure(__FILE__, __LINE__,
                                 "an ambient mob stands on ground no band covers, at " +
                                     std::to_string(transform.position.x) + "," +
                                     std::to_string(transform.position.y));
    });
    CHECK(inABand > 0);
    CHECK_EQ(loose, 0);
    // Reported rather than asserted: whether the shipped roster has a nest or a
    // centipede in it on any given day is the author's business.
    std::printf("  shipped map: %d mobs inside a band, %d escorts/segments outside one, %d loose\n",
                inABand, children, loose);
}

// The Infinite rolls every group there is, so it keeps none of their rare
// finds: C++ and C-- never come out of its computer row, and nothing weighted
// under kRareGroupWeight comes out of any row -- while the same roll without
// the flag still grows them.
// Check that a band with no rare mobs never rolls a groups rare finds.
// Time O(items * members + T), space O(S).
TEST(a_band_with_no_rare_mobs_never_rolls_a_groups_rare_finds) {
    const ContentRegistry& content = shipped();
    const std::uint16_t computer = content.mobGroupIndex("computer");
    const std::uint16_t cpp = content.mobIndex("c++");
    const std::uint16_t cmm = content.mobIndex("c--");
    CHECK(computer != kInvalidIndex);
    CHECK(cpp != kInvalidIndex);
    CHECK(cmm != kInvalidIndex);

    SpawnSystem spawner;
    Rng rng(8086);
    // At legendary, where C++ is ambient, ordinary members are there anyway.
    int rare = 0, plainRare = 0, any = 0;
    for (int i = 0; i < 40000; ++i) {
        const std::uint16_t kept = spawner.chooseGroupMob(content, computer, Rarity::Legendary, rng, true);
        if (kept != kInvalidIndex) ++any;
        if (kept == cpp || kept == cmm) ++rare;
        const std::uint16_t plain = spawner.chooseGroupMob(content, computer, Rarity::Legendary, rng);
        if (plain == cpp) ++plainRare;
    }
    CHECK_EQ(rare, 0);
    CHECK(any > 0);
    CHECK(plainRare > 0);

    // Every group, every tier: nothing under the line, ever.
    for (std::size_t group = 0; group < content.mobGroupCount(); ++group) {
        const MobGroup& members = content.mobGroup(group);
        for (int tier = 0; tier < kLadderRarityCount; ++tier) {
            for (int i = 0; i < 200; ++i) {
                const std::uint16_t rolled = spawner.chooseGroupMob(
                    content, static_cast<std::uint16_t>(group), clampRarity(tier), rng, true);
                for (const MobGroupMember& member : members.members) {
                    if (member.mob == rolled) CHECK(member.weight >= kRareGroupWeight);
                }
            }
        }
    }
}

// Check that a neverambient mob never comes from a group roll however hard the ground.
// Time O(items + T), space O(S).
TEST(a_neverambient_mob_never_comes_from_a_group_roll_however_hard_the_ground) {
    // The target dummy is in no group and is marked neverAmbient, so the group
    // roll can never produce one at any difficulty: the spawner's only way to
    // put one down is a band naming it outright (the DPS row above). Outside
    // the spawner it also stands as a map NPC -- the shipped jungle's row is
    // `npcs` objects -- and the console places one with spawn_npc, or spawn;
    // none of those is a roll. Difficulty is a new axis; it must not become a
    // new back door.
    const ContentRegistry& content = shipped();
    const std::uint16_t dummy = content.mobIndex("target_dummy");
    CHECK(dummy != kInvalidIndex);
    CHECK(content.mob(dummy).neverAmbient);

    SpawnSystem spawner;
    Rng rng(5150);
    for (std::size_t group = 0; group < content.mobGroupCount(); ++group) {
        for (int tier = 0; tier < kLadderRarityCount; ++tier) {
            for (int i = 0; i < 200; ++i) {
                const std::uint16_t rolled = spawner.chooseGroupMob(
                    content, static_cast<std::uint16_t>(group), clampRarity(tier), rng);
                CHECK(rolled != dummy);
            }
        }
    }
}

// Check that a bands density property thins its population.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bands_density_property_thins_its_population) {
    // `density` scales the population a band's area buys: at 0.5 a band stocks
    // to half what the same outline would hold at ordinary density.
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    std::string object = spawnObject(1, band.x, band.y, band.w, band.h, true, 0.0, "garden 100%");
    object.insert(object.find("{\"name\": \"mobs\""),
                  "{\"name\": \"density\", \"type\": \"float\", \"value\": 0.5},");
    const std::string path = writeTiledFixture("flix_density_world.tmj", fixtureMapBody(object));
    MapData map;
    map.setId("density");
    std::string error;
    CHECK(map.loadTiled(path, error));
    std::remove(path.c_str());
    WorldMaps maps;
    maps.adoptSingle(map);
    Sim sim;
    sim.spawner.worldMaps = &maps;
    const std::vector<Vec2> players{kCentre};
    for (int i = 0; i < 400; ++i) sim.tick(players);

    const int full = bandTarget(band);
    const int thinned = std::max(1, static_cast<int>(std::ceil(kTargetMobDensity * 0.5 *
                                                               (band.w * band.h))));
    CHECK(thinned < full);
    CHECK(sim.populationIn(band) >= thinned * 3 / 4);
    CHECK(sim.bandPlacedIn(band) + static_cast<int>(sim.latent().size()) <= thinned);
}

// Check that shipped Hel runs at 1 2x with a thinner mythic ring and ultra pit.
// Time O(maps * elements + T), space O(S) (including load() and dataDir()).
TEST(shipped_hel_runs_at_1_2x_with_a_thinner_mythic_ring_and_ultra_pit) {
    // Hel and its prestige twin read the same file: every band at 1.2x, the
    // mythic ring and ultra pit at 0.54.
    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(testsupport::dataDir(), &terrain, error));
    int thinned = 0;
    for (const MapData& map : maps.maps()) {
        for (const MapElement& element : map.elements()) {
            if (!element.isSpawnBand()) continue;
            const bool hel = map.id() == "hel" || map.id() == "prestige_hel";
            const bool mythicOrUltra = hel && element.difficulty > 80.0;
            const double expected = !hel ? 1.0 : mythicOrUltra ? 0.54 : 1.2;
            CHECK_NEAR(element.density, expected, 1e-9);
            if (mythicOrUltra) ++thinned;
        }
    }
    CHECK_EQ(thinned, 26);
}

TEST(wild_diggers_fight_hostiles_and_spare_players_at_contact) {
    Sim sim;
    World& world = sim.world;
    const Entity digger = sim.spawnAtCentre(shipped().mobIndex("digger"), Rarity::Common);
    const Entity player = makeFighter(world, kCentre - Vec2{30, 0});
    world.add<ContactDamage>(player, ContactDamage{100, kMobHitIntervalMillis});
    CHECK(!CombatSystem::canDamage(world, player, digger));
    CHECK(!CombatSystem::canDamage(world, digger, player));
    const Entity enemy = sim.spawnAtCentre(shipped().mobIndex("soldier_ant"), Rarity::Common);
    const double gap = world.get<Body>(digger).radius + world.get<Body>(enemy).radius +
                       kMobCollisionBuffer * 0.5;
    world.get<Transform>(enemy).position = kCentre + Vec2{gap, 0};
    SpatialGrid grid;
    rebuildGrid(world, grid);
    CombatSystem combat;
    EventQueue events;
    combat.run(world, grid, shipped(), 1000.0, net::kTickSeconds, sim.commands, events);
    sim.commands.flush();
    CHECK_EQ(world.get<Health>(player).current, world.get<Health>(player).max);
    CHECK(world.get<Health>(digger).current < world.get<Health>(digger).max * (59.0 / 60.0));
    CHECK(world.get<Health>(enemy).current < world.get<Health>(enemy).max);
}

TEST(wild_diggers_lose_health_even_off_screen_and_die_once_at_one_minute) {
    Sim sim;
    World& world = sim.world;
    sim.now = 12345.0;
    const Entity digger = sim.spawnAtCentre(shipped().mobIndex("digger"), Rarity::Uncommon);
    const double maxHp = world.get<Health>(digger).max;
    CombatSystem combat;
    EventQueue events;
    const auto advance = [&](double millis) {
        sim.jump(millis, {kCentre + Vec2{10000, 0}});
        combat.beginTick(world, sim.now, millis / 1000.0, events);
    };
    advance(30000);
    CHECK(world.isAlive(digger));
    if (!world.isAlive(digger)) return;
    CHECK_NEAR(world.get<Health>(digger).current, maxHp * 0.5, 1e-8);
    advance(29999);
    CHECK(!world.has<Dead>(digger));
    CHECK(world.get<Health>(digger).current > 0);
    advance(1);
    CHECK(world.has<Dead>(digger));
    CHECK_EQ(world.get<Health>(digger).current, 0.0);
    CHECK_EQ(combat.deaths().size(), std::size_t(1));
    advance(1000);
    CHECK(combat.deaths().empty());

    const Entity hurt = sim.spawnAtCentre(shipped().mobIndex("digger"), Rarity::Common);
    world.get<Health>(hurt).current *= 0.75;
    advance(45000);
    CHECK(world.has<Dead>(hurt));
}

TEST(a_digger_shares_its_kills_and_its_own_drops_with_the_nest_looters) {
    Sim sim;
    World& world = sim.world;
    CombatSystem combat;
    EventQueue events;
    SpatialGrid grid;
    ShippedLoot loot;
    const Entity fighter = makeFighter(world, kCentre + Vec2{5000, 0});
    const Entity squadmate = makeFighter(world, kCentre + Vec2{5000, 0});
    const Entity bystander = makeFighter(world, kCentre + Vec2{5000, 0});
    SquadEntityIndex squads;
    squads.group[fighter] = squads.group[squadmate] = 0;
    squads.groups.push_back({SquadBody{fighter, 1}, SquadBody{squadmate, 2}});
    loot.squads = &squads;
    combat.squads = &squads;
    const Entity nest = sim.spawnAtCentre(shipped().mobIndex("fire_ant_hole"), Rarity::Uncommon);
    const double hp = world.get<Health>(nest).max;
    world.get<Bounty>(nest).credit(fighter, hp * 0.99);
    world.get<Bounty>(nest).credit(bystander, hp * 0.01);
    combat.fell(world, nest, fighter);
    std::uint64_t seed = 0;
    while (seed < 10000 && !Rng(seed).chance(0.05)) ++seed;
    sim.rng.reseed(seed);
    sim.spawner.answerDeaths(world, sim.terrain, shipped(), {nest}, sim.rng, 0, 0, sim.commands);
    const auto diggers = Query<WildDigger>{world}.collect();
    CHECK_EQ(diggers.size(), std::size_t(1));
    if (diggers.empty()) return;
    const Entity digger = diggers.front();
    const auto award = [&] {
        loot.run(world, grid, shipped(), sim.rng, sim.now, net::kTickSeconds, sim.commands, events);
        sim.commands.flush();
    };
    const auto checkAndClearDrops = [&] {
        bool first = false, second = false;
        for (Entity drop : liveDrops(world)) {
            const auto& claims = world.get<DropItem>(drop).eligible;
            first |= claimed(claims, fighter, 0);
            second |= claimed(claims, squadmate, 0);
            CHECK(!claimed(claims, bystander, 0));
            world.destroy(drop);
        }
        CHECK(first);
        CHECK(second);
    };
    award();
    checkAndClearDrops();
    world.destroy(nest);

    // Only the Digger hits the new mob, after the nest is gone.
    const Entity enemy = sim.spawnAtCentre(shipped().mobIndex("starfish"), Rarity::Uncommon);
    world.get<Health>(enemy) = Health{10, 10};
    world.get<Transform>(enemy).position = world.get<Transform>(digger).position;
    rebuildGrid(world, grid);
    sim.now = 1000;
    combat.run(world, grid, shipped(), sim.now, net::kTickSeconds, sim.commands, events);
    CHECK(world.has<Dead>(enemy));
    const Bounty& ledger = world.get<Bounty>(enemy);
    CHECK(ledger.damageBy(fighter) > 0.0);
    CHECK_EQ(ledger.damageBy(fighter), ledger.damageBy(squadmate));
    CHECK_EQ(ledger.damageBy(bystander), 0.0);
    award();
    checkAndClearDrops();
    sim.now = 60000;
    combat.beginTick(world, sim.now, net::kTickSeconds, events);
    CHECK(world.has<Dead>(digger));
    award();
    checkAndClearDrops();
    award();
    CHECK(liveDrops(world).empty());
}

TEST(a_cleared_universal_termite_mound_passes_its_looters_to_its_digger) {
    Sim sim;
    World& world = sim.world;
    CombatSystem combat;
    DungeonSystem dungeons;
    dungeons.worldMaps = &shippedMaps();
    const Entity nest = sim.spawnAtCentre(shipped().mobIndex("termite_mound"), Rarity::Universal);
    const Entity player = makeFighter(world, kCentre);
    dungeons.enter(world, sim.terrain, shipped(), sim.spawner, sim.rng, sim.now, player, nest);
    const auto brood = Query<DungeonDweller>{world}.collect();
    CHECK(!brood.empty());
    for (Entity mob : brood) world.destroy(mob);
    std::uint64_t seed = 0;
    while (seed < 10000 && !Rng(seed).chance(0.10)) ++seed;
    sim.rng.reseed(seed);
    dungeons.run(world, sim.terrain, shipped(), sim.spawner, combat, sim.rng, sim.now, sim.commands);
    CHECK(world.has<Dead>(nest));
    const auto diggers = Query<WildDigger>{world}.collect();
    CHECK_EQ(diggers.size(), std::size_t(1));
    if (diggers.empty()) return;
    const Entity digger = diggers.front();
    ShippedLoot loot;
    int selections = 0;
    loot.universalRecipients = [&](Entity root) {
        CHECK_EQ(root, nest);
        ++selections;
        return std::vector<Entity>{player};
    };
    SpatialGrid grid;
    EventQueue events;
    loot.run(world, grid, shipped(), sim.rng, sim.now, net::kTickSeconds, sim.commands, events);
    sim.commands.flush();
    CHECK(world.get<WildDigger>(digger).looters == std::vector<Entity>{player});
    world.destroy(nest);
    for (Entity drop : liveDrops(world)) world.destroy(drop);
    combat.fell(world, digger, NULL_ENTITY);
    loot.run(world, grid, shipped(), sim.rng, 1000, net::kTickSeconds, sim.commands, events);
    sim.commands.flush();
    CHECK_EQ(selections, 1);
    CHECK(!liveDrops(world).empty() || !loot.pickups().empty());
    for (Entity drop : liveDrops(world))
        CHECK(claimed(world.get<DropItem>(drop).eligible, player, 0));
}

TEST(digger_death_spawns_use_nest_chances_and_preserve_exact_rarity) {
    const auto digger = shipped().mobIndex("digger");
    struct NestCase { const char* id; double chance; };
    for (const auto nestCase : {NestCase{"ant_hole", 0.10},
                               NestCase{"termite_mound", 0.10},
                               NestCase{"fire_ant_hole", 0.05}}) {
        const auto hole = shipped().mobIndex(nestCase.id);
        const auto& spec = shipped().mob(hole).deathSpawn;
        CHECK(spec.present);
        CHECK(spec.sameRarity);
        CHECK_EQ(spec.mobIndex, digger);
        CHECK_EQ(spec.count, 1);
        CHECK_NEAR(spec.chance, nestCase.chance, 1e-12);
        // Exercise rolls below both thresholds, between 5% and 10%, and above both.
        // Re-seed after creating the nest so its ordinary escorts cannot affect the roll.
        for (int band = 0; band < 3; ++band) {
            const double lower = band == 0 ? 0.0 : band == 1 ? 0.05 : 0.10;
            const double upper = band == 0 ? 0.05 : band == 1 ? 0.10 : 1.0;
            std::uint64_t seed = 0;
            for (; seed < 10000; ++seed) {
                Rng probe(seed);
                const double roll = probe.unit();
                if (roll >= lower && roll < upper) break;
            }
            CHECK(seed < 10000);
            const int expected = band == 0 || (band == 1 && nestCase.chance == 0.10) ? 1 : 0;
            for (int tier = rarityIndex(Rarity::Common); tier <= rarityIndex(Rarity::Universal); ++tier) {
                Sim sim;
                const auto rarity = static_cast<Rarity>(tier);
                const Entity nest = sim.spawnAtCentre(hole, rarity);
                CHECK(nest != NULL_ENTITY);
                if (nest == NULL_ENTITY) continue;
                const auto countDiggers = [&] {
                    int count = 0;
                    Query<MobType> mobs{sim.world};
                    mobs.each([&](Entity entity, MobType& type) {
                        if (type.configIndex != digger) return;
                        ++count;
                        CHECK_EQ(type.rarity, rarity);
                        CHECK_EQ(sim.world.get<Faction>(entity).team, Team::Players);
                        CHECK(!sim.world.has<Pet>(entity));
                        CHECK(!sim.world.has<HoleTether>(entity));
                        CHECK(distance(sim.world.get<Transform>(entity).position, kCentre) <=
                              kEscortSpawnScatter + 1e-9);
                        CHECK(!sim.world.has<Dead>(entity));
                    });
                    return count;
                };
                CHECK_EQ(countDiggers(), 0);
                sim.spawner.bossSpawns.clear();
                sim.world.add<Dead>(nest, Dead{NULL_ENTITY});
                sim.rng.reseed(seed);
                sim.spawner.answerDeaths(sim.world, sim.terrain, shipped(), {nest}, sim.rng,
                                         sim.now, 0.0, sim.commands);
                sim.commands.flush();
                sim.world.destroy(nest);
                CHECK_EQ(countDiggers(), expected);
                sim.spawner.answerDeaths(sim.world, sim.terrain, shipped(), {}, sim.rng,
                                         sim.now, 0.0, sim.commands);
                sim.commands.flush();
                CHECK_EQ(countDiggers(), expected);
                const auto& news = sim.spawner.bossSpawns;
                CHECK_EQ(static_cast<int>(news.size()), rarity == Rarity::Apex ? expected : 0);
                for (const auto& spawn : news) {
                    CHECK_EQ(spawn.mobIndex, digger);
                    CHECK_EQ(spawn.rarity, Rarity::Apex);
                    CHECK(sim.world.isAlive(spawn.entity));
                }
            }
        }
    }
}

// Check that the idle-Ultra Super comes only to a flower nobody is steering:
// thirty seconds without a touch of the movement controls draws one on top
// of it, and a tap every few seconds -- a macro's -- never does.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_idle_ultra_super_comes_only_to_a_flower_nobody_is_steering) {
    const Rect band{kCentre.x - 3000.0, kCentre.y - 3000.0, 6000.0, 6000.0};
    const double ultra = difficultyForTierValue(static_cast<double>(rarityIndex(Rarity::Ultra)));
    CHECK(dominantTierForDifficulty(ultra) == Rarity::Ultra);

    // Run the flower for 45 seconds; tapping every third second when `macro`.
    // Callback time O(seconds * tickCost), space O(state).
    const auto supersOnTop = [&](bool macro) {
        const std::string path = writeTiledFixture(
            "flix_idle_ultra.tmj",
            fixtureMapBody(spawnObject(1, band.x, band.y, band.w, band.h, true, ultra, "bee 100%")));
        MapData map;
        map.setId("idle_ultra");
        std::string error;
        CHECK(map.loadTiled(path, error));
        std::remove(path.c_str());
        WorldMaps maps;
        maps.adoptSingle(map);
        Sim sim;
        sim.spawner.worldMaps = &maps;
        const Entity flower = sim.world.create();
        sim.world.add<PlayerTag>(flower);
        sim.world.add<Transform>(flower, Transform{kCentre, 0.0});
        sim.world.add<PlayerInput>(flower);
        for (int second = 0; second < 45; ++second) {
            PlayerInput& input = sim.world.get<PlayerInput>(flower);
            if (macro && second % 3 == 0) {
                input.stillMillis = 0;   // what trackStillness does on any change
            } else {
                input.stillMillis += 1000.0;
            }
            sim.jump(1000.0, {kCentre});
        }
        int supers = 0;
        Query<MobType, Transform> mobs{sim.world};
        // Count the Supers right on the flower.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobType& type, Transform& t) {
            if (type.rarity == Rarity::Super && distanceSq(t.position, kCentre) < 200.0 * 200.0)
                ++supers;
        });
        return supers;
    };
    CHECK(supersOnTop(false) >= 1);
    CHECK_EQ(supersOnTop(true), 0);
}
