// Achievements, as florr draws its own window.
//
// The look is florr's Achievements window, measured off the client itself
// (the screen builds it behind the guard at 0x1022ead68 and draws it with
// 0x1008fedd0): a red window seated at (10, 65), 526 wide and at most 600
// tall, its title and close button, a total-progress bar, then a scrolling
// list of cards grouped by rarity under a divider that names the rarity, and
// one centred checkbox row at the foot. Each card is its rarity's colour,
// with the name over a description and a button down the right; a finished
// one sits under a half-black veil with "Done" across it.
//
// What is ON the cards is this game's own: the tasks in
// shared/game/achievements.h, Common to Apex, each paying a name style
// (shared/game/name_styles.h) once claimed. So where florr has "Track" a
// finished card here has "Claim", every unfinished card carries a progress bar
// in florr's bar style, and a claimed card, dimmed, has "Wear" -- or "Worn",
// which takes the style off again. Every card's name is drawn in the style it
// pays, so the list is its own preview.
//
// The panel owns no progress of its own. It asks the server on opening and
// every few seconds while it stays open (NetClient::requestAchievements), and
// draws whatever the last answer said, so it can never claim to be further
// along than the server agrees.
//
// Rows are listed by rarity, Common up to Apex, then by difficulty within a
// rarity, then in the table's order (achievementDisplayOrder). Sorted here
// rather than by keeping the table sorted: the table is append-only (its order
// is the wire's), so a new row lands in its rarity's place without moving any
// other.

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "client/ui/menu_style.h"
#include "client/ui/menu_theme.h"
#include "client/ui/menus.h"
#include "client/ui/name_style.h"
#include "client/ui/text.h"
#include "client/ui/touch_scroll.h"
#include "shared/game/achievements.h"
#include "shared/game/name_styles.h"

