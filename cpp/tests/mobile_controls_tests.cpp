// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include "client/ui/menus.h"
#include "client/ui/mobile_controls.h"

#include <vector>

using namespace flix;
using namespace flix::ui;

// The touch HUD: which finger owns which control, what the stick reports, and
// where they all land.
//
// None of this needs a window. The controls take a stream of contacts and a
// viewport and answer in world terms -- which is the whole reason they are a
// class and not three blocks inside App: a stick that binds the wrong finger
// steers a flower that nobody is touching, and that is not something a
// screenshot would show.

namespace {

// A phone in landscape, as the design space sees it: the long axis fixes the
// scale, so the viewport is the full design width and rather less than its
// height. See Window's scaling note.
constexpr int kPhoneWidth = 1920;
constexpr int kPhoneHeight = 887;

// Create a touch event for the start of a gesture.
// Time O(1), space O(1).
TouchEvent began(std::int64_t id, double x, double y) {
    return {TouchPhase::Began, TouchPoint{id, static_cast<float>(x), static_cast<float>(y)}};
}
// Get the moved.
// Time O(1), space O(1).
TouchEvent moved(std::int64_t id, double x, double y) {
    return {TouchPhase::Moved, TouchPoint{id, static_cast<float>(x), static_cast<float>(y)}};
}
// Check whether the session has ended.
// Time O(1), space O(1).
TouchEvent ended(std::int64_t id, double x, double y) {
    return {TouchPhase::Ended, TouchPoint{id, static_cast<float>(x), static_cast<float>(y)}};
}

/// A laid-out set of controls, plus where each of them is. The
/// centres are not published -- nothing outside the class needs them -- so
/// they are found the way a finger does, by asking what answers.
struct Fixture {
    MobileControls controls;

    // Initialize the test fixture.
    // Time O(1), space O(1).
    Fixture() { controls.layout(kPhoneWidth, kPhoneHeight, inGameLoadoutBarHeight()); }

    // Feed the test fixture.
    // Time O(events), space O(1).
    void feed(std::vector<TouchEvent> events) { controls.update(events); }
};

/// Every point the controls answer for, on a coarse grid. Used by the layout
/// invariant below, which is about the region rather than the centres.
/// Hit the points.
/// Time O(1), space O(1) (amortized).
std::vector<Vec2> hitPoints(const MobileControls& controls) {
    std::vector<Vec2> points;
    for (double y = 0; y < kPhoneHeight; y += 2.0) {
        for (double x = 0; x < kPhoneWidth; x += 2.0) {
            if (controls.hits(x, y)) points.push_back({x, y});
        }
    }
    return points;
}

} // namespace

// Check that controls that have never been laid out claim nothing.
// Time O(1), space O(1).
TEST(controls_that_have_never_been_laid_out_claim_nothing) {
    // The claim handler is asked about a contact before the first frame has
    // placed anything. Unplaced controls sit at the origin, and one that
    // answered from there would swallow every touch in the corner.
    const MobileControls fresh;
    CHECK(!fresh.hits(0, 0));
    CHECK(!fresh.hits(10, 10));
}

// Check that the stick reports the direction it is pushed and how far.
// Time O(events), space O(1).
TEST(the_stick_reports_the_direction_it_is_pushed_and_how_far) {
    Fixture f;
    const Vec2 centre = f.controls.stickCentre();
    CHECK(centre.x > 0);

    f.feed({began(1, centre.x, centre.y)});
    MobileControls::Stick stick;
    // Dead centre is not a direction.
    CHECK(!f.controls.stick(stick));

    // Straight right, half the base radius. The radius is not published, so
    // the push is measured by what comes back rather than asserted against a
    // constant: a half-deflection is what "less than full speed" means.
    f.feed({moved(1, centre.x + 40.0, centre.y)});
    CHECK(f.controls.stick(stick));
    CHECK_NEAR(stick.direction.x, 1.0, 1e-5);
    CHECK_NEAR(stick.direction.y, 0.0, 1e-5);
    CHECK(stick.magnitude > 0.0);
    CHECK(stick.magnitude < 1.0);

    // Far outside the base: the direction goes on turning and the speed stops
    // at full, which is what a thumb that overshoots has to mean.
    f.feed({moved(1, centre.x, centre.y - 5000.0)});
    CHECK(f.controls.stick(stick));
    CHECK_NEAR(stick.direction.x, 0.0, 1e-5);
    CHECK_NEAR(stick.direction.y, -1.0, 1e-5);
    CHECK_NEAR(stick.magnitude, 1.0, 1e-5);
}

