// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/ui/menu_style.h"

#include <algorithm>

#include "client/ui/text.h"
#include "client/ui/text_select.h"

namespace flix::ui {

namespace {

/// The close button's cross is inset by this fraction of the button's width on
/// every side. 0.27 of the overlay panels' 30px box is the reference's literal
/// 8px pad, and expressing it as a ratio is what lets the 26px button in the
/// tall list panels wear the same cross.
constexpr double kCrossPadRatio = 0.27;

/// The rim, and the cross's ink, as fractions of the button's own width.
///
/// Both used to be literals -- a 2px rim and a 2.5px cross whatever the button
/// -- which drew a 29px close button with the rim of a 20px one. A close
/// control is one shape at several sizes, so its parts scale with it.
constexpr double kCloseRadius = 4.0;
constexpr double kCloseRimRatio = 0.14;
constexpr double kCloseCrossRatio = 0.105;

/// The cross's ink. Off-white, not `kPaper`: over a red face a pure white
/// cross reads a weight heavier than the reference's does, and both reference
/// shots measure it at exactly this.
constexpr std::uint32_t kCloseCross = 0xCCCCCCu;

/// How far the hover face is lightened off the skin's own close colour.
///
/// Derived rather than a literal swatch: the panels no longer share one pink,
/// and a fixed rose over the inventory's brick close read as a different
/// button rather than as the same one lit.
constexpr double kCloseHoverLift = 0.18;

} // namespace

// ---------------------------------------------------------------------------
// Shapes
// ---------------------------------------------------------------------------

// Round the path.
// Time O(1), space O(1).
void roundPath(Canvas& canvas, Rect r, double radius) {
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w),
                     static_cast<float>(r.h), static_cast<float>(radius));
}

// Fill the round.
// Time O(1), space O(1).
void fillRound(Canvas& canvas, Rect r, double radius, std::uint32_t rgb, double alpha) {
    if (r.w <= 0 || r.h <= 0) return;
    setFill(canvas, rgb, alpha);
    roundPath(canvas, r, radius);
    canvas.fill();
}

// Stroke the round.
// Time O(1), space O(1).
void strokeRound(Canvas& canvas, Rect r, double radius, std::uint32_t rgb, double width) {
    if (r.w <= 0 || r.h <= 0) return;
    canvas.save();
    setStroke(canvas, rgb);
    canvas.setLineWidth(static_cast<float>(width));
    roundPath(canvas, r, radius);
    canvas.stroke();
    canvas.restore();
}

// Fill the star.
// Time O(1), space O(1).
void fillStar(Canvas& canvas, Vec2 centre, double radius, std::uint32_t rgb) {
    setFill(canvas, rgb);
    canvas.beginPath();
    for (int i = 0; i < 10; ++i) {
        // Five points and five notches, alternating, starting at the top.
        const double r = (i % 2 == 0) ? radius : radius * 0.45;
        const Vec2 p = centre + Vec2::fromAngle(-kPi * 0.5 + i * kPi / 5.0, r);
        if (i == 0)
            canvas.moveTo(static_cast<float>(p.x), static_cast<float>(p.y));
        else
            canvas.lineTo(static_cast<float>(p.x), static_cast<float>(p.y));
    }
    canvas.closePath();
    canvas.fill();
}

// ---------------------------------------------------------------------------
// The card
// ---------------------------------------------------------------------------

// Render the card frame.
// Time O(1), space O(1).
void cardFrame(Canvas& canvas, Rect r, std::uint32_t fill, double borderWidth, double radius) {
    if (r.w <= 0 || r.h <= 0) return;
    fillRound(canvas, r, radius, borderOf(fill));
    const double inset = std::min(borderWidth, std::min(r.w, r.h) * 0.5);
    setFill(canvas, fill);
    canvas.fillRect(static_cast<float>(r.x + inset), static_cast<float>(r.y + inset),
                    static_cast<float>(r.w - inset * 2), static_cast<float>(r.h - inset * 2));
}

