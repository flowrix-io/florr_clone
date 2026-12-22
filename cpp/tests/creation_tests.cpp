// Petal and mob designs from the skin studio (shared/game/creation.h).
//
// A design is a skin-studio picture plus a few numbers. These cases check that
// what it exports is an entry the content loader takes as it stands, that the
// offline page's merge never lets one replace shipped content, and that the
// catalogue files designs as their own kind: listed apart from skins, never
// worn, and compared for look-alikes only with their own kind.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "svg.h"

#include "client/net_client.h"
#include "client/ui/skin_draft.h"
#include "server/db.h"
#include "server_harness.h"
#include "shared/core/file.h"
#include "shared/game/config.h"
#include "shared/game/creation.h"
#include "shared/game/skin_format.h"
#include "shared/net/bytebuffer.h"

#include <string>
#include <vector>

using namespace flix;
using flix::testsupport::browseAll;
using flix::testsupport::Harness;
using flix::testsupport::loginAs;
using flix::testsupport::sawText;

namespace {

// Get the petal shapes.
// Time O(bytes), space O(bytes).
std::vector<SkinShape> petalShapes(const char* fill = "#3a86ff") {
    SkinShape body;
    body.t = SkinShapeType::Circle;
    body.r = 20;
    body.fill = fill;
    body.stroke = "#111111";
    body.sw = 3;
    SkinShape mark;
    mark.t = SkinShapeType::Curve;
    mark.x = -8;
    mark.x2 = 8;
    mark.cx1 = -4;
    mark.cy1 = -10;
    mark.cx2 = 4;
    mark.cy2 = -10;
    mark.stroke = "#ffffff";
    mark.sw = 2;
    SkinShape spike;
    spike.t = SkinShapeType::Polygon;
    spike.points = {0, -24, 6, -14, -6, -14};
    spike.fill = "#ffe763";
    spike.rot = 30;
    return {body, mark, spike};
}

/// The staged data's mobs.json and petals.json, copied into `dir` with
/// `petal` and `mob` added under their ids (an empty id adds nothing).
/// Prepare the content.
/// Time O(n log n), space O(bytes + depth).
bool stageContent(const std::string& dir, const std::string& petalId, const Json& petal,
                  const std::string& mobId, const Json& mob) {
    Json petals, mobs;
    std::string error;
    if (!Json::parseFile(flix::testsupport::dataDir() + "/petals.json", petals, error)) return false;
    if (!Json::parseFile(flix::testsupport::dataDir() + "/mobs.json", mobs, error)) return false;
    if (!petalId.empty()) petals[petalId] = petal;
    if (!mobId.empty()) mobs[mobId] = mob;
    return petals.writeFile(dir + "/petals.json") && mobs.writeFile(dir + "/mobs.json");
}

/// `artist` and `viewer`, both password hunter2!.
/// Set up the accounts.
/// Time O(T), space O(S) (including load() and createUser()).
void seedAccounts(const std::string& path) {
    Database db;
    std::string error;
    db.load(path, error);
    db.setPasswordCost(4);
    db.createUser("artist", "hunter2!");
    db.createUser("viewer", "hunter2!");
    db.markDirty();
    db.save();
}

/// Publishes one design and steps until the server answers in the chat.
/// Publish the creation.
/// Time O(bytes + T), space O(bytes + S).
bool publish(Harness& h, NetClient& client, const char* name, const std::vector<SkinShape>& shapes,
             SkinKind kind, const CreationStats& stats = {}) {
    h.step(static_cast<int>(3 * net::kTicksPerSecond), {&client});
    const std::uint64_t mark = client.chatSequence();
    client.publishSkin(name, shapes, kind, stats);
    // Check whether the chat sequence has advanced.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return client.chatSequence() != mark; });
}

// Get the listed.
// Time O(skins * bytes), space O(1).
const CustomSkin* listed(const NetClient& client, const std::string& name) {
    for (const CustomSkin& skin : client.skinBrowse().skins) {
        if (skin.name == name) return &skin;
    }
    return nullptr;
}

} // namespace

