// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "test.h"

#include "canvas.h"
#include "client/render/sprites.h"
#include "client/render/world_renderer.h"
#include "client/ui/universal_cue.h"
#include "client/world_view.h"
#include "fixture_content.h"
#include "render_rig.h"
#include "test_data.h"
#include "shared/game/universal_phase.h"
#include "server/universal_helpers.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

using namespace flix;

namespace {
constexpr int kSize = 600;
constexpr Vec2 kAt{1000, 1000};
constexpr double kRadius = 220;

// Save the visual.
// Time O(bytes), space O(bytes).
void saveVisual(Canvas& canvas, const std::string& name) {
    if (const char* dir = std::getenv("FLIX_UNIVERSAL_VISUAL_DIR"))
        canvas.savePPM(std::string(dir) + "/" + name + ".ppm");
}

// Get the echo frame.
// Time O(items + bytes + T), space O(bytes + S) (amortized).
std::vector<std::uint8_t> echoFrame(double age, bool realmChanged = false,
                                   bool fillCombatPool = false) {
    WorldView view;
    WorldRenderer renderer;
    renderer.setContent(&testsupport::shippedContent());
    if (age >= 0) {
        if (fillCombatPool) {
            for (int i = 0; i < 400; ++i) {
                ViewEvent hit;
                hit.kind = net::EventKind::Damage;
                hit.amount = 1;
                // Keep these visible to the number pipeline even though
                // their eventual pixels are offscreen: this fills its pool.
                hit.flag = net::DamageByViewer;
                hit.position = {50000, 50000};
                hit.netId = static_cast<std::uint32_t>(100 + i);
                view.events().push_back(hit);
            }
        }
        ViewEvent event;
        event.kind = net::EventKind::UniversalPhase;
        event.flag = 3;
        event.position = kAt;
        event.radius = kRadius;
        view.events().push_back(event);
        renderer.ingestEvents(view);
        if (realmChanged) {
            view.setRealm(Realm::Maze);
            renderer.ingestEvents(view);
            view.setRealm(Realm::Overworld);
            renderer.ingestEvents(view);
        }
        for (double t = 0; t < age; t += 1.0 / 60.0) renderer.update(1.0 / 60.0);
    }
    Canvas canvas = Canvas::createVirtual(kSize, kSize);
    renderer.draw(canvas, view, testsupport::frameCamera(kSize, kAt), kAt, 0);
    if (age > 0 && age < 1 && !realmChanged && !fillCombatPool)
        saveVisual(canvas, "universal-wave-" + std::to_string(static_cast<int>(age * 1000)));
    return canvas.getImageData(0, 0, kSize, kSize);
}

// Get the farthest difference.
// Time O(1), space O(1).
double farthestDifference(const std::vector<std::uint8_t>& a,
                          const std::vector<std::uint8_t>& b) {
    double farthest = 0;
    for (int y = 0; y < kSize; ++y) for (int x = 0; x < kSize; ++x) {
        const std::size_t at = (static_cast<std::size_t>(y) * kSize + x) * 4;
        if (std::max({std::abs(a[at] - b[at]), std::abs(a[at + 1] - b[at + 1]),
                      std::abs(a[at + 2] - b[at + 2])}) >= 20)
            farthest = std::max(farthest, std::hypot(x - kSize * 0.5, y - kSize * 0.5));
    }
    return farthest;
}

// Get the spin content.
// Time O(T), space O(S).
const ContentRegistry& spinContent() {
    // Load the shared content registry.
    // Callback time O(bytes + T), space O(bytes + S) (including loadFixtureContent() and tempDir()).
    static const ContentRegistry registry = [] {
        ContentRegistry r;
        std::string error;
        const bool ok = test::loadFixtureContent(r, testsupport::tempDir("flix_universal_visual"),
            R"JSON({
              "shooter":{"name":"Shooter","health":100,"damage":10,"size":1,"speed":0.2,"range":300,"cooldown":1000,"color":"#FF0000","ai_type":"hostile","hideRotation":true,
                "image":"<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'><path d='M15 15H85V40H45V85H15Z' fill='#ed8940'/></svg>",
                "projectile":{"count":1,"distance":300,"petalType":"bullet","petalRarity":"common","speed":100}},
              "walker":{"name":"Walker","health":100,"damage":10,"size":1,"speed":0.2,"range":300,"cooldown":1000,"color":"#FF0000","ai_type":"hostile","hideRotation":true,
                "image":"<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'><path d='M15 15H85V40H45V85H15Z' fill='#ed8940'/></svg>"}
            })JSON",
            R"JSON({"bullet":{"name":"Bullet","damage":1,"health":1,"size":1,"cooldown":1000,"count":1,"color":"#FFFFFF"}})JSON", error);
        if (!ok) ::testing::reportFailure(__FILE__, __LINE__, "universal visual fixture: " + error);
        return r;
    }();
    return registry;
}