// Build the inlaid.
// Time O(1), space O(1).
void inlaid(Canvas& canvas, Rect r, std::uint32_t fill, double borderWidth, double radius, double alpha,
            std::uint32_t face) {
    if (r.w <= 0 || r.h <= 0) return;
    canvas.setGlobalAlpha(static_cast<float>(clamp(alpha, 0.0, 1.0)));
    setFill(canvas, borderOf(fill));
    roundPath(canvas, r, radius);
    canvas.fill();

    const double inset = std::min(borderWidth, std::min(r.w, r.h) * 0.5);
    setFill(canvas, face == 0xFFFFFFFFu ? fill : face);
    roundPath(canvas, Rect{r.x + inset, r.y + inset, r.w - inset * 2, r.h - inset * 2},
              std::max(0.0, radius - 2.0));
    canvas.fill();
    canvas.setGlobalAlpha(1.0f);
}

// Render the panel card.
// Time O(1), space O(1).
void panelCard(Canvas& canvas, Rect r, const PanelSkin& skin, double borderWidth, double radius) {
    cardFrame(canvas, r, skin.fill, borderWidth, radius);
}

// Format the panel title.
// Time O(bytes + pixels), space O(bytes + pixels).
void panelTitle(Canvas& canvas, Rect panel, const std::string& title, const std::string& subtitle) {
    // Round-joined: every panel sets ctx.lineJoin = 'round' before its title
    // and drawText inherits it. At a 4px stroke a miter grows spikes off the
    // sharp corners of 'v' and 'y'.
    TextStyle heading = labelStyle(kMenuTitleSize, kPaper);
    heading.align = Align::Centre;
    heading.baseline = Baseline::Top;
    heading.roundJoin = true;
    text(canvas, title, panel.x + panel.w * 0.5, panel.y + kMenuTitleTop, heading);

    if (subtitle.empty()) return;
    TextStyle sub = labelStyle(kMenuSubtitleSize, kPaper);
    sub.align = Align::Centre;
    sub.baseline = Baseline::Top;
    sub.roundJoin = true;
    text(canvas, subtitle, panel.x + panel.w * 0.5, panel.y + kMenuTitleTop + kMenuSubtitleDrop, sub);
}

// Render the panel heading.
// Time O(bytes + pixels), space O(bytes + pixels).
void panelHeading(Canvas& canvas, Rect panel, const std::string& title) {
    TextStyle heading = labelStyle(20.0, kPaper);
    heading.baseline = Baseline::Top;
    text(canvas, title, panel.x + kMenuPadding + 6.0, panel.y + kMenuPadding + 6.0, heading);
}

// ---------------------------------------------------------------------------
// Buttons
// ---------------------------------------------------------------------------

// Close the button rectangle.
// Time O(1), space O(1).
Rect closeButtonRect(Rect panel) {
    return {panel.right() - kMenuPadding - kCloseSize, panel.y + kMenuPadding + 2.0, kCloseSize,
            kCloseSize};
}

// Close the button hit.
// Time O(1), space O(1).
Rect closeButtonHit(Rect panel, const Window& window) {
    const Rect button = closeButtonRect(panel);
    if (!window.pointerIsTouch()) return button;
    // Past the button towards the header's other controls by half the gap to
    // the nearest of them, so a finger between the two still picks the nearer.
    // Not past its bottom: the button already overhangs the 40-unit headers
    // of the scrolling cards, and below it are their lists and scrollbars.
    constexpr double kSlack = 8.0;
    const double left = button.x - kSlack;
    return {left, panel.y, panel.right() - left, button.bottom() - panel.y};
}

// Close the cross.
// Time O(bytes), space O(bytes).
void closeCross(Canvas& canvas, Rect r, double arm, double width, bool roundCap) {
    const double cx = r.x + r.w * 0.5;
    const double cy = r.y + r.h * 0.5;
    canvas.save();
    setStroke(canvas, kCloseCross);
    canvas.setLineWidth(static_cast<float>(width));
    canvas.setLineCap(roundCap ? "round" : "butt");
    canvas.beginPath();
    canvas.moveTo(static_cast<float>(cx - arm), static_cast<float>(cy - arm));
    canvas.lineTo(static_cast<float>(cx + arm), static_cast<float>(cy + arm));
    canvas.moveTo(static_cast<float>(cx + arm), static_cast<float>(cy - arm));
    canvas.lineTo(static_cast<float>(cx - arm), static_cast<float>(cy + arm));
    canvas.stroke();
    canvas.restore();
}

