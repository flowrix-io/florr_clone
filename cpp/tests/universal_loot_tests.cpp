// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"
#include "shared/ecs/components/universal.h"
#include "fixture_content.h"
#include "server_harness.h"

#include <algorithm>
#include <limits>
#include <map>
#include <string>

#include "server/systems/combat.h"
#include "server/systems/loot.h"
#include "server/universal_loot.h"

using namespace flix;

namespace {

// Get the participant.
// Time O(bytes), space O(bytes).
UniversalParticipant participant(unsigned id) {
    return {"user-" + std::to_string(id), static_cast<Entity>(id), id};
}

struct RewardFixture {
    ContentRegistry content;
    std::string path;

    // Initialize the reward fixture.
    // Time O(bytes + T), space O(bytes + S).
    RewardFixture() {
        const std::string dir = testsupport::tempDir("universal_reward_pool");
        std::string error;
        CHECK(test::loadFixtureContent(content, dir, R"({
            "event_mob":{"name":"Event Mob","health":100,"damage":1,"size":1,
                         "speed":1,"noEggDrop":true}
        })", R"({
            "basic":{"name":"Basic","damage":5,"health":5,"size":1,"cooldown":1000},
            "rose":{"name":"Rose","damage":5,"health":5,"size":1,"cooldown":1000},
            "corruption":{"name":"Corruption","damage":5,"health":5,"size":1,
                          "cooldown":1000,"minRarity":"super","ownSource":true},
            "apex_only":{"name":"Apex Only","damage":5,"health":5,"size":1,
                         "cooldown":1000,"minRarity":"apex"},
            "magic_orb":{"name":"Magic Orb","damage":0,"health":5,"size":1,"cooldown":1000},
            "magic_rose":{"name":"Magic Rose","damage":5,"health":5,"size":1,"cooldown":1000},
            "champion_crown":{"name":"Champion's Crown","damage":0,"health":null,"size":1,
                              "cooldown":1,"count":0,"equipFlags":"Crown",
                              "noPhysics":true,"ownSource":true}
        })", error));
        path = dir + "/mob_drops.json";
        CHECK(testsupport::writeText(path, R"({"event_mob":{"drops":[
            {"itemType":"basic","rarity":"common","probability":1},
            {"itemType":"basic","rarity":"uncommon","probability":0.1},
            {"itemType":"rose","rarity":"common","probability":0.5},
            {"itemType":"corruption","rarity":"eternal","probability":1,
             "bonus":true,"minMobRarity":"apex","maxMobRarity":"apex","fixedRarity":true},
            {"itemType":"apex_only","rarity":"common","probability":1}
        ]}})"));
    }
};

// Get the reward player.
// Time O(bytes), space O(bytes).
Entity rewardPlayer(World& world, unsigned account) {
    const Entity e = world.create();
    world.add<PlayerTag>(e);
    world.add<PlayerAccount>(e, PlayerAccount{"user-" + std::to_string(account), "Player", account, false, {}});
    world.add<Transform>(e, Transform{{10000, 10000}, 0});
    world.add<Body>(e, Body{20, 1});
    world.add<Health>(e, Health{100, 100});
    world.add<Faction>(e, Faction{Team::Players, false});
    world.add<PlayerProgress>(e);
    return e;
}

// Get the event mob.
// Time O(1), space O(1).
Entity eventMob(World& world, std::uint16_t mob, double health = 100.0) {
    const Entity e = world.create();
    world.add<MobTag>(e);
    MobType type;
    type.configIndex = mob;
    type.rarity = Rarity::Universal;
    world.add<MobType>(e, type);
    world.add<Transform>(e, Transform{{30000, 30000}, 0});
    world.add<Body>(e, Body{20, 1});
    world.add<Faction>(e, Faction{Team::Hostiles, false});
    world.add<Health>(e, Health{health, health});
    Bounty bounty;
    bounty.xp = 1000;
    world.add<Bounty>(e, std::move(bounty));
    world.add<UniversalEvent>(e, UniversalEvent{e});
    return e;
}

// Exercise the real corpse-to-ground pipeline with a single qualifying
// account. Keeping it far from the corpse prevents collection during run().
// Get the rolled rewards.
// Time O(drops + T), space O(S).
std::vector<DropItem> rolledRewards(const ContentRegistry& registry, const std::string& path,
                                    std::uint16_t mob, bool universal, unsigned seed,
                                    const Loadout* worn = nullptr) {
    World world;
    LootSystem loot;
    std::string error;
    CHECK(loot.loadTables(registry, path, error));
    loot.universalCrownChance = 0.0;
    loot.universalEventCrownChance = 0.0;
    const Entity player = rewardPlayer(world, 1);
    if (worn != nullptr) world.add<Loadout>(player, *worn);
    const Entity root = eventMob(world, mob);
    if (!universal) {
        world.remove<UniversalEvent>(root);
        world.get<MobType>(root).rarity = Rarity::Apex;
        world.get<Bounty>(root).credit(player, 100.0);
    }
    world.add<Dead>(root, Dead{player});
    // Choose who receives the Universal drop.
    // Callback time O(1), space O(1).
    loot.universalRecipients = [&](Entity corpse) {
        CHECK_EQ(corpse, root);
        return std::vector<Entity>{player};
    };
    SpatialGrid grid;
    CommandBuffer commands{world};
    EventQueue events;
    Rng rng(seed);
    loot.run(world, grid, registry, rng, 0, net::kTickSeconds, commands, events);
    commands.flush();
    std::vector<DropItem> result;
    Query<DropItem> drops{world};
    // Collect matching drops.
    // Callback time O(claims), space O(1) (amortized).
    drops.each([&](Entity, const DropItem& drop) {
        CHECK_EQ(drop.eligible.size(), std::size_t{1});
        CHECK(claimed(drop.eligible, player, 1));
        CHECK(!drop.singleCopy);
        result.push_back(drop);
    });
    return result;
}

} // namespace

// Check that universal loot solo and squad floors include the exact boundary.
// Time O(items + T), space O(items + S) (amortized).
TEST(universal_loot_solo_and_squad_floors_include_the_exact_boundary) {
    for (unsigned count = 1; count <= 4; ++count) {
        UniversalDamageLedger ledger;
        std::vector<UniversalParticipant> roster;
        for (unsigned i = 1; i <= count; ++i) roster.push_back(participant(i));
        const double threshold = 10000.0 * universalDamageFloorPercent(count) / 100.0;
        recordUniversalDamage(ledger, roster.front(), roster, threshold - 1.0, 10000.0);
        CHECK(selectUniversalRecipients(ledger).empty());
        recordUniversalDamage(ledger, roster.front(), roster, 1.0, 10000.0);
        CHECK_EQ(selectUniversalRecipients(ledger).size(), std::size_t{count});
    }
    CHECK_EQ(universalDamageFloorPercent(5), 86.25);
    CHECK_EQ(universalDamageFloorPercent(6), 88.125);
}

