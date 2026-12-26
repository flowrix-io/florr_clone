// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"

#include "shared/core/json.h"
#include "shared/core/types.h"
#include "shared/ecs/command_buffer.h"
#include "shared/ecs/query.h"
#include "shared/ecs/world.h"

#include <cmath>
#include <limits>
#include <string>

using namespace flix;

// --- components used only by these tests ------------------------------------
namespace {
struct TPosition { Vec2 value; };
struct TVelocity { Vec2 value; };
struct THealth { double hp = 0; };
struct TLabel { std::string text; };   // non-trivial: exercises the move paths
struct TFrozen {};                     // tag
} // namespace
FLIX_COMPONENT(TPosition);
FLIX_COMPONENT(TVelocity);
FLIX_COMPONENT(THealth);
FLIX_COMPONENT(TLabel);
FLIX_COMPONENT(TFrozen);

// ---------------------------------------------------------------------------
// ECS
// ---------------------------------------------------------------------------

// Check that entity handles pack index and generation.
// Time O(1), space O(1).
TEST(entity_handles_pack_index_and_generation) {
    const Entity e = makeEntity(12345, 7);
    CHECK_EQ(entityIndex(e), 12345u);
    CHECK_EQ(entityGeneration(e), 7u);
    CHECK(e != NULL_ENTITY);
    CHECK_EQ(makeEntity(0, 0), NULL_ENTITY);
}

// Check that create and destroy tracks liveness.
// Time O(components log components), space O(components).
TEST(create_and_destroy_tracks_liveness) {
    World w;
    CHECK_EQ(w.size(), std::size_t(0));
    const Entity a = w.create();
    const Entity b = w.create();
    CHECK(w.isAlive(a));
    CHECK(w.isAlive(b));
    CHECK_EQ(w.size(), std::size_t(2));
    CHECK(a != b);
    CHECK(a != NULL_ENTITY);

    CHECK(w.destroy(a));
    CHECK(!w.isAlive(a));
    CHECK(w.isAlive(b));
    CHECK_EQ(w.size(), std::size_t(1));
    CHECK(!w.destroy(a));      // already dead
    CHECK(!w.isAlive(NULL_ENTITY));
}

// Check that recycled slot invalidates the old handle.
// Time O(components log components), space O(components).
TEST(recycled_slot_invalidates_the_old_handle) {
    World w;
    const Entity first = w.create();
    w.destroy(first);
    const Entity second = w.create();
    // The slot is reused, so the raw index matches...
    CHECK_EQ(entityIndex(first), entityIndex(second));
    // ...but the generation bump makes the stale handle report dead.
    CHECK(!w.isAlive(first));
    CHECK(w.isAlive(second));
    CHECK(first != second);
}

// Check that components add read and remove.
// Time O(components log components), space O(components).
TEST(components_add_read_and_remove) {
    World w;
    const Entity e = w.create();
    CHECK(!w.has<TPosition>(e));
    CHECK(w.tryGet<TPosition>(e) == nullptr);

    w.add<TPosition>(e, TPosition{{10, 20}});
    CHECK(w.has<TPosition>(e));
    CHECK_NEAR(w.get<TPosition>(e).value.x, 10, 1e-12);
    CHECK_NEAR(w.get<TPosition>(e).value.y, 20, 1e-12);

    w.add<TVelocity>(e, TVelocity{{1, 2}});
    // Adding a second component moves the entity to a new archetype; the
    // first must survive the relocation with its value intact.
    CHECK_NEAR(w.get<TPosition>(e).value.x, 10, 1e-12);
    CHECK_NEAR(w.get<TVelocity>(e).value.y, 2, 1e-12);

    w.remove<TPosition>(e);
    CHECK(!w.has<TPosition>(e));
    CHECK(w.has<TVelocity>(e));
    CHECK_NEAR(w.get<TVelocity>(e).value.y, 2, 1e-12);
}

// Check that non trivial components survive archetype moves.
// Time O(bytes + components log components), space O(bytes + components).
TEST(non_trivial_components_survive_archetype_moves) {
    World w;
    const Entity e = w.create();
    w.add<TLabel>(e, TLabel{"a string long enough to heap-allocate its buffer"});
    for (int i = 0; i < 8; ++i) {
        // Each add/remove pair relocates the TLabel twice.
        w.add<THealth>(e, THealth{static_cast<double>(i)});
        w.remove<THealth>(e);
    }
    CHECK_EQ(w.get<TLabel>(e).text, std::string("a string long enough to heap-allocate its buffer"));
}

// Check that swap remove repairs the relocated entity.
// Time O(components log components), space O(components) (amortized).
TEST(swap_remove_repairs_the_relocated_entity) {
    World w;
    std::vector<Entity> made;
    for (int i = 0; i < 16; ++i) {
        const Entity e = w.create();
        w.add<THealth>(e, THealth{static_cast<double>(i)});
        made.push_back(e);
    }
    // Destroying from the front forces a swap-remove every time: the last row
    // moves into the hole and its owner's stored row must be repaired.
    for (int i = 0; i < 8; ++i) w.destroy(made[static_cast<std::size_t>(i)]);
    for (int i = 8; i < 16; ++i) {
        const Entity e = made[static_cast<std::size_t>(i)];
        CHECK(w.isAlive(e));
        CHECK_NEAR(w.get<THealth>(e).hp, i, 1e-12);
    }
}

