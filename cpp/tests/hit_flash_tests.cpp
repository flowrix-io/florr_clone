// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "test.h"

#include "canvas.h"
#include "client/camera.h"
#include "client/render/sprites.h"
#include "client/render/world_renderer.h"
#include "client/ui/item_tile.h"
#include "client/world_view.h"
#include "render_rig.h"
#include "shared/ecs/components/npc.h"
#include "shared/ecs/components/projectile.h"
#include "shared/game/config.h"
#include "shared/game/player_flags.h"
#include "shared/net/protocol.h"
#include "test_data.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

using namespace flix;

// The hit flash, as florr's client draws it: each Damage event lays 150 ms of
// colour over the body -- white for the first 15 ms, red after -- fading
// linearly from an intensity of clamp(share^0.5, 0.1, 1) (florr's is
// share^0.2), where the share is what the hit took of the victim's max health.
// Every hit a body takes before the next frame is one flash for their total,
// the flashes in flight are composited, and never past half strength. The colour is premultiplied and blended into every
// colour the body is painted with as c * (1 - a) + tint.

namespace {

constexpr std::uint32_t kVictim = 31;
constexpr int kFrameSize = 200;
constexpr Vec2 kAt{1000.0, 1000.0};

// Find the hit.
// Time O(1), space O(1).
ViewEvent hitFor(double share, std::uint32_t netId = kVictim) {
    ViewEvent hit;
    hit.kind = net::EventKind::Damage;
    hit.netId = netId;
    hit.amount = 10.0;
    hit.position = kAt;
    hit.radius = share;
    return hit;
}

// Build the ingest.
// Time O(events + T), space O(S) (including ingestEvents()).
void ingest(WorldRenderer& renderer, const std::vector<ViewEvent>& events) {
    WorldView view;
    for (const ViewEvent& event : events) view.events().push_back(event);
    renderer.ingestEvents(view);
}

// Check whether the values are close enough.
// Time O(1), space O(1).
bool near(int a, int b, int tolerance = 2) { return std::abs(a - b) <= tolerance; }

} // namespace

// Check that a hit flashes white then red and is gone after 150 milliseconds.
// Time O(T), space O(S) (including hitTint() and ingest()).
TEST(a_hit_flashes_white_then_red_and_is_gone_after_150_ms) {
    WorldRenderer renderer;
    CHECK_EQ(static_cast<int>(renderer.hitTint(kVictim).a), 0);

    ingest(renderer, {hitFor(1.0)});
    // The frame that first draws it starts it: the white tenth is on screen,
    // at the half-strength ceiling.
    renderer.update(1.0 / 60.0);
    Color tint = renderer.hitTint(kVictim);
    CHECK(near(tint.r, 127));
    CHECK(near(tint.g, 127));
    CHECK(near(tint.b, 127));
    CHECK(near(tint.a, 127));

    // 30 ms in: four fifths of its life left, red, at four fifths -- still
    // over the ceiling, so held at it.
    renderer.update(0.030);
    tint = renderer.hitTint(kVictim);
    CHECK(near(tint.r, 127));
    CHECK_EQ(static_cast<int>(tint.g), 0);
    CHECK_EQ(static_cast<int>(tint.b), 0);
    CHECK(near(tint.a, 127));

    // 105 ms in: three tenths left, under it.
    renderer.update(0.075);
    CHECK(near(renderer.hitTint(kVictim).a, 76));

    renderer.update(0.050);
    CHECK_EQ(static_cast<int>(renderer.hitTint(kVictim).a), 0);
}

