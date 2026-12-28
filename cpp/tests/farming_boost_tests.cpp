// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "test.h"
#include "server_harness.h"

#include "server/farming_boost.h"

using namespace flix;

namespace {

// Wall time advances independently of simulation ticks, including while signed out.
std::int64_t wallMillis;

int shopTime(testsupport::Harness& h, NetClient& client, const char* action) {
    const auto revision = client.adminTools("shop")["revision"].asDouble();
    Json request = Json::object();
    request["kind"] = "shop";
    request["action"] = action;
    client.requestAdminTools(request);
    const bool answered = h.stepUntil({&client}, [&] {
        return client.adminTools("shop")["revision"].asDouble() > revision;
    });
    const Json& reply = client.adminTools("shop");
    CHECK(answered && reply["ok"].asBool());
    return reply["boostRemainingMillis"].asInt(-1);
}

} // namespace

TEST(shop_farming_boost_is_one_hour_per_activation_across_logins) {
    using namespace flix::testsupport;
    Harness h("shop-boost", {}, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    wallMillis = 1'800'002'345'678;
    GameServerPeer::setDatabaseClock(h.server, [] { return wallMillis; });
    NetClient client;
    CHECK(loginNew(h, client, "farmer", "password7"));
    CHECK_EQ(shopTime(h, client, "status"), 0);
    CHECK_EQ(shopTime(h, client, "activate_boost"), 3'600'000);
    CHECK_EQ(client.boost().countdown(), "60:00");

    const auto* account = h.server.database().findUser("farmer");
    if (!account) { CHECK(false); return; }
    const auto saved = Json::parseOrNull(h.server.database().progressText(account->id));
    CHECK_EQ(parsePlayerRecord(saved).farmBoostUntilMillis, wallMillis + 3'600'000);
    wallMillis += 600'000;
    CHECK_EQ(shopTime(h, client, "activate_boost"), 3'000'000);
    client.logout();
    h.step(2, {&client});
    CHECK_EQ(client.boost().remainingSeconds(), 0);

    NetClient other, back;
    CHECK(loginNew(h, other, "neighbor", "password7"));
    CHECK_EQ(shopTime(h, other, "status"), 0);
    wallMillis += 1'200'000;
    CHECK(loginAs(h, back, "farmer", "password7"));
    CHECK_EQ(shopTime(h, back, "status"), 1'800'000);
    wallMillis += 1'799'999;
    CHECK_EQ(shopTime(h, back, "activate_boost"), 1);
    ++wallMillis;
    CHECK_EQ(shopTime(h, back, "status"), 0);
    CHECK_EQ(shopTime(h, back, "activate_boost"), 3'600'000);
}

TEST(shop_farming_boost_gates_kills_and_pickups_at_the_deadline) {
    using namespace flix::testsupport;
    Harness h("boost-loot", {}, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    wallMillis = 1'800'002'345'678;
    GameServerPeer::setDatabaseClock(h.server, [] { return wallMillis; });
    NetClient client;
    CHECK(loginNew(h, client, "picker", "password7"));
    client.joinGame(1280, 720);
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));
    World& world = h.server.world();
    const Entity player = GameServerPeer::bodyOf(h.server, "picker");
    if (player == NULL_ENTITY) { CHECK(false); return; }
    const auto killSuper = [&] {
        const Entity mob = world.create();
        world.add<MobTag>(mob);
        MobType type;
        type.configIndex = content().mobIndex("bee");
        type.rarity = Rarity::Super;
        world.add<MobType>(mob, type);
        const Transform at = world.get<Transform>(player);
        world.add<Transform>(mob, at);
        world.add<Body>(mob, Body{20, 1});
        world.add<Faction>(mob, Faction{Team::Hostiles, false});
        world.add<Health>(mob, Health{100, 100});
        world.add<Bounty>(mob);
        GameServerPeer::damageAndBankKills(h.server, mob, player, 100, h.clock);
        CHECK(world.has<Dead>(mob));
        h.step(10, {&client});
    };
    const auto rose = content().petalIndex("rose");
    const auto collectRose = [&] {
        const auto rare = client.profile().stackCount(rose, Rarity::Rare);
        const auto common = client.profile().stackCount(rose, Rarity::Common);
        const Transform at = world.get<Transform>(player);
        GameServerPeer::loot(h.server).spawnDrop(world, rose, Rarity::Rare, at.position, at.realm, {player});
        CHECK(h.stepUntil({&client}, [&] {
            return client.profile().stackCount(rose, Rarity::Rare) == rare + 1;
        }));
        return client.profile().stackCount(rose, Rarity::Common) - common;
    };
    killSuper();
    CHECK(!client.boost().multiplier);
    CHECK_EQ(collectRose(), 0u);
    CHECK_EQ(shopTime(h, client, "activate_boost"), 3'600'000);
    killSuper();
    CHECK_NEAR(client.boost().multiplier.value_or(0), 1.015, 1e-6);
    wallMillis += 3'599'999;
    CHECK_EQ(collectRose(), 13u); // 0.015 rare = 13.5 common
    ++wallMillis;
    CHECK_EQ(collectRose(), 0u); // the pickup pass runs before boost maintenance
    CHECK(!client.boost().multiplier);
    CHECK_EQ(client.boost().remainingSeconds(), 0);
    CHECK_EQ(shopTime(h, client, "activate_boost"), 3'600'000);
    CHECK(h.stepUntil({&client}, [&] { return client.boost().multiplier == 1.0; }));
    CHECK_EQ(collectRose(), 0u);
}