// Check that query matches supersets and honours exclusions.
// Time O(n log n), space O(components).
TEST(query_matches_supersets_and_honours_exclusions) {
    World w;
    const Entity mover = w.create();
    w.add<TPosition>(mover); w.add<TVelocity>(mover);
    const Entity frozen = w.create();
    w.add<TPosition>(frozen); w.add<TVelocity>(frozen); w.add<TFrozen>(frozen);
    const Entity still = w.create();
    w.add<TPosition>(still);

    Query<TPosition, TVelocity> all{w};
    CHECK_EQ(all.count(), std::size_t(2));

    Query<TPosition, TVelocity> unfrozen{w};
    unfrozen.without<TFrozen>();
    CHECK_EQ(unfrozen.count(), std::size_t(1));
    CHECK_EQ(unfrozen.first(), mover);

    Query<TPosition> positions{w};
    CHECK_EQ(positions.count(), std::size_t(3));
}

// Check that query refreshes when new archetypes appear.
// Time O(n log n), space O(components).
TEST(query_refreshes_when_new_archetypes_appear) {
    World w;
    Query<TPosition> q{w};
    CHECK_EQ(q.count(), std::size_t(0));

    const Entity a = w.create();
    w.add<TPosition>(a);
    CHECK_EQ(q.count(), std::size_t(1));

    // A brand-new archetype (TPosition+THealth) must be picked up by the query
    // that was already built and cached.
    const Entity b = w.create();
    w.add<TPosition>(b); w.add<THealth>(b);
    CHECK_EQ(q.count(), std::size_t(2));
}

// Check that query each writes through to storage.
// Time O(n log n), space O(components).
TEST(query_each_writes_through_to_storage) {
    World w;
    for (int i = 0; i < 32; ++i) {
        const Entity e = w.create();
        w.add<TPosition>(e, TPosition{{static_cast<double>(i), 0}});
        w.add<TVelocity>(e, TVelocity{{2, 3}});
    }
    Query<TPosition, TVelocity> q{w};
    // Inspect each entity.
    // Callback time O(1), space O(1).
    q.each([](Entity, TPosition& p, TVelocity& v) { p.value += v.value; });

    double sumX = 0;
    // Inspect each entity.
    // Callback time O(1), space O(1).
    q.each([&](Entity, TPosition& p, TVelocity&) { sumX += p.value.x; });
    // 0..31 summed is 496, plus 2 added to each of 32 entities.
    CHECK_NEAR(sumX, 496 + 64, 1e-9);
}

// Check that chunks expose contiguous columns.
// Time O(n^2), space O(components).
TEST(chunks_expose_contiguous_columns) {
    World w;
    for (int i = 0; i < 10; ++i) {
        const Entity e = w.create();
        w.add<THealth>(e, THealth{1.0});
    }
    std::size_t seen = 0;
    Query<THealth> q{w};
    // Check the result of this step.
    // Callback time O(items), space O(1).
    q.chunks([&](std::size_t n, const Entity* ents, THealth* hp) {
        for (std::size_t i = 0; i < n; ++i) {
            CHECK(ents[i] != NULL_ENTITY);
            hp[i].hp += 1.0;
        }
        seen += n;
    });
    CHECK_EQ(seen, std::size_t(10));
    // Check each entity against the expected state.
    // Callback time O(1), space O(1).
    q.each([](Entity, THealth& h) { CHECK_NEAR(h.hp, 2.0, 1e-12); });
}

// Check that command buffer defers structural change.
// Time O(entities + T), space O(S) (including World() and flush()).
TEST(command_buffer_defers_structural_change) {
    World w;
    std::vector<Entity> made;
    for (int i = 0; i < 4; ++i) {
        const Entity e = w.create();
        w.add<THealth>(e, THealth{static_cast<double>(i)});
        made.push_back(e);
    }

    CommandBuffer cmd{w};
    Query<THealth> q{w};
    // Destroying inside the loop would reallocate the column being walked.
    // Remove the matching entity.
    // Callback time O(1), space O(1).
    q.each([&](Entity e, THealth& h) {
        if (h.hp < 2) cmd.destroy(e);
        else cmd.addComponent(e, TFrozen{});
    });
    CHECK_EQ(w.size(), std::size_t(4));   // nothing has happened yet
    cmd.flush();
    CHECK_EQ(w.size(), std::size_t(2));
    CHECK(!w.isAlive(made[0]));
    CHECK(w.has<TFrozen>(made[2]));
}

// Check that command buffer drains cascading work.
// Time O(archetypes + T), space O(S) (including World() and flush()).
TEST(command_buffer_drains_cascading_work) {
    World w;
    CommandBuffer cmd{w};
    // A command that enqueues another command must still run in this flush,
    // so a "mob dies -> drops loot" chain never straddles a tick boundary.
    // Apply the queued change to the world.
    // Callback time O(1), space O(1).
    cmd.defer([&cmd](World& world) {
        const Entity dropped = world.create();
        world.add<THealth>(dropped, THealth{99});
        // Apply the queued change to the world.
        // Callback time O(1), space O(1).
        cmd.defer([dropped](World& w2) { w2.add<TFrozen>(dropped); });
    });
    cmd.flush();
    CHECK(cmd.empty());
    Query<THealth, TFrozen> q{w};
    CHECK_EQ(q.count(), std::size_t(1));
}

// Check that world version tracks only structural change.
// Time O(components log components), space O(components).
TEST(world_version_tracks_only_structural_change) {
    World w;
    const std::uint64_t start = w.version();
    const Entity e = w.create();
    CHECK(w.version() > start);
    const std::uint64_t afterCreate = w.version();
    w.add<THealth>(e, THealth{1});
    // add/remove move the entity between archetypes but cannot change which
    // entities exist, so a cached view keyed on version stays valid.
    CHECK_EQ(w.version(), afterCreate);
    w.destroy(e);
    CHECK(w.version() > afterCreate);
}

// ---------------------------------------------------------------------------
// Math
// ---------------------------------------------------------------------------