// Check that a hit flashes as hard as its share of the bar.
// Time O(T), space O(S) (including ingest() and update()).
TEST(a_hit_flashes_as_hard_as_its_share_of_the_bar) {
    // A twenty-fifth of the bar: 0.04^0.5 = 0.2.
    WorldRenderer small;
    ingest(small, {hitFor(0.04)});
    small.update(0.0);
    CHECK(near(small.hitTint(kVictim).a, 51));

    // A hit for nothing still shows, at the floor.
    WorldRenderer nothing;
    ingest(nothing, {hitFor(0.0)});
    nothing.update(0.0);
    CHECK(near(nothing.hitTint(kVictim).a, 25));

    // Two before a frame are one flash for their total.
    WorldRenderer two;
    ingest(two, {hitFor(0.04), hitFor(0.04)});
    two.update(0.0);
    WorldRenderer once;
    ingest(once, {hitFor(0.08)});
    once.update(0.0);
    CHECK_EQ(static_cast<int>(two.hitTint(kVictim).a), static_cast<int>(once.hitTint(kVictim).a));

    // Two frames apart, they are composited, not averaged: brighter than one.
    WorldRenderer apart;
    ingest(apart, {hitFor(0.04)});
    apart.update(0.0);
    ingest(apart, {hitFor(0.04)});
    apart.update(0.0);
    CHECK(apart.hitTint(kVictim).a > small.hitTint(kVictim).a + 20);

    // And the flash is the body's own.
    CHECK_EQ(static_cast<int>(two.hitTint(kVictim + 1).a), 0);
}

// Check that a swing shared over a colony flashes once not once per share.
// Time O(T), space O(S) (including ingest() and update()).
TEST(a_swing_shared_over_a_colony_flashes_once_not_once_per_share) {
    // A termite overmind next to twenty others takes a sliver of every swing
    // at any of them, each its own Damage event. Each alone is a hit for
    // nothing, at the floor; one frame of them must stay one floor flash,
    // not twenty laid over each other.
    std::vector<ViewEvent> shares;
    for (int i = 0; i < 20; ++i) shares.push_back(hitFor(0.0001));
    WorldRenderer renderer;
    ingest(renderer, shares);
    renderer.update(0.0);
    CHECK(near(renderer.hitTint(kVictim).a, 25));
}

// Check that a chip for a sliver of a huge bar flashes at the floor.
// Time O(T), space O(S) (including ingest() and update()).
TEST(a_chip_for_a_sliver_of_a_huge_bar_flashes_at_the_floor) {
    // An apex leaf takes half a percent of an ultra termite overmind's bar and
    // a fortieth of that off a super's. On florr's byte curve the ultra's chip
    // was one step over 1/255 and flashed at a third -- across a body that
    // fills the screen -- while the super's sat at the floor. Both are chips.
    WorldRenderer ultra;
    ingest(ultra, {hitFor(0.00495)});
    ultra.update(0.0);
    WorldRenderer super;
    ingest(super, {hitFor(0.00026)});
    super.update(0.0);
    CHECK(near(ultra.hitTint(kVictim).a, 25));
    CHECK_EQ(static_cast<int>(ultra.hitTint(kVictim).a), static_cast<int>(super.hitTint(kVictim).a));
}

// Check that a flash never passes half strength.
// Time O(T), space O(S) (including ingest() and update()).
TEST(a_flash_never_passes_half_strength) {
    // Hits for the whole bar every frame: florr's would hold full white.
    WorldRenderer renderer;
    for (int frame = 0; frame < 12; ++frame) {
        ingest(renderer, {hitFor(1.0)});
        renderer.update(1.0 / 60.0);
        CHECK(renderer.hitTint(kVictim).a <= 128);
    }
}

// Check that a color tint washes every style set after it.
// Time O(1), space O(1).
TEST(a_color_tint_washes_every_style_set_after_it) {
    Canvas canvas = Canvas::createVirtual(4, 4);
    canvas.setColorTint(Color{204, 0, 0, 204});
    canvas.setFillStyle(Color{0, 0, 255});
    canvas.fillRect(0, 0, 4, 4);
    std::vector<std::uint8_t> px = canvas.getImageData(1, 1, 1, 1);
    // blue * 0.2 + red premultiplied at 0.8
    CHECK(near(px[0], 204));
    CHECK(near(px[1], 0));
    CHECK(near(px[2], 51));

    // Off again: a style set now is the colour asked for.
    canvas.setColorTint(Color{0, 0, 0, 0});
    canvas.setFillStyle(Color{0, 0, 255});
    canvas.fillRect(0, 0, 4, 4);
    px = canvas.getImageData(1, 1, 1, 1);
    CHECK_EQ(static_cast<int>(px[0]), 0);
    CHECK_EQ(static_cast<int>(px[2]), 255);
}

