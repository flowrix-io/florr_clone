// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/ui/draw.h"

#include "client/ui/text.h"
#include "client/ui/text_select.h"
#ifdef __EMSCRIPTEN__
#include "client/ui/text_atlas.h"
#else
#include "client/ui/text_cache.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>

namespace flix::ui {

namespace {

// Convert a UI color for the canvas.
// Time O(1), space O(1).
Color toColor(std::uint32_t rgb, double alpha) {
    return Color{
        static_cast<std::uint8_t>((rgb >> 16) & 0xFF),
        static_cast<std::uint8_t>((rgb >> 8) & 0xFF),
        static_cast<std::uint8_t>(rgb & 0xFF),
        static_cast<std::uint8_t>(clamp(alpha, 0.0, 1.0) * 255.0 + 0.5),
    };
}

/// Where the pen starts, given an alignment and the text's measured width.
/// Get the origin x.
/// Time O(1), space O(1).
double originX(double x, double width, Align align) {
    switch (align) {
        case Align::Centre:
            return x - width * 0.5;
        case Align::Right:
            return x - width;
        default:
            return x;
    }
}

/// The baseline for a requested vertical anchor. Canvas names these after the
/// em box; ascent is positive and descent is negative, as the font stores them.
/// Get the baseline y.
/// Time O(1), space O(1).
double baselineY(double y, double size, Baseline baseline) {
    switch (baseline) {
        case Baseline::Top:
            return y + ascent(size);
        case Baseline::Bottom:
            return y + descent(size);
        case Baseline::Alphabetic:
            return y;
        default:
            return y + (ascent(size) + descent(size)) * 0.5;
    }
}

/// The rounded box every gardn-style control is built from: fill the path,
/// then stroke it CENTRED, exactly as `drawGardnButton` does. The stroke sits
/// half outside `r`, which is why nothing here insets first -- a control that
/// shrank to fit its own outline would no longer line up with the browser's.
/// Render the stroked box.
/// Time O(1), space O(1).
void strokedBox(Canvas& canvas, Rect r, double radius, std::uint32_t fill, double fillAlpha,
                std::uint32_t outline, double outlineWidth, double outlineAlpha) {
    if (r.w <= 0 || r.h <= 0) return;
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w),
                     static_cast<float>(r.h),
                     static_cast<float>(std::min(radius, std::min(r.w, r.h) * 0.5)));
    setFill(canvas, fill, fillAlpha);
    canvas.fill();
    if (outlineWidth <= 0) return;
    canvas.save();
    canvas.setLineCap("round");
    canvas.setLineJoin("round");
    canvas.setLineWidth(static_cast<float>(outlineWidth));
    setStroke(canvas, outline, outlineAlpha);
    canvas.stroke();
    canvas.restore();
}

} // namespace

// Set the fill.
// Time O(1), space O(1).
void setFill(Canvas& canvas, std::uint32_t rgb, double alpha) {
    canvas.setFillStyle(toColor(rgb, alpha));
}

// Set the stroke.
// Time O(1), space O(1).
void setStroke(Canvas& canvas, std::uint32_t rgb, double alpha) {
    canvas.setStrokeStyle(toColor(rgb, alpha));
}

// Render a styled run of text.
// Time O(bytes + pixels), space O(bytes + pixels) (including rendered text).
void paintRun(Canvas& canvas, const std::string& s, double penX, double baseline,
              const TextStyle& style, double strokeAlpha, double fillAlpha, bool fillFirst) {
    if (s.empty() || !Fonts::ready()) return;

    const double strokeWidth =
        style.strokeWidth < 0 ? style.size * kTextStrokeRatio : style.strokeWidth;

#ifdef __EMSCRIPTEN__
    // The atlas takes the run when it holds a bake of it; everything else --
    // a miss, a fade, a skewed transform -- goes to the page's text engine,
    // which is what the atlas bakes with.
    if (paintRunFromAtlas(canvas, s, penX, baseline, style, strokeWidth, strokeAlpha, fillAlpha,
                          fillFirst)) {
        return;
    }
    paintRunLive(canvas, s, penX, baseline, style, strokeWidth, strokeAlpha, fillAlpha, fillFirst);
#else
    // The raster cache is the native build's answer to the glyph cache the
    // comment on this function's declaration describes. It takes the run when
    // it can and says so; everything it turns down -- a rotated transform, an
    // extreme size -- goes the long way, which is the same code it bakes with.
    if (paintRunCached(canvas, s, penX, baseline, style, strokeWidth, strokeAlpha, fillAlpha,
                       fillFirst)) {
        return;
    }
    paintRunDirect(canvas, s, penX, baseline, style, strokeWidth, strokeAlpha, fillAlpha, fillFirst);
#endif
}

