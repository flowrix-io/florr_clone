// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"

#include "shared/core/json.h"
#include "shared/game/config.h"
#include "shared/game/petal_effects.h"

#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>
#include "fixture_content.h"
#include "test_data.h"

using namespace flix;

namespace {

// The shipped files, as the build staged them (see test_data.h).
// Get the mobs path.
// Time O(bytes), space O(bytes).
std::string mobsPath() { return testsupport::dataFile("mobs.json"); }
// Get the petals path.
// Time O(bytes), space O(bytes).
std::string petalsPath() { return testsupport::dataFile("petals.json"); }

/// The shipped content, loaded once: parsing 220KB of JSON with inline SVG in
/// every entry is not something to repeat per test case.
struct Shipped {
    ContentRegistry registry;
    bool ok = false;
    std::string error;
};

// Load the shipped game data.
// Time O(T), space O(S).
const Shipped& shipped() {
    // Read the current state.
    // Callback time O(T), space O(S) (including loadFiles() and mobsPath()).
    static const Shipped state = [] {
        Shipped s;
        s.ok = s.registry.loadFiles(mobsPath(), petalsPath(), s.error);
        return s;
    }();
    return state;
}

// This file's scratch directory, and the shared file helpers (test_data.h).
// Get the temporary directory.
// Time O(bytes + iterations), space O(bytes).
std::string tempDir() { return testsupport::tempDir("flix_config_tests"); }
// Choose a temporary path for the test.
// Time O(bytes + iterations), space O(bytes).
std::string tempPath(const char* name) { return tempDir() + "/" + name; }
using testsupport::readText;
using testsupport::shippedJson;
using testsupport::writeText;

/// The mobs the loader has to synthesise a `<mob>_egg` for, in mobs.json's
/// own order, read off the two files: every mob that is not a pet -- a pet is
/// not something that lays an egg -- and has no hand-written egg in
/// petals.json, which wins over a generated one. The rule src/petals.ts
/// applied when it appended the eggs to BASE_PETAL_CONFIGS.
/// Get the generated egg mobs.
/// Time O(n^2), space O(bytes + keys + depth) (amortized).
std::vector<std::string> generatedEggMobs() {
    const Json& petals = shippedJson("petals.json");
    std::vector<std::string> out;
    for (const std::string& id : shippedJson("mobs.json").keys()) {
        const bool pet = id.size() >= 4 && id.compare(id.size() - 4, 4, "_pet") == 0;
        if (pet || petals.contains(id + "_egg")) continue;
        out.push_back(id);
    }
    return out;
}

// Check whether a warning was issued.
// Time O(n^3), space O(1).
bool warned(const ContentRegistry& r, const std::string& needle) {
    for (const std::string& w : r.warnings()) {
        if (w.find(needle) != std::string::npos) return true;
    }
    return false;
}

// Check whether the value is finite.
// Time O(1), space O(1).
bool finite(const MobStats& s) {
    return std::isfinite(s.health) && std::isfinite(s.damage) && std::isfinite(s.radius) &&
           std::isfinite(s.mass) && std::isfinite(s.speed) && std::isfinite(s.xp) &&
           std::isfinite(s.aggroRange) && std::isfinite(s.attackCooldownMillis) &&
           std::isfinite(s.poisonPerSecond) && std::isfinite(s.poisonDurationMillis) &&
           std::isfinite(s.visualScale) && std::isfinite(s.spawnWeight);
}

// Check whether the value is finite.
// Time O(1), space O(1).
bool finite(const PetalStats& s) {
    return std::isfinite(s.damage) && std::isfinite(s.health) && std::isfinite(s.reloadMillis) &&
           std::isfinite(s.reflectionSpeedMultiplier) &&
           std::isfinite(s.reflectionDamageMultiplier) &&
           std::isfinite(s.poisonPerSecond) && std::isfinite(s.poisonDurationMillis) &&
           std::isfinite(s.heal) && std::isfinite(s.healChargeMillis) &&
           std::isfinite(s.passiveHealPerSecond) && std::isfinite(s.knockback) &&
           std::isfinite(s.shield) && std::isfinite(s.slowFactor) &&
           std::isfinite(s.slowDurationMillis) && std::isfinite(s.radius) &&
           std::isfinite(s.damageIntervalMillis) && std::isfinite(s.cameraZoom) &&
           std::isfinite(s.visualScale) &&
           std::isfinite(s.modifiers.maxHealth) && std::isfinite(s.modifiers.speed) &&
           std::isfinite(s.modifiers.attackRange) && std::isfinite(s.modifiers.rotationSpeed) &&
           std::isfinite(s.modifiers.playerRadius) && std::isfinite(s.modifiers.damage) &&
           std::isfinite(s.modifiers.luck) && std::isfinite(s.modifiers.magnetism) &&
           std::isfinite(s.modifiers.aggroRadius) &&
           std::isfinite(s.modifiers.petalAttractionRadius) &&
           std::isfinite(s.modifiers.poisonArmor);
}

// A pair of tiny content files, written to disk, for the failure modes the
// shipped data happens not to contain.
struct Synthetic {
    std::string mobs;
    std::string petals;
};

/// The mandatory `xp` and `price` fields are filled in for any entry that
/// did not name one -- see fixture_content.h. A case that is ABOUT those
/// fields writes them, and is passed through untouched.
/// Load the synthetic.
/// Time O(T), space O(S) (including loadFixtureContent() and tempDir()).
bool loadSynthetic(ContentRegistry& out, const Synthetic& files, std::string& error) {
    return test::loadFixtureContent(out, testsupport::tempDir("flix_config_synthetic"), files.mobs,
                                    files.petals, error);
}

/// The same, written EXACTLY as given. For the cases that are about a
/// mandatory field being missing, which the filler above would supply.
/// Load the synthetic raw.
/// Time O(T), space O(S) (including tempPath() and writeText()).
bool loadSyntheticRaw(ContentRegistry& out, const Synthetic& files, std::string& error) {
    const std::string mobs = tempPath("raw_mobs.json");
    const std::string petals = tempPath("raw_petals.json");
    if (!writeText(mobs, files.mobs) || !writeText(petals, files.petals)) {
        error = "could not write the synthetic content";
        return false;
    }
    return out.loadFiles(mobs, petals, error);
}

/// `petals` beside one plain mob, for a case about how a petal's entry is
/// read: a content pair needs a mob to load at all, and none of these cases
/// is about it. The shipped petals.json is the author's to rebalance, so a
/// case about the loader writes the entry it reads rather than borrowing one
/// whose numbers can change under it.
/// Load the petals.
/// Time O(bytes + T), space O(bytes + S) (including loadSynthetic()).
bool loadPetals(ContentRegistry& out, const char* petals) {
    Synthetic files;
    files.mobs = R"JSON({"plain": {"name": "Plain", "health": 3, "damage": 1, "size": 1}})JSON";
    files.petals = petals;
    std::string error;
    if (loadSynthetic(out, files, error)) return true;
    std::printf("    (fixture did not load: %s)\n", error.c_str());
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// Loading the shipped content
// ---------------------------------------------------------------------------

// Check that the whole custom namespace is reserved for designs.
// Time O(bytes + T), space O(bytes + S) (including loadSyntheticRaw()).
TEST(the_whole_custom_namespace_is_reserved_for_designs) {
    for (const std::string id : {"custom_mob:bug", "custom_petal:zap", "custom_other", "custom_"}) {
        ContentRegistry registry;
        std::string error;
        const std::string named = "{\"" + id + "\":{}}";
        CHECK(!loadSyntheticRaw(registry, {named, R"({"rose":{}})"}, error));
        CHECK(error.find("design prefix") != std::string::npos);
        CHECK(!loadSyntheticRaw(registry, {R"({"bee":{}})", named}, error));
        CHECK(error.find("design prefix") != std::string::npos);
    }
}

// Check that shipped content loads.
// Time O(bytes + T), space O(S).
TEST(shipped_content_loads) {
    const Shipped& s = shipped();
    if (!s.ok) std::printf("    (load error: %s)\n", s.error.c_str());
    CHECK(s.ok);
    // Every entry in mobs.json loads: nothing is dropped on the way in.
    CHECK_EQ(s.registry.mobCount(), shippedJson("mobs.json").size());
    // Every entry written in petals.json plus one generated egg for each mob
    // that is not a pet and has no hand-written egg -- exactly what the
    // TypeScript build appended to BASE_PETAL_CONFIGS at import time. Counted
    // off the files rather than written down: the author adds mobs and petals
    // all the time, and a pinned count only ever said when it was last bumped.
    const std::size_t eggs = generatedEggMobs().size();
    CHECK(eggs > 0);
    CHECK_EQ(s.registry.petalCount(), shippedJson("petals.json").size() + eggs);
    CHECK(s.registry.loaded());
    CHECK(s.registry.contentHash() != 0u);
}

// Check that the catalogue is the files own order with the eggs appended.
// Time O(n^2 + T), space O(bytes + S).
TEST(the_catalogue_is_the_files_own_order_with_the_eggs_appended) {
    const ContentRegistry& r = shipped().registry;
    const std::vector<std::uint16_t>& order = r.petalDisplayOrder();
    CHECK_EQ(order.size(), r.petalCount());

    // Every index exactly once: a catalogue that repeats or drops an entry is
    // a shop with a duplicate card or a missing one.
    std::vector<bool> seen(r.petalCount(), false);
    for (const std::uint16_t index : order) {
        CHECK(index < r.petalCount());
        CHECK(!seen[index]);
        seen[index] = true;
    }

    // petals.json's own key order, entry for entry, which is what the
    // TypeScript build's Object.keys(PETAL_CONFIG) yielded -- NOT the
    // alphabetical order the wire indices are assigned in, which would open
    // the shop on `air`.
    const std::vector<std::string>& written = shippedJson("petals.json").keys();
    CHECK(written.size() < order.size());
    for (std::size_t i = 0; i < written.size() && i < order.size(); ++i) {
        CHECK_EQ(r.petal(order[i]).id, written[i]);
    }
    // ...which can only tell the two orders apart while the file is not in
    // alphabetical order itself, and whether it is is the author's business.
    // A fixture written out of order tells them apart whatever the file does.
    {
        ContentRegistry fixture;
        CHECK(loadPetals(fixture, R"JSON({
          "zinnia": {"name": "Zinnia", "health": 1, "damage": 1, "size": 1, "cooldown": 1, "count": 1},
          "aster": {"name": "Aster", "health": 1, "damage": 1, "size": 1, "cooldown": 1, "count": 1}
        })JSON"));
        const std::vector<std::uint16_t>& fixtureOrder = fixture.petalDisplayOrder();
        CHECK(fixtureOrder.size() >= 2u);
        if (fixtureOrder.size() >= 2u) {
            CHECK_EQ(fixture.petal(fixtureOrder[0]).id, std::string("zinnia"));
            CHECK_EQ(fixture.petal(fixtureOrder[1]).id, std::string("aster"));
        }
        CHECK(fixture.petalIndex("aster") < fixture.petalIndex("zinnia"));
    }

    // The eggs come last, because that is where the reference appends them:
    // straight after the file's own last key, one per laying mob, in
    // mobs.json's order -- and nothing after them.
    std::size_t next = written.size();
    for (const std::string& mobId : generatedEggMobs()) {
        CHECK(next < order.size());
        if (next >= order.size()) break;
        CHECK_EQ(r.petal(order[next]).id, mobId + "_egg");
        ++next;
    }
    CHECK_EQ(next, order.size());

    // A generated egg carries the mob's colour in its art and hatches the mob
    // itself where it has no pet variant: a summoned soldier ant is a soldier
    // ant, and the yellow it wears is the client's (kPetBodyColor), not a
    // second mob's. Every generated one: which eggs petals.json writes by hand
    // instead is the author's choice.
    const std::vector<std::string> laying = generatedEggMobs();
    for (const std::string& mobId : laying) {
        const std::uint16_t egg = r.petalIndex(mobId + "_egg");
        const std::uint16_t mob = r.mobIndex(mobId);
        CHECK(egg != kInvalidIndex);
        CHECK(mob != kInvalidIndex);
        if (egg == kInvalidIndex || mob == kInvalidIndex) continue;
        const PetalConfig& p = r.petal(egg);
        const std::string pet =
            r.mobIndex(mobId + "_pet") != kInvalidIndex ? mobId + "_pet" : mobId;
        CHECK_EQ(p.name, r.mob(mob).name + " Egg");
        CHECK_EQ(p.petMobId, pet);
        CHECK_EQ(p.petMobIndex, r.mobIndex(pet));
        CHECK(p.image.find(r.mob(mob).color) != std::string::npos);
        CHECK(!p.isAdminPetal);
        // A pet is not something that lays an egg.
        if (pet != mobId) {
            CHECK_EQ(r.petalIndex(pet + "_egg"), kInvalidIndex);
        }
    }

    // The sun egg hatches a bee wearing the sun's art: every stat a bee's at
    // every tier, not the stationary giant the egg is named after. (Only while
    // the egg is the generated one; a hand-written sun egg hatches what it
    // says.)
    if (std::find(laying.begin(), laying.end(), "sun") == laying.end()) return;
    const PetalConfig& sunEgg = r.petal(r.petalIndex("sun_egg"));
    CHECK_EQ(sunEgg.petMobId, std::string("sun_pet"));
    const std::uint16_t bee = r.mobIndex("bee");
    const MobConfig& sunPet = r.mob(sunEgg.petMobIndex);
    CHECK(sunPet.beeFlight == r.mob(bee).beeFlight);
    CHECK(sunPet.beeChaseWeave == r.mob(bee).beeChaseWeave);
    CHECK(sunPet.emissive);
    for (int t = 0; t < kRarityCount; ++t) {
        const MobStats a = r.mobStats(sunEgg.petMobIndex, static_cast<Rarity>(t));
        const MobStats b = r.mobStats(bee, static_cast<Rarity>(t));
        CHECK_EQ(a.health, b.health);
        CHECK_EQ(a.damage, b.damage);
        CHECK_EQ(a.radius, b.radius);
        CHECK_EQ(a.mass, b.mass);
        CHECK_EQ(a.speed, b.speed);
        CHECK_EQ(a.chaseSpeed, b.chaseSpeed);
        CHECK_EQ(a.xp, b.xp);
        CHECK_EQ(a.aggroRange, b.aggroRange);
        CHECK_EQ(a.attackCooldownMillis, b.attackCooldownMillis);
    }
}

TEST(petal_rules_follow_the_entry_instead_of_the_catalogue_name) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "light": {"count":1}, "bomb": {"damage":2}, "mimic": {"count":1},
      "seed": {"mechanics":{"contactSummon":"plain","summonCount":2,"mimickedAs":"hybrid"}},
      "hybrid": {
        "cooldown":800, "count":1, "rarityCounts":{"uncommon":2},
        "effect":{"onCollision":true,"lightning":"all","blastDamage":41},
        "mechanics":{"mimicLeft":true,"charges":2,"slamIntervalMs":300},
        "scaling":{"reloadFactor":0.5,"minReloadMs":150},
        "rarityStats":{"speed":[null,1.5,2,3,4,5,6,7,8,9]}
      }
    })JSON"));
    CHECK_EQ(r.petalStats(r.petalIndex("light"), Rarity::Apex).count, 1);
    CHECK(!r.petal(r.petalIndex("bomb")).effect.onCollision);
    CHECK(!petalMimicsLeft(r.petal(r.petalIndex("mimic"))));
    const auto index = r.petalIndex("hybrid");
    const auto& seed = r.petal(r.petalIndex("seed")).mechanics;
    CHECK_EQ(seed.contactSummon, r.mobIndex("plain"));
    CHECK_EQ(seed.summonCount, 2);
    CHECK_EQ(seed.mimickedAs, index);
    const auto& config = r.petal(index);
    CHECK(petalMimicsLeft(config));
    CHECK(config.effect.onCollision);
    CHECK(config.effect.lightning == PetalEffect::Lightning::All);
    CHECK_NEAR(config.effect.blastDamage, 41.0, 1e-9);
    CHECK_EQ(config.mechanics.initialCharges(Rarity::Admin), 6);
    CHECK_EQ(r.petalStats(index, Rarity::Uncommon).count, 2);
    CHECK_NEAR(r.petalStats(index, Rarity::Common).modifiers.speed, 1.0, 1e-9);
    CHECK_NEAR(r.petalStats(index, Rarity::Uncommon).modifiers.speed, 1.5, 1e-9);
    CHECK_NEAR(r.petalStats(index, Rarity::Rare).reloadMillis, 200.0, 1e-9);
    CHECK_NEAR(r.petalStats(index, Rarity::Apex).reloadMillis, 150.0, 1e-9);
    CHECK_NEAR(r.petalStats(index, Rarity::Universal).modifiers.speed,
               r.petalStats(index, Rarity::Apex).modifiers.speed, 1e-9);
}

TEST(invalid_petal_rules_fail_at_content_load) {
    for (const char* rule : {
             R"("effect":{"onSpawn":true,"consumeOnCollision":true,"shield":2})",
             R"("effect":{"onCollision":true,"lightning":"typo"})",
             R"("effect":{"onCollision":true,"heal":1},"mechanics":{"contactSummon":"plain"})",
             R"("effect":{"onBreak":true,"blastDamge":50})",
             R"("mechanics":{"maxCharge":3})",
             R"("mechanics":{"dungeonOnEquip":"plain"})",
             R"("mechanics":{"dungeonOnEquip":"missing"})",
             R"("mechanics":{"wardHitScale":0.02,"charges":2,"slamIntervalMs":50})",
             R"("scaling":{"reloadFactor":-0.5})",
             R"("rarityStats":{"cameraZoom":[1,1,1,1,1,1,1,1,1,0]})",
             R"("rarityStats":{"speed":[1,2]})"}) {
        ContentRegistry r;
        Synthetic files;
        files.mobs = R"({"plain":{"health":3,"damage":1,"size":1}})";
        files.petals = std::string(R"({"invalid":{)") + rule + "}}";
        std::string error;
        CHECK(!loadSynthetic(r, files, error));
        CHECK(error.find("petal 'invalid'") != std::string::npos);
    }
}

// Check that light and pollen gain petals with rarity.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(light_and_pollen_gain_petals_with_rarity) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "light": {"rarityCounts":{"uncommon":2,"epic":3,"mythic":5},
          "name": "Light", "health": 5, "damage": 7, "size": 1, "cooldown": 800, "count": 1},
      "pollen": {"rarityCounts":{"epic":2,"legendary":3},
          "name": "Pollen", "health": 5, "damage": 8, "size": 1, "cooldown": 1000, "count": 1},
      "plain": {"name": "Plain", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 2}
    })JSON"));
    const std::uint16_t light = r.petalIndex("light");
    const std::uint16_t pollen = r.petalIndex("pollen");
    CHECK(light != kInvalidIndex);
    CHECK(pollen != kInvalidIndex);

    // RARITY_OVERRIDES, not a scaling rule: these are literal per-tier counts.
    CHECK_EQ(r.petalStats(light, Rarity::Common).count, 1);
    CHECK_EQ(r.petalStats(light, Rarity::Epic).count, 3);
    CHECK_EQ(r.petalStats(light, Rarity::Mythic).count, 5);
    // florr's pollen: one to rare, two at epic, three from legendary.
    CHECK_EQ(r.petalStats(pollen, Rarity::Rare).count, 1);
    CHECK_EQ(r.petalStats(pollen, Rarity::Epic).count, 2);
    CHECK_EQ(r.petalStats(pollen, Rarity::Legendary).count, 3);
    CHECK_EQ(r.petalStats(pollen, Rarity::Apex).count, 3);
    // The pieces a tier adds share the authored piece's health, as florr's
    // do: an uncommon light is two pieces of 7.5 (15 split two ways).
    CHECK_NEAR(r.petalStats(light, Rarity::Uncommon).health, 7.5, 1e-9);
    CHECK_NEAR(r.petalStats(light, Rarity::Mythic).health, 5.0 * 243.0 / 5.0, 1e-9);
    // Everything else stays flat across the ladder.
    const std::uint16_t plain = r.petalIndex("plain");
    CHECK_EQ(r.petalStats(plain, Rarity::Apex).count, 2);
}

// Check that a glitch light gains petals with rarity as a light does.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(a_glitch_light_gains_petals_with_rarity_as_a_light_does) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "light": {"rarityCounts":{"uncommon":2,"epic":3,"mythic":5},
          "name": "Light", "health": 5, "damage": 7, "size": 1, "cooldown": 800, "count": 1},
      "glitch_light": {"rarityCounts":{"uncommon":2,"epic":3,"mythic":5},
          "name": "Glitch Light", "health": 5, "damage": 7, "size": 1, "cooldown": 800, "count": 1}
    })JSON"));
    const std::uint16_t light = r.petalIndex("light");
    const std::uint16_t glitch = r.petalIndex("glitch_light");
    CHECK(light != kInvalidIndex);
    CHECK(glitch != kInvalidIndex);
    CHECK_EQ(r.glitchFormOf(light), glitch);
    for (int t = 0; t < kRarityCount; ++t) {
        const Rarity tier = static_cast<Rarity>(t);
        CHECK_EQ(r.petalStats(glitch, tier).count, r.petalStats(light, tier).count);
    }
    // Not two petals that merely agree on a flat count.
    CHECK(r.petalStats(glitch, Rarity::Mythic).count > r.petalStats(glitch, Rarity::Common).count);
}

