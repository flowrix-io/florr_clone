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

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "component.h"
#include "entity.h"
#include "types.h"

#include <cassert>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace flix {

class World;

// ---------------------------------------------------------------------------
// Archetype
// ---------------------------------------------------------------------------

/// One column of type-erased, contiguous component storage.
struct Column {
    const ComponentInfo* info = nullptr;
    std::byte* data = nullptr;

    // Look up an entry by index.
    // Time O(1), space O(1).
    void* at(std::size_t row) { return data + row * info->size; }
    // Look up an entry by index.
    // Time O(1), space O(1).
    const void* at(std::size_t row) const { return data + row * info->size; }
};

/// All entities sharing exactly one component set.
class Archetype {
  public:
    // Set up storage for the component columns.
    // Time O(components), space O(components).
    Archetype(ComponentMask mask, std::vector<ComponentId> ids);
    // Release all component columns.
    // Time O(rows * columns), space O(1).
    ~Archetype();
    Archetype(const Archetype&) = delete;
    Archetype& operator=(const Archetype&) = delete;

    // Get the component mask.
    // Time O(1), space O(1).
    const ComponentMask& mask() const { return mask_; }
    // List the component types in this archetype.
    // Time O(1), space O(1).
    const std::vector<ComponentId>& componentIds() const { return ids_; }
    // Count occupied rows.
    // Time O(1), space O(1).
    std::size_t count() const { return count_; }
    // Look up the archetype index.
    // Time O(1), space O(1).
    std::uint32_t index() const { return index_; }

    // Check whether the archetype contains a component type.
    // Time O(1), space O(1).
    bool has(ComponentId id) const { return id < kMaxComponents && columnOf_[id] >= 0; }

    /// Raw column for `id`, or nullptr when this archetype lacks it.
    /// Look up a component column.
    /// Time O(1), space O(1).
    Column* column(ComponentId id) {
        if (id >= kMaxComponents) return nullptr;
        const int slot = columnOf_[id];
        return slot < 0 ? nullptr : &columns_[static_cast<std::size_t>(slot)];
    }

    // Access the typed component array.
    // Time O(1), space O(1).
    template <class T>
    T* data() {
        Column* c = column(componentId<T>());
        return c ? reinterpret_cast<T*>(c->data) : nullptr;
    }

    // Access the entities in row order.
    // Time O(1), space O(1).
    const Entity* entities() const { return entities_.data(); }

  private:
    friend class World;

    /// Appends a default-constructed row for `e` and returns its index.
    /// Allocate a row for an entity.
    /// Time O(columns), space O(1) (amortized).
    std::size_t addRow(Entity e);
    /// Swap-removes `row`. Returns the entity relocated into the hole, or
    /// NULL_ENTITY when `row` was last — the caller must repair its location.
    /// Remove the row and fill the gap.
    /// Time O(columns), space O(1).
    Entity removeRow(std::size_t row);
    // Reserve space for more rows.
    // Time O(rows * columns), space O(capacity * columns) (when growing).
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

// ---------------------------------------------------------------------------
// World
// ---------------------------------------------------------------------------

class World {
  public:
    // Initialize the entity store.
    // Time O(components log components), space O(components) (amortized).
    World();
    // Release the entities and their component storage.
    // Time O(entities + archetypes), space O(1).
    ~World();
    World(const World&) = delete;
    World& operator=(const World&) = delete;

    // -- entity lifecycle ---------------------------------------------------

    /// Creates an entity with no components.
    /// Create an entity with no components.
    /// Time O(1), space O(1) (amortized for fixed component types).
    Entity create();

    /// True when the handle names a live entity. A handle whose slot has since
    /// been recycled reports false, which is the point of the generation field.
    /// Check whether the entity handle is still valid.
    /// Time O(1), space O(1).
    bool isAlive(Entity e) const {
        if (e == NULL_ENTITY) return false;
        const std::uint32_t i = entityIndex(e);
        return i < slots_.size() && slots_[i].alive && slots_[i].generation == entityGeneration(e);
    }

    /// Destroys `e` and frees its slot. Safe on an already-dead handle.
    /// Remove an entity and recycle its slot.
    /// Time O(1), space O(1) (amortized for fixed component types).
    bool destroy(Entity e);