// Check that vec2 normalizes without nan at zero.
// Time O(1), space O(1).
TEST(vec2_normalizes_without_nan_at_zero) {
    const Vec2 zero = Vec2{0, 0}.normalized();
    CHECK_NEAR(zero.x, 0, 1e-12);
    CHECK_NEAR(zero.y, 0, 1e-12);
    const Vec2 unit = Vec2{3, 4}.normalized();
    CHECK_NEAR(unit.length(), 1.0, 1e-12);
}

// Check that clamped length leaves short vectors alone.
// Time O(1), space O(1).
TEST(clamped_length_leaves_short_vectors_alone) {
    const Vec2 shortV = Vec2{1, 0}.clampedLength(5);
    CHECK_NEAR(shortV.x, 1, 1e-12);
    const Vec2 longV = Vec2{30, 40}.clampedLength(5);
    CHECK_NEAR(longV.length(), 5, 1e-12);
    CHECK_NEAR(longV.x, 3, 1e-12);
}

// Check that angle wrapping takes the short way round.
// Time O(1), space O(1).
TEST(angle_wrapping_takes_the_short_way_round) {
    CHECK_NEAR(wrapAngle(kPi * 3), kPi, 1e-9);
    // 179 -> -179 degrees is a 2 degree turn, not 358.
    const double d = angleDelta(179.0 * kPi / 180.0, -179.0 * kPi / 180.0);
    CHECK_NEAR(d * 180.0 / kPi, 2.0, 1e-9);
    CHECK_NEAR(lerpAngle(0, kTau - 0.2, 0.5), -0.1, 1e-9);
}

// Check that random number generator is deterministic and in range.
// Time O(1), space O(1).
TEST(rng_is_deterministic_and_in_range) {
    Rng a{1234}, b{1234};
    for (int i = 0; i < 64; ++i) CHECK_EQ(a.next(), b.next());

    Rng r{99};
    for (int i = 0; i < 4096; ++i) {
        const double u = r.unit();
        CHECK(u >= 0.0 && u < 1.0);
        const std::uint32_t n = r.below(7);
        CHECK(n < 7u);
        CHECK(r.insideCircle(10.0).length() <= 10.0 + 1e-9);
    }
    // A zero bound must not divide by zero.
    CHECK_EQ(r.below(0), 0u);
}

// ---------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------

// Check that JSON parses scalars and nesting.
// Time O(bytes * log fields), space O(bytes + depth).
TEST(json_parses_scalars_and_nesting) {
    Json j;
    std::string err;
    CHECK(Json::parse(R"({"a":1,"b":[true,null,"x"],"c":{"d":-2.5}})", j, err));
    CHECK(j.isObject());
    CHECK_EQ(j["a"].asInt(), 1);
    CHECK_EQ(j["b"].size(), std::size_t(3));
    CHECK_EQ(j["b"][0].asBool(), true);
    CHECK(j["b"][1].isNull());
    CHECK_EQ(j["b"][2].asString(), std::string("x"));
    CHECK_NEAR(j["c"]["d"].asDouble(), -2.5, 1e-12);
}

TEST(json_fast_integer_and_string_reads_preserve_the_other_forms) {
    Json j;
    std::string error;
    CHECK(Json::parse(R"([0,-123,999999999999999,9007199254740992,1.25e-2,-3e6,42 , "a\tb\"c\\d"])", j, error));
    CHECK_EQ(j.size(), std::size_t(8));
    if (j.size() != 8) return;
    CHECK_EQ(j[0].asInt(), 0);
    CHECK_EQ(j[1].asInt(), -123);
    CHECK_EQ(j[2].asInt64(), 999999999999999LL);
    CHECK_EQ(j[3].asInt64(), 9007199254740992LL);
    CHECK_EQ(j[4].asDouble(), 0.0125);
    CHECK_EQ(j[5].asDouble(), -3000000.0);
    CHECK_EQ(j[6].asInt(), 42);
    CHECK_EQ(j[7].asString(), std::string("a\tb\"c\\d"));
    for (const char* bad : {"[-]", "[1e]", "[42x]", "[123", "\"abc\\"})
        CHECK(!Json::parse(bad, j, error));
}

// Check that JSON missing keys read as null not a crash.
// Time O(bytes * log fields), space O(bytes + depth).
TEST(json_missing_keys_read_as_null_not_a_crash) {
    const Json j = Json::parseOrNull(R"({"users":{}})");
    // Chained reads on a partial document must degrade to defaults.
    CHECK(j["users"]["nobody"]["admin"].isNull());
    CHECK_EQ(j["users"]["nobody"]["admin"].asBool(), false);
    CHECK_EQ(j["missing"].asInt(42), 42);
    CHECK_EQ(j["missing"].asString("fallback"), std::string("fallback"));
}

// Check that JSON object keys keep insertion order.
// Time O(bytes + nodes * log fields), space O(bytes + depth).
TEST(json_object_keys_keep_insertion_order) {
    Json j = Json::object();
    j["zebra"] = 1;
    j["apple"] = 2;
    j["mango"] = 3;
    const auto& keys = j.keys();
    CHECK_EQ(keys.size(), std::size_t(3));
    CHECK_EQ(keys[0], std::string("zebra"));
    CHECK_EQ(keys[1], std::string("apple"));
    CHECK_EQ(keys[2], std::string("mango"));
    // ...and the writer must emit them in that order, so a database round trip
    // does not reshuffle the file under version control.
    CHECK_EQ(j.dump(), std::string(R"({"zebra":1,"apple":2,"mango":3})"));
}