// Check that a struck flower is drawn white then back to yellow.
// Time O(T), space O(S) (including setRealm() and ingest()).
TEST(a_struck_flower_is_drawn_white_then_back_to_yellow) {
    WorldView view;
    view.setRealm(Realm::Overworld);
    RemoteEntity flower;
    flower.netId = kVictim;
    flower.kind = net::EntityKind::Player;
    flower.position = flower.targetPosition = kAt;
    flower.needsSnap = false;
    flower.radius = playerRadiusForLevel(1);
    flower.level = 1;
    view.seedForTest(flower);

    WorldRenderer renderer;
    // Look up the petal.
    // Callback time O(T), space O(S) (including draw()).
    const auto petalAt = [&](int x, int y) {
        Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
        renderer.draw(canvas, view, testsupport::frameCamera(kFrameSize, kAt), kAt, 0.0);
        return canvas.getImageData(x, y, 1, 1);
    };
    // Inside the body, clear of the eyes and the mouth.
    const int x = kFrameSize / 2 - 15;
    const int y = kFrameSize / 2;

    const std::vector<std::uint8_t> before = petalAt(x, y);
    ingest(renderer, {hitFor(1.0)});
    renderer.update(0.0);
    const std::vector<std::uint8_t> struck = petalAt(x, y);
    renderer.update(0.2);
    const std::vector<std::uint8_t> after = petalAt(x, y);

    // The default flower is #FFE763; struck, it is washed halfway to white.
    CHECK(near(before[0], 0xFF, 6) && near(before[1], 0xE7, 6) && near(before[2], 0x63, 6));
    CHECK(near(struck[0], 0xFF, 6) && near(struck[1], 0xE7 / 2 + 127, 6) &&
          near(struck[2], 0x63 / 2 + 127, 6));
    CHECK_EQ(testsupport::differingPixels(before, after, 1), 0);
}

// Check that a squadmates hit off screen flashes but puts no number in the world.
// Time O(T), space O(S) (including fontsReady() and setRealm()).
TEST(a_squadmates_hit_off_screen_flashes_but_puts_no_number_in_the_world) {
    // The server sends a squadmate's hits however far away they land, for the
    // party HUD's avatar, and marks those it would otherwise have culled.
    CHECK(testsupport::fontsReady());
    WorldView view;
    view.setRealm(Realm::Overworld);
    // Look up the frame.
    // Callback time O(T), space O(S) (including ingest() and update()).
    const auto frameAfter = [&](std::uint8_t flag) {
        WorldRenderer renderer;
        renderer.options.hideOtherDamage = false;
        ViewEvent hit = hitFor(0.5);
        hit.flag = flag;
        ingest(renderer, {hit});
        renderer.update(0.0);
        CHECK(renderer.hitTint(kVictim).a > 0);
        Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
        renderer.draw(canvas, view, testsupport::frameCamera(kFrameSize, kAt), kAt, 0.0);
        return canvas.getImageData(0, 0, kFrameSize, kFrameSize);
    };
    WorldRenderer quiet;
    Canvas blank = Canvas::createVirtual(kFrameSize, kFrameSize);
    quiet.draw(blank, view, testsupport::frameCamera(kFrameSize, kAt), kAt, 0.0);
    const std::vector<std::uint8_t> nothing = blank.getImageData(0, 0, kFrameSize, kFrameSize);

    CHECK(testsupport::differingPixels(nothing, frameAfter(0), 8) > 0);
    CHECK_EQ(testsupport::differingPixels(nothing, frameAfter(net::DamageOffView), 8), 0);
}