// Check that universal loot squad changes merge history without lowering the floor.
// Time O(T), space O(S) (including participant() and recordUniversalDamage()).
TEST(universal_loot_squad_changes_merge_history_without_lowering_the_floor) {
    UniversalDamageLedger ledger;
    const auto a = participant(1), b = participant(2), c = participant(3), d = participant(4);
    recordUniversalDamage(ledger, a, {a, b}, 4900, 10000);
    // Leaving the squad and dealing another one percent still needs the
    // original two-person floor, and cannot award a second solo copy.
    recordUniversalDamage(ledger, a, {a}, 100, 10000);
    CHECK_EQ(selectUniversalRecipients(ledger).size(), std::size_t{2});
    recordUniversalDamage(ledger, c, {c, d}, 3200, 10000);
    CHECK_EQ(ledger.cohorts.size(), std::size_t{2});
    // Joining after all damage was dealt must still merge both historical
    // squads; even their departed members count toward the new requirement.
    refreshUniversalRoster(ledger, {a, c});
    CHECK_EQ(ledger.cohorts.size(), std::size_t{1});
    CHECK_EQ(ledger.cohorts.front().members.size(), std::size_t{4});
    CHECK(selectUniversalRecipients(ledger).empty());
    recordUniversalDamage(ledger, a, {a, c}, 50, 10000);
    CHECK_EQ(selectUniversalRecipients(ledger).size(), std::size_t{4});
    CHECK_EQ(universalCohortDamageFor(ledger, a.userId), 8250.0);
}

// Check that universal loot pays each account on its own damage at the exact boundary.
// Time O(T), space O(S) (including participant() and recordUniversalDamage()).
TEST(universal_loot_pays_each_account_on_its_own_damage_at_the_exact_boundary) {
    UniversalDamageLedger ledger;
    const auto a = participant(1), b = participant(2);
    const double floor = 10000.0 * kUniversalDamageFloorPercent / 100.0;
    CHECK_EQ(floor, 150.0);
    recordUniversalDamage(ledger, a, floor - 1.0, 10000.0);
    recordUniversalDamage(ledger, b, 9000.0, 10000.0);
    // b's damage carries nobody else: a is paid only once a's own damage
    // reaches the floor.
    auto recipients = selectUniversalRecipients(ledger);
    CHECK_EQ(recipients.size(), std::size_t{1});
    CHECK_EQ(recipients.front().userId, b.userId);
    recordUniversalDamage(ledger, a, 1.0, 10000.0);
    CHECK_EQ(selectUniversalRecipients(ledger).size(), std::size_t{2});
    CHECK_EQ(universalDamageFor(ledger, a.userId), floor);
}

// Check that universal loot has no player cap beyond the damage floor.
// Time O(T), space O(S) (including recordUniversalDamage() and participant()).
TEST(universal_loot_has_no_player_cap_beyond_the_damage_floor) {
    UniversalDamageLedger ledger;
    // Sixty-six accounts at exactly 1.5% each are all paid; the 67th, with
    // what health is left, is under the floor.
    for (unsigned i = 1; i <= 66; ++i) recordUniversalDamage(ledger, participant(i), 150.0, 10000.0);
    recordUniversalDamage(ledger, participant(67), 100.0, 10000.0);
    CHECK_EQ(selectUniversalRecipients(ledger).size(), std::size_t{66});
}

// Check that universal loot accounts survive respawn reconnect and splitter without duplicate
// rewards.
// Time O(T), space O(S) (including participant() and recordUniversalDamage()).
TEST(universal_loot_accounts_survive_respawn_reconnect_and_splitter_without_duplicate_rewards) {
    UniversalDamageLedger ledger;
    auto a = participant(1);
    recordUniversalDamage(ledger, a, 100, 10000);
    a.body = 99;
    a.owner = 88;
    auto otherHalf = a;
    otherHalf.body = 100;
    recordUniversalDamage(ledger, a, 25, 10000);
    recordUniversalDamage(ledger, otherHalf, 25, 10000);
    const auto recipients = selectUniversalRecipients(ledger);
    CHECK_EQ(recipients.size(), std::size_t{1});
    CHECK_EQ(recipients.front().owner, 88u);
    CHECK_EQ(ledger.cohorts.front().members.size(), std::size_t{1});
    CHECK_EQ(universalDamageFor(ledger, a.userId), 150.0);
}

// Check that universal loot bots do not receive inventory rewards or carry their squad.
// Time O(T), space O(S) (including participant() and recordUniversalDamage()).
TEST(universal_loot_bots_do_not_receive_inventory_rewards_or_carry_their_squad) {
    UniversalDamageLedger ledger;
    const auto a = participant(1);
    const UniversalParticipant bot{"bot:2", 2, 0};
    recordUniversalDamage(ledger, bot, 5000, 10000);
    CHECK(selectUniversalRecipients(ledger).empty());
    recordUniversalDamage(ledger, a, 150, 10000);
    const auto recipients = selectUniversalRecipients(ledger);
    CHECK_EQ(recipients.size(), std::size_t{1});
    CHECK_EQ(recipients.front().userId, a.userId);
    recordUniversalDamage(ledger, a, -50, 10000);
    recordUniversalDamage(ledger, a, std::numeric_limits<double>::infinity(), 10000);
    CHECK_EQ(ledger.creditedDamage, 5150.0);
}

// Check that universal combat credits only applied damage not heals overkill or dead hits.
// Time O(T), space O(S) (including rewardPlayer() and applyDamage()).
TEST(universal_combat_credits_only_applied_damage_not_heals_overkill_or_dead_hits) {
    World world;
    CombatSystem combat;
    const Entity player = rewardPlayer(world, 1);
    const Entity mob = eventMob(world, 0);
    double recorded = 0.0;
    int hits = 0;
    // Record damage dealt to the Universal.
    // Callback time O(1), space O(1).
    combat.onUniversalDamage = [&](Entity victim, Entity credited, double applied) {
        CHECK_EQ(victim, mob);
        CHECK_EQ(credited, player);
        recorded += applied;
        ++hits;
        // Exercise the real callback's structural edit while applyDamage is
        // still on the stack; later use of a cached Health& would be unsafe.
        world.ensure<UniversalDamageLedger>(victim);
    };
    combat.applyDamage(world, mob, player, 40, 1000);
    CHECK_EQ(recorded, 40.0);
    combat.applyDamage(world, mob, player, -20, 1100);
    CHECK_EQ(recorded, 40.0);
    combat.applyDamage(world, mob, player, 100000, 1200);
    CHECK_EQ(recorded, 120.0);
    CHECK_EQ(hits, 2);
    combat.applyDamage(world, mob, player, 100000, 1300);
    CHECK_EQ(recorded, 120.0);
    CHECK_EQ(world.get<PlayerProgress>(player).totalXp, 0.0);
}

