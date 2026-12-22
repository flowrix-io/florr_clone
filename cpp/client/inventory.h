#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstddef>
#include <cstdint>
#include <vector>

#include "shared/game/rarity.h"

namespace flix {

// The grid shows stacks in server order. Old accounts can have several stacks
// for one petal and tier, and the crafting menu reads the first one.
class Inventory {
  public:
    struct Stack {
        std::uint16_t petalIndex = 0;
        Rarity rarity = Rarity::Common;
        std::uint32_t count = 0;
    };
    struct Update {
        std::uint16_t petalIndex;
        Rarity rarity;
        std::vector<std::uint32_t> counts;
    };

    // Get an iterator to the first entry.
    // Time O(1), space O(1).
    auto begin() const { return stacks_.begin(); }
    // Get the iterator past the last entry.
    // Time O(1), space O(1).
    auto end() const { return stacks_.end(); }
    // Count the inventory stacks.
    // Time O(1), space O(1).
    std::size_t size() const { return stacks_.size(); }
    // Check whether the inventory is empty.
    // Time O(1), space O(1).
    bool empty() const { return stacks_.empty(); }
    // Reserve space for inventory stacks.
    // Time O(stacks), space O(capacity) (when growing).
    void reserve(std::size_t n) { stacks_.reserve(n); }
    // Append a stack and update the index.
    // Time O(1 + newSlots), space O(1 + newSlots) (amortized).
    void push_back(Stack stack);
    // Apply the pending inventory changes.
    // Time O(stacks + updates + counts + newSlots), space O(stacks + updates + counts + newSlots).
    // Expected.
    void apply(const std::vector<Update>& updates);
    // Deduct the quantities reserved for pending changes.
    // Time O(stacks), space O(1).
    void subtractStaged(std::uint16_t petal, Rarity rarity, std::uint32_t amount);

    // Count copies of the requested item.
    // Time O(1), space O(1).
    std::uint32_t count(std::uint16_t petal, Rarity rarity) const {
        const auto at = key(petal, rarity);
        if (at >= first_.size() || !first_[at]) return 0;
        return stacks_[first_[at] - 1].count;
    }

  private:
    // Build a lookup key for an inventory stack.
    // Time O(1), space O(1).
    static std::size_t key(std::uint16_t petal, Rarity rarity) {
        return static_cast<std::size_t>(petal) * kRarityCount + rarityIndex(rarity);
    }
    // Record a stack in the inventory index.
    // Time O(1 + newSlots), space O(newSlots) (amortized).
    void index(std::size_t i);

    bool hasDuplicates_ = false;
    std::vector<Stack> stacks_;
    std::vector<std::uint32_t> first_; // One-based so zero means absent.
};

} // namespace flix