// Check that a design is filed under its name as an ID.
// Time O(bytes), space O(bytes).
TEST(a_design_is_filed_under_its_name_as_an_id) {
    CHECK_EQ(creationId("Big Rock!"), std::string("big_rock"));
    CHECK_EQ(creationId("  zap--zap  2 "), std::string("zap_zap_2"));
    CHECK_EQ(creationId("Sun"), std::string("sun"));
    CHECK(creationId("!!!").empty());

    // The ids the loader reads a meaning into are refused before anything
    // tries to add one.
    CHECK(creationIdRefusal(SkinKind::Petal, "").size() > 0);
    CHECK(creationIdRefusal(SkinKind::Petal, "rock_egg").size() > 0);
    CHECK(creationIdRefusal(SkinKind::Mob, "bee_pet").size() > 0);
    CHECK(creationIdRefusal(SkinKind::Petal, "magic_zap").size() > 0);
    CHECK(creationIdRefusal(SkinKind::Petal, "glitch_zap").size() > 0);
    CHECK(creationIdRefusal(SkinKind::Petal, "zap").empty());
}

// Check that a designs picture is an SVG of the board body.
// Time O(bytes + T), space O(S) (including creationSvg()).
TEST(a_designs_picture_is_an_svg_of_the_board_body) {
    const std::string svg = creationSvg(petalShapes());
    // The board's body circle is the viewBox, so the sprite fits the body to
    // the petal's or the mob's own.
    CHECK(svg.find("viewBox=\"-25 -25 50 50\"") != std::string::npos);
    CHECK(svg.find("<circle r=\"20\"") != std::string::npos);
    CHECK(svg.find("<path d=\"M0 0C") != std::string::npos);
    CHECK(svg.find("rotate(30)") != std::string::npos);
    // An unfilled curve stays unfilled; only its outline draws.
    CHECK(svg.find("fill=\"none\" stroke=\"#ffffff\"") != std::string::npos);
    const SvgDocument doc = SvgDocument::fromString(svg);
    CHECK(!doc.empty());
    CHECK_NEAR(doc.viewBoxWidth(), 50.0, 1e-6);
}

// Check that an exported petal and mob load as content.
// Time O(n + T), space O(bytes + S).
TEST(an_exported_petal_and_mob_load_as_content) {
    CreationStats petalStats = defaultCreationStats(SkinKind::Petal);
    petalStats.damage = 35;
    petalStats.health = 12;
    petalStats.reloadSeconds = 1.2;
    petalStats.count = 3;
    petalStats.description = "Zaps things.";
    const Json petal = creationEntry(SkinKind::Petal, "Zap Petal", petalShapes(), petalStats);

    CreationStats mobStats = defaultCreationStats(SkinKind::Mob);
    mobStats.damage = 25;
    mobStats.health = 400;
    mobStats.speed = 0.4;
    mobStats.ai = CreationAi::Hostile;
    mobStats.xp = 5;
    mobStats.group = "garden";
    const Json mob = creationEntry(SkinKind::Mob, "Zap Bug", petalShapes("#de2626"), mobStats);

    const std::string dir = flix::testsupport::tempDir("creation-content");
    CHECK(stageContent(dir, "zap_petal", petal, "zap_bug", mob));
    ContentRegistry registry;
    std::string error;
    CHECK(registry.loadFiles(dir + "/mobs.json", dir + "/petals.json", error));
    CHECK_EQ(error, std::string());

    const std::uint16_t p = registry.petalIndex("zap_petal");
    CHECK(p != kInvalidIndex);
    if (p != kInvalidIndex) {
        const PetalConfig& config = registry.petal(p);
        CHECK_EQ(config.name, std::string("Zap Petal"));
        CHECK_NEAR(config.damage, 35.0, 1e-6);
        CHECK_NEAR(config.health, 12.0, 1e-6);
        CHECK_NEAR(config.cooldownMillis, 1200.0, 1e-6);
        CHECK_EQ(config.count, 3);
        CHECK(config.price >= 10.0);
        CHECK_EQ(config.color, std::string("#3a86ff"));
        CHECK_EQ(config.image, creationSvg(petalShapes()));
    }

    const std::uint16_t m = registry.mobIndex("zap_bug");
    CHECK(m != kInvalidIndex);
    if (m != kInvalidIndex) {
        const MobConfig& config = registry.mob(m);
        CHECK_NEAR(config.health, 400.0, 1e-6);
        CHECK(config.ai == AiKind::Hostile);
        CHECK_NEAR(config.xp[static_cast<std::size_t>(Rarity::Common)], 5.0, 1e-6);
        CHECK_NEAR(config.xp[static_cast<std::size_t>(Rarity::Rare)], 150.0, 1e-6);
        // It spawns with the group it named, and has an egg like any mob.
        const std::uint16_t garden = registry.mobGroupIndex("garden");
        bool member = false;
        for (const MobGroupMember& entry : registry.mobGroup(garden).members) {
            if (entry.mob == m) member = true;
        }
        CHECK(member);
        CHECK(registry.petalIndex("zap_bug_egg") != kInvalidIndex);
    }

    // What Export copies is that same entry under its id, ready to paste.
    const std::string text =
        creationExportText(SkinKind::Petal, "Zap Petal", petalShapes(), petalStats);
    Json pasted;
    CHECK(Json::parse("{" + text + "}", pasted, error));
    CHECK(pasted["zap_petal"].isObject());
    CHECK_EQ(pasted["zap_petal"].dump(), petal.dump());
}

