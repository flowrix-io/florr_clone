#include "test.h"

#include "server_harness.h"
#include "shared/game/shop.h"

#include <cstdio>

using namespace flix;
using flix::testsupport::awaitProfile;
using flix::testsupport::connectClient;
using flix::testsupport::Harness;
using flix::testsupport::loginNew;
using flix::testsupport::onlyPlayer;

// Kill coins: the shop's second currency, paid for eternal-and-better kills
// and spent five at a time on a roll for one random petal.

namespace {

/// Writes an account holding `coins` kill coins straight into the database.
void seedCoins(const std::string& path, const std::string& username, double coins) {
    Database db;
    std::string error;
    db.load(path, error);
    db.setPasswordCost(4);
    const CreateResult created = db.createUser(username, "password7");
    if (!created.ok()) return;
    db.progress(created.account->id).killCoins = coins;
    db.markDirty();
    db.save();
}

bool awaitShopAnswer(Harness& h, NetClient& client, ShopOutcome& out) {
    if (!h.stepUntil({&client}, [&] { return client.shopOutcome().pending; }, 200)) return false;
    out = client.shopOutcome();
    client.shopOutcome().pending = false;
    return true;
}

} // namespace

TEST(only_eternal_and_better_kills_pay_kill_coins) {
    CHECK_EQ(killCoinsForKill(Rarity::Common), 0);
    CHECK_EQ(killCoinsForKill(Rarity::Super), 0);
    CHECK(killCoinsForKill(Rarity::Eternal) > 0);
    CHECK(killCoinsForKill(Rarity::Apex) > killCoinsForKill(Rarity::Eternal));
    CHECK(killCoinsForKill(Rarity::Universal) > killCoinsForKill(Rarity::Apex));
}

TEST(kill_coin_odds_fall_with_every_tier_and_sum_to_a_hundred) {
    double total = 0.0;
    for (std::size_t i = 0; i < kKillCoinRollOdds.size(); ++i) {
        CHECK(kKillCoinRollOdds[i] > 0.0);
        if (i > 0) CHECK(kKillCoinRollOdds[i] < kKillCoinRollOdds[i - 1]);
        total += kKillCoinRollOdds[i];
    }
    CHECK_NEAR(total, 100.0, 1e-9);
}

TEST(a_kill_coin_roll_lands_on_a_sellable_petal_at_a_tier_it_comes_at) {
    // The shipped petals, whatever an earlier case left in content().
    std::string error;
    CHECK(loadContent(flix::testsupport::dataDir(), error));
    Rng rng(12345);
    std::array<int, kLadderRarityCount> byTier{};
    constexpr int kRolls = 20000;
    for (int i = 0; i < kRolls; ++i) {
        const KillCoinRoll roll = rollKillCoinPetal(rng);
        CHECK(roll.petalIndex != kNoPetal);
        if (roll.petalIndex == kNoPetal) return;
        CHECK(petalSellable(roll.petalIndex));
        CHECK(petalComesAt(content().petal(roll.petalIndex), roll.rarity));
        CHECK(rarityIndex(roll.rarity) < kLadderRarityCount);
        ++byTier[static_cast<std::size_t>(rarityIndex(roll.rarity))];
    }
    // Rarer the higher it goes: common is the most frequent tier and apex
    // the least, by a wide margin.
    CHECK(byTier.front() > byTier[static_cast<std::size_t>(rarityIndex(Rarity::Legendary))]);
    CHECK(byTier[static_cast<std::size_t>(rarityIndex(Rarity::Legendary))] >
          byTier[static_cast<std::size_t>(rarityIndex(Rarity::Super))]);
    CHECK(byTier.back() < byTier.front() / 20);
}

