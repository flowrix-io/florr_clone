#pragma once

#include "shared/core/component.h"
#include "shared/core/entity.h"

#include <vector>

namespace flix {

struct UniversalDefenseCharges {
    Entity root = NULL_ENTITY;
    bool secondChanceSpent = false;
    bool bandageSpent = false;
    double graceUntilMillis = 0;
};

/// One life's saves against each active Universal encounter. Switching
/// targets or equipment cannot replenish an earlier encounter's charges.
/// The account's living split bodies share the union of these entries.
struct UniversalDefenses {
    std::vector<UniversalDefenseCharges> encounters;

    const UniversalDefenseCharges* find(Entity root) const {
        for (const auto& entry : encounters)
            if (entry.root == root) return &entry;
        return nullptr;
    }
};

/// A saved lethal hit must not spend the other save in the same volley.
inline constexpr double kUniversalSaveGraceMillis = 500.0;

} // namespace flix

FLIX_COMPONENT(flix::UniversalDefenses);