// Get the text pen.
// Time O(bytes), space O(bytes) (including measurement).
Vec2 textPen(const std::string& s, double x, double y, const TextStyle& style) {
    return {originX(x, measure(s, style.size), style.align), baselineY(y, style.size, style.baseline)};
}

// Render a line of text.
// Time O(bytes + pixels), space O(bytes + pixels) (including rendered text).
void text(Canvas& canvas, const std::string& s, double x, double y, const TextStyle& style) {
    if (s.empty() || !Fonts::ready()) return;
    const Vec2 pen = textPen(s, x, y, style);
    // The one place a run can be recorded from: every label, heading and chat
    // token in the game is painted through here, so the selectable-text layer
    // needs no second copy of the alignment arithmetic to agree with.
    if (capturingText()) {
        TextSelect::instance().record(s, pen.x, pen.y, style.size);
    }
    paintRun(canvas, s, pen.x, pen.y, style);
}

// Render the text at alpha.
// Time O(bytes + pixels), space O(bytes + pixels) (including rendered text).
void textAtAlpha(Canvas& canvas, const std::string& s, double x, double y, const TextStyle& style,
                 double alpha) {
    canvas.setGlobalAlpha(static_cast<float>(alpha));
    text(canvas, s, x, y, style);
    canvas.setGlobalAlpha(1.0f);
}

// Measure the width of the text.
// Time O(bytes), space O(bytes) (including measurement).
double textWidth(Canvas&, const std::string& s, double size) {
    return measure(s, size);
}

// Build the plate.
// Time O(1), space O(1).
void plate(Canvas& canvas, Rect r, std::uint32_t fill, double radius, std::uint32_t outline,
           double outlineWidth, double alpha) {
    if (r.w <= 0 || r.h <= 0) return;
    const double width = outlineWidth < 0 ? outlineFor(std::min(r.w, r.h)) : outlineWidth;
    // Inset by half the stroke so the outline sits inside the requested
    // rectangle; a centred stroke would make every panel silently larger than
    // the layout that positioned it.
    const double inset = width * 0.5;
    const double clampedRadius = std::min(radius, std::min(r.w, r.h) * 0.5);

    canvas.beginPath();
    canvas.roundRect(static_cast<float>(r.x + inset), static_cast<float>(r.y + inset),
                     static_cast<float>(std::max(0.0, r.w - width)),
                     static_cast<float>(std::max(0.0, r.h - width)),
                     static_cast<float>(std::max(0.0, clampedRadius - inset)));
    setFill(canvas, fill, alpha);
    canvas.fill();
    if (width > 0) {
        setStroke(canvas, outline, alpha);
        canvas.setLineWidth(static_cast<float>(width));
        canvas.setLineJoin("round");
        canvas.stroke();
    }
}

