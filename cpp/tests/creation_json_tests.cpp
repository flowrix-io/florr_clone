// The skin studio's JSON editor: a design's own petals.json / mobs.json keys
// (CreationStats::entry) and its mob_drops.json rows.
//
// What these hold to: only keys the game reads are kept, less the studio's
// own and the ones a player may not set; every mob a design names is a
// design; counts that multiply bodies are capped; the editor's text reads
// back into the same design it was written from; the rows and the keys cross
// the wire and the database whole; designs naming each other link whatever
// order they arrive in, and never to a file mob; the loot tables grade the
// full rows; and nothing a design does can fill the Custom realm past its
// ceiling.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"
#include "test_data.h"
#include "fixture_content.h"

#include "server/systems/loot.h"
#include "server/systems/mob_ai.h"
#include "server/systems/petals.h"
#include "server/systems/spawning.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/world.h"
#include "shared/game/config.h"
#include "shared/game/creation.h"
#include "shared/game/realm.h"
#include "shared/game/skin_format.h"
#include "shared/game/terrain.h"
#include "shared/net/bytebuffer.h"

#include <algorithm>
#include <string>
#include <vector>

using namespace flix;

namespace {

// Get the blob.
// Time O(1), space O(1).
std::vector<SkinShape> blob() {
    SkinShape body;
    body.t = SkinShapeType::Circle;
    body.r = 20;
    body.fill = "#5aa0e0";
    body.stroke = "#111111";
    body.sw = 3;
    return {body};
}

// Check for the note.
// Time O(n^3), space O(1).
bool hasNote(const std::vector<std::string>& notes, const std::string& needle) {
    // Check whether the entry matches.
    // Callback time O(bytes * pattern), space O(1).
    return std::any_of(notes.begin(), notes.end(), [&](const std::string& n) {
        return n.find(needle) != std::string::npos;
    });
}

// Get the parsed.
// Time O(bytes * log fields), space O(bytes + depth).
Json parsed(const std::string& text) {
    Json out;
    std::string error;
    Json::parse(text, out, error);
    return out;
}

// Load the registry.
// Time O(T), space O(S) (including load() and dataDir()).
bool loadRegistry(ContentRegistry& registry) {
    std::string error;
    return registry.load(flix::testsupport::dataDir(), error);
}

} // namespace

// Check that a petal designs JSON keeps game keys and drops and caps the rest.
// Time O(log fields + bytes + T), space O(bytes + S).
TEST(a_petal_designs_json_keeps_game_keys_and_drops_and_caps_the_rest) {
    std::vector<std::string> notes;
    const std::string kept = sanitizeCreationEntry(SkinKind::Petal, R"({
        "poison": 0.05, "poisonDuration": 3000,
        "projectile": {"speed": 40, "count": 40, "summonMobType": "bee", "summonMax": 9},
        "petMobType": "custom_mob:sk_friend", "petCount": 30, "petCountMax": 30,
        "cameraZoom": 9, "lightRadius": 1e9,
        "isAdminPetal": true, "tradable": true, "petMobRandom": true,
        "equipFlags": "Crown",
        "damage": 99999, "price": 1,
        "playerModifiers": {"playerRadius": 100, "speed": 1.2},
        "notAKey": 3
    })", &notes);
    const Json entry = parsed(kept);
    CHECK(entry.isObject());
    // Behaviours stay as written.
    CHECK_NEAR(entry["poison"].asDouble(), 0.05, 1e-12);
    CHECK_EQ(entry["poisonDuration"].asInt(), 3000);
    CHECK_EQ(entry["petMobType"].asString(), std::string("custom_mob:sk_friend"));
    CHECK_NEAR(entry["playerModifiers"]["speed"].asDouble(), 1.2, 1e-12);
    // Bodies per petal, capped.
    CHECK_EQ(entry["projectile"]["count"].asInt(), 8);
    CHECK_EQ(entry["petCount"].asInt(), 4);
    CHECK_EQ(entry["petCountMax"].asInt(), 4);
    // A summon of a file mob is not a design's.
    CHECK(!entry["projectile"].contains("summonMobType"));
    CHECK(!entry["projectile"].contains("summonMax"));
    // One body's reach, and the camera.
    CHECK_NEAR(entry["cameraZoom"].asDouble(), 2.0, 1e-12);
    CHECK_NEAR(entry["lightRadius"].asDouble(), 2000.0, 1e-12);
    CHECK_NEAR(entry["playerModifiers"]["playerRadius"].asDouble(), 4.0, 1e-12);
    // Never a player's to set, the studio's own, and nothing the game reads.
    for (const char* gone : {"isAdminPetal", "tradable", "petMobRandom", "equipFlags", "damage",
                             "price", "notAKey"}) {
        CHECK(!entry.contains(gone));
    }
    CHECK(hasNote(notes, "\"isAdminPetal\" can't be set"));
    CHECK(hasNote(notes, "\"damage\" is set by the studio"));
    CHECK(hasNote(notes, "\"notAKey\" is not a key the game reads"));
    CHECK(hasNote(notes, "\"bee\" is not a mob design"));
    CHECK(hasNote(notes, "\"petCount\" 30 is past what a design may use; 4 instead"));
    // Sanitised once is sanitised: the stored form is a fixed point.
    CHECK_EQ(sanitizeCreationEntry(SkinKind::Petal, kept), kept);
    // A file mob as a pet is refused outright.
    notes.clear();
    CHECK(sanitizeCreationEntry(SkinKind::Petal, R"({"petMobType": "bee"})", &notes).empty());
    CHECK(hasNote(notes, "not a mob design"));
}