    /// Live entity count.
    /// Count live entities.
    /// Time O(1), space O(1).
    std::size_t size() const { return liveCount_; }

    /// Bumped on every create and destroy, so a derived view can tell in O(1)
    /// whether it is stale. Deliberately NOT bumped by add/remove: those move
    /// an entity between archetypes but cannot change which entities exist.
    /// Read the version of the world structure.
    /// Time O(1), space O(1).
    std::uint64_t version() const { return structuralVersion_; }

    // -- components ---------------------------------------------------------

    // Check whether the entity has this component.
    // Time O(1), space O(1).
    template <class T>
    bool has(Entity e) const {
        if (!isAlive(e)) return false;
        return archetypes_[slots_[entityIndex(e)].archetype]->has(componentId<T>());
    }

    /// Adds `T` (default-constructed) and returns a reference to it. Returns
    /// the existing component untouched when already present.
    /// Add a component to the entity.
    /// Time O(1), space O(1) (expected amortized for fixed component types).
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
    /// Add a component to the entity.
    /// Time O(1), space O(1) (expected amortized for fixed component types).
    template <class T>
    T& add(Entity e, T value) {
        T& ref = add<T>(e);
        ref = std::move(value);
        return ref;
    }

    /// Removes `T`. No-op when absent.
    /// Remove a component from the entity.
    /// Time O(1), space O(1) (expected amortized for fixed component types).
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
    /// Look up an optional component.
    /// Time O(1), space O(1).
    template <class T>
    T* tryGet(Entity e) {
        if (!isAlive(e)) return nullptr;
        const Slot& slot = slots_[entityIndex(e)];
        Column* c = archetypes_[slot.archetype]->column(componentId<T>());
        // Strided by sizeof(T), which is the column's info->size: one fewer
        // dependent load than Column::at() on the hottest lookup there is.
        return c ? reinterpret_cast<T*>(c->data) + slot.row : nullptr;
    }

    // Look up an optional component.
    // Time O(1), space O(1).
    template <class T>
    const T* tryGet(Entity e) const {
        return const_cast<World*>(this)->tryGet<T>(e);
    }

    /// Two components of `e` off one entity lookup -- either pointer null when
    /// it lacks that one, both when it is dead. For the inner loops that ask
    /// every candidate for the same pair.
    /// Look up two components on the same entity.
    /// Time O(1), space O(1).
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
    /// Access a required component.
    /// Time O(1), space O(1).
    template <class T>
    T& get(Entity e) {
        T* p = tryGet<T>(e);
        assert(p && "World::get on an entity without that component");
        return *p;
    }

    /// Adds `T` when missing and returns it either way.
    /// Add the component if it is missing.
    /// Time O(1), space O(1) (expected amortized for fixed component types).
    template <class T>
    T& ensure(Entity e) {
        if (T* p = tryGet<T>(e)) return *p;
        return add<T>(e);
    }

    // -- archetype access for queries ---------------------------------------

    // Access the world's archetypes.
    // Time O(1), space O(1).
    const std::vector<std::unique_ptr<Archetype>>& archetypes() const { return archetypes_; }
    // Count the world's archetypes.
    // Time O(1), space O(1).
    std::size_t archetypeCount() const { return archetypes_.size(); }

  private:
    struct Slot {
        std::uint32_t generation = 0;
        std::uint32_t archetype = 0;
        std::uint32_t row = 0;
        bool alive = false;
    };

    // Require a live entity handle.
    // Time O(1), space O(1).
    void assertAlive(Entity e, const char* op) const;
    // Find or create storage for a set of component types.
    // Time O(components log components), space O(components) (expected lookup after sorting).
    Archetype* getOrCreateArchetype(std::vector<ComponentId> ids);
    // Move the entity to a different archetype.
    // Time O(1), space O(1) (amortized for fixed component types).
    void moveEntity(Entity e, Archetype* from, Archetype* to);
    // Free the row occupied by the entity.
    // Time O(1), space O(1) (amortized for fixed component types).
    void releaseRow(Archetype* archetype, std::size_t row);

    std::vector<Slot> slots_;
    std::vector<std::uint32_t> freeSlots_;
    std::size_t liveCount_ = 0;
    std::uint64_t structuralVersion_ = 0;

