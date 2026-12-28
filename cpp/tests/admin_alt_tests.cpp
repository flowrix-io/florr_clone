#include "test.h"
#include "server_harness.h"
#include "server/game_server_internal.h"

using namespace flix;
using namespace flix::testsupport;

namespace {
void checkAlt(const PlayerRecord& record) {
    constexpr std::array<int, 9> expected = {
        175406, 170517, 168702, 170698, 233829, 19856, 6308, 573, 392,
    };
    std::array<int, kRarityCount> sums{};
    forEachBagStack(record.inventory, [&](Rarity rarity, const std::string& key, int count) {
        sums[rarityIndex(rarity)] += count;
        const auto index = petalIndexFromInventoryKey(key);
        CHECK(index < content().filePetalCount());
        if (index >= content().filePetalCount()) return;
        const auto& petal = content().petal(index);
        CHECK(petal.id != "sparkle");
        CHECK(!petal.isAdminPetal);
        CHECK(petalComesAt(petal, rarity));
        CHECK(petalIsMobLoot(content(), index));
        CHECK(petal.id != "cutter" && petal.id != "lightning_cutter");
    });
    for (int i = 0; i < kRarityCount; ++i)
        CHECK_EQ(sums[i], i < 9 ? expected[i] : 0);
    CHECK_EQ(levelFromTotalXp(record.totalXp).level, 289);
    CHECK_EQ(levelFromTotalXp(record.totalXp).xpIntoLevel, 0.0);
    for (const auto& worn : record.loadout) CHECK(!worn);
    CHECK(record.loadoutPresets.empty());
    CHECK_EQ(record.activeLoadoutPreset, -1);
    for (const char* id : {"square", "splitter", "c++", "c--"}) {
        const std::string key = std::string("petal_") + id;
        CHECK_EQ(record.itemCount(Rarity::Eternal, key), 0);
        // Only Eternal is excluded; the lower-rarity pool still contains them.
        CHECK(record.itemCount(Rarity::Common, key) > 0);
    }
    // With many draws, everyday petals should substantially outnumber expensive ones.
    CHECK(record.itemCount(Rarity::Common, "petal_basic") >
          10 * record.itemCount(Rarity::Common, "petal_c--"));
    CHECK(record.itemCount(Rarity::Common, "petal_rose") >
          10 * record.itemCount(Rarity::Common, "petal_splitter"));
}

void seedAlt(const std::string& path, const char* name, bool admin = false, int tier = 1) {
    seedUser(path, name, "password7", admin, tier);
    seedStack(path, name, "petal_sparkle", Rarity::Admin, 9);
    seedStack(path, name, "petal_basic", Rarity::Apex, 7);
    Database db;
    std::string error;
    CHECK(db.load(path, error));
    auto& record = db.progress(db.findUser(name)->id);
    record.stars = 123;
    record.mazeTotalXp = 777;
    record.loadout.resize(20);
    StoredItem worn;
    worn.petalType = "sparkle";
    worn.rarity = Rarity::Admin;
    record.loadout[0] = worn;
    record.loadoutPresets["K1"] = record.loadout;
    record.activeLoadoutPreset = 0;
    CHECK(db.save());
}
}

TEST(admin_alt_replaces_offline_inventory_exactly_and_persists) {
    Harness h("alt-offline", [](const std::string& path) {
        seedAlt(path, "boss", true);
        seedAlt(path, "absent");
    }, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(say(h, boss, "/admin alt absent"));
    const std::string id = h.server.database().findUser("absent")->id;
    const auto* record = h.server.database().findProgress(id);
    CHECK(record != nullptr);
    if (!record) return;
    checkAlt(*record);
    CHECK_EQ(record->stars, 123.0);
    CHECK_EQ(record->mazeTotalXp, 777.0);
    CHECK(!h.server.database().findUser("absent")->admin);
    const std::string first = record->inventory.dump();
    CHECK(say(h, boss, "/admin alt absent"));
    record = h.server.database().findProgress(id);
    checkAlt(*record);
    CHECK(record->inventory.dump() != first);
    auto& db = const_cast<Database&>(h.server.database());
    CHECK(db.save());
    Database loaded;
    std::string error;
    CHECK(loaded.load(h.dbPath, error));
    CHECK(loaded.findProgress(id) != nullptr);
    if (loaded.findProgress(id)) checkAlt(*loaded.findProgress(id));
}

TEST(admin_alt_refreshes_live_level_loadout_and_reconnect) {
    Harness h("alt-live", [](const std::string& path) {
        seedAlt(path, "boss", true);
    }, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    NetClient boss;
    CHECK(loginAs(h, boss, "boss", "password7"));
    boss.joinGame(1000, 800, {}, "Boss");
    CHECK(h.stepUntil({&boss}, [&] { return boss.status() == NetClient::Status::Playing; }));
    auto* target = GameServerPeer::sessionOf(h.server, "boss");
    CHECK(target != nullptr);
    if (!target) return;
    const std::string id = target->userId;
    h.server.world().get<Health>(target->entity).invulnerableUntilMillis = INFINITY;
    CHECK(say(h, boss, "/admin alt"));
    CHECK(h.stepUntil({&boss}, [&] { return boss.profile().level == 289; }));
    CHECK_EQ(h.server.world().get<PlayerProgress>(target->entity).level, 289);
    checkAlt(*h.server.database().findProgress(id));
    CHECK(h.server.database().findUser("boss")->admin);
    boss.disconnect();
    CHECK(h.stepUntil({}, [&] { return GameServerPeer::sessionOf(h.server, "boss") == nullptr; }));
    NetClient reconnect;
    CHECK(loginAs(h, reconnect, "boss", "password7"));
    CHECK_EQ(reconnect.profile().level, 289);
    checkAlt(*h.server.database().findProgress(id));
}

TEST(admin_alt_obeys_permissions_and_rejects_invalid_arguments) {
    Harness h("alt-permissions", [](const std::string& path) {
        seedAlt(path, "boss", true);
        seedAlt(path, "peer", true);
        seedAlt(path, "lower", true, 3);
        seedAlt(path, "visitor");
    }, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    NetClient boss, lower, visitor;
    CHECK(loginAs(h, boss, "boss", "password7"));
    CHECK(loginAs(h, lower, "lower", "password7"));
    CHECK(loginAs(h, visitor, "visitor", "password7"));
    const auto unchanged = [&](const char* name) {
        const auto* record = h.server.database().findProgress(h.server.database().findUser(name)->id);
        CHECK_EQ(record->itemCount(Rarity::Admin, "petal_sparkle"), 9);
        CHECK_EQ(record->totalXp, 0.0);
    };
    CHECK(say(h, visitor, "/admin alt"));
    unchanged("visitor");
    CHECK(say(h, lower, "/admin alt visitor"));
    unchanged("visitor");
    CHECK(say(h, boss, "/admin alt peer"));
    unchanged("peer");
    CHECK(say(h, boss, "/admin alt visitor extra"));
    unchanged("visitor");
    CHECK(say(h, boss, "/admin alt nonexistent"));
    unchanged("boss");
    CHECK(say(h, boss, "/admin grant_admin visitor 3"));
    CHECK(say(h, visitor, "/admin alt"));
    unchanged("visitor");
    CHECK(say(h, lower, "/admin alt"));
    checkAlt(*h.server.database().findProgress(h.server.database().findUser("lower")->id));
}
