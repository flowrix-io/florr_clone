#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"

namespace flix {

class World;

/// One column of type-erased, contiguous component storage.
struct Column {
    const ComponentInfo* info = nullptr;
    std::byte* data = nullptr;

    void* at(std::size_t row) { return data + row * info->size; }
    const void* at(std::size_t row) const { return data + row * info->size; }
};

/// All entities sharing exactly one component set.
class Archetype {
  public:
    Archetype(ComponentMask mask, std::vector<ComponentId> ids);
    ~Archetype();
    Archetype(const Archetype&) = delete;
    Archetype& operator=(const Archetype&) = delete;

    const ComponentMask& mask() const { return mask_; }
    const std::vector<ComponentId>& componentIds() const { return ids_; }
    std::size_t count() const { return count_; }
    std::uint32_t index() const { return index_; }

    bool has(ComponentId id) const { return id < kMaxComponents && columnOf_[id] >= 0; }

    /// Raw column for `id`, or nullptr when this archetype lacks it.
    Column* column(ComponentId id) {
        if (id >= kMaxComponents) return nullptr;
        const int slot = columnOf_[id];
        return slot < 0 ? nullptr : &columns_[static_cast<std::size_t>(slot)];
    }

    template <class T>
    T* data() {
        Column* c = column(componentId<T>());
        return c ? reinterpret_cast<T*>(c->data) : nullptr;
    }

    const Entity* entities() const { return entities_.data(); }

  private:
    friend class World;

    /// Appends a default-constructed row for `e` and returns its index.
    std::size_t addRow(Entity e);
    /// Swap-removes `row`. Returns the entity relocated into the hole, or
    /// NULL_ENTITY when `row` was last — the caller must repair its location.
    Entity removeRow(std::size_t row);
    // Reserve space for more rows.
    void reserve(std::size_t capacity);

    ComponentMask mask_;
    std::vector<ComponentId> ids_; // sorted ascending
    std::vector<Column> columns_;  // parallel to ids_
    std::int16_t columnOf_[kMaxComponents];
    std::vector<Entity> entities_;
    std::size_t count_ = 0;
    std::size_t capacity_ = 0;
    std::uint32_t index_ = 0;
};

} // namespace flix
