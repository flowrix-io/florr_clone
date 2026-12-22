// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "test.h"

#include "server/systems/loot.h"
#include "test_data.h"

#include <algorithm>
#include <string>

using namespace flix;

namespace {

const char* const kComputerMobs[] = {"javascript", "c++",   "dust",   "glitch",
                                     "glitch_flower", "cube", "server", "c--"};

// Load the shipped drops.
// Time O(T), space O(S) (including load() and shippedContent()).
DropTables shippedDrops() {
    DropTables tables;
    std::string error;
    CHECK(tables.load(testsupport::shippedContent(), testsupport::dataFile("mob_drops.json"),
                      error));
    return tables;
}

} // namespace

// Check that fragments split the slot at rare and eternal.
// Time O(T), space O(S) (including shippedContent() and petalIndex()).
TEST(fragments_split_the_slot_at_rare_and_eternal) {
    const auto& data = testsupport::shippedContent();
    const std::uint16_t fragment = data.petalIndex("fragment");
    if (fragment == kInvalidIndex) { CHECK(false); return; }
    for (int i = 0; i <= rarityIndex(Rarity::Universal); ++i) {
        const auto tier = static_cast<Rarity>(i);
        const int count = tier < Rarity::Rare ? 1 : tier < Rarity::Eternal ? 2 : 3;
        const PetalStats& stats = data.petalStats(fragment, tier);
        CHECK_EQ(stats.count, count);
        // The slot's damage and the pieces' health are the ladder's figure,
        // split among the copies (florr's 364.5 a piece at ultra).
        const double ladder = petalStrengthScale(tier);
        CHECK_NEAR(stats.damage * count, ladder, 1e-6 * ladder);
        CHECK_NEAR(stats.health * count, ladder, 1e-6 * ladder);
    }
}

// Check that the universal mjolnir uses current dev balance and remains unique.
// Time O(bytes + items + T), space O(bytes + S).
TEST(the_universal_mjolnir_uses_current_dev_balance_and_remains_unique) {
    const auto& data = testsupport::shippedContent();
    const std::uint16_t mjolnir = data.petalIndex("mjolnir");
    if (mjolnir == kInvalidIndex) { CHECK(false); return; }
    const PetalConfig& config = data.petal(mjolnir);
    CHECK_EQ(config.name, std::string("Mj\xC3\xB6lnir"));
    const PetalStats& stats = data.petalStats(mjolnir, Rarity::Universal);
    // Current dev balance: approximately 15M damage, 10M health, 17.5s reload.
    CHECK_NEAR(stats.damage, 254.03 * petalStrengthScale(Rarity::Universal), 1e-3);
    CHECK_NEAR(stats.health, 169.35 * petalStrengthScale(Rarity::Universal), 1e-3);
    CHECK_NEAR(stats.reloadMillis, 17500.0, 1e-9);
    // It spins with the ring like any other petal (user, 2026-12-16).
    CHECK(!config.faceOutward);
    // Twice the body of a size-1 petal, so twice the hitbox, drawn at that
    // size; its card holds it at 1.44 of a size-1 icon (2 x 0.72).
    CHECK_NEAR(config.worldScale, 1.0, 1e-12);
    CHECK_NEAR(config.iconScale, 0.72, 1e-12);
    CHECK_NEAR(config.size, 2.0, 1e-12);
    // No shop, no `random` row, no lower tier to drop at.
    CHECK(petalHasOwnSource(config));
    CHECK(config.minRarity == Rarity::Universal);
    CHECK(!config.tradable);
    const DropTables drops = shippedDrops();
    const auto& random = drops.droppablePetals();
    CHECK(std::find(random.begin(), random.end(), mjolnir) == random.end());
}

// Check that every computer mob but the sun rolls a bonus fragment beside its own loot.
// Time O(drops + bytes + T), space O(bytes + S).
TEST(every_computer_mob_but_the_sun_rolls_a_bonus_fragment_beside_its_own_loot) {
    const auto& data = testsupport::shippedContent();
    const std::uint16_t fragment = data.petalIndex("fragment");
    if (fragment == kInvalidIndex) { CHECK(false); return; }
    const DropTables drops = shippedDrops();
    for (const char* id : kComputerMobs) {
        const std::uint16_t mob = data.mobIndex(id);
        if (mob == kInvalidIndex) { CHECK(false); continue; }
        const auto& bonus = drops.bonusForMob(mob);
        CHECK_EQ(bonus.size(), std::size_t(1));
        if (bonus.empty()) continue;
        CHECK_EQ(bonus.front().petalIndex, fragment);
        CHECK(bonus.front().bonus);
        // Not in the table itself: it takes no row's place in the featured draw.
        for (const auto& row : drops.guaranteedForMob(mob)) CHECK(row.petalIndex != fragment);
        for (const auto& row : drops.forMob(mob)) CHECK(row.petalIndex != fragment);
    }
    const std::uint16_t sun = data.mobIndex("sun");
    CHECK(sun != kInvalidIndex);
    CHECK(drops.bonusForMob(sun).empty());
}

// Check that an ultra computer mob drops an ultra fragment about three kills in ten.
// Time O(T), space O(S) (including shippedContent() and shippedDrops()).
TEST(an_ultra_computer_mob_drops_an_ultra_fragment_about_three_kills_in_ten) {
    const auto& data = testsupport::shippedContent();
    const DropTables drops = shippedDrops();
    const std::uint16_t mob = data.mobIndex("server");
    if (mob == kInvalidIndex || drops.bonusForMob(mob).empty()) { CHECK(false); return; }
    const DropTables::Entry& row = drops.bonusForMob(mob).front();
    // The same steps the kill takes: the row's own chance, then the featured
    // drop's grading against an ultra mob.
    Rng rng(20261206u);
    constexpr int kKills = 200000;
    int ultra = 0;
    for (int i = 0; i < kKills; ++i) {
        if (!rng.chance(row.probability)) continue;
        const Rarity base =
            LootSystem::scaleDropRarity(clampRarity(row.rarityOffset), Rarity::Ultra, rng);
        if (LootSystem::finishDropRarity(base, Rarity::Ultra, rng) == Rarity::Ultra) ++ultra;
    }
    const double rate = static_cast<double>(ultra) / kKills;
    CHECK(rate > 0.27 && rate < 0.33);
}