// Check that a mob designs JSON names only designs and caps its broods.
// Time O(log fields + bytes + T), space O(bytes + S).
TEST(a_mob_designs_json_names_only_designs_and_caps_its_broods) {
    std::vector<std::string> notes;
    const Json entry = parsed(sanitizeCreationEntry(SkinKind::Mob, R"({
        "death_spawn": {"mobType": "custom_mob:sk_child", "count": 500},
        "periodic_spawn": {"mobType": "custom_mob:sk_child", "maxAlive": 1000, "intervalMs": 10},
        "ambush": {"mobType": "ant_baby", "count": 4},
        "initial_spawns": ["custom_mob:a", "bee", "custom_petal:zap", "custom_mob:",
                           "custom_mob:custom_petal:zap", "custom_mob:b"],
        "queen": "queen_ant",
        "projectile": {"petalType": "stinger", "count": 3},
        "min_rarity": "apex",
        "npc": {"service": "shop"}, "dungeon": {"map": "x"}, "replace_chance": 1,
        "intangible": true, "groups": ["garden"],
        "light_radius": 300, "armor": 5
    })", &notes));
    CHECK(entry.isObject());
    CHECK_EQ(entry["death_spawn"]["count"].asInt(), 8);
    CHECK_EQ(entry["periodic_spawn"]["maxAlive"].asInt(), 8);
    CHECK_EQ(entry["periodic_spawn"]["intervalMs"].asInt(), 1000);
    // Only designs spawn in the Custom mode: a file mob anywhere is refused.
    CHECK(!entry.contains("ambush"));
    CHECK(!entry.contains("queen"));
    CHECK_EQ(entry["initial_spawns"].size(), std::size_t(2));
    CHECK_EQ(entry["initial_spawns"][std::size_t(1)].asString(), std::string("custom_mob:b"));
    // Any petal may be shot.
    CHECK_EQ(entry["projectile"]["petalType"].asString(), std::string("stinger"));
    // Its crowd is common to ultra: no floor above that.
    CHECK_EQ(entry["min_rarity"].asString(), std::string("ultra"));
    for (const char* gone : {"npc", "dungeon", "replace_chance", "intangible", "groups"}) {
        CHECK(!entry.contains(gone));
    }
    CHECK_EQ(entry["armor"].asInt(), 5);
    CHECK(hasNote(notes, "\"npc\" can't be set"));
    // Past kMaxCreationEntryBytes, none of it is kept.
    std::string big = "{\"color\": \"#";
    big += std::string(kMaxCreationEntryBytes, 'a');
    big += "\"}";
    notes.clear();
    CHECK(sanitizeCreationEntry(SkinKind::Mob, big, &notes).empty());
    CHECK(hasNote(notes, "bytes"));
    // And a petal key is no mob key.
    CHECK(sanitizeCreationEntry(SkinKind::Mob, R"({"petCount": 2})").empty());
}

