// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/ui/menus.h"

#include "client/console_log.h"
#include "client/ui/poll_ui.h"
#include "client/ui/market_ui.h"
#include "shared/game/collection.h"
#include "client/ui/text_select.h"
#include "client/ease.h"

#include "shared/core/process_stats.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#else
#include <SDL.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>

#include "client/ui/item_tile.h"
#include "client/ui/menu_icons.h"
#include "client/ui/menu_theme.h"
#include "client/ui/petal_hover.h"
#include "client/ui/text.h"
#include "shared/game/config.h"
#include "shared/game/player_flags.h"

namespace flix {

using namespace flix::ui;

#ifdef __EMSCRIPTEN__
// clang-format off
// Open the link in the browser.
// Time O(bytes), space O(bytes).
EM_JS(int, flix_open_external_link, (const char* url), {
    const opened = window.open(UTF8ToString(url), '_blank');
    if (!opened) return -1;
    opened.opener = null;
    return 0;
});
// clang-format on
#endif

// Open the external link.
// Time O(lines + bytes), space O(bytes).
bool openExternalLink(const std::string& url) {
#ifdef __EMSCRIPTEN__
    if (flix_open_external_link(url.c_str()) == 0) return true;
    clientLog(LogLevel::Warning, "flowrix: browser blocked external link %s", url.c_str());
#else
    if (SDL_OpenURL(url.c_str()) == 0) return true;
    clientLog(LogLevel::Warning, "flowrix: could not open %s (%s)", url.c_str(), SDL_GetError());
#endif
    return false;
}

namespace {

struct MenuMeta {
    const char* label;
    Key defaultKey;
};

/// Indexed by MenuId. Only the label and the key live here: which strip a menu
/// hangs off, and in what order, is the strip's business and not the enum's.
const std::array<MenuMeta, kMenuCount> kMenus = {{
    {"", Key::Unknown}, // MenuId::None
    {"Inventory", Key::Z},
    {"Craft", Key::C},
    {"Talents", Key::X},
    {"Mob Gallery", Key::V},
    // The two storefronts, the leaderboard and the three overlay panels below
    // are reached from the top icon strip only: they are opened between fights
    // with the mouse already on the button, so they spend no letter a panel a
    // player opens mid-fight could use -- L in particular is a loadout-preset
    // bank.
    {"Shop", Key::Unknown},
    {"Skins", Key::Unknown},
    {"Leaderboard", Key::Unknown},
    {"Settings", Key::Escape},
    {"Changelog", Key::Unknown},
    {"Notifications", Key::Unknown},
    {"Guild", Key::Unknown},
    {"Debug", Key::J},
    {"Database", Key::Unknown},
    // `--menu admin` reaches it by this label, as every panel is reached.
    {"Admin", Key::Unknown},
    {"Assets", Key::Unknown},
    {"Account", Key::Unknown},
    {"Create Poll", Key::Unknown},
    {"Profile", Key::Unknown},
    {"Achievements", Key::Unknown},
    {"Admin Log", Key::Unknown},
    {"Friends", Key::Unknown},
    {"Weekly Leaderboard", Key::Unknown},
}};

/// Every rebindable action, indexed by ControlAction, in the browser's
/// DEFAULT_CONTROLS order. The four rows with a menu behind them repeat that
/// menu's key from kMenus rather than owning a second copy of it: the panel
/// reads and writes those through ClientSettings::hotkeys.
const std::array<ControlMeta, kControlCount> kControls = {{
    {"Move up", Key::W, MenuId::None},
    {"Move down", Key::S, MenuId::None},
    {"Move left", Key::A, MenuId::None},
    {"Move right", Key::D, MenuId::None},
    {"Inventory", Key::Z, MenuId::Inventory},
    {"Crafting", Key::C, MenuId::Crafting},
    {"Skills", Key::X, MenuId::Talents},
    {"Toggle mouse controls", Key::K, MenuId::None},
    {"Toggle hitboxes", Key::H, MenuId::None},
    {"Toggle debug menu", Key::J, MenuId::Debug},
    {"Zoom in", Key::Equals, MenuId::None},
    {"Zoom out", Key::Minus, MenuId::None},
    {"Chat", Key::Enter, MenuId::None},
    {"Extend petals", Key::Space, MenuId::None},
    {"Retract petals", Key::LeftShift, MenuId::None},
    {"Swap loadout rows", Key::R, MenuId::None},
    {"Clear dummy DPS", Key::Delete, MenuId::None},
}};

/// The two icon groups, which are NOT the same button at two positions.
///
/// The top row is chrome -- settings, changelog, the guild, the way out --
/// packed tight along the edge and read left to right. The left column is the
/// game: the three panels a player opens mid-fight, off a hotkey, without
/// looking. So the column's buttons are a third larger, spaced further apart
/// and captioned with their key; the row's are smaller and crowded. One
/// `kIconButton` used to serve both at 42px, which drew the row and the column
/// as the same control and left neither at the size its job wants.
///
/// Every part of a button is a fraction of its own side: a 3px rim and a 6px
/// corner on the 48 becomes 4 and 8 on the 64, so the two read as one shape at
/// two sizes rather than as two designs.
struct IconStyle {
    double side;
    double gap;
    double inset; ///< from the edge it hangs off, on both axes
    double border;
    double radius;
    double glyph; ///< the artwork's fitted box, centred in the face
};

/// The unread badge hung off the notifications button: the browser's 20px
/// circle in a 2px white rim, with its count at 12px.
constexpr double kBadgeRadius = 10.0;
constexpr double kBadgeRim = 2.0;
constexpr double kBadgeTextSize = 12.0;
/// How far the badge hangs PAST the button's corner, which is what the
/// browser's `top: -5px; right: -5px` says.
constexpr double kBadgeOverhang = 5.0;
constexpr std::uint32_t kBadgeRed = 0xFF4444u;
/// How often the achievements badge is refreshed while the panel is shut.
constexpr double kAchievementsPollSeconds = 20.0;

constexpr IconStyle kTopIcon{48.0, 6.0, 9.0, 3.0, 6.0, 32.0};
constexpr IconStyle kColumnIcon{64.0, 11.0, 9.0, 4.0, 8.0, 43.0};

// Get the icon style.
// Time O(1), space O(1).
constexpr const IconStyle& iconStyle(bool topRow) {
    return topRow ? kTopIcon : kColumnIcon;
}

/// The hotkey printed in the bottom-right corner of a column button, as the
/// loadout bar prints its slot caps. Only the column wears one. Some top-row
/// panels are bound too, but those are opened between fights with the mouse
/// already on the button; captioning all twelve would turn a quiet strip of
/// icons into a wall of text for keys nobody reaches for mid-game.
constexpr double kIconKeyCapSize = 14.0;
constexpr double kIconKeyCapInset = 4.0;

/// The strip cascades in from the left on its first frame: each button slides
/// its own distance from the edge in 50ms, 40ms apart down the table.
constexpr double kIconSlideSeconds = 0.050;
constexpr double kIconStaggerSeconds = 0.040;
/// The changelog button rocks +/-12 degrees on an 800ms sine while unread.
constexpr double kShakePeriodSeconds = 0.8;
constexpr double kShakeRadians = 12.0 * kPi / 180.0;

/// The chip that gives a steered flower back (drawReleaseChip): a little
/// shorter than the gap between the top row and the flower's own plate, so it
/// fits between the two without touching either.
constexpr double kReleaseChipHeight = 26.0;
constexpr double kReleaseChipTextSize = 13.0;
/// Either side of its label.
constexpr double kReleaseChipPadding = 12.0;

// Get the menu index.
// Time O(1), space O(1).
int menuIndex(MenuId id) {
    return static_cast<int>(id);
}

/// Whether a menu's hotkey can be changed, which is exactly whether the
/// settings panel lists a row for it: `bindControl` is the only writer of
/// `hotkeys`, and it only ever reaches a menu named by a ControlAction.
///
/// Only those are persisted. A key nobody can rebind is a constant that lives
/// in kMenus, and writing it to the settings file as well would let an old
/// file pin a default this build has since moved -- which is how a player who
/// once ran the build where Settings opened on O would never get Escape.
/// Check the menu key is rebindable.
/// Time O(1), space O(1).
bool menuKeyIsRebindable(int menu) {
    for (int i = 0; i < kControlCount; ++i) {
        if (menuIndex(kControls[static_cast<std::size_t>(i)].menu) == menu) return true;
    }
    return false;
}

// --- the loadout bar --------------------------------------------------------

/// One of the bar's two shapes, in design px at scale 1. Every metric is
/// scaled by `inGameScale` in game and drawn at 1 on the title screen, except
/// `bottomPad`, which is the phone-keyboard gap and never scales.
struct LoadoutMetrics {
    double primarySize;
    double secondarySize;
    double primaryGap;
    double secondaryGap;
    /// Vertical padding above the primary row and around the secondary one --
    /// gardn's HContainer margins. Their sum is the gap between the rows.
    double primaryMargin;
    double secondaryMargin;
    double bottomPad;
    double inGameScale;
    /// Key caps under the secondary row rather than above the primary one.
    /// They follow the secondary row's columns either way; the two rows are
    /// separately centred, so the tenth of one is never above the tenth of
    /// the other.
    bool capsBelow;
    /// Only the classic bar has a trash slot and its T shortcut.
    bool hasTrash;
};

/// The bar the reference game draws, measured off it at this client's design
/// width: 70px primary slots 10 apart over 51px secondary slots 6 apart, both
/// rows full size in game, the number captions under the second row. This is
/// the default.
constexpr LoadoutMetrics kModernLoadout{70.0, 51.0, 10.0, 6.0, 5.0, 5.0, 19.0, 1.0, true, false};

/// What this client shipped before, and what ClientSettings::classicLoadoutBar
/// puts back: the browser port's two HContainers -- 70px primary slots 20
/// apart over 50px secondary slots 15 apart, shrunk to three quarters in game,
/// captions above the primary row.
constexpr LoadoutMetrics kClassicLoadout{70.0, 50.0, 20.0, 15.0, 5.0, 10.0, 34.0, 0.75, false, true};

// Get the loadout metrics.
// Time O(1), space O(1).
constexpr const LoadoutMetrics& loadoutMetrics(bool classic) {
    return classic ? kClassicLoadout : kModernLoadout;
}

/// The title screen hands the bar a fixed box below centre rather than the
/// whole window, so it sits under the spawn picker's two rows (tabs, then
/// doors) instead of on the bottom edge. In game it owns the viewport, at
/// whatever scale its metrics ask for.
constexpr double kTitleLoadoutWidth = 900.0;
constexpr double kTitleLoadoutHeight = 210.0;
constexpr double kTitleLoadoutDrop = 50.0;

/// How far a key cap sits from the row it names: above its top edge with the
/// classic metrics, below its bottom edge with the modern ones.
constexpr double kLoadoutCapAbove = 15.0;
constexpr double kLoadoutCapBelow = 13.0;
/// How far a key cap's ink, outline and all, can reach from the point it is
/// drawn at -- which the in-game bar's layer has to take in.
constexpr double kLoadoutCapReachX = 24.0;
constexpr double kLoadoutCapReachY = 14.0;

/// The captions for the primary row. Bracketed, as gardn draws them, and
/// ending on [0] because the tenth slot is the zero key.
constexpr const char* kLoadoutKeyCaps[kLoadoutBarPrimary] = {"[1]", "[2]", "[3]", "[4]", "[5]",
                                                             "[6]", "[7]", "[8]", "[9]", "[0]"};

constexpr std::uint32_t kLoadoutSlotFill = 0xEEEEEEu;
constexpr std::uint32_t kLoadoutTrashFill = 0xCF8888u;

/// What a petal on the cursor is drawn at where there is no bar to measure a
/// slot against -- the title screen before a loadout has arrived. Everywhere
/// else it takes the bar's own slot size, because it IS a loadout tile: one
/// dragged off the bar is that slot's tile, and one dragged out of the
/// inventory is drawn as the tile it is about to become.
constexpr double kDragGhostSize = 50.0;

/// How much a loadout tile swells, in design units, when it is on the cursor
/// and when Q/E has armed it. gardn's `parent_slot->width + 10` and `+ 20`.
constexpr double kLoadoutTileLift = 10.0;
constexpr double kLoadoutTileArmed = 20.0;

/// How long a locally shown loadout edit is trusted before the profile takes
/// over again. Long enough for a round trip on a bad connection, short enough
/// that an edit the server refuses does not stay on screen. See
/// MenuSystem::expectedLoadout_.
constexpr double kLoadoutEchoGrace = 1.0;

/// How far, in design units, a petal lifted off the bar may move before its
/// release off every slot stops being a click and becomes a drop that takes
/// it off. Wider than the 6-10 unit gaps between slots, which a finger lifting
/// from a tap drifts across; far short of any drag meant to unequip.
constexpr double kLoadoutClickSlop = 16.0;

struct LoadoutLayout {
    std::array<Rect, kLoadoutBarSlots> slots{};
    Rect trash{};
};

/// How much the metrics have to give back for the wider of the two rows to
/// fit the box the bar is centred in. 1 at every ordinary window shape -- the
/// modern primary row is 790 design units across and the design space is
/// 1920 -- and below 1 only where the viewport is narrower than the bar
/// itself, which is a window far taller than it is wide. Without it the row
/// simply runs off both edges.
/// Calculate the loadout fit scale.
/// Time O(1), space O(1).
double loadoutFitScale(const LoadoutMetrics& metrics, double boxWidth, double scale) {
    const int cols = kLoadoutBarPrimary;
    const double primaryRowW = (cols * metrics.primarySize + (cols - 1) * metrics.primaryGap) * scale;
    const double secondaryRowW =
        (cols * metrics.secondarySize + (cols - 1) * metrics.secondaryGap +
         (metrics.hasTrash ? metrics.secondaryGap + metrics.secondarySize : 0.0)) *
        scale;
    const double widest = std::max(primaryRowW, secondaryRowW);
    if (!(widest > 0) || !(boxWidth > 0) || widest <= boxWidth) return 1.0;
    return boxWidth / widest;
}

// Lay out the loadout.
// Time O(1), space O(1).
LoadoutLayout layoutLoadout(Rect box, const LoadoutMetrics& metrics, double scale) {
    const double primarySize = metrics.primarySize * scale;
    const double secondarySize = metrics.secondarySize * scale;
    const double primaryGap = metrics.primaryGap * scale;
    const double secondaryGap = metrics.secondaryGap * scale;
    const double primaryMargin = metrics.primaryMargin * scale;
    const double secondaryMargin = metrics.secondaryMargin * scale;
    const int cols = kLoadoutBarPrimary;

    const double primaryRowW = cols * primarySize + (cols - 1) * primaryGap;
    // The secondary row's width counts the trash where there is one, which is
    // part of why the two rows do not share a start x; the other part is that
    // its slots are smaller. Both rows are centred in the box either way.
    const double secondaryRowW = cols * secondarySize + (cols - 1) * secondaryGap +
                                 (metrics.hasTrash ? secondaryGap + secondarySize : 0.0);
    const double primaryStartX = box.x + (box.w - primaryRowW) * 0.5;
    const double secondaryStartX = box.x + (box.w - secondaryRowW) * 0.5;

    const double bottomPad = metrics.bottomPad + secondaryMargin;
    const double secondaryY = box.y + box.h - bottomPad - secondarySize;
    const double primaryY = secondaryY - secondaryMargin - primaryMargin - primarySize;

    LoadoutLayout out;
    for (int i = 0; i < cols; ++i) {
        out.slots[static_cast<std::size_t>(i)] = {primaryStartX + i * (primarySize + primaryGap),
                                                  primaryY, primarySize, primarySize};
        out.slots[static_cast<std::size_t>(cols + i)] = {secondaryStartX +
                                                             i * (secondarySize + secondaryGap),
                                                         secondaryY, secondarySize, secondarySize};
    }
    out.trash = {secondaryStartX + cols * (secondarySize + secondaryGap), secondaryY, secondarySize,
                 secondarySize};
    return out;
}

} // namespace

// Check whether the position is in the game loadout bar height.
// Time O(1), space O(1).
double inGameLoadoutBarHeight(bool classic, double viewWidth) {
    // The primary row's top, measured from the bottom edge: everything
    // layoutLoadout stacks between the two, at the in-game scale -- and at
    // whatever that scale had to give back to fit a narrow viewport, so this
    // stays the height of the bar actually drawn.
    const LoadoutMetrics& metrics = loadoutMetrics(classic);
    const double scale = metrics.inGameScale * loadoutFitScale(metrics, viewWidth, metrics.inGameScale);
    return metrics.bottomPad + (metrics.secondaryMargin + metrics.secondarySize +
                                metrics.secondaryMargin + metrics.primaryMargin + metrics.primarySize) *
                                   scale;
}

// Get the title hints offset y.
// Time O(1), space O(1).
double titleHintsOffsetY(bool classic) {
    const LoadoutMetrics& metrics = loadoutMetrics(classic);
    // The lowest slot edge the title box holds, then whatever hangs under it.
    // The hints start just inside the box's own lower edge when nothing does,
    // which is where the reference puts them.
    const double rowBottom =
        kTitleLoadoutDrop + kTitleLoadoutHeight - metrics.bottomPad - metrics.secondaryMargin;
    return rowBottom + (metrics.capsBelow ? kLoadoutCapBelow + 10.0 : 9.0);
}

// Get the title loadout top y.
// Time O(1), space O(1).
double titleLoadoutTopY(bool classic) {
    const LoadoutMetrics& metrics = loadoutMetrics(classic);
    // Stacked up from the box's bottom exactly as layoutLoadout stacks it, at
    // the title's full scale: the box is wider than either row, so nothing is
    // ever shrunk to fit here.
    const double primaryTop = kTitleLoadoutDrop + kTitleLoadoutHeight - metrics.bottomPad -
                              metrics.secondaryMargin * 2.0 - metrics.secondarySize -
                              metrics.primaryMargin - metrics.primarySize;
    return metrics.capsBelow ? primaryTop : primaryTop - kLoadoutCapAbove - kLoadoutCapReachY;
}

namespace {

/// One slot's chrome: a darker rounded plate with a SHARP inner fill, never a
/// stroke. Both insets are proportions of the slot so the secondary row reads
/// as the same object at a smaller size.
/// Render the loadout slot.
/// Time O(1), space O(1).
void drawLoadoutSlot(Canvas& canvas, Rect r, std::uint32_t fill, bool highlighted) {
    const double lineW = r.w / 12.0;
    const double radius = r.w / 20.0;
    setFill(canvas, shade(fill, 0.80));
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w),
                     static_cast<float>(r.h), static_cast<float>(radius));
    canvas.fill();

    // Build the inner.
    // Callback time O(1), space O(1).
    const auto inner = [&] {
        canvas.fillRect(static_cast<float>(r.x + lineW), static_cast<float>(r.y + lineW),
                        static_cast<float>(r.w - lineW * 2), static_cast<float>(r.h - lineW * 2));
    };
    setFill(canvas, fill);
    inner();
    if (!highlighted) return;
    setFill(canvas, kPaper, 0.12);
    inner();
}

/// The bracketed key caption above a primary slot, and the [T] beside the
/// trash. Slightly translucent, which is what keeps it from competing with the
/// petal names inside the slots.
/// Render the key label.
/// Time O(bytes + pixels), space O(bytes + pixels).
void drawKeyLabel(Canvas& canvas, const std::string& label, double x, double y, Align align) {
    TextStyle style;
    style.size = 16.0;
    style.fill = kPaper;
    style.stroke = kInk;
    style.align = align;
    style.baseline = Baseline::Middle;
    canvas.setGlobalAlpha(0.85f);
    text(canvas, label, x, y, style);
    canvas.setGlobalAlpha(1.0f);
}

/// The row K or L puts up in place of the second one while held: one grey tile
/// per saved loadout of that bank.
constexpr std::uint32_t kPresetSlotFill = 0x767676u;
constexpr std::uint32_t kPresetNameFill = 0x9C9C9Cu;

/// One preset's tile: the slot chrome in grey, the preset's name ("K1") set
/// large and faint across it, and over that the first petal the preset
/// equips. The petal goes on bare, without a rarity plate -- the tile stands
/// for a whole loadout, not for that one petal. A preset never saved is the
/// name alone.
/// Render the preset slot.
/// Time O(items + T), space O(S) (including text() and drawPetalCluster()).
void drawPresetSlot(Canvas& canvas, const SpriteCache& sprites, Rect r, const std::string& name,
                    const std::vector<Profile::Slot>& preset, bool highlighted, double timeSeconds) {
    TextCaptureScope off(false);
    drawLoadoutSlot(canvas, r, kPresetSlotFill, highlighted);
    TextStyle style;
    style.size = std::round(r.h * 0.42);
    style.fill = kPresetNameFill;
    style.align = Align::Centre;
    style.baseline = Baseline::Middle;
    text(canvas, name, r.x + r.w * 0.5, r.y + r.h * 0.5, style);

    const auto face = std::find_if(preset.begin(), preset.end(),
                                   // Check whether the entry matches.
                                   // Callback time O(1), space O(1).
                                   [](const Profile::Slot& slot) { return !slot.empty(); });
    if (face == preset.end() || face->petalIndex >= content().petalCount()) return;
    // One icon at the common size, whatever the rarity: a mythic basic's
    // five-petal clump would bury the name it is sitting on. Its colours are
    // still its own tier's, for a petal repainted by rarity.
    const PetalStats stats = content().petalStats(face->petalIndex, Rarity::Common);
    const double scale = std::min(r.w, r.h) / kItemTileDesign * kItemTileIconScale;
    canvas.save();
    canvas.translate(static_cast<float>(r.x + r.w * 0.5), static_cast<float>(r.y + r.h * 0.5));
    canvas.scale(static_cast<float>(scale), static_cast<float>(scale));
    drawPetalCluster(canvas, sprites, face->petalIndex, face->rarity, stats.size, 1, 0.0, 0.0, 0.0,
                     timeSeconds);
    canvas.restore();
}

/// Folds what a kept layer shows into one key (see ui::beginKeptLayer). Not a
/// hash anyone stores: it only has to change when its inputs do.
struct LayerKey {
    std::uint64_t value = 1469598103934665603ull;
    // Combine the layer key.
    // Time O(1), space O(1).
    void fold(std::uint64_t v) {
        value = (value ^ v) * 1099511628211ull;
        value ^= value >> 29;
    }
    // Add an entry to the layer key.
    // Time O(1), space O(1).
    template <typename T, typename = std::enable_if_t<std::is_integral_v<T>>>
    void add(T v) {
        fold(static_cast<std::uint64_t>(static_cast<std::int64_t>(v)));
    }
    /// A real number, to 1/steps of a unit: an ease that creeps by a
    /// thousandth of a pixel forever must not repaint forever.
    /// Add an entry to the layer key.
    /// Time O(1), space O(1).
    void add(double v, double steps) { add(static_cast<std::int64_t>(std::llround(v * steps))); }
    // Add an entry to the layer key.
    // Time O(1), space O(1).
    void add(const Rect& r) {
        add(r.x, 256.0);
        add(r.y, 256.0);
        add(r.w, 256.0);
        add(r.h, 256.0);
    }
    // Add an entry to the layer key.
    // Time O(1), space O(1).
    void add(const std::string& s) { add(std::hash<std::string>{}(s)); }
};