// Check that JSON round trips through dump and parse.
// Time O(n log n), space O(bytes + depth).
TEST(json_round_trips_through_dump_and_parse) {
    const std::string source =
        R"({"players":{"u1":{"totalXP":125000,"stars":3,"loadout":[{"type":"basic","rarity":"common"},null]}},)"
        R"("users":{"bob":{"id":"u1","admin":true,"password":"$2b$12$abcdefghijklmnopqrstuv"}}})";
    Json a = Json::parseOrNull(source);
    Json b = Json::parseOrNull(a.dump());
    CHECK_EQ(a.dump(), b.dump());
    CHECK_EQ(b["players"]["u1"]["totalXP"].asInt64(), std::int64_t(125000));
    CHECK(b["players"]["u1"]["loadout"][1].isNull());
    CHECK_EQ(b["users"]["bob"]["password"].asString(),
             std::string("$2b$12$abcdefghijklmnopqrstuv"));
}

// Check that JSON writes integers without a decimal tail.
// Time O(bytes + nodes * log fields), space O(bytes + depth).
TEST(json_writes_integers_without_a_decimal_tail) {
    Json j = Json::object();
    j["xp"] = 125000;
    j["ratio"] = 0.5;
    j["big"] = static_cast<long long>(1758000000000LL);   // a ms timestamp
    CHECK_EQ(j.dump(), std::string(R"({"xp":125000,"ratio":0.5,"big":1758000000000})"));
}

// Check that JSON escapes and unescapes text.
// Time O(n log n), space O(bytes + depth).
TEST(json_escapes_and_unescapes_text) {
    Json j = Json::object();
    j["name"] = std::string("quote\" back\\slash\nnewline\ttab");
    const std::string dumped = j.dump();
    const Json back = Json::parseOrNull(dumped);
    CHECK_EQ(back["name"].asString(), j["name"].asString());

    // Unicode escapes, including a surrogate pair, must decode to UTF-8.
    const Json uni = Json::parseOrNull(R"({"s":"é😀"})");
    CHECK_EQ(uni["s"].asString(), std::string("\xC3\xA9\xF0\x9F\x98\x80"));
}

// Check that JSON rejects malformed input without clobbering the target.
// Time O(bytes * log fields), space O(bytes + depth).
TEST(json_rejects_malformed_input_without_clobbering_the_target) {
    Json target = Json::parseOrNull(R"({"keep":"me"})");
    std::string err;
    CHECK(!Json::parse("{\"a\":", target, err));
    CHECK(!err.empty());
    // A failed parse must leave the caller's existing document intact — the
    // database loader depends on this to refuse writes rather than lose data.
    CHECK_EQ(target["keep"].asString(), std::string("me"));

    CHECK(!Json::parse("{} trailing", target, err));
    CHECK(!Json::parse("[1,2", target, err));
    CHECK(!Json::parse("", target, err));
}

// Check that JSON pretty printing is reparseable.
// Time O(n log n), space O(bytes + depth).
TEST(json_pretty_printing_is_reparseable) {
    const Json j = Json::parseOrNull(R"({"a":[1,2,{"b":null}],"c":{}})");
    const std::string pretty = j.dump(2);
    CHECK(pretty.find('\n') != std::string::npos);
    CHECK_EQ(Json::parseOrNull(pretty).dump(), j.dump());
}

// ---------------------------------------------------------------------------
// Game constants and components
// ---------------------------------------------------------------------------

#include "shared/ecs/components/bounty.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/drop.h"
#include "shared/ecs/components/effect.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/loadout.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/petal.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/spatial.h"
#include "shared/game/rarity.h"

// Check that rarity round trips through its name.
// Time O(bytes), space O(bytes).
TEST(rarity_round_trips_through_its_name) {
    for (int i = 0; i < kRarityCount; ++i) {
        const Rarity r = static_cast<Rarity>(i);
        CHECK_EQ(parseRarity(rarityName(r)), r);
    }
    // Unknown text degrades to common rather than failing a load.
    CHECK_EQ(parseRarity("nonsense"), Rarity::Common);
    CHECK_EQ(parseRarity(""), Rarity::Common);
}

// Check that rarity steps clamp at both ends.
// Time O(1), space O(1).
TEST(rarity_steps_clamp_at_both_ends) {
    CHECK_EQ(downgradeRarity(Rarity::Common), Rarity::Common);
    CHECK_EQ(upgradeRarity(Rarity::Apex), Rarity::Apex);
    CHECK_EQ(upgradeRarity(Rarity::Common), Rarity::Uncommon);
    CHECK_EQ(downgradeRarity(Rarity::Apex), Rarity::Eternal);
    CHECK_EQ(clampRarity(-5), Rarity::Common);
    // Any tier, universal included; the ladder clamp stops at apex.
    CHECK_EQ(clampRarity(999), Rarity::Admin);
    CHECK_EQ(clampLadderRarity(999), Rarity::Apex);
    CHECK_EQ(clampLadderRarity(-5), Rarity::Common);
}

// Check that rarity scaling is monotonic.
// Time O(1), space O(1).
TEST(rarity_scaling_is_monotonic) {
    for (int i = 1; i < kLadderRarityCount; ++i) {
        CHECK(kMobHealthScale[i] > kMobHealthScale[i - 1]);
        CHECK(kMobDamageScale[i] > kMobDamageScale[i - 1]);
        CHECK(kMobSizeScale[i] > kMobSizeScale[i - 1]);
        CHECK(petalStatScale(static_cast<Rarity>(i)) > petalStatScale(static_cast<Rarity>(i - 1)));
        CHECK(petalHealScale(static_cast<Rarity>(i)) > petalHealScale(static_cast<Rarity>(i - 1)));
    }
    // Above the ladder only health and damage climb.
    CHECK(petalStrengthScale(Rarity::Universal) > petalStrengthScale(Rarity::Apex));
    // Healing softens above mythic instead of continuing to triple.
    const double mythic = petalHealScale(Rarity::Mythic);
    CHECK_NEAR(petalHealScale(Rarity::Ultra) / mythic, std::sqrt(3.0), 1e-9);
    CHECK_NEAR(petalStatScale(Rarity::Ultra) / petalStatScale(Rarity::Mythic), 3.0, 1e-9);
    // Modifiers stay linear, 1x to 4x across common..eternal.
    CHECK_NEAR(petalModifierScale(Rarity::Common), 1.0, 1e-9);
    CHECK_NEAR(petalModifierScale(Rarity::Eternal), 4.0, 1e-9);
}

