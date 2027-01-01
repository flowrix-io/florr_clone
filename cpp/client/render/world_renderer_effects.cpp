// Effects drawn over the world: floating damage numbers, explosions and their
// debris, petal glints, lightning bolts, and sacrifice rituals.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/render/world_renderer_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <string>

#include "client/ui/draw.h"
#include "client/ui/menu_widgets.h"
#include "shared/ecs/components/effect.h"

namespace flix {

using namespace world_render;

namespace {

constexpr double kNumberArcPeak = 0.45;

constexpr std::uint32_t kLightningColor = 0xFFFFFFu;
/// A glitch lightning's bolts: the green its numbers are painted in.
constexpr std::uint32_t kGlitchLightningColor = ui::kStatGlitch;
constexpr double kLightningWidth = 2.65;

/// A glint never paints solid: it sits over the petal it came off.
constexpr double kSparkleAlpha = 0.6;

/// One petal glint: a disc that shrinks and fades together. Culled to the
/// screen for the reason drawSparkleGrain is; whoever calls this puts
/// globalAlpha back.
/// Render the petal glint.
/// Time O(1), space O(1).
void drawPetalGlint(Canvas& canvas, const Camera& camera, const EffectParticle& p) {
    const double left = p.lifeSeconds / p.maxLifeSeconds;
    if (left <= 0) return;
    const Vec2 at = camera.worldToScreen(p.position);
    const double r = p.size * left * camera.zoom();
    if (at.x + r < 0 || at.y + r < 0 || at.x - r > camera.viewportWidth() ||
        at.y - r > camera.viewportHeight()) {
        return;
    }
    ui::setFill(canvas, p.color);
    canvas.setGlobalAlpha(static_cast<float>(left * kSparkleAlpha));
    canvas.fillCircle(static_cast<float>(at.x), static_cast<float>(at.y), static_cast<float>(r));
}

/// The vertical leg of a number's throw at `t` of its life, in units of the
/// apex: a parabola solved so it passes through 1 at kNumberArcPeak and keeps
/// falling afterwards, which puts the number below its spawn by the time it is
/// invisible.
/// Get the number arc.
/// Time O(1), space O(1).
double numberArc(double t) {
    return 2.0 * t / kNumberArcPeak - t * t / (kNumberArcPeak * kNumberArcPeak);
}

/// Keep ordinary hit numbers whole; large hits use the shared suffix range
/// instead of overflowing llround's signed 64-bit result.
/// Format the damage.
/// Time O(bytes), space O(bytes).
std::string formatDamage(double value) {
    return !std::isfinite(value) || std::fabs(value) >= 1e12 ? ui::abbreviate(value)
                                                             : ui::formatWhole(value);
}

} // namespace

// Render the effects.
// Time O(n^2 + T), space O(bytes + S).
void WorldRenderer::drawEffects(Canvas& canvas, const Camera& camera, double serverMillis) const {
    const double zoom = camera.zoom();
    // Effects are spawned wherever the server says something happened, which
    // is the whole replicated area -- twenty bots fighting off screen produce
    // damage numbers and explosions nobody can see, and a damage number is two
    // of the most expensive calls the browser offers. Same test the entity
    // layer uses, in world units, with the margin each effect's own extent
    // asks for.
    const Rect visible = camera.visibleWorld(0);
    // Respond to the screen event.
    // Callback time O(1), space O(1).
    const auto onScreen = [&visible](Vec2 at, double margin) {
        return at.x + margin >= visible.left() && at.x - margin <= visible.right() &&
               at.y + margin >= visible.top() && at.y - margin <= visible.bottom();
    };

    // The bolts first, UNDER the numbers: a strike into a pile draws an arm to
    // every mob in it, and a white mesh over the damage it just dealt would
    // hide the one part of the effect that carries information.
    drawLightning(canvas, camera);

    // Each lightning loop stays where the wave passed. The newest flashes
    // are brightest, and the last one fades after the wave has stopped.
    for (const auto& ring : jellyfishRings_) {
        const double age = (serverMillis - ring.startedMillis) / (kLightningLifeSeconds * 1000.0);
        if (age < 0 || age >= 1 || !onScreen(ring.origin, ring.radius + kLightningRingJitter)) continue;
        const Vec2 at = camera.worldToScreen(ring.origin);
        canvas.save();
        canvas.translate(static_cast<float>(at.x), static_cast<float>(at.y));
        canvas.scale(static_cast<float>(zoom), static_cast<float>(zoom));
        ui::setStroke(canvas, kLightningColor, 1.0 - age);
        canvas.setLineWidth(2.5f);
        canvas.setLineJoin("miter");
        canvas.setMiterLimit(30.0f);
        canvas.stroke(ring.path);
        canvas.restore();
    }

    // The entry hit is already resolved by the server. Three fading echo
    // rings explain its reach without pretending to be a moving hitbox.
    if (universalEchoRealm_ == realm_)
        for (const UniversalEcho& echo : universalEchoes_) {
            if (!onScreen(echo.position, echo.radius + 12.0)) continue;
            const Vec2 at = camera.worldToScreen(echo.position);
            canvas.save();
            for (int ring = 0; ring < 3; ++ring) {
                const double t = (echo.ageSeconds - ring * 0.13) / 1.15;
                if (t < 0 || t >= 1) continue;
                const double radius = echo.radius * (1.0 - std::pow(1.0 - t, 2.0)) * zoom;
                const double alpha = std::sin(t * kPi) * (1.0 - ring * 0.16) * 0.65;
                canvas.setGlobalAlpha(static_cast<float>(alpha));
                ui::setStroke(canvas, ring == 0 ? ui::kPaper : rarityColor(Rarity::Universal));
                canvas.setLineWidth(static_cast<float>(std::max(1.5, (7.0 - ring) * zoom)));
                canvas.beginPath();
                canvas.arc(static_cast<float>(at.x), static_cast<float>(at.y),
                           static_cast<float>(radius), 0.0f, static_cast<float>(kTau));
                canvas.stroke();
            }
            canvas.restore();
        }

    for (const Effect& e : effects_) {
        const double t = clamp(e.ageSeconds / e.lifeSeconds, 0.0, 1.0);

        switch (e.kind) {
            case Effect::Kind::DamageNumber: {
                // Ballistic: the sideways leg runs at a constant speed, the
                // vertical one along the arc, which is what a thrown thing
                // does and what makes the path a parabola rather than a line.
                const Vec2 world{e.position.x + e.drift.x * t, e.position.y + e.drift.y * numberArc(t)};
                // A damage number is at most a handful of characters centred on
                // `world`; six text sizes of world margin is well past the
                // widest one this ever draws.
                if (!onScreen(world, e.textSize * 6.0)) break;
                const Vec2 screen = camera.worldToScreen(world);
                ui::TextStyle style;
                style.size = e.textSize * zoom;
                style.fill = e.color;
                style.align = ui::Align::Centre;
                style.baseline = ui::Baseline::Alphabetic;
                // Outlined exactly like every other piece of text in the game:
                // the shared ink stroke at kTextStrokeRatio, which `strokeWidth`
                // left at its default asks for. A number painted any other way
                // reads as a different face from the names and labels around it.
                // Linear over the whole life, exactly as the browser build's
                // per-frame alpha decrement works out to.
                canvas.setGlobalAlpha(static_cast<float>(1.0 - t));
                ui::text(canvas, "-" + formatDamage(e.value), screen.x, screen.y, style);
                if (e.element != ElementalDamage::None) {
                    style.size *= 0.62;
                    ui::text(canvas, std::string(elementalLabel(e.element).name), screen.x,
                             screen.y - style.size * 1.65, style);
                }
                canvas.setGlobalAlpha(1.0f);
                break;
            }
            case Effect::Kind::Explosion: {
                // Everything is thrown out to about e.radius; the particles
                // below are tested individually.
                if (!onScreen(e.position, e.radius * 2.0)) break;
                // Puffs swell and fade, sparks shrink and fade. The puffs come
                // first in the list (see ingestEvents), so the sparks are
                // painted over the smoke.
                for (const EffectParticle& p : e.particles) {
                    const double left = p.lifeSeconds / p.maxLifeSeconds;
                    if (left <= 0) continue;
                    const bool puff = p.growth > 0;
                    const double radius =
                        puff ? p.size * (1.0 + p.growth * (1.0 - left)) : p.size * left;
                    if (!onScreen(p.position, radius)) continue;
                    const Vec2 at = camera.worldToScreen(p.position);
                    canvas.setGlobalAlpha(static_cast<float>(puff ? 0.85 * left : left));
                    ui::setFill(canvas, p.color);
                    canvas.fillCircle(static_cast<float>(at.x), static_cast<float>(at.y),
                                      static_cast<float>(radius * zoom));
                }
                canvas.setGlobalAlpha(1.0f);
                break;
            }
            case Effect::Kind::Sparkle: {
                // Particles only: the glint has no body of its own.
                for (const EffectParticle& p : e.particles)
                    drawPetalGlint(canvas, camera, p);
                // The discs fade through globalAlpha, so the layer has to put
                // it back before anything else is painted.
                canvas.setGlobalAlpha(1.0f);
                break;
            }
        }
    }
}

// Render the sacrifice rituals.
// Time O(items + entities), space O(1) (expected, amortized).
void WorldRenderer::drawSacrificeRituals(Canvas& canvas, const EntityMap& entities,
                                         const Camera& camera) const {
    // Forget the rituals that have gone, so one id reused later starts over.
    for (auto it = ritualSeen_.begin(); it != ritualSeen_.end();) {
        const auto live = entities.find(it->first);
        const bool ritual =
            live != entities.end() && live->second.kind == net::EntityKind::Effect &&
            live->second.typeIndex == static_cast<std::uint16_t>(GroundEffectKind::Sacrifice);
        it = ritual ? std::next(it) : ritualSeen_.erase(it);
    }

    const double zoom = camera.zoom();
    const Rect visible = camera.visibleWorld(0);
    const std::uint32_t red = rarityColor(Rarity::Legendary);

    for (const auto& entry : entities) {
        const RemoteEntity& entity = entry.second;
        if (entity.kind != net::EntityKind::Effect ||
            entity.typeIndex != static_cast<std::uint16_t>(GroundEffectKind::Sacrifice)) {
            continue;
        }
        const double seen = ritualSeen_.emplace(entity.netId, nowSeconds_).first->second;
        const double radius = entity.radius;
        if (!(radius > 0.0)) continue;
        if (entity.position.x + radius < visible.left() ||
            entity.position.x - radius > visible.right() ||
            entity.position.y + radius < visible.top() ||
            entity.position.y - radius > visible.bottom()) {
            continue;
        }
        const bool complete = (entity.state & net::StateRitualComplete) != 0;
        const double traced =
            complete ? 1.0 : clamp((nowSeconds_ - seen) * 1000.0 / kSacrificeRitualMillis, 0.0, 1.0);
        // On screen and its mob not out yet: it shakes the screen.
        if (!complete) ritualsTracing_.emplace_back(entity.netId, traced);

        const Vec2 centre = camera.worldToScreen(entity.position);
        const double r = radius * zoom;
        // Turned the way the server rolled it: point 0 lies along the
        // ritual's facing.
        // Find the point at these coordinates.
        // Callback time O(1), space O(1).
        const auto point = [&](double along, double reach) {
            const double angle = entity.angle + along * kTau / 5.0;
            return Vec2{centre.x + std::cos(angle) * reach, centre.y + std::sin(angle) * reach};
        };

        // The grey star: the pentagram's own outline, filled with grey.
        canvas.beginPath();
        for (int i = 0; i < 10; ++i) {
            const Vec2 p = point(i * 0.5, (i % 2 == 0) ? r : r * kSacrificeStarInner);
            if (i == 0)
                canvas.moveTo(static_cast<float>(p.x), static_cast<float>(p.y));
            else
                canvas.lineTo(static_cast<float>(p.x), static_cast<float>(p.y));
        }
        canvas.closePath();
        canvas.desaturate();

        // The pentagram, the size of the mob it brings -- a fifth of the
        // star -- traced point to point, every second point of the pentagon, one edge
        // after another over the ritual.
        const double edges = traced * 5.0;
        if (!(edges > 0.0)) continue;
        canvas.save();
        ui::setStroke(canvas, red);
        const double pr = r / kSacrificeRitualRadiusScale;
        canvas.setLineWidth(static_cast<float>(std::max(2.0, pr * 0.08)));
        canvas.setLineCap("round");
        canvas.setLineJoin("round");
        canvas.beginPath();
        Vec2 from = point(0, pr);
        canvas.moveTo(static_cast<float>(from.x), static_cast<float>(from.y));
        for (int edge = 0; edge < 5 && edge < edges; ++edge) {
            const Vec2 to = point(((edge + 1) * 2) % 5, pr);
            const double part = std::min(1.0, edges - edge);
            const Vec2 end = from + (to - from) * part;
            canvas.lineTo(static_cast<float>(end.x), static_cast<float>(end.y));
            from = to;
        }
        if (edges >= 5.0) canvas.closePath();
        canvas.stroke();
        canvas.restore();
    }
}

// Render the lightning.
// Time O(items * points), space O(1).
void WorldRenderer::drawLightning(Canvas& canvas, const Camera& camera) const {
    if (bolts_.empty()) return;
    const double zoom = camera.zoom();

    canvas.save();
    bool glitch = false;
    ui::setStroke(canvas, kLightningColor);
    canvas.setLineWidth(static_cast<float>(kLightningWidth * zoom));
    // Round on both, or every joint in a hard-angled arm shows as a notch and
    // the arm reads as a chain of separate sticks.
    canvas.setLineCap("round");
    canvas.setLineJoin("round");
    for (const LightningBolt& bolt : bolts_) {
        if (bolt.points.size() < 2) continue;
        // Set only when it changes: one strike's arms share a colour, so a
        // frame of strikes switches at most once per strike.
        if (bolt.glitch != glitch) {
            glitch = bolt.glitch;
            ui::setStroke(canvas, glitch ? kGlitchLightningColor : kLightningColor);
        }
        const double t = clamp(bolt.ageSeconds / kLightningLifeSeconds, 0.0, 1.0);
        canvas.setGlobalAlpha(static_cast<float>(1.0 - t));
        canvas.beginPath();
        // One path per arm, not per run: the runs share a style, so the whole
        // polyline is a single stroke.
        const Vec2 start = camera.worldToScreen(bolt.points.front());
        canvas.moveTo(static_cast<float>(start.x), static_cast<float>(start.y));
        for (std::size_t i = 1; i < bolt.points.size(); ++i) {
            const Vec2 at = camera.worldToScreen(bolt.points[i]);
            canvas.lineTo(static_cast<float>(at.x), static_cast<float>(at.y));
        }
        canvas.stroke();
    }
    canvas.setGlobalAlpha(1.0f);
    canvas.restore();
}

} // namespace flix
