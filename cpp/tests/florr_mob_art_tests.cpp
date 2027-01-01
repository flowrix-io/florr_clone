// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"

#include "canvas.h"
#include "client/camera.h"
#include "client/render/mob_art.h"
#include "client/render/sprites.h"
#include "client/render/world_renderer.h"
#include "client/ui/menus.h"
#include "client/world_view.h"
#include "shared/core/types.h"
#include "shared/game/config.h"
#include "shared/game/spider_geometry.h"
#include "shared/net/protocol.h"
#include "fixture_content.h"
#include "render_rig.h"
#include "test_data.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string>
#include <vector>

// The mobs ported from florr's client are drawn by code, and what moves them
// is part of the port: legs step on how far the body has walked, claws keep a
// clock of their own. A painter that read the wrong one would still draw a
// plausible bug -- one whose legs paddle while it stands still -- so both are
// pinned here on the one mob whose drivers were read out of the binary first.

using namespace flix;

namespace {

/// Every florr marker, by florr's own name.
const char* const kFlorrMarkers[] = {
    "scorpion", "ladybug", "ladybug_dark", "ladybug_shiny", "bee",
    "ant_baby", "ant_worker", "ant_soldier", "ant_queen",
    "fire_ant_baby", "fire_ant_worker", "fire_ant_soldier",
    "ant_hole", "fire_ant_burrow", "beetle", "beetle_hel", "hornet", "wasp",
    "centipede", "centipede_body", "centipede_evil", "centipede_evil_body",
    "centipede_desert", "centipede_desert_body", "bubble", "bumble_bee", "shell",
    "starfish", "jellyfish", "dandelion", "fly", "leafbug", "leafbug_shiny", "mantis",
    "bush", "roach", "moth", "firefly", "firefly_magic", "dummy",
    "termite_baby", "termite_worker", "termite_soldier", "termite_overmind", "termite_mound",
    "termite_egg", "ant_egg", "fire_ant_egg", "beetle_mummy", "beetle_pharaoh", "tomb",
    "beetle_nazar",
};

constexpr int kSide = 96;
constexpr std::uint8_t kBackground = 7;

/// `art` drawn at radius 30 in the middle of a 96 px canvas cleared to near
/// black, as RGBA.
/// Render a test frame.
/// Time O(n^2), space O(bytes).
std::vector<std::uint8_t> paint(MobArt art, const MobArtAttributes& base) {
    Canvas canvas = Canvas::createVirtual(kSide, kSide);
    canvas.clear(Color{kBackground, kBackground, kBackground});
    canvas.translate(kSide * 0.5f, kSide * 0.5f);
    MobArtAttributes attr = base;
    attr.radius = 30.0;
    paintMobArt(canvas, art, attr);
    return canvas.getImageData(0, 0, kSide, kSide);
}

// Load the shipped game data.
// Time O(T), space O(S) (including shippedContent()).
const ContentRegistry& shipped() { return testsupport::shippedContent(); }

/// The sprites over the shipped content, built once for every frame in here.
/// Load the shipped sprites.
/// Time O(T), space O(S).
const SpriteCache& shippedSprites() {
    // Prepare the test sprites.
    // Callback time O(T), space O(S) (including build() and shipped()).
    static const SpriteCache sprites = [] {
        SpriteCache cache;
        cache.build(shipped(), testsupport::dataDir());
        return cache;
    }();
    return sprites;
}

using testsupport::differingPixels;

/// A scorpion played through the world renderer for `seconds` at 60 fps,
/// walking along +x at `unitsPerSecond` with the camera on it, then the
/// frame it is drawn in at the end -- and the very first frame, in `first`,
/// and the same view with no scorpion in it, in `empty`.
/// Get the scorpion.
/// Time O(frames + T), space O(S).
std::vector<std::uint8_t> scorpionAfter(double seconds, double unitsPerSecond,
                                        std::vector<std::uint8_t>& first,
                                        std::vector<std::uint8_t>& empty) {
    constexpr int kSize = 240;
    const std::uint16_t type = shipped().mobIndex("scorpion");
    const SpriteCache& sprites = shippedSprites();
    WorldRenderer renderer;
    renderer.setContent(&shipped());
    renderer.setSprites(&sprites);
    WorldView view;
    view.setRealm(Realm::Overworld);
    Canvas canvas = Canvas::createVirtual(kSize, kSize);
    {
        const Vec2 at{1000.0, 1000.0};
        const Camera camera = testsupport::frameCamera(kSize, at);
        WorldView nobody;
        nobody.setRealm(Realm::Overworld);
        WorldRenderer bare;
        bare.setContent(&shipped());
        bare.setSprites(&sprites);
        canvas.clear(Color{0, 0, 0});
        bare.draw(canvas, nobody, camera, at, 0.0);
        empty = canvas.getImageData(0, 0, kSize, kSize);
    }
    const int frames = static_cast<int>(std::lround(seconds * 60.0));
    for (int f = 0; f <= frames; ++f) {
        const double t = seconds * f / std::max(1, frames);
        const Vec2 at{1000.0 + unitsPerSecond * t, 1000.0};
        RemoteEntity mob;
        mob.netId = 7;
        mob.kind = net::EntityKind::Mob;
        mob.position = at;
        mob.targetPosition = at;
        mob.needsSnap = false;
        mob.typeIndex = type;
        mob.radius = shipped().mobStats(type, Rarity::Common).radius;
        view.seedForTest(mob);
        const Camera camera = testsupport::frameCamera(kSize, at);
        canvas.clear(Color{0, 0, 0});
        renderer.draw(canvas, view, camera, at, t);
        if (f == 0) first = canvas.getImageData(0, 0, kSize, kSize);
    }
    return canvas.getImageData(0, 0, kSize, kSize);
}

// Get the inked pixels.
// Time O(items), space O(1).
int inkedPixels(const std::vector<std::uint8_t>& rgba) {
    int count = 0;
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) {
        if (rgba[i] != kBackground || rgba[i + 1] != kBackground || rgba[i + 2] != kBackground) {
            ++count;
        }
    }
    return count;
}

} // namespace

// Check that every florr marker names a painter that draws.
// Time O(n^2), space O(bytes).
TEST(every_florr_marker_names_a_painter_that_draws) {
    // A marker that resolves to nothing falls back to a flat disc in the
    // world, and one whose painter was never written draws nothing at all --
    // both silent. Each is asked for ink at rest.
    for (const char* name : kFlorrMarkers) {
        const MobArt art = mobArtFor(std::string("$") + name);
        if (art == MobArt::None) std::printf("    $%s names no painter\n", name);
        CHECK(art != MobArt::None);
        const int ink = inkedPixels(paint(art, MobArtAttributes{}));
        if (ink < 200) std::printf("    $%s drew %d pixels\n", name, ink);
        CHECK(ink >= 200);
    }
}