// Check that a flash only hit flashes its body and puts no number in the world.
// Time O(T), space O(S) (including fontsReady() and setRealm()).
TEST(a_flash_only_hit_flashes_its_body_and_puts_no_number_in_the_world) {
    // A petal's or a shot's hit: the server marks it, and it is there for the
    // flash alone.
    CHECK(testsupport::fontsReady());
    WorldView view;
    view.setRealm(Realm::Overworld);
    WorldRenderer quiet;
    Canvas blank = Canvas::createVirtual(kFrameSize, kFrameSize);
    quiet.draw(blank, view, testsupport::frameCamera(kFrameSize, kAt), kAt, 0.0);

    WorldRenderer renderer;
    ViewEvent hit = hitFor(0.5);
    hit.flag = net::DamageFlashOnly;
    ingest(renderer, {hit});
    renderer.update(0.0);
    CHECK(renderer.hitTint(kVictim).a > 0);
    Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
    renderer.draw(canvas, view, testsupport::frameCamera(kFrameSize, kAt), kAt, 0.0);
    CHECK_EQ(testsupport::differingPixels(blank.getImageData(0, 0, kFrameSize, kFrameSize),
                                          canvas.getImageData(0, 0, kFrameSize, kFrameSize), 8),
             0);
}

namespace {

// Load the shipped sprites.
// Time O(T), space O(S).
const SpriteCache& shippedSprites() {
    // Prepare the test sprites.
    // Callback time O(T), space O(S) (including build() and shippedContent()).
    static const SpriteCache sprites = [] {
        SpriteCache cache;
        cache.build(testsupport::shippedContent(), testsupport::dataDir());
        return cache;
    }();
    return sprites;
}

/// `body` drawn by a renderer that has just struck it and by one that has
/// not, otherwise alike, at the clock `timeSeconds`: how many pixels differ.
/// Get the pixels the flash changes.
/// Time O(T), space O(S) (including setRealm() and differingPixels()).
int pixelsTheFlashChanges(const RemoteEntity& body, double timeSeconds = 0.0) {
    WorldView view;
    view.setRealm(Realm::Overworld);
    view.seedForTest(body);
    // Render the next frame.
    // Callback time O(T), space O(S) (including shippedContent() and shippedSprites()).
    const auto frame = [&](bool struck) {
        WorldRenderer renderer;
        renderer.setContent(&testsupport::shippedContent());
        renderer.setSprites(&shippedSprites());
        // The flash is the only difference: no number over either.
        renderer.options.damageNumbers = false;
        if (struck) ingest(renderer, {hitFor(1.0, body.netId)});
        // 30 ms in: red, at the ceiling.
        renderer.update(0.030);
        Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
        renderer.draw(canvas, view, testsupport::frameCamera(kFrameSize, kAt), kAt, timeSeconds);
        return canvas.getImageData(0, 0, kFrameSize, kFrameSize);
    };
    return testsupport::differingPixels(frame(false), frame(true), 8);
}

// Look up the body at the given position.
// Time O(1), space O(1).
RemoteEntity bodyAt(net::EntityKind kind, std::uint16_t typeIndex, double radius) {
    RemoteEntity body;
    body.netId = kVictim;
    body.kind = kind;
    body.typeIndex = typeIndex;
    body.rarity = Rarity::Common;
    body.position = body.targetPosition = kAt;
    body.needsSnap = false;
    body.radius = radius;
    return body;
}

} // namespace