// Get the spin frame.
// Time O(bytes + T), space O(bytes + S).
std::vector<std::uint8_t> spinFrame(const char* type, std::uint8_t phase, double angle,
                                   net::EntityKind kind = net::EntityKind::Mob) {
    const auto& content = spinContent();
    static SpriteCache sprites;
    static const bool built = sprites.build(content, testsupport::dataDir());
    CHECK(built);
    WorldView view;
    RemoteEntity entity;
    entity.netId = 1;
    entity.kind = kind;
    entity.typeIndex = content.mobIndex(type);
    entity.rarity = Rarity::Universal;
    entity.radius = 60;
    entity.position = entity.targetPosition = kAt;
    entity.angle = entity.targetAngle = angle;
    entity.universalPhase = phase;
    view.seedForTest(entity);
    WorldRenderer renderer;
    renderer.setContent(&content);
    renderer.setSprites(&sprites);
    renderer.options.names = false;
    renderer.options.healthBars = false;
    renderer.ingestEvents(view);
    renderer.update(0.4);
    Canvas canvas = Canvas::createVirtual(kSize, kSize);
    renderer.draw(canvas, view, testsupport::frameCamera(kSize, kAt), kAt, 0);
    return canvas.getImageData(0, 0, kSize, kSize);
}
} // namespace

// Check that universal echo expands then fades and survives a full combat effect pool.
// Time O(T), space O(S) (including echoFrame() and differingPixels()).
TEST(universal_echo_expands_then_fades_and_survives_a_full_combat_effect_pool) {
    const auto bare = echoFrame(-1);
    const auto early = echoFrame(0.15);
    const auto late = echoFrame(0.65);
    CHECK(testsupport::differingPixels(bare, early, 20) > 100);
    CHECK(farthestDifference(bare, late) > farthestDifference(bare, early) + 60);
    CHECK(farthestDifference(bare, late) < kRadius + 12);
    CHECK_EQ(testsupport::differingPixels(bare, echoFrame(1.7)), 0);
    CHECK_EQ(testsupport::differingPixels(late, echoFrame(0.65, false, true)), 0);
    CHECK_EQ(testsupport::differingPixels(bare, echoFrame(0.3, true)), 0);
}

// Check that universal phases preserve species hidden rotation.
// Time O(T), space O(S) (including spinFrame() and differingPixels()).
TEST(universal_phases_preserve_species_hidden_rotation) {
    const auto ordinary = spinFrame("shooter", 0, 0);
    CHECK_EQ(testsupport::differingPixels(ordinary, spinFrame("shooter", 0, 1.57)), 0);
    CHECK_EQ(testsupport::differingPixels(ordinary, spinFrame("shooter", 1, 1.57)), 0);
    for (std::uint8_t phase : {2, 3, 4})
        CHECK_EQ(testsupport::differingPixels(spinFrame("shooter", phase, 0), spinFrame("shooter", phase, 1.57)), 0);
    CHECK_EQ(testsupport::differingPixels(spinFrame("walker", 2, 0),
                                         spinFrame("walker", 2, 1.57)), 0);
    CHECK_EQ(testsupport::differingPixels(spinFrame("shooter", 0, 0, net::EntityKind::Npc),
                    spinFrame("shooter", 3, 1.57, net::EntityKind::Npc)), 0);
}

// Check that universal late phase three visibility does not replay a wave.
// Time O(T), space O(S) (including differingPixels() and spinFrame()).
TEST(universal_late_phase_three_visibility_does_not_replay_a_wave) {
    // The same full-health, non-shooting body at phase 1 and at phase 3 draws
    // identically without an entry event, including after effects update.
    CHECK_EQ(testsupport::differingPixels(spinFrame("walker", 1, 0),
                                         spinFrame("walker", 3, 0)), 0);
}