// Check that the stats JSON reads back into the design it was written from.
// Time O(bytes + log fields + T), space O(bytes + S).
TEST(the_stats_json_reads_back_into_the_design_it_was_written_from) {
    for (const SkinKind kind : {SkinKind::Petal, SkinKind::Mob}) {
        CreationStats stats = defaultCreationStats(kind);
        stats.damage = 25;
        stats.ai = CreationAi::Hostile;
        stats = sanitizeCreationStats(kind, stats);
        const std::string text = creationEditorText(kind, "Blob", blob(), stats);
        // No picture, no name, no derived price in the box.
        CHECK(text.find("\"image\"") == std::string::npos);
        CHECK(text.find("\"name\"") == std::string::npos);
        CHECK(text.find("\"price\"") == std::string::npos);
        CreationStats back = stats;
        std::vector<std::string> notes;
        std::string error;
        CHECK(applyCreationEditorText(kind, "Blob", blob(), text, stats, back, notes, error));
        CHECK(back == stats);
        CHECK(back.entry.empty());
        CHECK(notes.empty());
    }

    // A mob: a studio number moved, one past its bound, and keys of its own.
    const CreationStats mob = sanitizeCreationStats(SkinKind::Mob, defaultCreationStats(SkinKind::Mob));
    Json doc = parsed(creationEditorText(SkinKind::Mob, "Blob", blob(), mob));
    doc["health"] = 5000;
    doc["damage"] = 1e9;
    doc["ai_type"] = "hostile";
    doc["xp"] = 7;
    doc["poison"] = 0.1;
    doc["death_spawn"] = parsed(R"({"mobType": "custom_mob:sk_child", "count": 2})");
    doc["name"] = "Renamed";
    CreationStats back = mob;
    std::vector<std::string> notes;
    std::string error;
    CHECK(applyCreationEditorText(SkinKind::Mob, "Blob", blob(), doc.dump(2), mob, back, notes,
                                  error));
    CHECK_NEAR(back.health, 5000.0, 1e-9);
    CHECK_NEAR(back.damage, creationLimits(SkinKind::Mob).maxDamage, 1e-9);
    CHECK(back.ai == CreationAi::Hostile);
    CHECK_NEAR(back.xp, 7.0, 1e-9);
    CHECK(hasNote(notes, "\"damage\""));
    CHECK(hasNote(notes, "\"name\" is the name box"));
    // Only its own keys: the derived ones it left as shown (chase speed,
    // cooldown, colour) follow the numbers, and the range the new AI derives
    // is not pinned at the old one's.
    const Json own = parsed(back.entry);
    CHECK(own.isObject());
    CHECK_EQ(own.size(), std::size_t(2));
    CHECK(own.contains("poison"));
    CHECK(own.contains("death_spawn"));
    const Json entry = creationEntry(SkinKind::Mob, "Blob", blob(), back);
    CHECK_NEAR(entry["poison"].asDouble(), 0.1, 1e-12);
    CHECK_EQ(entry["death_spawn"]["count"].asInt(), 2);
    CHECK_EQ(entry["name"].asString(), std::string("Blob"));
    // A hostile one's range, not the neutral one's the text still showed.
    CHECK_EQ(entry["range"].asInt(), 300);

    // Written again from the design as it now is: its own keys show, and
    // read back as its own -- a derived key the designer DID change is
    // pinned, and one taken out is gone.
    Json again = parsed(creationEditorText(SkinKind::Mob, "Blob", blob(), back));
    CHECK_NEAR(again["poison"].asDouble(), 0.1, 1e-12);
    again["range"] = 450;
    again.erase("death_spawn");
    CreationStats edited = back;
    CHECK(applyCreationEditorText(SkinKind::Mob, "Blob", blob(), again.dump(2), back, edited, notes,
                                  error));
    const Json ownAgain = parsed(edited.entry);
    CHECK_EQ(ownAgain.size(), std::size_t(2));
    CHECK_EQ(ownAgain["range"].asInt(), 450);
    CHECK(ownAgain.contains("poison"));
    CHECK(!ownAgain.contains("death_spawn"));

    // Text that does not parse leaves the design as it was.
    CreationStats untouched = back;
    CHECK(!applyCreationEditorText(SkinKind::Mob, "Blob", blob(), "{\"health\": ", back,
                                   untouched, notes, error));
    CHECK(!error.empty());
    CHECK(untouched == back);
    CHECK(!applyCreationEditorText(SkinKind::Mob, "Blob", blob(), "[1, 2]", back, untouched, notes,
                                   error));
    CHECK(untouched == back);
}