// Check that universal combat attributes petals and reflected projectiles to their owner.
// Time O(T), space O(S) (including rewardPlayer() and applyDamage()).
TEST(universal_combat_attributes_petals_and_reflected_projectiles_to_their_owner) {
    World world;
    CombatSystem combat;
    const Entity player = rewardPlayer(world, 1);
    const Entity mob = eventMob(world, 0);
    const Entity petal = world.create();
    PetalInstance petalInstance;
    petalInstance.owner = player;
    world.add<PetalInstance>(petal, petalInstance);
    world.add<Faction>(petal, Faction{Team::Players, false});
    const Entity projectile = world.create();
    Projectile shot;
    shot.owner = player;
    world.add<Projectile>(projectile, shot);
    world.add<Faction>(projectile, Faction{Team::Players, false});
    int hits = 0;
    // Record damage dealt to the Universal.
    // Callback time O(1), space O(1).
    combat.onUniversalDamage = [&](Entity, Entity credited, double applied) {
        CHECK_EQ(credited, player);
        CHECK_EQ(applied, 10.0);
        ++hits;
    };
    combat.applyDamage(world, mob, petal, 10, 1000);
    combat.applyDamage(world, mob, projectile, 10, 1100);
    CHECK_EQ(hits, 2);
}

// Check that universal spawn pool uses eternal compatible apex drop types.
// Time O(items + T), space O(S).
TEST(universal_spawn_pool_uses_eternal_compatible_apex_drop_types) {
    RewardFixture fixture;
    DropTables tables;
    std::string error;
    CHECK(tables.load(fixture.content, fixture.path, error));
    const auto pool = tables.universalPetals(fixture.content.mobIndex("event_mob"));
    CHECK_EQ(pool.size(), std::size_t{3});
    CHECK(std::find(pool.begin(), pool.end(), fixture.content.petalIndex("corruption")) != pool.end());
    CHECK(std::find(pool.begin(), pool.end(), fixture.content.petalIndex("apex_only")) == pool.end());
}

// Check that boss ant holes drop full soldier egg clutches only.
// Time O(drops * log items + T), space O(S).
TEST(boss_ant_holes_drop_full_soldier_egg_clutches_only) {
    ContentRegistry registry;
    std::string error;
    CHECK(registry.load(testsupport::dataDir(), error));
    const auto path = testsupport::dataFile("mob_drops.json");
    for (bool universal : {false, true}) {
        const auto drops = rolledRewards(registry, path, registry.mobIndex("ant_hole"), universal, 19);
        std::map<std::uint16_t, int> counts;
        for (const auto& drop : drops) ++counts[drop.configIndex];
        CHECK_EQ(counts[registry.petalIndex("soldier_ant_egg")], universal ? 60 : 100);
        CHECK_EQ(counts[registry.petalIndex("soil")], universal ? 60 : 10);
        CHECK_EQ(counts[registry.petalIndex("shovel")], universal ? 60 : 10);
    }
}

// Check that universal normal batches use apex rules with their own grading and sixty copies.
// Time O(drops * log items + T), space O(S).
TEST(universal_normal_batches_use_apex_rules_with_their_own_grading_and_sixty_copies) {
    RewardFixture fixture;
    CHECK(testsupport::writeText(fixture.path, R"({"event_mob":{"drops":[
        {"itemType":"basic","rarity":"common","probability":1},
        {"itemType":"basic","rarity":"uncommon","probability":0.2},
        {"itemType":"rose","rarity":"common","probability":0},
        {"itemType":"apex_only","rarity":"common","probability":0}
    ]}})"));
    const auto basic = fixture.content.petalIndex("basic");
    const auto rose = fixture.content.petalIndex("rose");
    const auto apexOnly = fixture.content.petalIndex("apex_only");
    for (const bool universal : {false, true}) {
        const int copies = universal ? 60 : 10;
        std::map<Rarity, int> featuredTiers;
        for (unsigned seed = 1; seed <= 100; ++seed) {
            const auto drops = rolledRewards(fixture.content, fixture.path,
                fixture.content.mobIndex("event_mob"), universal, seed);
            std::map<std::uint16_t, int> counts;
            for (const DropItem& drop : drops) {
                ++counts[drop.configIndex];
                CHECK(drop.rarity == Rarity::Ultra || drop.rarity == Rarity::Super ||
                      drop.rarity == Rarity::Eternal);
                if (!universal && drop.configIndex == rose) CHECK_EQ(drop.rarity, Rarity::Super);
                if (drop.configIndex == basic) ++featuredTiers[drop.rarity];
            }
            CHECK_EQ(counts[basic], copies);
            CHECK_EQ(counts[rose], copies);
            // Two authored basic rows remain one batch, and a minimum Apex
            // petal is not promoted past the rarity its copy actually rolled.
            CHECK_EQ(counts[apexOnly], 0);
            CHECK_EQ(drops.size(), std::size_t(2 * copies));
        }
        // Fifty of sixty are guaranteed Eternal; the final ten
        // grade 42 / 8 / 50. Ordinary Apex grading is unchanged.
        const double total = 100.0 * copies;
        CHECK_NEAR(featuredTiers[Rarity::Eternal] / total, universal ? 54.2 / 60.0 : 0.30, 0.06);
        CHECK_NEAR(featuredTiers[Rarity::Ultra] / total, universal ? 0.8 / 60.0 : 0.20, 0.04);
        CHECK_NEAR(featuredTiers[Rarity::Super] / total, universal ? 5.0 / 60.0 : 0.50, 0.06);
    }
}

// Check that universal each normal drop guarantees fifty eternals but bonus rows still roll.
// Time O(drops * log items + bytes + T), space O(bytes + S).
TEST(universal_each_normal_drop_guarantees_fifty_eternals_but_bonus_rows_still_roll) {
    RewardFixture fixture;
    CHECK(testsupport::writeText(fixture.path, R"({"event_mob":{"drops":[
        {"itemType":"basic","rarity":"common","probability":1},
        {"itemType":"rose","rarity":"common","probability":0.001},
        {"itemType":"corruption","rarity":"eternal","probability":0,
         "bonus":true,"minMobRarity":"apex","sameTier":true}
    ]}})"));
    for (unsigned seed = 1; seed <= 32; ++seed) {
        const auto drops = rolledRewards(fixture.content, fixture.path,
            fixture.content.mobIndex("event_mob"), true, seed);
        std::map<std::uint16_t, int> totals, eternal;
        for (const auto& drop : drops) {
            ++totals[drop.configIndex];
            if (drop.rarity == Rarity::Eternal) ++eternal[drop.configIndex];
            CHECK(drop.rarity <= Rarity::Eternal);
        }
        for (const char* name : {"basic", "rose"}) {
            const auto type = fixture.content.petalIndex(name);
            CHECK_EQ(totals[type], 60);
            CHECK(eternal[type] >= 50);
            CHECK(eternal[type] <= 60);
        }
        CHECK_EQ(totals[fixture.content.petalIndex("corruption")], 0);
    }
}

