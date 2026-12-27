// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "client/ui/menus.h"
#include "client/ui/text_select.h"
#include "fixture_content.h"
#include "render_rig.h"
#include "server_harness.h"
#include "server/collection_ranks.h"
#include "server/systems/npcs.h"
#include "shared/game/kill_coins.h"
#include "shared/game/npc.h"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace flix;
using flix::testsupport::awaitProfile;
using flix::testsupport::connectClient;
using flix::testsupport::dataDir;
using flix::testsupport::fixtureDoor;
using flix::testsupport::fixtureMap;
using flix::testsupport::fixtureNpc;
using flix::testsupport::Harness;
using flix::testsupport::loginNew;
using flix::testsupport::onlyPlayer;
using flix::testsupport::removeDataDir;
using flix::testsupport::stageDataDir;

// Kill coins: the second currency, paid for eternal-and-better kills and
// spent five at a time on a roll for one random petal -- at the Bounty Keeper,
// the NPC whose menu the roll is, and nowhere else.

namespace {

/// Writes an account holding `coins` kill coins straight into the database.
/// Set up the coins.
/// Time O(T), space O(S) (including load() and createUser()).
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

// Wait for the roll answer.
// Time O(T), space O(S) (including stepUntil()).
bool awaitRollAnswer(Harness& h, NetClient& client, KillCoinOutcome& out) {
    // Check for a roll result.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.killCoinOutcome().pending; }, 200)) return false;
    out = client.killCoinOutcome();
    client.killCoinOutcome().pending = false;
    return true;
}

/// A 24x24 walled field with one door and the Bounty Keeper a cell and a
/// half east of it.
/// Get the keeper world.
/// Time O(T), space O(S) (including fixtureMap() and fixtureDoor()).
std::string keeperWorld(const std::string& name) {
    const double cell = kTileSize;
    const std::string map = fixtureMap(
        24, 24, fixtureDoor("meadow", "Meadow", cell * 2, cell * 2, cell, cell, true, 0.0),
        std::string(), std::string(), {}, {}, {},
        fixtureNpc(cell * 3.5, cell * 2.5, "bounty_keeper", "common"));
    const std::string dir = stageDataDir(name, {{"meadow", map}});
    if (dir.empty()) return {};
    // This fixture needs a Keeper even when the live maps don't offer rolls.
    Json mobs = testsupport::shippedJson("mobs.json");
    auto& keeper = mobs["bounty_keeper"];
    keeper["name"] = kKillCoinNpcName;
    keeper["health"] = 150;
    keeper["xp"] = test::neutralXp();
    keeper["noEggDrop"] = true;
    keeper["npc"]["service"] = "kill_coins";
    keeper["npc"]["still"] = true;
    CHECK(mobs.writeFile(dir + "/mobs.json"));
    return dir;
}

/// The Bounty Keeper standing in `world`, or NULL_ENTITY.
/// Find the keeper in the selected area.
/// Time O(entities), space O(1).
Entity keeperIn(World& world) {
    Entity found = NULL_ENTITY;
    Query<NpcTag, Npc> npcs{world};
    // Find the matching NPC.
    // Callback time O(1), space O(1).
    npcs.each([&](Entity e, NpcTag&, Npc& npc) {
        if (npc.service == NpcService::KillCoins) found = e;
    });
    return found;
}

/// Puts the one flower `gap` off the Bounty Keeper's skin, wherever its
/// cruise has taken it, and lets the server see it there.
/// Set up the stand off.
/// Time O(n^2), space O(S) (including keeperIn() and onlyPlayer()).
void standOff(Harness& h, NetClient& client, double gap) {
    World& world = h.server.world();
    const Entity keeper = keeperIn(world);
    const Entity player = onlyPlayer(world);
    if (keeper == NULL_ENTITY || player == NULL_ENTITY) return;
    const Vec2 at = world.get<Transform>(keeper).position;
    world.get<Transform>(player).position = at + Vec2{world.get<Body>(keeper).radius + gap, 0.0};
    h.step(1, {&client});
}

// Make sure the shipped game data is loaded.
// Time O(T), space O(S) (including loadContent() and dataDir()).
bool ensureShippedContent() {
    std::string error;
    return loadContent(dataDir(), error);
}

// Join the game as the selected player.
// Time O(bytes + T), space O(bytes + S).
bool joinAs(Harness& h, NetClient& client, const char* name) {
    if (!connectClient(h, client)) return false;
    client.requestLogin(name, "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; })) {
        return false;
    }
    client.joinGame(1920, 1080, {}, name);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                       200);
}

} // namespace