// Check that universal sits above the ladder and nothing climbs to it.
// Time O(bytes), space O(bytes).
TEST(universal_sits_above_the_ladder_and_nothing_climbs_to_it) {
    CHECK_EQ(rarityIndex(Rarity::Universal), kLadderRarityCount);
    CHECK_EQ(kRarityCount, kLadderRarityCount + 2);
    CHECK(parseRarity("universal") == Rarity::Universal);
    CHECK_EQ(std::string(rarityLabel(Rarity::Universal)), std::string("Universal"));
    CHECK_EQ(rarityColor(Rarity::Universal), 0x555555u);

    // Read off the wire or out of a save it is itself; out of arithmetic -- a
    // nest's offset, a spawn roll -- it is an apex.
    CHECK(clampRarity(rarityIndex(Rarity::Universal)) == Rarity::Universal);
    CHECK(clampLadderRarity(rarityIndex(Rarity::Universal)) == Rarity::Apex);
    CHECK(ladderRarity(Rarity::Universal) == Rarity::Apex);
    CHECK(ladderRarity(Rarity::Eternal) == Rarity::Eternal);

    // Nothing upgrades into it, and nothing crafts out of it or of apex.
    CHECK(upgradeRarity(Rarity::Eternal) == Rarity::Apex);
    CHECK(upgradeRarity(Rarity::Apex) == Rarity::Apex);
    CHECK(upgradeRarity(Rarity::Universal) == Rarity::Universal);
    CHECK(downgradeRarity(Rarity::Universal) == Rarity::Apex);
    CHECK(craftsOutOf(Rarity::Eternal));
    CHECK(!craftsOutOf(Rarity::Apex));
    CHECK(!craftsOutOf(Rarity::Universal));
    CHECK_EQ(oracleCraftCost(Rarity::Universal), 0);
    CHECK_NEAR(dropUpgradeChance(Rarity::Apex), 0.0, 1e-12);

    // 3x on health and damage, and apex on every other curve.
    CHECK_NEAR(petalStrengthScale(Rarity::Universal) / petalStrengthScale(Rarity::Apex),
               3.0, 1e-12);
    for (int i = 0; i < kLadderRarityCount; ++i) {
        const Rarity r = static_cast<Rarity>(i);
        CHECK_NEAR(petalStrengthScale(r), petalStatScale(r), 1e-9);
    }
    // Check whether both entries match.
    // Callback time O(1), space O(1).
    const auto same = [](double universal, double apex) {
        return std::fabs(universal - apex) <= std::fabs(apex) * 1e-12;
    };
    CHECK(same(petalStatScale(Rarity::Universal), petalStatScale(Rarity::Apex)));
    CHECK(same(petalHealScale(Rarity::Universal), petalHealScale(Rarity::Apex)));
    CHECK(same(petalManaScale(Rarity::Universal), petalManaScale(Rarity::Apex)));
    CHECK(same(petalZoomScale(Rarity::Universal), petalZoomScale(Rarity::Apex)));
    CHECK(same(petalModifierScale(Rarity::Universal), petalModifierScale(Rarity::Apex)));
    CHECK(same(petalEvasionScale(0.03, Rarity::Universal), petalEvasionScale(0.03, Rarity::Apex)));
    CHECK(same(petalAggroRangeScale(0.75, Rarity::Universal),
               petalAggroRangeScale(0.75, Rarity::Apex)));
    CHECK(same(antennaeVisionRangeScale(Rarity::Universal), antennaeVisionRangeScale(Rarity::Apex)));
    CHECK_NEAR(stallPower(Rarity::Universal, Rarity::Apex), 1.0, 1e-12);
    CHECK_NEAR(reflectionScale(Rarity::Universal, Rarity::Apex), 1.0, 1e-12);
    CHECK_NEAR(reflectionScale(Rarity::Apex, Rarity::Universal), 1.0, 1e-12);
}

// Check that craft and drop odds stay in range.
// Time O(1), space O(1).
TEST(craft_and_drop_odds_stay_in_range) {
    for (int i = 0; i < kRarityCount; ++i) {
        const Rarity r = static_cast<Rarity>(i);
        const double craft = craftSuccessChance(r);
        CHECK(craft > 0.0 && craft <= 0.64);
        const double up = dropUpgradeChance(r);
        CHECK(up >= 0.0 && up < 1.0);
        const double down = dropDowngradeChance(r);
        CHECK(down >= 0.0 && down < 1.0);
    }
    CHECK_NEAR(dropUpgradeChance(Rarity::Apex), 0.0, 1e-12);
    CHECK_NEAR(dropDowngradeChance(Rarity::Common), 0.0, 1e-12);
    CHECK_NEAR(dropDowngradeChance(Rarity::Uncommon), 1.0 / 65.0, 1e-12);
    CHECK_NEAR(dropDowngradeChance(Rarity::Rare), 1.0 / 33.0, 1e-12);
    // Crafting gets harder, never easier, as tiers climb -- over the tiers
    // anything crafts out of (craftsOutOf): apex and up have no rung above.
    for (int i = 1; i < kRarityCount && craftsOutOf(static_cast<Rarity>(i)); ++i) {
        CHECK(craftSuccessChance(static_cast<Rarity>(i)) <
              craftSuccessChance(static_cast<Rarity>(i - 1)));
    }
}