// Render a button and check for clicks.
// Time O(bytes + pixels), space O(bytes + pixels) (including rendered text).
void button(Canvas& canvas, Rect r, const std::string& label, bool hovered, bool pressed,
            const ButtonStyle& style) {
    TextCaptureScope off(false);
    // Brightness in HSV, matching the browser build exactly: press 0.9, hover
    // 1.1, outline 0.8. A linear channel scale agrees with these everywhere
    // except a clamped brighten, which is where the two visibly diverge.
    std::uint32_t fill = style.fill;
    if (!style.enabled)
        fill = hsvScale(fill, 0.45);
    else if (pressed)
        fill = hsvScale(fill, 0.9);
    else if (hovered)
        fill = hsvScale(fill, 1.1);

    // The outline is derived from the BASE colour, not the hover/press shade,
    // so a button's edge holds still while its face lights up.
    const std::uint32_t outline = borderOf(style.fill);
    strokedBox(canvas, r, style.radius, fill, 1.0, outline, style.outlineWidth, 1.0);

    TextStyle ts;
    ts.size = style.textSize;
    // Only when the call site asks. `drawGardnButton` has no measuring step at
    // all -- a label wider than its box simply runs out of both ends of it --
    // and shrinking by default made "Computer Lab" render at 11.4px beside a
    // row of 14px siblings, which is visible without a reference to hand.
    if (style.shrinkToFit) {
        const double available = r.w - style.outlineWidth * 2 - 6.0;
        const double measured = measure(label, ts.size);
        if (measured > available && available > 0) {
            ts.size = std::max(8.0, ts.size * available / measured);
        }
    }
    ts.align = Align::Centre;
    ts.baseline = Baseline::Middle;
    ts.fill = style.enabled ? kPaper : shade(kPaper, 0.65);
    text(canvas, label, r.x + r.w * 0.5, r.y + r.h * 0.5, ts);
}

// Draw a filled circle.
// Time O(1), space O(1).
void disc(Canvas& canvas, Vec2 centre, double radius, std::uint32_t fill, std::uint32_t outline,
          double outlineWidth, double alpha) {
    if (radius <= 0) return;
    const double width = outlineWidth < 0 ? outlineFor(radius * 2) : outlineWidth;
    setFill(canvas, fill, alpha);
    canvas.fillCircle(static_cast<float>(centre.x), static_cast<float>(centre.y),
                      static_cast<float>(radius));
    if (width > 0) {
        setStroke(canvas, outline, alpha);
        canvas.setLineWidth(static_cast<float>(width));
        canvas.strokeCircle(static_cast<float>(centre.x), static_cast<float>(centre.y),
                            static_cast<float>(radius));
    }
}

namespace {

/// rysteria's shield stroke against its fill's: 5 to 7.
constexpr double kHealthShieldRatio = 5.0 / 7.0;
/// rysteria's `min(ratio * 20, 1)`: a line fades in over its first twentieth.
constexpr double kHealthLineFadeIn = 20.0;

} // namespace

