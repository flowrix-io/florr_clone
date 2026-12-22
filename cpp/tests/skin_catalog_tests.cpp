// The skin catalogue on the wire: the Browse tab pages it in from the server,
// up to kSkinPageSize skins at a time, and a client fetches the skins on the
// flowers it sees by id.
//
// It used to arrive whole with every sign-in, in one frame. Once the
// production catalogue outgrew kMaxFrameBytes the server cut it short, and the
// newest skins were missing from everybody's Browse tab.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "client/net_client.h"
#include "server/db.h"
#include "server_harness.h"
#include "shared/core/types.h"
#include "shared/game/skin_format.h"
#include "shared/net/bytebuffer.h"
#include "shared/net/protocol.h"

#include <cmath>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

using namespace flix;
using flix::testsupport::browseAll;
using flix::testsupport::connectClient;
using flix::testsupport::Harness;
using flix::testsupport::loginAs;

namespace {

/// A colour no other skin of the fixture comes near: steps of 36 on each
/// channel are past the look-alike fold's colour slack, so the start-up fold
/// keeps every skin. 512 of them.
/// Look up the corresponding color.
/// Time O(bytes), space O(bytes).
std::string colourOf(int index) {
    char fill[8];
    std::snprintf(fill, sizeof fill, "#%02x%02x%02x", (index % 8) * 36, (index / 8 % 8) * 36,
                  (index / 64 % 8) * 36);
    return fill;
}

// Look up the ID.
// Time O(bytes), space O(bytes).
std::string idOf(int index) {
    char id[16];
    std::snprintf(id, sizeof id, "sk_%03d", index);
    return id;
}

/// A plain disc, by an author nobody signs in as (an author may publish only
/// kMaxSkinsPerUser). Oldest first in the file's key order, as a live
/// catalogue is, so the newest are the end of the file -- the ones that went
/// missing.
/// Get the disc skin.
/// Time O(bytes), space O(bytes).
CustomSkin discSkin(int index, const std::string& name = {}, const std::string& author = "painter") {
    SkinShape body;
    body.t = SkinShapeType::Circle;
    body.r = 20;
    body.fill = colourOf(index);
    CustomSkin skin;
    skin.id = idOf(index);
    skin.name = name.empty() ? skin.id : name;
    skin.author = author;
    skin.createdAt = 1000.0 + index;
    skin.shapes = {body};
    return skin;
}

/// A skin as large as the studio lets one be: every shape a polygon with the
/// most points a polygon may have.
/// Get the heavy skin.
/// Time O(bytes + shapes), space O(bytes + shapes) (amortized).
CustomSkin heavySkin(int index) {
    SkinShape polygon;
    polygon.t = SkinShapeType::Polygon;
    polygon.fill = colourOf(index);
    for (int i = 0; i < kMaxPolyPoints; ++i) {
        const double angle = 2.0 * kPi * i / kMaxPolyPoints;
        polygon.points.push_back(20.0 * std::cos(angle));
        polygon.points.push_back(20.0 * std::sin(angle));
    }
    CustomSkin skin = discSkin(index);
    skin.shapes.assign(kMaxSkinShapes, polygon);
    return skin;
}

/// Opens a database file, lets `fill` add to it, and saves it.
/// Prepare the test data.
/// Time O(T), space O(S) (including load() and save()).
template <typename F>
void seed(const std::string& path, F fill) {
    Database db;
    std::string error;
    db.load(path, error);
    db.setPasswordCost(4);
    fill(db);
    db.markDirty();
    db.save();
}

/// Asks for one page of the listing and waits for it.
/// Load the page.
/// Time O(T), space O(S) (including browseSkins() and stepUntil()).
bool loadPage(Harness& h, NetClient& client, SkinSort sort, const std::string& search,
              bool more) {
    client.browseSkins(sort, search, more);
    // Check whether the list of skins has updated.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] { return !client.skinBrowse().pending; });
}

// Get the IDs.
// Time O(skins), space O(skins) (amortized).
std::vector<std::string> idsOf(const std::vector<CustomSkin>& skins) {
    std::vector<std::string> ids;
    for (const CustomSkin& skin : skins) ids.push_back(skin.id);
    return ids;
}

} // namespace