/// Advances the secondary selection to the next non-empty slot in `step`'s
/// direction, or -1 when the whole row is empty. Takes the loadout the bar is
/// SHOWING, which for a few frames after an edit is not the profile's.
/// Get the cycle secondary.
/// Time O(1), space O(1).
int cycleSecondary(const std::vector<Profile::Slot>& loadout, int current, int step) {
    int cur = current < 0 ? -1 : current;
    for (int i = 0; i < kLoadoutBarPrimary; ++i) {
        cur = (cur + step + kLoadoutBarPrimary) % kLoadoutBarPrimary;
        const auto at = static_cast<std::size_t>(kLoadoutBarPrimary + cur);
        if (at < loadout.size() && !loadout[at].empty()) return cur;
    }
    return -1;
}

} // namespace

// Get the menu label.
// Time O(1), space O(1).
const char* menuLabel(MenuId id) {
    const int i = menuIndex(id);
    return (i >= 0 && i < kMenuCount) ? kMenus[static_cast<std::size_t>(i)].label : "";
}

// Get the key name.
// Time O(1), space O(1).
const char* keyName(Key key) {
    switch (key) {
        case Key::A:
            return "A";
        case Key::B:
            return "B";
        case Key::C:
            return "C";
        case Key::D:
            return "D";
        case Key::E:
            return "E";
        case Key::F:
            return "F";
        case Key::G:
            return "G";
        case Key::H:
            return "H";
        case Key::I:
            return "I";
        case Key::J:
            return "J";
        case Key::K:
            return "K";
        case Key::L:
            return "L";
        case Key::M:
            return "M";
        case Key::N:
            return "N";
        case Key::O:
            return "O";
        case Key::P:
            return "P";
        case Key::Q:
            return "Q";
        case Key::R:
            return "R";
        case Key::S:
            return "S";
        case Key::T:
            return "T";
        case Key::U:
            return "U";
        case Key::V:
            return "V";
        case Key::W:
            return "W";
        case Key::X:
            return "X";
        case Key::Y:
            return "Y";
        case Key::Z:
            return "Z";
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
        case Key::Escape:
            return "Esc";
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
        case Key::Left:
            return "Left";
        case Key::Right:
            return "Right";
        case Key::Up:
            return "Up";
        case Key::Down:
            return "Down";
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
        default:
            return "Unbound";
    }
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

namespace {

/// The other half of a modifier pair, or Key::Unknown for everything else.
/// Get the paired key.
/// Time O(1), space O(1).
Key pairedKey(Key key) {
    switch (key) {
        case Key::LeftShift:
            return Key::RightShift;
        case Key::RightShift:
            return Key::LeftShift;
        case Key::LeftCtrl:
            return Key::RightCtrl;
        case Key::RightCtrl:
            return Key::LeftCtrl;
        case Key::LeftAlt:
            return Key::RightAlt;
        case Key::RightAlt:
            return Key::LeftAlt;
        default:
            return Key::Unknown;
    }
}

} // namespace

// Get the admin cursor chord.
// Time O(1), space O(1).
AdminCursorChord adminCursorChord(const Window& window, bool enabled) {
    return adminCursorChord(enabled, window.keyDown(Key::Minus), window.keyDown(Key::Backspace),
                            window.shiftHeld(), window.keyDown(Key::Equals), window.ctrlHeld());
}

// Check the bound key down.
// Time O(1), space O(1).
bool boundKeyDown(const Window& window, Key key) {
    if (key == Key::Unknown) return false;
    const Key other = pairedKey(key);
    return window.keyDown(key) || (other != Key::Unknown && window.keyDown(other));
}

// Check whether the bound key is pressed.
// Time O(1), space O(1).
bool boundKeyPressed(const Window& window, Key key) {
    if (key == Key::Unknown) return false;
    const Key other = pairedKey(key);
    return window.keyPressed(key) || (other != Key::Unknown && window.keyPressed(other));
}

// Get the control meta.
// Time O(1), space O(1).
const ControlMeta& controlMeta(ControlAction action) {
    static constexpr ControlMeta kUnbound{"", Key::Unknown, MenuId::None};
    const int i = static_cast<int>(action);
    if (i < 0 || i >= kControlCount) return kUnbound;
    return kControls[static_cast<std::size_t>(i)];
}

// Initialize the client settings.
// Time O(1), space O(1).
ClientSettings::ClientSettings() {
    for (int i = 0; i < kMenuCount; ++i) {
        hotkeys[static_cast<std::size_t>(i)] = kMenus[static_cast<std::size_t>(i)].defaultKey;
    }
    for (int i = 0; i < kControlCount; ++i) {
        controls[static_cast<std::size_t>(i)] = kControls[static_cast<std::size_t>(i)].defaultKey;
    }
}

// Get the control key.
// Time O(1), space O(1).
Key ClientSettings::controlKey(ControlAction action) const {
    const ControlMeta& meta = controlMeta(action);
    if (meta.menu != MenuId::None) return hotkeys[static_cast<std::size_t>(meta.menu)];
    const int i = static_cast<int>(action);
    if (i < 0 || i >= kControlCount) return Key::Unknown;
    return controls[static_cast<std::size_t>(i)];
}

// Bind the control.
// Time O(1), space O(1).
void ClientSettings::bindControl(ControlAction action, Key key) {
    const int i = static_cast<int>(action);
    if (i < 0 || i >= kControlCount) return;
    const ControlMeta& meta = controlMeta(action);
    if (meta.menu == MenuId::None) {
        controls[static_cast<std::size_t>(i)] = key;
        return;
    }
    for (int other = 1; other < kMenuCount; ++other) {
        if (hotkeys[static_cast<std::size_t>(other)] == key) {
            hotkeys[static_cast<std::size_t>(other)] = Key::Unknown;
        }
    }
    hotkeys[static_cast<std::size_t>(meta.menu)] = key;
}

// Check for a favorite petal.
// Time O(bytes + petals), space O(1).
bool ClientSettings::isFavoritePetal(const std::string& id) const {
    return std::find(favoritePetals.begin(), favoritePetals.end(), id) != favoritePetals.end();
}

// Toggle the favorite petal.
// Time O(petals + bytes), space O(1) (amortized).
void ClientSettings::toggleFavoritePetal(const std::string& id) {
    if (id.empty()) return;
    const auto it = std::find(favoritePetals.begin(), favoritePetals.end(), id);
    if (it != favoritePetals.end())
        favoritePetals.erase(it);
    else
        favoritePetals.push_back(id);
}

// Load the client settings.
// Time O(bytes^2 + T), space O(bytes) (amortized).
bool ClientSettings::load(const std::string& path) {
    std::ifstream file(path);
    if (!file) return false;
    std::string key;
    std::string value;
    // A settings file is a comfort, not a contract: an unreadable line is
    // skipped and the default kept, rather than the whole file being rejected.
    // Whether the six-tab chat mask was in the file, which outranks the older
    // five-tab line wherever in the file the two are.
    bool sawChatTabs = false;
    while (file >> key >> value) {
        const int number = std::atoi(value.c_str());
        if (key == "names")
            render.names = number != 0;
        else if (key == "healthBars")
            render.healthBars = number != 0;
        else if (key == "damageNumbers")
            render.damageNumbers = number != 0;
        else if (key == "hitboxes")
            render.hitboxes = number != 0;
        else if (key == "hideOtherPetals")
            render.hideOtherPetals = number != 0;
        else if (key == "hideOtherPets")
            render.hideOtherPets = number != 0;
        else if (key == "hideMobsBelow")
            render.hideMobsBelow = std::clamp(number, 0, kHideBelowChoices - 1);
        else if (key == "hideDropsBelow")
            render.hideDropsBelow = std::clamp(number, 0, kHideBelowChoices - 1);
        else if (key == "hideOtherDamage")
            render.hideOtherDamage = number != 0;
        else if (key == "screenShake")
            render.screenShake = number != 0;
        else if (key == "mobDeathAnim")
            render.mobDeathAnimation = number != 0;
        else if (key == "dynamicSkybox")
            render.dynamicSkybox = number != 0;
        else if (key == "antialiasing")
            render.antialiasing = number != 0;
        else if (key == "ultraParticles")
            render.ultraParticles = number != 0;
        else if (key == "mobAnimFps") {
            render.mobAnimationFps =
                clamp(std::atof(value.c_str()), 5.0, WorldRenderer::kMobAnimationUncapped);
        } else if (key == "consoleLogs")
            showConsoleLogs = number != 0;
        else if (key == "chat")
            showChat = number != 0;
        else if (key == "chatTabs") {
            chatChannels = static_cast<std::uint8_t>(number & kChatChannelsAll);
            sawChatTabs = true;
        }
        // `chatChannels` is what that line was called before `chatTabs`, in
        // two formats under the one name. Every build up to da5936d7 had five
        // tabs and wrote five bits. da5936d7 to d47055a7 -- one day's builds,
        // 2026-10-08, shipped in dist/ -- had the Admin tab as well and wrote
        // six, Admin in bit 5, read back with `& 0x3F` and no migration. The
        // value cannot say which wrote it below 32, so it is read as the
        // five-bit kind: the five choices kept, and the Admin tab shown, as
        // every tab is until it is unticked. A set bit 5 can only be a six-bit
        // file's, and the OR leaves it as it was.
        //
        // What that costs: a player who hid the Admin tab in those one-day
        // builds gets it back, once -- the next save writes `chatTabs` with
        // it on, and an untick from then on sticks. It is the safe way round.
        // A clear bit 5 is far more often a five-tab file than a choice: the
        // six-bit loader read every upgrader's five-tab file as Admin hidden
        // and saved it back that way, so reading it as hidden would keep
        // announcements out of the transcript of everybody who came up from
        // the five-tab client without ever choosing that, to spare a few a
        // second click. Showing a tab hides nothing; the banner ignores the
        // setting either way (App::drawAdminAnnouncement). Only ever written
        // under the new name, so this runs once per file.
        else if (key == "chatChannels") {
            if (!sawChatTabs) {
                chatChannels =
                    static_cast<std::uint8_t>((number & kChatChannelsBeforeAdmin) | kChatAdminChannel);
            }
        } else if (key == "stats")
            showStats = number != 0;
        else if (key == "marketRarity") {
            int low, high;
            if (collectionRarityFilter(value, low, high)) marketRarityFilter = value;
        } else if (key == "marketListings")
            marketListingSort = std::clamp(int(number), 0, 2);
        else if (key == "marketOrders")
            marketOrderSort = std::clamp(int(number), 0, 2);
        else if (key == "debugButton")
            showDebugButton = number != 0;
        else if (key == "adminsOnBoard")
            showAdminsOnLeaderboard = number != 0;
        else if (key == "changelogSeen")
            changelogSeen = number;
        else if (key == "craftNotices")
            craftNotices = std::clamp(int(number), 0, 0xF);
        else if (key == "zoom")
            zoom = clamp(std::atof(value.c_str()), kMinZoom, kMaxZoom);
        else if (key == "smoothing")
            interpolation = clamp(std::atof(value.c_str()), 0.05, 0.5);
        // What `smoothing` was called while the default was the browser build's.
        // The file always wrote it, so the old default here is a slider nobody
        // moved and takes the new one. Never written again.
        else if (key == "interp") {
            const double saved = std::atof(value.c_str());
            if (std::fabs(saved - kOldDefaultInterpolationAmount) > 1e-6) {
                interpolation = clamp(saved, 0.05, 0.5);
            }
        } else if (key == "renderScale")
            renderScale = clamp(std::atof(value.c_str()), 0.25, 1.0);
        else if (key == "desynchronized")
            desynchronizedCanvas = number != 0;
        else if (key == "gpu")
            gpuAcceleration = number != 0;
        else if (key == "spawn")
            spawnChoice = (value == "-" ? std::string() : value);
        // `biome` is what this line was called before spawn points replaced the
        // biome picker. Still read, so an existing settings file keeps whatever
        // the player had chosen; only ever written under the new name.
        else if (key == "biome")
            spawnChoice = (value == "-" ? std::string() : value);
        else if (key == "prestige")
            prestige = number != 0;
        else if (key == "mouseControls")
            useMouseControls = number != 0;
        else if (key == "invertAttack")
            invertAttack = number != 0;
        else if (key == "invertDefend")
            invertDefend = number != 0;
        else if (key == "classicLoadout")
            classicLoadoutBar = number != 0;
        else if (key == "autoSaveLoadouts")
            autoSaveLoadouts = number != 0;
        else if (key == "antennaeZoomAnim")
            antennaeZoomAnimation = number != 0;
        else if (key == "superMessages")
            showSuperMessages = number != 0;
        else if (key == "mobDamageBoard")
            showMobDamageBoard = number != 0;
        else if (key == "mobDamageBoardSuper")
            showMobDamageBoardSuper = number != 0;
        else if (key == "exploreInfinite")
            exploreInfinite = number != 0;
        // The key being on disk at all is the choice: an absent one leaves the
        // device to answer, which is what touchControlsWanted does with it.
        else if (key == "requestMobile") {
            requestMobile = number != 0;
            requestMobileChosen = true;
        } else if (key == "tutorialDone")
            tutorialCompleted = number != 0;
        else if (key == "tutorialStep")
            tutorialStep = number;
        else if (key == "notifRead")
            readNotifications.push_back(value);
        else if (key == "favPetal") {
            if (!isFavoritePetal(value)) favoritePetals.push_back(value);
        } else if (key.rfind("key.", 0) == 0) {
            const int slot = std::atoi(key.c_str() + 4);
            if (slot > 0 && slot < kMenuCount && menuKeyIsRebindable(slot) && number > 0 &&
                number < static_cast<int>(Key::Count)) {
                hotkeys[static_cast<std::size_t>(slot)] = static_cast<Key>(number);
            }
        }
        // Unknown is a real value here, unlike a menu hotkey: a row can be
        // left bound to nothing, and a zero must not fall back to the default.
        else if (key.rfind("ctl.", 0) == 0) {
            const int slot = std::atoi(key.c_str() + 4);
            if (slot >= 0 && slot < kControlCount && number >= 0 &&
                number < static_cast<int>(Key::Count)) {
                controls[static_cast<std::size_t>(slot)] = static_cast<Key>(number);
            }
        }
    }
    return true;
}

// Save the client settings.
// Time O(items + petals + bytes), space O(bytes).
bool ClientSettings::save(const std::string& path) const {
    std::ofstream file(path, std::ios::trunc);
    if (!file) return false;
    file << "names " << (render.names ? 1 : 0) << '\n'
         << "healthBars " << (render.healthBars ? 1 : 0) << '\n'
         << "damageNumbers " << (render.damageNumbers ? 1 : 0) << '\n'
         << "hitboxes " << (render.hitboxes ? 1 : 0) << '\n'
         << "hideOtherPetals " << (render.hideOtherPetals ? 1 : 0) << '\n'
         << "hideOtherPets " << (render.hideOtherPets ? 1 : 0) << '\n'
         << "hideMobsBelow " << render.hideMobsBelow << '\n'
         << "hideDropsBelow " << render.hideDropsBelow << '\n'
         << "hideOtherDamage " << (render.hideOtherDamage ? 1 : 0) << '\n'
         << "screenShake " << (render.screenShake ? 1 : 0) << '\n'
         << "mobDeathAnim " << (render.mobDeathAnimation ? 1 : 0) << '\n'
         << "dynamicSkybox " << (render.dynamicSkybox ? 1 : 0) << '\n'
         << "antialiasing " << (render.antialiasing ? 1 : 0) << '\n'
         << "ultraParticles " << (render.ultraParticles ? 1 : 0) << '\n'
         << "mobAnimFps " << render.mobAnimationFps << '\n'
         << "consoleLogs " << (showConsoleLogs ? 1 : 0) << '\n'
         << "chat " << (showChat ? 1 : 0) << '\n'
         << "chatTabs " << static_cast<int>(chatChannels) << '\n'
         << "stats " << (showStats ? 1 : 0) << '\n'
         << "marketRarity " << (marketRarityFilter.empty() ? "All" : marketRarityFilter) << '\n'
         << "marketListings " << marketListingSort << '\n'
         << "marketOrders " << marketOrderSort << '\n'
         << "debugButton " << (showDebugButton ? 1 : 0) << '\n'
         << "adminsOnBoard " << (showAdminsOnLeaderboard ? 1 : 0) << '\n'
         << "changelogSeen " << changelogSeen << '\n'
         << "craftNotices " << craftNotices << '\n'
         << "zoom " << zoom << '\n'
         << "smoothing " << interpolation << '\n'
         << "renderScale " << renderScale << '\n'
         << "desynchronized " << (desynchronizedCanvas ? 1 : 0) << '\n'
         << "gpu " << (gpuAcceleration ? 1 : 0)
         << '\n'
         // A dash rather than an empty field: the reader splits on whitespace,
         // and an empty value would swallow the next key as its own.
         << "spawn " << (spawnChoice.empty() ? std::string("-") : spawnChoice) << '\n'
         << "prestige " << (prestige ? 1 : 0) << '\n'
         << "mouseControls " << (useMouseControls ? 1 : 0) << '\n'
         << "invertAttack " << (invertAttack ? 1 : 0) << '\n'
         << "invertDefend " << (invertDefend ? 1 : 0) << '\n'
         << "classicLoadout " << (classicLoadoutBar ? 1 : 0) << '\n'
         << "autoSaveLoadouts " << (autoSaveLoadouts ? 1 : 0) << '\n'
         << "antennaeZoomAnim " << (antennaeZoomAnimation ? 1 : 0) << '\n'
         << "superMessages " << (showSuperMessages ? 1 : 0) << '\n'
         << "mobDamageBoard " << (showMobDamageBoard ? 1 : 0) << '\n'
         << "mobDamageBoardSuper " << (showMobDamageBoardSuper ? 1 : 0) << '\n'
         << "exploreInfinite " << (exploreInfinite ? 1 : 0) << '\n'
         << "tutorialDone " << (tutorialCompleted ? 1 : 0) << '\n'
         << "tutorialStep " << tutorialStep << '\n';
    // Written only once the player has actually chosen. Writing the resolved
    // value instead would pin whatever the device answered on the first run,
    // and a phone that opened the game on a desktop-shaped browser would be
    // stuck without touch controls it never turned down.
    if (requestMobileChosen) file << "requestMobile " << (requestMobile ? 1 : 0) << '\n';
    // Capped at the server's own retention: it keeps the last thousand
    // notifications, so a read mark older than that can never be asked about
    // again and would only grow this file forever. The tail is the newest.
    constexpr std::size_t kReadMarkCap = 1000;
    const std::size_t firstMark =
        readNotifications.size() > kReadMarkCap ? readNotifications.size() - kReadMarkCap : 0;
    for (std::size_t i = firstMark; i < readNotifications.size(); ++i) {
        file << "notifRead " << readNotifications[i] << '\n';
    }
    for (const std::string& id : favoritePetals)
        file << "favPetal " << id << '\n';
    for (int i = 1; i < kMenuCount; ++i) {
        if (!menuKeyIsRebindable(i)) continue;
        file << "key." << i << ' ' << static_cast<int>(hotkeys[static_cast<std::size_t>(i)]) << '\n';
    }
    // The menu-backed rows are already above as key.<menu>; writing their
    // unused slots too would leave two spellings of one binding on disk.
    for (int i = 0; i < kControlCount; ++i) {
        if (kControls[static_cast<std::size_t>(i)].menu != MenuId::None) continue;
        file << "ctl." << i << ' ' << static_cast<int>(controls[static_cast<std::size_t>(i)]) << '\n';
    }
    return static_cast<bool>(file);
}

// ---------------------------------------------------------------------------
// MenuSystem
// ---------------------------------------------------------------------------

// Toggle the menu.
// Time O(T), space O(S) (including reset()).
void MenuSystem::toggle(MenuId id) {
    const bool marketNpc = id == MenuId::Crafting && nearbyNpc_ == NpcService::Market;
    if (marketNpc) {
        id = MenuId::Shop;
        if (open_ == id) {
            shop_.reset(ShopPanel::Mode::Market);
            return;
        }
    }
    // Opening a second menu closes the first. They share an anchor, so two at
    // once would be one menu with another hidden behind it.
    const bool opening = open_ != id;
    open_ = opening ? id : MenuId::None;
    drag_.clear();
    // A panel opens with no search text and nothing staged, and most at the
    // top of their list -- not the crafting grid, which keeps its scroll. Reopening onto whatever was left behind is how a player ends up
    // staring at an empty grid because a filter they forgot is still applied.
    if (!opening) return;
    // From below the viewport every time, even when the card it replaces was
    // already seated: the browser shell it mirrors starts each open from
    // `translateY(100vh)`.
    panelSlide_ = 0.0;
    switch (id) {
        case MenuId::Inventory:
            inventory_.reset();
            break;
        // Every face of the craft menu: which one shows is decided per
        // frame by where the flower is standing, so any of them may be the
        // one this open ends up drawing.
        case MenuId::Crafting:
            crafting_.reset();
            absorb_.reset();
            oracle_.reset();
            trader_.reset();
            titan_.reset();
            assembler_.reset();
            killCoins_.reset();
            break;
        case MenuId::Talents:
            talents_.reset();
            break;
        case MenuId::Gallery:
            gallery_.reset();
            break;
        case MenuId::Shop:
            shop_.reset(marketNpc ? ShopPanel::Mode::Market : ShopPanel::Mode::Shop);
            break;
        case MenuId::Skins:
            skins_.reset();
            break;
        case MenuId::Leaderboard:
            leaderboard_.reset();
            break;
        case MenuId::WeeklyBoard:
            weekly_.reset();
            break;
        case MenuId::Settings:
            settings_panel_.reset();
            break;
        case MenuId::Changelog:
            changelog_.reset();
            break;
        case MenuId::Notifications:
            notifications_.reset();
            break;
        case MenuId::Guild:
            guild_.reset();
            break;
        case MenuId::Friends:
            friends_.reset();
            break;
        case MenuId::Debug:
            debug_.reset();
            break;
        case MenuId::AdminDb:
            adminDb_.reset();
            break;
        case MenuId::AdminDashboard:
            adminDashboard_.reset();
            break;
        case MenuId::Assets:
            assets_.reset();
            break;
        case MenuId::Account:
            account_.reset();
            break;
        case MenuId::PollCreator:
            pollCreator_.reset();
            break;
        case MenuId::AdminHistory:
            adminHistory_.reset();
            break;
        case MenuId::PlayerProfile:
            playerProfile_.reset();
            break;
        case MenuId::Achievements:
            achievements_.reset();
            break;
        default:
            break;
    }
}

// Close the menu.
// Time O(1), space O(1).
void MenuSystem::close() {
    open_ = MenuId::None;
    drag_.clear();
}

// Handle the keys.
// Time O(T), space O(S) (including toggle()).
bool MenuSystem::handleKeys(Window& window, bool adminCursorEnabled) {
    // A settings row waiting for a key must swallow every key: binding the
    // inventory to G should not also open the bestiary on the way past.
    if (settings_panel_.capturingKey()) return true;
    if (wantsText_) return false;
    // A shortcut is not a hotkey. Every menu binding is a bare letter, so
    // without this Ctrl/Cmd+C opens the forge on its way to copying a
    // selection, and Cmd+A opens the bestiary. Not the modifier ROW being
    // rebound -- capturingKey above has already claimed the keyboard for that.
    if (window.ctrlHeld()) return false;
    // Claim the complete admin chord before any zoom, menu or loadout binding.
    if (inGame_ && adminCursorChord(window, adminCursorEnabled) != AdminCursorChord::None) return true;

    // Escape gets no special case: it is the settings panel's hotkey and is
    // read from kMenus with the rest of them below, so it toggles that panel
    // exactly as Z toggles the inventory. Nothing else in the client claims
    // it while a game is running -- it no longer closes an arbitrary panel,
    // and it no longer leaves to the title screen.

    // K and L are held to name a saved loadout, so in game their press is
    // held back and a release with no number in between stands in for it --
    // see presetTapArmed_. `pressed`/`boundPressed` are keyPressed and
    // boundKeyPressed with that substitution made; every action below asks
    // them, so whichever action the tap reaches is the one the press would
    // have reached.
    static constexpr Key kPresetBankKeys[kLoadoutPresetBanks] = {Key::K, Key::L};
    Key tapped = Key::Unknown;
    for (int bank = 0; bank < kLoadoutPresetBanks; ++bank) {
        const Key key = kPresetBankKeys[bank];
        bool& armed = presetTapArmed_[static_cast<std::size_t>(bank)];
        if (!inGame_) {
            armed = false;
            continue;
        }
        if (window.keyPressed(key)) armed = true;
        if (window.keyDown(key) && presetBankShown_ < 0) presetBankShown_ = bank;
        if (window.keyReleased(key)) {
            if (armed) tapped = key;
            armed = false;
        }
    }
    // Check for a bank key.
    // Callback time O(1), space O(1).
    const auto isBankKey = [&](Key key) {
        return inGame_ && (key == kPresetBankKeys[0] || key == kPresetBankKeys[1]);
    };
    // Check whether the control was pressed.
    // Callback time O(1), space O(1).
    const auto pressed = [&](Key key) {
        if (key == Key::Unknown) return false;
        return isBankKey(key) ? key == tapped : window.keyPressed(key);
    };
    // Check whether the bound is pressed.
    // Callback time O(1), space O(1).
    const auto boundPressed = [&](Key key) {
        if (key == Key::Unknown) return false;
        return isBankKey(key) ? key == tapped : boundKeyPressed(window, key);
    };

    // Zoom, and further down the hitbox and mouse-control switches: the three
    // settings a key changes mid-game. All three are the game screen's alone,
    // exactly as the browser binds them inside Game's own keydown -- there is
    // no world to zoom on the title screen. Zoom is tested before the menu
    // keys and the two switches after them, which is the order the browser
    // tests them in: that order decides which action a key bound to two of
    // them reaches, and this client has to decide it the same way.
    if (inGame_) {
        if (boundPressed(settings_.controlKey(ControlAction::ZoomOut))) {
            settings_.zoom = clamp(settings_.zoom - kZoomKeyStep, kMinZoom, kMaxZoom);
            return true;
        }
        if (boundPressed(settings_.controlKey(ControlAction::ZoomIn))) {
            settings_.zoom = clamp(settings_.zoom + kZoomKeyStep, kMinZoom, kMaxZoom);
            return true;
        }
    }

    // The loadout keys are recorded rather than acted on: only drawLoadoutBar
    // has the network client and the account's loadout to act with.
    //
    // And they are the game screen's alone. The browser binds Q/E/T and the
    // number row inside Game's own keydown; the title screen's inventory
    // manager has no keyboard path to the bar at all, only drag and drop.
    //
    // Holding the modern wheel adjusts speed continuously. Only a fresh
    // press consumes the hotkey, so numbers still work while changing speed.
    if (inGame_) {
        if (settings_.classicLoadoutBar) {
            if (window.keyPressed(Key::E) || window.keyPressed(Key::Q)) {
                pendingCycle_ = window.keyPressed(Key::E) ? 1 : -1;
                return true;
            }
            if (window.keyPressed(Key::T)) {
                pendingSecondaryDelete_ = true;
                return true;
            }
        } else {
            const bool slower = window.keyDown(Key::Q) || window.keyPressed(Key::Q);
            const bool faster = window.keyDown(Key::E) || window.keyPressed(Key::E);
            spinWheel_.direction = int(faster) - int(slower);
            if (window.keyPressed(Key::Q) || window.keyPressed(Key::E)) return true;
        }
        static constexpr Key kLoadoutKeys[kLoadoutBarPrimary] = {
            Key::Num1, Key::Num2, Key::Num3, Key::Num4, Key::Num5,
            Key::Num6, Key::Num7, Key::Num8, Key::Num9, Key::Num0,
        };
        for (int i = 0; i < kLoadoutBarPrimary; ++i) {
            if (!window.keyPressed(kLoadoutKeys[i])) continue;
            // With K or L held the number names a saved loadout, not a slot:
            // K+1 loads K1, and Shift+K+1 saves the loadout there instead.
            for (int bank = 0; bank < kLoadoutPresetBanks; ++bank) {
                if (!window.keyDown(kPresetBankKeys[bank])) continue;
                pendingPreset_ = bank * kLoadoutPresetsPerBank + i;
                pendingPresetSave_ = window.shiftHeld();
                presetTapArmed_[static_cast<std::size_t>(bank)] = false;
                return true;
            }
            pendingSwapSlot_ = i;
            return true;
        }
        if (boundPressed(settings_.controlKey(ControlAction::SwapLoadoutRows))) {
            pendingRowSwap_ = true;
            return true;
        }
    }

    for (int i = 1; i < kMenuCount; ++i) {
        const Key key = settings_.hotkeys[static_cast<std::size_t>(i)];
        if (!pressed(key)) continue;
        // The bug button is the only way into the debug panel in the browser,
        // and its key is gated on the same switch.
        if (static_cast<MenuId>(i) == MenuId::Debug && !settings_.showDebugButton) continue;
        toggle(static_cast<MenuId>(i));
        return true;
    }

    if (inGame_) {
        if (boundPressed(settings_.controlKey(ControlAction::ToggleMouseControls))) {
            settings_.useMouseControls = !settings_.useMouseControls;
            return true;
        }
        if (boundPressed(settings_.controlKey(ControlAction::ToggleHitboxes))) {
            settings_.render.hitboxes = !settings_.render.hitboxes;
            return true;
        }
        // Recorded, not acted on: the DPS log is the world renderer's, which
        // the app owns and this does not.
        if (boundPressed(settings_.controlKey(ControlAction::ClearDummyDps))) {
            dummyDpsClearRequested_ = true;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Panel geometry
// ---------------------------------------------------------------------------
//
// The browser build gives every panel its own box; there is no shared anchor.
// The tall lists are `position: fixed; top: 33.33vh; left: 100px; height:
// 66.67vh` DOM shells whose width is the only thing that differs between them,
// and the overlays are canvas panels pinned at a literal (20, 72) under the
// top icon row at a fixed size. Both live here rather than in the panels so
// the anchors can be read against each other.

namespace {

/// A tall list beside the bottom icon column, as wide as its content needs.
///
/// Nothing here is clamped to the window. Every one of these panels is a
/// `position: fixed; top: 33.33vh; left: 100px; height: 66.67vh` shell with a
/// literal width, and a viewport too narrow for one simply lets it overflow --
/// it does not narrow the card and re-centre it, which would move a panel a
/// player has learnt the position of.
/// List the panel.
/// Time O(1), space O(1).
Rect listPanel(double width, int, int viewHeight) {
    const double top = static_cast<double>(viewHeight) * kMenuListTopFraction;
    const double height =
        static_cast<double>(viewHeight) * kMenuListHeightFraction - kMenuListBottomPad;
    return {kMenuInsetX, top, width, std::max(0.0, height)};
}

/// An overlay pinned under the top icon row, at a literal size. Also unclamped:
/// these are canvas panels drawn from fixed PANEL_X/PANEL_Y/PANEL_WIDTH
/// constants, and clamping the rect would leave the mouse-capture box smaller
/// than the card the panel paints for itself.
/// Get the corner panel.
/// Time O(1), space O(1).
Rect cornerPanel(double width, double height, double top, int, int) {
    return {kMenuCornerX, top, width, height};
}

} // namespace

// Find the bounds of the inventory panel.
// Time O(1), space O(1).
Rect InventoryPanel::bounds(int w, int h) {
    return listPanel(preferredWidth(), w, h);
}
// TalentsPanel::bounds is florr's seat for its window, with the window (see
// menu_talents.cpp).

/// The bestiary left the list family: it is a corner overlay, hung under the
/// top icon row beside the other read-only cards, because it is one of them --
/// nothing is dragged into or out of it, so it does not need to stand clear of
/// the loadout the way the inventory, the forge and the tree do.
/// Find the bounds of the gallery panel.
/// Time O(1), space O(1).
Rect GalleryPanel::bounds(int w, int h) {
    return cornerPanel(preferredWidth(), GalleryPanel::preferredHeight(), kMenuCornerY, w, h);
}

// Find the bounds of the shop panel.
// Time O(1), space O(1).
Rect ShopPanel::bounds(int, int) {
    // florr's seat for it: (10, 65), whatever the view's size.
    return {10.0, 65.0, preferredWidth(), preferredHeight()};
}
// Find the bounds of the skins panel.
// Time O(1), space O(1).
Rect SkinsPanel::bounds(int w, int h) {
    return cornerPanel(preferredWidth(), SkinsPanel::preferredHeight(), kMenuCornerY, w, h);
}
// Find the bounds of the leaderboard panel.
// Time O(1), space O(1).
Rect LeaderboardPanel::bounds(int w, int h) {
    return cornerPanel(preferredWidth(), 500.0, kMenuCornerY, w, h);
}
/// The weekly board is the leaderboard's size, in the same corner.
/// Find the bounds of the weekly board panel.
/// Time O(1), space O(1).
Rect WeeklyBoardPanel::bounds(int w, int h) {
    return cornerPanel(preferredWidth(), 500.0, kMenuCornerY, w, h);
}
/// Achievements is a corner overlay too, beside the leaderboard and the
/// notifications it is drawn like.
/// Find the bounds of the achievements panel.
/// Time O(1), space O(1).
Rect AchievementsPanel::bounds(int w, int h) {
    return cornerPanel(preferredWidth(), AchievementsPanel::preferredHeight(h), kMenuCornerY, w, h);
}
// Settings and debug sit two pixels higher than the other overlays, which is
// what the browser does; not worth "correcting" into disagreement with it.
// Find the bounds of the settings panel.
// Time O(1), space O(1).
Rect SettingsPanel::bounds(int w, int h) {
    return cornerPanel(preferredWidth(), 500.0, kMenuCornerY - 2.0, w, h);
}
// Find the bounds of the debug panel.
// Time O(1), space O(1).
Rect DebugPanel::bounds(int w, int h) {
    // Taller than the other corner panels by the tab row it grew, so the
    // graphs keep the room they had.
    return cornerPanel(preferredWidth(), 646.0, kMenuCornerY - 2.0, w, h);
}
// Find the bounds of the changelog panel.
// Time O(1), space O(1).
Rect ChangelogPanel::bounds(int w, int h) {
    return cornerPanel(preferredWidth(), 500.0, kMenuCornerY, w, h);
}
// Find the bounds of the notifications panel.
// Time O(1), space O(1).
Rect NotificationsPanel::bounds(int w, int h) {
    return cornerPanel(preferredWidth(), 500.0, kMenuCornerY, w, h);
}
// Find the bounds of the database panel.
// Time O(1), space O(1).
Rect AdminDbPanel::bounds(int w, int h) {
    return cornerPanel(preferredWidth(), preferredHeight(), kMenuCornerY, w, h);
}
// Find the bounds of the admin dashboard panel.
// Time O(1), space O(1).
Rect AdminDashboardPanel::bounds(int w, int h) {
    if (expanded()) return {8, 8, double(w - 16), double(h - 16)};
    return cornerPanel(preferredWidth(), preferredHeight(), kMenuCornerY, w, h);
}
// Find the bounds of the assets panel.
// Time O(1), space O(1).
Rect AssetsPanel::bounds(int w, int h) {
    return cornerPanel(preferredWidth(), preferredHeight(), kMenuCornerY, w, h);
}
// Find the bounds of the account panel.
// Time O(1), space O(1).
Rect AccountPanel::bounds(int w, int h) {
    return cornerPanel(preferredWidth(), preferredHeight(), kMenuCornerY, w, h);
}

// Get the panel bounds.
// Time O(1), space O(1).
Rect MenuSystem::panelBounds(MenuId id, int viewWidth, int viewHeight) {
    switch (id) {
        case MenuId::Inventory:
            return InventoryPanel::bounds(viewWidth, viewHeight);
        case MenuId::Talents:
            return TalentsPanel::bounds(viewWidth, viewHeight);
        case MenuId::Gallery:
            return GalleryPanel::bounds(viewWidth, viewHeight);
        case MenuId::Shop:
            return ShopPanel::bounds(viewWidth, viewHeight);
        case MenuId::Skins:
            return SkinsPanel::bounds(viewWidth, viewHeight);
        case MenuId::Leaderboard:
            return LeaderboardPanel::bounds(viewWidth, viewHeight);
        case MenuId::WeeklyBoard:
            return WeeklyBoardPanel::bounds(viewWidth, viewHeight);
        case MenuId::Settings:
            return SettingsPanel::bounds(viewWidth, viewHeight);
        case MenuId::Changelog:
            return ChangelogPanel::bounds(viewWidth, viewHeight);
        case MenuId::Notifications:
            return NotificationsPanel::bounds(viewWidth, viewHeight);
        case MenuId::Guild:
            return GuildPanel::bounds(viewWidth, viewHeight);
        case MenuId::Friends:
            return FriendsPanel::bounds(viewWidth, viewHeight);
        case MenuId::Debug:
            return DebugPanel::bounds(viewWidth, viewHeight);
        case MenuId::AdminDb:
            return AdminDbPanel::bounds(viewWidth, viewHeight);
        case MenuId::AdminDashboard:
            return AdminDashboardPanel::bounds(viewWidth, viewHeight);
        case MenuId::Assets:
            return AssetsPanel::bounds(viewWidth, viewHeight);
        case MenuId::Account:
            return AccountPanel::bounds(viewWidth, viewHeight);
        case MenuId::PollCreator:
            return PollCreatorPanel::bounds(viewWidth, viewHeight);
        case MenuId::AdminHistory:
            return AdminHistoryPanel::bounds(viewWidth, viewHeight);
        case MenuId::PlayerProfile:
            return PlayerProfilePanel::bounds(viewWidth, viewHeight);
        case MenuId::Achievements:
            return AchievementsPanel::bounds(viewWidth, viewHeight);
        default:
            return listPanel(380.0, viewWidth, viewHeight);
    }
}

// Get the craft panel bounds.
// Time O(1), space O(1).
Rect MenuSystem::craftPanelBounds(int w, int h) const {
    if (nearbyNpc_ == NpcService::KillCoins) return KillCoinsPanel::bounds(w, h);
    return slotCardBounds(craftSize_.x, craftSize_.y, w, h);
}

// Get the icon.
// Time O(bytes), space O(bytes).
const SvgDocument* MenuSystem::icon(int index) {
    if (index < 0 || index >= ui::kMenuIconCount) return nullptr;
    // Compiled on first use rather than in a constructor: the fonts and the
    // sprite cache are already loaded by then, and a client that never opens a
    // menu never pays for the artwork.
    if (icons_.empty()) icons_.resize(static_cast<std::size_t>(ui::kMenuIconCount));
    std::shared_ptr<SvgDocument>& slot = icons_[static_cast<std::size_t>(index)];
    if (!slot) {
        slot = std::make_shared<SvgDocument>(
            SvgDocument::fromString(ui::kMenuIcons[static_cast<std::size_t>(index)].svg));
    }
    return slot->empty() ? nullptr : slot.get();
}

// Draw the menu icon strip.
// Time O(1), space O(1).
const std::array<MenuSystem::StripSlot, kStripSlotCount>& MenuSystem::strip() {
    using A = StripAction;
    static const std::array<StripSlot, kStripSlotCount> kSlots = {{
        {MenuId::Settings, A::OpenMenu, "settings", true, 0xB3B3B3u},
        {MenuId::Changelog, A::OpenMenu, "changelog", true, 0x00DB3Eu},
        {MenuId::Notifications, A::OpenMenu, "notifications", true, 0x4A90E2u},
        {MenuId::Leaderboard, A::OpenMenu, "leaderboard", true, 0xE8A023u},
        {MenuId::WeeklyBoard, A::OpenMenu, "weekly", true, 0xD9622Bu},
        {MenuId::Achievements, A::OpenMenu, "achievements", true, kAchievementsSkin.fill},
        {MenuId::Guild, A::OpenMenu, "guild", true, 0x27DADEu},
        {MenuId::Friends, A::OpenMenu, "friends", true, kFriendsSkin.fill},
        {MenuId::Skins, A::OpenMenu, "skins", true, 0xC45CFFu},
        // The gallery card's own yellow (kGallerySkin).
        {MenuId::Gallery, A::OpenMenu, "mob_gallery", true, kGallerySkin.fill},
        {MenuId::Shop, A::OpenMenu, "stars", true, 0x7EF16Bu},
        // The talents button's purple, which is also the card's (kAccountSkin).
        {MenuId::Account, A::OpenMenu, "account", true, kAccountSkin.fill},
        {MenuId::None, A::Discord, "discord", true, 0x5865F2u},
        {MenuId::Debug, A::OpenMenu, "debug", true, 0x666666u},
        // The panel's own card colours, so the button says which card it opens.
        {MenuId::AdminDashboard, A::OpenMenu, "admin", true, kAdminDashboardSkin.fill},
        {MenuId::None, A::Exit, "exit_button", true, 0xFF0000u},
        {MenuId::Inventory, A::OpenMenu, "inventory", false, 0x00B3FFu},
        {MenuId::Talents, A::OpenMenu, "skills", false, 0x9D4EDDu},
        {MenuId::Crafting, A::OpenMenu, "craft", false, 0xFF9D00u},
    }};
    return kSlots;
}

// Activate the strip slot.
// Time O(bytes + T), space O(bytes + S) (including openExternalLink() and toggle()).
void MenuSystem::activateStripSlot(int index) {
    const StripSlot& slot = strip()[static_cast<std::size_t>(index)];
    switch (slot.action) {
        case StripAction::Exit:
            exitRequested_ = true;
            return;
        case StripAction::Discord:
            openExternalLink(kDiscordInvite);
            return;
        case StripAction::OpenMenu:
            break;
    }
    // Opening the panel is what marks the changelog read, which is what stops
    // the button shaking -- the same gesture, not a separate acknowledgement.
    if (slot.menu == MenuId::Changelog) settings_.changelogSeen = changelogReleaseCount();
    toggle(slot.menu);
}

// Render the icon strip.
// Time O(bytes + T), space O(bytes + S).
void MenuSystem::drawIconStrip(Canvas& canvas, Window& window, double timeSeconds) {
    stripRects_.fill(Rect{});

    const Vec2 mouse{window.mouseX(), window.mouseY()};
    const bool pressed = window.mousePressed(MouseButton::Left);
    const bool released = window.mouseReleased(MouseButton::Left);

    // Hidden slots collapse out of the layout rather than leaving a gap, so
    // the exit button lands where the row ends and not at a reserved position.
    std::array<bool, kStripSlotCount> visible{};
    for (int i = 0; i < kStripSlotCount; ++i) {
        const StripSlot& slot = strip()[static_cast<std::size_t>(i)];
        if (slot.action == StripAction::Exit) visible[static_cast<std::size_t>(i)] = inGame_;
        // The inbox, the account and where to talk about the game are seen to
        // between runs, not during one: all three belong to the title screen.
        else if (slot.action == StripAction::Discord || slot.menu == MenuId::Notifications)
            visible[static_cast<std::size_t>(i)] = !inGame_;
        else if (slot.menu == MenuId::Debug)
            visible[static_cast<std::size_t>(i)] = settings_.showDebugButton;
        // Only an account the server calls an admin is offered the console's
        // panel at all, as only it is offered the console's autocomplete rows.
        else if (slot.menu == MenuId::AdminDashboard)
            visible[static_cast<std::size_t>(i)] = adminSlotShown_;
        else if (slot.menu == MenuId::Account)
            visible[static_cast<std::size_t>(i)] = accountSlotShown_ && !inGame_;
        // Progress is an account's, so there is nothing to show without one.
        else if (slot.menu == MenuId::Achievements || slot.menu == MenuId::Friends)
            visible[static_cast<std::size_t>(i)] = accountSlotShown_;
        else
            visible[static_cast<std::size_t>(i)] = true;
    }

    // Lay both groups out first: the slide-in offset is a per-button distance
    // from the left edge, so it needs the final x before anything is drawn.
    double x = kTopIcon.inset;
    int columnCount = 0;
    for (int i = 0; i < kStripSlotCount; ++i) {
        const auto at = static_cast<std::size_t>(i);
        if (!visible[at]) continue;
        if (!strip()[at].topRow) {
            ++columnCount;
            continue;
        }
        stripRects_[at] = {x, kTopIcon.inset, kTopIcon.side, kTopIcon.side};
        x += kTopIcon.side + kTopIcon.gap;
    }
    double y = canvas.height() - kColumnIcon.inset - columnCount * kColumnIcon.side -
               std::max(0, columnCount - 1) * kColumnIcon.gap;
    for (int i = 0; i < kStripSlotCount; ++i) {
        const auto at = static_cast<std::size_t>(i);
        if (!visible[at] || strip()[at].topRow) continue;
        stripRects_[at] = {kColumnIcon.inset, y, kColumnIcon.side, kColumnIcon.side};
        y += kColumnIcon.side + kColumnIcon.gap;
    }

    // First frame: stagger every visible button so the strip cascades in.
    // After that only a false->true edge starts a slide, which is what makes
    // the exit and debug buttons sweep in when they appear.
    //
    // A button revealed while the cascade is still running takes its turn in
    // it instead of starting at once. The Account and admin buttons are the
    // ones that need this: they wait on the auth answer, which usually lands
    // halfway down the wave, and starting their slide right away put them in
    // place before the buttons to their left had moved.
    if (!stripSeeded_) {
        stripSeeded_ = true;
        slideStart_.fill(-1.0);
        double stagger = 0;
        for (int i = 0; i < kStripSlotCount; ++i) {
            if (!visible[static_cast<std::size_t>(i)]) continue;
            slideStart_[static_cast<std::size_t>(i)] = timeSeconds + stagger;
            stagger += kIconStaggerSeconds;
        }
    } else {
        for (int i = 0; i < kStripSlotCount; ++i) {
            const auto at = static_cast<std::size_t>(i);
            if (visible[at] && !stripVisible_[at])
                slideStart_[at] = timeSeconds;
            else if (!visible[at])
                slideStart_[at] = -1.0;
        }
        // Keep the wave in table order: a button that has not started moving
        // yet goes at least one stagger behind the visible button before it,
        // if that one is still sliding. A button already on its way is never
        // pulled back off-screen, and one that has landed (-1) holds nobody up.
        double previous = -1.0;
        for (int i = 0; i < kStripSlotCount; ++i) {
            const auto at = static_cast<std::size_t>(i);
            if (!visible[at]) continue;
            double& start = slideStart_[at];
            if (previous >= 0 && start >= timeSeconds) {
                start = std::max(start, previous + kIconStaggerSeconds);
            }
            previous = start;
        }
    }
    stripVisible_ = visible;

    for (int i = 0; i < kStripSlotCount; ++i) {
        const auto at = static_cast<std::size_t>(i);
        if (!visible[at]) continue;
        const StripSlot& slot = strip()[at];
        const IconStyle& style = iconStyle(slot.topRow);
        const Rect r = stripRects_[at];
        // Against the UN-translated rect: neither the slide nor the shake may
        // move a button out from under the cursor that is already on it.
        const bool hovered = insideInclusive(r, mouse);
        if (pressed && hovered) pressedSlot_ = i;

        canvas.save();
        if (slideStart_[at] >= 0) {
            const double elapsed = timeSeconds - slideStart_[at];
            const double travel = -(r.x + style.side);
            if (elapsed < 0) {
                canvas.translate(static_cast<float>(travel), 0.0f);
            } else if (elapsed < kIconSlideSeconds) {
                const double progress = elapsed / kIconSlideSeconds;
                const double eased = 1.0 - std::pow(1.0 - progress, 3.0);
                canvas.translate(static_cast<float>(travel * (1.0 - eased)), 0.0f);
            } else {
                slideStart_[at] = -1.0;
            }
        }
        if (slot.menu == MenuId::Changelog && changelogUnread()) {
            const double phase = std::fmod(timeSeconds, kShakePeriodSeconds) / kShakePeriodSeconds;
            const double cx = r.x + r.w * 0.5;
            const double cy = r.y + r.h * 0.5;
            canvas.translate(static_cast<float>(cx), static_cast<float>(cy));
            canvas.rotate(static_cast<float>(std::sin(phase * kTau) * kShakeRadians));
            canvas.translate(static_cast<float>(-cx), static_cast<float>(-cy));
        }

        // At an oracle the craft key opens the oracle, so its button wears the
        // oracle's slate -- at a trader, the trader's yellow, and at the titan,
        // its forge's charcoal: the button says which panel it will open
        // before the player presses it.
        std::uint32_t face = slot.fill;
        if (slot.menu == MenuId::Crafting && nearbyNpc_ == NpcService::Oracle) {
            face = kOracleSkin.fill;
        } else if (slot.menu == MenuId::Crafting && nearbyNpc_ == NpcService::Trader) {
            face = kTraderSkin.fill;
        } else if (slot.menu == MenuId::Crafting && nearbyNpc_ == NpcService::Titan) {
            face = kTitanSkin.fill;
        } else if (slot.menu == MenuId::Crafting && nearbyNpc_ == NpcService::Market) {
            face = 0xFFCA50u;
        } else if (slot.menu == MenuId::Crafting && nearbyNpc_ == NpcService::KillCoins) {
            face = kKillCoinsSkin.fill;
        } else if (slot.menu == MenuId::Crafting && nearbyNpc_ == NpcService::Assembler) {
            face = kAssemblerSkin.fill;
        }
        const std::uint32_t rim = borderOf(face);

        // Two filled rects rather than a stroke: the face keeps the frame's own
        // rounding one step tighter, where a centred stroke would blow the
        // outer radius out by half its width. A BUTTON, so its face is rounded
        // -- the square inner body is the panels' shape, not the controls'.
        setFill(canvas, rim);
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w),
                         static_cast<float>(r.h), static_cast<float>(style.radius));
        canvas.fill();
        setFill(canvas, face);
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(r.x + style.border), static_cast<float>(r.y + style.border),
                         static_cast<float>(r.w - style.border * 2),
                         static_cast<float>(r.h - style.border * 2),
                         static_cast<float>(std::max(0.0, style.radius - style.border * 0.5)));
        canvas.fill();

        // Press wins over hover, and it follows the button the press began on
        // even once the cursor has left it.
        if (hovered || pressedSlot_ == i) {
            setFill(canvas, pressedSlot_ == i ? kInk : kPaper, 0.15);
            canvas.beginPath();
            canvas.roundRect(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w),
                             static_cast<float>(r.h), static_cast<float>(style.radius));
            canvas.fill();
        }

        // After the tint, so the glyph is never washed out by it.
        if (const SvgDocument* glyph = icon(ui::menuIconIndex(slot.icon))) {
            glyph->renderFitted(canvas, static_cast<float>(r.x + (r.w - style.glyph) * 0.5),
                                static_cast<float>(r.y + (r.h - style.glyph) * 0.5),
                                static_cast<float>(style.glyph), static_cast<float>(timeSeconds));
        }

        // The hotkey, over the glyph in the corner it is least in the way of.
        // Read live off the settings rather than off kMenus' default, so a key
        // rebound in the settings panel relabels the button it belongs to.
        if (!slot.topRow && slot.menu != MenuId::None) {
            const Key bound = settings_.hotkeys[static_cast<std::size_t>(menuIndex(slot.menu))];
            if (bound != Key::Unknown) {
                TextStyle cap;
                cap.size = kIconKeyCapSize;
                cap.fill = kPaper;
                cap.stroke = kInk;
                cap.roundJoin = true;
                cap.align = Align::Right;
                cap.baseline = Baseline::Bottom;
                text(canvas, std::string("[") + keyName(bound) + "]", r.right() - kIconKeyCapInset,
                     r.bottom() - kIconKeyCapInset, cap);
            }
        }

        // The unread badge, over everything else the button wears. Its edges
        // hang `kBadgeOverhang` past the button's top-right corner, which puts
        // its centre inside the button by the rest of its diameter -- and the
        // strip's own inset from the screen edge is wider than the overhang,
        // so nothing of it falls off the top.
        const int badge = slot.menu == MenuId::Notifications  ? notificationsUnread_
                          : slot.menu == MenuId::Achievements ? achievementsClaimable_
                          : slot.menu == MenuId::Friends      ? friendRequests_
                                                              : 0;
        if (badge > 0) {
            const Vec2 at{r.right() + kBadgeOverhang - kBadgeRadius,
                          r.y - kBadgeOverhang + kBadgeRadius};
            setFill(canvas, kPaper);
            canvas.beginPath();
            canvas.arc(static_cast<float>(at.x), static_cast<float>(at.y),
                       static_cast<float>(kBadgeRadius + kBadgeRim), 0.0f, static_cast<float>(kTau),
                       false);
            canvas.fill();
            setFill(canvas, kBadgeRed);
            canvas.beginPath();
            canvas.arc(static_cast<float>(at.x), static_cast<float>(at.y),
                       static_cast<float>(kBadgeRadius), 0.0f, static_cast<float>(kTau), false);
            canvas.fill();

            // "99+" past the hundred, as the browser caps it -- three digits
            // would not fit the circle and a four-digit count is not a number
            // anybody reads anyway.
            TextStyle count;
            count.size = kBadgeTextSize;
            count.fill = kPaper;
            count.strokeWidth = 0;
            count.align = Align::Centre;
            text(canvas, badge > 99 ? "99+" : std::to_string(badge), at.x, at.y, count);
        }
        canvas.restore();

        // A release only counts when the press landed on the same button; a
        // drag that started on empty canvas must not activate what it ends on.
        if (released && hovered && pressedSlot_ == i) activateStripSlot(i);
    }
    if (released) pressedSlot_ = -1;
}

