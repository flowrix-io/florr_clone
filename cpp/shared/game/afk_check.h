#pragma once
// The AFK check, as florr.io has it: a card with a winding path, and the
// player drags a dot from one end of it to the other without leaving it.
//
// The server picks the path and judges the answer; the client only draws it
// and records where the pointer went. Shared so both read the same grid.
//
// Path: a run of cells on a kCols x kRows grid, each next to the one before,
// never revisiting one, from the left column to the right column. Sent as one
// base-36 character per cell (y * kCols + x).
//
// Answer: where the dot was dragged, as points in fifths of a cell, two
// base-36 characters per point (x then y). The server checks every point is on
// the path, that the drag starts at the start and ends at the end, that it
// moves along the path without jumping, and that it took a human amount of
// time.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace afk_check {

inline constexpr int kCols = 7;
inline constexpr int kRows = 5;
/// Answer points are in this many steps per cell.
inline constexpr int kSub = 5;
/// The path drawn is this wide, in cells; the dot may stray this far from the
/// middle of it before the drag is lost.
inline constexpr double kHalfWidth = 0.32;
/// What the server allows for the rounding of the answer's points.
inline constexpr double kJudgeSlack = 0.14;
/// Points the answer may carry (the chat line is capped at 200 characters).
inline constexpr int kMaxPoints = 90;
/// Seconds to finish it, from when the card is first on the player's screen.
inline constexpr double kAnswerSeconds = 60.0;
/// What the server allows past that for the messages each way, so the card's
/// own countdown always reaches zero first.
inline constexpr double kGraceSeconds = 5.0;
/// A client that has not said the card is up has this long in all: a tab in
/// the background draws nothing, so it cannot say so.
inline constexpr double kUnseenSeconds = 120.0;
/// Faster than this, nobody dragged it by hand.
inline constexpr double kFastestMillis = 900.0;

/// Notice tag the server prompts with: "afk-check:<id>:<cells>:<seconds>",
/// "afk-check:done" when passed, "afk-check:retry" when an answer was refused.
inline constexpr const char* kTag = "\x01" "afk-check:";
/// Chat command the client answers with: "/afkcheck <id> <points>". It says
/// "/afkcheck <id> shown" first, on the frame the card appears.
inline constexpr const char* kAnswerVerb = "/afkcheck";
inline constexpr const char* kShownWord = "shown";

struct Point {
    double x = 0;
    double y = 0;
};

inline char digit36(int v) { return static_cast<char>(v < 10 ? '0' + v : 'a' + (v - 10)); }
inline int value36(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    return -1;
}

/// A cell's centre, in cells.
inline Point centre(int cell) { return {cell % kCols + 0.5, cell / kCols + 0.5}; }

inline std::string encodePath(const std::vector<int>& cells) {
    std::string out;
    for (const int c : cells) out += digit36(c);
    return out;
}
inline std::vector<int> decodePath(const std::string& text) {
    std::vector<int> cells;
    for (const char c : text) {
        const int v = value36(c);
        if (v < 0 || v >= kCols * kRows) return {};
        cells.push_back(v);
    }
    return cells;
}

/// Distance from `p` to the path, and how far along the path (in cells) the
/// nearest point is.
inline void nearest(const std::vector<int>& path, Point p, double& distance, double& along) {
    distance = 1e9;
    along = 0;
    double run = 0;
    for (std::size_t i = 0; i + 1 < path.size(); ++i) {
        const Point a = centre(path[i]);
        const Point b = centre(path[i + 1]);
        const double vx = b.x - a.x, vy = b.y - a.y;
        const double len2 = vx * vx + vy * vy;
        double t = len2 > 0 ? ((p.x - a.x) * vx + (p.y - a.y) * vy) / len2 : 0;
        t = std::clamp(t, 0.0, 1.0);
        const double qx = a.x + vx * t - p.x, qy = a.y + vy * t - p.y;
        const double d = std::sqrt(qx * qx + qy * qy);
        const double len = std::sqrt(len2);
        if (d < distance) {
            distance = d;
            along = run + t * len;
        }
        run += len;
    }
}

inline double pathLength(const std::vector<int>& path) {
    return path.size() > 1 ? static_cast<double>(path.size() - 1) : 0.0;
}

