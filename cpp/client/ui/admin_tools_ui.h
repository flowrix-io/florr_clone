#pragma once
// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/core/types.h"
namespace flix {
struct MenuContext;
// Time O(n^2 + T), space O(bytes + nodes + S).
void renderStarCodes(MenuContext&, Rect);
// Time O(n^2 + T), space O(bytes + nodes + S).
void renderEventSetup(MenuContext&, Rect);
// Time O(n^2 + T), space O(nodes + bytes + S).
void renderEventRules(MenuContext&, Rect);
// Time O(n^2 + T), space O(bytes + items + S) (amortized).
void renderPetalBans(MenuContext&, Rect);
// Time O(n^2 + T), space O(bytes + nodes + S).
void renderEventTeams(MenuContext&, Rect);
// Time O(1), space O(1).
void resetAdminToolsUi();
}
