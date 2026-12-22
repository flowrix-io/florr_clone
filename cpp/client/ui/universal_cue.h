#pragma once
// Universal captions reuse the normal HUD face and palette. The crossed
// fingers are paths, so the cue never depends on an installed emoji font.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

#include "client/ui/draw.h"
#include "client/ui/text.h"

namespace flix::ui {

// Format the universal cue text.
// Time O(1), space O(1).
inline const char* universalCueText(std::uint8_t phase) {
    switch (phase) {
        case 0:
            return "The Universal got bored...";
        case 3:
            return "Domain Expansion";
        default:
            return "";
    }
}

// Render the crossed fingers.
// Time O(1), space O(1).
inline void drawCrossedFingers(Canvas& canvas, double x, double y, double size) {
    canvas.save();
    canvas.translate(static_cast<float>(x), static_cast<float>(y));
    canvas.scale(static_cast<float>(size / 48.0), static_cast<float>(size / 48.0));
    canvas.setLineCap("round");
    canvas.setLineJoin("round");
    // Build the finger.
    // Callback time O(1), space O(1).
    const auto finger = [&](float x0, float y0, float x1, float y1, float width) {
        canvas.beginPath();
        canvas.moveTo(x0, y0);
        canvas.lineTo(x1, y1);
        setStroke(canvas, kInk);
        canvas.setLineWidth(width + 3.5f);
        canvas.stroke();
        setStroke(canvas, kWarning);
        canvas.setLineWidth(width);
        canvas.stroke();
    };
    // Back finger, palm, then the finger that visibly crosses over it.
    finger(-4, 5, 7, -19, 8);
    canvas.beginPath();
    canvas.roundRect(-12, 1, 26, 23, 8);
    setStroke(canvas, kInk);
    canvas.setLineWidth(3.5f);
    canvas.stroke();
    setFill(canvas, kWarning);
    canvas.fill();
    finger(5, 5, -7, -21, 8);
    finger(9, 9, 8, 14, 5);
    finger(2, 11, 1, 17, 5);
    finger(-10, 11, -4, 15, 6);
    canvas.restore();
}

/// A single gentle pulse and fade, with no full-screen flash or new backdrop.
/// Render the universal cue.
/// Time O(bytes + pixels), space O(bytes + pixels).
inline void drawUniversalCue(Canvas& canvas, std::uint8_t phase, double age, double clearOf = 0.0) {
    const std::string line = universalCueText(phase);
    constexpr double duration = 4.8;
    if (line.empty() || age < 0 || age >= duration) return;
    const double in = std::clamp(age / 0.45, 0.0, 1.0);
    const double alpha = in * in * (3.0 - 2.0 * in) * std::clamp((duration - age) / 0.9, 0.0, 1.0);
    const double pulse = 1.0 + 0.045 * std::sin(std::min(age / 0.8, 1.0) * 3.141592653589793);
    TextStyle style;
    style.size = 30.0 * pulse;
    // The exact sentence stays intact on narrow screens by scaling the same
    // font, rather than being clipped outside the canvas.
    const double width = measure(line, style.size);
    if (width > canvas.width() - 40.0 && width > 0)
        style.size *= std::max(0.1, (canvas.width() - 40.0) / width);
    style.fill = kPaper;
    style.align = Align::Centre;
    style.baseline = Baseline::Middle;
    const double x = canvas.width() * 0.5;
    const double y = std::min(canvas.height() * 0.55,
                              std::max(canvas.height() * 0.24, clearOf + (phase == 3 ? 94.0 : 42.0)));
    canvas.save();
    canvas.setGlobalAlpha(static_cast<float>(alpha));
    if (phase == 3) drawCrossedFingers(canvas, x, y - 58.0, 58.0 * pulse);
    text(canvas, line, x, y, style);
    canvas.restore();
}

} // namespace flix::ui