inline std::string encodePoints(const std::vector<Point>& points) {
    std::string out;
    for (const Point& p : points) {
        const int x = std::clamp(static_cast<int>(std::lround(p.x * kSub)), 0, kCols * kSub);
        const int y = std::clamp(static_cast<int>(std::lround(p.y * kSub)), 0, kRows * kSub);
        out += digit36(std::min(x, 35));
        out += digit36(std::min(y, 35));
    }
    return out;
}
inline std::vector<Point> decodePoints(const std::string& text) {
    std::vector<Point> points;
    if (text.size() % 2 != 0) return {};
    for (std::size_t i = 0; i + 1 < text.size(); i += 2) {
        const int x = value36(text[i]);
        const int y = value36(text[i + 1]);
        if (x < 0 || y < 0) return {};
        points.push_back({static_cast<double>(x) / kSub, static_cast<double>(y) / kSub});
    }
    return points;
}

/// Whether `points` drag the dot along `path` from its start to its end.
inline bool judge(const std::vector<int>& path, const std::vector<Point>& points) {
    if (path.size() < 2 || points.size() < 3 || static_cast<int>(points.size()) > kMaxPoints) {
        return false;
    }
    const double length = pathLength(path);
    double previous = 0;
    double furthest = 0;
    Point last{};
    for (std::size_t i = 0; i < points.size(); ++i) {
        double distance = 0, along = 0;
        nearest(path, points[i], distance, along);
        if (distance > kHalfWidth + kJudgeSlack) return false;
        if (i == 0) {
            if (along > 0.6) return false;
        } else {
            // A drag, not a teleport: no step longer than a cell and a half,
            // in the board or along the path. Backing up is allowed; jumping
            // to another stretch of the path through a wall is not.
            const double sx = points[i].x - last.x, sy = points[i].y - last.y;
            if (std::sqrt(sx * sx + sy * sy) > 1.5) return false;
            if (std::abs(along - previous) > 1.5) return false;
        }
        previous = along;
        furthest = std::max(furthest, along);
        last = points[i];
    }
    return furthest >= length - 0.6 && previous >= length - 0.6;
}

/// The point of the path nearest `p` whose distance along the path is within
/// [lo, hi], and that distance. Kept to a window so the dot never hops into a
/// neighbouring stretch of the path through a wall.
inline Point nearestInWindow(const std::vector<int>& path, Point p, double lo,
                                       double hi, double& along) {
    Point best = centre(path.front());
    double bestD = 1e18;
    along = 0;
    double run = 0;
    for (std::size_t i = 0; i + 1 < path.size(); ++i, run += 1.0) {
        if (run + 1.0 < lo || run > hi) continue;
        const Point a = centre(path[i]);
        const Point b = centre(path[i + 1]);
        const double vx = b.x - a.x, vy = b.y - a.y;
        double t = (p.x - a.x) * vx + (p.y - a.y) * vy;   // segments are one cell long
        t = std::clamp(t, std::max(0.0, lo - run), std::min(1.0, hi - run));
        const Point q{a.x + vx * t, a.y + vy * t};
        const double dx = p.x - q.x, dy = p.y - q.y;
        const double d = dx * dx + dy * dy;
        if (d < bestD) {
            bestD = d;
            best = q;
            along = run + t;
        }
    }
    return best;
}


