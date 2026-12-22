// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "test.h"

#include "client/camera.h"
#include "client/ui/menus.h"
#include "shared/game/config.h"
#include "shared/game/terrain.h"

#include <string>
#include "fixture_content.h"

using namespace flix;

// What the camera shows: the player's zoom setting times what the worn
// loadout asks for. Antennae and observer are the petals that ask, and the
// figure is the client's alone -- the server neither computes it nor sends
// it, exactly as the TypeScript client's getEquippedZoomMultiplier was -- so
// this is the one place it can be right or wrong.

namespace {

/// Content of its own, so the assertions ride the RULES and not the shipped
/// balance numbers: one petal that asks nothing, two that ask the figures
/// petals.json gives antennae and observer, and one authored so low that a
/// high tier would take it through zero.
const char* const kPetalsJson = R"JSON({
  "basic":    {"name":"Basic","damage":10,"health":10,"size":1,"cooldown":2500,"count":1,"color":"#FFFFFF"},
  "antennae": {"name":"Antennae","damage":0,"health":null,"size":1,"cooldown":1,"count":0,"equipFlags":"Antennae","noPhysics":true,"cameraZoom":0.92,"color":"#000000"},
  "observer": {"name":"Observer","damage":0,"health":null,"size":1,"cooldown":1,"count":0,"equipFlags":"Observer","noPhysics":true,"cameraZoom":0.85,"color":"#000000"},
  "scope":    {"name":"Scope","damage":0,"health":null,"size":1,"cooldown":1,"count":0,"noPhysics":true,"cameraZoom":0.1,"color":"#000000"}
})JSON";

const char* const kMobsJson = R"JSON({
  "critter": {"name":"Critter","health":10,"damage":1,"size":1,"speed":0.2,"range":300,"cooldown":500,"color":"#FF0000","section":[0],"ai_type":"hostile"}
})JSON";

struct Fixture {
    ContentRegistry registry;
    bool ok = false;
    std::string error;
};

// Get the fixture.
// Time O(T), space O(S).
const Fixture& fixture() {
    // Read the current state.
    // Callback time O(bytes + T), space O(bytes + S) (including loadFixtureContent() and tempDir()).
    static const Fixture state = [] {
        Fixture f;
        f.ok = test::loadFixtureContent(f.registry, testsupport::tempDir("flix_camera_tests"),
                                        kMobsJson, kPetalsJson, f.error);
        return f;
    }();
    return state;
}

// Check whether the content is loaded.
// Time O(bytes + T), space O(bytes + S) (including fixture()).
bool contentLoaded() {
    if (!fixture().ok) {
        ::testing::reportFailure(__FILE__, __LINE__,
                                 "fixture content failed to load: " + fixture().error);
    }
    return fixture().ok;
}

// Look up the slot.
// Time O(bytes + T), space O(bytes + S) (including petalIndex() and fixture()).
Profile::Slot slot(const char* id, Rarity rarity = Rarity::Common) {
    Profile::Slot s;
    s.petalIndex = fixture().registry.petalIndex(id);
    s.rarity = rarity;
    return s;
}

/// A profile with `count` slots, every one of them empty.
/// Get the empty bar.
/// Time O(slots), space O(slots).
Profile emptyBar(std::size_t count = static_cast<std::size_t>(kLoadoutActiveSlots) * 2) {
    Profile p;
    p.loadout.assign(count, Profile::Slot{});
    return p;
}

// Get the zoom.
// Time O(T), space O(S) (including loadoutCameraZoom() and fixture()).
double zoomOf(const Profile& p) { return loadoutCameraZoom(p, fixture().registry); }

/// The multiplier a tier applies to the authored figure's distance from 1:
/// 4/3 per tier, geometric, so each upgrade widens the view by as much as the
/// last one did. See petalZoomScale.
/// Apply the display scale.
/// Time O(1), space O(1).
double scaled(double authored, Rarity rarity) {
    return 1.0 + (authored - 1.0) * petalZoomScale(rarity);
}

/// The floor loadoutCameraZoom applies after the scaling.
constexpr double kZoomFloor = 0.3;

} // namespace

// Check that a bar with no antennae or observer asks the camera for nothing.
// Time O(T), space O(S) (including contentLoaded() and zoomOf()).
TEST(a_bar_with_no_antennae_or_observer_asks_the_camera_for_nothing) {
    if (!contentLoaded()) return;
    CHECK_NEAR(zoomOf(Profile{}), 1.0, 1e-12);
    Profile p = emptyBar();
    CHECK_NEAR(zoomOf(p), 1.0, 1e-12);
    p.loadout[0] = slot("basic", Rarity::Eternal);
    p.loadout[3] = slot("basic");
    CHECK_NEAR(zoomOf(p), 1.0, 1e-12);
}

