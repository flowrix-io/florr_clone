// The Custom mode (server/custom_mode.cpp): the skin studio's Mob designs as
// runtime mob types, their drop rows, and a PVP disc with progress of its own.
//
// What these hold to: a design's drop table survives the studio's sanitiser,
// the wire and the database as it was set; a design is a real mob after the
// file's, edited in place and retired rather than removed; its drop rows reach
// the loot tables, filtered to what a mob may drop; the offline page files
// them in mob_drops.json; and a flower in the mode plays on a record that is
// not its account's, keeps it between visits, and loses its three best petals
// to the ground when it dies.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "client/net_client.h"
#include "pickup_fixture.h"
#include "server/db.h"
#include "server/game_server_internal.h"
#include "server/systems/loot.h"
#include "server/systems/mode_spawning.h"
#include "server/systems/npcs.h"
#include "server_harness.h"
#include "shared/core/file.h"
#include "shared/game/config.h"
#include "shared/game/creation.h"
#include "shared/game/realm.h"
#include "shared/game/shop.h"
#include "shared/game/skin_format.h"
#include "shared/net/bytebuffer.h"

#include <string>
#include <vector>

using namespace flix;
using flix::testsupport::GameServerPeer;
using flix::testsupport::Harness;
using flix::testsupport::loginAs;
using flix::testsupport::sawText;

namespace {

// Get the bug shapes.
// Time O(bytes), space O(bytes).
std::vector<SkinShape> bugShapes(const char* fill = "#c0399b") {
    SkinShape body;
    body.t = SkinShapeType::Circle;
    body.r = 20;
    body.fill = fill;
    body.stroke = "#111111";
    body.sw = 3;
    SkinShape spot;
    spot.t = SkinShapeType::Ellipse;
    spot.x = 6;
    spot.y = -4;
    spot.rx = 7;
    spot.ry = 4;
    spot.fill = "#ffffff";
    SkinShape horn;
    horn.t = SkinShapeType::Polygon;
    horn.points = {0, -24, 6, -14, -6, -14};
    horn.fill = "#ffe763";
    return {body, spot, horn};
}

// Get the bug stats.
// Time O(1), space O(1).
CreationStats bugStats() {
    CreationStats stats = defaultCreationStats(SkinKind::Mob);
    stats.health = 200;
    stats.ai = CreationAi::Neutral;
    stats.drops = {{"rose", 0.25}, {"stinger", 0.6}};
    return stats;
}

/// A fresh registry from the staged data: never the process-wide one, which
/// every other test reads.
/// Load the registry.
/// Time O(T), space O(S) (including load() and dataDir()).
bool loadRegistry(ContentRegistry& registry) {
    std::string error;
    return registry.load(flix::testsupport::dataDir(), error);
}

// Get the rows.
// Time O(items), space O(items).
std::vector<CreationDrop> rows(const CreationStats& stats) { return stats.drops; }

/// `artist`, `rival`, `picker` and `elsewhere`, all password hunter2!.
/// Set up the accounts.
/// Time O(T), space O(S) (including load() and createUser()).
void seedAccounts(const std::string& path) {
    Database db;
    std::string error;
    db.load(path, error);
    db.setPasswordCost(4);
    db.createUser("artist", "hunter2!");
    db.createUser("rival", "hunter2!");
    db.createUser("picker", "hunter2!");
    db.createUser("elsewhere", "hunter2!");
    db.markDirty();
    db.save();
}

} // namespace

// Check that a designs drop rows are sanitised and cross the wire and the database.
// Time O(n + T), space O(bytes + S) (amortized).
TEST(a_designs_drop_rows_are_sanitised_and_cross_the_wire_and_the_database) {
    CreationStats stats = defaultCreationStats(SkinKind::Mob);
    stats.drops = {{"c++", 2.0},     {"  c-- ", -1.0},          {" \t\"", 0.5},
                   {"custom_mob:sk_bug", 0.2}, {"custom_other", 0.2}, {"custom_petal:", 0.2},
                   {"custom_petal:custom_mob:sk_bug", 0.2},
                   {"rose", 0.0005}, {"custom_petal:sk_a1_b2", 0.25}};
    for (int i = 0; i < 10; ++i) stats.drops.push_back({"leaf", 0.1234});
    const CreationStats clean = sanitizeCreationStats(SkinKind::Mob, stats);
    // The id kept as written but for spaces, control bytes and quotes (an
    // empty one dropped), the chance into 0..1 to a tenth of a percent, and
    // no more than kMaxCreationDrops.
    CHECK_EQ(clean.drops.size(), static_cast<std::size_t>(kMaxCreationDrops));
    CHECK_EQ(clean.drops[0].petal, std::string("c++"));
    CHECK_NEAR(clean.drops[0].chance, 1.0, 1e-9);
    CHECK_EQ(clean.drops[1].petal, std::string("c--"));
    CHECK_NEAR(clean.drops[1].chance, 0.0, 1e-9);
    CHECK_EQ(clean.drops[2].petal, std::string("rose"));
    CHECK_NEAR(clean.drops[2].chance, 0.001, 1e-9);
    CHECK_EQ(clean.drops[3].petal, std::string("custom_petal:sk_a1_b2"));
    CHECK_EQ(clean.drops[4].petal, std::string("leaf"));
    CHECK_NEAR(clean.drops[4].chance, 0.123, 1e-9);
    // Sanitising is idempotent: what the server stores is what it checks.
    CHECK(sanitizeCreationStats(SkinKind::Mob, clean) == clean);
    // A petal design has no drop table.
    CHECK(sanitizeCreationStats(SkinKind::Petal, stats).drops.empty());

    CustomSkin design;
    design.id = "sk_bug";
    design.name = "Bug";
    design.author = "artist";
    design.shapes = bugShapes();
    design.kind = SkinKind::Mob;
    design.stats = bugStats();
    ByteWriter w;
    writeCustomSkin(w, design);
    ByteReader r(w.buffer().data(), w.buffer().size());
    CustomSkin wire;
    CHECK(readCustomSkin(r, wire));
    CHECK(wire.stats == design.stats);
    CHECK_EQ(r.remaining(), std::size_t(0));
    CHECK(skinFromJson(skinToJson(design)).stats == design.stats);

    // A design that never had drops is written as it always was.
    CustomSkin bare = design;
    bare.stats.drops.clear();
    CHECK(!skinToJson(bare)["stats"].contains("drops"));
}