// Check that every shipped entry parses into something usable.
// Time O(items * groups + T), space O(S).
TEST(every_shipped_entry_parses_into_something_usable) {
    const ContentRegistry& r = shipped().registry;
    for (std::uint16_t i = 0; i < r.mobCount(); ++i) {
        const MobConfig& m = r.mob(i);
        CHECK(!m.id.empty());
        CHECK(!m.name.empty());
        CHECK(!m.image.empty());          // the SVG survives the load verbatim
        CHECK(m.health >= 0.0);
        CHECK(m.size >= 0.0);
        CHECK(m.speed >= 0.0);
        for (const MobGroupMember& member : m.groups) {
            CHECK(member.group < r.mobGroupCount());
            CHECK_EQ(member.mob, i);
        }
        CHECK_EQ(r.mobIndex(m.id), i);
    }
    for (std::uint16_t i = 0; i < r.petalCount(); ++i) {
        const PetalConfig& p = r.petal(i);
        CHECK(!p.id.empty());
        CHECK(!p.name.empty());
        CHECK(!p.image.empty());
        CHECK(std::isfinite(p.damage));
        CHECK(p.size > 0.0);
        CHECK(p.count >= 0);
        CHECK_EQ(r.petalIndex(p.id), i);
    }
}

// Check that no derived stat is ever nan or infinite.
// Time O(items + T), space O(S) (including shipped()).
TEST(no_derived_stat_is_ever_nan_or_infinite) {
    // The whole point of sanitising on load: one infinity reaching a position
    // takes a region of the world with it, and it can never be recovered from.
    const ContentRegistry& r = shipped().registry;
    for (std::uint16_t i = 0; i < r.mobCount(); ++i) {
        for (int tier = 0; tier < kRarityCount; ++tier) {
            CHECK(finite(r.mobStats(i, static_cast<Rarity>(tier))));
        }
    }
    for (std::uint16_t i = 0; i < r.petalCount(); ++i) {
        for (int tier = 0; tier < kRarityCount; ++tier) {
            CHECK(finite(r.petalStats(i, static_cast<Rarity>(tier))));
        }
    }
}

// Check that indices are sorted dense and stable across loads.
// Time O(items * bytes + T), space O(S).
TEST(indices_are_sorted_dense_and_stable_across_loads) {
    const ContentRegistry& first = shipped().registry;
    ContentRegistry second;
    std::string error;
    CHECK(second.loadFiles(mobsPath(), petalsPath(), error));

    CHECK_EQ(first.mobCount(), second.mobCount());
    CHECK_EQ(first.petalCount(), second.petalCount());
    CHECK_EQ(first.contentHash(), second.contentHash());

    // Sorted key order is what makes the index safe to put on the wire.
    for (std::uint16_t i = 1; i < first.mobCount(); ++i) {
        CHECK(first.mob(static_cast<std::uint16_t>(i - 1)).id < first.mob(i).id);
    }
    for (std::uint16_t i = 0; i < first.mobCount(); ++i) {
        CHECK_EQ(first.mob(i).id, second.mob(i).id);
        CHECK_EQ(second.mobIndex(first.mob(i).id), i);
    }
    for (std::uint16_t i = 1; i < first.petalCount(); ++i) {
        CHECK(first.petal(static_cast<std::uint16_t>(i - 1)).id < first.petal(i).id);
    }
    for (std::uint16_t i = 0; i < first.petalCount(); ++i) {
        CHECK_EQ(first.petal(i).id, second.petal(i).id);
    }
}

// Check that unknown IDs and out of range indices are safe.
// Time O(bytes + T), space O(bytes + S).
TEST(unknown_ids_and_out_of_range_indices_are_safe) {
    const ContentRegistry& r = shipped().registry;
    CHECK_EQ(r.mobIndex("no_such_mob"), kInvalidIndex);
    CHECK_EQ(r.petalIndex("no_such_petal"), kInvalidIndex);
    CHECK_EQ(r.mobIndex(""), kInvalidIndex);
    CHECK_EQ(r.petalIndex(""), kInvalidIndex);

    // These indices arrive from the wire; a corrupt one must cost a
    // wrong-looking entity, not the process.
    CHECK_EQ(r.mob(kInvalidIndex).id, std::string("<unknown>"));
    CHECK_EQ(r.petal(kInvalidIndex).id, std::string("<unknown>"));
    CHECK(finite(r.mobStats(kInvalidIndex, Rarity::Apex)));
    CHECK(finite(r.petalStats(kInvalidIndex, Rarity::Apex)));
    CHECK(!r.mobStats(kInvalidIndex, Rarity::Common).spawnable());
    CHECK(!r.petal(kInvalidIndex).breakable);
}

// ---------------------------------------------------------------------------
// Rarity scaling
// ---------------------------------------------------------------------------

// Check that mob stats scale across rarities.
// Time O(T), space O(S) (including shipped() and mobIndex()).
TEST(mob_stats_scale_across_rarities) {
    const ContentRegistry& r = shipped().registry;
    const std::uint16_t bee = r.mobIndex("bee");
    CHECK(bee != kInvalidIndex);

    // The body follows the bee's own `size` -- fitted to its artwork, so not
    // a round number -- up the size ladder.
    const double size = r.mob(bee).size;
    const MobStats common = r.mobStats(bee, Rarity::Common);
    CHECK_NEAR(common.health, 35.0, 1e-9);                 // config health, 1x
    CHECK_NEAR(common.damage, 50.0, 1e-9);
    CHECK_NEAR(common.radius, size * kMobSizeScale[0] * kMobBaseRadius, 1e-9);
    // gardn's mass, linear in the radius: 1 + radius / 25.
    CHECK_NEAR(common.mass, 1.0 + common.radius / kMassReferenceRadius, 1e-9);
    CHECK_NEAR(common.aggroRange, 100.0, 1e-9);
    CHECK(common.spawnable());

    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        const MobStats s = r.mobStats(bee, static_cast<Rarity>(tier));
        const std::size_t t = static_cast<std::size_t>(tier);
        CHECK_NEAR(s.health, 35.0 * kMobHealthScale[t], std::fabs(s.health) * 1e-9);
        CHECK_NEAR(s.damage, 50.0 * kMobDamageScale[t], std::fabs(s.damage) * 1e-9);
        CHECK_NEAR(s.radius, size * kMobSizeScale[t] * kMobBaseRadius, 1e-9);
        // Speed is deliberately flat: a rare bee is tougher, not faster.
        CHECK_NEAR(s.speed, common.speed, 1e-9);
        // Aggro range grows with the body, on the same ladder.
        CHECK_NEAR(s.aggroRange, 100.0 * kMobSizeScale[t] / kMobSizeScale[0], 1e-9);
    }
}

// Check that mob speed is converted to units per second.
// Time O(log fields + T), space O(S).
TEST(mob_speed_is_converted_to_units_per_second) {
    const ContentRegistry& r = shipped().registry;
    // One config point is a flower's top speed, so a bee's authored 0.1 is a
    // tenth of it.
    const MobStats bee = r.mobStats(r.mobIndex("bee"), Rarity::Common);
    CHECK_NEAR(bee.speed, 0.1 * kPlayerMaxSpeed, 1e-9);
    // Speed 1 IS the player's: a fly flies at whatever fraction of a flower its
    // entry states, read off the file because that fraction is the author's.
    CHECK_NEAR(r.mobStats(r.mobIndex("fly"), Rarity::Common).speed,
               shippedJson("mobs.json")["fly"]["speed"].asDouble() * kPlayerMaxSpeed, 1e-9);
    // A bee chases at gardn's neutral 0.975 of a flower (`chase_speed`), but
    // that replaces the PURSUIT step only: an unprovoked bee still drifts at
    // its own speed, which is why the chase lives on a separate field.
    CHECK_NEAR(bee.chaseSpeed, 0.975 * kPlayerMaxSpeed, 1e-9);
    // gardn's scorpion outruns a flower; a mob that states no chase pursues
    // at its own speed.
    CHECK_NEAR(r.mobStats(r.mobIndex("scorpion"), Rarity::Common).chaseSpeed,
               1.2 * kPlayerMaxSpeed, 1e-9);
    // The florr variants chase as the gardn mob they are a variant of.
    CHECK_NEAR(r.mobStats(r.mobIndex("hel_beetle"), Rarity::Common).chaseSpeed,
               r.mobStats(r.mobIndex("beetle"), Rarity::Common).chaseSpeed, 1e-9);
    CHECK_NEAR(r.mobStats(r.mobIndex("golden_leafbug"), Rarity::Common).chaseSpeed,
               r.mobStats(r.mobIndex("leafbug"), Rarity::Common).chaseSpeed, 1e-9);
    const MobStats roach = r.mobStats(r.mobIndex("roach"), Rarity::Common);
    CHECK_NEAR(roach.chaseSpeed, roach.speed, 1e-9);

    const MobStats hole = r.mobStats(r.mobIndex("ant_hole"), Rarity::Common);
    CHECK_NEAR(hole.speed, 0.0, 1e-9);
    CHECK_NEAR(hole.chaseSpeed, 0.0, 1e-9);
}

// Check that petal stats scale across rarities.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(petal_stats_scale_across_rarities) {
    // What is under test is the ladder the common figures are run up, not the
    // numbers the author chose, so the entries are written here.
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "plain": {"name": "Plain", "health": 12, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
      "healer": {"name": "Healer", "health": 5, "damage": 5, "size": 0.9, "cooldown": 3500,
        "count": 1, "burstHeal": 7.5, "burstHealChargeMs": 1500, "defendOnly": true}
    })JSON"));
    const std::uint16_t plain = r.petalIndex("plain");
    CHECK(plain != kInvalidIndex);
    for (int tier = 0; tier < kRarityCount; ++tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        const PetalStats s = r.petalStats(plain, rarity);
        CHECK_NEAR(s.damage, 10.0 * petalStrengthScale(rarity), std::fabs(s.damage) * 1e-9);
        CHECK_NEAR(s.health, 12.0 * petalStrengthScale(rarity), std::fabs(s.health) * 1e-9);
        CHECK_NEAR(s.reloadMillis, rarity == Rarity::Admin ? 1250.0 : 2500.0, 1e-9);
        CHECK(s.breakable);
    }

    // Healing rides the softer curve, or a maxed loadout is unkillable.
    const std::uint16_t healer = r.petalIndex("healer");
    CHECK(healer != kInvalidIndex);
    CHECK_NEAR(r.petalStats(healer, Rarity::Common).heal, 7.5, 1e-9);
    CHECK_NEAR(r.petalStats(healer, Rarity::Apex).heal, 7.5 * petalHealScale(Rarity::Apex), 1e-6);
    CHECK(r.petalStats(healer, Rarity::Apex).heal < 7.5 * petalStatScale(Rarity::Apex));
    CHECK(r.petal(healer).defendOnly);
}

// Check that petal damage from mob body is explicit and defaults off.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(petal_damage_from_mob_body_is_explicit_and_defaults_off) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "mirror": {"damage": 0, "health": null, "damageFromMobBody": true},
      "plain": {"damage": 12, "health": null},
      "wrong": {"damage": 12, "health": null, "damageFromMobBody": "true"}
    })JSON"));
    CHECK(r.petal(r.petalIndex("mirror")).damageFromMobBody);
    CHECK(!r.petal(r.petalIndex("plain")).damageFromMobBody);
    CHECK(!r.petal(r.petalIndex("wrong")).damageFromMobBody);
    CHECK(warned(r, "damageFromMobBody is a string"));
    CHECK(!warned(r, "unknown key 'damageFromMobBody'"));
}

// Check that projectile reflection speed and reload improve at every rarity.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(projectile_reflection_speed_and_reload_improve_at_every_rarity) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "mirror": {"name": "Mirror", "health": 90, "damage": 8, "size": 1.25,
        "cooldown": 3000, "count": 1, "projectileReflection": {
          "speedMultiplier": 1.5, "speedMultiplierPerRarity": 0.25,
          "damageMultiplier": 0.1, "damageMultiplierPerRarity": 0.1,
          "reloadDivisorPerRarity": 1.35}},
      "plain": {"name": "Plain", "health": 10, "damage": 10, "size": 1,
        "cooldown": 2500, "count": 1}
    })JSON"));
    const std::uint16_t mirror = r.petalIndex("mirror");
    const std::uint16_t plain = r.petalIndex("plain");
    CHECK(r.petal(mirror).projectileReflection.present);
    CHECK_NEAR(r.petal(mirror).projectileReflection.speedMultiplier, 1.5, 1e-9);
    CHECK_NEAR(r.petal(mirror).projectileReflection.speedMultiplierPerRarity, 0.25, 1e-9);
    CHECK_NEAR(r.petal(mirror).projectileReflection.damageMultiplier, 0.1, 1e-9);
    CHECK_NEAR(r.petal(mirror).projectileReflection.damageMultiplierPerRarity, 0.1, 1e-9);
    CHECK_NEAR(r.petal(mirror).projectileReflection.reloadDivisorPerRarity, 1.35, 1e-9);
    double previousSpeed = 0.0;
    double previousReload = 3001.0;
    for (int tier = 0; tier < kRarityCount; ++tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        const PetalStats& s = r.petalStats(mirror, rarity);
        const double adminScale = rarity == Rarity::Admin ? 0.5 : 1.0;
        CHECK_NEAR(s.reflectionSpeedMultiplier, 1.5 + 0.25 * tier, 1e-9);
        CHECK_NEAR(s.reflectionDamageMultiplier, 0.1 * (std::min(tier, 9) + 1), 1e-9);
        CHECK_NEAR(s.reloadMillis, 3000.0 / std::pow(1.35, tier) * adminScale, 1e-9);
        CHECK(s.reflectionSpeedMultiplier > previousSpeed);
        CHECK(s.reloadMillis > 0.0 && s.reloadMillis < previousReload);
        CHECK_NEAR(r.petalStats(plain, rarity).reflectionSpeedMultiplier, 0.0, 1e-9);
        CHECK_NEAR(r.petalStats(plain, rarity).reflectionDamageMultiplier, 0.0, 1e-9);
        CHECK_NEAR(r.petalStats(plain, rarity).reloadMillis, 2500.0 * adminScale, 1e-9);
        previousSpeed = s.reflectionSpeedMultiplier;
        previousReload = s.reloadMillis;
    }
    CHECK(!r.petal(plain).projectileReflection.present);
    CHECK(!warned(r, "unknown key"));
    CHECK(!warned(r, "projectileReflection"));
}

// Check that projectile reflection exact rarity shares override only damage.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(projectile_reflection_exact_rarity_shares_override_only_damage) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "mirror": {"damage": 0, "damageFromMobBody": true, "health": null,
        "cooldown": 3000, "projectileReflection": {
          "damageMultiplierByRarity": {"super": 0.7, "eternal": 4, "apex": 400}}}
    })JSON"));
    const auto mirror = r.petalIndex("mirror");
    const std::array<double, kRarityCount> expected{
        .1, .2, .3, .4, .5, .6, .7, .7, 4.0, 400.0, 400.0, 400.0};
    const ContentRegistry& actual = shipped().registry;
    const auto prism = actual.petalIndex("prism_mirror");
    CHECK(prism != kInvalidIndex);
    if (prism == kInvalidIndex) return;
    for (int tier = 0; tier < kRarityCount; ++tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        const auto& stats = r.petalStats(mirror, rarity);
        CHECK_NEAR(stats.reflectionDamageMultiplier, expected[tier], 1e-9);
        CHECK_NEAR(actual.petalStats(prism, rarity).reflectionDamageMultiplier,
                   expected[tier], 1e-9);
        CHECK_NEAR(stats.reflectionSpeedMultiplier, 1.5 + .25 * tier, 1e-9);
        CHECK_NEAR(stats.reloadMillis,
                   3000.0 / std::pow(1.35, tier) * (rarity == Rarity::Admin ? .5 : 1.0), 1e-9);
    }
    CHECK(!warned(r, "damageMultiplierByRarity"));
}

// Check that projectile reflection rarity overrides allow amplification and sanitize extremes.
// Time O(T), space O(S) (including loadPetals() and warned()).
TEST(projectile_reflection_rarity_overrides_allow_amplification_and_sanitize_extremes) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "wrong": {"damage": 1, "health": 1, "projectileReflection": {
          "damageMultiplierByRarity": true}},
      "bounded": {"damage": 1, "health": 1, "projectileReflection": {
          "damageMultiplierByRarity": {"super": -1, "eternal": 2, "apex": "bad"}}},
      "capped": {"damage": 1, "health": 1, "projectileReflection": {
          "damageMultiplierByRarity": {"apex": 1000000}}},
      "zero": {"damage": 1, "health": 1, "projectileReflection": {
          "damageMultiplierByRarity": {"apex": 0}}}
    })JSON"));
    CHECK(warned(r, "damageMultiplierByRarity is a boolean"));
    CHECK_NEAR(r.petalStats(r.petalIndex("wrong"), Rarity::Super).reflectionDamageMultiplier,
               .8, 1e-9);
    CHECK_NEAR(r.petalStats(r.petalIndex("bounded"), Rarity::Super).reflectionDamageMultiplier,
               0.0, 1e-9);
    CHECK_NEAR(r.petalStats(r.petalIndex("bounded"), Rarity::Eternal).reflectionDamageMultiplier,
               2.0, 1e-9);
    CHECK_NEAR(r.petalStats(r.petalIndex("bounded"), Rarity::Apex).reflectionDamageMultiplier,
               1.0, 1e-9);
    CHECK_NEAR(r.petalStats(r.petalIndex("capped"), Rarity::Apex).reflectionDamageMultiplier,
               1000.0, 1e-9);
    CHECK_NEAR(r.petalStats(r.petalIndex("capped"), Rarity::Admin).reflectionDamageMultiplier,
               1000.0, 1e-9);
    CHECK(warned(r, "apex is 1e+06"));
    CHECK_NEAR(r.petalStats(r.petalIndex("zero"), Rarity::Apex).reflectionDamageMultiplier,
               0.0, 1e-9);
    CHECK_NEAR(r.petalStats(r.petalIndex("zero"), Rarity::Admin).reflectionDamageMultiplier,
               0.0, 1e-9);
}

// Check that projectile reflection damage cap climbs the petal damage ladder.
// Time O(T), space O(S) (including loadPetals() and shipped()).
TEST(projectile_reflection_damage_cap_climbs_the_petal_damage_ladder) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "capped": {"damage": 0, "health": 1, "projectileReflection": {"damageCap": 40}},
      "uncapped": {"damage": 0, "health": 1, "projectileReflection": {}},
      "plain": {"damage": 10, "health": 10}
    })JSON"));
    const ContentRegistry& actual = shipped().registry;
    const auto prism = actual.petalIndex("prism_mirror");
    CHECK(prism != kInvalidIndex);
    if (prism == kInvalidIndex) return;
    CHECK_NEAR(actual.petal(prism).projectileReflection.damageCap, 350.0, 1e-9);
    for (int tier = 0; tier < kRarityCount; ++tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        // The cap climbs with the petal's base strength (buildPetalStats). For
        // Admin that is apex x kAdminStrengthBoost / 25 -- the Admin block's
        // 25x lands on damage and health, not on the cap -- which is where
        // universal was before it became 3x apex.
        const double scale = rarity == Rarity::Admin
                                 ? petalStatScale(Rarity::Apex) * (kAdminStrengthBoost / 25.0)
                                 : petalStrengthScale(rarity);
        CHECK_NEAR(r.petalStats(r.petalIndex("capped"), rarity).reflectionDamageCap,
                   40.0 * scale, 1e-6);
        CHECK_NEAR(actual.petalStats(prism, rarity).reflectionDamageCap, 350.0 * scale, 1e-6);
        CHECK_NEAR(r.petalStats(r.petalIndex("uncapped"), rarity).reflectionDamageCap, 0.0, 1e-9);
        CHECK_NEAR(r.petalStats(r.petalIndex("plain"), rarity).reflectionDamageCap, 0.0, 1e-9);
    }
    CHECK_NEAR(actual.petalStats(prism, Rarity::Common).reflectionDamageCap, 350.0, 1e-9);
    CHECK_NEAR(actual.petalStats(prism, Rarity::Uncommon).reflectionDamageCap, 1050.0, 1e-9);
    CHECK_NEAR(actual.petalStats(prism, Rarity::Apex).reflectionDamageCap, 6889050.0, 1e-6);
    CHECK(!warned(r, "damageCap"));
}

// Check that projectile reflection prism reload reduces only super eternal and apex by 100ms.
// Time O(T), space O(S) (including shipped() and petalIndex()).
TEST(projectile_reflection_prism_reload_reduces_only_super_eternal_and_apex_by_100ms) {
    const ContentRegistry& r = shipped().registry;
    const auto prism = r.petalIndex("prism_mirror");
    CHECK(prism != kInvalidIndex);
    if (prism == kInvalidIndex) return;
    const std::array<double, kRarityCount> damageShares{
        .1, .2, .3, .4, .5, .6, .7, .7, 4.0, 400.0, 400.0, 400.0};
    for (int tier = 0; tier < kRarityCount; ++tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        const bool reduced = rarity == Rarity::Super || rarity == Rarity::Eternal ||
                             rarity == Rarity::Apex;
        const double adminScale = rarity == Rarity::Admin ? .5 : 1.0;
        const double previousReload = 3000.0 / std::pow(1.35, tier) * adminScale;
        const PetalStats& stats = r.petalStats(prism, rarity);
        CHECK_NEAR(previousReload - stats.reloadMillis, reduced ? 100.0 : 0.0, 1e-9);
        CHECK_NEAR(stats.reflectionSpeedMultiplier, 1.5 + .25 * tier, 1e-9);
        CHECK_NEAR(stats.reflectionDamageMultiplier, damageShares[tier], 1e-9);
        CHECK_NEAR(stats.damageIntervalMillis, 1000.0 * adminScale, 1e-9);
        CHECK(finite(stats));
    }
    CHECK_NEAR(r.petalStats(prism, Rarity::Super).reloadMillis, 267.10041482143237, 1e-9);
    CHECK_NEAR(r.petalStats(prism, Rarity::Eternal).reloadMillis, 171.92623320106094, 1e-9);
    CHECK_NEAR(r.petalStats(prism, Rarity::Apex).reloadMillis, 101.42683940819330, 1e-9);
    CHECK(!warned(r, "reloadReductionMillisByRarity"));
}

