#pragma once
// Per-tick figures restated for whatever net::kTicksPerSecond is.
//
// A fixed-step integrator written per tick -- keep a share of the velocity,
// add a push -- runs faster or slower in real time when the tick rate moves,
// unless its figures move with it. These restate a figure tuned at one rate
// for this build's, so the motion is the same second for second: the share
// kept is the same over a second, the speed the push settles at is the same,
// and a swing (ringPullPerTick) keeps its frequency. Everything is constexpr,
// so a constant written with them stays a constant.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "shared/net/protocol.h"

namespace flix::tickrate {

namespace detail {

// Raise a number to an integer power.
// Time O(exponent), space O(1).
constexpr double ipow(double x, int n) {
    double r = 1.0;
    for (int i = 0; i < n; ++i)
        r *= x;
    return r;
}

/// The positive n-th root of a positive x, by Newton from above, which
/// converges monotonically for a convex x^n.
/// Approximate the positive nth root.
/// Time O(exponent), space O(1).
constexpr double iroot(double x, int n) {
    if (!(x > 0.0)) return 0.0;
    if (n == 1) return x;
    double y = x > 1.0 ? x : 1.0;
    for (int i = 0; i < 400; ++i) {
        const double yn1 = ipow(y, n - 1);
        const double next = y - (yn1 * y - x) / (n * yn1);
        if (!(next < y)) break;
        y = next;
    }
    return y;
}

// Find the greatest common divisor.
// Time O(log bound), space O(log bound) (Euclidean recursion).
constexpr int gcd(int a, int b) {
    return b == 0 ? a : gcd(b, a % b);
}

/// x^(num/den) for a positive x.
/// Raise a number to a fractional power.
/// Time O(numerator + denominator), space O(log minTerm) (before fraction reduction).
constexpr double rationalPow(double x, int num, int den) {
    const int g = gcd(num, den);
    return iroot(ipow(x, num / g), den / g);
}

constexpr double kPi = 3.14159265358979323846;

/// Taylor series after reducing to [-pi, pi]; exact enough for a constant.
/// Approximate the cosine of an angle.
/// Time O(turns), space O(1) (one subtraction per full turn).
constexpr double cos(double x) {
    while (x > kPi)
        x -= 2.0 * kPi;
    while (x < -kPi)
        x += 2.0 * kPi;
    double term = 1.0, sum = 1.0;
    for (int k = 1; k < 30; ++k) {
        term *= -x * x / ((2.0 * k - 1.0) * (2.0 * k));
        sum += term;
    }
    return sum;
}

/// acos on [-1, 1], by bisection on the decreasing cos over [0, pi].
/// Approximate the angle with this cosine.
/// Time O(1), space O(1).
constexpr double acos(double c) {
    double lo = 0.0, hi = kPi;
    for (int i = 0; i < 100; ++i) {
        const double mid = 0.5 * (lo + hi);
        if (cos(mid) > c)
            lo = mid;
        else
            hi = mid;
    }
    return 0.5 * (lo + hi);
}

// Approximate the square root.
// Time O(1), space O(1).
constexpr double sqrt(double x) {
    return iroot(x, 2);
}

} // namespace detail

/// The share of a quantity kept per tick, given the share kept per tick at
/// `referenceRate` ticks a second: the same share is kept over a second.
/// Adjust the retained fraction to the current tick rate.
/// Time O(referenceRate), space O(1) (fixed target tick rate).
constexpr double retainedPerTick(double retainedAtReference, int referenceRate) {
    return detail::rationalPow(retainedAtReference, referenceRate, net::kTicksPerSecond);
}

/// A friction -- the share LOST per tick -- restated from `referenceRate`.
/// Adjust friction to the current tick rate.
/// Time O(referenceRate), space O(1) (fixed target tick rate).
constexpr double frictionPerTick(double frictionAtReference, int referenceRate) {
    return 1.0 - retainedPerTick(1.0 - frictionAtReference, referenceRate);
}

/// A push added every tick against a friction, restated from `referenceRate`
/// so it settles at the same speed against frictionPerTick() of the same
/// friction: what it settles at is push / friction.
/// Adjust the push per tick to preserve the final speed.
/// Time O(referenceRate), space O(1) (fixed target tick rate).
constexpr double pushPerTick(double pushAtReference, double frictionAtReference, int referenceRate) {
    return pushAtReference / frictionAtReference * frictionPerTick(frictionAtReference, referenceRate);
}

/// A kick applied on every tick a condition holds -- velocity added per tick,
/// with nothing taking it back out -- restated so it adds as much a second.
/// Adjust a repeated impulse to the current tick rate.
/// Time O(1), space O(1).
constexpr double everyTickPerTick(double perTickAtReference, int referenceRate) {
    return perTickAtReference * referenceRate / net::kTicksPerSecond;
}

/// The pull of a spring step `v = v * keep + pull * gap; x += v`, restated
/// from `referenceRate`. The step's two roots are a complex pair of modulus
/// sqrt(keep) and angle theta with 2 sqrt(keep) cos(theta) = 1 + keep - pull;
/// restating keeps the modulus over a second (retainedPerTick) and the angle
/// turned through in a second, so the swing settles as fast and at the same
/// frequency. The reference must be under-damped (a real swing).
/// Adjust the spring force to the current tick rate.
/// Time O(referenceRate), space O(1) (fixed target tick rate).
constexpr double ringPullPerTick(double keepAtReference, double pullAtReference, int referenceRate) {
    const double theta = detail::acos((1.0 + keepAtReference - pullAtReference) /
                                      (2.0 * detail::sqrt(keepAtReference))) *
                         referenceRate / net::kTicksPerSecond;
    const double keep = retainedPerTick(keepAtReference, referenceRate);
    return 1.0 + keep - 2.0 * detail::sqrt(keep) * detail::cos(theta);
}

} // namespace flix::tickrate