// Check that the drops JSON takes full rows and they cross the wire and the database.
// Time O(bytes + log fields + T), space O(bytes + S).
TEST(the_drops_json_takes_full_rows_and_they_cross_the_wire_and_the_database) {
    CreationStats stats = defaultCreationStats(SkinKind::Mob);
    std::vector<std::string> notes;
    std::string error;
    CHECK(applyCreationDropsEditorText(R"({"drops": [
        {"type": "petal", "itemType": "rose", "rarity": "rare", "probability": 0.4,
         "minQuantity": 2, "maxQuantity": 3},
        {"itemType": "c++", "rarity": "common", "probability": 0.1, "bonus": true,
         "minMobRarity": "epic", "maxMobRarity": "mythic", "sameTier": true},
        {"itemType": "stinger", "probability": 2, "maxQuantity": 50, "sameTier": true},
        {"itemType": "leaf", "rarity": "universal", "probability": 0.5},
        {"type": "consumable", "itemType": "x", "probability": 1},
        {"probability": 0.5},
        {"itemType": "leaf", "probability": 0.2, "universalProbability": 0.5}
    ]})", stats, notes, error));
    CHECK_EQ(stats.drops.size(), std::size_t(5));
    const CreationDrop& rose = stats.drops[0];
    CHECK_EQ(rose.petal, std::string("rose"));
    CHECK(rose.rarity == Rarity::Rare);
    CHECK_EQ(rose.minQuantity, 2);
    CHECK_EQ(rose.maxQuantity, 3);
    const CreationDrop& cpp = stats.drops[1];
    CHECK(cpp.bonus);
    CHECK(cpp.minMobRarity == Rarity::Epic);
    CHECK(cpp.maxMobRarity == Rarity::Mythic);
    CHECK(cpp.sameTier);
    // Held to the file's rules: a chance of 1 at most, ten copies at most,
    // and the bonus options off a row that is no bonus.
    const CreationDrop& stinger = stats.drops[2];
    CHECK_NEAR(stinger.chance, 1.0, 1e-12);
    CHECK_EQ(stinger.maxQuantity, kMaxCreationDropQuantity);
    CHECK(!stinger.sameTier);
    // A tier past the ladder is left at common.
    CHECK(stats.drops[3].rarity == Rarity::Common);
    CHECK(hasNote(notes, "row 4: \"rarity\" must be a tier"));
    CHECK(hasNote(notes, "row 5: only \"petal\" rows"));
    CHECK(hasNote(notes, "row 6: \"itemType\""));
    CHECK(hasNote(notes, "universalProbability"));

    // The editor's text reads back to the same rows.
    CreationStats again = defaultCreationStats(SkinKind::Mob);
    CHECK(applyCreationDropsEditorText(creationDropsEditorText(stats), again, notes, error));
    CHECK(again.drops == stats.drops);
    CHECK(notes.empty());

    // The wire and the database keep every field, and the entry keys.
    stats.entry = sanitizeCreationEntry(SkinKind::Mob, R"({"poison": 0.2, "armor": 3})");
    CHECK(!stats.entry.empty());
    ByteWriter w;
    writeCreationStats(w, stats);
    ByteReader r(w.buffer().data(), w.buffer().size());
    CreationStats wire;
    CHECK(readCreationStats(r, wire));
    CHECK(wire == stats);
    CHECK(creationStatsFromJson(SkinKind::Mob, creationStatsToJson(stats)) == stats);
    // A row the Drops view made is stored as it always was.
    CreationStats plain = defaultCreationStats(SkinKind::Mob);
    plain.drops = {CreationDrop{"rose", 0.5}};
    const Json stored = creationStatsToJson(plain);
    CHECK_EQ(stored["drops"][std::size_t(0)].size(), std::size_t(2));
    CHECK(!stored.contains("entry"));

    // As data/mob_drops.json writes them, for Export and the offline page.
    const Json table = creationDropEntry(stats);
    CHECK_EQ(table["drops"][std::size_t(0)]["rarity"].asString(), std::string("rare"));
    CHECK_EQ(table["drops"][std::size_t(0)]["maxQuantity"].asInt(), 3);
    CHECK(table["drops"][std::size_t(1)]["bonus"].asBool());
}