// Check that projectile reflection reload reductions are sanitized and do not inherit.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(projectile_reflection_reload_reductions_are_sanitized_and_do_not_inherit) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "wrong": {"damage": 1, "health": 1, "cooldown": 3000, "projectileReflection": {
          "reloadReductionMillisByRarity": true}},
      "bounded": {"damage": 1, "health": 1, "cooldown": 3000, "projectileReflection": {
          "reloadReductionMillisByRarity": {
            "super": -10, "eternal": "bad", "apex": 1000000, "universal": 0, "admin": 10}}}
    })JSON"));
    const auto wrong = r.petalIndex("wrong");
    const auto bounded = r.petalIndex("bounded");
    CHECK(warned(r, "reloadReductionMillisByRarity is a boolean"));
    CHECK(warned(r, "super is -10"));
    CHECK(warned(r, "eternal is a string"));
    CHECK(warned(r, "above the sane maximum"));
    CHECK_NEAR(r.petal(bounded).projectileReflection.reloadReductionMillisByRarity[
                   rarityIndex(Rarity::Apex)], 600000.0, 1e-9);
    CHECK_NEAR(r.petalStats(wrong, Rarity::Apex).reloadMillis,
               3000.0 / std::pow(1.35, 9), 1e-9);
    CHECK_NEAR(r.petalStats(bounded, Rarity::Super).reloadMillis,
               3000.0 / std::pow(1.35, 7), 1e-9);
    CHECK_NEAR(r.petalStats(bounded, Rarity::Eternal).reloadMillis,
               3000.0 / std::pow(1.35, 8), 1e-9);
    CHECK_NEAR(r.petalStats(bounded, Rarity::Apex).reloadMillis, 1.0, 1e-9);
    CHECK_NEAR(r.petalStats(bounded, Rarity::Universal).reloadMillis,
               3000.0 / std::pow(1.35, 10), 1e-9);
    CHECK_NEAR(r.petalStats(bounded, Rarity::Admin).reloadMillis,
               (3000.0 / std::pow(1.35, 11) - 10.0) * .5, 1e-9);
}

// Check that projectile reflection invalid settings are sanitized.
// Time O(bytes + T), space O(bytes + S).
TEST(projectile_reflection_invalid_settings_are_sanitized) {
    ContentRegistry r;
    Synthetic files;
    files.mobs = test::fixtureMobs(
        R"JSON({"plain": {"name": "Plain", "health": 3, "damage": 1, "size": 1}})JSON");
    // Keep the overflowing number verbatim: fixturePetals' JSON round trip
    // would turn it into null before the config reader gets to sanitize it.
    files.petals = R"JSON({
      "wrong": {"name": "Wrong", "health": 10, "damage": 1, "size": 1,
        "cooldown": 3000, "count": 1, "price": 10, "projectileReflection": true},
      "extreme": {"name": "Extreme", "health": 10, "damage": 1, "size": 1,
        "cooldown": 3000, "count": 1, "price": 10, "projectileReflection": {
          "speedMultiplier": -5, "speedMultiplierPerRarity": 1e400,
          "damageMultiplier": -1, "damageMultiplierPerRarity": 5,
          "damageMultiplierByRarity": {"super": 1e400, "eternal": -1e400},
          "reloadDivisorPerRarity": 0,
          "reloadReductionMillisByRarity": {"super": 1e400}}}
    })JSON";
    std::string error;
    CHECK(loadSyntheticRaw(r, files, error));
    CHECK(!r.petal(r.petalIndex("wrong")).projectileReflection.present);
    CHECK_NEAR(r.petalStats(r.petalIndex("wrong"), Rarity::Common).reflectionSpeedMultiplier,
               0.0, 1e-9);
    CHECK(warned(r, "projectileReflection is a boolean"));
    CHECK(warned(r, "speedMultiplier is -5"));
    CHECK(warned(r, "speedMultiplierPerRarity is not a finite number"));
    CHECK(warned(r, "damageMultiplier is -1"));
    CHECK(warned(r, "damageMultiplierPerRarity is 5"));
    CHECK(warned(r, "reloadDivisorPerRarity is 0"));
    CHECK(warned(r, "super is not a finite number"));
    CHECK(warned(r, "eternal is not a finite number"));
    CHECK_NEAR(r.petal(r.petalIndex("extreme")).projectileReflection.speedMultiplierPerRarity,
               0.25, 1e-9);
    for (int tier = 0; tier < kRarityCount; ++tier) {
        const PetalStats& s = r.petalStats(r.petalIndex("extreme"), static_cast<Rarity>(tier));
        CHECK(finite(s));
        CHECK(s.reflectionSpeedMultiplier >= 1.0);
        CHECK(s.reflectionDamageMultiplier >= 0.0 && s.reflectionDamageMultiplier <= 1.0);
        CHECK(s.reloadMillis > 0.0);
    }
}

// Check that universal slots triple apex health and damage across all pieces.
// Time O(items * buffs + items * bytes + T), space O(S).
TEST(universal_slots_triple_apex_health_and_damage_across_all_pieces) {
    const ContentRegistry& r = shipped().registry;
    const double boost = 3.0;
    // Check whether the values are close enough.
    // Callback time O(1), space O(1).
    const auto near = [](double universal, double expected) {
        return std::fabs(universal - expected) <= std::max(1e-9, std::fabs(expected) * 1e-12);
    };
    // Every shipped petal, so a new per-rarity table that forgets universal --
    // and silently reads it as zero -- fails here rather than in a fight.
    for (std::uint16_t i = 0; i < r.petalCount(); ++i) {
        const std::string& id = r.petal(i).id;
        const PetalStats u = r.petalStats(i, Rarity::Universal);
        const PetalStats a = r.petalStats(i, Rarity::Apex);

        // Health and damage, and the damage riders: 3 times apex. The petals
        // that override the ladder with a flat figure keep it -- the privet's
        // pool is its one flat point at every tier.
        const bool flatBody = id == "yggdrasil";
        const bool flatHealth = flatBody || id == "glitch_lightning" || id == "privet" ||
                                r.petal(i).flatHealth;
        // Universal eggs split the same slot budget across twice as many pieces.
        const bool egg = isEggPetalId(id);
        if (egg) CHECK_EQ(a.count, 5);
        CHECK_EQ(u.count, egg ? 10 : a.count);
        const double pieceBoost = egg && !r.petal(i).perPieceStats ? boost / 2 : boost;
        if (!near(u.damage, flatBody ? a.damage : a.damage * pieceBoost)) {
            std::printf("    %s universal damage %g, apex %g\n", id.c_str(), u.damage, a.damage);
            CHECK(false);
        }
        if (!near(u.health, flatHealth ? a.health : a.health * pieceBoost)) {
            std::printf("    %s universal health %g, apex %g\n", id.c_str(), u.health, a.health);
            CHECK(false);
        }
        CHECK(near(u.bodyDamage, a.bodyDamage * boost));
        CHECK(near(u.critDamage, a.critDamage * boost));
        CHECK(near(u.poisonPerSecond, a.poisonPerSecond * pieceBoost));

        // Ordinary utility is apex's. A mirror's curve uses its actual tier,
        // while a reload reduction applies only to the explicitly named tier.
        const ProjectileReflectionSpec& reflection = r.petal(i).projectileReflection;
        double reload = a.reloadMillis;
        if (reflection.present) {
            reload = r.petal(i).cooldownMillis /
                std::pow(reflection.reloadDivisorPerRarity, rarityIndex(Rarity::Universal));
            const double reduction =
                reflection.reloadReductionMillisByRarity[rarityIndex(Rarity::Universal)];
            if (reduction > 0.0) reload = std::max(1.0, reload - reduction);
        }
        // So is a reload petals.json names outright for universal (rarityBuffs
        // `reloadMs`): the disguise's 1 s against its apex 5 s.
        for (const PetalConfig::RarityBuff& buff : r.petal(i).rarityBuffs) {
            if (buff.from == Rarity::Universal && buff.reloadMillis > 0.0) {
                reload = buff.reloadMillis;
            }
        }
        const double returnSpeed = reflection.present
            ? a.reflectionSpeedMultiplier + reflection.speedMultiplierPerRarity
            : a.reflectionSpeedMultiplier;
        const bool sameRest =
            near(u.armorReduction, a.armorReduction) && near(u.armorPerStack, a.armorPerStack) &&
            near(u.petalArmor, a.petalArmor) && near(u.lifesteal, a.lifesteal) &&
            near(u.reloadMillis, reload) &&
            near(u.reflectionSpeedMultiplier, returnSpeed) &&
            near(u.reflectionDamageMultiplier, a.reflectionDamageMultiplier) &&
            near(u.poisonDurationMillis, a.poisonDurationMillis) &&
            near(u.noHealDurationMillis, a.noHealDurationMillis) && near(u.heal, a.heal) &&
            near(u.passiveHealPerSecond, a.passiveHealPerSecond) && near(u.maxMana, a.maxMana) &&
            near(u.mana, a.mana) && near(u.passiveManaPerSecond, a.passiveManaPerSecond) &&
            near(u.requiredMana, a.requiredMana) && near(u.knockback, a.knockback) &&
            near(u.shield, a.shield) && near(u.slowFactor, a.slowFactor) &&
            near(u.slowDurationMillis, a.slowDurationMillis) && near(u.webRadius, a.webRadius) &&
            near(u.spongeDamageDurationMillis, a.spongeDamageDurationMillis) &&
            near(u.attractionForce, a.attractionForce) && near(u.radius, a.radius) &&
            near(u.cameraZoom, a.cameraZoom) &&
            near(u.modifiers.maxHealth, a.modifiers.maxHealth) &&
            near(u.modifiers.speed, a.modifiers.speed) &&
            near(u.modifiers.attackRange, a.modifiers.attackRange) &&
            near(u.modifiers.rotationSpeed, a.modifiers.rotationSpeed) &&
            near(u.modifiers.playerRadius, a.modifiers.playerRadius) &&
            near(u.modifiers.damage, a.modifiers.damage) &&
            near(u.modifiers.aggroRange, a.modifiers.aggroRange) &&
            near(u.modifiers.luck, a.modifiers.luck) &&
            near(u.modifiers.magnetism, a.modifiers.magnetism) &&
            near(u.modifiers.aggroRadius, a.modifiers.aggroRadius) &&
            near(u.modifiers.petalAttractionRadius, a.modifiers.petalAttractionRadius) &&
            near(u.modifiers.poisonArmor, a.modifiers.poisonArmor) &&
            near(u.modifiers.evasion, a.modifiers.evasion) &&
            near(u.modifiers.damageReflection, a.modifiers.damageReflection);
        if (!sameRest) {
            std::printf("    %s: a universal stat other than health/damage left apex\n",
                        id.c_str());
            CHECK(false);
        }
    }
    // Spelled out once on a plain petal: 10 at common is 196830 at apex.
    ContentRegistry fixture;
    CHECK(loadPetals(fixture, R"JSON({
      "plain": {"name": "Plain", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1}
    })JSON"));
    const PetalStats plain = fixture.petalStats(fixture.petalIndex("plain"), Rarity::Universal);
    CHECK_NEAR(plain.damage, 196830.0 * boost, 1e-6);
    CHECK_NEAR(plain.health, 196830.0 * boost, 1e-6);
}

// Check that no mob is universal.
// Time O(items + T), space O(S) (including shipped()).
TEST(no_mob_is_universal) {
    // Asked for a universal mob's numbers, the registry answers with apex's:
    // the mob tables stop at the top of the ladder.
    const ContentRegistry& r = shipped().registry;
    for (std::uint16_t i = 0; i < r.mobCount(); ++i) {
        const MobStats u = r.mobStats(i, Rarity::Universal);
        const MobStats a = r.mobStats(i, Rarity::Apex);
        CHECK_NEAR(u.health, a.health, std::fabs(a.health) * 1e-12);
        CHECK_NEAR(u.damage, a.damage, std::fabs(a.damage) * 1e-12);
        CHECK_NEAR(u.radius, a.radius, 1e-9);
        CHECK_NEAR(u.xp, a.xp, 1e-9);
    }
}

// Check that player modifiers scale by kind.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(player_modifiers_scale_by_kind) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "clover": {"rarityStats":{"luck":[0.08,0.12,0.17,0.24,0.35,0.5,0.72,1.04,1.5,2]},
          "name": "Clover", "health": 10, "damage": 10, "size": 1, "cooldown": 2500,
        "count": 1, "playerModifiers": {"luck": 0.08}},
      "cactus": {"name": "Cactus", "health": 15, "damage": 15, "size": 1, "cooldown": 1000,
        "count": 1, "playerModifiers": {"maxHealth": 1.1}},
      "yin_yang": {"mechanics":{"cycleRingSpin":true,"invertCpp":true},
          "name": "Yin Yang", "health": 10, "damage": 10, "size": 1, "cooldown": 1000,
        "count": 1},
      "basic": {"name": "Basic", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1}
    })JSON"));

    // Additive: clover's luck scales straight up, 1x at common to 4x at eternal.
    const std::uint16_t clover = r.petalIndex("clover");
    CHECK_NEAR(r.petalStats(clover, Rarity::Common).modifiers.luck, 0.08, 1e-12);
    CHECK_NEAR(r.petalStats(clover, Rarity::Eternal).modifiers.luck, 1.5, 1e-12);

    // Multiplicative: only the bonus above 1.0 scales, on the passive curve
    // (4x at eternal). This fixture's cactus names no maxHealthGrowth, so it
    // takes that curve: +10% is +40% at eternal.
    const std::uint16_t cactus = r.petalIndex("cactus");
    CHECK_NEAR(r.petalStats(cactus, Rarity::Common).modifiers.maxHealth, 1.1, 1e-12);
    CHECK_NEAR(r.petalStats(cactus, Rarity::Eternal).modifiers.maxHealth, 1.4, 1e-12);

    // yin_yang is no multiplier at any tier: it turns the ring by how many
    // are worn, as gardn's does (petalCyclesRingSpin).
    const std::uint16_t yinYang = r.petalIndex("yin_yang");
    CHECK(petalCyclesRingSpin(r.petal(yinYang)));
    CHECK_NEAR(r.petalStats(yinYang, Rarity::Common).modifiers.rotationSpeed, 1.0, 1e-12);
    CHECK_NEAR(r.petalStats(yinYang, Rarity::Apex).modifiers.rotationSpeed, 1.0, 1e-12);

    // A petal with no playerModifiers block is neutral in every field.
    const PetalStats basic = r.petalStats(r.petalIndex("basic"), Rarity::Apex);
    CHECK_NEAR(basic.modifiers.maxHealth, 1.0, 1e-12);
    CHECK_NEAR(basic.modifiers.luck, 0.0, 1e-12);
    CHECK_NEAR(basic.modifiers.aggroRange, 1.0, 1e-12);
}

// Check that poo cuts mob aggro range on its balanced table and extrapolates to apex.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(poo_cuts_mob_aggro_range_on_its_balanced_table_and_extrapolates_to_apex) {
    // The table was balanced against an authored 0.75, which is written here.
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "poo": {"name": "Poo", "health": 1, "damage": 0, "size": 1, "cooldown": 2500, "count": 1,
        "playerModifiers": {"aggroRange": 0.75}, "defendOnly": true}
    })JSON"));
    const std::uint16_t poo = r.petalIndex("poo");
    CHECK(poo != kInvalidIndex);
    if (poo == kInvalidIndex) return;

    // The cut in percent, as it was balanced, to the 0.1 it was written at.
    static constexpr std::array<double, kLadderRarityCount> kCutPercent = {
        25.0, 43.8, 57.8, 68.4, 76.3, 82.2, 86.7, 90.0, 92.5, 94.4,
    };
    for (int t = 0; t < kLadderRarityCount; ++t) {
        const double scale = r.petalStats(poo, static_cast<Rarity>(t)).modifiers.aggroRange;
        CHECK_NEAR((1.0 - scale) * 100.0, kCutPercent[static_cast<std::size_t>(t)], 0.05);
    }
}

// Check that bulb grows mob aggro range on the same compounding curve poo cuts on.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(bulb_grows_mob_aggro_range_on_the_same_compounding_curve_poo_cuts_on) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "bulb": {"name": "Bulb", "health": 10, "damage": 8, "size": 1.5, "cooldown": 627, "count": 1,
        "playerModifiers": {"aggroRange": 1.33}, "defendOnly": true}
    })JSON"));
    const std::uint16_t bulb = r.petalIndex("bulb");
    CHECK(bulb != kInvalidIndex);
    if (bulb == kInvalidIndex) return;

    // An authored 1.33 reaches the registry unclamped, and every tier applies
    // it once more.
    for (int t = 0; t < kLadderRarityCount; ++t) {
        const double scale = r.petalStats(bulb, static_cast<Rarity>(t)).modifiers.aggroRange;
        CHECK_NEAR(scale, std::pow(1.33, t + 1), 1e-9);
    }
}

// Check that talisman evasion steps three percent a tier and the fly dodges nine in ten.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(talisman_evasion_steps_three_percent_a_tier_and_the_fly_dodges_nine_in_ten) {
    ContentRegistry petals;
    CHECK(loadPetals(petals, R"JSON({
      "talisman": {"name": "Talisman", "health": 10, "damage": 10, "size": 1, "cooldown": 2500,
        "count": 1, "playerModifiers": {"evasion": 0.03}},
      "plain": {"name": "Plain", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1}
    })JSON"));
    const std::uint16_t talisman = petals.petalIndex("talisman");
    CHECK(talisman != kInvalidIndex);
    if (talisman == kInvalidIndex) return;

    // 3% authored at common, and another 3% for every tier above it: 30% at
    // apex.
    for (int t = 0; t < kLadderRarityCount; ++t) {
        CHECK_NEAR(petals.petalStats(talisman, static_cast<Rarity>(t)).modifiers.evasion,
                   0.03 * (t + 1), 1e-12);
    }
    // Read as a modifier, not dropped as an unknown key.
    CHECK(!warned(petals, "unknown key 'evasion'"));
    CHECK_NEAR(petals.petalStats(petals.petalIndex("plain"), Rarity::Apex).modifiers.evasion, 0.0,
               1e-12);

    const ContentRegistry& r = shipped().registry;
    const std::uint16_t fly = r.mobIndex("fly");
    CHECK(fly != kInvalidIndex);
    if (fly == kInvalidIndex) return;

    // A mob's chance is flat across the tiers.
    CHECK_NEAR(r.mobStats(fly, Rarity::Common).evasion, 0.9, 1e-12);
    CHECK_NEAR(r.mobStats(fly, Rarity::Apex).evasion, 0.9, 1e-12);
    CHECK_NEAR(r.mobStats(r.mobIndex("bee"), Rarity::Common).evasion, 0.0, 1e-12);
}

// Check that salt reflects all of a same tier hit and climbs the ladder from there.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(salt_reflects_all_of_a_same_tier_hit_and_climbs_the_ladder_from_there) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "salt": {"name": "Salt", "health": 10, "damage": 10, "size": 1, "cooldown": 2500,
        "count": 1, "playerModifiers": {"damageReflection": 1}},
      "basic": {"name": "Basic", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1}
    })JSON"));
    const std::uint16_t salt = r.petalIndex("salt");
    CHECK(salt != kInvalidIndex);
    if (salt == kInvalidIndex) return;

    // All of a hit from its own tier, at every tier: the ladder is applied
    // against the attacker at the moment of the hit, not baked in here.
    for (int t = 0; t < kRarityCount; ++t) {
        CHECK_NEAR(r.petalStats(salt, static_cast<Rarity>(t)).modifiers.damageReflection,
                   t == rarityIndex(Rarity::Admin) ? 10.0 : 1.0, 1e-12);
    }
    // Read as a modifier, not dropped as an unknown key.
    CHECK(!warned(r, "unknown key 'damageReflection'"));
    CHECK_NEAR(r.petalStats(r.petalIndex("basic"), Rarity::Apex).modifiers.damageReflection, 0.0,
               1e-12);

    // x3 per tier the attacker is below the salt, /3 per tier above.
    CHECK_NEAR(reflectionScale(Rarity::Rare, Rarity::Rare), 1.0, 1e-12);
    CHECK_NEAR(reflectionScale(Rarity::Rare, Rarity::Uncommon), 3.0, 1e-12);
    CHECK_NEAR(reflectionScale(Rarity::Rare, Rarity::Common), 9.0, 1e-12);
    CHECK_NEAR(reflectionScale(Rarity::Rare, Rarity::Epic), 1.0 / 3.0, 1e-12);
    CHECK_NEAR(reflectionScale(Rarity::Rare, Rarity::Legendary), 1.0 / 9.0, 1e-12);
    CHECK_NEAR(reflectionScale(Rarity::Apex, Rarity::Common), 19683.0, 1e-9);
}