// Render the health bar.
// Time O(items), space O(1).
void healthBar(Canvas& canvas, const HealthBar& bar) {
    /// One layer of the bar, as the rounded rect it covers.
    struct Shape {
        double x;
        double y;
        double w;
        double h;
        double r;
        std::uint32_t colour;
        /// The fade-in; 0 for a line with nothing to show.
        double alpha;
    };
    const double health = clamp(bar.health, 0.0, 1.0);
    const double lag = std::max(health, clamp(bar.lag, 0.0, 1.0));
    const double shield = clamp(bar.shield, 0.0, 1.0);
    const double thickness = std::max(0.0, bar.height);
    // The middle line the strokes run along, and its length at full health:
    // the caps stand half a stroke past both ends of it.
    const double startX = bar.x + thickness * 0.5;
    const double midY = bar.y + thickness * 0.5;
    const double length = std::max(0.0, bar.width - thickness);
    // Fade in the health bar as its share grows.
    // Callback time O(1), space O(1).
    const auto fade = [](double share) { return std::min(share * kHealthLineFadeIn, 1.0); };
    // One of rysteria's round-capped strokes, as the capsule it covers. Filled
    // rather than stroked: the same pixels, with no line cap or stroke
    // transform for the web canvas to carry.
    // Stroke the current path.
    // Callback time O(1), space O(1).
    const auto stroke = [&](double from, double run, double width, std::uint32_t colour, double alpha) {
        return Shape{
            from - width * 0.5, midY - width * 0.5, run + width, width, width * 0.5, colour, alpha};
    };
    // Bottom to top, in rysteria's order. The red runs from the green's end
    // rather than from the start as rysteria strokes it: the same pixels once
    // the green is over it, without the two sharing an edge the whole length
    // of the bar, where antialiasing lets the red through as a yellow rim.
    const double trail = length * (lag - health);
    const Shape shapes[] = {
        {bar.plateX, bar.plateY, bar.plateWidth, bar.plateHeight, bar.plateRadius, bar.plateColour,
         1.0},
        stroke(startX + length * health, trail, thickness, kHealthLag, trail > 1e-3 ? fade(lag) : 0.0),
        stroke(startX, length * health, thickness, bar.fill, fade(health)),
        stroke(startX, length * shield, thickness * kHealthShieldRatio, kPaper, fade(shield)),
    };
    constexpr std::size_t kShapes = sizeof(shapes) / sizeof(shapes[0]);

    // Add the shape.
    // Callback time O(1), space O(1).
    const auto addShape = [](Path2D& path, const Shape& shape) {
        path.roundRect(static_cast<float>(shape.x), static_cast<float>(shape.y),
                       static_cast<float>(shape.w), static_cast<float>(shape.h),
                       static_cast<float>(shape.r));
    };
    // Fill the shape.
    // Callback time O(1), space O(1).
    const auto fillShape = [&](const Shape& shape, double alpha) {
        canvas.setGlobalAlpha(static_cast<float>(alpha));
        Path2D path;
        addShape(path, shape);
        setFill(canvas, shape.colour);
        canvas.fill(path);
    };

    const double layer = canvas.globalAlpha();
    if (layer >= 1.0) {
        canvas.save();
        for (const Shape& shape : shapes) {
            if (shape.alpha > 0.0) fillShape(shape, shape.alpha);
        }
        canvas.restore();
        return;
    }

    // Under a see-through layer, stacking blends every shape with the ones
    // under it as well as with the world, and the green comes out muddied by
    // the plate. So each is drawn, bottom up, only where no opaque shape above
    // it is. A shape still fading in is see-through on purpose and cuts
    // nothing out of what is under it: that has to show through.
    const Shape& plate = shapes[0];
    // Clip out.
    // Callback time O(1), space O(1).
    const auto clipOut = [&](const Shape& shape) {
        Path2D outside;
        outside.rect(static_cast<float>(plate.x - 1.0), static_cast<float>(plate.y - 1.0),
                     static_cast<float>(plate.w + 2.0), static_cast<float>(plate.h + 2.0));
        addShape(outside, shape);
        canvas.clip(outside, "evenodd");
    };
    for (std::size_t i = 0; i < kShapes; ++i) {
        const Shape& shape = shapes[i];
        if (shape.alpha <= 0.0) continue;
        std::size_t above[kShapes];
        std::size_t covering = 0;
        for (std::size_t j = i + 1; j < kShapes; ++j) {
            if (shapes[j].alpha >= 1.0) above[covering++] = j;
        }
        canvas.save();
        canvas.setGlobalAlpha(static_cast<float>(layer * shape.alpha));
        setFill(canvas, shape.colour);
        Path2D path;
        addShape(path, shape);
        if (i == 0 && covering == 1) {
            // The plate under the green alone -- a bar with no trail and no
            // shield, which is nearly every bar -- is punched, as it always
            // was: one even-odd path, with no clip. Every line lies inside
            // the plate, so the hole is all inside it.
            addShape(path, shapes[above[0]]);
            canvas.fill(path, "evenodd");
        } else {
            for (std::size_t k = 0; k < covering; ++k)
                clipOut(shapes[above[k]]);
            canvas.fill(path);
        }
        canvas.restore();
    }
}

// Render the selection highlight.
// Time O(bytes), space O(bytes).
void selectionHighlight(Canvas& canvas, const TextRun& run, const TextSelection& selection, Rect band) {
    if (selection.empty()) return;
    const double left = std::max(xOfIndex(run, selection.begin()), band.x);
    const double right = std::min(xOfIndex(run, selection.end()), band.right());
    if (right <= left) return;
    setFill(canvas, kSelection, 0.45);
    canvas.fillRect(static_cast<float>(left), static_cast<float>(band.y),
                    static_cast<float>(right - left), static_cast<float>(band.h));
}