    std::vector<std::unique_ptr<Archetype>> archetypes_;
    std::unordered_map<std::string, std::uint32_t> archetypeByKey_;
};

// ---------------------------------------------------------------------------
// Query
// ---------------------------------------------------------------------------

/// A cached set of archetypes matching a component filter.
///
/// Build one per system and reuse it every tick: the matched-archetype list is
/// rebuilt only when the world grows a new archetype, so steady-state iteration
/// costs nothing beyond the loop. Constructing a Query per tick throws that
/// away, and is the one way to make this slow.
template <class... Ts>
class Query {
  public:
    // Set up an entity query.
    // Time O(1), space O(1).
    explicit Query(World& world) : world_(&world), all_(maskOf<Ts...>()) {}

    /// Excludes entities carrying any of `Es`. Chainable at construction:
    ///     Query<Position, Velocity> movers{world}; movers.without<Frozen>();
    /// Exclude entities with these components.
    /// Time O(1), space O(1).
    template <class... Es>
    Query& without() {
        none_ |= maskOf<Es...>();
        seenArchetypes_ = static_cast<std::size_t>(-1);
        return *this;
    }

    /// Calls `fn(Entity, Ts&...)` for every matching entity.
    ///
    /// Structural changes (create/destroy/add/remove) during iteration
    /// invalidate the column pointers. Queue them and apply after the loop —
    /// CommandBuffer exists for exactly this.
    /// Visit each matching entity.
    /// Time O(archetypes + matches + T), space O(archetypes + S) (including callbacks).
    template <class F>
    void each(F&& fn) {
        refresh();
        for (const std::uint32_t ai : matched_) {
            Archetype& a = *world_->archetypes()[ai];
            const std::size_t n = a.count();
            if (n == 0) continue;
            std::tuple<Ts*...> cols{a.template data<Ts>()...};
            const Entity* ents = a.entities();
            for (std::size_t i = 0; i < n; ++i) {
                fn(ents[i], std::get<Ts*>(cols)[i]...);
            }
        }
    }

    /// Calls `fn(count, const Entity*, Ts*...)` once per matching archetype,
    /// handing over raw column pointers. For hot loops that want to hoist
    /// everything above the row loop, or to SIMD over a column.
    /// Visit each matching block of components.
    /// Time O(archetypes + T), space O(archetypes + S) (including callbacks).
    template <class F>
    void chunks(F&& fn) {
        refresh();
        for (const std::uint32_t ai : matched_) {
            Archetype& a = *world_->archetypes()[ai];
            if (a.count() == 0) continue;
            fn(a.count(), a.entities(), a.template data<Ts>()...);
        }
    }

    /// Snapshots matching entities into `out`.
    ///
    /// Allocates, so this is for setup, teardown and the "act on everything
    /// matching, possibly destroying it" case — taking the snapshot first is
    /// what makes structural mutation safe there.
    /// Collect all matching entity handles.
    /// Time O(archetypes + matches), space O(archetypes + matches).
    std::vector<Entity>& collect(std::vector<Entity>& out) {
        out.clear();
        refresh();
        for (const std::uint32_t ai : matched_) {
            Archetype& a = *world_->archetypes()[ai];
            out.insert(out.end(), a.entities(), a.entities() + a.count());
        }
        return out;
    }

    // Collect all matching entity handles.
    // Time O(archetypes + matches), space O(archetypes + matches).
    std::vector<Entity> collect() {
        std::vector<Entity> out;
        collect(out);
        return out;
    }

    // Count matching entities.
    // Time O(archetypes), space O(archetypes) (including cache refresh).
    std::size_t count() {
        refresh();
        std::size_t n = 0;
        for (const std::uint32_t ai : matched_)
            n += world_->archetypes()[ai]->count();
        return n;
    }

    /// The first matching entity, or NULL_ENTITY. For singletons.
    /// Find the first matching entity.
    /// Time O(archetypes), space O(archetypes) (including cache refresh).
    Entity first() {
        refresh();
        for (const std::uint32_t ai : matched_) {
            Archetype& a = *world_->archetypes()[ai];
            if (a.count() > 0) return a.entities()[0];
        }
        return NULL_ENTITY;
    }