// Check that a design is a mob after the files edited in place and retired not removed.
// Time O(bytes + T), space O(bytes + S).
TEST(a_design_is_a_mob_after_the_files_edited_in_place_and_retired_not_removed) {
    ContentRegistry registry;
    CHECK(loadRegistry(registry));
    if (!registry.loaded()) return;
    const std::size_t files = registry.mobCount();
    CHECK_EQ(registry.fileMobCount(), files);
    const std::uint32_t revision = registry.creationRevision();
    const MobConfig* firstFileMob = &registry.mob(0);

    std::string error;
    CreationStats stats = bugStats();
    stats.group = "garden";
    const std::uint16_t bug = registry.putCreationMob(
        kInvalidIndex, "sk_bug", creationEntry(SkinKind::Mob, "Bug", bugShapes(), stats), false,
        rows(stats), error);
    CHECK_EQ(static_cast<std::size_t>(bug), files);
    CHECK(error.empty());
    CHECK(registry.creationRevision() != revision);
    // Room was reserved at load: nothing a caller held has moved.
    CHECK(firstFileMob == &registry.mob(0));
    const MobConfig& config = registry.mob(bug);
    CHECK(config.creation);
    CHECK(!config.creationRetired);
    CHECK_EQ(config.name, std::string("Bug"));
    CHECK_EQ(config.creationSkinId, std::string("sk_bug"));
    CHECK(config.noEggDrop);
    // Its group is the offline export's: a design joins no map's bands.
    CHECK(config.groups.empty());
    CHECK_EQ(config.creationDrops.size(), std::size_t(2));
    CHECK_EQ(registry.creationMobIndex("sk_bug"), bug);
    // In a namespace of its own: `custom_mob:<skin id>`, resolved through the
    // designs' table and never the files'.
    CHECK_EQ(ContentRegistry::creationMobId("sk_bug"), std::string("custom_mob:sk_bug"));
    CHECK_EQ(registry.mobIndex("custom_mob:sk_bug"), bug);
    CHECK_EQ(config.id, std::string("custom_mob:sk_bug"));
    CHECK(registry.mobIndex("sk_bug") == kInvalidIndex);
    CHECK(registry.mobIndex("custom_mob:sk_nobody") == kInvalidIndex);
    CHECK(registry.creationMobIndex("sk_nobody") == kInvalidIndex);
    const double commonHealth = registry.mobStats(bug, Rarity::Common).health;

    // An edit: the same index, the new numbers.
    stats.health = 800;
    CHECK_EQ(registry.putCreationMob(bug, "sk_bug",
                                     creationEntry(SkinKind::Mob, "Bug", bugShapes(), stats),
                                     false, rows(stats), error),
             bug);
    CHECK_EQ(registry.mobCount(), files + 1);
    CHECK(registry.mobStats(bug, Rarity::Common).health > commonHealth);

    // The file's mobs are never overwritten, and a design is not filed twice.
    CHECK(registry.putCreationMob(0, "sk_other", creationEntry(SkinKind::Mob, "Other", bugShapes(),
                                                               stats),
                                  false, {}, error) == kInvalidIndex);
    CHECK(registry.putCreationMob(kInvalidIndex, "sk_bug",
                                  creationEntry(SkinKind::Mob, "Bug", bugShapes(), stats), false,
                                  {}, error) == kInvalidIndex);

    // Retired: still a mob, for whatever of it stands.
    registry.retireCreationMob(bug, true);
    CHECK(registry.mob(bug).creationRetired);
    CHECK_EQ(registry.mobCount(), files + 1);

    // A client told of an index past its end pads the gap with blanks.
    const auto far = static_cast<std::uint16_t>(files + 3);
    CHECK_EQ(registry.putCreationMob(far, "sk_far",
                                     creationEntry(SkinKind::Mob, "Far", bugShapes(), stats),
                                     false, {}, error),
             far);
    CHECK_EQ(registry.mobCount(), files + 4);
    CHECK(registry.mob(static_cast<std::uint16_t>(files + 1)).creationRetired);
    // A design met again at another index (a restarted server numbers them
    // afresh) moves there when the caller allows it, and its old one blanks.
    const auto moved = static_cast<std::uint16_t>(files + 1);
    CHECK_EQ(registry.putCreationMob(moved, "sk_far",
                                     creationEntry(SkinKind::Mob, "Far", bugShapes(), stats),
                                     false, {}, error, /*relocate=*/true),
             moved);
    CHECK_EQ(registry.creationMobIndex("sk_far"), moved);
    CHECK(registry.mob(far).creationRetired);
    CHECK(registry.mob(far).creationSkinId.empty());

    // A reload is the files again.
    CHECK(loadRegistry(registry));
    CHECK_EQ(registry.mobCount(), files);
}

// Check that file drop tables reject custom mob and petal IDs.
// Time O(bytes + T), space O(bytes + S).
TEST(file_drop_tables_reject_custom_mob_and_petal_ids) {
    ContentRegistry registry;
    CHECK(loadRegistry(registry));
    const std::string path = flix::testsupport::tempDir("flix_custom_tests") + "/reserved_drops.json";
    DropTables tables;
    std::string error;
    CHECK(flix::testsupport::writeText(path, R"({"custom_mob:sk_bug": {"drops": []}})"));
    CHECK(!tables.load(registry, path, error));
    CHECK(error.find("reserved mob id") != std::string::npos);
    CHECK(flix::testsupport::writeText(path, R"({"bee": {"drops": [
        {"type":"petal","itemType":"custom_petal:sk_zap","rarity":"common","probability":1}
    ]}})"));
    CHECK(!tables.load(registry, path, error));
    CHECK(error.find("reserved drop id") != std::string::npos);
}

// Check that a designs drop rows reach the loot tables as common rows.
// Time O(entries + bytes + T), space O(bytes + S) (amortized).
TEST(a_designs_drop_rows_reach_the_loot_tables_as_common_rows) {
    ContentRegistry registry;
    CHECK(loadRegistry(registry));
    if (!registry.loaded()) return;
    DropTables tables;
    std::string error;
    CHECK(tables.load(registry, flix::testsupport::dataDir() + "/mob_drops.json", error));

    CreationStats stats = bugStats();
    // An admin petal and an id the content lacks are kept on the design but
    // never dropped.
    stats.drops.push_back({"sparkle", 1.0});
    stats.drops.push_back({"no_such_petal", 1.0});
    stats.drops.push_back({"stinger", 0.0});
    // An id that is not a word is still the petal it names.
    stats.drops.push_back({"c++", 0.3});
    stats = sanitizeCreationStats(SkinKind::Mob, stats);
    const std::uint16_t bug = registry.putCreationMob(
        kInvalidIndex, "sk_bug", creationEntry(SkinKind::Mob, "Bug", bugShapes(), stats), false,
        rows(stats), error);
    CHECK(bug != kInvalidIndex);
    // Put after the tables were linked: they notice and resolve again.
    CHECK(!tables.linkedTo(registry));
    tables.link(registry);
    CHECK(tables.linkedTo(registry));

    const std::vector<DropTables::Entry>& table = tables.forMob(bug);
    CHECK_EQ(table.size(), std::size_t(3));
    bool rose = false, stinger = false, cpp = false;
    for (const DropTables::Entry& row : table) {
        CHECK(row.kind == DropTables::Kind::Petal);
        CHECK_EQ(row.rarityOffset, rarityIndex(Rarity::Common));
        if (row.petalIndex == registry.petalIndex("rose")) {
            rose = true;
            CHECK_NEAR(row.probability, 0.25, 1e-9);
        }
        if (row.petalIndex == registry.petalIndex("stinger")) {
            stinger = true;
            CHECK_NEAR(row.probability, 0.6, 1e-9);
        }
        if (row.petalIndex == registry.petalIndex("c++")) {
            cpp = true;
            CHECK_NEAR(row.probability, 0.3, 1e-9);
        }
    }
    CHECK(rose);
    CHECK(stinger);
    CHECK(cpp);
    // No egg for a design: it lays none.
    CHECK(registry.petalIndex(ContentRegistry::creationMobId("sk_bug") + "_egg") == kInvalidIndex);
}

// Check that a petal design is a petal after the files and only a design drops it.
// Time O(items + bytes + T), space O(items + bytes + S).
TEST(a_petal_design_is_a_petal_after_the_files_and_only_a_design_drops_it) {
    ContentRegistry registry;
    CHECK(loadRegistry(registry));
    if (!registry.loaded()) return;
    const std::size_t files = registry.petalCount();
    CHECK_EQ(registry.filePetalCount(), files);
    const PetalConfig* firstFilePetal = &registry.petal(0);
    const std::vector<std::uint16_t> catalogue = registry.petalDisplayOrder();

    std::string error;
    CreationStats stats = defaultCreationStats(SkinKind::Petal);
    stats.damage = 40;
    stats.count = 3;
    const std::uint16_t zap = registry.putCreationPetal(
        kInvalidIndex, "sk_zap", creationEntry(SkinKind::Petal, "Zap", bugShapes("#ffe763"), stats),
        false, error);
    CHECK_EQ(static_cast<std::size_t>(zap), files);
    CHECK(error.empty());
    CHECK(firstFilePetal == &registry.petal(0));
    const PetalConfig& config = registry.petal(zap);
    CHECK(config.creation);
    CHECK_EQ(config.name, std::string("Zap"));
    CHECK_EQ(config.creationSkinId, std::string("sk_zap"));
    CHECK_EQ(registry.creationPetalIndex("sk_zap"), zap);
    CHECK_EQ(ContentRegistry::creationPetalId("sk_zap"), std::string("custom_petal:sk_zap"));
    CHECK_EQ(registry.petalIndex("custom_petal:sk_zap"), zap);
    CHECK_EQ(config.id, std::string("custom_petal:sk_zap"));
    CHECK(registry.petalIndex("sk_zap") == kInvalidIndex);
    // The petal and mob namespaces are apart too.
    CHECK(registry.mobIndex("custom_mob:sk_zap") == kInvalidIndex);
    CHECK(registry.petalStats(zap, Rarity::Common).damage > 0.0);
    // In no catalogue walk, and so in no shop, gallery or random pool...
    CHECK(registry.petalDisplayOrder() == catalogue);
    CHECK(!petalIsMobLoot(registry, zap));
    // ...but a design's drop row may name it.
    CHECK(petalIsDesignDrop(registry, zap));

    // Edited in place; refused over a file petal; retired, never removed.
    stats.damage = 80;
    CHECK_EQ(registry.putCreationPetal(zap, "sk_zap",
                                       creationEntry(SkinKind::Petal, "Zap", bugShapes(), stats),
                                       false, error),
             zap);
    CHECK_EQ(registry.petalCount(), files + 1);
    CHECK(registry.putCreationPetal(0, "sk_other",
                                    creationEntry(SkinKind::Petal, "Other", bugShapes(), stats),
                                    false, error) == kInvalidIndex);

    // A mob design drops it through DropTables like any petal.
    DropTables tables;
    CHECK(tables.load(registry, flix::testsupport::dataDir() + "/mob_drops.json", error));
    CreationStats bug = bugStats();
    bug.drops = {{ContentRegistry::creationPetalId("sk_zap"), 0.4}};
    const std::uint16_t mob = registry.putCreationMob(
        kInvalidIndex, "sk_bug", creationEntry(SkinKind::Mob, "Bug", bugShapes(), bug), false,
        rows(bug), error);
    tables.link(registry);
    CHECK_EQ(tables.forMob(mob).size(), std::size_t(1));
    if (!tables.forMob(mob).empty()) CHECK_EQ(tables.forMob(mob)[0].petalIndex, zap);

    // Deleted: copies held still work, but no more drop.
    registry.retireCreationPetal(zap, true);
    CHECK(!petalIsDesignDrop(registry, zap));
    CHECK(!tables.linkedTo(registry));
    tables.link(registry);
    CHECK(tables.forMob(mob).empty());
    CHECK_EQ(registry.petalCount(), files + 1);
}