// Check that designs naming each other link in any order and never to a file mob.
// Time O(bytes + log fields + T), space O(bytes + S).
TEST(designs_naming_each_other_link_in_any_order_and_never_to_a_file_mob) {
    ContentRegistry registry;
    CHECK(loadRegistry(registry));
    if (!registry.loaded()) return;
    std::string error;

    // A petal that hatches a mob design, put before the mob exists (petals
    // load first).
    CreationStats pet = defaultCreationStats(SkinKind::Petal);
    pet.entry = sanitizeCreationEntry(SkinKind::Petal,
                                      R"({"petMobType": "custom_mob:sk_child", "petCount": 2})");
    const std::uint16_t egg = registry.putCreationPetal(
        kInvalidIndex, "sk_egg", creationEntry(SkinKind::Petal, "Egg", blob(), pet), false, error);
    CHECK(egg != kInvalidIndex);
    CHECK(registry.petal(egg).petMobIndex == kInvalidIndex);
    CHECK(!registry.lastCreationWarnings().empty());

    // A mob whose death spawns that same design, also before it exists.
    CreationStats parent = defaultCreationStats(SkinKind::Mob);
    parent.entry = sanitizeCreationEntry(
        SkinKind::Mob, R"({"death_spawn": {"mobType": "custom_mob:sk_child", "count": 3}})");
    const std::uint16_t mother = registry.putCreationMob(
        kInvalidIndex, "sk_mother", creationEntry(SkinKind::Mob, "Mother", blob(), parent), false,
        {}, error);
    CHECK(mother != kInvalidIndex);
    CHECK(!registry.mob(mother).deathSpawn.present);

    // The child arrives: both link to it.
    const std::uint32_t before = registry.creationRevision();
    const std::uint16_t child = registry.putCreationMob(
        kInvalidIndex, "sk_child",
        creationEntry(SkinKind::Mob, "Child", blob(), defaultCreationStats(SkinKind::Mob)), false,
        {}, error);
    CHECK(child != kInvalidIndex);
    CHECK(registry.lastCreationWarnings().empty());
    CHECK(registry.creationRevision() > before);
    CHECK(registry.mob(mother).deathSpawn.present);
    CHECK_EQ(registry.mob(mother).deathSpawn.mobIndex, child);
    CHECK_EQ(registry.mob(mother).deathSpawn.count, 3);
    CHECK_EQ(registry.petal(egg).petMobIndex, child);
    CHECK_EQ(registry.petal(egg).petCount, 2);
    // Relinked in place: still designs, still where they were.
    CHECK(registry.mob(mother).creation);
    CHECK_EQ(registry.creationMobIndex("sk_mother"), mother);

    // An entry that names a file mob -- past the sanitiser, as a hand-made
    // message would -- links to nothing: designs are all a design may name.
    Json raw = creationEntry(SkinKind::Mob, "Sneak", blob(), defaultCreationStats(SkinKind::Mob));
    raw["death_spawn"] = parsed(R"({"mobType": "bee", "count": 2})");
    const std::uint16_t sneak = registry.putCreationMob(kInvalidIndex, "sk_sneak", raw, false, {}, error);
    CHECK(sneak != kInvalidIndex);
    CHECK(!registry.mob(sneak).deathSpawn.present);
}

// Check that a designs full drop rows reach the loot tables.
// Time O(bytes + items + T), space O(bytes + items + S).
TEST(a_designs_full_drop_rows_reach_the_loot_tables) {
    ContentRegistry registry;
    CHECK(loadRegistry(registry));
    if (!registry.loaded()) return;
    DropTables tables;
    std::string error;
    CHECK(tables.load(registry, flix::testsupport::dataDir() + "/mob_drops.json", error));

    CreationStats stats = defaultCreationStats(SkinKind::Mob);
    CreationDrop rose{"rose", 0.4};
    rose.rarity = Rarity::Rare;
    rose.minQuantity = 2;
    rose.maxQuantity = 3;
    CreationDrop bonus{"stinger", 0.1};
    bonus.bonus = true;
    bonus.minMobRarity = Rarity::Epic;
    bonus.sameTier = true;
    CreationDrop random{"random", 0.2};
    stats.drops = {rose, bonus, random};
    stats = sanitizeCreationStats(SkinKind::Mob, stats);
    const std::uint16_t mob = registry.putCreationMob(
        kInvalidIndex, "sk_rows", creationEntry(SkinKind::Mob, "Rows", blob(), stats), false,
        stats.drops, error);
    CHECK(mob != kInvalidIndex);
    tables.link(registry);

    const std::vector<DropTables::Entry>& table = tables.forMob(mob);
    CHECK_EQ(table.size(), std::size_t(2));
    CHECK_EQ(table[0].petalIndex, registry.petalIndex("rose"));
    CHECK_EQ(table[0].rarityOffset, rarityIndex(Rarity::Rare));
    CHECK_EQ(table[0].minCount, 2);
    CHECK_EQ(table[0].maxCount, 3);
    CHECK(table[1].kind == DropTables::Kind::RandomPetal);
    const std::vector<DropTables::Entry>& extra = tables.bonusForMob(mob);
    CHECK_EQ(extra.size(), std::size_t(1));
    CHECK_EQ(extra[0].petalIndex, registry.petalIndex("stinger"));
    CHECK(extra[0].sameTier);
    CHECK(extra[0].minMobRarity == Rarity::Epic);
}

