// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "test.h"

#include "client/camera.h"
#include "client/render/world_renderer.h"
#include "client/ui/theme.h"
#include "client/world_view.h"
#include "shared/game/config.h"
#include "shared/net/protocol.h"
#include "render_rig.h"
#include "test_data.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

// Who wears the name plate.
//
// A leech is one animal on one health pool, so it gets ONE bar: ten identical
// ones stacked less than a diameter apart is a wall of green over a mob whose
// health is a single number. This is a claim about pixels, so it is tested in
// pixels -- the plate is drawn by the world renderer and nothing else reports
// whether it went down.

using namespace flix;

namespace {

constexpr int kFrameSize = 320;
constexpr Vec2 kMobAt{1000.0, 1000.0};

// Load the shipped game data.
// Time O(T), space O(S) (including shippedContent()).
const ContentRegistry& shipped() { return testsupport::shippedContent(); }

/// The camera every frame here is drawn through: on the mob, at zoom one.
/// Get the frame camera.
/// Time O(1), space O(1).
Camera frameCamera() { return testsupport::frameCamera(kFrameSize, kMobAt); }

// Find a mob of the requested type.
// Time O(bytes + T), space O(bytes + S) (including mobIndex() and shipped()).
RemoteEntity mobOfType(const char* id, Rarity rarity = Rarity::Common) {
    RemoteEntity mob;
    mob.netId = 11;
    mob.kind = net::EntityKind::Mob;
    mob.position = kMobAt;
    mob.targetPosition = kMobAt;
    mob.needsSnap = false;
    mob.typeIndex = shipped().mobIndex(id);
    mob.rarity = rarity;
    // Half a bar, so the fill is unmistakably narrower than the plate behind
    // it and a full-health bar cannot be confused with the dark backing.
    mob.healthFraction = 0.5;
    // The common body at every tier: the narrowest a plate for this animal
    // gets, which is the case that has to fit.
    mob.radius = shipped().mobStats(mob.typeIndex, Rarity::Common).radius;
    return mob;
}

/// One frame holding a single mob of `id`, as RGBA.
/// Get the corresponding animation frame.
/// Time O(T), space O(S) (including fontsReady() and setRealm()).
std::vector<std::uint8_t> frameOf(const char* id, bool pet,
                                  const WorldRenderer::Options* options,
                                  Rarity rarity = Rarity::Common) {
    // The plate's lines are TEXT, and text needs the font the game ships.
    // Without it the renderer paints no line at all, and a check that a line
    // is absent would pass for the wrong reason.
    CHECK(testsupport::fontsReady());

    Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
    WorldView view;
    view.setRealm(Realm::Overworld);
    RemoteEntity mob = mobOfType(id, rarity);
    if (pet) mob.spawnFlags |= net::SpawnIsPet;
    view.seedForTest(mob);

    WorldRenderer renderer;
    renderer.setContent(&shipped());
    if (options != nullptr) renderer.options = *options;
    renderer.draw(canvas, view, frameCamera(), kMobAt, 0.0);

    return canvas.getImageData(0, 0, kFrameSize, kFrameSize);
}

/// Pixels of exactly `color` in one frame holding a single mob of `id`.
/// Get the pixels.
/// Time O(pixels + T), space O(S) (including frameOf()).
int pixelsOf(std::uint32_t color, const char* id, bool pet = false,
             const WorldRenderer::Options* options = nullptr) {
    const std::vector<std::uint8_t> pixels = frameOf(id, pet, options);
    const std::uint8_t r = static_cast<std::uint8_t>((color >> 16) & 0xFF);
    const std::uint8_t g = static_cast<std::uint8_t>((color >> 8) & 0xFF);
    const std::uint8_t b = static_cast<std::uint8_t>(color & 0xFF);
    int found = 0;
    for (std::size_t i = 0; i + 2 < pixels.size(); i += 4) {
        // Exact: the fill is flat and the bar is wide enough that its middle
        // is nowhere near an antialiased edge.
        if (pixels[i] == r && pixels[i + 1] == g && pixels[i + 2] == b) ++found;
    }
    return found;
}

/// Pixels of health-bar green in one frame holding a single mob of `id`.
/// Get the health bar pixels.
/// Time O(T), space O(S) (including pixelsOf()).
int healthBarPixels(const char* id) { return pixelsOf(ui::kHealth, id); }

/// Pixels of `color` laid over the black ground at any real coverage. Text at
/// ten units is antialiased right through -- no pixel of a glyph is ever the
/// exact fill -- but over black every one of them is that fill scaled down,
/// so the HUE survives where the value does not.
/// Get the ink.
/// Time O(pixels + T), space O(S) (including frameOf()).
int inkOf(std::uint32_t color, const char* id, bool pet = false,
          const WorldRenderer::Options* options = nullptr) {
    const std::vector<std::uint8_t> pixels = frameOf(id, pet, options);
    const double want[3] = {static_cast<double>((color >> 16) & 0xFF),
                            static_cast<double>((color >> 8) & 0xFF),
                            static_cast<double>(color & 0xFF)};
    const double peak = std::max(want[0], std::max(want[1], want[2]));
    const int brightest = want[0] == peak ? 0 : (want[1] == peak ? 1 : 2);
    int found = 0;
    for (std::size_t i = 0; i + 2 < pixels.size(); i += 4) {
        const double coverage = pixels[i + static_cast<std::size_t>(brightest)] / peak;
        // Faint edges are mostly the black outline and say little about hue.
        if (coverage < 0.4) continue;
        bool match = true;
        for (std::size_t c = 0; c < 3; ++c) {
            if (std::abs(pixels[i + c] - want[c] * coverage) > 12.0) match = false;
        }
        if (match) ++found;
    }
    return found;
}

/// Whether the row under a summon's bar reads as two words rather than one
/// smear: some run of at least three empty columns between its first and
/// last inked ones. Found by position rather than by colour, because the
/// uncommon tier is a yellow a few steps from "Summon"'s own. Both words are
/// outlined in black on a black ground, so any lit pixel is a glyph's fill,
/// and no letter of either word sits three columns from its neighbour.
/// Check the tier row splits.
/// Time O(bytes + T), space O(S) (including frameOf()).
bool tierRowSplits(const char* id, Rarity rarity) {
    const std::vector<std::uint8_t> pixels = frameOf(id, /*pet=*/true, nullptr, rarity);
    // Look up the entry at these coordinates.
    // Callback time O(1), space O(1).
    const auto at = [&](int x, int y) {
        return &pixels[(static_cast<std::size_t>(y) * kFrameSize + static_cast<std::size_t>(x)) * 4];
    };
    // The bar's bottom edge, off the one exact colour on the plate.
    const std::uint8_t health[3] = {static_cast<std::uint8_t>((ui::kHealth >> 16) & 0xFF),
                                    static_cast<std::uint8_t>((ui::kHealth >> 8) & 0xFF),
                                    static_cast<std::uint8_t>(ui::kHealth & 0xFF)};
    int barBottom = -1;
    for (int y = 0; y < kFrameSize; ++y) {
        for (int x = 0; x < kFrameSize; ++x) {
            const std::uint8_t* p = at(x, y);
            if (p[0] == health[0] && p[1] == health[1] && p[2] == health[2]) barBottom = y;
        }
    }
    CHECK(barBottom >= 0);
    if (barBottom < 0) return false;

    // The row right under the last full green one is the green's antialiased
    // lower edge, bright enough to read as ink the length of the fill, so the
    // scan starts one row lower. The track below that is too dark to count.
    std::vector<bool> inked(kFrameSize, false);
    for (int y = barBottom + 2; y < std::min(kFrameSize, barBottom + 21); ++y) {
        for (int x = 0; x < kFrameSize; ++x) {
            const std::uint8_t* p = at(x, y);
            if (std::max(p[0], std::max(p[1], p[2])) > 80) inked[static_cast<std::size_t>(x)] = true;
        }
    }
    int first = -1;
    int last = -1;
    for (int x = 0; x < kFrameSize; ++x) {
        if (!inked[static_cast<std::size_t>(x)]) continue;
        if (first < 0) first = x;
        last = x;
    }
    int run = 0;
    for (int x = first; x >= 0 && x <= last; ++x) {
        run = inked[static_cast<std::size_t>(x)] ? 0 : run + 1;
        if (run >= 3) return true;
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------------------

// Check that only the head of a leech wears a health bar.
// Time O(T), space O(S) (including healthBarPixels()).
TEST(only_the_head_of_a_leech_wears_a_health_bar) {
    // The head carries the animal's plate...
    CHECK(healthBarPixels("leech") > 0);
    // ...and each of the nine bodies behind it carries none.
    CHECK_EQ(healthBarPixels("leech_body"), 0);

    // A centipede is the other family -- every bead is its own mob with its
    // own pool, so every bead states its own health.
    CHECK(healthBarPixels("centipede") > 0);
    CHECK(healthBarPixels("centipede_body") > 0);
}

namespace {

/// The plate's track colour, which nothing else in these frames is.
constexpr std::uint32_t kTrack = 0x222222u;

/// One frame holding a single mob of `id` at `health`, with the shipped
/// content on the view too, so the plate's chain-bead rule can see the mob.
/// Get the frame at health.
/// Time O(T), space O(S) (including fontsReady() and setRealm()).
std::vector<std::uint8_t> frameAtHealth(const char* id, double health) {
    CHECK(testsupport::fontsReady());
    Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
    WorldView view;
    view.setRealm(Realm::Overworld);
    view.setContent(&shipped());
    RemoteEntity mob = mobOfType(id);
    mob.healthFraction = health;
    view.seedForTest(mob);
    WorldRenderer renderer;
    renderer.setContent(&shipped());
    renderer.draw(canvas, view, frameCamera(), kMobAt, 0.0);
    return canvas.getImageData(0, 0, kFrameSize, kFrameSize);
}

/// The rows holding at least one pixel of exactly `color`, top first.
/// Get the rows.
/// Time O(1), space O(1) (amortized).
std::vector<int> rowsOf(const std::vector<std::uint8_t>& pixels, std::uint32_t color) {
    std::vector<int> rows;
    for (int y = 0; y < kFrameSize; ++y) {
        for (int x = 0; x < kFrameSize; ++x) {
            const std::uint8_t* p =
                &pixels[(static_cast<std::size_t>(y) * kFrameSize + static_cast<std::size_t>(x)) * 4];
            if (p[0] == ((color >> 16) & 0xFF) && p[1] == ((color >> 8) & 0xFF) &&
                p[2] == (color & 0xFF)) {
                rows.push_back(y);
                break;
            }
        }
    }
    return rows;
}

} // namespace

// Check that a centipede bead shows its bar only while hurt.
// Time O(T), space O(S) (including frameAtHealth()).
TEST(a_centipede_bead_shows_its_bar_only_while_hurt) {
    // florr labels every mob but a chain's body bead: a head's plate shows at
    // full health, a bead's bar only once it is hurt.
    CHECK(!rowsOf(frameAtHealth("centipede", 1.0), kTrack).empty());
    CHECK(rowsOf(frameAtHealth("centipede_body", 1.0), kTrack).empty());
    CHECK(!rowsOf(frameAtHealth("centipede_body", 0.5), kTrack).empty());
}

// Check that a mob's bar hangs ten units under its hitbox.
// Time O(T), space O(S) (including mobOfType() and frameAtHealth()).
TEST(a_mobs_bar_hangs_ten_units_under_its_hitbox) {
    // The track's top edge is ten units under the bottom of the collision
    // circle, so its first fully covered row is the one starting there.
    for (const char* id : {"ladybug", "baby_ant", "centipede"}) {
        const RemoteEntity mob = mobOfType(id);
        const double top = frameCamera().worldToScreen(kMobAt).y + mob.radius + 10.0;
        const std::vector<int> rows = rowsOf(frameAtHealth(id, 0.5), kTrack);
        CHECK(!rows.empty());
        if (rows.empty()) continue;
        // Half a row of slack above: a radius a hair over a whole number
        // leaves the row it starts in 99.9% covered, which reads as exact.
        CHECK(rows.front() > top - 0.5);
        CHECK(rows.front() < top + 1.0);
    }
}

// Check that a pets summon label never runs into its tier.
// Time O(T), space O(S) (including tierRowSplits()).
TEST(a_pets_summon_label_never_runs_into_its_tier) {
    // The shortest bars there are -- florr's 80 units at common, 90 at
    // uncommon -- under the two longest tier names a low egg hatches.
    // "Summon" and "Common" side by side are wider than either bar, so this
    // only holds because florr's row keeps "Summon" left of the middle and
    // starts the tier after it, past the bar's end if it has to.
    for (const char* id : {"spider", "ladybug"}) {
        for (const Rarity rarity : {Rarity::Common, Rarity::Uncommon}) {
            CHECK(tierRowSplits(id, rarity));
        }
    }
}

// Check that a summoned pet says so under its bar.
// Time O(T), space O(S) (including inkOf() and pixelsOf()).
TEST(a_summoned_pet_says_so_under_its_bar) {
    // A pet is drawn as the very animal it was hatched from, so the plate is
    // the only thing on screen that tells it from the wild one beside it.
    CHECK(inkOf(kPetLabelColor, "ladybug", /*pet=*/true) > 0);
    // The wild ladybug carries no such line.
    CHECK_EQ(inkOf(kPetLabelColor, "ladybug"), 0);
    // And the pet still wears the ordinary bar the label captions.
    CHECK(pixelsOf(ui::kHealth, "ladybug", /*pet=*/true) > 0);

    // It captions the bar AND names the mob, so either half of the plate is
    // enough to keep it; only with both turned off does it go.
    WorldRenderer::Options barsOnly;
    barsOnly.names = false;
    CHECK(inkOf(kPetLabelColor, "ladybug", true, &barsOnly) > 0);
    WorldRenderer::Options namesOnly;
    namesOnly.healthBars = false;
    CHECK(inkOf(kPetLabelColor, "ladybug", true, &namesOnly) > 0);
    WorldRenderer::Options neither;
    neither.names = false;
    neither.healthBars = false;
    CHECK_EQ(inkOf(kPetLabelColor, "ladybug", true, &neither), 0);
}

// ---------------------------------------------------------------------------
// Holes
// ---------------------------------------------------------------------------

// Check that an ant standing on its hole is drawn over it.
// Time O(T), space O(S) (including mobOfType()).
TEST(an_ant_standing_on_its_hole_is_drawn_over_it) {
    // A hole goes down before every other mob, whichever of the two the entity
    // map happens to hand over first -- so both netId orders are tried. No
    // sprites: each body is then its tier's flat disc, and the centre pixel
    // says which of the two went down last.
    // Look up the centre.
    // Callback time O(mobs + T), space O(S).
    const auto centreOf = [](const std::vector<RemoteEntity>& mobs) {
        Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
        WorldView view;
        view.setRealm(Realm::Overworld);
        for (const RemoteEntity& mob : mobs) view.seedForTest(mob);
        WorldRenderer renderer;
        renderer.setContent(&shipped());
        renderer.options.healthBars = false;
        renderer.options.names = false;
        renderer.draw(canvas, view, frameCamera(), kMobAt, 0.0);
        const std::vector<std::uint8_t> pixels = canvas.getImageData(0, 0, kFrameSize, kFrameSize);
        const std::size_t i = (static_cast<std::size_t>(kFrameSize / 2) * kFrameSize + kFrameSize / 2) * 4;
        return (std::uint32_t(pixels[i]) << 16) | (std::uint32_t(pixels[i + 1]) << 8) | pixels[i + 2];
    };

    RemoteEntity hole = mobOfType("ant_hole", Rarity::Common);
    RemoteEntity ant = mobOfType("baby_ant", Rarity::Rare);
    const std::uint32_t holeAlone = centreOf({hole});
    const std::uint32_t antAlone = centreOf({ant});
    CHECK(holeAlone != antAlone);

    for (const bool holeFirst : {true, false}) {
        hole.netId = holeFirst ? 1 : 2;
        ant.netId = holeFirst ? 2 : 1;
        CHECK_EQ(centreOf({hole, ant}), antAlone);
        CHECK_EQ(centreOf({ant, hole}), antAlone);
    }
}

// Check that mob labels follow the names setting at every zoom.
// Time O(T), space O(S) (including fontsReady() and differingPixels()).
TEST(mob_labels_follow_the_names_setting_at_every_zoom) {
    // The renderer caps text draws per frame, so a single mob keeps its label even far away.
    CHECK(testsupport::fontsReady());
    // Look up the frame.
    // Callback time O(T), space O(S) (including setRealm() and mobOfType()).
    const auto frameAt = [](double zoom, bool names) {
        Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
        WorldView view;
        view.setRealm(Realm::Overworld);
        view.seedForTest(mobOfType("hornet", Rarity::Legendary));
        WorldRenderer renderer;
        renderer.setContent(&shipped());
        renderer.options.names = names;
        Camera camera = frameCamera();
        camera.loadoutZoom = zoom;
        renderer.draw(canvas, view, camera, kMobAt, 0.0);
        return canvas.getImageData(0, 0, kFrameSize, kFrameSize);
    };
    CHECK(testsupport::differingPixels(frameAt(1.0, true), frameAt(1.0, false)) > 0);
    CHECK(testsupport::differingPixels(frameAt(0.2, true), frameAt(0.2, false)) > 0);
    CHECK(testsupport::differingPixels(frameAt(0.1, true), frameAt(0.1, false)) > 0);
}

namespace {

/// The middle of a frame holding an apex moon with `over` standing at its
/// centre: the square a common mob's body covers, and none of its plate.
std::vector<std::uint8_t> middleOfMoonWith(const std::vector<RemoteEntity>& over) {
    WorldView view;
    view.setRealm(Realm::Overworld);
    RemoteEntity moon;
    moon.netId = 90;
    moon.kind = net::EntityKind::Petal;
    moon.spawnFlags = net::SpawnLoosePetal;
    moon.typeIndex = shipped().petalIndex("moon");
    moon.position = moon.targetPosition = kMobAt;
    moon.needsSnap = false;
    moon.radius = 140;
    view.seedForTest(moon);
    for (const RemoteEntity& entity : over) view.seedForTest(entity);

    Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
    WorldRenderer renderer;
    renderer.setContent(&shipped());
    renderer.draw(canvas, view, frameCamera(), kMobAt, 0.0);
    return canvas.getImageData(kFrameSize / 2 - 15, kFrameSize / 2 - 15, 30, 30);
}

} // namespace

TEST(the_moon_is_drawn_over_every_mob_and_under_the_flowers) {
    const std::vector<std::uint8_t> bare = middleOfMoonWith({});

    RemoteEntity pet = mobOfType("ladybug");
    pet.netId = 12;
    pet.spawnFlags |= net::SpawnIsPet;
    RemoteEntity nest = mobOfType("ant_hole");
    nest.netId = 13;
    CHECK_EQ(testsupport::differingPixels(bare, middleOfMoonWith({mobOfType("ladybug")})), 0);
    CHECK_EQ(testsupport::differingPixels(bare, middleOfMoonWith({pet})), 0);
    CHECK_EQ(testsupport::differingPixels(bare, middleOfMoonWith({nest})), 0);

    RemoteEntity flower;
    flower.netId = 14;
    flower.kind = net::EntityKind::Player;
    flower.position = flower.targetPosition = kMobAt;
    flower.needsSnap = false;
    flower.radius = 25;
    CHECK(testsupport::differingPixels(bare, middleOfMoonWith({flower})) > 300);
}
