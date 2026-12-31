// Settings.
//
// Four tabs in a fixed 420x500 card pinned under the top icon row: the key
// bindings, the graphics switches and sliders, the server address, and the
// credits. Every SWITCH here is local to this client and none of them can
// change what the simulation does -- which is why hitboxes can be switched on
// without it being a cheat. The account's own controls -- its password, Log
// Out -- used to sit on the Advanced tab; they are the Account card's now
// (menu_account.cpp), and the offline build's Admin toggle is the one request
// to a server left here.
//
// The panel keeps more between frames than SettingsPanel has members for: a
// tab, a press, a slider drag, a focused field, and the switches that have no
// home in ClientSettings yet. That state lives in this file because there is
// exactly one settings panel in the process, so a file-scope instance is the
// same thing as a member.
//
// Which rows reach the rest of the client, and which do not:
//   wired   all sixteen bindings -> ClientSettings, which is what App reads
//           for movement, the petal keys, chat and zoom and what MenuSystem
//           reads for the panel keys and the two in-game switches; Show
//           Hitboxes -> settings.render.hitboxes, Use Mouse Controls ->
//           settings.useMouseControls, Enable Debug Menu button ->
//           settings.showDebugButton, Request Mobile ->
//           settings.requestMobile, which is what App puts the on-screen
//           stick and its two buttons up from, Hide Other Players' Petals
//           and Pets -> settings.render.hideOtherPetals/hideOtherPets, Show
//           Admins on Leaderboard -> settings.showAdminsOnLeaderboard, which
//           the leaderboard panel sends with its request, Screen Shake ->
//           settings.render.screenShake, Low Latency Canvas
//           -> settings.desynchronizedCanvas, which App hands to
//           Window::setDesynchronized (browser only; inert natively), GPU
//           Acceleration -> settings.gpuAcceleration, which App hands to
//           Window::setAccelerated (browser only, so the row is not drawn
//           natively, whose window picks its GPU from CPP_CANVAS_GPU), Dynamic
//           Skybox, Mob Death Animation, Anti-aliasing, Disable Ultra+
//           Particles (inverted) and the Mob Animation FPS slider ->
//           settings.render.dynamicSkybox / mobDeathAnimation / antialiasing /
//           ultraParticles / mobAnimationFps, which the world renderer reads,
//           and Show Console Logs (both rows) -> settings.showConsoleLogs, which
//           App::drawConsoleLogs reads. These are read elsewhere and persisted
//           with the rest of ClientSettings.
//   local   Show Admin Commands, the one switch left. The row is drawn because
//           the reference draws it -- the row set is the panel's shape, not a
//           claim about this client -- but nothing reads it, and a value
//           cannot outlive the process until ClientSettings carries a field
//           for it to be saved in, so it is remembered for the session and no
//           longer. Render Resolution sizes the backing canvas through
//           Window::setRenderScale and genuinely buys frame rate.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "client/ui/menu_theme.h"
#include "client/ui/menu_widgets.h"
#include "client/ui/menus.h"
#include "client/ui/text.h"
#include "client/ui/text_input.h"
#include "client/ui/theme.h"

