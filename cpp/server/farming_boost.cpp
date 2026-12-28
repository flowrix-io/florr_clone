// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/farming_boost.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "server/game_server.h"
#include "shared/net/farming_notices.h"

namespace flix {
namespace farm_boost {
namespace {

constexpr double kMaxBoost = 3.0;
constexpr double kMinBoost = 1.0; // the boost never goes below 1x
constexpr double kUltraGain = 0.0015;
constexpr double kSuperGain = 0.015;
constexpr double kApexCap = 3.0;
constexpr double kPerRarityBelow = 30.0;
constexpr double kMinute = 60.0 * 1000.0;
/// Moved at least this far (two tiles) in the last kStillWindow = moving.
constexpr double kMoveDistance = 512.0;
constexpr double kStillWindow = 20.0 * 1000.0;

// Repeated routes count as standing still only when both the inputs
// and their timing match across several runs.
/// Segments compared at once.
constexpr int kMacroRun = 8;
/// Segments remembered.
constexpr std::size_t kMacroHistory = 48;
/// How close two holds must be to count as the same: this many ms, or this
/// fraction of the hold, whichever is more (network jitter).
constexpr double kMacroSlackMs = 60.0;
constexpr double kMacroSlackFraction = 0.025;
/// A hold this short or long is not timed (taps and long straight walks are
/// what people do too).
constexpr double kMacroShortest = 250.0;
constexpr double kMacroLongest = 15.0 * 1000.0;
/// Repeats in a row before the movement is called a macro.
constexpr int kMacroRepeats = 4;
/// How long a macro flag lasts after the last repeat.
constexpr double kMacroHoldMs = 60.0 * 1000.0;

// Get the format.
// Time O(bytes), space O(bytes).
std::string fmt(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2fx", v);
    return buf;
}

// Check for repeated automated input.
// Time O(1), space O(1).
bool macroing(const State& state, double now) {
    return now < state.macroUntil;
}
// Check whether the entity is moving.
// Time O(1), space O(1).
bool moving(const State& state, double now) {
    return now - state.lastMove <= kStillWindow && !macroing(state, now);
}

/// One input'state signature: its bearing to about half a degree and its strength
/// to a twentieth, or -1 when nothing is held.
/// Move the signature.
/// Time O(1), space O(1).
long long moveSignature(double angle, double strength) {
    if (!(strength > 0.01)) return -1;
    double a = std::fmod(angle, 2.0 * 3.14159265358979323846);
    if (a < 0) a += 2.0 * 3.14159265358979323846;
    const long long bearing = static_cast<long long>(std::lround(a * 100.0)) % 629;
    const long long force = static_cast<long long>(std::lround(std::min(1.0, strength) * 20.0));
    return bearing * 32 + force;
}

// Compare the holds.
// Time O(1), space O(1).
bool sameHold(const MoveSegment& a, const MoveSegment& b) {
    if (a.sig != b.sig) return false;
    const double slack = std::max(kMacroSlackMs, kMacroSlackFraction * std::max(a.heldMs, b.heldMs));
    return std::abs(a.heldMs - b.heldMs) <= slack;
}

/// True when the newest kMacroRun segments were played before, the same way.
/// Check the repeats itself.
/// Time O(items^2), space O(1).
bool repeatsItself(const std::deque<MoveSegment>& seg) {
    const std::size_t n = seg.size();
    const std::size_t run = kMacroRun;
    if (n < run * 2) return false;
    int timed = 0;
    for (std::size_t i = n - run; i < n; ++i) {
        if (seg[i].heldMs >= kMacroShortest && seg[i].heldMs <= kMacroLongest) ++timed;
    }
    // A run that is all one hold (walking straight) or untimed proves nothing.
    if (timed < static_cast<int>(run) - 1) return false;
    bool varied = false;
    for (std::size_t i = n - run + 1; i < n; ++i)
        varied = varied || seg[i].sig != seg[n - run].sig;
    if (!varied) return false;
    for (std::size_t start = 0; start + run <= n - run; ++start) {
        bool same = true;
        for (std::size_t k = 0; k < run && same; ++k)
            same = sameHold(seg[start + k], seg[n - run + k]);
        if (same) return true;
    }
    return false;
}

// Warn once per streak of repeated movements.
// Watch the input.
// Time O(entries + bytes + items^2), space O(bytes) (amortized).
std::string watchInput(State& state, double now, double angle, double strength) {
    const long long sig = moveSignature(angle, strength);
    if (state.curSig == -2) {
        state.curSig = sig;
        state.curSince = now;
        return "";
    }
    if (sig == state.curSig) return "";
    state.segments.push_back({state.curSig, now - state.curSince});
    while (state.segments.size() > kMacroHistory)
        state.segments.pop_front();
    state.curSig = sig;
    state.curSince = now;
    if (repeatsItself(state.segments)) {
        if (++state.macroStreak >= kMacroRepeats) {
            state.macroUntil = now + kMacroHoldMs;
            if (!state.macroWarned) {
                state.macroWarned = true;
                return "Boost " + fmt(state.boost) +
                       " - the same movement over and over counts as standing still";
            }
        }
    } else {
        state.macroStreak = std::max(0, state.macroStreak - 1);
        if (!macroing(state, now)) state.macroWarned = false;
    }
    return "";
}

/// A message for the player when the boost has moved enough to say so, else "".
/// Get the report.
/// Time O(bytes), space O(bytes).
std::string report(State& state, const std::string& why = "") {
    if (!why.empty()) {
        state.shown = state.boost;
        return "Boost " + fmt(state.boost) + " - " + why;
    }
    const double step = 0.25;
    if (std::floor(state.boost / step) != std::floor(state.shown / step)) {
        state.shown = state.boost;
        return "Boost " + fmt(state.boost);
    }
    return "";
}

} // namespace

// Record the kill.
// Time O(bytes), space O(bytes).
std::string onKill(State& state, Rarity rarity, double now) {
    if (rarity == Rarity::Apex) {
        if (state.boost > kApexCap) {
            state.boost = kApexCap;
            return report(state, "an Apex kill drops it to 3x");
        }
        return "";
    }
    double gain = rarity == Rarity::Ultra ? kUltraGain : rarity == Rarity::Super ? kSuperGain : 0.0;
    if (gain <= 0.0) return "";
    if (!moving(state, now)) {
        state.boost = std::max(kMinBoost, state.boost - gain);
        if (std::floor(state.boost / 0.25) != std::floor(state.shown / 0.25))
            return report(state, "you are standing still, move to farm");
        return "";
    }
    state.lastKill = now;
    state.boost = std::min(kMaxBoost, state.boost + gain);
    return report(state);
}

// Advance the farming boost by one tick.
// Time O(bytes + entries + items^2), space O(bytes).
std::string tick(State& state, Vec2 pos, double now, double bossDamage, double moveAngle,
                 double moveStrength, std::uint64_t body) {
    const std::string caught = watchInput(state, now, moveAngle, moveStrength);
    const std::string note = tick(state, pos, now, bossDamage, body);
    return caught.empty() ? note : caught;
}
// Advance the farming boost by one tick.
// Time O(bytes), space O(bytes).
std::string tick(State& state, Vec2 pos, double now, double bossDamage, std::uint64_t body) {
    if (!state.anchored) {
        state.anchor = pos;
        state.anchored = true;
        state.lastMove = now;
    } else if (body != state.body) {
        // Carried over, so what was walked as the one still counts as the other.
        state.anchor += pos - state.last;
    }
    state.body = body;
    state.last = pos;
    const double dx = pos.x - state.anchor.x, dy = pos.y - state.anchor.y;
    if (dx * dx + dy * dy >= kMoveDistance * kMoveDistance) {
        state.anchor = pos;
        state.lastMove = now;
    }
    // Hitting a boss is activity: its damage total going up keeps the boost alive.
    if (bossDamage > state.bossDamageSeen + 1e-9) state.lastBossHit = now;
    state.bossDamageSeen = bossDamage;

    if (state.boost <= 1.0) return "";
    const double idle = now - std::max(state.lastKill, state.lastBossHit);
    double cap = kMaxBoost;
    if (idle >= 5 * kMinute)
        cap = 1.0;
    else if (idle >= 4 * kMinute)
        cap = 2.0;
    else if (idle >= 3 * kMinute)
        cap = 3.0;
    if (state.boost > cap) {
        state.boost = cap;
        return report(state,
                      cap <= 1.0 ? "5 minutes idle, multiplier reset" : "keep killing to hold it");
    }
    return "";
}

// Get the boosted drop.
// Time O(iterations), space O(iterations) (amortized).
std::vector<std::pair<Rarity, int>> boostedDrop(State& state, Rarity rarity, double count) {
    std::vector<std::pair<Rarity, int>> out;
    double amount = count * state.boost;
    int r = static_cast<int>(rarity);
    while (amount > 1e-9) {
        const int whole = static_cast<int>(std::floor(amount + 1e-9));
        if (whole > 0) out.emplace_back(static_cast<Rarity>(r), whole);
        amount -= whole;
        if (amount <= 1e-9) break;
        if (r == 0) {
            state.commonCarry += amount;
            if (state.commonCarry >= 1.0) {
                const int extra = static_cast<int>(std::floor(state.commonCarry));
                state.commonCarry -= extra;
                out.emplace_back(Rarity::Common, extra);
            }
            break;
        }
        amount *= kPerRarityBelow;
        --r;
    }
    return out;
}

} // namespace farm_boost

// The account deadline survives a reconnect, restart or map transfer. A new
// activation starts fresh even if the old one expired while nobody was online.
farm_boost::State* GameServer::activeFarmingBoost(const std::string& userId, std::int64_t wallMillis) {
    const PlayerRecord* record = database_.findProgress(userId);
    if (!record || record->farmBoostUntilMillis <= wallMillis) return nullptr;
    auto& state = farmingBoosts_[userId];
    if (state.untilMillis != record->farmBoostUntilMillis) {
        state = {};
        state.untilMillis = record->farmBoostUntilMillis;
    }
    return &state;
}

// Advance the farming boost.
// Time O(bosses + sessions * bytes + T), space O(bytes + S) (expected).
void GameServer::stepFarmingBoost(double nowMillis) {
    const auto wallMillis = database_.nowMillis();
    // How much each flower has put into the Eternals and Apexes still alive:
    // when that goes up, the flower is fighting a boss, which counts as farming.
    std::unordered_map<Entity, double> bossDamage;
    Query<MobType, Bounty> bosses{world_};
    // Process each boss.
    // Callback time O(contributors), space O(1) (expected).
    bosses.each([&](Entity, MobType& type, Bounty& bounty) {
        if (type.rarity != Rarity::Eternal && type.rarity != Rarity::Apex) return;
        for (const Bounty::Share& share : bounty.contributors())
            bossDamage[share.player] += share.damage;
    });
    // Egg wars: every flower wears its squad, so combat can tell squadmates'
    // egg pets apart from everyone else's (CombatSystem::canDamage).
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (session.entity == NULL_ENTITY || !world_.isAlive(session.entity)) continue;
        const Squad* squad = squads_.forMember(squadIdOf(session));
        world_.ensure<SquadBadge>(session.entity).squad =
            squad != nullptr ? static_cast<std::uint64_t>(std::hash<std::string>{}(squad->id)) | 1u : 0u;
    }
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (session.userId.empty() || session.entity == NULL_ENTITY || !world_.isAlive(session.entity))
            continue;
        auto* active = activeFarmingBoost(session.userId, wallMillis);
        if (!active) {
            if (farmingBoosts_.erase(session.userId)) {
                if (auto* peer = listener_.find(session.connection))
                    sendNotice(*peer, net::NoticeSeverity::Info, std::string(net::kFarmBoostTimeTag) + "0");
            }
            continue;
        }
        const Transform* transform = world_.tryGet<Transform>(session.entity);
        if (transform == nullptr) continue;
        const PlayerInput* input = world_.tryGet<PlayerInput>(session.entity);
        // Both halves of a split flower: one's old damage is no new hit when
        // the other is switched to.
        double bossHit = 0.0;
        for (const Entity body : {session.entity, session.splitOther}) {
            const auto hit = body != NULL_ENTITY ? bossDamage.find(body) : bossDamage.end();
            if (hit != bossDamage.end()) bossHit += hit->second;
        }
        const auto body = static_cast<std::uint64_t>(session.entity);
        auto& state = *active;
        const std::string note =
            input ? farm_boost::tick(state, transform->position, nowMillis, bossHit,
                                     input->current.moveAngle, input->current.moveStrength, body)
                  : farm_boost::tick(state, transform->position, nowMillis, bossHit, body);

        auto* peer = listener_.find(session.connection);
        if (!peer) continue;
        if (!note.empty()) sendNotice(*peer, net::NoticeSeverity::Info, note);

        // Send the first reading on login, then at most five updates per second.
        if (state.connection != session.connection) {
            state.connection = session.connection;
            state.sent = -1;
            state.nextSend = nowMillis;
            sendNotice(*peer, net::NoticeSeverity::Info,
                       net::kFarmBoostTimeTag + std::to_string(state.untilMillis - wallMillis));
        }
        if (state.sent == state.boost || nowMillis < state.nextSend) continue;
        state.nextSend = nowMillis + 200.0;
        state.sent = state.boost;
        char message[64];
        std::snprintf(message, sizeof message, "%s%.6f", net::kFarmBoostTag, state.boost);
        sendNotice(*peer, net::NoticeSeverity::Info, message);
    }
}

} // namespace flix
