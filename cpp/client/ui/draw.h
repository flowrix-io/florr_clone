#pragma once
// The UI drawing toolkit.
//
// Every widget in the game is built from these few primitives, so the look
// stays consistent without each screen re-deriving it. Nothing here holds
// state -- these are pure draw calls against a Canvas, and layout is the
// caller's business.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>
#include <memory>
#include <string>

#include "canvas.h"

#include "client/ui/text_input.h"
#include "client/ui/theme.h"
#include "shared/core/types.h"

namespace flix::ui {

/// Where text sits relative to the position given.
enum class Align { Left, Centre, Right };
/// `Alphabetic` puts the pen ON the baseline -- the canvas default the browser
/// build leaves in place whenever a call site names no baseline of its own.
enum class Baseline { Top, Middle, Bottom, Alphabetic };

struct TextStyle {
    /// The browser's `drawText` default, not `kBodySize`: a call site ported
    /// from the reference that names no size must land on the same point size
    /// there as here. kBodySize stays what layouts measure against.
    double size = 14.0;
    std::uint32_t fill = kPaper;
    /// The outline is what makes text legible over arbitrary game content.
    /// Setting `strokeWidth` to 0 opts out, for text on a known flat panel.
    std::uint32_t stroke = kInk;
    double strokeWidth = -1; ///< negative means size * kTextStrokeRatio
    Align align = Align::Left;
    Baseline baseline = Baseline::Middle;
    /// Join for the glyph outline. The browser's drawText deliberately leaves
    /// the ambient join alone; only the tooltip painter asks for round, and it
    /// is the one surface whose outlines visibly differ because of it.
    bool roundJoin = false;
};

/// Applies `rgb` at `alpha` to the canvas fill.
/// Set the fill.
/// Time O(1), space O(1).
void setFill(Canvas&, std::uint32_t rgb, double alpha = 1.0);
// Set the stroke.
// Time O(1), space O(1).
void setStroke(Canvas&, std::uint32_t rgb, double alpha = 1.0);

/// Stroke-then-fill text, which is the whole reason this exists: doing it in
/// the other order eats the glyph with its own outline.
/// Render a line of text.
/// Time O(bytes + pixels), space O(bytes + pixels) (including rendered text).
void text(Canvas&, const std::string& s, double x, double y, const TextStyle& style = {});
// Measure the width of the text.
// Time O(bytes), space O(bytes) (including measurement).
double textWidth(Canvas&, const std::string& s, double size);

/// Where text() puts the pen for `s` asked for at (x, y): the run's left edge
/// once `style.align` is applied, and its alphabetic baseline once
/// `style.baseline` is. For a painter that hands a run to paintRun itself --
/// with an alpha of its own -- and must still land exactly where text() would
/// have. Unlike text(), it records nothing for the page selection.
/// Get the text pen.
/// Time O(bytes), space O(bytes) (including measurement).
Vec2 textPen(const std::string& s, double x, double y, const TextStyle& style);

/// text() under a global alpha: the outline and the fill fade together, which
/// TextStyle cannot say -- it carries a colour, not a coverage -- and which a
/// pre-mixed grey would get wrong over a saturated panel. The alpha is put back
/// to 1 afterwards. For a fill that fades over an OPAQUE outline, call paintRun
/// with a fill alpha instead.
/// Render the text at alpha.
/// Time O(bytes + pixels), space O(bytes + pixels) (including rendered text).
void textAtAlpha(Canvas&, const std::string& s, double x, double y, const TextStyle& style,
                 double alpha);

/// Paints one text run whose pen is already resolved: `penX` is the run's left
/// edge and `baseline` its alphabetic baseline. `text()` is this plus the
/// alignment arithmetic; the painters that need a per-run alpha, a per-glyph
/// pen or the reverse paint order call it directly.
///
/// This is the one seam where the web build stops being a path renderer. A
/// glyph outline is an ordinary path, so the native rasterizer draws text the
/// way it draws any other shape -- but a browser keeps a cache of rasterized
/// glyphs, and handing it a freshly built Path2D of contours every frame
/// throws that cache away and re-rasterizes every letter on screen. Measured
/// on the title screen, that was ~6,000 of the frame's ~8,700 canvas
/// operations. The web build hands the run to the page's own text engine
/// instead, which is what the reference client did -- and copies the runs it
/// draws often out of a baked atlas (text_atlas.h); the native build keeps the
/// outlines, having no other text engine to hand it to.
///
/// `fillFirst` puts the fill under the outline instead of over it -- the
/// changelog bullet is the one glyph in the build drawn that way.
/// Render a styled run of text.
/// Time O(bytes + pixels), space O(bytes + pixels) (including rendered text).
void paintRun(Canvas&, const std::string& s, double penX, double baseline, const TextStyle& style,
              double strokeAlpha = 1.0, double fillAlpha = 1.0, bool fillFirst = false);

/// A filled, outlined, rounded rectangle, its outline inset so that the stroke
/// stays inside `r`.
/// Build the plate.
/// Time O(1), space O(1).
void plate(Canvas&, Rect r, std::uint32_t fill, double radius = kPanelRadius,
           std::uint32_t outline = kInk, double outlineWidth = -1, double alpha = 1.0);

/// A button in the browser build's `gardn` style: a rounded rect with a thick
/// stroke in the fill's own darker shade, and chunky outlined white text.
/// Hover and press are brightness changes on the fill, never a different hue.
struct ButtonStyle {
    std::uint32_t fill = kAccent; ///< outlined in borderOf(fill)
    double outlineWidth = 5.0;
    /// The browser build's buttons are nearly square-cornered; a rounder one
    /// reads as a different control.
    double radius = 3.0;
    double textSize = kButtonTextSize;
    bool enabled = true;
    /// Off, because `drawGardnButton` never measures its label: a name too
    /// long for its box overflows both ends of it there, and a button that
    /// quietly shrank instead would read as a different type scale beside its
    /// siblings ("Computer Lab" in the spawn picker's tab row). Opt in per call site
    /// only where a panel is measured to need it.
    bool shrinkToFit = false;
};

/// Draws a button. Hover and press are passed in rather than tracked here so
/// that hit-testing stays with the screen that owns the layout.
/// Render a button and check for clicks.
/// Time O(bytes + pixels), space O(bytes + pixels) (including rendered text).
void button(Canvas&, Rect r, const std::string& label, bool hovered, bool pressed,
            const ButtonStyle& style = {});

/// A circle with the standard outline: what a petal or a mob whose artwork
/// did not compile is drawn as, and the talent tree's nodes.
/// Draw a filled circle.
/// Time O(1), space O(1).
void disc(Canvas&, Vec2 centre, double radius, std::uint32_t fill, std::uint32_t outline = kInk,
          double outlineWidth = -1, double alpha = 1.0);

/// One health bar -- every one in the game: a flower's and a mob's in the
/// world, the HUD's, a squadmate's and a boss's.
///
/// The colour is rysteria_gardn's render_health (Client/Render/RenderHealth.cc):
/// round-capped strokes along the fill box's middle line, each over the last
/// -- the kHealthLag red of health lost a moment ago, the green of what is
/// left, and a white line for the shield at 5/7 of the green's width -- and
/// each fades in over its first twentieth of the bar, so an empty one is not
/// a round dot of colour sitting at the start. The dark plate under them is
/// NOT rysteria's track: every bar keeps the plate it always had, which the
/// caller describes. The values are the eased ones (HealthBarEase); the
/// painter only draws them.
struct HealthBar {
    /// The green's box at full health. The red and the green fill its height,
    /// round-capped at both ends, so a full bar covers it exactly.
    double x = 0;
    double y = 0;
    double width = 0;
    double height = 0;
    /// The dark plate the bar sits in, as a rounded rect. Every line lies
    /// inside it.
    double plateX = 0;
    double plateY = 0;
    double plateWidth = 0;
    double plateHeight = 0;
    double plateRadius = 0;
    std::uint32_t plateColour = kHealthBack;
    double health = 1;
    /// The red trail: at or above `health`.
    double lag = 1;
    /// The shield as a fraction of MAX health, measured from the same start,
    /// so it can outrun the green.
    double shield = 0;
    std::uint32_t fill = kHealth;
};

/// Draws `bar` at the canvas's current global alpha. Opaque, the plate and
/// the lines are stacked as rysteria strokes them. Under a see-through layer
/// (the HUD's kHudLayerAlpha) they are clipped apart instead, so each pixel
/// is blended with what is under the bar once, as the rest of that layer is.
/// Render the health bar.
/// Time O(items), space O(1).
void healthBar(Canvas&, const HealthBar& bar);

// ---------------------------------------------------------------------------
// Text inputs
// ---------------------------------------------------------------------------
//
// Every text input in the client is painted here. The standard look is the
// inventory search's: a square kInputFrame frame kInputFrameWidth wide around
// a square kInputFill band, ink text, and no corner radius anywhere. The lobby
// name, the open chat line, the shop's code box and the settings fields each
// used to carry a plate of their own and read as so many different controls. A
// new field calls inputField; a field that lays out its own lines calls
// inputFieldPlate and draws inside the band.
//
// Three places keep a plate of their own instead, as InputLook names them:
// the auth form, and the chat line, open and closed.

/// Which plate an input sits on. Only the plate and the type differ: the
/// caret, the selection, the scroll and the hit test are the same code for all
/// of them.
enum class InputLook : std::uint8_t {
    Standard, ///< the inventory search's
    Auth,     ///< the auth form's saturated green round plate, white 18px text
    Overlay,  ///< the closed chat line: a dark see-through slot, hairline edge
    Chat,     ///< the open chat line: white, a 3px black rounded edge, ink text
};

/// A tag painted at the head of a field, in its own colour and outlined like
/// any label -- the open chat line's "[Local]". The value, the caret and the
/// hit test all start after it. Only InputLook::Chat lays one out; the other
/// looks ignore it.
struct InputPrefix {
    std::string text;
    std::uint32_t fill = kPaper;
};

inline constexpr double kInputFrameWidth = 4.0;
/// From the band's edge to the first glyph: the browser's `padding: 0 8px`.
inline constexpr double kInputPadding = 8.0;
/// The inventory search's type size, and the smallest any input uses.
inline constexpr double kInputTextSize = 13.0;

/// The band inside the frame. It clips the text, the highlight and the caret.
/// Get the input field band.
/// Time O(1), space O(1).
Rect inputFieldBand(Rect r);

/// The type size for a field this tall: the inventory search's 13px at its
/// 33px, and 40% of the height above that, so a 40px login box is not left
/// holding a 33px box's text.
/// Get the input text size.
/// Time O(1), space O(1).
double inputTextSize(Rect r);

/// The run inputField paints `value` as, scrolled to keep the caret in the box
/// while the field is focused (an unfocused one shows its start, as a blurred
/// <input> does). Hit-test a field through this, with the look it is painted
/// in, never by measuring the value from the box's edge.
/// Get the input field run.
/// Time O(bytes), space O(bytes).
TextRun inputFieldRun(Rect r, const std::string& value, const TextFieldState& state,
                      InputLook look = InputLook::Standard, const InputPrefix* prefix = nullptr);

/// Where a field's prefix sits, as a press target: from the box's left edge
/// to halfway into the gap after the tag, the box's full height. Empty for a
/// look that lays no prefix out.
/// Get the input prefix bounds.
/// Time O(bytes), space O(bytes).
Rect inputPrefixBounds(Rect r, InputLook look, const InputPrefix* prefix);

/// The frame and the band, nothing else, for a field that lays out its own
/// contents (the skin studio's multiline editor). Returns the band.
/// Get the input field plate.
/// Time O(1), space O(1).
Rect inputFieldPlate(Canvas&, Rect r);

/// One single-line input, with its selection and a blinking caret when
/// focused. `state` carries the caret, the selection and the scroll; without
/// one the caret sits at the end. `masked` draws one '*' per byte and keeps
/// the caret at the end -- a selection over bullets is nothing worth showing.
/// The placeholder shows while the value is empty, focused or not, as an
/// <input>'s does.
/// Render the input field.
/// Time O(bytes + pixels), space O(bytes + pixels).
void inputField(Canvas&, Rect r, const std::string& value, const std::string& placeholder, bool focused,
                double timeSeconds, const TextFieldState* state = nullptr, bool masked = false,
                InputLook look = InputLook::Standard, const InputPrefix* prefix = nullptr);

/// Paints a field's selection highlight, under the text and inside `band` --
/// the field's content rect, which is what clips a scrolled selection to the
/// box. Draws nothing when there is no selection.
/// Render the selection highlight.
/// Time O(bytes), space O(bytes).
void selectionHighlight(Canvas&, const TextRun&, const TextSelection&, Rect band);

/// True when `point` is inside `r`. Here so every screen hit-tests the same way.
/// Test for a hit.
/// Time O(1), space O(1).
inline bool hit(Rect r, Vec2 point) {
    return r.contains(point);
}

/// The same, inclusive on all four edges. The browser's hit tests are written
/// `x >= left && x <= left + width`, where Rect::contains is half-open: on a
/// 48px button that is a whole row of pixels that looks clickable and is not.
/// An empty rect is never hit, so a zeroed placeholder -- a strip button
/// that is not shown, a loadout bar that is down -- cannot answer for the
/// corner it sits in.
/// Check the inside inclusive.
/// Time O(1), space O(1).
inline bool insideInclusive(Rect r, Vec2 point) {
    return r.w > 0 && r.h > 0 && point.x >= r.x && point.x <= r.right() && point.y >= r.y &&
           point.y <= r.bottom();
}

// ---------------------------------------------------------------------------
// Scratch layers
// ---------------------------------------------------------------------------

/// A whole-pixel box on a canvas's backing store.
struct LayerBox {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

/// Readies `layer` to take everything `frame` would have painted inside
/// `extent` (in `frame`'s current user units), so that endLayer can lay it
/// down as ONE see-through picture -- a stack of translucent pieces faded as
/// a whole, rather than each piece at that alpha over the one below it. The
/// layer draws in the very units the frame does: its transform is the frame's
/// less a WHOLE-pixel offset, so every edge, glyph and cached sprite lands on
/// the subpixel it would have landed on the frame, and the blit back is a
/// one-to-one copy. False when the box is off the frame altogether.
/// Start the layer.
/// Time O(1), space O(1).
bool beginLayer(Canvas& frame, std::unique_ptr<Canvas>& layer, Rect extent, LayerBox& box);

/// Lays what beginLayer readied onto the frame at `alpha`, pixel for pixel.
/// End the layer.
/// Time O(1), space O(1).
void endLayer(Canvas& frame, Canvas& layer, const LayerBox& box, double alpha);

/// beginLayer for a picture that is usually the same as last frame's.
///
/// On the web every offscreen surface REDRAWN in a frame costs a GPU flush of
/// its own, on top of the calls that paint it; blitting one that has not
/// changed is close to free. So the caller folds everything its picture is
/// made of into `contentKey`, and while that key -- together with the frame's
/// transform and the box, which this adds itself -- matches `paintedKey`, the
/// layer keeps what it holds: Keep, and the caller paints nothing and calls
/// blitLayer. Otherwise the layer is readied exactly as beginLayer readies it:
/// Paint, then the caller paints and calls endLayer. Off when the box is off
/// the frame. A layer the GPU-loss path dropped (null) is always repainted.
enum class LayerStart { Off, Paint, Keep };
// Start the kept layer.
// Time O(1), space O(1).
LayerStart beginKeptLayer(Canvas& frame, std::unique_ptr<Canvas>& layer, Rect extent, LayerBox& box,
                          std::uint64_t contentKey, std::uint64_t& paintedKey);

/// endLayer without the restore: lays a kept layer down as it stands.
/// Render the blit layer.
/// Time O(1), space O(1).
void blitLayer(Canvas& frame, Canvas& layer, const LayerBox& box, double alpha);

} // namespace flix::ui