// Check that stats out of range are brought into it.
// Time O(bytes + T), space O(bytes + S) (including sanitizeCreationStats()).
TEST(stats_out_of_range_are_brought_into_it) {
    CreationStats wild;
    wild.damage = 1e30;
    wild.health = -5;
    wild.reloadSeconds = 0;
    wild.count = 99;
    wild.size = std::nan("");
    wild.description = std::string("line\none\t\x01<b>") + std::string(400, 'x');
    wild.group = "Ant Hell!";
    const CreationStats petal = sanitizeCreationStats(SkinKind::Petal, wild);
    CHECK_NEAR(petal.damage, creationLimits(SkinKind::Petal).maxDamage, 1e-6);
    CHECK_NEAR(petal.health, creationLimits(SkinKind::Petal).minHealth, 1e-6);
    CHECK_NEAR(petal.reloadSeconds, kMinCreationReloadSeconds, 1e-6);
    CHECK_EQ(petal.count, kMaxCreationCount);
    CHECK_NEAR(petal.size, 1.0, 1e-6);
    CHECK(petal.description.size() <= kMaxCreationDescriptionLen);
    CHECK_EQ(petal.description.substr(0, 12), std::string("line one <b>"));
    CHECK_EQ(petal.group, std::string("anthell"));
}

// Check that the offline merge adds designs but never replaces shipped content.
// Time O(bytes + log fields + T), space O(bytes + S).
TEST(the_offline_merge_adds_designs_but_never_replaces_shipped_content) {
    const std::string dir = flix::testsupport::tempDir("creation-merge");
    CHECK(flix::testsupport::writeText(dir + "/petals.json",
                                       "{\"basic\": {\"name\": \"Basic\", \"price\": 10}}"));
    CHECK(flix::testsupport::writeText(dir + "/mobs.json", "{\"bee\": {\"name\": \"Bee\"}}"));
    CreationStore store;
    store.petals["basic"] = creationEntry(SkinKind::Petal, "basic", petalShapes(), {});
    store.petals["zap"] = creationEntry(SkinKind::Petal, "Zap", petalShapes(), {});
    store.mobs["zap_bug"] = creationEntry(SkinKind::Mob, "Zap Bug", petalShapes(), {});
    // Kept as text between page loads, and read back the same.
    const CreationStore kept = CreationStore::parse(store.text());
    CHECK_EQ(kept.petals.size(), std::size_t(2));
    CHECK_EQ(kept.mobs.size(), std::size_t(1));

    std::string error;
    CHECK(mergeCreations(dir, kept, error));
    Json petals, mobs;
    CHECK(Json::parseFile(dir + "/petals.json", petals, error));
    CHECK(Json::parseFile(dir + "/mobs.json", mobs, error));
    CHECK_EQ(petals["basic"]["name"].asString(), std::string("Basic"));
    CHECK(petals["basic"]["image"].isNull());
    CHECK_EQ(petals["zap"]["name"].asString(), std::string("Zap"));
    CHECK_EQ(mobs["zap_bug"]["name"].asString(), std::string("Zap Bug"));
    CHECK_EQ(mobs["bee"]["name"].asString(), std::string("Bee"));
}