namespace flix {

using namespace flix::ui;

namespace {

// --- the window (florr's, at the client's own numbers) ----------------------

constexpr double kWindowWidth = 526.0;
constexpr double kWindowMaxHeight = 600.0;
constexpr double kSeatX = 10.0;
constexpr double kSeatY = 65.0;
constexpr double kLineHeight = 1.4;

constexpr double kTitleSize = 24.0;
constexpr double kTitleMiddle = 10.0 + kTitleSize * kLineHeight * 0.5;
constexpr double kCloseSide = 25.0;
constexpr double kCloseFromRight = 39.0;
constexpr double kCloseTop = 14.3;

/// The total: a 19.6-thick round-ended bar in the rim's shade, filled to the
/// fraction done by a stroke 0.8 as thick in the window's own colour.
constexpr double kTotalLeft = 23.0;
constexpr double kTotalTop = 66.6;
constexpr double kTotalWidth = 480.0;
constexpr double kTotalThick = 19.6;
constexpr double kTotalSize = 14.0;

/// The list: 500 wide from 13 in, from 20 under the total to 58 above the
/// window's foot, where the checkbox row sits.
constexpr double kViewLeft = 13.0;
constexpr double kViewTop = kTotalTop + kTotalThick + 20.0;
constexpr double kViewWidth = 500.0;
constexpr double kFootHeight = 58.0;
constexpr double kContentWidth = 484.0;
constexpr double kScrollbarWidth = 8.0;
constexpr double kWheelStep = 60.0;

/// A rarity's divider: its name at 14 in the rarity's colour, centred, with a
/// 5-thick round-capped rule of the rim's shade either side, 13 clear of it.
constexpr double kDividerHeight = 25.0;
constexpr double kDividerInset = 12.5;
constexpr double kDividerStroke = 5.0;
constexpr double kDividerClear = 13.0;
constexpr double kDividerSize = 14.0;

/// A card: 5 in on every side of its slot, radius 10, and its content 5 in
/// from that. The name at 20 heads it, the description at 16 wraps at 374,
/// and the button column -- 10 clear, then an 80 x 24 button -- runs down
/// the right.
constexpr double kCardMargin = 5.0;
constexpr double kCardPad = 5.0;
constexpr double kCardRadius = 10.0;
constexpr double kNameSize = 20.0;
constexpr double kDescSize = 16.0;
constexpr double kDescTop = kNameSize * kLineHeight;
constexpr double kDescLine = kDescSize * kLineHeight;
constexpr double kTextWidth = 374.0;
constexpr double kButtonLeft = kTextWidth + 10.0;
constexpr double kButtonWidth = 80.0;
constexpr double kButtonHeight = 24.0;
constexpr double kButtonBorder = 4.0;
constexpr double kButtonRadius = 4.0;
constexpr double kButtonSize = 14.0;
constexpr double kDoneVeil = 0.5;

/// This game's additions to the card, in the same idiom: what it pays at 14
/// under the button, and a progress bar in the total's style under the
/// description.
constexpr double kRewardSize = 14.0;
constexpr double kBarGap = 4.0;
constexpr double kBarThick = 16.0;
constexpr double kBarBlock = kBarGap + kBarThick + 2.0;
constexpr double kBarSize = 12.0;

/// The foot: florr's checkbox (a 25 box in a 35 cell, its label at 16 after
/// it), here beside a Claim all button, the pair centred on the window.
constexpr double kFootMiddle = 30.5;
constexpr double kCheckCell = 35.0;
constexpr double kCheckBox = 25.0;
constexpr double kCheckBorder = 4.0;
constexpr double kCheckMark = 20.0;
constexpr double kCheckSize = 16.0;
constexpr double kClaimAllWidth = 100.0;
constexpr double kClaimAllHeight = 28.0;
constexpr double kFootGap = 30.0;
/// florr's go-ahead green, and its unusable grey.
constexpr std::uint32_t kClaimFace = 0x72D862u;
constexpr std::uint32_t kIdleFace = 0x777777u;

/// How often an open panel asks the server again.
constexpr double kRefreshSeconds = 3.0;
/// How long a clicked Claim, Wear or Worn stays greyed waiting for the
/// answer, so a double click does not send two.
constexpr double kClaimPendingSeconds = 2.0;

/// 1234567 -> "1,234,567". Progress figures are whole numbers.
std::string withCommas(double value) {
    const long long n = static_cast<long long>(std::floor(std::max(0.0, value)));
    std::string digits = std::to_string(n);
    std::string out;
    const int len = static_cast<int>(digits.size());
    for (int i = 0; i < len; ++i) {
        if (i > 0 && (len - i) % 3 == 0) out += ',';
        out += digits[static_cast<std::size_t>(i)];
    }
    return out;
}

/// florr's text: white under a black outline 0.12 of its size, round-joined.
TextStyle florrText(double size, Align align = Align::Left, std::uint32_t fill = kPaper) {
    TextStyle style;
    style.size = size;
    style.fill = fill;
    style.align = align;
    style.baseline = Baseline::Middle;
    style.roundJoin = true;
    return style;
}

/// florr's text box is the run plus 2 * int(2 * size * 0.12) -- the outline's
/// reach either side, in whole pixels.
double textBox(const std::string& s, double size) {
    return measure(s, size) + 2.0 * std::floor(2.0 * size * kTextStrokeRatio);
}

/// Greedy word wrap (florr's breaks at spaces too). A word wider than the
/// limit keeps a line of its own rather than being split.
std::vector<std::string> wrapWords(const std::string& body, double size, double maxWidth) {
    std::vector<std::string> lines;
    std::string line;
    std::size_t at = 0;
    while (at <= body.size()) {
        const std::size_t space = body.find(' ', at);
        const std::string word =
            body.substr(at, space == std::string::npos ? std::string::npos : space - at);
        if (!word.empty()) {
            const std::string candidate = line.empty() ? word : line + " " + word;
            if (!line.empty() && textBox(candidate, size) > maxWidth) {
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

/// A round-ended bar from `x` to `x + w` about `y`: the track `thick` in
/// `track`, filled to `fraction` by a stroke 0.8 as thick in `fill` -- florr's
/// progress bar. At zero the fill is still a dot, as florr's is.
void florrBar(Canvas& canvas, double x, double y, double w, double thick, double fraction,
              std::uint32_t track, std::uint32_t fill) {
    const double r = thick * 0.5;
    canvas.save();
    canvas.setLineCap("round");
    setStroke(canvas, track);
    canvas.setLineWidth(static_cast<float>(thick));
    canvas.beginPath();
    canvas.moveTo(static_cast<float>(x + r), static_cast<float>(y));
    canvas.lineTo(static_cast<float>(x + w - r), static_cast<float>(y));
    canvas.stroke();
    setStroke(canvas, fill);
    canvas.setLineWidth(static_cast<float>(thick * 0.8));
    canvas.beginPath();
    canvas.moveTo(static_cast<float>(x + r), static_cast<float>(y));
    canvas.lineTo(static_cast<float>(x + r + (w - thick) * std::clamp(fraction, 0.0, 1.0)),
                  static_cast<float>(y));
    canvas.stroke();
    canvas.restore();
}

enum class RowState { Claimable, InProgress, Claimed };

RowState rowState(const AchievementDef& def, const AchievementState& state) {
    if (state.claimed) return RowState::Claimed;
    return state.progress >= def.target ? RowState::Claimable : RowState::InProgress;
}

/// One thing in the list, at its place in the scrolled content: a rarity's
/// divider, or a card.
struct Item {
    bool divider = false;
    Rarity rarity = Rarity::Common;
    int index = -1;
    RowState state = RowState::InProgress;
    std::vector<std::string> lines;
    double top = 0;
    double height = 0;
};

/// When each row's Claim was last clicked. One panel instance, so one copy;
/// kept here rather than in menus.h to keep that header free of the table.
std::vector<double>& claimClickedAt() {
    static std::vector<double> at(static_cast<std::size_t>(kAchievementCount), -1e9);
    return at;
}

} // namespace

double AchievementsPanel::preferredWidth() { return kWindowWidth; }

Rect AchievementsPanel::bounds(int, int viewHeight) {
    // florr's seat for it: (10, 65), and as tall as the view below that
    // allows, up to 600.
    return {kSeatX, kSeatY, kWindowWidth,
            std::max(kViewTop + kFootHeight + 60.0,
                     std::min(kWindowMaxHeight, static_cast<double>(viewHeight) - kSeatY))};
}

void AchievementsPanel::reset() {
    scroll_ = {};
    requestedAt_ = -1.0;
    std::fill(claimClickedAt().begin(), claimClickedAt().end(), -1e9);
    wearAsked_ = -1;
    wearAskedAt_ = -1e9;
}

bool AchievementsPanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();
    const PanelSkin& skin = kAchievementsSkin;
    const double now = ctx.timeSeconds;

    if (requestedAt_ < 0 || now - requestedAt_ >= kRefreshSeconds) {
        requestedAt_ = now;
        ctx.net.requestAchievements();
    }

    const std::vector<AchievementState>& states = ctx.net.achievements();
    const bool known = states.size() == static_cast<std::size_t>(kAchievementCount);
    const auto stateOf = [&](int i) { return rowState(kAchievements[i], states[static_cast<std::size_t>(i)]); };

    // The row whose style is worn, or -1 for the plain name; and whether a
    // Wear or Worn click is still waiting for the server to agree.
    int worn = -1;
    if (known) {
        for (int i = 0; i < kAchievementCount; ++i) {
            if (states[static_cast<std::size_t>(i)].styleWorn) worn = i;
        }
    }
    const bool wearWaiting = now - wearAskedAt_ < kClaimPendingSeconds && worn != wearAsked_;

    // --- what is listed, where ----------------------------------------------
    int claimedTotal = 0;
    int claimableTotal = 0;
    std::vector<Item> items;
    double contentHeight = 0;
    if (known) {
        for (int i = 0; i < kAchievementCount; ++i) {
            const RowState s = stateOf(i);
            if (s == RowState::Claimed) ++claimedTotal;
            if (s == RowState::Claimable) ++claimableTotal;
        }
        bool any = false;
        Rarity current = Rarity::Common;
        for (const int i : achievementDisplayOrder()) {
            const AchievementDef& def = kAchievements[i];
            const RowState s = stateOf(i);
            if (hideClaimed_ && s == RowState::Claimed) continue;
            if (!any || def.rarity != current) {
                Item divider;
                divider.divider = true;
                divider.rarity = def.rarity;
                divider.top = contentHeight;
                divider.height = kDividerHeight;
                contentHeight += divider.height;
                items.push_back(std::move(divider));
                current = def.rarity;
                any = true;
            }
            Item card;
            card.index = i;
            card.rarity = def.rarity;
            card.state = s;
            card.lines = wrapWords(def.description, kDescSize, kTextWidth);
            if (card.lines.empty()) card.lines.emplace_back();
            const double inner = kDescTop + static_cast<double>(card.lines.size()) * kDescLine +
                                 (s == RowState::Claimed ? 0.0 : kBarBlock);
            card.top = contentHeight;
            card.height = inner + 2.0 * (kCardMargin + kCardPad);
            contentHeight += card.height;
            items.push_back(std::move(card));
        }
    }

    // --- layout --------------------------------------------------------------
    const Rect closeRect{panel.right() - kCloseFromRight, panel.y + kCloseTop, kCloseSide, kCloseSide};
    const Rect view{panel.x + kViewLeft, panel.y + kViewTop, kViewWidth,
                    std::max(0.0, panel.h - kViewTop - kFootHeight)};
    scroll_.contentHeight = contentHeight;
    scroll_.viewHeight = view.h;
    const bool scrollable = scroll_.contentHeight > scroll_.viewHeight;
    if (view.contains(mouse)) scroll_.offset -= ctx.wheel() * kWheelStep;
    scroll_.offset -= touchScroll(ctx.window, view, scrollable);
    scroll_.offset = clamp(scroll_.offset, 0.0, scroll_.maxOffset());

    const auto cardRect = [&](const Item& item) {
        return Rect{view.x + kCardMargin, view.y + item.top + kCardMargin - scroll_.offset,
                    kContentWidth - 2.0 * kCardMargin, item.height - 2.0 * kCardMargin};
    };
    const auto claimRect = [&](const Rect& card) {
        return Rect{card.x + kCardPad + kButtonLeft, card.y + kCardPad, kButtonWidth, kButtonHeight};
    };
    const auto pending = [&](int index) {
        return now - claimClickedAt()[static_cast<std::size_t>(index)] < kClaimPendingSeconds;
    };
    const auto claim = [&](int index) {
        ctx.net.claimAchievement(index);
        claimClickedAt()[static_cast<std::size_t>(index)] = now;
    };
    // Wear a claimed row's style, or take it off if it is the one worn.
    const auto wear = [&](int index) {
        wearAsked_ = index == worn ? -1 : index;
        wearAskedAt_ = now;
        ctx.net.setNameStyle(wearAsked_);
    };

    // The foot: the checkbox and its label, then Claim all, centred together.
    const std::string hideLabel = "Hide claimed";
    const double checkWidth = kCheckCell + textBox(hideLabel, kCheckSize);
    const double footWidth = checkWidth + kFootGap + kClaimAllWidth;
    const double footLeft = panel.x + (panel.w - footWidth) * 0.5;
    const double footMiddle = panel.bottom() - kFootMiddle;
    const Rect checkRow{footLeft, footMiddle - kCheckCell * 0.5, checkWidth, kCheckCell};
    const Rect checkBox{footLeft + (kCheckCell - kCheckBox) * 0.5, footMiddle - kCheckBox * 0.5, kCheckBox,
                        kCheckBox};
    const Rect claimAll{footLeft + checkWidth + kFootGap, footMiddle - kClaimAllHeight * 0.5, kClaimAllWidth,
                        kClaimAllHeight};
    const bool canClaimAll = claimableTotal > 0;

    // --- input ---------------------------------------------------------------
    if (ctx.pressed() && closeRect.contains(mouse)) return false;
    if (ctx.released()) {
        if (checkRow.contains(mouse)) {
            hideClaimed_ = !hideClaimed_;
            scroll_.offset = 0;
        }
        if (canClaimAll && claimAll.contains(mouse)) {
            for (int i = 0; i < kAchievementCount; ++i) {
                if (stateOf(i) == RowState::Claimable && !pending(i)) claim(i);
            }
        }
        if (view.contains(mouse)) {
            for (const Item& item : items) {
                if (item.divider || !claimRect(cardRect(item)).contains(mouse)) continue;
                if (item.state == RowState::Claimable && !pending(item.index)) claim(item.index);
                if (item.state == RowState::Claimed && !wearWaiting) wear(item.index);
            }
        }
    }

    // --- the window ----------------------------------------------------------
    drawFlorrPanel(canvas, panel, skin.fill);
    text(canvas, "Achievements", panel.x + panel.w * 0.5, panel.y + kTitleMiddle,
         florrText(kTitleSize, Align::Centre));
    const bool closeHover = closeRect.contains(mouse);
    drawFlorrClose(canvas, closeRect, closeHover, closeHover && ctx.window.mouseDown(MouseButton::Left));

    {
        const double y = panel.y + kTotalTop + kTotalThick * 0.5;
        const double fraction =
            kAchievementCount > 0 ? static_cast<double>(claimedTotal) / kAchievementCount : 0.0;
        florrBar(canvas, panel.x + kTotalLeft, y, kTotalWidth, kTotalThick, fraction, skin.border, skin.fill);
        text(canvas,
             known ? std::to_string(claimedTotal) + "/" + std::to_string(kAchievementCount) + " completed"
                   : std::string("Loading..."),
             panel.x + kTotalLeft + kTotalWidth * 0.5, y, florrText(kTotalSize, Align::Centre));
    }

    // --- the list ------------------------------------------------------------
    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(view.x), static_cast<float>(view.y), static_cast<float>(view.w),
                static_cast<float>(view.h));
    canvas.clip();

    if (known && items.empty()) {
        text(canvas, "Every achievement here is claimed.", view.x + kContentWidth * 0.5, view.y + 30.0,
             florrText(kDescSize, Align::Centre));
    }

    for (const Item& item : items) {
        const double top = view.y + item.top - scroll_.offset;
        if (top + item.height < view.y || top > view.bottom()) continue;
        const std::uint32_t tier = rarityColor(item.rarity);

        if (item.divider) {
            const std::string label = rarityLabel(item.rarity);
            const double centre = view.x + kContentWidth * 0.5;
            const double y = top + kDividerInset;
            const double half = textBox(label, kDividerSize) * 0.5 + kDividerClear;
            canvas.save();
            setStroke(canvas, skin.border);
            canvas.setLineWidth(static_cast<float>(kDividerStroke));
            canvas.setLineCap("round");
            canvas.beginPath();
            canvas.moveTo(static_cast<float>(view.x + kDividerInset), static_cast<float>(y));
            canvas.lineTo(static_cast<float>(centre - half), static_cast<float>(y));
            canvas.moveTo(static_cast<float>(centre + half), static_cast<float>(y));
            canvas.lineTo(static_cast<float>(view.x + kContentWidth - kDividerInset), static_cast<float>(y));
            canvas.stroke();
            canvas.restore();
            text(canvas, label, centre, y, florrText(kDividerSize, Align::Centre, tier));
            continue;
        }

        const AchievementDef& def = kAchievements[item.index];
        const AchievementState& state = states[static_cast<std::size_t>(item.index)];
        const Rect card = cardRect(item);
        const double left = card.x + kCardPad;
        const double inTop = card.y + kCardPad;
        fillQuadRound(canvas, card, kCardRadius, tier);
        if (item.state == RowState::Claimed) {
            // florr's finished card is half black. Under the text here rather
            // than over it, so the name -- the style's preview -- and the
            // Wear button stay bright.
            canvas.save();
            canvas.setGlobalAlpha(canvas.globalAlpha() * static_cast<float>(kDoneVeil));
            fillQuadRound(canvas, card, kCardRadius, kInk);
            canvas.restore();
        }

        // The name alone, as florr's cards have it, in the style the card
        // pays. The difficulty is not shown: it only sets how showy that is.
        styledName(canvas, def.name, left, inTop + kDescTop * 0.5, florrText(kNameSize),
                   &kNameStyles[item.index], now);

        for (std::size_t n = 0; n < item.lines.size(); ++n) {
            text(canvas, item.lines[n], left, inTop + kDescTop + kDescLine * (static_cast<double>(n) + 0.5),
                 florrText(kDescSize));
        }

        // The button column: Claim once the task is done; once claimed, Wear
        // the style it paid, or Worn for the one on the nameplate now.
        const Rect button = claimRect(card);
        if (item.state != RowState::InProgress) {
            const bool claimed = item.state == RowState::Claimed;
            const bool isWorn = claimed && item.index == worn;
            const bool waiting = claimed ? wearWaiting : pending(item.index);
            const bool hover = !waiting && button.contains(mouse) && view.contains(mouse);
            const std::uint32_t face = waiting ? kIdleFace : (isWorn ? kClaimFace : tier);
            drawFlorrButton(canvas, button, face, kButtonBorder, kButtonRadius, hover,
                            hover && ctx.window.mouseDown(MouseButton::Left));
            const char* label = waiting ? "..." : (!claimed ? "Claim" : (isWorn ? "Worn" : "Wear"));
            text(canvas, label, button.x + button.w * 0.5, button.y + button.h * 0.5,
                 florrText(kButtonSize, Align::Centre));
        }
        {
            // What the card pays, under the button.
            const double y = button.bottom() + kRewardSize * kLineHeight * 0.5 + 2.0;
            text(canvas, "Name style", button.x + button.w * 0.5, y, florrText(kRewardSize, Align::Centre));
        }

        // Progress, in the total's style: the card's shade for the track and
        // its own colour for the fill.
        if (item.state != RowState::Claimed) {
            const double y = inTop + kDescTop + static_cast<double>(item.lines.size()) * kDescLine + kBarGap +
                             kBarThick * 0.5;
            const double fraction = def.target > 0 ? state.progress / def.target : 0.0;
            florrBar(canvas, left, y, kTextWidth, kBarThick, fraction, borderOf(tier), tier);
            text(canvas, withCommas(std::min(state.progress, def.target)) + " / " + withCommas(def.target),
                 left + kTextWidth * 0.5, y, florrText(kBarSize, Align::Centre));
        }
    }
    canvas.restore();

    if (scrollable) {
        scrollbar(canvas, view, scroll_.contentHeight, scroll_.offset, skin.border, kScrollbarWidth);
    }

    // --- the foot ------------------------------------------------------------
    // florr's checkbox: an inset box of the rim's shade, the mark in paper.
    inlaid(canvas, checkBox, skin.border, kCheckBorder, 0.0);
    if (hideClaimed_) {
        fillRound(canvas,
                  Rect{checkBox.x + (kCheckBox - kCheckMark) * 0.5 + 2.0, checkBox.y + (kCheckBox - kCheckMark) * 0.5 + 2.0,
                       kCheckMark - 4.0, kCheckMark - 4.0},
                  0.0, kPaper);
    }
    text(canvas, hideLabel, footLeft + kCheckCell, footMiddle, florrText(kCheckSize));

    const bool claimAllHover = canClaimAll && claimAll.contains(mouse);
    drawFlorrButton(canvas, claimAll, canClaimAll ? kClaimFace : kIdleFace, kButtonBorder, kButtonRadius,
                    claimAllHover, claimAllHover && ctx.window.mouseDown(MouseButton::Left));
    text(canvas, "Claim all", claimAll.x + claimAll.w * 0.5, claimAll.y + claimAll.h * 0.5,
         florrText(kButtonSize, Align::Centre));

    // Again over everything, as florr does, so nothing inside overruns it.
    drawFlorrRim(canvas, panel, skin.border);
    return true;
}

} // namespace flix