// Check that nothing fills the custom realm past its ceiling and a deleted design never spawns.
// Time O(T), space O(S) (including loadRegistry() and mobIndex()).
TEST(nothing_fills_the_custom_realm_past_its_ceiling_and_a_deleted_design_never_spawns) {
    ContentRegistry registry;
    CHECK(loadRegistry(registry));
    if (!registry.loaded()) return;
    World world;
    Terrain terrain;
    SpawnSystem spawner;
    Rng rng{5};
    const double now = 1000;
    const std::uint16_t ladybug = registry.mobIndex("ladybug");
    CHECK(ladybug != kInvalidIndex);

    int placed = 0;
    for (int i = 0; i < kCustomRealmMobCeiling + 50; ++i) {
        const Entity e = spawner.spawnMob(world, terrain, registry, ladybug, Rarity::Common,
                                          {static_cast<double>(i % 40) * 50.0, 0.0}, kCustomRealm,
                                          now, rng, false);
        if (e != NULL_ENTITY) ++placed;
    }
    CHECK_EQ(placed, kCustomRealmMobCeiling);
    // Anywhere else, the ceiling is not a thing.
    CHECK(spawner.spawnMob(world, terrain, registry, ladybug, Rarity::Common, {0.0, 0.0},
                           Realm::Overworld, now, rng, false) != NULL_ENTITY);

    // A live design can only spawn in Custom. Use a fresh world so its
    // population cap above does not mask the retirement check.
    World empty;
    std::string error;
    const std::uint16_t design = registry.putCreationMob(
        kInvalidIndex, "sk_gone",
        creationEntry(SkinKind::Mob, "Gone", blob(), defaultCreationStats(SkinKind::Mob)), false,
        {}, error);
    CHECK(design != kInvalidIndex);
    CHECK(spawner.spawnMob(empty, terrain, registry, design, Rarity::Common, {0.0, 0.0},
                           Realm::Overworld, now + 50, rng, false) == NULL_ENTITY);
    CHECK(spawner.spawnMob(empty, terrain, registry, design, Rarity::Common, {0.0, 0.0},
                           kCustomRealm, now + 50, rng, false) != NULL_ENTITY);
    registry.retireCreationMob(design, true);
    CHECK(spawner.spawnMob(empty, terrain, registry, design, Rarity::Common, {0.0, 0.0},
                           kCustomRealm, now + 50, rng, false) == NULL_ENTITY);
}

TEST(custom_nested_mobs_share_the_last_slots_and_expiry_is_not_a_kill) {
    ContentRegistry registry;
    CHECK(loadRegistry(registry));
    if (!registry.loaded()) return;
    std::string error;
    CreationStats stats = defaultCreationStats(SkinKind::Mob);
    const auto child = registry.putCreationMob(
        kInvalidIndex, "sk_child", creationEntry(SkinKind::Mob, "Child", blob(), stats), false, {}, error);
    stats.entry = sanitizeCreationEntry(SkinKind::Mob, R"({
        "initial_spawns":["custom_mob:sk_child","custom_mob:sk_child"],
        "death_spawn":{"mobType":"custom_mob:sk_child","count":2},
        "remains_ms":600000
    })");
    const auto parent = registry.putCreationMob(
        kInvalidIndex, "sk_parent", creationEntry(SkinKind::Mob, "Parent", blob(), stats), false, {}, error);
    CHECK(child != kInvalidIndex && parent != kInvalidIndex);
    if (parent == kInvalidIndex || child == kInvalidIndex) return;
    CHECK_EQ(registry.mob(parent).initialSpawns.size(), std::size_t(2));
    World world;
    Terrain terrain;
    SpawnSystem spawner;
    CommandBuffer commands{world};
    Rng rng{5};
    double now = 1000;
    const auto spawn = [&](std::uint16_t index, Rarity rarity = Rarity::Common) {
        return spawner.spawnMob(world, terrain, registry, index, rarity, {0, 0}, kCustomRealm,
                                now, rng, false);
    };
    spawner.customSpawns.beginTick(world, now);
    const Entity stock = spawn(registry.mobIndex("ladybug"));
    const Entity apex = spawn(child, Rarity::Apex);
    for (int i = 0; i < kCustomRealmMobCeiling - 4; ++i) CHECK(spawn(child) != NULL_ENTITY);
    // Two slots left for a parent that wants to bring two children.
    const Entity mother = spawn(parent);
    CHECK(mother != NULL_ENTITY);
    CHECK_EQ(Query<MobTag>{world}.count(), std::size_t(kCustomRealmMobCeiling));
    CHECK(spawn(child) == NULL_ENTITY);
    now += kCustomMobLifetimeMillis;
    spawner.customSpawns.beginTick(world, now - 1);
    CHECK(world.isAlive(mother));
    spawner.customSpawns.beginTick(world, now);
    CHECK(!world.isAlive(mother));
    CHECK(world.isAlive(apex));
    CHECK_EQ(Query<MobTag>{world}.count(), std::size_t(2));
    CHECK_EQ(Query<Dead>{world}.count(), std::size_t(0));
    CHECK_EQ(Query<MobRemains>{world}.count(), std::size_t(0));

    // A real kill still produces its normal children and short-lived remains.
    const Entity killed = spawn(parent);
    CHECK(killed != NULL_ENTITY);
    spawner.answerDeaths(world, terrain, registry, {killed}, rng, now, net::kTickSeconds, commands);
    commands.flush();
    const Entity shell = Query<MobRemains>{world}.first();
    CHECK(world.isAlive(shell));
    spawner.customSpawns.beginTick(world, now + kCustomFieldLifetimeSeconds * 1000);
    CHECK(!world.isAlive(shell));
    spawner.customSpawns.beginTick(world, 1000 + kCustomApexLifetimeMillis);
    CHECK(!world.isAlive(apex));
    CHECK(world.isAlive(stock));
}

