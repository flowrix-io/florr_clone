#pragma once
// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/ui/menus.h"
namespace flix {
struct MarketFeedback {
    double revision = -1, until = 0;
    std::string message;
    bool ok = true;
    // Update the market feedback.
    // Time O(log fields + bytes), space O(bytes).
    void update(const Json&, double now);
    // Clear the market feedback.
    // Time O(1), space O(1).
    void clear() {
        message.clear();
        until = 0;
    }
    // Check whether the market feedback is visible.
    // Time O(1), space O(1).
    bool visible(double now) const { return !message.empty() && now < until; }
};
// Keep ordinary amounts exact; abbreviate million-plus readouts only.
// Get the market number.
// Time O(items + bytes), space O(bytes) (amortized).
std::string marketNumber(double value, bool exact = false);
// Get the market petal suggestions.
// Time O(n^2), space O(bytes + items + matches) (amortized).
std::vector<std::uint16_t> marketPetalSuggestions(std::string query);
// Render the market petal suggestions.
// Time O(choices * bytes + T), space O(bytes + S).
std::optional<std::uint16_t> renderMarketPetalSuggestions(MenuContext&, Rect,
                                                          const std::vector<std::uint16_t>&);
enum class MarketConfirmResult { Pending, Cancel, Confirm };
// Render the market confirmation.
// Time O(lines + T), space O(S).
MarketConfirmResult renderMarketConfirmation(MenuContext&, Rect, const std::string&,
                                             const std::vector<std::string>&);
// Refresh the market UI.
// Time O(1), space O(1).
void refreshMarketUi();
// Render the market.
// Time O(n^2 + T), space O(n + S) (amortized).
void renderMarket(MenuContext&, Rect, bool orders);
}
