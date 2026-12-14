// Achievements: one of the game's corner overlays.
//
// It wears what the other cards under the top icon row wear: panelCard in its
// own red (kAchievementsSkin) with the close button in its corner, here under
// the list panels' centred title. Along the foot: how many are claimed, as a
// bar on the red's darker shade, the "Hide claimed" toggle, and the boxed
// "Claim all" button -- nothing on it grey.
//
// The body is grouped by rarity, Common up to Apex, under the Inventory's
// headings (the tier's name in its colour between two rules). Each task is a
// box in its tier's colour with that colour's darker rim, as the Inventory's
// petal tiles are: the name, what to do, a progress bar in the rim's shade,
// and down the right the star reward, large, over a Claim chip once the task
// is done. A claimed card
// stays solid -- nothing on this card is see-through -- with "Claimed"
// where the chip was.
//
// The tasks themselves are shared/game/achievements.h's: a rarity, a target
// and a star reward each, which must be claimed.
//
// The panel owns no progress of its own. It asks the server on opening and
// every few seconds while it stays open (NetClient::requestAchievements), and
// draws whatever the last answer said, so it can never claim to be further
// along than the server agrees.
//
// Rows are listed by rarity, then by difficulty within a rarity, then in the
// table's order (achievementDisplayOrder). Sorted here rather than by keeping
// the table sorted: the table is append-only (its order is the wire's), so a
// new row lands in its rarity's place without moving any other.

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "client/ui/menu_style.h"
#include "client/ui/menu_theme.h"
#include "client/ui/menu_widgets.h"
#include "client/ui/menus.h"
#include "client/ui/star_shower.h"
#include "client/ui/text.h"
#include "client/ui/touch_scroll.h"
#include "shared/game/achievements.h"

