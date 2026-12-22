#pragma once
// The card and the buttons every menu is built from.
//
// A menu in this game is two things: a frame and the controls on it. Both used
// to be re-derived per panel -- seven copies of the same rounded-rect helper,
// three close crosses that differed only in their line cap, and four different
// answers to "what does a panel's edge look like". This file is the one answer.
//
// The frame is the PANEL CARD: a rounded rect in the border colour with the
// body inset into it, which is the shape the settings and guild panels were
// already drawing by hand. It is not a stroke. A stroke centres on the path,
// so half of it lands outside the card and the outer corner is cut to
// radius + width/2; the two-fill form keeps the outer radius intact and the
// border reads as a frame the body sits in rather than a line drawn over it.
//
// Nothing here holds state. Layout, hover and press are the caller's business,
// so hit-testing stays with the panel that owns the geometry.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>
#include <string>

#include "canvas.h"
#include "window.h"

#include "client/ui/draw.h"
#include "client/ui/menu_theme.h"
#include "shared/core/types.h"

namespace flix::ui {

// ---------------------------------------------------------------------------
// Shapes
// ---------------------------------------------------------------------------

/// Begins a rounded-rect path. Everything below is built from this; call it
/// directly when you need a clip or a stroke this file has no name for.
/// Round the path.
/// Time O(1), space O(1).
void roundPath(Canvas&, Rect, double radius);

// Fill the round.
// Time O(1), space O(1).
void fillRound(Canvas&, Rect, double radius, std::uint32_t rgb, double alpha = 1.0);
// Stroke the round.
// Time O(1), space O(1).
void strokeRound(Canvas&, Rect, double radius, std::uint32_t rgb, double width);

/// A filled five-point star about `centre`: its points `radius` out, its
/// notches at 0.45 of that, the first point straight up. What the shop and the
/// notifications draw where the shipped face has no star glyph to type.
/// Fill the star.
/// Time O(1), space O(1).
void fillStar(Canvas&, Vec2 centre, double radius, std::uint32_t rgb);

// ---------------------------------------------------------------------------
// The card
// ---------------------------------------------------------------------------

/// A CARD: a rounded rect in the border colour with a SQUARE body dropped into
/// it. The reference draws every panel this way -- one `round_rect` fill, then
/// a plain `ctx.rect()` for the body (Ui::Element::on_render) -- and that
/// square shoulder inside a soft outer corner is what makes the frame read as
/// a frame rather than as a second, smaller card.
///
/// Panels only. A button's face stays rounded (`inlaid` below): the reference
/// gives its controls one filled round_rect and a stroke, so nothing about
/// them has a square shoulder to match.
/// The frame is borderOf(fill).
/// Render the card frame.
/// Time O(1), space O(1).
void cardFrame(Canvas&, Rect, std::uint32_t fill, double borderWidth, double radius);

/// The two-fill treatment at an arbitrary size, for slots and buttons. Unlike
/// `cardFrame` the inner corner is ROUNDED, derived as `radius - 2`: this is
/// the controls' shape, and a square-shouldered chip at 20px tall reads as a
/// mis-drawn panel rather than as a button.
///
/// The rim is borderOf(fill). `face`, when given, paints the inside instead of
/// `fill` -- a hovered control lights its face while its rim holds still.
/// Build the inlaid.
/// Time O(1), space O(1).
void inlaid(Canvas&, Rect, std::uint32_t fill, double borderWidth, double radius, double alpha = 1.0,
            std::uint32_t face = 0xFFFFFFFFu);

/// THE panel frame: `cardFrame` at the inventory's border width and radius.
/// The tall list panels and the corner panels (settings, changelog,
/// notifications, leaderboard, skins, gallery, guild, account, debug and the
/// admin cards) all wear it, so every card in the game has the same edge. The
/// craft key's windows, the talents and the shop are florr's and draw florr's
/// rim instead (drawFlorrPanel, menus.h). Use it for the panel itself;
/// `inlaid` above is the button treatment, for the controls on it.
/// Render the panel card.
/// Time O(1), space O(1).
void panelCard(Canvas&, Rect, const PanelSkin&, double borderWidth = kMenuBorder,
               double radius = kMenuRadius);

/// The panel's centred title, and the instruction line under it. The tall list
/// panels use this one.
/// Format the panel title.
/// Time O(bytes + pixels), space O(bytes + pixels).
void panelTitle(Canvas&, Rect panel, const std::string& title, const std::string& subtitle = {});

/// The overlay panels put their heading in the top-left corner instead, at
/// 20px with a thin outline. Both live here so the two families of panel
/// cannot drift into three.
/// Render the panel heading.
/// Time O(bytes + pixels), space O(bytes + pixels).
void panelHeading(Canvas&, Rect panel, const std::string& title);

// ---------------------------------------------------------------------------
// Buttons
// ---------------------------------------------------------------------------

/// Where the close button sits in a panel of these bounds. Every panel that
/// hangs one off its own top-right corner uses this; the shop, whose header is
/// a plate inside the card, positions its own inside that plate.
/// Close the button rectangle.
/// Time O(1), space O(1).
Rect closeButtonRect(Rect panel);

/// Where a press CLOSES a panel of these bounds: closeButtonRect, and for a
/// finger the corner around it as well.
///
/// The button is 29 design units square, which is 21 CSS pixels on an iPad in
/// landscape and 13 on a phone -- a third to a half of the 44 a fingertip
/// needs, and the one control on every card a player reaches for without
/// looking. So a finger is given the card's whole corner: everything up to the
/// card's right and top edges (the padding the button sits in, which holds
/// nothing else on any card), and a little past the button's left edge, held
/// short enough to stay off the header pills that stand 17 units to its left
/// ("Refresh", "Mark All Read"). Never below it, where the scrolling cards'
/// lists begin. A mouse gets the button exactly, as before -- it can hit 29
/// units, and the hover it shows is drawn to them.
/// Close the button hit.
/// Time O(1), space O(1).
Rect closeButtonHit(Rect panel, const Window& window);

/// THE close button. One size, one pair of radii, one colour, one hover.
///
/// There is deliberately no skin, no radius and no size parameter: every panel
/// that took one grew its own dialect of this button -- a flat pill here, a
/// translucent plate there, a framed square somewhere else -- and the control a
/// player reaches for without looking ended up different on every card. Draw it
/// at `closeButtonRect` unless the panel's header genuinely is not the card's
/// corner, and size that rect kCloseSize either way.
/// Render the panel close.
/// Time O(bytes), space O(bytes).
void panelClose(Canvas&, Rect, bool hovered);

/// A flat rounded header button with a centred, unstroked label -- the pill
/// the overlay panels put in their top-right corner ("Refresh", "Mark All
/// Read"). No border and no outline on the text: it sits on a known panel
/// colour and an outline there reads as a second, heavier control.
/// Render the pill button.
/// Time O(bytes + pixels), space O(bytes + pixels).
void pillButton(Canvas&, Rect, const std::string& label, std::uint32_t fill, double textSize = 14.0);

/// The cross inside a close control, drawn rather than typed: the reference's
/// glyph is U+2715, which the bundled Ubuntu has no coverage for. The browser
/// falls back to a system face for it and this font would paint its .notdef
/// box instead.
///
/// `arm` is the half-diagonal, `width` the ink and `roundCap` the cap. The
/// weight is set by INK rather than by the glyph's apparent stroke: over a
/// 16x16 box the browser's cross covers 50.1px of white, so two round-capped
/// arms of 15.6px overlapping once solve to 1.6.
/// Close the cross.
/// Time O(bytes), space O(bytes).
void closeCross(Canvas&, Rect, double arm, double width, bool roundCap);

/// A small labelled button: the panel chrome's Switch, Craft, Reset, Refresh.
/// Its border is always borderOf(fill).
struct ChipStyle {
    std::uint32_t fill = kControlMid;
    std::uint32_t hoverFill = 0xFFFFFFFFu; ///< sentinel: lighten `fill` by 15%
    double radius = 5.0;
    double textSize = 13.0;
    bool enabled = true;
};
// Build the chip.
// Time O(bytes + pixels), space O(bytes + pixels).
void chip(Canvas&, Rect, const std::string& label, bool hovered, const ChipStyle& = {});

// ---------------------------------------------------------------------------
// Labels
// ---------------------------------------------------------------------------

/// Body text on a panel: white, outlined hard enough to read over a saturated
/// fill or a mob sprite, and never over-stroked at small sizes.
/// Get the label style.
/// Time O(1), space O(1).
TextStyle labelStyle(double size, std::uint32_t fill);

/// Stroke-then-fill text whose OUTLINE carries an alpha -- the forge's and the
/// oracle's labels, which are stroked at 60% where every other panel strokes
/// solid black. Always round-joined; see the definition.
/// Format the outlined text.
/// Time O(bytes + pixels), space O(bytes + pixels).
void outlinedText(Canvas&, const std::string& s, double x, double y, const TextStyle& style,
                  double strokeAlpha);

/// The bold, round-joined label style those two panels set every line in.
/// Get the panel label.
/// Time O(1), space O(1).
TextStyle panelLabel(double size, Align align, Baseline baseline);

} // namespace flix::ui