// Check that antennae and observer zoom the camera out by their authored figure.
// Time O(T), space O(S) (including contentLoaded() and emptyBar()).
TEST(antennae_and_observer_zoom_the_camera_out_by_their_authored_figure) {
    if (!contentLoaded()) return;
    Profile p = emptyBar();
    p.loadout[2] = slot("antennae");
    CHECK_NEAR(zoomOf(p), 0.92, 1e-12);
    p.loadout[2] = slot("observer");
    CHECK_NEAR(zoomOf(p), 0.85, 1e-12);
}

// Check that two of them show the better one and never stack.
// Time O(T), space O(S) (including contentLoaded() and emptyBar()).
TEST(two_of_them_show_the_better_one_and_never_stack) {
    if (!contentLoaded()) return;
    Profile p = emptyBar();
    p.loadout[0] = slot("antennae");
    p.loadout[1] = slot("observer");
    CHECK_NEAR(zoomOf(p), 0.85, 1e-12);
    // Two observers are one observer, not 0.85 squared.
    p.loadout[0] = slot("observer");
    CHECK_NEAR(zoomOf(p), 0.85, 1e-12);
    // And the stronger tier wins whichever slot it sits in. Eternal antennae
    // reaches the 10x effective output cap.
    p.loadout[5] = slot("antennae", Rarity::Eternal);
    CHECK_NEAR(zoomOf(p), 0.1, 1e-12);
}

// Check that rarity widens the view by four thirds a tier.
// Time O(T), space O(S) (including contentLoaded() and emptyBar()).
TEST(rarity_widens_the_view_by_four_thirds_a_tier) {
    if (!contentLoaded()) return;
    Profile p = emptyBar();
    // 1 + (0.85 - 1) * 4/3 = 0.80 at uncommon, and the step is the same
    // PROPORTION of the gap every tier after it rather than the same slice of
    // a linear ramp.
    p.loadout[0] = slot("observer", Rarity::Uncommon);
    CHECK_NEAR(zoomOf(p), 0.80, 1e-12);
    p.loadout[0] = slot("observer", Rarity::Rare);
    CHECK_NEAR(zoomOf(p), scaled(0.85, Rarity::Rare), 1e-12);
    CHECK_NEAR(1.0 - zoomOf(p), (1.0 - 0.80) * 4.0 / 3.0, 1e-12);

    // Observer keeps its existing rarity ramp and generic camera floor.
    double previous = 1.0;
    for (int i = 0; i < kRarityCount; ++i) {
        p.loadout[0] = slot("observer", static_cast<Rarity>(i));
        const double zoom = zoomOf(p);
        const double asked = scaled(0.85, static_cast<Rarity>(i));
        CHECK_NEAR(zoom, std::max(kZoomFloor, asked), 1e-12);
        if (asked > kZoomFloor) CHECK(zoom < previous);
        else CHECK_NEAR(zoom, kZoomFloor, 1e-12);
        previous = zoom;
    }
}

// Check that the view is floored where the browser floored it.
// Time O(T), space O(S) (including contentLoaded() and emptyBar()).
TEST(the_view_is_floored_where_the_browser_floored_it) {
    if (!contentLoaded()) return;
    Profile p = emptyBar();
    // Authored at 0.1, an apex scope would be 1 - 0.9 * 4.375: through zero
    // and out the other side. It stops at 0.3, as getPetalStats did.
    p.loadout[0] = slot("scope", Rarity::Apex);
    CHECK(scaled(0.1, Rarity::Apex) < 0.0);
    CHECK_NEAR(zoomOf(p), 0.3, 1e-12);
    // On the geometric ladder the observer reaches the floor too, and that is
    // what the floor is FOR: a petal authored 0.15 off 1 runs through zero
    // partway up a curve that multiplies its distance from 1 nine times over.
    // Mythic is the last tier it asks for anything the floor allows.
    p.loadout[0] = slot("observer", Rarity::Mythic);
    CHECK(zoomOf(p) > 0.3);
    p.loadout[0] = slot("observer", Rarity::Ultra);
    CHECK_NEAR(zoomOf(p), 0.3, 1e-12);
    p.loadout[0] = slot("observer", Rarity::Apex);
    CHECK_NEAR(zoomOf(p), 0.3, 1e-12);
}