// Get the input field band.
// Time O(1), space O(1).
Rect inputFieldBand(Rect r) {
    return {r.x + kInputFrameWidth, r.y + kInputFrameWidth, r.w - kInputFrameWidth * 2,
            r.h - kInputFrameWidth * 2};
}

// Get the input text size.
// Time O(1), space O(1).
double inputTextSize(Rect r) {
    return std::max(kInputTextSize, r.h * 0.4);
}

namespace {

/// Where a look lays its text out: the first glyph's x at no scroll, the width
/// the caret is kept inside, the type size, and the rect everything is clipped
/// to. The auth and overlay numbers are the browser build's plates, as they
/// were before the standard look replaced them.
struct InputLayout {
    double left;
    double span;
    double size;
    Rect clip;
};

/// The open chat line's type: the transcript's size, ink on white.
constexpr double kChatInputSize = 14.0;
/// Its edge, which is CENTRED on the box as a stroke is -- half of it lies
/// outside `r`.
constexpr double kChatInputEdge = 3.0;
constexpr double kChatInputRadius = 4.0;
/// From the box's edge to the prefix, and from the prefix to the value.
constexpr double kChatPrefixInset = 6.5;
constexpr double kChatPrefixGap = 7.0;

// Get the input layout.
// Time O(bytes), space O(bytes).
InputLayout inputLayout(Rect r, InputLook look, const InputPrefix* prefix) {
    switch (look) {
        case InputLook::Chat: {
            double left = r.x + kChatPrefixInset;
            if (prefix != nullptr && !prefix->text.empty()) {
                left += measure(prefix->text, kChatInputSize) + kChatPrefixGap;
            }
            const double inner = kChatInputEdge * 0.5;
            return {left, std::max(0.0, r.right() - kChatPrefixInset - left), kChatInputSize,
                    Rect{r.x + inner, r.y + inner, r.w - inner * 2, r.h - inner * 2}};
        }
        case InputLook::Auth:
            // 10px in, and never a size the box would clip against its outline.
            return {r.x + 10.0, r.w - 20.0, std::min(18.0, r.h * 0.6),
                    Rect{r.x + 5.0, r.y, r.w - 10.0, r.h}};
        case InputLook::Overlay:
            // The closed chat line, in the chat's own size, 6px in.
            return {r.x + 6.0, r.w - 12.0, kChatInputSize, Rect{r.x + 2.0, r.y, r.w - 4.0, r.h}};
        case InputLook::Standard:
            break;
    }
    const Rect band = inputFieldBand(r);
    return {band.x + kInputPadding, band.w - kInputPadding * 2, inputTextSize(r), band};
}

} // namespace

// Get the input field run.
// Time O(bytes), space O(bytes).
TextRun inputFieldRun(Rect r, const std::string& value, const TextFieldState& state, InputLook look,
                      const InputPrefix* prefix) {
    const InputLayout layout = inputLayout(r, look, prefix);
    TextRun run;
    run.text = value;
    run.size = layout.size;
    const double scroll = state.focused ? followCaret(state, value, run.size, layout.span) : 0.0;
    run.originX = layout.left - scroll;
    return run;
}

// Get the input prefix bounds.
// Time O(bytes), space O(bytes).
Rect inputPrefixBounds(Rect r, InputLook look, const InputPrefix* prefix) {
    if (look != InputLook::Chat || prefix == nullptr || prefix->text.empty()) return {};
    const double right =
        r.x + kChatPrefixInset + measure(prefix->text, kChatInputSize) + kChatPrefixGap * 0.5;
    return {r.x, r.y, right - r.x, r.h};
}

// Get the input field plate.
// Time O(1), space O(1).
Rect inputFieldPlate(Canvas& canvas, Rect r) {
    setFill(canvas, kInputFrame);
    canvas.fillRect(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w),
                    static_cast<float>(r.h));
    const Rect band = inputFieldBand(r);
    setFill(canvas, kInputFill);
    canvas.fillRect(static_cast<float>(band.x), static_cast<float>(band.y), static_cast<float>(band.w),
                    static_cast<float>(band.h));
    return band;
}