// Check that universal ordinary rewards obey the same orb conversion and cap as apex.
// Time O(drops + T), space O(S).
TEST(universal_ordinary_rewards_obey_the_same_orb_conversion_and_cap_as_apex) {
    RewardFixture fixture;
    CHECK(testsupport::writeText(fixture.path, R"({"event_mob":{"drops":[
        {"itemType":"rose","rarity":"common","probability":1}
    ]}})"));
    Loadout worn;
    worn.slots[0].configIndex = fixture.content.petalIndex("magic_orb");
    worn.slots[0].rarity = Rarity::Common;
    for (const bool universal : {false, true}) {
        const auto drops = rolledRewards(fixture.content, fixture.path,
            fixture.content.mobIndex("event_mob"), universal, 5, &worn);
        CHECK_EQ(drops.size(), std::size_t(universal ? 60 : 10));
        for (const DropItem& drop : drops) {
            CHECK_EQ(drop.configIndex, fixture.content.petalIndex("magic_rose"));
            CHECK_EQ(drop.rarity, Rarity::Common);
        }
    }
}

// Check that universal event crown rolls once per recipient and leaves one exclusive universal
// drop.
// Time O(n + T), space O(bytes + S).
TEST(universal_event_crown_rolls_once_per_recipient_and_leaves_one_exclusive_universal_drop) {
    CHECK_NEAR(kUniversalEventCrownChance, 0.01, 1e-12);
    CHECK_NEAR(LootSystem{}.universalEventCrownChance, kUniversalEventCrownChance, 1e-12);
    RewardFixture fixture;
    const auto crown = fixture.content.petalIndex(kChampionCrownPetalId);
    CHECK(crown < fixture.content.petalCount());
    for (const double chance : {0.0, 1.0}) {
        World world;
        LootSystem loot;
        std::string error;
        CHECK(loot.loadTables(fixture.content, fixture.path, error));
        loot.universalEventCrownChance = chance;
        // Event crowns use their own rate; the ordinary Apex rate cannot
        // suppress a certain event roll or make a disabled one succeed.
        loot.universalCrownChance = 1.0 - chance;
        const Entity first = rewardPlayer(world, 1);
        const Entity second = rewardPlayer(world, 2);
        const Entity bystander = rewardPlayer(world, 3);
        const Entity root = eventMob(world, fixture.content.mobIndex("event_mob"));
        world.add<Dead>(root, Dead{bystander});
        int recipientCalls = 0;
        // Choose who receives the Universal drop.
        // Callback time O(1), space O(1).
        loot.universalRecipients = [&](Entity corpse) {
            CHECK_EQ(corpse, root);
            ++recipientCalls;
            return std::vector<Entity>{first, second};
        };
        std::map<Entity, int> crownChecks;
        // Check eligibility for the Universal crown.
        // Callback time O(log entities), space O(1).
        loot.mayFindUniversalCrown = [&](Entity player) {
            ++crownChecks[player];
            return true;
        };
        SpatialGrid grid;
        CommandBuffer commands{world};
        EventQueue events;
        Rng rng(23);
        for (int frame = 0; frame < 2; ++frame) {
            loot.run(world, grid, fixture.content, rng, frame * 40.0,
                     net::kTickSeconds, commands, events);
            commands.flush();
        }
        CHECK_EQ(recipientCalls, 1);
        CHECK_EQ(crownChecks[bystander], 0);
        if (chance == 1.0) {
            CHECK_EQ(crownChecks[first], 1);
            CHECK_EQ(crownChecks[second], 1);
        }
        int crowns = 0;
        std::map<Entity, int> ordinary;
        Query<DropItem> drops{world};
        // Collect matching drops.
        // Callback time O(items * log entities + claims), space O(1) (amortized).
        drops.each([&](Entity, DropItem& drop) {
            CHECK(!drop.eligible.empty());
            CHECK(!claimed(drop.eligible, bystander, 3));
            if (drop.configIndex == crown) {
                ++crowns;
                CHECK_EQ(drop.rarity, Rarity::Universal);
                CHECK(drop.singleCopy);
                CHECK_EQ(drop.eligible.size(), std::size_t{2});
                CHECK(claimed(drop.eligible, first, 1));
                CHECK(claimed(drop.eligible, second, 2));
                CHECK(LootSystem::mayPickUp(drop, first, 1));
                CHECK(!LootSystem::mayPickUp(drop, bystander, 3));
                DropItem picked = drop;
                picked.pickedUpBy.push_back(LootClaim{first, 1});
                CHECK(!LootSystem::mayPickUp(picked, second, 2));
            } else {
                for (const auto& claimant : drop.eligible) ++ordinary[claimant.body];
                CHECK(drop.rarity == Rarity::Ultra || drop.rarity == Rarity::Super ||
                      drop.rarity == Rarity::Eternal);
                CHECK(!drop.singleCopy);
            }
        });
        CHECK_EQ(crowns, chance == 1.0 ? 1 : 0);
        CHECK_EQ(ordinary[first], 121);
        CHECK_EQ(ordinary[second], 121);
    }
}

// Check that universal event crown respects the existing ownership gate without reducing other
// rewards.
// Time O(n + T), space O(bytes + S).
TEST(universal_event_crown_respects_the_existing_ownership_gate_without_reducing_other_rewards) {
    RewardFixture fixture;
    const auto crown = fixture.content.petalIndex(kChampionCrownPetalId);
    for (const bool allowFinder : {false, true}) {
        World world;
        LootSystem loot;
        std::string error;
        CHECK(loot.loadTables(fixture.content, fixture.path, error));
        loot.universalEventCrownChance = 1.0;
        const Entity holder = rewardPlayer(world, 1);
        const Entity finder = rewardPlayer(world, 2);
        const Entity root = eventMob(world, fixture.content.mobIndex("event_mob"));
        world.add<Dead>(root, Dead{finder});
        // Choose who receives the Universal drop.
        // Callback time O(1), space O(1).
        loot.universalRecipients = [&](Entity) { return std::vector<Entity>{holder, finder}; };
        std::map<Entity, int> crownChecks;
        // Check eligibility for the Universal crown.
        // Callback time O(log entities), space O(1).
        loot.mayFindUniversalCrown = [&](Entity player) {
            ++crownChecks[player];
            return allowFinder && player == finder;
        };
        SpatialGrid grid;
        CommandBuffer commands{world};
        EventQueue events;
        Rng rng(29);
        loot.run(world, grid, fixture.content, rng, 0, net::kTickSeconds, commands, events);
        commands.flush();
        CHECK_EQ(crownChecks[holder], 1);
        CHECK_EQ(crownChecks[finder], 1);
        int crowns = 0;
        std::map<Entity, int> ordinary;
        Query<DropItem> drops{world};
        // Check each drop against the expected state.
        // Callback time O(items * log entities + claims), space O(1).
        drops.each([&](Entity, DropItem& drop) {
            if (drop.configIndex == crown) {
                ++crowns;
                CHECK_EQ(drop.rarity, Rarity::Universal);
                CHECK(drop.singleCopy);
                CHECK_EQ(drop.eligible.size(), std::size_t{1});
                CHECK(claimed(drop.eligible, finder, 2));
                CHECK(!claimed(drop.eligible, holder, 1));
            } else {
                for (const auto& claimant : drop.eligible) ++ordinary[claimant.body];
                CHECK(drop.rarity == Rarity::Ultra || drop.rarity == Rarity::Super ||
                      drop.rarity == Rarity::Eternal);
            }
        });
        CHECK_EQ(crowns, allowFinder ? 1 : 0);
        CHECK_EQ(ordinary[holder], 121);
        CHECK_EQ(ordinary[finder], 121);
    }
}