// Check that a nudge inside the dead zone is not a push.
// Time O(events), space O(1).
TEST(a_nudge_inside_the_dead_zone_is_not_a_push) {
    Fixture f;
    const Vec2 centre = f.controls.stickCentre();
    f.feed({began(1, centre.x, centre.y), moved(1, centre.x + 2.0, centre.y + 2.0)});
    MobileControls::Stick stick;
    CHECK(!f.controls.stick(stick));
}

// Check that lifting the stick recentres it.
// Time O(events), space O(1).
TEST(lifting_the_stick_recentres_it) {
    Fixture f;
    const Vec2 centre = f.controls.stickCentre();
    f.feed({began(1, centre.x, centre.y), moved(1, centre.x + 60.0, centre.y)});
    MobileControls::Stick stick;
    CHECK(f.controls.stick(stick));
    f.feed({ended(1, centre.x + 60.0, centre.y)});
    // Not merely "no longer held": a stick that kept its deflection would
    // steer again the moment the next finger landed on it.
    CHECK(!f.controls.stick(stick));
    f.feed({began(2, centre.x, centre.y)});
    CHECK(!f.controls.stick(stick));
}

// Check that the stick follows only the finger that took it.
// Time O(events), space O(1).
TEST(the_stick_follows_only_the_finger_that_took_it) {
    Fixture f;
    const Vec2 centre = f.controls.stickCentre();
    f.feed({began(1, centre.x, centre.y), moved(1, centre.x + 60.0, centre.y)});

    // Another finger dragging across the screen -- over the stick, even --
    // says nothing about where the stick is pushed.
    f.feed({moved(2, centre.x, centre.y - 60.0)});
    MobileControls::Stick stick;
    CHECK(f.controls.stick(stick));
    CHECK_NEAR(stick.direction.x, 1.0, 1e-5);

    // And its lift releases nothing.
    f.feed({ended(2, centre.x, centre.y)});
    CHECK(f.controls.stick(stick));
}

// Check that the attack button is held for as long as the finger is down.
// Time O(events), space O(1).
TEST(the_attack_button_is_held_for_as_long_as_the_finger_is_down) {
    Fixture f;
    const Vec2 centre = f.controls.attackCentre();
    CHECK(!f.controls.attackPressed());

    f.feed({began(7, centre.x, centre.y)});
    CHECK(f.controls.attackPressed());
    CHECK(!f.controls.retractPressed());

    // A thumb resting on a fire button drifts. It is still holding it.
    f.feed({moved(7, centre.x + 200.0, centre.y + 200.0)});
    CHECK(f.controls.attackPressed());

    f.feed({ended(7, centre.x + 200.0, centre.y + 200.0)});
    CHECK(!f.controls.attackPressed());
}

// Check that the stick and a button are held by two fingers at once.
// Time O(events), space O(1).
TEST(the_stick_and_a_button_are_held_by_two_fingers_at_once) {
    // The whole reason the raw touch stream exists rather than the mirrored
    // pointer: one mouse cannot be steering and firing at the same time.
    Fixture f;
    const Vec2 stickAt = f.controls.stickCentre();
    const Vec2 attackAt = f.controls.attackCentre();

    f.feed({began(1, stickAt.x, stickAt.y), began(2, attackAt.x, attackAt.y),
            moved(1, stickAt.x - 60.0, stickAt.y)});

    MobileControls::Stick stick;
    CHECK(f.controls.stick(stick));
    CHECK_NEAR(stick.direction.x, -1.0, 1e-5);
    CHECK(f.controls.attackPressed());
}

