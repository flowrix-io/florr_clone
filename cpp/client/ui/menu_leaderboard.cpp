// Account rankings.
//
// Ranked over accounts rather than over who happens to be online, so the board
// is a record of progress and not a snapshot of the lobby. The server answers
// on request; the panel asks once when it opens and again only when told to.
//
// An admin's card has a second tab, Polls: the poll history and its results
// (renderPollResults, menu_poll.cpp). Everyone else never sees the tab row,
// and their board is laid out exactly as it was before the tab existed.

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
constexpr double kHeaderHeight = 50.0;   ///< chrome above the scrolling body
/// An admin's Players/Polls tabs, under the header: the row, and the room it
/// takes from the top of the body (the row and a gap under it).
constexpr double kTabWidth = 90.0;
constexpr double kTabHeight = 26.0;
constexpr double kTabGap = 5.0;
constexpr double kTabBand = kTabHeight + 6.0;
constexpr double kRowHeight = 40.0;
constexpr double kColumnHeader = 30.0;
constexpr double kScrollbarWidth = 10.0;
/// ui::scrollbar measures its viewport as the track plus this: the track stops
/// this much short of the bottom of the span the board scrolls through.
constexpr double kTrackBottomInset = 5.0;
/// A thumb drag maps the pointer over the card height less this, which is the
/// two insets the track sits between rather than the track's own length.
constexpr double kThumbTravelInset = 45.0;
/// A wheel notch carries no pixel count of its own here, but the browser panel
/// scrolls by the wheel event's raw delta -- ~100px a notch in Chrome -- so
/// the distance is spelled out to land on the same place.
constexpr double kWheelStep = 100.0;

/// Gold, silver, bronze. The only three rows that get a colour, because a
/// board where every row is coloured has no podium.
std::uint32_t rankColor(int rank) {
    switch (rank) {
        case 1: return 0xFFD700u;
        case 2: return 0xC0C0C0u;
        case 3: return 0xCD7F32u;
        default: return 0xFFFFFFu;
    }
}

/// The board's own number format: tenths of a K, M, B or T (it stopped at M,
/// so a big total read like 28482.0M).
std::string formatXp(double xp) {
    char buffer[32];
    if (xp >= 1e12) std::snprintf(buffer, sizeof buffer, "%.1fT", xp / 1e12);
    else if (xp >= 1e9) std::snprintf(buffer, sizeof buffer, "%.1fB", xp / 1e9);
    else if (xp >= 1e6) std::snprintf(buffer, sizeof buffer, "%.1fM", xp / 1e6);
    else if (xp >= 1e3) std::snprintf(buffer, sizeof buffer, "%.1fK", xp / 1e3);
    else std::snprintf(buffer, sizeof buffer, "%.0f", xp);
    return buffer;
}

/// Trimmed by character count, not by pixel width, as the browser's board
/// trimmed it: twenty characters fit, and a longer name keeps seventeen.
std::string displayName(const std::string& name) {
    return name.size() > 20 ? name.substr(0, 17) + "..." : name;
}

/// Where a scrollbar drag started. This belongs on LeaderboardPanel beside the
/// scroller, but menus.h is not this file's to change; there is exactly one
/// panel instance, so one copy here is that state under another name.
struct BarDrag {
    bool active = false;
    double anchorY = 0;
    double anchorScroll = 0;
};

BarDrag& barDrag() {
    static BarDrag drag;
    return drag;
}

} // namespace

double LeaderboardPanel::preferredWidth() { return 500.0; }

void LeaderboardPanel::reset() {
    scroll_ = {};
    requested_ = false;
    barDrag() = {};
}