// Check that special petal geometry and timers follow rarity overrides.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(special_petal_geometry_and_timers_follow_rarity_overrides) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "web": {"name": "Web", "health": 10, "damage": 5, "size": 1.2, "cooldown": 3000, "count": 1,
        "webRadius": 90, "defendOnly": true},
      "sponge": {"name": "Sponge", "health": 10, "damage": 10, "size": 1, "cooldown": 2000,
        "count": 1, "spongeDamageDuration": 1000, "defendOnly": true},
      "lentil": {"scaling":{"adminAttractionWorldFraction":0.2},
        "rarityStats":{
          "petalAttractionRadius":[20,29,38,47,56,64,73,82,91,100],
          "attractionForce":[2000,2889,3778,4667,5556,6444,7333,8222,9111,10000]
        },
          "name": "Lentil", "health": 10, "damage": 10, "size": 1, "cooldown": 1000,
        "count": 1, "attractionForce": 2000, "playerModifiers": {"petalAttractionRadius": 20}}
    })JSON"));
    const std::uint16_t web = r.petalIndex("web");
    CHECK_NEAR(r.petalStats(web, Rarity::Common).webRadius, 90.0, 1e-12);
    CHECK_NEAR(r.petalStats(web, Rarity::Eternal).webRadius, 198.0, 1e-12);

    const std::uint16_t sponge = r.petalIndex("sponge");
    // +1 base per rarity step: Common holds at the base, Mythic (index 5) is 6x.
    CHECK_NEAR(r.petalStats(sponge, Rarity::Common).spongeDamageDurationMillis, 1000.0, 1e-12);
    CHECK_NEAR(r.petalStats(sponge, Rarity::Mythic).spongeDamageDurationMillis, 6000.0, 1e-12);

    const std::uint16_t lentil = r.petalIndex("lentil");
    CHECK_NEAR(r.petalStats(lentil, Rarity::Uncommon).attractionForce, 2889.0, 1e-12);
    CHECK_NEAR(r.petalStats(lentil, Rarity::Apex).modifiers.petalAttractionRadius, 100.0, 1e-12);
}

// Check that a kill heal rides the heal ladder and its duration is flat.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(a_kill_heal_rides_the_heal_ladder_and_its_duration_is_flat) {
    // florr's totem builder: Heal on the heal ladder -- 243 at mythic and
    // 243 x sqrt(3), its 420.888..., at ultra, on an authored 1 -- and one
    // Duration at every tier.
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "totem": {"name": "Totem", "health": 10, "damage": 10, "size": 1.3, "cooldown": 2500,
        "count": 1, "killHeal": 1, "killHealDuration": 10000, "defendOnly": true},
      "plain": {"name": "Plain", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1}
    })JSON"));
    const std::uint16_t totem = r.petalIndex("totem");
    CHECK(totem != kInvalidIndex);
    if (totem == kInvalidIndex) return;
    CHECK_NEAR(r.petalStats(totem, Rarity::Common).killHealPerSecond, 1.0, 1e-9);
    CHECK_NEAR(r.petalStats(totem, Rarity::Mythic).killHealPerSecond, 243.0, 1e-9);
    CHECK_NEAR(r.petalStats(totem, Rarity::Ultra).killHealPerSecond, 243.0 * std::sqrt(3.0), 1e-9);
    for (int t = 0; t < kLadderRarityCount; ++t) {
        const Rarity tier = static_cast<Rarity>(t);
        CHECK_NEAR(r.petalStats(totem, tier).killHealPerSecond, petalHealScale(tier), 1e-9);
        CHECK_NEAR(r.petalStats(totem, tier).killHealDurationMillis, 10000.0, 1e-9);
    }
    // A petal that writes none heals nothing for a kill.
    CHECK_NEAR(r.petalStats(r.petalIndex("plain"), Rarity::Apex).killHealPerSecond, 0.0, 1e-12);
}

// Check that basil boosts healing by a fifth and five percent more a tier.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(basil_boosts_healing_by_a_fifth_and_five_percent_more_a_tier) {
    // florr's Heal Bonus, 20% at common and 5% more a tier: 45% at mythic and
    // 50% at ultra, the two tiers florr makes it at.
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "basil": {"scaling":{"healBonus":0.2,"healBonusPerTier":0.05},
          "name": "Basil", "health": 15, "damage": 5, "size": 1.3, "cooldown": 2500,
        "count": 1, "defendOnly": true, "ignoresMobs": true, "minRarity": "mythic"},
      "plain": {"name": "Plain", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1}
    })JSON"));
    const std::uint16_t basil = r.petalIndex("basil");
    CHECK(basil != kInvalidIndex);
    if (basil == kInvalidIndex) return;
    CHECK_NEAR(r.petalStats(basil, Rarity::Mythic).healBonus, 0.45, 1e-9);
    CHECK_NEAR(r.petalStats(basil, Rarity::Ultra).healBonus, 0.5, 1e-9);
    for (int t = 0; t < kLadderRarityCount; ++t) {
        CHECK_NEAR(r.petalStats(basil, static_cast<Rarity>(t)).healBonus, 0.2 + 0.05 * t, 1e-9);
    }
    // Read as a floor, so the world hands one out from mythic up.
    CHECK(!petalComesAt(r.petal(basil), Rarity::Legendary));
    CHECK(petalComesAt(r.petal(basil), Rarity::Mythic));
    CHECK_NEAR(r.petalStats(r.petalIndex("plain"), Rarity::Apex).healBonus, 0.0, 1e-12);
}

// Check that every chain head links to its own body.
// Time O(bytes + T), space O(bytes + S) (including shipped() and mobIndex()).
TEST(every_chain_head_links_to_its_own_body) {
    const ContentRegistry& r = shipped().registry;
    // The head->body link is a NAMING rule rather than a JSON field, so it is a
    // string compare in the loader and a new chain mob that spells its body
    // differently -- or that is left off the rule -- loads as a lone head with
    // nothing behind it and no complaint anywhere.
    for (const char* id : {"centipede", "desert_centipede", "evil_centipede", "leech"}) {
        const std::uint16_t head = r.mobIndex(id);
        CHECK(head != kInvalidIndex);
        const MobConfig& config = r.mob(head);
        CHECK_EQ(config.segmentBodyIndex, r.mobIndex(std::string(id) + "_body"));
        CHECK_EQ(config.segmentCount, kCentipedeSegmentCount);
        // A segment tows nothing of its own, or one head would spawn a tree.
        CHECK_EQ(r.mob(config.segmentBodyIndex).segmentCount, 0);
        // The body is marked as one, and the head is not: that flag is what
        // keeps the boss bar and the defeat line on the head alone.
        CHECK(r.mob(config.segmentBodyIndex).chainBody);
        CHECK(!config.chainBody);
        // Which FAMILY the chain belongs to is the same kind of naming rule.
        // A leech is one animal on one health pool; a centipede is a string of
        // mobs, and mixing the two up is a leech with ten times its health or
        // a centipede that dies whole when a petal clips its tail.
        const bool leech = std::string(id) == "leech";
        CHECK_EQ(config.sharedSegmentHealth, leech);
        CHECK_EQ(r.mob(config.segmentBodyIndex).sharedSegmentHealth, leech);
    }
}

// Check that the ocean group holds every ocean mob.
// Time O(groups + bytes + T), space O(bytes + S).
TEST(the_ocean_group_holds_every_ocean_mob) {
    const ContentRegistry& r = shipped().registry;
    const std::uint16_t ocean = r.mobGroupIndex("ocean");
    CHECK(ocean != kInvalidIndex);

    // The roster ported from the reference. A mob missing its group is a mob
    // that loads, draws in the bestiary and never once reaches the water.
    for (const char* id : {"starfish", "jellyfish", "bubble", "sponge",
                           "shell", "crab", "leech"}) {
        const std::uint16_t index = r.mobIndex(id);
        CHECK(index != kInvalidIndex);
        bool found = false;
        for (const MobGroupMember& member : r.mob(index).groups) {
            if (member.group == ocean) found = true;
        }
        CHECK(found);
        CHECK(r.mobStats(index, Rarity::Common).ambient);
    }

    // A leech's body belongs to the group at weight zero: the chain is placed
    // by its head, never rolled for on its own.
    const MobConfig& body = r.mob(r.mobIndex("leech_body"));
    CHECK_EQ(body.groups.size(), std::size_t(1));
    CHECK_EQ(body.groups[0].group, ocean);
    CHECK_NEAR(body.groups[0].weight, 0.0, 1e-12);
}

// Check that min rarity makes a mob unspawnable below its tier.
// Time O(bytes + T), space O(bytes + S).
TEST(min_rarity_makes_a_mob_unspawnable_below_its_tier) {
    // A mob that belongs to a group but may only exist from some tier up. No
    // shipped mob is both any more -- the evil centipede this was written
    // against lost its floor when it moved to the jungle, and the two that
    // carry one now, the queen ant and the termite overmind, are put down by
    // their nests and belong to no group at all -- so a fixture carries it.
    ContentRegistry r;
    std::string error;
    Synthetic files;
    files.mobs = R"JSON({
      "floored": {"name": "Floored", "health": 3, "damage": 1, "size": 1, "speed": 0.2,
        "cooldown": 1, "range": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "ai_type": "hostile", "groups": ["garden"], "min_rarity": "rare"}
    })JSON";
    files.petals = R"JSON({"p": {"name": "P", "health": 3, "damage": 1, "size": 1,
        "cooldown": 1, "count": 1, "description": "", "color": "#fff", "image": "<svg/>"}})JSON";
    CHECK(loadSynthetic(r, files, error));
    const std::uint16_t floored = r.mobIndex("floored");
    CHECK(floored != kInvalidIndex);
    if (floored == kInvalidIndex) return;
    CHECK_EQ(rarityIndex(r.mob(floored).minRarity), rarityIndex(Rarity::Rare));
    CHECK(!r.mob(floored).groups.empty());   // it does belong to a group

    CHECK(!r.mobStats(floored, Rarity::Common).spawnable());
    CHECK(!r.mobStats(floored, Rarity::Uncommon).spawnable());
    CHECK(r.mobStats(floored, Rarity::Rare).spawnable());
    CHECK(r.mobStats(floored, Rarity::Apex).spawnable());
    CHECK(!r.mobStats(floored, Rarity::Common).ambient);
    CHECK(r.mobStats(floored, Rarity::Rare).ambient);

    // A mob in no group at all is its own kind of unspawnable and is
    // unaffected.
    const ContentRegistry& shippedRegistry = shipped().registry;
    const std::uint16_t spawner = shippedRegistry.mobIndex("item_spawner");
    CHECK(!shippedRegistry.mobStats(spawner, Rarity::Apex).spawnable());
}

// Check that mob XP comes off the mob and apex is derived.
// Time O(items + T), space O(S) (including shipped() and mobIndex()).
TEST(mob_xp_comes_off_the_mob_and_apex_is_derived) {
    const ContentRegistry& r = shipped().registry;
    const MobConfig& bee = r.mob(r.mobIndex("bee"));
    CHECK_NEAR(bee.xp[static_cast<std::size_t>(Rarity::Common)], 1.0, 1e-9);
    CHECK_NEAR(bee.xp[static_cast<std::size_t>(Rarity::Eternal)], 6800000.0, 1e-6);
    // The tables stop at eternal; apex takes the same 3x step the stat tables do.
    CHECK_NEAR(bee.xp[static_cast<std::size_t>(Rarity::Apex)], 6800000.0 * 3.0, 1e-6);
    CHECK_NEAR(r.mobStats(r.mobIndex("bee"), Rarity::Apex).xp, 20400000.0, 1e-6);

    // EVERY shipped mob says what it is worth -- that is what mandatory buys,
    // and it is the thing a separate mob_xp.json could not promise: eleven
    // mobs used to be missing from it and awarded one XP at eternal.
    constexpr std::size_t kEternal = static_cast<std::size_t>(Rarity::Eternal);
    constexpr std::size_t kApex = static_cast<std::size_t>(Rarity::Apex);
    for (std::uint16_t i = 0; i < r.mobCount(); ++i) {
        const MobConfig& m = r.mob(i);
        for (int tier = 0; tier < kLadderRarityCount; ++tier) {
            const double xp = m.xp[static_cast<std::size_t>(tier)];
            CHECK(std::isfinite(xp) && xp >= 0.0);
        }
        CHECK_NEAR(m.xp[kApex], m.xp[kEternal] * 3.0, 1e-6);
    }
}

// Check that cross references resolve to indices.
// Time O(n^3 + T), space O(bytes + S).
TEST(cross_references_resolve_to_indices) {
    const ContentRegistry& r = shipped().registry;

    const MobConfig& hornet = r.mob(r.mobIndex("hornet"));
    CHECK(hornet.projectile.present);
    CHECK_EQ(hornet.projectile.ammoPetalIndex, r.petalIndex("hornet_missile"));

    const MobConfig& queen = r.mob(r.mobIndex("queen_ant"));
    CHECK(queen.periodicSpawn.present);
    CHECK_EQ(queen.periodicSpawn.mobIndex, r.mobIndex("soldier_ant"));
    CHECK_EQ(queen.periodicSpawn.rarityOffset, -1);
    CHECK_NEAR(queen.periodicSpawn.intervalMillis, 2000.0, 1e-9);

    // The hole's guard and its waves, name for name and in the order written:
    // each id the entry lists resolves to that mob's index. Compared with the
    // entry itself rather than with a count, so a wave the author adds is
    // checked like the rest instead of breaking a number written down here.
    const MobConfig& hole = r.mob(r.mobIndex("ant_hole"));
    const Json& authored = shippedJson("mobs.json")["ant_hole"];
    const std::vector<Json>& guard = authored["initial_spawns"].items();
    const std::vector<Json>& waves = authored["spawn_waves"].items();
    CHECK(!guard.empty());
    CHECK(!waves.empty());
    CHECK_EQ(hole.initialSpawns.size(), guard.size());
    for (std::size_t i = 0; i < guard.size() && i < hole.initialSpawns.size(); ++i) {
        CHECK(hole.initialSpawns[i] != kInvalidIndex);
        CHECK_EQ(hole.initialSpawns[i], r.mobIndex(guard[i].asString()));
    }
    CHECK_EQ(hole.spawnWaves.size(), waves.size());
    for (std::size_t w = 0; w < waves.size() && w < hole.spawnWaves.size(); ++w) {
        const auto& wave = hole.spawnWaves[w];
        const std::vector<Json>& names = waves[w].items();
        CHECK(!wave.empty());
        CHECK_EQ(wave.size(), names.size());
        for (std::size_t k = 0; k < names.size() && k < wave.size(); ++k) {
            CHECK(wave[k] < r.mobCount());
            CHECK_EQ(wave[k], r.mobIndex(names[k].asString()));
        }
    }
    // Drawn beneath the ants it lets out; nothing else is a hole.
    CHECK(hole.hole);
    CHECK(r.mob(r.mobIndex("fire_ant_hole")).hole);
    CHECK(!r.mob(r.mobIndex("soldier_ant")).hole);

    // The fire ant hole is an ambush instead: no guard and no waves, one
    // burst of soldiers, and nothing can touch the hole itself.
    const MobConfig& fireHole = r.mob(r.mobIndex("fire_ant_hole"));
    CHECK(fireHole.initialSpawns.empty());
    CHECK(fireHole.spawnWaves.empty());
    CHECK(fireHole.ambush.present);
    CHECK_EQ(fireHole.ambush.mobIndex, r.mobIndex("soldier_fire_ant"));
    CHECK(fireHole.ambush.count > 0);
    CHECK(fireHole.ambush.triggerRadiusScale > 0.0);
    CHECK(fireHole.intangible);
    CHECK(fireHole.noMobCollision);
    CHECK(!hole.intangible);
    CHECK(!hole.ambush.present);

    const MobConfig& glitchFlower = r.mob(r.mobIndex("glitch_flower"));
    CHECK(glitchFlower.petalRing.present);
    CHECK_EQ(glitchFlower.petalRing.petalIndex, r.petalIndex("glitch"));
    CHECK_EQ(glitchFlower.petalRing.count, 5);

    // Every petal that hatches something names a mob that resolves: the
    // written eggs by their petMobType, the generated ones by their mob.
    int hatching = 0;
    for (std::uint16_t i = 0; i < r.petalCount(); ++i) {
        const PetalConfig& p = r.petal(i);
        if (p.petMobId.empty()) continue;
        ++hatching;
        CHECK(p.petMobIndex != kInvalidIndex);
        CHECK_EQ(p.petMobIndex, r.mobIndex(p.petMobId));
    }
    CHECK(hatching > 0);

    // And the pet's tier is the one written, read as a rarity name.
    ContentRegistry fixture;
    CHECK(loadPetals(fixture, R"JSON({
      "egg": {"name": "Egg", "health": 10, "damage": 0, "size": 1, "cooldown": 1000, "count": 1,
        "petMobType": "plain", "petMobRarity": "rare"}
    })JSON"));
    const PetalConfig& egg = fixture.petal(fixture.petalIndex("egg"));
    CHECK_EQ(egg.petMobIndex, fixture.mobIndex("plain"));
    CHECK_EQ(rarityIndex(egg.petMobRarity), rarityIndex(Rarity::Rare));
}

// Check that a rolled summon reads its count as a range.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(a_rolled_summon_reads_its_count_as_a_range) {
    ContentRegistry fixture;
    CHECK(loadPetals(fixture, R"JSON({
      "wand":   {"name": "Wand", "health": 10, "damage": 0, "size": 1, "cooldown": 1000,
        "count": 1, "petMobRandom": true, "petCount": 1, "petCountMax": 3},
      "skewed": {"name": "Skewed", "health": 10, "damage": 0, "size": 1, "cooldown": 1000,
        "count": 1, "petMobRandom": true, "petCount": 4, "petCountMax": 2},
      "plain_petal": {"name": "Plain", "health": 10, "damage": 0, "size": 1, "cooldown": 1000,
        "count": 1}
    })JSON"));
    const PetalConfig& wand = fixture.petal(fixture.petalIndex("wand"));
    CHECK(wand.hatchesPets());
    CHECK_EQ(wand.petMobIndex, kInvalidIndex);
    CHECK_EQ(wand.petCount, 1);
    CHECK_EQ(wand.petCountMax, 3);
    // A top below the bottom is no range at all.
    CHECK_EQ(fixture.petal(fixture.petalIndex("skewed")).petCountMax, 4);
    CHECK(!fixture.petal(fixture.petalIndex("plain_petal")).hatchesPets());
    // An egg names its mob, and hatches pets without rolling anything.
    const PetalConfig& egg = fixture.petal(fixture.petalIndex("plain_egg"));
    CHECK(egg.hatchesPets());
    CHECK(!egg.petMobRandom);
}

// Check that a rolled summon draws every mob whose egg can drop.
// Time O(items * bytes + items^2 + T), space O(bytes + S) (including shipped() and petalIndex()).
TEST(a_rolled_summon_draws_every_mob_whose_egg_can_drop) {
    const ContentRegistry& r = shipped().registry;
    const std::vector<std::uint16_t>& pool = r.randomPetMobs();
    CHECK(!pool.empty());
    for (std::size_t i = 0; i < r.mobCount(); ++i) {
        const MobConfig& mob = r.mob(static_cast<std::uint16_t>(i));
        const std::uint16_t egg = r.petalIndex(mob.id + "_egg");
        // A pet variant lays no egg, and is drawn only as the one its mob's
        // egg hatches.
        if (egg == kInvalidIndex) continue;
        const bool drawn =
            std::find(pool.begin(), pool.end(), r.petal(egg).petMobIndex) != pool.end();
        CHECK(drawn == !mob.noEggDrop);
    }
    // NPCs whose eggs drop (oracle, trader, hel_casino) are drawn like any
    // other mob: their eggs are in the pool by design.
    for (const std::uint16_t index : pool) {
        CHECK(!r.mob(index).chainBody);
    }
}

// Check that bee AI is read from the config not the mob name.
// Time O(bytes + T), space O(bytes + S) (including shipped() and mobIndex()).
TEST(bee_ai_is_read_from_the_config_not_the_mob_name) {
    const ContentRegistry& r = shipped().registry;
    // "always": the cruise off a target, and the same weave on the chase.
    for (const char* id : {"bee", "fly", "moth", "firefly", "magic_firefly"}) {
        const MobConfig& mob = r.mob(r.mobIndex(id));
        CHECK(mob.beeFlight);
        CHECK(mob.beeChaseWeave);
    }
    // "idle": the stingers cruise like bees and close on a flower straight.
    for (const char* id : {"hornet", "wasp"}) {
        const MobConfig& mob = r.mob(r.mobIndex(id));
        CHECK(mob.beeFlight);
        CHECK(!mob.beeChaseWeave);
    }
    // No `bee_ai` at all: a walker that hops.
    CHECK(!r.mob(r.mobIndex("ladybug")).beeFlight);
    CHECK(!r.mob(r.mobIndex("ladybug")).beeChaseWeave);
}