namespace flix {

using namespace flix::ui;

namespace {

#ifdef __EMSCRIPTEN__
// Only the hosted page installs webPush. Its subscription persists across
// game sessions and is shared by tabs, independently of ClientSettings.
EM_JS_DEPS(flix_push, "$stringToUTF8");
EM_JS(int, flix_push_state, (char* hint, int capacity), {
    const push = Module.webPush;
    if (!push) return -1;
    stringToUTF8(push.hint, hint, capacity);
    const canToggle = push.toggle && !push.busy && Notification.permission !== "denied";
    return (push.enabled ? 1 : 0) | (canToggle ? 2 : 0) | (push.muted << 2);
});
EM_JS(void, flix_toggle_push, (), { Module.webPush.toggle(); });
EM_JS(void, flix_toggle_push_kind, (int kind), { Module.webPush.toggleKind(kind); });
EM_JS(void, flix_test_push, (), { Module.webPush.test(); });
#endif

// --- layout, straight from the browser panel's getLayout() ------------------

constexpr double kPad = 15.0;
constexpr double kHeaderHeight = 30.0;
constexpr double kTabHeight = 32.0;
constexpr double kTabGap = 5.0;
constexpr double kRowStride = 32.0;
constexpr double kCheckSize = 22.0;
constexpr double kKeyBoxHeight = 26.0;
constexpr double kSliderThickness = 8.0;
constexpr double kThumbRadius = 10.0;
constexpr double kFieldHeight = 32.0;
/// Chrome reports 100 CSS px of deltaY per wheel notch and the browser panel
/// scrolls 1:1 with it; SDL reports one notch as 1.0.
constexpr double kWheelStep = 100.0;

// --- palette ----------------------------------------------------------------

constexpr hexcolor_32 kCheckShell = 0x292929u;
constexpr hexcolor_32 kCheckOff = 0x666666u;
constexpr hexcolor_32 kCheckOn = 0xCFCFCFu;
constexpr hexcolor_32 kLight = kSettingsSkin.fill;
constexpr hexcolor_32 kDark = kSettingsSkin.accent;
constexpr hexcolor_32 kActionFill = kContinue;  // Save controls button
constexpr hexcolor_32 kSurroundFill = kCheckShell;
constexpr hexcolor_32 kSurfaceIdle = kCheckOn;
constexpr hexcolor_32 kSurfaceHover = 0xF0F0F0u;
constexpr hexcolor_32 kSurfaceActive = 0xFFFFFFu;
/// hsvAdjust('#666666', 0.4).
constexpr hexcolor_32 kTrackGrey = 0x888888u;
constexpr hexcolor_32 kThumbFill = 0xDDDDDDu;
constexpr hexcolor_32 kFooterGrey = 0xCCCCCCu;

/// The address the client dials when nothing overrides it. Duplicated from
/// AppConfig because the panel has no accessor for the live one; the browser
/// falls back to window.location.origin for exactly the same reason.
constexpr const char* kDefaultServerAddress = "127.0.0.1:2096";

// --- what the panel can point at --------------------------------------------

enum class Tab : std::uint8_t { Controls, Graphics, Advanced, Credits };
constexpr int kTabCount = 4;

/// Which widget a press began on. Two fields rather than the browser's string
/// ids ("settings_tab_graphics"), which is the same thing without an
/// allocation per frame. Only the gardn buttons appear here: checkboxes, key
/// boxes and the IP field have no pressed state in the browser either.
enum class Widget : std::uint8_t { None, Tab, Button };

struct WidgetId {
    Widget kind = Widget::None;
    int index = 0;
};
// Check two settings values for equality.
// Time O(1), space O(1).
bool operator==(WidgetId a, WidgetId b) {
    return a.kind == b.kind && a.index == b.index;
}

/// Every switch in the panel. All but one are real client settings (see
/// toggleValue); that one has no consumer yet and is held in the panel so it
/// still reads and writes one value per row rather than faking it.
enum Toggle : int {
    kShowHitboxes,
    kShowStats,
    kDynamicSkybox,
    kMobDeathAnimation,
    kAntialiasing,
    kGpuAcceleration,
    kDisableUltraParticles,
    /// One value, two rows: Graphics calls it "Show Console Logs" and Advanced
    /// "Show Console Logs on Screen", as the browser does.
    kShowConsoleLogs,
    kShowAdminCommands,
    kShowAdminsOnLeaderboard,
    kDebugMenuEnabled,
    kClassicLoadoutBar,
    kAutoSaveLoadouts,
    kUseMouseControls,
    kInvertAttack,
    kInvertDefend,
    kRequestMobile,
    kHideOtherPetals,
    kHideOtherPets,
    kHideOtherDamage,
    kShowMobDamageBoard,
    kShowMobDamageBoardSuper,
    kDesynchronizedCanvas,
    kScreenShake,
    kAntennaeZoomAnimation,
    kShowSuperMessages,
    kToggleCount,
};

enum Slider : int { kRenderScale, kMobFramerate, kInterpolation };

enum Button : int { kSaveControls, kResetControls, kResetTutorial, kGrantAdmin, kTestPush };

enum Dropdown : int { kHideMobsBelow, kHideDropsBelow };

/// The caption a "Hide ... below" choice shows: the tier, or "Show all".
const char* hideBelowLabel(int choice) {
    return choice <= 0 ? "Show all" : rarityLabel(static_cast<Rarity>(choice));
}

/// The Controls tab's rows are ControlAction's own order, and every binding
/// they show lives in ClientSettings -- see controlMeta() in menus.h. The
/// panel keeps none of them: a key the player rebinds here is read by the app
/// and written to the settings file, which is the whole point of the row.

/// A key as the browser's `event.key` spells it, which is what the browser
/// panel stores and shows: lower-case letters, "Space", "Shift", "=", "-".
/// Format the key label.
/// Time O(1), space O(1).
const char* keyLabel(Key key) {
    switch (key) {
        case Key::A:
            return "a";
        case Key::B:
            return "b";
        case Key::C:
            return "c";
        case Key::D:
            return "d";
        case Key::E:
            return "e";
        case Key::F:
            return "f";
        case Key::G:
            return "g";
        case Key::H:
            return "h";
        case Key::I:
            return "i";
        case Key::J:
            return "j";
        case Key::K:
            return "k";
        case Key::L:
            return "l";
        case Key::M:
            return "m";
        case Key::N:
            return "n";
        case Key::O:
            return "o";
        case Key::P:
            return "p";
        case Key::Q:
            return "q";
        case Key::R:
            return "r";
        case Key::S:
            return "s";
        case Key::T:
            return "t";
        case Key::U:
            return "u";
        case Key::V:
            return "v";
        case Key::W:
            return "w";
        case Key::X:
            return "x";
        case Key::Y:
            return "y";
        case Key::Z:
            return "z";
        case Key::Num0:
            return "0";
        case Key::Num1:
            return "1";
        case Key::Num2:
            return "2";
        case Key::Num3:
            return "3";
        case Key::Num4:
            return "4";
        case Key::Num5:
            return "5";
        case Key::Num6:
            return "6";
        case Key::Num7:
            return "7";
        case Key::Num8:
            return "8";
        case Key::Num9:
            return "9";
        case Key::Space:
            return "Space";
        case Key::Enter:
            return "Enter";
        case Key::Tab:
            return "Tab";
        case Key::Backspace:
            return "Backspace";
        case Key::Escape:
            return "Escape";
        case Key::Minus:
            return "-";
        case Key::Equals:
            return "=";
        case Key::Comma:
            return ",";
        case Key::Period:
            return ".";
        case Key::Slash:
            return "/";
        case Key::Backslash:
            return "\\";
        case Key::Semicolon:
            return ";";
        case Key::Apostrophe:
            return "'";
        case Key::LeftShift:
        case Key::RightShift:
            return "Shift";
        case Key::LeftCtrl:
        case Key::RightCtrl:
            return "Control";
        case Key::LeftAlt:
        case Key::RightAlt:
            return "Alt";
        case Key::Left:
            return "ArrowLeft";
        case Key::Right:
            return "ArrowRight";
        case Key::Up:
            return "ArrowUp";
        case Key::Down:
            return "ArrowDown";
        case Key::F1:
            return "F1";
        case Key::F2:
            return "F2";
        case Key::F3:
            return "F3";
        case Key::F4:
            return "F4";
        case Key::F5:
            return "F5";
        case Key::F6:
            return "F6";
        case Key::F7:
            return "F7";
        case Key::F8:
            return "F8";
        case Key::F9:
            return "F9";
        case Key::F10:
            return "F10";
        case Key::F11:
            return "F11";
        case Key::F12:
            return "F12";
        case Key::Delete:
            return "Delete";
        case Key::Home:
            return "Home";
        case Key::End:
            return "End";
        default:
            return "";
    }
}

// --- state ------------------------------------------------------------------

struct PanelState {
    Tab tab = Tab::Controls;
    WidgetId pressed{};
    int dragging = -1; ///< index into Slider, or -1
    ui::TextFieldState ipField;
    std::string serverIp = kDefaultServerAddress;
    std::array<bool, kToggleCount> toggles{};
    // No slider values here: all three are bound straight to the
    // ClientSettings fields they set, which are what the renderer and the
    // window read and what the settings file persists. A panel-local copy
    // would move the thumb and change nothing.
    /// Measured by the last paint, the way the browser captures
    /// contentBottomY, so the scroll range is always the real one.
    double contentHeight = 0;
    /// Reset Tutorial asks twice. The browser asks with confirm() and then
    /// says so with alert(); this client has no dialog to put either in, so
    /// the button relabels and only a second click inside the arming window
    /// does anything -- the same guard the talents panel's reset already uses.
    bool tutorialResetArmed = false;
    double tutorialResetArmedUntil = 0;
    /// "Show Saved Builds on Profile" is the server's value
    /// (Profile::profileShowsBuilds). While a click's answer is on its way the
    /// row shows what was asked, until the Profile agrees or a few seconds pass.
    bool buildsPending = false;
    bool buildsWanted = false;
    double buildsPendingUntil = 0;
    /// The open dropdown (Dropdown), or -1, and where its list is: rows
    /// under the list ignore the cursor while it is open.
    int dropOpen = -1;
    Rect dropList{};
    Rect dropBox{};
};

/// The one settings panel's state. See the note at the top of the file for
/// why it lives here rather than in SettingsPanel.
/// Get the panel state.
/// Time O(1), space O(1).
PanelState& panelState() {
    static PanelState s;
    return s;
}

// Toggle the value.
// Time O(1), space O(1).
bool* toggleValue(PanelState& st, ClientSettings& settings, int id) {
    switch (id) {
        case kShowHitboxes:
            return &settings.render.hitboxes;
        case kShowStats:
            return &settings.showStats;
        case kDebugMenuEnabled:
            return &settings.showDebugButton;
        case kClassicLoadoutBar:
            return &settings.classicLoadoutBar;
        case kAutoSaveLoadouts:
            return &settings.autoSaveLoadouts;
        case kUseMouseControls:
            return &settings.useMouseControls;
        case kInvertAttack:
            return &settings.invertAttack;
        case kInvertDefend:
            return &settings.invertDefend;
        case kRequestMobile:
            return &settings.requestMobile;
        case kHideOtherPetals:
            return &settings.render.hideOtherPetals;
        case kHideOtherPets:
            return &settings.render.hideOtherPets;
        case kHideOtherDamage:
            return &settings.render.hideOtherDamage;
        case kShowMobDamageBoard:
            return &settings.showMobDamageBoard;
        case kShowMobDamageBoardSuper:
            return &settings.showMobDamageBoardSuper;
        case kScreenShake:
            return &settings.render.screenShake;
        case kAntennaeZoomAnimation:
            return &settings.antennaeZoomAnimation;
        case kShowSuperMessages:
            return &settings.showSuperMessages;
        case kShowAdminsOnLeaderboard:
            return &settings.showAdminsOnLeaderboard;
        case kDesynchronizedCanvas:
            return &settings.desynchronizedCanvas;
        case kGpuAcceleration:
            return &settings.gpuAcceleration;
        case kDynamicSkybox:
            return &settings.render.dynamicSkybox;
        case kMobDeathAnimation:
            return &settings.render.mobDeathAnimation;
        case kAntialiasing:
            return &settings.render.antialiasing;
        case kShowConsoleLogs:
            return &settings.showConsoleLogs;
        case kDisableUltraParticles:
            return &settings.render.ultraParticles;
        // Everything else lands in the panel's own copy, because ClientSettings
        // has no field for it: nothing outside this file could read one, and
        // nothing would write it to disk. A row moves up here the moment a
        // field exists.
        default:
            return &st.toggles[static_cast<std::size_t>(id)];
    }
}

/// The rows worded as the opposite of the setting they hold: ticked when it is
/// off. "Disable Ultra+ Particles" is the browser's caption; the renderer asks
/// whether to draw them.
/// Get the inverted row.
/// Time O(1), space O(1).
bool invertedRow(int id) {
    return id == kDisableUltraParticles;
}

/// The row index the panel lays out in, as the action it binds.
/// Get the row action.
/// Time O(1), space O(1).
ControlAction rowAction(int row) {
    return static_cast<ControlAction>(row);
}

// --- primitives -------------------------------------------------------------

// Get the body style.
// Time O(1), space O(1).
TextStyle bodyStyle(double size, hexcolor_32 fill, hexcolor_32 stroke, Align align = Align::Left) {
    TextStyle style;
    style.size = size;
    style.fill = fill;
    style.stroke = stroke;
    style.align = align;
    return style;
}

/// A white inset surface in a grey surround: the key boxes. Rounded outside,
/// SHARP inside, as the browser draws it.
/// Render the inset surface.
/// Time O(1), space O(1).
void insetSurface(Canvas& canvas, Rect r, hexcolor_32 surface) {
    fillRound(canvas, r, 3.0, kSurroundFill);
    setFill(canvas, surface);
    canvas.fillRect(static_cast<float>(r.x + 3.0), static_cast<float>(r.y + 3.0),
                    static_cast<float>(r.w - 6.0), static_cast<float>(r.h - 6.0));
}

// Get the surface colour.
// Time O(1), space O(1).
hexcolor_32 surfaceColour(bool active, bool hovered) {
    if (active) return kLight;
    return hovered ? kDark : kLight;
}

// Get the gardn style.
// Time O(1), space O(1).
ButtonStyle gardnStyle(hexcolor_32 fill, double textSize) {
    ButtonStyle style;
    style.fill = fill;
    style.outlineWidth = 3.0;
    style.radius = 3.0;
    style.textSize = textSize;
    return style;
}

/// The layout cursor and the widget helpers the four tabs share.
///
/// Hover and click are answered inline, next to the geometry that produced
/// them, so there is no second copy of the layout for an input pass to drift
/// away from -- the same reason every other panel here is immediate-mode.
struct Painter {
    MenuContext& ctx;
    PanelState& st;
    double x = 0;          ///< content column, left edge
    double w = 0;          ///< content column width
    bool inView = false;   ///< the cursor is inside the clipped viewport
    double cy = 0;         ///< running layout cursor
    bool consumed = false; ///< a widget answered this frame's release