// Render the input field.
// Time O(bytes + pixels), space O(bytes + pixels).
void inputField(Canvas& canvas, Rect r, const std::string& value, const std::string& placeholder,
                bool focused, double timeSeconds, const TextFieldState* state, bool masked,
                InputLook look, const InputPrefix* prefix) {
    // Only the chat line lays a prefix out; inputLayout ignores it elsewhere.
    if (look != InputLook::Chat) prefix = nullptr;
    // A field's label is its value, not page text: dragging across it selects
    // inside the field, never the run the page selection would otherwise see.
    TextCaptureScope off(false);
    // Every field painted here is one a finger can tap, focused or not -- and
    // the unfocused ones are the point: raising the on-screen keyboard is the
    // job of the touch that FOCUSES a field. See ui::TextFieldRegions.
    TextFieldRegions::instance().record(r);
    // And the one holding the caret, which the keyboard must not cover. See
    // ui::keyboardLift.
    if (focused) TextFieldRegions::instance().recordFocused(r);

    // The plate, and the type that goes on it.
    TextStyle style;
    style.strokeWidth = 0;
    std::uint32_t placeholderFill = kInputPlaceholder;
    std::uint32_t caretFill = kInk;
    double caretWidth = 1.0;
    double caretOffset = 1.0;
    Rect caretBand{};
    Rect highlightBand{};
    switch (look) {
        case InputLook::Standard: {
            const Rect band = inputFieldPlate(canvas, r);
            style.fill = kInk;
            caretBand = highlightBand = Rect{band.x, band.y + 2.0, band.w, std::max(2.0, band.h - 4.0)};
            break;
        }
        case InputLook::Auth:
            // The outline is CENTRED on the box, as `ctx.stroke()` draws it,
            // so the plate is half its width larger than `r` on every side --
            // and it widens rather than recolours when focused.
            strokedBox(canvas, r, 3.0, kField, 1.0, borderOf(kField), focused ? 5.0 : 4.0, 1.0);
            style.fill = kPaper;
            // The browser's drawInput leaves `lineJoin = 'round'` ambient
            // across the drawText that follows.
            style.roundJoin = true;
            placeholderFill = kPaper;
            caretFill = kPaper;
            caretWidth = 2.0;
            caretOffset = 0.0;
            caretBand = Rect{r.x, r.y + 10.0, r.w, std::max(2.0, r.h - 20.0)};
            highlightBand = Rect{r.x + 5.0, r.y + 6.0, r.w - 10.0, std::max(2.0, r.h - 12.0)};
            break;
        case InputLook::Overlay:
            // Inset by half the line so the edge lands INSIDE the box, as a
            // one-pixel border does; a centred stroke would make it wider.
            canvas.beginPath();
            canvas.roundRect(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w),
                             static_cast<float>(r.h), 3.0f);
            setFill(canvas, kInk, 0.3);
            canvas.fill();
            canvas.beginPath();
            canvas.roundRect(static_cast<float>(r.x + 0.5), static_cast<float>(r.y + 0.5),
                             static_cast<float>(r.w - 1.0), static_cast<float>(r.h - 1.0), 2.5f);
            canvas.save();
            canvas.setLineWidth(1.0f);
            setStroke(canvas, kPaper, 0.3);
            canvas.stroke();
            canvas.restore();
            // Outlined like every other label in the game, so the closed
            // chat line reads in the same type as the transcript above it.
            style.strokeWidth = -1;
            style.fill = kPaper;
            placeholderFill = kPaper;
            caretFill = kPaper;
            caretOffset = 0.0;
            caretBand = Rect{r.x, r.y + 4.0, r.w, std::max(2.0, r.h - 8.0)};
            highlightBand = Rect{r.x + 2.0, r.y + 3.0, r.w - 4.0, std::max(2.0, r.h - 6.0)};
            break;
        case InputLook::Chat:
            canvas.beginPath();
            canvas.roundRect(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w),
                             static_cast<float>(r.h), static_cast<float>(kChatInputRadius));
            setFill(canvas, kPaper);
            canvas.fill();
            canvas.save();
            canvas.setLineWidth(static_cast<float>(kChatInputEdge));
            setStroke(canvas, 0x000000u);
            canvas.stroke();
            canvas.restore();
            style.fill = 0x000000u;
            caretFill = 0x000000u;
            caretOffset = 0.0;
            caretBand = Rect{r.x, r.y + 4.0, r.w, std::max(2.0, r.h - 8.0)};
            highlightBand = Rect{r.x + 2.0, r.y + 3.0, r.w - 4.0, std::max(2.0, r.h - 6.0)};
            break;
    }

    const std::string shown = masked ? std::string(value.size(), '*') : value;
    // A field with no caret of its own -- a masked one, or a caller that keeps
    // none -- has it implicitly at the end, and scrolls to keep THAT in view.
    TextFieldState atEnd;
    atEnd.focused = focused;
    atEnd.selection.collapse(shown.size());
    const bool selectable = state != nullptr && !masked;
    const TextFieldState& live = selectable ? *state : atEnd;
    const TextRun run = inputFieldRun(r, shown, live, look, prefix);
    const InputLayout layout = inputLayout(r, look, prefix);
    style.size = run.size;
    // The chat line's type sits a pixel under the box's centre line, which is
    // where centring its capitals rather than its em box puts them.
    const double middle = r.y + r.h * 0.5 + (look == InputLook::Chat ? 1.0 : 0.0);

    // Outside the clip below, which starts where the value does: the value
    // scrolls under the prefix's end rather than over it.
    if (prefix != nullptr && !prefix->text.empty()) {
        TextStyle tag;
        tag.size = layout.size;
        tag.fill = prefix->fill;
        text(canvas, prefix->text, r.x + kChatPrefixInset, middle, tag);
    }

    Rect clipBox = layout.clip;
    if (prefix != nullptr && !prefix->text.empty()) {
        // Room for the caret at the very start of the value, and no more.
        const double from = layout.left - 2.0;
        clipBox.w -= from - clipBox.x;
        clipBox.x = from;
    }
    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(clipBox.x), static_cast<float>(clipBox.y),
                static_cast<float>(clipBox.w), static_cast<float>(clipBox.h));
    canvas.clip();
    if (shown.empty()) {
        // The auth form's placeholder goes while it has the caret -- the caret
        // already says where the text will go. An <input>'s stays.
        if (look != InputLook::Auth || !focused) {
            style.fill = placeholderFill;
            text(canvas, placeholder, layout.left, middle, style);
        }
    } else {
        if (focused && selectable) selectionHighlight(canvas, run, live.selection, highlightBand);
        text(canvas, shown, run.originX, middle, style);
    }
    // A field with a caret of its own phases the blink on it, so the bar stays
    // solid while it is being typed at rather than winking out mid-word.
    const bool blinkOn =
        state != nullptr ? caretVisible(*state, timeSeconds) : std::fmod(timeSeconds, 1.0) < 0.5;
    if (focused && blinkOn) {
        setFill(canvas, caretFill);
        canvas.fillRect(static_cast<float>(xOfIndex(run, live.selection.caret) + caretOffset),
                        static_cast<float>(caretBand.y), static_cast<float>(caretWidth),
                        static_cast<float>(caretBand.h));
    }
    canvas.restore();
}

