// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"
#include "fixture_content.h"
#include "render_rig.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

#include "client/render/sprites.h"
#include "client/ui/draw.h"
#include "client/ui/item_tile.h"
#include "client/ui/menu_widgets.h"
#include "client/ui/petal_hover.h"
#include "server/systems/loot.h"
#include "shared/game/hel.h"

using namespace flix;

namespace {

// Get the gated content.
// Time O(T), space O(S) (including loadFixtureContent() and tempDir()).
ContentRegistry gatedContent() {
    ContentRegistry registry;
    std::string error;
    CHECK(test::loadFixtureContent(registry, testsupport::tempDir("hel_loot_content"), R"({
        "gambler": {"name":"Gambler","health":100,"damage":10,"size":1,"speed":0.5,"noEggDrop":true}
    })", R"({
        "basic": {"name":"Basic","damage":5,"health":5,"size":1,"cooldown":1000,"count":1},
        "card": {"name":"Card","damage":5,"health":5,"size":1,
                 "cooldown":1000,"count":1,"minRarity":"rare"},
        "corruption": {"name":"Corruption","damage":0,"health":10,"size":1,
                       "cooldown":1000,"count":1,"minRarity":"super","ownSource":true}
    })", error));
    return registry;
}

// Write the table.
// Time O(bytes), space O(bytes).
std::string writeTable(const std::string& directory, const std::string& row) {
    const std::string path = directory + "/mob_drops.json";
    CHECK(testsupport::writeText(path, "{\"gambler\":{\"drops\":[" + row + "]}}"));
    return path;
}

// Get the looter.
// Time O(1), space O(1).
Entity looter(World& world) {
    const Entity player = world.create();
    world.add<PlayerTag>(player);
    world.add<Transform>(player, Transform{{35000, 30000}, 0});
    world.add<Body>(player, Body{kPlayerBaseRadius, 1});
    world.add<Health>(player, Health{100, 100});
    world.add<PlayerModifiers>(player);
    return player;
}

// Get the dead gambler.
// Time O(bytes), space O(bytes).
Entity deadGambler(World& world, const ContentRegistry& registry, Rarity rarity, Entity player) {
    const Entity corpse = world.create();
    world.add<MobTag>(corpse);
    world.add<Transform>(corpse, Transform{{30000, 30000}, 0});
    MobType type;
    type.configIndex = registry.mobIndex("gambler");
    type.rarity = rarity;
    world.add<MobType>(corpse, type);
    Bounty bounty;
    bounty.credit(player, 100);
    world.add<Bounty>(corpse, std::move(bounty));
    world.add<Dead>(corpse, Dead{player});
    return corpse;
}

// Get the produced drops.
// Time O(entities), space O(1).
std::vector<DropItem> producedDrops(World& world, std::uint16_t petal) {
    std::vector<DropItem> result;
    Query<DropTag, DropItem> query{world};
    // Collect matching drops.
    // Callback time O(1), space O(1) (amortized).
    query.each([&](Entity, DropTag&, DropItem& item) {
        if (item.configIndex == petal) result.push_back(item);
    });
    return result;
}

// Load the shipped.
// Time O(T), space O(S) (including loadContent() and dataDir()).
bool loadShipped() {
    std::string error;
    return loadContent(testsupport::dataDir(), error);
}

} // namespace

