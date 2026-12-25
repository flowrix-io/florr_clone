#pragma once
// The client's half of the AFK check (shared/game/afk_check.h): the card the
// server asks for, the dot the player drags, and the answer sent back.
//
// Kept apart from the App so it is one header the HUD draws and the input pass
// asks; the server's notice reaches it through NetClient::handleNotice.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "shared/game/afk_check.h"

namespace afk_view {

struct Rect {
    double x = 0, y = 0, w = 0, h = 0;
    bool contains(double px, double py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};

struct State {
    bool open = false;
    std::uint32_t id = 0;
    std::vector<int> path;
    double secondsGiven = 0;
    double openedAt = -1;         ///< client clock, set on the first frame shown
    bool dragging = false;
    afk_check::Point dot;
    double reached = 0;           ///< furthest along the path the dot has been
    std::vector<afk_check::Point> samples;
    double failedAt = -100;
    bool sent = false;
    double sentAt = 0;
    Rect card;                    ///< last drawn, for the input pass
    double spotX = 0.5;           ///< where on the screen the card is, 0 to 1
    double spotY = 0.5;
    double spotSide = 0.5;        ///< which side of the chat it is on, 0 to 1
    double scale = 1.0;           ///< drawn this much smaller to fit beside the chat
};

/// The least gap between the card and a side of the screen.
inline constexpr double kEdge = 16.0;

/// Where a card `w` by `h` goes on a screen `viewW` by `viewH`: at this check's
/// own spot, whole on the screen and clear of `chat`, which stands on the
/// bottom edge. Above it or beside it, in proportion to the room there is, and
/// drawn smaller (State::scale) where neither side takes it whole. Asked every
/// frame, so a window made smaller brings the card in with it.
inline Rect placeCard(State& s, double viewW, double viewH, double w, double h, const Rect& chat) {
    const Rect all{kEdge, kEdge, viewW - kEdge * 2, viewH - kEdge * 2};
    const double right = chat.x + chat.w + kEdge;
    const Rect sides[2] = {{all.x, all.y, all.w, chat.y - kEdge * 2},
                           {right, all.y, viewW - kEdge - right, all.h}};
    const auto fit = [&](const Rect& r) {
        return std::clamp(std::min(r.w / w, r.h / h), 0.0, 1.0);
    };
    const auto spare = [&](const Rect& r) {
        return fit(r) < 1.0 ? 0.0 : (r.w - w + 1.0) * (r.h - h + 1.0);
    };
    Rect in = all;
    if (chat.w > 0 && chat.h > 0) {
        const double above = spare(sides[0]), beside = spare(sides[1]);
        if (above + beside > 0) in = s.spotSide * (above + beside) < above ? sides[0] : sides[1];
        else in = fit(sides[0]) >= fit(sides[1]) ? sides[0] : sides[1];
    }
    s.scale = std::max(0.3, fit(in));
    const double cw = w * s.scale, ch = h * s.scale;
    const auto along = [](double from, double room, double size, double spot) {
        return from + std::max(0.0, room - size) * std::clamp(spot, 0.0, 1.0);
    };
    return {along(in.x, in.w, cw, s.spotX), along(in.y, in.h, ch, s.spotY), cw, ch};
}

inline State& state() {
    static State s;
    return s;
}

inline void resetDot(State& s) {
    s.dragging = false;
    s.samples.clear();
    s.reached = 0;
    if (!s.path.empty()) s.dot = afk_check::centre(s.path.front());
}

/// True when `text` was the AFK check's notice (consumed, not a chat line).
inline bool take(const std::string& text) {
    const std::string tag = afk_check::kTag;
    if (text.compare(0, tag.size(), tag) != 0) return false;
    State& s = state();
    const std::string rest = text.substr(tag.size());
    if (rest == "done") {
        s = State{};
        return true;
    }
    if (rest == "retry") {
        s.sent = false;
        s.failedAt = s.openedAt >= 0 ? s.sentAt : -100;
        resetDot(s);
        return true;
    }
    const std::size_t a = rest.find(':');
    const std::size_t b = a == std::string::npos ? a : rest.find(':', a + 1);
    if (b == std::string::npos) return true;
    State fresh;
    fresh.open = true;
    fresh.id = static_cast<std::uint32_t>(std::strtoul(rest.substr(0, a).c_str(), nullptr, 10));
    fresh.path = afk_check::decodePath(rest.substr(a + 1, b - a - 1));
    fresh.secondsGiven = std::atof(rest.substr(b + 1).c_str());
    if (fresh.path.size() < 2) return true;
    // Somewhere new each time, so a script cannot know where to press.
    static std::mt19937 random{std::random_device{}()};
    std::uniform_real_distribution<double> anywhere(0.0, 1.0);
    fresh.spotX = anywhere(random);
    fresh.spotY = anywhere(random);
    fresh.spotSide = anywhere(random);
    s = fresh;
    resetDot(s);
    return true;
}

inline bool active() { return state().open; }

/// Whether a press at (x, y) belongs to the card rather than the game.
inline bool capturesMouse(double x, double y) {
    const State& s = state();
    return s.open && s.card.contains(x, y);
}

/// Seconds left, off the client's clock from the frame it first showed.
inline double secondsLeft(double now) {
    const State& s = state();
    if (!s.open || s.openedAt < 0) return s.secondsGiven;
    return std::max(0.0, s.secondsGiven - (now - s.openedAt));
}

/// The line that tells the server the card is on the screen, once, on the first
/// frame it is drawn: the time to finish it runs from there. Else "".
inline std::string shownLine(double now) {
    State& s = state();
    if (!s.open || s.openedAt >= 0) return "";
    s.openedAt = now;
    return std::string(afk_check::kAnswerVerb) + " " + std::to_string(s.id) + " " +
           afk_check::kShownWord;
}

/// One frame of input, the pointer in CELLS from the grid's top-left corner.
/// Returns the chat line to send when the dot reaches the end, else "".
///
/// The dark board is a wall: the dot follows the pointer in small steps, and a
/// step that would leave the path slides along its edge instead.
inline std::string step(afk_check::Point pointer, bool down, bool pressed, double now) {
    State& s = state();
    if (!s.open || s.path.size() < 2) return "";
    if (s.sent) return "";
    const afk_check::Point end = afk_check::centre(s.path.back());
    if (!s.dragging) {
        // Picked up wherever it was left.
        const double dx = pointer.x - s.dot.x, dy = pointer.y - s.dot.y;
        if (pressed && std::sqrt(dx * dx + dy * dy) <= 0.55) {
            s.dragging = true;
            if (s.samples.empty()) s.samples = {s.dot};
        }
        return "";
    }
    if (!down) {   // let go: the dot stays where it is
        s.dragging = false;
        return "";
    }
    afk_check::slideDot(s.path, s.dot, s.reached, pointer, &s.samples);
    while (static_cast<int>(s.samples.size()) > afk_check::kMaxPoints - 2) {
        // Thin it out, keeping the first point: every step stays short.
        std::vector<afk_check::Point> thinner{s.samples.front()};
        for (std::size_t i = 2; i < s.samples.size(); i += 2) thinner.push_back(s.samples[i]);
        if (thinner.back().x != s.samples.back().x || thinner.back().y != s.samples.back().y) {
            thinner.push_back(s.samples.back());
        }
        if (thinner.size() >= s.samples.size()) break;
        s.samples = std::move(thinner);
    }
    const double ex = s.dot.x - end.x, ey = s.dot.y - end.y;
    if (s.reached >= afk_check::pathLength(s.path) - 0.3 && std::sqrt(ex * ex + ey * ey) <= 0.45) {
        s.samples.push_back(s.dot);
        s.dragging = false;
        s.sent = true;
        s.sentAt = now;
        return std::string(afk_check::kAnswerVerb) + " " + std::to_string(s.id) + " " +
               afk_check::encodePoints(s.samples);
    }
    return "";
}

}  // namespace afk_view