namespace {

/// The device box `extent` covers under `m`, clipped to the frame. False when
/// nothing of it is on the frame.
/// Find the layer box.
/// Time O(1), space O(1).
bool layerBoxFor(const Canvas& frame, const std::array<float, 6>& m, Rect extent, LayerBox& box) {
    const std::array<Vec2, 4> corners = {Vec2{extent.x, extent.y}, Vec2{extent.right(), extent.y},
                                         Vec2{extent.x, extent.bottom()},
                                         Vec2{extent.right(), extent.bottom()}};
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (std::size_t i = 0; i < corners.size(); ++i) {
        const double dx = m[0] * corners[i].x + m[2] * corners[i].y + m[4];
        const double dy = m[1] * corners[i].x + m[3] * corners[i].y + m[5];
        x0 = i == 0 ? dx : std::min(x0, dx);
        x1 = i == 0 ? dx : std::max(x1, dx);
        y0 = i == 0 ? dy : std::min(y0, dy);
        y1 = i == 0 ? dy : std::max(y1, dy);
    }
    const int left = std::max(0, static_cast<int>(std::floor(x0)));
    const int top = std::max(0, static_cast<int>(std::floor(y0)));
    const int right = std::min(frame.pixelWidth(), static_cast<int>(std::ceil(x1)));
    const int bottom = std::min(frame.pixelHeight(), static_cast<int>(std::ceil(y1)));
    if (right <= left || bottom <= top) return false;
    box = {left, top, right - left, bottom - top};
    return true;
}

} // namespace

