// A sacrifice a command laid, running for it. It keeps away from the nearest
// player at nine tenths of a flower's plain speed, so it can be run down but
// not simply walked up to, and it takes the way round a wall rather than
// pressing into it.
//
// It stands until somebody is nearly on it, and stops again once it has put a
// decent distance between them.
//
// A few times a second it looks over the ground round it on a small grid and
// asks, for every cell, who would get there first: it, or a player. It heads
// for the best of those it wins, preferring open ground to a dead end, and
// between looks it walks the corners of that route.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// cells is the size of the grid it looks over.
#include "server/game_server.h"
#include "server/game_server_internal.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <queue>
#include <utility>
#include <vector>

#include "server/systems/loot.h"
#include "server/text.h"
#include "shared/ecs/components/drop.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/predicates.h"
#include "shared/game/config.h"

namespace flix {

namespace {

/// How fast it runs, against a flower's plain speed: what a player has on to
/// be quicker is their own advantage.
constexpr double kRunnerSpeedShare = 0.9;
/// How close a player gets before it bolts: a flower picks up from 50, so just
/// out of arm's reach.
constexpr double kRunnerStartle = 150.0;
/// How far it runs from everybody before it stops and waits: still on their screen.
constexpr double kRunnerSafe = 400.0;
/// How long after a command lays one nobody can take it.
constexpr double kRunnerHeadStartMillis = 15000.0;
/// The players it keeps clear of while it runs are the ones this near.
constexpr double kRunnerNotice = 1200.0;
/// How long it keeps to a route before it looks again.
constexpr double kRunnerReplanMillis = 200.0;

/// The grid: cells of 64 units, a quarter tile, and as many to each side as
/// reach past kRunnerNotice.
constexpr double kRunnerCell = 64.0;
constexpr int kRunnerHalf = 21;
constexpr int kRunnerSide = kRunnerHalf * 2 + 1;
constexpr std::size_t kRunnerCells = static_cast<std::size_t>(kRunnerSide) * kRunnerSide;
/// Added to a cell on the grid's edge: the ground goes on past it, where a
/// cell further in may be the end of a dead end.
constexpr double kRunnerWayOutBonus = 900.0;
/// Added near where it was already going, so two ways out that are as good as
/// each other do not have it turning on the spot between them.
constexpr double kRunnerSteadyBonus = 200.0;

constexpr double kFar = std::numeric_limits<double>::infinity();

struct Step {
    int dx, dy;
    double length;
};
constexpr Step kSteps[] = {
    {1, 0, 1.0},           {-1, 0, 1.0},          {0, 1, 1.0},           {0, -1, 1.0},
    {1, 1, 1.4142135624},  {1, -1, 1.4142135624}, {-1, 1, 1.4142135624}, {-1, -1, 1.4142135624},
};

/// Whether a runner can go straight from `a` to `b`: its middle and both its
/// sides clear of every wall.
/// Check whether the way is clear.
/// Time O(T), space O(1).
bool wayClear(const Terrain& terrain, Vec2 a, Vec2 b, Realm realm) {
    const Vec2 along = b - a;
    const double length = along.length();
    if (length < 1e-6) return true;
    const Vec2 side = Vec2{-along.y, along.x} * ((kDropWallRadius + 1.0) / length);
    return !terrain.segmentBlocked(a, b, realm) &&
           !terrain.segmentBlocked(a + side, b + side, realm) &&
           !terrain.segmentBlocked(a - side, b - side, realm);
}

/// The ground round one runner, and how far every cell of it is by foot.
class RunnerGround {
  public:
    // Look over the ground around a runner.
    // Time O(cells * T), space O(cells).
    RunnerGround(const Terrain& terrain, Vec2 centre, Realm realm)
        : terrain_(terrain), realm_(realm), origin_(centre), open_(kRunnerCells, 0) {
        for (int y = 0; y < kRunnerSide; ++y) {
            for (int x = 0; x < kRunnerSide; ++x) {
                const Vec2 at = middle(x, y);
                if (terrain.outside(at, realm) || terrain.blocked(at, realm)) continue;
                // Pushed off the spot is standing in a wall's edge.
                if (distanceSq(terrain.resolveWall(at, kDropWallRadius, realm).position, at) > 1.0)
                    continue;
                open_[index(x, y)] = 1;
            }
        }
    }

    // Get the middle of a cell.
    // Time O(1), space O(1).
    Vec2 middle(int x, int y) const {
        return origin_ + Vec2{(x - kRunnerHalf) * kRunnerCell, (y - kRunnerHalf) * kRunnerCell};
    }
    // Get the index of a cell.
    // Time O(1), space O(1).
    static std::size_t index(int x, int y) {
        return static_cast<std::size_t>(y) * kRunnerSide + static_cast<std::size_t>(x);
    }

