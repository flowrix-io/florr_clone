// Player profile card.
//
// What `/profile <name>` opens: one account's public card, over the game, the
// whole window, in the game's own dress -- the grey translucent card, each
// part on the card of the menu it stands for. The title and whether the
// account is on run across the top. Down the left: the level bar, and under
// it the counters on the Account menu's purple card, a row each. The page
// beside them scrolls, and two of the counters choose it:
//
//   Inventory    the bar the account wears and its bag (the Inventory menu's
//                blue card), a section per tier, rarest first, each counted
//   Mobs Killed  the kill index, on the Mob Gallery's yellow card: every mob
//                at every tier, filled in where the account has killed one
//
// When the owner shows them (Settings > Advanced, "Show Saved Builds on
// Profile"), the account's saved loadouts stand in a column to the right of
// the page, on the Inventory menu's card, a block per build.
//
// It draws what NetClient::playerProfileView() holds and asks for nothing, so
// closing and reopening it, or switching pages, costs no request.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "client/ui/draw.h"
#include "client/ui/item_tile.h"
#include "client/ui/menu_style.h"
#include "client/ui/menu_theme.h"
#include "client/ui/menu_widgets.h"
#include "client/ui/menus.h"
#include "client/ui/text.h"
#include "client/ui/touch_scroll.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"
#include "shared/game/markup.h"
#include "shared/game/mute_time.h"
#include "shared/game/rarity.h"