namespace flix {

using namespace flix::ui;

namespace {

// --- the card ----------------------------------------------------------------

constexpr double kPanelWidth = 560.0;
constexpr double kPanelMaxHeight = 600.0;
constexpr double kPanelMinHeight = 300.0;
constexpr double kPadding = 20.0;

/// Where the scrolling body starts: under the centred title.
constexpr double kBodyTop = kMenuTitleTop + kMenuTitleSize + 20.0;

/// The foot: the claimed bar, the toggle, and the boxed Claim all button.
constexpr double kFootHeight = 54.0;
constexpr double kFootBarHeight = 24.0;
constexpr double kToggleSide = 20.0;
constexpr double kToggleGap = 8.0;
constexpr double kToggleTextSize = 13.0;
constexpr double kFootGap = 14.0;
constexpr double kClaimAllWidth = 120.0;
constexpr double kClaimAllHeight = 32.0;

constexpr double kScrollbarWidth = 10.0;
constexpr double kWheelStep = 100.0;

// --- the body ------------------------------------------------------------------

/// A tier's heading: the Inventory's, its name between two rules.
constexpr double kHeadingHeight = 32.0;
constexpr double kHeadingSize = 16.0;
constexpr double kRuleWidth = 5.0;
constexpr double kRuleGap = 13.0;

/// A task's card: an inlaid box in its tier's colour, rimmed in that colour's
/// darker shade -- the Inventory's petal tiles' two fills.
constexpr double kCardRadius = 8.0;
constexpr double kCardGap = 8.0;
constexpr double kCardBorder = 4.0;
constexpr double kInset = 14.0;
constexpr double kNameSize = 17.0;
constexpr double kDescSize = 13.0;
constexpr double kDescPitch = 17.0;
constexpr double kNameBlock = 26.0;
constexpr double kBarThick = 14.0;
constexpr double kBarBlock = kBarThick + 10.0;
constexpr double kBarTextSize = 11.0;
/// The right-hand column: the reward over the Claim chip.
constexpr double kSideWidth = 96.0;
constexpr double kChipHeight = 26.0;
constexpr double kChipGap = 8.0;
constexpr double kRewardSize = 22.0;

constexpr std::uint32_t kStarGold = 0xFFD700u;
/// The Claim chip: the game's go-ahead green.
constexpr std::uint32_t kClaimFill = 0x72D862u;

/// How often an open panel asks the server again.
constexpr double kRefreshSeconds = 3.0;
/// How long a clicked Claim stays greyed waiting for the answer, so a double
/// click does not send two (the server would refuse the second anyway).
constexpr double kClaimPendingSeconds = 2.0;
/// How long after a click a row turning claimed still counts as that click
/// landing, and sets off the star shower. Longer than the pending grey, for a
/// slow answer; a row claimed from another tab was never clicked here.
constexpr double kClaimLandSeconds = 15.0;

/// Body text on the panel: white, outlined in ink.
TextStyle label(double size, std::uint32_t fill = kPaper, Align align = Align::Left) {
    TextStyle s = labelStyle(size, fill);
    s.align = align;
    return s;
}

/// Greedy word wrap at spaces. A word wider than the limit keeps a line of
/// its own rather than being split.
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

/// The game's bar -- the level bar's, in miniature: a rounded track in the
/// shade of whatever it sits on, filled to `fraction` in `fill`, its figure
/// centred on it.
void bar(Canvas& canvas, Rect r, double fraction, std::uint32_t track, std::uint32_t fill,
         const std::string& caption, double captionSize) {
    fillRound(canvas, r, r.h * 0.5, track);
    const double f = std::clamp(fraction, 0.0, 1.0);
    if (f > 0.0) {
        canvas.save();
        roundPath(canvas, r, r.h * 0.5);
        canvas.clip();
        setFill(canvas, fill);
        canvas.fillRect(static_cast<float>(r.x), static_cast<float>(r.y),
                        static_cast<float>(r.w * f), static_cast<float>(r.h));
        canvas.restore();
    }
    if (!caption.empty()) {
        text(canvas, caption, r.x + r.w * 0.5, r.y + r.h * 0.5,
             label(captionSize, kPaper, Align::Centre));
    }
}

/// A tier's heading, in the Inventory's way: its name centred between two
/// rules out to the edges of the column.
void ruledHeading(Canvas& canvas, const std::string& caption, double left, double width,
                  double midY, std::uint32_t colour, std::uint32_t rule) {
    const double centre = left + width * 0.5;
    const double half = measure(caption, kHeadingSize) * 0.5;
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
    text(canvas, caption, centre, midY, label(kHeadingSize, colour, Align::Centre));
}

enum class RowState { Claimable, InProgress, Claimed };

RowState rowState(const AchievementDef& def, const AchievementState& state) {
    if (state.claimed) return RowState::Claimed;
    return state.progress >= def.target ? RowState::Claimable : RowState::InProgress;
}

/// One thing in the list, at its place in the scrolled content: a tier's
/// heading, or a card.
struct Item {
    bool heading = false;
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

double AchievementsPanel::preferredWidth() { return kPanelWidth; }

double AchievementsPanel::preferredHeight(int viewHeight) {
    // As tall as the view under the icon row allows, up to the cap.
    return std::clamp(static_cast<double>(viewHeight) - kMenuCornerY - 12.0, kPanelMinHeight,
                      kPanelMaxHeight);
}

void AchievementsPanel::reset() {
    scroll_ = {};
    requestedAt_ = -1.0;
    std::fill(claimClickedAt().begin(), claimClickedAt().end(), -1e9);
    claimedSeen_.clear();
    shower_.clear();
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
    const auto stateOf = [&](int i) {
        return rowState(kAchievements[i], states[static_cast<std::size_t>(i)]);
    };

    // A Claim this panel sent has landed when its row comes back claimed: the
    // stars it paid rain down, as the shop's do for a redeemed code. Only on
    // the server's word, so a refused claim shows nothing.
    if (known) {
        const bool seen = claimedSeen_.size() == states.size();
        bool landed = false;
        for (std::size_t i = 0; i < states.size(); ++i) {
            if (seen && states[i].claimed && !claimedSeen_[i] &&
                now - claimClickedAt()[i] < kClaimLandSeconds) {
                landed = true;
            }
        }
        if (landed) shower_.spawn(ctx.window.width());
        claimedSeen_.resize(states.size());
        for (std::size_t i = 0; i < states.size(); ++i) claimedSeen_[i] = states[i].claimed;
    }

    // --- layout of the chrome --------------------------------------------------
    const Rect closeRect = closeButtonRect(panel);
    const double footMid = panel.bottom() - kFootHeight * 0.5 - 4.0;
    const Rect claimAllRect{panel.right() - kPadding - kClaimAllWidth, footMid - kClaimAllHeight * 0.5,
                            kClaimAllWidth, kClaimAllHeight};
    const std::string hideLabel = "Hide claimed";
    const double toggleWidth = kToggleSide + kToggleGap + measure(hideLabel, kToggleTextSize);
    const Rect toggleRow{claimAllRect.x - kFootGap - toggleWidth, footMid - kFootBarHeight * 0.5,
                         toggleWidth, kFootBarHeight};
    const Rect toggleBoxRect{toggleRow.x, footMid - kToggleSide * 0.5, kToggleSide, kToggleSide};
    const Rect summaryBar{panel.x + kPadding, footMid - kFootBarHeight * 0.5,
                          std::max(0.0, toggleRow.x - kFootGap - (panel.x + kPadding)),
                          kFootBarHeight};
    const Rect view{panel.x + kPadding, panel.y + kBodyTop, panel.w - kPadding * 2,
                    std::max(0.0, panel.h - kBodyTop - kFootHeight - 4.0)};
    const double listWidth = view.w - kScrollbarWidth - 6.0;
    const double textWidth = listWidth - kInset * 2 - kSideWidth - kInset;

    // --- what is listed, where ---------------------------------------------------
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
                Item heading;
                heading.heading = true;
                heading.rarity = def.rarity;
                heading.top = contentHeight;
                heading.height = kHeadingHeight;
                contentHeight += heading.height;
                items.push_back(std::move(heading));
                current = def.rarity;
                any = true;
            }
            Item card;
            card.index = i;
            card.rarity = def.rarity;
            card.state = s;
            card.lines = wrapWords(def.description, kDescSize, textWidth);
            if (card.lines.empty()) card.lines.emplace_back();
            const double inner = kNameBlock +
                                 static_cast<double>(card.lines.size()) * kDescPitch + kBarBlock;
            card.top = contentHeight;
            card.height = std::max(inner + kInset, kRewardSize + kChipGap + kChipHeight + kInset * 2);
            contentHeight += card.height + kCardGap;
            items.push_back(std::move(card));
        }
    }