// Check that a second finger on a held control is not a second press.
// Time O(events), space O(1).
TEST(a_second_finger_on_a_held_control_is_not_a_second_press) {
    Fixture f;
    const Vec2 attackAt = f.controls.attackCentre();
    f.feed({began(1, attackAt.x, attackAt.y), began(2, attackAt.x, attackAt.y)});
    CHECK(f.controls.attackPressed());

    // The first finger's lift releases the button, because it is the one that
    // took it. If the second had also been bound to it, this would still read
    // as pressed and the petals would stay out forever.
    f.feed({ended(1, attackAt.x, attackAt.y)});
    CHECK(!f.controls.attackPressed());
}

// Check that reset drops every contact.
// Time O(events), space O(1).
TEST(reset_drops_every_contact) {
    Fixture f;
    const Vec2 stickAt = f.controls.stickCentre();
    const Vec2 attackAt = f.controls.attackCentre();
    f.feed({began(1, stickAt.x, stickAt.y), moved(1, stickAt.x + 60.0, stickAt.y),
            began(2, attackAt.x, attackAt.y)});

    f.controls.reset();
    MobileControls::Stick stick;
    CHECK(!f.controls.stick(stick));
    CHECK(!f.controls.attackPressed());
    CHECK(!f.controls.retractPressed());
}

// Check that the row swap button stands to the left of retract.
// Time O(1), space O(1).
TEST(the_row_swap_button_stands_to_the_left_of_retract) {
    Fixture f;
    const Vec2 retract = f.controls.retractCentre();
    const Vec2 rowSwap = f.controls.rowSwapCentre();
    CHECK(rowSwap.x < retract.x);
    CHECK(rowSwap.x > f.controls.stickCentre().x);
    CHECK_NEAR(rowSwap.y, retract.y, 1e-9);
}

// Check that a tap of the row swap button is one swap on the lift.
// Time O(events), space O(1).
TEST(a_tap_of_the_row_swap_button_is_one_swap_on_the_lift) {
    Fixture f;
    const Vec2 at = f.controls.rowSwapCentre();
    CHECK(!f.controls.takeRowSwap());

    f.feed({began(1, at.x, at.y)});
    CHECK(f.controls.rowSwapPressed());
    CHECK(!f.controls.attackPressed());
    CHECK(!f.controls.retractPressed());
    CHECK(!f.controls.takeRowSwap());

    // Drifting, and another finger landing on the held button, press nothing.
    f.feed({moved(1, at.x + 200.0, at.y), began(2, at.x, at.y)});
    f.feed({ended(2, at.x, at.y)});
    CHECK(f.controls.rowSwapPressed());
    CHECK(!f.controls.takeRowSwap());

    // Only the finger that took it lets go of it, and that is the swap.
    f.feed({ended(1, at.x + 200.0, at.y)});
    CHECK(!f.controls.rowSwapPressed());
    CHECK(f.controls.takeRowSwap());
    CHECK(!f.controls.takeRowSwap());
}

// Check that a held row swap button is a long press and swaps nothing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_held_row_swap_button_is_a_long_press_and_swaps_nothing) {
    Fixture f;
    const Vec2 at = f.controls.rowSwapCentre();
    f.feed({began(1, at.x, at.y)});
    f.controls.advance(0.9);
    CHECK(!f.controls.rowSwapLongPressed());
    f.controls.advance(0.2);
    CHECK(f.controls.rowSwapLongPressed());

    f.feed({ended(1, at.x, at.y)});
    CHECK(!f.controls.rowSwapLongPressed());
    CHECK(!f.controls.takeRowSwap());

    // The next press is timed from nothing.
    f.feed({began(2, at.x, at.y)});
    CHECK(!f.controls.rowSwapLongPressed());
    f.feed({ended(2, at.x, at.y)});
    CHECK(f.controls.takeRowSwap());
}

// Check that reset drops a row swap nothing has acted on.
// Time O(events), space O(1).
TEST(reset_drops_a_row_swap_nothing_has_acted_on) {
    // A tap from the frame a panel opened must not swap the rows behind it.
    Fixture f;
    const Vec2 at = f.controls.rowSwapCentre();
    f.feed({began(1, at.x, at.y), ended(1, at.x, at.y)});
    f.controls.reset();
    CHECK(!f.controls.takeRowSwap());

    f.feed({began(2, at.x, at.y)});
    f.controls.reset();
    f.feed({ended(2, at.x, at.y)});
    CHECK(!f.controls.rowSwapPressed());
    CHECK(!f.controls.takeRowSwap());
}

