#include "test.h"

#include "server/systems/loot.h"
#include "test_data.h"

#include <algorithm>
#include <string>

using namespace flix;

namespace {

const char* const kComputerMobs[] = {"javascript", "c++",   "dust",   "glitch",
                                     "glitch_flower", "cube", "server", "c--"};

DropTables shippedDrops() {
    DropTables tables;
    std::string error;
    CHECK(tables.load(testsupport::shippedContent(), testsupport::dataFile("mob_drops.json"),
                      error));
    return tables;
}

} // namespace

TEST(a_fragment_fields_one_two_or_three_copies_by_tier_as_florrs_does) {
    const auto& data = testsupport::shippedContent();
    const std::uint16_t fragment = data.petalIndex("fragment");
    if (fragment == kInvalidIndex) { CHECK(false); return; }
    // florr's fragment: 1 damage and 1 health at common on the 3x ladder, one
    // piece to mythic, two at ultra, three from super.
    const std::pair<Rarity, int> expected[] = {
        {Rarity::Common, 1},   {Rarity::Uncommon, 1}, {Rarity::Rare, 1},  {Rarity::Epic, 1},
        {Rarity::Legendary, 1}, {Rarity::Mythic, 1},  {Rarity::Ultra, 2}, {Rarity::Super, 3},
        {Rarity::Eternal, 3},  {Rarity::Apex, 3},     {Rarity::Universal, 3},
    };
    for (const auto& [tier, count] : expected) {
        const PetalStats& stats = data.petalStats(fragment, tier);
        CHECK_EQ(stats.count, count);
        // The slot's damage and the pieces' health are the ladder's figure,
        // split among the copies (florr's 364.5 a piece at ultra).
        const double ladder = petalStrengthScale(tier);
        CHECK_NEAR(stats.damage * count, ladder, 1e-6 * ladder);
        CHECK_NEAR(stats.health * count, ladder, 1e-6 * ladder);
    }
}

TEST(the_universal_mjolnir_is_florrs_unique_one_two_tiers_up) {
    const auto& data = testsupport::shippedContent();
    const std::uint16_t mjolnir = data.petalIndex("mjolnir");
    if (mjolnir == kInvalidIndex) { CHECK(false); return; }
    const PetalConfig& config = data.petal(mjolnir);
    CHECK_EQ(config.name, std::string("Mj\xC3\xB6lnir"));
    const PetalStats& stats = data.petalStats(mjolnir, Rarity::Universal);
    // florr's unique Mjolnir, 328050 damage and health, is our eternal tier:
    // 50 at common, so universal is 50 x 3^10 (about 2.95 million).
    CHECK_NEAR(stats.damage, 50.0 * petalStrengthScale(Rarity::Universal), 1e-3);
    CHECK_NEAR(stats.health, 50.0 * petalStrengthScale(Rarity::Universal), 1e-3);
    CHECK_NEAR(50.0 * petalStrengthScale(Rarity::Eternal), 328050.0, 1e-6);
    CHECK_NEAR(stats.reloadMillis, 8000.0, 1e-9);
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