    /// Distances by foot from any of `from`, and where each cell is reached
    /// from. Cells `limit` refuses at that distance are never entered.
    /// Measure the walking distances.
    /// Time O(cells log cells + T), space O(cells).
    template <typename Limit>
    void walk(const std::vector<Vec2>& from, std::vector<double>& cost, std::vector<int>& back,
              Limit&& limit) {
        cost.assign(kRunnerCells, kFar);
        back.assign(kRunnerCells, -1);
        using Entry = std::pair<double, int>;
        std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> next;
        for (const Vec2 at : from) {
            // Off the grid or in a cell whose middle is a wall, a body starts
            // from the cells round it that it can walk straight to.
            const int cx = static_cast<int>(std::lround((at.x - origin_.x) / kRunnerCell)) + kRunnerHalf;
            const int cy = static_cast<int>(std::lround((at.y - origin_.y) / kRunnerCell)) + kRunnerHalf;
            for (int y = cy - 1; y <= cy + 1; ++y) {
                for (int x = cx - 1; x <= cx + 1; ++x) {
                    if (!isOpen(x, y) || terrain_.segmentBlocked(at, middle(x, y), realm_)) continue;
                    const double d = distance(at, middle(x, y));
                    const std::size_t i = index(x, y);
                    if (d >= cost[i]) continue;
                    cost[i] = d;
                    next.push({d, static_cast<int>(i)});
                }
            }
        }
        while (!next.empty()) {
            const auto [d, cell] = next.top();
            next.pop();
            if (d > cost[static_cast<std::size_t>(cell)]) continue;
            const int x = cell % kRunnerSide, y = cell / kRunnerSide;
            for (int k = 0; k < 8; ++k) {
                const int nx = x + kSteps[k].dx, ny = y + kSteps[k].dy;
                if (!isOpen(nx, ny)) continue;
                const double there = d + kSteps[k].length * kRunnerCell;
                const std::size_t n = index(nx, ny);
                if (there >= cost[n] || !limit(n, there) || !joined(x, y, k)) continue;
                cost[n] = there;
                back[n] = cell;
                next.push({there, static_cast<int>(n)});
            }
        }
    }

  private:
    // Check whether a cell can be stood in.
    // Time O(1), space O(1).
    bool isOpen(int x, int y) const {
        return x >= 0 && y >= 0 && x < kRunnerSide && y < kRunnerSide && open_[index(x, y)] != 0;
    }
    /// Whether nothing thin stands between a cell and its neighbour. No corner
    /// is cut: a diagonal needs both cells beside it.
    /// Check whether two cells are joined.
    /// Time O(T), space O(1).
    bool joined(int x, int y, int k) const {
        const Step& step = kSteps[k];
        if (step.dx != 0 && step.dy != 0 && (!isOpen(x + step.dx, y) || !isOpen(x, y + step.dy))) {
            return false;
        }
        return !terrain_.segmentBlocked(middle(x, y), middle(x + step.dx, y + step.dy), realm_);
    }

