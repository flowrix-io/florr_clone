// Achievements: one of the game's corner overlays.
//
// It wears what the other cards under the top icon row wear: panelCard in its
// own red (kAchievementsSkin) with the close button in its corner, here under
// the list panels' centred title. Along the foot: how many are claimed, as a
// bar on the red's darker shade, the shared "Hide claimed" toggleBox, and the
// "Claim all" button. Every button on the panel is ui::button, filled from the
// theme's tokens (kContinue, kAccent, kControlMid, or the rim it sits on).
//
// The body is grouped by rarity, Common up to Apex, under the Inventory's
// headings (the tier's name in its colour between two rules). Each task is a
// box in its tier's colour with that colour's darker rim, as the Inventory's
// petal tiles are: the name -- drawn in the name style the task pays, so the
// list is its own preview -- what to do, a progress bar in the rim's shade,
// and down the right what it pays over its button: Claim once the task is
// done, then Use to put that style on the nameplate, or Using for the one on
// it now, which takes it off again. Nothing on a card is see-through.
//
// The tasks themselves are shared/game/achievements.h's, each paying a name
// style (shared/game/name_styles.h) once claimed.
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

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "client/ease.h"
#include "client/ui/menu_style.h"
#include "client/ui/menu_theme.h"
#include "client/ui/menu_widgets.h"
#include "client/ui/menus.h"
#include "client/ui/name_style.h"
#include "client/ui/text.h"
#include "client/ui/touch_scroll.h"
#include "shared/game/achievements.h"
#include "shared/game/name_styles.h"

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

/// The foot: the claimed bar, the toggle, and the Claim all button.
constexpr double kFootHeight = 54.0;
constexpr double kFootBarHeight = 24.0;
constexpr double kToggleSide = 20.0;
constexpr double kToggleGap = 8.0;
constexpr double kToggleTextSize = 13.0;
/// The toggle's inner square: the Inventory's Stack toggle's rate, a quarter
/// of the way per 60 fps frame.
const double kToggleEaseSeconds = easeTimeConstant(0.25);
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
/// The right-hand column: what the card pays, over its button.
constexpr double kSideWidth = 96.0;
constexpr double kChipHeight = 26.0;
constexpr double kChipGap = 8.0;
constexpr double kRewardSize = 16.0;

/// How often an open panel asks the server again.
constexpr double kRefreshSeconds = 3.0;
/// How long a clicked Claim, Use or Using waits for the answer, so a double
/// click does not send two.
constexpr double kClaimPendingSeconds = 2.0;

/// Body text on the panel: white, outlined in ink.
/// Get the display label.
/// Time O(1), space O(1).
TextStyle label(double size, std::uint32_t fill = kPaper, Align align = Align::Left) {
    TextStyle s = labelStyle(size, fill);
    s.align = align;
    return s;
}

/// Greedy word wrap at spaces. A word wider than the limit keeps a line of
/// its own rather than being split.
/// Wrap the words.
/// Time O(bytes^2), space O(bytes) (amortized).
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
/// Build the bar.
/// Time O(bytes + pixels), space O(bytes + pixels).
void bar(Canvas& canvas, Rect r, double fraction, std::uint32_t track, std::uint32_t fill,
         const std::string& caption, double captionSize) {
    fillRound(canvas, r, r.h * 0.5, track);
    const double f = std::clamp(fraction, 0.0, 1.0);
    if (f > 0.0) {
        canvas.save();
        roundPath(canvas, r, r.h * 0.5);
        canvas.clip();
        setFill(canvas, fill);
        canvas.fillRect(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w * f),
                        static_cast<float>(r.h));
        canvas.restore();
    }
    if (!caption.empty()) {
        text(canvas, caption, r.x + r.w * 0.5, r.y + r.h * 0.5,
             label(captionSize, kPaper, Align::Centre));
    }
}

/// A tier's heading, in the Inventory's way: its name centred between two
/// rules out to the edges of the column.
/// Render the ruled heading.
/// Time O(bytes + pixels), space O(bytes + pixels).
void ruledHeading(Canvas& canvas, const std::string& caption, double left, double width, double midY,
                  std::uint32_t colour, std::uint32_t rule) {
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

// Get the row state.
// Time O(1), space O(1).
RowState rowState(const AchievementDef& def, const AchievementState& state) {
    if (state.claimed) return RowState::Claimed;
    return state.progress >= def.target ? RowState::Claimable : RowState::InProgress;
}

/// A secret row stays out of the panel -- card, heading and count -- until it
/// is complete.
/// Check whether the row is hidden.
/// Time O(1), space O(1).
bool rowHidden(const AchievementDef& def, RowState state) {
    return def.secret && state == RowState::InProgress;
}

/// One thing in the list, at its place in the scrolled content: a tier's
/// heading, or a card.
struct Item {
    bool heading = false;
    Rarity rarity = Rarity::Common;
    /// The achievement-only Impossible tier, drawn in place of `rarity`.
    bool impossible = false;
    int index = -1;
    RowState state = RowState::InProgress;
    std::vector<std::string> lines;
    double top = 0;
    double height = 0;
};

/// When each row's Claim was last clicked. One panel instance, so one copy;
/// kept here rather than in menus.h to keep that header free of the table.
/// Check whether the claim button was clicked.
/// Time O(1), space O(1).
std::vector<double>& claimClickedAt() {
    static std::vector<double> at(static_cast<std::size_t>(kAchievementCount), -1e9);
    return at;
}

} // namespace