// Check that a standing scorpion keeps its legs still while its claws keep time.
// Time O(n^2), space O(bytes).
TEST(a_standing_scorpion_keeps_its_legs_still_while_its_claws_keep_time) {
    const MobArt scorpion = mobArtFor("$scorpion");
    MobArtAttributes rest;

    // The gait runs on the ground covered: 0.06 rad of it per unit walked,
    // so a scorpion that has walked one full stride stands exactly as it
    // started, and half a stride is a different pose.
    MobArtAttributes walked = rest;
    walked.distance = kTau / 0.06;
    CHECK(paint(scorpion, walked) == paint(scorpion, rest));
    walked.distance = kPi / 0.06;
    CHECK(paint(scorpion, walked) != paint(scorpion, rest));

    // The claws run on the clock whether or not it walks: one idle pinch
    // lasts 2 pi / 0.01 ms, and half of one is a closed claw.
    MobArtAttributes later = rest;
    later.clockMs = kTau / 0.01;
    CHECK(paint(scorpion, later) == paint(scorpion, rest));
    later.clockMs = kPi / 0.01;
    CHECK(paint(scorpion, later) != paint(scorpion, rest));

    // Locked on, it pinches three times as fast: a third of an idle pinch is
    // a whole frantic one.
    MobArtAttributes frantic = rest;
    frantic.aggro = 1.0;
    frantic.clockMs = kTau / 0.03;
    CHECK(paint(scorpion, frantic) == paint(scorpion, rest));
}

// Check that in the world a mob steps its legs only as far as it walks.
// Time O(T), space O(S) (including scorpionAfter() and differingPixels()).
TEST(in_the_world_a_mob_steps_its_legs_only_as_far_as_it_walks) {
    // The renderer keeps each mob's clock and the ground it has covered from
    // frame to frame. One full idle pinch of the claws later, a scorpion that
    // stood still is drawn exactly as it started -- its legs did not drift
    // while it stood -- and one that walked the same time is not.
    const double pinch = kTau / 0.01 / 1000.0;
    std::vector<std::uint8_t> start, empty;
    const std::vector<std::uint8_t> stood = scorpionAfter(pinch, 0.0, start, empty);
    // Drawn at all, or both checks below pass for nothing.
    CHECK(differingPixels(start, empty) > 1000);
    const int still = differingPixels(stood, start);
    if (still > 8) std::printf("    a standing scorpion changed %d pixels\n", still);
    CHECK(still <= 8);

    const std::vector<std::uint8_t> walked = scorpionAfter(pinch, 150.0, start, empty);
    const int moved = differingPixels(walked, start);
    if (moved < 100) std::printf("    a walking scorpion changed only %d pixels\n", moved);
    CHECK(moved >= 100);
}

// Check that the spider and the crab step on the ground they cover.
// Time O(n^2), space O(bytes).
TEST(the_spider_and_the_crab_step_on_the_ground_they_cover) {
    // gardn's two walkers, given florr's gait: their legs turn
    // kGaitRadiansPerUnitWalked per unit walked, so a full stride brings them
    // back to where they started and half of one does not. The spider has
    // nothing else that moves, so a clock running on with no ground covered
    // leaves it exactly as it was; the crab's claws keep that clock.
    for (const char* name : {"spider", "crab"}) {
        const MobArt art = mobArtFor(std::string("$") + name);
        CHECK(art != MobArt::None);
        MobArtAttributes rest;
        MobArtAttributes walked = rest;
        walked.distance = kTau / kGaitRadiansPerUnitWalked;
        CHECK(paint(art, walked) == paint(art, rest));
        walked.distance = kPi / kGaitRadiansPerUnitWalked;
        CHECK(paint(art, walked) != paint(art, rest));
    }
    const MobArt spider = mobArtFor("$spider");
    MobArtAttributes later;
    later.animation = 1.3;
    later.clockMs = 1234.0;
    CHECK(paint(spider, later) == paint(spider, MobArtAttributes{}));
}

namespace {

/// One frame of `id` at common size facing `angle` with entity `state` bits, drawn
/// through the world renderer at zoom 1 with the camera on it, plus any ring
/// seeds in `seeds`, as RGBA. The mob sits at the canvas centre.
constexpr int kRingSize = 200;
// Get the mob frame.
// Time O(seeds + bytes + T), space O(bytes + S).
std::vector<std::uint8_t> mobFrame(const char* id, double angle, net::EntityStateBits state,
                                   const std::vector<RemoteEntity>& seeds,
                                   std::uint8_t spawnFlags = 0, std::uint32_t netId = 7,
                                   Rarity rarity = Rarity::Common, double elapsedSeconds = 0.0) {
    const std::uint16_t type = shipped().mobIndex(id);
    WorldRenderer renderer;
    renderer.setContent(&shipped());
    renderer.setSprites(&shippedSprites());
    renderer.options.names = false;
    renderer.options.healthBars = false;
    WorldView view;
    view.setRealm(Realm::Overworld);
    const Vec2 at{1000.0, 1000.0};
    RemoteEntity mob;
    mob.netId = netId;
    mob.kind = net::EntityKind::Mob;
    mob.position = mob.targetPosition = at;
    mob.needsSnap = false;
    mob.typeIndex = type;
    mob.angle = angle;
    mob.state = state;
    mob.rarity = rarity;
    mob.spawnFlags = spawnFlags;
    mob.radius = shipped().mobStats(type, Rarity::Common).radius;
    view.seedForTest(mob);
    for (RemoteEntity seed : seeds) {
        seed.ownerNetId = mob.netId;
        seed.position = seed.targetPosition = at + seed.ownerOffset;
        seed.needsSnap = false;
        view.seedForTest(seed);
    }
    Canvas canvas = Canvas::createVirtual(kRingSize, kRingSize);
    if (elapsedSeconds > 0.0)
        renderer.draw(canvas, view, testsupport::frameCamera(kRingSize, at), at, 1.0 - elapsedSeconds);
    renderer.draw(canvas, view, testsupport::frameCamera(kRingSize, at), at, 1.0);
    return canvas.getImageData(0, 0, kRingSize, kRingSize);
}

/// The brightest channel of the pixel `offset` world units from the middle.
/// Look up the brightness at the given position.
/// Time O(1), space O(1).
int brightnessAt(const std::vector<std::uint8_t>& rgba, Vec2 offset) {
    const int x = static_cast<int>(std::lround(kRingSize * 0.5 + offset.x));
    const int y = static_cast<int>(std::lround(kRingSize * 0.5 + offset.y));
    const std::size_t i = (static_cast<std::size_t>(y) * kRingSize + static_cast<std::size_t>(x)) * 4;
    return std::max({rgba[i], rgba[i + 1], rgba[i + 2]});
}

} // namespace