// Check that stall power never exceeds full.
// Time O(1), space O(1).
TEST(stall_power_never_exceeds_full) {
    CHECK_NEAR(stallPower(Rarity::Rare, Rarity::Rare), 1.0, 1e-12);
    // Out-rareing the target buys reliability, not a stronger slow.
    CHECK_NEAR(stallPower(Rarity::Apex, Rarity::Common), 1.0, 1e-12);
    CHECK_NEAR(stallPower(Rarity::Common, Rarity::Uncommon), 1.0 / 3.0, 1e-12);
    CHECK(stallPower(Rarity::Common, Rarity::Mythic) < 0.01);
}

// Check that level curve is consistent with its inverse.
// Time O(items), space O(1).
TEST(level_curve_is_consistent_with_its_inverse) {
    double total = 0;
    for (int level = 1; level < 60; ++level) {
        const LevelProgress at = levelFromTotalXp(total);
        CHECK_EQ(at.level, level);
        CHECK_NEAR(at.xpIntoLevel, 0.0, 1e-6);
        // One XP short of the threshold must still be the previous level.
        const LevelProgress justUnder = levelFromTotalXp(total + xpForNextLevel(level) - 1.0);
        CHECK_EQ(justUnder.level, level);
        total += xpForNextLevel(level);
    }
    CHECK_EQ(levelFromTotalXp(0).level, 1);
    CHECK_EQ(levelFromTotalXp(-100).level, 1);
}

// Check that level curve has no cap.
// Time O(items), space O(1).
TEST(level_curve_has_no_cap) {
    // Past the old 500 the curve carries on: halfway into level 600 reads as
    // 600, however far the summed total has drifted from exact by then.
    double total = 0;
    for (int level = 1; level < 600; ++level) total += xpForNextLevel(level);
    const LevelProgress at = levelFromTotalXp(total + xpForNextLevel(600) * 0.5);
    CHECK_EQ(at.level, 600);
    CHECK_EQ(at.xpForNext, xpForNextLevel(600));

    // An absurd total still terminates, at a level the u16 on the wire holds,
    // and leaves a finite threshold over a finite remainder for the bars.
    const LevelProgress huge = levelFromTotalXp(1e300);
    CHECK(huge.level > 600);
    CHECK(huge.level <= 65535);
    CHECK(std::isfinite(huge.xpForNext));
    CHECK(huge.xpIntoLevel < huge.xpForNext);
    // The top of what a double holds, and past it.
    const int top = levelFromTotalXp(std::numeric_limits<double>::max()).level;
    CHECK(top >= huge.level);
    CHECK(top <= 65535);
    CHECK_EQ(levelFromTotalXp(std::numeric_limits<double>::infinity()).level, top);
    CHECK_EQ(levelFromTotalXp(std::numeric_limits<double>::quiet_NaN()).level, 1);
}

// Check that derived player stats follow the typescript level curve.
// Time O(1), space O(1).
TEST(derived_player_stats_follow_the_typescript_level_curve) {
    CHECK_NEAR(maxHealthForLevel(1), 110.0, 1e-9);
    CHECK_NEAR(bodyDamageForLevel(1), 6.0, 1e-9);
    CHECK(maxHealthForLevel(30) > maxHealthForLevel(29));
    CHECK_NEAR(maxHealthForLevel(130), 30000.0, 1e-9);
    // Linear: every level adds the same amount.
    CHECK_NEAR(maxHealthForLevel(30) - maxHealthForLevel(29),
               maxHealthForLevel(100) - maxHealthForLevel(99), 1.0);
    CHECK_NEAR(maxHealthForLevel(30), 6829.0, 1e-9);
    CHECK_NEAR(bodyDamageForLevel(30), 170.0, 1e-9);
    // Level changes health and damage; collision size comes only from petals.
    CHECK_NEAR(playerRadiusForLevel(100), kPlayerBaseRadius, 1e-9);
}

// Check that movement converges to the requested velocity.
// Time O(1), space O(1).
TEST(movement_converges_to_the_requested_velocity) {
    MoveState state;
    const Vec2 target{kPlayerMaxSpeed, 0};
    for (int i = 0; i < 200; ++i) integrateVelocity(state, target, net::kTickSeconds);
    CHECK_NEAR(state.velocity.x, kPlayerMaxSpeed, 0.5);
    CHECK_NEAR(state.velocity.y, 0.0, 1e-9);

    // Releasing input decays back toward rest rather than stopping dead.
    for (int i = 0; i < 200; ++i) integrateVelocity(state, {0, 0}, net::kTickSeconds);
    CHECK_NEAR(state.velocity.length(), 0.0, 0.5);
}

// Check that movement is frame rate independent.
// Time O(1), space O(1).
TEST(movement_is_frame_rate_independent) {
    // One big step and many small ones covering the same time must agree,
    // or a high-refresh client would out-accelerate a low-refresh one.
    MoveState coarse, fine;
    const Vec2 target{kPlayerMaxSpeed, 0};
    for (int i = 0; i < 10; ++i) integrateVelocity(coarse, target, 0.1);
    for (int i = 0; i < 100; ++i) integrateVelocity(fine, target, 0.01);
    CHECK_NEAR(coarse.velocity.x, fine.velocity.x, 1.0);
}

