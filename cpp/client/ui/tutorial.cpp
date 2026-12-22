// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "client/ui/tutorial.h"
#include "client/ui/tutorial_steps.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "client/minimap.h"
#include "client/net_client.h"
#include "client/ui/draw.h"
#include "client/ui/menu_style.h"
#include "client/ui/menus.h"
#include "client/ui/text.h"
#include "client/ui/text_select.h"
#include "client/ui/theme.h"
#include "shared/core/text.h"

namespace flix::ui {

namespace {

constexpr double kCardTop = 60.0;
constexpr double kCardMaxWidth = 500.0;
constexpr double kPadX = 16.0;
constexpr double kPadY = 14.0;
constexpr double kCardRadius = 6.0;
constexpr double kCardAlpha = 0.5;

constexpr double kHeadSize = 24.0;
constexpr double kTitleGap = 10.0;
constexpr double kCopySize = 16.0;
constexpr double kBodyLeading = 1.4;
constexpr double kBodyGap = 14.0;
constexpr double kAsideAlpha = 0.56;

constexpr double kLabelSize = 16.0;
constexpr double kButtonPadX = 14.0;
constexpr double kButtonH = 32.0;
constexpr double kButtonGap = 10.0;
constexpr double kButtonRim = 3.0;
constexpr double kButtonRadius = 3.0;
constexpr std::uint32_t kSkipFill = 0x666666u;
constexpr std::uint32_t kSkipArmedFill = 0xBB5555u;
constexpr std::uint32_t kNextFill = kContinue;

constexpr double kCounterSize = 14.0;
constexpr double kCounterAlpha = 0.7;

constexpr double kDotRadius = 4.5;
constexpr double kDotGap = 6.0;
constexpr double kDotsGap = 12.0;
constexpr double kDotRim = 1.5;
constexpr double kActiveDotScale = 1.3;
constexpr std::uint32_t kDotIdle = 0x777777u;

constexpr double kIntroSeconds = 0.3;
constexpr double kStartDelay = 1.0;
constexpr double kSkipArmSeconds = 4.0;
constexpr double kShadowSigma = 10.0;

constexpr std::uint32_t kHighlight = 0xFFFF00u;
constexpr double kHighlightAlpha = 0.8;
constexpr double kHighlightRadius = 3.0;

// Ubuntu's line metrics keep the heading and body on the same baseline grid.
constexpr double kHheaAscent = 0.932;
constexpr double kHheaDescent = 0.189;
constexpr double kHheaLineGap = 0.028;

// Get the CSS ascent.
// Time O(1), space O(1).
double cssAscent(double size) {
    return std::round(kHheaAscent * size);
}
// Get the CSS descent.
// Time O(1), space O(1).
double cssDescent(double size) {
    return std::round(kHheaDescent * size);
}

// Calculate the normal line height.
// Time O(1), space O(1).
double normalLineHeight(double size) {
    return cssAscent(size) + cssDescent(size) + kHheaLineGap * size;
}

// Center the text vertically by sharing the extra space above and below it.
// Find the baseline in the selected area.
// Time O(1), space O(1).
double baselineIn(double size, double lineHeight) {
    return (lineHeight - (cssAscent(size) + cssDescent(size))) * 0.5 + cssAscent(size);
}

// Get the baseline pixel.
// Time O(1), space O(1).
double baselinePixel(double y) {
    return std::round(y);
}

// Get the snapped.
// Time O(1), space O(1).
Rect snapped(Rect r) {
    const double x = std::round(r.x);
    const double y = std::round(r.y);
    return Rect{x, y, std::round(r.x + r.w) - x, std::round(r.y + r.h) - y};
}

// Solve for the point on the curve whose x coordinate matches the elapsed time.
// Get the cubic bezier.
// Time O(1), space O(1).
double cubicBezier(double x1, double y1, double x2, double y2, double x) {
    if (x <= 0.0) return 0.0;
    if (x >= 1.0) return 1.0;
    // Calculate the position along one axis.
    // Callback time O(1), space O(1).
    const auto axis = [](double p1, double p2, double t) {
        const double u = 1.0 - t;
        return 3.0 * u * u * t * p1 + 3.0 * u * t * t * p2 + t * t * t;
    };
    // Get the slope.
    // Callback time O(1), space O(1).
    const auto slope = [](double p1, double p2, double t) {
        const double u = 1.0 - t;
        return 3.0 * u * u * p1 + 6.0 * u * t * (p2 - p1) + 3.0 * t * t * (1.0 - p2);
    };
    double t = x;
    for (int i = 0; i < 8; ++i) {
        const double error = axis(x1, x2, t) - x;
        const double d = slope(x1, x2, t);
        if (std::fabs(error) < 1e-6 || std::fabs(d) < 1e-6) break;
        t = clamp(t - error / d, 0.0, 1.0);
    }
    return axis(y1, y2, t);
}

// Ease out.
// Time O(1), space O(1).
double easeOut(double t) {
    return cubicBezier(0.0, 0.0, 0.58, 1.0, t);
}

// --- description parsing -----------------------------------------------------

/// One word of a description, or a forced break.
struct Word {
    std::string text;
    bool italic = false;
    bool lineBreak = false;
};

// The layout adds the spaces between words.
// Parse the description.
// Time O(items * bytes), space O(bytes + items) (amortized).
std::vector<Word> parseDescription(const std::string& html) {
    std::vector<Word> words;
    bool italic = false;
    std::string current;
    // Write the pending output.
    // Callback time O(bytes), space O(bytes) (amortized).
    const auto flush = [&] {
        if (current.empty()) return;
        Word word;
        word.text = current;
        word.italic = italic;
        words.push_back(word);
        current.clear();
    };

    for (std::size_t i = 0; i < html.size();) {
        const char c = html[i];
        if (c == '<') {
            const std::size_t close = html.find('>', i);
            if (close == std::string::npos) break;
            const std::string tag = lowerCase(html.substr(i + 1, close - i - 1));
            if (tag == "em") {
                flush();
                italic = true;
            } else if (tag == "/em") {
                flush();
                italic = false;
            } else if (tag == "br" || tag == "br/" || tag == "br /") {
                flush();
                Word brk;
                brk.lineBreak = true;
                words.push_back(brk);
            }
            i = close + 1;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            flush();
            ++i;
            continue;
        }
        current += c;
        ++i;
    }
    flush();
    return words;
}

/// Outlined white text on the card: the tooltip's own lettering.
/// Format the card text.
/// Time O(1), space O(1).
TextStyle cardText(double size, Align align = Align::Left) {
    TextStyle style = labelStyle(size, kPaper);
    style.roundJoin = true;
    style.align = align;
    style.baseline = Baseline::Alphabetic;
    return style;
}

// Measure the button width.
// Time O(bytes), space O(bytes).
double buttonWidth(const char* label) {
    return measure(label, kLabelSize) + (kButtonPadX + kButtonRim) * 2.0;
}

// Get the card button.
// Time O(1), space O(1).
ButtonStyle cardButton(std::uint32_t fill) {
    ButtonStyle style;
    style.fill = fill;
    style.outlineWidth = kButtonRim;
    style.radius = kButtonRadius;
    style.textSize = kLabelSize;
    return style;
}

} // namespace

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

// Start the game.
// Time O(1), space O(1).
void Tutorial::beginGame(const ClientSettings& settings, double nowSeconds, bool force) {
    visible_ = false;
    pending_ = false;
    if (settings.tutorialCompleted && !force) return;

    visible_ = force;
    pending_ = !force;
    pendingUntil_ = nowSeconds + kStartDelay;
    step_ = 0;
    stepShownAt_ = nowSeconds;
    advanceAt_ = -1;
    skipArmed_ = false;
    overSkip_ = false;
    overNext_ = false;
    pressing_ = false;
    lastLoadout_.clear();
    movementDetected_ = false;
    petalsExtended_ = false;
    inventoryOpened_ = false;
    itemEquipped_ = false;
    craftingOpened_ = false;
    // Skip the intro for screenshots.
    shownAt_ = force ? nowSeconds - kIntroSeconds : nowSeconds;
}

// End the game.
// Time O(1), space O(1).
void Tutorial::endGame() {
    visible_ = false;
    pending_ = false;
    skipArmed_ = false;
}

// Show the step.
// Time O(1), space O(1).
void Tutorial::showStep(int index, double nowSeconds) {
    step_ = index;
    stepShownAt_ = nowSeconds;
    advanceAt_ = -1;
    skipArmed_ = false;
}

// Advance the tutorial.
// Time O(1), space O(1).
void Tutorial::advance(ClientSettings& settings, double nowSeconds) {
    ++step_;
    settings.tutorialStep = step_;
    if (step_ >= kTutorialStepCount) {
        finish(settings);
        return;
    }
    showStep(step_, nowSeconds);
}

// Finish the current operation.
// Time O(1), space O(1).
void Tutorial::finish(ClientSettings& settings) {
    visible_ = false;
    pending_ = false;
    skipArmed_ = false;
    settings.tutorialCompleted = true;
}

// Check the condition met.
// Time O(1), space O(1).
bool Tutorial::conditionMet() const {
    switch (kTutorialSteps[step_].gesture) {
        case TutorialGesture::Movement:
            return movementDetected_;
        case TutorialGesture::ExtendPetals:
            return petalsExtended_;
        case TutorialGesture::OpenInventory:
            return inventoryOpened_;
        case TutorialGesture::EquipPetal:
            return itemEquipped_;
        case TutorialGesture::OpenCrafting:
            return craftingOpened_;
        case TutorialGesture::None:
            break;
    }
    return false;
}

// Check the captures mouse.
// Time O(1), space O(1).
bool Tutorial::capturesMouse(Vec2 mouse) const {
    return visible_ && transformed(cached_, cached_.card).contains(mouse);
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

// Get the transformed.
// Time O(1), space O(1).
Rect Tutorial::transformed(const Layout& l, Rect r) {
    const double cx = l.card.x + l.card.w * 0.5;
    const double cy = l.card.y + l.card.h * 0.5;
    return Rect{cx + l.offset.x + (r.x - cx) * l.scale, cy + l.offset.y + (r.y - cy) * l.scale,
                r.w * l.scale, r.h * l.scale};
}

// Measure the card.
// Time O(bytes + T), space O(bytes + S).
Tutorial::Layout Tutorial::measureCard(int viewWidth) const {
    Layout out;
    const TutorialStep& step = kTutorialSteps[step_];
    const bool showSkip = step.skipButton;
    const bool showNext = step.gesture == TutorialGesture::None;

    const std::vector<Word> words = parseDescription(step.description);
    const double space = measure(" ", kCopySize);

    // Measure the natural width first, then wrap at the available width.
    // Wrap the tutorial text into lines.
    // Callback time O(words * bytes), space O(words + bytes) (amortized).
    const auto wrap = [&](double limit) {
        std::vector<Line> lines;
        lines.emplace_back();
        double x = 0;
        for (const Word& word : words) {
            if (word.lineBreak) {
                // Consecutive breaks leave a blank line.
                lines.emplace_back();
                x = 0;
                continue;
            }
            const double width = measure(word.text, kCopySize);
            // Allow for rounding at the right edge.
            if (!lines.back().pieces.empty() && x + space + width > limit + 0.001) {
                lines.emplace_back();
                x = 0;
            }
            const bool leading = !lines.back().pieces.empty();
            const std::string text = (leading ? " " : "") + word.text;
            if (leading && lines.back().pieces.back().italic == word.italic) {
                lines.back().pieces.back().text += text;
            } else {
                Piece piece;
                piece.text = text;
                piece.italic = word.italic;
                piece.x = x;
                lines.back().pieces.push_back(piece);
            }
            x += leading ? space + width : width;
        }
        return lines;
    };

    // Get the widest.
    // Callback time O(lines * pieces + T), space O(S) (including measure()).
    const auto widest = [&](const std::vector<Line>& lines) {
        double best = 0;
        for (const Line& line : lines) {
            double width = 0;
            for (const Piece& piece : line.pieces)
                width += measure(piece.text, kCopySize);
            best = std::max(best, width);
        }
        return best;
    };

    const double titleWidth = measure(step.title, kHeadSize);
    const double skipWidth = buttonWidth("Skip Tutorial");
    const double armedWidth = buttonWidth("Are you sure?");
    const double nextWidth = buttonWidth("Next");
    const double counterWidth =
        measure(std::to_string(step_ + 1) + " / " + std::to_string(kTutorialStepCount), kCounterSize);

    double buttonsWidth = 0;
    if (showSkip) buttonsWidth += skipArmed_ ? armedWidth : skipWidth;
    if (showNext) buttonsWidth += nextWidth;
    if (showSkip && showNext) buttonsWidth += kButtonGap;

    const double maxContent =
        std::max({titleWidth, widest(wrap(1e9)), buttonsWidth + kButtonGap + counterWidth});
    const double cardW = std::min({kCardMaxWidth, maxContent + 2 * kPadX, viewWidth - 2 * kPadX});
    // On narrow screens the minimap and its caption sit behind the first few lines.
    const double margin = (viewWidth - cardW) * 0.5;
    constexpr double kMapCaptionSpace = 40.0;
    const double cardTop = margin < kMinimapSize + 2 * kMinimapPadding
                               ? kMinimapPadding + kMinimapSize + kMapCaptionSpace
                               : kCardTop;
    out.contentW = cardW - kPadX * 2.0;
    out.lines = wrap(out.contentW);

    out.card = Rect{margin, cardTop, cardW, 0};
    out.contentX = out.card.x + kPadX;

    double y = cardTop + kPadY;
    const double titleBox = normalLineHeight(kHeadSize);
    out.titleBaseline = y + baselineIn(kHeadSize, titleBox);
    y += titleBox + kTitleGap;

    const double bodyLine = kCopySize * kBodyLeading;
    out.firstBaseline = y + baselineIn(kCopySize, bodyLine);
    y += bodyLine * static_cast<double>(out.lines.size()) + kBodyGap;

    const double rowH = std::max(buttonsWidth > 0 ? kButtonH : 0.0, normalLineHeight(kCounterSize));
    double bx = out.contentX;
    const double by = y + (rowH - kButtonH) * 0.5;
    if (showSkip) {
        out.skip = Rect{bx, by, skipArmed_ ? armedWidth : skipWidth, kButtonH};
        bx += out.skip.w + kButtonGap;
    }
    if (showNext) out.next = Rect{bx, by, nextWidth, kButtonH};
    out.counterBaseline = y + (rowH - normalLineHeight(kCounterSize)) * 0.5 +
                          baselineIn(kCounterSize, normalLineHeight(kCounterSize));
    y += rowH + kDotsGap;

    out.dotsTop = y;
    y += kDotRadius * 2.0;
    out.card.h = y + kPadY - cardTop;

    return out;
}

// Lay out the tutorial.
// Time O(T), space O(S) (including measureCard()).
const Tutorial::Layout& Tutorial::layout(int viewWidth, double nowSeconds) {
    if (cachedWidth_ != viewWidth || cachedStep_ != step_ || cachedArmed_ != skipArmed_) {
        cached_ = measureCard(viewWidth);
        cachedWidth_ = viewWidth;
        cachedStep_ = step_;
        cachedArmed_ = skipArmed_;
    }
    // During the intro only the transform changes. Text wrapping and button
    // placement stay the same for drawing and hit testing.
    const double t = clamp((nowSeconds - shownAt_) / kIntroSeconds, 0.0, 1.0);
    const double progress = t < 1.0 ? easeOut(t) : 1.0;
    cached_.scale = 0.9 + 0.1 * progress;
    cached_.offset = Vec2{0.0, -20.0 * (1.0 - progress)};
    cached_.alpha = progress;
    return cached_;
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

// Note the gestures.
// Time O(1), space O(1).
void Tutorial::noteGestures(const Gestures& gestures) {
    if (!pending_ && !visible_) return;
    if (gestures.moved) movementDetected_ = true;
    if (gestures.extended) petalsExtended_ = true;
    if (gestures.inventoryOpen) inventoryOpened_ = true;
    if (gestures.craftingOpen) craftingOpened_ = true;
}

// Update the tutorial.
// Time O(slots + T), space O(slots + S) (including layout()).
void Tutorial::update(Window& window, ClientSettings& settings, const Profile& profile,
                      double nowSeconds) {
    if (!pending_ && !visible_) return;

    if (window.keyPressed(Key::W) || window.keyPressed(Key::A) || window.keyPressed(Key::S) ||
        window.keyPressed(Key::D) || window.keyPressed(Key::Up) || window.keyPressed(Key::Down) ||
        window.keyPressed(Key::Left) || window.keyPressed(Key::Right)) {
        movementDetected_ = true;
    }
    if (window.keyPressed(Key::Space)) petalsExtended_ = true;
    if (window.keyPressed(Key::Z)) inventoryOpened_ = true;
    if (window.keyPressed(Key::C)) craftingOpened_ = true;

    // Removing a petal should never count as equipping one.
    std::vector<std::uint32_t> loadout;
    loadout.reserve(profile.loadout.size());
    for (const Profile::Slot& slot : profile.loadout) {
        loadout.push_back(slot.empty() ? 0xFFFFFFFFu
                                       : (static_cast<std::uint32_t>(slot.petalIndex) << 8) |
                                             static_cast<std::uint32_t>(slot.rarity));
    }
    if (!loadout.empty()) {
        if (loadout.size() == lastLoadout_.size()) {
            for (std::size_t i = 0; i < loadout.size(); ++i) {
                if (loadout[i] != lastLoadout_[i] && loadout[i] != 0xFFFFFFFFu) {
                    itemEquipped_ = true;
                }
            }
        }
        lastLoadout_ = loadout;
    }

    if (pending_) {
        if (nowSeconds < pendingUntil_) return;
        pending_ = false;
        visible_ = true;
        shownAt_ = nowSeconds;
        showStep(0, nowSeconds);
    }

    const Layout& current = layout(window.width(), nowSeconds);
    const Vec2 mouse{window.mouseX(), window.mouseY()};
    const Rect skip = transformed(current, current.skip);
    const Rect next = transformed(current, current.next);
    const bool overSkip = current.skip.w > 0 && skip.contains(mouse);
    const bool overNext = current.next.w > 0 && next.contains(mouse);
    if (overSkip || overNext) window.setCursorShape(CursorShape::Hand);

    overSkip_ = overSkip;
    overNext_ = overNext;
    pressing_ = window.mouseDown(MouseButton::Left);

    if (skipArmed_ && nowSeconds >= skipArmedUntil_) skipArmed_ = false;

    if (window.mouseReleased(MouseButton::Left)) {
        if (overSkip) {
            if (skipArmed_) {
                finish(settings);
                return;
            }
            skipArmed_ = true;
            skipArmedUntil_ = nowSeconds + kSkipArmSeconds;
        } else if (overNext) {
            advance(settings, nowSeconds);
            if (!visible_) return;
        } else {
            skipArmed_ = false;
        }
    }

    // Wait half a second after detecting the gesture so the player sees the result.
    if (kTutorialSteps[step_].gesture != TutorialGesture::None) {
        if (advanceAt_ < 0 && conditionMet()) {
            const double since = std::max(0.0, nowSeconds - stepShownAt_);
            advanceAt_ = stepShownAt_ + 0.1 * std::ceil(since / 0.1) + 0.5;
        }
        if (advanceAt_ >= 0 && nowSeconds >= advanceAt_) {
            advance(settings, nowSeconds);
            if (!visible_) return;
        }
    }

    if (cachedStep_ != step_ || cachedArmed_ != skipArmed_) layout(window.width(), nowSeconds);
}

// ---------------------------------------------------------------------------
// Paint
// ---------------------------------------------------------------------------

// Render the tutorial.
// Time O(lines * pieces + bytes + T), space O(bytes + S).
void Tutorial::draw(Canvas& canvas, Rect highlightCard) {
    if (!visible_) return;
    const Layout& l = cached_;

    if (kTutorialSteps[step_].highlightCrafting && highlightCard.w > 0 && highlightCard.h > 0) {
        constexpr double kBand = 2.0;
        constexpr int kBands = 12;
        const double falloff = kShadowSigma * std::sqrt(2.0);
        canvas.save();
        canvas.setLineCap("butt");
        canvas.setLineJoin("round");
        canvas.setLineWidth(static_cast<float>(kBand));
        for (int i = 0; i < kBands; ++i) {
            const double d = (i + 0.5) * kBand;
            setStroke(canvas, kHighlight, kHighlightAlpha * 0.5 * std::erfc(d / falloff));
            canvas.beginPath();
            canvas.roundRect(static_cast<float>(highlightCard.x - d),
                             static_cast<float>(highlightCard.y - d),
                             static_cast<float>(highlightCard.w + d * 2.0),
                             static_cast<float>(highlightCard.h + d * 2.0),
                             static_cast<float>(kHighlightRadius + d));
            canvas.stroke();
        }
        canvas.restore();
    }

    const TutorialStep& step = kTutorialSteps[step_];

    canvas.save();
    canvas.setGlobalAlpha(static_cast<float>(l.alpha));
    if (l.scale != 1.0 || l.offset.x != 0.0 || l.offset.y != 0.0) {
        const double cx = l.card.x + l.card.w * 0.5;
        const double cy = l.card.y + l.card.h * 0.5;
        canvas.translate(static_cast<float>(cx + l.offset.x), static_cast<float>(cy + l.offset.y));
        canvas.scale(static_cast<float>(l.scale), static_cast<float>(l.scale));
        canvas.translate(static_cast<float>(-cx), static_cast<float>(-cy));
    }

    const Rect plateBox = snapped(l.card);
    setFill(canvas, kInk, kCardAlpha);
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(plateBox.x), static_cast<float>(plateBox.y),
                     static_cast<float>(plateBox.w), static_cast<float>(plateBox.h),
                     static_cast<float>(kCardRadius));
    canvas.fill();

    TextCaptureScope off(false);
    text(canvas, step.title, l.contentX, baselinePixel(l.titleBaseline), cardText(kHeadSize));

    const TextStyle body = cardText(kCopySize);
    double baseline = l.firstBaseline;
    for (const Line& line : l.lines) {
        for (const Piece& piece : line.pieces) {
            paintRun(canvas, piece.text, l.contentX + piece.x, baselinePixel(baseline), body, 1.0,
                     piece.italic ? kAsideAlpha : 1.0);
        }
        baseline += kCopySize * kBodyLeading;
    }

    if (l.skip.w > 0) {
        button(canvas, snapped(l.skip), skipArmed_ ? "Are you sure?" : "Skip Tutorial", overSkip_,
               overSkip_ && pressing_, cardButton(skipArmed_ ? kSkipArmedFill : kSkipFill));
    }
    if (l.next.w > 0) {
        button(canvas, snapped(l.next), "Next", overNext_, overNext_ && pressing_,
               cardButton(kNextFill));
    }

    const std::string counter = std::to_string(step_ + 1) + " / " + std::to_string(kTutorialStepCount);
    const Vec2 counterPen = textPen(counter, l.contentX + l.contentW, baselinePixel(l.counterBaseline),
                                    cardText(kCounterSize, Align::Right));
    paintRun(canvas, counter, counterPen.x, counterPen.y, cardText(kCounterSize), 1.0, kCounterAlpha);

    const double pitch = kDotRadius * 2.0 + kDotGap;
    const double dotsWidth = kTutorialStepCount * pitch - kDotGap;
    const double dotsX = l.card.x + l.card.w * 0.5 - dotsWidth * 0.5 + kDotRadius;
    for (int i = 0; i < kTutorialStepCount; ++i) {
        const bool active = i == step_;
        disc(canvas, Vec2{dotsX + i * pitch, l.dotsTop + kDotRadius},
             kDotRadius * (active ? kActiveDotScale : 1.0), active ? kPaper : kDotIdle, kInk, kDotRim);
    }

    canvas.setGlobalAlpha(1.0f);
    canvas.restore();
}

} // namespace flix::ui