// Check that the offline merge files a designs drops in the drop table.
// Time O(bytes + log fields + T), space O(bytes + S).
TEST(the_offline_merge_files_a_designs_drops_in_the_drop_table) {
    const std::string dir = flix::testsupport::tempDir("creation-drops-merge");
    CHECK(flix::testsupport::writeText(dir + "/petals.json",
                                       "{\"basic\": {\"name\": \"Basic\", \"price\": 10}}"));
    CHECK(flix::testsupport::writeText(dir + "/mobs.json", "{\"bee\": {\"name\": \"Bee\"}}"));
    CHECK(flix::testsupport::writeText(dir + "/mob_drops.json", "{\"bee\": {\"drops\": []}}"));
    CreationStore store;
    Json entry = creationEntry(SkinKind::Mob, "Zap Bug", bugShapes(), bugStats());
    entry[kCreationDropsKey] = creationDropEntry(bugStats());
    store.mobs["zap_bug"] = entry;
    std::string error;
    CHECK(mergeCreations(dir, CreationStore::parse(store.text()), error));
    Json mobs, drops;
    CHECK(Json::parseFile(dir + "/mobs.json", mobs, error));
    CHECK(Json::parseFile(dir + "/mob_drops.json", drops, error));
    CHECK_EQ(mobs["zap_bug"]["name"].asString(), std::string("Zap Bug"));
    CHECK(!mobs["zap_bug"].contains(kCreationDropsKey));
    CHECK_EQ(drops["zap_bug"]["drops"].size(), std::size_t(2));
    CHECK_EQ(drops["zap_bug"]["drops"][std::size_t(0)]["itemType"].asString(), std::string("rose"));
    CHECK_NEAR(drops["zap_bug"]["drops"][std::size_t(0)]["probability"].asDouble(), 0.25, 1e-9);
    CHECK(drops["bee"].isObject());
    // No rows, no entry.
    CHECK(creationDropEntry(defaultCreationStats(SkinKind::Mob)).isNull());
}

