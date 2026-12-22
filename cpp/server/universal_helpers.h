#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "shared/core/types.h"

namespace flix {

struct UniversalHelperRing {
    double radius = 0;
    std::size_t count = 0;
};

/// Normal shipped encounters need at most 18 helpers in phase three and 24
/// in phase four. This guard bounds malformed/custom oversized encounters.
inline constexpr std::size_t kUniversalHelperRingLimit = 128;
inline constexpr double kUniversalHelperRetryMillis = 1000.0;

// Get the universal helper ring.
// Time O(1), space O(1).
inline UniversalHelperRing universalHelperRing(double bossRadius, double helperRadius) {
    if (!std::isfinite(bossRadius) || !std::isfinite(helperRadius) || bossRadius <= 0.0 ||
        helperRadius <= 0.0)
        return {};
    double radius = bossRadius + 1.25 * helperRadius;
    if (!std::isfinite(radius)) return {};
    // Clear the boss by a quarter helper radius, then fill the circumference
    // with about a tenth of a helper diameter between neighbouring bodies.
    const double wanted = std::ceil(kTau * radius / (2.2 * helperRadius));
    const auto count = static_cast<std::size_t>(
        std::clamp(wanted, 6.0, static_cast<double>(kUniversalHelperRingLimit)));
    // Also keep the six-helper minimum from overlapping when an operator
    // makes a boss unusually small compared with its ordinary helpers.
    radius = std::max(radius, 1.025 * helperRadius / std::sin(kPi / count));
    return {radius, count};
}

} // namespace flix