// Check that cursor distance maps to speed linearly then caps.
// Time O(1), space O(1).
TEST(cursor_distance_maps_to_speed_linearly_then_caps) {
    CHECK_NEAR(desiredVelocity(Vec2{0, 0}, kPlayerMaxSpeed).length(), 0.0, 1e-9);
    // Half the full-speed distance is half speed.
    CHECK_NEAR(desiredVelocity(Vec2{kFullSpeedCursorDistance / 2, 0}, kPlayerMaxSpeed).length(),
               kPlayerMaxSpeed / 2, 1e-6);
    // Beyond it, capped -- throwing the cursor further does not go faster.
    CHECK_NEAR(desiredVelocity(Vec2{kFullSpeedCursorDistance * 10, 0}, kPlayerMaxSpeed).length(),
               kPlayerMaxSpeed, 1e-6);
    // The quantised wire form agrees with the cursor form.
    CHECK_NEAR(desiredVelocity(0.0, 1.0, kPlayerMaxSpeed).x, kPlayerMaxSpeed, 1e-9);
    CHECK_NEAR(desiredVelocity(0.0, 0.0, kPlayerMaxSpeed).length(), 0.0, 1e-12);
}

// Check that sections tile the world and reject outside.
// Time O(1), space O(1).
TEST(sections_tile_the_world_and_reject_outside) {
    CHECK_EQ(sectionAt({1, 1}), 0);
    CHECK_EQ(sectionAt({kWorldSize - 1, kWorldSize - 1}), kSectionCount - 1);
    CHECK_EQ(sectionAt({kSectionSize * 1.5, kSectionSize * 0.5}), 1);
    CHECK_EQ(sectionAt({-1, 10}), -1);
    CHECK_EQ(sectionAt({10, kWorldSize + 1}), -1);
}

// Check that hit cooldowns gate repeat damage and prune.
// Time O(entries), space O(entries).
TEST(hit_cooldowns_gate_repeat_damage_and_prune) {
    HitCooldowns cd;
    const Entity victim = makeEntity(5, 0);
    CHECK(cd.ready(victim, 1000));
    cd.arm(victim, 1500);
    CHECK(!cd.ready(victim, 1000));
    CHECK(cd.ready(victim, 1500));
    // A different victim is unaffected by the first one's cooldown.
    CHECK(cd.ready(makeEntity(6, 0), 1000));
    // Re-arming updates in place rather than growing the list.
    cd.arm(victim, 2000);
    CHECK_EQ(cd.entries.size(), std::size_t(1));
    CHECK(!cd.ready(victim, 1900));
    // Pruning drops what has expired, so a long-lived petal does not carry
    // every mob it has ever grazed.
    cd.arm(makeEntity(7, 0), 900);
    CHECK_EQ(cd.entries.size(), std::size_t(2));
    cd.prune(1000);
    CHECK_EQ(cd.entries.size(), std::size_t(1));
}

// Check that hit cooldowns try arm gates per victim and reuses spent slots.
// Time O(entries), space O(1).
TEST(hit_cooldowns_try_arm_gates_per_victim_and_reuses_spent_slots) {
    HitCooldowns cd;
    const Entity first = makeEntity(5, 0), second = makeEntity(6, 0), third = makeEntity(7, 0);
    CHECK(cd.tryArm(first, 0, 1000));
    // Another victim is free on the same tick; the first is not.
    CHECK(cd.tryArm(second, 0, 1000));
    CHECK(!cd.tryArm(first, 999, 1999));
    CHECK_EQ(cd.entries.size(), std::size_t(2));
    // At the window's end the first may be hit again, re-armed in place.
    CHECK(cd.tryArm(first, 1000, 2000));
    CHECK_EQ(cd.entries.size(), std::size_t(2));
    // A new victim takes the second's spent slot rather than growing the list.
    CHECK(cd.tryArm(third, 1500, 2500));
    CHECK_EQ(cd.entries.size(), std::size_t(2));
    CHECK(!cd.ready(third, 2000));
    CHECK(cd.ready(second, 1500));
}

// Check that bounty credits accumulate per player.
// Time O(1), space O(1).
TEST(bounty_credits_accumulate_per_player) {
    Bounty b;
    const Entity a = makeEntity(1, 0), c = makeEntity(2, 0);
    b.credit(a, 10);
    b.credit(c, 5);
    b.credit(a, 7);
    CHECK_EQ(b.contributors().size(), std::size_t(2));
    CHECK_NEAR(b.contributors()[0].damage, 17.0, 1e-9);
    CHECK_NEAR(b.contributors()[1].damage, 5.0, 1e-9);
}

// Check that components can all be attached to one world.
// Time O(bytes + components log components), space O(bytes + components).
TEST(components_can_all_be_attached_to_one_world) {
    // Registering every component type and exercising an archetype move over
    // the non-trivial ones catches a missing FLIX_COMPONENT or a component that
    // is not default-constructible.
    World w;
    const Entity e = w.create();
    w.add<Transform>(e, Transform{{100, 200}, 1.0});
    w.add<Motion>(e);
    w.add<Body>(e);
    w.add<Health>(e, Health{50, 100, 0, 0});
    w.add<Faction>(e);
    w.add<PlayerTag>(e);
    w.add<PlayerAccount>(e, PlayerAccount{"u1", "bob", 7, false});
    w.add<Loadout>(e);
    w.add<PetalRing>(e);
    w.add<PlayerInput>(e);
    w.add<PlayerProgress>(e);
    w.add<PlayerModifiers>(e);
    w.add<PlayerLocation>(e);
    w.add<HitCooldowns>(e);
    w.add<Bounty>(e);
    w.add<NetId>(e, NetId{42});
    w.add<Replicated>(e);

    CHECK_EQ(w.get<PlayerAccount>(e).username, std::string("bob"));
    CHECK_NEAR(w.get<Transform>(e).position.x, 100.0, 1e-12);
    CHECK_NEAR(w.get<Health>(e).fraction(), 0.5, 1e-12);
    CHECK_EQ(w.get<NetId>(e).value, std::uint32_t(42));

    // Adding one more component relocates every one of the above.
    w.add<Afflictions>(e);
    CHECK_EQ(w.get<PlayerAccount>(e).username, std::string("bob"));
    CHECK_EQ(w.get<NetId>(e).value, std::uint32_t(42));

    const Entity mob = w.create();
    w.add<MobTag>(mob);
    w.add<MobType>(mob);
    w.add<MobAi>(mob);
    w.add<ContactDamage>(mob);
    w.add<Spawner>(mob);
    w.add<BodySegment>(mob);
    const Entity drop = w.create();
    w.add<DropTag>(drop);
    w.add<DropItem>(drop);
    const Entity shot = w.create();
    w.add<ProjectileTag>(shot);
    w.add<Projectile>(shot);
    w.add<Lifetime>(shot);
    const Entity fx = w.create();
    w.add<GroundEffectTag>(fx);
    w.add<GroundEffect>(fx);
    const Entity petal = w.create();
    w.add<PetalTag>(petal);
    w.add<PetalInstance>(petal);
    w.add<Pet>(petal);
    w.add<Knockback>(petal);
    w.add<Dead>(petal);

    CHECK(w.size() >= 5);
    CHECK(componentCount() > 20);
}