    // Get the canvas.
    // Time O(1), space O(1).
    Canvas& canvas() const { return ctx.canvas; }
    // Get the mouse.
    // Time O(1), space O(1).
    Vec2 mouse() const { return ctx.mouse(); }
    // Check whether the pointer is over the painter.
    // Time O(1), space O(1).
    /// An open dropdown's list sits over the rows under it, so they do not
    /// see the cursor while it is there.
    bool over(Rect r) const {
        if (st.dropOpen >= 0 && st.dropList.contains(mouse())) return false;
        return inView && r.contains(mouse());
    }

    /// The open dropdown's list, drawn after every row so it lies on top.
    int dropId = -1;
    int* dropValue = nullptr;
    int dropCount = 0;

    /// One dropdown row: the caption, and a box at the right showing the
    /// choice; a click opens the list of `count` choices under it.
    void dropdown(int id, const std::string& caption, int& value, int count) {
        const Rect box{x + w - 120.0, cy + 1.0, 120.0, 26.0};
        text(canvas(), caption, x, cy + 14.0, bodyStyle(13.0, kPaper, kInk));
        const bool open = st.dropOpen == id;
        insetSurface(canvas(), box, surfaceColour(open, over(box)));
        text(canvas(), hideBelowLabel(value), box.x + 10.0, box.y + box.h * 0.5,
             bodyStyle(12.0, kPaper, kInk));
        // The arrow: down when shut, up when open.
        const double ax = box.x + box.w - 14.0, ay = box.y + box.h * 0.5;
        setFill(canvas(), kInk);
        canvas().beginPath();
        canvas().moveTo(static_cast<float>(ax - 5.0), static_cast<float>(ay + (open ? 3.0 : -3.0)));
        canvas().lineTo(static_cast<float>(ax + 5.0), static_cast<float>(ay + (open ? 3.0 : -3.0)));
        canvas().lineTo(static_cast<float>(ax), static_cast<float>(ay + (open ? -3.0 : 3.0)));
        canvas().closePath();
        canvas().fill();
        if (click(box)) st.dropOpen = open ? -1 : id;
        if (st.dropOpen == id) {
            st.dropBox = box;
            st.dropList = Rect{box.x, box.y + box.h, box.w, count * 22.0};
            dropId = id;
            dropValue = &value;
            dropCount = count;
        }
        cy += kRowStride;
    }