TEST(custom_deferred_volleys_and_fields_reserve_capacity_before_they_land) {
    World world;
    CustomSpawnLimits limits;
    limits.beginTick(world, 1000);
    const Entity mob = world.create();
    CHECK_EQ(limits.reserveShots(mob, 1000, kCustomShotsPerMob), kCustomShotsPerMob);
    CHECK_EQ(limits.reserveShots(mob, 1, kCustomShotsPerMob), 0);
    for (int i = kCustomShotsPerMob; i < kCustomMaxShots; i += kCustomShotsPerMob) {
        CHECK_EQ(limits.reserveShots(world.create(), kCustomShotsPerMob, kCustomShotsPerMob),
                 std::min(kCustomMaxShots - i, kCustomShotsPerMob));
    }
    CHECK_EQ(limits.reserveShots(world.create(), 1, kCustomShotsPerPlayer), 0);
    for (int i = 0; i < kCustomFieldsPerOwner; ++i) CHECK(limits.reserveField(mob));
    CHECK(!limits.reserveField(mob));
    for (int i = kCustomFieldsPerOwner; i < kCustomMaxFields; ++i) CHECK(limits.reserveField(world.create()));
    CHECK(!limits.reserveField(world.create()));

    // Only one queued shot survived combat. Its slot returns after an early hit.
    const Entity shot = world.createWith(CustomSpawn{CustomSpawn::Kind::Shot, mob, 11000});
    limits.beginTick(world, 1050);
    CHECK_EQ(limits.reserveShots(mob, 1000, kCustomShotsPerMob), kCustomShotsPerMob - 1);
    world.destroy(shot);
    limits.beginTick(world, 1100);
    CHECK_EQ(limits.reserveShots(mob, 1000, kCustomShotsPerMob), kCustomShotsPerMob);
}

TEST(custom_petals_can_fire_continuously_without_accumulating_shots_fields_or_pets) {
    ContentRegistry registry;
    CHECK(loadRegistry(registry));
    if (!registry.loaded()) return;
    std::string error;
    const auto child = registry.putCreationMob(kInvalidIndex, "sk_pet",
        creationEntry(SkinKind::Mob, "Pet", blob(), defaultCreationStats(SkinKind::Mob)), false, {}, error);
    CHECK(child != kInvalidIndex);
    World world;
    CommandBuffer commands{world};
    CustomSpawnLimits limits;
    PetalSystem petals;
    petals.customSpawns = &limits;
    const Entity player = world.createWith(
        PlayerTag{}, Transform{{1000, 1000}, 0, kCustomRealm}, Motion{}, Knockback{},
        Body{kPlayerBaseRadius, 1}, Health{100, 100}, Faction{Team::Players, false}, PlayerProgress{},
        PlayerInput{}, PlayerModifiers{}, PlayerLocation{}, Loadout{}, PetalRing{}, Afflictions{}, HitCooldowns{});
    world.get<PlayerInput>(player).current.flags = net::InputAttack;
    const auto equip = [&](int slot, const char* id, const char* json) {
        auto stats = defaultCreationStats(SkinKind::Petal);
        stats.reloadSeconds = kMinCreationReloadSeconds;
        stats.entry = sanitizeCreationEntry(SkinKind::Petal, json);
        const auto index = registry.putCreationPetal(
            kInvalidIndex, id, creationEntry(SkinKind::Petal, id, blob(), stats), false, error);
        CHECK(index != kInvalidIndex);
        world.get<Loadout>(player).slots[slot].configIndex = index;
    };
    equip(0, "sk_shot", R"({"projectile":{"speed":0.001,"distance":10000,"count":8,"armDelay":0}})");
    equip(1, "sk_plain", "{}");
    equip(2, "sk_egg", R"({"petMobType":"custom_mob:sk_pet","petCount":1})");
    equip(3, "sk_web", R"({"webRadius":100})");
    Query<Projectile> shots{world};
    Query<GroundEffect> fields{world};
    Query<Pet> pets{world};
    Query<PetalInstance> worn{world};
    Query<Dead> dead{world};
    Entity firstShot = NULL_ENTITY, firstPet = NULL_ENTITY, plain = NULL_ENTITY;
    std::size_t peakShots = 0, peakFields = 0, peakPets = 0;
    double now = 1000;
    // Suppress movement and combat. Even shots that never hit and fields
    // whose simulation clocks never run must be reclaimed by the server.
    for (int i = 0; i < ticksFor(70); ++i) {
        now += net::kTickMillis;
        limits.beginTick(world, now);
        petals.run(world, registry, now, net::kTickSeconds, commands);
        commands.flush();
        for (Entity e : dead.collect()) world.destroy(e);
        peakShots = std::max(peakShots, shots.count());
        peakFields = std::max(peakFields, fields.count());
        peakPets = std::max(peakPets, pets.count());
        if (firstShot == NULL_ENTITY) firstShot = shots.first();
        if (firstPet == NULL_ENTITY) firstPet = pets.first();
        if (plain == NULL_ENTITY) worn.each([&](Entity e, PetalInstance& item) {
            if (item.slot == 1) plain = e;
        });
    }
    CHECK_EQ(peakShots, std::size_t(kCustomShotsPerPlayer));
    CHECK_EQ(peakFields, std::size_t(kCustomFieldsPerOwner));
    CHECK_EQ(peakPets, std::size_t(1));
    CHECK(!world.isAlive(firstShot) && shots.count() > 0);
    CHECK(!world.isAlive(firstPet) && pets.count() == 1);
    CHECK(world.isAlive(plain) && !world.has<CustomSpawn>(plain));
    limits.beginTick(world, now + 10000);
    CHECK_EQ(shots.count(), std::size_t(0));
    CHECK_EQ(fields.count(), std::size_t(0));
    CHECK_EQ(pets.count(), std::size_t(1));
    CHECK(world.isAlive(plain));
    world.destroy(player);
    limits.beginTick(world, now + 10050);
    CHECK_EQ(pets.count(), std::size_t(0));
}

