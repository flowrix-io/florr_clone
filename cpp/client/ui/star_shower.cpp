// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/ui/star_shower.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "client/ui/draw.h"

namespace flix::ui {

namespace {

constexpr std::size_t kStars = 20;
constexpr std::uint32_t kGold = 0xFFD700u;

} // namespace

// Spawn the test entity.
// Time O(items), space O(1) (amortized).
void StarShower::spawn(double viewWidth) {
    if (stars_.size() >= kStars) return;
    const std::size_t room = kStars - stars_.size();
    for (std::size_t i = 0; i < room; ++i) {
        Star star;
        star.at = {rng_.unit() * viewWidth, -20.0 - rng_.unit() * 50.0};
        star.vy = rng_.range(2.0, 5.0);
        star.rotation = rng_.angle();
        star.spin = (rng_.unit() - 0.5) * 0.1;
        star.size = rng_.range(8.0, 20.0);
        star.alpha = rng_.range(0.8, 1.0);
        // Two independent rolls in the reference, so a star can begin part-way
        // through its own fade.
        star.life = rng_.range(2.0, 3.0);
        star.maxLife = rng_.range(2.0, 3.0);
        stars_.push_back(star);
    }
}

// Render the star shower.
// Time O(items), space O(items) (amortized).
void StarShower::draw(Canvas& canvas, double dt, double viewHeight) {
    // The reference integrates per FRAME at 60fps -- `y += vy`, `lifetime -=
    // 16` -- so its speeds are converted here rather than reused raw, or the
    // shower runs at whatever rate this client happens to hit.
    const double frames = dt * 60.0;
    std::vector<Star> alive;
    alive.reserve(stars_.size());
    for (Star star : stars_) {
        star.at.y += star.vy * frames;
        star.rotation += star.spin * frames;
        star.life -= dt;
        const double progress = star.maxLife > 0 ? star.life / star.maxLife : 0.0;
        if (star.at.y > viewHeight + 50.0 || progress <= 0.0) continue;

        canvas.save();
        canvas.setGlobalAlpha(static_cast<float>(star.alpha * progress));
        canvas.translate(static_cast<float>(star.at.x), static_cast<float>(star.at.y));
        canvas.rotate(static_cast<float>(star.rotation));
        setFill(canvas, kGold);
        setStroke(canvas, kPaper);
        canvas.setLineWidth(1.0f);
        canvas.beginPath();
        const double outer = star.size * 0.5;
        for (int i = 0; i < 10; ++i) {
            const double angle = i * kPi / 5.0 - kPi * 0.5;
            const double radius = (i % 2 == 0) ? outer : outer * 0.4;
            const auto px = static_cast<float>(std::cos(angle) * radius);
            const auto py = static_cast<float>(std::sin(angle) * radius);
            if (i == 0)
                canvas.moveTo(px, py);
            else
                canvas.lineTo(px, py);
        }
        canvas.closePath();
        canvas.fill();
        canvas.stroke();
        canvas.restore();
        alive.push_back(star);
    }
    stars_ = std::move(alive);
}

} // namespace flix::ui