// Check that only eternal and better kills pay kill coins.
// Time O(1), space O(1).
TEST(only_eternal_and_better_kills_pay_kill_coins) {
    CHECK_EQ(killCoinsForKill(Rarity::Common), 0);
    CHECK_EQ(killCoinsForKill(Rarity::Super), 0);
    CHECK(killCoinsForKill(Rarity::Eternal) > 0);
    CHECK(killCoinsForKill(Rarity::Apex) > killCoinsForKill(Rarity::Eternal));
    CHECK(killCoinsForKill(Rarity::Universal) > killCoinsForKill(Rarity::Apex));
}

// Check that kill coin odds fall with every tier and sum to a hundred.
// Time O(1), space O(1).
TEST(kill_coin_odds_fall_with_every_tier_and_sum_to_a_hundred) {
    double total = 0.0;
    for (std::size_t i = 0; i < kKillCoinRollOdds.size(); ++i) {
        CHECK(kKillCoinRollOdds[i] > 0.0);
        if (i > 0) CHECK(kKillCoinRollOdds[i] < kKillCoinRollOdds[i - 1]);
        total += kKillCoinRollOdds[i];
    }
    CHECK_NEAR(total, 100.0, 1e-9);
}

// Check that a kill coin roll lands on a sellable petal at a tier it comes at.
// Time O(T), space O(S) (including loadContent() and dataDir()).
TEST(a_kill_coin_roll_lands_on_a_sellable_petal_at_a_tier_it_comes_at) {
    // The shipped petals, whatever an earlier case left in content().
    std::string error;
    CHECK(loadContent(flix::testsupport::dataDir(), error));
    DropTables drops;
    CHECK(drops.load(content(), testsupport::dataFile("mob_drops.json"), error));
    const KillCoinPool pool = buildKillCoinPool(drops);
    Rng rng(12345);
    std::array<int, kLadderRarityCount> byTier{};
    constexpr int kRolls = 20000;
    for (int i = 0; i < kRolls; ++i) {
        const KillCoinRoll roll = rollKillCoinPetal(rng, pool);
        CHECK(roll.petalIndex != kNoPetal);
        if (roll.petalIndex == kNoPetal) return;
        CHECK(petalSellable(roll.petalIndex));
        CHECK(petalComesAt(content().petal(roll.petalIndex), roll.rarity));
        CHECK(rarityIndex(roll.rarity) < kLadderRarityCount);
        ++byTier[static_cast<std::size_t>(rarityIndex(roll.rarity))];
    }
    for (std::size_t i = 0; i < byTier.size(); ++i) {
        const double chance = kKillCoinRollOdds[i] / 100.0;
        const double deviation = std::sqrt(kRolls * chance * (1.0 - chance));
        CHECK_NEAR(byTier[i], kRolls * chance, 5.0 * deviation);
    }
}

TEST(kill_coin_rolls_favour_frequent_drops_within_the_same_tier) {
    const std::string dir = testsupport::tempDir("kill-coin-weights");
    const test::FixtureContent fixture(dir, R"({
        "bee": {"name":"Bee", "health":10, "noEggDrop":true},
        "ant": {"name":"Ant", "health":10, "noEggDrop":true, "spawn_weight":0.5}
    })", R"({
        "often": {"name":"Often", "damage":1, "health":1, "size":1},
        "seldom": {"name":"Seldom", "damage":1, "health":1, "size":1},
        "unlisted": {"name":"Unlisted", "damage":1, "health":1, "size":1}
    })");
    CHECK(fixture.loaded());
    if (!fixture.loaded()) return;
    const std::string path = dir + "/mob_drops.json";
    CHECK(testsupport::writeText(path, R"({
        "bee": {"drops":[
            {"itemType":"often", "rarity":"common", "probability":0.6},
            {"itemType":"seldom", "rarity":"common", "probability":0.2}
        ]},
        "ant": {"drops":[
            {"itemType":"often", "rarity":"common", "probability":0.4, "bonus":true}
        ]}
    })"));
    DropTables drops;
    std::string error;
    CHECK(drops.load(content(), path, error));
    const KillCoinPool pool = buildKillCoinPool(drops);
    Rng rng(4567);
    std::vector<int> counts(content().petalCount());
    constexpr int kRolls = 20000;
    for (int i = 0; i < kRolls; ++i) {
        const auto roll = rollKillCoinPetal(rng, pool);
        CHECK(roll.petalIndex < counts.size());
        if (roll.petalIndex >= counts.size()) return;
        ++counts[roll.petalIndex];
    }
    // All tiers have the same three petals. The ant contributes 0.5 * 0.4
    // to Often, and every petal keeps its 0.01 starting weight.
    CHECK_NEAR(counts[content().petalIndex("often")] / double(kRolls), 0.81 / 1.03, 0.015);
    CHECK_NEAR(counts[content().petalIndex("seldom")] / double(kRolls), 0.21 / 1.03, 0.015);
    CHECK_NEAR(counts[content().petalIndex("unlisted")] / double(kRolls), 0.01 / 1.03, 0.005);
}