TEST(spider_visual_radius_reaches_the_outermost_painted_leg_tip) {
    for (const char* id : {"spider", "hel_spider"}) {
        const auto type = shipped().mobIndex(id);
        const auto& config = shipped().mob(type);
        const double body = shipped().mobStats(type, Rarity::Common).radius;
        const double expected = body * spiderVisualRadiusScale(config.id == "hel_spider",
                                                               config.visualScale);
        const auto frame = mobFrame(id, 0.7, 0, {});
        double painted = 0;
        for (int y = 0; y < kRingSize; ++y) {
            for (int x = 0; x < kRingSize; ++x) {
                if (frame[(y * kRingSize + x) * 4] < 16) continue;
                painted = std::max(painted, std::hypot(x + 0.5 - kRingSize / 2, y + 0.5 - kRingSize / 2));
            }
        }
        CHECK_NEAR(expected, painted, 1.0);
    }
}

TEST(jellyfish_warning_runs_the_same_white_tentacle_animation_at_six_times_speed) {
    const auto frame = [](net::EntityStateBits state, double elapsed) {
        return mobFrame("jellyfish", 0, state, {}, 0, 7, Rarity::Super, elapsed);
    };
    CHECK(frame(0, 0) == frame(net::StateTentaclesShaking, 0));
    const auto shake = frame(net::StateTentaclesShaking, 1.0 / 32);
    CHECK(differingPixels(frame(0, 1.0 / 32), shake) > 100);
    CHECK(shake == frame(0, 6.0 / 32));
}

// Check that a dandelions stalks point at its seats whichever way it faces.
// Time O(items + T), space O(S).
TEST(a_dandelions_stalks_point_at_its_seats_whichever_way_it_faces) {
    // Its seeds sit on FIXED world bearings (MobPetalRing::bearing ignores the
    // facing), so the stalks in the head have to as well: turned with the
    // mob, they pointed between the seeds. So the head is the same picture
    // whichever way the mob faces -- here half a stalk round, which put every
    // stalk exactly between two seats.
    const std::uint16_t type = shipped().mobIndex("dandelion");
    const MobConfig& config = shipped().mob(type);
    CHECK(config.petalRing.present && config.petalRing.shootOnHit);
    const int count = config.petalRing.count;
    const double step = kTau / count;
    const std::vector<std::uint8_t> frame = mobFrame("dandelion", step * 0.5, 0, {});
    const int moved = differingPixels(frame, mobFrame("dandelion", 0.0, 0, {}));
    if (moved != 0) std::printf("    turning the dandelion changed %d pixels\n", moved);
    CHECK_EQ(moved, 0);

    // And its stalks are ON the seat bearings. Scanned out from clear of the
    // head ring's soft edge (28 of its 25-unit design) to past the longest
    // stalk. Their lengths are random, and the shortest end inside that soft
    // edge, so most rather than all of them are looked for. A stalk is
    // #333333; the bare world is drawn black and the head white.
    const double unit = shipped().mobStats(type, Rarity::Common).radius / 25.0;
    // Check the stalk along.
    // Callback time O(1), space O(1).
    const auto stalkAlong = [&](double bearing) {
        for (double d = 28.0; d <= 36.0; d += 0.25) {
            if (std::abs(brightnessAt(frame, Vec2::fromAngle(bearing, d * unit)) - 0x33) <= 6) {
                return true;
            }
        }
        return false;
    };
    int onSeats = 0;
    int between = 0;
    for (int i = 0; i < count; ++i) {
        if (stalkAlong(i * step)) ++onSeats;
        if (stalkAlong((i + 0.5) * step)) ++between;
    }
    if (onSeats * 2 < count || between != 0) {
        std::printf("    stalks on seats %d/%d, between seats %d\n", onSeats, count, between);
    }
    CHECK(onSeats * 2 >= count);
    CHECK_EQ(between, 0);
}

// Check that a dandelions seeds go down under its head.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_dandelions_seeds_go_down_under_its_head) {
    // A seed grows out of the head, so the head is drawn over it. One parked
    // on the middle of the head shows only if it is drawn on top: its dark
    // stem then crosses the white disc.
    const std::uint16_t type = shipped().mobIndex("dandelion");
    const MobConfig& config = shipped().mob(type);
    const double bodyRadius = shipped().mobStats(type, Rarity::Common).radius;
    RemoteEntity seed;
    seed.netId = 8;
    seed.kind = net::EntityKind::Petal;
    seed.typeIndex = config.petalRing.petalIndex;
    seed.spawnFlags = net::SpawnRingPetal;
    seed.radius = bodyRadius * config.petalRing.hitScale;
    // Facing +X, so its stem runs back along -X, over the head.
    seed.ownerOffset = Vec2{0.5, 0.0};
    const std::vector<std::uint8_t> frame = mobFrame("dandelion", 0.0, 0, {seed});
    const int stem = brightnessAt(frame, Vec2{-seed.radius * 1.5, 0.0});
    if (stem < 200) std::printf("    the seed's stem shows over the head (%d)\n", stem);
    CHECK(stem >= 200);
}

// Check that a hornet wears its missile until it fires it.
// Time O(bytes + T), space O(bytes + S).
TEST(a_hornet_wears_its_missile_until_it_fires_it) {
    // The sting IS the loaded missile: drawn on the tail, at the size and
    // place the server will fire it from, and gone from the moment it leaves
    // (net::StateUnloaded) until the next one has slid back out.
    for (const char* id : {"hornet", "wasp"}) {
        const std::uint16_t type = shipped().mobIndex(id);
        const MobConfig& config = shipped().mob(type);
        CHECK(config.stingerShooter && config.projectile.present);
        const double body = shipped().mobStats(type, Rarity::Common).radius;
        const double shot = mobShotRadius(
            shipped().petalStats(config.projectile.ammoPetalIndex, Rarity::Common).size,
            mobShotOwnerScale(body));
        // Facing +X, so the tail and the muzzle are along -X.
        const Vec2 muzzle{-stingerMuzzleDistance(body, shot), 0.0};
        // The sting is the ammunition's own artwork, so it is told by that
        // artwork's colour -- the middle of its document, drawn on its own --
        // which is petals.json's to repaint.
        Canvas alone = Canvas::createVirtual(64, 64);
        shippedSprites().drawPetal(alone, config.projectile.ammoPetalIndex, Rarity::Common, 32, 32,
                                   64, 0, 0);
        const std::vector<std::uint8_t> art = alone.getImageData(0, 0, 64, 64);
        const std::size_t middle = (32u * 64u + 32u) * 4u;
        const int sting = std::max({art[middle], art[middle + 1], art[middle + 2]});
        // Look up the sting.
        // Callback time O(1), space O(1).
        const auto stingAt = [&muzzle, sting](const std::vector<std::uint8_t>& frame) {
            return std::abs(brightnessAt(frame, muzzle) - sting) <= 8;
        };
        const bool loaded = stingAt(mobFrame(id, 0.0, 0, {}));
        const bool fired = stingAt(mobFrame(id, 0.0, net::StateUnloaded, {}));
        if (!loaded || fired) std::printf("    %s: loaded %d, just fired %d\n", id, loaded, fired);
        CHECK(loaded);
        CHECK(!fired);
    }
}