// Check that enums and colours are parsed not stored as text.
// Time O(bytes + T), space O(bytes + S).
TEST(enums_and_colours_are_parsed_not_stored_as_text) {
    const ContentRegistry& r = shipped().registry;
    CHECK(r.mob(r.mobIndex("bee")).ai == AiKind::Passive);
    CHECK(r.mob(r.mobIndex("hornet")).ai == AiKind::Hostile);
    CHECK(r.mob(r.mobIndex("moth")).ai == AiKind::Neutral);
    CHECK(r.mob(r.mobIndex("sandstorm")).ai == AiKind::Sandstorm);

    CHECK_EQ(r.mob(r.mobIndex("bee")).colorRgba, 0xEBE834FFu);
    CHECK_EQ(r.mob(r.mobIndex("sun")).lightColorRgba, 0xFFFF00FFu);

    // The petals are written here, each the way the shipped file writes its
    // kind: which petal the author gives which flag is the author's to change.
    ContentRegistry p;
    CHECK(loadPetals(p, R"JSON({
      "bubble": {"name": "Bubble", "health": 1, "damage": 0, "size": 1, "cooldown": 2000,
        "count": 1, "color": "rgba(255, 255, 255, 0)"},
      "cutter": {"mechanics":{"bestCopyOnly":true},
          "name": "Cutter", "health": null, "damage": 0, "size": 4, "cooldown": 1,
        "count": 0, "bodyDamage": 10, "equipFlags": "Cutter", "noPhysics": true},
      "lightning_cutter": {"mechanics":{"wornStrikeIntervalMs":500,"bestCopyOnly":true},
          "name": "Lightning Cutter", "health": null, "damage": 1, "size": 4,
        "cooldown": 1, "count": 0, "bodyDamage": 10, "equipFlags": "Cutter", "noPhysics": true},
      "third_eye": {"name": "Third Eye", "health": null, "damage": 0, "size": 1, "cooldown": 1,
        "count": 0, "equipFlags": "ThirdEye", "noPhysics": true},
      "observer": {"mechanics":{"bestCopyOnly":true},
          "name": "Observer", "health": null, "damage": 0, "size": 1, "cooldown": 1,
        "count": 0, "equipFlags": "Observer", "noPhysics": true},
      "antennae": {"name": "Antennae", "health": null, "damage": 0, "size": 1, "cooldown": 1,
        "count": 0, "equipFlags": "Antennae", "noPhysics": true},
      "sparkle": {"name": "Sparkle", "health": 10, "damage": 10, "size": 1, "cooldown": 500,
        "count": 1, "equipFlags": "Test1"},
      "basic": {"name": "Basic", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
      "disc": {"scaling":{"collisionResistPerTier":0.09},
          "name": "Disc", "health": null, "damage": 0, "size": 1, "cooldown": 1, "count": 0,
        "equipFlags": "Disc", "noPhysics": true},
      "bandage": {"scaling":{"undeadMs":1500,"undeadGrowth":1.4,"unrevivableMs":30000,"undeadBodyDamageCut":0.75},
          "name": "Bandage", "health": null, "damage": 0, "size": 1, "cooldown": 1,
        "count": 0, "equipFlags": "Bandage", "noPhysics": true},
      "champion_crown": {"mechanics":{"lendBasic":true},
          "name": "Crown", "health": null, "damage": 0, "size": 1, "cooldown": 1,
        "count": 0, "equipFlags": "Crown", "noPhysics": true}
    })JSON"));

    // A transparent fill is meant: alpha has to survive or a bubble draws as
    // an opaque white blob.
    CHECK_EQ(p.petal(p.petalIndex("bubble")).colorRgba, 0xFFFFFF00u);

    CHECK_EQ(p.petal(p.petalIndex("cutter")).equipFlags, std::uint16_t(EquipCutter));
    // A cutter with a worn strike carries both bits for the cyan blade.
    CHECK_EQ(p.petal(p.petalIndex("lightning_cutter")).equipFlags,
             std::uint16_t(EquipCutter | EquipLightningCutter));
    // The body-damage grant rides the petal damage ladder: 3x a tier, so an
    // authored 10 matches what a basic petal of the same rarity hits for.
    CHECK_NEAR(p.petalStats(p.petalIndex("cutter"), Rarity::Common).bodyDamage, 10.0, 1e-9);
    CHECK_NEAR(p.petalStats(p.petalIndex("cutter"), Rarity::Eternal).bodyDamage, 65610.0, 1e-9);
    CHECK_EQ(p.petal(p.petalIndex("third_eye")).equipFlags, std::uint16_t(EquipThirdEye));
    CHECK_EQ(p.petal(p.petalIndex("observer")).equipFlags, std::uint16_t(EquipObserver));
    CHECK_EQ(p.petal(p.petalIndex("antennae")).equipFlags, std::uint16_t(EquipAntennae));
    CHECK_EQ(p.petal(p.petalIndex("sparkle")).equipFlags, std::uint16_t(EquipTest1));
    CHECK_EQ(p.petal(p.petalIndex("basic")).equipFlags, std::uint16_t(EquipNone));
    // Worn as a ring around the flower, and nothing on the ring of petals.
    CHECK_EQ(p.petal(p.petalIndex("disc")).equipFlags, std::uint16_t(EquipDisc));
    // Worn as a wrap round the flower, past the eighth bit.
    CHECK_EQ(p.petal(p.petalIndex("bandage")).equipFlags, std::uint16_t(EquipBandage));
    CHECK(p.petal(p.petalIndex("disc")).noPhysics);
    // Worn on the head, and nothing on the ring: what it lends is the petal.
    const PetalConfig& crown = p.petal(p.petalIndex(kChampionCrownPetalId));
    CHECK_EQ(crown.equipFlags, std::uint16_t(EquipCrown));
    CHECK(crown.noPhysics);
    CHECK(petalLendsBasic(crown));
    CHECK(petalHasOwnSource(crown));
}

// ---------------------------------------------------------------------------
// Dirty data a content file carries
// ---------------------------------------------------------------------------
//
// The petals are the kinds of dirt petals.json has carried, written out here:
// the author cleans the file up whenever they like, and a case about how the
// loader copes must not stop testing anything the day an entry is fixed.

// Check that dirty absurd visual offset is caught.
// Time O(bytes + T), space O(bytes + S).
TEST(dirty_absurd_visual_offset_is_caught) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "third_eye": {"name": "Third Eye", "health": null, "damage": 0, "size": 1, "cooldown": 1,
        "count": 0, "visualOffsetY": -1e100, "equipFlags": "ThirdEye", "noPhysics": true},
      "antennae": {"name": "Antennae", "health": null, "damage": 0, "size": 1, "cooldown": 1,
        "count": 0, "visualOffsetY": -1e100, "equipFlags": "Antennae", "noPhysics": true}
    })JSON"));
    for (const char* id : {"third_eye", "antennae"}) {
        const PetalConfig& p = r.petal(r.petalIndex(id));
        CHECK(p.hidden);
        CHECK_NEAR(p.visualOffsetY, 0.0, 1e-12);
        CHECK(std::isfinite(p.visualOffsetY));
    }
    CHECK(warned(r, "petal 'third_eye': visualOffsetY -1e+100"));
}

// Check that dirty null damage and health are caught.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(dirty_null_damage_and_health_are_caught) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "infinity": {"name": "Infinity", "health": null, "damage": null, "size": 3,
        "cooldown": 1000, "count": 1},
      "cutter": {"mechanics":{"bestCopyOnly":true},
          "name": "Cutter", "health": null, "damage": 0, "size": 4, "cooldown": 1,
        "count": 0, "noPhysics": true},
      "gas": {"name": "Gas", "damage": 0, "size": 1, "cooldown": 10000, "count": 1},
      "basic": {"name": "Basic", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1}
    })JSON"));
    const PetalConfig& infinity = r.petal(r.petalIndex("infinity"));
    CHECK_NEAR(infinity.damage, 0.0, 1e-12);
    CHECK(std::isfinite(infinity.damage));
    // A null health is "no health pool", not "zero hit points": zeroing it
    // would break these petals on the first tick they exist.
    CHECK(!infinity.breakable);
    CHECK_NEAR(infinity.health, 0.0, 1e-12);
    CHECK(warned(r, "petal 'infinity': damage is null"));
    CHECK(warned(r, "petal 'infinity': health is null"));

    CHECK(!r.petal(r.petalIndex("cutter")).breakable);
    // No health at all is the same as a null one, at every tier.
    CHECK(!r.petalStats(r.petalIndex("gas"), Rarity::Mythic).breakable);
    CHECK(r.petal(r.petalIndex("basic")).breakable);
}

// Check that finite negative damage keeps typescript semantics.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(finite_negative_damage_keeps_typescript_semantics) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "glitch": {"name": "Glitch", "health": 128, "damage": -1, "size": 1, "cooldown": 2000,
        "count": 1}
    })JSON"));
    const std::uint16_t glitch = r.petalIndex("glitch");
    CHECK_NEAR(r.petal(glitch).damage, -1.0, 1e-12);
    for (int tier = 0; tier < kRarityCount; ++tier) {
        CHECK(r.petalStats(glitch, static_cast<Rarity>(tier)).damage < 0.0);
    }
}

// Check that dirty enormous cooldown is caught.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(dirty_enormous_cooldown_is_caught) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "yggdrasil": {"scaling":{"reloadBaseMs":512000,"reloadFactor":0.5},
          "name": "Yggdrasil", "health": 1, "damage": 0, "size": 1, "cooldown": 2048000,
        "count": 1},
      "slow": {"name": "Slow", "health": 1, "damage": 1, "size": 1, "cooldown": 2048000,
        "count": 1}
    })JSON"));
    const std::uint16_t yggdrasil = r.petalIndex("yggdrasil");
    // 2048000ms is 34 minutes: a dead slot, not a slow one.
    CHECK(r.petal(yggdrasil).cooldownMillis <= 60000.0);
    CHECK(r.petal(r.petalIndex("slow")).cooldownMillis <= 60000.0);
    CHECK_NEAR(r.petalStats(r.petalIndex("slow"), Rarity::Common).reloadMillis,
               r.petal(r.petalIndex("slow")).cooldownMillis, 1e-9);
    // The explicit reload curve overrides the clamped base cooldown.
    CHECK_NEAR(r.petalStats(yggdrasil, Rarity::Common).reloadMillis, 512000.0, 1e-9);
    CHECK(warned(r, "petal 'yggdrasil': cooldown is 2.048e+06"));
}

// Check that dirty negative speed is caught.
// Time O(T), space O(S) (including shipped() and mobIndex()).
TEST(dirty_negative_speed_is_caught) {
    const ContentRegistry& r = shipped().registry;
    const std::uint16_t moth = r.mobIndex("moth");
    CHECK(r.mob(moth).speed > 0.0);
    CHECK_NEAR(r.mob(moth).speed, 0.48, 1e-12);
    CHECK(r.mobStats(moth, Rarity::Common).speed > 0.0);
    CHECK(warned(r, "mob 'moth': speed is -0.48"));
}

// Check that finite enormous damage keeps typescript semantics.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(finite_enormous_damage_keeps_typescript_semantics) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "huge": {"name": "Huge", "health": 99999, "damage": 9999999999, "size": 1, "cooldown": 500,
        "count": 1}
    })JSON"));
    CHECK_NEAR(r.petal(r.petalIndex("huge")).damage, 9999999999.0, 1e-9);
}

// Check that mob visual offset is read.
// Time O(keys * log fields + T), space O(S).
TEST(mob_visual_offset_is_read) {
    // Every shipped mob, along both axes: the offset is exactly what its entry
    // says, and an axis it says nothing about is zero -- absent means centred.
    // The file decides which mobs are off centre and by how much -- hitbox_fit
    // measures a new set whenever the art is redrawn -- so nothing names one
    // here.
    const ContentRegistry& r = shipped().registry;
    const Json& mobs = shippedJson("mobs.json");
    int stated = 0;
    for (const std::string& id : mobs.keys()) {
        const std::uint16_t index = r.mobIndex(id);
        CHECK(index != kInvalidIndex);
        if (index == kInvalidIndex) continue;
        const Json& entry = mobs[id];
        CHECK_NEAR(r.mob(index).visualOffsetX, entry["visualOffsetX"].asDouble(0.0), 1e-12);
        CHECK_NEAR(r.mob(index).visualOffsetY, entry["visualOffsetY"].asDouble(0.0), 1e-12);
        if (entry.contains("visualOffsetX") || entry.contains("visualOffsetY")) ++stated;
    }
    // ...which reads nothing unless some entry states one.
    CHECK(stated > 0);
}

// Check that a finite zero size health or visual scale keeps typescript semantics.
// Time O(bytes + T), space O(bytes + S) (including loadSynthetic() and mobIndex()).
TEST(a_finite_zero_size_health_or_visual_scale_keeps_typescript_semantics) {
    // The TypeScript build read these as `value ?? default` (src/mobs.ts), not
    // with `||`: a finite zero is a value, and only a MISSING field falls back
    // to the default. The shipped mobs that once stood in mobs.json as zero
    // placeholders (bush, leafbug, mantis) are real animals now, so a fixture
    // carries the rule.
    ContentRegistry r;
    std::string error;
    Synthetic files;
    files.mobs = R"JSON({
      "placeholder": {"name": "Placeholder", "health": 0, "damage": 1, "size": 0,
        "visual_scale": 0, "speed": 0.2, "cooldown": 1, "range": 1, "description": "",
        "color": "#fff", "image": "<svg/>", "ai_type": "hostile", "groups": ["garden"]}
    })JSON";
    files.petals = R"JSON({"p": {"name": "P", "health": 3, "damage": 1, "size": 1,
        "cooldown": 1, "count": 1, "description": "", "color": "#fff", "image": "<svg/>"}})JSON";
    CHECK(loadSynthetic(r, files, error));
    const std::uint16_t placeholder = r.mobIndex("placeholder");
    CHECK(placeholder != kInvalidIndex);
    if (placeholder == kInvalidIndex) return;
    const MobConfig& m = r.mob(placeholder);
    CHECK_NEAR(m.size, 0.0, 1e-12);
    CHECK_NEAR(m.health, 0.0, 1e-12);
    CHECK_NEAR(m.visualScale, 0.0, 1e-12);
    CHECK_NEAR(r.mobStats(placeholder, Rarity::Common).radius, 0.0, 1e-12);
}

// Check that the shipped content states the armor exceptions.
// Time O(T), space O(S) (including shipped() and mobIndex()).
TEST(the_shipped_content_states_the_armor_exceptions) {
    const ContentRegistry& r = shipped().registry;
    // Every mob is armoured; mobs.json states only the ones that differ.
    CHECK_NEAR(r.mob(r.mobIndex("bee")).armor, 1.0, 1e-12);
    CHECK_NEAR(r.mob(r.mobIndex("leafbug")).armor, 10.0, 1e-12);
    CHECK_NEAR(r.mob(r.mobIndex("golden_leafbug")).armor, 10.0, 1e-12);
    // A leafbug is the armour mob: ten at common, and the ladder on top of it.
    CHECK_NEAR(r.mobStats(r.mobIndex("leafbug"), Rarity::Mythic).armor, 2430.0, 1e-9);
}

// Check that armor reduction rides the plain ladder and is nothing unless written.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(armor_reduction_rides_the_plain_ladder_and_is_nothing_unless_written) {
    // A bur written at 1.5 takes, at its own tier, 1.5x what a mob of that
    // tier is wearing.
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "bur": {"name": "Bur", "health": 5, "damage": 5, "size": 1, "cooldown": 2000, "count": 1,
        "armorReduction": 1.5},
      "plain": {"name": "Plain", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1}
    })JSON"));
    CHECK_NEAR(r.petal(r.petalIndex("bur")).armorReduction, 1.5, 1e-12);
    CHECK_NEAR(r.petalStats(r.petalIndex("bur"), Rarity::Mythic).armorReduction, 364.5, 1e-9);
    CHECK_NEAR(r.petal(r.petalIndex("plain")).armorReduction, 0.0, 1e-12);
    CHECK_NEAR(r.petalStats(r.petalIndex("plain"), Rarity::Apex).armorReduction, 0.0, 1e-12);
}

// Check that a spread angle is read as radians however odd the number looks.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(a_spread_angle_is_read_as_radians_however_odd_the_number_looks) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "flower": {"name": "Flower", "health": 15, "damage": 5, "size": 1, "cooldown": 50000,
        "count": 1, "projectile": {"count": 5, "distance": 100, "speed": 200, "spreadAngle": 72}},
      "missile": {"name": "Missile", "health": 10, "damage": 10, "size": 1, "cooldown": 2000,
        "count": 1, "projectile": {"count": 1, "distance": 500, "speed": 300, "spreadAngle": 0}},
      "peas": {"name": "Peas", "health": 10, "damage": 2.5, "size": 1, "cooldown": 1000,
        "count": 4, "projectile": {"count": 1, "spreadAngle": 1.5708, "speed": 800, "distance": 1000}},
      "unstated": {"name": "Unstated", "health": 10, "damage": 10, "size": 1, "cooldown": 2000,
        "count": 1, "projectile": {"count": 3, "distance": 500, "speed": 300}}
    })JSON"));
    const ProjectileSpec& spec = r.petal(r.petalIndex("flower")).projectile;
    CHECK(spec.present);
    CHECK_EQ(spec.count, 5);
    // `flower` once shipped 72, which LOOKS like degrees and is not. The
    // reference reads the field as radians (`projectileConfig.spreadAngle || 0.2`) and
    // hands it straight to `(i - (count - 1) / 2) * spreadAngle`, so its five
    // shots wrap the circle several times over rather than closing a tidy
    // five-point star. Converting it here would aim the volley at other mobs,
    // so the number is taken exactly as written and nothing is warned about.
    CHECK_NEAR(spec.spreadAngle, 72.0, 1e-9);
    CHECK(!warned(r, "projectile spreadAngle"));

    // An unstated spread is the reference's 0.2 default, not a zero that would
    // stack a whole volley on one bearing; an authored 0 is kept at 0.
    const ProjectileSpec& unstated = r.petal(r.petalIndex("unstated")).projectile;
    CHECK(unstated.present);
    CHECK_NEAR(unstated.spreadAngle, 0.2, 1e-9);
    const ProjectileSpec& missile = r.petal(r.petalIndex("missile")).projectile;
    CHECK(missile.present);
    CHECK_NEAR(missile.spreadAngle, 0.0, 1e-9);
    CHECK_NEAR(r.petal(r.petalIndex("peas")).projectile.spreadAngle, 1.5708, 1e-9);
}

// Check that a magic form is found by its ID and runs on the mana ladder.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(a_magic_form_is_found_by_its_id_and_runs_on_the_mana_ladder) {
    // Peas' magic form is what a pea drops as for a flower wearing an orb, and
    // it is found by its id alone: nothing in either entry names the other.
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "peas": {"name": "Peas", "health": 10, "damage": 2.5, "size": 1, "cooldown": 1000,
        "count": 4, "clumped": true,
        "projectile": {"count": 1, "spreadAngle": 1.5708, "speed": 800, "distance": 1000}},
      "magic_peas": {"name": "Blueberries", "health": 10, "damage": 8, "size": 1, "cooldown": 50,
        "count": 4, "clumped": true, "requiredMana": 1.2, "lightningDamage": true,
        "projectile": {"count": 1, "spreadAngle": 1.5708, "speed": 800, "distance": 1000}}
    })JSON"));
    const std::uint16_t berries = r.petalIndex("magic_peas");
    const std::uint16_t peas = r.petalIndex("peas");
    CHECK_EQ(r.magicFormOf(peas), berries);
    CHECK_EQ(r.magicSourceOf(berries), peas);
    CHECK(r.isMagicForm(berries));
    CHECK(!r.isMagicForm(peas));
    CHECK(r.petal(berries).lightningDamage);
    CHECK(!r.petal(peas).lightningDamage);
    CHECK_NEAR(r.petal(berries).requiredMana, 1.2, 1e-12);
    CHECK_NEAR(r.petalStats(berries, Rarity::Common).requiredMana, 1.2, 1e-12);
    // On the one mana ladder, as every other mana figure is.
    for (int t = 0; t < kLadderRarityCount; ++t) {
        const Rarity tier = static_cast<Rarity>(t);
        CHECK_NEAR(r.petalStats(berries, tier).requiredMana, 1.2 * petalManaScale(tier) * petalManaCostScale(tier), 1e-9);
    }
}

// Check that poison without a duration remains inert like typescript.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(poison_without_a_duration_remains_inert_like_typescript) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "gas": {"name": "Gas", "damage": 0, "size": 1, "cooldown": 10000, "count": 1,
        "poison": 0.002},
      "iris": {"name": "Iris", "health": 1, "damage": 0, "size": 0.7, "cooldown": 1000,
        "count": 1, "poison": 0.009, "poisonDuration": 1000}
    })JSON"));
    const PetalConfig& gas = r.petal(r.petalIndex("gas"));
    CHECK(gas.poisonPerSecond > 0.0);
    CHECK_NEAR(gas.poisonDurationMillis, 0.0, 1e-12);

    // Poison is stated per millisecond in the JSON and per second here.
    const PetalConfig& iris = r.petal(r.petalIndex("iris"));
    CHECK_NEAR(iris.poisonPerSecond, 9.0, 1e-9);
    CHECK_NEAR(r.petalStats(r.petalIndex("iris"), Rarity::Rare).poisonPerSecond,
               9.0 * petalStatScale(Rarity::Rare), 1e-9);
}

// ---------------------------------------------------------------------------
// Failure modes the shipped data does not contain
// ---------------------------------------------------------------------------