// Check that Hel corruption bonus rewards only super and higher at the killed mobs tier capped at
// eternal.
// Time O(drops + T), space O(S).
TEST(hel_corruption_bonus_rewards_only_super_and_higher_at_the_killed_mobs_tier_capped_at_eternal) {
    const ContentRegistry registry = gatedContent();
    CHECK(registry.loaded());
    const std::string path = writeTable(testsupport::tempDir("hel_gated_drops"), R"({
        "type":"petal","itemType":"corruption","rarity":"common","probability":1,
        "bonus":true,"minMobRarity":"super","sameTier":true
    })");
    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        World world;
        CommandBuffer commands{world};
        SpatialGrid grid;
        EventQueue events;
        Rng rng(70 + tier);
        LootSystem loot;
        std::string error;
        CHECK(loot.loadTables(registry, path, error));
        const Entity player = looter(world);
        const Rarity rarity = clampRarity(tier);
        const Entity corpse = deadGambler(world, registry, rarity, player);
        loot.run(world, grid, registry, rng, 0, net::kTickSeconds, commands, events);
        commands.flush();
        const auto drops = producedDrops(world, registry.petalIndex("corruption"));
        const std::size_t expected = tier < rarityIndex(Rarity::Super) ? 0 :
                                     rarity == Rarity::Apex ? 10 : 1;
        CHECK_EQ(drops.size(), expected);
        // The killed mob's own tier, but never past eternal: an apex's ten
        // copies are eternals, not apex items -- nothing drops at apex.
        for (const auto& item : drops) {
            CHECK_EQ(item.rarity, rarity == Rarity::Apex ? Rarity::Eternal : rarity);
            CHECK_EQ(item.eligible.size(), std::size_t{1});
            CHECK_EQ(item.eligible.front().body, player);
        }
        CHECK(world.has<LootAwarded>(corpse));
        // Leaving a corpse around must not turn one allowed reward into
        // repeat copies when the next tick visits it.
        loot.run(world, grid, registry, rng, 40, net::kTickSeconds, commands, events);
        commands.flush();
        CHECK_EQ(producedDrops(world, registry.petalIndex("corruption")).size(), expected);
    }
}

// Check that Hel corruption fixed bonus pays one eternal copy at either eligible mob tier.
// Time O(drops + T), space O(S).
TEST(hel_corruption_fixed_bonus_pays_one_eternal_copy_at_either_eligible_mob_tier) {
    const ContentRegistry registry = gatedContent();
    const std::string path = writeTable(testsupport::tempDir("hel_fixed_drops"), R"({
        "type":"petal","itemType":"corruption","rarity":"eternal","probability":1,
        "bonus":true,"minMobRarity":"eternal","maxMobRarity":"eternal","fixedRarity":true
    },{
        "type":"petal","itemType":"corruption","rarity":"eternal","probability":1,
        "bonus":true,"minMobRarity":"apex","maxMobRarity":"apex","fixedRarity":true
    })");
    for (const Rarity tier : {Rarity::Super, Rarity::Eternal, Rarity::Apex}) {
        World world;
        CommandBuffer commands{world};
        SpatialGrid grid;
        EventQueue events;
        Rng rng(70);
        LootSystem loot;
        std::string error;
        CHECK(loot.loadTables(registry, path, error));
        deadGambler(world, registry, tier, looter(world));
        loot.run(world, grid, registry, rng, 0, net::kTickSeconds, commands, events);
        commands.flush();
        const auto drops = producedDrops(world, registry.petalIndex("corruption"));
        CHECK_EQ(drops.size(), tier == Rarity::Super ? std::size_t{0} : std::size_t{1});
        for (const auto& drop : drops) CHECK_EQ(drop.rarity, Rarity::Eternal);
    }
}

// Check that Hel drop rarity options reject malformed rows without replacing a valid table.
// Time O(bytes + T), space O(bytes + S).
TEST(hel_drop_rarity_options_reject_malformed_rows_without_replacing_a_valid_table) {
    const ContentRegistry registry = gatedContent();
    const std::string directory = testsupport::tempDir("hel_bonus_validation");
    const std::string prefix = R"("type":"petal","itemType":"basic","rarity":"common","probability":1,)";
    DropTables tables;
    std::string error;
    CHECK(tables.load(registry, writeTable(directory, "{" + prefix + "\"bonus\":true}"), error));
    const auto mob = registry.mobIndex("gambler");
    for (const char* options : {
            R"("bonus":false,"sameTier":true)",
            R"("sameTier":false)",
            R"("minMobRarity":2)",
            R"("minMobRarity":"universal")",
            R"("bonus":true,"sameTier":"yes")",
            R"("bonus":true,"sameTier":1)",
            R"("bonus":true,"sameTier":null)",
            R"("bonus":true,"minMobRarity":7)",
            R"("bonus":true,"minMobRarity":null)",
            R"("bonus":true,"minMobRarity":"not-a-tier")",
            R"("bonus":true,"minMobRarity":"universal")",
            R"("bonus":true,"minMobRarity":"admin")"}) {
        CHECK(!tables.load(registry, writeTable(directory, "{" + prefix + options + "}"), error));
        CHECK(!error.empty());
        const auto& previous = tables.bonusForMob(mob);
        CHECK_EQ(previous.size(), std::size_t{1});
        if (!previous.empty()) {
            CHECK_EQ(previous.front().petalIndex, registry.petalIndex("basic"));
            CHECK_EQ(previous.front().minMobRarity, Rarity::Common);
            CHECK(!previous.front().sameTier);
        }
    }
    CHECK(tables.load(registry, writeTable(directory, "{" + prefix +
        R"("bonus":true,"minMobRarity":"rare","sameTier":false})"), error));
    CHECK(tables.load(registry, writeTable(directory, "{" + prefix +
        R"("minMobRarity":"rare"})"), error));
    CHECK(tables.guaranteedForMob(mob, Rarity::Uncommon).empty());
    CHECK_EQ(tables.guaranteedForMob(mob, Rarity::Rare).size(), std::size_t{1});
}

