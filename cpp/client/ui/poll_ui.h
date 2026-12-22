#pragma once
// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/core/types.h"
namespace flix {
class NetClient;
struct MenuContext;
// Poll the overlay bounds.
// Time O(n^3), space O(bytes + items).
Rect pollOverlayBounds(const NetClient&, int w, int h);
// Render the poll overlay.
// Time O(n^2 + T), space O(bytes + nodes + S).
void renderPollOverlay(MenuContext&);
// Render the poll results.
// Time O(n^2 + T), space O(bytes + S).
void renderPollResults(MenuContext&, Rect);
}
