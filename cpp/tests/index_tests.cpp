// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"

#include <algorithm>
#include <cstdint>
#include <random>
#include <vector>

#include "client/inventory.h"
#include "server/loot_eligibility.h"
#include "server/systems/spawn_census.h"
#include "shared/game/terrain.h"
#include "shared/core/integer_sort.h"
#include "shared/ecs/components/bounty.h"

using namespace flix;

// Check that inventory counts follow additions deletions and copies.
// Time O(T), space O(S) (including apply() and subtractStaged()).
TEST(inventory_counts_follow_additions_deletions_and_copies) {
    Inventory bag;
    bag.apply({{5, Rarity::Epic, {8}}, {9, Rarity::Rare, {0}}, {5, Rarity::Epic, {12}}});
    CHECK_EQ(bag.size(), 2u);
    CHECK_EQ(bag.count(5, Rarity::Epic), 12u);
    CHECK_EQ(bag.count(5, Rarity::Rare), 0u);
    CHECK_EQ(bag.count(65535, Rarity::Common), 0u);

    Inventory crafting = bag;
    crafting.subtractStaged(5, Rarity::Epic, 20);
    CHECK_EQ(crafting.count(5, Rarity::Epic), 0u);
    CHECK_EQ(bag.count(5, Rarity::Epic), 12u);
    bag.apply({{5, Rarity::Epic, {}}, {9, Rarity::Rare, {7}}});
    CHECK_EQ(bag.size(), 1u);
    CHECK_EQ(bag.count(5, Rarity::Epic), 0u);
    CHECK_EQ(bag.count(9, Rarity::Rare), 7u);
    bag.apply({{9, Rarity::Rare, {}}});
    CHECK(bag.empty());
}

// Check that inventory keeps legacy stack positions when a group changes twice.
// Time O(stacks + T), space O(stacks + S) (including push_back() and apply()).
TEST(inventory_keeps_legacy_stack_positions_when_a_group_changes_twice) {
    Inventory bag;
    bag.push_back({6, Rarity::Common, 20});
    bag.push_back({7, Rarity::Common, 10});
    bag.push_back({6, Rarity::Common, 30});
    bag.push_back({6, Rarity::Epic, 1});
    bag.apply({{6, Rarity::Common, {2}},
               {8, Rarity::Rare, {4}},
               {6, Rarity::Common, {0, 7}},
               {7, Rarity::Common, {}},
               {9, Rarity::Rare, {5}}});

    std::vector<int> ids;
    std::vector<int> counts;
    for (const auto& stack : bag) {
        ids.push_back(stack.petalIndex);
        counts.push_back(stack.count);
    }
    CHECK((ids == std::vector<int>{6, 6, 8, 6, 9}));
    CHECK((counts == std::vector<int>{0, 1, 4, 7, 5}));
    CHECK_EQ(bag.count(6, Rarity::Common), 0u);
    CHECK_EQ(bag.count(6, Rarity::Epic), 1u);
    bag.apply({{6, Rarity::Common, {}}, {6, Rarity::Common, {11}}});
    CHECK_EQ(bag.count(6, Rarity::Common), 11u);
    CHECK_EQ(bag.size(), 4u);
}

// Check that snapshot key order matches numeric order across reused buffers.
// Time O(n log n), space O(items + log rows + keys) (amortized).
TEST(snapshot_key_order_matches_numeric_order_across_reused_buffers) {
    std::mt19937_64 random(72);
    std::vector<std::uint32_t> rows, scratch;
    std::vector<std::uint64_t> packed, packedScratch;
    for (unsigned size : {0, 1, 127, 128, 129, 16384, 200, 16}) {
        rows.clear();
        packed.clear();
        for (unsigned i = 0; i < size; ++i) {
            rows.push_back(i % 2 ? static_cast<std::uint32_t>(random()) : 7u);
            packed.push_back(((random() & 0xff0000000full) << 24) | i);
        }
        auto sortedRows = rows;
        auto sortedKeys = packed;
        std::sort(sortedRows.begin(), sortedRows.end());
        std::sort(sortedKeys.begin(), sortedKeys.end());
        sortUnsigned(rows, scratch);
        sortUnsigned<3>(packed, packedScratch);
        CHECK(rows == sortedRows);
        CHECK(packed == sortedKeys);
        sortUnsigned<3>(packed, packedScratch);
        CHECK(packed == sortedKeys);
    }
}