// Check that universal random rows choose a petal for each of sixty copies.
// Time O(n^2 + T), space O(bytes + S).
TEST(universal_random_rows_choose_a_petal_for_each_of_sixty_copies) {
    RewardFixture fixture;
    CHECK(testsupport::writeText(fixture.path, R"({"event_mob":{"drops":[
        {"itemType":"random","rarity":"common","probability":0.0001}
    ]}})"));
    const auto drops = rolledRewards(fixture.content, fixture.path,
        fixture.content.mobIndex("event_mob"), true, 9);
    CHECK_EQ(drops.size(), std::size_t{60});
    std::map<std::uint16_t, int> types;
    for (const DropItem& drop : drops) {
        ++types[drop.configIndex];
        CHECK(drop.rarity == Rarity::Ultra || drop.rarity == Rarity::Super ||
              drop.rarity == Rarity::Eternal);
        CHECK(petalComesAt(fixture.content.petal(drop.configIndex), drop.rarity));
        CHECK(drop.configIndex != fixture.content.petalIndex("magic_rose"));
        CHECK(drop.configIndex != fixture.content.petalIndex(kChampionCrownPetalId));
    }
    CHECK(types.size() > 1);
}

// Check that universal bonus rows keep apex chances ranges and fixed single copy rewards.
// Time O(drops * log items + T), space O(S).
TEST(universal_bonus_rows_keep_apex_chances_ranges_and_fixed_single_copy_rewards) {
    RewardFixture fixture;
    CHECK(testsupport::writeText(fixture.path, R"({"event_mob":{"drops":[
        {"itemType":"basic","rarity":"common","probability":1},
        {"itemType":"rose","rarity":"common","probability":1,"bonus":true},
        {"itemType":"magic_orb","rarity":"common","probability":0,"bonus":true},
        {"itemType":"rose","rarity":"common","probability":1,"bonus":true,
         "maxMobRarity":"eternal"},
        {"itemType":"corruption","rarity":"eternal","probability":1,
         "bonus":true,"minMobRarity":"apex","maxMobRarity":"apex","fixedRarity":true}
    ]}})"));
    for (const bool universal : {false, true}) {
        const auto drops = rolledRewards(fixture.content, fixture.path,
            fixture.content.mobIndex("event_mob"), universal, 10);
        std::map<std::uint16_t, int> counts;
        for (const DropItem& drop : drops) {
            ++counts[drop.configIndex];
            CHECK(drop.rarity == Rarity::Ultra || drop.rarity == Rarity::Super ||
                  drop.rarity == Rarity::Eternal);
            if (drop.configIndex == fixture.content.petalIndex("corruption")) {
                CHECK_EQ(drop.rarity, Rarity::Eternal);
            }
        }
        CHECK_EQ(counts[fixture.content.petalIndex("basic")], universal ? 60 : 10);
        CHECK_EQ(counts[fixture.content.petalIndex("rose")], universal ? 100 : 10);
        CHECK_EQ(counts[fixture.content.petalIndex("magic_orb")], 0);
        CHECK_EQ(counts[fixture.content.petalIndex("corruption")], 1);
    }
}

// Check that universal bonus probability overrides only the event roll and spawn pool.
// Time O(drops + bytes + T), space O(bytes + S).
TEST(universal_bonus_probability_overrides_only_the_event_roll_and_spawn_pool) {
    RewardFixture fixture;
    for (const bool eventOnly : {false, true}) {
        const std::string ordinaryChance = eventOnly ? "0" : "1";
        const std::string eventChance = eventOnly ? "1" : "0";
        CHECK(testsupport::writeText(fixture.path,
            "{\"event_mob\":{\"drops\":[{\"itemType\":\"corruption\","
            "\"rarity\":\"common\",\"probability\":" + ordinaryChance +
            ",\"universalProbability\":" + eventChance +
            ",\"bonus\":true,\"minMobRarity\":\"apex\",\"sameTier\":true}]}}"));
        DropTables tables;
        std::string error;
        CHECK(tables.load(fixture.content, fixture.path, error));
        const auto mob = fixture.content.mobIndex("event_mob");
        const auto pool = tables.universalPetals(mob);
        CHECK_EQ(pool.size(), eventOnly ? std::size_t{1} : std::size_t{0});
        for (const bool universal : {false, true}) {
            const auto drops = rolledRewards(fixture.content, fixture.path, mob, universal, 31);
            const int copies = eventOnly == universal ? (universal ? 100 : 10) : 0;
            CHECK_EQ(drops.size(), std::size_t(copies));
            for (const DropItem& drop : drops) {
                CHECK_EQ(drop.configIndex, fixture.content.petalIndex("corruption"));
                CHECK_EQ(drop.rarity, Rarity::Eternal);
            }
        }
    }
}

// Check that universal bonus probability requires a finite chance on a bonus row.
// Time O(bytes + T), space O(bytes + S).
TEST(universal_bonus_probability_requires_a_finite_chance_on_a_bonus_row) {
    RewardFixture fixture;
    for (const std::string value : {"-0.01", "1.01", "1e400", "\"0.15\"", "null", "true"}) {
        CHECK(testsupport::writeText(fixture.path,
            "{\"event_mob\":{\"drops\":[{\"itemType\":\"rose\","
            "\"rarity\":\"common\",\"probability\":0.2,\"bonus\":true,"
            "\"universalProbability\":" + value + "}]}}"));
        DropTables tables;
        std::string error;
        CHECK(!tables.load(fixture.content, fixture.path, error));
        CHECK(!error.empty());
    }
    CHECK(testsupport::writeText(fixture.path, R"({"event_mob":{"drops":[
        {"itemType":"rose","rarity":"common","probability":0.2,"universalProbability":0.15}
    ]}})"));
    DropTables tables;
    std::string error;
    CHECK(!tables.load(fixture.content, fixture.path, error));
    CHECK(!error.empty());
}

