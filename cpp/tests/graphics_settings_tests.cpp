// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "test.h"

#include "client/console_log.h"
#include "client/render/sprites.h"
#include "client/render/world_renderer.h"
#include "client/world_view.h"
#include "render_rig.h"
#include "shared/net/protocol.h"

#include <string>
#include <vector>

using namespace flix;

// The Graphics tab's switches that reach the world renderer and the console:
// each one has to change what is drawn, not only what the checkbox shows.

namespace {

constexpr int kFrameSize = 160;
constexpr Vec2 kAt{1000.0, 1000.0};
constexpr std::uint32_t kMobNetId = 77;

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

// Look up the mob at the given position.
// Time O(bytes + T), space O(bytes + S) (including mobIndex() and shippedContent()).
RemoteEntity mobAt(const char* id, Vec2 at) {
    RemoteEntity mob;
    mob.netId = kMobNetId;
    mob.kind = net::EntityKind::Mob;
    mob.typeIndex = testsupport::shippedContent().mobIndex(id);
    mob.position = mob.targetPosition = at;
    mob.needsSnap = false;
    mob.radius = 30.0;
    return mob;
}

// Use the shipped art.
// Time O(T), space O(S) (including shippedContent() and shippedSprites()).
void useShippedArt(WorldRenderer& renderer) {
    renderer.setContent(&testsupport::shippedContent());
    renderer.setSprites(&shippedSprites());
}

// Get the corresponding animation frame.
// Time O(T), space O(S) (including draw()).
std::vector<std::uint8_t> frameOf(WorldRenderer& renderer, const WorldView& view,
                                  double timeSeconds) {
    Canvas canvas = Canvas::createVirtual(kFrameSize, kFrameSize);
    renderer.draw(canvas, view, testsupport::frameCamera(kFrameSize, kAt), kAt, timeSeconds);
    return canvas.getImageData(0, 0, kFrameSize, kFrameSize);
}

/// The frame just after a ladybug the renderer had drawn is killed, with the
/// death animation on or off.
/// Get the frame after kill.
/// Time O(T), space O(S) (including useShippedArt() and setRealm()).
std::vector<std::uint8_t> frameAfterKill(bool animation) {
    WorldRenderer renderer;
    useShippedArt(renderer);
    renderer.options.mobDeathAnimation = animation;
    WorldView alive;
    alive.setRealm(Realm::Overworld);
    alive.seedForTest(mobAt("ladybug", kAt));
    frameOf(renderer, alive, 0.0);

    WorldView gone;
    gone.setRealm(Realm::Overworld);
    ViewEvent killed;
    killed.kind = net::EventKind::Killed;
    killed.netId = kMobNetId;
    killed.position = kAt;
    gone.events().push_back(killed);
    renderer.ingestEvents(gone);
    renderer.update(0.02);
    return frameOf(renderer, gone, 0.02);
}

} // namespace

// Check that a killed mob balloons out only with the death animation on.
// Time O(T), space O(S) (including useShippedArt() and setRealm()).
TEST(a_killed_mob_balloons_out_only_with_the_death_animation_on) {
    WorldRenderer empty;
    useShippedArt(empty);
    WorldView nothing;
    nothing.setRealm(Realm::Overworld);
    const std::vector<std::uint8_t> blank = frameOf(empty, nothing, 0.02);

    CHECK(testsupport::differingPixels(blank, frameAfterKill(true)) > 0);
    // Off: gone on the tick it died, as the snapshot already has it.
    CHECK_EQ(testsupport::differingPixels(blank, frameAfterKill(false)), 0);
}

// Check that mob animation FPS holds a pose for the length of its frame.
// Time O(T), space O(S) (including differingPixels()).
TEST(mob_animation_fps_holds_a_pose_for_the_length_of_its_frame) {
    // A sandstorm spins on its own clock, which moves on by however far the
    // frame clock did since it was last drawn. Three frames of one renderer:
    // first sight at 1.0 s, then 1.15 s, then 1.25 s.
    // Get the frames.
    // Callback time O(T), space O(S) (including useShippedArt() and setRealm()).
    const auto frames = [](double fps) {
        WorldRenderer renderer;
        useShippedArt(renderer);
        renderer.options.mobAnimationFps = fps;
        WorldView view;
        view.setRealm(Realm::Overworld);
        view.seedForTest(mobAt("sandstorm", kAt));
        std::vector<std::vector<std::uint8_t>> out;
        for (const double t : {1.0, 1.15, 1.25}) out.push_back(frameOf(renderer, view, t));
        return out;
    };
    const auto uncapped = frames(WorldRenderer::kMobAnimationUncapped);
    // Every frame: 0.15 s later is another pose.
    CHECK(testsupport::differingPixels(uncapped[0], uncapped[1]) > 0);

    // At 5 fps, 1.0 s and 1.15 s are both inside the 1.0 - 1.2 s frame, so
    // the pose holds; 1.25 s is the next frame and it moves on.
    const auto stepped = frames(5.0);
    CHECK_EQ(testsupport::differingPixels(stepped[0], stepped[1]), 0);
    CHECK(testsupport::differingPixels(stepped[1], stepped[2]) > 0);
}

// Check that a logged line reaches the on screen console.
// Time O(bytes + lines), space O(bytes).
TEST(a_logged_line_reaches_the_on_screen_console) {
    clientLog(LogLevel::Warning, "[test] console line %d", 42);
    const std::vector<ConsoleLine> lines = consoleLines();
    CHECK(!lines.empty());
    if (lines.empty()) return;
    CHECK_EQ(lines.back().text, std::string("[test] console line 42"));
    CHECK(lines.back().level == LogLevel::Warning);

    // Only the newest kMaxConsoleLines are kept.
    for (std::size_t i = 0; i < kMaxConsoleLines + 5; ++i) {
        clientLog(LogLevel::Info, "[test] filler %zu", i);
    }
    const std::vector<ConsoleLine> kept = consoleLines();
    CHECK_EQ(kept.size(), kMaxConsoleLines);
    CHECK_EQ(kept.back().text, "[test] filler " + std::to_string(kMaxConsoleLines + 4));
}
