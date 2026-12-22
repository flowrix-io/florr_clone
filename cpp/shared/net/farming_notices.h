#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>
#include <string>

#include "shared/game/rarity.h"

namespace flix::net {

// These notices update the HUD without adding a line to chat. A pickup
// already counts as one item, so the server only sends the difference.
inline constexpr char kFarmBoostTag[] = "\x01"
                                        "farm-boost:";
inline constexpr char kFarmBoostTimeTag[] = "\x01"
                                            "farm-time:"; // remaining milliseconds, zero on expiry
inline constexpr char kFarmLootTag[] = "\x01"
                                       "farm-loot:";

// Append the loot adjustment.
// Time O(bytes), space O(bytes).
inline void appendLootAdjustment(std::string& message, std::uint16_t petal, Rarity rarity, int delta) {
    if (delta == 0) return;
    if (message.empty()) message = kFarmLootTag;
    message += std::to_string(petal) + "," + std::to_string(rarityIndex(rarity)) + "," +
               std::to_string(delta) + ";";
}

} // namespace flix::net