TEST(kill_coins_round_trip_through_the_database) {
    const std::string path = flix::testsupport::tempPath("kill-coins-json");
    std::remove(path.c_str());
    seedCoins(path, "hoarder", 42);
    Database db;
    std::string error;
    CHECK(db.load(path, error));
    const Account* account = db.findUser("hoarder");
    CHECK(account != nullptr);
    if (account == nullptr) return;
    const PlayerRecord* record = db.findProgress(account->id);
    CHECK(record != nullptr);
    if (record != nullptr) CHECK_EQ(record->killCoins, 42.0);
}

TEST(a_kill_coin_roll_spends_five_and_gives_the_petal_it_names) {
    Harness h("kill-coin-roll", [](const std::string& path) { seedCoins(path, "roller", 12); });
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("roller", "password7");
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));
    CHECK(awaitProfile(h, client, [](const Profile& p) { return p.killCoins == 12; }));

    for (const double left : {7.0, 2.0}) {
        client.requestRollKillCoins();
        ShopOutcome answer;
        CHECK(awaitShopAnswer(h, client, answer));
        CHECK(answer.killCoinRoll);
        CHECK(answer.ok);
        CHECK(answer.petalIndex != kNoPetal);
        if (!answer.ok || answer.petalIndex == kNoPetal) return;
        CHECK(awaitProfile(h, client, [&](const Profile& p) {
            return p.killCoins == left && p.stackCount(answer.petalIndex, answer.rarity) > 0;
        }));
    }

    // Two left: not enough for a third, and nothing is taken for asking.
    client.requestRollKillCoins();
    ShopOutcome refused;
    CHECK(awaitShopAnswer(h, client, refused));
    CHECK(refused.killCoinRoll);
    CHECK(!refused.ok);
    CHECK_EQ(refused.message, std::string("Not enough Kill Coins."));
    h.step(10, {&client});
    CHECK_EQ(client.profile().killCoins, 2.0);
}

TEST(killing_an_eternal_mob_pays_kill_coins) {
    Harness h("kill-coin-credit");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "coinhunter", "password7"));
    client.joinGame(1280, 720);
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    // As killing_a_mob_credits_the_ledger_and_pays_its_stars does it: a mob
    // in the flower's realm, parked on it at one health.
    World& world = h.server.world();
    const Entity player = onlyPlayer(world);
    CHECK(player != NULL_ENTITY);
    if (player == NULL_ENTITY) return;
    const Realm realm = world.get<Transform>(player).realm;
    Entity mob = NULL_ENTITY;
    Query<MobTag, MobType, Transform> mobs{world};
    Query<PetalInstance, Transform> petals{world};
    const bool armed = h.stepUntil({&client}, [&] {
        mob = NULL_ENTITY;
        mobs.each([&](Entity e, MobTag&, MobType&, Transform& at) {
            if (mob == NULL_ENTITY && at.realm == realm) mob = e;
        });
        bool anyPetal = false;
        petals.each([&](Entity, PetalInstance&, Transform&) { anyPetal = true; });
        return mob != NULL_ENTITY && anyPetal;
    }, 600);
    CHECK(armed);
    if (!armed) return;

    const std::uint16_t mobIndex = world.get<MobType>(mob).configIndex;
    world.get<MobType>(mob).rarity = Rarity::Eternal;
    if (world.has<Armor>(mob)) world.get<Armor>(mob).amount = 0.0;

    const bool credited = h.stepUntil({&client}, [&] {
        if (client.profile().killCount(mobIndex, Rarity::Eternal) > 0) return true;
        if (!world.isAlive(mob) || world.has<Dead>(mob)) return false;
        world.get<Transform>(mob).position = world.get<Transform>(player).position;
        world.get<Health>(mob).max = 1.0;
        world.get<Health>(mob).current = 1.0;
        world.get<Health>(mob).invulnerableUntilMillis = 0;
        world.get<Health>(player).current = world.get<Health>(player).max;
        return false;
    }, 200);
    CHECK(credited);
    if (!credited) return;
    CHECK_EQ(client.profile().killCoins, static_cast<double>(killCoinsForKill(Rarity::Eternal)));
}