// Check that storage grants no zoom.
// Time O(T), space O(S) (including contentLoaded() and emptyBar()).
TEST(storage_grants_no_zoom) {
    if (!contentLoaded()) return;
    Profile p = emptyBar();
    // Slot ten is the first secondary slot: an observer stashed there is not
    // worn, just as its equipment bit is not set and it draws no antennae.
    p.loadout[static_cast<std::size_t>(kLoadoutActiveSlots)] = slot("observer", Rarity::Eternal);
    CHECK_NEAR(zoomOf(p), 1.0, 1e-12);
    p.loadout[static_cast<std::size_t>(kLoadoutActiveSlots) - 1] = slot("observer");
    CHECK_NEAR(zoomOf(p), 0.85, 1e-12);
}

// Check that a slot the content does not know is skipped.
// Time O(T), space O(S) (including contentLoaded() and emptyBar()).
TEST(a_slot_the_content_does_not_know_is_skipped) {
    if (!contentLoaded()) return;
    Profile p = emptyBar();
    p.loadout[0].petalIndex = static_cast<std::uint16_t>(fixture().registry.petalCount() + 5);
    p.loadout[1] = slot("antennae");
    CHECK_NEAR(zoomOf(p), 0.92, 1e-12);
}

// Check that the camera multiplies the setting by what the loadout asks.
// Time O(1), space O(1).
TEST(the_camera_multiplies_the_setting_by_what_the_loadout_asks) {
    Camera camera;
    camera.setViewport(1920, 1080);
    camera.snapTo({1000, 1000});
    camera.userZoom = 1.0;
    camera.loadoutZoom = 1.0;
    CHECK_NEAR(camera.zoom(), 1.0, 1e-12);
    const Rect bare = camera.visibleWorld();

    // An observer alone: the world is 1/0.85 wider through the same window.
    camera.loadoutZoom = 0.85;
    CHECK_NEAR(camera.zoom(), 0.85, 1e-12);
    const Rect worn = camera.visibleWorld();
    CHECK_NEAR(worn.w, bare.w / 0.85, 1e-9);
    CHECK_NEAR(worn.h, bare.h / 0.85, 1e-9);
    // Still centred on the flower.
    CHECK_NEAR(worn.x + worn.w * 0.5, 1000.0, 1e-9);
    CHECK_NEAR(worn.y + worn.h * 0.5, 1000.0, 1e-9);

    // The player's own zoom-in rides on top of it, not instead of it.
    camera.userZoom = 1.6;
    CHECK_NEAR(camera.zoom(), 1.6 * 0.85, 1e-12);
    // And the screen centre maps back to the flower whatever the product.
    const Vec2 centre = camera.screenToWorld({960, 540});
    CHECK_NEAR(centre.x, 1000.0, 1e-9);
    CHECK_NEAR(centre.y, 1000.0, 1e-9);
}

TEST(the_camera_locks_at_the_sides_of_a_map) {
    Terrain terrain;
    const Realm realm = Realm::Overworld;
    const Rect map = terrain.realmBounds(realm);
    CHECK(terrain.hasMap(realm));
    const Vec2 screen{2000.0, 1000.0};
    // In the middle of the map it is the flower's.
    const Vec2 middle{map.x + map.w * 0.5, map.y + map.h * 0.5};
    CHECK_NEAR(terrain.cameraCentre(middle, screen, realm).x, middle.x, 1e-9);
    CHECK_NEAR(terrain.cameraCentre(middle, screen, realm).y, middle.y, 1e-9);
    // Near the left side only that axis stops, with the screen's edge on it.
    const Vec2 left = terrain.cameraCentre({map.x + 300.0, middle.y}, screen, realm);
    CHECK_NEAR(left.x, map.x + 1000.0, 1e-9);
    CHECK_NEAR(left.y, middle.y, 1e-9);
    const Vec2 corner = terrain.cameraCentre({map.right() - 10.0, map.bottom() - 10.0}, screen, realm);
    CHECK_NEAR(corner.x, map.right() - 1000.0, 1e-9);
    CHECK_NEAR(corner.y, map.bottom() - 500.0, 1e-9);
    // A screen wider than the map shows it centred, wherever the flower is.
    const Vec2 wide = terrain.cameraCentre({map.x + 300.0, middle.y}, {map.w * 2.0, 1000.0}, realm);
    CHECK_NEAR(wide.x, middle.x, 1e-9);
    // The arena ends in a ring, not at a side: never locked.
    const Vec2 ring{kArenaCentre.x - kArenaRadius, kArenaCentre.y};
    CHECK_NEAR(terrain.cameraCentre(ring, screen, Realm::Arena).x, ring.x, 1e-9);
}
