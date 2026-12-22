#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include "shared/game/rarity.h"

namespace flix {

// Each connection has its own boost. A correction can arrive before its
// pickup event, so keep any unspent deduction until the next frame.
struct BoostView {
    using Stack = std::pair<std::uint16_t, Rarity>;
    std::optional<double> multiplier;
    std::map<Stack, std::int64_t> pendingLoot;

    // The shop and the in-game HUD count down from the same server reading.
    void setRemainingMillis(double millis);
    int remainingSeconds() const;
    std::string countdown() const;

    // Returns true for HUD notices, including malformed ones, to keep them out of chat.
    // Consume the boost view.
    // Time O(bytes + entries * log items), space O(1).
    bool consume(const std::string& text);

  private:
    double deadlineMillis_ = 0;
};

} // namespace flix
