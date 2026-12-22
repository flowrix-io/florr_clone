#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstddef>
#include <unordered_map>
#include <utility>
#include <vector>

#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"

namespace flix {

// Keep the ledger in first-hit order. That order breaks ties for loot, XP
// and the damage board, including after a player respawns.
struct Bounty {
    struct Share {
        Entity player = NULL_ENTITY;
        double damage = 0;
    };

    double xp = 0;
    double spawnedAtMillis = 0;

    // Initialize the bounty.
    // Time O(1), space O(1).
    Bounty() = default;
    // Initialize the bounty.
    // Time O(1), space O(1).
    Bounty(double reward, double spawnedAt) : xp(reward), spawnedAtMillis(spawnedAt) {}

    // List everyone who contributed damage.
    // Time O(1), space O(1).
    const std::vector<Share>& contributors() const { return shares_; }

    // Look up the damage dealt by a player.
    // Time O(1), space O(1) (expected amortized with a bounded small list).
    double damageBy(Entity player) const {
        if (player == NULL_ENTITY) return 0;
        if (byPlayer_.empty()) {
            for (const auto& share : shares_) {
                if (share.player == player) return share.damage;
            }
            return 0;
        }
        const auto row = byPlayer_.find(player);
        return row == byPlayer_.end() ? 0.0 : shares_[row->second].damage;
    }

    // Replace the contributors.
    // Time O(contributors), space O(contributors) (expected).
    void replaceContributors(std::vector<Share> shares) {
        shares_ = std::move(shares);
        rebuildIndex();
    }

    // Record a player's damage contribution.
    // Time O(1), space O(1) (expected amortized with a bounded small list).
    void credit(Entity player, double damage) {
        // Most mobs only ever see one or two flowers. Allocate an index
        // when a crowd joins the fight.
        if (shares_.size() < kIndexThreshold) {
            for (auto& share : shares_) {
                if (share.player != player) continue;
                share.damage += damage;
                return;
            }
            shares_.push_back({player, damage});
            if (shares_.size() == kIndexThreshold) rebuildIndex();
            return;
        }
        const auto [row, added] = byPlayer_.emplace(player, shares_.size());
        if (added)
            shares_.push_back({player, damage});
        else
            shares_[row->second].damage += damage;
    }

    // Transfer the credit.
    // Time O(contributors), space O(contributors) (expected).
    void transferCredit(Entity from, Entity to) {
        if (!byPlayer_.empty() && !byPlayer_.count(from)) return;
        handOver(shares_, from, to);
        rebuildIndex();
    }

    // Nest waves keep a separate snapshot of the same ledger.
    // Transfer damage credit to another player.
    // Time O(contributors), space O(1).
    static void handOver(std::vector<Share>& shares, Entity from, Entity to) {
        if (from == to || from == NULL_ENTITY || to == NULL_ENTITY) return;
        const std::size_t none = shares.size();
        std::size_t fromAt = none;
        std::size_t toAt = none;
        for (std::size_t i = 0; i < shares.size(); ++i) {
            if (shares[i].player == from)
                fromAt = i;
            else if (shares[i].player == to)
                toAt = i;
        }
        if (fromAt == none) return;
        if (toAt == none) {
            shares[fromAt].player = to;
            return;
        }
        const std::size_t keep = fromAt < toAt ? fromAt : toAt;
        const std::size_t drop = fromAt < toAt ? toAt : fromAt;
        shares[keep] = Share{to, shares[fromAt].damage + shares[toAt].damage};
        shares.erase(shares.begin() + static_cast<std::ptrdiff_t>(drop));
    }

  private:
    static constexpr std::size_t kIndexThreshold = 8;
    std::vector<Share> shares_;
    std::unordered_map<Entity, std::size_t> byPlayer_;

    // Rebuild the lookup from players to contributions.
    // Time O(contributors), space O(contributors) (expected).
    void rebuildIndex() {
        byPlayer_.clear();
        if (shares_.size() < kIndexThreshold) return;
        byPlayer_.reserve(shares_.size());
        for (std::size_t i = 0; i < shares_.size(); ++i)
            byPlayer_.emplace(shares_[i].player, i);
    }
};

/// Set on a mob once its drops have been rolled.
///
/// Death is a component that survives to the end of the tick so later systems
/// can read it, which means "is dead" is not by itself a one-shot signal. This
/// tag is: without it a mob whose corpse lingers for a second tick would pay
/// out its whole table again.
struct LootAwarded {};

} // namespace flix

FLIX_COMPONENT(flix::Bounty);
FLIX_COMPONENT(flix::LootAwarded);