    /// Draws the open dropdown's list over everything and answers its click.
    /// A click anywhere else shuts it.
    void dropdownList() {
        if (dropId < 0 || dropValue == nullptr) {
            if (st.dropOpen >= 0 && dropId < 0) st.dropOpen = -1;   // its tab is not showing
            return;
        }
        const Rect list = st.dropList;
        fillRound(canvas(), Rect{list.x - 3.0, list.y - 1.0, list.w + 6.0, list.h + 4.0}, 3.0,
                  kSurroundFill);
        for (int i = 0; i < dropCount; ++i) {
            const Rect item{list.x, list.y + i * 22.0, list.w, 22.0};
            const bool hovered = item.contains(mouse());
            setFill(canvas(), i == *dropValue ? kSurfaceActive : (hovered ? kSurfaceHover : kSurfaceIdle));
            canvas().fillRect(static_cast<float>(item.x), static_cast<float>(item.y),
                              static_cast<float>(item.w), static_cast<float>(item.h - 1.0));
            const hexcolor_32 colour =
                i == 0 ? kPaper : rarityColor(static_cast<Rarity>(i));
            text(canvas(), hideBelowLabel(i), item.x + 10.0, item.y + item.h * 0.5,
                 bodyStyle(12.0, colour, kInk));
            if (hovered && ctx.released()) {
                *dropValue = i;
                st.dropOpen = -1;
                consumed = true;
            }
        }
        if (ctx.released() && !list.contains(mouse()) && !st.dropBox.contains(mouse())) {
            st.dropOpen = -1;
        }
    }

    /// Records the press and reports whether this widget is the pressed one.
    /// The browser keeps its press on the widget it started on even as the
    /// cursor leaves, so this deliberately does not re-test the hover.
    /// Press the painter.
    /// Time O(1), space O(1).
    bool press(Rect r, WidgetId id) {
        if (over(r) && ctx.pressed()) st.pressed = id;
        return st.pressed == id;
    }

    // Click the selected control.
    // Time O(1), space O(1).
    bool click(Rect r) {
        if (!over(r) || !ctx.released()) return false;
        consumed = true;
        return true;
    }

    // Get the display label.
    // Time O(bytes + pixels), space O(bytes + pixels).
    void label(const std::string& caption, double y, double size, hexcolor_32 fill,
               hexcolor_32 stroke, Align align = Align::Left) {
        const double at = align == Align::Centre ? x + w * 0.5 : x;
        text(canvas(), caption, at, y, bodyStyle(size, fill, stroke, align));
    }

    /// A gardn button, laid out and hit-tested. Returns true when clicked.
    /// Render a button.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    bool button(Rect r, const std::string& caption, hexcolor_32 fill, double textSize, int id) {
        const WidgetId self{Widget::Button, id};
        const bool pressed = press(r, self);
        ui::button(canvas(), r, caption, over(r), pressed, gardnStyle(fill, textSize));
        return click(r);
    }

    /// One checkbox row. Advances the cursor by a full row.
    /// Build the checkbox.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    void checkbox(int toggleId, const std::string& caption) {
        const Rect row{x, cy, w, kRowStride};
        const bool hovered = over(row);
        bool* value = toggleValue(st, ctx.settings, toggleId);
        const bool ticked = *value != invertedRow(toggleId);

        fillRound(canvas(), Rect{x, cy + 2.0, kCheckSize, kCheckSize}, 4.0, kCheckShell);
        const hexcolor_32 inner = ticked ? kCheckOn : kCheckOff;
        // Only the inner square lights up: there is no row-wide wash anywhere
        // in this panel.
        setFill(canvas(), hovered ? hsvScale(inner, 1.1) : inner);
        canvas().fillRect(static_cast<float>(x + 3.0), static_cast<float>(cy + 5.0),
                          static_cast<float>(kCheckSize - 6.0), static_cast<float>(kCheckSize - 6.0));

        text(canvas(), caption, x + kCheckSize + 8.0, cy + 2.0 + kCheckSize * 0.5,
             bodyStyle(13.0, kPaper, kInk));

        if (click(row)) {
            *value = !*value;
            // Touching this row IS the choice, and the choice is what stops
            // the device's own answer from overruling it -- see
            // ClientSettings::touchControlsWanted.
            if (toggleId == kRequestMobile) ctx.settings.requestMobileChosen = true;
        }
        cy += kRowStride;
    }

