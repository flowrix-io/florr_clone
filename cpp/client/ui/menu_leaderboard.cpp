// The Leaderboard card shows lifetime XP, this week's Apex kills and damage,
// and poll history for admins. Each ranking is requested on its first visit
// per open and refreshed independently.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <algorithm>
#include <cstdio>
#include <string>

#include "client/ui/menu_theme.h"
#include "client/ui/menus.h"
#include "client/ui/poll_ui.h"
#include "client/ui/text.h"

namespace flix {

using namespace flix::ui;

namespace {

/// The card is a fixed 500x500 pinned under the top icon row, and every metric
/// here is measured off it rather than off the window.
constexpr double kHeaderHeight = 50.0; ///< chrome above the scrolling body
constexpr double kTabWidth = 90.0;
constexpr double kTabHeight = 26.0;
constexpr double kTabGap = 9.0;
constexpr double kTabBand = kTabHeight + 6.0;
constexpr double kRefreshInset = 140.0;
/// Ten whole rows fit below the tabs and column labels.
constexpr double kRowHeight = 38.0;
constexpr double kColumnHeader = 31.0;
constexpr double kScrollbarWidth = 10.0;
/// ui::scrollbar measures its viewport as the track plus this: the track stops
/// this much short of the bottom of the span the board scrolls through.
constexpr double kTrackBottomInset = 5.0;
/// A wheel notch carries no pixel count of its own here, but the browser panel
/// scrolls by the wheel event's raw delta -- ~100px a notch in Chrome -- so
/// the distance is spelled out to land on the same place.
constexpr double kWheelStep = 100.0;

/// Gold, silver, bronze. The only three rows that get a colour, because a
/// board where every row is coloured has no podium.
/// Rank the color.
/// Time O(1), space O(1).
std::uint32_t rankColor(int rank) {
    if (rank <= 3) {
        return kRarityColors[10 - rank];
    }
    return 0xFFFFFFu;
}

/// The board's own number format: tenths of a K, M, B or T (it stopped at M,
/// so a big total read like 28482.0M).
/// Format the XP.
/// Time O(bytes), space O(bytes).
std::string formatXp(double xp) {
    char buffer[32];
    if (xp >= 1e12)
        std::snprintf(buffer, sizeof buffer, "%.1fT", xp / 1e12);
    else if (xp >= 1e9)
        std::snprintf(buffer, sizeof buffer, "%.1fB", xp / 1e9);
    else if (xp >= 1e6)
        std::snprintf(buffer, sizeof buffer, "%.1fM", xp / 1e6);
    else if (xp >= 1e3)
        std::snprintf(buffer, sizeof buffer, "%.1fK", xp / 1e3);
    else
        std::snprintf(buffer, sizeof buffer, "%.0f", xp);
    return buffer;
}

/// Trimmed by character count, not by pixel width, as the browser's board
/// trimmed it: twenty characters fit, and a longer name keeps seventeen.
/// Get the display name.
/// Time O(bytes), space O(bytes).
std::string displayName(const std::string& name) {
    return name.size() > 20 ? name.substr(0, 17) + "..." : name;
}

} // namespace

// Get the preferred width.
// Time O(1), space O(1).
double LeaderboardPanel::preferredWidth() {
    return 500.0;
}

// Reset the leaderboard panel.
// Time O(1), space O(1).
void LeaderboardPanel::reset() {
    tab_ = Tab::Players;
    playersRequested_ = false;
    weeklyRequested_ = false;
    scroll_ = {};
    barDrag_ = {};
}

// Render the leaderboard panel.
// Time O(rows * bytes * bytes + T), space O(bytes + S).
bool LeaderboardPanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();
    const Rect closeRect = closeButtonRect(panel);
    const Rect refreshRect{panel.right() - kRefreshInset, closeRect.y, 80.0, closeRect.h};
    const Rect playersTab{panel.x + kMenuPadding, panel.y + kHeaderHeight, kTabWidth, kTabHeight};
    const Rect weeklyTab{playersTab.right() + kTabGap, playersTab.y, kTabWidth, kTabHeight};
    const Rect pollsTab{weeklyTab.right() + kTabGap, playersTab.y, kTabWidth, kTabHeight};
    const double top = playersTab.y + kTabBand;
    const Rect body{panel.x, top, panel.w, panel.bottom() - top - kMenuBorder};