// Check that the shipped spider lays gardns web.
// Time O(T), space O(S) (including shipped() and mobIndex()).
TEST(the_shipped_spider_lays_gardns_web) {
    const ContentRegistry& r = shipped().registry;
    const WebSpec& web = r.mob(r.mobIndex("spider")).web;
    CHECK(web.present);
    CHECK_NEAR(web.intervalMillis, 1000.0, 1e-9);
    CHECK_NEAR(web.lifetimeMillis, 10000.0, 1e-9);
    CHECK_NEAR(web.slowFactor, 0.5, 1e-12);
    // gardn's 25-unit web on a 15-unit spider.
    CHECK_NEAR(web.radiusScale, 25.0 / 15.0, 1e-3);
    CHECK(web.minRarity == Rarity::Legendary);
    CHECK(!r.mob(r.mobIndex("soldier_ant")).web.present);
}

// Check that a web that catches nothing is not laid.
// Time O(bytes + T), space O(bytes + S).
TEST(a_web_that_catches_nothing_is_not_laid) {
    ContentRegistry r;
    std::string error;
    Synthetic files;
    files.mobs = R"JSON({
      "slack": {"name": "Slack", "health": 3, "damage": 1, "size": 1, "speed": 0.2,
        "cooldown": 1, "range": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "ai_type": "hostile", "groups": ["garden"],
        "web": {"radiusScale": 1.5, "slowFactor": 1}},
      "flat": {"name": "Flat", "health": 3, "damage": 1, "size": 1, "speed": 0.2,
        "cooldown": 1, "range": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "ai_type": "hostile", "groups": ["garden"], "web": {}},
      "odd": {"name": "Odd", "health": 3, "damage": 1, "size": 1, "speed": 0.2,
        "cooldown": 1, "range": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "ai_type": "hostile", "groups": ["garden"], "web": 3},
      "fine": {"name": "Fine", "health": 3, "damage": 1, "size": 1, "speed": 0.2,
        "cooldown": 1, "range": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "ai_type": "hostile", "groups": ["garden"], "web": {"radiusScale": 2}}
    })JSON";
    files.petals = R"JSON({"p": {"name": "P", "health": 3, "damage": 1, "size": 1,
        "cooldown": 1, "count": 1, "description": "", "color": "#fff", "image": "<svg/>"}})JSON";
    CHECK(loadSynthetic(r, files, error));
    // A web that slows nothing, or has no size, is refused rather than laid.
    CHECK(!r.mob(r.mobIndex("slack")).web.present);
    CHECK(!r.mob(r.mobIndex("flat")).web.present);
    CHECK(!r.mob(r.mobIndex("odd")).web.present);
    CHECK(warned(r, "web is"));
    // Everything but the size defaults to gardn's spider.
    const WebSpec& fine = r.mob(r.mobIndex("fine")).web;
    CHECK(fine.present);
    CHECK_NEAR(fine.intervalMillis, 1000.0, 1e-9);
    CHECK_NEAR(fine.lifetimeMillis, 10000.0, 1e-9);
    CHECK_NEAR(fine.slowFactor, 0.5, 1e-12);
    // With no floor named, every tier lays one.
    CHECK(fine.minRarity == Rarity::Common);
}

// Check that a shot names the mob it summons and how many where it lands.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(a_shot_names_the_mob_it_summons_and_how_many_where_it_lands) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "spaceship": {"name": "Spaceship", "health": 5, "damage": 15, "size": 1, "cooldown": 5000,
        "count": 1, "projectile": {"count": 1, "distance": 700, "speed": 350, "spreadAngle": 0,
          "summonMobType": "plain", "summonMax": 3}}
    })JSON"));
    const ProjectileSpec& shot = r.petal(r.petalIndex("spaceship")).projectile;
    CHECK(shot.present);
    CHECK_EQ(shot.summonMobIndex, r.mobIndex("plain"));
    CHECK_EQ(shot.summonMax, 3);
    // Not an egg: nothing is hatched while the petal merely sits on the ring.
    CHECK_EQ(r.petal(r.petalIndex("spaceship")).petMobIndex, kInvalidIndex);
}

// Check that a shot summoning an unknown mob is a plain shot.
// Time O(bytes + T), space O(bytes + S).
TEST(a_shot_summoning_an_unknown_mob_is_a_plain_shot) {
    ContentRegistry r;
    std::string error;
    Synthetic files;
    files.mobs = R"JSON({
      "real": {"name": "Real", "health": 3, "damage": 1, "size": 1, "speed": 0.2,
        "cooldown": 1, "range": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "ai_type": "hostile", "groups": ["garden"]}
    })JSON";
    files.petals = R"JSON({
      "ghostly": {"name": "Ghostly", "health": 3, "damage": 1, "size": 1, "cooldown": 1,
        "count": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "projectile": {"speed": 300, "distance": 500, "summonMobType": "ghost", "summonMax": 3}},
      "summoner": {"name": "Summoner", "health": 3, "damage": 1, "size": 1, "cooldown": 1,
        "count": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "projectile": {"speed": 300, "distance": 500, "summonMobType": "real"}}
    })JSON";
    CHECK(loadSynthetic(r, files, error));
    const ProjectileSpec& ghostly = r.petal(r.petalIndex("ghostly")).projectile;
    CHECK(ghostly.present);
    CHECK_EQ(ghostly.summonMobIndex, kInvalidIndex);
    CHECK_EQ(ghostly.summonMax, 0);
    CHECK(warned(r, "projectile summonMobType 'ghost' is not defined"));
    // A summon with no cap named brings one.
    const ProjectileSpec& summoner = r.petal(r.petalIndex("summoner")).projectile;
    CHECK_EQ(summoner.summonMobIndex, r.mobIndex("real"));
    CHECK_EQ(summoner.summonMax, 1);
}

// Check that the shipped bumble bee drops pollen and out cruises a bee.
// Time O(bytes + log fields + T), space O(bytes + S).
TEST(the_shipped_bumble_bee_drops_pollen_and_out_cruises_a_bee) {
    const ContentRegistry& r = shipped().registry;
    const std::uint16_t bumble = r.mobIndex("bumble_bee");
    const DropProjectileSpec& drop = r.mob(bumble).dropProjectile;
    CHECK(drop.present);
    CHECK(drop.petalIndex != kInvalidIndex);
    CHECK_EQ(drop.petalIndex,
             r.petalIndex(shippedJson("mobs.json")["bumble_bee"]["dropProjectile"]["petalType"]
                              .asString()));
    CHECK_NEAR(drop.lifetimeMillis, 3000.0, 1e-9);
    CHECK(!r.mob(r.mobIndex("bee")).dropProjectile.present);
    // In flower top speeds, like `speed`; a bee states none.
    CHECK(r.mobStats(bumble, Rarity::Common).cruiseSpeed > 0.0);
    CHECK_EQ(r.mobStats(r.mobIndex("bee"), Rarity::Common).cruiseSpeed, 0.0);
}

/// The user's third eye: nothing below its floor, the authored reach there,
/// +50 a tier, and a universal one reads apex's. On the attacking ring only
/// (PetalSystem).
/// Check that a third eye reaches its authored range at its floor and 50 more a tier.
/// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(a_third_eye_reaches_its_authored_range_at_its_floor_and_50_more_a_tier) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "third_eye": {"name": "Third Eye", "health": null, "damage": 0, "size": 1, "cooldown": 1,
        "count": 0, "equipFlags": "ThirdEye", "noPhysics": true, "minRarity": "legendary",
        "playerModifiers": {"attackRange": 40}}
    })JSON"));
    const std::uint16_t eye = r.petalIndex("third_eye");
    CHECK(eye != kInvalidIndex);
    if (eye == kInvalidIndex) return;
    // Check whether the target can be reached.
    // Callback time O(1), space O(1).
    const auto reach = [&](Rarity tier) { return r.petalStats(eye, tier).modifiers.attackRange; };
    for (const Rarity low : {Rarity::Common, Rarity::Uncommon, Rarity::Rare, Rarity::Epic}) {
        CHECK_NEAR(reach(low), 0.0, 1e-9);
    }
    CHECK_NEAR(reach(Rarity::Legendary), 40.0, 1e-9);
    CHECK_NEAR(reach(Rarity::Mythic), 90.0, 1e-9);
    CHECK_NEAR(reach(Rarity::Ultra), 140.0, 1e-9);
    CHECK_NEAR(reach(Rarity::Super), 190.0, 1e-9);
    CHECK_NEAR(reach(Rarity::Eternal), 240.0, 1e-9);
    CHECK_NEAR(reach(Rarity::Apex), 290.0, 1e-9);
    CHECK_NEAR(reach(Rarity::Universal), 290.0, 1e-9);
}

// Check that the shipped square stands in for one mob in 100000 and one super in 10000.
// Time O(items + T), space O(S).
TEST(the_shipped_square_stands_in_for_one_mob_in_100000_and_one_super_in_10000) {
    const ContentRegistry& r = shipped().registry;
    const std::uint16_t square = r.mobIndex("square");
    CHECK(square != kInvalidIndex);
    if (square == kInvalidIndex) return;
    const MobConfig& mob = r.mob(square);
    for (int i = 0; i < kLadderRarityCount; ++i) {
        const double expected = i >= rarityIndex(Rarity::Super) ? 1.0 / 10000.0 : 1.0 / 100000.0;
        CHECK_NEAR(mob.replaceChance[static_cast<std::size_t>(i)], expected, 1e-15);
    }
    const std::vector<std::uint16_t>& standIns = r.standInMobs();
    CHECK(std::find(standIns.begin(), standIns.end(), square) != standIns.end());
    // Anywhere: it names no biome.
    CHECK(mob.replaceBiomes.empty());
    CHECK(mob.replacesIn("anywhere at all"));
    // The stand-in rule is the only way one reaches the map: in no group, so no
    // band's group roll produces it. It does lay an egg (data/mobs.json).
    CHECK(mob.groups.empty());
    // gardn's: 20 health, 10 damage, a radius of 40.
    CHECK_NEAR(r.mobStats(square, Rarity::Common).radius, 40.0, 0.01);
    CHECK_EQ(r.mobStats(square, Rarity::Common).speed, 0.0);
    // Drawn by the square petal's own sprite, not a copy of its artwork.
    CHECK(mob.image == "$petal:square");
    CHECK(r.petalIndex("square") != kInvalidIndex);
}

// Check that a replace chance carries up to the next tier that names one.
// Time O(bytes + T), space O(bytes + S).
TEST(a_replace_chance_carries_up_to_the_next_tier_that_names_one) {
    ContentRegistry r;
    std::string error;
    Synthetic files;
    files.mobs = R"JSON({
      "plain": {"name": "Plain", "health": 3, "damage": 1, "size": 1},
      "late": {"name": "Late", "health": 3, "damage": 1, "size": 1,
        "replace_chance": {"rare": 0.5, "mythic": 0.25}},
      "odd": {"name": "Odd", "health": 3, "damage": 1, "size": 1,
        "replace_chance": {"common": 2, "uncommon": "often", "universal": 0.5, "nope": 0.5}}
    })JSON";
    files.petals = R"JSON({"p": {"name": "P", "health": 3, "damage": 1, "size": 1,
        "cooldown": 1, "count": 1}})JSON";
    CHECK(loadSynthetic(r, files, error));

    const auto& late = r.mob(r.mobIndex("late")).replaceChance;
    CHECK_EQ(late[rarityIndex(Rarity::Common)], 0.0);
    CHECK_EQ(late[rarityIndex(Rarity::Uncommon)], 0.0);
    CHECK_EQ(late[rarityIndex(Rarity::Rare)], 0.5);
    CHECK_EQ(late[rarityIndex(Rarity::Legendary)], 0.5);
    CHECK_EQ(late[rarityIndex(Rarity::Mythic)], 0.25);
    CHECK_EQ(late[rarityIndex(Rarity::Apex)], 0.25);

    // Nothing that is not a chance at a mob's tier is kept, and each is said.
    CHECK(!r.mob(r.mobIndex("odd")).replacesMobs());
    CHECK(warned(r, "replace_chance.common is not a chance"));
    CHECK(warned(r, "replace_chance.uncommon is not a chance"));
    CHECK(warned(r, "replace_chance names 'universal'"));
    CHECK(warned(r, "replace_chance names 'nope'"));

    CHECK(!r.mob(r.mobIndex("plain")).replacesMobs());
    CHECK(r.standInMobs() == std::vector<std::uint16_t>{r.mobIndex("late")});
}

// Check that the shipped magician stands in for one super in twenty in its three biomes.
// Time O(n^2 + T), space O(bytes + items + S) (amortized).
TEST(the_shipped_magician_stands_in_for_one_super_in_twenty_in_its_three_biomes) {
    const ContentRegistry& r = shipped().registry;
    const std::uint16_t magician = r.mobIndex("magician");
    CHECK(magician != kInvalidIndex);
    if (magician == kInvalidIndex) return;
    const MobConfig& mob = r.mob(magician);
    for (int i = 0; i < kLadderRarityCount; ++i) {
        const double expected = i >= rarityIndex(Rarity::Super) ? 0.05 : 0.0;
        CHECK_EQ(mob.replaceChance[static_cast<std::size_t>(i)], expected);
    }
    CHECK(mob.minRarity == Rarity::Super);
    CHECK(mob.replacesIn("desert"));
    CHECK(mob.replacesIn("ant_hell"));
    CHECK(mob.replacesIn("computer"));
    CHECK(!mob.replacesIn("garden"));
    // This rule is the only way one reaches the map, and no egg of it would
    // hatch anything but another caster.
    CHECK(mob.groups.empty());
    CHECK(mob.noEggDrop);
    const std::vector<std::uint16_t>& pool = r.randomPetMobs();
    CHECK(std::find(pool.begin(), pool.end(), magician) == pool.end());

    // Five wands round a purple flower with a player's eyes.
    CHECK(mob.petalRing.present);
    CHECK_EQ(mob.petalRing.petalId, std::string("magic_wand"));
    CHECK_EQ(mob.petalRing.count, 5);
    CHECK(mob.petalRing.spins);
    CHECK(!mob.petalRing.shootOnHit);
    CHECK(mob.petalRing.flowerFace);
    CHECK(!mob.petalRing.squareEyes);
    const std::uint32_t body = mob.petalRing.faceColor;
    const std::uint32_t red = body >> 16, green = (body >> 8) & 0xFFu, blue = body & 0xFFu;
    CHECK(green < red && red < blue);

    // It drops a divider, a magic wand and one elemental stick, and nothing
    // else.
    Json drops;
    std::string error;
    CHECK(Json::parseFile(testsupport::dataFile("mob_drops.json"), drops, error));
    std::vector<std::string> items;
    for (const Json& row : drops["magician"]["drops"].items()) {
        items.push_back(row["itemType"].asString());
    }
    CHECK(items == (std::vector<std::string>{"divider", "magic_wand", "elemental_stick"}));
}

// Check that a replace biomes list says where a stand in may replace.
// Time O(bytes + T), space O(bytes + S).
TEST(a_replace_biomes_list_says_where_a_stand_in_may_replace) {
    ContentRegistry r;
    std::string error;
    Synthetic files;
    files.mobs = R"JSON({
      "plain": {"name": "Plain", "health": 3, "damage": 1, "size": 1},
      "local": {"name": "Local", "health": 3, "damage": 1, "size": 1,
        "replace_chance": {"common": 0.5}, "replace_biomes": ["desert", 7, "computer"]},
      "odd": {"name": "Odd", "health": 3, "damage": 1, "size": 1,
        "replace_chance": {"common": 0.5}, "replace_biomes": "desert"}
    })JSON";
    files.petals = R"JSON({"p": {"name": "P", "health": 3, "damage": 1, "size": 1,
        "cooldown": 1, "count": 1}})JSON";
    CHECK(loadSynthetic(r, files, error));

    const MobConfig& local = r.mob(r.mobIndex("local"));
    CHECK(local.replacesIn("desert"));
    CHECK(local.replacesIn("computer"));
    CHECK(!local.replacesIn("garden"));
    CHECK(warned(r, "replace_biomes holds a"));

    // What is not a list is dropped and said, which leaves the mob replacing
    // everywhere rather than quietly nowhere.
    const MobConfig& odd = r.mob(r.mobIndex("odd"));
    CHECK(odd.replaceBiomes.empty());
    CHECK(odd.replacesIn("garden"));
    CHECK(warned(r, "replace_biomes is"));
}

// Check that a rings face defaults to the glitch flowers and can name its own.
// Time O(bytes + T), space O(bytes + S).
TEST(a_rings_face_defaults_to_the_glitch_flowers_and_can_name_its_own) {
    ContentRegistry r;
    std::string error;
    Synthetic files;
    files.mobs = R"JSON({
      "plain": {"name": "Plain", "health": 3, "damage": 1, "size": 1,
        "petal_ring": {"petalType": "p", "count": 2, "face": true}},
      "own": {"name": "Own", "health": 3, "damage": 1, "size": 1,
        "petal_ring": {"petalType": "p", "count": 2, "face": true,
          "faceColor": "#12ab34", "squareEyes": false}},
      "bad": {"name": "Bad", "health": 3, "damage": 1, "size": 1,
        "petal_ring": {"petalType": "p", "count": 2, "face": true, "faceColor": "puce"}}
    })JSON";
    files.petals = R"JSON({"p": {"name": "P", "health": 3, "damage": 1, "size": 1,
        "cooldown": 1, "count": 1}})JSON";
    CHECK(loadSynthetic(r, files, error));

    const PetalRingSpec& plain = r.mob(r.mobIndex("plain")).petalRing;
    CHECK_EQ(plain.faceColor, 0xFFE763u);
    CHECK(plain.squareEyes);
    const PetalRingSpec& own = r.mob(r.mobIndex("own")).petalRing;
    CHECK_EQ(own.faceColor, 0x12AB34u);
    CHECK(!own.squareEyes);
    // A colour that is not one says so, and is the loader's white.
    CHECK_EQ(r.mob(r.mobIndex("bad")).petalRing.faceColor, 0xFFFFFFu);
    CHECK(warned(r, "faceColor 'puce' is not a colour"));
}

// Check that a drop with nothing to drop is not dropped.
// Time O(bytes + T), space O(bytes + S).
TEST(a_drop_with_nothing_to_drop_is_not_dropped) {
    ContentRegistry r;
    std::string error;
    Synthetic files;
    files.mobs = R"JSON({
      "ghost": {"name": "Ghost", "health": 3, "damage": 1, "size": 1, "speed": 0.2,
        "cooldown": 1, "range": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "ai_type": "passive", "groups": ["garden"],
        "dropProjectile": {"petalType": "nope"}},
      "brief": {"name": "Brief", "health": 3, "damage": 1, "size": 1, "speed": 0.2,
        "cooldown": 1, "range": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "ai_type": "passive", "groups": ["garden"],
        "dropProjectile": {"petalType": "p", "lifetimeMs": 0}},
      "odd": {"name": "Odd", "health": 3, "damage": 1, "size": 1, "speed": 0.2,
        "cooldown": 1, "range": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "ai_type": "passive", "groups": ["garden"], "dropProjectile": 3},
      "fine": {"name": "Fine", "health": 3, "damage": 1, "size": 1, "speed": 0.2,
        "cooldown": 1, "range": 1, "description": "", "color": "#fff", "image": "<svg/>",
        "ai_type": "passive", "groups": ["garden"], "cruiseSpeed": 0.5,
        "dropProjectile": {"petalType": "p"}}
    })JSON";
    files.petals = R"JSON({"p": {"name": "P", "health": 3, "damage": 1, "size": 1,
        "cooldown": 1, "count": 1, "description": "", "color": "#fff", "image": "<svg/>"}})JSON";
    CHECK(loadSynthetic(r, files, error));
    CHECK(!r.mob(r.mobIndex("ghost")).dropProjectile.present);
    CHECK(warned(r, "dropProjectile petalType 'nope'"));
    CHECK(!r.mob(r.mobIndex("brief")).dropProjectile.present);
    CHECK(!r.mob(r.mobIndex("odd")).dropProjectile.present);
    CHECK(warned(r, "dropProjectile is"));
    // Everything but the petal defaults to the bumble bee's pollen.
    const DropProjectileSpec& fine = r.mob(r.mobIndex("fine")).dropProjectile;
    CHECK(fine.present);
    CHECK_EQ(fine.petalIndex, r.petalIndex("p"));
    CHECK_NEAR(fine.intervalMillis, 1000.0, 1e-9);
    CHECK_NEAR(fine.lifetimeMillis, 3000.0, 1e-9);
    // The cruise is stated in flower top speeds and converted like `speed`.
    CHECK_NEAR(r.mobStats(r.mobIndex("fine"), Rarity::Common).cruiseSpeed, 0.5 * kPlayerMaxSpeed,
               1e-9);
}

