#pragma once
// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cmath>
#include "shared/game/rarity.h"
namespace flix {
inline constexpr double kMarketListingLifetimeMillis = 48.0 * 60 * 60 * 1000;
inline constexpr double kEconomyMax = 1000000000000.0;
// Validate the money.
// Time O(1), space O(1).
inline bool validMoney(double v) {
    return std::isfinite(v) && v >= 0 && v <= kEconomyMax && std::floor(v) == v;
}
// Validate the balance.
// Time O(1), space O(1).
inline bool validBalance(double v) {
    return std::isfinite(v) && v >= 0 && v <= kEconomyMax;
}
// Stars use f64 balances; preserve fractional proceeds on one-star trades.
// Get the seller proceeds.
// Time O(1), space O(1).
inline double sellerProceeds(double gross) {
    return gross * 4.0 / 5.0;
}
// Credit the stars.
// Time O(1), space O(1).
inline double creditStars(double balance, double amount) {
    return std::round((balance + amount) * 10.0) / 10.0;
}
// Get the market minimum.
// Time O(items), space O(1).
inline double marketMinimum(Rarity rarity) {
    if (rarityIndex(rarity) >= kLadderRarityCount) return 0;
    double price = 1;
    for (int i = 0; i < rarityIndex(rarity); ++i)
        price *= 3;
    return price;
}
}