// Check that the custom mode plays on its own record and a death drops the three best petals.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_custom_mode_plays_on_its_own_record_and_a_death_drops_the_three_best_petals) {
    Harness h("custom-mode", seedAccounts, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient artist;
    NetClient rival;
    // Two players on the title screen: one with the Custom mode picked, one
    // with the garden.
    NetClient picker;
    NetClient elsewhere;
    CHECK(loginAs(h, artist, "artist", "hunter2!"));
    CHECK(loginAs(h, rival, "rival", "hunter2!"));
    CHECK(loginAs(h, picker, "picker", "hunter2!"));
    CHECK(loginAs(h, elsewhere, "elsewhere", "hunter2!"));
    picker.setTitlePick(kCustomSpawnChoice);
    elsewhere.setTitlePick("garden");
    const std::size_t files = content().fileMobCount();
    const std::size_t filePetals = content().filePetalCount();

    // A published Petal design is a petal type at once.
    h.step(static_cast<int>(3 * net::kTicksPerSecond), {&artist, &rival});
    std::uint64_t mark = artist.chatSequence();
    artist.publishSkin("Zap", bugShapes("#ffe763"), SkinKind::Petal,
                       defaultCreationStats(SkinKind::Petal));
    // Check whether the chat sequence has advanced.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&artist, &rival}, [&] { return artist.chatSequence() != mark; }));
    CHECK(sawText(artist, "a mob design can drop it"));
    CHECK_EQ(content().petalCount(), filePetals + 1);
    const auto zap = static_cast<std::uint16_t>(filePetals);
    CHECK(content().petal(zap).creation);
    CHECK_EQ(content().petal(zap).name, std::string("Zap"));
    const std::string zapId = content().petal(zap).id;
    CHECK(isCustomPetalId(zapId));

    // A published Mob design is a mob type at once, on both ends -- dropping
    // the petal design every time.
    mark = artist.chatSequence();
    CreationStats bugDrops = bugStats();
    bugDrops.drops.push_back({zapId, 1.0});
    artist.publishSkin("Bug", bugShapes(), SkinKind::Mob, bugDrops);
    // Check whether the chat sequence has advanced.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&artist, &rival}, [&] { return artist.chatSequence() != mark; }));
    CHECK(sawText(artist, "spawns in the Custom mode"));
    CHECK_EQ(content().mobCount(), files + 1);
    const auto bug = static_cast<std::uint16_t>(files);
    CHECK(content().mob(bug).creation);
    CHECK_EQ(content().mob(bug).name, std::string("Bug"));

    // Into the mode: a separate record, nothing of the account's.
    PlayerRecord& account = GameServerPeer::record(h.server, "artist");
    account.totalXp = 50000;
    account.stars = 700;
    const std::string accountBag = account.inventory.dump();
    artist.joinGame(1000, 800, kCustomSpawnChoice, "Artist");
    CHECK(h.stepUntil({&artist, &rival},
                      // Check whether the client is in the game.
                      // Callback time O(1), space O(1).
                      [&] { return artist.status() == NetClient::Status::Playing; }));
    Session* session = GameServerPeer::sessionOf(h.server, "artist");
    CHECK(session != nullptr);
    if (session == nullptr) return;
    CHECK(session->realm == kCustomRealm);
    CHECK(session->customRun);
    CHECK(session->arena != nullptr);
    if (!session->arena) return;
    CHECK_NEAR(session->arena->totalXp, 0.0, 1e-9);
    CHECK_NEAR(session->arena->stars, 0.0, 1e-9);
    // The ring is the whole active bar of random Petal designs, all common:
    // Zap is the only one published, so ten Zaps.
    CHECK_EQ(session->arena->loadout.size(), static_cast<std::size_t>(kLoadoutSlots));
    for (std::size_t slot = 0; slot < session->arena->loadout.size(); ++slot) {
        const std::optional<StoredItem>& item = session->arena->loadout[slot];
        if (slot < static_cast<std::size_t>(kLoadoutActiveSlots)) {
            CHECK(item.has_value());
            if (!item) continue;
            CHECK_EQ(item->petalType, zapId);
            CHECK(item->rarity == Rarity::Common);
        } else {
            CHECK(!item.has_value());
        }
    }
    // A Petal design turns up on the ground every thirty seconds somebody is
    // playing, of any tier from common to apex, one copy for whoever gets
    // there first. Made due again and again, it lays one each time.
    {
        double& clock = GameServerPeer::customPetalDropClock(h.server);
        const double now = GameServerPeer::clockMillis(h.server);
        CHECK(clock > now);
        CHECK(clock <= now + kCustomPetalDropIntervalMillis);
        // Get the zap drops.
        // Callback time O(entities), space O(1).
        const auto zapDrops = [&] {
            std::vector<Entity> found;
            Query<DropTag, Transform, DropItem> items{h.server.world()};
            // Collect matching items.
            // Callback time O(1), space O(1) (amortized).
            items.each([&](Entity e, DropTag&, Transform& t, DropItem& item) {
                if (t.realm == kCustomRealm && item.configIndex == zap && item.singleCopy) {
                    found.push_back(e);
                }
            });
            return found;
        };
        const std::size_t before = zapDrops().size();
        constexpr int kForced = 40;
        for (int i = 0; i < kForced; ++i) {
            clock = GameServerPeer::clockMillis(h.server);
            h.step(1, {&artist, &rival});
            CHECK(clock > GameServerPeer::clockMillis(h.server));
        }
        const std::vector<Entity> laid = zapDrops();
        // A drop that landed under the flower may be in its bag already.
        int bagged = 0;
        for (int t = 0; t < kRarityCount; ++t) {
            bagged += session->arena->itemCount(static_cast<Rarity>(t), zapId);
        }
        CHECK_EQ(laid.size() - before + static_cast<std::size_t>(bagged),
                 static_cast<std::size_t>(kForced));
        std::array<int, kRarityCount> dropTiers{};
        for (const Entity e : laid) {
            const Rarity tier = h.server.world().get<DropItem>(e).rarity;
            CHECK(rarityIndex(tier) <= rarityIndex(Rarity::Apex));
            ++dropTiers[static_cast<std::size_t>(rarityIndex(tier))];
            // Cleared away, and the clock put off: the rest of this test
            // counts drops and Zaps of its own.
            h.server.world().get<Lifetime>(e).remainingSeconds = 0.0;
        }
        int dropDistinct = 0;
        for (const int n : dropTiers) dropDistinct += n > 0 ? 1 : 0;
        CHECK(dropDistinct >= 4);
        session->arena->inventory = Json::object();
        clock = GameServerPeer::clockMillis(h.server) + 1e12;
        h.step(2, {&artist, &rival});
        CHECK(zapDrops().empty());
    }
    // PVP is on in the mode.
    const Entity body = GameServerPeer::bodyOf(h.server, "artist");
    CHECK(h.server.world().get<Faction>(body).friendlyFireEnabled);

    // The ground is the endless generator's, cut to a square four times the
    // arena across, centred on the generator's origin; the flower stands on
    // open ground inside it.
    const Terrain& terrain = h.server.terrain();
    CHECK(terrain.isEndless(kCustomRealm));
    const Rect bounds = terrain.realmBounds(kCustomRealm);
    CHECK_NEAR(bounds.x, -kCustomReachTiles * kTileSize, 1e-9);
    CHECK_NEAR(bounds.w, 2.0 * kCustomReachTiles * kTileSize, 1e-9);
    CHECK(bounds.w >= 4.0 * 2.0 * kArenaRadius);
    const Vec2 arrived = h.server.world().get<Transform>(body).position;
    CHECK(arrived.x > bounds.left() && arrived.x < bounds.right());
    CHECK(arrived.y > bounds.top() && arrived.y < bounds.bottom());
    CHECK(!terrain.blocked(arrived, kCustomRealm));
    // Past the edge is solid, and nothing is let out.
    CHECK(terrain.blocked({bounds.right() + 100.0, 0.0}, kCustomRealm));
    const Vec2 held = terrain.clampInside({bounds.right() + 5000.0, 0.0}, 20.0, kCustomRealm);
    CHECK(held.x < bounds.right());
    // Its own world, not the Infinite's: another seed's ground.
    bool infinite = false;
    for (int r = 0; r < kMaxRealms; ++r) {
        const Realm other = static_cast<Realm>(r);
        if (other != kCustomRealm && terrain.isEndless(other)) {
            infinite = true;
            CHECK(terrain.endlessWorld(other) != terrain.endlessWorld(kCustomRealm));
        }
    }
    CHECK(infinite);

    // Its mobs are the designs: the square fills with Bugs, of every tier
    // from common to ultra and none above, each on open ground inside it.
    std::array<int, kRarityCount> tiers{};
    // Check the matching mob.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&artist, &rival}, [&] {
        int count = 0;
        tiers.fill(0);
        Query<MobTag, Transform, MobType> mobs{h.server.world()};
        // Count matching mobs.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, Transform& t, MobType& type) {
            if (t.realm != kCustomRealm) return;
            CHECK_EQ(type.configIndex, bug);
            CHECK(rarityIndex(type.rarity) <= rarityIndex(Rarity::Ultra));
            CHECK(t.position.x > bounds.left() && t.position.x < bounds.right());
            ++tiers[static_cast<std::size_t>(rarityIndex(type.rarity))];
            ++count;
        });
        return count >= 20;
    }, static_cast<int>(30 * net::kTicksPerSecond)));
    int distinct = 0;
    for (const int n : tiers) distinct += n > 0 ? 1 : 0;
    CHECK(distinct >= 3);
    // On the Rift's ladders, as florr's Rift is: health the ladder cubed and
    // damage the ladder itself, far below the game's own above common.
    {
        int checked = 0;
        Query<MobTag, Transform, MobType, Health, ContactDamage> mobs{h.server.world()};
        // Check the health of the mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, Transform& t, MobType& type, Health& health,
                      ContactDamage& contact) {
            if (t.realm != kCustomRealm || type.configIndex != bug) return;
            const MobStats& rift = content().mobStats(bug, type.rarity, StatScaling::Rift);
            CHECK_NEAR(health.max, content().mob(bug).health * riftMobHealthScale(type.rarity),
                       1e-6);
            CHECK_NEAR(health.max, rift.health, 1e-6);
            CHECK_NEAR(contact.amount, rift.damage, 1e-6);
            if (type.rarity != Rarity::Common) {
                CHECK(health.max < content().mobStats(bug, type.rarity).health);
            }
            ++checked;
        });
        CHECK(checked >= 20);
    }
    // The server bakes no chunk of the square's outside.
    CHECK(terrain.residentChunkCount(kCustomRealm) <= 4);

    // The apex clock: started by the first flower in, five minutes out. Made
    // due, it puts an apex Bug on the square, says so to everyone, and
    // starts again.
    ModeSpawner& modes = GameServerPeer::modes(h.server);
    const double now = GameServerPeer::clockMillis(h.server);
    CHECK(modes.nextCustomApexMillis() > now);
    CHECK(modes.nextCustomApexMillis() <= now + kCustomApexIntervalMillis);
    modes.scheduleCustomApex(now);
    // Get the number of apexes.
    // Callback time O(mobs), space O(1).
    const auto apexCount = [&] {
        int n = 0;
        Query<MobTag, Transform, MobType> mobs{h.server.world()};
        // Count matching mobs.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, Transform& t, MobType& type) {
            if (t.realm == kCustomRealm && type.rarity == Rarity::Apex) ++n;
        });
        return n;
    };
    // Check the expected apex count.
    // Callback time O(mobs), space O(1).
    CHECK(h.stepUntil({&artist, &rival, &picker, &elsewhere}, [&] { return apexCount() == 1; }));
    // Told to the mode: whoever is in it (the artist), and whoever has it
    // picked on the title screen -- and to nobody else: not a player with
    // another mode picked, nor the rival, signed in but never in the mode.
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&artist, &rival, &picker, &elsewhere}, [&] {
        return sawText(artist, "in the Custom mode") && sawText(picker, "in the Custom mode");
    }));
    h.step(10, {&artist, &rival, &picker, &elsewhere});
    CHECK(!sawText(elsewhere, "in the Custom mode"));
    CHECK(!sawText(rival, "in the Custom mode"));
    CHECK(modes.nextCustomApexMillis() >
          GameServerPeer::clockMillis(h.server) + kCustomApexIntervalMillis * 0.9);
    // And not another one before the clock comes round again.
    h.step(static_cast<int>(2 * net::kTicksPerSecond), {&artist, &rival});
    CHECK_EQ(apexCount(), 1);

    // The loot system has run since: the design's rows are in its tables.
    CHECK_EQ(GameServerPeer::loot(h.server).dropTables().forMob(bug).size(), std::size_t(3));

    // A Bug killed by the flower leaves the petal design: on the ground, or
    // already in the bag of a flower standing on it.
    PlayerRecord& run = *session->arena;
    // Get the zap held.
    // Callback time O(entities + log fields + bytes), space O(bytes).
    const auto zapHeld = [&] {
        int held = 0;
        for (int t = 0; t < kRarityCount; ++t) {
            held += run.itemCount(static_cast<Rarity>(t), zapId);
        }
        Query<DropTag, DropItem> items{h.server.world()};
        // Count matching items.
        // Callback time O(1), space O(1).
        items.each([&](Entity, DropTag&, DropItem& item) {
            if (item.configIndex == zap) ++held;
        });
        return held;
    };
    {
        Entity victim = NULL_ENTITY;
        Query<MobTag, Transform, MobType> mobs{h.server.world()};
        // Check the matching mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity e, MobTag&, Transform& t, MobType& type) {
            if (t.realm == kCustomRealm && type.configIndex == bug && victim == NULL_ENTITY) {
                victim = e;
            }
        });
        CHECK(victim != NULL_ENTITY);
        if (victim != NULL_ENTITY) {
            World& world = h.server.world();
            world.get<Transform>(victim).position =
                world.get<Transform>(body).position + Vec2{300.0, 0.0};
            Health& health = world.get<Health>(victim);
            world.get<Bounty>(victim).credit(body, health.max);
            health.current = 0.0;
            world.add<Dead>(victim, Dead{body});
            // Check whether the player has a Zap.
            // Callback time O(entities + log fields + bytes), space O(bytes).
            CHECK(h.stepUntil({&artist, &rival}, [&] { return zapHeld() > 0; }));
        }
    }

    // Picked up, it is banked under its own key -- `custom_petal:<skin id>`,
    // not a `petal_` one -- in the mode's record, never the account's.
    // Check whether the player received the reward.
    // Callback time O(log fields + bytes), space O(bytes).
    const auto bagged = [&] {
        int n = 0;
        for (int t = 0; t < kRarityCount; ++t) n += run.itemCount(static_cast<Rarity>(t), zapId);
        return n;
    };
    // Check the dropped items.
    // Callback time O(entities + log fields + bytes), space O(bytes).
    CHECK(h.stepUntil({&artist, &rival}, [&] {
        Query<DropTag, Transform, DropItem> items{h.server.world()};
        // Set the position of the item.
        // Callback time O(1), space O(1).
        items.each([&](Entity, DropTag&, Transform& t, DropItem& item) {
            if (item.configIndex == zap) h.server.world().get<Transform>(body).position = t.position;
        });
        return bagged() > 0;
    }));
    CHECK(run.inventory.dump().find("petal_custom") == std::string::npos);
    CHECK(GameServerPeer::record(h.server, "artist").inventory.dump().find("custom_petal") ==
          std::string::npos);

    // Three petals better than the rest: the death costs those three. A
    // Basic, however rare, is never taken -- nor the ring's common Zaps,
    // outranked by all three. The bag is emptied first: the Bug killed above may have been any tier, and so
    // may the Zap it left.
    run.inventory = Json::object();
    run.addItem(Rarity::Apex, "petal_basic", 1);
    // Look up the ring.
    // Callback time O(slots * bytes), space O(bytes).
    const std::string ringBefore = [&] {
        std::string out;
        for (const auto& slot : run.loadout) out += slot ? slot->petalType + "," : "-,";
        return out;
    }();
    run.addItem(Rarity::Mythic, "petal_rose", 1);
    run.addItem(Rarity::Legendary, "petal_stinger", 2);
    run.addItem(Rarity::Rare, "petal_leaf", 1);
    // Count the drops.
    // Callback time O(entities), space O(1).
    const auto countDrops = [&] {
        int drops = 0;
        Query<DropTag, Transform, DropItem> items{h.server.world()};
        // Count matching items.
        // Callback time O(1), space O(1).
        items.each([&](Entity, DropTag&, Transform& t, DropItem& item) {
            // A mob's loot is a copy per flower; a death's is one in all.
            if (t.realm != kCustomRealm || !item.singleCopy) return;
            ++drops;
        });
        return drops;
    };
    const int before = countDrops();
    Health& health = h.server.world().get<Health>(body);
    health.invulnerableUntilMillis = 0;
    health.current = 0;
    h.server.world().add<Dead>(body, Dead{NULL_ENTITY});
    // Check whether three more drops appeared.
    // Callback time O(entities), space O(1).
    CHECK(h.stepUntil({&artist, &rival}, [&] { return countDrops() >= before + 3; }));
    CHECK_EQ(countDrops(), before + 3);
    CHECK_EQ(run.itemCount(Rarity::Mythic, "petal_rose"), 0);
    CHECK_EQ(run.itemCount(Rarity::Legendary, "petal_stinger"), 0);
    CHECK_EQ(run.itemCount(Rarity::Rare, "petal_leaf"), 1);
    CHECK_EQ(run.itemCount(Rarity::Apex, "petal_basic"), 1);
    {
        std::string ringAfter;
        for (const auto& slot : run.loadout) ringAfter += slot ? slot->petalType + "," : "-,";
        CHECK_EQ(ringAfter, ringBefore);
    }
    CHECK(sawText(artist, "You dropped"));

    // Leaving keeps the record for the next visit; the account never saw any
    // of it.
    artist.leaveGame();
    // Check whether the session left the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&artist, &rival}, [&] { return !session->playing(); }));
    CHECK(!session->customRun);
    CHECK(GameServerPeer::customRuns(h.server).count(session->userId) == 1);
    CHECK_EQ(GameServerPeer::record(h.server, "artist").inventory.dump(), accountBag);
    CHECK_NEAR(GameServerPeer::record(h.server, "artist").stars, 700.0, 1e-9);
    artist.joinGame(1000, 800, kCustomSpawnChoice, "Artist");
    CHECK(h.stepUntil({&artist, &rival},
                      // Check whether the client is in the game.
                      // Callback time O(1), space O(1).
                      [&] { return artist.status() == NetClient::Status::Playing; }));
    CHECK(session->customRun && session->arena);
    if (session->arena) CHECK_EQ(session->arena->itemCount(Rarity::Rare, "petal_leaf"), 1);

    // A deleted design is retired: no more of it, but it is still a mob.
    const std::string skinId = content().mob(bug).creationSkinId;
    artist.deleteSkin(skinId);
    // Check the mob state.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&artist, &rival}, [&] { return content().mob(bug).creationRetired; }));
    CHECK_EQ(content().mobCount(), files + 1);

    // The process-wide registry is every later test's: back to the files.
    std::string error;
    loadContent(flix::testsupport::dataDir(), error);
}