/// Moves the dot toward `target` the way the card does: in small steps, and a
/// step that would leave the path slides along its edge instead -- the board
/// is a wall. `reached` is how far along the path the dot is. When `samples`
/// is given, the dot's track is added to it a point every 0.3 cells.
inline void slideDot(const std::vector<int>& path, Point& dot, double& reached, Point target,
                     std::vector<Point>* samples = nullptr) {
    constexpr double kStep = 0.08;
    constexpr double kInside = kHalfWidth * 0.92;
    const double tx = target.x - dot.x, ty = target.y - dot.y;
    const int steps = std::min(80, std::max(1, static_cast<int>(std::ceil(std::sqrt(tx * tx + ty * ty) / kStep))));
    for (int k = 0; k < steps; ++k) {
        const double rx = target.x - dot.x, ry = target.y - dot.y;
        const double left = std::sqrt(rx * rx + ry * ry);
        if (left < 1e-6) break;
        const double move = std::min(kStep, left);
        Point next{dot.x + rx / left * move, dot.y + ry / left * move};
        double along = 0;
        const Point q = nearestInWindow(path, next, reached - 0.6, reached + 0.6, along);
        const double ox = next.x - q.x, oy = next.y - q.y;
        const double off = std::sqrt(ox * ox + oy * oy);
        if (off > kInside) next = {q.x + ox / off * kInside, q.y + oy / off * kInside};
        dot = next;
        reached = along;
        if (samples != nullptr && !samples->empty()) {
            // Backing up takes back the points it goes past, so the answer is
            // the way there and never outgrows kMaxPoints, however much the
            // dot is wiggled about.
            while (samples->size() > 1) {
                double distance = 0, past = 0;
                nearest(path, samples->back(), distance, past);
                if (past <= reached + 1e-9) break;
                samples->pop_back();
            }
            const Point& last = samples->back();
            const double mx = dot.x - last.x, my = dot.y - last.y;
            if (std::sqrt(mx * mx + my * my) >= 0.3) samples->push_back(dot);
        }
    }
}

/// Whether holding the pointer still on the finish slides the dot all the way
/// there by itself: a maze that walks itself is no check.
inline bool solvesItself(const std::vector<int>& path) {
    Point dot = centre(path.front());
    double reached = 0;
    for (int k = 0; k < 120; ++k) slideDot(path, dot, reached, centre(path.back()));
    return reached >= pathLength(path) - 0.3;
}

/// Whether dragging straight from the start to the end would pass.
inline bool straightLineSolves(const std::vector<int>& path) {
    std::vector<Point> line;
    const Point a = centre(path.front());
    const Point b = centre(path.back());
    for (int k = 0; k <= 30; ++k) {
        line.push_back({a.x + (b.x - a.x) * k / 30.0, a.y + (b.y - a.y) * k / 30.0});
    }
    return judge(path, line);
}

/// A random path of at least `minCells`, left column to right column. `next`
/// returns a uniform integer in [0, n).
template <typename Next>
std::vector<int> makePath(Next&& next, int minCells = 11) {
    for (int attempt = 0; attempt < 400; ++attempt) {
        std::vector<int> path{next(kRows) * kCols};
        std::vector<bool> used(kCols * kRows, false);
        used[path[0]] = true;
        while (true) {
            const int at = path.back();
            const int x = at % kCols;
            const int y = at / kCols;
            if (x == kCols - 1 && static_cast<int>(path.size()) >= minCells) {
                // A staircase a straight line can cut is no maze: a macro could
                // drag the same line every time. Draw again.
                if (!straightLineSolves(path) && !solvesItself(path)) return path;
                break;
            }
            int options[4];
            int count = 0;
            const int dx[4] = {1, 0, 0, -1};
            const int dy[4] = {0, 1, -1, 0};
            for (int d = 0; d < 4; ++d) {
                const int nx = x + dx[d];
                const int ny = y + dy[d];
                if (nx < 0 || ny < 0 || nx >= kCols || ny >= kRows) continue;
                // The right column is the finish: only stepped into at the end.
                if (nx == kCols - 1 && static_cast<int>(path.size()) + 1 < minCells) continue;
                const int cell = ny * kCols + nx;
                if (used[cell]) continue;
                // Never beside an earlier cell of the path other than the one
                // it came from: the walls between turns stay a cell thick.
                bool crowded = false;
                for (int e = 0; e < 4 && !crowded; ++e) {
                    const int ax = nx + dx[e];
                    const int ay = ny + dy[e];
                    if (ax < 0 || ay < 0 || ax >= kCols || ay >= kRows) continue;
                    const int near = ay * kCols + ax;
                    crowded = near != at && used[near];
                }
                if (!crowded) options[count++] = cell;
            }
            if (count == 0) break;
            const int pick = options[next(count)];
            used[pick] = true;
            path.push_back(pick);
            if (static_cast<int>(path.size()) > kCols * kRows) break;
        }
    }
    // Never reached in practice; a plain zig-zag is still a valid path.
    std::vector<int> fallback;
    for (int x = 0; x < kCols; ++x) fallback.push_back(2 * kCols + x);
    return fallback;
}

}  // namespace afk_check
