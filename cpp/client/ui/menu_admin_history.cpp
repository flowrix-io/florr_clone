// The admin log menu, opened by `/admin history`.
//
// A page of the server's admin log (server/admin_log.h) at a time, newest
// first: when, who and at what standing, and the command as the echo showed
// it. The filter goes to the server, which matches it against the admin, the
// admin who lent a console, and the command, case ignored. Pages travel on
// the AdminTools channel, kind "admin_history".

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cmath>
#include <ctime>
#include <string>
#include <vector>

#include "client/ui/draw.h"
#include "client/ui/menu_style.h"
#include "client/ui/menu_theme.h"
#include "client/ui/menus.h"
#include "client/ui/text.h"
#include "client/ui/text_input.h"
#include "client/ui/touch_scroll.h"

namespace flix {

using namespace ui;

namespace {

constexpr double kPad = 18.0;
constexpr double kControlHeight = 32.0;
constexpr double kButtonWidth = 96.0;
constexpr double kHeaderSize = 12.0;
constexpr double kCommandSize = 13.0;
constexpr double kHeaderLine = 18.0;
constexpr double kCommandLine = 17.0;
constexpr double kRowPad = 7.0;
constexpr double kWheelStep = 45.0;
/// How long an unanswered request holds the page buttons.
constexpr double kPendingSeconds = 3.0;

/// "2026-12-20 14:03:09 UTC". UTC, as the database editor shows its dates:
/// admins sit in many time zones, and one log should read the same to all.
/// Get the UTC time.
/// Time O(bytes), space O(bytes).
std::string utcTime(double millis) {
    const std::time_t seconds = static_cast<std::time_t>(std::floor(millis / 1000.0));
    std::tm utc{};
    if (gmtime_r(&seconds, &utc) == nullptr) return "?";
    char buffer[32];
    std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S UTC", &utc);
    return buffer;
}

/// "boss | tier 1", "aide | tier 3, lent by boss", "root | owner".
/// Get the standing.
/// Time O(log fields + bytes), space O(bytes).
std::string standing(const Json& row) {
    const int tier = row["tier"].asInt();
    std::string text = row["user"].asString() + "  |  " +
                       (tier == 0 ? std::string("owner") : "tier " + std::to_string(tier));
    const std::string lender = row["lentBy"].asString();
    if (!lender.empty()) text += ", lent by " + lender;
    return text;
}

/// `value` broken into lines no wider than `width`, at a space where one
/// falls in the line and mid-word where none does. Never splits a UTF-8
/// sequence.
/// Wrap the text to fit the available width.
/// Time O(items * bytes), space O(bytes + items) (amortized).
std::vector<std::string> wrap(const std::string& value, double width, double size) {
    std::vector<std::string> lines;
    std::string line;
    std::size_t lastSpace = std::string::npos;
    for (std::size_t i = 0; i < value.size();) {
        std::size_t count = 1;
        while (i + count < value.size() &&
               (static_cast<unsigned char>(value[i + count]) & 0xC0) == 0x80) {
            ++count;
        }
        const std::string glyph = value.substr(i, count);
        i += count;
        if (!line.empty() && measure(line + glyph, size) > width) {
            if (lastSpace != std::string::npos && lastSpace > 0) {
                lines.push_back(line.substr(0, lastSpace));
                line = line.substr(lastSpace + 1);
            } else {
                lines.push_back(line);
                line.clear();
            }
            lastSpace = std::string::npos;
        }
        if (glyph == " ") lastSpace = line.size();
        line += glyph;
    }
    if (!line.empty() || lines.empty()) lines.push_back(line);
    return lines;
}

} // namespace

// Reset the admin history panel.
// Time O(1), space O(1).
void AdminHistoryPanel::reset() {
    scroll_ = ui::Scroller{};
    filter_.clear();
    filterState_ = ui::TextFieldState{};
    offset_ = 0;
    pending_ = false;
    pendingAt_ = 0;
    seenRevision_ = -1;
    seeded_ = false;
}

// Find the bounds of the admin history panel.
// Time O(1), space O(1).
Rect AdminHistoryPanel::bounds(int w, int h) {
    const double width = std::max(320.0, std::min(780.0, double(w) - 24.0));
    const double height = std::max(300.0, std::min(600.0, double(h) - 16.0));
    return {(w - width) / 2.0, (h - height) / 2.0, width, height};
}

// Render the admin history panel.
// Time O(n^2 + T), space O(bytes + items + S) (amortized).
bool AdminHistoryPanel::render(MenuContext& ctx) {
    if (!ctx.net.isSkinAdmin()) return false;
    Canvas& canvas = ctx.canvas;
    const PanelSkin& skin = kAdminHistorySkin;
    const Rect p = ctx.bounds;
    const Json& reply = ctx.net.adminTools("admin_history");

    // A new answer: the page it is, from the top. The one that opened the
    // menu also carries the filter `/admin history <filter>` gave.
    const double revision = reply["revision"].asDouble(-1);
    if (revision != seenRevision_) {
        seenRevision_ = revision;
        pending_ = false;
        scroll_.offset = 0;
        if (reply["ok"].asBool()) offset_ = reply["offset"].asInt();
        if (!seeded_) {
            seeded_ = true;
            filter_ = reply["filter"].asString();
        }
    }
    if (pending_ && ctx.timeSeconds - pendingAt_ > kPendingSeconds) pending_ = false;
    // Request a page of admin history.
    // Callback time O(log fields + bytes + T), space O(bytes + S) (including requestAdminTools()).
    const auto request = [&](int offset) {
        Json q = Json::object();
        q["kind"] = "admin_history";
        q["action"] = "page";
        q["offset"] = std::max(0, offset);
        q["filter"] = filter_;
        ctx.net.requestAdminTools(q);
        pending_ = true;
        pendingAt_ = ctx.timeSeconds;
    };

    const int total = reply["total"].asInt();
    const int pageSize = std::max(1, reply["pageSize"].asInt(50));
    const int stored = reply["stored"].asInt();
    const std::string& shownFilter = reply["filter"].asString();

    panelCard(canvas, p, skin);
    std::string subtitle =
        std::to_string(stored) + (stored == 1 ? " command" : " commands") + " logged, newest first";
    if (!shownFilter.empty()) {
        subtitle =
            std::to_string(total) + " of " + std::to_string(stored) + " match \"" + shownFilter + "\"";
    }
    panelTitle(canvas, p, "Admin Log", ellipsize(subtitle, kMenuSubtitleSize, p.w - 120.0));

    const Rect close = closeButtonRect(p);
    panelClose(canvas, close, ctx.over(closeButtonHit(p, ctx.window)));
    if (ctx.clicked(closeButtonHit(p, ctx.window))) return false;

    // -- the filter ---------------------------------------------------------

    const double controlsY = p.y + 84.0;
    const Rect clearRect{p.right() - kPad - kButtonWidth, controlsY, kButtonWidth, kControlHeight};
    const Rect searchRect{clearRect.x - 8.0 - kButtonWidth, controlsY, kButtonWidth, kControlHeight};
    const Rect field{p.x + kPad, controlsY, searchRect.x - 10.0 - (p.x + kPad), kControlHeight};
    inputField(canvas, field, filter_, "Filter by admin or command", filterState_.focused,
               ctx.timeSeconds, &filterState_);
    if (!ctx.pointerBlocked) {
        trackTextMouse(ctx.window, filterState_, field, inputFieldRun(field, filter_, filterState_),
                       filter_, ctx.timeSeconds);
    }
    bool search = false;
    if (filterState_.focused) {
        ctx.wantsText = true;
        TextEditOptions options;
        options.maxBytes = 64;
        options.asciiOnly = false;
        editText(ctx.window, filter_, filterState_, ctx.timeSeconds, options);
        if (ctx.window.keyPressed(Key::Enter)) search = true;
    }

    ButtonStyle searchStyle;
    searchStyle.fill = pending_ ? skin.border : kContinue;
    searchStyle.textSize = 14.0;
    button(canvas, searchRect, "Search", !pending_ && ctx.over(searchRect), false, searchStyle);
    if (!pending_ && ctx.clicked(searchRect)) search = true;

    const bool canClear = !filter_.empty() || !shownFilter.empty();
    ButtonStyle clearStyle;
    clearStyle.fill = canClear && !pending_ ? skin.border : kControlMid;
    clearStyle.textSize = 14.0;
    button(canvas, clearRect, "Clear", canClear && !pending_ && ctx.over(clearRect), false, clearStyle);
    if (canClear && !pending_ && ctx.clicked(clearRect)) {
        filter_.clear();
        filterState_ = ui::TextFieldState{};
        search = true;
    }
    if (search && !pending_) request(0);

    // -- the list -----------------------------------------------------------

    const double footerY = p.bottom() - kPad - kControlHeight;
    const Rect box{p.x + kPad, controlsY + kControlHeight + 12.0, p.w - 2.0 * kPad,
                   footerY - 12.0 - (controlsY + kControlHeight + 12.0)};
    fillRound(canvas, box, kMenuRadius, skin.border);
    const Rect view{box.x + 10.0, box.y + 6.0, box.w - 28.0, box.h - 12.0};
    const Rect track{box.right() - 14.0, box.y + 8.0, 10.0, box.h - 16.0};

    const Json& rows = reply["rows"];
    struct Laid {
        std::string time, who;
        std::vector<std::string> command;
        double height;
    };
    std::vector<Laid> laid;
    double contentHeight = 0;
    if (rows.isArray()) {
        for (const Json& row : rows.items()) {
            Laid entry;
            entry.time = utcTime(row["at"].asDouble());
            entry.who = standing(row);
            entry.command = wrap(row["command"].asString(), view.w - 8.0, kCommandSize);
            entry.height = kRowPad * 2.0 + kHeaderLine + entry.command.size() * kCommandLine;
            contentHeight += entry.height;
            laid.push_back(std::move(entry));
        }
    }

    scroll_.contentHeight = contentHeight;
    scroll_.viewHeight = view.h;
    if (ctx.wheel() != 0.0f && box.contains(ctx.mouse())) scroll_.offset -= ctx.wheel() * kWheelStep;
    scroll_.offset -= touchScroll(ctx.window, view, scroll_.maxOffset() > 0);
    scroll_.offset = clamp(scroll_.offset, 0.0, scroll_.maxOffset());

    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(view.x), static_cast<float>(view.y), static_cast<float>(view.w),
                static_cast<float>(view.h));
    canvas.clip();
    const std::uint32_t rule = borderOf(skin.border);
    double y = view.y - scroll_.offset;
    for (std::size_t i = 0; i < laid.size(); ++i) {
        const Laid& entry = laid[i];
        if (y + entry.height >= view.y && y <= view.bottom()) {
            if (i > 0) {
                setFill(canvas, rule);
                canvas.fillRect(static_cast<float>(view.x), static_cast<float>(y),
                                static_cast<float>(view.w), 2.0f);
            }
            const double top = y + kRowPad;
            TextStyle when = labelStyle(kHeaderSize, 0xFFE2B0u);
            text(canvas, entry.time, view.x + 4.0, top + kHeaderLine * 0.5, when);
            TextStyle who = labelStyle(kHeaderSize, kPaper);
            who.align = Align::Right;
            const double timeWidth = measure(entry.time, kHeaderSize) + 24.0;
            text(canvas, ellipsize(entry.who, kHeaderSize, view.w - 8.0 - timeWidth),
                 view.right() - 4.0, top + kHeaderLine * 0.5, who);
            const TextStyle said = labelStyle(kCommandSize, kPaper);
            for (std::size_t line = 0; line < entry.command.size(); ++line) {
                text(canvas, entry.command[line], view.x + 4.0,
                     top + kHeaderLine + kCommandLine * (line + 0.5), said);
            }
        }
        y += entry.height;
    }
    canvas.restore();
    scrollbar(canvas, track, contentHeight, scroll_.offset, rule);