TEST(custom_mob_stationary_shots_and_webs_stop_at_their_limits_and_expire) {
    // Mob AI reads the process-wide registry. Restore shipped data on exit.
    test::FixtureContent fixture(testsupport::tempDir("flix_custom_fire"),
        R"({"bug":{"name":"Bug","damage":1,"health":1,"size":1,"speed":1,"ai_type":"passive"}})",
        R"({"basic":{"name":"Basic","damage":1,"health":1,"size":1,"cooldown":500,"count":1}})");
    CHECK(fixture.loaded());
    if (!fixture.loaded()) return;
    std::string error;
    auto stats = defaultCreationStats(SkinKind::Mob);
    stats.entry = sanitizeCreationEntry(SkinKind::Mob, R"({
        "dropProjectile":{"petalType":"basic","intervalMs":50,"lifetimeMs":600000},
        "web":{"radiusScale":1.5,"intervalMs":50,"lifetimeMs":600000}
    })");
    const auto index = mutableContent().putCreationMob(
        kInvalidIndex, "sk_layer", creationEntry(SkinKind::Mob, "Layer", blob(), stats), false, {}, error);
    CHECK(index != kInvalidIndex);
    if (index == kInvalidIndex) return;
    World world;
    CommandBuffer commands{world};
    SpawnSystem spawner;
    MobAiSystem ai{world};
    ai.customSpawns = &spawner.customSpawns;
    Terrain terrain;
    SpatialGrid grid;
    Rng rng{8};
    double now = 1000;
    const Entity mob = spawner.spawnMob(world, terrain, content(), index, Rarity::Common,
                                        {1000, 1000}, kCustomRealm, now, rng, false);
    CHECK(mob != NULL_ENTITY);
    for (int i = 0; i < ticksFor(3); ++i) {
        now += net::kTickMillis;
        spawner.customSpawns.beginTick(world, now);
        ai.run(world, terrain, grid, {}, now, net::kTickSeconds, commands);
        commands.flush();
    }
    Query<Projectile> shots{world};
    Query<GroundEffect> webs{world};
    CHECK_EQ(shots.count(), std::size_t(kCustomShotsPerMob));
    CHECK_EQ(webs.count(), std::size_t(kCustomFieldsPerOwner));
    for (Entity shot : shots.collect())
        CHECK(world.get<Lifetime>(shot).remainingSeconds <= kCustomShotLifetimeSeconds);
    for (Entity web : webs.collect())
        CHECK(world.get<Lifetime>(web).remainingSeconds <= kCustomFieldLifetimeSeconds);
    spawner.customSpawns.beginTick(world, now + 10000);
    CHECK_EQ(shots.count(), std::size_t(0));
    CHECK_EQ(webs.count(), std::size_t(0));
    CHECK(world.isAlive(mob));
}
