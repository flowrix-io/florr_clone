#pragma once
// The ECS world: entity table, archetype graph, and queries.
//
//   Entity handle  ->  (archetype, row)
//   Archetype      ->  one contiguous column per component type
//
// Adding or removing a component MOVES the entity to a different archetype,
// which relocates every one of its components and swap-removes the old row.
// That is the expensive operation here, so state that toggles every few ticks
// belongs in a field on a component the entity always has, not in its own tag
// component. Tags are for what an entity fundamentally IS (a projectile, a
// petal, a centipede segment), which changes at most once in its lifetime.

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "shared/ecs/archetype.h"
#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"

namespace flix {

class World {
  public:
    World();
    ~World();
    World(const World&) = delete;
    World& operator=(const World&) = delete;

    // -- entity lifecycle ---------------------------------------------------

    /// Create an empty entity for incremental construction.
    Entity create();

    /// Build the initial component set in a single archetype. Pass values by
    /// copy so a column resize cannot invalidate a source in this world.
    template <class... Ts>
    Entity createWith(Ts... components) {
        Archetype* target = getOrCreateArchetype({componentId<Ts>()...});
        const Entity e = createIn(*target);
        ((get<Ts>(e) = std::move(components)), ...);
        return e;
    }

    /// True when the handle names a live entity. A handle whose slot has since
    /// been recycled reports false, which is the point of the generation field.
    bool isAlive(Entity e) const {
        if (e == NULL_ENTITY) return false;
        const std::uint32_t i = entityIndex(e);
        return i < slots_.size() && slots_[i].alive && slots_[i].generation == entityGeneration(e);
    }

    /// Destroys `e` and frees its slot. Safe on an already-dead handle.
    bool destroy(Entity e);

    /// Live entity count.
    std::size_t size() const { return liveCount_; }

    /// Bumped on every create and destroy, so a derived view can tell in O(1)
    /// whether it is stale. Deliberately NOT bumped by add/remove: those move
    /// an entity between archetypes but cannot change which entities exist.
    std::uint64_t version() const { return structuralVersion_; }

    // -- components ---------------------------------------------------------

    template <class T>
    bool has(Entity e) const {
        if (!isAlive(e)) return false;
        return archetypes_[slots_[entityIndex(e)].archetype]->has(componentId<T>());
    }

    /// Adds `T` (default-constructed) and returns a reference to it. Returns
    /// the existing component untouched when already present.
    template <class T>
    T& add(Entity e) {
        assertAlive(e, "add");
        const ComponentId id = componentId<T>();
        Slot& slot = slots_[entityIndex(e)];
        Archetype* from = archetypes_[slot.archetype].get();
        if (!from->has(id)) {
            auto ids = from->componentIds();
            ids.insert(std::lower_bound(ids.begin(), ids.end(), id), id);
            moveEntity(e, from, getOrCreateArchetype(std::move(ids)));
        }
        return *reinterpret_cast<T*>(archetypes_[slot.archetype]->column(id)->at(slot.row));
    }

    /// Adds `T` initialised to `value`, overwriting any existing component.
    template <class T>
    T& add(Entity e, T value) {
        T& ref = add<T>(e);
        ref = std::move(value);
        return ref;
    }

    /// Removes `T`. No-op when absent.
    template <class T>
    void remove(Entity e) {
        assertAlive(e, "remove");
        const ComponentId id = componentId<T>();
        Slot& slot = slots_[entityIndex(e)];
        Archetype* from = archetypes_[slot.archetype].get();
        if (!from->has(id)) return;
        auto ids = from->componentIds();
        ids.erase(std::remove(ids.begin(), ids.end(), id), ids.end());
        moveEntity(e, from, getOrCreateArchetype(std::move(ids)));
    }

    /// Pointer to `e`'s `T`, or nullptr when the entity is dead or lacks it.
    /// Prefer this to has()+get(): one lookup instead of two.
    template <class T>
    T* tryGet(Entity e) {
        if (!isAlive(e)) return nullptr;
        const Slot& slot = slots_[entityIndex(e)];
        Column* c = archetypes_[slot.archetype]->column(componentId<T>());
        // Strided by sizeof(T), which is the column's info->size: one fewer
        // dependent load than Column::at() on the hottest lookup there is.
        return c ? reinterpret_cast<T*>(c->data) + slot.row : nullptr;
    }

    template <class T>
    const T* tryGet(Entity e) const {
        return const_cast<World*>(this)->tryGet<T>(e);
    }

    /// Two components of `e` off one entity lookup -- either pointer null when
    /// it lacks that one, both when it is dead. For the inner loops that ask
    /// every candidate for the same pair.
    template <class A, class B>
    std::pair<A*, B*> tryGetPair(Entity e) {
        if (!isAlive(e)) return {nullptr, nullptr};
        const Slot& slot = slots_[entityIndex(e)];
        Archetype& archetype = *archetypes_[slot.archetype];
        Column* a = archetype.column(componentId<A>());
        Column* b = archetype.column(componentId<B>());
        return {a ? reinterpret_cast<A*>(a->data) + slot.row : nullptr,
                b ? reinterpret_cast<B*>(b->data) + slot.row : nullptr};
    }

    /// Reference to `e`'s `T`. Undefined behaviour if absent — use only where
    /// the query or prefab guarantees presence.
    template <class T>
    T& get(Entity e) {
        T* p = tryGet<T>(e);
        assert(p && "World::get on an entity without that component");
        return *p;
    }

    /// Adds `T` when missing and returns it either way.
    template <class T>
    T& ensure(Entity e) {
        if (T* p = tryGet<T>(e)) return *p;
        return add<T>(e);
    }

    // -- archetype access for queries ---------------------------------------

    const std::vector<std::unique_ptr<Archetype>>& archetypes() const { return archetypes_; }
    std::size_t archetypeCount() const { return archetypes_.size(); }

  private:
    struct Slot {
        std::uint32_t generation = 0;
        std::uint32_t archetype = 0;
        std::uint32_t row = 0;
        bool alive = false;
    };

    Entity createIn(Archetype& target);

    void assertAlive(Entity e, const char* op) const;
    Archetype* getOrCreateArchetype(std::vector<ComponentId> ids);
    void moveEntity(Entity e, Archetype* from, Archetype* to);
    void releaseRow(Archetype* archetype, std::size_t row);

    std::vector<Slot> slots_;
    std::vector<std::uint32_t> freeSlots_;
    std::size_t liveCount_ = 0;
    std::uint64_t structuralVersion_ = 0;

    std::vector<std::unique_ptr<Archetype>> archetypes_;
    std::unordered_map<std::string, std::uint32_t> archetypeByKey_;
};

} // namespace flix