// Check that a design crosses the wire and the database with its stats.
// Time O(log fields + T), space O(S).
TEST(a_design_crosses_the_wire_and_the_database_with_its_stats) {
    CustomSkin design;
    design.id = "sk_zap";
    design.name = "Zap";
    design.author = "artist";
    design.shapes = petalShapes();
    design.kind = SkinKind::Mob;
    design.stats = defaultCreationStats(SkinKind::Mob);
    design.stats.ai = CreationAi::Neutral;
    design.stats.group = "garden";
    design.stats.description = "Buzzes.";

    ByteWriter w;
    writeCustomSkin(w, design);
    ByteReader r(w.buffer().data(), w.buffer().size());
    CustomSkin wire;
    CHECK(readCustomSkin(r, wire));
    CHECK(wire.kind == SkinKind::Mob);
    CHECK(wire.stats == design.stats);
    CHECK_EQ(wire.shapes.size(), design.shapes.size());

    const CustomSkin row = skinFromJson(skinToJson(design));
    CHECK(row.kind == SkinKind::Mob);
    CHECK(row.stats == design.stats);

    // A skin is written as it always was, plus its kind byte: no stats.
    CustomSkin skin = design;
    skin.kind = SkinKind::Skin;
    const Json json = skinToJson(skin);
    CHECK(!json.contains("kind"));
    CHECK(!json.contains("stats"));
    ByteWriter plain;
    writeCustomSkin(plain, skin);
    ByteReader back(plain.buffer().data(), plain.buffer().size());
    CustomSkin read;
    CHECK(readCustomSkin(back, read));
    CHECK(read.kind == SkinKind::Skin);
    CHECK_EQ(back.remaining(), std::size_t(0));
}

// Check that the studio draft keeps every kinds board.
// Time O(bytes + T), space O(bytes + S) (including parseSkinDraft() and skinDraftText()).
TEST(the_studio_draft_keeps_every_kinds_board) {
    SkinDraft draft;
    draft.kind = SkinKind::Petal;
    draft.name = "Zap";
    draft.shapes = petalShapes();
    draft.selected = 1;
    draft.stats = defaultCreationStats(SkinKind::Petal);
    draft.stats.damage = 40;
    SkinBoard& skin = draft.parked[static_cast<std::size_t>(SkinKind::Skin)];
    skin.used = true;
    skin.name = "Grin";
    skin.shapes = petalShapes("#ffe763");

    SkinDraft back;
    CHECK(parseSkinDraft(skinDraftText(draft), back));
    CHECK(back.kind == SkinKind::Petal);
    CHECK_EQ(back.name, std::string("Zap"));
    CHECK_EQ(back.selected, 1);
    CHECK_NEAR(back.stats.damage, 40.0, 1e-6);
    const SkinBoard& parked = back.parked[static_cast<std::size_t>(SkinKind::Skin)];
    CHECK(parked.used);
    CHECK_EQ(parked.name, std::string("Grin"));
    CHECK_EQ(parked.shapes.size(), std::size_t(3));
    CHECK(!back.parked[static_cast<std::size_t>(SkinKind::Mob)].used);

    // A plain skin draft is spelled as it was before there were kinds.
    SkinDraft plain;
    plain.name = "Grin";
    plain.shapes = petalShapes();
    const std::string text = skinDraftText(plain);
    CHECK(text.find("kind") == std::string::npos);
    CHECK(text.find("stats") == std::string::npos);
    CHECK(text.find("parked") == std::string::npos);
}