// Check that every kind of body that can be struck is drawn flashed.
// Time O(T), space O(S) (including fontsReady() and shippedContent()).
TEST(every_kind_of_body_that_can_be_struck_is_drawn_flashed) {
    CHECK(testsupport::fontsReady());
    const ContentRegistry& content = testsupport::shippedContent();
    CHECK(content.loaded());
    if (!content.loaded()) return;
    // Look up the mob.
    // Callback time O(bytes), space O(bytes).
    const auto mob = [&](const char* id) {
        return bodyAt(net::EntityKind::Mob, content.mobIndex(id),
                      content.mobStats(content.mobIndex(id), Rarity::Common).radius);
    };

    CHECK(pixelsTheFlashChanges(mob("ladybug")) > 100);

    // An NPC: the target dummy is there to be hit.
    RemoteEntity npc = mob("target_dummy");
    npc.kind = net::EntityKind::Npc;
    CHECK(pixelsTheFlashChanges(npc) > 100);

    // A flower's petal, a seed on a mob's ring and a wax lying on the ground.
    const RemoteEntity petal = bodyAt(net::EntityKind::Petal, content.petalIndex("basic"), 10.0);
    CHECK(pixelsTheFlashChanges(petal) > 30);
    RemoteEntity seed = bodyAt(net::EntityKind::Petal, content.petalIndex("dandelion"), 10.0);
    seed.spawnFlags = net::SpawnRingPetal;
    CHECK(pixelsTheFlashChanges(seed) > 30);
    RemoteEntity wax = bodyAt(net::EntityKind::Petal, content.petalIndex("wax"), 30.0);
    wax.spawnFlags = net::SpawnLoosePetal;
    CHECK(pixelsTheFlashChanges(wax) > 30);

    // A shot.
    CHECK(pixelsTheFlashChanges(
              bodyAt(net::EntityKind::Projectile, content.petalIndex("missile"), 10.0)) > 30);
}

// Check that a hit on a worn petal flashes its tile on the bar.
// Time O(T), space O(S) (including ingest() and update()).
TEST(a_hit_on_a_worn_petal_flashes_its_tile_on_the_bar) {
    // The server writes 1 + the slot into a flash-only hit on the viewer's
    // own petal; 0 is a petal that has no tile here.
    WorldRenderer renderer;
    ViewEvent ours = hitFor(1.0, 501);
    ours.flag = net::DamageFlashOnly;
    ours.otherNetId = 3;
    ViewEvent theirs = hitFor(1.0, 502);
    theirs.flag = net::DamageFlashOnly;
    ViewEvent nonsense = hitFor(1.0, 503);
    nonsense.flag = net::DamageFlashOnly;
    nonsense.otherNetId = kLoadoutActiveSlots + 1;
    ingest(renderer, {ours, theirs, nonsense});
    renderer.update(0.0);

    // The tile flashes as the petal does.
    CHECK(near(renderer.slotHitTint(2).a, 127));
    CHECK_EQ(static_cast<int>(renderer.slotHitTint(2).a),
             static_cast<int>(renderer.hitTint(501).a));
    for (int slot = 0; slot < kLoadoutActiveSlots; ++slot) {
        if (slot != 2) CHECK_EQ(static_cast<int>(renderer.slotHitTint(slot).a), 0);
    }
    CHECK_EQ(static_cast<int>(renderer.slotHitTint(-1).a), 0);
    CHECK_EQ(static_cast<int>(renderer.slotHitTint(kLoadoutActiveSlots).a), 0);

    renderer.update(0.2);
    CHECK_EQ(static_cast<int>(renderer.slotHitTint(2).a), 0);
}

