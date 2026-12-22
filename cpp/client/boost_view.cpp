// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/boost_view.h"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <string_view>

#include "shared/net/farming_notices.h"

namespace flix {
namespace {

// Read the number.
// Time O(1), space O(1).
bool readNumber(std::string_view& input, char separator, int& value) {
    const char* end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, value);
    if (result.ec != std::errc{} || result.ptr == end || *result.ptr != separator) return false;
    input.remove_prefix(result.ptr - input.data() + 1);
    return true;
}

} // namespace

// Consume the boost view.
// Time O(bytes + entries * log items), space O(1).
bool BoostView::consume(const std::string& text) {
    if (text.rfind(net::kFarmBoostTag, 0) == 0) {
        const char* start = text.c_str() + sizeof(net::kFarmBoostTag) - 1;
        char* end = nullptr;
        const double value = std::strtod(start, &end);
        if (end != start && *end == '\0' && std::isfinite(value) && value > 0) multiplier = value;
        return true;
    }
    if (text.rfind(net::kFarmLootTag, 0) != 0) return false;

    std::string_view entries(text);
    entries.remove_prefix(sizeof(net::kFarmLootTag) - 1);
    while (!entries.empty()) {
        int petal, tier, delta;
        if (!readNumber(entries, ',', petal) || !readNumber(entries, ',', tier) ||
            !readNumber(entries, ';', delta))
            break;
        if (petal < 0 || petal > UINT16_MAX || tier < 0 || tier >= kRarityCount || delta == 0) continue;
        pendingLoot[{static_cast<std::uint16_t>(petal), static_cast<Rarity>(tier)}] += delta;
    }
    return true;
}

} // namespace flix