// Check that the browse tab loads the skin catalogue two hundred at a time.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_browse_tab_loads_the_skin_catalogue_two_hundred_at_a_time) {
    constexpr int kTotal = 2 * kSkinPageSize + 1;
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seed()).
    Harness h("skin-pages", [](const std::string& path) {
        // Prepare the test database.
        // Callback time O(log fields + T), space O(S).
        seed(path, [](Database& db) {
            db.createUser("viewer", "hunter2!");
            Json& catalog = db.rawTable("customSkins");
            for (int i = 0; i < kTotal; ++i) catalog[idOf(i)] = skinToJson(discSkin(i));
        });
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient viewer;
    CHECK(loginAs(h, viewer, "viewer", "hunter2!"));
    h.step(5, {&viewer});
    // Signing in sends no catalogue: nothing is worn, nothing is browsed.
    CHECK(viewer.skinCatalog().empty());
    CHECK(!viewer.skinBrowse().loaded);

    // The first page: the newest 200, newest first, and the size of the rest.
    CHECK(loadPage(h, viewer, SkinSort::Newest, "", false));
    const NetClient::SkinBrowse& listing = viewer.skinBrowse();
    CHECK(listing.loaded);
    CHECK_EQ(listing.total, static_cast<std::uint32_t>(kTotal));
    CHECK_EQ(listing.skins.size(), static_cast<std::size_t>(kSkinPageSize));
    CHECK_EQ(listing.skins.front().id, idOf(kTotal - 1));
    CHECK_EQ(listing.skins.back().id, idOf(kTotal - kSkinPageSize));

    // Not asked for, no more comes.
    viewer.browseSkins(SkinSort::Newest, "", false);
    CHECK(!viewer.skinBrowse().pending);
    h.step(5, {&viewer});
    CHECK_EQ(viewer.skinBrowse().skins.size(), static_cast<std::size_t>(kSkinPageSize));

    // Scrolled to the end, the next 200, then the last one.
    CHECK(loadPage(h, viewer, SkinSort::Newest, "", true));
    CHECK_EQ(viewer.skinBrowse().skins.size(), static_cast<std::size_t>(2 * kSkinPageSize));
    CHECK(loadPage(h, viewer, SkinSort::Newest, "", true));
    CHECK_EQ(viewer.skinBrowse().skins.size(), static_cast<std::size_t>(kTotal));
    viewer.browseSkins(SkinSort::Newest, "", true);
    CHECK(!viewer.skinBrowse().pending);

    // Every skin once, newest first, and each in the registry the world
    // renderer and the card buttons read.
    const std::vector<CustomSkin>& all = viewer.skinBrowse().skins;
    for (int i = 0; i < kTotal; ++i) CHECK_EQ(all[static_cast<std::size_t>(i)].id, idOf(kTotal - 1 - i));
    CHECK_EQ(viewer.skinCatalog().size(), static_cast<std::size_t>(kTotal));
    CHECK(viewer.findSkin(idOf(0)) != nullptr);
}

// Check that the server searches and orders the browse listing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_server_searches_and_orders_the_browse_listing) {
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seed()).
    Harness h("skin-browse-orders", [](const std::string& path) {
        // Prepare the test database.
        // Callback time O(bytes + log fields + T), space O(bytes + S).
        seed(path, [](Database& db) {
            const std::string viewer = db.createUser("viewer", "hunter2!").account->id;
            Json& catalog = db.rawTable("customSkins");
            catalog[idOf(0)] = skinToJson(discSkin(0, "Sunflower", "garden"));
            catalog[idOf(1)] = skinToJson(discSkin(1, "Moon", "NightOwl"));
            catalog[idOf(2)] = skinToJson(discSkin(2, "sunny day", "beach"));
            catalog[idOf(3)] = skinToJson(discSkin(3, "Rock", "garden"));
            catalog[idOf(4)] = skinToJson(discSkin(4, "Cloud", "sky"));
            db.progress(viewer).favoriteSkins = {idOf(1), idOf(3)};
            // Top rated: 3 has +2, 0 has +1 (two likes, one dislike), 1 has
            // +1 (one like): 0 before 1 on likes; then the unvoted, newest
            // first; 2 last at -1.
            const char* voters[] = {"voter_a", "voter_b", "voter_c"};
            for (const char* name : voters) db.createUser(name, "hunter2!");
            // Record a test player's vote.
            // Callback time O(bytes * log strings), space O(bytes).
            const auto vote = [&](const char* name, int skin, SkinVote v) {
                db.progress(db.findUser(name)->id).skinVotes[idOf(skin)] = v;
            };
            vote("voter_a", 3, SkinVote::Like);
            vote("voter_b", 3, SkinVote::Like);
            vote("voter_a", 0, SkinVote::Like);
            vote("voter_b", 0, SkinVote::Like);
            vote("voter_c", 0, SkinVote::Dislike);
            vote("voter_c", 1, SkinVote::Like);
            vote("voter_a", 2, SkinVote::Dislike);
        });
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient viewer;
    CHECK(loginAs(h, viewer, "viewer", "hunter2!"));

    CHECK(browseAll(h, viewer, {}, SkinSort::Top));
    CHECK(idsOf(viewer.skinBrowse().skins) ==
          (std::vector<std::string>{idOf(3), idOf(0), idOf(1), idOf(4), idOf(2)}));
    CHECK_EQ(viewer.skinBrowse().skins.front().likes, 2u);

    CHECK(browseAll(h, viewer, {}, SkinSort::Favorites));
    CHECK(idsOf(viewer.skinBrowse().skins) == (std::vector<std::string>{idOf(3), idOf(1)}));

    // Name or author, any case, spaces trimmed.
    CHECK(browseAll(h, viewer, {}, SkinSort::Newest, "  SUN "));
    CHECK(idsOf(viewer.skinBrowse().skins) == (std::vector<std::string>{idOf(2), idOf(0)}));
    CHECK(browseAll(h, viewer, {}, SkinSort::Newest, "garden"));
    CHECK(idsOf(viewer.skinBrowse().skins) == (std::vector<std::string>{idOf(3), idOf(0)}));
    // And a search inside Favorites.
    CHECK(browseAll(h, viewer, {}, SkinSort::Favorites, "owl"));
    CHECK(idsOf(viewer.skinBrowse().skins) == (std::vector<std::string>{idOf(1)}));
    CHECK(browseAll(h, viewer, {}, SkinSort::Newest, "nothing like it"));
    CHECK(viewer.skinBrowse().loaded && viewer.skinBrowse().skins.empty());

    // Unstarring takes a skin out of the Favorites listing at once.
    CHECK(browseAll(h, viewer, {}, SkinSort::Favorites));
    viewer.favoriteSkin(idOf(3), false);
    // Check the favorite skin setting.
    // Callback time O(bytes), space O(1).
    CHECK(h.stepUntil({&viewer}, [&] { return !viewer.isFavoriteSkin(idOf(3)); }));
    CHECK(idsOf(viewer.skinBrowse().skins) == (std::vector<std::string>{idOf(1)}));
    CHECK_EQ(viewer.skinBrowse().total, 1u);
}

// Check that a skin on a flower in view is fetched without browsing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_skin_on_a_flower_in_view_is_fetched_without_browsing) {
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seed()).
    Harness h("skin-fetch", [](const std::string& path) {
        // Prepare the test database.
        // Callback time O(bytes + log fields + T), space O(bytes + S).
        seed(path, [](Database& db) {
            const std::string author = db.createUser("wearer", "hunter2!").account->id;
            db.createUser("watcher", "hunter2!");
            db.progress(author).equippedSkinId = idOf(7);
            Json& catalog = db.rawTable("customSkins");
            catalog[idOf(7)] = skinToJson(discSkin(7));
            catalog[idOf(8)] = skinToJson(discSkin(8));
        });
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    // The wearer's own skin comes with the sign-in, and only that one.
    NetClient wearer;
    CHECK(loginAs(h, wearer, "wearer", "hunter2!"));
    // Check the resulting ID.
    // Callback time O(items * bytes), space O(1).
    CHECK(h.stepUntil({&wearer}, [&] { return wearer.findSkin(idOf(7)) != nullptr; }));
    CHECK_EQ(wearer.equippedSkinId(), idOf(7));
    CHECK_EQ(wearer.skinCatalog().size(), std::size_t(1));

    NetClient watcher;
    CHECK(loginAs(h, watcher, "watcher", "hunter2!"));
    for (NetClient* client : {&wearer, &watcher}) {
        client->joinGame(1280, 720);
        CHECK(h.stepUntil({&wearer, &watcher},
                          // Check whether the client is in the game.
                          // Callback time O(1), space O(1).
                          [&] { return client->status() == NetClient::Status::Playing; }));
    }
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&wearer, &watcher}, [&] { return wearer.view().self().netId != 0; }));
    const std::uint32_t wearerId = wearer.view().self().netId;

    // The watcher never opened the studio, and still draws the skin.
    // Check for the entity in the client view.
    // Callback time O(items * bytes), space O(1) (expected).
    CHECK(h.stepUntil({&wearer, &watcher}, [&] {
        const auto seen = watcher.view().entities().find(wearerId);
        return seen != watcher.view().entities().end() && seen->second.equippedSkinId == idOf(7) &&
               watcher.findSkin(idOf(7)) != nullptr;
    }));
    CHECK(watcher.findSkin(idOf(8)) == nullptr);
    CHECK(!watcher.skinBrowse().loaded);
}