namespace {

/// How far through its reload the flower's slot `index` is: 0 the moment it
/// broke, 1 once it is back. The wedge is drawn from this, so a slot that is
/// not reloading has to read as 1 rather than as 0.
///
/// The server streams what is LEFT of a reload and not how long the whole one
/// was, because the total is already here: both sides size a reload from the
/// same petal config, Reload talent and golden leaf.
/// Get the slot reload progress.
/// Time O(items * bytes), space O(bytes).
double slotReloadProgress(const NetClient& net, int index) {
    if (index < 0 || index >= kLoadoutActiveSlots) return 1.0;
    const double remaining =
        net.view().self().slotReloadRemainingMillis[static_cast<std::size_t>(index)];
    if (remaining <= 0.0) return 1.0;
    const Profile& profile = net.profile();
    // Resolved: a mimic's reload is the petal to its left's, not its own.
    const EquippedPetal equipped = profile.equipped(content(), index);
    if (equipped.empty()) return 1.0;
    const PetalStats stats = equippedPetalStats(content(), equipped);
    // Look up the petal equipped in this slot.
    // Callback time O(items * bytes), space O(bytes).
    const double cut = barReloadCut(content(), [&](int i) { return profile.equipped(content(), i); });
    const double total =
        ReloadScale(profile.skills.reloadScale(), cut)
            .apply(stats, stats.reloadMillis > 0.0 ? stats.reloadMillis : kDefaultPetalReloadMillis);
    // A remaining that outruns the total is a slot whose petal has just been
    // swapped for a slower one: clamped, it sweeps from the start rather than
    // showing an inverted wedge for a frame.
    return std::clamp(1.0 - remaining / total, 0.0, 1.0);
}

/// Whether the flower's slot `index` holds a petal that does nothing because a
/// better copy of it is on the bar (petalOnlyBestCopyCounts), or because the
/// flower is Undead and that switches it off (petalDisabledWhileUndead: a
/// splitter while the bandage runs). Nothing of it is out to break, so once its equip reload has run
/// out the server reports nothing about it, and it would read as loaded.
/// Check the slot outranked.
/// Time O(items * bytes), space O(bytes) (expected).
bool slotOutranked(const NetClient& net, int index) {
    if (index < 0 || index >= kLoadoutActiveSlots) return false;
    const Profile& profile = net.profile();
    // Look up the petal in the slot.
    // Callback time O(items * bytes), space O(bytes).
    const auto equippedAt = [&](int i) { return profile.equipped(content(), i); };
    const EquippedPetal equipped = equippedAt(index);
    if (equipped.empty()) return false;
    // Switched off while the viewer's flower is Undead (a splitter while
    // the bandage runs): the server fields nothing for it and acts on no click.
    if (petalDisabledWhileUndead(content().petal(equipped.configIndex))) {
        const auto self = net.view().entities().find(net.view().self().netId);
        if (self != net.view().entities().end() && (self->second.faceFlags & FaceUndead) != 0) {
            return true;
        }
    }
    return petalOnlyBestCopyCounts(content().petal(equipped.configIndex)) &&
           bestCopySlot(equipped.configIndex, equippedAt) != index;
}

/// How much of the flower's slot `index` is still standing, for the tile fill.
/// A slot the server has said nothing about -- a storage row, or the frames
/// before the first snapshot -- reads as untouched.
/// Get the slot health fraction.
/// Time O(1), space O(1).
double slotHealthFraction(const NetClient& net, int index) {
    if (index < 0 || index >= kLoadoutActiveSlots) return 1.0;
    return net.view().self().slotHealthFraction[static_cast<std::size_t>(index)];
}

/// The number printed inside slot `index`'s top border, "" for the slots that
/// have none -- which is every storage slot, every slot on the title screen,
/// and on the field every petal but the few that keep a figure of their own.
///
/// A petal that HAS a number always prints it, zero included. The figure is a
/// gauge: a sponge reading 0 is holding nothing right now, which is a thing
/// worth saying, and a number that came and went with the damage read as a
/// bar that only worked sometimes.
/// Get the slot counter label.
/// Time O(1), space O(1).
std::string slotCounterLabel(const NetClient& net, int index) {
    if (index < 0 || index >= kLoadoutActiveSlots) return {};
    const int counter = net.view().self().slotCounter[static_cast<std::size_t>(index)];
    if (counter < 0) return {};
    return std::to_string(counter);
}

} // namespace