TEST(an_invulnerable_super_fly_fades_its_body_and_wings_together) {
    // On black, half opacity halves every colour channel, even where wings cross.
    auto expected = mobFrame("fly", 0, 0, {}, 0, 7, Rarity::Super);
    CHECK(brightnessAt(expected, {}) > 0);
    for (std::size_t i = 0; i < expected.size(); i += 4) {
        for (int c = 0; c < 3; ++c) expected[i + c] /= 2;
    }
    const auto faded = mobFrame("fly", 0, net::StateInvulnerable, {}, 0, 7, Rarity::Super);
    CHECK_EQ(differingPixels(expected, faded, 1), 0);
    CHECK(mobFrame("fly", 0, net::StateInvulnerable, {}, 0, 7, Rarity::Ultra) ==
          mobFrame("fly", 0, 0, {}, 0, 7, Rarity::Ultra));
    CHECK(mobFrame("moth", 0, net::StateInvulnerable, {}, 0, 7, Rarity::Super) ==
          mobFrame("moth", 0, 0, {}, 0, 7, Rarity::Super));
}

TEST(stinger_spin_warning_moves_the_loaded_missiles_only) {
    for (const char* id : {"hornet", "wasp", "hel_wasp"}) {
        const auto loaded = mobFrame(id, 0, 0, {});
        const auto shaking = mobFrame(id, 0, net::StateStingShaking, {});
        CHECK(differingPixels(loaded, shaking) > 0);
        const auto bare = mobFrame(id, 0, net::StateUnloaded, {});
        CHECK_EQ(differingPixels(bare, mobFrame(id, 0, net::StateUnloaded | net::StateStingShaking, {})), 0);
    }
}

// Check that a Hel wasp wears its whole volley fanned on its tail.
// Time O(items + T), space O(S).
TEST(a_hel_wasp_wears_its_whole_volley_fanned_on_its_tail) {
    // Five stings, one out along each bearing the volley leaves on, at the
    // muzzle fireVolley gives that shot -- and all of them gone once it fires.
    // Told apart from the ground rather than by colour: at this size the
    // ammunition's centre streak is thinner than a pixel.
    const std::uint16_t type = shipped().mobIndex("hel_wasp");
    const MobConfig& config = shipped().mob(type);
    CHECK(config.stingerShooter && config.projectile.present);
    CHECK_EQ(config.projectile.count, 5);
    const double body = shipped().mobStats(type, Rarity::Common).radius;
    const double shot = mobShotRadius(
        shipped().petalStats(config.projectile.ammoPetalIndex, Rarity::Common).size,
        mobShotOwnerScale(body));
    const double spacing = config.projectile.shotSpacing(config.projectile.count);
    const std::vector<std::uint8_t> loaded = mobFrame("hel_wasp", 0.0, 0, {});
    const std::vector<std::uint8_t> fired = mobFrame("hel_wasp", 0.0, net::StateUnloaded, {});
    for (int i = 0; i < config.projectile.count; ++i) {
        // Facing +X, so the tail is along -X.
        const double bearing = kPi + (i - (config.projectile.count - 1) * 0.5) * spacing;
        const Vec2 muzzle = Vec2::fromAngle(bearing, stingerMuzzleDistance(body, shot));
        const int worn = brightnessAt(loaded, muzzle);
        const int bare = brightnessAt(fired, muzzle);
        if (std::abs(worn - bare) <= 20) std::printf("    sting %d: loaded %d, fired %d\n", i, worn, bare);
        CHECK(std::abs(worn - bare) > 20);
    }
}

namespace {

/// Pixels within a step of every channel of `rgb`: how much of a frame is
/// painted in exactly that colour.
/// Get the pixels.
/// Time O(items), space O(1).
int pixelsOf(const std::vector<std::uint8_t>& rgba, std::uint32_t rgb) {
    const int want[3] = {static_cast<int>((rgb >> 16) & 0xFF), static_cast<int>((rgb >> 8) & 0xFF),
                         static_cast<int>(rgb & 0xFF)};
    int count = 0;
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) {
        bool match = true;
        for (int c = 0; c < 3; ++c) match = match && std::abs(rgba[i + c] - want[c]) <= 1;
        if (match) ++count;
    }
    return count;
}

} // namespace

// Check that a broken tomb is drawn open and empty.
// Time O(n^2), space O(bytes).
TEST(a_broken_tomb_is_drawn_open_and_empty) {
    // florr's second tomb document: the lid gone, the inside dark.
    constexpr std::uint32_t kInside = 0x655027u;
    MobArtAttributes opened;
    opened.opened = true;
    const std::vector<std::uint8_t> closed = paint(MobArt::Tomb, MobArtAttributes{});
    const std::vector<std::uint8_t> open = paint(MobArt::Tomb, opened);
    CHECK(open != closed);
    CHECK_EQ(pixelsOf(closed, kInside), 0);
    CHECK(pixelsOf(open, kInside) > 200);
}