    const bool admin = ctx.net.isSkinAdmin();
    if (!admin && tab_ == Tab::Polls) tab_ = Tab::Players;
    if (ctx.pressed()) {
        if (closeButtonHit(panel, ctx.window).contains(mouse)) return false;
        if (playersTab.contains(mouse)) tab_ = Tab::Players;
        if (weeklyTab.contains(mouse)) tab_ = Tab::Weekly;
        if (admin && pollsTab.contains(mouse)) tab_ = Tab::Polls;
        if (tab_ != Tab::Players) barDrag_.active = false;
    }

    panelCard(canvas, panel, kLeaderboardSkin);
    panelHeading(canvas, panel, "Leaderboard");
    panelClose(canvas, closeRect, closeRect.contains(mouse));
    const auto tab = [&](Rect r, const char* label, Tab id) {
        ButtonStyle style;
        style.fill = tab_ == id ? kAccent : kContinue;
        style.textSize = 13.0;
        style.outlineWidth = 3.0;
        button(canvas, r, label, tab_ != id && r.contains(mouse), false, style);
    };
    tab(playersTab, "Players", Tab::Players);
    tab(weeklyTab, "Weekly", Tab::Weekly);
    if (admin) tab(pollsTab, "Polls", Tab::Polls);

    // A reply can land after the player has already switched to another tab.
    const WeeklyBoardState& board = ctx.net.weeklyBoard();
    if (board.serial != weeklySerial_) {
        weeklySerial_ = board.serial;
        weeklyResetAt_ = ctx.timeSeconds + board.resetInMillis / 1000.0;
    }
    if (tab_ == Tab::Polls) {
        renderPollResults(ctx, body);
        return true;
    }

    pillButton(canvas, refreshRect, "Refresh", kLeaderboardSkin.border);
    const bool refresh = ctx.pressed() && refreshRect.contains(mouse);
    if (tab_ == Tab::Weekly) {
        const double left = (weeklyResetAt_ - ctx.timeSeconds) * 1000.0;
        const bool resetDue = board.received && left <= 0.0 && !ctx.net.weeklyBoardPending();
        if (!weeklyRequested_ || refresh || resetDue) {
            weeklyRequested_ = true;
            ctx.net.requestWeeklyBoard(ctx.settings.showAdminsOnLeaderboard);
        }
        renderWeekly(ctx, body, left);
    } else {
        if (!playersRequested_ || refresh) {
            playersRequested_ = true;
            ctx.net.requestLeaderboard(ctx.settings.showAdminsOnLeaderboard);
        }
        renderPlayers(ctx, body);
    }
    return true;
}