namespace {

/// gardn's loadout tiles: three quarters of `Ui::lerp_amount = 1 - pow(1 -
/// 0.2, dt * 60)`, so 0.15 of the way per 60 fps frame, as a fixed time
/// constant.
const double kLoadoutTileEaseSeconds = easeTimeConstant(0.15);

/// The loadout bar rising into place and sinking away: a fifth of the way
/// per 60 fps frame, the browser's ratio.
const double kLoadoutSlideEaseSeconds = easeTimeConstant(0.2);

// Compare the slots.
// Time O(1), space O(1).
bool sameSlot(const Profile::Slot& a, const Profile::Slot& b) {
    return a.petalIndex == b.petalIndex && a.rarity == b.rarity;
}

// Compare the loadouts.
// Time O(items), space O(1).
bool sameLoadout(const std::vector<Profile::Slot>& a, const std::vector<Profile::Slot>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!sameSlot(a[i], b[i])) return false;
    }
    return true;
}

} // namespace

// Time O(pixels), space O(1).
void MenuSystem::drawSpinWheel(Canvas& canvas, Window& window, NetClient& net, Vec2 centre,
                               double scale, double time, double dt) {
    SpinWheel& wheel = spinWheel_;
    const SelfState& self = net.view().self();
    int direction = wheel.direction;
    // handleKeys is skipped while typing in chat or using the map. A held
    // key has to be seen again each frame to keep turning the wheel.
    wheel.direction = 0;
    wheel.touchBox = {};
    if (touchControls_) {
        wheel.touchBox = {centre.x - 43 * scale, centre.y - 25 * scale, 86 * scale, 50 * scale};
        const Vec2 mouse{window.mouseX(), window.mouseY()};
        if (wheel.touchBox.contains(mouse) && window.mouseDown(MouseButton::Left) &&
            !drag_.active() && !panelRect_.contains(mouse) && !pollRect_.contains(mouse)) {
            direction = mouse.x < centre.x ? -1 : 1;
        }
    }

    // One second of holding traverses the entire range. Keep the local
    // setting ahead of older snapshots until the server catches up.
    if (!wheel.dirty) {
        // Compare at wire precision, retaining sub-frame precision locally.
        // As soon as the echo arrives, a /rot-speed change can take over.
        if (static_cast<float>(wheel.fraction) == self.petalSpinFraction) {
            wheel.awaitingEcho = false;
        } else if (!wheel.awaitingEcho || time - wheel.lastChange > kLoadoutEchoGrace) {
            wheel.fraction = self.petalSpinFraction;
            wheel.awaitingEcho = false;
        }
    }
    if (direction != 0) {
        const double next = clamp(wheel.fraction + direction * dt, 0.0, 1.0);
        wheel.dirty = wheel.dirty || next != wheel.fraction;
        wheel.fraction = next;
        wheel.lastChange = time;
    }
    if (wheel.dirty && (direction == 0 || time >= wheel.nextSend ||
                        wheel.fraction == 0.0 || wheel.fraction == 1.0)) {
        net.setPetalSpinFraction(wheel.fraction);
        wheel.dirty = false;
        wheel.awaitingEcho = true;
        wheel.nextSend = time + 1.0 / net::kInputsPerSecond;
    }

    // The fill is the chosen fraction. The dots and readout follow the
    // server's signed rate, including boosts, stopped and reversed rings.
    wheel.angle = wrapAngle(wheel.angle + self.petalSpinRate * dt);
    canvas.save();
    canvas.translate(static_cast<float>(centre.x), static_cast<float>(centre.y));
    canvas.scale(static_cast<float>(scale), static_cast<float>(scale));
    disc(canvas, {}, 20, kInk, kInk, 0, 0.5);
    if (wheel.fraction >= 1.0) {
        disc(canvas, {}, 17.5, kPaper, kInk, 0, 0.5);
    } else if (wheel.fraction > 0.0) {
        const double start = wheel.fraction * 4.7;
        setFill(canvas, kPaper, 0.5);
        canvas.beginPath();
        canvas.moveTo(0, 0);
        canvas.arc(0, 0, 17.5f, static_cast<float>(start),
                   static_cast<float>(start + kTau * wheel.fraction), false);
        canvas.closePath();
        canvas.fill();
    }
    for (int i = 0; i < 5; ++i) {
        const double angle = wheel.angle + i * kTau / 5;
        disc(canvas, {17.5 * std::cos(angle), 17.5 * std::sin(angle)}, 4, kPaper, kInk, 0);
    }
    TextStyle label;
    label.align = Align::Centre;
    text(canvas, touchControls_ ? "-" : "[Q]", -35, 0, label);
    text(canvas, touchControls_ ? "+" : "[E]", 35, 0, label);
    label.size = 12;
    if (time - wheel.lastChange < 2.0) {
        char speed[24];
        std::snprintf(speed, sizeof speed, std::abs(self.petalSpinRate) < 10 ? "%.2f" : "%.1f",
                      self.petalSpinRate);
        text(canvas, speed, 0, 0, label);
    } else {
        text(canvas, "Speed", 0, 0, label);
    }
    canvas.restore();
}