// Check that kill coins round trip through the database.
// Time O(bytes + T), space O(state + S) (including database operations).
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

// Check that the shipped bounty keeper rolls kill coins at the garden spawn.
// Time O(sites * maps + bytes + T), space O(bytes + S).
TEST(the_shipped_bounty_keeper_rolls_kill_coins_at_the_garden_spawn) {
    CHECK(ensureShippedContent());
    const std::uint16_t keeper = content().mobIndex("bounty_keeper");
    CHECK(keeper != kInvalidIndex);
    if (keeper == kInvalidIndex) return;
    const MobConfig& config = content().mob(keeper);
    CHECK(config.npc.present);
    CHECK(config.npc.service == NpcService::KillCoins);
    CHECK(config.npc.team == Team::Players);
    CHECK_EQ(config.name, std::string(kKillCoinNpcName));

    WorldMaps maps;
    Terrain terrain;
    std::string error;
    CHECK(maps.load(dataDir(), &terrain, error));
    NpcSystem npcs;
    std::vector<std::string> warnings;
    npcs.loadSites(maps, content(), warnings);
    CHECK(warnings.empty());
    int keepers = 0;
    for (const NpcSystem::Site& site : npcs.sites()) {
        if (content().mob(site.mobIndex).npc.service != NpcService::KillCoins) continue;
        if (maps.isPrestige(site.realm)) continue;
        ++keepers;
        // In the garden, inside the box new flowers are put down in.
        bool inGarden = false;
        for (const MapData& map : maps.maps()) {
            if (map.id() == "garden" && map.realm() == site.realm) inGarden = true;
        }
        CHECK(inGarden);
        CHECK(!terrain.blocked(site.position, site.realm));
    }
    CHECK_EQ(keepers, 1);
}