// Render the panel close.
// Time O(bytes), space O(bytes).
void panelClose(Canvas& canvas, Rect r, bool hovered) {
    // Not inlaid(): that derives the inner corner as radius - 2, where this
    // button's face is one step inside its outer 4 rather than two.
    const double rim = std::max(2.0, r.w * kCloseRimRatio);
    fillRound(canvas, r, kCloseRadius, kCloseRim);
    fillRound(canvas, Rect{r.x + rim, r.y + rim, r.w - rim * 2, r.h - rim * 2}, kCloseRadius - 1.0,
              hovered ? lighten(kCloseFace, kCloseHoverLift) : kCloseFace);
    closeCross(canvas, r, r.w * (0.5 - kCrossPadRatio), std::max(2.0, r.w * kCloseCrossRatio), true);
}

// Render the pill button.
// Time O(bytes + pixels), space O(bytes + pixels).
void pillButton(Canvas& canvas, Rect r, const std::string& label, std::uint32_t fill, double textSize) {
    TextCaptureScope off(false);
    fillRound(canvas, r, 5.0, fill);

    TextStyle caption = labelStyle(textSize, kPaper);
    caption.strokeWidth = 0;
    caption.align = Align::Centre;
    text(canvas, label, r.x + r.w * 0.5, r.y + r.h * 0.5, caption);
}

// Build the chip.
// Time O(bytes + pixels), space O(bytes + pixels).
void chip(Canvas& canvas, Rect r, const std::string& label, bool hovered, const ChipStyle& style) {
    TextCaptureScope off(false);
    const std::uint32_t hoverFill =
        style.hoverFill == 0xFFFFFFFFu ? lighten(style.fill, 0.15) : style.hoverFill;
    const std::uint32_t base = style.enabled ? style.fill : 0x8A8A8Au;
    const std::uint32_t face = style.enabled && hovered ? hoverFill : base;
    inlaid(canvas, r, base, 2.0, style.radius, style.enabled ? 1.0 : 0.45, face);

    TextStyle caption = labelStyle(style.textSize, kPaper);
    caption.align = Align::Centre;
    text(canvas, label, r.x + r.w * 0.5, r.y + r.h * 0.5, caption);
}

// ---------------------------------------------------------------------------
// Labels
// ---------------------------------------------------------------------------

// Get the label style.
// Time O(1), space O(1).
TextStyle labelStyle(double size, std::uint32_t fill) {
    TextStyle style;
    style.size = size;
    style.fill = fill;
    style.stroke = kInk;
    return style;
}

/// Stroke-then-fill text whose OUTLINE carries an alpha.
///
/// `TextStyle` has no stroke alpha and the reference stroke here is
/// rgba(0,0,0,0.6), so the run goes to paintRun with a stroke alpha of its
/// own, at the pen text() would have used. Round join throughout: every text
/// call site in the browser panel sets it, and a mitred outline grows spikes
/// off sharp letter corners at width 3.
/// Format the outlined text.
/// Time O(bytes + pixels), space O(bytes + pixels).
void outlinedText(Canvas& canvas, const std::string& s, double x, double y, const TextStyle& style,
                  double strokeAlpha) {
    if (s.empty() || !Fonts::ready()) return;
    const Vec2 pen = textPen(s, x, y, style);

    // This painter has always joined the outline round, whatever the style
    // asked for; paintRun reads the flag, so it is set rather than assumed.
    TextStyle rounded = style;
    rounded.roundJoin = true;
    paintRun(canvas, s, pen.x, pen.y, rounded, strokeAlpha);
}

// Get the panel label.
// Time O(1), space O(1).
TextStyle panelLabel(double size, Align align, Baseline baseline) {
    TextStyle style;
    style.size = size;
    style.align = align;
    style.baseline = baseline;
    style.roundJoin = true;
    return style;
}

} // namespace flix::ui
