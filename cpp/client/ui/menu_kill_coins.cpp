// The Bounty Keeper's panel, reached through the craft key in NPC range.
#include "client/ui/menus.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "client/ui/item_tile.h"
#include "client/ui/store_window.h"
#include "client/ui/text.h"
#include "client/ui/text_select.h"
#include "shared/game/config.h"
#include "shared/game/npc.h"
#include "shared/game/shop.h"

namespace flix {

using namespace flix::ui;
using namespace flix::ui::store;

namespace {

constexpr Vec2 kOffscreen{-1e9, -1e9};
constexpr std::uint32_t kCoinFace = kKillCoinsSkin.fill;
constexpr double kOddsSwatchWidth = 66.0;
constexpr double kOddsSwatchHeight = 44.0;
constexpr double kOddsGap = 6.0;
constexpr double kOddsLabelSize = 10.5;
constexpr double kOddsPercentSize = 14.0;
constexpr double kRollCardWidth = 260.0;
constexpr double kRollCardHeight = 130.0;
constexpr double kRollButtonWidth = 180.0;
constexpr double kRollButtonHeight = 40.0;
constexpr double kRollButtonSize = 18.0;
/// A rolled card pops in: it starts this much larger and settles at this rate
/// (per second).
constexpr double kRollPop = 0.35;
constexpr double kRollPopRate = 9.0;

/// The kill coin, in a `size` square whose top-left corner is (x, y): a copper
/// disc on its own border shade with a K on it.
/// Render the coin icon.
/// Time O(bytes + pixels), space O(bytes + pixels).
void drawCoinIcon(Canvas& canvas, double x, double y, double size) {
    const Vec2 centre{x + size * 0.5, y + size * 0.5};
    disc(canvas, centre, size * 0.5 - 1.0, kCoinFace, borderOf(kCoinFace), std::max(1.5, size * 0.1));
    text(canvas, "K", centre.x, centre.y, windowText(size * 0.55));
}

/// Render the coin row.
/// Time O(bytes + pixels), space O(bytes + pixels).
void drawCoinRow(Canvas& canvas, Rect button, const std::string& label, double iconBox, double coin,
                 double size) {
    const double row = iconBox + measure(label, size) + textPad(size);
    const double x = button.x + (button.w - row) * 0.5;
    const double inset = (iconBox - coin) * 0.5;
    drawCoinIcon(canvas, x + inset, button.y + (button.h - coin) * 0.5, coin);
    text(canvas, label, x + iconBox + textPad(size) * 0.5, button.y + button.h * 0.5,
         windowText(size, Align::Left));
}

void drawOdds(Canvas& canvas, Rect panel) {
    text(canvas, "Roll a Random Petal", panel.x + panel.w * 0.5, panel.y + kHeadingMiddle,
         windowText(kOffersHeadingSize));
    const std::string earn = "Kill Coins: +" + std::to_string(killCoinsForKill(Rarity::Eternal)) +
                             " Eternal, +" + std::to_string(killCoinsForKill(Rarity::Apex)) +
                             " Apex, +" + std::to_string(killCoinsForKill(Rarity::Universal)) +
                             " Universal kill. The rarer the tier, the rarer the roll.";
    text(canvas, earn, panel.x + panel.w * 0.5, panel.y + kSubMiddle, windowText(kSubSize));

    // The odds: one swatch a tier, its chance under it.
    const double rowWidth =
        kLadderRarityCount * kOddsSwatchWidth + (kLadderRarityCount - 1) * kOddsGap;
    const double rowLeft = panel.x + (panel.w - rowWidth) * 0.5;
    const double rowTop = panel.y + kGridTop;
    const double half = kButtonBorder * 0.5;
    for (int i = 0; i < kLadderRarityCount; ++i) {
        const Rarity tier = static_cast<Rarity>(i);
        const Rect swatch{rowLeft + i * (kOddsSwatchWidth + kOddsGap) + half, rowTop + half,
                          kOddsSwatchWidth - kButtonBorder, kOddsSwatchHeight - kButtonBorder};
        drawFlorrButton(canvas, swatch, rarityColor(tier), kButtonBorder, kButtonRadius, false,
                        false);
        text(canvas, rarityLabel(tier), swatch.x + swatch.w * 0.5, swatch.y + swatch.h * 0.5,
             windowText(kOddsLabelSize));
        char percent[16];
        const double odds = kKillCoinRollOdds[static_cast<std::size_t>(i)];
        std::snprintf(percent, sizeof percent, odds < 1.0 ? "%.1f%%" : "%.0f%%", odds);
        text(canvas, percent, swatch.x + swatch.w * 0.5,
             rowTop + kOddsSwatchHeight + kOddsPercentSize * kLineHeight * 0.5,
             windowText(kOddsPercentSize));
    }
}

} // namespace

Vec2 KillCoinsPanel::size() {
    return {kWindowWidth, kWindowHeight};
}

Rect KillCoinsPanel::bounds(int w, int h) {
    const Rect seat = slotCardBounds(kWindowWidth, kWindowHeight, w, h);
    // The odds and result have a fixed layout. Shrink them together on small screens.
    const double availableWidth = std::max(0.0, w - seat.x - kMenuPadding);
    const double fit = std::min(seat.h / kWindowHeight, availableWidth / kWindowWidth);
    return {seat.x, seat.bottom() - kWindowHeight * fit, kWindowWidth * fit, kWindowHeight * fit};
}

void KillCoinsPanel::reset() {
    // Keep the last petal across openings. A lost reply must not disable Roll forever.
    rollPending_ = false;
    pressedAt_ = kOffscreen;
    alertOpen_ = false;
    alertLines_.clear();
    alert_ = {};
}

bool KillCoinsPanel::render(MenuContext& ctx, bool live) {
    Canvas& canvas = ctx.canvas;
    const double fit = ctx.bounds.w / kWindowWidth;
    if (fit <= 0.0) return true;
    const Rect panel{ctx.bounds.x, ctx.bounds.y, kWindowWidth, kWindowHeight};
    const Vec2 origin{panel.x, panel.y};
    const Vec2 mouse = live ? origin + (ctx.mouse() - origin) / fit : kOffscreen;
    const bool held = live && ctx.window.mouseDown(MouseButton::Left);
    if (live && ctx.pressed()) pressedAt_ = mouse;
    const auto clicked = [&](Rect r) {
        return live && ctx.released() && r.contains(mouse) && r.contains(pressedAt_);
    };

    KillCoinOutcome& answer = ctx.net.killCoinOutcome();
    if (answer.pending) {
        answer.pending = false;
        rollPending_ = false;
        if (answer.ok) {
            rolledPetal_ = answer.petalIndex;
            rolledRarity_ = answer.rarity;
            rolledAt_ = ctx.timeSeconds;
        } else {
            alertOpen_ = true;
            alertLines_ = wrapMessage("Roll failed: " + answer.message, kDialogLineSize, 260.0);
        }
    }

    const Vec2 under = alertOpen_ ? kOffscreen : mouse;
    const auto firstRun = TextSelect::instance().runs().size();
    if (fit < 1.0) {
        canvas.save();
        canvas.translate(static_cast<float>(origin.x), static_cast<float>(origin.y));
        canvas.scale(static_cast<float>(fit), static_cast<float>(fit));
        canvas.translate(static_cast<float>(-origin.x), static_cast<float>(-origin.y));
    }
    const Rect close = drawHeader(canvas, panel, kKillCoinNpcName, under, pressedAt_, held);
    const double centre = panel.x + panel.w * 0.5;
    const Rect label{centre - kTabWidth * 0.5, panel.y + kStripTop + 10.0, kTabWidth, kTabHeight};
    drawFlorrButton(canvas, label, kWindowRim, kButtonBorder, kButtonRadius, false, true);
    text(canvas, "Kill Coins", centre, label.y + label.h * 0.5, windowText(kTabSize));
    const Rect icon = drawBalance(canvas, panel, withSeparators(ctx.net.profile().killCoins),
                                  "You gain Kill Coins by defeating Eternal, Apex", "and Universal mobs.");
    drawCoinIcon(canvas, icon.x, icon.y, icon.w);
    drawOdds(canvas, panel);

    const double rowTop = panel.y + kGridTop;
    const double half = kButtonBorder * 0.5;
    // The last roll's card: the petal, popping in as it lands, and its name.
    const double cardTop = rowTop + kOddsSwatchHeight + kOddsPercentSize * kLineHeight + 16.0;
    const Rect card{panel.x + (panel.w - kRollCardWidth) * 0.5, cardTop, kRollCardWidth,
                    kRollCardHeight};
    fillQuadRound(canvas, card, kPlateRadius, kWindowRim);
    const Rect tileRect{card.x + (card.w - kTile) * 0.5, card.y + 10.0, kTile, kTile};
    if (knownPetal(rolledPetal_)) {
        const double since = std::max(0.0, ctx.timeSeconds - rolledAt_);
        const double scale = 1.0 + kRollPop * std::exp(-kRollPopRate * since);
        const Vec2 middle{tileRect.x + tileRect.w * 0.5, tileRect.y + tileRect.h * 0.5};
        canvas.save();
        canvas.translate(static_cast<float>(middle.x), static_cast<float>(middle.y));
        canvas.scale(static_cast<float>(scale), static_cast<float>(scale));
        canvas.translate(static_cast<float>(-middle.x), static_cast<float>(-middle.y));
        ItemTile tile;
        tile.petalIndex = rolledPetal_;
        tile.rarity = rolledRarity_;
        tile.timeSeconds = ctx.timeSeconds;
        drawItemTile(canvas, ctx.sprites, tileRect, tile);
        canvas.restore();
        const std::string name = std::string(rarityLabel(rolledRarity_)) + " " +
                                 content().petal(rolledPetal_).name;
        text(canvas, name, card.x + card.w * 0.5, tileRect.bottom() + 20.0,
             windowText(kTabSize, Align::Centre, rarityColor(rolledRarity_)));
    } else {
        drawFlorrButton(canvas,
                        {tileRect.x + half, tileRect.y + half, tileRect.w - kButtonBorder,
                         tileRect.h - kButtonBorder},
                        kDialogGrey, kButtonBorder, kButtonRadius, false, false);
        text(canvas, "?", tileRect.x + tileRect.w * 0.5, tileRect.y + tileRect.h * 0.5,
             windowText(40.0));
        text(canvas, "Your roll shows up here", card.x + card.w * 0.5, tileRect.bottom() + 20.0,
             windowText(kSubSize));
    }

    const Rect roll{centre - kRollButtonWidth * 0.5, card.bottom() + 14.0,
                    kRollButtonWidth, kRollButtonHeight};
    const bool hot = !rollPending_ && roll.contains(under);
    drawFlorrButton(canvas, roll, rollPending_ ? kControlMid : kCoinFace, kButtonBorder,
                    kButtonRadius, hot, hot && held && roll.contains(pressedAt_));
    drawCoinRow(canvas, roll, "Roll  " + std::to_string(kKillCoinRollCost), 30.0, 24.0,
                kRollButtonSize);

    Rect dismiss{};
    if (alert_.advance(alertOpen_, ctx.dt)) {
        alert_.dim(canvas, panel);
        dismiss = alert_.drawMessage(canvas, panel, alertLines_, alertOpen_ ? mouse : kOffscreen,
                                     pressedAt_, held);
    }
    drawFlorrRim(canvas, panel, kWindowRim);
    if (fit < 1.0) {
        canvas.restore();
        TextSelect::instance().scaleRunsFrom(firstRun, origin, fit);
    }

    if (!live) return true;
    const bool hand = alertOpen_ ? dismiss.contains(mouse) : hot || close.contains(mouse);
    ctx.window.setCursorShape(hand ? CursorShape::Hand : CursorShape::Arrow);
    if (alertOpen_) {
        ctx.wantsText = true;
        if (clicked(dismiss) || ctx.window.keyPressed(Key::Enter) || ctx.window.keyPressed(Key::Escape))
            alertOpen_ = false;
        return true;
    }
    if (clicked(close)) return false;
    if (!rollPending_ && clicked(roll)) {
        rollPending_ = true;
        ctx.net.requestRollKillCoins();
    }
    return true;
}

} // namespace flix