// Check that bounty index survives respawn merging reset and reuse.
// Time O(contributors), space O(contributors).
TEST(bounty_index_survives_respawn_merging_reset_and_reuse) {
    Bounty ledger;
    for (Entity i = 1; i <= 32; ++i)
        ledger.credit(i, static_cast<double>(i));
    ledger.credit(31, 4);
    ledger.transferCredit(31, 2);
    CHECK_EQ(ledger.contributors().size(), 31u);
    CHECK_EQ(ledger.contributors()[1].player, 2u);
    CHECK_EQ(ledger.damageBy(2), 37.0);
    CHECK_EQ(ledger.damageBy(31), 0.0);
    ledger.transferCredit(32, 42);
    ledger.credit(42, 1);
    CHECK_EQ(ledger.damageBy(42), 33.0);
    ledger.replaceContributors({});
    CHECK_EQ(ledger.damageBy(2), 0.0);
    ledger.credit(2, 5);
    CHECK_EQ(ledger.damageBy(2), 5.0);
    CHECK_EQ(ledger.contributors().size(), 1u);
}

// Check that crowded squad ties keep first hit order and pay split owners once.
// Time O(items + T), space O(S) (including selectLootRecipients()).
TEST(crowded_squad_ties_keep_first_hit_order_and_pay_split_owners_once) {
    SquadEntityIndex squads;
    std::vector<Bounty::Share> hits;
    for (unsigned i = 0; i < 80; ++i) {
        const Entity body = i * 3 + 1;
        const auto owner = static_cast<net::ConnectionId>(i * 2 + 1);
        squads.groups.push_back({{body, owner}, {body + 1, owner}, {body + 2, owner + 1}});
        for (Entity id = body; id < body + 3; ++id)
            squads.group[id] = i;
        hits.push_back({body, 8});
        hits.push_back({body + 1, 10});
    }
    std::vector<Entity> paid;
    selectLootRecipients(hits, 5, &squads, paid, 9.0);
    CHECK((paid == std::vector<Entity>{2, 3, 5, 6, 8}));
    selectLootRecipients(hits, 5, &squads, paid, 9.01);
    CHECK(paid.empty());
}

// Check that band census tracks swaps transformations and recycled entities.
// Time O(T), space O(S) (including removeIf() and clear()).
TEST(band_census_tracks_swaps_transformations_and_recycled_entities) {
    BandCensus census;
    const auto a = makeEntity(1, 1);
    const auto b = makeEntity(1, 2);
    census.add({a, {}, 2, 7});
    census.add({b, {}, 1, 7});
    census.add({3, {}, 2, 7});
    census.add({4, {}, 1, 8});
    CHECK_EQ(census.count(2, 7), 2);
    census.remove(a);
    census.remove(a);
    census.transform(4, 5, 7);
    CHECK_EQ(census.count(1, 7), 2);
    CHECK_EQ(census.count(1, 8), 0);
    CHECK_EQ(census.count(2, 7), 1);
    // Select rows belonging to the first zone.
    // Callback time O(1), space O(1).
    census.removeIf([](const auto& row) { return row.zone == 1; });
    CHECK_EQ(census.count(1, 7), 0);
    census.remove(3);
    CHECK(census.begin() == census.end());
    census.clear();
    CHECK_EQ(census.count(2, 7), 0);
}