// Check that a summon wears the flower yellow on its body.
// Time O(strings * bytes + T), space O(bytes + S) (amortized).
TEST(a_summon_wears_the_flower_yellow_on_its_body) {
    // gardn's SET_BASE_COLOR: a summon's body is its owner's flower colour.
    // Every painter with a body colour of its own repaints it -- the bee's
    // already is the yellow, and the bubble and the jellyfish are clear
    // glass with no body colour to swap.
    std::vector<std::string> markers(std::begin(kFlorrMarkers), std::end(kFlorrMarkers));
    for (const char* gardn : {"rock", "cactus", "sandstorm", "crab", "leech", "leech_body",
                              "spider"}) {
        markers.push_back(gardn);
    }
    MobArtAttributes pet;
    pet.pet = true;
    for (const std::string& name : markers) {
        if (name == "bee" || name == "bubble" || name == "jellyfish") continue;
        const MobArt art = mobArtFor("$" + name);
        const std::vector<std::uint8_t> wild = paint(art, MobArtAttributes{});
        const std::vector<std::uint8_t> summoned = paint(art, pet);
        const int yellow = pixelsOf(summoned, kPetBodyColor);
        // The pharaoh's shell shows only round its rim, under the wraps and
        // the headdress; the mummy beetle, the same painter bare-headed,
        // answers for the body in full.
        const int need = name == "beetle_pharaoh" ? 10 : 50;
        if (yellow < need) std::printf("    $%s summoned: %d yellow pixels\n", name.c_str(), yellow);
        CHECK(yellow >= need);
        CHECK(summoned != wild);
    }

    // The soldier ant, which was a mob of its own to be yellow: grey wild,
    // the yellow summoned, its mandibles the same dark either way.
    const MobArt ant = mobArtFor("$ant_soldier");
    CHECK_EQ(pixelsOf(paint(ant, MobArtAttributes{}), kPetBodyColor), 0);
    CHECK(pixelsOf(paint(ant, pet), 0x555555u) == 0);
    CHECK(pixelsOf(paint(ant, pet), 0x292929u) > 0);
}

// Check that a pet in the world is drawn yellow and a wild one is not.
// Time O(T), space O(S) (including pixelsOf() and mobFrame()).
TEST(a_pet_in_the_world_is_drawn_yellow_and_a_wild_one_is_not) {
    // The flag rides the spawn record (net::SpawnIsPet) into the painter.
    const int wild = pixelsOf(mobFrame("soldier_ant", 0.0, 0, {}), kPetBodyColor);
    const int pet = pixelsOf(mobFrame("soldier_ant", 0.0, 0, {}, net::SpawnIsPet),
                             kPetBodyColor);
    if (wild != 0 || pet < 200) std::printf("    yellow: wild %d, pet %d\n", wild, pet);
    CHECK_EQ(wild, 0);
    CHECK(pet >= 200);

    // The sponge is a document, but its palette marker says which colour is
    // its body, so it has a summon's copy too.
    const std::vector<std::uint8_t> sponge = mobFrame("sponge", 0.0, 0, {});
    const std::vector<std::uint8_t> petSponge = mobFrame("sponge", 0.0, 0, {}, net::SpawnIsPet);
    CHECK_EQ(pixelsOf(sponge, kPetBodyColor), 0);
    CHECK(pixelsOf(petSponge, kPetBodyColor) >= 200);
}

// Check that a sponge wears one of three colours picked by its ID.
// Time O(T), space O(S) (including mobFrame() and pixelsOf()).
TEST(a_sponge_wears_one_of_three_colours_picked_by_its_id) {
    // flooooio's `id % 3`: tan, mauve, purple. The netId picks, so one
    // sponge keeps its colour for life and neighbours differ.
    const std::uint32_t kBodies[3] = {0xEFC99Au, 0xA7829Cu, 0x8D6CA5u};
    for (std::uint32_t netId = 30; netId < 36; ++netId) {
        const std::vector<std::uint8_t> frame = mobFrame("sponge", 0.0, 0, {}, 0, netId);
        for (std::uint32_t i = 0; i < 3; ++i) {
            const int body = pixelsOf(frame, kBodies[i]);
            if (i == netId % 3) {
                if (body < 200) std::printf("    netId %u: %d body pixels\n", netId, body);
                CHECK(body >= 200);
            } else {
                CHECK_EQ(body, 0);
            }
        }
    }

    // No entity behind it -- the gallery -- is the first palette, the colour
    // flooooio draws a specimen in.
    Canvas canvas = Canvas::createVirtual(kSide, kSide);
    canvas.clear(Color{kBackground, kBackground, kBackground});
    shippedSprites().drawMob(canvas, shipped().mobIndex("sponge"), Rarity::Common, kSide * 0.5,
                             kSide * 0.5, 80.0, 0.0, 0.0);
    const std::vector<std::uint8_t> still = canvas.getImageData(0, 0, kSide, kSide);
    CHECK(pixelsOf(still, kBodies[0]) >= 200);
    CHECK_EQ(pixelsOf(still, kBodies[1]), 0);
    CHECK_EQ(pixelsOf(still, kBodies[2]), 0);
}

namespace {

/// The mob gallery's numbers: a 60-unit plate less its inset, and the body
/// it would draw before any fitting -- the gallery's own galleryMobDiameter.
constexpr double kPlateBox = 52.0;
// Get the gallery body.
// Time O(T), space O(S) (including galleryMobDiameter() and shipped()).
double galleryBody(std::uint16_t type) {
    return galleryMobDiameter(shipped(), shippedSprites(), type);
}

/// Where a mob's gallery picture paints, in units from the plate's centre,
/// over a few moments of its idle animation. Drawn at 3x, so a pixel is a
/// third of a unit. False when it paints nothing at all.
struct Reach { double left = 0, right = 0, top = 0, bottom = 0; };
// Check the picture reach.
// Time O(T), space O(S) (including shipped() and drawMobPicture()).
bool pictureReach(std::uint16_t type, Reach& out, bool fitted = true) {
    constexpr int kScale = 3;
    constexpr int kView = 160;   // units: room for the worst spill to show
    constexpr int kN = kView * kScale;
    Canvas canvas = Canvas::createVirtual(kN, kN);
    canvas.scale(kScale, kScale);
    const double radius = shipped().mobStats(type, Rarity::Common).radius;
    for (const double t : {0.0, 0.4, 0.9, 1.7}) {
        if (fitted) {
            shippedSprites().drawMobPicture(canvas, type, Rarity::Common, kView * 0.5, kView * 0.5,
                                            kPlateBox, galleryBody(type), t, radius);
        } else {
            // The same tilt the tile draws at, so "fitted" and "unfitted"
            // differ only in the fitting.
            shippedSprites().drawMob(canvas, type, Rarity::Common, kView * 0.5, kView * 0.5,
                                     galleryBody(type), shippedSprites().mobPictureTilt(type), t,
                                     false, radius);
        }
    }
    const std::vector<std::uint8_t> rgba = canvas.getImageData(0, 0, kN, kN);
    int minX = kN, minY = kN, maxX = -1, maxY = -1;
    for (int y = 0; y < kN; ++y) {
        for (int x = 0; x < kN; ++x) {
            if (rgba[(static_cast<std::size_t>(y) * kN + x) * 4 + 3] < 16) continue;
            minX = std::min(minX, x);
            maxX = std::max(maxX, x);
            minY = std::min(minY, y);
            maxY = std::max(maxY, y);
        }
    }
    if (maxX < 0) return false;
    const double c = kView * 0.5;
    out = {c - double(minX) / kScale, double(maxX + 1) / kScale - c, c - double(minY) / kScale,
           double(maxY + 1) / kScale - c};
    return true;
}

} // namespace

