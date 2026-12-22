// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/inventory.h"

#include <algorithm>
#include <unordered_map>

namespace flix {

// Record a stack in the inventory index.
// Time O(1 + newSlots), space O(newSlots) (amortized).
void Inventory::index(std::size_t i) {
    const auto& stack = stacks_[i];
    const auto at = key(stack.petalIndex, stack.rarity);
    if (at >= first_.size()) first_.resize(at + 1);
    if (!first_[at])
        first_[at] = static_cast<std::uint32_t>(i + 1);
    else
        hasDuplicates_ = true;
}

// Append a stack and update the index.
// Time O(1 + newSlots), space O(1 + newSlots) (amortized).
void Inventory::push_back(Stack stack) {
    stacks_.push_back(stack);
    index(stacks_.size() - 1);
}

// Deduct the quantities reserved for pending changes.
// Time O(stacks), space O(1).
void Inventory::subtractStaged(std::uint16_t petal, Rarity rarity, std::uint32_t amount) {
    for (Stack& stack : stacks_) {
        if (stack.petalIndex == petal && stack.rarity == rarity) {
            stack.count -= std::min(amount, stack.count);
        }
    }
}

// Apply the pending inventory changes.
// Time O(stacks + updates + counts + newSlots), space O(stacks + updates + counts + newSlots) (expected).
void Inventory::apply(const std::vector<Update>& updates) {
    if (updates.empty()) return;

    // Most pickups update or add one stack. The existing index is enough
    // until a deletion or a legacy split stack changes the order.
    // Check the entry against the requested counts.
    // Callback time O(1), space O(1).
    if (!hasDuplicates_ && std::all_of(updates.begin(), updates.end(), [](const Update& update) {
            return update.counts.size() == 1;
        })) {
        for (const auto& update : updates) {
            const auto at = key(update.petalIndex, update.rarity);
            if (at < first_.size() && first_[at]) {
                stacks_[first_[at] - 1].count = update.counts.front();
            } else {
                push_back({update.petalIndex, update.rarity, update.counts.front()});
            }
        }
        return;
    }

    // Each update replaces all stacks of one kind. Find their positions in a
    // single walk, then apply updates in wire order, including repeated keys.
    std::unordered_map<std::size_t, std::vector<std::size_t>> positions;
    positions.reserve(updates.size());
    for (const Update& update : updates) {
        positions.try_emplace(key(update.petalIndex, update.rarity));
    }
    for (std::size_t i = 0; i < stacks_.size(); ++i) {
        const auto& stack = stacks_[i];
        auto found = positions.find(key(stack.petalIndex, stack.rarity));
        if (found != positions.end()) found->second.push_back(i);
    }

    // Delay erases so the positions stay valid. An empty stack can be a
    // legitimate entry, so mark removals separately from the counts.
    std::vector<bool> removed;
    for (const Update& update : updates) {
        auto& slots = positions.at(key(update.petalIndex, update.rarity));
        for (std::size_t i = 0; i < update.counts.size(); ++i) {
            if (i == slots.size()) {
                slots.push_back(stacks_.size());
                push_back({update.petalIndex, update.rarity, update.counts[i]});
            } else {
                stacks_[slots[i]].count = update.counts[i];
            }
        }
        if (slots.size() > update.counts.size()) {
            removed.resize(stacks_.size());
            while (slots.size() > update.counts.size()) {
                removed[slots.back()] = true;
                slots.pop_back();
            }
        }
    }
    if (removed.empty()) return;

    hasDuplicates_ = false;
    std::fill(first_.begin(), first_.end(), 0);
    std::size_t kept = 0;
    for (std::size_t i = 0; i < stacks_.size(); ++i) {
        if (i < removed.size() && removed[i]) continue;
        stacks_[kept] = stacks_[i];
        index(kept++);
    }
    stacks_.resize(kept);
}

} // namespace flix