// Check that designs are their own catalogue and are never worn.
// Time O(setup + ticks * tickCost), space O(state).
TEST(designs_are_their_own_catalogue_and_are_never_worn) {
    Harness h("creation-catalogue", seedAccounts, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient artist;
    NetClient viewer;
    CHECK(loginAs(h, artist, "artist", "hunter2!"));
    CHECK(loginAs(h, viewer, "viewer", "hunter2!"));

    CreationStats stats = defaultCreationStats(SkinKind::Petal);
    stats.damage = 55;
    stats.description = "Hits hard.";
    CHECK(publish(h, artist, "Zap", petalShapes(), SkinKind::Petal, stats));
    CHECK(sawText(artist, "Published \"Zap\""));
    // The same picture as a skin is not a copy of the petal: each kind is
    // compared only with its own.
    CHECK(publish(h, artist, "Zap Skin", petalShapes(), SkinKind::Skin));
    CHECK(sawText(artist, "Published \"Zap Skin\""));
    // But as a second petal it is.
    CHECK(publish(h, artist, "Zap Again", petalShapes(), SkinKind::Petal, stats));
    CHECK(sawText(artist, "That looks just like your \"Zap\""));

    // Each listing holds its own kind only.
    viewer.browseSkins(SkinSort::Newest, "", true, SkinKind::Petal);
    // Check whether the list of skins has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&viewer, &artist}, [&] { return viewer.skinBrowse().loaded; }));
    CHECK_EQ(viewer.skinBrowse().skins.size(), std::size_t(1));
    // A copy: the listing is replaced when the skins are browsed below.
    const CustomSkin* found = listed(viewer, "Zap");
    CHECK(found != nullptr);
    const CustomSkin petalCopy = found != nullptr ? *found : CustomSkin{};
    const CustomSkin* petal = found != nullptr ? &petalCopy : nullptr;
    if (petal != nullptr) {
        CHECK(petal->kind == SkinKind::Petal);
        CHECK_NEAR(petal->stats.damage, 55.0, 1e-6);
        CHECK_EQ(petal->stats.description, std::string("Hits hard."));
    }
    CHECK(browseAll(h, viewer, {&artist}));
    CHECK(viewer.skinBrowse().kind == SkinKind::Skin);
    CHECK_EQ(viewer.skinBrowse().skins.size(), std::size_t(1));
    CHECK(listed(viewer, "Zap Skin") != nullptr);

    // A design is not something a flower wears.
    if (petal != nullptr) {
        const std::string id = petal->id;
        const std::uint64_t mark = viewer.chatSequence();
        viewer.equipSkin(id);
        // Check whether the chat sequence has advanced.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&viewer}, [&] { return viewer.chatSequence() != mark; }));
        CHECK(sawText(viewer, "Only skins can be worn."));
        CHECK(h.server.database().findProgress(
                  h.server.database().findUser("viewer")->id)->equippedSkinId.empty());

        // Its author edits its numbers alone, and they are saved.
        CreationStats faster = stats;
        faster.reloadSeconds = 0.5;
        h.step(static_cast<int>(3 * net::kTicksPerSecond), {&artist});
        const std::uint64_t before = artist.chatSequence();
        artist.editSkin(id, "Zap", petalShapes(), faster);
        // Check whether the chat sequence has advanced.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&artist}, [&] { return artist.chatSequence() != before; }));
        CHECK(sawText(artist, "Saved \"Zap\""));
        const CustomSkin row =
            skinFromJson(h.server.database().storedTable("customSkins")[id]);
        CHECK(row.kind == SkinKind::Petal);
        CHECK_NEAR(row.stats.reloadSeconds, 0.5, 1e-6);
    }
}