// Check that custom designs cannot enter a regular biome through drops or saved gear.
// Time O(setup + ticks * tickCost), space O(state).
TEST(custom_designs_cannot_enter_a_regular_biome_through_drops_or_saved_gear) {
    Harness h("custom-namespace", seedAccounts, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient artist;
    CHECK(loginAs(h, artist, "artist", "hunter2!"));
    ContentRegistry& registry = mutableContent();
    std::string error;
    const Json petal = creationEntry(SkinKind::Petal, "Zap", bugShapes(),
                                     defaultCreationStats(SkinKind::Petal));
    const Json mob = creationEntry(SkinKind::Mob, "Bug", bugShapes(), bugStats());
    CHECK_EQ(registry.putCreationPetal(kInvalidIndex, "custom_mob:bug", petal, false, error),
             kInvalidIndex);
    CHECK_EQ(registry.putCreationMob(kInvalidIndex, "custom_petal:zap", mob, false, {}, error),
             kInvalidIndex);
    const auto zap = registry.putCreationPetal(kInvalidIndex, "sk_zap", petal, false, error);
    const auto bug = registry.putCreationMob(kInvalidIndex, "sk_bug", mob, false, {}, error);
    CHECK(zap != kInvalidIndex && bug != kInvalidIndex);
    CHECK(!petalSellable(zap));
    World& world = h.server.world();
    LootSystem& loot = GameServerPeer::loot(h.server);
    NpcSystem npcs;
    for (const Realm realm : {Realm::Overworld, Realm::Maze, Realm::Arena, kAdminArenaRealm, kWavesRealm}) {
        CHECK(loot.spawnDrop(world, zap, Rarity::Common, {}, realm, {}) == NULL_ENTITY);
        CHECK(npcs.spawnNpc(world, h.server.terrain(), registry, bug, Rarity::Common, {}, realm,
                            h.clock) == NULL_ENTITY);
    }
    const Entity drop = loot.spawnDrop(world, zap, Rarity::Common, {}, kCustomRealm, {});
    CHECK(drop != NULL_ENTITY);

    // Even if a bad record already contains a design, it cannot be worn,
    // advertised in the profile, or spent through a request by numeric index.
    const std::string key = registry.petal(zap).id;
    {
        PlayerRecord& record = GameServerPeer::record(h.server, "artist");
        record.addItem(Rarity::Common, key, 10);
        record.loadout.resize(kLoadoutSlots);
        record.loadout[0] = petalItem(key, Rarity::Common);
        record.loadout[1].reset();
        record.recordKill(registry.mob(bug).id, Rarity::Apex);
    }
    artist.joinGame(1000, 800, "garden");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&artist}, [&] { return artist.status() == NetClient::Status::Playing; }));
    const Entity body = GameServerPeer::bodyOf(h.server, "artist");
    if (body != NULL_ENTITY && world.isAlive(drop)) {
        world.get<Transform>(drop) = world.get<Transform>(body);
        artist.setLoadoutSlot(1, zap, Rarity::Common);
        artist.requestCraft(zap, Rarity::Common, 5);
        // Check whether the crafting result has arrived.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&artist}, [&] { return artist.craftOutcome().pending; }));
        CHECK(!artist.craftOutcome().success);
        CHECK(!world.isAlive(drop));
        CHECK(world.get<Loadout>(body).slots[0].empty());
        CHECK(world.get<Loadout>(body).slots[1].empty());
        CHECK(artist.profile().loadout[0].empty());
        CHECK_EQ(artist.profile().stackCount(zap, Rarity::Common), 0u);
        CHECK_EQ(artist.profile().killCount(bug, Rarity::Apex), 0u);
        CHECK_EQ(GameServerPeer::record(h.server, "artist").itemCount(Rarity::Common, key), 10);
        artist.sendChat("/profile");
        // Check whether the requested profile is visible.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&artist}, [&] { return artist.playerProfileView().name == "artist"; }));
        const PlayerProfileView& card = artist.playerProfileView();
        CHECK_EQ(card.killCount(bug, Rarity::Apex), 0u);
        CHECK_EQ(card.mobsKilled, 0.0);
        for (const auto& stack : card.inventory) CHECK(stack.petalIndex != zap);
    } else {
        CHECK(false);
    }
    CHECK(loadContent(flix::testsupport::dataDir(), error));
}