// Check that Hel ordinary drop gates are applied before any reward is rolled.
// Time O(T), space O(S) (including gatedContent() and writeTable()).
TEST(hel_ordinary_drop_gates_are_applied_before_any_reward_is_rolled) {
    const ContentRegistry registry = gatedContent();
    // A high authored item tier is deliberate: without the mob gate a low
    // tier kill could produce this row, even though the row is not a bonus.
    const auto path = writeTable(testsupport::tempDir("hel_ordinary_gates"), R"({
        "type":"petal","itemType":"basic","rarity":"rare","probability":1,
        "minMobRarity":"rare"
    })");
    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        World world;
        CommandBuffer commands{world};
        SpatialGrid grid;
        EventQueue events;
        Rng rng(120 + tier);
        LootSystem loot;
        std::string error;
        CHECK(loot.loadTables(registry, path, error));
        const auto rarity = clampRarity(tier);
        deadGambler(world, registry, rarity, looter(world));
        loot.run(world, grid, registry, rng, 0, net::kTickSeconds, commands, events);
        commands.flush();
        const auto drops = producedDrops(world, registry.petalIndex("basic"));
        CHECK_EQ(drops.size(), tier < rarityIndex(Rarity::Rare) ? std::size_t{0} :
                             rarity == Rarity::Apex ? std::size_t{10} : std::size_t{1});
    }
}

// Check that Hel locked duplicate rows do not change a lower tiers merged drop weight.
// Time O(items + T), space O(S).
TEST(hel_locked_duplicate_rows_do_not_change_a_lower_tiers_merged_drop_weight) {
    const auto registry = gatedContent();
    const auto directory = testsupport::tempDir("hel_ordinary_merge_gate");
    const auto path = writeTable(directory, R"({
        "type":"petal","itemType":"basic","rarity":"common","probability":0.2
    },{
        "type":"petal","itemType":"basic","rarity":"rare","probability":0.5,
        "minMobRarity":"rare"
    },{
        "type":"petal","itemType":"card","rarity":"common","probability":0.8,
        "minMobRarity":"rare"
    })");
    DropTables tables;
    std::string error;
    CHECK(tables.load(registry, path, error));
    const auto gambler = registry.mobIndex("gambler");
    const auto& lower = tables.guaranteedForMob(gambler, Rarity::Uncommon);
    CHECK_EQ(lower.size(), std::size_t{1});
    if (lower.size() == 1) {
        CHECK_EQ(lower[0].petalIndex, registry.petalIndex("basic"));
        CHECK_NEAR(lower[0].probability, .2, 1e-12);
        CHECK_EQ(lower[0].rarityOffset, rarityIndex(Rarity::Common));
    }
    const auto& upper = tables.guaranteedForMob(gambler, Rarity::Rare);
    CHECK_EQ(upper.size(), std::size_t{2});
    for (const auto& row : upper) if (row.petalIndex == registry.petalIndex("basic")) {
        CHECK_NEAR(row.probability, .6, 1e-12);
        CHECK_EQ(row.rarityOffset, rarityIndex(Rarity::Rare));
    }
}