// Check that a page of large skins stops short of the frame limit.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_page_of_large_skins_stops_short_of_the_frame_limit) {
    // 64 skins of the largest kind are about 1.6 MB: two hundred of them
    // would be a frame the client drops, and with it the connection.
    constexpr int kTotal = 64;
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seed()).
    Harness h("skin-pages-large", [](const std::string& path) {
        // Prepare the test database.
        // Callback time O(log fields + T), space O(S).
        seed(path, [](Database& db) {
            db.createUser("viewer", "hunter2!");
            Json& catalog = db.rawTable("customSkins");
            for (int i = 0; i < kTotal; ++i) catalog[idOf(i)] = skinToJson(heavySkin(i));
        });
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    std::size_t bytes = 0;
    for (int i = 0; i < kTotal; ++i) {
        ByteWriter w;
        writeCustomSkin(w, heavySkin(i));
        bytes += w.size();
    }
    CHECK(bytes > net::kMaxFrameBytes);

    NetClient viewer;
    CHECK(loginAs(h, viewer, "viewer", "hunter2!"));
    CHECK(loadPage(h, viewer, SkinSort::Newest, "", false));
    const std::size_t first = viewer.skinBrowse().skins.size();
    CHECK(first > 0 && first < static_cast<std::size_t>(kTotal));
    CHECK_EQ(viewer.skinBrowse().total, static_cast<std::uint32_t>(kTotal));

    CHECK(browseAll(h, viewer));
    CHECK(viewer.status() == NetClient::Status::LoggedIn);
    std::set<std::string> seen;
    for (const CustomSkin& skin : viewer.skinBrowse().skins) {
        seen.insert(skin.id);
        CHECK_EQ(skin.shapes.size(), static_cast<std::size_t>(kMaxSkinShapes));
    }
    CHECK_EQ(seen.size(), static_cast<std::size_t>(kTotal));
}

// Check that a skin published while browsing goes on top of newest and pages stay whole.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_skin_published_while_browsing_goes_on_top_of_newest_and_pages_stay_whole) {
    constexpr int kTotal = kSkinPageSize + 20;
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seed()).
    Harness h("skin-pages-live", [](const std::string& path) {
        // Prepare the test database.
        // Callback time O(log fields + T), space O(S).
        seed(path, [](Database& db) {
            db.createUser("viewer", "hunter2!");
            db.createUser("artist", "hunter2!");
            Json& catalog = db.rawTable("customSkins");
            for (int i = 0; i < kTotal; ++i) catalog[idOf(i)] = skinToJson(discSkin(i));
        });
    }, flix::testsupport::dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient viewer;
    NetClient artist;
    CHECK(loginAs(h, viewer, "viewer", "hunter2!"));
    CHECK(loginAs(h, artist, "artist", "hunter2!"));
    viewer.browseSkins(SkinSort::Newest, "", false);
    // Check whether the list of skins has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&viewer, &artist}, [&] { return viewer.skinBrowse().loaded; }));
    CHECK_EQ(viewer.skinBrowse().skins.size(), static_cast<std::size_t>(kSkinPageSize));

    // Blue at 255, where none of the first 220 grid colours comes within the
    // publish check's colour slack (they stop at 108), so it is new.
    SkinShape body;
    body.t = SkinShapeType::Circle;
    body.r = 24;
    body.fill = "#33ccff";
    artist.publishSkin("fresh", {body});
    // Check whether the list of skins has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&viewer, &artist}, [&] {
        return viewer.skinBrowse().skins.front().name == "fresh";
    }));
    CHECK_EQ(viewer.skinBrowse().total, static_cast<std::uint32_t>(kTotal + 1));

    // The rest pages in after it with nothing twice and nothing skipped.
    CHECK(browseAll(h, viewer, {&artist}));
    std::set<std::string> seen;
    for (const CustomSkin& skin : viewer.skinBrowse().skins) seen.insert(skin.id);
    CHECK_EQ(viewer.skinBrowse().skins.size(), static_cast<std::size_t>(kTotal + 1));
    CHECK_EQ(seen.size(), static_cast<std::size_t>(kTotal + 1));
}