  private:
    // Refresh the list of matching archetypes.
    // Time O(archetypes), space O(archetypes) (constant on a cache hit).
    void refresh() {
        const std::size_t total = world_->archetypeCount();
        if (seenArchetypes_ == total) return;
        matched_.clear();
        for (std::size_t i = 0; i < total; ++i) {
            const ComponentMask& m = world_->archetypes()[i]->mask();
            if ((m & all_) == all_ && (m & none_).none()) {
                matched_.push_back(static_cast<std::uint32_t>(i));
            }
        }
        seenArchetypes_ = total;
    }

    World* world_;
    ComponentMask all_;
    ComponentMask none_;
    std::vector<std::uint32_t> matched_;
    std::size_t seenArchetypes_ = static_cast<std::size_t>(-1);
};

// ---------------------------------------------------------------------------
// CommandBuffer
// ---------------------------------------------------------------------------

/// Structural changes deferred until a safe point.
///
/// Systems iterate columns by pointer, so creating or destroying an entity
/// mid-iteration can reallocate the very array being walked. Every system
/// therefore records its structural intent here, and the server flushes it at
/// a point where nothing holds a column pointer: once per tick, right after
/// the reaper (GameServer::tick's "reap" phase), and on the tick an empty
/// world returns early from (the idle gate), so a body queued for destruction
/// between ticks does not wait for the next player to arrive. Nothing between
/// the systems of one tick flushes it -- an entity destroyed mid-tick is still
/// alive, and still found by queries, until the reap.
class CommandBuffer {
  public:
    // Initialize the command queue.
    // Time O(1), space O(1).
    explicit CommandBuffer(World& world) : world_(&world) {}

    // Queue an entity for removal.
    // Time O(1), space O(1) (amortized).
    void destroy(Entity e) { destroys_.push_back(e); }

    /// Runs `fn(World&)` at flush time. The general escape hatch for "spawn
    /// this thing, but not from inside the loop that decided to".
    /// Queue an operation for later.
    /// Time O(1), space O(1) (amortized).
    void defer(std::function<void(World&)> fn) { deferred_.push_back(std::move(fn)); }

    // Queue a component to be added.
    // Time O(1), space O(1) (amortized).
    template <class T>
    void addComponent(Entity e, T value) {
        // Add the component if the entity is still alive.
        // Callback time O(1), space O(1).
        deferred_.push_back([e, v = std::move(value)](World& w) mutable {
            if (w.isAlive(e)) w.add<T>(e, std::move(v));
        });
    }

    // Queue a component for removal.
    // Time O(1), space O(1) (amortized).
    template <class T>
    void removeComponent(Entity e) {
        // Remove the component if the entity is still alive.
        // Callback time O(1), space O(1).
        deferred_.push_back([e](World& w) {
            if (w.isAlive(e)) w.remove<T>(e);
        });
    }

    // Check whether any commands are queued.
    // Time O(1), space O(1).
    bool empty() const { return destroys_.empty() && deferred_.empty(); }

    /// Whether `e` is queued to be destroyed at the next flush: still alive to
    /// every query, but already gone as far as anything about to be saved is
    /// concerned. A linear scan, for the odd entity rather than a whole pass.
    /// Check whether an entity is due for removal.
    /// Time O(pending), space O(1).
    bool destroying(Entity e) const {
        for (const Entity queued : destroys_) {
            if (queued == e) return true;
        }
        return false;
    }

    /// Applies deferred work, then destroys. Destroys run last so a command
    /// that spawns a replacement for a dying entity is not itself undone.
    /// Apply the queued changes to the world.
    /// Time O(commands + T), space O(commands + S) (including deferred work).
    void flush() {
        // Swap the queues out first: a deferred command may enqueue more work,
        // and appending to a vector being iterated would invalidate it.
        auto deferred = std::move(deferred_);
        deferred_.clear();
        for (auto& fn : deferred)
            fn(*world_);

        auto destroys = std::move(destroys_);
        destroys_.clear();
        for (const Entity e : destroys)
            world_->destroy(e);

        // A destroy handler may have queued more; drain to a fixed point so a
        // chain (mob dies -> drops loot -> loot expires) never straddles ticks.
        if (!empty()) flush();
    }

  private:
    World* world_;
    std::vector<Entity> destroys_;
    std::vector<std::function<void(World&)>> deferred_;
};

} // namespace flix