// Check that Hel card rewards never create a common or uncommon card.
// Time O(drops + T), space O(S).
TEST(hel_card_rewards_never_create_a_common_or_uncommon_card) {
    const auto registry = gatedContent();
    const auto path = writeTable(testsupport::tempDir("hel_card_rewards"), R"({
        "type":"petal","itemType":"card","rarity":"common","probability":1,
        "minMobRarity":"rare"
    })");
    const auto card = registry.petalIndex("card");
    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        World world;
        CommandBuffer commands{world};
        SpatialGrid grid;
        EventQueue events;
        Rng rng(91000 + tier);
        LootSystem loot;
        std::string error;
        CHECK(loot.loadTables(registry, path, error));
        const auto player = looter(world);
        // Fixed-seed real deaths exercise both the graded and discarded
        // outcomes. The minimum never upgrades an otherwise invalid reward.
        for (int kill = 0; kill < 128; ++kill) {
            const auto corpse = deadGambler(world, registry, clampRarity(tier), player);
            loot.run(world, grid, registry, rng, 0, net::kTickSeconds, commands, events);
            commands.flush();
            world.destroy(corpse);
        }
        const auto drops = producedDrops(world, card);
        CHECK_EQ(drops.empty(), tier < rarityIndex(Rarity::Rare));
        for (const auto& drop : drops)
            CHECK(rarityIndex(drop.rarity) >= rarityIndex(Rarity::Rare));
    }
}

// Check that Hel requested mobs expose their full new drop sets and rarity gates.
// Time O(n^2 log n + T), space O(bytes + items + S).
TEST(hel_requested_mobs_expose_their_full_new_drop_sets_and_rarity_gates) {
    const auto& registry = testsupport::shippedContent();
    DropTables tables;
    std::string error;
    CHECK(tables.load(registry, testsupport::dataFile("mob_drops.json"), error));
    const std::pair<const char*, std::set<std::string>> expected[] = {
        {"hel_wasp", {"missile"}},
        {"hel_centipede", {"domino"}},
        {"hel_centipede_body", {"domino"}},
        {"hel_spider", {"card", "web", "third_eye", "dark_mark"}},
        {"gambler", {"chip", "dice", "domino", "card"}}
    };
    for (const auto& [id, items] : expected) {
        std::set<std::string> actual;
        for (const auto& row : tables.forMob(registry.mobIndex(id))) {
            CHECK(row.petalIndex != kInvalidIndex);
            if (row.petalIndex == kInvalidIndex) continue;
            const auto& petal = registry.petal(row.petalIndex);
            // The engine adds eggs for summonable mobs outside the authored
            // drop list; they retain the normal Flowrix rule.
            if (petal.id == std::string(id) + "_egg") continue;
            actual.insert(petal.id);
            if (petal.id == "card") CHECK_EQ(row.minMobRarity, Rarity::Rare);
        }
        CHECK(actual == items);
    }
    const auto card = registry.petalIndex("card");
    CHECK(card != kInvalidIndex);
    if (card != kInvalidIndex) CHECK_EQ(registry.petal(card).minRarity, Rarity::Rare);
    const auto eye = registry.petalIndex("magic_third_eye");
    CHECK(eye != kInvalidIndex);
    if (eye != kInvalidIndex) CHECK_EQ(registry.petal(eye).minRarity, Rarity::Mythic);
    for (const char* id : {"hel_spider", "gambler"})
        for (const auto& row : tables.guaranteedForMob(registry.mobIndex(id), Rarity::Uncommon))
            CHECK(row.petalIndex != card);
}

// Check that Hel magic eye conversion keeps third eye when the orb cannot reach mythic.
// Time O(rewards + T), space O(S).
TEST(hel_magic_eye_conversion_keeps_third_eye_when_the_orb_cannot_reach_mythic) {
    const auto& registry = testsupport::shippedContent();
    const auto eye = registry.petalIndex("magic_third_eye");
    const auto third = registry.petalIndex("third_eye");
    const auto orb = registry.petalIndex("magic_orb");
    const auto path = writeTable(testsupport::tempDir("hel_orb_minimum"), R"({
        "type":"petal","itemType":"third_eye","rarity":"mythic","probability":1
    })");
    for (Rarity orbTier : {Rarity::Legendary, Rarity::Mythic}) {
        World world;
        CommandBuffer commands{world};
        SpatialGrid grid;
        EventQueue events;
        Rng rng(1936);
        LootSystem loot;
        std::string error;
        CHECK(loot.loadTables(registry, path, error));
        const auto player = looter(world);
        Loadout loadout;
        loadout.slots[0].configIndex = orb;
        loadout.slots[0].rarity = orbTier;
        world.add<Loadout>(player, loadout);
        deadGambler(world, registry, Rarity::Super, player);
        loot.run(world, grid, registry, rng, 0, net::kTickSeconds, commands, events);
        commands.flush();
        CHECK_EQ(producedDrops(world, orbTier == Rarity::Mythic ? third : eye).size(), std::size_t{0});
        const auto rewards = producedDrops(world, orbTier == Rarity::Mythic ? eye : third);
        CHECK_EQ(rewards.size(), std::size_t{1});
        for (const auto& drop : rewards) {
            CHECK(rarityIndex(drop.rarity) >= rarityIndex(Rarity::Mythic));
            if (orbTier == Rarity::Mythic) CHECK_EQ(drop.rarity, Rarity::Mythic);
        }
    }
}