    scroll_.contentHeight = contentHeight;
    scroll_.viewHeight = view.h;
    const bool scrollable = scroll_.contentHeight > scroll_.viewHeight;
    if (view.contains(mouse)) scroll_.offset -= ctx.wheel() * kWheelStep;
    scroll_.offset -= touchScroll(ctx.window, view, scrollable);
    scroll_.offset = clamp(scroll_.offset, 0.0, scroll_.maxOffset());

    const auto cardRect = [&](const Item& item) {
        return Rect{view.x, view.y + item.top - scroll_.offset, listWidth, item.height};
    };
    // The right-hand column holds the reward over the chip, the pair centred
    // in the card's height.
    const auto rewardMid = [&](const Rect& card, bool withChip) {
        const double group = kRewardSize + (withChip ? kChipGap + kChipHeight : 0.0);
        return card.y + (card.h - group) * 0.5 + kRewardSize * 0.5;
    };
    const auto chipRect = [&](const Rect& card) {
        const double x = card.right() - kInset - kSideWidth;
        return Rect{x, rewardMid(card, true) + kRewardSize * 0.5 + kChipGap, kSideWidth, kChipHeight};
    };
    const auto pending = [&](int index) {
        return now - claimClickedAt()[static_cast<std::size_t>(index)] < kClaimPendingSeconds;
    };
    const auto claim = [&](int index) {
        ctx.net.claimAchievement(index);
        claimClickedAt()[static_cast<std::size_t>(index)] = now;
    };
    const bool canClaimAll = claimableTotal > 0;

    // --- input -------------------------------------------------------------------
    if (ctx.released()) {
        if (closeButtonHit(panel, ctx.window).contains(mouse)) return false;
        if (toggleRow.contains(mouse)) {
            hideClaimed_ = !hideClaimed_;
            scroll_.offset = 0;
        }
        if (canClaimAll && claimAllRect.contains(mouse)) {
            for (int i = 0; i < kAchievementCount; ++i) {
                if (stateOf(i) == RowState::Claimable && !pending(i)) claim(i);
            }
        }
        if (view.contains(mouse)) {
            for (const Item& item : items) {
                if (item.heading || item.state != RowState::Claimable || pending(item.index)) {
                    continue;
                }
                if (chipRect(cardRect(item)).contains(mouse)) claim(item.index);
            }
        }
    }

    // --- the card ----------------------------------------------------------------
    // The shower first, so it falls behind the card as the shop's does.
    if (!shower_.empty()) shower_.draw(canvas, ctx.dt, ctx.window.height());
    panelCard(canvas, panel, skin);
    panelTitle(canvas, panel, "Achievements");
    panelClose(canvas, closeRect, closeRect.contains(mouse));

    // The foot's button, boxed as the game's chips are: green while there is
    // something to claim, grey and dimmed when there is not.
    {
        // Nothing to claim: the card's own darker red, not a grey.
        ChipStyle style;
        style.fill = canClaimAll ? kClaimFill : skin.border;
        style.textSize = 15.0;
        style.radius = 6.0;
        chip(canvas, claimAllRect,
             canClaimAll ? "Claim all (" + std::to_string(claimableTotal) + ")" : "Claim all",
             canClaimAll && claimAllRect.contains(mouse), style);
    }

