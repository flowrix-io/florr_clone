#pragma once

#include <algorithm>
#include <cmath>
#include "shared/core/types.h"
#include "shared/game/config.h"

namespace flix {
// Reserved visual helpers for old snapshots. New encounters have no lasers.
// Check the universal uses lasers.
// Time O(1), space O(1).
inline bool universalUsesLasers(const MobConfig&, std::uint8_t) { return false; }

inline constexpr double kUniversalLaserWarningMillis = 2000.0;
// Get the universal laser rate.
// Time O(1), space O(1).
inline constexpr double universalLaserRate(std::uint8_t phase) {
    return phase == 4 ? kTau / 10.0 : kTau / 20.0;
}
struct UniversalLaserShape {
    double inner, outer, halfWidth;
};
// Get the universal laser shape.
// Time O(1), space O(1).
inline UniversalLaserShape universalLaserShape(double radius, double visualScale) {
    const double inner = radius * std::max(1.0, visualScale);
    return {inner, inner + std::max(1400.0, radius * 2.5), std::max(14.0, radius * .012)};
}
// Calculate the universal laser angle.
// Time O(1), space O(1).
inline double universalLaserAngle(std::uint8_t phase, double ageMillis) {
    return std::max(0.0, ageMillis - kUniversalLaserWarningMillis) * .001 * universalLaserRate(phase);
}
// Exact angular sweep of two opposite finite capsules. Testing the swept arc
// prevents a thin beam from jumping over a flower between simulation ticks.
// Check the universal laser hits.
// Time O(1), space O(1).
inline bool universalLaserHits(Vec2 offset, double targetRadius, UniversalLaserShape shape,
                               double fromAngle, double toAngle) {
    const double radius = offset.length();
    const double width = shape.halfWidth + std::max(0.0, targetRadius);
    if (radius > shape.outer + width || radius < shape.inner - width) return false;
    const double span = std::max(0.0, toAngle - fromAngle);
    for (int beam = 0; beam < 2; ++beam) {
        const double start = fromAngle + beam * kPi;
        double turn = std::fmod(offset.angle() - start, kTau);
        if (turn < 0) turn += kTau;
        if (span >= kTau || turn <= span) {
            if (std::abs(radius - std::clamp(radius, shape.inner, shape.outer)) <= width) return true;
        }
        for (double angle : {start, start + span}) {
            const Vec2 axis = Vec2::fromAngle(angle);
            const double along =
                std::clamp(offset.x * axis.x + offset.y * axis.y, shape.inner, shape.outer);
            if (distanceSq(offset, axis * along) <= width * width) return true;
        }
    }
    return false;
}
} // namespace flix