// Check that a Hel mythic orb preserves a third eye drop that rolled below magic eyes floor.
// Time O(items + T), space O(S).
TEST(hel_a_mythic_orb_preserves_a_third_eye_drop_that_rolled_below_magic_eyes_floor) {
    const auto& registry = testsupport::shippedContent();
    const auto third = registry.petalIndex("third_eye");
    const auto eye = registry.petalIndex("magic_third_eye");
    const auto path = writeTable(testsupport::tempDir("hel_orb_drop_floor"), R"({
        "type":"petal","itemType":"third_eye","rarity":"legendary","probability":1
    })");
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    EventQueue events;
    Rng rng(77331);
    LootSystem loot;
    std::string error;
    CHECK(loot.loadTables(registry, path, error));
    const auto player = looter(world);
    Loadout loadout;
    loadout.slots[0].configIndex = registry.petalIndex("magic_orb");
    loadout.slots[0].rarity = Rarity::Mythic;
    world.add<Loadout>(player, loadout);
    for (int kill = 0; kill < 128; ++kill) {
        const auto corpse = deadGambler(world, registry, Rarity::Uncommon, player);
        loot.run(world, grid, registry, rng, 0, net::kTickSeconds, commands, events);
        commands.flush(); world.destroy(corpse);
    }
    const auto ordinary = producedDrops(world, third);
    const auto magic = producedDrops(world, eye);
    CHECK(!ordinary.empty()); CHECK(!magic.empty());
    for (const auto& drop : ordinary) CHECK_EQ(drop.rarity, Rarity::Legendary);
    for (const auto& drop : magic) CHECK_EQ(drop.rarity, Rarity::Mythic);
}

// Check that Hel legacy bonus rows still drop without a minimum or same tier setting.
// Time O(T), space O(S) (including gatedContent() and writeTable()).
TEST(hel_legacy_bonus_rows_still_drop_without_a_minimum_or_same_tier_setting) {
    const ContentRegistry registry = gatedContent();
    const std::string path = writeTable(testsupport::tempDir("hel_legacy_bonus"), R"({
        "type":"petal","itemType":"basic","rarity":"common","probability":1,"bonus":true
    })");
    World world;
    CommandBuffer commands{world};
    SpatialGrid grid;
    EventQueue events;
    Rng rng(17);
    LootSystem loot;
    std::string error;
    CHECK(loot.loadTables(registry, path, error));
    const auto& entries = loot.dropTables().bonusForMob(registry.mobIndex("gambler"));
    CHECK_EQ(entries.size(), std::size_t{1});
    if (entries.empty()) return;
    CHECK_EQ(entries.front().minMobRarity, Rarity::Common);
    CHECK(!entries.front().sameTier);
    deadGambler(world, registry, Rarity::Common, looter(world));
    loot.run(world, grid, registry, rng, 0, net::kTickSeconds, commands, events);
    commands.flush();
    CHECK_EQ(producedDrops(world, registry.petalIndex("basic")).size(), std::size_t{1});
}