// Check that every mob stays inside its gallery plate.
// Time O(items * bytes + T), space O(S) (including shipped() and pictureReach()).
TEST(every_mob_stays_inside_its_gallery_plate) {
    // The gallery sizes a mob by its BODY, and a spider's legs, a bee's sting
    // and a leech segment's tail all reach well past that: half the roster
    // used to paint over the neighbouring plates. The whole picture is held
    // in the box now, whatever the artwork is -- this sweeps every mob, so
    // new art is held to it too.
    for (std::size_t i = 0; i < shipped().mobCount(); ++i) {
        const auto type = static_cast<std::uint16_t>(i);
        Reach reach;
        if (!pictureReach(type, reach)) continue;
        const double worst = std::max({reach.left, reach.right, reach.top, reach.bottom});
        // A unit of slack: the measurement and this check threshold the
        // antialiased edge at slightly different resolutions.
        if (worst > kPlateBox * 0.5 + 1.0) {
            std::printf("    %s reaches %.1f (L%.1f R%.1f T%.1f B%.1f)\n",
                        shipped().mob(type).id.c_str(), worst, reach.left, reach.right, reach.top,
                        reach.bottom);
        }
        CHECK(worst <= kPlateBox * 0.5 + 1.0);
    }
}

// Check that a lopsided gallery picture is centred on what it paints.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_lopsided_gallery_picture_is_centred_on_what_it_paints) {
    // A baby ant's mandibles stick out in front and nothing behind -- off
    // on a diagonal, at the gallery's tilt -- so centred on its body it sat
    // off the plate's middle both ways. It already fits, so it is moved, not
    // shrunk.
    const std::uint16_t ant = shipped().mobIndex("baby_ant");
    Reach before, after;
    CHECK(pictureReach(ant, before, false));
    CHECK(pictureReach(ant, after));
    const double lopsided = galleryBody(ant) * 0.1;
    CHECK(std::abs(before.right - before.left) > lopsided);
    CHECK(std::abs(before.top - before.bottom) > lopsided);
    CHECK(std::abs(after.right - after.left) <= 1.0);
    CHECK(std::abs(after.top - after.bottom) <= 1.0);
    CHECK(std::abs((after.right + after.left) - (before.right + before.left)) <= 1.0);
    CHECK(std::abs((after.top + after.bottom) - (before.top + before.bottom)) <= 1.0);
}

// Check that the gallery draws a mob the size gardns gallery does.
// Time O(T), space O(S) (including tempDir() and loadFixtureContent()).
TEST(the_gallery_draws_a_mob_the_size_gardns_gallery_does) {
    // A PAINTED mob is gardn's drawing and drawn as gardn's GalleryMob draws
    // it, in the same 60-unit tile and turned 135 degrees. One gardn has paints
    // exactly as far as gardn's picture of it does, whatever this game's
    // radius -- the spider's is 37.4 units, measured. Any other is its world
    // picture at gardn's half size: a body as many units across as its
    // radius, the radius capped at 30, the art at its visual_scale. The wasp
    // is drawn at the scale gardn draws its hornet.
    //
    // A mob drawn from an SVG document is not gardn's: upright, 1.15x its
    // body across, capped at 48. Except the digger, which is gardn's flower.
    ContentRegistry content;
    std::string error;
    const std::string dir = testsupport::tempDir("flix_gallery_mob_size");
    CHECK(test::loadFixtureContent(content, dir, R"({
        "spider": {"name":"Spider","health":1,"damage":1,"size":3,"image":"$spider"},
        "small": {"name":"Small","health":1,"damage":1,"size":0.5,"image":"$ant_baby"},
        "huge": {"name":"Huge","health":1,"damage":1,"size":20,"image":"$ant_baby"},
        "scaled": {"name":"Scaled","health":1,"damage":1,"size":0.5,"visual_scale":0.5,
                   "image":"$ant_baby"},
        "hornet": {"name":"Hornet","health":1,"damage":1,"size":1.3,"image":"$hornet"},
        "wasp": {"name":"Wasp","health":1,"damage":1,"size":2,"image":"$wasp"},
        "drawn": {"name":"Drawn","health":1,"damage":1,"size":0.5,
                  "image":"<svg viewBox=\"0 0 2 2\"><rect width=\"2\" height=\"2\" fill=\"#fff\"/></svg>"},
        "big_drawn": {"name":"Big Drawn","health":1,"damage":1,"size":20,
                  "image":"<svg viewBox=\"0 0 2 2\"><rect width=\"2\" height=\"2\" fill=\"#fff\"/></svg>"},
        "digger": {"name":"Digger","health":1,"damage":1,"size":1,
                  "image":"<svg viewBox=\"0 0 2 2\"><rect width=\"2\" height=\"2\" fill=\"#fff\"/></svg>"}
    })",
                                   R"({
        "basic": {"name":"Basic","damage":5,"health":5,"size":1,"cooldown":1000,"count":1}
    })",
                                   error));
    SpriteCache sprites;
    sprites.build(content, dir);
    // Look up the index.
    // Callback time O(bytes), space O(bytes).
    const auto index = [&](const char* id) { return content.mobIndex(id); };
    // Get the drawn.
    // Callback time O(T), space O(S) (including galleryMobDiameter()).
    const auto drawn = [&](const char* id) {
        return galleryMobDiameter(content, sprites, index(id));
    };
    // Get the radius.
    // Callback time O(bytes), space O(bytes).
    const auto radius = [&](const char* id) {
        return content.mobStats(index(id), Rarity::Common).radius;
    };

    // The spider, painted: its span is gardn's, give or take a pixel at 3x.
    {
        constexpr int kScale = 3;
        constexpr int kN = 80 * kScale;
        Canvas canvas = Canvas::createVirtual(kN, kN);
        canvas.scale(kScale, kScale);
        sprites.drawMobPicture(canvas, index("spider"), Rarity::Common, 40.0, 40.0, 52.0,
                               drawn("spider"), 0.0, radius("spider"));
        const std::vector<std::uint8_t> rgba = canvas.getImageData(0, 0, kN, kN);
        int minX = kN, maxX = -1, minY = kN, maxY = -1;
        for (int y = 0; y < kN; ++y) {
            for (int x = 0; x < kN; ++x) {
                if (rgba[(static_cast<std::size_t>(y) * kN + x) * 4 + 3] < 16) continue;
                minX = std::min(minX, x);
                maxX = std::max(maxX, x);
                minY = std::min(minY, y);
                maxY = std::max(maxY, y);
            }
        }
        CHECK(maxX >= 0);
        const double span = std::max(maxX + 1 - minX, maxY + 1 - minY) / double(kScale);
        CHECK(std::abs(span - 37.4) <= 1.0);
    }

    CHECK(radius("small") < 30.0);
    CHECK(std::abs(drawn("small") - radius("small")) < 1e-9);
    CHECK(radius("huge") > 30.0);
    CHECK(std::abs(drawn("huge") - 30.0) < 1e-9);
    CHECK(std::abs(drawn("scaled") - radius("scaled") * 0.5) < 1e-9);
    CHECK(std::abs(radius("wasp") - radius("hornet")) > 1.0);
    CHECK(std::abs(drawn("wasp") - drawn("hornet")) < 1e-9);
    CHECK(std::abs(sprites.mobPictureTilt(index("small")) - kMobPictureTilt) < 1e-12);

    CHECK(std::abs(drawn("drawn") - radius("drawn") * 2.0 * 1.15) < 1e-9);
    CHECK(std::abs(drawn("big_drawn") - 48.0) < 1e-9);
    CHECK(sprites.mobPictureTilt(index("drawn")) == 0.0);
    CHECK(std::abs(drawn("digger") - 30.0) < 1e-9);
}

