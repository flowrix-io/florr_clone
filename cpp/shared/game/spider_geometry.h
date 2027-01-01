#pragma once

namespace flix {

/// Spider artwork in design units. Each round leg cap extends half the
/// stroke width past the endpoint, regardless of the gait or facing.
inline constexpr double kSpiderLegLength = 35.0;
inline constexpr double kSpiderLegWidth = 5.0;

inline constexpr double spiderDesignRadius(bool hel) { return hel ? 17.0 : 15.0; }

/// Distance to the outside of a leg tip as a multiple of the body radius.
inline constexpr double spiderVisualRadiusScale(bool hel, double visualScale) {
    const double scale = visualScale > 0.0 ? visualScale : 1.0;
    return scale * (kSpiderLegLength + kSpiderLegWidth * 0.5) / spiderDesignRadius(hel);
}

} // namespace flix