// Check that Hel shipped corruption has distinct eternal gambler drop rates.
// Time O(items + petals + T), space O(S).
TEST(hel_shipped_corruption_has_distinct_eternal_gambler_drop_rates) {
    const auto& registry = testsupport::shippedContent();
    CHECK(registry.loaded());
    const auto corruption = registry.petalIndex("corruption");
    CHECK(corruption != kInvalidIndex);
    if (corruption == kInvalidIndex) return;
    const auto& petal = registry.petal(corruption);
    for (int tier = 0; tier < kRarityCount; ++tier)
        CHECK_EQ(petalComesAt(petal, clampRarity(tier)), tier >= rarityIndex(Rarity::Eternal));
    CHECK(petalHasOwnSource(petal));
    DropTables tables;
    std::string error;
    CHECK(tables.load(registry, testsupport::dataFile("mob_drops.json"), error));
    CHECK(std::find(tables.droppablePetals().begin(), tables.droppablePetals().end(), corruption) ==
          tables.droppablePetals().end());
    const auto gambler = registry.mobIndex("gambler");
    CHECK(gambler != kInvalidIndex);
    int fixedEternalRows = 0;
    int apexRows = 0;
    for (const auto& row : tables.bonusForMob(gambler)) if (row.petalIndex == corruption) {
        CHECK(row.bonus);
        if (row.fixedRarity) {
            ++fixedEternalRows;
            CHECK_EQ(row.rarityOffset, rarityIndex(Rarity::Eternal));
            CHECK_EQ(row.maxMobRarity, row.minMobRarity);
            CHECK_NEAR(row.probability, row.minMobRarity == Rarity::Eternal ? 0.01 : 0.35, 1e-10);
        } else {
            ++apexRows;
            CHECK(row.sameTier);
            CHECK_EQ(row.minMobRarity, Rarity::Apex);
            CHECK_NEAR(row.probability, 0.20, 1e-10);
        }
    }
    CHECK_EQ(fixedEternalRows, 2);
    CHECK_EQ(apexRows, 1);
    for (const auto& row : tables.guaranteedForMob(gambler)) CHECK(row.petalIndex != corruption);
}

// Check that Hel petal tooltips distinguish single use corruption and dark mark charge time.
// Time O(bytes + T), space O(bytes + S).
TEST(hel_petal_tooltips_distinguish_single_use_corruption_and_dark_mark_charge_time) {
    CHECK(loadShipped());
    const auto corruption = content().petalIndex("corruption");
    const auto mark = content().petalIndex("dark_mark");
    CHECK(corruption != kInvalidIndex && mark != kInvalidIndex);
    if (corruption == kInvalidIndex || mark == kInvalidIndex) return;
    for (int tier = rarityIndex(Rarity::Eternal); tier < kRarityCount; ++tier) {
        const auto lines = ui::petalTooltip(corruption, clampRarity(tier), SkillSet{}, 1, 100);
        CHECK(!lines.empty());
        if (lines.empty()) continue;
        CHECK_EQ(lines.front().badges.size(), std::size_t{1});
        if (!lines.front().badges.empty()) {
            CHECK_EQ(lines.front().badges.front().text,
                     tier == rarityIndex(Rarity::Eternal) ? std::string("1 use") : std::string("Reusable"));
        }
    }
    // Get the badge.
    // Callback time O(bytes), space O(bytes).
    const auto badge = [mark](Rarity rarity) {
        const auto lines = ui::petalTooltip(mark, rarity, SkillSet{}, 1, 100);
        return lines.empty() || lines.front().badges.empty() ? std::string{} : lines.front().badges.back().text;
    };
    CHECK_EQ(badge(Rarity::Ultra), "1.0s + 10.0s");
    CHECK_EQ(badge(Rarity::Super), "1.0s + 4.0s");
    CHECK_EQ(badge(Rarity::Eternal), "1.0s + 2.0s");
    CHECK_EQ(badge(Rarity::Apex), "1.0s + 2.0s");
}