// A polygon carrying an odd count of numbers (a stray trailing value pasted
// into the text editor) used to write every value but announce only the whole
// pairs, so the reader fell one float behind and every later shape -- and the
// publish -- came out as garbage.
// Check that an odd polygon value does not desync the shapes after it.
// Time O(bytes + pairs), space O(bytes + pairs).
TEST(an_odd_polygon_value_does_not_desync_the_shapes_after_it) {
    SkinShape polygon;
    polygon.t = SkinShapeType::Polygon;
    polygon.fill = "#8b7933";
    polygon.points = {-8.6, -10.1, 7.7, -14, 5.6, 4.9, 8.4};   // 3.5 points
    SkinShape circle;
    circle.t = SkinShapeType::Circle;
    circle.x = 4;
    circle.r = 6;
    circle.fill = "#ffffff";

    ByteWriter w;
    writeSkinShape(w, polygon);
    writeSkinShape(w, circle);
    ByteReader r(w.data(), w.size());
    SkinShape a;
    SkinShape b;
    CHECK(readSkinShape(r, a));
    CHECK(readSkinShape(r, b));
    CHECK_EQ(a.points.size(), static_cast<std::size_t>(6));
    CHECK(b.t == SkinShapeType::Circle);
    CHECK_EQ(b.fill, std::string("#ffffff"));
    CHECK_EQ(r.remaining(), static_cast<std::size_t>(0));
}