    /// A checkbox row for a value the server keeps rather than ClientSettings:
    /// drawn as checkbox() draws one, showing `ticked`. Returns true when
    /// clicked; the caller sends the change.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    bool serverCheckbox(const std::string& caption, bool ticked) {
        const Rect row{x, cy, w, kRowStride};
        const bool hovered = over(row);
        fillRound(canvas(), Rect{x, cy + 2.0, kCheckSize, kCheckSize}, 4.0, kCheckShell);
        const hexcolor_32 inner = ticked ? kCheckOn : kCheckOff;
        setFill(canvas(), hovered ? hsvScale(inner, 1.1) : inner);
        canvas().fillRect(static_cast<float>(x + 3.0), static_cast<float>(cy + 5.0),
                          static_cast<float>(kCheckSize - 6.0), static_cast<float>(kCheckSize - 6.0));
        text(canvas(), caption, x + kCheckSize + 8.0, cy + 2.0 + kCheckSize * 0.5,
             bodyStyle(13.0, kPaper, kInk));
        const bool clicked = click(row);
        cy += kRowStride;
        return clicked;
    }

    /// A captioned slider: the caption, then the track 22px under it, then
    /// `trailing` px of gap. `value` is quantised to `step` and reported as
    /// `value * scale` at `decimals` places between `prefix` and `suffix`.
    ///
    /// The row owns the value rather than handing back a ratio, because the
    /// caption and the thumb must agree about it: the browser quantises before
    /// it paints, and a thumb that slides between the steps its own label
    /// reports is the tell that something ported this wrong.
    ///
    /// `atMax`, when given, is the caption's value at the top of the range,
    /// for a slider whose last stop means "no limit".
    /// Get the slider row.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    void sliderRow(int id, const char* prefix, const char* suffix, double& value, double lo, double hi,
                   double step, double scale, int decimals, hexcolor_32 captionStroke,
                   double trailing, const char* atMax = nullptr) {
        const double span = hi - lo;
        // The track lands 22px below the cursor, so its hit band -- ten above
        // to twenty below -- is known before the caption is laid out.
        const Rect hit{x, cy + 12.0, w, 30.0};
        if (over(hit) && ctx.pressed()) st.dragging = id;
        if (over(hit) && ctx.released()) consumed = true;
        if (st.dragging == id) {
            const double raw = lo + clamp((mouse().x - x) / w, 0.0, 1.0) * span;
            value = clamp(std::round(raw / step) * step, lo, hi);
        }

        char caption[96];
        if (atMax != nullptr && value >= hi) {
            std::snprintf(caption, sizeof caption, "%s%s", prefix, atMax);
        } else {
            std::snprintf(caption, sizeof caption, "%s%.*f%s", prefix, decimals, value * scale, suffix);
        }
        label(caption, cy + 8.0, 13.0, kPaper, captionStroke);
        cy += 22.0;

        const double r = clamp((value - lo) / span, 0.0, 1.0);
        fillRound(canvas(), Rect{x, cy, w, kSliderThickness}, kSliderThickness * 0.5, kTrackGrey);
        // Floored at the track height: a rounded rect narrower than its own
        // radius paints as a sliver of the wrong shape rather than nothing.
        fillRound(canvas(), Rect{x, cy, std::max(kSliderThickness, w * r), kSliderThickness},
                  kSliderThickness * 0.5, kActionFill);

        setFill(canvas(), (over(hit) || st.dragging == id) ? kSurfaceActive : kThumbFill);
        setStroke(canvas(), kTrackGrey);
        canvas().setLineWidth(2.0f);
        canvas().beginPath();
        canvas().arc(static_cast<float>(x + w * r), static_cast<float>(cy + kSliderThickness * 0.5),
                     static_cast<float>(kThumbRadius), 0.0f, static_cast<float>(kTau));
        canvas().fill();
        canvas().stroke();
        cy += trailing;
    }
};

#ifdef __EMSCRIPTEN__
// The left column follows the feed's craft tiers, but filtering the in-game
// feed and choosing which alerts reach this browser are independent.
void pushCategories(Painter& p, int muted, bool interactive) {
    using Kind = net::NotificationKind;
    static constexpr struct {
        Kind kind;
        const char* label;
    } categories[] = {
        {Kind::SuperCraft, "Super crafts"},
        {Kind::EternalCraft, "Eternal crafts"},
        {Kind::ApexCraft, "Apex crafts"},
        {Kind::UniversalCraft, "Universal forges"},
        {Kind::UniversalSpawn, "Universal spawns"},
        {Kind::StarCode, "Star codes"},
        {Kind::Generic, "Server notices"},
    };
    constexpr int rows = 4;
    constexpr double pad = kMenuPadding * 0.5;
    const Rect group{p.x, p.cy, p.w, rows * kRowStride + 2.0 * pad};
    inlaid(p.canvas(), group, kSettingsSkin.border, 2.0, kMenuRadius);
    const double width = (group.w - 2.0 * pad) * 0.5;
    int i = 0;
    for (const auto& category : categories) {
        const int kind = static_cast<int>(category.kind);
        const Rect cell{group.x + pad + (i / rows) * width, group.y + pad + (i % rows) * kRowStride,
                        width, kRowStride};
        const double middle = cell.y + cell.h * 0.5;
        ui::toggleBox(p.canvas(), {cell.x + 4.0, middle - kCheckSize * 0.5, kCheckSize, kCheckSize},
                      (muted & (1 << kind)) ? 0.0 : 1.0);
        text(p.canvas(), category.label, cell.x + kCheckSize + 12.0, middle,
             labelStyle(13.0, kPaper));
        if (interactive && p.over(cell)) p.ctx.window.setCursorShape(CursorShape::Hand);
        if (interactive && p.click(cell)) flix_toggle_push_kind(kind);
        ++i;
    }
    p.cy += group.h + pad;
}
#endif

// --- credits ----------------------------------------------------------------

struct CreditLine {
    const char* body;
    double size;
    hexcolor_32 fill;
    bool centred;
    double offset;  ///< baseline, relative to the cursor
    double advance; ///< how far the cursor moves afterwards
};