TEST(the_craft_key_shows_kill_coins_in_the_bottom_left_only_at_the_bounty_keeper) {
    CHECK(ensureShippedContent());
    CHECK(testsupport::fontsReady());
    MenuSystem menus;
    menus.setInGame(true);
    CHECK(menus.settings().controlKey(ControlAction::Crafting) == Key::C);
    Canvas canvas = Canvas::createVirtual(1280, 900);
    Window window;
    NetClient client;
    SpriteCache sprites;
    WorldRenderer renderer;
    auto& selection = ui::TextSelect::instance();
    const auto draw = [&](double time, double dt = 0.5) {
        selection.beginFrame();
        menus.render(canvas, window, client, sprites, renderer, time, dt);
    };
    const auto shows = [&](const char* title, Rect bounds) {
        for (const auto& run : selection.runs()) {
            if (run.text == title && bounds.contains({run.penX, run.baselineY})) return true;
        }
        return false;
    };

    menus.setNearbyNpc({NpcService::KillCoins});
    menus.toggle(MenuId::Crafting);
    CHECK(menus.open() == MenuId::Crafting);
    draw(0.0);
    draw(0.5);
    const Vec2 size = KillCoinsPanel::size();
    const Rect card = slotCardBounds(size.x, size.y, canvas.width(), canvas.height());
    const auto face = canvas.getImageData(static_cast<int>(card.x + 10),
                                          static_cast<int>(card.y + 10), 1, 1);
    CHECK_EQ(face.size(), std::size_t(4));
    if (face.size() == 4) {
        const auto rgb = (std::uint32_t(face[0]) << 16) | (std::uint32_t(face[1]) << 8) | face[2];
        CHECK_EQ(rgb, ui::kKillCoinsSkin.fill);
    }
    CHECK(shows(kKillCoinNpcName, card));
    CHECK(shows("Kill Coins", card));
    CHECK(shows("Odds by rarity", card));
    CHECK(!shows("Shop", card));
    CHECK(!shows("Redeem", card));
    // Preview tiles show petal art. The odds stay visible beneath each tier.
    for (int i = 0; i < kLadderRarityCount; ++i) {
        CHECK(!shows(rarityLabel(static_cast<Rarity>(i)), card));
    }
    CHECK(shows("28%", card));
    CHECK(shows("0.2%", card));
    CHECK(menus.capturesMouse({card.x + 10, card.bottom() - 10}));
    CHECK(!menus.capturesMouse({card.x + 10, card.y - 10}));

    menus.setNearbyNpc({});
    draw(1.0);
    CHECK(!shows(kKillCoinNpcName, card));
    menus.setNearbyNpc({NpcService::KillCoins});
    draw(1.5);
    CHECK(shows(kKillCoinNpcName, card));

    // A short view must keep the balance and the Roll button inside the card.
    canvas = Canvas::createVirtual(1280, 600);
    draw(2.0);
    const Rect shortCard = menus.craftPanelBounds(canvas.width(), canvas.height());
    CHECK(shows(kKillCoinNpcName, shortCard));
    for (const auto& run : selection.runs()) {
        CHECK(shortCard.contains({run.penX, run.baselineY}));
    }
    canvas = Canvas::createVirtual(420, 600);
    draw(2.1);
    const Rect narrowCard = menus.craftPanelBounds(canvas.width(), canvas.height());
    CHECK(narrowCard.right() <= canvas.width());
    CHECK(shows("0.2%", narrowCard));
    CHECK(shows("Kill Coins", narrowCard));
    canvas = Canvas::createVirtual(1280, 600);
    menus.toggle(MenuId::Crafting);
    CHECK(!menus.anyOpen());

    // A roll that lands while the Keeper is closing must wait through a
    // visit to the shop and appear when the Keeper reopens.
    auto& answer = client.killCoinOutcome();
    answer.pending = answer.ok = true;
    answer.petalIndex = content().petalIndex("basic");
    draw(2.11, 0.01);
    CHECK(answer.pending);
    auto& purchase = client.shopOutcome();
    purchase.pending = purchase.ok = true;
    menus.toggle(MenuId::Shop);
    draw(2.5);
    draw(3.0);
    const Rect shop = ShopPanel::bounds(canvas.width(), canvas.height());
    CHECK(shows("Shop", shop));
    CHECK(shows("Redeem", shop));
    CHECK(!shows("Kill Coins", shop));
    CHECK(!shows(kKillCoinNpcName, shop));
    CHECK(!purchase.pending);
    CHECK(answer.pending);
    menus.toggle(MenuId::Crafting);
    draw(3.5);
    draw(4.0);
    CHECK(!answer.pending);
    CHECK(shows("Common Basic", shortCard));

    // A failed roll is local feedback. It cannot consume a purchase reply
    // or put a shop dialog in charge of the craft key.
    purchase.pending = true;
    answer = {true, false, "Not enough Kill Coins."};
    draw(4.5);
    CHECK(shows("Not enough Kill Coins.", shortCard));
    CHECK(!menus.wantsText());
    CHECK(purchase.pending);
    menus.toggle(MenuId::Shop);
    draw(5.0);
    draw(5.5);
    CHECK(!purchase.pending);
    CHECK(!shows("Not enough Kill Coins.", shop));
    selection.beginFrame();
}