// A gradient rides the wire and the file whole, and a full-size skin -- past
// a byte's worth of shapes -- keeps every one.
// Check that a gradient and a full size skin survive the wire and the file.
// Time O(shapes + bytes + T), space O(shapes + bytes + S).
TEST(a_gradient_and_a_full_size_skin_survive_the_wire_and_the_file) {
    SkinShape g;
    g.t = SkinShapeType::Rect;
    g.rx = 10;
    g.ry = 6;
    g.fill = "#ff0000";
    g.grad = SkinGradient::Linear;
    g.fill2 = "#0000ff";
    g.gangle = 45;
    CustomSkin skin;
    skin.id = "grad";
    skin.name = "Grad";
    skin.shapes.assign(static_cast<std::size_t>(kMaxSkinShapes), g);
    skin.shapes.back().grad = SkinGradient::Radial;

    ByteWriter w;
    writeCustomSkin(w, skin);
    ByteReader r(w.data(), w.size());
    CustomSkin wire;
    CHECK(readCustomSkin(r, wire));
    CHECK_EQ(wire.shapes.size(), static_cast<std::size_t>(kMaxSkinShapes));
    CHECK(wire.shapes[0].grad == SkinGradient::Linear);
    CHECK_EQ(wire.shapes[0].fill2, std::string("#0000ff"));
    CHECK_EQ(wire.shapes[0].gangle, 45.0);
    CHECK(wire.shapes.back().grad == SkinGradient::Radial);
    CHECK_EQ(r.remaining(), static_cast<std::size_t>(0));

    const CustomSkin file = skinFromJson(skinToJson(skin));
    CHECK_EQ(file.shapes.size(), static_cast<std::size_t>(kMaxSkinShapes));
    CHECK(file.shapes[0].grad == SkinGradient::Linear);
    CHECK_EQ(file.shapes[0].fill2, std::string("#0000ff"));
    CHECK(file.shapes.back().grad == SkinGradient::Radial);
    CHECK_EQ(file.shapes.back().gangle, 0.0);
}

// Check that a gradient missing a colour is a solid fill.
// Time O(n + T), space O(bytes + nodes + S) (amortized).
TEST(a_gradient_missing_a_colour_is_a_solid_fill) {
    SkinShape s;
    s.t = SkinShapeType::Circle;
    s.r = 8;
    s.fill = "#ff0000";
    s.grad = SkinGradient::Linear;
    s.fill2 = "nope";
    SkinShape kept;
    CHECK(sanitizeSkinShape(s, kept));
    CHECK(kept.grad == SkinGradient::None);
    CHECK(kept.fill2.empty());
    CHECK_EQ(kept.fill, std::string("#ff0000"));
    // A solid shape writes nothing new to the file.
    CustomSkin solid;
    solid.shapes.push_back(kept);
    const Json j = skinToJson(solid)["shapes"].items()[0];
    CHECK(!j.contains("grad"));
    CHECK_EQ(skinGradientMid(s), std::string("#ff0000"));
    s.fill2 = "#0000ff";
    CHECK_EQ(skinGradientMid(s), std::string("#7f007f"));
}