// Check that a gallery picture that already fits keeps its size.
// Time O(T), space O(S) (including mobIndex() and shipped()).
TEST(a_gallery_picture_that_already_fits_keeps_its_size) {
    // Fitting only ever shrinks: a mob drawn small because it IS small -- the
    // grid's one size cue -- is not blown up to fill its plate.
    const std::uint16_t bubble = shipped().mobIndex("bubble");
    Reach before, after;
    CHECK(pictureReach(bubble, before, false));
    CHECK(pictureReach(bubble, after));
    CHECK(std::abs((after.left + after.right) - (before.left + before.right)) <= 0.7);
    CHECK(std::abs((after.top + after.bottom) - (before.top + before.bottom)) <= 0.7);
}

// Check that a moon is one picture magnified to its radius.
// Time O(n^2), space O(bytes).
TEST(a_moon_is_one_picture_magnified_to_its_radius) {
    // The moon petal grows 30 units a tier, and its craters grow with it: the
    // same ten, scaled, never more of them at one size. So a 300-unit moon
    // drawn a tenth of the size is the 30-unit one, pixel for pixel give or
    // take the antialiasing.
    CHECK(mobArtFor("$moon") == MobArt::Moon);
    MobArtAttributes attr;
    attr.baseColor = 0x878787u;
    // Look up the moon.
    // Callback time O(n^2), space O(bytes).
    const auto moonAt = [&](double radius, float shrink) {
        Canvas canvas = Canvas::createVirtual(kSide, kSide);
        canvas.clear(Color{kBackground, kBackground, kBackground});
        canvas.translate(kSide * 0.5f, kSide * 0.5f);
        canvas.scale(shrink, shrink);
        MobArtAttributes at = attr;
        at.radius = radius;
        paintMobArt(canvas, MobArt::Moon, at);
        return canvas.getImageData(0, 0, kSide, kSide);
    };
    const std::vector<std::uint8_t> common = moonAt(30.0, 1.0f);
    const std::vector<std::uint8_t> apex = moonAt(300.0, 0.1f);

    // It paints, and paints craters: some pixels are neither the body's grey
    // nor the background.
    int body = 0, crater = 0;
    for (std::size_t i = 0; i + 3 < common.size(); i += 4) {
        if (common[i] == 0x87 && common[i + 1] == 0x87 && common[i + 2] == 0x87) ++body;
        if (common[i] == 0x99 && common[i + 1] == 0x99 && common[i + 2] == 0x99) ++crater;
    }
    CHECK(body > 500);
    CHECK(crater > 50);
    // The disc is ~2900 pixels; the two may differ only along edges.
    CHECK(differingPixels(common, apex) < 60);
}

// Check that a dice picture rests on five and a world dice rolls.
// Time O(n^2), space O(items + bytes) (amortized).
TEST(a_dice_picture_rests_on_five_and_a_world_dice_rolls) {
    // florr's dice: a picture always shows its icon face (five pips) and holds
    // still; a dice in the world re-rolls every 700 ms, so over a few seconds
    // it shows more than one face, and two dice with different ids do not
    // show the same sequence.
    CHECK(mobArtFor("$dice") == MobArt::Dice);
    // Look up the dice.
    // Callback time O(n^2), space O(bytes).
    const auto diceAt = [](double clockMs, std::uint32_t seed, bool inWorld) {
        Canvas canvas = Canvas::createVirtual(kSide, kSide);
        canvas.clear(Color{kBackground, kBackground, kBackground});
        canvas.translate(kSide * 0.5f, kSide * 0.5f);
        MobArtAttributes at;
        at.radius = 30.0;
        at.clockMs = clockMs;
        at.seed = seed;
        at.inWorld = inWorld;
        paintMobArt(canvas, MobArt::Dice, at);
        return canvas.getImageData(0, 0, kSide, kSide);
    };
    // Get the pip pixels.
    // Callback time O(items), space O(1).
    const auto pipPixels = [](const std::vector<std::uint8_t>& rgba) {
        int pips = 0;
        for (std::size_t i = 0; i + 3 < rgba.size(); i += 4)
            if (rgba[i] == 0x77 && rgba[i + 1] == 0x77 && rgba[i + 2] == 0x77) ++pips;
        return pips;
    };

    const std::vector<std::uint8_t> icon = diceAt(0.0, 0, false);
    CHECK(differingPixels(icon, diceAt(12345.0, 7, false)) == 0);
    int white = 0;
    for (std::size_t i = 0; i + 3 < icon.size(); i += 4)
        if (icon[i] == 0xFF && icon[i + 1] == 0xFF && icon[i + 2] == 0xFF) ++white;
    CHECK(white > 500);
    const int five = pipPixels(icon);
    CHECK(five > 0);

    // Late in each window the tumble has settled; count distinct pip areas.
    std::vector<int> seenA, seenB;
    for (int w = 0; w < 12; ++w) {
        const double t = w * 700.0 + 650.0;
        seenA.push_back(pipPixels(diceAt(t, 1, true)));
        seenB.push_back(pipPixels(diceAt(t, 2, true)));
    }
    std::vector<int> distinct = seenA;
    std::sort(distinct.begin(), distinct.end());
    distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
    CHECK(distinct.size() >= 3);
    CHECK(seenA != seenB);
}