// Render the loadout bar.
// Time O(n + T), space O(bytes + S).
void MenuSystem::drawLoadoutBar(Canvas& canvas, Window& window, NetClient& net,
                                const SpriteCache& sprites, const WorldRenderer& renderer,
                                double timeSeconds, double dt) {
    const Profile& profile = net.profile();
    const int shockedSeconds = inGame_
        ? static_cast<int>(std::ceil(net.view().self().loadoutDisabledMillis / 1000.0)) : 0;
    if (shockedSeconds > 0) {
        // Discard shortcuts and optimistic edits while both rows are locked.
        expectedLoadout_.clear();
        selectedSecondary_ = -1;
        pendingCycle_ = 0;
        pendingSwapSlot_ = -1;
        pendingSecondaryDelete_ = false;
        pendingRowSwap_ = false;
        pendingPreset_ = -1;
        presetBankShown_ = -1;
        if (drag_.source == DragState::Source::LoadoutSlot) drag_.clear();
    }
    // Whether K or L is down this frame; see presetBankShown_.
    const int presetBank = inGame_ ? presetBankShown_ : -1;
    presetBankShown_ = -1;
    // A local edit is shown at once and dropped the moment the server agrees
    // with it -- or the deadline passes, which is how a refused one corrects
    // itself. See expectedLoadout_.
    if (!expectedLoadout_.empty() &&
        (expectedLoadout_.size() != profile.loadout.size() || timeSeconds > expectedLoadoutUntil_ ||
         sameLoadout(expectedLoadout_, profile.loadout))) {
        expectedLoadout_.clear();
    }
    // A number key can start a local edit this frame. Cycle and paint from
    // the updated row even before the server echoes the swap.
    const auto currentLoadout = [&]() -> const std::vector<Profile::Slot>& {
        return expectedLoadout_.empty() ? profile.loadout : expectedLoadout_;
    };
    const int owned = static_cast<int>(profile.loadout.size());

    // Rises into place over its first frames and sinks back the same way, at
    // the browser's per-frame ratio stated as a time constant. The target is whether there is a loadout to show at all,
    // which is the browser's own show()/hide() rule.
    //
    // And not while this client is steering another player's flower: the
    // tiles are this account's own loadout, the reload wedges and tile health
    // come off the snapshot's self block -- which now describes THAT flower --
    // and a click would use a petal on a body that is parked off-screen. The
    // bar sinks away for the length of the control, and the sink clears every
    // key and drag it was holding.
    const double target = owned > 0 && !net.controllingFlower() ? 1.0 : 0.0;
    easeToward(loadoutSlide_, target, kLoadoutSlideEaseSeconds);
    if (std::fabs(loadoutSlide_ - target) < 0.005) loadoutSlide_ = target;
    if (loadoutSlide_ <= 0.005) {
        // Nothing painted means nothing to hit: a bar that has sunk off-screen
        // must not go on answering for clicks where it used to be, and it has
        // no selection or queued keystroke to carry into the next screen.
        loadoutHovered_ = -1;
        loadoutGrabbable_.fill(false);
        spinWheel_ = {};
        barPresetBank_ = -1;
        presetHovered_ = -1;
        selectedSecondary_ = -1;
        pendingCycle_ = 0;
        pendingSwapSlot_ = -1;
        pendingSecondaryDelete_ = false;
        pendingRowSwap_ = false;
        pendingPreset_ = -1;
        // And no boxes to ease from. gardn's on_render_skip does the same:
        // a bar that comes back on the next screen puts its tiles straight
        // into their slots instead of flying them in from the last one's.
        loadoutTiles_.fill(LoadoutTileAnim{});
        loadoutRects_.fill(Rect{});
        loadoutSlotSide_ = 0;
        expectedLoadout_.clear();
        return;
    }

    // The title screen gives the bar a fixed box below centre and draws it at
    // full size; in game it owns the viewport at whatever scale its metrics
    // ask for -- three quarters for the classic shape, full size for the
    // modern one.
    const LoadoutMetrics& metrics = loadoutMetrics(settings_.classicLoadoutBar);
    const Rect box =
        inGame_
            ? Rect{0.0, 0.0, static_cast<double>(canvas.width()), static_cast<double>(canvas.height())}
            : Rect{(canvas.width() - kTitleLoadoutWidth) * 0.5,
                   canvas.height() * 0.5 + kTitleLoadoutDrop, kTitleLoadoutWidth, kTitleLoadoutHeight};
    const double natural = inGame_ ? metrics.inGameScale : 1.0;
    const double scale = natural * loadoutFitScale(metrics, box.w, natural);
    const LoadoutLayout layout = layoutLoadout(box, metrics, scale);

    // A classic selection must never redirect a modern number-key swap.
    if (!inGame_ || !settings_.classicLoadoutBar) {
        selectedSecondary_ = -1;
        pendingCycle_ = 0;
        pendingSecondaryDelete_ = false;
    }
    if (selectedSecondary_ >= 0) {
        // An unequip or a server correction can empty the selected slot.
        const auto slot = static_cast<std::size_t>(kLoadoutBarPrimary + selectedSecondary_);
        if (timeSeconds - lastSelectTime_ > 5.0 || slot >= currentLoadout().size() ||
            currentLoadout()[slot].empty()) {
            selectedSecondary_ = -1;
        }
    }
    if (pendingCycle_ != 0) {
        // Q with nothing selected behaves as E: there is no "previous" to step
        // back to, and doing nothing would read as a dead key.
        const int step = (pendingCycle_ < 0 && selectedSecondary_ < 0) ? 1 : pendingCycle_;
        selectedSecondary_ = cycleSecondary(currentLoadout(), selectedSecondary_, step);
        lastSelectTime_ = timeSeconds;
        pendingCycle_ = 0;
    }
    if (pendingSecondaryDelete_) {
        pendingSecondaryDelete_ = false;
        if (selectedSecondary_ >= 0) {
            const int slot = kLoadoutBarPrimary + selectedSecondary_;
            if (slot < owned) clearLoadoutSlot(net, timeSeconds, slot);
            selectedSecondary_ = cycleSecondary(currentLoadout(), selectedSecondary_, 1);
            lastSelectTime_ = timeSeconds;
        }
    }
    if (pendingSwapSlot_ >= 0) {
        const int primary = pendingSwapSlot_;
        pendingSwapSlot_ = -1;
        // With a secondary armed the number key swaps into THAT slot and
        // advances the selection; otherwise it swaps with the slot below.
        const int secondary =
            kLoadoutBarPrimary + (selectedSecondary_ >= 0 ? selectedSecondary_ : primary);
        if (primary < owned && secondary < owned) {
            swapLoadoutSlots(net, timeSeconds, primary, secondary);
        }
        if (selectedSecondary_ >= 0) {
            selectedSecondary_ = cycleSecondary(currentLoadout(), selectedSecondary_, 1);
            lastSelectTime_ = timeSeconds;
        }
    }
    if (pendingRowSwap_) {
        pendingRowSwap_ = false;
        selectedSecondary_ = -1;
        swapLoadoutRows(net, timeSeconds);
    }
    if (pendingPreset_ >= 0) {
        const int preset = pendingPreset_;
        pendingPreset_ = -1;
        if (pendingPresetSave_) {
            net.saveLoadoutPreset(preset);
        } else {
            // Nothing to show ahead of the server this time: the presets live
            // on the account, and which rarity each petal comes back at is
            // the server's call. Any edit still being shown early is dropped
            // with it, so the bar goes straight to the answer rather than
            // holding a stale guess until its grace runs out.
            expectedLoadout_.clear();
            selectedSecondary_ = -1;
            net.loadLoadoutPreset(preset, autoSaveLoadouts());
        }
    }

    const auto& shown = currentLoadout();

    // The bar's box is not fixed. It moves wholesale between the two screens
    // -- below centre on the title screen, on the bottom edge in game, and at
    // a different scale with it -- and again whenever the window is resized or
    // the bar's shape is switched. A tile only ever EASES toward its slot, so
    // a move like that left the bar arriving on its own while the petals
    // trailed across the screen after it. Carry every box by the move its OWN
    // slot made instead: the petals ride with the bar, and an animation still
    // in flight -- a swap sliding, a tile floating home -- carries on from
    // where it had got to rather than starting again.
    //
    // A tile on the cursor is left alone: it is anchored to the mouse, not to
    // any slot, and moving it with the bar would tear it out of the hand
    // holding it.
    const int heldSlot = drag_.source == DragState::Source::LoadoutSlot ? drag_.slot : -1;
    for (int i = 0; i < kLoadoutBarSlots; ++i) {
        const auto at = static_cast<std::size_t>(i);
        LoadoutTileAnim& tile = loadoutTiles_[at];
        const Rect was = loadoutRects_[at];
        const Rect now = layout.slots[at];
        // `was.w` is zero on the bar's first frame up -- there is no previous
        // layout to have moved from, and the tile pass below seats the tile in
        // its slot anyway.
        if (!tile.live || i == heldSlot || !(was.w > 0)) continue;
        if (was.x == now.x && was.y == now.y && was.w == now.w) continue;
        const double ratio = now.w / was.w;
        tile.cx = now.x + now.w * 0.5 + (tile.cx - (was.x + was.w * 0.5)) * ratio;
        tile.cy = now.y + now.h * 0.5 + (tile.cy - (was.y + was.h * 0.5)) * ratio;
        tile.w *= ratio;
        tile.h *= ratio;
    }

    loadoutRects_ = layout.slots;
    loadoutSlotSide_ = metrics.primarySize * scale;
    loadoutScale_ = scale;

    const Vec2 mouse{window.mouseX(), window.mouseY()};
    int hovered = -1;
    for (int i = 0; i < kLoadoutBarSlots; ++i) {
        if (insideInclusive(layout.slots[static_cast<std::size_t>(i)], mouse)) hovered = i;
    }
    // While a preset row is up, the second row's petals are hidden under it
    // and cannot be picked up from where they are not drawn.
    const bool secondaryHidden = presetBank >= 0;
    if (secondaryHidden && hovered >= kLoadoutBarPrimary && hovered < kLoadoutBarSlots) hovered = -1;
    if (metrics.hasTrash && hovered < 0 && insideInclusive(layout.trash, mouse)) {
        hovered = kLoadoutTrashSlot;
    }
    if (shockedSeconds > 0) hovered = -1;
    loadoutHovered_ = hovered;
    barPresetBank_ = presetBank;
    presetHovered_ = -1;
    for (int i = 0; secondaryHidden && i < kLoadoutPresetsPerBank; ++i) {
        const auto at = static_cast<std::size_t>(kLoadoutBarPrimary + i);
        if (insideInclusive(layout.slots[at], mouse)) {
            presetHovered_ = presetBank * kLoadoutPresetsPerBank + i;
        }
    }
    // The browser intercepts a press on the bar only to begin a drag, so this
    // is exactly the condition under which the click is the bar's at all.
    for (int i = 0; i < kLoadoutBarSlots; ++i) {
        const auto at = static_cast<std::size_t>(i);
        loadoutGrabbable_[at] =
            !shockedSeconds && i < owned && !shown[at].empty() &&
            !(secondaryHidden && i >= kLoadoutBarPrimary);
    }

    canvas.save();
    canvas.translate(0.0f, static_cast<float>((1.0 - loadoutSlide_) * 120.0));

    // --- the tiles ---------------------------------------------------------
    //
    // gardn's UiLoadoutPetal, ported. Each tile keeps its own box and eases
    // toward wherever its slot is, which is what makes a swap slide, a
    // picked-up petal grow and follow the cursor, and a petal let go over
    // nothing float back home.

    // Which slot the cursor would drop on. gardn ignores the tile's OWN slot
    // here, so hovering where you picked a petal up keeps it on the cursor
    // rather than snapping it back under your hand.
    const int dropTarget = (hovered >= 0 && hovered <= kLoadoutTrashSlot) ? hovered : -1;
    const double wobble = std::sin(timeSeconds * 1000.0 / 150.0) * 0.1;

    // A swap trades two slots' contents, so each tile takes over the box the
    // other one had and eases back from there. Read from a snapshot: both
    // sides of a swap change in the same frame, and each has to see where the
    // other WAS, not where it has just been put.
    const std::array<LoadoutTileAnim, kLoadoutBarSlots> before = loadoutTiles_;
    for (int i = 0; i < kLoadoutBarSlots; ++i) {
        const auto at = static_cast<std::size_t>(i);
        LoadoutTileAnim& tile = loadoutTiles_[at];
        const Profile::Slot slot = i < owned ? shown[at] : Profile::Slot{};
        const bool sameAsBefore = before[at].live && before[at].petalIndex == slot.petalIndex &&
                                  before[at].rarity == slot.rarity;
        if (!sameAsBefore) {
            // The slot this petal came from, if it came from one: the partner
            // of a two-way swap, which is the only way a petal moves along
            // the bar. Anything else appears where it belongs.
            int from = -1;
            for (int j = 0; j < kLoadoutBarSlots && from < 0; ++j) {
                if (j == i || !before[static_cast<std::size_t>(j)].live) continue;
                const auto other = static_cast<std::size_t>(j);
                const bool holdsOurs =
                    before[other].petalIndex == slot.petalIndex && before[other].rarity == slot.rarity;
                const bool tookOurs = j < owned && before[at].live &&
                                      shown[other].petalIndex == before[at].petalIndex &&
                                      shown[other].rarity == before[at].rarity;
                if (holdsOurs && tookOurs) from = j;
            }
            const Rect home = layout.slots[at];
            if (from >= 0) {
                const LoadoutTileAnim& source = before[static_cast<std::size_t>(from)];
                tile.cx = source.cx;
                tile.cy = source.cy;
                tile.w = source.w;
                tile.h = source.h;
            } else {
                tile.cx = home.x + home.w * 0.5;
                tile.cy = home.y + home.h * 0.5;
                tile.w = home.w;
                tile.h = home.h;
            }
            tile.petalIndex = slot.petalIndex;
            tile.rarity = slot.rarity;
        }
        tile.live = i < owned && !slot.empty();
    }

    // Where each tile is heading this frame, and how it is drawn when it gets
    // there. An armed secondary slot and a petal on the cursor both swell and
    // rock, which is gardn's whole vocabulary for "this one is in your hand".
    struct TileDraw {
        int slot;
        bool rock;
    };
    std::array<TileDraw, kLoadoutBarSlots> order{};
    std::size_t queued = 0;
    int onTop = -1;
    for (int i = 0; i < kLoadoutBarSlots; ++i) {
        const auto at = static_cast<std::size_t>(i);
        LoadoutTileAnim& tile = loadoutTiles_[at];
        if (!tile.live) continue;
        const Rect home = layout.slots[at];
        const bool held = i == heldSlot;
        const bool armed = i >= kLoadoutBarPrimary && i - kLoadoutBarPrimary == selectedSecondary_;
        double targetX = home.x + home.w * 0.5;
        double targetY = home.y + home.h * 0.5;
        double targetW = home.w;
        double targetH = home.h;
        bool rock = false;
        if (held && dropTarget >= 0 && dropTarget != i) {
            // Over a slot it could land in: the tile sits IN that slot, at
            // that slot's size, so the drop is previewed rather than guessed.
            const auto over = dropTarget == kLoadoutTrashSlot
                                  ? layout.trash
                                  : layout.slots[static_cast<std::size_t>(dropTarget)];
            targetX = over.x + over.w * 0.5;
            targetY = over.y + over.h * 0.5;
            targetW = over.w;
            targetH = over.h;
        } else if (held) {
            targetX = window.mouseX();
            targetY = window.mouseY();
            targetW = home.w + kLoadoutTileLift * scale;
            targetH = home.h + kLoadoutTileLift * scale;
            rock = true;
        } else if (armed) {
            targetW = home.w + kLoadoutTileArmed * scale;
            targetH = home.h + kLoadoutTileArmed * scale;
            rock = true;
        }
        easeToward(tile.cx, targetX, kLoadoutTileEaseSeconds);
        easeToward(tile.cy, targetY, kLoadoutTileEaseSeconds);
        easeToward(tile.w, targetW, kLoadoutTileEaseSeconds);
        easeToward(tile.h, targetH, kLoadoutTileEaseSeconds);
        if (held) {
            onTop = i;
        } else {
            order[queued++] = {i, rock};
        }
    }
    // The one in hand goes down last, over every slot it might be crossing.
    const TileDraw inHand{onTop, dropTarget < 0 || dropTarget == onTop};

    // Where each primary slot's caption is centred, above the classic bar
    // or below the modern bar.
    // Look up the caption.
    // Callback time O(1), space O(1).
    const auto captionAt = [&](int i) {
        const Rect under =
            layout.slots[static_cast<std::size_t>(metrics.capsBelow ? kLoadoutBarPrimary + i : i)];
        return Vec2{under.x + under.w * 0.5,
                    metrics.capsBelow ? under.bottom() + kLoadoutCapBelow : under.y - kLoadoutCapAbove};
    };
    const Vec2 trashCaption{layout.trash.right() + 16.0, layout.trash.y + layout.trash.h * 0.5};
    // The row-swap key, captioned beside the row it swaps up. In game only,
    // like the key itself, and not at all when it has been unbound.
    const Key rowSwapKey = settings_.controlKey(ControlAction::SwapLoadoutRows);
    const bool showRowSwap = inGame_ && rowSwapKey != Key::Unknown;
    const std::string rowSwapCaption = std::string("[") + keyName(rowSwapKey) + "]";
    const Rect firstSecondary = layout.slots[kLoadoutBarPrimary];
    const Vec2 rowSwapAt{firstSecondary.x - 12.0 * scale, firstSecondary.y + firstSecondary.h * 0.5};

    // In game the bar goes onto the frame as ONE see-through layer, at the
    // minimap's alpha. A global alpha on each call cannot do that: the bar is
    // stacked four deep -- a slot's plate and fill, a tile's plate and face,
    // then the petal -- and every level at 0.9 over the one below leaves a
    // face 99% opaque with only its rims showing the world. So the bar is
    // painted whole into a scratch surface, and that goes down once.
    //
    // The petal in hand stays out of it and is painted opaque over the top: it
    // is on the cursor rather than on the bar, and it can be anywhere on the
    // screen, all of which the layer would then have to cover.
    // Only the picture and tooltip change. Dragging still moves Terminal.
    const auto shownPetal = [&](int slot, const LoadoutTileAnim& anim) {
        return inGame_ ? profile.livePetalIndex(content(), slot, anim.petalIndex) : anim.petalIndex;
    };
    // What one tile on the bar shows. Built ahead of the layer, because the
    // layer's key is made of it.
    // Create the tile.
    // Callback time O(items * bytes + hits), space O(bytes).
    const auto makeTile = [&](const TileDraw& entry) {
        const LoadoutTileAnim& anim = loadoutTiles_[static_cast<std::size_t>(entry.slot)];
        ItemTile tile;
        tile.petalIndex = shownPetal(entry.slot, anim);
        tile.rarity = anim.rarity;
        tile.timeSeconds = timeSeconds;
        // An outranked petal wears the wedge whole, as a petal that has just
        // broken does, for as long as the better one is on the bar -- not a
        // sweep, because it is not on its way back.
        tile.reload =
            inGame_ && slotOutranked(net, entry.slot) ? 0.0 : slotReloadProgress(net, entry.slot);
        tile.health = slotHealthFraction(net, entry.slot);
        tile.counter = slotCounterLabel(net, entry.slot);
        // The petal in the slot being struck, on the field. Only in game: on
        // the title screen nothing is out there to be hit.
        if (inGame_) tile.flash = renderer.slotHitTint(entry.slot);
        tile.tooltip = false;
        return tile;
    };
    // In game the bar is painted through a scratch layer, which the tile
    // cannot place on the screen by itself, so the bar names it: the box,
    // carried down by however much of the bar's rise is still to run. Every
    // frame, whether the layer is repainted or kept.
    // Note the tile.
    // Callback time O(1), space O(1).
    const auto noteTile = [&](const TileDraw& entry) {
        const LoadoutTileAnim& anim = loadoutTiles_[static_cast<std::size_t>(entry.slot)];
        notePetalHoverAt({anim.cx - anim.w * 0.5,
                          anim.cy - anim.h * 0.5 + (1.0 - loadoutSlide_) * 120.0, anim.w, anim.h},
                         shownPetal(entry.slot, anim), anim.rarity);
    };

    Canvas* layer = nullptr;
    LayerBox layerBox;
    bool keptLayer = false;
    if (inGame_) {
        Rect extent{};
        // Take the next entry.
        // Callback time O(1), space O(1).
        const auto take = [&extent](Rect r) {
            if (!(extent.w > 0)) {
                extent = r;
                return;
            }
            const double right = std::max(extent.right(), r.right());
            const double bottom = std::max(extent.bottom(), r.bottom());
            extent.x = std::min(extent.x, r.x);
            extent.y = std::min(extent.y, r.y);
            extent.w = right - extent.x;
            extent.h = bottom - extent.y;
        };
        for (const Rect& slot : layout.slots)
            take(slot);
        for (int i = 0; i < kLoadoutBarPrimary; ++i) {
            const Vec2 at = captionAt(i);
            take({at.x - kLoadoutCapReachX, at.y - kLoadoutCapReachY, kLoadoutCapReachX * 2,
                  kLoadoutCapReachY * 2});
        }
        if (metrics.hasTrash) {
            take(layout.trash);
            take({trashCaption.x, trashCaption.y - kLoadoutCapReachY, kLoadoutCapReachX * 2,
                  kLoadoutCapReachY * 2});
        }
        if (showRowSwap) {
            take({rowSwapAt.x - kLoadoutCapReachX * 2, rowSwapAt.y - kLoadoutCapReachY,
                  kLoadoutCapReachX * 2, kLoadoutCapReachY * 2});
        }
        // A tile reaches past its own box when it rocks, and its counter pill
        // stands proud of its top edge: 0.65 of its side from the centre
        // covers both with room to spare.
        for (std::size_t drawn = 0; drawn < queued; ++drawn) {
            const LoadoutTileAnim& anim = loadoutTiles_[static_cast<std::size_t>(order[drawn].slot)];
            const double reach = std::max(anim.w, anim.h) * 0.65;
            take({anim.cx - reach, anim.cy - reach, reach * 2, reach * 2});
        }
        // And a unit all round for the antialiased edges.
        extent = {extent.x - 1.0, extent.y - 1.0, extent.w + 2.0, extent.h + 2.0};

        // The bar is the same picture on almost every frame, and on the web
        // repainting the layer is a GPU flush plus ~300 drawing calls, where
        // laying an unchanged one down is a single blit. So everything below
        // that paints into it is folded into one key, and the layer is only
        // repainted when that key moves (ui::beginKeptLayer adds the
        // transform and the box). Whatever paints into the layer and reads
        // something new must be added here, or the bar will not show it.
        LayerKey key;
        key.add(presetBank);
        key.add(shockedSeconds);
        key.add(hovered);
        key.add(presetHovered_);
        key.add(selectedSecondary_);
        key.add(metrics.hasTrash);
        key.add(metrics.capsBelow);
        key.add(drag_.active());
        key.add(showRowSwap);
        key.add(rowSwapCaption);
        for (const Rect& slot : layout.slots)
            key.add(slot);
        key.add(layout.trash);
        // A picture that moves on its own clock has to be painted every frame,
        // as it always was.
        bool moving = false;
        if (secondaryHidden) {
            for (int i = kLoadoutBarPrimary; i < kLoadoutBarSlots; ++i) {
                const int preset = presetBank * kLoadoutPresetsPerBank + (i - kLoadoutBarPrimary);
                const std::vector<Profile::Slot>& saved =
                    profile.presets[static_cast<std::size_t>(preset)];
                key.add(sameLoadout(saved, shown));
                for (const Profile::Slot& slot : saved) {
                    key.add(slot.petalIndex);
                    key.add(static_cast<int>(slot.rarity));
                    if (!slot.empty() && sprites.petalAnimated(slot.petalIndex)) moving = true;
                }
            }
        }
        for (std::size_t drawn = 0; drawn < queued; ++drawn) {
            const TileDraw& entry = order[drawn];
            if (secondaryHidden && entry.slot >= kLoadoutBarPrimary) continue;
            const LoadoutTileAnim& anim = loadoutTiles_[static_cast<std::size_t>(entry.slot)];
            const ItemTile tile = makeTile(entry);
            key.add(entry.slot);
            key.add(entry.rock);
            if (entry.rock) key.add(wobble, 4096.0);
            key.add(Rect{anim.cx, anim.cy, anim.w, anim.h});
            key.add(tile.petalIndex);
            key.add(static_cast<int>(tile.rarity));
            key.add(tile.reload, 4096.0);
            key.add(tile.health, 4096.0);
            key.add(tile.counter);
            key.add(static_cast<int>(tile.flash.r) << 24 | static_cast<int>(tile.flash.g) << 16 |
                    static_cast<int>(tile.flash.b) << 8 | static_cast<int>(tile.flash.a));
            if (sprites.petalAnimated(tile.petalIndex)) moving = true;
        }
        if (moving) key.add(timeSeconds, 1e6);
        // And nothing is kept longer than half a second, for what the key
        // cannot see: the viewer's talents (a tile's icon count), a font or a
        // sprite bake landing after the layer was painted.
        key.add(std::floor(timeSeconds * 2.0), 1.0);

        const LayerStart start =
            beginKeptLayer(canvas, loadoutLayer_, extent, layerBox, key.value, loadoutLayerKey_);
        if (start != LayerStart::Off) layer = loadoutLayer_.get();
        keptLayer = start == LayerStart::Keep;
    }
    Canvas& bar = layer != nullptr ? *layer : canvas;
    // Painting happens unless the layer is being kept as it is.
    if (!keptLayer) {

        // The modern bar has no trash: a petal is thrown away by dragging it off
        // the bar, which is what a drop anywhere but a slot already does.
        if (metrics.hasTrash) {
            drawLoadoutSlot(bar, layout.trash, kLoadoutTrashFill, hovered == kLoadoutTrashSlot);
            drawKeyLabel(bar, "[T]", trashCaption.x, trashCaption.y, Align::Left);
            if (drag_.active()) {
                TextStyle del;
                del.size = std::round(layout.trash.h / 4.0);
                del.fill = kPaper;
                del.stroke = kInk;
                del.align = Align::Centre;
                del.baseline = Baseline::Middle;
                text(bar, "Delete", layout.trash.x + layout.trash.w * 0.5,
                     layout.trash.y + layout.trash.h * 0.5, del);
            }
        }

        if (showRowSwap) drawKeyLabel(bar, rowSwapCaption, rowSwapAt.x, rowSwapAt.y, Align::Right);

        for (int i = 0; i < kLoadoutBarSlots; ++i) {
            const Rect slot = layout.slots[static_cast<std::size_t>(i)];
            if (secondaryHidden && i >= kLoadoutBarPrimary) {
                // The preset the number under this tile loads with the held key.
                // The one the flower is wearing right now is lit, as is the one
                // under the cursor.
                const int preset = presetBank * kLoadoutPresetsPerBank + (i - kLoadoutBarPrimary);
                const std::vector<Profile::Slot>& saved =
                    profile.presets[static_cast<std::size_t>(preset)];
                drawPresetSlot(bar, sprites, slot, loadoutPresetName(preset), saved,
                               preset == presetHovered_ || sameLoadout(saved, shown), timeSeconds);
            } else {
                const bool selected =
                    i >= kLoadoutBarPrimary && i - kLoadoutBarPrimary == selectedSecondary_;
                drawLoadoutSlot(bar, slot, kLoadoutSlotFill, hovered == i || selected);
            }
            if (i < kLoadoutBarPrimary) {
                const Vec2 at = captionAt(i);
                drawKeyLabel(bar, kLoadoutKeyCaps[i], at.x, at.y, Align::Centre);
            }
        }

    } // !keptLayer

    // Render the tile.
    // Callback time O(T), space O(S) (including drawItemTile()).
    const auto drawTile = [&](Canvas& target, const TileDraw& entry) {
        const auto at = static_cast<std::size_t>(entry.slot);
        const LoadoutTileAnim& anim = loadoutTiles_[at];
        const ItemTile tile = makeTile(entry);
        const Rect box{anim.cx - anim.w * 0.5, anim.cy - anim.h * 0.5, anim.w, anim.h};
        noteTile(entry);
        if (!entry.rock) {
            drawItemTile(target, sprites, box, tile);
            return;
        }
        target.save();
        target.translate(static_cast<float>(anim.cx), static_cast<float>(anim.cy));
        target.rotate(static_cast<float>(wobble));
        drawItemTile(target, sprites, {-anim.w * 0.5, -anim.h * 0.5, anim.w, anim.h}, tile);
        target.restore();
    };
    for (std::size_t drawn = 0; drawn < queued; ++drawn) {
        if (secondaryHidden && order[drawn].slot >= kLoadoutBarPrimary) continue;
        if (keptLayer)
            noteTile(order[drawn]);
        else
            drawTile(bar, order[drawn]);
    }

    if (!keptLayer && shockedSeconds > 0) {
        setFill(bar, kInk, 0.62);
        for (const auto& slot : layout.slots) {
            bar.beginPath();
            bar.roundRect(static_cast<float>(slot.x), static_cast<float>(slot.y),
                          static_cast<float>(slot.w), static_cast<float>(slot.h),
                          static_cast<float>(slot.w / 12.0));
            bar.fill();
        }
        const Rect& first = layout.slots.front();
        const Rect& last = layout.slots[kLoadoutBarPrimary - 1];
        TextStyle label;
        label.size = first.h * 0.42;
        label.align = Align::Centre;
        label.fill = kStatLightning;
        text(bar, "Shocked  " + std::to_string(shockedSeconds) + "s",
             (first.x + last.right()) * 0.5, first.y + first.h * 0.5, label);
    }
    if (keptLayer)
        blitLayer(canvas, *layer, layerBox, kOverlayPlateAlpha);
    else if (layer != nullptr)
        endLayer(canvas, *layer, layerBox, kOverlayPlateAlpha);
    // The moving dots stay outside the cached layer, like the held petal.
    if (inGame_ && !settings_.classicLoadoutBar && net.selfPlaced() && !net.controllingFlower()) {
        const Rect last = layout.slots.back();
        const Vec2 centre{last.x + last.w * 0.5 + 80.0 * scale, last.y + last.h * 0.5};
        drawSpinWheel(canvas, window, net, centre, scale, timeSeconds, dt);
    } else {
        spinWheel_ = {};
    }
    if (onTop >= 0) drawTile(canvas, inHand);
    canvas.restore();
}