namespace flix {

using namespace flix::ui;

namespace {

// ---------------------------------------------------------------------------
// Metrics
// ---------------------------------------------------------------------------

constexpr double kPad = 16.0;
/// The title and the line under it, above the tabs and the page.
constexpr double kHeaderHeight = 82.0;
constexpr double kStatusLineY = 64.0;
constexpr float kCardAlpha = 0.6f;

/// The left column: the level bar over the counters' card.
constexpr double kSideWide = 280.0;
constexpr double kSideNarrow = 220.0;
constexpr double kSideBreak = 820.0; ///< narrower windows get the slim column
constexpr double kRowHeight = 46.0;  ///< one counter
constexpr double kRowGap = 6.0;

constexpr double kScrollbarWidth = 10.0;
constexpr double kScrollbarLane = kScrollbarWidth + 6.0;
constexpr double kWheelStep = 100.0;
constexpr double kPageMax = 900.0;

constexpr double kBarHeight = 28.0;
constexpr double kSectionGap = 14.0;
constexpr double kCaptionHeight = 24.0;
constexpr double kCaptionSize = 16.0;

// The counters, on the Account menu's card.
constexpr double kStatPad = kMenuPadding;

// The bar the account wears, as the one in play is drawn.
constexpr int kSlotsPerRow = kLoadoutActiveSlots;
constexpr double kSlotGap = 12.0;
constexpr double kSlotMin = 26.0;
constexpr double kSlotMax = 64.0;
constexpr double kSpareSlotShare = 0.74;
constexpr double kSpareGap = 12.0;
constexpr double kKeyLabelHeight = 20.0;
constexpr double kKeyLabelSize = 13.0;
constexpr std::uint32_t kEmptySlotFill = 0xEEEEEEu;

// The bag, on the Inventory menu's card.
constexpr double kBagSide = 40.0;
constexpr double kBagGap = 5.0;
constexpr double kPlatePad = kMenuPadding;
constexpr double kSectionHeader = 30.0;
constexpr double kSectionLabelSize = 16.0;
constexpr double kRuleWidth = 5.0;
constexpr double kRuleGap = 13.0;
constexpr double kTierGap = 6.0;

// The saved builds, a column right of the page on the Inventory menu's card.
constexpr double kBuildsWide = 300.0;
/// Room to the right of the page widens the column up to this, so a build's
/// slots are not squeezed small while the screen beside them stands empty.
constexpr double kBuildsMaxWide = 540.0;
/// Narrower than this and the page keeps the room: the column is left out.
constexpr double kBuildsMinPage = 360.0;
constexpr double kBuildSlotGap = 3.0;
constexpr double kBuildLabelHeight = 20.0;
constexpr double kBuildGap = 10.0;

// The kill index, on the Mob Gallery's card, drawn as the gallery draws it.
constexpr double kIndexCellMin = 32.0;
constexpr double kIndexCellMax = kCellSize; ///< the gallery's own cell
constexpr double kIndexGap = kCellGap;
constexpr double kIndexRadius = 5.0;
constexpr double kIndexRim = 4.0;
constexpr double kTallySize = 12.0;
constexpr double kTallyTilt = 19.0 * 3.14159265358979323846 / 180.0;
constexpr double kTallyInset = 8.5;
/// The Mob Gallery's columns: the ladder's tiers, then Universal, which the
/// controlled Universal encounters put in the world.
constexpr int kTierColumns = kLadderRarityCount + 1;
// Get the index rarity.
// Time O(1), space O(1).
constexpr Rarity indexRarity(int column) {
    return column < kLadderRarityCount ? static_cast<Rarity>(column) : Rarity::Universal;
}

// The staff card over the level bar: Mute with its time, then Ban.
constexpr double kStaffRow = 32.0;
constexpr double kStaffGap = 6.0;
constexpr double kStaffAnswerHeight = 18.0;
constexpr double kMuteButtonWidth = 84.0;
constexpr std::uint32_t kMuteFill = 0xD98E32u;
constexpr std::uint32_t kUnmuteFill = 0x4FA84Fu;
constexpr std::uint32_t kBanFill = 0xAE5B58u;
constexpr std::uint32_t kBanArmedFill = 0xCC2222u;
/// How long "Are you sure?" waits for the second click.
constexpr double kBanArmedSeconds = 4.0;
/// How long a button waits for the server's answer before it can be tried again.
constexpr double kStaffAnswerSeconds = 3.0;
/// Time O(1), space O(1).
constexpr double staffHeight(bool admin) {
    return kMenuPadding * 2 + kStaffRow + (admin ? kStaffGap + kStaffRow : 0.0) + kStaffAnswerHeight;
}

constexpr std::uint32_t kOnline = 0x6EFF6Eu;
constexpr std::uint32_t kSubtle = 0xDDDDDDu;

// Get the style.
// Time O(1), space O(1).
TextStyle style(double size, std::uint32_t fill, Align align = Align::Left) {
    TextStyle s = labelStyle(size, fill);
    s.align = align;
    return s;
}

/// "1d 7h ago", "5m ago", "just now": the two largest units that are not zero.
/// Format the ago text.
/// Time O(bytes), space O(bytes).
std::string agoText(double millis) {
    const long minutes = static_cast<long>(millis / 60000.0);
    if (minutes < 1) return "just now";
    const long days = minutes / (60 * 24);
    const long hours = (minutes / 60) % 24;
    const long mins = minutes % 60;
    if (days > 0) return std::to_string(days) + "d " + std::to_string(hours) + "h ago";
    if (hours > 0) return std::to_string(hours) + "h " + std::to_string(mins) + "m ago";
    return std::to_string(mins) + "m ago";
}

/// Which page a counter opens, if it opens one.
enum class Opens { Nothing, Inventory, Index };

struct Stat {
    std::string label;
    std::string value;
    Opens opens = Opens::Nothing;
};

/// The counters, in the order the card lists them. One the account has no
/// value for (never in the maze, no guild, no join date) is left out.
/// Get the stats.
/// Time O(digits * bytes), space O(bytes) (amortized).
std::vector<Stat> statsOf(const PlayerProfileView& v) {
    std::vector<Stat> stats;
    stats.push_back({"Level", std::to_string(v.level)});
    stats.push_back({"XP", abbreviate(v.totalXp)});
    stats.push_back({"Stars", abbreviate(v.stars)});
    stats.push_back({"Inventory",
                     withSeparators(static_cast<double>(v.inventory.size())) +
                         (v.inventory.size() == 1 ? " stack" : " stacks"),
                     Opens::Inventory});
    stats.push_back({"Mobs Killed", withSeparators(v.mobsKilled), Opens::Index});
    stats.push_back({"Daily Streak", std::to_string(v.streak)});
    if (v.mazeLevel > 0) stats.push_back({"Maze Level", std::to_string(v.mazeLevel)});
    if (!v.joined.empty()) stats.push_back({"Time Joined", v.joined});
    if (!v.guild.empty()) stats.push_back({"Guild", "[" + v.guild + "]"});
    return stats;
}

/// One tier's run of stacks in the bag.
struct Section {
    Rarity rarity = Rarity::Common;
    std::size_t first = 0;
    std::size_t count = 0;
    double total = 0; ///< petals, not stacks
};

/// The bag split into a run per tier. The server sends it rarest first.
/// Get the sections.
/// Time O(stacks), space O(stacks) (amortized).
std::vector<Section> sectionsOf(const PlayerProfileView& v) {
    std::vector<Section> sections;
    for (std::size_t i = 0; i < v.inventory.size(); ++i) {
        const Rarity rarity = v.inventory[i].rarity;
        if (sections.empty() || sections.back().rarity != rarity) {
            Section section;
            section.rarity = rarity;
            section.first = i;
            sections.push_back(section);
        }
        ++sections.back().count;
        sections.back().total += static_cast<double>(v.inventory[i].count);
    }
    return sections;
}

/// A tier's heading in the Inventory menu's way: its name centred between two
/// rules out to the edges of the column.
/// Render the ruled heading.
/// Time O(bytes + pixels), space O(bytes + pixels).
void ruledHeading(Canvas& canvas, const std::string& caption, double left, double width, double midY,
                  std::uint32_t colour, std::uint32_t rule) {
    const double centre = left + width * 0.5;
    const double half = measure(caption, kSectionLabelSize) * 0.5;
    if (centre - half - kRuleGap > left) {
        setStroke(canvas, rule);
        canvas.setLineWidth(static_cast<float>(kRuleWidth));
        canvas.setLineCap("round");
        canvas.beginPath();
        canvas.moveTo(static_cast<float>(left), static_cast<float>(midY));
        canvas.lineTo(static_cast<float>(centre - half - kRuleGap), static_cast<float>(midY));
        canvas.moveTo(static_cast<float>(centre + half + kRuleGap), static_cast<float>(midY));
        canvas.lineTo(static_cast<float>(left + width), static_cast<float>(midY));
        canvas.stroke();
        canvas.setLineCap("butt");
    }
    text(canvas, caption, centre, midY, style(kSectionLabelSize, colour, Align::Centre));
}

/// The page being drawn, laid out and painted in one pass down it, so its
/// height and its paint cannot disagree. `y` runs from the page's top.
struct Page {
    Canvas& canvas;
    MenuContext& ctx;
    const PlayerProfileView& view;
    double left = 0;
    double width = 0;
    double top = 0; ///< where y = 0 lands on screen
    Rect clip;
    bool pointer = false; ///< the pointer is over the page and may hover it
    double y = 0;