// Check that the controls sit clear of the HUD they share the bottom of the screen with.
// Time O(controls), space O(1).
TEST(the_controls_sit_clear_of_the_hud_they_share_the_bottom_of_the_screen_with) {
    // The three things already anchored to the bottom of a game: the loadout
    // bar across the middle, the icon column at x <= 73, and the chat column
    // from x = 115 to 385 in the last 195 units of height. A control that
    // overlapped any of them would take that element's taps.
    Fixture f;
    const double chatTop = kPhoneHeight - 195.0;
    const double barTop = kPhoneHeight - inGameLoadoutBarHeight();

    for (const Vec2& p : hitPoints(f.controls)) {
        CHECK(p.x > 73.0);                         // the icon column
        CHECK(!(p.y >= chatTop && p.x <= 385.0));  // the chat column
        CHECK(p.y < barTop);                       // the loadout bar
    }
}

// Check that every point the controls answer for belongs to exactly one of them.
// Time O(width * events), space O(1).
TEST(every_point_the_controls_answer_for_belongs_to_exactly_one_of_them) {
    // The invariant a narrow viewport threatens: a phone held upright has no
    // room for the three side by side at full size, and controls that simply
    // kept their sizes would overlap -- a finger landing in the overlap would
    // drive whichever the hit test happened to check first, which is not a
    // control anybody can use. Everything shrinks together instead.
    //
    // Stated behaviourally rather than as a distance, because the radii are
    // the class's own business: press every point the controls claim, and
    // exactly one of them has to answer. One finger alone can only ever take
    // one control, so a second lands on the same point while the first holds
    // it: a control that also covered the point would take that finger.
    for (const int width : {kPhoneWidth, 720, 499}) {
        MobileControls controls;
        controls.layout(width, width == kPhoneWidth ? kPhoneHeight : 1080,
                        inGameLoadoutBarHeight());
        int probed = 0;
        for (double y = 0; y < 1080; y += 6.0) {
            for (double x = 0; x < width; x += 6.0) {
                if (!controls.hits(x, y)) continue;
                ++probed;
                controls.reset();
                // Dragged well off the point after landing, so a contact the
                // stick took reads as deflected however close to its centre it
                // arrived. A button ignores the move and stays held.
                controls.update({began(1, x, y), moved(1, x + 4000.0, y), began(2, x, y)});
                MobileControls::Stick stick;
                const int answered = (controls.stick(stick) ? 1 : 0) +
                                     (controls.attackPressed() ? 1 : 0) +
                                     (controls.retractPressed() ? 1 : 0) +
                                     (controls.rowSwapPressed() ? 1 : 0);
                CHECK(answered == 1);
            }
        }
        CHECK(probed > 100);
    }
}

// Check that a landscape viewport is laid out at full size.
// Time O(1), space O(1).
TEST(a_landscape_viewport_is_laid_out_at_full_size) {
    // The shrink is for the case that cannot be laid out, and must not touch
    // the one that can: every landscape window has the room.
    MobileControls controls;
    controls.layout(kPhoneWidth, kPhoneHeight, inGameLoadoutBarHeight());
    CHECK_NEAR(controls.stickCentre().x, 150.0 * 2.4, 1e-9);
    CHECK_NEAR(controls.attackCentre().x, kPhoneWidth - (30.0 + 46.0) * 2.4, 1e-9);
}

// Check that an unchosen touch setting is the devices to answer.
// Time O(1), space O(1).
TEST(an_unchosen_touch_setting_is_the_devices_to_answer) {
    ClientSettings settings;
    CHECK(!settings.requestMobileChosen);
    CHECK(settings.touchControlsWanted(true));
    CHECK(!settings.touchControlsWanted(false));

    // Once the player has said, the device stops being asked -- in either
    // direction. A phone player who turned them off keeps them off.
    settings.requestMobileChosen = true;
    settings.requestMobile = false;
    CHECK(!settings.touchControlsWanted(true));
    settings.requestMobile = true;
    CHECK(settings.touchControlsWanted(false));
}