/// Sends a loadout edit AND shows it, which is the only way the bar reads as
/// direct. See expectedLoadout_ for why the two are not the same thing.
/// Update the expect loadout.
/// Time O(1), space O(1).
void MenuSystem::expectLoadout(const NetClient& net, double timeSeconds) {
    if (expectedLoadout_.empty()) expectedLoadout_ = net.profile().loadout;
    expectedLoadoutUntil_ = timeSeconds + kLoadoutEchoGrace;
}

// Swap the loadout slots.
// Time O(bytes + frames), space O(bytes).
void MenuSystem::swapLoadoutSlots(NetClient& net, double timeSeconds, int a, int b) {
    const int owned = static_cast<int>(net.profile().loadout.size());
    if (a < 0 || b < 0 || a >= owned || b >= owned || a == b) return;
    expectLoadout(net, timeSeconds);
    std::swap(expectedLoadout_[static_cast<std::size_t>(a)],
              expectedLoadout_[static_cast<std::size_t>(b)]);
    // The tiles change slots with their petals, so each slides across. The
    // bar cannot tell that two identical petals moved by looking at them.
    std::swap(loadoutTiles_[static_cast<std::size_t>(a)], loadoutTiles_[static_cast<std::size_t>(b)]);
    net.swapLoadoutSlots(a, b);
}

// Swap the loadout rows.
// Time O(bytes + frames), space O(bytes).
void MenuSystem::swapLoadoutRows(NetClient& net, double timeSeconds) {
    const int owned = static_cast<int>(net.profile().loadout.size());
    if (owned < kLoadoutBarSlots) return;
    expectLoadout(net, timeSeconds);
    for (int i = 0; i < kLoadoutBarPrimary; ++i) {
        std::swap(expectedLoadout_[static_cast<std::size_t>(i)],
                  expectedLoadout_[static_cast<std::size_t>(kLoadoutBarPrimary + i)]);
    }
    net.swapLoadoutRows();
}

// Set the loadout slot.
// Time O(bytes + frames), space O(bytes).
void MenuSystem::setLoadoutSlot(NetClient& net, double timeSeconds, int slot, std::uint16_t petalIndex,
                                Rarity rarity) {
    const int owned = static_cast<int>(net.profile().loadout.size());
    if (slot < 0 || slot >= owned) return;
    expectLoadout(net, timeSeconds);
    expectedLoadout_[static_cast<std::size_t>(slot)].petalIndex = petalIndex;
    expectedLoadout_[static_cast<std::size_t>(slot)].rarity = rarity;
    net.setLoadoutSlot(slot, petalIndex, rarity);
}

// Clear the loadout slot.
// Time O(bytes + frames), space O(bytes).
void MenuSystem::clearLoadoutSlot(NetClient& net, double timeSeconds, int slot) {
    setLoadoutSlot(net, timeSeconds, slot, kNoPetal, Rarity::Common);
}

// Click the loadout slot.
// Time O(items * bytes + frames), space O(bytes).
void MenuSystem::clickLoadoutSlot(NetClient& net, double timeSeconds, int slot) {
    const std::vector<Profile::Slot>& shown =
        expectedLoadout_.empty() ? net.profile().loadout : expectedLoadout_;
    const auto at = static_cast<std::size_t>(slot);
    if (at >= shown.size() || shown[at].empty()) return;
    // Only in game. On the title screen the bar is a dressing room: the
    // flower the petal would act on does not exist yet.
    if (inGame_ && slot < kLoadoutActiveSlots &&
        petalIsClickToUse(content().petal(shown[at].petalIndex))) {
        // A petal still reloading is not there to be clicked. The server
        // refuses one anyway -- it owns the cooldown. Nor is one that is
        // switched off (a splitter while the flower is Undead): it is drawn
        // as not loaded, and the server would not act on it. Neither swaps:
        // a click tried again harder must not take the petal out of orbit.
        if (slotReloadProgress(net, slot) < 1.0 || slotOutranked(net, slot)) return;
        net.usePetal(slot);
        return;
    }
    // The same column of the other row. An empty slot is never swapped with.
    const int partner =
        slot < kLoadoutBarPrimary ? slot + kLoadoutBarPrimary : slot - kLoadoutBarPrimary;
    const auto other = static_cast<std::size_t>(partner);
    if (other >= shown.size() || shown[other].empty()) return;
    swapLoadoutSlots(net, timeSeconds, slot, partner);
}

// Update the loadout input.
// Time O(items * bytes + frames), space O(bytes).
void MenuSystem::updateLoadoutInput(Window& window, NetClient& net, double timeSeconds) {
    if (inGame_ && net.view().self().loadoutDisabledMillis > 0) {
        if (drag_.source == DragState::Source::LoadoutSlot || window.mouseReleased(MouseButton::Left))
            drag_.clear();
        return;
    }
    // The bar's own view of the loadout, not the profile's: a petal picked up
    // one frame after a swap was sent must be the one the player can SEE in
    // that slot. See expectedLoadout_.
    const std::vector<Profile::Slot>& shown =
        expectedLoadout_.empty() ? net.profile().loadout : expectedLoadout_;
    const int owned = static_cast<int>(shown.size());
    const int hovered = loadoutHovered_;

    // Picking a petal up off the bar. Nothing is sent yet: a drag that ends
    // back where it started must not have unequipped anything on the way.
    // A press the open card or the poll is standing on is theirs.
    const Vec2 pointer{window.mouseX(), window.mouseY()};

    // A click on a preset tile is its K/L + number chord, Shift and all.
    if (window.mousePressed(MouseButton::Left) && presetHovered_ >= 0 && !drag_.active() &&
        !panelRect_.contains(pointer) && !pollRect_.contains(pointer)) {
        pendingPreset_ = presetHovered_;
        pendingPresetSave_ = window.shiftHeld();
        // The held key has been used: letting it go is not a tap.
        presetTapArmed_.fill(false);
        return;
    }

    if (window.mousePressed(MouseButton::Left) && hovered >= 0 && hovered < kLoadoutBarSlots &&
        !drag_.active() && !panelRect_.contains(pointer) && !pollRect_.contains(pointer)) {
        const auto at = static_cast<std::size_t>(hovered);
        if (hovered < owned && !shown[at].empty()) {
            drag_.source = DragState::Source::LoadoutSlot;
            drag_.petalIndex = shown[at].petalIndex;
            drag_.rarity = shown[at].rarity;
            drag_.slot = hovered;
            loadoutGrabAt_ = {window.mouseX(), window.mouseY()};
        }
    }

    if (!window.mouseReleased(MouseButton::Left) || !drag_.active()) return;

    // A release that has barely moved is the click it was aimed as, wherever
    // it lands. The gaps between slots are a few pixels on a phone and a
    // finger lifts a little way from where it landed: a tap that drifted into
    // a gap used to take the petal off the bar, and one that drifted onto the
    // next slot swapped the two.
    if (drag_.source == DragState::Source::LoadoutSlot && drag_.slot < owned &&
        (Vec2{window.mouseX(), window.mouseY()} - loadoutGrabAt_).length() <= kLoadoutClickSlop) {
        clickLoadoutSlot(net, timeSeconds, drag_.slot);
        drag_.clear();
        return;
    }

    if (hovered >= 0 && hovered < kLoadoutBarSlots) {
        if (hovered < owned) {
            if (drag_.source == DragState::Source::Inventory) {
                setLoadoutSlot(net, timeSeconds, hovered, drag_.petalIndex, drag_.rarity);
            } else if (drag_.slot != hovered) {
                swapLoadoutSlots(net, timeSeconds, drag_.slot, hovered);
            }
            // Dragged away and brought back: nothing changes.
        }
        drag_.clear();
        return;
    }

    // Anywhere else that is not a slot sends the petal back to the inventory
    // -- including the trash, and including a drop over an open panel. gardn
    // has no such rule: it throws a petal away on its Delete slot and floats
    // everything else home. This game keeps the rule because its bar has no
    // Delete slot to offer instead.
    if (drag_.source == DragState::Source::LoadoutSlot && drag_.slot < owned) {
        clearLoadoutSlot(net, timeSeconds, drag_.slot);
    }
    drag_.clear();
}

// Render the dragged.
// Time O(T), space O(S) (including drawItemTile()).
void MenuSystem::drawDragged(Canvas& canvas, Window& window, const SpriteCache& sprites,
                             double timeSeconds) {
    // A petal dragged off the BAR is not drawn here: its own tile lifts off
    // the bar and rides the cursor, which is gardn's drag and the reason a
    // drop reads as putting something down rather than as a click that
    // happened to work. This is the same tile, for a petal the INVENTORY
    // lent instead -- there is no slot for it to have lifted out of, so the
    // bar cannot animate it and this does.
    if (!drag_.active() || drag_.petalIndex == kNoPetal ||
        drag_.source == DragState::Source::LoadoutSlot) {
        dragTile_.live = false;
        return;
    }

    // The size a petal on the cursor is drawn at, which is a bar slot plus
    // gardn's lift -- or, with no bar up to measure, the lifted size alone.
    const double scale = loadoutScale_ > 0 ? loadoutScale_ : 1.0;
    const double side =
        (loadoutSlotSide_ > 0 ? loadoutSlotSide_ : kDragGhostSize) + kLoadoutTileLift * scale;

    // Over a slot it could land in, the tile sits IN that slot at that slot's
    // size, exactly as one lifted off the bar does.
    const int over = loadoutHovered_;
    const bool snapped =
        over >= 0 && over < kLoadoutBarSlots && loadoutRects_[static_cast<std::size_t>(over)].w > 0;
    const Rect slot = snapped ? loadoutRects_[static_cast<std::size_t>(over)] : Rect{};
    const double targetX = snapped ? slot.x + slot.w * 0.5 : window.mouseX();
    const double targetY = snapped ? slot.y + slot.h * 0.5 : window.mouseY();
    const double targetW = snapped ? slot.w : side;
    const double targetH = snapped ? slot.h : side;

    if (!dragTile_.live) {
        // Picked up this frame: it starts under the cursor rather than easing
        // in from wherever the last drag ended.
        dragTile_ = {window.mouseX(),  window.mouseY(), targetW, targetH,
                     drag_.petalIndex, drag_.rarity,    true};
    }
    easeToward(dragTile_.cx, targetX, kLoadoutTileEaseSeconds);
    easeToward(dragTile_.cy, targetY, kLoadoutTileEaseSeconds);
    easeToward(dragTile_.w, targetW, kLoadoutTileEaseSeconds);
    easeToward(dragTile_.h, targetH, kLoadoutTileEaseSeconds);

    ItemTile tile;
    tile.petalIndex = drag_.petalIndex;
    tile.rarity = drag_.rarity;
    tile.timeSeconds = timeSeconds;
    // On the cursor, not somewhere to point at.
    tile.tooltip = false;
    canvas.save();
    canvas.translate(static_cast<float>(dragTile_.cx), static_cast<float>(dragTile_.cy));
    if (!snapped) {
        canvas.rotate(static_cast<float>(std::sin(timeSeconds * 1000.0 / 150.0) * 0.1));
    }
    drawItemTile(canvas, sprites, {-dragTile_.w * 0.5, -dragTile_.h * 0.5, dragTile_.w, dragTile_.h},
                 tile);
    canvas.restore();
}

// ---------------------------------------------------------------------------
// DebugPanel
// ---------------------------------------------------------------------------
//
// Lives here rather than in a file of its own: it is the one panel with no
// game content behind it, and it exists mainly so the strip's bug button has
// somewhere to go.

// Get the preferred width.
// Time O(1), space O(1).
double DebugPanel::preferredWidth() {
    return 420.0;
}

// Reset the debug panel.
// Time O(1), space O(1).
void DebugPanel::reset() {
    // Only the aggregation window is cleared. The series are the panel's whole
    // point -- reopening it to an empty graph would throw away the two minutes
    // of history it was collecting in the background for exactly this moment.
    sampleAge_ = 0;
    sampleTotal_ = 0;
    sampleCount_ = 0;
}

namespace {

// Push the sample.
// Time O(items), space O(1) (amortized).
void pushSample(std::vector<double>& series, double value, int limit) {
    series.push_back(value);
    if (static_cast<int>(series.size()) > limit) series.erase(series.begin());
}

// Get the last value or use the fallback.
// Time O(1), space O(1).
double lastOr(const std::vector<double>& series, double fallback) {
    return series.empty() ? fallback : series.back();
}

constexpr double kBytesPerMB = 1024.0 * 1024.0;

} // namespace

// Record the frame.
// Time O(items), space O(1).
void DebugPanel::recordFrame(double dtSeconds, NetClient& net) {
    // Averaged over a whole second before it is kept: a per-frame trace is all
    // scheduler noise and says nothing about where the time went.
    sampleTotal_ += dtSeconds * 1000.0;
    ++sampleCount_;
    sampleAge_ += dtSeconds;
    if (sampleAge_ >= 1.0) {
        if (sampleCount_ > 0) {
            pushSample(clientFrameMillis_, sampleTotal_ / sampleCount_, kHistory);
        }
        // The browser reads performance.memory.usedJSHeapSize here, which is a
        // Chrome-only figure and empty everywhere else. There is no JS heap in
        // this build; the resident set is the number that means the same thing
        // about the same process, so the graph is live here rather than blank.
        const double resident = static_cast<double>(residentBytes());
        if (resident > 0) pushSample(clientMemoryMB_, resident / kBytesPerMB, kHistory);
        sampleAge_ = 0;
        sampleTotal_ = 0;
        sampleCount_ = 0;
    }

    if (net.serverEpoch() != serverEpoch_) {
        // Another server from here on. Its history starts empty and the panel
        // says "no data" until its first packet, rather than showing the
        // last server's phases as this one's.
        serverEpoch_ = net.serverEpoch();
        haveServerStats_ = false;
        serverStats_ = NetClient::ServerDebugStats{};
        serverHeapMB_.clear();
        serverResidentMB_.clear();
        serverTickAvgMillis_.clear();
        serverTickMaxMillis_.clear();
    }

    // One graph sample per packet, not per frame: the server sends these once
    // a second, and resampling the last one between packets would draw a
    // plateau that says the server was steady when nothing was measured.
    NetClient::ServerDebugStats stats;
    if (net.takeServerDebugStats(stats)) {
        haveServerStats_ = true;
        pushSample(serverHeapMB_, stats.heapBytes / kBytesPerMB, kHistory);
        pushSample(serverResidentMB_, stats.residentBytes / kBytesPerMB, kHistory);
        pushSample(serverTickAvgMillis_, stats.tickAvgMillis, kHistory);
        pushSample(serverTickMaxMillis_, stats.tickMaxMillis, kHistory);
        serverStats_ = std::move(stats);
    }
}

// Render the graph.
// Time O(lines * values + bytes + pixels), space O(bytes + pixels).
void DebugPanel::drawGraph(Canvas& canvas, Rect plot, const std::string& label,
                           const std::string& value, const std::vector<Series>& lines,
                           const char* unit) {
    constexpr double kLabelHeight = 18.0;
    const double labelY = plot.y - kLabelHeight * 0.5;

    TextStyle caption;
    caption.size = 13.0;
    caption.baseline = Baseline::Middle;
    text(canvas, label, plot.x, labelY, caption);

    TextStyle reading;
    reading.size = 12.0;
    reading.align = Align::Right;
    reading.baseline = Baseline::Middle;
    // The last series' colour, so a two-line graph's headline number says
    // which line it belongs to without a legend.
    reading.fill = lines.empty() ? kPaper : lines.back().colour;
    text(canvas, value, plot.right(), labelY, reading);

    setFill(canvas, kInk, 0.3);
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(plot.x), static_cast<float>(plot.y), static_cast<float>(plot.w),
                     static_cast<float>(plot.h), 3.0f);
    canvas.fill();

    double peak = 0;
    for (const Series& line : lines) {
        for (const double sample : *line.values)
            peak = std::max(peak, sample);
    }
    if (peak <= 0) {
        TextStyle empty;
        empty.size = 11.0;
        empty.strokeWidth = 0;
        empty.fill = 0x888888u;
        empty.align = Align::Centre;
        empty.baseline = Baseline::Middle;
        text(canvas, "no data yet", plot.x + plot.w * 0.5, plot.y + plot.h * 0.5, empty);
        return;
    }
    // Padded, so the tallest sample does not kiss the top edge and read as
    // clipped.
    const double scaleMax = peak * 1.15;

    const double midY = plot.y + plot.h * 0.5;
    setStroke(canvas, kPaper, 0.15);
    canvas.setLineWidth(1.0f);
    canvas.beginPath();
    canvas.moveTo(static_cast<float>(plot.x + 2.0), static_cast<float>(midY));
    canvas.lineTo(static_cast<float>(plot.right() - 2.0), static_cast<float>(midY));
    canvas.stroke();

    TextStyle axis;
    axis.size = 9.0;
    axis.strokeWidth = 0;
    axis.fill = kPaper;
    axis.baseline = Baseline::Middle;
    canvas.save();
    canvas.setGlobalAlpha(0.5f);
    text(canvas, fixedDecimals(scaleMax * 0.5, 1) + " " + unit, plot.x + 4.0, midY - 5.0, axis);
    canvas.restore();

    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(plot.x), static_cast<float>(plot.y), static_cast<float>(plot.w),
                static_cast<float>(plot.h));
    canvas.clip();
    const double step = plot.w / static_cast<double>(kHistory - 1);
    for (const Series& line : lines) {
        const std::vector<double>& values = *line.values;
        if (values.size() < 2) continue;
        setStroke(canvas, line.colour);
        canvas.setLineWidth(1.5f);
        canvas.beginPath();
        for (std::size_t i = 0; i < values.size(); ++i) {
            // Anchored to the RIGHT edge: the newest sample is always against
            // the wall and the history scrolls off the left, so a glance at
            // the same place always shows now.
            const double px = plot.right() - static_cast<double>(values.size() - 1 - i) * step;
            const double py = plot.bottom() - 2.0 - (values[i] / scaleMax) * (plot.h - 4.0);
            if (i == 0)
                canvas.moveTo(static_cast<float>(px), static_cast<float>(py));
            else
                canvas.lineTo(static_cast<float>(px), static_cast<float>(py));
        }
        canvas.stroke();
    }
    canvas.restore();
}

// Render the debug panel.
// Time O(bytes + T), space O(bytes + S).
bool DebugPanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();
    constexpr double kPad = 15.0;
    constexpr double kHeader = 30.0;

    panelCard(canvas, panel, kDebugSkin);

    TextStyle heading;
    heading.size = 20.0;
    text(canvas, "Debug", panel.x + kPad, panel.y + kPad + kHeader * 0.5, heading);

    const Rect closeRect = closeButtonRect(panel);
    panelClose(canvas, closeRect, closeRect.contains(mouse));

    // The tabs, the same shape the skin studio's are: a button row where the
    // active one is filled and the others are not.
    constexpr double kTabW = 85.0;
    constexpr double kTabH = 26.0;
    const Rect tabRow{panel.x + kPad, panel.y + kHeader + kPad - 4.0, panel.w - kPad * 2, kTabH};
    static const char* const kTabLabels[] = {"Graphs", "Profiling", "Server"};
    constexpr int tabCount = 3;
    for (int i = 0; i < tabCount; ++i) {
        const Rect r{tabRow.x + i * (kTabW + 5.0), tabRow.y, kTabW, kTabH};
        const bool active = static_cast<int>(tab_) == i;
        ButtonStyle style;
        style.fill = active ? 0x5A9FDBu : 0x4D4D4Du;
        style.textSize = 13.0;
        button(canvas, r, kTabLabels[i], !active && r.contains(mouse), false, style);
        if (ctx.clicked(r)) tab_ = static_cast<Tab>(i);
    }
    // Not another tab: the asset browser needs a card several times this
    // one's width, so the button hands over to it, and its own back button
    // returns.
    {
        const Rect r{tabRow.x + tabCount * (kTabW + 5.0), tabRow.y, kTabW, kTabH};
        ButtonStyle style;
        style.fill = 0x3E8E7Eu;
        style.textSize = 13.0;
        button(canvas, r, "Assets", r.contains(mouse), false, style);
        if (ctx.clicked(r)) ctx.openMenu = MenuId::Assets;
    }

    const Rect body{panel.x, tabRow.bottom(), panel.w, panel.bottom() - tabRow.bottom()};
    if (tab_ == Tab::Server) {
        drawServerTab(ctx, body);
        return !ctx.clicked(closeRect);
    }
    if (tab_ == Tab::Profiling) {
        drawProfilingTab(ctx, body);
        return !ctx.clicked(closeRect);
    }
    return drawGraphsTab(ctx, body) && !ctx.clicked(closeRect);
}