    // Check whether the page is visible.
    // Time O(1), space O(1).
    bool visible(double at, double h) const {
        const double s = top + at;
        return s + h > clip.y && s < clip.bottom();
    }
    // Get the screen.
    // Time O(1), space O(1).
    double screen(double at) const { return top + at; }
};

// ---------------------------------------------------------------------------
// The left column
// ---------------------------------------------------------------------------

/// The level bar, the in-game one: how far into the level, and the numbers.
/// Render the level bar.
/// Time O(bytes + items + pixels), space O(bytes + pixels).
void levelBar(Canvas& canvas, Rect bar, const PlayerProfileView& view) {
    const LevelProgress progress = levelFromTotalXp(view.totalXp);
    const double ratio =
        progress.xpForNext > 0 ? clamp(progress.xpIntoLevel / progress.xpForNext, 0.0, 1.0) : 0.0;
    fillRound(canvas, bar, bar.h * 0.5, kControlDark);
    if (ratio > 0.0) {
        canvas.save();
        roundPath(canvas, bar, bar.h * 0.5);
        canvas.clip();
        setFill(canvas, kXpBar);
        canvas.fillRect(static_cast<float>(bar.x), static_cast<float>(bar.y),
                        static_cast<float>(bar.w * ratio), static_cast<float>(bar.h));
        canvas.restore();
    }
    text(canvas,
         "Lvl " + std::to_string(view.level) + " - " + abbreviate(progress.xpIntoLevel) + "/" +
             abbreviate(progress.xpForNext) + " XP",
         bar.x + bar.w * 0.5, bar.y + bar.h * 0.5, style(14.0, kPaper, Align::Centre));
}

/// The counters on the Account menu's card, a row each: the name on the left,
/// the number on the right. The two that open a page answer the pointer as the
/// game's buttons do, a little brighter under it, and the one whose page is
/// showing stays lit, outlined in white. Returns the page a click asked for.
/// Get the counters.
/// Time O(items + T), space O(S).
Opens counters(Canvas& canvas, MenuContext& ctx, Rect column, const PlayerProfileView& view,
               Opens showing, bool pointer) {
    const std::vector<Stat> stats = statsOf(view);
    const Vec2 mouse = ctx.mouse();
    const double height =
        kStatPad * 2 + static_cast<double>(stats.size()) * (kRowHeight + kRowGap) - kRowGap;
    const Rect box{column.x, column.y, column.w, height};
    panelCard(canvas, box, kAccountSkin);

    Opens clicked = Opens::Nothing;
    double y = box.y + kStatPad;
    for (const Stat& stat : stats) {
        const Rect row{box.x + kStatPad, y, box.w - kStatPad * 2, kRowHeight};
        const bool opens = stat.opens != Opens::Nothing;
        const bool open = opens && stat.opens == showing;
        const bool hovered = opens && pointer && row.contains(mouse);
        fillRound(canvas, row, kMenuRadius,
                  open || hovered ? shade(kAccountSkin.border, 1.3) : kAccountSkin.border);
        if (open) strokeRound(canvas, row, kMenuRadius, kPaper, 2.0);

        const double midY = row.y + row.h * 0.5;
        text(canvas, stat.label, row.x + 12.0, midY, style(14.0, kSubtle));
        double valueRight = row.right() - 12.0;
        if (opens) {
            // An arrow: this row is a way somewhere.
            text(canvas, ">", row.right() - 12.0, midY, style(16.0, kPaper, Align::Right));
            valueRight -= 18.0;
        }
        const double labelWidth = measure(stat.label, 14.0);
        text(canvas, ellipsize(stat.value, 17.0, valueRight - (row.x + 12.0 + labelWidth + 12.0)),
             valueRight, midY, style(17.0, kPaper, Align::Right));
        if (hovered && ctx.released()) clicked = stat.opens;
        y += kRowHeight + kRowGap;
    }
    return clicked;
}

// ---------------------------------------------------------------------------
// Overview
// ---------------------------------------------------------------------------

// Build the loadout.
// Time O(T), space O(S) (including text()).
void loadout(Page& p) {
    Canvas& canvas = p.canvas;
    const PlayerProfileView& view = p.view;
    if (view.loadout.empty()) return;

    const double active =
        clamp((p.width - (kSlotsPerRow - 1) * kSlotGap) / kSlotsPerRow, kSlotMin, kSlotMax);
    const double spare = active * kSpareSlotShare;
    const bool spareRow = static_cast<int>(view.loadout.size()) > kSlotsPerRow;
    const double centre = p.left + p.width * 0.5;

    if (p.visible(p.y, kCaptionHeight)) {
        text(canvas, "Loadout", centre, p.screen(p.y) + kCaptionHeight * 0.5,
             style(kCaptionSize, kPaper, Align::Centre));
    }
    p.y += kCaptionHeight;
    // Render the row.
    // Callback time O(items * bytes + T), space O(bytes + S) (including drawItemTile() and text()).
    const auto drawRow = [&](std::size_t first, double side, bool keys) {
        const std::size_t count =
            std::min(static_cast<std::size_t>(kSlotsPerRow), view.loadout.size() - first);
        const double rowWidth = kSlotsPerRow * side + (kSlotsPerRow - 1) * kSlotGap;
        const double rowLeft = centre - rowWidth * 0.5;
        if (p.visible(p.y, side + (keys ? kKeyLabelHeight : 0.0))) {
            for (std::size_t k = 0; k < count; ++k) {
                const Profile::Slot& slot = view.loadout[first + k];
                const Rect rect{rowLeft + static_cast<double>(k) * (side + kSlotGap), p.screen(p.y),
                                side, side};
                ItemTile tile;
                tile.petalIndex = slot.empty() ? kNoPetal : slot.petalIndex;
                tile.rarity = slot.rarity;
                if (slot.empty()) {
                    tile.empty = true;
                    tile.emptyFill = kEmptySlotFill;
                    tile.emptyBorder = borderOf(kEmptySlotFill);
                }
                tile.timeSeconds = p.ctx.timeSeconds;
                drawItemTile(canvas, p.ctx.sprites, rect, tile);
                if (keys) {
                    // 1 to 9, then 0: the keyboard's own order.
                    const std::string key = "[" + std::to_string((k + 1) % 10) + "]";
                    text(canvas, key, rect.x + side * 0.5, rect.y + side + kKeyLabelHeight * 0.5,
                         style(kKeyLabelSize, kPaper, Align::Centre));
                }
            }
            if (keys) {
                text(canvas, "[R]", rowLeft - 10.0, p.screen(p.y) + side * 0.5,
                     style(kKeyLabelSize + 2.0, kPaper, Align::Right));
            }
        }
        p.y += side + (keys ? kKeyLabelHeight : 0.0);
    };
    drawRow(0, active, false);
    if (spareRow) {
        p.y += kSpareGap;
        drawRow(static_cast<std::size_t>(kSlotsPerRow), spare, true);
    }
    p.y += kSectionGap;
}

// Build the bag.
// Time O(n^3 + T), space O(bytes + S).
void bag(Page& p) {
    Canvas& canvas = p.canvas;
    const PlayerProfileView& view = p.view;
    const std::vector<Section> sections = sectionsOf(view);

    const double bagLeft = p.left + kPlatePad;
    const double bagWidth = p.width - kPlatePad * 2;
    const int columns =
        std::max(1, static_cast<int>(std::floor((bagWidth + kBagGap) / (kBagSide + kBagGap))));

    // Measured first: the card goes behind everything, so it needs its height.
    double height = kPlatePad * 2 + kCaptionHeight;
    for (const Section& section : sections) {
        const int rows = static_cast<int>((section.count + columns - 1) / columns);
        height += kSectionHeader + rows * (kBagSide + kBagGap) + kTierGap;
    }

    const double plateTop = p.y;
    if (p.visible(plateTop, height)) {
        panelCard(canvas, Rect{p.left, p.screen(plateTop), p.width, height}, kInventorySkin);
    }
    double y = plateTop + kPlatePad;
    if (p.visible(y, kCaptionHeight)) {
        const std::string caption =
            view.inventory.empty()
                ? "Inventory (empty)"
                : "Inventory (" + withSeparators(static_cast<double>(view.inventory.size())) +
                      (view.inventory.size() == 1 ? " stack)" : " stacks)");
        text(canvas, caption, bagLeft + bagWidth * 0.5, p.screen(y) + kCaptionHeight * 0.5,
             style(kCaptionSize, kPaper, Align::Centre));
    }
    y += kCaptionHeight;

    for (const Section& section : sections) {
        if (p.visible(y, kSectionHeader)) {
            ruledHeading(canvas,
                         std::string(rarityLabel(section.rarity)) + " (" +
                             withSeparators(section.total) + ")",
                         bagLeft, bagWidth, p.screen(y) + kSectionHeader * 0.5,
                         rarityColor(section.rarity), kInventorySkin.accent);
        }
        y += kSectionHeader;
        for (std::size_t k = 0; k < section.count; ++k) {
            const int row = static_cast<int>(k) / columns;
            const int col = static_cast<int>(k) % columns;
            const double at = y + row * (kBagSide + kBagGap);
            if (!p.visible(at, kBagSide)) continue;
            // Each row centred in the column on its own, the short last one too.
            const int inRow = std::min(columns, static_cast<int>(section.count) - row * columns);
            const double rowWidth = inRow * kBagSide + (inRow - 1) * kBagGap;
            const double rowLeft = bagLeft + (bagWidth - rowWidth) * 0.5;
            const Profile::Stack& stack = view.inventory[section.first + k];
            ItemTile tile;
            tile.petalIndex = stack.petalIndex;
            tile.rarity = stack.rarity;
            tile.badge = stack.count > 1 ? ("x" + stackCountText(stack.count)) : std::string();
            tile.timeSeconds = p.ctx.timeSeconds;
            drawItemTile(canvas, p.ctx.sprites,
                         Rect{rowLeft + col * (kBagSide + kBagGap), p.screen(at), kBagSide, kBagSide},
                         tile);
        }
        const int rows = static_cast<int>((section.count + columns - 1) / columns);
        y += rows * (kBagSide + kBagGap) + kTierGap;
    }
    p.y = plateTop + height + kPad;
}

// ---------------------------------------------------------------------------
// Kill Index
// ---------------------------------------------------------------------------

/// The cell under the pointer, for the tooltip drawn once the clip lifts.
struct IndexHover {
    bool any = false;
    Rect rect;
    std::uint16_t mob = 0;
    Rarity rarity = Rarity::Common;
    std::uint32_t kills = 0;
};

// Tally the style.
// Time O(1), space O(1).
TextStyle tallyStyle(double size) {
    TextStyle s;
    s.size = size;
    s.fill = kPaper;
    s.stroke = kInk;
    s.roundJoin = true;
    s.align = Align::Centre;
    s.baseline = Baseline::Middle;
    return s;
}

/// The Mob Gallery's card and grid, for this account: a row per mob, a column
/// per tier, a cell filled in only where it has killed one.
/// Kill the index.
/// Time O(n^3 + T), space O(items + bytes + S) (amortized).
void killIndex(Page& p, IndexHover& hover) {
    Canvas& canvas = p.canvas;
    const PlayerProfileView& view = p.view;
    const Vec2 mouse = p.ctx.mouse();
    const std::vector<std::uint16_t>& order = galleryMobOrder();

    // As the Mob Gallery: no Universal column until the account has one.
    bool anyUniversal = false;
    for (const std::uint16_t mob : order) {
        if (view.killCount(mob, Rarity::Universal) > 0) {
            anyUniversal = true;
            break;
        }
    }
    const int columns = anyUniversal ? kTierColumns : kLadderRarityCount;

    int found = 0;
    for (const std::uint16_t mob : order) {
        for (int tier = 0; tier < columns; ++tier) {
            if (view.killCount(mob, indexRarity(tier)) > 0) ++found;
        }
    }
    const int cells = static_cast<int>(order.size()) * columns;
    // A mob gets a row only once this account has killed one at any tier; the
    // caption still counts every mob, so it reads as progress.
    std::vector<std::uint16_t> killed;
    for (const std::uint16_t mob : order) {
        for (int tier = 0; tier < kTierColumns; ++tier) {
            if (view.killCount(mob, indexRarity(tier)) > 0) {
                killed.push_back(mob);
                break;
            }
        }
    }

    const double inner = p.width - kPlatePad * 2;
    const double cell =
        clamp((inner - (columns - 1) * kIndexGap) / columns, kIndexCellMin, kIndexCellMax);
    const double gridWidth = columns * cell + (columns - 1) * kIndexGap;
    const double gridLeft = p.left + kPlatePad + std::max(0.0, (inner - gridWidth) * 0.5);
    const double height =
        kPlatePad * 2 + kCaptionHeight + 6.0 +
        std::max(0.0, static_cast<double>(killed.size()) * (cell + kIndexGap) - kIndexGap);

    const double plateTop = p.y;
    if (p.visible(plateTop, height)) {
        panelCard(canvas, Rect{p.left, p.screen(plateTop), p.width, height}, kGallerySkin);
    }
    double y = plateTop + kPlatePad;
    if (p.visible(y, kCaptionHeight)) {
        text(canvas, "Kill Index (" + std::to_string(found) + "/" + std::to_string(cells) + " found)",
             p.left + p.width * 0.5, p.screen(y) + kCaptionHeight * 0.5,
             style(kCaptionSize, kPaper, Align::Centre));
    }
    y += kCaptionHeight + 6.0;

    for (const std::uint16_t mob : killed) {
        if (p.visible(y, cell)) {
            for (int tier = 0; tier < columns; ++tier) {
                const Rarity rarity = indexRarity(tier);
                const std::uint32_t kills = view.killCount(mob, rarity);
                const Rect rect{gridLeft + tier * (cell + kIndexGap), p.screen(y), cell, cell};
                const bool known = kills > 0;
                // As the Mob Gallery: an unkilled cell is a bare plate in the
                // card's own frame colour, a killed one the tier's, rimmed.
                setFill(canvas, known ? rarityColor(rarity) : kGallerySkin.accent);
                canvas.beginPath();
                canvas.roundRect(static_cast<float>(rect.x), static_cast<float>(rect.y),
                                 static_cast<float>(rect.w), static_cast<float>(rect.h),
                                 static_cast<float>(kIndexRadius));
                canvas.fill();
                if (!known) continue;
                setStroke(canvas, shade(rarityColor(rarity), kItemTilePlateShade));
                canvas.setLineWidth(static_cast<float>(kIndexRim));
                canvas.stroke();
                drawGalleryMob(canvas, content(), p.ctx.sprites, p.ctx.renderer, mob, rarity, rect,
                               p.ctx.timeSeconds);
                // The gallery's tally: tilted, like a sticker on the plate.
                canvas.save();
                canvas.translate(static_cast<float>(rect.right() - kTallyInset),
                                 static_cast<float>(rect.y + kTallyInset));
                canvas.rotate(static_cast<float>(kTallyTilt));
                text(canvas, "x" + abbreviate(static_cast<double>(kills)), 0.0, 0.0,
                     tallyStyle(cell >= 50.0 ? kTallySize : 10.0));
                canvas.restore();
                if (p.pointer && rect.contains(mouse)) hover = {true, rect, mob, rarity, kills};
            }
        }
        y += cell + kIndexGap;
    }
    p.y = plateTop + height + kPad;
}

} // namespace

// Reset the player profile panel.
// Time O(1), space O(1).
namespace {

// Draw the saved builds the owner shows, a block per build: its name ("K1")
// over its slots, ten to a row, a second row only when the spare one holds
// anything. Returns the content's height, for the scroll.
// Time O(builds * slots * T), space O(S) (including drawItemTile() and text()).
// The rows a build shows: the spare row only when it has a petal in it.
// Time O(slots), space O(1).
std::size_t shownSlots(const std::vector<Profile::Slot>& slots) {
    std::size_t shown = std::min(slots.size(), static_cast<std::size_t>(kSlotsPerRow));
    for (std::size_t i = kSlotsPerRow; i < slots.size(); ++i) {
        if (!slots[i].empty()) shown = slots.size();
    }
    return shown;
}

// How tall the saved builds are at `width`, card padding included: the card
// is drawn this tall, so it grows with the builds rather than filling the page.
// Time O(builds * slots), space O(1).
double savedBuildsHeight(double width, const PlayerProfileView& view) {
    const double inner = width - kPlatePad * 2;
    const double side = (inner - (kSlotsPerRow - 1) * kBuildSlotGap) / kSlotsPerRow;
    double h = kPlatePad + kCaptionHeight + 4.0;
    for (const auto& build : view.builds) {
        const std::size_t rows = (shownSlots(build.second) + kSlotsPerRow - 1) / kSlotsPerRow;
        h += kBuildLabelHeight + static_cast<double>(rows) * (side + kBuildSlotGap) + kBuildGap;
    }
    return h + kPlatePad;
}

double savedBuilds(Canvas& canvas, MenuContext& ctx, Rect column, double offset,
                   const PlayerProfileView& view) {
    panelCard(canvas, column, kInventorySkin);
    const double inner = column.w - kPlatePad * 2;
    const double side = (inner - (kSlotsPerRow - 1) * kBuildSlotGap) / kSlotsPerRow;
    double y = column.y + kPlatePad - offset;
    const double top = y;
    text(canvas, "Saved Builds", column.x + column.w * 0.5, y + kCaptionHeight * 0.5,
         style(kCaptionSize, kPaper, Align::Centre));
    y += kCaptionHeight + 4.0;
    for (const auto& [preset, slots] : view.builds) {
        const std::size_t shown = shownSlots(slots);
        const std::size_t rows = (shown + kSlotsPerRow - 1) / kSlotsPerRow;
        const double blockHeight =
            kBuildLabelHeight + static_cast<double>(rows) * (side + kBuildSlotGap);
        if (y + blockHeight >= column.y && y <= column.bottom()) {
            text(canvas, loadoutPresetName(preset), column.x + kPlatePad, y + kBuildLabelHeight * 0.5,
                 style(13.0, kPaper));
            for (std::size_t i = 0; i < shown; ++i) {
                const std::size_t row = i / kSlotsPerRow;
                const std::size_t col = i % kSlotsPerRow;
                const Rect rect{column.x + kPlatePad + static_cast<double>(col) * (side + kBuildSlotGap),
                                y + kBuildLabelHeight + static_cast<double>(row) * (side + kBuildSlotGap),
                                side, side};
                const Profile::Slot& slot = slots[i];
                ItemTile tile;
                tile.petalIndex = slot.empty() ? kNoPetal : slot.petalIndex;
                tile.rarity = slot.rarity;
                if (slot.empty()) {
                    tile.empty = true;
                    tile.emptyFill = kEmptySlotFill;
                    tile.emptyBorder = borderOf(kEmptySlotFill);
                }
                tile.timeSeconds = ctx.timeSeconds;
                drawItemTile(canvas, ctx.sprites, rect, tile);
            }
        }
        y += blockHeight + kBuildGap;
    }
    return y - top + kPlatePad;
}

} // namespace

void PlayerProfilePanel::reset() {
    scroll_ = {};
    shownName_.clear();
    tab_ = Tab::Overview;
    muteField_.blur();
    banArmedUntil_ = 0;
    staffAnswer_.clear();
    staffWaiting_ = false;
}

// Render the staff controls.
// Time O(bytes + T), space O(bytes + S).
void PlayerProfilePanel::staffControls(MenuContext& ctx, Rect box, const std::string& name,
                                       bool pointer) {
    Canvas& canvas = ctx.canvas;
    const Vec2 mouse = ctx.mouse();
    const double now = ctx.timeSeconds;
    // What the server last said this account is. Only what is drawn hangs on
    // it: the server looks the account up again on every command.
    const bool admin = ctx.net.isSkinAdmin();
    panelCard(canvas, box, kAccountSkin);
    const double left = box.x + kMenuPadding;
    const double inner = box.w - kMenuPadding * 2;

    // Send a command and wait for its answer.
    // Callback time O(bytes), space O(bytes).
    const auto send = [&](const std::string& line) {
        staffMark_ = ctx.net.chatSequence();
        staffSentAt_ = now;
        staffWaiting_ = true;
        staffAnswer_ = "...";
        ctx.net.sendChat(line);
    };
    // Draw one button.
    // Callback time O(bytes + pixels), space O(bytes + pixels).
    const auto press = [&](Rect r, const std::string& label, std::uint32_t fill, bool enabled) {
        const bool hovered = enabled && pointer && r.contains(mouse);
        ButtonStyle look;
        look.fill = fill;
        look.textSize = 14.0;
        look.outlineWidth = 3.0;
        look.radius = kMenuRadius;
        look.enabled = enabled;
        button(canvas, r, label, hovered, hovered && ctx.window.mouseDown(MouseButton::Left), look);
        return hovered && ctx.released();
    };

    // Mute, for as long as the box says -- or Unmute, in place of both, while
    // the account stands muted.
    if (muted_ && mutedUntil_ > 0 && now >= mutedUntil_) {
        muted_ = false;
        mutedUntil_ = 0;
        staffAnswer_.clear();
    }
    const Rect field{left, box.y + kMenuPadding, inner - kMuteButtonWidth - kStaffGap, kStaffRow};
    const Rect mute{field.right() + kStaffGap, field.y, kMuteButtonWidth, kStaffRow};
    std::int64_t millis = 0;
    if (muted_) {
        muteField_.blur();
        if (press(Rect{left, field.y, inner, kStaffRow}, "Unmute", kUnmuteFill, !staffWaiting_) &&
            (ctx.net.isSkinAdmin() || ctx.net.isChatModerator())) {
            send("/mod unmute " + name);
        }
    } else {
        inputField(canvas, field, muteTime_, "10s, 10m, 1h", muteField_.focused, now, &muteField_);
        trackTextMouse(ctx.window, muteField_, field, inputFieldRun(field, muteTime_, muteField_),
                       muteTime_, now);
    }
    bool entered = false;
    if (muteField_.focused) {
        ctx.wantsText = true;
        TextEditOptions typing;
        typing.maxBytes = 12;
        typing.asciiOnly = true;
        editText(ctx.window, muteTime_, muteField_, now, typing);
        entered = ctx.window.keyPressed(Key::Enter);
        if (ctx.window.keyPressed(Key::Escape)) muteField_.blur();
    }
    const bool valid = mute_time::parse(muteTime_, millis);
    if (!muted_ && (press(mute, "Mute", kMuteFill, valid && !staffWaiting_) || (entered && valid)) &&
        (ctx.net.isSkinAdmin() || ctx.net.isChatModerator())) {
        muteField_.blur();
        mutedForSeconds_ = static_cast<double>(millis) / 1000.0;
        send("/mod mute " + name + " " + muteTime_);
    }

    double y = field.bottom();
    if (admin) {
        const Rect ban{left, y + kStaffGap, inner, kStaffRow};
        const bool armed = now < banArmedUntil_;
        if (press(ban, armed ? "Are you sure?" : "Ban", armed ? kBanArmedFill : kBanFill, true)) {
            if (armed && ctx.net.isSkinAdmin()) {
                banArmedUntil_ = 0;
                send("/admin ban " + name);
            } else {
                banArmedUntil_ = now + kBanArmedSeconds;
            }
        } else if (armed && ctx.released()) {
            // A click anywhere else takes it back.
            banArmedUntil_ = 0;
        }
        y = ban.bottom();
    }

    // The answer comes as a line of system chat, which this card covers.
    if (staffWaiting_ && now - staffSentAt_ > kStaffAnswerSeconds) {
        staffWaiting_ = false;
        staffAnswer_ = "No answer. Try again.";
    }
    if (staffWaiting_) {
        const std::vector<ChatLine>& chat = ctx.net.chat();
        const std::uint64_t fresh = ctx.net.chatSequence() - staffMark_;
        for (std::size_t i = chat.size() - std::min<std::size_t>(chat.size(), fresh); i < chat.size();
             ++i) {
            if (chat[i].channel != net::ChatChannel::System || isSuperBossLine(chat[i])) continue;
            const std::string said = markupPlainText(chat[i].text);
            if (said.rfind("[ADMIN]", 0) == 0) continue;
            staffAnswer_ = said;
            staffWaiting_ = false;
            // The answer says how the account stands now, whoever got there first.
            if (said.rfind("Muted ", 0) == 0) {
                muted_ = true;
                mutedUntil_ = now + mutedForSeconds_;
            } else if (said.rfind("Unmuted ", 0) == 0 ||
                       said.find(" is already not muted.") != std::string::npos) {
                muted_ = false;
                mutedUntil_ = 0;
            } else if (said.find(" is already muted.") != std::string::npos) {
                muted_ = true;
                mutedUntil_ = 0;
            }
            break;
        }
    }
    const std::string line = !staffAnswer_.empty() ? staffAnswer_
                             : valid || muted_    ? std::string()
                                                  : std::string("Time: 10s, 10m, 1h or 1d");
    if (!line.empty()) {
        text(canvas, ellipsize(line, 12.0, inner), box.x + box.w * 0.5, y + kStaffAnswerHeight * 0.5 + 3.0,
             style(12.0, kPaper, Align::Centre));
    }
}

// Get the preferred width.
// Time O(1), space O(1).
double PlayerProfilePanel::preferredWidth() {
    return 960.0;
}

// Find the bounds of the player profile panel.
// Time O(1), space O(1).
Rect PlayerProfilePanel::bounds(int viewWidth, int viewHeight) {
    return {0.0, 0.0, std::max(0.0, static_cast<double>(viewWidth)),
            std::max(0.0, static_cast<double>(viewHeight))};
}

// Render the player profile panel.
// Time O(bytes + T), space O(bytes + S).
bool PlayerProfilePanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();
    const PlayerProfileView& view = ctx.net.playerProfileView();
    const bool inPanel = panel.contains(mouse);