// Check that a custom apex cannot pay the regular account after leaving.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_custom_apex_cannot_pay_the_regular_account_after_leaving) {
    Harness h("custom-late-loot", seedAccounts, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient artist, picker, rival;
    CHECK(loginAs(h, artist, "artist", "hunter2!"));
    CHECK(loginAs(h, picker, "picker", "hunter2!"));
    CHECK(loginAs(h, rival, "rival", "hunter2!"));
    const std::vector<NetClient*> clients{&artist, &picker, &rival};
    for (NetClient* client : clients) client->joinGame(1000, 800, kCustomSpawnChoice);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] {
        return artist.status() == NetClient::Status::Playing &&
               picker.status() == NetClient::Status::Playing &&
               rival.status() == NetClient::Status::Playing;
    }));
    Session* leaving = GameServerPeer::sessionOf(h.server, "artist");
    Session* waiting = GameServerPeer::sessionOf(h.server, "picker");
    Session* staying = GameServerPeer::sessionOf(h.server, "rival");
    if (!leaving || !waiting || !staying || !staying->arena) { CHECK(false); return; }
    CHECK(leaving->customRun && waiting->customRun && staying->customRun);

    // The same four rose tiers are legal in either inventory.
    CHECK(testsupport::loadPickupDrops(GameServerPeer::loot(h.server), content()));
    World& world = h.server.world();
    const Vec2 at = world.get<Transform>(staying->entity).position;
    const Entity mob = GameServerPeer::spawning(h.server).spawnMob(
        world, h.server.terrain(), content(), content().mobIndex("sponge"), Rarity::Apex,
        at + Vec2{3000.0, 0.0}, kCustomRealm, h.clock, h.probeRng, false);
    if (mob == NULL_ENTITY) { CHECK(false); return; }
    const double hp = world.get<Health>(mob).max;
    world.get<Bounty>(mob).credit(leaving->entity, hp * 0.2);
    world.get<Bounty>(mob).credit(waiting->entity, hp * 0.2);
    world.get<Bounty>(mob).xp = 100;
    // Look up the account.
    // Callback time O(bytes), space O(1).
    const auto account = [&](const Session* session) -> const PlayerRecord& {
        return *h.server.database().findProgress(session->userId);
    };
    const PlayerRecord gardenBefore = account(leaving);
    const PlayerRecord titleBefore = account(waiting);
    const PlayerRecord rivalBefore = account(staying);

    // The server handles LeaveGame before the tick that removes the body.
    // A regular petal under that body is still a Custom drop.
    const Entity old = waiting->entity;
    picker.leaveGame();
    picker.poll(1);
    for (int i = 0; i < 200 && waiting->playing(); ++i) h.server.serviceNetwork(1);
    if (waiting->playing() || !world.isAlive(old)) { CHECK(false); return; }
    const Entity rose = GameServerPeer::loot(h.server).spawnDrop(
        world, content().petalIndex("rose"), Rarity::Rare, world.get<Transform>(old).position,
        kCustomRealm, {old});
    CHECK(rose != NULL_ENTITY);
    artist.leaveGame();
    // Check whether both players left the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] { return !leaving->playing() && !waiting->playing(); }));
    CHECK(!world.isAlive(rose));
    artist.joinGame(1000, 800, "garden");
    // Check whether the player rejoined.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(clients, [&] { return leaving->playing(); }));
    CHECK(!leaving->arena && !leaving->customRun);
    // One contributor has a new body, another is still on the title screen.
    // The finisher in Custom should receive the usual off-screen payout.
    if (!world.isAlive(mob)) { CHECK(false); return; }
    world.get<Transform>(mob).position = at + Vec2{3000.0, 0.0};
    GameServerPeer::damageAndBankKills(h.server, mob, staying->entity, hp * 2, h.clock + 1);
    CHECK(world.has<Dead>(mob));
    h.step(2, clients);
    CHECK_EQ(staying->arena->killCount("sponge", Rarity::Apex), 1);
    CHECK(staying->arena->killCoins > 0);
    CHECK_EQ(staying->arena->itemCount(Rarity::Super, "petal_rose"), 0);
    CHECK_EQ(staying->arena->itemCount(Rarity::Eternal, "petal_rose"), 1);
    CHECK_EQ(staying->arena->itemCount(Rarity::Apex, "petal_rose"), 1);
    // Check whether the wave state stayed the same.
    // Callback time O(bytes + nodes * log fields), space O(depth + bytes).
    const auto unchanged = [](const PlayerRecord& after, const PlayerRecord& before) {
        CHECK_EQ(after.inventory.dump(), before.inventory.dump());
        CHECK_EQ(after.mobKills.dump(), before.mobKills.dump());
        CHECK_EQ(after.killCoins, before.killCoins);
        CHECK_EQ(after.stars, before.stars);
        CHECK_EQ(after.totalXp, before.totalXp);
    };
    unchanged(account(leaving), gardenBefore);
    unchanged(account(waiting), titleBefore);
    unchanged(account(staying), rivalBefore);
}