bool LeaderboardPanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();

    // Asked for on the way in rather than every frame: the server walks its
    // whole account table to answer, and the board does not move that fast.
    if (!requested_) {
        requested_ = true;
        ctx.net.requestLeaderboard(ctx.settings.showAdminsOnLeaderboard);
    }

    const std::vector<LeaderboardRow>& rows = ctx.net.leaderboard();
    const bool pending = ctx.net.leaderboardPending();

    // The tab row is an admin's alone, as the poll history is: the server
    // answers anybody else's request for it with a refusal.
    const bool admin = ctx.net.isSkinAdmin();
    if (!admin) showPolls_ = false;
    const double tabBand = admin ? kTabBand : 0.0;
    const Rect boardTab{panel.x + 15.0, panel.y + kHeaderHeight, kTabWidth, kTabHeight};
    const Rect pollsTab{boardTab.right() + kTabGap, boardTab.y, kTabWidth, kTabHeight};

    const Rect closeRect = closeButtonRect(panel);
    const Rect refreshRect{panel.right() - 140.0, panel.y + 10.0, 80.0, 30.0};
    // Inside the card's border on three sides, so neither the rows nor the
    // track ever paint over the frame.
    const double top = kHeaderHeight + tabBand;
    const Rect view{panel.x + kMenuBorder, panel.y + top, panel.w - kMenuBorder * 2,
                    std::max(0.0, panel.h - top - kMenuBorder)};
    const Rect bar{view.right() - kScrollbarWidth, view.y, kScrollbarWidth, view.h};

    // An empty board still reserves a row's worth of height, which is what
    // keeps its one line of prose from being the only thing that can scroll.
    scroll_.contentHeight = rows.empty() && !pending
                                ? kRowHeight
                                : kColumnHeader + static_cast<double>(rows.size()) * kRowHeight;
    // Clamped against the viewport ui::scrollbar measures, not against the
    // clipped view, so the thumb lands on the end of its track exactly when
    // the board does; at the end of a long board that last 5px of content
    // sits under the card's border.
    scroll_.viewHeight = view.h + kTrackBottomInset;
    const bool scrollable = !showPolls_ && scroll_.contentHeight > scroll_.viewHeight;

    // The reference SUBTRACTS the wheel delta from its scroll offset, so a
    // wheel-down there walks the board back toward rank 1 rather than on to
    // rank 50 -- the other way round from the other panels, and kept.
    // The poll history scrolls itself; the board must not move under it.
    if (!showPolls_ && panel.contains(mouse)) scroll_.offset += ctx.wheel() * kWheelStep;
    // A finger is not inverted: the board follows it. Everything but the
    // track, which a finger drags the other way.
    scroll_.offset -=
        touchScroll(ctx.window, Rect{view.x, view.y, bar.x - view.x, view.h}, scrollable);

    // The player row under the pointer, if any: the body below the column
    // header, left of the track.
    int pointedRow = -1;
    if (!showPolls_ && !rows.empty() && view.contains(mouse) && mouse.x < bar.x) {
        const double along = mouse.y - view.y + scroll_.offset - kColumnHeader;
        if (along >= 0.0) {
            const int index = static_cast<int>(along / kRowHeight);
            if (index < static_cast<int>(rows.size())) pointedRow = index;
        }
    }

    // Press, not release: the browser panel acts on mousedown, and a press
    // that reaches the track is one the two buttons did not take.
    BarDrag& drag = barDrag();
    bool closing = false;
    if (ctx.pressed()) {
        if (closeButtonHit(panel, ctx.window).contains(mouse)) {
            closing = true;
        } else if (admin && boardTab.contains(mouse)) {
            showPolls_ = false;
        } else if (admin && pollsTab.contains(mouse)) {
            showPolls_ = true;
            drag.active = false;
        } else if (showPolls_) {
            // The history's own buttons act on release, through ctx.clicked.
        } else if (refreshRect.contains(mouse)) {
            ctx.net.requestLeaderboard(ctx.settings.showAdminsOnLeaderboard);
        } else if (scrollable && bar.contains(mouse)) {
            drag.active = true;
            drag.anchorY = mouse.y;
            drag.anchorScroll = scroll_.offset;
        }
    }
    // A click on a player opens their profile, as /profile does: the server
    // answers a private one with a chat line and no card.
    if (pointedRow >= 0 && !drag.active &&
        ctx.clicked(Rect{view.x, view.y, bar.x - view.x, view.h})) {
        ctx.net.sendChat("/profile " + rows[static_cast<std::size_t>(pointedRow)].name);
    }
    if (!ctx.window.mouseDown(MouseButton::Left)) drag.active = false;
    if (drag.active) {
        // Anywhere in the track column starts the drag and the content follows
        // the pointer from there; the thumb is never snapped under the cursor.
        const double ratio = (mouse.y - drag.anchorY) / (panel.h - kThumbTravelInset - tabBand);
        scroll_.offset = drag.anchorScroll + ratio * scroll_.maxOffset();
    }
    scroll_.offset = clamp(scroll_.offset, 0.0, scroll_.maxOffset());

    if (closing) return false;

    panelCard(canvas, panel, kLeaderboardSkin);

    panelHeading(canvas, panel, "Leaderboard");
    panelClose(canvas, closeRect, closeRect.contains(mouse));

    if (admin) {
        const auto tab = [&](Rect r, const char* label, bool active) {
            ButtonStyle style;
            style.fill = active ? 0x8C5E0Eu : kLeaderboardSkin.border;
            style.textSize = 13.0;
            button(canvas, r, label, !active && r.contains(mouse), false, style);
        };
        tab(boardTab, "Players", !showPolls_);
        tab(pollsTab, "Polls", showPolls_);
    }
    if (showPolls_) {
        renderPollResults(ctx, Rect{panel.x, panel.y + top, panel.w,
                                    std::max(0.0, panel.h - top - kMenuBorder)});
        return true;
    }

    // The count of every account the server holds, beside the title. It comes
    // with the board rather than being derived from it: the board is the top
    // 50 and this is the whole table. The active-today half only ever arrives
    // for an admin, which is how the browser's payload omits the field.
    if (ctx.net.totalAccounts() > 0) {
        TextStyle stats;
        stats.size = 13.0;
        stats.baseline = Baseline::Top;
        stats.strokeWidth = 0.0;
        std::string line = std::to_string(ctx.net.totalAccounts()) + " accounts";
        if (ctx.net.dailyActiveUsers() > 0) {
            // U+00B7, a middle dot, not a hyphen.
            line += " · " + std::to_string(ctx.net.dailyActiveUsers()) + " active today";
        }
        textAtAlpha(canvas, line, panel.x + 160.0, panel.y + 25.0, stats, 0.7);
    }

    pillButton(canvas, refreshRect, "Refresh", kLeaderboardSkin.border);

    canvas.save();
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(view.x), static_cast<float>(view.y),
                     static_cast<float>(view.w), static_cast<float>(view.h), 8.0f);
    canvas.clip();

    double y = view.y - scroll_.offset;

    if (rows.empty()) {
        TextStyle empty;
        empty.size = 14.0;
        empty.align = Align::Centre;
        empty.baseline = Baseline::Top;
        empty.strokeWidth = 0.0;
        textAtAlpha(canvas, pending ? "Loading..." : "No accounts found",
                    panel.x + panel.w * 0.5, y + 20.0, empty, 0.7);
    } else {
        // The rank sits centred in a small bubble, so 1 to 50 line up.
        const double rankX = panel.x + 32.0;
        constexpr double kRankBubble = 13.0;   ///< radius
        constexpr double kLevelBubbleW = 46.0;
        constexpr double kLevelBubbleH = 22.0;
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
            // Alternating bands. Both are white at low alpha rather than one
            // being the panel colour, so the stripe survives any panel hue.
            // The row under the pointer is a shade brighter: it can be
            // clicked. Your own row is brighter again.
            double band = (i % 2 == 0) ? 0.15 : 0.08;
            if (static_cast<int>(i) == pointedRow) band += 0.1;
            if (mine) band += 0.12;
            setFill(canvas, kPaper, band);
            canvas.fillRect(static_cast<float>(row.x), static_cast<float>(row.y),
                            static_cast<float>(row.w), static_cast<float>(row.h));

            const int rank = static_cast<int>(i) + 1;
            const double middle = row.y + kRowHeight * 0.5;

            // The bubbles are the frame's brown; a podium rank's is ringed in
            // its medal colour.
            setFill(canvas, kLeaderboardSkin.border, 0.6);
            canvas.beginPath();
            canvas.arc(static_cast<float>(rankX), static_cast<float>(middle),
                       static_cast<float>(kRankBubble), 0.0f, static_cast<float>(2.0 * kPi));
            canvas.fill();
            if (rank <= 3) {
                setStroke(canvas, rankColor(rank));
                canvas.setLineWidth(2.0f);
                canvas.stroke();
            }
            TextStyle cell;
            cell.size = rank >= 10 ? 14.0 : 16.0;
            cell.fill = rankColor(rank);
            cell.align = Align::Centre;
            text(canvas, std::to_string(rank), rankX, middle, cell);

            cell.align = Align::Left;
            cell.size = 15.0;
            text(canvas, displayName(rows[i].name), nameX, middle, cell);

            // The level travels with the row; the panel does not re-derive it
            // from XP with a curve that could drift from the server's.
            const double levelW = std::max(kLevelBubbleW,
                                           textWidth(canvas, std::to_string(rows[i].level), 15.0) + 18.0);
            setFill(canvas, kLeaderboardSkin.border, 0.6);
            canvas.beginPath();
            canvas.roundRect(static_cast<float>(levelX - levelW * 0.5),
                             static_cast<float>(middle - kLevelBubbleH * 0.5),
                             static_cast<float>(levelW), static_cast<float>(kLevelBubbleH),
                             static_cast<float>(kLevelBubbleH * 0.5));
            canvas.fill();
            cell.fill = kPaper;
            cell.align = Align::Centre;
            text(canvas, std::to_string(rows[i].level), levelX, middle, cell);

            // The XP's bubble is as wide as its number, plus a margin, and
            // grows with it; its right edge stays put.
            const std::string xp = formatXp(rows[i].totalXp);
            cell.align = Align::Right;
            cell.size = 14.0;
            const double xpW = textWidth(canvas, xp, cell.size) + 18.0;
            setFill(canvas, kLeaderboardSkin.border, 0.6);
            canvas.beginPath();
            canvas.roundRect(static_cast<float>(xpX + 9.0 - xpW),
                             static_cast<float>(middle - kLevelBubbleH * 0.5),
                             static_cast<float>(xpW), static_cast<float>(kLevelBubbleH),
                             static_cast<float>(kLevelBubbleH * 0.5));
            canvas.fill();
            textAtAlpha(canvas, xp, xpX, middle, cell, 0.9);
        }
    }
    canvas.restore();

    if (scrollable) {
        scrollbar(canvas, view, scroll_.contentHeight, scroll_.offset, kLeaderboardSkin.accent,
                  kScrollbarWidth);
    }
    return true;
}

} // namespace flix
