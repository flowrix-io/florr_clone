// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/ui/mobile_controls.h"

#include <algorithm>
#include <cmath>

#include "client/ui/draw.h"
#include "client/ui/text.h"

namespace flix::ui {

namespace {

// Every measurement here is the browser build's own (src/graphics/
// mobile-controls.ts, in git history), times kTouchScale. The reference's
// value is kept beside it so the two can be read against each other: a retune
// is a change to the number on the left, never to the arithmetic.

/// Gap above the loadout bar's footprint that all the controls hang from.
constexpr double kBottomGap = 15.0 * kTouchScale;
/// The stick's centre, from the left edge. Past the bottom-left icon column
/// (which reaches x = 73) rather than at the natural margin + radius, so the
/// two do not overlap -- the reference shifts its own stick right for the same
/// reason.
constexpr double kStickCentreX = 150.0 * kTouchScale;
/// Extra lift, on top of the loadout bar's clearance.
///
/// The chat column is 195 units tall in the bottom-left corner, directly
/// behind the stick, and clearing the loadout bar alone still leaves the stick
/// standing on the transcript. It has to clear the column by its HIT radius
/// rather than its drawn one, or a press aimed at a line of chat lands in the
/// stick's slack and steers instead of selecting; 195 - 142.75 - 36 + 0.3 x
/// 132 is where that lands, and this is the next round number above it.
///
/// The reference lifts its own stick past its own chat box by 60 CSS pixels.
/// That the two agree is a coincidence of two different layouts -- what is
/// shared is the reason. The buttons need no lift at all: they are far enough
/// right to be clear of the column's width.
constexpr double kStickLift = 60.0;
constexpr double kStickRadius = 55.0 * kTouchScale;
constexpr double kKnobRadius = 26.0 * kTouchScale;
/// Fingers are imprecise and the stick is the control that must never be
/// missed, so it answers for a ring wider than it draws.
constexpr double kStickHitRadius = kStickRadius * 1.3;
/// As a fraction of the base radius. Under it the stick reads as centred.
constexpr double kStickDeadZone = 0.12;

constexpr double kAttackRadius = 46.0 * kTouchScale;
constexpr double kAttackMargin = 30.0 * kTouchScale;
constexpr double kRetractRadius = 34.0 * kTouchScale;
constexpr double kRetractGap = 16.0 * kTouchScale;
/// Not in the reference, which has no row swap: Retract's size and spacing,
/// since it stands next to Retract.
constexpr double kRowSwapRadius = kRetractRadius;
constexpr double kRowSwapGap = kRetractGap;
/// The buttons take presses slightly outside their face, for the same reason
/// the stick does.
constexpr double kButtonHitSlack = 1.2;

/// Clear air between the stick's answering ring and the nearest button's, and
/// between the stick and the bottom-left icon column (which reaches x = 73).
/// Only ever reached on a viewport too narrow to lay the three out at their
/// natural positions.
constexpr double kControlGap = 8.0;
constexpr double kIconColumnRight = 73.0;

constexpr double kRingWidth = 3.0 * kTouchScale;
constexpr double kGlyphWidth = 4.0 * kTouchScale;

// rgba(220,60,60) / rgba(255,120,120) and rgba(60,110,220) / rgba(120,170,255),
// which is what the reference fills and strokes the two buttons with.
constexpr std::uint32_t kAttackFill = 0xDC3C3Cu;
constexpr std::uint32_t kAttackRing = 0xFF7878u;
constexpr std::uint32_t kRetractFill = 0x3C6EDCu;
constexpr std::uint32_t kRetractRing = 0x78AAFFu;
// Ours. A purer yellow than the pattern above gives: the fill is laid over the
// grass at the same alpha as the others, which pulls it towards olive.
constexpr std::uint32_t kRowSwapFill = 0xFFD21Eu;
constexpr std::uint32_t kRowSwapRing = 0xFFE678u;

// Check whether the point lies within the bounds.
// Time O(1), space O(1).
bool within(Vec2 centre, double x, double y, double radius) {
    const double dx = x - centre.x;
    const double dy = y - centre.y;
    return dx * dx + dy * dy <= radius * radius;
}

// Build the circle.
// Time O(1), space O(1).
void circle(Canvas& canvas, Vec2 centre, double radius) {
    canvas.beginPath();
    canvas.arc(static_cast<float>(centre.x), static_cast<float>(centre.y), static_cast<float>(radius),
               0.0f, static_cast<float>(kTau));
}

} // namespace

// Lay out the mobile controls.
// Time O(1), space O(1).
void MobileControls::layout(int viewWidth, int viewHeight, double loadoutBarHeight,
                            double unitsPerPoint) {
    placed_ = true;

    // The screen's points against the phone's the constants above are written
    // for: 1 on an 800-point phone, about 0.6 on an iPad, a little over 0.4
    // on the 12.9" iPad Pro. Every control comes out at the reference's size
    // in CSS pixels -- the size a thumb is -- instead of at a phone's share of
    // the screen. A small phone's own conversion is above the ceiling (a
    // 667-point iPhone works out at 2.9) and stays at it: the clearances below
    // were tuned against 2.4, and a phone held sideways has the room it has.
    // The big ones (844 and 932 points across) come out a little under it --
    // at the reference's size, as a tablet does.
    const double touch = std::clamp(unitsPerPoint, kMinTouchScale, kTouchScale) / kTouchScale;

    // Everything shrinks together on a viewport too narrow to lay them all
    // out side by side -- a phone held upright, where the loadout bar does not
    // fit either and nothing about this HUD is happy. Shrinking is what is
    // left: the alternative is the stick sitting underneath a button, where
    // one finger lands on two controls and a hit test decides which one it
    // drives.
    //
    // The width a full-size row asks for, left to right: the icon column it
    // has to clear, air, the stick's answering ring, air, and everything from
    // the right edge in to the leftmost point the buttons answer for. The icon
    // column and the air stay their size at any scale, so they come off the
    // width before the rest is divided into what is left.
    constexpr double kFixed = kIconColumnRight + 2 * kControlGap;
    constexpr double kScaled = 2 * kStickHitRadius + kAttackMargin + 2 * kAttackRadius + kRetractGap +
                               2 * kRetractRadius + kRowSwapGap + kRowSwapRadius +
                               kRowSwapRadius * kButtonHitSlack;
    const double narrow = std::clamp((viewWidth - kFixed) / (kScaled * touch), 0.0, 1.0);
    scale_ = touch * narrow;

    // The lift is not part of the control: it is clearance over the chat
    // column, whose height is the HUD's and does not shrink with the
    // controls, so only the narrow-viewport shrink applies to it. Scaled by
    // `touch` as well, a tablet's smaller stick would have dropped its
    // answering ring onto the transcript.
    const double bottom = viewHeight - loadoutBarHeight - kBottomGap * scale_;
    stickCentre_ = {kStickCentreX * scale_, bottom - kStickRadius * scale_ - kStickLift * narrow};
    attackCentre_ = {viewWidth - (kAttackMargin + kAttackRadius) * scale_,
                     bottom - kAttackRadius * scale_};
    retractCentre_ = {attackCentre_.x - (kAttackRadius + kRetractGap + kRetractRadius) * scale_,
                      attackCentre_.y};
    rowSwapCentre_ = {retractCentre_.x - (kRetractRadius + kRowSwapGap + kRowSwapRadius) * scale_,
                      attackCentre_.y};

    // The stick's own x is a fraction of the design width rather than of this
    // window's, so a narrow one has to place it against the room that is
    // actually left instead. Down to a floor that keeps it off the icons.
    const double roomFor =
        rowSwapCentre_.x - (kRowSwapRadius * kButtonHitSlack + kStickHitRadius) * scale_ - kControlGap;
    const double floorX = kIconColumnRight + kControlGap + kStickHitRadius * scale_;
    stickCentre_.x = std::min(stickCentre_.x, std::max(floorX, roomFor));
}

// Check whether the shot hits its target.
// Time O(1), space O(1).
bool MobileControls::hits(double x, double y) const {
    if (!placed_) return false;
    return within(stickCentre_, x, y, kStickHitRadius * scale_) ||
           within(attackCentre_, x, y, kAttackRadius * kButtonHitSlack * scale_) ||
           within(retractCentre_, x, y, kRetractRadius * kButtonHitSlack * scale_) ||
           within(rowSwapCentre_, x, y, kRowSwapRadius * kButtonHitSlack * scale_);
}

// Check whether the target is within reach.
// Time O(1), space O(1).
bool MobileControls::reaches(const Rect& area) const {
    if (!placed_) return false;
    // A circle reaches a rectangle when the rectangle's nearest point to its
    // centre is inside it.
    // Get the touches.
    // Callback time O(1), space O(1).
    const auto touches = [&area](Vec2 centre, double radius) {
        return within(centre, clamp(centre.x, area.x, area.right()),
                      clamp(centre.y, area.y, area.bottom()), radius);
    };
    return touches(stickCentre_, kStickHitRadius * scale_) ||
           touches(attackCentre_, kAttackRadius * kButtonHitSlack * scale_) ||
           touches(retractCentre_, kRetractRadius * kButtonHitSlack * scale_) ||
           touches(rowSwapCentre_, kRowSwapRadius * kButtonHitSlack * scale_);
}

// Update the mobile controls.
// Time O(events), space O(1).
void MobileControls::update(const std::vector<TouchEvent>& events) {
    if (!placed_) return;
    for (const TouchEvent& event : events) {
        const TouchPoint& point = event.point;
        switch (event.phase) {
            case TouchPhase::Began:
                // First free control the finger is over, in the reference's
                // own order. A finger that lands on a control already held
                // belongs to nothing: the second thumb on one button is not a
                // second press of it.
                if (!stick_.held && within(stickCentre_, point.x, point.y, kStickHitRadius * scale_)) {
                    stick_ = {point.id, true};
                    moveKnob(point.x, point.y);
                } else if (!attack_.held && within(attackCentre_, point.x, point.y,
                                                   kAttackRadius * kButtonHitSlack * scale_)) {
                    attack_ = {point.id, true};
                } else if (!retract_.held && within(retractCentre_, point.x, point.y,
                                                    kRetractRadius * kButtonHitSlack * scale_)) {
                    retract_ = {point.id, true};
                } else if (!rowSwap_.held && within(rowSwapCentre_, point.x, point.y,
                                                    kRowSwapRadius * kButtonHitSlack * scale_)) {
                    rowSwap_ = {point.id, true};
                    rowSwapHeldSeconds_ = 0;
                }
                break;

            case TouchPhase::Moved:
                // Only the stick follows a finger. A thumb that slides off a
                // button keeps holding it, which is what a thumb resting on a
                // fire button does all game.
                if (stick_.is(point.id)) moveKnob(point.x, point.y);
                break;

            case TouchPhase::Ended:
                if (stick_.is(point.id)) {
                    stick_.held = false;
                    knob_ = {0, 0};
                }
                if (attack_.is(point.id)) attack_.held = false;
                if (retract_.is(point.id)) retract_.held = false;
                if (rowSwap_.is(point.id)) {
                    if (!rowSwapLongPressed()) rowSwapQueued_ = true;
                    rowSwap_.held = false;
                }
                break;
        }
    }
}

// Release the lost.
// Time O(entities), space O(1).
void MobileControls::releaseLost(const std::vector<TouchPoint>& live) {
    // Check whether the control is pressed.
    // Callback time O(entities), space O(1).
    const auto down = [&](const Contact& contact) {
        if (!contact.held) return true;
        for (const TouchPoint& point : live) {
            if (point.id == contact.id) return true;
        }
        return false;
    };
    if (!down(stick_)) {
        stick_.held = false;
        knob_ = {0, 0};
    }
    if (!down(attack_)) attack_.held = false;
    if (!down(retract_)) retract_.held = false;
    if (!down(rowSwap_)) rowSwap_.held = false;
}

// Advance the mobile controls.
// Time O(1), space O(1).
void MobileControls::advance(double dt) {
    if (rowSwap_.held) rowSwapHeldSeconds_ += dt;
}

// Reset the mobile controls.
// Time O(1), space O(1).
void MobileControls::reset() {
    stick_.held = false;
    attack_.held = false;
    retract_.held = false;
    rowSwap_.held = false;
    rowSwapQueued_ = false;
    knob_ = {0, 0};
}

// Take the row swap.
// Time O(1), space O(1).
bool MobileControls::takeRowSwap() {
    const bool queued = rowSwapQueued_;
    rowSwapQueued_ = false;
    return queued;
}

// Move the knob.
// Time O(1), space O(1).
void MobileControls::moveKnob(double x, double y) {
    const Vec2 offset{x - stickCentre_.x, y - stickCentre_.y};
    const double distance = offset.length();
    // Past the base the knob stops at the rim and the direction goes on
    // turning: a thumb that overshoots is still steering, not letting go.
    const double base = kStickRadius * scale_;
    knob_ = distance <= base ? offset : offset * (base / distance);
}

// Check the movement stick.
// Time O(1), space O(1).
bool MobileControls::stick(Stick& out) const {
    if (!stick_.held) return false;
    const double distance = knob_.length();
    const double base = kStickRadius * scale_;
    if (distance <= base * kStickDeadZone) return false;
    out.direction = knob_ * (1.0 / distance);
    out.magnitude = std::min(1.0, distance / base);
    return true;
}

// Render the mobile controls.
// Time O(bytes + pixels), space O(bytes + pixels).
void MobileControls::draw(Canvas& canvas) const {
    canvas.save();
    canvas.setLineCap("round");
    canvas.setLineJoin("round");

    // --- the stick ---------------------------------------------------------
    circle(canvas, stickCentre_, kStickRadius * scale_);
    setFill(canvas, kPaper, 0.15);
    canvas.fill();
    canvas.setLineWidth(static_cast<float>(kRingWidth * scale_));
    setStroke(canvas, kPaper, 0.35);
    canvas.stroke();

    circle(canvas, {stickCentre_.x + knob_.x, stickCentre_.y + knob_.y}, kKnobRadius * scale_);
    setFill(canvas, kPaper, stick_.held ? 0.55 : 0.4);
    canvas.fill();

    // --- the buttons -------------------------------------------------------
    // Render a button.
    // Callback time O(1), space O(1).
    const auto button = [&](Vec2 centre, double radius, std::uint32_t fill, std::uint32_t ring,
                            bool pressed) {
        circle(canvas, centre, radius);
        setFill(canvas, fill, 0.55);
        canvas.fill();
        canvas.setLineWidth(static_cast<float>(kRingWidth * scale_));
        setStroke(canvas, ring, 0.9);
        canvas.stroke();
        // A press is a wash over the face, not a different fill: the button
        // has to stay the colour it was while a thumb is covering most of it.
        if (!pressed) return;
        circle(canvas, centre, radius);
        setFill(canvas, kPaper, 0.25);
        canvas.fill();
    };

    button(attackCentre_, kAttackRadius * scale_, kAttackFill, kAttackRing, attackPressed());
    button(retractCentre_, kRetractRadius * scale_, kRetractFill, kRetractRing, retractPressed());
    button(rowSwapCentre_, kRowSwapRadius * scale_, kRowSwapFill, kRowSwapRing, rowSwapPressed());

    canvas.setLineWidth(static_cast<float>(kGlyphWidth * scale_));
    setStroke(canvas, kPaper, 0.9);

    if (adminCursor_) {
        TextStyle style;
        style.align = Align::Centre;
        style.size = 24 * scale_;
        text(canvas, "KILL", attackCentre_.x, attackCentre_.y, style);
        text(canvas, "TP", retractCentre_.x, retractCentre_.y, style);
    } else {
        // Attack: eight spokes flying outward, which is petals extending.
        const double burst = kAttackRadius * scale_ * 0.5;
        canvas.beginPath();
        for (int i = 0; i < 8; ++i) {
            const double angle = (i / 8.0) * kTau;
            canvas.moveTo(static_cast<float>(attackCentre_.x + std::cos(angle) * burst * 0.35),
                          static_cast<float>(attackCentre_.y + std::sin(angle) * burst * 0.35));
            canvas.lineTo(static_cast<float>(attackCentre_.x + std::cos(angle) * burst),
                          static_cast<float>(attackCentre_.y + std::sin(angle) * burst));
        }
        canvas.stroke();

        // Retract: two chevrons pointing at each other.
        const double chevron = kRetractRadius * scale_ * 0.5;
        canvas.beginPath();
        for (const double side : {-1.0, 1.0}) {
            canvas.moveTo(static_cast<float>(retractCentre_.x + side * chevron),
                          static_cast<float>(retractCentre_.y - chevron * 0.6));
            canvas.lineTo(static_cast<float>(retractCentre_.x + side * chevron * 0.3),
                          static_cast<float>(retractCentre_.y));
            canvas.lineTo(static_cast<float>(retractCentre_.x + side * chevron),
                          static_cast<float>(retractCentre_.y + chevron * 0.6));
        }
        canvas.stroke();
    }

    // Row swap: an arrow up beside an arrow down, the two rows trading places.
    const double arrow = kRowSwapRadius * scale_ * 0.5;
    const double head = arrow * 0.45;
    canvas.beginPath();
    for (const double side : {-1.0, 1.0}) {
        const double x = rowSwapCentre_.x + side * arrow * 0.5;
        const double tip = rowSwapCentre_.y + side * arrow;
        canvas.moveTo(static_cast<float>(x), static_cast<float>(rowSwapCentre_.y - side * arrow));
        canvas.lineTo(static_cast<float>(x), static_cast<float>(tip));
        canvas.moveTo(static_cast<float>(x - head), static_cast<float>(tip - side * head));
        canvas.lineTo(static_cast<float>(x), static_cast<float>(tip));
        canvas.lineTo(static_cast<float>(x + head), static_cast<float>(tip - side * head));
    }
    canvas.stroke();

    canvas.restore();
}

} // namespace flix::ui