// Check that universal captions use exact words fade and draw the crossed fingers without a new
// font.
// Time O(bytes + T), space O(bytes + S).
TEST(universal_captions_use_exact_words_fade_and_draw_the_crossed_fingers_without_a_new_font) {
    CHECK(testsupport::fontsReady());
    CHECK_EQ(std::string(ui::universalCueText(4)), "");
    CHECK_EQ(std::string(ui::universalCueText(0)), "The Universal got bored...");
    CHECK_EQ(std::string(ui::universalCueText(2)), "");
    Canvas bare = Canvas::createVirtual(1000, 600);
    const auto empty = bare.getImageData(0, 0, 1000, 600);
    Canvas phaseFour = Canvas::createVirtual(1000, 600);
    ui::drawUniversalCue(phaseFour, 4, 0.8, 80);
    CHECK_EQ(testsupport::differingPixels(empty, phaseFour.getImageData(0, 0, 1000, 600)), 0);
    for (const std::uint8_t phase : {std::uint8_t(0), std::uint8_t(3)}) {
        Canvas canvas = Canvas::createVirtual(1000, 600);
        ui::drawUniversalCue(canvas, phase, 0.8, 80);
        CHECK(testsupport::differingPixels(empty, canvas.getImageData(0, 0, 1000, 600)) > 500);
        saveVisual(canvas, "universal-cue-phase-" + std::to_string(phase));
        Canvas expired = Canvas::createVirtual(1000, 600);
        ui::drawUniversalCue(expired, phase, 4.9, 80);
        CHECK_EQ(testsupport::differingPixels(empty, expired.getImageData(0, 0, 1000, 600)), 0);
    }
    Canvas gesture = Canvas::createVirtual(100, 100);
    const auto noGesture = gesture.getImageData(0, 0, 100, 100);
    ui::drawCrossedFingers(gesture, 50, 50, 70);
    CHECK(testsupport::differingPixels(noGesture, gesture.getImageData(0, 0, 100, 100)) > 700);
    saveVisual(gesture, "universal-crossed-fingers");
}

// Check that universal echo is cleared on same realm rejoin even at a higher server tick.
// Time O(T), space O(S) (including shippedContent() and ingestEvents()).
TEST(universal_echo_is_cleared_on_same_realm_rejoin_even_at_a_higher_server_tick) {
    WorldView view;
    // Build the snapshot.
    // Callback time O(T), space O(S) (including applySnapshot()).
    const auto snapshot = [&](std::uint32_t tick) {
        ByteWriter bytes;
        bytes.u32(tick);
        bytes.f64(tick * 1000.0);
        bytes.position(kAt);
        bytes.u8(0);  // no self fields
        bytes.u8(0);  // no slot reports
        bytes.u16(0); // spawns
        bytes.u16(0); // updates
        bytes.u16(0); // removals
        bytes.u16(0); // events
        bytes.u16(0); // Universal visual-state list
        ByteReader reader(bytes.data(), bytes.size());
        CHECK(view.applySnapshot(reader));
    };
    snapshot(10);
    WorldRenderer renderer;
    renderer.setContent(&testsupport::shippedContent());
    ViewEvent event;
    event.kind = net::EventKind::UniversalPhase;
    event.flag = 3;
    event.position = kAt;
    event.radius = kRadius;
    view.events().push_back(event);
    renderer.ingestEvents(view);
    renderer.update(0.4);
    // No renderer frame runs while the game sits on the title screen. The
    // first frame after rejoin therefore sees 20, not the intermediate zero.
    const auto before = view.epoch();
    view.clear();
    CHECK(view.epoch() != before);
    snapshot(20);
    renderer.ingestEvents(view);
    Canvas canvas = Canvas::createVirtual(kSize, kSize);
    renderer.draw(canvas, view, testsupport::frameCamera(kSize, kAt), kAt, 0);
    CHECK_EQ(testsupport::differingPixels(echoFrame(-1),
              canvas.getImageData(0, 0, kSize, kSize)), 0);
}



namespace {
// Get the laser frame.
// Time O(bytes + T), space O(bytes + S).
std::vector<std::uint8_t> laserFrame(std::uint8_t phase, double age, const char* species = "shooter") {
    const auto& content = spinContent();
    WorldView view;
    RemoteEntity boss;
    boss.netId = 1;
    boss.kind = net::EntityKind::Mob;
    boss.typeIndex = content.mobIndex(species);
    boss.rarity = Rarity::Universal;
    boss.universalPhase = phase;
    boss.position = boss.targetPosition = kAt;
    boss.radius = 40;
    view.seedForTest(boss);
    // Renderer animation time deliberately differs from network playback time.
    view.interpolate(age + view.interpolationDelayMillis, 0);
    WorldRenderer renderer;
    renderer.setContent(&content);
    renderer.options.names = false;
    renderer.options.healthBars = false;
    Canvas canvas = Canvas::createVirtual(kSize, kSize);
    renderer.draw(canvas, view, testsupport::frameCamera(kSize, kAt), kAt, 123456.0);
    if (phase >= 3 && std::string(species) == "shooter")
        saveVisual(canvas, "universal-lasers-" + std::to_string(phase) + "-" + std::to_string(int(age)));
    return canvas.getImageData(0, 0, kSize, kSize);
}
}