constexpr std::array<CreditLine, 17> kCredits = {{
    {"flowrix.sussybite.dev", 18.0, kPaper, true, 10.0, 30.0},
    {"Developers", 14.0, kStatGeneric, false, 10.0, 24.0},
    {"• sussybite8888 — Game Owner / Head Developer", 12.0, kPaper, false, 8.0, 20.0},
    {"• cookery", 12.0, kPaper, false, 8.0, 20.0},
    {"• 19kisme", 12.0, kPaper, false, 8.0, 20.0},
    {"• Arras Guard YT", 12.0, kPaper, false, 8.0, 20.0},
    {"• NachoFrenchFry", 12.0, kPaper, false, 8.0, 20.0},
    {"Inspired By", 14.0, kStatGeneric, false, 10.0, 24.0},
    {"• florr.io by M28", 12.0, kPaper, false, 8.0, 28.0},
    {"Assets & Libraries", 14.0, kStatGeneric, false, 10.0, 24.0},
    // CC BY wants the authors and the licence named, not only the site.
    // Every icon in the client and where it came from is listed in
    // menu_icons.h; a new one from a new author adds a name here.
    {"• Menu icons by Font Awesome Free (fontawesome.com, CC BY 4.0)", 12.0, kPaper, false, 8.0, 20.0},
    {"• game-icons.net (CC BY 3.0): Lorc, Delapouite; svgrepo.com", 12.0, kPaper, false, 8.0, 20.0},
    {"• Ubuntu font by Canonical", 12.0, kPaper, false, 8.0, 20.0},
    {"• Assets extracted by Bismuth (github.com/trigonal-bacon/gardn)", 12.0, kPaper, false, 8.0, 20.0},
    {"• UI style by Bismuth (github.com/trigonal-bacon/gardn)", 12.0, kPaper, false, 8.0, 20.0},
    {"• Some SVG images from FreeSVG.org (freesvg.org)", 12.0, kPaper, false, 8.0, 28.0},
    {"Thanks for playing!", 13.0, kPaper, true, 8.0, 20.0},
}};

} // namespace

// Get the preferred width.
// Time O(1), space O(1).
double SettingsPanel::preferredWidth() {
    return 420.0;
}

// Reset the settings panel.
// Time O(1), space O(1).
void SettingsPanel::reset() {
    // Deliberately not the scroll offset. The browser's toggle() only re-reads
    // the stored values, so a player who scrolled down to the Controls
    // checkboxes, closed the panel and reopened it finds it where they left
    // it. The offset is zeroed on a tab change, which is where the browser
    // zeroes it too.
    rebinding_ = -1;
    PanelState& st = panelState();
    st.pressed = WidgetId{};
    st.dragging = -1;
    st.ipField.blur();
}