// Check that universal shipped gambler batch is fifteen percent without changing apex or fixed
// bonus.
// Time O(items + T), space O(S).
TEST(universal_shipped_gambler_batch_is_fifteen_percent_without_changing_apex_or_fixed_bonus) {
    ContentRegistry registry;
    std::string error;
    CHECK(registry.load(testsupport::dataDir(), error));
    DropTables tables;
    CHECK(tables.load(registry, testsupport::dataFile("mob_drops.json"), error));
    const auto corruption = registry.petalIndex("corruption");
    bool foundBatch = false;
    bool foundFixed = false;
    for (const auto& row : tables.bonusForMob(registry.mobIndex("gambler"))) {
        if (row.petalIndex != corruption || row.minMobRarity != Rarity::Apex) continue;
        if (row.sameTier) {
            foundBatch = true;
            CHECK_NEAR(row.probability, 0.20, 1e-12);
            CHECK(row.universalProbability.has_value());
            CHECK_NEAR(row.universalProbability.value_or(-1), 0.15, 1e-12);
            CHECK(!row.fixedRarity);
        } else if (row.fixedRarity) {
            foundFixed = true;
            CHECK_NEAR(row.probability, 0.35, 1e-12);
            CHECK(!row.universalProbability.has_value());
            CHECK_EQ(row.rarityOffset, rarityIndex(Rarity::Eternal));
        }
    }
    CHECK(foundBatch);
    CHECK(foundFixed);
    CHECK_NEAR(kUniversalEventCrownChance, 0.01, 1e-12);
}

// Check that universal normal and bonus rows for one petal pay separate batches like apex.
// Time O(drops + T), space O(S).
TEST(universal_normal_and_bonus_rows_for_one_petal_pay_separate_batches_like_apex) {
    RewardFixture fixture;
    CHECK(testsupport::writeText(fixture.path, R"({"event_mob":{"drops":[
        {"itemType":"basic","rarity":"common","probability":1},
        {"itemType":"basic","rarity":"common","probability":1,"bonus":true}
    ]}})"));
    for (const bool universal : {false, true}) {
        const auto drops = rolledRewards(fixture.content, fixture.path,
            fixture.content.mobIndex("event_mob"), universal, 10);
        CHECK_EQ(drops.size(), std::size_t(universal ? 160 : 20));
        for (const DropItem& drop : drops) {
            CHECK_EQ(drop.configIndex, fixture.content.petalIndex("basic"));
        }
    }
}

// Check that universal caps fixed bonus and preserves the shared same tier ceiling.
// Time O(drops * log items + T), space O(S).
TEST(universal_caps_fixed_bonus_and_preserves_the_shared_same_tier_ceiling) {
    RewardFixture fixture;
    CHECK(testsupport::writeText(fixture.path, R"({"event_mob":{"drops":[
        {"itemType":"corruption","rarity":"common","probability":1,
         "bonus":true,"minMobRarity":"apex","sameTier":true},
        {"itemType":"rose","rarity":"apex","probability":1,
         "bonus":true,"minMobRarity":"apex","fixedRarity":true}
    ]}})"));
    for (const bool universal : {false, true}) {
        const auto drops = rolledRewards(fixture.content, fixture.path,
            fixture.content.mobIndex("event_mob"), universal, 11);
        std::map<std::uint16_t, int> counts;
        for (const DropItem& drop : drops) {
            ++counts[drop.configIndex];
            // Same-tier bonuses stop at Eternal for ordinary Apex mobs too.
            // Fixed authored rarities retain their ordinary rules; the event
            // additionally caps those at Eternal.
            const bool sameTier = drop.configIndex == fixture.content.petalIndex("corruption");
            CHECK_EQ(drop.rarity, universal || sameTier ? Rarity::Eternal : Rarity::Apex);
        }
        CHECK_EQ(counts[fixture.content.petalIndex("corruption")], universal ? 100 : 10);
        CHECK_EQ(counts[fixture.content.petalIndex("rose")], 1);
    }
}

// Check that universal helpers and segments never roll loot or crowns and missing eligibility never
// pays.
// Time O(drops + T), space O(S).
TEST(universal_helpers_and_segments_never_roll_loot_or_crowns_and_missing_eligibility_never_pays) {
    RewardFixture fixture;
    World world;
    LootSystem loot;
    std::string error;
    CHECK(loot.loadTables(fixture.content, fixture.path, error));
    loot.universalEventCrownChance = 1.0;
    loot.universalCrownChance = 1.0;
    int crownChecks = 0;
    // Check eligibility for the Universal crown.
    // Callback time O(1), space O(1).
    loot.mayFindUniversalCrown = [&](Entity) {
        ++crownChecks;
        return true;
    };
    const Entity player = rewardPlayer(world, 1);
    const Entity root = eventMob(world, fixture.content.mobIndex("event_mob"));
    const Entity helper = eventMob(world, fixture.content.mobIndex("event_mob"));
    world.get<MobType>(helper).rarity = Rarity::Apex;
    world.get<UniversalEvent>(helper).root = root;
    world.get<Bounty>(helper).credit(player, 1000000);
    world.add<Dead>(helper, Dead{player});
    const Entity segment = eventMob(world, fixture.content.mobIndex("event_mob"));
    world.get<UniversalEvent>(segment).root = root;
    world.get<Bounty>(segment).credit(player, 1000000);
    world.add<Dead>(segment, Dead{player});
    world.add<Dead>(root, Dead{player});
    int callbacks = 0;
    // Choose who receives the Universal drop.
    // Callback time O(1), space O(1).
    loot.universalRecipients = [&](Entity corpse) {
        CHECK_EQ(corpse, root);
        ++callbacks;
        return std::vector<Entity>{};
    };
    SpatialGrid grid;
    CommandBuffer commands{world};
    EventQueue events;
    Rng rng(1);
    loot.run(world, grid, fixture.content, rng, 0, net::kTickSeconds, commands, events);
    commands.flush();
    Query<DropItem> drops{world};
    int count = 0;
    // Count matching drops.
    // Callback time O(1), space O(1).
    drops.each([&](Entity, DropItem&) { ++count; });
    CHECK_EQ(count, 0);
    CHECK_EQ(callbacks, 1);
    CHECK_EQ(crownChecks, 0);
    CHECK(world.has<LootAwarded>(helper));
    CHECK(world.has<LootAwarded>(segment));
    CHECK(world.has<LootAwarded>(root));
}

