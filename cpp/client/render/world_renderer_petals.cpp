// Petals in the world -- a flower's ring, its shots, loose petals -- with the
// ALT rarity glow, and the drops lying on the ground.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/render/world_renderer_internal.h"
#include "client/ease.h"

#include <cmath>
#include <cstdint>

#include "client/render/art_cache.h"
#include "client/ui/draw.h"
#include "client/ui/item_tile.h"
#include "shared/game/config.h"

namespace flix {

using namespace world_render;

namespace {

/// Loot breathes where it lies: the reference scales it by 1 +- 3% off a sine
/// on the frame clock in milliseconds, i.e. 10 rad/s, and shares one phase
/// across every drop rather than giving each its own.
constexpr double kDropPulseRate = ui::kDropPulseRate;
constexpr double kDropPulseAmount = ui::kDropPulseAmount;

/// The ALT rarity glow: how far it reaches past the petal's own artwork (the
/// browser build's 16-unit blur pad), and its one alpha. It is florr's way of
/// drawing a glow -- the firefly's is a single flat ellipse in its body colour
/// at 0.298 (76/255) -- rather than a ramp of nested discs, which cost a
/// dozen fills a petal every frame and made holding ALT crawl.
constexpr double kPetalGlowPad = 16.0;
constexpr double kPetalGlowAlpha = 76.0 / 255.0;

} // namespace

// Render the petal glow.
// Time O(1), space O(1).
void WorldRenderer::drawPetalGlow(Canvas& canvas, double radius, std::uint32_t rgb, int bands) const {
    if (radius <= 1.0) return;
    // The browser build bakes a three-stop radial gradient: 0.6 at the centre,
    // 0.25 at 40%, 0 at the rim.
    // Calculate the opacity of the radial glow.
    // Callback time O(1), space O(1).
    fillRadialRamp(canvas, radius, rgb, bands, [radius](double r) {
        const double knee = radius * 0.4;
        if (r <= knee) return 0.6 + (0.25 - 0.6) * (r / knee);
        return 0.25 * (1.0 - (r - knee) / (radius - knee));
    });
}

// Render the petal sprite.
// Time O(n^2), space O(bytes).
void WorldRenderer::drawPetalSprite(Canvas& canvas, const RemoteEntity& entity, const Camera& camera,
                                    Vec2 at, double timeSeconds) const {
    const PetalConfig* config = content_ ? &content_->petal(entity.typeIndex) : nullptr;
    // Three entries in petals.json are pure modifiers with no artwork at all.
    if (config && config->hidden) return;

    const double zoom = camera.zoom();
    const Vec2 screen = camera.worldToScreen(at);
    // The drawn petal is 12 units per size unit, times the petal's own
    // `visual_scale`. entity.radius is the 20-unit gameplay reach, and
    // noPhysics petals carry no body at all, so neither is usable as a drawing
    // size -- and visual_scale must never reach either of them.
    const double artSize = (config ? config->size : 1.0) * petalArtScale(config);
    // A seat on a MOB's ring is sized from the radius the server replicated
    // for it -- a bigger mob carries bigger seeds, and the same number is what
    // the seed collides at. Twice the radius times `visual_scale` is the same
    // formula a projectile of the same petal is drawn by, and for a flower's
    // own petal (whose radius IS the nominal 10 per size unit) it would come
    // out at exactly kPetalArtSize * size * visual_scale -- but it is left
    // keyed on the flag rather than applied to everything, because the three
    // `noPhysics` petals carry no body and would be sized from a default.
    // A loose petal is sized the same way, for the same reason: its body grows
    // with its tier (30 a step, to 300 at apex) and `size` does not.
    const double diameter = entity.isRingPetal() || entity.isLoosePetal()
                                ? 2.0 * entity.radius * petalArtScale(config) * zoom
                                : kPetalArtSize * artSize * zoom;
    if (diameter <= 0.5) return;
    // Far out (an antennae's view) a petal under two and a half units is a
    // speck nobody can read, and a zoomed-out crowd of mobs carries hundreds
    // of them; it is skipped.
    if (camera.loadoutZoom <= 0.35 && diameter < 2.5) return;

    // The sprite's own spin is the ring's shared phase and nothing else, so
    // every instance of one petal type on a flower points the same way rather
    // than fanning outward like spokes. entity.angle is where the INSTANCE
    // faces -- its ring bearing, or a clump grain's bearing out of its clump --
    // and only an inward-facing clump reads it.
    double rotation = 0;
    if (config && config->faceOutward && !entity.isLoosePetal()) {
        // The artwork's top points away from whatever it orbits: its outward
        // bearing (the ring bearing, as for an inward clump below, read off
        // the smoothed offset on a mob's ring), a quarter turn on so the
        // art's -Y end -- not its +X end -- is the one that leads out.
        const Vec2 out = entity.isRingPetal() ? entity.ownerOffset : Vec2{};
        const double bearing = out.lengthSq() > 0.0 ? out.angle() : entity.angle;
        rotation = bearing + kPi * 0.5;
    } else if (entity.isRingPetal()) {
        // gardn's kFollowRot: turned to its own outward bearing, so whatever
        // the artwork puts at the petal's -X end -- a dandelion's stem --
        // points back into the body it grew on. `ownerOffset` is the smoothed
        // offset from the mob, so this follows the DRAWN body rather than a
        // snapshot-old one, exactly as the anchoring does.
        const Vec2 out = entity.ownerOffset;
        rotation = out.lengthSq() > 0.0 ? out.angle() : entity.angle;
    } else if (entity.isLoosePetal()) {
        // Lying on the ground, not turning with any ring: held at the angle
        // the server put it down at.
        rotation = entity.angle;
    } else if (config && config->hasFixedDirection) {
        rotation = config->fixedDirection;
    } else if (config && config->projectile.speed > 0.0 && config->projectile.distance > 0.0) {
        // A petal that is fired -- a carrot, a missile, a pea -- points down
        // the bearing it will leave along rather than spinning, so the ring
        // shows where the volley will go. That bearing is the instance's
        // facing, which the server fires from, and it is drawn the way the
        // shot itself is drawn in flight (turned to its heading), so the
        // petal leaves the ring already pointing the way it flies.
        rotation = entity.angle;
    } else if (config && config->clumpFacesInward &&
               content_->petalStats(entity.typeIndex, entity.rarity).count > 1) {
        // A grain faces out of its clump's centre, so half a turn on points
        // the artwork's +X tip -- a stinger's point -- back into the middle.
        // Gated on the count: a lone petal's facing is its ring bearing, and
        // turning that round would aim it at the flower.
        rotation = entity.angle + kPi;
    } else if (config && petalAimsNeedle(*config)) {
        // A compass does not spin with the ring: the server aims it (and
        // spins it, when there is nothing to find), and its needle -- the
        // artwork's +X end -- is the whole point of it.
        rotation = entity.angle;
    } else {
        const double speed = (config && config->speed > 0) ? config->speed : 1.0;
        rotation = std::fmod(timeSeconds * kPetalSpinRate * speed, kTau) + kPi * 0.5;
    }

    canvas.save();
    canvas.translate(static_cast<float>(screen.x), static_cast<float>(screen.y));
    if (config && config->emissive) {
        // Unrotated, exactly as the browser build draws it: the glow is round,
        // and spinning it would only cost time.
        const double lightRadius =
            (config->lightRadius > 0 ? config->lightRadius : kPetalArtSize * artSize * 3.0) * zoom;
        const std::uint32_t glow = !config->lightColor.empty()
                                       ? static_cast<std::uint32_t>(config->lightColorRgba >> 8)
                                       : static_cast<std::uint32_t>(config->colorRgba >> 8);
        drawPetalGlow(canvas, lightRadius, glow);
    }
    if (options.rarityGlow) {
        // ALT held: every petal wears its tier, as one flat disc under it.
        ui::setFill(canvas, rarityColor(entity.rarity), kPetalGlowAlpha);
        canvas.fillCircle(0, 0, static_cast<float>(diameter * 0.5 + kPetalGlowPad * zoom));
    }
    // From here it is the petal itself, which flashes when it is struck; the
    // two glows above are light, not petal.
    const ScopedColorTint flash(canvas, hitTint(entity.netId));
    // Just reloaded: florr's pop, overshooting its size and settling, faded in.
    if (entity.pop < 1.0) {
        const float s = static_cast<float>(std::max(0.0, easeOutBack(entity.pop)));
        canvas.scale(s, s);
        canvas.setGlobalAlpha(static_cast<float>(canvas.globalAlpha() * entity.pop));
    }
    canvas.rotate(static_cast<float>(rotation));
    // Both axes: a petal that declares an X offset is drawn off it in the
    // browser build too, and dropping one of the two silently moves it.
    if (config && (config->visualOffsetX != 0 || config->visualOffsetY != 0)) {
        canvas.translate(static_cast<float>(config->visualOffsetX * zoom),
                         static_cast<float>(config->visualOffsetY * zoom));
    }
    if (sprites_) {
        // The sprite cache falls back to a disc in the petal's own colour when
        // its artwork failed to compile, which is the useful fallback here.
        MobMotion motion;
        motion.clockMs = timeSeconds * 1000.0;
        motion.seed = entity.netId;
        sprites_->drawPetal(canvas, entity.typeIndex, entity.rarity, 0, 0, diameter, 0, timeSeconds,
                            &motion);
    } else {
        ui::disc(canvas, {0, 0}, diameter * 0.5,
                 config ? static_cast<std::uint32_t>(config->colorRgba >> 8) : 0xFFFFFFu, ui::kInk,
                 zoom);
    }
    canvas.restore();
}

// Render the drop.
// Time O(T), space O(S) (including drawItemTile()).
void WorldRenderer::drawDrop(Canvas& canvas, const Camera& camera, Vec2 at, std::uint16_t typeIndex,
                             Rarity rarity, double rotation, double scale, double alpha,
                             double timeSeconds) const {
    // The pulse rides on top of whatever the animations asked for, so a drop
    // flying to its taker or spinning out keeps breathing as it goes.
    scale *= 1.0 + std::sin(timeSeconds * kDropPulseRate) * kDropPulseAmount;
    const double zoom = camera.zoom();
    if (scale <= 0.0 || alpha <= 0.0 || kDropBackdropSide * zoom * scale <= 1.0) return;
    if (!sprites_) return;
    const Vec2 screen = camera.worldToScreen(at);

    // A drop is one item tile, the same object the loadout bar and the
    // inventory draw, laid on the ground with its shadow under it. The camera
    // is folded into the transform rather than multiplied into each number:
    // the tile is written in its own 60-unit cell and only lines up when the
    // whole cell is scaled at once.
    const double cell = kDropBackdropSide * zoom * scale;
    canvas.save();
    canvas.translate(static_cast<float>(screen.x), static_cast<float>(screen.y));
    if (rotation != 0) canvas.rotate(static_cast<float>(rotation));

    // The tile on the ground never changes -- the petal does not animate and
    // the name is fixed -- so it is baked once per petal, tier and size and
    // blitted through the tilt, the pulse and the fade. Drawn straight, every
    // drop on screen rebuilt its plate, its petal artwork and its outlined
    // name every frame, which is what a field of loot was spending the frame
    // on. Off the web, or for an animated petal, it is drawn the long way.
    if (!sprites_->petalAnimated(typeIndex)) {
        static const char kDropOwner = 0;
        // The shadow reaches past the plate (68 of its 60 units).
        const double box = cell * 1.16;
        const std::uint64_t variant =
            static_cast<std::uint64_t>(typeIndex) * 1000003u + static_cast<std::uint64_t>(rarity);
        if (alpha < 1.0) canvas.setGlobalAlpha(static_cast<float>(alpha));
        const bool baked = drawCachedSprite(
            // Render the artwork into the cache.
            // Callback time O(T), space O(S) (including drawItemTile()).
            canvas, &kDropOwner, variant, -box * 0.5, -box * 0.5, box, box, [&](Canvas& bitmap) {
                ui::ItemTile still;
                still.petalIndex = typeIndex;
                still.rarity = rarity;
                still.shadow = true;
                still.timeSeconds = 0.0;
                still.tooltip = false;
                ui::drawItemTile(bitmap, *sprites_,
                                 {(box - cell) * 0.5, (box - cell) * 0.5, cell, cell}, still);
            });
        if (baked) {
            canvas.restore();
            return;
        }
        if (alpha < 1.0) canvas.setGlobalAlpha(1.0f);
    }

    ui::ItemTile tile;
    tile.petalIndex = typeIndex;
    tile.rarity = rarity;
    tile.shadow = true;
    tile.alpha = alpha;
    // Frame zero, not the frame clock: a drop's petal does not animate on the
    // ground, and the name rides with the plate so a spinning despawn spins
    // its label too.
    tile.timeSeconds = 0.0;
    // A drop in the world is walked over, not read: the HUD's tooltips are
    // for the petals the panels and the bar hold.
    tile.tooltip = false;
    ui::drawItemTile(canvas, *sprites_, {-cell * 0.5, -cell * 0.5, cell, cell}, tile);

    canvas.restore();
}

// Render the running sacrifice.
// Time O(T), space O(S) (including drawItemTile()).
void WorldRenderer::drawSacrificeRunner(Canvas& canvas, const Camera& camera, Vec2 at,
                                        const DyingDrop& runner, double scale, double alpha) const {
    /// A little bigger than a drop lying about, so it is easy to pick out.
    constexpr double kRunnerSize = 1.35;
    /// The ground one full stride of both legs covers.
    constexpr double kStride = 210.0;
    constexpr std::uint32_t kStick = 0x1A1012u;
    // Everything below is in the item tile's own units.
    const double zoom = camera.zoom() * scale * kRunnerSize * kDropBackdropSide / ui::kItemTileDesign;
    if (!sprites_ || zoom <= 0.0 || alpha <= 0.0) return;

    // Convert the number to a canvas coordinate.
    // Callback time O(1), space O(1).
    const auto f = [](double v) { return static_cast<float>(v); };
    const Vec2 screen = camera.worldToScreen(at);
    canvas.save();
    canvas.translate(f(screen.x), f(screen.y));
    canvas.scale(f(zoom), f(zoom));

    // Fade the whole runner during pickup or despawn, so the limbs cannot
    // show through the tile.
    ui::LayerBox box;
    if (alpha < 1.0 && !ui::beginLayer(canvas, runnerLayer_, {-60, -60, 120, 125}, box)) {
        canvas.restore();
        return;
    }
    Canvas& target = alpha < 1.0 ? *runnerLayer_ : canvas;

    const double t = nowSeconds_;
    const double pace = clamp(runner.pace, 0.0, 1.0);
    const double still = 1.0 - pace;
    const double stride = runner.distance / kStride * kTau;
    // Which way it is headed, eased through the middle so a turn is no flip.
    const double side = clamp(std::cos(runner.heading) * 1.6, -1.0, 1.0) * pace;
    const double up = std::sin(runner.heading) * pace;
    const double toes = side >= 0.0 ? 1.0 : -1.0;
    const double bob = -std::fabs(std::cos(stride)) * 5.0 * pace;

    target.save();
    target.setLineCap("round");
    target.setLineJoin("round");

    // Start a stick limb; the caller strokes it.
    // Callback time O(1), space O(1).
    const auto stick = [&](Vec2 root, Vec2 joint, Vec2 end) {
        ui::setStroke(target, kStick);
        target.setLineWidth(3.6f);
        target.beginPath();
        target.moveTo(f(root.x), f(root.y));
        target.lineTo(f(joint.x), f(joint.y));
        target.lineTo(f(end.x), f(end.y));
    };

    for (const double leg : {-1.0, 1.0}) {
        // The two half a stride apart, and the one coming forward off the ground.
        const double phase = stride + (leg > 0.0 ? kPi : 0.0);
        const double reach = std::sin(phase) * 18.0 * pace;
        const double lift = std::max(0.0, std::cos(phase)) * 11.0 * pace;
        const double hip = leg * 11.0;
        const double knock = still * (leg * -2.5 + std::sin(t * 40.0 + leg) * 0.7);
        const Vec2 foot{hip + reach * side, 50.0 - lift + reach * up * 0.35};
        const Vec2 knee{hip + reach * side * 0.45 + toes * (3.0 + lift * 0.5) * pace * std::fabs(side) + knock,
                        38.5 - lift * 0.6 + bob * 0.5};
        stick({hip, 24.0 + bob}, knee, foot);
        target.lineTo(f(foot.x + (pace > 0.3 ? toes * std::max(0.35, std::fabs(side)) : leg) * 6.0), f(foot.y));
        target.stroke();
    }

    // The tile bobs over the legs and leans into the run.
    target.translate(0.0f, f(bob));
    target.rotate(f(side * 0.13));

    for (const double arm : {-1.0, 1.0}) {
        // Thrown up and flapping when it runs, hanging and shaking when not.
        const double wave = std::sin(stride * 2.0 + (arm > 0.0 ? 1.3 : 0.0));
        stick({arm * 25.0, 5.0},
              {arm * ((39.0 + wave * 2.0) * pace + 36.0 * still), (wave * 3.0 + 1.0) * pace + 13.0 * still},
              {arm * ((42.0 + wave * 6.0) * pace + 32.0 * still),
               (wave * 4.0 - 21.0) * pace + (24.0 + std::sin(t * 45.0 + arm) * 0.7) * still});
        target.stroke();
    }

    // The petal itself, as the inventory draws it: Apex plate, icon and name.
    constexpr double tileSide = ui::kItemTileDesign;
    ui::ItemTile tile;
    tile.petalIndex = runner.typeIndex;
    tile.rarity = runner.rarity;
    tile.tooltip = false;
    ui::drawItemTile(target, *sprites_, {-tileSide * 0.5, -tileSide * 0.5, tileSide, tileSide}, tile);

    // A face on the drop: wide eyes with hardly any pupil, looking where it is
    // going, or from side to side while it stands.
    const double faceX = side * 2.0;
    const double faceY = -4.5 + up * 1.2;
    const double glance = still * std::sin(t * 2.2) * 0.9;
    for (const double eye : {-1.0, 1.0}) {
        const double x = faceX + eye * 5.4;
        target.beginPath();
        target.ellipse(f(x), f(faceY), 4.6f, 5.6f, 0.0f, 0.0f, f(kTau));
        ui::setFill(target, 0xFFFFFFu);
        target.fill();
        ui::setStroke(target, kStick);
        target.setLineWidth(1.3f);
        target.stroke();
        ui::setFill(target, kStick);
        target.fillCircle(f(x + side * 1.9 + glance * 1.8), f(faceY + up * 2.2 + 0.3), 1.6f);
    }
    const double mouthY = faceY + 10.0;
    ui::setStroke(target, kStick);
    if (pace > 0.5) {
        // Screaming.
        target.beginPath();
        target.ellipse(f(faceX), f(mouthY), 3.4f, f(2.6 + std::fabs(std::sin(stride)) * 1.1), 0.0f, 0.0f, f(kTau));
        ui::setFill(target, 0x3A0208u);
        target.fill();
        target.stroke();
    } else {
        target.setLineWidth(1.6f);
        target.beginPath();
        target.moveTo(f(faceX - 4.4), f(mouthY + 0.6));
        for (int i = 1; i <= 4; ++i)
            target.lineTo(f(faceX - 4.4 + i * 2.2), f(mouthY + (i % 2 == 1 ? -0.8 : 0.6)));
        target.stroke();
    }

    target.restore();
    if (alpha < 1.0) ui::endLayer(canvas, target, box, canvas.globalAlpha() * alpha);
    canvas.restore();
}

} // namespace flix
