#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "shared/game/config.h"
#include "shared/game/spatial.h"

namespace flix {

// One entry per live band mob. Keep rows in census order because the
// replacement pass rolls its random numbers in that order.
class BandCensus {
  public:
    struct Entry {
        Entity entity;
        Vec2 position;
        std::uint16_t zone;
        std::uint16_t mobIndex;
    };

    // Get an iterator to the first entry.
    // Time O(1), space O(1).
    auto begin() const { return rows_.begin(); }
    // Get the iterator past the last entry.
    // Time O(1), space O(1).
    auto end() const { return rows_.end(); }

    // Clear the band census.
    // Time O(rows + groups), space O(1).
    void clear() {
        rows_.clear();
        positions_.clear();
        counts_.clear();
    }

    // Add an entry to the band census.
    // Time O(1), space O(1) (expected, amortized).
    void add(Entry entry) {
        positions_[entry.entity] = rows_.size();
        ++counts_[key(entry.zone, entry.mobIndex)];
        rows_.push_back(entry);
    }

    // Count the entries in the band census.
    // Time O(1), space O(1) (expected, amortized).
    int count(std::uint16_t zone, std::uint16_t type) const {
        const auto found = counts_.find(key(zone, type));
        return found == counts_.end() ? 0 : found->second;
    }

    // Transform the band census.
    // Time O(1), space O(1) (expected, amortized).
    void transform(Entity oldBody, Entity replacement, std::uint16_t type) {
        auto found = positions_.find(oldBody);
        if (found == positions_.end()) return;
        const auto index = found->second;
        positions_.erase(found);
        positions_[replacement] = index;

        auto& row = rows_[index];
        --counts_[key(row.zone, row.mobIndex)];
        row.entity = replacement;
        row.mobIndex = type;
        ++counts_[key(row.zone, row.mobIndex)];
    }

    // Remove an entry from the band census.
    // Time O(1), space O(1) (expected, amortized).
    void remove(Entity entity) {
        const auto found = positions_.find(entity);
        if (found == positions_.end()) return;
        const auto index = found->second;
        positions_.erase(found);
        const auto& row = rows_[index];
        --counts_[key(row.zone, row.mobIndex)];
        if (index + 1 != rows_.size()) {
            rows_[index] = rows_.back();
            positions_[rows_[index].entity] = index;
        }
        rows_.pop_back();
    }

    // Remove entries matching the predicate.
    // Time O(rows + T), space O(S) (expected, including predicate calls).
    template <class Predicate>
    void removeIf(Predicate remove) {
        // A realm reset preserves the relative order of the other realms.
        auto kept = rows_.begin();
        for (auto row = rows_.begin(); row != rows_.end(); ++row) {
            if (remove(*row)) {
                --counts_[key(row->zone, row->mobIndex)];
                positions_.erase(row->entity);
            } else {
                positions_[row->entity] = static_cast<std::size_t>(kept - rows_.begin());
                *kept++ = *row;
            }
        }
        rows_.erase(kept, rows_.end());
    }

  private:
    // Get the key.
    // Time O(1), space O(1).
    static std::uint32_t key(std::uint16_t zone, std::uint16_t type) {
        return (static_cast<std::uint32_t>(zone) << 16) | type;
    }
    std::vector<Entry> rows_;
    std::unordered_map<Entity, std::size_t> positions_;
    std::unordered_map<std::uint32_t, int> counts_;
};

// Placement tests use the positions recorded at census time. The grid
// identifies each sample by its row, so recycling an entity between two
// censuses can't hide an earlier sample.
class SpawnSpacing {
  public:
    // Reset the spawn spacing.
    // Time O(1), space O(1) (amortized after sizing).
    void reset(const Terrain& terrain) {
        if (!sized_) {
            grid_.sizeToRealms(terrain);
            sized_ = true;
        }
        grid_.clear();
    }

    // Add an entry to the spawn spacing.
    // Time O(cells + newSlots), space O(cells + newSlots) (amortized).
    void add(Realm realm, Vec2 position, double radius) {
        grid_.insert(static_cast<Entity>(grid_.size() + 1), realm, position, radius);
    }

    // Check whether the space is occupied.
    // Time O(cells + entries), space O(candidates).
    bool occupied(Realm realm, Vec2 position, double radius, double gap) const {
        grid_.query(realm, position, radius + gap, nearby_);
        for (Entity id : nearby_) {
            const auto& sample = *grid_.filedCircle(id);
            const double reach = radius + sample.radius + gap;
            if (distanceSq(position, sample.position) < reach * reach) return true;
        }
        return false;
    }

  private:
    bool sized_ = false;
    SpatialGrid grid_{1024.0};
    mutable std::vector<Entity> nearby_;
};

} // namespace flix
