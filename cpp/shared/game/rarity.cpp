// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "shared/game/rarity.h"

namespace flix {

// Try to parse the rarity.
// Time O(bytes), space O(1).
bool tryParseRarity(const std::string& name, Rarity& out) {
    for (int i = 0; i < kRarityCount; ++i) {
        if (name == kRarityNames[static_cast<std::size_t>(i)] ||
            name == kRaritySaveKeys[static_cast<std::size_t>(i)]) {
            out = static_cast<Rarity>(i);
            return true;
        }
    }
    return false;
}

// Parse the rarity.
// Time O(bytes), space O(1).
Rarity parseRarity(const std::string& name) {
    Rarity rarity = Rarity::Common;
    tryParseRarity(name, rarity);
    return rarity;
}

} // namespace flix