// Check that admin touch cursor tracks world finger independently of controls.
// Time O(T), space O(S) (including update()).
TEST(admin_touch_cursor_tracks_world_finger_independently_of_controls) {
    TouchCursor cursor;
    // Get the world.
    // Callback time O(1), space O(1).
    const auto world = [](Vec2 at) { return at.x > 500; };
    cursor.update({began(1,100,100), began(2,800,300)}, world);
    CHECK(cursor.held());
    CHECK_NEAR(cursor.position().x,800,0.001);
    cursor.update({moved(1,700,600), began(3,900,600), moved(2,850,350), ended(1,700,600)},world);
    CHECK(cursor.held());
    CHECK_NEAR(cursor.position().x,850,0.001);
    CHECK_NEAR(cursor.position().y,350,0.001);
    cursor.update({ended(2,860,360)},world);
    CHECK(!cursor.held());
    CHECK(cursor.hasPointer());
    CHECK_NEAR(cursor.position().x,860,0.001);
    cursor.reset();
    cursor.update({moved(3,1000,600)},world);
    CHECK(!cursor.held());
    CHECK(!cursor.hasPointer());
}

// --- tablets ------------------------------------------------------------------
//
// The constants are the reference's CSS pixels times a phone's design units
// per CSS pixel. A tablet has fewer units to the pixel, and its controls are
// laid out in its own: the same size under the thumb as the reference drew
// them, rather than the same share of a much larger screen.

namespace {

/// An iPad in landscape (1024x768 points): the long axis fixes the scale at
/// 768/1080 points per unit, so the viewport is 1440 units wide and a point is
/// 1.406 units.
constexpr int kTabletWidth = 1440;
constexpr int kTabletHeight = 1080;
constexpr double kTabletUnitsPerPoint = 1080.0 / 768.0;

} // namespace

// Check that a tablet lays its controls out in its own points.
// Time O(events), space O(1).
TEST(a_tablet_lays_its_controls_out_in_its_own_points) {
    MobileControls phone;
    phone.layout(kPhoneWidth, kPhoneHeight, inGameLoadoutBarHeight());
    MobileControls tablet;
    tablet.layout(kTabletWidth, kTabletHeight, inGameLoadoutBarHeight(), kTabletUnitsPerPoint);

    // The stick sits the reference's 150 CSS pixels in, converted with the
    // tablet's own ratio -- not the phone's 360 units, which on an iPad was a
    // third of the way to the middle of the screen.
    CHECK_NEAR(tablet.stickCentre().x, 150.0 * kTabletUnitsPerPoint, 1e-9);
    CHECK_NEAR(tablet.attackCentre().x,
               kTabletWidth - (30.0 + 46.0) * kTabletUnitsPerPoint, 1e-9);
    // Smaller in design units, which is the point.
    CHECK(tablet.stickCentre().x < phone.stickCentre().x);

    // The stick still steers the way it does on a phone: a full push is a
    // full-speed walk, and the base it is measured against is the smaller one.
    const Vec2 centre = tablet.stickCentre();
    tablet.update({began(1, centre.x, centre.y),
                   moved(1, centre.x + 55.0 * kTabletUnitsPerPoint, centre.y)});
    MobileControls::Stick stick;
    CHECK(tablet.stick(stick));
    CHECK_NEAR(stick.magnitude, 1.0, 1e-6);
}

// Check that a phone past the ceiling keeps the layout it was tuned for.
// Time O(1), space O(1).
TEST(a_phone_past_the_ceiling_keeps_the_layout_it_was_tuned_for) {
    // A 667-point iPhone works out at 2.9 units a point. The clearances were
    // measured at 2.4, and the phone gets exactly that layout.
    MobileControls tuned;
    tuned.layout(kPhoneWidth, kPhoneHeight, inGameLoadoutBarHeight());
    MobileControls small;
    small.layout(kPhoneWidth, kPhoneHeight, inGameLoadoutBarHeight(), 1920.0 / 667.0);
    CHECK_NEAR(small.stickCentre().x, tuned.stickCentre().x, 1e-9);
    CHECK_NEAR(small.stickCentre().y, tuned.stickCentre().y, 1e-9);
    CHECK_NEAR(small.attackCentre().x, tuned.attackCentre().x, 1e-9);
}