    // How far along: claimed out of all, on the game's bar.
    bar(canvas, summaryBar,
        kAchievementCount > 0 ? static_cast<double>(claimedTotal) / kAchievementCount : 0.0,
        skin.border, kXpBar,
        known ? std::to_string(claimedTotal) + " / " + std::to_string(kAchievementCount) +
                    " claimed"
              : std::string("Loading..."),
        13.0);
    // The settings' checkbox, in the card's reds rather than the gardn grey:
    // the darker shade for the shell, its inner square lit white when on.
    {
        const bool hovered = toggleRow.contains(mouse);
        fillRound(canvas, toggleBoxRect, 5.0, skin.border);
        const std::uint32_t inner = hideClaimed_ ? kPaper : shade(skin.border, 1.2);
        fillRound(canvas,
                  Rect{toggleBoxRect.x + 4.0, toggleBoxRect.y + 4.0, toggleBoxRect.w - 8.0,
                       toggleBoxRect.h - 8.0},
                  3.0, hovered && !hideClaimed_ ? shade(skin.border, 1.4) : inner);
    }
    text(canvas, hideLabel, toggleBoxRect.right() + kToggleGap, toggleRow.y + kFootBarHeight * 0.5,
         label(kToggleTextSize));

    // --- the list ----------------------------------------------------------------
    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(view.x), static_cast<float>(view.y), static_cast<float>(view.w),
                static_cast<float>(view.h));
    canvas.clip();

    if (known && items.empty()) {
        text(canvas, "Every achievement here is claimed.", view.x + listWidth * 0.5,
             view.y + 30.0, label(15.0, kPaper, Align::Centre));
    }

    for (const Item& item : items) {
        const Rect card = cardRect(item);
        if (card.bottom() < view.y || card.y > view.bottom()) continue;
        const std::uint32_t tier = rarityColor(item.rarity);

        if (item.heading) {
            ruledHeading(canvas, rarityLabel(item.rarity), view.x, listWidth,
                         card.y + kHeadingHeight * 0.5, tier, skin.border);
            continue;
        }

        const AchievementDef& def = kAchievements[item.index];
        const AchievementState& state = states[static_cast<std::size_t>(item.index)];
        const bool claimed = item.state == RowState::Claimed;

        canvas.save();

        // The tier's colour, rimmed in its darker shade. inlaid paints at the
        // alpha it is given and then resets to opaque, so the panel's own
        // (its open/close fade) is handed in and put back after.
        const float cardAlpha = canvas.globalAlpha();
        inlaid(canvas, card, tier, kCardBorder, kCardRadius, cardAlpha);
        canvas.setGlobalAlpha(cardAlpha);

        const double left = card.x + kInset;
        double y = card.y + kInset;
        text(canvas, def.name, left, y + kNameSize * 0.5, label(kNameSize));
        y += kNameBlock;
        for (const std::string& line : item.lines) {
            text(canvas, line, left, y + kDescPitch * 0.5 - 2.0, label(kDescSize));
            y += kDescPitch;
        }
        const double progress = std::min(state.progress, def.target);
        // On the tier's own colour: the rim's shade for the track, and a
        // lighter one for the fill.
        bar(canvas, Rect{left, y + 3.0, textWidth, kBarThick},
            def.target > 0 ? progress / def.target : 0.0, borderOf(tier), lighten(tier, 0.45),
            withSeparators(progress) + " / " + withSeparators(def.target), kBarTextSize);

        // The right-hand column: what it pays, and Claim once it is done.
        const Rect chipAt = chipRect(card);
        {
            // The reward, large, centred in the column.
            const std::string reward = "+" + withSeparators(achievementRewardStars(def));
            const double w = measure(reward, kRewardSize) + 5.0 + kRewardSize;
            const double x = chipAt.x + (chipAt.w - w) * 0.5;
            const double ry = rewardMid(card, item.state != RowState::InProgress);
            text(canvas, reward, x, ry, label(kRewardSize));
            fillStar(canvas, Vec2{x + w - kRewardSize * 0.5, ry}, kRewardSize * 0.5, kStarGold);
        }
        if (item.state == RowState::Claimable) {
            const bool waiting = pending(item.index);
            ChipStyle chipStyle;
            // Waiting on the server: the tier's rim, not a grey.
            chipStyle.fill = waiting ? borderOf(tier) : kClaimFill;
            chipStyle.textSize = 14.0;
            chip(canvas, chipAt, waiting ? "..." : "Claim",
                 !waiting && view.contains(mouse) && chipAt.contains(mouse), chipStyle);
        } else if (claimed) {
            text(canvas, "Claimed", chipAt.x + chipAt.w * 0.5, chipAt.y + chipAt.h * 0.5,
                 label(14.0, kPaper, Align::Centre));
        }
        canvas.restore();
    }
    canvas.restore();

    scrollbar(canvas, Rect{view.x, view.y, view.w, view.h}, scroll_.contentHeight, scroll_.offset,
              skin.border, kScrollbarWidth);
    return true;
}

} // namespace flix