    if (laid.empty()) {
        TextStyle empty = labelStyle(14.0, kPaper);
        empty.align = Align::Centre;
        const std::string message = pending_ || !reply["revision"].isNumber() ? "Loading..."
                                    : !reply["ok"].asBool(true) ? reply["message"].asString()
                                    : !shownFilter.empty() ? "No admin command matches that filter."
                                                           : "No admin commands have been logged yet.";
        text(canvas, message, box.x + box.w * 0.5, box.y + box.h * 0.5, empty);
    }

    // -- the pages ----------------------------------------------------------

    const Rect older{p.right() - kPad - kButtonWidth, footerY, kButtonWidth, kControlHeight};
    const Rect newer{older.x - 8.0 - kButtonWidth, footerY, kButtonWidth, kControlHeight};
    const bool hasNewer = offset_ > 0;
    const bool hasOlder = offset_ + pageSize < total;
    // Get the page button.
    // Callback time O(bytes + pixels), space O(bytes + pixels).
    const auto pageButton = [&](Rect r, const char* label, bool enabled) {
        ButtonStyle style;
        style.fill = enabled && !pending_ ? skin.border : kControlMid;
        style.textSize = 14.0;
        const bool live = enabled && !pending_;
        button(canvas, r, label, live && ctx.over(r), false, style);
        return live && ctx.clicked(r);
    };
    if (pageButton(newer, "Newer", hasNewer)) request(offset_ - pageSize);
    if (pageButton(older, "Older", hasOlder)) request(offset_ + pageSize);

    std::string status = total == 0 ? std::string("Nothing to show")
                                    : std::to_string(offset_ + 1) + "-" +
                                          std::to_string(std::min(total, offset_ + pageSize)) + " of " +
                                          std::to_string(total);
    if (reply["revision"].isNumber() && !reply["saved"].asBool(true)) {
        status += "  |  Not saved: the server cannot write its log file";
    }
    text(canvas, ellipsize(status, 13.0, newer.x - 12.0 - (p.x + kPad)), p.x + kPad,
         footerY + kControlHeight * 0.5, labelStyle(13.0, kPaper));
    return true;
}

} // namespace flix