// Start the layer.
// Time O(1), space O(1).
bool beginLayer(Canvas& frame, std::unique_ptr<Canvas>& layer, Rect extent, LayerBox& box) {
    const std::array<float, 6> m = frame.currentTransform();
    if (!layerBoxFor(frame, m, extent, box)) return false;
    const int left = box.x;
    const int top = box.y;

    // The surface only ever grows, in steps of 64 as the glitch buffer does,
    // so a box that widens by a pixel -- a tile rocking, a window being
    // dragged wider -- does not reallocate it on every frame of the change.
    if (!layer || layer->pixelWidth() < box.w || layer->pixelHeight() < box.h) {
        const int w = (std::max(box.w, layer ? layer->pixelWidth() : 0) + 63) / 64 * 64;
        const int h = (std::max(box.h, layer ? layer->pixelHeight() : 0) + 63) / 64 * 64;
        layer = std::make_unique<Canvas>(Canvas::createVirtual(w, h));
    }
    layer->clearRect(0, 0, static_cast<float>(box.w), static_cast<float>(box.h));
    layer->save();
    layer->setTransform(m[0], m[1], m[2], m[3], m[4] - static_cast<float>(left),
                        m[5] - static_cast<float>(top));
    return true;
}

/// Lays what beginLayer readied onto the frame at `alpha`, pixel for pixel.
/// End the layer.
/// Time O(1), space O(1).
void endLayer(Canvas& frame, Canvas& layer, const LayerBox& box, double alpha) {
    layer.restore();
    blitLayer(frame, layer, box, alpha);
}

// Start the kept layer.
// Time O(1), space O(1).
LayerStart beginKeptLayer(Canvas& frame, std::unique_ptr<Canvas>& layer, Rect extent, LayerBox& box,
                          std::uint64_t contentKey, std::uint64_t& paintedKey) {
    const std::array<float, 6> m = frame.currentTransform();
    LayerBox at;
    if (!layerBoxFor(frame, m, extent, at)) return LayerStart::Off;
    // The layer paints in the frame's units less the box's corner, so the
    // transform's subpixel part and the box are both part of the picture.
    std::uint64_t key = contentKey;
    // Combine the next value with the result.
    // Callback time O(1), space O(1).
    const auto fold = [&key](std::int64_t v) {
        key = (key ^ static_cast<std::uint64_t>(v)) * 1099511628211ull;
        key ^= key >> 29;
    };
    for (const float v : m)
        fold(std::llround(static_cast<double>(v) * 1024.0));
    fold(at.x);
    fold(at.y);
    fold(at.w);
    fold(at.h);
    if (layer && key == paintedKey && layer->pixelWidth() >= at.w && layer->pixelHeight() >= at.h) {
        box = at;
        return LayerStart::Keep;
    }
    if (!beginLayer(frame, layer, extent, box)) return LayerStart::Off;
    paintedKey = key;
    return LayerStart::Paint;
}

// Render the blit layer.
// Time O(1), space O(1).
void blitLayer(Canvas& frame, Canvas& layer, const LayerBox& box, double alpha) {
    const auto w = static_cast<float>(box.w);
    const auto h = static_cast<float>(box.h);
    frame.save();
    frame.resetTransform();
    frame.setGlobalAlpha(static_cast<float>(alpha));
    frame.drawCanvas(layer, 0, 0, w, h, static_cast<float>(box.x), static_cast<float>(box.y), w, h);
    frame.restore();
}

} // namespace flix::ui