TEST(terminal_follows_the_custom_universal_lead_across_equips_ties_departures_and_death) {
    Harness h("custom-terminal", seedAccounts, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient artist, rival;
    CHECK(loginAs(h, artist, "artist", "hunter2!"));
    CHECK(loginAs(h, rival, "rival", "hunter2!"));
    const std::vector<NetClient*> both{&artist, &rival};
    for (auto* client : both) client->joinGame(1000, 800, kCustomSpawnChoice);
    CHECK(h.stepUntil(both, [&] {
        return artist.status() == NetClient::Status::Playing &&
               rival.status() == NetClient::Status::Playing;
    }));
    Session* a = GameServerPeer::sessionOf(h.server, "artist");
    Session* b = GameServerPeer::sessionOf(h.server, "rival");
    if (!a || !b || !a->arena || !b->arena) { CHECK(false); return; }
    World& world = h.server.world();
    const auto terminal = content().petalIndex("terminal");
    const auto rose = content().petalIndex("rose");
    const auto leaf = content().petalIndex("leaf");
    const auto rock = content().petalIndex("rock");
    CHECK(terminal != kInvalidIndex);
    CHECK(!petalSellable(terminal));
    CHECK(!titanMayForge(content().petal(terminal)));
    CHECK(!petalIsMobLoot(content(), terminal));
    const auto collect = [&](Session& player, NetClient& client, std::uint16_t petal) {
        const Vec2 at = world.get<Transform>(player.entity).position;
        const auto drop = GameServerPeer::loot(h.server).spawnDrop(
            world, petal, Rarity::Universal, at, kCustomRealm, {player.entity});
        CHECK(drop != NULL_ENTITY);
        CHECK(h.stepUntil(both, [&] {
            return client.profile().stackCount(petal, Rarity::Universal) == 1;
        }));
    };
    collect(*a, artist, rose);
    CHECK_EQ(artist.profile().stackCount(terminal, Rarity::Universal), 1u);
    artist.setLoadoutSlot(0, terminal, Rarity::Universal);
    artist.setLoadoutSlot(1, rose, Rarity::Universal);
    CHECK(h.stepUntil(both, [&] {
        return artist.profile().terminalForms[0] && artist.profile().loadout[1].petalIndex == rose;
    }));
    const auto form = world.get<Loadout>(a->entity).slots[0].terminalForm;
    CHECK(form != kNoPetal && form != terminal);
    CHECK_EQ(artist.profile().loadout[0].petalIndex, terminal);
    CHECK_EQ(artist.profile().equipped(content(), 0).configIndex, form);
    CHECK_EQ(artist.profile().stackCount(terminal, Rarity::Universal), 0u);

    // A full-health slot still reports the form. Break it on the field,
    // then watch the client follow the new form without a loadout edit.
    CHECK(h.stepUntil(both, [&] {
        return !world.get<Loadout>(a->entity).slots[0].broken &&
               artist.view().self().slotReloadRemainingMillis[0] <= 0;
    }, 1200));
    CHECK_EQ(artist.profile().equipped(content(), 0).configIndex, form);
    int broken = 0;
    for (const auto e : world.get<Loadout>(a->entity).spawned) {
        const auto& instance = world.get<PetalInstance>(e);
        if (instance.slot != 0) continue;
        CHECK_EQ(instance.configIndex, form);
        world.get<Health>(e).current = 0;
        ++broken;
    }
    CHECK(broken > 0);
    CHECK(h.stepUntil(both, [&] {
        const auto next = world.get<Loadout>(a->entity).slots[0].terminalForm;
        return next != kNoPetal && next != form && artist.profile().equipped(content(), 0).configIndex == next;
    }, 1200));
    CHECK_EQ(artist.profile().loadout[0].petalIndex, terminal);

    // The equipped Rose counts. Terminal itself cannot turn a 1-2 deficit into a tie.
    collect(*b, rival, leaf);
    CHECK(holdsUniversal(*a->arena, terminal));
    CHECK(!holdsUniversal(*b->arena, terminal));
    collect(*b, rival, rock);
    CHECK(h.stepUntil(both, [&] {
        return artist.profile().loadout[0].empty() && !artist.profile().terminalForms[0] &&
               rival.profile().stackCount(terminal, Rarity::Universal) == 1;
    }));
    CHECK(!holdsUniversal(*a->arena, terminal));
    CHECK(world.get<Loadout>(a->entity).slots[0].empty());

    rival.leaveGame();
    CHECK(h.stepUntil(both, [&] { return !b->customRun; }));
    const auto& waiting = GameServerPeer::customRuns(h.server).at(b->userId);
    CHECK(holdsUniversal(*waiting, terminal));
    collect(*a, artist, rock);
    CHECK(!holdsUniversal(*waiting, terminal));
    CHECK_EQ(artist.profile().stackCount(terminal, Rarity::Universal), 1u);

    // Only the Rose and Rock can fall. The waiting run now leads with one Leaf.
    world.get<Health>(a->entity).current = 0;
    world.add<Dead>(a->entity, Dead{NULL_ENTITY});
    CHECK(h.stepUntil(both, [&] { return holdsUniversal(*waiting, terminal); }));
    CHECK(!holdsUniversal(*a->arena, terminal));
    Query<DropTag, DropItem> drops{world};
    drops.each([&](Entity, DropTag&, DropItem& item) { CHECK(item.configIndex != terminal); });

    // No winner when the last ordinary Universal falls.
    rival.joinGame(1000, 800, kCustomSpawnChoice);
    CHECK(h.stepUntil(both, [&] { return b->playing() && b->customRun; }));
    if (!b->arena) { CHECK(false); return; }
    CHECK(holdsUniversal(*b->arena, terminal));
    world.get<Health>(b->entity).current = 0;
    world.add<Dead>(b->entity, Dead{NULL_ENTITY});
    CHECK(h.stepUntil(both, [&] { return !holdsUniversal(*b->arena, terminal); }));
    CHECK(!holdsUniversal(*a->arena, terminal));
    CHECK(!holdsUniversal(GameServerPeer::record(h.server, "artist"), terminal));
    CHECK(!holdsUniversal(GameServerPeer::record(h.server, "rival"), terminal));
}

// Check that the custom mode has its own titan and universals and plays without levels or talents.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_custom_mode_has_its_own_titan_and_universals_and_plays_without_levels_or_talents) {
    Harness h("custom-titan", seedAccounts, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient artist;
    NetClient rival;
    CHECK(loginAs(h, artist, "artist", "hunter2!"));
    CHECK(loginAs(h, rival, "rival", "hunter2!"));
    const std::vector<NetClient*> both{&artist, &rival};
    World& world = h.server.world();
    const std::uint16_t rose = content().petalIndex("rose");
    const std::uint16_t titanMob = content().mobIndex("titan");
    CHECK(rose != kInvalidIndex && titanMob != kInvalidIndex);
    if (rose == kInvalidIndex || titanMob == kInvalidIndex) return;
    const std::string roseKey = inventoryKey(rose);

    // A titan of the mode's own, on its square, apart from the jungle's.
    Entity titan = NULL_ENTITY;
    int customTitans = 0;
    int elsewhereTitans = 0;
    {
        Query<NpcTag, Npc, Transform> npcs{world};
        // Inspect each NPC.
        // Callback time O(1), space O(1).
        npcs.each([&](Entity e, NpcTag&, Npc& npc, Transform& t) {
            if (npc.configIndex != titanMob) return;
            if (t.realm == kCustomRealm) {
                ++customTitans;
                titan = e;
            } else {
                ++elsewhereTitans;
            }
        });
    }
    CHECK_EQ(customTitans, 1);
    CHECK(elsewhereTitans >= 1);
    if (titan == NULL_ENTITY) return;
    const Rect bounds = h.server.terrain().realmBounds(kCustomRealm);
    const Vec2 titanAt = world.get<Transform>(titan).position;
    CHECK(titanAt.x > bounds.left() && titanAt.x < bounds.right());
    CHECK(titanAt.y > bounds.top() && titanAt.y < bounds.bottom());

    // The rival holds the Universal Rose twice over: on the account, and in
    // a Custom-mode run waiting for its next visit.
    Session* rivalSession = GameServerPeer::sessionOf(h.server, "rival");
    Session* artistSession = GameServerPeer::sessionOf(h.server, "artist");
    CHECK(rivalSession != nullptr && artistSession != nullptr);
    if (rivalSession == nullptr || artistSession == nullptr) return;
    GameServerPeer::record(h.server, "rival").addItem(Rarity::Universal, roseKey, 1);
    {
        auto run = std::make_unique<PlayerRecord>();
        run->loadout.assign(kLoadoutSlots, std::nullopt);
        run->addItem(Rarity::Universal, roseKey, 1);
        GameServerPeer::customRuns(h.server)[rivalSession->userId] = std::move(run);
    }
    // The artist's run: far along, with a talent bought, and seven apex Roses.
    {
        auto run = std::make_unique<PlayerRecord>();
        run->loadout.assign(kLoadoutSlots, std::nullopt);
        run->totalXp = 5.0e7;
        run->skills.set(SkillId::PlayerHealth, 3);
        run->addItem(Rarity::Apex, roseKey, 7);
        // And a legendary Basic on the bar, to see the Rift's ladder on it.
        StoredItem basic;
        basic.petalType = "basic";
        basic.rarity = Rarity::Legendary;
        run->loadout[0] = basic;
        GameServerPeer::customRuns(h.server)[artistSession->userId] = std::move(run);
    }

    artist.joinGame(1000, 800, kCustomSpawnChoice, "Artist");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(both, [&] { return artist.status() == NetClient::Status::Playing; }));
    const Entity body = GameServerPeer::bodyOf(h.server, "artist");
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    h.step(3, both);

    // Rift rules: the level is the run's, but it buys no health and no bite,
    // and the talent tree is not worn.
    CHECK(world.get<PlayerProgress>(body).level > 1);
    CHECK_NEAR(world.get<Health>(body).max, maxHealthForLevel(1), 1e-9);
    CHECK_NEAR(world.get<ContactDamage>(body).amount, bodyDamageForLevel(1), 1e-9);
    CHECK_EQ(world.get<PlayerSkillTree>(body).skills.level(SkillId::PlayerHealth),
             SkillSet{}.level(SkillId::PlayerHealth));
    // Its petals are fielded on the Rift's ladder: a legendary Basic hits for
    // 2.9 times a common one, not 81.
    {
        const std::uint16_t basicIndex = content().petalIndex("basic");
        CHECK(world.get<Loadout>(body).scaling == StatScaling::Rift);
        // Check the state of the entity.
        // Callback time O(petals), space O(1).
        CHECK(h.stepUntil(both, [&] {
            bool seen = false;
            Query<PetalInstance, ContactDamage> petals{world};
            // Check each petal against the expected state.
            // Callback time O(1), space O(1).
            petals.each([&](Entity, PetalInstance& petal, ContactDamage& contact) {
                if (petal.owner != body || petal.configIndex != basicIndex) return;
                CHECK(petal.scaling == StatScaling::Rift);
                CHECK_NEAR(contact.amount,
                           content().petal(basicIndex).damage * riftScale(Rarity::Legendary),
                           1e-6);
                seen = true;
            });
            return seen;
        }, 200));
    }
    // A level gained there changes no stat either.
    CombatSystem::grantXp(world, body, 1.0e9);
    CHECK_NEAR(world.get<Health>(body).max, maxHealthForLevel(1), 1e-9);
    CHECK_NEAR(world.get<ContactDamage>(body).amount, bodyDamageForLevel(1), 1e-9);
    // Nor can a talent be bought or reset there.
    artist.requestUpgradeSkill(SkillId::Damage, 1);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(both, [&] { return sawText(artist, "Talents are disabled in the Custom mode."); }));
    CHECK_EQ(artistSession->arena->skills.level(SkillId::Damage), SkillSet{}.level(SkillId::Damage));

    // The mode's titan forges from the run's apexes, into the run.
    world.get<Transform>(body).position =
        titanAt + Vec2{world.get<Body>(titan).radius + 60.0, 0.0};
    h.step(1, both);
    artist.requestTitanForge(rose);
    // Check the Titan forge result.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil(both, [&] { return artist.titanForgeOutcome().pending; }, 200));
    CHECK(artist.titanForgeOutcome().success);
    PlayerRecord& run = *artistSession->arena;
    CHECK_EQ(run.itemCount(Rarity::Universal, roseKey), 1);
    CHECK_EQ(run.itemCount(Rarity::Universal, "petal_terminal"), 1);
    CHECK_EQ(run.itemCount(Rarity::Apex, roseKey), 2);
    // Taken from the rival's run, refunded there -- and not from the rival's
    // account, which is the main game's, nor given to the artist's.
    const PlayerRecord& rivalRun = *GameServerPeer::customRuns(h.server)[rivalSession->userId];
    CHECK_EQ(rivalRun.itemCount(Rarity::Universal, roseKey), 0);
    CHECK_EQ(rivalRun.itemCount(Rarity::Apex, roseKey), kTitanForgeRefund);
    CHECK_EQ(GameServerPeer::record(h.server, "rival").itemCount(Rarity::Universal, roseKey), 1);
    CHECK_EQ(GameServerPeer::record(h.server, "artist").itemCount(Rarity::Universal, roseKey), 0);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(both, [&] { return sawText(rival, "in the Custom mode"); }));
    // Said to the mode, not the main game.
    const std::string forged = "Universal " + content().petal(rose).name + " has been forged by";
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(both, [&] { return sawText(artist, forged); }));
    h.step(5, both);
    CHECK(!sawText(rival, forged));

    // PVP is on in the mode, but the titan is nobody's duellist: a flower
    // standing in its ring, body and all, takes nothing from it.
    {
        Health& health = world.get<Health>(body);
        health.invulnerableUntilMillis = 0.0;
        health.hitCooldownUntilMillis = 0.0;
        health.current = health.max;
        const double full = health.max;
        for (int i = 0; i < static_cast<int>(4 * net::kTicksPerSecond); ++i) {
            // Held inside the ring's sweep and against the titan's body.
            world.get<Transform>(body).position =
                world.get<Transform>(titan).position +
                Vec2{world.get<Body>(titan).radius + 20.0, 0.0};
            world.get<Health>(body).invulnerableUntilMillis = 0.0;
            h.step(1, both);
        }
        CHECK_NEAR(world.get<Health>(body).current, full, 1e-9);
        CHECK(!world.has<Dead>(body));
    }

    // The mode's titan names the mode's holder.
    // Check the expected rose.
    // Callback time O(bytes + frames), space O(bytes).
    CHECK(h.stepUntil(both, [&] {
        if (artist.titanHolder(rose) == nullptr) artist.requestTitanHolder(rose);
        return artist.titanHolder(rose) != nullptr;
    }, 400));
    if (const std::string* holder = artist.titanHolder(rose)) CHECK_EQ(*holder, std::string("artist"));

    // No kill lines and no pickup lines in the mode. A super falling there is
    // not told; one falling anywhere else is.
    // Build the fallen.
    // Callback time O(T), space O(S) (including mobIndex() and announceBossDefeat()).
    const auto fallen = [&](Realm realm) {
        const Entity mob = world.create();
        world.add<MobTag>(mob);
        world.add<Transform>(mob, Transform{Vec2{0.0, 0.0}, 0.0, realm});
        world.add<MobType>(mob, MobType{content().mobIndex("ladybug"), Rarity::Super, 1.0});
        GameServerPeer::announceBossDefeat(h.server, mob);
        world.destroy(mob);
    };
    fallen(kCustomRealm);
    h.step(5, both);
    CHECK(!sawText(artist, "has been defeated"));
    CHECK(!sawText(rival, "has been defeated"));
    fallen(Realm::Overworld);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(both, [&] { return sawText(rival, "has been defeated"); }));
    GameServerPeer::announceRarePickup(h.server, *artistSession, rose, Rarity::Apex);
    h.step(5, both);
    CHECK(!sawText(artist, "has been collected by"));
    CHECK(!sawText(rival, "has been collected by"));
    GameServerPeer::announceRarePickup(h.server, *rivalSession, rose, Rarity::Apex);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil(both, [&] { return sawText(rival, "has been collected by"); }));
}