// Check that Hel petal icons and actual tooltips render for visual review.
// Time O(sprites * bytes + T), space O(bytes + S).
TEST(hel_petal_icons_and_actual_tooltips_render_for_visual_review) {
    CHECK(loadShipped()); CHECK(testsupport::fontsReady());
    SpriteCache sprites;
    CHECK(sprites.build(content(), testsupport::dataDir()));
    for (const auto& warning : sprites.warnings()) {
        CHECK(warning.find("petal dark_mark:") == std::string::npos);
        CHECK(warning.find("petal corruption:") == std::string::npos);
    }
    const std::array<const char*, 4> ids = {"dark_mark", "corruption", "corruption", "corruption"};
    const std::array<Rarity, 4> tiers = {Rarity::Super, Rarity::Super, Rarity::Eternal, Rarity::Apex};
    Canvas sheet = Canvas::createVirtual(1280, 520);
    ui::setFill(sheet, 0x232632u); sheet.fillRect(0, 0, 1280, 520);
    std::vector<std::uint8_t> markPixels, corruptionPixels;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto index = content().petalIndex(ids[i]);
        CHECK(index != kInvalidIndex);
        if (index == kInvalidIndex) continue;
        Canvas icon = Canvas::createVirtual(128, 128);
        ui::setFill(icon, 0x232632u); icon.fillRect(0, 0, 128, 128);
        const auto blank = icon.getImageData(0, 0, 128, 128);
        sprites.drawPetal(icon, index, tiers[i], 64, 64, 100, 0, 0);
        const auto pixels = icon.getImageData(0, 0, 128, 128);
        CHECK(testsupport::differingPixels(blank, pixels) > 600);
        if (i == 0) markPixels = pixels;
        if (i == 1) corruptionPixels = pixels;
        ui::ItemTile tile; tile.petalIndex = index; tile.rarity = tiers[i];
        ui::drawItemTile(sheet, sprites, {i * 320.0 + 106, 20, 108, 108}, tile);
        const auto lines = ui::petalTooltip(index, tiers[i], SkillSet{}, 1, 100);
        const auto bounds = ui::measureTooltip(lines);
        CHECK(bounds.x < 310); CHECK(bounds.y < 350);
        ui::paintTooltip(sheet, i * 320.0 + (320 - bounds.x) * .5, 150, lines);
    }
    CHECK(testsupport::differingPixels(markPixels, corruptionPixels) > 1200);
    if (const char* output = std::getenv("FLIX_HEL_VISUAL_DIR"))
        sheet.savePPM(std::string(output) + "/hel-petal-cards.ppm");
}

// Check that Hel gambling and magic eye icons and tooltips render for visual review.
// Time O(sprites * bytes + T), space O(bytes + S).
TEST(hel_gambling_and_magic_eye_icons_and_tooltips_render_for_visual_review) {
    CHECK(loadShipped()); CHECK(testsupport::fontsReady());
    SpriteCache sprites;
    CHECK(sprites.build(content(), testsupport::dataDir()));
    const std::array<const char*, 4> ids = {"domino", "card", "chip", "magic_third_eye"};
    const std::array<Rarity, 4> tiers = {Rarity::Common, Rarity::Rare, Rarity::Super, Rarity::Mythic};
    Canvas sheet = Canvas::createVirtual(1600, 640);
    ui::setFill(sheet, 0x232632u); sheet.fillRect(0, 0, 1600, 640);
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto index = content().petalIndex(ids[i]);
        CHECK(index != kInvalidIndex);
        if (index == kInvalidIndex) continue;
        for (const auto& warning : sprites.warnings())
            CHECK(warning.find(std::string("petal ") + ids[i] + ":") == std::string::npos);
        Canvas icon = Canvas::createVirtual(128, 128);
        ui::setFill(icon, 0x232632u); icon.fillRect(0, 0, 128, 128);
        const auto blank = icon.getImageData(0, 0, 128, 128);
        sprites.drawPetal(icon, index, tiers[i], 64, 64, 100, 0, 0);
        CHECK(testsupport::differingPixels(blank, icon.getImageData(0, 0, 128, 128)) > 500);
        ui::ItemTile tile; tile.petalIndex = index; tile.rarity = tiers[i];
        ui::drawItemTile(sheet, sprites, {i * 400.0 + 146, 20, 108, 108}, tile);
        const auto lines = ui::petalTooltip(index, tiers[i], SkillSet{}, 1, 100);
        CHECK(!lines.empty());
        const auto bounds = ui::measureTooltip(lines);
        CHECK(bounds.x < 390); CHECK(bounds.y < 475);
        ui::paintTooltip(sheet, i * 400.0 + (400 - bounds.x) * .5, 150, lines);
    }
    if (const char* output = std::getenv("FLIX_HEL_VISUAL_DIR"))
        sheet.savePPM(std::string(output) + "/hel-new-petal-cards.ppm");
}