// --- a component whose defaults are not all zero -----------------------------
namespace {
struct Defaults {
    double scale = 1.0;
    int count = 7;
    bool enabled = true;
    std::uint16_t sentinel = 0xFFFF;
};
} // namespace
FLIX_COMPONENT(Defaults);

// Check that components keep their in class initialisers.
// Time O(components log components), space O(components).
TEST(components_keep_their_in_class_initialisers) {
    // Zeroing a trivially-copyable component instead of constructing it looks
    // like a harmless optimisation and silently discards every default. A
    // `speedScale = 1.0` arriving as 0.0 makes a system multiply by nothing.
    World w;
    const Entity e = w.create();
    w.add<Defaults>(e);
    CHECK_NEAR(w.get<Defaults>(e).scale, 1.0, 1e-12);
    CHECK_EQ(w.get<Defaults>(e).count, 7);
    CHECK_EQ(w.get<Defaults>(e).enabled, true);
    CHECK_EQ(w.get<Defaults>(e).sentinel, std::uint16_t(0xFFFF));

    // Also after an archetype move, and in a recycled row.
    w.add<THealth>(e, THealth{5});
    CHECK_NEAR(w.get<Defaults>(e).scale, 1.0, 1e-12);
    CHECK_EQ(w.get<Defaults>(e).sentinel, std::uint16_t(0xFFFF));

    w.destroy(e);
    const Entity recycled = w.create();
    w.add<Defaults>(recycled);
    CHECK_NEAR(w.get<Defaults>(recycled).scale, 1.0, 1e-12);
    CHECK_EQ(w.get<Defaults>(recycled).count, 7);
}

// Check that the game's own components arrive with their defaults.
// Time O(components log components), space O(components).
TEST(the_games_own_components_arrive_with_their_defaults) {
    World w;
    const Entity e = w.create();
    // These are the ones a system multiplies by; a zeroed default here is an
    // entity that cannot move, cannot be hurt, and has no petals.
    CHECK_NEAR(w.add<PlayerModifiers>(e).speedScale, 1.0, 1e-12);
    CHECK_NEAR(w.get<PlayerModifiers>(e).damageScale, 1.0, 1e-12);
    CHECK_NEAR(w.get<PlayerModifiers>(e).attackRange, 0.0, 1e-12);
    CHECK_NEAR(w.get<PlayerModifiers>(e).cameraZoom, 1.0, 1e-12);
    CHECK_NEAR(w.get<PlayerModifiers>(e).maxHealthScale, 1.0, 1e-12);
    CHECK_NEAR(w.add<Afflictions>(e).slowFactor, 1.0, 1e-12);
    CHECK_NEAR(w.add<Body>(e).mass, 1.0, 1e-12);
    CHECK(w.get<Body>(e).radius > 0);
    CHECK_NEAR(w.add<GroundEffect>(e).slowFactor, 1.0, 1e-12);

    const Entity p = w.create();
    // An empty loadout slot must read as empty, not as petal index 0.
    CHECK_EQ(w.add<Loadout>(p).slots[0].configIndex, kNoPetal);
    CHECK(w.get<Loadout>(p).slots[3].empty());
}

// Check that admin rarity stays outside all progression ladders.
// Time O(bytes), space O(bytes).
TEST(admin_rarity_stays_outside_all_progression_ladders) {
    CHECK_EQ(rarityIndex(Rarity::Admin), rarityIndex(Rarity::Universal) + 1);
    CHECK_EQ(parseRarity("admin"), Rarity::Admin);
    CHECK_EQ(std::string(rarityLabel(Rarity::Admin)), std::string("Admin"));
    CHECK_EQ(ladderRarity(Rarity::Admin), Rarity::Apex);
    CHECK_EQ(upgradeRarity(Rarity::Apex), Rarity::Apex);
    CHECK_EQ(upgradeRarity(Rarity::Universal), Rarity::Universal);
    CHECK(!craftsOutOf(Rarity::Admin));
    CHECK_EQ(oracleCraftCost(Rarity::Admin), 0);
}

// Check that the icosahedron ricochet limits increase with rarity.
// Time O(1), space O(1).
TEST(icosahedron_ricochet_limits_increase_with_rarity) {
    CHECK_EQ(icosahedronMaxHits(Rarity::Common), 4);
    CHECK_EQ(icosahedronMaxHits(Rarity::Apex), 20);
    CHECK_EQ(icosahedronMaxHits(Rarity::Universal), 24);
    CHECK_EQ(icosahedronMaxHits(Rarity::Admin), 32);
    for (int i = 1; i < kRarityCount; ++i) {
        CHECK(icosahedronMaxHits(static_cast<Rarity>(i)) >
              icosahedronMaxHits(static_cast<Rarity>(i - 1)));
    }
}