// Check that a kill coin roll spends five and gives the petal it names.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_kill_coin_roll_spends_five_and_gives_the_petal_it_names) {
    const std::string dir = keeperWorld("kill-coin-roll");
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seedCoins()).
    Harness h("kill-coin-roll", [](const std::string& path) { seedCoins(path, "roller", 12); }, dir,
              0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(joinAs(h, client, "roller"));
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) { return p.killCoins == 12; }));

    for (const double left : {7.0, 2.0}) {
        standOff(h, client, 60.0);
        client.requestRollKillCoins();
        KillCoinOutcome answer;
        CHECK(awaitRollAnswer(h, client, answer));
        CHECK(!client.shopOutcome().pending);
        CHECK(answer.ok);
        CHECK(answer.petalIndex != kNoPetal);
        if (!answer.ok || answer.petalIndex == kNoPetal) return;
        // Check whether the item count matches.
        // Callback time O(1), space O(1).
        CHECK(awaitProfile(h, client, [&](const Profile& p) {
            return p.killCoins == left && p.stackCount(answer.petalIndex, answer.rarity) > 0;
        }));
    }

    // Two left: not enough for a third, and nothing is taken for asking.
    standOff(h, client, 60.0);
    client.requestRollKillCoins();
    KillCoinOutcome refused;
    CHECK(awaitRollAnswer(h, client, refused));
    CHECK(!client.shopOutcome().pending);
    CHECK(!refused.ok);
    CHECK_EQ(refused.message, std::string("Not enough Kill Coins."));
    h.step(10, {&client});
    CHECK_EQ(client.profile().killCoins, 2.0);
    removeDataDir(dir);
}

// Check that kill coins roll only for a flower standing at the bounty keeper.
// Time O(setup + ticks * tickCost), space O(state).
TEST(kill_coins_roll_only_for_a_flower_standing_at_the_bounty_keeper) {
    const std::string dir = keeperWorld("kill-coin-far");
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seedCoins()).
    Harness h("kill-coin-far", [](const std::string& path) { seedCoins(path, "roamer", 10); }, dir,
              0);
    if (!h.ready) { CHECK(false); removeDataDir(dir); return; }

    NetClient client;
    CHECK(connectClient(h, client));
    client.requestLogin("roamer", "password7");
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::LoggedIn; }));

    // On the title screen there is no body to be standing anywhere.
    client.requestRollKillCoins();
    KillCoinOutcome answer;
    CHECK(awaitRollAnswer(h, client, answer));
    CHECK(!client.shopOutcome().pending);
    CHECK(!answer.ok);

    client.joinGame(1920, 1080, {}, "roamer");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                      200));
    h.step(3, {&client});

    // Just past the reach and its slack: refused, and nothing spent...
    standOff(h, client, kNpcServiceReach + kNpcServiceSlack + 40.0);
    client.requestRollKillCoins();
    CHECK(awaitRollAnswer(h, client, answer));
    CHECK(!answer.ok);
    CHECK(answer.message.find("far") != std::string::npos);
    CHECK(answer.message.find(kKillCoinNpcName) != std::string::npos);
    h.step(5, {&client});
    CHECK_EQ(client.profile().killCoins, 10.0);

    // ...and just inside, rolled.
    standOff(h, client, kNpcServiceReach + kNpcServiceSlack - 40.0);
    client.requestRollKillCoins();
    CHECK(awaitRollAnswer(h, client, answer));
    CHECK(answer.ok);
    // Check the updated player profile.
    // Callback time O(1), space O(1).
    CHECK(awaitProfile(h, client, [](const Profile& p) { return p.killCoins == 5; }));
    removeDataDir(dir);
}

// Check that killing an eternal mob pays kill coins.
// Time O(setup + ticks * tickCost), space O(state).
TEST(killing_an_eternal_mob_pays_kill_coins) {
    Harness h("kill-coin-credit");
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(loginNew(h, client, "coinhunter", "password7"));
    client.joinGame(1280, 720);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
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
    // Check the matching mob.
    // Callback time O(mobs + petals), space O(1).
    const bool armed = h.stepUntil({&client}, [&] {
        mob = NULL_ENTITY;
        // Find the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, MobType&, Transform& at) {
            if (mob == NULL_ENTITY && at.realm == realm) mob = e;
        });
        bool anyPetal = false;
        // Inspect each petal.
        // Callback time O(1), space O(1).
        petals.each([&](Entity, PetalInstance&, Transform&) { anyPetal = true; });
        return mob != NULL_ENTITY && anyPetal;
    }, 600);
    CHECK(armed);
    if (!armed) return;

    const std::uint16_t mobIndex = world.get<MobType>(mob).configIndex;
    world.get<MobType>(mob).rarity = Rarity::Eternal;
    if (world.has<Armor>(mob)) world.get<Armor>(mob).amount = 0.0;

    // Check whether the entity was removed.
    // Callback time O(1), space O(1).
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