// Render the scrolling lifetime XP rankings.
// Time O(rows * bytes + T), space O(bytes + S).
void LeaderboardPanel::renderPlayers(MenuContext& ctx, Rect body) {
    Canvas& canvas = ctx.canvas;
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();
    const std::vector<LeaderboardRow>& rows = ctx.net.leaderboard();
    const bool pending = ctx.net.leaderboardPending();
    const Rect view{body.x + kMenuBorder, body.y, body.w - kMenuBorder * 2, body.h};
    const Rect bar{view.right() - kScrollbarWidth, view.y, kScrollbarWidth, view.h - kTrackBottomInset};

    // An empty board still reserves a row's worth of height, which is what
    // keeps its one line of prose from being the only thing that can scroll.
    scroll_.contentHeight = rows.empty() && !pending
                                ? kRowHeight
                                : kColumnHeader + static_cast<double>(rows.size()) * kRowHeight;
    scroll_.viewHeight = view.h;
    const bool scrollable = scroll_.contentHeight > scroll_.viewHeight;

    // The reference SUBTRACTS the wheel delta from its scroll offset, so a
    // wheel-down there walks the board back toward rank 1 rather than on to
    // rank 50 -- the other way round from the other panels, and kept.
    if (panel.contains(mouse)) scroll_.offset += ctx.wheel() * kWheelStep;
    // A finger is not inverted: the board follows it. Everything but the
    // track, which a finger drags the other way.
    const Rect rowsView{view.x, view.y, bar.x - view.x, view.h};
    scroll_.offset -= touchScroll(ctx.window, rowsView, scrollable);

    // The player row under the pointer, if any: the body below the column
    // header, left of the track.
    int pointedRow = -1;
    if (!rows.empty() && rowsView.contains(mouse)) {
        const double along = mouse.y - view.y + scroll_.offset - kColumnHeader;
        if (along >= 0.0) {
            const int index = static_cast<int>(along / kRowHeight);
            if (index < static_cast<int>(rows.size())) pointedRow = index;
        }
    }

    if (ctx.pressed() && scrollable && bar.contains(mouse)) {
        barDrag_.active = true;
        barDrag_.anchorY = mouse.y;
        barDrag_.anchorScroll = scroll_.offset;
    }
    // A click on a player opens their profile, as /profile does: the server
    // answers a private one with a chat line and no card.
    if (pointedRow >= 0 && !barDrag_.active && ctx.clicked(rowsView)) {
        ctx.net.sendChat("/profile " + rows[static_cast<std::size_t>(pointedRow)].name);
    }
    if (!ctx.window.mouseDown(MouseButton::Left)) barDrag_.active = false;
    if (barDrag_.active) {
        // Anywhere in the track column starts the drag and the content follows
        // the pointer from there; the thumb is never snapped under the cursor.
        const double delta = (mouse.y - barDrag_.anchorY) * scroll_.contentHeight / bar.h;
        scroll_.offset = barDrag_.anchorScroll + delta;
    }
    scroll_.offset = clamp(scroll_.offset, 0.0, scroll_.maxOffset());

    // The count of every account the server holds, beside the title. It comes
    // with the board rather than being derived from it: the board is the top
    // 50 and this is the whole table. The active-today half only ever arrives
    // for an admin, which is how the browser's payload omits the field.
    if (ctx.net.totalAccounts() > 0) {
        TextStyle stats;
        stats.size = 13.0;
        stats.strokeWidth = 0.0;
        std::string line = std::to_string(ctx.net.totalAccounts()) + " total players";
        if (ctx.net.dailyActiveUsers() > 0) {
            // U+00B7, a middle dot, not a hyphen.
            line += " · " + std::to_string(ctx.net.dailyActiveUsers()) + " active today";
        }
        const double statsX = panel.x + 160.0;
        const double space = panel.right() - kRefreshInset - 8.0 - statsX;
        const double width = measure(line, stats.size);
        if (width > space) stats.size *= space / width;
        textAtAlpha(canvas, line, statsX, panel.y + 30.0, stats, 0.7);
    }

    canvas.save();
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(view.x), static_cast<float>(view.y), static_cast<float>(view.w),
                     static_cast<float>(view.h), 8.0f);
    canvas.clip();

    double y = view.y - scroll_.offset;

    if (rows.empty()) {
        TextStyle empty;
        empty.size = 14.0;
        empty.align = Align::Centre;
        empty.baseline = Baseline::Top;
        empty.strokeWidth = 0.0;
        textAtAlpha(canvas, pending ? "Loading..." : "Nothing here", panel.x + panel.w * 0.5, y + 20.0,
                    empty, 0.7);
    } else {
        const double rankX = panel.x + 32.0;
        const double nameX = panel.x + 60.0;
        const double levelX = panel.right() - 160.0;
        const double xpX = panel.right() - 30.0;
        const std::string& self = ctx.net.profile().username;

        TextStyle header;
        header.size = 14.0;
        header.baseline = Baseline::Top;
        header.strokeWidth = 0.0;
        textAtAlpha(canvas, "Player", nameX, y + 8.0, header, 0.8);
        header.align = Align::Centre;
        textAtAlpha(canvas, "Level", levelX, y + 8.0, header, 0.8);
        textAtAlpha(canvas, "#", rankX, y + 8.0, header, 0.8);
        header.align = Align::Right;
        textAtAlpha(canvas, "XP", xpX, y + 8.0, header, 0.8);
        // A rule under the column names, in the frame's own colour.
        setFill(canvas, kLeaderboardSkin.border, 0.8);
        canvas.fillRect(static_cast<float>(panel.x + 10.0), static_cast<float>(y + kColumnHeader - 4.0),
                        static_cast<float>(panel.w - 20.0), 2.0f);
        y += kColumnHeader;

        for (std::size_t i = 0; i < rows.size(); ++i) {
            const Rect row{panel.x + 10.0, y, panel.w - 20.0, kRowHeight};
            y += kRowHeight;
            if (row.bottom() < view.y || row.y > view.bottom()) continue;

            const bool mine = !self.empty() && rows[i].name == self;
            const int rank = static_cast<int>(i) + 1;
            // Alternating bands. Both are white at low alpha rather than one
            // being the panel colour, so the stripe survives any panel hue.
            // The row under the pointer is a shade brighter: it can be
            // clicked. Your own row is brighter again.
            double band = (i % 2 == 0) ? 0.15 : 0.08;
            if (static_cast<int>(i) == pointedRow) band += 0.1;
            if (rank <= 3 || mine) band = 1.0;
            const uint32_t bandColor = rank <= 3 ? rankColor(rank) : (mine ? kStatGeneric : kPaper);
            setFill(canvas, bandColor, band);
            canvas.fillRect(static_cast<float>(row.x), static_cast<float>(row.y),
                            static_cast<float>(row.w), static_cast<float>(row.h));

            const double middle = row.y + kRowHeight * 0.5;
            TextStyle cell;
            cell.size = rank >= 10 ? 14.0 : 16.0;
            cell.fill = rankColor(rank);
            cell.align = Align::Centre;
            text(canvas, std::to_string(rank), rankX, middle, cell);

            cell.align = Align::Left;
            cell.size = 15.0;
            text(canvas, displayName(rows[i].name), nameX, middle, cell);

            cell.fill = kPaper;
            cell.align = Align::Centre;
            text(canvas, std::to_string(rows[i].level), levelX, middle, cell);

            const std::string xp = formatXp(rows[i].totalXp);
            cell.align = Align::Right;
            cell.size = 14.0;
            text(canvas, xp, xpX, middle, cell);
        }
    }
    canvas.restore();

    if (scrollable) {
        scrollbar(canvas, bar, scroll_.contentHeight, scroll_.offset, kLeaderboardSkin.accent,
                  kScrollbarWidth);
    }
}