// Render the graphs tab.
// Time O(bytes + T), space O(bytes + S).
bool DebugPanel::drawGraphsTab(MenuContext& ctx, Rect body) {
    Canvas& canvas = ctx.canvas;
    constexpr double kPad = 15.0;

    constexpr double kGraphHeight = 74.0;
    constexpr double kLabelHeight = 18.0;
    constexpr double kGap = 12.0;
    const double left = body.x + kPad;
    const double width = body.w - kPad * 2;
    // Below the tab row, which the body already starts under.
    double cy = body.y + 4.0;
    // Render a graph and its label.
    // Callback time O(T), space O(S) (including drawGraph()).
    const auto block = [&](const std::string& label, const std::string& value,
                           const std::vector<Series>& lines, const char* unit) {
        drawGraph(canvas, Rect{left, cy + kLabelHeight, width, kGraphHeight}, label, value, lines,
                  unit);
        cy += kLabelHeight + kGraphHeight + kGap;
    };

    const double frameMillis = lastOr(clientFrameMillis_, 0.0);
    block("Client Frame Time",
          clientFrameMillis_.empty() ? "collecting\xE2\x80\xA6"
                                     : fixedDecimals(frameMillis, 1) + " ms (" +
                                           std::to_string(static_cast<long>(
                                               std::lround(1000.0 / std::max(frameMillis, 0.01)))) +
                                           " FPS)",
          {{&clientFrameMillis_, 0x5A9FDBu}}, "ms");

    block("Client Memory (resident)",
          clientMemoryMB_.empty() ? "unavailable on this platform"
                                  : fixedDecimals(lastOr(clientMemoryMB_, 0.0), 1) + " MB",
          {{&clientMemoryMB_, 0x7FDB7Fu}}, "MB");

    // The two server graphs say what is missing rather than drawing zeroes:
    // until a DebugStats packet arrives there is no server to report on, which
    // on the title screen is the truth.
    const std::string noServer = "no data \xE2\x80\x94 join a game";
    block("Server Tick Time",
          haveServerStats_ ? "avg " + fixedDecimals(lastOr(serverTickAvgMillis_, 0.0), 1) + " / max " +
                                 fixedDecimals(lastOr(serverTickMaxMillis_, 0.0), 1) + " ms"
                           : noServer,
          {{&serverTickMaxMillis_, 0xE07070u}, {&serverTickAvgMillis_, 0xFFDD66u}}, "ms");

    block("Server Memory",
          haveServerStats_ ? "heap " + fixedDecimals(lastOr(serverHeapMB_, 0.0), 1) + " / rss " +
                                 fixedDecimals(lastOr(serverResidentMB_, 0.0), 1) + " MB"
                           : noServer,
          {{&serverResidentMB_, 0xC9A0E8u}, {&serverHeapMB_, 0xE8A023u}}, "MB");

    return true;
}

// Render the profiling tab.
// Time O(kinds log kinds + kinds * bytes + T), space O(bytes + log kinds + S) (amortized).
void DebugPanel::drawProfilingTab(MenuContext& ctx, Rect body) {
    Canvas& canvas = ctx.canvas;
    constexpr double kPad = 15.0;
    const double left = body.x + kPad;
    const double width = body.w - kPad * 2;
    double cy = body.y + 12.0;

    TextStyle label;
    label.size = 12.0;

    const ProfilingStats* p = ctx.profiling;
    if (p == nullptr || !p->available) {
        label.fill = 0xBBBBBBu;
        text(canvas, "not gathered on this build", left, cy + 10.0, label);
        return;
    }

    // Process one row.
    // Callback time O(bytes + pixels), space O(bytes + pixels).
    const auto row = [&](const std::string& what, const std::string& value, std::uint32_t tint) {
        label.fill = tint;
        label.align = Align::Left;
        text(canvas, what, left, cy, label);
        label.align = Align::Right;
        text(canvas, value, left + width, cy, label);
        label.align = Align::Left;
        cy += 17.0;
    };
    // Get the operations.
    // Callback time O(bytes), space O(bytes).
    const auto ops = [](int n) { return std::to_string(n) + " ops"; };

    // The headline: what the frame cost, and how much of it was the browser
    // consuming the drawing rather than the client producing it.
    row("Frame", fixedDecimals(p->frameMillis, 2) + " ms", 0x00FF00u);
    row("Drawing calls",
        std::to_string(p->opsPerFrame) + " in " + std::to_string(p->batches) + " batch" +
            (p->batches == 1 ? "" : "es"),
        0x60A5FAu);
    row("  browser",
        fixedDecimals(p->browserAvgMillis, 2) + " / " + fixedDecimals(p->browserPeakMillis, 1) + " ms",
        0x60A5FAu);
    row("  baked bitmaps",
        std::to_string(p->bakedEntries) + " / " + std::to_string(p->bakedBytes >> 20) + " MB",
        0x60A5FAu);
    {
        std::size_t chunks = 0;
        std::size_t chunkBytes = 0;
        ctx.renderer.terrainCacheStats(chunks, chunkBytes);
        row("  map chunks", std::to_string(chunks) + " / " + std::to_string(chunkBytes >> 20) + " MB",
            0x60A5FAu);
    }
    row("  text atlas",
        std::to_string(p->textRuns) + " runs, " + std::to_string(p->textBaked) + " baked", 0x60A5FAu);
    cy += 6.0;

    row("World", ops(p->world), 0xFACC15u);
    const WorldRenderer::SectionOps& w = ctx.renderer.sectionOps();
    row("  terrain", ops(w.terrain), 0xBBBBBBu);
    row("  mobs", ops(w.mobs), 0xBBBBBBu);
    row("  mob labels", ops(w.labels), 0xBBBBBBu);
    row("  petals", ops(w.petals), 0xBBBBBBu);
    row("  drops", ops(w.items), 0xBBBBBBu);
    row("  flowers", ops(w.flowers), 0xBBBBBBu);
    row("  effects", ops(w.effects), 0xBBBBBBu);
    cy += 4.0;
    row("HUD", ops(p->hud), 0xFACC15u);
    row("Menus", ops(p->panels), 0xFACC15u);
    row("  loadout bar", ops(p->menuBar), 0xBBBBBBu);
    row("  icon strip", ops(p->menuStrip), 0xBBBBBBu);
    row("  open panel", ops(p->menuPanel), 0xBBBBBBu);
    // The fourth phase the app splits a frame into: whatever paints after the
    // panels -- the page selection's highlight and the scene wipe.
    row("Other", ops(p->other), 0xFACC15u);
    cy += 10.0;

    // --- by kind of call ----------------------------------------------------
    // Sorted, because the point of the split is to find the one kind that is
    // running away with the frame, and that is never the one you expected.
    label.fill = 0xFACC15u;
    text(canvas, "By call type", left, cy, label);
    const Rect sortRect{left + width - 92.0, cy - 11.0, 92.0, 18.0};
    ButtonStyle sortStyle;
    sortStyle.fill = 0x4D4D4Du;
    sortStyle.textSize = 11.0;
    button(canvas, sortRect, sortByName_ ? "sort: name" : "sort: count", sortRect.contains(ctx.mouse()),
           false, sortStyle);
    if (ctx.clicked(sortRect)) sortByName_ = !sortByName_;
    cy += 18.0;

    struct Kind {
        const char* name;
        int count;
    };
    std::vector<Kind> kinds;
    int busiest = 1;
    for (int code = 0; code < kCanvasOpCodes; ++code) {
        if (p->byType[static_cast<std::size_t>(code)] <= 0) continue;
        const char* name = canvasOpName(code);
        if (name == nullptr) continue;
        kinds.push_back({name, p->byType[static_cast<std::size_t>(code)]});
        busiest = std::max(busiest, kinds.back().count);
    }
    // Compare kinds by name.
    // Callback time O(bytes), space O(1).
    std::sort(kinds.begin(), kinds.end(), [this](const Kind& a, const Kind& b) {
        if (sortByName_) return std::strcmp(a.name, b.name) < 0;
        if (a.count != b.count) return a.count > b.count;
        return std::strcmp(a.name, b.name) < 0;
    });

    label.size = 11.0;
    std::size_t shown = 0;
    for (const Kind& kind : kinds) {
        if (cy > body.bottom() - 26.0) break;
        ++shown;
        // A bar behind the row, scaled to the busiest kind, so the shape of
        // the distribution reads without anyone doing arithmetic.
        const double share = static_cast<double>(kind.count) / busiest;
        setFill(canvas, 0x60A5FAu, 0.22);
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(left), static_cast<float>(cy - 9.0),
                         static_cast<float>(std::max(2.0, width * share)), 13.0f, 3.0f);
        canvas.fill();
        label.fill = 0xFFFFFFu;
        label.align = Align::Left;
        text(canvas, kind.name, left + 5.0, cy, label);
        label.align = Align::Right;
        text(canvas, std::to_string(kind.count), left + width - 5.0, cy, label);
        label.align = Align::Left;
        cy += 15.0;
    }
    if (shown < kinds.size()) {
        label.fill = 0x999999u;
        text(canvas, "+" + std::to_string(kinds.size() - shown) + " more", left + 5.0, cy, label);
    }
}

namespace {

/// One colour per phase, by its place in the tick rather than in the table,
/// so a phase keeps its colour in the budget bar whichever way the rows are
/// sorted. `other` is grey: it is the remainder, not a phase of its own.
/// Update the phase colour.
/// Time O(1), space O(1).
std::uint32_t tickPhaseColour(std::size_t tickOrder, const std::string& name) {
    static constexpr std::uint32_t kPalette[] = {
        0x60A5FAu, 0xF87171u, 0x34D399u, 0xFBBF24u, 0xA78BFAu, 0xF472B6u,
        0x22D3EEu, 0xFB923Cu, 0xA3E635u, 0xE879F9u, 0x2DD4BFu, 0xFDE68Au,
    };
    if (name == "other") return 0x9CA3AFu;
    return kPalette[tickOrder % (sizeof kPalette / sizeof kPalette[0])];
}

} // namespace

// Render the server tab.
// Time O(items log items + items * bytes + T), space O(bytes + items + S).
void DebugPanel::drawServerTab(MenuContext& ctx, Rect body) {
    Canvas& canvas = ctx.canvas;
    constexpr double kPad = 15.0;
    const double left = body.x + kPad;
    const double width = body.w - kPad * 2;
    double cy = body.y + 12.0;

    TextStyle label;
    label.size = 12.0;

    const NetClient::ServerDebugStats& s = serverStats_;
    if (!haveServerStats_) {
        label.fill = 0xBBBBBBu;
        text(canvas, "no data \xE2\x80\x94 join a game", left, cy + 10.0, label);
        return;
    }

    // Process one row.
    // Callback time O(bytes + pixels), space O(bytes + pixels).
    const auto row = [&](const std::string& what, const std::string& value, std::uint32_t tint) {
        label.fill = tint;
        label.align = Align::Left;
        text(canvas, what, left, cy, label);
        label.align = Align::Right;
        text(canvas, value, left + width, cy, label);
        label.align = Align::Left;
        cy += 17.0;
    };

    // The headline: the second's tick against the budget a tick has before
    // the next one is late. Past the budget the server is falling behind, and
    // step() lands the next tick at once rather than catching up.
    const double ticks = std::max(1, s.ticks);
    const double load = s.tickAvgMillis / net::kTickMillis;
    const std::uint32_t loadTint = load < 0.5 ? 0x7FDB7Fu : load < 0.8 ? 0xFFDD66u : 0xE07070u;
    row("Tick",
        "avg " + fixedDecimals(s.tickAvgMillis, 2) + " / max " + fixedDecimals(s.tickMaxMillis, 2) +
            " ms",
        0x00FF00u);
    row("Rate",
        std::to_string(s.ticks) + " of " + std::to_string(net::kTicksPerSecond) +
            " ticks in the last second",
        0xBBBBBBu);
    row("Budget",
        std::to_string(static_cast<int>(std::lround(load * 100.0))) + "% of " +
            fixedDecimals(net::kTickMillis, 1) + " ms",
        loadTint);
    cy += 2.0;

    // The average tick as one bar, a segment per phase, against the budget.
    // An overrun widens the scale so every phase still fits, and a tick mark
    // shows where the budget ran out.
    {
        constexpr double kBarH = 14.0;
        const double scale = std::max(net::kTickMillis, s.tickAvgMillis);
        const Rect bar{left, cy - 7.0, width, kBarH};
        setFill(canvas, 0x2A2A2Au, 1.0);
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(bar.x), static_cast<float>(bar.y),
                         static_cast<float>(bar.w), static_cast<float>(bar.h), 3.0f);
        canvas.fill();
        double x = bar.x;
        for (std::size_t i = 0; i < s.phases.size(); ++i) {
            const double share = s.phases[i].totalMillis / ticks / scale;
            const double w = std::min(bar.right() - x, bar.w * share);
            if (w <= 0) continue;
            setFill(canvas, tickPhaseColour(i, s.phases[i].name), 1.0);
            canvas.fillRect(static_cast<float>(x), static_cast<float>(bar.y), static_cast<float>(w),
                            static_cast<float>(bar.h));
            x += w;
        }
        if (s.tickAvgMillis > net::kTickMillis) {
            const double at = bar.x + bar.w * (net::kTickMillis / scale);
            setFill(canvas, 0xFFFFFFu, 1.0);
            canvas.fillRect(static_cast<float>(at - 1.0), static_cast<float>(bar.y - 3.0), 2.0f,
                            static_cast<float>(bar.h + 6.0));
        }
        cy += kBarH + 12.0;
    }

    // --- by phase ----------------------------------------------------------
    label.fill = 0xFACC15u;
    text(canvas, "Phases, ms per tick", left, cy, label);
    const Rect sortRect{left + width - 110.0, cy - 11.0, 110.0, 18.0};
    ButtonStyle sortStyle;
    sortStyle.fill = 0x4D4D4Du;
    sortStyle.textSize = 11.0;
    button(canvas, sortRect, serverSortByCost_ ? "sort: cost" : "sort: tick order",
           sortRect.contains(ctx.mouse()), false, sortStyle);
    if (ctx.clicked(sortRect)) serverSortByCost_ = !serverSortByCost_;
    cy += 20.0;

    // Two figures a row: the phase's share of the average tick, which is what
    // adds up to the headline, and its worst single tick, which is the one
    // that shows up as a stutter. A phase that skipped ticks -- the snapshot
    // ones run at the send rate, persist on its own timer -- says how many it
    // ran in.
    const double avgX = left + width - 70.0;
    const double maxX = left + width - 5.0;
    label.size = 11.0;
    label.fill = 0x999999u;
    label.align = Align::Right;
    text(canvas, "avg", avgX, cy, label);
    text(canvas, "max", maxX, cy, label);
    label.align = Align::Left;
    cy += 15.0;

    std::vector<std::size_t> order(s.phases.size());
    for (std::size_t i = 0; i < order.size(); ++i)
        order[i] = i;
    if (serverSortByCost_) {
        // Compare entries by phases.
        // Callback time O(1), space O(1).
        std::stable_sort(order.begin(), order.end(), [&s](std::size_t a, std::size_t b) {
            return s.phases[a].totalMillis > s.phases[b].totalMillis;
        });
    }
    double busiest = 0.0;
    for (const auto& phase : s.phases)
        busiest = std::max(busiest, phase.totalMillis);

    std::size_t shown = 0;
    for (std::size_t i : order) {
        if (cy > body.bottom() - 26.0) break;
        ++shown;
        const NetClient::ServerDebugStats::TickPhase& phase = s.phases[i];
        const std::uint32_t colour = tickPhaseColour(i, phase.name);
        // The same backing bar the call-type table has, scaled to the
        // costliest phase, so the one running away with the tick stands out.
        const double share = busiest > 0 ? phase.totalMillis / busiest : 0.0;
        setFill(canvas, colour, 0.22);
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(left), static_cast<float>(cy - 9.0),
                         static_cast<float>(std::max(2.0, width * share)), 13.0f, 3.0f);
        canvas.fill();
        setFill(canvas, colour, 1.0);
        canvas.fillRect(static_cast<float>(left + 4.0), static_cast<float>(cy - 4.0), 7.0f, 7.0f);

        std::string name = phase.name;
        if (phase.runs != s.ticks) name += "  (" + std::to_string(phase.runs) + " ticks)";
        label.fill = 0xFFFFFFu;
        label.align = Align::Left;
        text(canvas, name, left + 16.0, cy, label);
        label.align = Align::Right;
        text(canvas, fixedDecimals(phase.totalMillis / ticks, 2), avgX, cy, label);
        text(canvas, fixedDecimals(phase.maxMillis, 2), maxX, cy, label);
        label.align = Align::Left;
        cy += 15.0;
    }
    if (shown < s.phases.size()) {
        label.fill = 0x999999u;
        text(canvas, "+" + std::to_string(s.phases.size() - shown) + " more", left + 5.0, cy, label);
    }
}

namespace {

/// The inventory is the reference's DOM shell that rises from
/// `translateY(100vh)` over 300ms.
/// Check the slides up.
/// Time O(1), space O(1).
bool slidesUp(MenuId id) {
    return id == MenuId::Inventory;
}

/// How far the pointer has to move from where it picked a petal up in the
/// inventory before the card slides out of the way: past a click's wobble,
/// well short of the bar.
constexpr double kInventoryTuckDistance = 12.0;

/// A drag out of the inventory: where it began, and whether it has moved far
/// enough to be one. File-local, as the panels' own state is, because the
/// menu system's members are declared in menus.h -- and there is one drag.
struct InventoryDragTuck {
    bool armed = false;
    bool tucked = false;
    Vec2 origin{};
};
InventoryDragTuck inventoryDrag;

/// Every card hung under the top icon row slides in from the left the way
/// florr's shop does -- the shop itself, the corner overlays, and the two
/// reached from them (the database editor and the asset browser). The cards
/// at the bottom-left keep their own entrances.
/// Derive the slides from the left.
/// Time O(1), space O(1).
bool slidesFromLeft(MenuId id) {
    switch (id) {
        case MenuId::None:
        case MenuId::Inventory:
        case MenuId::Crafting:
        case MenuId::Talents:
            return false;
        default:
            return true;
    }
}

/// Size the craft window for the service currently in reach.
/// Get the craft window size.
/// Time O(1), space O(1).
Vec2 craftWindowSize(NpcService npc, bool absorb, const Profile& profile) {
    switch (npc) {
        case NpcService::Oracle:
            return OraclePanel::size(profile);
        case NpcService::Trader:
            return TradePanel::size(profile);
        case NpcService::Titan:
            return TitanPanel::size(profile);
        case NpcService::Assembler:
            return AssemblerPanel::size();
        case NpcService::Market:
            return {746, 541};
        case NpcService::KillCoins:
            return KillCoinsPanel::size();
        case NpcService::Casino:
        case NpcService::None:
            break;
    }
    return absorb ? AbsorbPanel::size(profile) : CraftingPanel::size(profile);
}

constexpr double kPanelSlideSeconds = 0.30;

} // namespace

// Get the panel layer.
// Time O(1), space O(1).
MenuSystem::PanelLayer MenuSystem::panelLayer(MenuId id, bool inGame) {
    // On the title screen the two screens' odd pair still applies: settings and
    // the debug panel are painted inside renderCanvasUI, before
    // drawTitleLoadout and the strip, while every other card comes after both.
    //
    // In game every card is Over, which is a deliberate departure from the
    // reference. There graphics.render() paints the cards, then the strip, and
    // Game paints the loadout bar afterwards -- so the hotbar cut across the
    // bottom of an open inventory or crafting card. The bar belongs behind the
    // menus, so the cards are painted last on this screen whatever they are.
    if (inGame) return PanelLayer::Over;
    const bool oddPair = id == MenuId::Settings || id == MenuId::Debug;
    return oddPair ? PanelLayer::Under : PanelLayer::Over;
}

// Render the open panel.
// Time O(rectangles + T), space O(S) (including render() and toggle()).
void MenuSystem::renderOpenPanel(Canvas& canvas, Window& window, NetClient& net,
                                 const SpriteCache& sprites, const WorldRenderer& renderer,
                                 double timeSeconds, double dt) {
    if (drawn_ == MenuId::None) return;
    MenuContext ctx{canvas, window,      net, sprites,    renderer, settings_,
                    drag_,  timeSeconds, dt,  panelRect_, false};
    ctx.pointerBlocked =
        externalPointerBlock_ || pollRect_.contains({window.mouseX(), window.mouseY()});
    ctx.adminGrantOffered = adminGrantOffered_;
    ctx.creationInstallOffered = creationInstallOffered_;
    ctx.profiling = profiling_;
    // As the strip last laid it out, which on the title screen is the frame
    // before -- settings is painted under the strip there -- and the gear
    // never moves between two frames.
    for (std::size_t i = 0; i < stripRects_.size(); ++i) {
        if (strip()[i].menu == MenuId::Settings) ctx.settingsButton = stripRects_[i];
    }
    bool keepOpen = true;
    // The setting is the single source of truth for the debug panel: unchecking
    // "Enable Debug Menu" while it is open closes it on the next frame rather
    // than leaving a panel up with no way back to it, which is what the
    // reference's own render() does first thing. The asset browser is reached
    // through the debug panel and goes with it.
    if ((drawn_ == MenuId::Debug || drawn_ == MenuId::Assets) && !settings_.showDebugButton) {
        close();
        return;
    }
    // The same for the database editor and the account's admin standing: a
    // flag taken away while the card is up takes the card with it, rather
    // than leaving a panel whose every request the server now ignores.
    if ((drawn_ == MenuId::AdminDb || drawn_ == MenuId::AdminDashboard ||
         drawn_ == MenuId::PollCreator || drawn_ == MenuId::AdminHistory) &&
        !net.isSkinAdmin()) {
        close();
        return;
    }
    // Everything a panel paints is selectable text unless the widget painting
    // it says otherwise -- the buttons, chips, tiles, fields and tooltips all
    // turn this back off around their own labels.
    ui::TextCaptureScope capture(true);
    switch (drawn_) {
        case MenuId::Inventory:
            keepOpen = inventory_.render(ctx);
            break;
        case MenuId::Crafting:
            // The open card follows the nearest service as the player moves.
            if (nearbyNpc_ == NpcService::KillCoins) {
                keepOpen = killCoins_.render(ctx, open_ == MenuId::Crafting && craftOpen_ >= 0.9);
                break;
            }
            keepOpen = nearbyNpc_ == NpcService::Oracle   ? oracle_.render(ctx)
                       : nearbyNpc_ == NpcService::Trader ? trader_.render(ctx)
                       : nearbyNpc_ == NpcService::Titan  ? titan_.render(ctx)
                       : nearbyNpc_ == NpcService::Assembler
                           ? assembler_.render(ctx, nearbyMob_, nearbyTier_, nearbyRecipe_)
                       : absorbMode_ ? absorb_.render(ctx)
                                     : crafting_.render(ctx);
            // The forge's Switch turns the window over between Craft and
            // Absorb; whichever side is showing can ask.
            if (crafting_.takeSwitch() || absorb_.takeSwitch()) absorbMode_ = !absorbMode_;
            break;
        case MenuId::Talents:
            keepOpen = talents_.render(ctx);
            break;
        case MenuId::Gallery:
            keepOpen = gallery_.render(ctx);
            break;
        case MenuId::Shop:
            keepOpen = shop_.render(ctx);
            break;
        case MenuId::Skins:
            keepOpen = skins_.render(ctx);
            break;
        case MenuId::Leaderboard:
            keepOpen = leaderboard_.render(ctx);
            break;
        case MenuId::WeeklyBoard:
            keepOpen = weekly_.render(ctx);
            break;
        case MenuId::Settings:
            keepOpen = settings_panel_.render(ctx);
            break;
        case MenuId::Changelog:
            keepOpen = changelog_.render(ctx);
            break;
        case MenuId::Notifications:
            keepOpen = notifications_.render(ctx);
            break;
        case MenuId::Guild:
            keepOpen = guild_.render(ctx);
            break;
        case MenuId::Friends:
            keepOpen = friends_.render(ctx);
            break;
        case MenuId::Debug:
            keepOpen = debug_.render(ctx);
            break;
        case MenuId::AdminDb:
            keepOpen = adminDb_.render(ctx);
            break;
        case MenuId::AdminDashboard:
            keepOpen = adminDashboard_.render(ctx);
            break;
        case MenuId::Assets:
            keepOpen = assets_.render(ctx);
            break;
        case MenuId::Account:
            keepOpen = account_.render(ctx);
            break;
        case MenuId::PollCreator:
            keepOpen = pollCreator_.render(ctx);
            break;
        case MenuId::AdminHistory:
            keepOpen = adminHistory_.render(ctx);
            break;
        case MenuId::PlayerProfile:
            keepOpen = playerProfile_.render(ctx);
            break;
        case MenuId::Achievements:
            keepOpen = achievements_.render(ctx);
            break;
        default:
            break;
    }
    // Latched before the closing-card check below: the Log Out button closes
    // its own panel on the same click, so the request would never survive to
    // be read if it were picked up after that early return.
    if (ctx.logoutRequested) logoutRequested_ = true;
    if (!ctx.whisperTo.empty()) whisperTo_ = ctx.whisperTo;
    if (ctx.adminGrantRequested) adminGrantRequested_ = true;
    if (ctx.creationRequest) creationRequest_ = std::move(ctx.creationRequest);

    // A card on its way out still paints, but it has no say any more: it is
    // already closed, and a search field it happened to hold would go on
    // eating the chat box's keystrokes all the way down.
    if (open_ == MenuId::None) return;
    wantsText_ = ctx.wantsText;
    rightPressTaken_ = ctx.rightPressTaken;
    // A hand-over replaces this card with the one it named, the way a click on
    // that card's own strip button would.
    if (ctx.openMenu != MenuId::None && ctx.openMenu != open_) {
        toggle(ctx.openMenu);
        wantsText_ = false;
        return;
    }
    if (!keepOpen) close();
}

