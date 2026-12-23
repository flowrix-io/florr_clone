#include "client/ui/store_window.h"

#include <algorithm>
#include <cmath>

#include "client/ui/menus.h"
#include "client/ui/text.h"

namespace flix::ui::store {

namespace {
constexpr double kDialogBuyWidth = 80.0;
constexpr std::uint32_t kRefundWarning = 0xFF3333u;
constexpr double kStageRate = 0.0894;
constexpr double kGrowRate = 0.0550;
constexpr double kScrimMax = 100.0;
} // namespace

TextStyle windowText(double size, Align align, std::uint32_t fill) {
    TextStyle style = panelLabel(size, align, Baseline::Middle);
    style.fill = fill;
    return style;
}

/// florr's text box is the run plus 2 * int(2 * size * 0.12) -- the outline's
/// reach either side, in whole pixels -- which every content-sized widget on
/// the window measures with.
/// Get the text pad.
/// Time O(1), space O(1).
double textPad(double size) {
    return 2.0 * std::floor(2.0 * size * kTextStrokeRatio);
}

Rect drawHeader(Canvas& canvas, Rect panel, const char* title, Vec2 mouse, Vec2 press, bool held) {
    drawFlorrPanel(canvas, panel, kWindowFill);
    text(canvas, title, panel.x + panel.w * 0.5, panel.y + kStripTop * 0.5, windowText(kMenuTitleSize));
    const Rect close{panel.right() - 39.0, panel.y + 14.3, kCloseSide, kCloseSide};
    const bool hot = close.contains(mouse);
    drawFlorrClose(canvas, close, hot, hot && held && close.contains(press));
    setFill(canvas, kWindowRim);
    canvas.fillRect(static_cast<float>(panel.x), static_cast<float>(panel.y + kStripTop),
                    static_cast<float>(panel.w), static_cast<float>(kStripHeight));
    return close;
}

Rect drawBalance(Canvas& canvas, Rect panel, const std::string& balance, const char* line1,
                 const char* line2) {
    constexpr double kInset = 5.0;
    constexpr double kIcon = 20.0;
    constexpr double kSize = 20.0;
    constexpr double kLine = 14.0 * kLineHeight;
    const double middle = panel.bottom() - 3.0 - kLine;
    const double width = 2.0 * kInset + kIcon + measure(balance, kSize) + textPad(kSize);
    const Rect plate{panel.right() - kWindowPad - width, middle - 19.0, width, 38.0};
    fillQuadRound(canvas, plate, kPlateRadius, kWindowRim);
    text(canvas, balance, plate.x + kInset + kIcon + textPad(kSize) * 0.5, middle,
         windowText(kSize, Align::Left));
    text(canvas, line1, plate.x - 10.0, middle - kLine * 0.5, windowText(14.0, Align::Right));
    text(canvas, line2, plate.x - 10.0, middle + kLine * 0.5, windowText(14.0, Align::Right));
    return {plate.x + kInset, middle - kIcon * 0.5, kIcon, kIcon};
}

/// Greedy word wrap for a dialog's message. A single word wider than the limit
/// keeps its own line and overflows, rather than being broken mid-word.
/// Wrap the message.
/// Time O(bytes^2), space O(bytes) (amortized).
std::vector<std::string> wrapMessage(const std::string& body, double size, double maxWidth) {
    std::vector<std::string> lines;
    std::string line;
    std::size_t at = 0;
    while (at <= body.size()) {
        const std::size_t space = body.find(' ', at);
        const std::string word =
            body.substr(at, space == std::string::npos ? std::string::npos : space - at);
        if (!word.empty()) {
            const std::string candidate = line.empty() ? word : line + " " + word;
            if (!line.empty() && measure(candidate, size) > maxWidth) {
                lines.push_back(line);
                line = word;
            } else {
                line = candidate;
            }
        }
        if (space == std::string::npos) break;
        at = space + 1;
    }
    if (!line.empty()) lines.push_back(line);
    return lines;
}

bool Dialog::advance(bool open, double dt) {
    const double ms = dt * 1000.0;
    // Ease the displayed value toward its target.
    // Callback time O(1), space O(1).
    const auto ease = [ms](double& x, double target, double rate) {
        x += (target - x) * (1.0 - std::exp(-rate * ms));
    };
    ease(scrim, open ? 1.0 : 0.0, kSlotCardOpenRate);
    if (open) {
        ease(stage, 1.0, kStageRate);
        if (stage > 0.9999) ease(grow, 1.0, kGrowRate);
    } else {
        ease(grow, 0.0, kGrowRate);
        if (grow < 1e-4) ease(stage, 0.0, kStageRate);
    }
    if (!open && scrim < 1e-3 && grow < 1e-4 && stage < 1e-4) {
        scrim = stage = grow = 0.0;
        return false;
    }
    return true;
}

void Dialog::dim(Canvas& canvas, Rect panel) const {
    const double alpha = std::floor(kScrimMax * clamp(scrim, 0.0, 1.0)) / 255.0;
    if (alpha <= 0) return;
    setFill(canvas, kInk, alpha);
    canvas.fillRect(static_cast<float>(panel.x), static_cast<float>(panel.y),
                    static_cast<float>(panel.w), static_cast<float>(panel.h));
}

Rect Dialog::drawMessage(Canvas& canvas, Rect panel, const std::vector<std::string>& lines,
                         Vec2 mouse, Vec2 press, bool held, const DrawAction& action) const {
    const bool confirming = static_cast<bool>(action);
    const std::string title = confirming ? "Confirm" : "Error";
    Rect confirmRect{};
    Rect cancelRect{};
    const char* cancelLabel = confirming ? "Cancel" : "OK";
    const double cancelWidth =
        measure(cancelLabel, kDialogCancelSize) + textPad(kDialogCancelSize) + kDialogCancelExtra;
    const double buttonsWidth =
        confirming ? kDialogBuyWidth + kDialogButtonGap + cancelWidth : cancelWidth;

    // As wide as its widest line or its buttons, 20 in either side; as
    // tall as its column with 20 between the pieces.
    double widest = std::max(measure(title, kDialogTitleSize), buttonsWidth);
    for (const std::string& line : lines)
        widest = std::max(widest, measure(line, kDialogLineSize));
    const double titleRow = kDialogTitleSize * kLineHeight;
    const double lineRow = kDialogLineSize * kLineHeight;
    const double linesHeight = static_cast<double>(lines.size()) * lineRow;
    const double boxW = widest + 2.0 * kDialogPad;
    const double boxH = kDialogPad + titleRow + kDialogGap + linesHeight + kDialogGap +
                        (confirming ? kTile + kDialogGap : 0.0) + kDialogButtonHeight + kDialogPad;
    const Vec2 centre{panel.x + panel.w * 0.5, panel.y + panel.h * 0.5};
    const Rect box{centre.x - boxW * 0.5, centre.y - boxH * 0.5, boxW, boxH};

    double y = box.y + kDialogPad;
    const double buttonsY = box.bottom() - kDialogPad - kDialogButtonHeight;
    double bx = centre.x - buttonsWidth * 0.5;
    if (confirming) {
        confirmRect = {bx, buttonsY, kDialogBuyWidth, kDialogButtonHeight};
        bx += kDialogBuyWidth + kDialogButtonGap;
    }
    cancelRect = {bx, buttonsY, cancelWidth, kDialogButtonHeight};

    const double scale = clamp(grow, 0.0, 1.0);
    if (scale > 1e-4) {
        canvas.save();
        canvas.translate(static_cast<float>(centre.x), static_cast<float>(centre.y));
        canvas.scale(static_cast<float>(scale), static_cast<float>(scale));
        canvas.translate(static_cast<float>(-centre.x), static_cast<float>(-centre.y));

        drawFlorrPanel(canvas, box, kWindowFill);
        text(canvas, title, centre.x, y + titleRow * 0.5, windowText(kDialogTitleSize));
        y += titleRow + kDialogGap;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            // The confirm's second line is florr's danger colour.
            const std::uint32_t ink = confirming && i == 1 ? kRefundWarning : kPaper;
            text(canvas, lines[i], centre.x, y + lineRow * 0.5,
                 windowText(kDialogLineSize, Align::Centre, ink));
            y += lineRow;
        }
        y += kDialogGap;

        if (action) action({centre.x - kTile * 0.5, y, kTile, kTile}, confirmRect);

        const bool hot = cancelRect.contains(mouse);
        drawFlorrButton(canvas, cancelRect, kDialogGrey, kButtonBorder, kButtonRadius, hot,
                        hot && held && cancelRect.contains(press));
        text(canvas, cancelLabel, cancelRect.x + cancelRect.w * 0.5,
             cancelRect.y + cancelRect.h * 0.5, windowText(kDialogCancelSize));
        canvas.restore();
    }
    return cancelRect;
}

} // namespace flix::ui::store