// Render the settings panel.
// Time O(bytes + T), space O(bytes + S).
bool SettingsPanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    ClientSettings& settings = ctx.settings;
    PanelState& st = panelState();
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();

    // The browser clears its press on mouseup and only runs the click after,
    // so a button is never painted pressed on the frame it fires.
    if (ctx.released()) {
        st.pressed = WidgetId{};
        st.dragging = -1;
    }

    const double contentX = panel.x + kPad;
    const double contentW = panel.w - kPad * 2;
    const double contentTop = panel.y + kHeaderHeight + kPad + kTabHeight + 10.0;
    const double contentBottom = panel.bottom() - kPad;
    const double contentCenterX = panel.x + panel.w * 0.5;
    const double viewHeight = std::max(0.0, contentBottom - contentTop);

    // Keys first: a rebind or a keystroke has to show in the paint that
    // follows it, not one frame later.
    if (rebinding_ >= 0) {
        // Escape binds like any other key. The browser's key handler takes its
        // editing branch before the one that closes the panel and writes
        // event.key verbatim, so there is no cancel gesture here to port; and
        // MenuSystem::handleKeys swallows every key while a row is capturing,
        // so the Escape that lands on a binding cannot also close the panel.
        for (int code = 1; code < static_cast<int>(Key::Count); ++code) {
            const Key key = static_cast<Key>(code);
            if (!ctx.window.keyPressed(key)) continue;
            settings.bindControl(rowAction(rebinding_), key);
            rebinding_ = -1;
            break;
        }
    } else if (st.ipField.focused) {
        if (ctx.window.keyPressed(Key::Escape) || ctx.window.keyPressed(Key::Enter)) {
            st.ipField.blur();
        } else {
            // ASCII: a host name or an address is, and this is the one field a
            // player is most likely to paste rather than type.
            TextEditOptions typing;
            typing.asciiOnly = true;
            editText(ctx.window, st.serverIp, st.ipField, ctx.timeSeconds, typing);
        }
    }
    if (st.ipField.focused) ctx.wantsText = true;

    // --- card ---------------------------------------------------------------
    panelCard(canvas, panel, kSettingsSkin);

    text(canvas, "Settings", contentCenterX, panel.y + kPad + kHeaderHeight * 0.5,
         bodyStyle(20.0, kPaper, kInk, Align::Centre));

    const bool inPanel = panel.contains(mouse);
    bool keepOpen = true;

    const Rect closeRect = closeButtonRect(panel);
    const bool closeHovered = inPanel && closeRect.contains(mouse);
    ui::panelClose(canvas, closeRect, closeHovered);
    if (inPanel && ui::closeButtonHit(panel, ctx.window).contains(mouse) && ctx.released()) {
        keepOpen = false;
    }

    // --- tab bar ------------------------------------------------------------
    static constexpr std::array<const char*, kTabCount> kTabLabels = {
        {"Controls", "Graphics", "Advanced", "Credits"}};
    const double tabW = (contentW - (kTabCount - 1) * kTabGap) / kTabCount;
    const double tabY = panel.y + kHeaderHeight + kPad + 5.0;
    for (int i = 0; i < kTabCount; ++i) {
        const Rect r{contentX + i * (tabW + kTabGap), tabY, tabW, kTabHeight};
        const bool active = static_cast<int>(st.tab) == i;
        const bool hovered = inPanel && r.contains(mouse);
        const WidgetId self{Widget::Tab, i};
        const ButtonStyle style = gardnStyle(active ? kDark : kLight, 13.0);
        if (hovered && ctx.pressed()) st.pressed = self;
        // Hover does not brighten the tab that is already selected, but a
        // press darkens it like any other button.
        ui::button(canvas, r, kTabLabels[static_cast<std::size_t>(i)], hovered && !active,
                   st.pressed == self, style);
        if (hovered && ctx.released()) {
            st.tab = static_cast<Tab>(i);
            scroll_.offset = 0;
            rebinding_ = -1;
            st.ipField.blur();
        }
    }

    // --- scrolling ----------------------------------------------------------
    scroll_.viewHeight = viewHeight;
    scroll_.contentHeight = st.contentHeight;
    // Wherever the pointer is: the browser's wheel listener sits on the UI
    // canvas, not on the card, and forwards every notch to whichever panel is
    // open. A cursor resting over the world still scrolls this list.
    scroll_.offset -= static_cast<double>(ctx.wheel()) * kWheelStep;
    // A finger is more particular: only the list itself, the band the clip
    // below spans. A sideways drag still reaches a slider -- see Window's
    // note on dragging a list.
    scroll_.offset -= touchScroll(ctx.window, Rect{panel.x, contentTop, panel.w, viewHeight},
                                  scroll_.maxOffset() > 0);
    scroll_.offset = clamp(scroll_.offset, 0.0, scroll_.maxOffset());

    canvas.save();
    // The clip spans the FULL panel width, not the content column: a label
    // that overruns the column is cut by the card's edge, not by the padding.
    canvas.beginPath();
    canvas.rect(static_cast<float>(panel.x), static_cast<float>(contentTop),
                static_cast<float>(panel.w), static_cast<float>(viewHeight));
    canvas.clip();

    Painter p{ctx,
              st,
              contentX,
              contentW,
              inPanel && mouse.y >= contentTop && mouse.y <= contentBottom,
              contentTop - scroll_.offset,
              false};
    const double contentStart = p.cy;

    switch (st.tab) {
        case Tab::Controls: {
            p.label("Controls", p.cy + 10.0, 15.0, kPaper, kInk);
            p.cy += 28.0;

            const double labelW = contentW * 0.55;
            const double inputW = contentW * 0.4;
            for (int i = 0; i < kControlCount; ++i) {
                const Rect box{contentX + labelW, p.cy, inputW, kKeyBoxHeight};
                const bool editing = rebinding_ == i;
                text(canvas, controlMeta(rowAction(i)).label, contentX, p.cy + kKeyBoxHeight * 0.5,
                     bodyStyle(12.0, kPaper, kInk));
                insetSurface(canvas, box, surfaceColour(editing, p.over(box)));
                inputField(canvas, box, keyLabel(settings.controlKey(rowAction(i))), "...", editing, ctx.timeSeconds);
                if (p.click(box)) rebinding_ = i;
                p.cy += kKeyBoxHeight + 6.0;
            }
            // The preset chords are fixed, like the number row they ride on:
            // K1 is named after the keys that load it, so the keys cannot move.
            p.cy += 4.0;
            p.label("Hold K or L + 1-0: load a saved loadout", p.cy + 8.0, 12.0, kPaper, kInk);
            p.cy += 20.0;
            p.label("Shift + K or L + 1-0: save your loadout there", p.cy + 8.0, 12.0, kPaper, kInk);
            p.cy += 20.0;

            p.cy += 10.0;
            const double btnW = (contentW - 10.0) / 2.0;
            // Every rebind is already live; the browser's Save Controls only
            // ever put up an alert, so this is the same button doing the same
            // amount of work.
            p.button(Rect{contentX, p.cy, btnW, 30.0}, "Save Controls", kActionFill, 13.0,
                     kSaveControls);
            if (p.button(Rect{contentX + btnW + 10.0, p.cy, btnW, 30.0}, "Reset to Default",
                         kLight, 13.0, kResetControls)) {
                for (int i = 0; i < kControlCount; ++i) {
                    settings.bindControl(rowAction(i), controlMeta(rowAction(i)).defaultKey);
                }
                rebinding_ = -1;
            }
            p.cy += 40.0;

            p.checkbox(kAutoSaveLoadouts, "Automatically Save Loadouts (always on with touch)");
            p.checkbox(kUseMouseControls, "Use Mouse Controls (K toggles in-game)");
            p.checkbox(kInvertAttack, "Invert Attack Button (attack unless held)");
            p.checkbox(kInvertDefend, "Invert Defend Button (defend unless held)");
            p.checkbox(kRequestMobile, "Request Mobile (touch joystick & attack/retract buttons)");
            break;
        }

        case Tab::Graphics: {
            p.checkbox(kClassicLoadoutBar, "Classic Loadout Bar (smaller slots, wider gaps)");
            p.checkbox(kShowHitboxes, "Show Hitboxes");
            p.checkbox(kHideOtherPetals, "Hide Other Players' Petals");
            p.checkbox(kHideOtherPets, "Hide Other Players' Pets");
            p.checkbox(kHideOtherDamage, "Hide Other Players' Damage");
            p.dropdown(kHideMobsBelow, "Hide mobs below (less lag):",
                       settings.render.hideMobsBelow, kHideBelowChoices);
            p.dropdown(kHideDropsBelow, "Hide drops below (still picked up):",
                       settings.render.hideDropsBelow, kHideBelowChoices);
            p.checkbox(kScreenShake, "Screen Shake");
            p.checkbox(kAntennaeZoomAnimation, "Antennae Zoom Animation");
            p.checkbox(kShowSuperMessages, "Show Super Spawn/Kill Messages");
            p.checkbox(kShowStats, "Show Performance Stats");
            p.checkbox(kDynamicSkybox, "Dynamic Skybox");
            p.checkbox(kMobDeathAnimation, "Mob Death Animation");
            p.checkbox(kShowMobDamageBoard, "Damage % on boss bars (Eternal, Apex & Universal)");
            p.checkbox(kShowMobDamageBoardSuper, "Damage % on Super boss bars too");
            p.checkbox(kAntialiasing, "Anti-aliasing");
#ifdef __EMSCRIPTEN__
            p.checkbox(kGpuAcceleration, "GPU Acceleration");
#endif
            p.checkbox(kDesynchronizedCanvas, "Low Latency Canvas (may flicker)");
            p.checkbox(kDisableUltraParticles, "Disable Ultra+ Particles");
            p.checkbox(kShowConsoleLogs, "Show Console Logs");

            p.cy += 5.0;
            // Render resolution snaps to 5%, so the thumb lands on values
            // worth naming rather than on 63%.
            p.sliderRow(kRenderScale, "Render Resolution: ", "%", settings.renderScale, 0.25, 1.0, 0.05,
                        100.0, 0, kInk, 25.0);
            // The next two captions are outlined in the slider thumb's
            // leftover grey rather than black. The browser build does it too,
            // and the panel does not read the same with them "corrected".
            // The top stop is every frame, which is also the default: a 144 Hz
            // display animates at 144 there, not 60.
            p.sliderRow(kMobFramerate, "Mob Animation FPS: ", "", settings.render.mobAnimationFps, 5.0,
                        WorldRenderer::kMobAnimationUncapped, 1.0, 1.0, 0, kTrackGrey, 25.0, "Max");
            p.sliderRow(kInterpolation, "Interpolation: ", "", settings.interpolation, 0.05, 0.5, 0.01,
                        1.0, 2, kTrackGrey, 30.0);

            // Sits below the viewport until the list is scrolled, exactly as
            // it does in the browser.
            const bool armed = st.tutorialResetArmed && ctx.timeSeconds < st.tutorialResetArmedUntil;
            if (p.button(Rect{contentX, p.cy, 160.0, 30.0}, armed ? "Are you sure?" : "Reset Tutorial",
                         armed ? kDanger : kLight, 13.0, kResetTutorial)) {
                if (armed) {
                    // What the browser's two localStorage.removeItem calls do.
                    // Nothing happens to the game in progress: the reference
                    // only ever starts a tutorial on a join, which is why its
                    // own alert says "on your next game".
                    settings.tutorialCompleted = false;
                    settings.tutorialStep = 0;
                    st.tutorialResetArmed = false;
                } else {
                    st.tutorialResetArmed = true;
                    st.tutorialResetArmedUntil = ctx.timeSeconds + 4.0;
                }
            }
            p.cy += 40.0;
            break;
        }

        case Tab::Advanced: {
#ifdef __EMSCRIPTEN__
            char hint[128];
            const int push = flix_push_state(hint, sizeof hint);
            if (push >= 0) {
                const Rect row{contentX, p.cy, contentW, 48.0};
                const bool enabled = (push & 1) != 0;
                const bool interactive = (push & 2) != 0;
                ui::toggleBox(canvas, {row.x, row.y + 2.0, kCheckSize, kCheckSize}, enabled ? 1.0 : 0.0);
                const double left = row.x + kCheckSize + 8.0;
                text(canvas, "Push Notifications", left, row.y + 13.0,
                     bodyStyle(13.0, kPaper, kInk));
                text(canvas, hint, left, row.y + 32.0, bodyStyle(12.0, kPaper, kInk));
                const Rect test{row.right() - 66.0, row.y, 66.0, 24.0};
                const Rect toggle{row.x, row.y, enabled ? row.w - test.w - 8.0 : row.w, row.h};
                if (interactive && p.over(toggle)) ctx.window.setCursorShape(CursorShape::Hand);
                if (interactive && p.click(toggle)) flix_toggle_push();
                if (enabled && p.button(test, "Test", interactive ? kContinue : kControlMid,
                                        13.0, kTestPush) && interactive) {
                    flix_test_push();
                }
                p.cy += row.h;
                if (enabled) pushCategories(p, push >> 2, interactive);
            }
#endif
            // Off until chosen. Kept on the account, not in ClientSettings:
            // it is other players' `/profile` of you that reads it.
            if (!ctx.net.profile().username.empty()) {
                const bool stored = ctx.net.profile().profileShowsBuilds;
                if (st.buildsPending &&
                    (stored == st.buildsWanted || ctx.timeSeconds > st.buildsPendingUntil)) {
                    st.buildsPending = false;
                }
                const bool shown = st.buildsPending ? st.buildsWanted : stored;
                if (p.serverCheckbox("Show Saved Builds on Profile", shown)) {
                    st.buildsPending = true;
                    st.buildsWanted = !shown;
                    st.buildsPendingUntil = ctx.timeSeconds + 4.0;
                    ctx.net.requestSetProfileShowsBuilds(!shown);
                }
            }
            p.label("Server IP:", p.cy + 10.0, 13.0, kPaper, kInk);
            p.cy += 25.0;

            const Rect field{contentX, p.cy, contentW, kFieldHeight};
            inputField(canvas, field, st.serverIp, "", st.ipField.focused, ctx.timeSeconds,
                       &st.ipField);
            const TextRun run = inputFieldRun(field, st.serverIp, st.ipField);
            if (p.inView) {
                trackTextMouse(ctx.window, st.ipField, field, run, st.serverIp, ctx.timeSeconds);
            }
            if (p.over(field)) ctx.window.setCursorShape(CursorShape::Text);
            p.cy += kFieldHeight + 15.0;

            p.checkbox(kShowConsoleLogs, "Show Console Logs on Screen");
            p.checkbox(kShowAdminCommands, "Show Admin Commands");
            p.checkbox(kShowAdminsOnLeaderboard, "Show Admins on Leaderboard");
            p.checkbox(kDebugMenuEnabled, "Enable Debug Menu button (J in-game)");

            p.cy += 14.0;
            // Offline only: the row is there when this build has a server of
            // its own to ask (see AppConfig::setAdmin), which is the
            // single-file page and nothing else. A client dialling a real
            // server has no hook, draws no row, and has nothing to send.
            if (ctx.adminGrantOffered) {
                const Rect grant{contentX, p.cy, 160.0, 32.0};
                if (ctx.net.isSkinAdmin()) {
                    if (p.button(grant, "Disable Admin", kDanger, 14.0, kGrantAdmin)) {
                        ctx.adminGrantRequested = true;
                    }
                } else if (p.button(grant, "Enable Admin", kActionFill, 14.0, kGrantAdmin)) {
                    // The app owns the server object in that build; the panel
                    // only says it was asked, exactly as the Account card's Log
                    // Out does. The label flips on its own once the server's
                    // answer lands. The app derives the desired state from
                    // the same server-held flag that chose this label.
                    ctx.adminGrantRequested = true;
                }
                p.cy += 42.0;
            }
            break;
        }

        case Tab::Credits: {
            // Not hit-testable: the browser draws the credits and nothing else.
            for (const CreditLine& line : kCredits) {
                p.label(line.body, p.cy + line.offset, line.size, line.fill, kInk,
                        line.centred ? Align::Centre : Align::Left);
                p.cy += line.advance;
            }
            break;
        }
    }

    st.contentHeight = p.cy - contentStart;
    canvas.restore();
    // After the clip comes off, so a list near the bottom is not cut short.
    p.dropdownList();

    // --- input the widgets did not take -------------------------------------
    if (!ctx.released()) return keepOpen;
    if (inPanel) {
        // A click on the card's empty space drops whatever had focus, the way
        // clicking off a field does everywhere else.
        if (!p.consumed) {
            rebinding_ = -1;
            st.ipField.blur();
        }
        return keepOpen;
    }
    // A click anywhere outside the card closes the panel. The gear is the one
    // exemption: on the title screen the strip is hit-tested AFTER the panel,
    // so closing here would race the gear's own toggle and reopen the panel on
    // the same click. Its rect is the strip's own, tested the way the strip
    // tests it, so the two cannot disagree about where the button is. The
    // strip's other buttons need no exemption -- closing this panel and
    // opening theirs is what one-menu-at-a-time already does.
    if (insideInclusive(ctx.settingsButton, mouse)) return keepOpen;
    return false;
}

} // namespace flix