    // A different account than the card was showing starts over, on Overview.
    if (view.name != shownName_) {
        scroll_.offset = 0;
        buildsScroll_.offset = 0;
        shownName_ = view.name;
        tab_ = Tab::Overview;
        muted_ = view.muted;
        mutedUntil_ = 0;
        muteField_.blur();
        banArmedUntil_ = 0;
        staffAnswer_.clear();
        staffWaiting_ = false;
    }

    bool keepOpen = true;
    // The card is every menu's panelCard, faded as ONE picture: under a global
    // alpha its two fills would stack, the border paler than the body.
    {
        LayerBox box;
        switch (beginKeptLayer(canvas, cardLayer_, panel, box, 0, cardLayerKey_)) {
            case LayerStart::Paint:
                panelCard(*cardLayer_, panel, kProfileSkin);
                endLayer(canvas, *cardLayer_, box, kCardAlpha);
                break;
            case LayerStart::Keep:
                blitLayer(canvas, *cardLayer_, box, kCardAlpha);
                break;
            case LayerStart::Off:
                break;
        }
    }

    const Rect closeRect = closeButtonRect(panel);
    panelClose(canvas, closeRect, inPanel && closeRect.contains(mouse));
    if (inPanel && closeButtonHit(panel, ctx.window).contains(mouse) && ctx.released()) {
        keepOpen = false;
    }