// Check that spawn spacing matches circle distances across cells and realms.
// Time O(n), space O(S + candidates) (including add() and occupied()).
TEST(spawn_spacing_matches_circle_distances_across_cells_and_realms) {
    Terrain terrain;
    SpawnSpacing spacing;
    spacing.reset(terrain);
    std::mt19937 random(222);
    // Find the point at these coordinates.
    // Callback time O(1), space O(1).
    const auto point = [&]() { return Vec2{double(random() % 60000), double(random() % 60000)}; };
    std::vector<SpatialGrid::FiledCircle> samples;
    for (int i = 0; i < 1200; ++i) {
        samples.push_back({point(), double(random() % 600)});
        spacing.add(Realm::Overworld, samples.back().position, samples.back().radius);
    }
    for (int i = 0; i < 1000; ++i) {
        const auto at = point();
        const double radius = random() % 100;
        // Check the entry against the requested radius and position.
        // Callback time O(1), space O(1).
        const bool expected = std::any_of(samples.begin(), samples.end(), [&](const auto& sample) {
            const double reach = radius + sample.radius + 20;
            return distanceSq(at, sample.position) < reach * reach;
        });
        CHECK_EQ(spacing.occupied(Realm::Overworld, at, radius, 20), expected);
    }
    CHECK(!spacing.occupied(Realm::Arena, samples[0].position, 1, 0));
    spacing.reset(terrain);
    CHECK(!spacing.occupied(Realm::Overworld, samples[0].position, 1, 0));
    spacing.add(Realm::Overworld, {1024, 1024}, 10);
    CHECK(!spacing.occupied(Realm::Overworld, {1044, 1024}, 5, 5));
    CHECK(spacing.occupied(Realm::Overworld, {1043, 1024}, 5, 5));
}

// Check that spatial buckets reuse storage without leaking between realms or ticks.
// Time O(T), space O(S) (including insert() and queryOverlapping()).
TEST(spatial_buckets_reuse_storage_without_leaking_between_realms_or_ticks) {
    SpatialGrid grid(100);
    std::vector<Entity> hits;
    const Vec2 start{50, 50};
    grid.insert(1, Realm::Overworld, start, 1);
    grid.queryOverlapping(Realm::Overworld, start, 1, hits);
    CHECK_EQ(hits.size(), 1u);
    const auto capacity = grid.reservedEntries();

    // The new cell can reuse the same pool slot as the old one.
    grid.clear();
    grid.insert(2, Realm::Arena, start, 1);
    grid.query(Realm::Overworld, start, 1, hits);
    CHECK(hits.empty());
    grid.queryOverlapping(Realm::Overworld, start, 1, hits);
    CHECK(hits.empty());
    grid.queryOverlapping(Realm::Arena, start, 1, hits);
    CHECK(hits == std::vector<Entity>{2});

    for (int i = 1; i < 100; ++i) {
        grid.clear();
        grid.insert(3, Realm::Overworld, {start.x + i * 100, start.y}, 1);
        grid.query(Realm::Overworld, start, 1, hits);
        CHECK(hits.empty());
        CHECK_EQ(grid.reservedEntries(), capacity);
    }
    grid.sizeToRealms(Terrain{});
    grid.query(Realm::Overworld, start, 10000, hits);
    CHECK(hits.empty());
}

// Check that spatial splits refresh after each insert and clear.
// Time O(n), space O(n + S).
TEST(spatial_splits_refresh_after_each_insert_and_clear) {
    SpatialGrid grid;
    std::vector<Entity> hits;
    const Vec2 point{310, 310};
    for (Entity id = 1; id <= 64; ++id) {
        grid.insert(id, Realm::Overworld, point, 2);
        grid.queryOverlapping(Realm::Overworld, point, 1, hits);
        CHECK_EQ(hits.size(), id);
        CHECK(!hits.empty() && hits.back() == id);
    }
    grid.clear();
    grid.insert(99, Realm::Overworld, point, 2);
    grid.queryOverlapping(Realm::Overworld, point, 1, hits);
    CHECK(hits == std::vector<Entity>{99});
}

// Check that spatial candidate only queries keep order and deduplicate.
// Time O(T), space O(S) (including insert() and queryRect()).
TEST(spatial_candidate_only_queries_keep_order_and_deduplicate) {
    SpatialGrid grid(100, SpatialGrid::Storage::CandidatesOnly);
    std::vector<Entity> hits;
    grid.insert(1, Realm::Overworld, {100, 100}, 10);
    grid.insert(2, Realm::Overworld, {102, 102}, 1);
    grid.insert(1, Realm::Overworld, {103, 103}, 1);
    grid.queryRect(Realm::Overworld, {0, 0}, {200, 200}, hits);
    CHECK((hits == std::vector<Entity>{1, 2}));
    grid.clear();
    grid.insert(3, Realm::Overworld, {190, 190}, 1);
    CHECK(grid.filedCircle(3) == nullptr);
    grid.queryOverlapping(Realm::Overworld, {120, 120}, 1, hits);
    CHECK(hits == std::vector<Entity>{3});
}