// Check that universal encounters never render rotating lasers.
// Time O(T), space O(S) (including differingPixels() and laserFrame()).
TEST(universal_encounters_never_render_rotating_lasers) {
    for(std::uint8_t phase:{1,2,3,4})
        CHECK_EQ(testsupport::differingPixels(laserFrame(1,7000),laserFrame(phase,7000)),0);
}

// Check that universal ring petals render above overlapping giant mob art.
// Time O(T), space O(S) (including spinContent() and build()).
TEST(universal_ring_petals_render_above_overlapping_giant_mob_art) {
    const auto& content=spinContent();
    SpriteCache sprites;CHECK(sprites.build(content,testsupport::dataDir()));
    // Render the next frame.
    // Callback time O(T), space O(S) (including mobIndex() and petalIndex()).
    const auto frame=[&](bool ring,Rarity rarity){
        WorldView view;
        RemoteEntity boss;
        boss.netId=1;boss.kind=net::EntityKind::Mob;boss.typeIndex=content.mobIndex("walker");
        boss.rarity=Rarity::Universal;boss.radius=200;
        boss.position=boss.targetPosition=kAt;view.seedForTest(boss);
        if(ring){
            RemoteEntity petal;petal.netId=2;petal.kind=net::EntityKind::Petal;
            petal.typeIndex=content.petalIndex("bullet");petal.rarity=rarity;petal.radius=15;
            petal.spawnFlags=net::SpawnRingPetal;
            petal.position=petal.targetPosition=kAt+Vec2{-70,-70};view.seedForTest(petal);
        }
        WorldRenderer renderer;renderer.setContent(&content);renderer.setSprites(&sprites);
        renderer.options.names=false;renderer.options.healthBars=false;
        renderer.ingestEvents(view);renderer.update(.4);
        Canvas canvas=Canvas::createVirtual(kSize,kSize);
        renderer.draw(canvas,view,testsupport::frameCamera(kSize,kAt),kAt,0);
        if(ring&&rarity==Rarity::Universal)saveVisual(canvas,"universal-ring-foreground");
        return canvas.getImageData(0,0,kSize,kSize);
    };
    const auto bare=frame(false,Rarity::Universal);
    CHECK(testsupport::differingPixels(bare,frame(true,Rarity::Universal))>300);
    CHECK_EQ(testsupport::differingPixels(bare,frame(true,Rarity::Apex)),0);
}

TEST(universal_queen_crown_is_visible_only_on_the_universal_queen) {
    const auto& registry = testsupport::shippedContent();
    SpriteCache sprites; CHECK(sprites.build(registry, testsupport::dataDir()));
    const auto frame = [&](const char* species, Rarity rarity, double angle) {
        WorldView view;
        RemoteEntity queen;
        queen.netId = 1; queen.kind = net::EntityKind::Mob;
        queen.typeIndex = registry.mobIndex(species); queen.rarity = rarity;
        queen.radius = 150; queen.position = queen.targetPosition = kAt;
        queen.angle = queen.targetAngle = angle;
        view.seedForTest(queen);
        WorldRenderer renderer; renderer.setContent(&registry); renderer.setSprites(&sprites);
        renderer.options.names = false; renderer.options.healthBars = false;
        renderer.ingestEvents(view); renderer.update(.4);
        Canvas canvas = Canvas::createVirtual(kSize, kSize);
        renderer.draw(canvas, view, testsupport::frameCamera(kSize, kAt), kAt, 0);
        if (rarity == Rarity::Universal && std::string(species) == "queen_ant")
            saveVisual(canvas, angle == 0 ? "universal-queen-crown" : "universal-queen-crown-turned");
        const auto pixels = canvas.getImageData(0, 0, kSize, kSize);
        int gold = 0;
        for (std::size_t i = 0; i + 3 < pixels.size(); i += 4)
            if (pixels[i] > 210 && pixels[i+1] > 150 && pixels[i+1] < 235 && pixels[i+2] < 100)
                ++gold;
        return gold;
    };
    CHECK(frame("queen_ant", Rarity::Universal, 0) > 400);
    CHECK(frame("queen_ant", Rarity::Universal, kPi / 2) > 400);
    CHECK_EQ(frame("queen_ant", Rarity::Apex, 0), 0);
    CHECK_EQ(frame("soldier_ant", Rarity::Universal, 0), 0);
}