    if (view.name.empty()) {
        panelTitle(canvas, panel, "Profile");
        return keepOpen;
    }

    // Title, and under it whether the account is on.
    panelTitle(canvas, panel, view.name + "'s Profile");
    {
        std::string line = "offline";
        if (view.online) {
            line = "online now";
        } else if (view.lastSeenAgoMillis > 0.0) {
            line += " - last seen " + agoText(view.lastSeenAgoMillis);
        }
        text(canvas, line, panel.x + panel.w * 0.5, panel.y + kStatusLineY,
             style(13.0, view.online ? kOnline : kSubtle, Align::Centre));
    }

    // --- where the column and the page go ---------------------------------
    // The column stands right at the page's left, the two centred together
    // across the card; the column sits at the middle of the page's height.
    const double sideWidth = panel.w >= kSideBreak ? kSideWide : kSideNarrow;
    const double areaTop = panel.y + kHeaderHeight;
    const double areaHeight = std::max(0.0, panel.h - kHeaderHeight - kPad);
    // The saved-builds column, when the owner shows them and the page can
    // spare the room.
    const bool showBuilds =
        !view.builds.empty() &&
        panel.w - kPad * 4 - sideWidth - kScrollbarLane - kBuildsWide >= kBuildsMinPage;
    const double buildsSpace = showBuilds ? kPad + kBuildsWide : 0.0;
    const double width =
        std::clamp(panel.w - kPad * 3 - sideWidth - kScrollbarLane - buildsSpace, 0.0, kPageMax);
    // Whatever the page leaves over widens the builds, not the gap round them.
    double buildsWide = kBuildsWide;
    if (showBuilds) {
        const double spare = panel.w - kPad * 2 - (sideWidth + kPad + width + kScrollbarLane + buildsSpace);
        buildsWide = std::clamp(kBuildsWide + spare, kBuildsWide, kBuildsMaxWide);
    }
    const double groupWidth =
        sideWidth + kPad + width + kScrollbarLane + (showBuilds ? kPad + buildsWide : 0.0);
    const double groupLeft = panel.x + std::max(kPad, (panel.w - groupWidth) * 0.5);