    const Terrain& terrain_;
    Realm realm_;
    Vec2 origin_;
    std::vector<std::uint8_t> open_;
};

/// Where to run from `at` with players at `people`, as corners with the
/// nearest last. Empty when there is nowhere to go.
/// Plan the runner's route.
/// Time O(cells * T + cells log cells), space O(cells).
std::vector<Vec2> planEscape(const Terrain& terrain, Vec2 at, Realm realm,
                             const std::vector<Vec2>& people, const std::vector<Vec2>& previous) {
    RunnerGround ground(terrain, at, realm);
    std::vector<double> chased, mine;
    std::vector<int> back;
    ground.walk(people, chased, back, [](std::size_t, double) { return true; });
    // Only through cells it reaches with room to spare.
    ground.walk({at}, mine, back, [&](std::size_t cell, double there) {
        return there / kRunnerSpeedShare < chased[cell];
    });

    // Choose the best cell.
    // Callback time O(cells), space O(1).
    const auto best = [&](double within, bool wayOut) {
        int found = -1;
        double top = -kFar;
        for (int y = 0; y < kRunnerSide; ++y) {
            for (int x = 0; x < kRunnerSide; ++x) {
                const std::size_t i = RunnerGround::index(x, y);
                if (mine[i] > within) continue;
                const Vec2 spot = ground.middle(x, y);
                // A player with no way to a cell is still better far from it.
                double away = kFar;
                for (const Vec2 person : people) away = std::min(away, distance(person, spot));
                double score = std::min(chased[i], away + 2000.0) - mine[i] * 0.5 + away * 0.5;
                if (wayOut && (x == 0 || y == 0 || x == kRunnerSide - 1 || y == kRunnerSide - 1)) {
                    score += kRunnerWayOutBonus;
                }
                if (!previous.empty() && distance(previous.front(), spot) < kRunnerCell * 3.0) {
                    score += kRunnerSteadyBonus;
                }
                if (score > top) {
                    top = score;
                    found = static_cast<int>(i);
                }
            }
        }
        return found;
    };
    int goal = best(std::numeric_limits<double>::max(), true);
    if (goal < 0 || mine[static_cast<std::size_t>(goal)] < kRunnerCell * 0.5) {
        // Cornered: whatever is near and furthest from them, past them or not.
        ground.walk({at}, mine, back, [](std::size_t, double) { return true; });
        goal = best(kRunnerCell * 6.0, false);
    }
    if (goal < 0) return {};

    // Back along the cells, then only the corners: each one the furthest that
    // is in plain reach of the one before.
    std::vector<Vec2> cells;
    for (int cell = goal; cell >= 0; cell = back[static_cast<std::size_t>(cell)]) {
        cells.push_back(ground.middle(cell % kRunnerSide, cell / kRunnerSide));
    }
    std::vector<Vec2> corners;
    Vec2 from = at;
    std::size_t left = cells.size();
    while (left > 0 && corners.size() < 4) {
        std::size_t pick = left - 1;
        for (std::size_t i = 0; i + 1 < left; ++i) {
            if (wayClear(terrain, from, cells[i], realm)) {
                pick = i;
                break;
            }
        }
        from = cells[pick];
        corners.push_back(from);
        left = pick;
    }
    std::reverse(corners.begin(), corners.end());
    return corners;
}

} // namespace

// Let the sacrifice run.
// Time O(bytes + sessions + T), space O(bytes + S).
void GameServer::letSacrificeRun(Entity drop, bool announced) {
    if (drop == NULL_ENTITY || !world_.has<DropItem>(drop)) return;
    world_.ensure<SacrificeRunner>(drop);
    world_.get<Replicated>(drop).spawnFlags |= net::SpawnSacrificed;
    if (!announced) return;
    world_.get<DropItem>(drop).pickableAtMillis = clockMillis_ + kRunnerHeadStartMillis;
    broadcastChat(net::ChatChannel::System, "",
                  "<span style=\"color: #ff00ff;\"><b>An Apex crawling sacrifice has spawned in " +
                      escapedMarkup(biomeLabel(biomeOfRealm(world_.get<Transform>(drop).realm))) +
                      ", go catch it!</b></span>");
}

// Process the sacrifice runners.
// Time O(runners * (players + cells log cells + T)), space O(cells + S).
void GameServer::serviceSacrificeRunners(double nowMillis, double dt) {
    Query<SacrificeRunner, Transform> runners{world_};
    // Move each runner.
    // Callback time O(players + cells log cells + T), space O(cells).
    runners.each([&](Entity, SacrificeRunner& runner, Transform& at) {
        // The people near enough to run from.
        std::vector<Vec2> people;
        double nearest = kFar;
        Query<PlayerTag, PlayerAccount, Transform> players{world_};
        players.without<Dead>();
        // Inspect each player.
        // Callback time O(1), space O(1) (amortized).
        players.each([&](Entity e, PlayerTag&, PlayerAccount& account, Transform& body) {
            // A bot cannot pick one up, so it is nothing to run from.
            if (account.connection == 0 || body.realm != at.realm || !isStanding(world_, e)) return;
            const double away = distance(body.position, at.position);
            nearest = std::min(nearest, away);
            if (away > kRunnerNotice) return;
            people.push_back(body.position);
        });
        runner.running = nearest < (runner.running ? kRunnerSafe : kRunnerStartle);
        if (!runner.running) {
            runner.route.clear();
            runner.replanAtMillis = 0.0;
            return;
        }

        if (nowMillis >= runner.replanAtMillis || runner.route.empty()) {
            runner.route = planEscape(*terrain_, at.position, at.realm, people, runner.route);
            runner.replanAtMillis = nowMillis + kRunnerReplanMillis;
        }

        double left = kPlayerMaxSpeed * kRunnerSpeedShare * dt;
        while (left > 1e-6 && !runner.route.empty()) {
            const Vec2 toward = runner.route.back() - at.position;
            const double away = toward.length();
            if (away < 1.0) {
                runner.route.pop_back();
                continue;
            }
            // In steps shorter than it is wide, so no wall is stepped over.
            const double step = std::min({left, away, kDropWallRadius * 0.8});
            const Vec2 wanted = at.position + toward * (step / away);
            const Vec2 next = terrain_->resolveWall(wanted, kDropWallRadius, at.realm).position;
            if (terrain_->blocked(next, at.realm) || terrain_->outside(next, at.realm)) {
                runner.route.clear();
                break;
            }
            at.angle = toward.angle();
            at.position = next;
            left -= step;
        }
    });
}

} // namespace flix
