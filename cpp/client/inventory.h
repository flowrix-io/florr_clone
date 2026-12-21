#pragma once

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

    auto begin() const { return stacks_.begin(); }
    auto end() const { return stacks_.end(); }
    std::size_t size() const { return stacks_.size(); }
    bool empty() const { return stacks_.empty(); }
    void reserve(std::size_t n) { stacks_.reserve(n); }
    void push_back(Stack stack);
    void apply(const std::vector<Update>& updates);
    void subtractStaged(std::uint16_t petal, Rarity rarity, std::uint32_t amount);

    std::uint32_t count(std::uint16_t petal, Rarity rarity) const {
        const auto at = key(petal, rarity);
        if (at >= first_.size() || !first_[at]) return 0;
        return stacks_[first_[at] - 1].count;
    }

  private:
    static std::size_t key(std::uint16_t petal, Rarity rarity) {
        return static_cast<std::size_t>(petal) * kRarityCount + rarityIndex(rarity);
    }
    void index(std::size_t i);

    bool hasDuplicates_ = false;
    std::vector<Stack> stacks_;
    std::vector<std::uint32_t> first_; // One-based so zero means absent.
};

} // namespace flix