// Check that a flashed tile washes its petal and nothing else.
// Time O(T), space O(S) (including loadContent() and dataDir()).
TEST(a_flashed_tile_washes_its_petal_and_nothing_else) {
    std::string error;
    CHECK(loadContent(testsupport::dataDir(), error));
    CHECK(testsupport::fontsReady());
    constexpr int kSide = 120;
    // Get the drawn.
    // Callback time O(T), space O(S) (including petalIndex() and drawItemTile()).
    const auto drawn = [&](Color flash) {
        Canvas canvas = Canvas::createVirtual(kSide, kSide);
        ui::ItemTile tile;
        tile.petalIndex = content().petalIndex("basic");
        tile.rarity = Rarity::Common;
        tile.flash = flash;
        ui::drawItemTile(canvas, shippedSprites(), {0, 0, kSide, kSide}, tile);
        return canvas.getImageData(0, 0, kSide, kSide);
    };
    const std::vector<std::uint8_t> plain = drawn(Color{0, 0, 0, 0});
    // Red at half strength: what a hit 30 ms old composites to.
    const std::vector<std::uint8_t> struck = drawn(Color{127, 0, 0, 127});

    // The petal in the middle is washed red...
    // Find the changes in this range.
    // Callback time O(rows), space O(1).
    const auto changedIn = [&](int top, int bottom) {
        int changed = 0;
        for (int y = top; y < bottom; ++y) {
            for (int x = 0; x < kSide; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * kSide + x) * 4;
                if (std::abs(plain[i] - struck[i]) > 8 || std::abs(plain[i + 1] - struck[i + 1]) > 8 ||
                    std::abs(plain[i + 2] - struck[i + 2]) > 8) {
                    ++changed;
                }
            }
        }
        return changed;
    };
    CHECK(changedIn(0, kSide) > 100);
    // ...and nothing else is: not the plate's border across the top, not the
    // face around the petal, not the name along the bottom.
    CHECK_EQ(changedIn(0, kSide / 8), 0);
    CHECK_EQ(changedIn(kSide * 3 / 4, kSide), 0);
    const std::size_t corner = (static_cast<std::size_t>(kSide / 5) * kSide + kSide / 5) * 4;
    for (int c = 0; c < 4; ++c) CHECK_EQ(static_cast<int>(struck[corner + c]), plain[corner + c]);
}

// Check that a glitched body flashes through its bursts and between them.
// Time O(T), space O(S) (including fontsReady() and shippedContent()).
TEST(a_glitched_body_flashes_through_its_bursts_and_between_them) {
    // A glitched flower, and the glitch flower mob, are recomposed out of a
    // buffer of their own while a burst is on, and a blit carries no tint:
    // the flash has to be painted into that buffer. Across three seconds of
    // clock, which takes in both.
    CHECK(testsupport::fontsReady());
    const ContentRegistry& content = testsupport::shippedContent();
    CHECK(content.loaded());
    if (!content.loaded()) return;

    RemoteEntity flower = bodyAt(net::EntityKind::Player, 0, playerRadiusForLevel(1));
    flower.level = 1;
    flower.renderFlags = PlayerRenderGlitch;
    const std::uint16_t glitchMob = content.mobIndex("glitch_flower");
    const RemoteEntity mob = bodyAt(net::EntityKind::Mob, glitchMob,
                                    content.mobStats(glitchMob, Rarity::Common).radius);
    for (int i = 0; i < 30; ++i) {
        const double t = i * 0.1;
        CHECK(pixelsTheFlashChanges(flower, t) > 100);
        CHECK(pixelsTheFlashChanges(mob, t) > 100);
    }
}

// The screen shake: a hit on the viewer's OWN flower pushes the world it is
// drawn through, by at most five world units, and settles within seconds.

namespace {

// Get the view with self.
// Time O(entities + events), space O(1).
WorldView viewWithSelf() {
    WorldView view;
    view.setRealm(Realm::Overworld);
    RemoteEntity flower;
    flower.netId = kVictim;
    flower.kind = net::EntityKind::Player;
    flower.spawnFlags = net::SpawnIsSelf;
    flower.position = flower.targetPosition = kAt;
    flower.needsSnap = false;
    view.seedForTest(flower);
    view.setSelfNetIdForTest(kVictim);
    return view;
}

/// The largest push over `seconds` of 60 fps frames.
/// Get the largest shake.
/// Time O(ticks + T), space O(S) (including update()).
double largestShake(WorldRenderer& renderer, double seconds) {
    double largest = 0.0;
    for (int i = 0; i < static_cast<int>(seconds * 60.0); ++i) {
        renderer.update(1.0 / 60.0);
        largest = std::max(largest, renderer.shakeOffset().length());
    }
    return largest;
}

// Find the shake after hit on the target.
// Time O(T), space O(S) (including viewWithSelf() and ingestEvents()).
double shakeAfterHitOn(std::uint32_t netId, bool enabled) {
    WorldView view = viewWithSelf();
    WorldRenderer renderer;
    renderer.options.screenShake = enabled;
    view.events().push_back(hitFor(0.1, netId));
    renderer.ingestEvents(view);
    return largestShake(renderer, 0.3);
}

} // namespace