// Check that tablet controls sit clear of the HUD in either orientation.
// Time O(height * width + T), space O(1) (including update()).
TEST(tablet_controls_sit_clear_of_the_hud_in_either_orientation) {
    // The same three neighbours as on a phone: the icon column, the chat
    // column and the loadout bar. The stick is smaller here, and its lift
    // over the chat column must not have shrunk with it. Landscape and
    // upright (768x1024 points: an 810-unit viewport at 1.05 units a point),
    // and the 12.9" iPad Pro, where a point is barely more than a unit.
    struct Screen { int width; int height; double unitsPerPoint; };
    for (const Screen screen : {Screen{kTabletWidth, kTabletHeight, kTabletUnitsPerPoint},
                                Screen{810, 1080, 1080.0 / 1024.0},
                                Screen{1440, 1080, 1080.0 / 1024.0}}) {
        MobileControls controls;
        controls.layout(screen.width, screen.height, inGameLoadoutBarHeight(),
                        screen.unitsPerPoint);
        const double chatTop = screen.height - 195.0;
        const double barTop = screen.height - inGameLoadoutBarHeight();
        int probed = 0;
        for (double y = 0; y < screen.height; y += 3.0) {
            for (double x = 0; x < screen.width; x += 3.0) {
                if (!controls.hits(x, y)) continue;
                ++probed;
                CHECK(x > 73.0);
                CHECK(!(y >= chatTop && x <= 385.0));
                CHECK(y < barTop);

                controls.reset();
                controls.update({began(1, x, y), moved(1, x + 4000.0, y), began(2, x, y)});
                MobileControls::Stick stick;
                const int answered = (controls.stick(stick) ? 1 : 0) +
                                     (controls.attackPressed() ? 1 : 0) +
                                     (controls.retractPressed() ? 1 : 0) +
                                     (controls.rowSwapPressed() ? 1 : 0);
                CHECK(answered == 1);
            }
        }
        CHECK(probed > 100);
    }
}

// Check that a finger the window lost without an end lets go of its control.
// Time O(T), space O(S) (including feed() and releaseLost()).
TEST(a_finger_the_window_lost_without_an_end_lets_go_of_its_control) {
    // The page lost focus with the stick pushed and attack held: the window
    // dropped both contacts from its live set, and no end event came. The
    // controls must not go on walking and firing.
    Fixture f;
    const Vec2 stickAt = f.controls.stickCentre();
    const Vec2 attackAt = f.controls.attackCentre();
    f.feed({began(1, stickAt.x, stickAt.y), moved(1, stickAt.x + 80.0, stickAt.y),
            began(2, attackAt.x, attackAt.y)});
    MobileControls::Stick stick;
    CHECK(f.controls.stick(stick));
    CHECK(f.controls.attackPressed());

    // Still down: nothing changes.
    f.controls.releaseLost({TouchPoint{1, 0, 0}, TouchPoint{2, 0, 0}});
    CHECK(f.controls.stick(stick));
    CHECK(f.controls.attackPressed());

    // Only the attack finger is left.
    f.controls.releaseLost({TouchPoint{2, 0, 0}});
    CHECK(!f.controls.stick(stick));
    CHECK(f.controls.attackPressed());

    // Nothing is.
    f.controls.releaseLost({});
    CHECK(!f.controls.attackPressed());

    // And the admin cursor's world finger, on the same terms.
    TouchCursor cursor;
    // Accept the simulated touch.
    // Callback time O(1), space O(1).
    cursor.update({began(9, 800, 300)}, [](Vec2) { return true; });
    CHECK(cursor.held());
    cursor.releaseLost({});
    CHECK(!cursor.held());
}

// Check that a card is reached when any part of it is under a button.
// Time O(controls), space O(1).
TEST(a_card_is_reached_when_any_part_of_it_is_under_a_button) {
    Fixture f;
    // Every answering point is one a card there would be reached at, and a
    // card nowhere near the controls is left alone.
    for (const Vec2 at : hitPoints(f.controls)) CHECK(f.controls.reaches(Rect{at.x, at.y, 1.0, 1.0}));
    CHECK(!f.controls.reaches(Rect{kPhoneWidth - 210.0, 10.0, 200.0, 200.0}));
    CHECK(!MobileControls().reaches(Rect{0, 0, 100, 100}));
}