// Check that a bean picture holds still and a world bean turns.
// Time O(n^2), space O(bytes).
TEST(a_bean_picture_holds_still_and_a_world_bean_turns) {
    // florr's bean: beige body, dark hilum, pale spot, shaded outline. Its
    // picture never moves; in the world it spins slowly from a per-petal start.
    CHECK(mobArtFor("$bean") == MobArt::Bean);
    // Look up the bean.
    // Callback time O(n^2), space O(bytes).
    const auto beanAt = [](double clockMs, std::uint32_t seed, bool inWorld) {
        Canvas canvas = Canvas::createVirtual(kSide, kSide);
        canvas.clear(Color{kBackground, kBackground, kBackground});
        canvas.translate(kSide * 0.5f, kSide * 0.5f);
        MobArtAttributes at;
        at.radius = 30.0;
        at.clockMs = clockMs;
        at.seed = seed;
        at.inWorld = inWorld;
        paintMobArt(canvas, MobArt::Bean, at);
        return canvas.getImageData(0, 0, kSide, kSide);
    };
    // Count the matches.
    // Callback time O(items), space O(1).
    const auto count = [](const std::vector<std::uint8_t>& rgba, std::uint32_t rgb) {
        int n = 0;
        for (std::size_t i = 0; i + 3 < rgba.size(); i += 4)
            if (rgba[i] == ((rgb >> 16) & 0xFF) && rgba[i + 1] == ((rgb >> 8) & 0xFF) &&
                rgba[i + 2] == (rgb & 0xFF))
                ++n;
        return n;
    };
    const std::vector<std::uint8_t> icon = beanAt(0.0, 0, false);
    CHECK(differingPixels(icon, beanAt(9999.0, 5, false)) == 0);
    CHECK(count(icon, 0xF5D9B5u) > 200);
    CHECK(count(icon, 0x675633u) > 20);
    CHECK(count(icon, 0xFFF0E3u) > 20);
    // The body outnumbers the hilum: the discs are cut to the bean.
    CHECK(count(icon, 0xF5D9B5u) > 2 * count(icon, 0x675633u));
    CHECK(differingPixels(beanAt(0.0, 3, true), beanAt(2000.0, 3, true)) > 50);
    CHECK(differingPixels(beanAt(0.0, 3, true), beanAt(0.0, 4, true)) > 50);
}

// Check that a ring mobs face and petals are the ones its config names.
// Time O(T), space O(S) (including fontsReady() and loadFixtureContent()).
TEST(a_ring_mobs_face_and_petals_are_the_ones_its_config_names) {
    // Through WorldRenderer, on a fixture of the test's own: a face named by the
    // ring, drawn by the painter a player's flower is drawn by, and its petals
    // going round outside it.
    CHECK(testsupport::fontsReady());
    ContentRegistry content;
    std::string error;
    CHECK(test::loadFixtureContent(content, testsupport::tempDir("flix_ring_face"), R"({
        "gold":   {"name":"Gold","health":10,"damage":1,"size":1,"speed":0.2,"hideRotation":true,
                   "petal_ring":{"petalType":"stick","count":5,"face":true}},
        "purple": {"name":"Purple","health":10,"damage":1,"size":1,"speed":0.2,"hideRotation":true,
                   "petal_ring":{"petalType":"stick","count":5,"face":true,
                                 "faceColor":"#9b4de0","squareEyes":false}}
    })",
                                   R"({
        "stick": {"name":"Stick","damage":0,"size":1,"cooldown":1000,"count":1,
                  "image":"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"32\" height=\"32\" viewBox=\"0 0 32 32\"><rect width=\"32\" height=\"32\" fill=\"#00ff00\"/></svg>"}
    })",
                                   error));
    SpriteCache sprites;
    sprites.build(content, testsupport::dataDir());

    constexpr int kSize = 400;
    constexpr double kRadius = 50.0;
    const Vec2 at{1000.0, 1000.0};
    // Art space is radius 25 about the middle of the frame, doubled here.
    // Get the pixel.
    // Callback time O(1), space O(1).
    const auto pixel = [&](const std::vector<std::uint8_t>& rgba, double artX, double artY) {
        const int x = kSize / 2 + static_cast<int>(artX * kRadius / 25.0);
        const int y = kSize / 2 + static_cast<int>(artY * kRadius / 25.0);
        const std::size_t i = (static_cast<std::size_t>(y) * kSize + x) * 4;
        return (static_cast<std::uint32_t>(rgba[i]) << 16) |
               (static_cast<std::uint32_t>(rgba[i + 1]) << 8) | rgba[i + 2];
    };
    // Render the selected item.
    // Callback time O(bytes + T), space O(bytes + S).
    const auto draw = [&](const char* id) {
        RemoteEntity mob;
        mob.netId = 7;
        mob.kind = net::EntityKind::Mob;
        mob.typeIndex = content.mobIndex(id);
        mob.rarity = Rarity::Common;
        mob.position = mob.targetPosition = at;
        mob.needsSnap = false;
        mob.radius = kRadius;
        WorldView view;
        view.setRealm(Realm::Overworld);
        view.seedForTest(mob);
        WorldRenderer renderer;
        renderer.setContent(&content);
        renderer.setSprites(&sprites);
        renderer.update(0.030);
        Canvas canvas = Canvas::createVirtual(kSize, kSize);
        renderer.draw(canvas, view, testsupport::frameCamera(kSize, at), at, 0.0);
        return canvas.getImageData(0, 0, kSize, kSize);
    };

    // Below the mouth is body, and above the middle of the left eye's own column
    // is where a square eye reaches and a round one does not.
    const std::vector<std::uint8_t> gold = draw("gold");
    CHECK_EQ(pixel(gold, -16.0, 8.0), 0xFFE763u);
    CHECK_EQ(pixel(gold, -9.5, -10.5), 0x000000u);
    const std::vector<std::uint8_t> purple = draw("purple");
    CHECK_EQ(pixel(purple, -16.0, 8.0), 0x9B4DE0u);
    CHECK_EQ(pixel(purple, -9.5, -10.5), 0x9B4DE0u);

    // All five petals, and none of them on the flower.
    int petals = 0;
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * kSize + x) * 4;
            if (purple[i] > 8 || purple[i + 1] < 247 || purple[i + 2] > 8) continue;
            ++petals;
            const double dx = x - kSize / 2 + 0.5;
            const double dy = y - kSize / 2 + 0.5;
            CHECK(std::sqrt(dx * dx + dy * dy) > kRadius);
        }
    }
    CHECK(petals > 500);
}