// Check that a hit on your own flower shakes the screen and settles.
// Time O(T), space O(S) (including viewWithSelf() and ingestEvents()).
TEST(a_hit_on_your_own_flower_shakes_the_screen_and_settles) {
    WorldView view = viewWithSelf();
    WorldRenderer renderer;
    CHECK_EQ(renderer.shakeOffset().length(), 0.0);

    view.events().push_back(hitFor(0.1));
    renderer.ingestEvents(view);
    const double shake = largestShake(renderer, 0.3);
    CHECK(shake > 1.0);
    CHECK(shake <= 5.0 + 1e-9);

    // Two seconds on, nothing is left of it.
    largestShake(renderer, 2.0);
    CHECK(renderer.shakeOffset().length() < 0.05);
}

// Check that only your own flower being hit shakes the screen and the setting turns it off.
// Time O(T), space O(S) (including shakeAfterHitOn()).
TEST(only_your_own_flower_being_hit_shakes_the_screen_and_the_setting_turns_it_off) {
    CHECK(shakeAfterHitOn(kVictim, true) > 1.0);
    CHECK_EQ(shakeAfterHitOn(kVictim + 1, true), 0.0);
    CHECK_EQ(shakeAfterHitOn(kVictim, false), 0.0);
}

// Check that the screen shake is the same size on screen at any zoom.
// Time O(T), space O(S) (including viewWithSelf() and ingestEvents()).
TEST(the_screen_shake_is_the_same_size_on_screen_at_any_zoom) {
    WorldView view = viewWithSelf();
    WorldRenderer renderer;
    view.events().push_back(hitFor(0.1));
    renderer.ingestEvents(view);
    // Into the shake, on a frame where it has moved the camera.
    for (int i = 0; i < 6 && renderer.shakeOffset().length() < 1.0; ++i) renderer.update(1.0 / 60.0);
    CHECK(renderer.shakeOffset().length() >= 1.0);

    // Push on screen.
    // Callback time O(1), space O(1).
    const auto pushOnScreen = [&](double loadoutZoom) {
        Camera camera = testsupport::frameCamera(kFrameSize, kAt);
        camera.loadoutZoom = loadoutZoom;
        const Camera shaken = renderer.shakenCamera(camera);
        return (shaken.worldToScreen(kAt) - camera.worldToScreen(kAt)).length();
    };
    CHECK_NEAR(pushOnScreen(1.0), renderer.shakeOffset().length(), 1e-9);
    CHECK_NEAR(pushOnScreen(0.5), renderer.shakeOffset().length(), 1e-9);
    CHECK_NEAR(pushOnScreen(0.25), renderer.shakeOffset().length(), 1e-9);
}