// Check that synthetic dirty values are sanitised.
// Time O(items + bytes + T), space O(bytes + S).
TEST(synthetic_dirty_values_are_sanitised) {
    Synthetic files;
    files.mobs = R"JSON({
      "wreck": {
        "name": "Wreck", "description": "d", "color": "#112233", "image": "<svg/>",
        "damage": -25, "health": -50, "size": -3, "speed": -7, "cooldown": 99999999,
        "range": -100, "visual_scale": 0, "ai_type": "telepathic",
        "visualOffsetX": 99, "visualOffsetY": 1e400,
        "groups": {"garden": 1, "": 2, "swamp": -1}, "spawn_weight": -1,
        "poison": -1, "poisonDuration": -5,
        "xp": {"common": 1, "uncommon": 2, "rare": 3, "epic": 4, "legendary": 5,
               "mythic": 6, "ultra": 7, "super": 8, "eternal": 9},
        "initial_spawns": ["ghost", "wreck"],
        "spawn_waves": [["wreck"], "not a wave"],
        "projectile": {"count": 0, "distance": 1e400, "speed": -5, "petalType": "nope"},
        "periodic_spawn": {"mobType": "ghost", "intervalMs": 0, "maxAlive": 3}
      },
      "huge": {
        "name": "Huge", "description": "d", "color": "not a colour", "image": "<svg/>",
        "damage": 1e400, "health": 1e400, "size": 1e400, "speed": 1e400,
        "cooldown": 1e400, "range": 1e400, "ai_type": "hostile", "groups": ["desert"],
        "xp": {"common": 1, "uncommon": 2, "rare": 3, "epic": 4, "legendary": 5,
               "mythic": 6, "ultra": 7, "super": 8, "eternal": 9},
        "random_size": [4, 1]
      },
      "not_an_object": 7
    })JSON";
    files.petals = R"JSON({
      "junk": {
        "name": "Junk", "description": "d", "color": "#000000", "image": "<svg/>",
        "price": 10,
        "damage": -5, "health": -9, "size": 0, "cooldown": 1e400, "count": -3,
        "visualOffsetY": 1e400, "slowFactor": 4, "cameraZoom": 0, "visual_scale": 1e400,
        "playerModifiers": {"luck": 1e400, "maxHealth": -2, "telekinesis": 3},
        "radiation": {"radius": -1, "intervalMs": 0},
        "petMobType": "ghost", "petMobRarity": "legendaryish"
      },
      "sane": {
        "name": "Sane", "description": "d", "color": "#ffffff", "image": "<svg/>",
        "price": 10,
        "damage": 4, "health": 4, "size": 1, "cooldown": 1000, "count": 1,
        "visual_scale": 2.5
      }
    })JSON";

    ContentRegistry r;
    std::string error;
    // Raw: the defects here include numbers that do not survive a round trip
    // through the JSON writer, and reaching the loader as written is the
    // whole point of the case. So it spells out its own xp and price.
    CHECK(loadSyntheticRaw(r, files, error));
    if (!error.empty()) std::printf("    (error: %s)\n", error.c_str());

    // The non-object entry is skipped and does not leave a hole in the indices.
    CHECK_EQ(r.mobCount(), std::size_t(2));
    CHECK_EQ(r.mobIndex("not_an_object"), kInvalidIndex);
    CHECK_EQ(r.mobIndex("huge"), std::uint16_t(0));
    CHECK_EQ(r.mobIndex("wreck"), std::uint16_t(1));
    CHECK(warned(r, "not an object; skipped"));

    const MobConfig& wreck = r.mob(r.mobIndex("wreck"));
    CHECK_NEAR(wreck.damage, 0.0, 1e-12);
    CHECK_NEAR(wreck.health, 0.0, 1e-12);
    CHECK_NEAR(wreck.size, 0.0, 1e-12);
    CHECK_NEAR(wreck.speed, 7.0, 1e-12);          // magnitude kept, sign dropped
    CHECK(wreck.cooldownMillis <= 600000.0);
    CHECK_NEAR(wreck.range, 0.0, 1e-12);
    // Drawn radii, not units: clamped far below a petal's 500, and a mob
    // never borrows the petal's "huge offset means hidden" reading.
    CHECK_NEAR(wreck.visualOffsetX, 10.0, 1e-12);
    CHECK_NEAR(wreck.visualOffsetY, 0.0, 1e-12);
    CHECK(warned(r, "visualOffsetX is 99, above the sane maximum 10"));
    CHECK(wreck.ai == AiKind::Neutral);           // an unknown behaviour
    // The nameless group is dropped and the negative weight repaired, so the
    // mob keeps the two groups it legitimately named.
    CHECK_EQ(wreck.groups.size(), std::size_t(2));
    CHECK_NEAR(wreck.poisonPerSecond, 0.0, 1e-12);
    CHECK(warned(r, "ai_type 'telepathic'"));
    CHECK(warned(r, "group with no name"));

    // Dangling references are dropped rather than kept as a bad index.
    CHECK_EQ(wreck.initialSpawns.size(), std::size_t(1));
    CHECK_EQ(wreck.initialSpawns[0], r.mobIndex("wreck"));
    CHECK_EQ(wreck.spawnWaves.size(), std::size_t(1));
    CHECK(!wreck.periodicSpawn.present);
    CHECK_EQ(wreck.projectile.ammoPetalIndex, kInvalidIndex);
    CHECK(wreck.periodicSpawn.intervalMillis > 0.0);   // never a spawn every tick
    CHECK(warned(r, "'ghost' is not defined"));

    const MobConfig& huge = r.mob(r.mobIndex("huge"));
    CHECK(std::isfinite(huge.damage));
    CHECK(std::isfinite(huge.health));
    CHECK(std::isfinite(huge.size));
    CHECK(std::isfinite(huge.speed));
    CHECK_EQ(huge.colorRgba, kOpaqueWhite);
    // A reversed random_size pair is a range all the same.
    CHECK(huge.randomSizeMin <= huge.randomSizeMax);
    CHECK(warned(r, "not a colour"));

    const PetalConfig& junk = r.petal(r.petalIndex("junk"));
    CHECK_NEAR(junk.damage, -5.0, 1e-12);
    CHECK_NEAR(junk.health, 0.0, 1e-12);
    CHECK(junk.breakable);            // it stated a number, it just stated a bad one
    CHECK(junk.size > 0.0);
    CHECK(junk.cooldownMillis <= 60000.0);
    CHECK_EQ(junk.count, 0);
    CHECK(junk.hidden);               // an infinite offset is not an offset
    CHECK(junk.slowFactor <= 1.0);    // a slow may not speed its victim up
    CHECK(junk.cameraZoom > 0.0);
    CHECK(std::isfinite(junk.visualScale));   // art scale, but still a number

    // visual_scale is read from petals.json exactly as it is from mobs.json,
    // and it moves the artwork only: `size`, and every reach derived from it,
    // is what the petal was authored with.
    const PetalConfig& sane = r.petal(r.petalIndex("sane"));
    CHECK_NEAR(sane.visualScale, 2.5, 1e-12);
    CHECK_NEAR(sane.size, 1.0, 1e-12);
    CHECK_NEAR(r.petalStats(r.petalIndex("sane"), Rarity::Rare).visualScale, 2.5, 1e-12);
    CHECK_NEAR(r.petalStats(r.petalIndex("sane"), Rarity::Rare).radius, 10.0, 1e-12);
    CHECK_NEAR(r.petalStats(r.petalIndex("sane"), Rarity::Rare).size, 1.0, 1e-12);
    CHECK(std::isfinite(junk.modifiers.luck));
    CHECK(!junk.radiation.present);
    CHECK_EQ(junk.petMobIndex, kInvalidIndex);
    CHECK_EQ(rarityIndex(junk.petMobRarity), rarityIndex(Rarity::Common));
    CHECK(warned(r, "unknown rarity 'legendaryish'"));
    CHECK(warned(r, "unknown key 'telekinesis'"));

    for (std::uint16_t i = 0; i < r.mobCount(); ++i) {
        for (int tier = 0; tier < kRarityCount; ++tier) {
            CHECK(finite(r.mobStats(i, static_cast<Rarity>(tier))));
        }
    }
    for (std::uint16_t i = 0; i < r.petalCount(); ++i) {
        for (int tier = 0; tier < kRarityCount; ++tier) {
            CHECK(finite(r.petalStats(i, static_cast<Rarity>(tier))));
        }
    }
}

// Check that a missing file fails without losing the loaded content.
// Time O(T), space O(S) (including loadFiles() and mobsPath()).
TEST(a_missing_file_fails_without_losing_the_loaded_content) {
    ContentRegistry r;
    std::string error;
    CHECK(r.loadFiles(mobsPath(), petalsPath(), error));
    const std::size_t before = r.mobCount();
    const std::uint32_t hashBefore = r.contentHash();

    // A failed reload must leave a running server with the content it had.
    CHECK(!r.load("/definitely/not/a/directory", error));
    CHECK(!error.empty());
    CHECK_EQ(r.mobCount(), before);
    CHECK_EQ(r.contentHash(), hashBefore);
    CHECK(r.mobIndex("bee") != kInvalidIndex);

    // A readable mobs file and a missing petals file fails just as cleanly.
    CHECK(!r.loadFiles(mobsPath(), tempPath("no_such_petals.json"), error));
    CHECK(!error.empty());
    CHECK_EQ(r.mobCount(), before);
}

// Check that malformed or empty content fails cleanly.
// Time O(bytes + T), space O(bytes + S) (including loadSynthetic()).
TEST(malformed_or_empty_content_fails_cleanly) {
    ContentRegistry r;
    std::string error;

    Synthetic broken;
    broken.mobs = "{ \"bee\": ";           // truncated
    broken.petals = "{}";
    CHECK(!loadSynthetic(r, broken, error));
    CHECK(!error.empty());

    Synthetic wrongShape;
    wrongShape.mobs = "[1, 2, 3]";          // an array, not a table of mobs
    wrongShape.petals = "{}";
    error.clear();
    CHECK(!loadSynthetic(r, wrongShape, error));
    CHECK(!error.empty());

    Synthetic empty;
    empty.mobs = "{}";
    empty.petals = "{}";
    error.clear();
    CHECK(!loadSynthetic(r, empty, error));
    CHECK(!error.empty());
    CHECK(!r.loaded());

    Synthetic minimal;
    minimal.mobs = R"JSON({"a": {"name": "A", "health": 3, "damage": 1, "size": 1,
        "speed": 0.2, "cooldown": 1, "range": 1, "description": "", "color": "#fff",
        "image": "<svg/>", "ai_type": "passive", "groups": ["garden"]}})JSON";
    minimal.petals = R"JSON({"p": {"name": "P", "health": 3, "damage": 1, "size": 1,
        "cooldown": 1, "count": 1, "description": "", "color": "#fff", "image": "<svg/>"}})JSON";
    error.clear();
    CHECK(loadSynthetic(r, minimal, error));
    CHECK_EQ(r.mobCount(), std::size_t(1));
    CHECK_EQ(r.mob(0).colorRgba, 0xFFFFFFFFu);   // "#fff" is the short form
}

// ---------------------------------------------------------------------------
// The two mandatory fields
// ---------------------------------------------------------------------------
//
// XP used to live in cpp/data/mob_xp.json and prices in a table in shop.h, and
// both files could simply not mention an entry. What covered for that -- one
// XP a tier, ten stars -- was indistinguishable from a number an author chose,
// so a mob nobody valued and a petal nobody priced looked exactly like a mob
// worth nothing much and a cheap petal. Now they stop the load.

namespace {

/// A mob and a petal with every OTHER field a load needs.
/// Get the mandatory fixture.
/// Time O(bytes), space O(bytes).
Synthetic mandatoryFixture(const std::string& mobExtra, const std::string& petalExtra) {
    Synthetic files;
    files.mobs = R"JSON({"a": {"name": "A", "health": 3, "damage": 1, "size": 1,
        "speed": 0.2, "cooldown": 1, "range": 1, "description": "", "color": "#fff",
        "image": "<svg/>", "ai_type": "passive", "groups": ["garden"])JSON" +
                 mobExtra + "}}";
    files.petals = R"JSON({"p": {"name": "P", "health": 3, "damage": 1, "size": 1,
        "cooldown": 1, "count": 1, "description": "", "color": "#fff", "image": "<svg/>")JSON" +
                   petalExtra + "}}";
    return files;
}

const char* kFullXp = R"JSON(, "xp": {"common": 1, "uncommon": 2, "rare": 3, "epic": 4,
    "legendary": 5, "mythic": 6, "ultra": 7, "super": 8, "eternal": 9})JSON";

} // namespace

// Check that a mob with no XP table is refused.
// Time O(bytes + T), space O(bytes + S).
TEST(a_mob_with_no_xp_table_is_refused) {
    ContentRegistry r;
    std::string error;

    // The control: the same content, with the table, loads.
    CHECK(loadSyntheticRaw(r, mandatoryFixture(kFullXp, ", \"price\": 10"), error));
    CHECK_NEAR(r.mob(0).xp[static_cast<std::size_t>(Rarity::Eternal)], 9.0, 1e-12);
    CHECK_NEAR(r.mob(0).xp[static_cast<std::size_t>(Rarity::Apex)], 27.0, 1e-12);
    const std::size_t loaded = r.mobCount();

    // No table at all.
    error.clear();
    CHECK(!loadSyntheticRaw(r, mandatoryFixture("", ", \"price\": 10"), error));
    CHECK(error.find("xp") != std::string::npos);
    CHECK_EQ(r.mobCount(), loaded);   // and the registry kept what it had

    // One tier short of a table.
    error.clear();
    CHECK(!loadSyntheticRaw(
        r, mandatoryFixture(R"JSON(, "xp": {"common": 1, "uncommon": 2, "rare": 3, "epic": 4,
            "legendary": 5, "mythic": 6, "ultra": 7, "super": 8})JSON", ", \"price\": 10"),
        error));
    CHECK(error.find("eternal") != std::string::npos);

    // A tier that is not a number, and one that is negative.
    error.clear();
    CHECK(!loadSyntheticRaw(r, mandatoryFixture(R"JSON(, "xp": {"common": "lots",
        "uncommon": 2, "rare": 3, "epic": 4, "legendary": 5, "mythic": 6, "ultra": 7,
        "super": 8, "eternal": 9})JSON", ", \"price\": 10"), error));
    CHECK(!error.empty());
    error.clear();
    CHECK(!loadSyntheticRaw(r, mandatoryFixture(R"JSON(, "xp": {"common": -3,
        "uncommon": 2, "rare": 3, "epic": 4, "legendary": 5, "mythic": 6, "ultra": 7,
        "super": 8, "eternal": 9})JSON", ", \"price\": 10"), error));
    CHECK(!error.empty());
}

// Check that a petal with no price is refused.
// Time O(bytes + T), space O(bytes + S).
TEST(a_petal_with_no_price_is_refused) {
    ContentRegistry r;
    std::string error;
    CHECK(!loadSyntheticRaw(r, mandatoryFixture(kFullXp, ""), error));
    CHECK(error.find("price") != std::string::npos);
    CHECK(!r.loaded());

    error.clear();
    CHECK(!loadSyntheticRaw(r, mandatoryFixture(kFullXp, ", \"price\": \"free\""), error));
    CHECK(error.find("price") != std::string::npos);

    error.clear();
    CHECK(!loadSyntheticRaw(r, mandatoryFixture(kFullXp, ", \"price\": -1"), error));
    CHECK(error.find("price") != std::string::npos);

    error.clear();
    CHECK(loadSyntheticRaw(r, mandatoryFixture(kFullXp, ", \"price\": 0"), error));
    CHECK_NEAR(r.petal(r.petalIndex("p")).price, 0.0, 1e-12);   // free is a choice
}

// Check that an egg is priced from the mob it hatches.
// Time O(items * bytes + T), space O(bytes + S) (including shipped() and petalIndex()).
TEST(an_egg_is_priced_from_the_mob_it_hatches) {
    const ContentRegistry& r = shipped().registry;
    // Nobody writes an egg down, so nobody can price one: it is worth what the
    // mob is worth, read off the mob's COMMON tier because a base price is a
    // common-tier price.
    for (std::uint16_t i = 0; i < r.mobCount(); ++i) {
        const std::uint16_t egg = r.petalIndex(r.mob(i).id + "_egg");
        if (egg == kInvalidIndex) continue;
        const double common = r.mob(i).xp[static_cast<std::size_t>(Rarity::Common)];
        CHECK_NEAR(r.petal(egg).price, std::max(10.0, 10.0 * common), 1e-9);
    }
    // The ordinary mob is worth one at common, so its egg still costs the ten
    // stars every egg cost when eggs fell through to the shop's default.
    CHECK_NEAR(r.petal(r.petalIndex("bee_egg")).price, 10.0, 1e-9);
    // A queen ant is worth fifteen, and her egg is priced to match.
    CHECK_NEAR(r.petal(r.petalIndex("queen_ant_egg")).price, 150.0, 1e-9);
}

// Check that an egg hatches half a second after it reaches the ring.
// Time O(items + bytes + T), space O(bytes + S) (including shipped() and petalIndex()).
TEST(an_egg_hatches_half_a_second_after_it_reaches_the_ring) {
    const ContentRegistry& r = shipped().registry;
    // The secondary reload of every egg -- generated or the bee's hand-written
    // one -- is half a second (user's rule, 2026-12-02). The wand and the
    // sticks are not eggs and keep their own timers.
    int eggs = 0;
    for (std::uint16_t i = 0; i < r.petalCount(); ++i) {
        const PetalConfig& petal = r.petal(i);
        const bool egg = petal.id == "egg" ||
                         (petal.id.size() > 4 && petal.id.compare(petal.id.size() - 4, 4, "_egg") == 0);
        if (!egg || !petal.hatchesPets()) continue;
        ++eggs;
        CHECK_NEAR(petal.cooldownMillis * petal.petSummonIntervalScale, 500.0, 1e-9);
    }
    CHECK(eggs > 10);
    for (const char* other : {"magic_wand", "stick"}) {
        const PetalConfig& petal = r.petal(r.petalIndex(other));
        CHECK_NEAR(petal.petSummonIntervalScale, 1.0, 1e-12);
    }
}

// Check that soil and cactus double their extra health each tier.
// Time O(T), space O(S) (including shipped() and petalIndex()).
TEST(soil_and_cactus_double_their_extra_health_each_tier) {
    const ContentRegistry& r = shipped().registry;
    const std::uint16_t soil = r.petalIndex("soil");
    const std::uint16_t cactus = r.petalIndex("cactus");
    const std::uint16_t poisonCactus = r.petalIndex("poison_cactus");
    CHECK(soil != kInvalidIndex && cactus != kInvalidIndex && poisonCactus != kInvalidIndex);
    if (soil == kInvalidIndex || cactus == kInvalidIndex || poisonCactus == kInvalidIndex) return;
    for (int t = 0; t < kLadderRarityCount; ++t) {
        const Rarity tier = static_cast<Rarity>(t);
        const double growth = std::pow(2.0, t);
        CHECK_NEAR(r.petalStats(soil, tier).modifiers.maxHealth - 1.0, 0.04004517 * growth, 1e-10);
        CHECK_NEAR(r.petalStats(cactus, tier).modifiers.maxHealth - 1.0, 0.02002258 * growth, 1e-10);
        CHECK_NEAR(r.petalStats(poisonCactus, tier).modifiers.maxHealth - 1.0,
                   r.petalStats(cactus, tier).modifiers.maxHealth - 1.0, 1e-12);
    }
}

// Check that content hash follows the bytes.
// Time O(bytes + T), space O(bytes + S).
TEST(content_hash_follows_the_bytes) {
    ContentRegistry a;
    ContentRegistry b;
    std::string error;
    CHECK(a.loadFiles(mobsPath(), petalsPath(), error));
    CHECK(b.loadFiles(mobsPath(), petalsPath(), error));
    CHECK_EQ(a.contentHash(), b.contentHash());

    // One byte of difference in either file has to be visible at the
    // handshake, or the client shows stats the server is not simulating.
    std::string petals;
    CHECK(readText(petalsPath(), petals));
    const std::string edited = tempPath("edited_petals.json");
    CHECK(writeText(edited, petals + "\n"));
    ContentRegistry c;
    CHECK(c.loadFiles(mobsPath(), edited, error));
    CHECK(c.contentHash() != a.contentHash());
    CHECK_EQ(c.petalCount(), a.petalCount());   // same content, different bytes
}

// Check that global content registry loads from one directory.
// Time O(bytes + T), space O(bytes + S).
TEST(global_content_registry_loads_from_one_directory) {
    // load() takes a directory; the build stages both files into one.
    const std::string dir = tempDir();
    std::string mobs, petals;
    CHECK(readText(mobsPath(), mobs));
    CHECK(readText(petalsPath(), petals));
    CHECK(writeText(dir + "/mobs.json", mobs));
    CHECK(writeText(dir + "/petals.json", petals));

    std::string error;
    CHECK(loadContent(dir, error));
    CHECK(error.empty());
    // The same two files in the same order as the shipped registry, so the two
    // must agree on every count, every index and the hash.
    const ContentRegistry& files = shipped().registry;
    CHECK(files.loaded());
    CHECK_EQ(content().mobCount(), files.mobCount());
    CHECK_EQ(content().petalCount(), files.petalCount());
    CHECK_EQ(content().contentHash(), files.contentHash());
    CHECK_EQ(content().mobIndex("bee"), files.mobIndex("bee"));

    // A failed reload of the global registry keeps what it already had.
    CHECK(!loadContent(dir + "/nowhere", error));
    CHECK(!error.empty());
    CHECK_EQ(content().mobCount(), files.mobCount());

    // A trailing slash names the same directory.
    CHECK(loadContent(dir + "/", error));
    CHECK_EQ(content().mobCount(), files.mobCount());
}