// Check that farming boost rewards movement and standing still costs the same amount.
// Time O(bytes), space O(bytes).
TEST(farming_boost_rewards_movement_and_standing_still_costs_the_same_amount) {
    farm_boost::State state;
    farm_boost::tick(state, {0, 0}, 0, 0);
    farm_boost::onKill(state, Rarity::Super, 1000);
    CHECK_NEAR(state.boost, 1.015, 1e-9);
    farm_boost::onKill(state, Rarity::Super, 21000);
    CHECK_NEAR(state.boost, 1.0, 1e-9);
    farm_boost::tick(state, {512, 0}, 22000, 0);
    farm_boost::onKill(state, Rarity::Ultra, 22000);
    CHECK_NEAR(state.boost, 1.0015, 1e-9);
}

// Check that switching split halves is not movement but walking as either is.
// Time O(bytes), space O(bytes).
TEST(farming_boost_takes_a_splitters_two_halves_as_one_person) {
    farm_boost::State state;
    farm_boost::tick(state, {0, 0}, 0, 0, 1);
    // Back and forth between two parked halves far apart, for a minute.
    for (int i = 1; i <= 60; ++i) {
        const bool other = i % 2 == 1;
        farm_boost::tick(state, other ? Vec2{3000, 0} : Vec2{0, 0}, i * 1000.0, 0, other ? 2 : 1);
    }
    CHECK_NEAR(state.lastMove, 0.0, 1e-9);
    farm_boost::onKill(state, Rarity::Super, 60000);
    CHECK_NEAR(state.boost, 1.0, 1e-9);
    // Half the way as one and half as the other is one walk.
    farm_boost::tick(state, {300, 0}, 61000, 0, 1);
    CHECK_NEAR(state.lastMove, 0.0, 1e-9);
    farm_boost::tick(state, {3000, 0}, 62000, 0, 2);
    farm_boost::tick(state, {3300, 0}, 63000, 0, 2);
    CHECK_NEAR(state.lastMove, 63000.0, 1e-9);
}

// Check that farming boost counts boss damage as activity and only expires bonuses.
// Time O(bytes), space O(bytes).
TEST(farming_boost_counts_boss_damage_as_activity_and_only_expires_bonuses) {
    farm_boost::State state;
    state.boost = 3.0;
    state.lastKill = 0;
    constexpr double minute = 60000;
    farm_boost::tick(state, {}, 4 * minute, 100);
    CHECK_EQ(state.boost, 3.0);
    farm_boost::tick(state, {}, 8 * minute, 100);
    CHECK_EQ(state.boost, 2.0);
    farm_boost::tick(state, {}, 9 * minute, 100);
    CHECK_EQ(state.boost, 1.0);
    state.boost = 0.5;
    farm_boost::tick(state, {}, 15 * minute, 100);
    CHECK_EQ(state.boost, 0.5);
}

// Check that farming boost splits fractional drops and keeps common remainders per account.
// Time O(iterations), space O(iterations).
TEST(farming_boost_splits_fractional_drops_and_keeps_common_remainders_per_account) {
    farm_boost::State alice, bob;
    alice.boost = 1.5;
    const auto loot = farm_boost::boostedDrop(alice, Rarity::Ultra);
    CHECK_EQ(loot.size(), 2u);
    if (loot.size() != 2) return;
    CHECK(loot[0] == std::make_pair(Rarity::Ultra, 1));
    CHECK(loot[1] == std::make_pair(Rarity::Mythic, 15));

    alice.boost = bob.boost = 0.5;
    CHECK(farm_boost::boostedDrop(alice, Rarity::Common).empty());
    CHECK(farm_boost::boostedDrop(bob, Rarity::Common).empty());
    const auto next = farm_boost::boostedDrop(alice, Rarity::Common);
    CHECK_EQ(next.size(), 1u);
    if (!next.empty()) CHECK(next.front() == std::make_pair(Rarity::Common, 1));
    CHECK_EQ(bob.commonCarry, 0.5);
}
