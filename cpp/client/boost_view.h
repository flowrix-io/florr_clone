#pragma once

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

    // Returns true for HUD notices, including malformed ones, to keep them out of chat.
    bool consume(const std::string& text);
};

} // namespace flix