// Check that universal event crown checks the qualified account between lives and refuses an
// existing holder.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_event_crown_checks_the_qualified_account_between_lives_and_refuses_an_existing_holder) {
    using namespace flix::testsupport;
    for (const bool alreadyHoldsCrown : {false, true}) {
        // Prepare the test inventory.
        // Callback time O(bytes * log records), space O(bytes).
        Harness h("universal-crown-between-lives", [&](const std::string& path) {
            seedUser(path, "uni_crown", "password7");
            seedUser(path, "uni_watcher", "password7");
            if (alreadyHoldsCrown) {
                seedStack(path, "uni_crown", "petal_champion_crown", Rarity::Universal, 1);
            }
        }, dataDir(), 0);
        if (!h.ready) { CHECK(false); return; }
        NetClient client, watcher;
        CHECK(loginAs(h, watcher, "uni_watcher", "password7"));
        watcher.joinGame(1000, 800, {}, "Watcher");
        // Check whether the client is in the game.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&watcher}, [&] {
            return watcher.status() == NetClient::Status::Playing;
        }));
        CHECK(loginAs(h, client, "uni_crown", "password7"));
        client.joinGame(1000, 800, {}, "Crown Finder");
        // Check whether the client is in the game.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&client, &watcher}, [&] {
            return client.status() == NetClient::Status::Playing;
        }));
        World& world = h.server.world();
        const Entity body = GameServerPeer::bodyOf(h.server, "uni_crown");
        if (body == NULL_ENTITY) { CHECK(false); return; }
        const Entity root = eventMob(world, content().mobIndex("gambler"));
        GameServerPeer::creditUniversal(h.server, root, body, 2.0);
        client.leaveGame();
        // Check whether the player has the expected body.
        // Callback time O(sessions * bytes), space O(1).
        CHECK(h.stepUntil({&client, &watcher}, [&] {
            return GameServerPeer::bodyOf(h.server, "uni_crown") == NULL_ENTITY;
        }));
        const Session* session = GameServerPeer::sessionOf(h.server, "uni_crown");
        if (session == nullptr) { CHECK(false); return; }
        CHECK(session->authenticated());
        CHECK(!session->playing());
        CHECK_EQ(session->lastBody, body);
        CHECK_EQ(session->lastBodyUserId, session->userId);
        CHECK(!world.isAlive(body));
        const net::ConnectionId owner = session->connection;
        CHECK(GameServerPeer::universalRecipients(h.server, root) == std::vector<Entity>{body});

        LootSystem& loot = GameServerPeer::loot(h.server);
        loot.universalEventCrownChance = 1.0;
        loot.universalCrownChance = 0.0;
        CHECK(static_cast<bool>(loot.mayFindUniversalCrown));
        if (!loot.mayFindUniversalCrown) return;
        CHECK_EQ(loot.mayFindUniversalCrown(body), !alreadyHoldsCrown);
        (void)owner;
        const std::string userId = session->userId;
        world.add<Dead>(root, Dead{body});
        h.step(1, {&client, &watcher});
        const auto crown = content().petalIndex(kChampionCrownPetalId);
        // Between lives it can neither race for the Crown nor see it, so the
        // account is paid straight into its bag (LootSystem::banksDownedBody)
        // and nothing is left on the ground.
        int crowns = 0;
        Query<DropItem> drops{world};
        // Count matching drops.
        // Callback time O(1), space O(1).
        drops.each([&](Entity, DropItem& drop) {
            if (drop.configIndex == crown && drop.rarity == Rarity::Universal) ++crowns;
        });
        CHECK_EQ(crowns, 0);
        // One either way: banked for the finder, and never a second for a
        // holder.
        const auto* record = h.server.database().findProgress(userId);
        CHECK(record != nullptr);
        if (record != nullptr) {
            CHECK_EQ(record->itemCount(Rarity::Universal, "petal_" + content().petal(crown).id), 1);
        }
    }
}