    // The staff card goes first, so a short window clips the counters, not it.
    // Never on one's own card: nobody mutes or bans themselves.
    const bool staff = (ctx.net.isSkinAdmin() || ctx.net.isChatModerator()) &&
                       view.name != ctx.net.profile().username;
    const double staffSpace = staff ? staffHeight(ctx.net.isSkinAdmin()) + kSectionGap : 0.0;
    const double sideHeight = staffSpace + kBarHeight + kSectionGap + kStatPad * 2 +
                              static_cast<double>(statsOf(view).size()) * (kRowHeight + kRowGap) -
                              kRowGap;
    const Rect side{groupLeft, areaTop + std::max(0.0, (areaHeight - sideHeight) * 0.5), sideWidth,
                    std::min(sideHeight, areaHeight)};

    // --- the column: the level bar over the counters -------------------------
    const Opens showing = tab_ == Tab::Index ? Opens::Index : Opens::Inventory;
    Opens asked = Opens::Nothing;
    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(side.x - 4.0), static_cast<float>(areaTop),
                static_cast<float>(side.w + 8.0), static_cast<float>(areaHeight));
    canvas.clip();
    if (staff) {
        staffControls(ctx, Rect{side.x, side.y, side.w, staffSpace - kSectionGap}, view.name,
                      inPanel && !ctx.window.touchScrolling());
    } else {
        muteField_.blur();
    }
    const double statsTop = side.y + staffSpace;
    levelBar(canvas, Rect{side.x, statsTop, side.w, kBarHeight}, view);
    asked = counters(
        canvas, ctx,
        Rect{side.x, statsTop + kBarHeight + kSectionGap, side.w,
             side.h - staffSpace - kBarHeight - kSectionGap},
        view, showing, inPanel && side.contains(mouse));
    canvas.restore();

    // --- the page --------------------------------------------------------------
    const Rect body{side.right() + kPad, areaTop, width + kScrollbarLane, areaHeight};

    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(body.x), static_cast<float>(body.y), static_cast<float>(body.w),
                static_cast<float>(body.h));
    canvas.clip();

    Page page{canvas, ctx,
              view,   body.x,
              width,  body.y - scroll_.offset,
              body,   inPanel && body.contains(mouse) && !ctx.window.touchScrolling(),
              0.0};
    IndexHover hover;
    if (tab_ == Tab::Overview) {
        loadout(page);
        bag(page);
    } else {
        killIndex(page, hover);
    }
    canvas.restore();

    // A counter that opens a page, clicked: that page, from its top.
    if (asked != Opens::Nothing && asked != showing) {
        tab_ = asked == Opens::Index ? Tab::Index : Tab::Overview;
        scroll_.offset = 0;
    }

    // --- the saved builds, right of the page ---------------------------------
    const Rect builds{body.right() + kPad, areaTop, buildsWide,
                      std::min(areaHeight, savedBuildsHeight(buildsWide, view))};
    const bool overBuilds = showBuilds && builds.contains(mouse);
    if (showBuilds) {
        canvas.save();
        canvas.beginPath();
        canvas.rect(static_cast<float>(builds.x), static_cast<float>(builds.y),
                    static_cast<float>(builds.w), static_cast<float>(builds.h));
        canvas.clip();
        buildsScroll_.viewHeight = builds.h;
        buildsScroll_.contentHeight = savedBuilds(canvas, ctx, builds, buildsScroll_.offset, view);
        canvas.restore();
        if (inPanel && overBuilds) {
            buildsScroll_.offset -= static_cast<double>(ctx.wheel()) * kWheelStep;
        }
        buildsScroll_.offset -= touchScroll(ctx.window, builds, buildsScroll_.maxOffset() > 0);
        buildsScroll_.offset = clamp(buildsScroll_.offset, 0.0, buildsScroll_.maxOffset());
    }

    // The page's height is known once drawn; the scroll it sets shows next frame.
    scroll_.viewHeight = body.h;
    scroll_.contentHeight = page.y;
    if (inPanel && !overBuilds) scroll_.offset -= static_cast<double>(ctx.wheel()) * kWheelStep;
    scroll_.offset -= touchScroll(ctx.window, body, scroll_.maxOffset() > 0);
    scroll_.offset = clamp(scroll_.offset, 0.0, scroll_.maxOffset());
    scrollbar(canvas, body, page.y, scroll_.offset, kProfileSkin.accent, kScrollbarWidth);

    // --- a killed cell: the Mob Gallery's own card ---------------------------
    if (hover.any) {
        static std::unique_ptr<Canvas> cardLayer;
        paintMobCard(canvas, ctx.sprites, ctx.timeSeconds, hover.mob, hover.rarity, hover.rect, body.y,
                     1.0, cardLayer);
    }
    return keepOpen;
}

} // namespace flix
