#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "shared/core/component.h"
#include "shared/core/entity.h"

#include <vector>

namespace flix {

struct UniversalDefenseCharges {
    Entity root = NULL_ENTITY;
    bool secondChanceSpent = false;
    double graceUntilMillis = 0;
};

/// One life's Second Chance save against each active Universal encounter. Switching
/// targets or equipment cannot replenish an earlier encounter's charges.
/// The account's living split bodies share the union of these entries.
struct UniversalDefenses {
    std::vector<UniversalDefenseCharges> encounters;

    // Find the matching entry in the universal defenses.
    // Time O(entries), space O(1).
    const UniversalDefenseCharges* find(Entity root) const {
        for (const auto& entry : encounters)
            if (entry.root == root) return &entry;
        return nullptr;
    }
};

/// A Second Chance save grants brief protection against the same volley.
inline constexpr double kUniversalSaveGraceMillis = 500.0;

} // namespace flix

FLIX_COMPONENT(flix::UniversalDefenses);