// Get the canvas operations mark.
// Time O(1), space O(1).
int MenuSystem::canvasOpsMark() {
#ifdef __EMSCRIPTEN__
    return canvasOpsEmitted();
#else
    return 0;
#endif
}

// Take the op counts.
// Time O(1), space O(1).
MenuSystem::OpCounts MenuSystem::takeOpCounts() {
    const OpCounts taken{opsStrip_, opsBar_, opsPanel_};
    opsStrip_ = opsBar_ = opsPanel_ = 0;
    return taken;
}

// Render the open menus.
// Time O(panels + T), space O(S) (including layout and drawing).
void MenuSystem::render(Canvas& canvas, Window& window, NetClient& net, const SpriteCache& sprites,
                        const WorldRenderer& renderer, double timeSeconds, double dt,
                        const OverlayFn& overStripUnderBar) {
    wantsText_ = false;
    rightPressTaken_ = false;
    panelRect_ = Rect{};
    // Every petal tile this frame paints reports itself from here on, and the
    // one under the pointer gets its tooltip at the end (see petal_hover.h).
    beginPetalHover(canvas, window.mouseX(), window.mouseY());
    pollRect_ = pollOverlayBounds(net, canvas.width(), canvas.height());
    if (net.takePollCreatorRequest() && open_ != MenuId::PollCreator) toggle(MenuId::PollCreator);
    // `/admin history` was answered: open the log. Already open, it reopens
    // on the page the command asked for, filter and all.
    if (net.takeAdminHistoryRequest()) {
        if (open_ == MenuId::AdminHistory)
            adminHistory_.reset();
        else
            toggle(MenuId::AdminHistory);
    }
    // `/profile` was answered: show the card, over whatever else is open. A
    // card already up just takes the new answer, which it reads off the net.
    if (net.takePlayerProfileRequest() && open_ != MenuId::PlayerProfile) toggle(MenuId::PlayerProfile);
    // Taken back every frame and claimed again by whatever still holds the
    // keyboard this frame: a closed editor must not keep Ctrl+S from the
    // browser. See Window::setClaimedShortcuts.
    window.setClaimedShortcuts({});
    // Read once a frame, here, because this is the one entry point with the
    // account to ask: the strip draws the admin button off it.
    adminSlotShown_ = net.haveSession() && net.isSkinAdmin();
    accountSlotShown_ = net.haveSession();

    // A guild invitation raises the guild panel over whatever was open. It is
    // the one thing in this build that opens a menu without a click, so the
    // flag is consumed here -- once per invitation, not once per frame it is
    // still unanswered.
    if (net.guildInvite().justArrived) {
        net.guildInvite().justArrived = false;
        if (open_ != MenuId::Guild) toggle(MenuId::Guild);
    }
    // `/admin db` is answered with an Open, which raises the editor the same
    // way: once per answer, over whatever was open.
    if (net.adminDb().openRequested) {
        net.adminDb().openRequested = false;
        if (open_ != MenuId::AdminDb) toggle(MenuId::AdminDb);
    }

    // The badge needs a feed to count, and the panel only fetches one when it
    // is opened -- which would leave the button unbadged until the moment it
    // stopped being useful. The browser fetches on construction instead, so
    // the first frame that holds an account does the same here. Cleared with
    // the account, so a reconnect asks again on the socket it came back on.
    if (!net.haveSession()) {
        notificationsPrimed_ = false;
    } else if (!notificationsPrimed_) {
        notificationsPrimed_ = true;
        net.requestNotifications(kNotificationPage, 0);
    }
    notificationsUnread_ = notificationsUnread(net, settings_);
    friendRequests_ = static_cast<int>(net.friends().requests.size());

    // Kills, levels and drops move achievement progress while the panel is
    // shut, so the badge is refreshed on a slow clock of its own; the panel
    // asks faster while it is open. Sign-in sends the first answer unasked.
    if (!net.haveSession()) {
        achievementsPolledAt_ = -1e9;
        achievementsClaimable_ = 0;
    } else {
        if (open_ != MenuId::Achievements &&
            timeSeconds - achievementsPolledAt_ >= kAchievementsPollSeconds) {
            if (achievementsPolledAt_ > -1e9) net.requestAchievements();
            achievementsPolledAt_ = timeSeconds;
        }
        achievementsClaimable_ = net.claimableAchievements();
    }

    // What is painted is `drawn_`, which outlives `open_` for as long as the
    // card takes to slide back down.
    //
    // The craft key's window rises on florr's own ease: its open progress
    // closes on its target by 1 - e^(-rate * dt) a frame, and the window
    // follows it linearly from 50 below the view's bottom to its seat.
    const double craftTarget = open_ == MenuId::Crafting ? 1.0 : 0.0;
    craftOpen_ += (craftTarget - craftOpen_) * (1.0 - std::exp(-kSlotCardOpenRate * dt * 1000.0));
    // The shop slides in from the left on the same ease, and is not drawn at
    // all once it is back below 1e-5 -- florr's own cut-off. Every other card
    // under the top row rides the same slide.
    const double sideTarget = slidesFromLeft(open_) ? 1.0 : 0.0;
    sideOpen_ += (sideTarget - sideOpen_) * (1.0 - std::exp(-kSlotCardOpenRate * dt * 1000.0));
    // The talent tree rises like the craft window and fades in with it.
    const double talentsTarget = open_ == MenuId::Talents ? 1.0 : 0.0;
    talentsOpen_ += (talentsTarget - talentsOpen_) * (1.0 - std::exp(-kSlotCardOpenRate * dt * 1000.0));
    // A petal dragged out of the inventory takes the inventory out of its way:
    // the card stands over the first slots of the loadout bar, which is where
    // most drags are headed. Not on the press -- a drag starts there, and a
    // click on a cell is a press and a release on it, which equips the petal
    // -- but once the pointer has moved off where it went down, which is
    // what makes it a drag. Tucked from then until the petal is let go, then
    // risen again, still open.
    {
        const Vec2 pointer{window.mouseX(), window.mouseY()};
        const bool fromInventory = drag_.source == DragState::Source::Inventory;
        if (!fromInventory) {
            inventoryDrag.armed = false;
            inventoryDrag.tucked = false;
        } else if (!inventoryDrag.armed) {
            inventoryDrag.armed = true;
            inventoryDrag.origin = pointer;
        } else if (distance(pointer, inventoryDrag.origin) > kInventoryTuckDistance) {
            inventoryDrag.tucked = true;
        }
    }
    const bool inventoryTucked = inventoryDrag.tucked && open_ == MenuId::Inventory;
    if (open_ != MenuId::None) {
        if (open_ == MenuId::Crafting && drawn_ != MenuId::Crafting) craftOpen_ = 0.0;
        if (slidesFromLeft(open_) && drawn_ != open_) sideOpen_ = 0.0;
        if (open_ == MenuId::Talents && drawn_ != MenuId::Talents) talentsOpen_ = 0.0;
        drawn_ = open_;
        panelSlide_ = !slidesUp(open_)  ? 1.0
                      : inventoryTucked ? std::max(0.0, panelSlide_ - dt / kPanelSlideSeconds)
                                        : std::min(1.0, panelSlide_ + dt / kPanelSlideSeconds);
    } else if (drawn_ == MenuId::Crafting) {
        // Gone once it is out of sight below the view's edge.
        if (craftOpen_ <= 0.001) drawn_ = MenuId::None;
    } else if (slidesFromLeft(drawn_)) {
        if (sideOpen_ < 1e-5) drawn_ = MenuId::None;
    } else if (drawn_ == MenuId::Talents) {
        if (talentsOpen_ < 1e-5) drawn_ = MenuId::None;
    } else if (drawn_ != MenuId::None) {
        panelSlide_ = slidesUp(drawn_) ? std::max(0.0, panelSlide_ - dt / kPanelSlideSeconds) : 0.0;
        if (panelSlide_ <= 0.0) drawn_ = MenuId::None;
    }

    if (drawn_ == MenuId::Crafting) {
        // Its size is the account's: the grid's columns set the width and its
        // rows the height, and the card is the one being drawn.
        craftSize_ = craftWindowSize(nearbyNpc_, absorbMode_, net.profile());
        panelRect_ = craftPanelBounds(canvas.width(), canvas.height());
        const double below = static_cast<double>(canvas.height()) + kSlotCardClosedDrop;
        panelRect_.y += (1.0 - clamp(craftOpen_, 0.0, 1.0)) * (below - panelRect_.y);
    } else if (slidesFromLeft(drawn_)) {
        // x = lerp(-50 - w, seat, open): florr's slide, in from the left.
        panelRect_ = panelBounds(drawn_, canvas.width(), canvas.height());
        const double away = -kSlotCardClosedDrop - panelRect_.w;
        panelRect_.x = away + (panelRect_.x - away) * clamp(sideOpen_, 0.0, 1.0);
        if (drawn_ == MenuId::Shop) shop_.setSlide(sideOpen_, open_ != MenuId::Shop);
    } else if (drawn_ == MenuId::Talents) {
        // y = lerp(H + 50, seat, open), florr's; the open progress is also
        // the window's opacity.
        panelRect_ = panelBounds(drawn_, canvas.width(), canvas.height());
        const double below = static_cast<double>(canvas.height()) + kSlotCardClosedDrop;
        panelRect_.y += (1.0 - clamp(talentsOpen_, 0.0, 1.0)) * (below - panelRect_.y);
        talents_.setOpen(talentsOpen_, open_ != MenuId::Talents);
    } else if (drawn_ != MenuId::None) {
        panelRect_ = panelBounds(drawn_, canvas.width(), canvas.height());
        // `transform: translateY(100vh)` -> `translateY(0)` over 300ms
        // `ease-out`, which is cubic-bezier(0, 0, 0.58, 1). 1-(1-t)^1.7 tracks
        // that curve to within a percent the whole way along, where the cubic
        // the strip's slide-in uses would be a fifth too far ahead at the
        // halfway point.
        const double eased = 1.0 - std::pow(1.0 - panelSlide_, 1.7);
        panelRect_.y += (1.0 - eased) * canvas.height();
    }
    const PanelLayer layer = panelLayer(drawn_, inGame_);

    if (layer == PanelLayer::Under) {
        const int beforePanel = canvasOpsMark();
        renderOpenPanel(canvas, window, net, sprites, renderer, timeSeconds, dt);
        opsPanel_ += canvasOpsMark() - beforePanel;
    }
    // The bar and the strip trade places between the screens. The title screen
    // runs drawTitleLoadout and then canvasButtons.draw; in game the strip is
    // the last thing graphics.render() paints and the bar is the first thing
    // Game paints after it, which keeps the hotbar over the death card -- the
    // one thing that ever falls in between the two. The open card is no longer
    // in that sandwich: in game it is always painted after the bar, so the
    // hotbar sits behind the menus instead of cutting across them.
    // Counted separately: "the menu layer" covers three unrelated things, and
    // one number for all three cannot say which of them to make quieter.
    // Render the icon strip and count its drawing operations.
    // Callback time O(T), space O(S) (including drawIconStrip()).
    const auto strip = [&] {
        const int before = canvasOpsMark();
        drawIconStrip(canvas, window, timeSeconds);
        opsStrip_ += canvasOpsMark() - before;
    };
    // Build the bar.
    // Callback time O(T), space O(S) (including drawLoadoutBar()).
    const auto bar = [&] {
        const int before = canvasOpsMark();
        drawLoadoutBar(canvas, window, net, sprites, renderer, timeSeconds, dt);
        opsBar_ += canvasOpsMark() - before;
    };
    if (inGame_) {
        strip();
        if (overStripUnderBar) overStripUnderBar();
        bar();
    } else {
        bar();
        strip();
    }
    // Under the open card, which is painted next and keeps any click it is
    // standing on: the chip hangs where the corner cards do.
    drawReleaseChip(canvas, window, net);
    if (layer == PanelLayer::Over) {
        // The card is opaque: a hotbar petal it is standing on is hidden, and
        // the pointer is over the card rather than over the petal.
        if (drawn_ != MenuId::None) coverPetalHover(panelRect_);
        renderOpenPanel(canvas, window, net, sprites, renderer, timeSeconds, dt);
    }

    // Input last, and after the panel has had the same click whichever layer it
    // was painted on: a press the card is standing on stays the card's, and a
    // drop into the card must reach the card before the bar decides it landed
    // on nothing.
    updateLoadoutInput(window, net, timeSeconds);
    drawDragged(canvas, window, sprites, timeSeconds);
    coverPetalHover(pollRect_);
    MenuContext pollCtx{canvas,    window, net,         sprites, renderer,
                        settings_, drag_,  timeSeconds, dt,      pollRect_};
    renderPollOverlay(pollCtx);
    // Last, over every surface a petal tile could have been painted on.
    paintPetalHover(canvas, window, drag_, net.profile(), timeSeconds);
}

// Render the release chip.
// Time O(bytes + pixels + frames), space O(bytes + pixels).
void MenuSystem::drawReleaseChip(Canvas& canvas, Window& window, NetClient& net) {
    releaseRect_ = Rect{};
    const AdminDashboardState::Control& control = net.adminDashboard().control;
    if (!control.active) return;

    // Under the top row, and in from the left by the bottom column's width,
    // so the chip sits between the strip and the flower's own plate rather
    // than over either.
    const std::string label = "Release @" + control.username;
    ChipStyle style;
    style.fill = kAdminDashboardSkin.fill;
    style.textSize = kReleaseChipTextSize;
    const double width = measure(label, kReleaseChipTextSize) + kReleaseChipPadding * 2.0;
    const Rect chipRect{reservedLeft(), stripBottom(), width, kReleaseChipHeight};

    const Vec2 mouse{window.mouseX(), window.mouseY()};
    // The open card wins wherever it overlaps: it is painted after this, so a
    // click on the part of the chip it covers is a click on the card.
    const bool reachable = chipRect.contains(mouse) && !panelRect_.contains(mouse);
    chip(canvas, chipRect, label, reachable, style);
    releaseRect_ = chipRect;
    if (reachable && window.mouseReleased(MouseButton::Left)) net.adminRelease();
}

// Render the strip only.
// Time O(T), space O(S) (including drawIconStrip()).
void MenuSystem::renderStripOnly(Canvas& canvas, Window& window, double timeSeconds) {
    // The login screen has the strip and nothing else. Whatever the last
    // screen left in the panel and bar state is cleared rather than carried
    // over, or a card nobody is painting would still be swallowing clicks.
    wantsText_ = false;
    rightPressTaken_ = false;
    panelRect_ = Rect{};
    pollRect_ = Rect{};
    window.setClaimedShortcuts({});
    loadoutHovered_ = -1;
    loadoutGrabbable_.fill(false);
    // No account, so no admin or account button and nothing being steered.
    adminSlotShown_ = false;
    accountSlotShown_ = false;
    achievementsClaimable_ = 0;
    releaseRect_ = Rect{};
    drawIconStrip(canvas, window, timeSeconds);
}

// Get the reserved left.
// Time O(1), space O(1).
double MenuSystem::reservedLeft() const {
    double right = 0;
    for (int i = 0; i < kStripSlotCount; ++i) {
        const auto at = static_cast<std::size_t>(i);
        if (!strip()[at].topRow && stripRects_[at].w > 0) {
            right = std::max(right, stripRects_[at].right());
        }
    }
    return right > 0 ? right + kColumnIcon.gap : 0.0;
}

// Strip the bottom.
// Time O(1), space O(1).
double MenuSystem::stripBottom() const {
    return kTopIcon.inset + kTopIcon.side + kTopIcon.gap;
}

// Check whether a menu has the pointer.
// Time O(buttons), space O(1).
bool MenuSystem::capturesMouse(Vec2 mouse) const {
    if (spinWheel_.touchBox.w > 0 && spinWheel_.touchBox.contains(mouse)) return true;
    if (pollRect_.w > 0 && pollRect_.contains(mouse)) return true;
    if (panelRect_.w > 0 && panelRect_.contains(mouse)) return true;
    if (releaseRect_.w > 0 && releaseRect_.contains(mouse)) return true;
    // The bar takes the click for one thing only: lifting a petal out of a
    // filled slot. An empty slot, the trash, the gaps between the rows and the
    // caption strip above them all fall through and fire an attack, so no
    // bounding box around the bar answers here. Which slots are filled comes
    // off the last paint -- only that pass has the account's loadout -- but
    // the pointer tested against them is this one.
    for (int i = 0; i < kLoadoutBarSlots; ++i) {
        const auto at = static_cast<std::size_t>(i);
        if (loadoutGrabbable_[at] && insideInclusive(loadoutRects_[at], mouse)) return true;
    }
    // Nor does a click on a preset tile, saved or not.
    for (int i = kLoadoutBarPrimary; barPresetBank_ >= 0 && i < kLoadoutBarSlots; ++i) {
        if (insideInclusive(loadoutRects_[static_cast<std::size_t>(i)], mouse)) return true;
    }
    for (const Rect& button : stripRects_) {
        if (insideInclusive(button, mouse)) return true;
    }
    return false;
}

// Forget the hit areas.
// Time O(1), space O(1).
void MenuSystem::forgetHitAreas() {
    spinWheel_.direction = 0;
    spinWheel_.touchBox = {};
    pollRect_ = Rect{};
    panelRect_ = Rect{};
    releaseRect_ = Rect{};
    loadoutGrabbable_.fill(false);
    stripRects_.fill(Rect{});
}

// Get the loadout camera zoom.
// Time O(n^3), space O(bytes).
double loadoutCameraZoom(const Profile& profile, const ContentRegistry& registry) {
    // Per petal, the shared rule: the server bounds the viewport this client
    // may report by the very same figure, so the two cannot disagree about
    // how much world is on screen.
    double zoom = 1.0;
    const std::size_t worn =
        std::min(profile.loadout.size(), static_cast<std::size_t>(kLoadoutActiveSlots));
    for (std::size_t i = 0; i < worn; ++i) {
        // Resolved, as the server resolves it when it bounds the viewport.
        const EquippedPetal slot = profile.equipped(registry, static_cast<int>(i));
        if (slot.empty()) continue;
        zoom = std::min(zoom, petalCameraZoom(registry, slot.configIndex, slot.rarity));
    }
    return zoom;
}

// Get the swapped row camera zoom.
// Time O(items * bytes), space O(bytes).
double swappedRowCameraZoom(const Profile& profile, const ContentRegistry& registry) {
    double zoom = 1.0;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        // Resolved as if the row already sat in the active slots, the place
        // a mimic copies its neighbour from.
        // Look up the petal equipped in this slot.
        // Callback time O(1), space O(1).
        const EquippedPetal slot = resolveEquippedPetal(registry, i, [&](int j) {
            const std::size_t at = static_cast<std::size_t>(j) + kLoadoutActiveSlots;
            if (j < 0 || j >= kLoadoutActiveSlots || at >= profile.loadout.size()) {
                return EquippedPetal{};
            }
            const Profile::Slot& held = profile.loadout[at];
            return held.empty() ? EquippedPetal{}
                                : EquippedPetal{held.petalIndex, held.rarity, held.rarity};
        });
        if (slot.empty()) continue;
        zoom = std::min(zoom, petalCameraZoom(registry, slot.configIndex, slot.rarity));
    }
    return zoom;
}

// Get the best owned camera zoom.
// Time O(n^3), space O(bytes).
double bestOwnedCameraZoom(const Profile& profile, const ContentRegistry& registry) {
    // The widest view any one petal in the bag would give if it were worn --
    // what the first equip of an antennae is going to ask the ground for.
    double zoom = 1.0;
    for (const Profile::Stack& stack : profile.inventory) {
        if (stack.count == 0 || stack.petalIndex >= registry.petalCount()) continue;
        zoom = std::min(zoom, petalCameraZoom(registry, stack.petalIndex, stack.rarity));
    }
    return std::min(zoom, loadoutCameraZoom(profile, registry));
}

} // namespace flix

namespace flix {
// Open the admin arena.
// Time O(T), space O(S) (including toggle()).
void MenuSystem::openAdminArena() {
    if (open_ != MenuId::AdminDashboard) toggle(MenuId::AdminDashboard);
    adminDashboard_.showArena();
}
}