// ---------------------------------------------------------------------------
// Weekly board
// ---------------------------------------------------------------------------

namespace {

constexpr double kWeeklyListTop = 28.0; ///< room for the reset countdown
constexpr double kWeeklyColumnHeader = 28.0;
constexpr double kWeeklyRowHeight = 34.0;
constexpr double kWeeklyColumnGap = 12.0;

/// "2d 5h 13m", "5h 13m", "13m": what is left of the week.
/// Format the countdown.
/// Time O(bytes), space O(bytes).
std::string weeklyCountdown(double millis) {
    const long long minutes = static_cast<long long>(std::max(0.0, millis) / 60000.0);
    const long long days = minutes / (60 * 24);
    const long long hours = (minutes / 60) % 24;
    const long long mins = minutes % 60;
    char buffer[48];
    if (days > 0)
        std::snprintf(buffer, sizeof buffer, "%lldd %lldh %lldm", days, hours, mins);
    else if (hours > 0)
        std::snprintf(buffer, sizeof buffer, "%lldh %lldm", hours, mins);
    else
        std::snprintf(buffer, sizeof buffer, "%lldm", std::max(1LL, mins));
    return buffer;
}

} // namespace

// Render the weekly top ten in each category.
// Time O(rows * bytes * bytes + T), space O(bytes + S).
void LeaderboardPanel::renderWeekly(MenuContext& ctx, Rect body, double millisLeft) {
    Canvas& canvas = ctx.canvas;
    const Vec2 mouse = ctx.mouse();
    const WeeklyBoardState& board = ctx.net.weeklyBoard();

    {
        TextStyle line;
        line.size = 13.0;
        line.align = Align::Centre;
        line.baseline = Baseline::Top;
        line.strokeWidth = 0.0;
        const std::string caption =
            !board.received   ? "Loading..."
            : millisLeft <= 0 ? "Resetting..."
                              : "Resets in " + weeklyCountdown(millisLeft) + " (Friday 12 AM Central)";
        textAtAlpha(canvas, caption, body.x + body.w * 0.5, body.y + 6.0, line, 0.8);
    }

    const std::string& self = ctx.net.profile().username;
    const double columnWidth = (body.w - 2 * kMenuPadding - kWeeklyColumnGap) * 0.5;
    std::string clickedName;

    // One list: its heading, a rule, and up to ten rows.
    // Callback time O(rows * bytes * bytes + T), space O(bytes + S).
    const auto column = [&](double x, const char* heading, const char* empty,
                            const std::vector<WeeklyBoardState::Row>& rows, bool asDamage) {
        double y = body.y + kWeeklyListTop;
        TextStyle head;
        head.size = 15.0;
        head.align = Align::Centre;
        head.baseline = Baseline::Top;
        text(canvas, heading, x + columnWidth * 0.5, y + 4.0, head);
        setFill(canvas, kLeaderboardSkin.border, 0.8);
        canvas.fillRect(static_cast<float>(x), static_cast<float>(y + kWeeklyColumnHeader - 3.0),
                        static_cast<float>(columnWidth), 2.0f);
        y += kWeeklyColumnHeader;

        if (rows.empty() && board.received) {
            TextStyle none;
            none.size = 13.0;
            none.align = Align::Centre;
            none.baseline = Baseline::Top;
            none.strokeWidth = 0.0;
            textAtAlpha(canvas, empty, x + columnWidth * 0.5, y + 14.0, none, 0.7);
            return;
        }
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const Rect row{x, y, columnWidth, kWeeklyRowHeight};
            y += kWeeklyRowHeight;
            const int rank = static_cast<int>(i) + 1;
            const bool mine = !self.empty() && rows[i].name == self;
            const bool pointed = row.contains(mouse);
            // Gold, silver, bronze, and your own row, as on the all-time board.
            double band = (i % 2 == 0) ? 0.15 : 0.08;
            if (pointed) band += 0.1;
            if (rank <= 3 || mine) band = 1.0;
            setFill(canvas, rank <= 3 ? rankColor(rank) : (mine ? kStatGeneric : kPaper), band);
            canvas.fillRect(static_cast<float>(row.x), static_cast<float>(row.y),
                            static_cast<float>(row.w), static_cast<float>(row.h));

            const double middle = row.y + kWeeklyRowHeight * 0.5;
            TextStyle cell;
            cell.size = 14.0;
            cell.fill = rankColor(rank);
            cell.align = Align::Centre;
            text(canvas, std::to_string(rank), row.x + 16.0, middle, cell);
            const std::string value =
                asDamage ? formatXp(rows[i].value)
                         : std::to_string(static_cast<long long>(rows[i].value + 0.5));
            const double nameX = row.x + 34.0;
            const double valueX = row.right() - 8.0;
            constexpr double kValueSize = 13.0;
            const double nameWidth = valueX - measure(value, kValueSize) - 8.0 - nameX;
            cell.align = Align::Left;
            text(canvas, ellipsize(rows[i].name, cell.size, nameWidth), nameX, middle, cell);
            cell.fill = kPaper;
            cell.align = Align::Right;
            cell.size = kValueSize;
            text(canvas, value, valueX, middle, cell);

            // A click on a player opens their profile, as on the all-time board.
            if (pointed && ctx.clicked(row)) clickedName = rows[i].name;
        }
    };
    const double firstX = body.x + kMenuPadding;
    column(firstX, "Most Apex Kills", "No Apex kills yet this week", board.apexKills, false);
    column(firstX + columnWidth + kWeeklyColumnGap, "Most Damage", "No damage yet this week",
           board.damage, true);
    if (!clickedName.empty()) ctx.net.sendChat("/profile " + clickedName);
}

} // namespace flix