// Check that universal server banks qualified rewards and gallery without a bystanders claim.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_server_banks_qualified_rewards_and_gallery_without_a_bystanders_claim) {
    using namespace flix::testsupport;
    // Create the test accounts.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("universal-bank-rewards", [](const std::string& path) {
        seedUser(path, "uni_fighter", "password7");
        seedUser(path, "uni_bystander", "password7");
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient fighterClient, bystanderClient;
    // Connect the player and enter the test world.
    // Callback time O(bytes + T), space O(bytes + S).
    const auto join = [&](NetClient& client, const char* name) {
        if (!connectClient(h, client)) return false;
        client.requestLogin(name, "password7");
        // Check whether the client is signed in.
        // Callback time O(1), space O(1).
        if (!h.stepUntil({&fighterClient, &bystanderClient}, [&] {
                return client.status() == NetClient::Status::LoggedIn;
            })) return false;
        client.joinGame(1920, 1080, {}, name);
        // Check whether the client is in the game.
        // Callback time O(1), space O(1).
        return h.stepUntil({&fighterClient, &bystanderClient}, [&] {
            return client.status() == NetClient::Status::Playing;
        });
    };
    CHECK(join(fighterClient, "uni_fighter"));
    CHECK(join(bystanderClient, "uni_bystander"));
    World& world = h.server.world();
    GameServerPeer::loot(h.server).universalEventCrownChance = 0.0;
    const Entity fighter = bodyNamed(world, "uni_fighter");
    const Entity bystander = bodyNamed(world, "uni_bystander");
    if (fighter == NULL_ENTITY || bystander == NULL_ENTITY) { CHECK(false); return; }
    const std::string fighterId = world.get<PlayerAccount>(fighter).userId;
    const std::string bystanderId = world.get<PlayerAccount>(bystander).userId;
    const double fighterStars = world.get<PlayerProgress>(fighter).stars;
    const double bystanderStars = world.get<PlayerProgress>(bystander).stars;
    const Transform origin = world.get<Transform>(bystander);
    world.get<Transform>(fighter) = Transform{origin.position + Vec2{400, 0}, 0, origin.realm};
    const std::uint16_t gambler = content().mobIndex("gambler");
    const Entity root = eventMob(world, gambler);
    world.get<Transform>(root) = origin;
    const Entity helper = eventMob(world, gambler);
    world.get<MobType>(helper).rarity = Rarity::Apex;
    world.get<UniversalEvent>(helper).root = root;
    const std::uint16_t body = content().mob(content().mobIndex("centipede")).segmentBodyIndex;
    const Entity segment = eventMob(world, body);
    world.get<UniversalEvent>(segment).root = root;
    GameServerPeer::damageAndBankKills(h.server, helper, fighter, 100.0, h.clock + 1);
    GameServerPeer::damageAndBankKills(h.server, segment, fighter, 100.0, h.clock + 2);
    CHECK(world.has<Dead>(helper));
    CHECK(world.has<Dead>(segment));
    // One percent is below the solo floor, even though this flower is next
    // to every drop. It hits first and finishes the kill, but the other
    // flower's 99% earns the same top-dealer announcement as other bosses.
    GameServerPeer::damageAndBankKills(h.server, root, bystander, 0.5, h.clock + 3);
    GameServerPeer::damageAndBankKills(h.server, root, fighter, 99.0, h.clock + 4);
    GameServerPeer::damageAndBankKills(h.server, root, bystander, 0.5, h.clock + 5);
    CHECK(world.has<Dead>(root));
    const auto* record = h.server.database().findProgress(fighterId);
    CHECK(record != nullptr);
    if (record != nullptr) {
        // The qualified fighter's kill enters the gallery as Universal only.
        CHECK_EQ(record->killCount("gambler", Rarity::Universal), 1);
        CHECK_EQ(record->killCount("gambler", Rarity::Apex), 0);
        CHECK_EQ(record->killCount(content().mob(body).id, Rarity::Universal), 0);
        CHECK_EQ(record->stars, fighterStars);
    }
    h.step(1, {&fighterClient, &bystanderClient});
    Query<DropItem, Transform> drops{world};
    std::map<std::pair<std::uint16_t, Rarity>, std::uint32_t> expectedDrops;
    std::map<std::uint16_t, int> byType;
    int onGround = 0;
    // Check each drop against the expected state.
    // Callback time O(log items), space O(1).
    drops.each([&](Entity, DropItem& item, Transform& at) {
        ++onGround;
        CHECK(item.rarity == Rarity::Ultra || item.rarity == Rarity::Super ||
              item.rarity == Rarity::Eternal);
        ++expectedDrops[{item.configIndex, item.rarity}];
        ++byType[item.configIndex];
        CHECK_EQ(item.eligible.size(), std::size_t{1});
        CHECK_EQ(item.eligible.front().body, fighter);
        at = world.get<Transform>(bystander);
    });
    for (const char* id : {"chip", "dice", "domino", "card"}) {
        CHECK_EQ(byType[content().petalIndex(id)], 60);
    }
    const int corruption = byType[content().petalIndex("corruption")];
    // Gambler retains its two independent bonuses: the 100-copy batch and
    // the fixed one-copy reward. Both are Eternal for a Universal event.
    CHECK(corruption == 0 || corruption == 1 || corruption == 100 || corruption == 101);
    CHECK_EQ(onGround, 240 + corruption);
    h.step(2, {&fighterClient, &bystanderClient});
    int unclaimed = 0;
    // Count matching drops.
    // Callback time O(1), space O(1).
    drops.each([&](Entity, DropItem&, Transform& at) {
        ++unclaimed;
        at = world.get<Transform>(fighter);
    });
    CHECK_EQ(unclaimed, onGround);
    h.step(2, {&fighterClient, &bystanderClient});
    for (const auto& [key, count] : expectedDrops) {
        // Check whether the profile reflects the change.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&fighterClient, &bystanderClient}, [&] {
            return fighterClient.profile().stackCount(key.first, key.second) == count;
        }, 100));
        CHECK_EQ(bystanderClient.profile().stackCount(key.first, key.second), 0u);
    }
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&fighterClient, &bystanderClient}, [&] {
        return fighterClient.profile().killCount(gambler, Rarity::Universal) == 1u;
    }, 100));
    CHECK_EQ(bystanderClient.profile().killCount(gambler, Rarity::Universal), 0u);
    CHECK_EQ(fighterClient.profile().killCount(gambler, Rarity::Apex), 0u);
    CHECK_EQ(fighterClient.profile().killCount(body, Rarity::Universal), 0u);
    CHECK_EQ(world.get<PlayerProgress>(fighter).stars, fighterStars);
    CHECK_EQ(world.get<PlayerProgress>(bystander).stars, bystanderStars);
    CHECK_EQ(fighterClient.profile().stars, fighterStars);
    CHECK_EQ(bystanderClient.profile().stars, bystanderStars);
    const auto* bystanderRecord = h.server.database().findProgress(bystanderId);
    CHECK(bystanderRecord != nullptr);
    if (bystanderRecord != nullptr) {
        CHECK_EQ(bystanderRecord->killCount("gambler", Rarity::Universal), 0);
        CHECK_EQ(bystanderRecord->stars, bystanderStars);
    }
    const std::string credited =
        "A Universal Gambler has been defeated by <span style=\"color: #00ff00;\">"
        "@uni_fighter</span> [<span style=\"color: yellow;\">uni_fighter</span>]</b>";
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&fighterClient, &bystanderClient}, [&] {
        return sawText(fighterClient, credited) && sawText(bystanderClient, credited);
    }));
    for (const NetClient* client : {&fighterClient, &bystanderClient}) {
        int defeats = 0;
        for (const ChatLine& line : client->chat()) {
            if (line.text.find("has been defeated") == std::string::npos) continue;
            ++defeats;
            CHECK(line.channel == net::ChatChannel::System);
            CHECK(line.author.empty());
            CHECK_EQ(line.speakerNetId, 0u);
            CHECK_EQ(line.text.find("<b style=\"color: #"), std::size_t{0});
            CHECK(line.text.find(credited) != std::string::npos);
        }
        // Helpers and body segments must not add their own defeat lines.
        CHECK_EQ(defeats, 1);
    }
}

// Check that universal admin cleanup announces only the event root.
// Time O(setup + ticks * tickCost), space O(state).
TEST(universal_admin_cleanup_announces_only_the_event_root) {
    using namespace flix::testsupport;
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("universal-cleanup-announce", [](const std::string& path) {
        seedUser(path, "uni_admin", "password7", true);
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "uni_admin", "password7"));
    client.joinGame(1920, 1080, {}, "Admin");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        return client.status() == NetClient::Status::Playing;
    }));
    World& world = h.server.world();
    const std::uint16_t gambler = content().mobIndex("gambler");
    const Entity root = eventMob(world, gambler);
    const Entity helper = eventMob(world, gambler);
    world.get<MobType>(helper).rarity = Rarity::Apex;
    world.get<UniversalEvent>(helper).root = root;
    const std::uint16_t body = content().mob(content().mobIndex("centipede")).segmentBodyIndex;
    const Entity segment = eventMob(world, body);
    world.get<UniversalEvent>(segment).root = root;

    CHECK(say(h, client, "/admin killall"));
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] {
        return !world.isAlive(root) && !world.isAlive(helper) && !world.isAlive(segment) &&
               sawText(client, "A Universal Gambler has been defeated!</b>");
    }));
    // Check which side wins the encounter.
    // Callback time O(items * bytes), space O(bytes).
    const auto defeats = [&](const std::string& target) {
        // Read the latest chat result.
        // Callback time O(bytes), space O(bytes).
        return std::count_if(client.chat().begin(), client.chat().end(), [&](const ChatLine& line) {
            return line.text.find("A " + target + " has been defeated") != std::string::npos;
        });
    };
    // The command also announces ordinary ambient bosses it clears.
    CHECK_EQ(defeats("Universal Gambler"), 1);
    CHECK_EQ(defeats("Apex Gambler"), 0);
    CHECK_EQ(defeats("Universal " + content().mob(body).name), 0);
}