// Get the preferred width.
// Time O(1), space O(1).
double AchievementsPanel::preferredWidth() {
    return kPanelWidth;
}

// Get the preferred height.
// Time O(1), space O(1).
double AchievementsPanel::preferredHeight(int viewHeight) {
    // As tall as the view under the icon row allows, up to the cap.
    return std::clamp(static_cast<double>(viewHeight) - kMenuCornerY - 12.0, kPanelMinHeight,
                      kPanelMaxHeight);
}

// Reset the achievements panel.
// Time O(items), space O(1).
void AchievementsPanel::reset() {
    scroll_ = {};
    requestedAt_ = -1.0;
    std::fill(claimClickedAt().begin(), claimClickedAt().end(), -1e9);
    wearAsked_ = -1;
    wearAskedAt_ = -1e9;
}

// Render the achievements panel.
// Time O(items * lines + items * bytes + T), space O(items + bytes + S) (amortized).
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
    // Look up the state.
    // Callback time O(1), space O(1).
    const auto stateOf = [&](int i) {
        return rowState(kAchievements[i], states[static_cast<std::size_t>(i)]);
    };

    // The row whose style is worn, or -1 for the plain name; and whether a
    // Use or Using click is still waiting for the server to agree.
    int worn = -1;
    if (known) {
        for (int i = 0; i < kAchievementCount; ++i) {
            if (states[static_cast<std::size_t>(i)].styleWorn) worn = i;
        }
    }
    const bool wearWaiting = now - wearAskedAt_ < kClaimPendingSeconds && worn != wearAsked_;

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
                          std::max(0.0, toggleRow.x - kFootGap - (panel.x + kPadding)), kFootBarHeight};
    const Rect view{panel.x + kPadding, panel.y + kBodyTop, panel.w - kPadding * 2,
                    std::max(0.0, panel.h - kBodyTop - kFootHeight - 4.0)};
    const double listWidth = view.w - kScrollbarWidth - 6.0;
    const double textWidth = listWidth - kInset * 2 - kSideWidth - kInset;

    // --- what is listed, where ---------------------------------------------------
    int claimedTotal = 0;
    int claimableTotal = 0;
    int listedTotal = 0;
    std::vector<Item> items;
    double contentHeight = 0;
    if (known) {
        for (int i = 0; i < kAchievementCount; ++i) {
            const RowState s = stateOf(i);
            // Secret rows never join the total, so a player with every
            // secret claimed reads past it (6 / 5) and nothing gives away how
            // many there are.
            if (!kAchievements[i].secret) ++listedTotal;
            if (s == RowState::Claimed) ++claimedTotal;
            if (s == RowState::Claimable) ++claimableTotal;
        }
        bool any = false;
        Rarity current = Rarity::Common;
        bool currentImpossible = false;
        for (const int i : achievementDisplayOrder()) {
            const AchievementDef& def = kAchievements[i];
            const RowState s = stateOf(i);
            if (rowHidden(def, s)) continue;
            if (hideClaimed_ && s == RowState::Claimed) continue;
            if (!any || def.rarity != current || def.impossible != currentImpossible) {
                Item heading;
                heading.heading = true;
                heading.rarity = def.rarity;
                heading.impossible = def.impossible;
                heading.top = contentHeight;
                heading.height = kHeadingHeight;
                contentHeight += heading.height;
                items.push_back(std::move(heading));
                current = def.rarity;
                currentImpossible = def.impossible;
                any = true;
            }
            Item card;
            card.index = i;
            card.rarity = def.rarity;
            card.impossible = def.impossible;
            card.state = s;
            card.lines = wrapWords(def.description, kDescSize, textWidth);
            if (card.lines.empty()) card.lines.emplace_back();
            const double inner =
                kNameBlock + static_cast<double>(card.lines.size()) * kDescPitch + kBarBlock;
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

    // Get the card rectangle.
    // Callback time O(1), space O(1).
    const auto cardRect = [&](const Item& item) {
        return Rect{view.x, view.y + item.top - scroll_.offset, listWidth, item.height};
    };
    // The right-hand column holds the reward over the chip, the pair centred
    // in the card's height.
    // Get the reward mid.
    // Callback time O(1), space O(1).
    const auto rewardMid = [&](const Rect& card, bool withChip) {
        const double group = kRewardSize + (withChip ? kChipGap + kChipHeight : 0.0);
        return card.y + (card.h - group) * 0.5 + kRewardSize * 0.5;
    };
    // Get the chip rectangle.
    // Callback time O(1), space O(1).
    const auto chipRect = [&](const Rect& card) {
        const double x = card.right() - kInset - kSideWidth;
        return Rect{x, rewardMid(card, true) + kRewardSize * 0.5 + kChipGap, kSideWidth, kChipHeight};
    };
    // Check whether the claim is still pending.
    // Callback time O(1), space O(1).
    const auto pending = [&](int index) {
        return now - claimClickedAt()[static_cast<std::size_t>(index)] < kClaimPendingSeconds;
    };
    // Claim the selected achievement.
    // Callback time O(bytes + frames), space O(bytes).
    const auto claim = [&](int index) {
        ctx.net.claimAchievement(index);
        claimClickedAt()[static_cast<std::size_t>(index)] = now;
    };
    // Use a claimed row's style, or take it off if it is the one worn.
    // Toggle the achievement worn by the player.
    // Callback time O(bytes + frames), space O(bytes).
    const auto wear = [&](int index) {
        wearAsked_ = index == worn ? -1 : index;
        wearAskedAt_ = now;
        ctx.net.setNameStyle(wearAsked_);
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
                if (item.heading || !chipRect(cardRect(item)).contains(mouse)) continue;
                if (item.state == RowState::Claimable && !pending(item.index)) claim(item.index);
                if (item.state == RowState::Claimed && !wearWaiting) wear(item.index);
            }
        }
    }

    // --- the card ----------------------------------------------------------------
    panelCard(canvas, panel, skin);
    panelTitle(canvas, panel, "Achievements");
    panelClose(canvas, closeRect, closeRect.contains(mouse));

    // The foot's button: the theme's continue blue while there is something
    // to claim, the theme's grey (kControlMid) when there is not.
    {
        ButtonStyle style;
        style.fill = canClaimAll ? kContinue : kControlMid;
        style.textSize = 15.0;
        button(canvas, claimAllRect,
               canClaimAll ? "Claim all (" + std::to_string(claimableTotal) + ")" : "Claim all",
               canClaimAll && claimAllRect.contains(mouse), false, style);
    }

    // How far along: claimed out of all, on the game's bar.
    bar(canvas, summaryBar,
        listedTotal > 0 ? std::min(1.0, static_cast<double>(claimedTotal) / listedTotal) : 0.0,
        skin.border, kXpBar,
        known ? std::to_string(claimedTotal) + " / " + std::to_string(listedTotal) + " claimed"
              : std::string("Loading..."),
        13.0);
    // The shared toggle, as the Inventory's Stack and the account panel's.
    {
        const double target = hideClaimed_ ? 1.0 : 0.0;
        easeToward(hideLerp_, target, kToggleEaseSeconds);
        if (std::fabs(hideLerp_ - target) < 0.01) hideLerp_ = target;
        toggleBox(canvas, toggleBoxRect, hideLerp_);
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
        text(canvas, "All claimed!", view.x + listWidth * 0.5, view.y + 30.0,
             label(15.0, kPaper, Align::Centre));
    }

    for (const Item& item : items) {
        const Rect card = cardRect(item);
        if (card.bottom() < view.y || card.y > view.bottom()) continue;
        const std::uint32_t tier = item.impossible ? kImpossibleColor : rarityColor(item.rarity);

        if (item.heading) {
            ruledHeading(canvas, item.impossible ? kImpossibleLabel : rarityLabel(item.rarity),
                         view.x, listWidth,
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
        // In the style the card pays: the list is its own preview.
        styledName(canvas, def.name, left, y + kNameSize * 0.5, label(kNameSize),
                   &kNameStyles[item.index], now);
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

        // The right-hand column: what it pays, and its button once the task
        // is done -- Claim, then Use, or Using for the style on now.
        const bool hasButton = item.state != RowState::InProgress;
        const Rect chipAt = chipRect(card);
        text(canvas, "Name color", chipAt.x + chipAt.w * 0.5, rewardMid(card, hasButton),
             label(kRewardSize, kPaper, Align::Centre));
        if (hasButton) {
            const bool isWorn = claimed && item.index == worn;
            const bool waiting = claimed ? wearWaiting : pending(item.index);
            ButtonStyle style;
            // Waiting on the server: the tier's rim. Claim, and Use, which
            // equips the name colour: the theme's continue blue. Using, the
            // colour worn now (pressing it takes it off): kAccent, on.
            style.fill = waiting ? borderOf(tier) : (isWorn ? kAccent : kContinue);
            style.textSize = 14.0;
            const char* caption = waiting ? "..." : (!claimed ? "Claim" : (isWorn ? "Using" : "Use"));
            button(canvas, chipAt, caption, !waiting && view.contains(mouse) && chipAt.contains(mouse),
                   false, style);
        }
        canvas.restore();
    }
    canvas.restore();

    scrollbar(canvas, Rect{view.x, view.y, view.w, view.h}, scroll_.contentHeight, scroll_.offset,
              skin.border, kScrollbarWidth);
    return true;
}

} // namespace flix