// Check that the rift ladders are florrs.
// Time O(T), space O(S) (including loadContent() and dataDir()).
TEST(the_rift_ladders_are_florrs) {
    std::string error;
    CHECK(loadContent(flix::testsupport::dataDir(), error));
    // florr's Rift ladder (client.wasm 0x6be78), and what it makes of a
    // petal and a mob next to the game's own ladders.
    CHECK_NEAR(riftScale(Rarity::Common), 1.0, 1e-12);
    CHECK_NEAR(riftScale(Rarity::Mythic), 3.6, 1e-12);
    CHECK_NEAR(riftScale(Rarity::Super), 5.4, 1e-12);
    CHECK_NEAR(riftScale(Rarity::Apex), 6.4, 1e-12);
    CHECK_NEAR(riftMobHealthScale(Rarity::Ultra), 4.4 * 4.4 * 4.4, 1e-9);
    CHECK(scalingIn(kCustomRealm) == StatScaling::Rift);
    CHECK(scalingIn(Realm::Overworld) == StatScaling::Normal);

    const std::uint16_t basic = content().petalIndex("basic");
    const PetalConfig& petal = content().petal(basic);
    CHECK_NEAR(content().petalStats(basic, Rarity::Mythic, StatScaling::Rift).damage,
               petal.damage * 3.6, 1e-9);
    CHECK_NEAR(content().petalStats(basic, Rarity::Mythic, StatScaling::Rift).health,
               petal.health * 3.6, 1e-9);
    CHECK_NEAR(content().petalStats(basic, Rarity::Mythic).damage, petal.damage * 243.0, 1e-9);
    // Universal keeps its boost over apex on the Rift's ladder too.
    CHECK_NEAR(content().petalStats(basic, Rarity::Universal, StatScaling::Rift).damage,
               petal.damage * 6.4 * kUniversalStrengthBoost, 1e-9);
    // What does not climb with rarity is the same on both.
    CHECK_NEAR(content().petalStats(basic, Rarity::Mythic, StatScaling::Rift).reloadMillis,
               content().petalStats(basic, Rarity::Mythic).reloadMillis, 1e-9);

    const std::uint16_t ladybug = content().mobIndex("ladybug");
    const MobConfig& mob = content().mob(ladybug);
    const MobStats& rift = content().mobStats(ladybug, Rarity::Legendary, StatScaling::Rift);
    CHECK_NEAR(rift.health, mob.health * 2.9 * 2.9 * 2.9, 1e-6);
    CHECK_NEAR(rift.damage, mob.damage * 2.9, 1e-9);
    CHECK_NEAR(rift.radius, content().mobStats(ladybug, Rarity::Legendary).radius, 1e-9);
    CHECK_NEAR(rift.speed, content().mobStats(ladybug, Rarity::Legendary).speed, 1e-9);
}
