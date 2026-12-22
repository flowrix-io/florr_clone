// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/render/skin_render.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "client/ui/draw.h"
#include "shared/core/types.h"

namespace flix {

// Get the skin hex color.
// Time O(bytes), space O(1).
std::uint32_t skinHexColor(const std::string& text, std::uint32_t fallback) {
    if (!isSkinHexColor(text)) return fallback;
    return static_cast<std::uint32_t>(std::strtoul(text.c_str() + 1, nullptr, 16));
}

namespace {

/// The shape's extent in its own drawing space -- after the translate and the
/// rotation, as the path below is built -- which is what a gradient spans.
/// Get the shape bounds.
/// Time O(points), space O(1).
void shapeBounds(const SkinShape& s, double& x0, double& y0, double& x1, double& y1) {
    // Take the next entry.
    // Callback time O(1), space O(1).
    const auto take = [&](double x, double y) {
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
    };
    x0 = y0 = 1e9;
    x1 = y1 = -1e9;
    switch (s.t) {
        case SkinShapeType::Circle: {
            const double r = s.r != 0 ? s.r : 1.0;
            take(-r, -r);
            take(r, r);
            break;
        }
        case SkinShapeType::Ellipse:
        case SkinShapeType::Rect: {
            const double rx = s.rx != 0 ? s.rx : 1.0, ry = s.ry != 0 ? s.ry : 1.0;
            take(-rx, -ry);
            take(rx, ry);
            break;
        }
        case SkinShapeType::Line:
            take(0, 0);
            take(s.x2 - s.x, s.y2 - s.y);
            break;
        case SkinShapeType::Curve:
            // The control points bound a cubic, so their box holds it.
            take(0, 0);
            take(s.x2 - s.x, s.y2 - s.y);
            take(s.cx1 - s.x, s.cy1 - s.y);
            take(s.cx2 - s.x, s.cy2 - s.y);
            break;
        case SkinShapeType::Polygon:
            for (std::size_t j = 0; j + 1 < s.points.size(); j += 2)
                take(s.points[j], s.points[j + 1]);
            break;
    }
    if (x0 > x1) {
        x0 = y0 = -1;
        x1 = y1 = 1;
    }
}

/// `fill` into `fill2` across the shape: along `gangle` for Linear, out from
/// the middle for Radial.
/// Get the shape gradient.
/// Time O(points), space O(1).
CanvasGradient shapeGradient(Canvas& canvas, const SkinShape& s) {
    double x0, y0, x1, y1;
    shapeBounds(s, x0, y0, x1, y1);
    const double cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
    const double hw = (x1 - x0) / 2, hh = (y1 - y0) / 2;
    CanvasGradient g;
    if (s.grad == SkinGradient::Radial) {
        g = canvas.createRadialGradient(static_cast<float>(cx), static_cast<float>(cy), 0.0f,
                                        static_cast<float>(cx), static_cast<float>(cy),
                                        static_cast<float>(std::max(0.5, std::hypot(hw, hh))));
    } else {
        const double a = s.gangle * kPi / 180.0;
        const double dx = std::cos(a), dy = std::sin(a);
        // Far enough along the direction to reach the box's corners.
        const double reach = std::max(0.5, std::abs(dx) * hw + std::abs(dy) * hh);
        g = canvas.createLinearGradient(
            static_cast<float>(cx - dx * reach), static_cast<float>(cy - dy * reach),
            static_cast<float>(cx + dx * reach), static_cast<float>(cy + dy * reach));
    }
    g.addColorStop(0.0f, s.fill);
    g.addColorStop(1.0f, s.fill2);
    return g;
}

} // namespace

// Render the skin shapes.
// Time O(shapes * points + shapes * bytes), space O(1).
void renderSkinShapes(Canvas& canvas, const std::vector<SkinShape>& shapes, double radius) {
    const double scale = radius / 25.0;
    const float tau = static_cast<float>(kPi * 2.0);
    canvas.save();
    canvas.scale(static_cast<float>(scale), static_cast<float>(scale));
    canvas.beginPath();
    canvas.arc(0.0f, 0.0f, 100.0f, 0.0f, tau);
    canvas.clip();
    for (const SkinShape& s : shapes) {
        canvas.save();
        canvas.translate(static_cast<float>(s.x), static_cast<float>(s.y));
        if (s.rot != 0) canvas.rotate(static_cast<float>(s.rot * kPi / 180.0));
        canvas.beginPath();
        switch (s.t) {
            case SkinShapeType::Circle:
                canvas.arc(0.0f, 0.0f, static_cast<float>(s.r != 0 ? s.r : 1.0), 0.0f, tau);
                break;
            case SkinShapeType::Ellipse:
                canvas.ellipse(0.0f, 0.0f, static_cast<float>(s.rx != 0 ? s.rx : 1.0),
                               static_cast<float>(s.ry != 0 ? s.ry : 1.0), 0.0f, 0.0f, tau);
                break;
            case SkinShapeType::Rect: {
                const double rx = s.rx != 0 ? s.rx : 1.0;
                const double ry = s.ry != 0 ? s.ry : 1.0;
                canvas.rect(static_cast<float>(-rx), static_cast<float>(-ry),
                            static_cast<float>(rx * 2), static_cast<float>(ry * 2));
                break;
            }
            case SkinShapeType::Line:
                // The endpoint is absolute local space; translate() already
                // moved the origin onto (x, y).
                canvas.moveTo(0.0f, 0.0f);
                canvas.lineTo(static_cast<float>(s.x2 - s.x), static_cast<float>(s.y2 - s.y));
                break;
            case SkinShapeType::Curve:
                // Endpoint and both control points are absolute local space
                // too. A fill closes the path implicitly, chord from end back
                // to start, which is what turns a curve into a blob.
                canvas.moveTo(0.0f, 0.0f);
                canvas.bezierCurveTo(static_cast<float>(s.cx1 - s.x), static_cast<float>(s.cy1 - s.y),
                                     static_cast<float>(s.cx2 - s.x), static_cast<float>(s.cy2 - s.y),
                                     static_cast<float>(s.x2 - s.x), static_cast<float>(s.y2 - s.y));
                break;
            case SkinShapeType::Polygon:
                if (s.points.size() >= 6) {
                    canvas.moveTo(static_cast<float>(s.points[0]), static_cast<float>(s.points[1]));
                    for (std::size_t j = 2; j + 1 < s.points.size(); j += 2) {
                        canvas.lineTo(static_cast<float>(s.points[j]),
                                      static_cast<float>(s.points[j + 1]));
                    }
                    canvas.closePath();
                }
                break;
        }
        if (!s.fill.empty() && s.t != SkinShapeType::Line) {
            if (s.grad != SkinGradient::None && isSkinHexColor(s.fill) && isSkinHexColor(s.fill2)) {
                canvas.setFillStyle(shapeGradient(canvas, s));
            } else {
                ui::setFill(canvas, skinHexColor(s.fill, ui::kInk));
            }
            canvas.fill();
        }
        if (!s.stroke.empty() && s.sw > 0) {
            ui::setStroke(canvas, skinHexColor(s.stroke, ui::kInk));
            canvas.setLineWidth(static_cast<float>(s.sw));
            canvas.setLineJoin("round");
            canvas.setLineCap("round");
            canvas.stroke();
        }
        canvas.restore();
    }
    canvas.restore();
}

} // namespace flix