// Check that the content hash covers the staged maps.
// Time O(bytes + T), space O(bytes + S).
TEST(the_content_hash_covers_the_staged_maps) {
    // The handshake compares one number, and the client now draws pads, bands
    // and its spawn picker from its OWN staged maps: a map that differs from
    // the server's has to be refused there, so the maps are part of the hash.
    const std::string dir = tempDir() + "/maps_hash";
    mkdir(dir.c_str(), 0755);
    std::string mobs, petals;
    CHECK(readText(mobsPath(), mobs));
    CHECK(readText(petalsPath(), petals));
    CHECK(writeText(dir + "/mobs.json", mobs));
    CHECK(writeText(dir + "/petals.json", petals));
    std::remove((dir + "/maps.json").c_str());
    std::remove((dir + "/mob_drops.json").c_str());

    std::string error;
    ContentRegistry plain;
    CHECK(plain.load(dir, error));

    // A manifest and the map it names change the hash; the same bytes again
    // give the same hash; one byte in the map changes it once more.
    const std::string tiny = R"({"type":"map","width":1,"height":1,"tilewidth":256,"tileheight":256,"tilesets":[],"layers":[]})";
    CHECK(writeText(dir + "/maps.json", R"({"maps": [{"file": "tiny.tmj"}]})"));
    CHECK(writeText(dir + "/tiny.tmj", tiny));
    ContentRegistry withMaps;
    CHECK(withMaps.load(dir, error));
    CHECK(withMaps.contentHash() != plain.contentHash());
    CHECK_EQ(withMaps.mobCount(), plain.mobCount());
    ContentRegistry again;
    CHECK(again.load(dir, error));
    CHECK_EQ(again.contentHash(), withMaps.contentHash());

    CHECK(writeText(dir + "/tiny.tmj", tiny + "\n"));
    ContentRegistry edited;
    CHECK(edited.load(dir, error));
    CHECK(edited.contentHash() != withMaps.contentHash());

    // AND THE TILESET THE MAP NAMES. Every collision shape in the game lives in
    // the .tsj, not in the .tmj -- Tiled's Tile Collision Editor writes only
    // that file -- so hashing the map alone let a server and a client hold
    // different GEOMETRY and shake hands, which is exactly what the client's
    // own collision leans on this hash to rule out.
    const std::string shaped =
        R"({"type":"map","width":1,"height":1,"tilewidth":256,"tileheight":256,)"
        R"("tilesets":[{"firstgid":1,"source":"tiny.tsj"}],"layers":[]})";
    const std::string tileset =
        R"({"type":"tileset","name":"tiny","columns":0,"tilecount":1,"tilewidth":256,)"
        R"("tileheight":256,"tiles":[{"id":0,"image":"tiles/a.svg","imagewidth":256,)"
        R"("imageheight":256}]})";
    CHECK(writeText(dir + "/tiny.tmj", shaped));
    CHECK(writeText(dir + "/tiny.tsj", tileset));
    ContentRegistry withTileset;
    CHECK(withTileset.load(dir, error));

    // One shape drawn on that tile -- the whole of what an author does in the
    // Tile Collision Editor -- and nothing else on disk changes.
    const std::string reshaped =
        R"({"type":"tileset","name":"tiny","columns":0,"tilecount":1,"tilewidth":256,)"
        R"("tileheight":256,"tiles":[{"id":0,"image":"tiles/a.svg","imagewidth":256,)"
        R"("imageheight":256,"objectgroup":{"type":"objectgroup","objects":[{"id":1,)"
        R"("x":0,"y":0,"width":256,"height":256,"rotation":0}]}}]})";
    CHECK(writeText(dir + "/tiny.tsj", reshaped));
    ContentRegistry withShapes;
    CHECK(withShapes.load(dir, error));
    CHECK(withShapes.contentHash() != withTileset.contentHash());

    // And the drop table. The server's loot rolls it and the client's gallery
    // prints its odds, so a client staged with a re-weighted table would show
    // drops the server never makes; it is folded in like the maps, and one
    // byte of it is as visible as one byte of a map.
    std::string drops;
    CHECK(readText(testsupport::dataFile("mob_drops.json"), drops));
    CHECK(writeText(dir + "/mob_drops.json", drops));
    ContentRegistry withDrops;
    CHECK(withDrops.load(dir, error));
    CHECK(withDrops.contentHash() != withShapes.contentHash());
    CHECK(writeText(dir + "/mob_drops.json", drops + "\n"));
    ContentRegistry reweighted;
    CHECK(reweighted.load(dir, error));
    CHECK(reweighted.contentHash() != withDrops.contentHash());

    // Both files named explicitly, no directory: nothing to fold, as before.
    ContentRegistry files;
    CHECK(files.loadFiles(dir + "/mobs.json", dir + "/petals.json", error));
    CHECK_EQ(files.contentHash(), plain.contentHash());
    std::remove((dir + "/maps.json").c_str());
    std::remove((dir + "/mob_drops.json").c_str());
    std::remove((dir + "/tiny.tmj").c_str());
    std::remove((dir + "/tiny.tsj").c_str());
}

// Check that a stinger clump splits its slots damage rather than multiplying it.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(a_stinger_clump_splits_its_slots_damage_rather_than_multiplying_it) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "stinger": {"rarityCounts":{"mythic":3,"ultra":5,"apex":7},
          "name": "Stinger", "health": 2, "damage": 100, "size": 1, "cooldown": 10000,
        "count": 1, "clumped": true}
    })JSON"));
    const std::uint16_t stinger = r.petalIndex("stinger");
    // Read the stinger's damage at this rarity.
    // Callback time O(1), space O(1).
    const auto damage = [&](Rarity t) { return r.petalStats(stinger, t).damage; };
    // One stinger to three holds each where it was; three to five spreads the
    // tier's tripling over the two extra.
    CHECK_NEAR(damage(Rarity::Legendary), 8100.0, 1e-9);
    CHECK_NEAR(damage(Rarity::Mythic), 8100.0, 1e-9);
    CHECK_NEAR(damage(Rarity::Ultra), 14580.0, 1e-9);
    // The slot as a whole stays on the plain ladder at every tier.
    for (int i = 0; i < kRarityCount; ++i) {
        const Rarity t = static_cast<Rarity>(i);
        const PetalStats s = r.petalStats(stinger, t);
        CHECK_NEAR(s.damage * s.count, r.petal(stinger).damage * petalStrengthScale(t), 1e-6);
    }
}

// Check that a per piece petal keeps its authored damage and health on every piece.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(a_per_piece_petal_keeps_its_authored_damage_and_health_on_every_piece) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "split": {"name": "Split", "health": 12, "damage": 8, "poison": 0.004,
        "poisonDuration": 1000, "size": 1, "cooldown": 1000, "count": 4,
        "rarityCounts": {"rare": 6}},
      "whole": {"name": "Whole", "health": 12, "damage": 8, "poison": 0.004,
        "poisonDuration": 1000, "size": 1, "cooldown": 1000, "count": 4,
        "rarityCounts": {"rare": 6}, "perPieceStats": true}
    })JSON"));
    const std::uint16_t split = r.petalIndex("split");
    const std::uint16_t whole = r.petalIndex("whole");
    CHECK(!r.petal(split).perPieceStats);
    CHECK(r.petal(whole).perPieceStats);
    for (const Rarity t : {Rarity::Common, Rarity::Rare, Rarity::Mythic}) {
        const PetalStats a = r.petalStats(split, t);
        const PetalStats b = r.petalStats(whole, t);
        CHECK_EQ(a.count, b.count);
        // Without the flag the slot's damage and poison are shared among the
        // pieces; with it every piece carries the whole figure.
        CHECK_NEAR(b.damage, a.damage * a.count, 1e-6);
        CHECK_NEAR(b.poisonPerSecond, a.poisonPerSecond * a.count, 1e-9);
    }
    // Health: the pieces a tier adds no longer share the authored four's.
    const PetalStats commonWhole = r.petalStats(whole, Rarity::Common);
    const PetalStats rareSplit = r.petalStats(split, Rarity::Rare);
    const PetalStats rareWhole = r.petalStats(whole, Rarity::Rare);
    CHECK_EQ(rareWhole.count, 6);
    CHECK_NEAR(rareWhole.health, rareSplit.health * 6.0 / 4.0, 1e-6);
    CHECK(rareWhole.health > commonWhole.health);
}

// Check that only the best copy counts names worn petals and the moon.
// Time O(items + bytes + T), space O(bytes + S).
TEST(only_the_best_copy_counts_names_worn_petals_and_the_moon) {
    // The bar draws every copy but the best as not loaded, so each petal named
    // has to be one with nothing of its own out on the ring: worn, or the moon
    // the ring holds back. One that came to orbit would read as not loaded
    // while it fought; one misspelt would name nothing at all. The entries are
    // written here, worn the way such petals are written: whether the shipped
    // file wears them is the author's to decide.
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "moon": {"mechanics":{"anchorRing":true},"scaling":{"radiusPerTier":30},
          "name": "Moon", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
      "wax": {"name": "Wax", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1},
      "disc": {"scaling":{"collisionResistPerTier":0.09},
          "name": "Disc", "health": null, "damage": 0, "size": 1, "cooldown": 1, "count": 0,
        "equipFlags": "Disc", "noPhysics": true},
      "bandage": {"scaling":{"undeadMs":1500,"undeadGrowth":1.4,"unrevivableMs":30000,"undeadBodyDamageCut":0.75},
          "name": "Bandage", "health": null, "damage": 0, "size": 1, "cooldown": 1,
        "count": 0, "equipFlags": "Bandage", "noPhysics": true},
      "champion_crown": {"mechanics":{"lendBasic":true},
          "name": "Crown", "health": null, "damage": 0, "size": 1, "cooldown": 1,
        "count": 0, "equipFlags": "Crown", "noPhysics": true},
      "cutter": {"mechanics":{"bestCopyOnly":true},
          "name": "Cutter", "health": null, "damage": 0, "size": 4, "cooldown": 1,
        "count": 0, "bodyDamage": 10, "equipFlags": "Cutter", "noPhysics": true},
      "lightning_cutter": {"mechanics":{"wornStrikeIntervalMs":500,"bestCopyOnly":true},
          "name": "Lightning Cutter", "health": null, "damage": 1, "size": 4,
        "cooldown": 1, "count": 0, "bodyDamage": 10, "equipFlags": "Cutter", "noPhysics": true},
      "observer": {"mechanics":{"bestCopyOnly":true},
          "name": "Observer", "health": null, "damage": 0, "size": 1, "cooldown": 1,
        "count": 0, "equipFlags": "Observer", "noPhysics": true},
      "basic": {"name": "Basic", "health": 10, "damage": 10, "size": 1, "cooldown": 2500, "count": 1}
    })JSON"));
    CHECK_EQ(std::string(kMoonPetalId), std::string("moon"));
    CHECK_EQ(std::string(kWaxPetalId), std::string("wax"));
    int named = 0;
    for (std::uint16_t i = 0; i < r.petalCount(); ++i) {
        const PetalConfig& config = r.petal(i);
        if (!petalOnlyBestCopyCounts(config)) continue;
        ++named;
        if (petalAnchorsRing(config)) continue;
        CHECK(config.noPhysics);
        CHECK_EQ(r.petalStats(i, Rarity::Common).count, 0);
    }
    // Every worn one and the moon -- not the wax, whose body orbits like any
    // other, and not a plain petal.
    CHECK_EQ(named, 7);
    CHECK(!petalOnlyBestCopyCounts(r.petal(r.petalIndex("wax"))));
    CHECK(!petalOnlyBestCopyCounts(r.petal(r.petalIndex("basic"))));
}

// Check that the best copy is the highest tier and the leftmost of equals.
// Time O(1), space O(1).
TEST(the_best_copy_is_the_highest_tier_and_the_leftmost_of_equals) {
    std::array<EquippedPetal, kLoadoutActiveSlots> bar{};
    // Look up the entry at these coordinates.
    // Callback time O(1), space O(1).
    const auto at = [&](int i) { return bar[static_cast<std::size_t>(i)]; };
    CHECK_EQ(bestCopySlot(7, at), -1);

    bar[1] = EquippedPetal{7, Rarity::Rare, Rarity::Rare};
    CHECK_EQ(bestCopySlot(7, at), 1);
    bar[3] = EquippedPetal{7, Rarity::Epic, Rarity::Epic};
    bar[5] = EquippedPetal{7, Rarity::Epic, Rarity::Epic};
    // Another petal, however good, is not a copy.
    bar[6] = EquippedPetal{8, Rarity::Mythic, Rarity::Mythic};
    CHECK_EQ(bestCopySlot(7, at), 3);
    CHECK_EQ(bestCopySlot(8, at), 6);

    bar[3] = EquippedPetal{};
    CHECK_EQ(bestCopySlot(7, at), 5);
}

// Check that admin petals boost universal combat and utility effects.
// Time O(items + T), space O(S).
TEST(admin_petals_boost_universal_combat_and_utility_effects) {
    const ContentRegistry& r = shipped().registry;
    for (std::size_t i = 0; i < r.petalCount(); ++i) {
        const PetalStats& u = r.petalStats(i, Rarity::Universal);
        const PetalStats& a = r.petalStats(i, Rarity::Admin);
        // Sparkle is explicitly set to 2^64 rather than boosted.
        const bool sparkle = r.petal(i).id == "sparkle";
        // Admin's strength is pinned (kAdminStrengthBoost over apex) while
        // universal's is 3x apex, so the ratio is theirs, not a flat 25. A
        // petal whose figure is flat -- universal no higher than apex, as a
        // lightning's pool or a yggdrasil's hit -- still takes Admin's 25.
        const PetalStats& apex = r.petalStats(i, Rarity::Apex);
        const double over = kAdminStrengthBoost / kUniversalStrengthBoost;
        const double damageOver = u.damage == apex.damage ? 25.0 : over;
        const double healthOver = u.health == apex.health ? 25.0 : over;
        // Admin splits the same pool over five eggs and Universal over ten.
        const bool egg = isEggPetalId(r.petal(i).id);
        const double pieceScale = egg && !r.petal(i).perPieceStats ? 2.0 : 1.0;
        if (egg) {
            CHECK_EQ(a.count, 5);
            CHECK_EQ(u.count, 10);
        }
        CHECK_NEAR(a.damage, sparkle ? 0x1p64 : u.damage * damageOver * pieceScale,
                   std::max(1.0, u.damage) * 1e-9);
        CHECK_NEAR(a.health, sparkle ? 0x1p64 : u.health * healthOver * pieceScale,
                   std::max(1.0, u.health) * 1e-9);
        CHECK_NEAR(a.heal, u.heal * 10.0, std::max(1.0, u.heal) * 1e-9);
        const ProjectileReflectionSpec& reflection = r.petal(i).projectileReflection;
        const double reloadDivisor = reflection.present ? reflection.reloadDivisorPerRarity : 1.0;
        CHECK_NEAR(a.reloadMillis, u.reloadMillis / reloadDivisor * 0.5, 1e-9);
        CHECK_NEAR(a.healChargeMillis, u.healChargeMillis * 0.5, 1e-9);
        CHECK_NEAR(a.manaChargeMillis, u.manaChargeMillis * 0.5, 1e-9);
        CHECK(std::isfinite(a.damage));
        CHECK(std::isfinite(a.health));
        CHECK(!craftsOutOf(Rarity::Admin));
        CHECK_EQ(oracleCraftCost(Rarity::Admin), 0);
    }
    ContentRegistry fixture;
    CHECK(loadPetals(fixture, R"JSON({
      "lentil": {"scaling":{"adminAttractionWorldFraction":0.2},
        "rarityStats":{
          "petalAttractionRadius":[20,29,38,47,56,64,73,82,91,100],
          "attractionForce":[2000,2889,3778,4667,5556,6444,7333,8222,9111,10000]
        },
          "name": "Lentil", "health": 10, "damage": 10, "size": 1, "cooldown": 1000,
        "count": 1, "attractionForce": 2000, "playerModifiers": {"petalAttractionRadius": 20}}
    })JSON"));
    CHECK_NEAR(fixture.petalStats(fixture.petalIndex("lentil"), Rarity::Admin)
                   .modifiers.petalAttractionRadius,
               kWorldSize * 0.2, 1e-9);
}

// Check that the icosahedron has rarity scaled petal armor.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(icosahedron_has_rarity_scaled_petal_armor) {
    ContentRegistry r;
    CHECK(loadPetals(r, R"JSON({
      "icosahedron": {"name": "Icosahedron", "health": 20, "damage": 19, "size": 2,
        "cooldown": 2500, "count": 1, "petalArmor": 10}
    })JSON"));
    const auto index = r.petalIndex("icosahedron");
    CHECK(index != kInvalidIndex);
    for (int tier = 0; tier < kRarityCount; ++tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        const double expected = 10.0 * petalStatScale(rarity) *
                                (rarity == Rarity::Admin ? 10.0 : 1.0);
        CHECK_NEAR(r.petalStats(index, rarity).petalArmor, expected, 1e-9);
    }
}

// Check that admin golden leaf stacks cannot erase reload times.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(admin_golden_leaf_stacks_cannot_erase_reload_times) {
    ContentRegistry registry;
    CHECK(loadPetals(registry, R"JSON({
      "golden_leaf": {"scaling":{"reloadCutPerTier":0.025},
        "name": "Golden Leaf", "health": 100, "damage": 1, "size": 1.2,
        "cooldown": 200, "count": 1}
    })JSON"));
    const auto leaf = registry.petalIndex("golden_leaf");
    CHECK_NEAR(registry.petalStats(leaf, Rarity::Admin).reloadCut, 0.5, 1e-9);
    // Supply the equipped leaf for the reload calculation.
    // Callback time O(1), space O(1).
    CHECK_NEAR(barReloadCut(registry, [&](int) {
        return EquippedPetal{leaf, Rarity::Admin, Rarity::Admin};
    }), 0.5, 1e-9);
}

// Check that admin secondary effects are stronger without changing ordinary petals.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(admin_secondary_effects_are_stronger_without_changing_ordinary_petals) {
    ContentRegistry registry;
    CHECK(loadPetals(registry, R"JSON({
      "pincer": {"name": "Pincer", "health": 5, "damage": 5, "size": 1, "cooldown": 2500,
        "count": 1, "poison": 0.02, "poisonDuration": 750, "slowFactor": 0.5,
        "slowDuration": 2000},
      "bone": {"name": "Bone", "health": 10, "damage": 14, "size": 1, "cooldown": 1500,
        "count": 1, "petalArmor": 10},
      "icosahedron": {"name": "Icosahedron", "health": 20, "damage": 19, "size": 2,
        "cooldown": 2500, "count": 1, "petalArmor": 10}
    })JSON"));
    const auto pincer = registry.petalIndex("pincer");
    const auto& ordinary = registry.petalStats(pincer, Rarity::Universal);
    const auto& admin = registry.petalStats(pincer, Rarity::Admin);
    CHECK_NEAR(ordinary.slowFactor, 0.5, 1e-9);
    CHECK_NEAR(admin.slowFactor, 0.05, 1e-9);
    CHECK_NEAR(admin.slowDurationMillis, ordinary.slowDurationMillis * 10.0, 1e-9);
    CHECK_NEAR(admin.reloadMillis, ordinary.reloadMillis * 0.5, 1e-9);
    const auto bone = registry.petalIndex("bone");
    CHECK_NEAR(registry.petalStats(bone, Rarity::Apex).petalArmor, 196830.0, 1e-9);
    const auto ico = registry.petalIndex("icosahedron");
    CHECK_NEAR(registry.petalStats(ico, Rarity::Apex).petalArmor, 196830.0, 1e-9);
}

// Check that admin sparkle has two to 64 health damage and armor.
// Time O(T), space O(S) (including loadPetals() and petalIndex()).
TEST(admin_sparkle_has_two_to_64_health_damage_and_armor) {
    ContentRegistry registry;
    CHECK(loadPetals(registry, R"JSON({
      "sparkle": {"scaling":{"adminPower":18446744073709551616},
        "name": "Sparkle", "health": 99999, "damage": 9999999999, "size": 1,
        "cooldown": 500, "count": 1, "equipFlags": "Test1", "isAdminPetal": true}
    })JSON"));
    const auto sparkle = registry.petalIndex("sparkle");
    CHECK(sparkle != kInvalidIndex);
    const auto& stats = registry.petalStats(sparkle, Rarity::Admin);
    CHECK_NEAR(stats.damage, 0x1p64, 0.01);
    CHECK_NEAR(stats.health, 0x1p64, 0.01);
    CHECK_NEAR(stats.petalArmor, 0x1p64, 0.01);
    CHECK_NEAR(registry.petalStats(sparkle, Rarity::Common).damage, 9999999999.0, 0.01);
    CHECK_NEAR(registry.petalStats(sparkle, Rarity::Common).petalArmor, 0.0, 0.01);
}

// Check that Apex is a real step up from Eternal for antennae and the magnet.
// Time O(T), space O(S) (including shippedContent() and petalStats()).
TEST(apex_antennae_see_farther_and_an_apex_magnet_reaches_three_times_eternal) {
    const ContentRegistry& content = testsupport::shippedContent();
    const std::uint16_t antennae = content.petalIndex("antennae");
    const std::uint16_t magnet = content.petalIndex("magnet");
    CHECK(antennae != kNoPetal && magnet != kNoPetal);
    if (antennae == kNoPetal || magnet == kNoPetal) return;
    // A lower zoom sees farther.
    CHECK(petalCameraZoom(content, antennae, Rarity::Apex) <
          petalCameraZoom(content, antennae, Rarity::Eternal));
    const double eternal = content.petalStats(magnet, Rarity::Eternal).modifiers.magnetism;
    const double apex = content.petalStats(magnet, Rarity::Apex).modifiers.magnetism;
    CHECK(eternal > content.petalStats(magnet, Rarity::Super).modifiers.magnetism);
    CHECK_NEAR(apex, eternal * 3.0, 1e-6);
}