// Check that a harmless corrupted flowers health bar is pure red.
// Time O(T), space O(S) (including fontsReady()).
TEST(a_harmless_corrupted_flowers_health_bar_is_pure_red) {
    CHECK(testsupport::fontsReady());
    // Render the next frame.
    // Callback time O(T), space O(S) (including setRealm() and draw()).
    const auto frame = [](std::uint16_t equipFlags, std::uint8_t state) {
        RemoteEntity flower;
        flower.netId = kVictim;
        flower.kind = net::EntityKind::Player;
        flower.position = flower.targetPosition = kAt;
        flower.needsSnap = false;
        flower.radius = playerRadiusForLevel(1);
        flower.level = 1;
        flower.healthFraction = 1.0;
        flower.equipFlags = equipFlags;
        flower.state = state;
        WorldView view;
        view.setRealm(Realm::Overworld);
        view.seedForTest(flower);
        WorldRenderer renderer;
        renderer.options.names = false;
        Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
        renderer.draw(canvas, view, testsupport::frameCamera(kFrameSize, kAt), kAt, 0.0);
        return canvas.getImageData(0, 0, kFrameSize, kFrameSize);
    };
    // The plate is laid at kHudLayerAlpha, so full red over any ground keeps
    // green and blue at most what little of the ground shows through.
    // Get the red.
    // Callback time O(items), space O(1).
    const auto red = [](const std::vector<std::uint8_t>& px) {
        int found = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
            if (px[i] > 215 && px[i + 1] < 40 && px[i + 2] < 40) ++found;
        }
        return found;
    };
    CHECK_EQ(red(frame(EquipNone, 0)), 0);
    CHECK(red(frame(EquipCorruptionHarmless, 0)) > 100);
    // Over spawn protection's tint as well.
    CHECK(red(frame(EquipCorruptionHarmless, net::StateInvulnerable)) > 100);
}

// Check that an underground flower is a see through silhouette with dirt round it.
// Time O(T), space O(S) (including fontsReady()).
TEST(an_underground_flower_is_a_see_through_silhouette_with_dirt_round_it) {
    // A popped shovel: the body is a dark shadow the ground still shows
    // through, and clods of dirt are thrown out past its rim.
    CHECK(testsupport::fontsReady());
    // Render the next frame.
    // Callback time O(T), space O(S) (including drawFlower()).
    const auto frame = [&](std::uint16_t equipFlags, double time) {
        RemoteEntity flower;
        flower.netId = kVictim;
        flower.kind = net::EntityKind::Player;
        flower.position = flower.targetPosition = kAt;
        flower.needsSnap = false;
        flower.radius = playerRadiusForLevel(1);
        flower.level = 1;
        flower.equipFlags = equipFlags;
        WorldRenderer renderer;
        // The flower alone, on a transparent canvas, so how see-through it is
        // can be read straight off the alpha.
        Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
        renderer.drawFlower(canvas, flower, testsupport::frameCamera(kFrameSize, kAt), kAt, time);
        return canvas.getImageData(0, 0, kFrameSize, kFrameSize);
    };
    const std::vector<std::uint8_t> plain = frame(EquipNone, 0.3);
    const std::vector<std::uint8_t> under = frame(EquipUnderground, 0.3);
    // Look up the entry at these coordinates.
    // Callback time O(1), space O(1).
    const auto at = [&](const std::vector<std::uint8_t>& px, int x, int y) {
        return &px[static_cast<std::size_t>((y * kFrameSize + x) * 4)];
    };
    // Inside the body, clear of the eyes and the mouth.
    const int x = kFrameSize / 2 - 15;
    const int y = kFrameSize / 2;
    const std::uint8_t* body = at(under, x, y);
    const std::uint8_t* yellow = at(plain, x, y);
    // Dark, not the flower's yellow...
    CHECK(body[0] < yellow[0] / 2 && body[1] < yellow[1] / 2);
    // ...and only partly opaque: the ground under it shows through.
    CHECK(body[3] > 120 && body[3] < 180);
    // Something is drawn outside the body that a plain flower does not draw.
    int outside = 0;
    for (int py = 0; py < kFrameSize; ++py) {
        for (int px = 0; px < kFrameSize; ++px) {
            const double dx = px - kFrameSize / 2.0, dy = py - kFrameSize / 2.0;
            if (dx * dx + dy * dy < 30.0 * 30.0) continue;
            const std::uint8_t* a = at(plain, px, py);
            const std::uint8_t* b = at(under, px, py);
            if (std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]) > 24) ++outside;
        }
    }
    CHECK(outside > 10);
}
