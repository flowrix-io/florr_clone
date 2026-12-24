// The Bounty Keeper's panel, reached through the craft key in NPC range.
#include "client/ui/menus.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

#include "client/ui/item_tile.h"
#include "client/ui/menu_style.h"
#include "client/ui/text.h"
#include "client/ui/text_select.h"
#include "shared/game/config.h"
#include "shared/game/kill_coins.h"
#include "shared/game/npc.h"

namespace flix {

using namespace flix::ui;

namespace {

constexpr Vec2 kOffscreen{-1e9, -1e9};
constexpr int kColumns = 5;
constexpr int kRows = (kLadderRarityCount + kColumns - 1) / kColumns;
constexpr double kInset = kMenuPadding + kMenuBorder;
constexpr double kOddsSide = 66.0;
constexpr double kOddsGap = 12.0;
constexpr double kRowHeight = kOddsSide + 28.0;
constexpr double kGridWidth = kColumns * kOddsSide + (kColumns - 1) * kOddsGap;
constexpr double kPanelWidth = kGridWidth + 2.0 * kInset;
constexpr double kRollTop = 58.0;
constexpr double kRollHeight = 146.0;
constexpr double kResultWidth = 124.0;
constexpr double kOddsTop = kRollTop + kRollHeight + 44.0;
constexpr double kPanelHeight = kOddsTop + kRows * kRowHeight + 42.0;
constexpr double kResultSide = 78.0;
/// A rolled card pops in: it starts this much larger and settles at this rate
/// (per second).
constexpr double kRollPop = 0.35;
constexpr double kRollPopRate = 9.0;

void drawCoinBalance(Canvas& canvas, Rect row, double coins) {
    constexpr double size = 18.0;
    constexpr double icon = 24.0;
    constexpr double gap = 6.0;
    const double y = row.y + row.h * 0.5;
    const auto style = panelLabel(size, Align::Left, Baseline::Middle);
    const double labelWidth = measure("Kill Coins", size);
    std::string amount = withSeparators(coins);
    if (labelWidth + icon + 2.0 * gap + measure(amount, size) > row.w)
        amount = abbreviate(coins);
    const double width = labelWidth + icon + 2.0 * gap + measure(amount, size);
    const double x = row.x + (row.w - width) * 0.5;
    text(canvas, "Kill Coins", x, y, style);
    const Vec2 centre{x + labelWidth + gap + icon * 0.5, y};
    disc(canvas, centre, icon * 0.5, kKillCoinsSkin.fill, kKillCoinsSkin.border, 2.5);
    text(canvas, "K", centre.x, centre.y, panelLabel(14, Align::Centre, Baseline::Middle));
    text(canvas, amount, centre.x + icon * 0.5 + gap, y, style);
}

using PreviewPetals = std::array<std::uint16_t, kLadderRarityCount>;

// Pick once per opening, from the same eligible petals as a real roll.
// Start at Common so higher tiers can also draw from their exclusive petals.
PreviewPetals pickPreviews() {
    Rng rng(static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::vector<std::uint16_t> pool;
    for (const auto index : content().petalDisplayOrder()) {
        if (petalSellable(index)) pool.push_back(index);
    }
    PreviewPetals previews;
    previews.fill(kNoPetal);
    for (int i = 0; i < kLadderRarityCount; ++i) {
        const auto tier = static_cast<Rarity>(i);
        const auto end = std::partition(pool.begin(), pool.end(), [tier](std::uint16_t index) {
            return petalComesAt(content().petal(index), tier);
        });
        if (end == pool.begin()) continue;
        const auto pick = rng.below(static_cast<std::uint32_t>(end - pool.begin()));
        previews[i] = pool[pick];
        pool[pick] = pool.back();
        pool.pop_back();
    }
    return previews;
}

void drawOdds(MenuContext& ctx, Rect panel, const PreviewPetals& previews, bool interactive) {
    Canvas& canvas = ctx.canvas;
    const double left = panel.x + kInset;
    const double top = panel.y + kOddsTop;
    text(canvas, "Odds by rarity", left, top - 22, panelLabel(17, Align::Left, Baseline::Middle));
    text(canvas, "Example petals", left + kGridWidth, top - 22,
         panelLabel(14, Align::Right, Baseline::Middle));

    ItemTile slot;
    slot.nameOverride = "Random";
    slot.tooltip = interactive;
    slot.timeSeconds = ctx.timeSeconds;
    for (int i = 0; i < kLadderRarityCount; ++i) {
        slot.rarity = static_cast<Rarity>(i);
        slot.petalIndex = previews[i];
        const Rect swatch{left + (i % kColumns) * (kOddsSide + kOddsGap),
                          top + (i / kColumns) * kRowHeight, kOddsSide, kOddsSide};
        const double centre = swatch.x + kOddsSide * 0.5;
        drawItemTile(canvas, ctx.sprites, swatch, slot);
        char percent[16];
        const double odds = kKillCoinRollOdds[static_cast<std::size_t>(i)];
        std::snprintf(percent, sizeof percent, odds < 1.0 ? "%.1f%%" : "%.0f%%", odds);
        text(canvas, percent, centre, swatch.bottom() + 12.0,
             panelLabel(14, Align::Centre, Baseline::Middle));
    }

    const double y = panel.bottom() - 25.0;
    text(canvas, "Per kill", left, y, panelLabel(15, Align::Left, Baseline::Middle));
    double right = left + kGridWidth;
    for (const auto tier : {Rarity::Universal, Rarity::Apex, Rarity::Eternal}) {
        const std::string amount = std::string(rarityLabel(tier)) + " +" +
                                   std::to_string(killCoinsForKill(tier));
        text(canvas, amount, right, y, panelLabel(15, Align::Right, Baseline::Middle));
        right -= measure(amount, 15) + 18.0;
    }
}

} // namespace

Vec2 KillCoinsPanel::size() {
    return {kPanelWidth, kPanelHeight};
}

Rect KillCoinsPanel::bounds(int w, int h) {
    const Rect seat = slotCardBounds(kPanelWidth, kPanelHeight, w, h);
    // The odds and result have a fixed layout. Shrink them together on small screens.
    const double availableWidth = std::max(0.0, w - seat.x - kMenuPadding);
    const double fit = std::min(seat.h / kPanelHeight, availableWidth / kPanelWidth);
    return {seat.x, seat.bottom() - kPanelHeight * fit, kPanelWidth * fit, kPanelHeight * fit};
}

void KillCoinsPanel::reset() {
    previews_.reset();
    // Keep the last petal across openings. A lost reply must not disable Roll forever.
    rollPending_ = false;
    pressedAt_ = kOffscreen;
    rollError_.clear();
}

bool KillCoinsPanel::render(MenuContext& ctx, bool live) {
    Canvas& canvas = ctx.canvas;
    const double fit = ctx.bounds.w / kPanelWidth;
    if (fit <= 0.0) return true;
    const Rect panel{ctx.bounds.x, ctx.bounds.y, kPanelWidth, kPanelHeight};
    const Vec2 origin{panel.x, panel.y};
    const Vec2 mouse = live ? origin + (ctx.mouse() - origin) / fit : kOffscreen;
    const bool held = live && ctx.window.mouseDown(MouseButton::Left);
    if (live && ctx.pressed()) pressedAt_ = mouse;
    const auto clicked = [&](Rect r) {
        return live && ctx.released() && r.contains(mouse) && r.contains(pressedAt_);
    };

    KillCoinOutcome& answer = ctx.net.killCoinOutcome();
    // A reply during the closing slide belongs to the next opening.
    if (live && answer.pending) {
        answer.pending = false;
        rollPending_ = false;
        rollError_ = answer.ok ? std::string{} : answer.message;
        if (answer.ok) {
            rolledPetal_ = answer.petalIndex;
            rolledRarity_ = answer.rarity;
            rolledAt_ = ctx.timeSeconds;
        }
    }

    const auto firstRun = TextSelect::instance().runs().size();
    if (fit < 1.0) {
        canvas.save();
        canvas.translate(static_cast<float>(origin.x), static_cast<float>(origin.y));
        canvas.scale(static_cast<float>(fit), static_cast<float>(fit));
        canvas.translate(static_cast<float>(-origin.x), static_cast<float>(-origin.y));
    }
    drawFlorrPanel(canvas, panel, {kRarityColors[7]});
    panelTitle(canvas, panel, kKillCoinNpcName);
    const Rect close = closeButtonHit(panel, ctx.window);
    panelClose(canvas, closeButtonRect(panel), close.contains(mouse));

    const Rect card{panel.x + kInset, panel.y + kRollTop, kGridWidth, kRollHeight};
    const Vec2 middle{card.x + kResultWidth * 0.5, card.y + 58.0};
    auto caption = panelLabel(kMenuSubtitleSize, Align::Centre, Baseline::Middle);
    std::string label = "Roll a random petal";
    ItemTile tile;
    tile.tooltip = live;
    if (knownPetal(rolledPetal_)) {
        const double since = std::max(0.0, ctx.timeSeconds - rolledAt_);
        const double scale = 1.0 + kRollPop * std::exp(-kRollPopRate * since);
        tile.petalIndex = rolledPetal_;
        tile.rarity = rolledRarity_;
        tile.timeSeconds = ctx.timeSeconds;
        drawSlotTile(canvas, ctx.sprites, middle, kResultSide * scale, 0.0, tile);
        label = std::string(rarityLabel(rolledRarity_)) + " " + content().petal(rolledPetal_).name;
        caption.fill = rarityColor(rolledRarity_);
    } else {
        tile.empty = true;
        tile.emptyFill = kControlMid;
        tile.emptyBorder = borderOf(tile.emptyFill);
        drawSlotTile(canvas, ctx.sprites, middle, kResultSide, 0.0, tile);
        text(canvas, "?", middle.x, middle.y, panelLabel(40, Align::Centre, Baseline::Middle));
    }
    if (!rollError_.empty()) {
        label = rollError_;
        caption.fill = kPaper;
    }
    text(canvas, ellipsize(label, caption.size, card.w - 2 * kMenuPadding),
         card.x + card.w * 0.5, card.bottom() - 21.0, caption);

    const Rect roll{card.x + kResultWidth, middle.y, card.w - kResultWidth - kInset, 44.0};
    drawCoinBalance(canvas, {roll.x, card.y + 10.0, roll.w, 42.0}, ctx.net.profile().killCoins);
    const bool hot = !rollPending_ && roll.contains(mouse);
    ButtonStyle style;
    style.fill = rollPending_ ? kControlMid : kContinue;
    style.textSize = 18.0;
    style.enabled = !rollPending_;
    const std::string action =
        rollPending_ ? "Rolling..." : "Roll for " + std::to_string(kKillCoinRollCost) + " coins";
    button(canvas, roll, action, hot, hot && held && roll.contains(pressedAt_), style);

    if (!previews_) previews_ = pickPreviews();
    drawOdds(ctx, panel, *previews_, live);
    if (fit < 1.0) {
        canvas.restore();
        TextSelect::instance().scaleRunsFrom(firstRun, origin, fit);
    }

    if (!live) return true;
    ctx.window.setCursorShape(hot || close.contains(mouse) ? CursorShape::Hand : CursorShape::Arrow);
    if (clicked(close)) return false;
    if (!rollPending_ && clicked(roll)) {
        rollError_.clear();
        rollPending_ = true;
        ctx.net.requestRollKillCoins();
    }
    return true;
}

} // namespace flix
