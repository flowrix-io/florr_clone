// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "shared/ecs/world.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>

namespace flix {

namespace {

/// A broken invariant. Thrown where a throw can be caught; where it cannot,
/// the message is printed and the program aborted, which is what the uncaught
/// throw came to. That is the Skia web build, which compiles with
/// -fno-exceptions, and every other emscripten build as well: they compile
/// throws but link with catching disabled, so a throw aborts on the spot and
/// takes its message with it: in the Node server's log, every one of these
/// was the same bare "Aborted(undefined)".
/// Report the failure.
/// Time O(1), space O(1).
template <typename Error, typename... Args>
[[noreturn]] void fail(Args&&... args) {
#if defined(__cpp_exceptions) && (!defined(__EMSCRIPTEN__) || defined(__WASM_EXCEPTIONS__))
    throw Error(std::forward<Args>(args)...);
#else
    const Error error(std::forward<Args>(args)...);
    std::fprintf(stderr, "flowrix: %s\n", error.what());
    std::abort();
#endif
}

} // namespace

// ---------------------------------------------------------------------------
// entity.h
// ---------------------------------------------------------------------------

// Format an entity handle for diagnostics.
// Time O(1), space O(1).
std::string entityToString(Entity e) {
    if (e == NULL_ENTITY) return "Entity(null)";
    return "Entity(" + std::to_string(entityIndex(e)) + "v" + std::to_string(entityGeneration(e)) + ")";
}

// ---------------------------------------------------------------------------
// Component registry
// ---------------------------------------------------------------------------

namespace {

// Archetype columns hold a `const ComponentInfo*` for the lifetime of the
// world, so entries must never move. A fixed array (rather than a vector that
// reallocates as later component types register themselves) is what makes
// those pointers stable.
struct Registry {
    ComponentInfo entries[kMaxComponents];
    std::size_t count = 0;
};

// Get the registry.
// Time O(1), space O(1).
Registry& registry() {
    static Registry r;
    return r;
}

} // namespace

namespace detail {
// Register a component type.
// Time O(1), space O(1) (amortized).
ComponentId registerComponent(ComponentInfo info) {
    Registry& r = registry();
    if (r.count >= kMaxComponents) {
        fail<std::runtime_error>("component registry full; raise flix::kMaxComponents");
    }
    info.id = static_cast<ComponentId>(r.count);
    r.entries[r.count++] = info;
    return info.id;
}
} // namespace detail

// Count registered component types.
// Time O(1), space O(1).
std::size_t componentCount() {
    return registry().count;
}

// Look up a component type by ID.
// Time O(1), space O(1).
const ComponentInfo* componentById(ComponentId id) {
    Registry& r = registry();
    return id < r.count ? &r.entries[id] : nullptr;
}

// ---------------------------------------------------------------------------
// Archetype
// ---------------------------------------------------------------------------

namespace {

// Allocate aligned storage for components.
// Time O(1), space O(1).
void* alignedAllocate(std::size_t bytes, std::size_t align) {
    if (bytes == 0) return nullptr;
    // aligned_alloc requires a size that is a multiple of the alignment.
    const std::size_t alignment = std::max<std::size_t>(align, alignof(std::max_align_t));
    const std::size_t rounded = ((bytes + alignment - 1) / alignment) * alignment;
    void* p = std::aligned_alloc(alignment, rounded);
    if (!p) fail<std::bad_alloc>();
    return p;
}

} // namespace

// Set up storage for the component columns.
// Time O(components), space O(components).
Archetype::Archetype(ComponentMask mask, std::vector<ComponentId> ids)
    : mask_(mask), ids_(std::move(ids)) {
    std::fill(std::begin(columnOf_), std::end(columnOf_), static_cast<std::int16_t>(-1));
    columns_.reserve(ids_.size());
    for (std::size_t i = 0; i < ids_.size(); ++i) {
        Column c;
        c.info = componentById(ids_[i]);
        columns_.push_back(c);
        columnOf_[ids_[i]] = static_cast<std::int16_t>(i);
    }
}

// Release all component columns.
// Time O(rows * columns), space O(1).
Archetype::~Archetype() {
    for (Column& c : columns_) {
        if (!c.data) continue;
        if (!c.info->trivial) {
            for (std::size_t row = 0; row < count_; ++row)
                c.info->destroy(c.at(row));
        }
        std::free(c.data);
    }
}

// Reserve space for more rows.
// Time O(rows * columns), space O(capacity * columns) (when growing).
void Archetype::reserve(std::size_t capacity) {
    if (capacity <= capacity_) return;
    // Geometric growth from a small floor. Most archetypes hold a handful of
    // entities (one per player, one per boss), so starting at 8 keeps the long
    // tail cheap while the crowded ones still double.
    std::size_t next = capacity_ == 0 ? 8 : capacity_;
    while (next < capacity)
        next *= 2;

    for (Column& c : columns_) {
        auto* fresh = static_cast<std::byte*>(alignedAllocate(next * c.info->size, c.info->align));
        if (c.data) {
            if (c.info->trivial) {
                std::memcpy(fresh, c.data, count_ * c.info->size);
            } else {
                for (std::size_t row = 0; row < count_; ++row) {
                    c.info->moveConstruct(fresh + row * c.info->size, c.at(row));
                    c.info->destroy(c.at(row));
                }
            }
            std::free(c.data);
        }
        c.data = fresh;
    }
    entities_.resize(next);
    capacity_ = next;
}

// Allocate a row for an entity.
// Time O(columns), space O(1) (amortized).
std::size_t Archetype::addRow(Entity e) {
    if (count_ == capacity_) reserve(count_ + 1);
    const std::size_t row = count_++;
    entities_[row] = e;
    // Always default-CONSTRUCT, never memset.
    //
    // Zeroing looks like a harmless fast path for a trivially copyable type,
    // and it silently throws away every in-class initialiser: a component
    // declaring `double speedScale = 1.0` would arrive as 0.0, and a system
    // multiplying by it would quietly do nothing at all. The compiler emits a
    // trivial constructor for these types anyway, so the "fast path" bought
    // nothing to begin with.
    for (Column& c : columns_)
        c.info->defaultConstruct(c.at(row));
    return row;
}

// Remove the row and fill the gap.
// Time O(columns), space O(1).
Entity Archetype::removeRow(std::size_t row) {
    const std::size_t last = count_ - 1;
    Entity moved = NULL_ENTITY;

    if (row != last) {
        for (Column& c : columns_) {
            if (c.info->trivial) {
                std::memcpy(c.at(row), c.at(last), c.info->size);
            } else {
                c.info->moveAssign(c.at(row), c.at(last));
            }
        }
        entities_[row] = entities_[last];
        moved = entities_[row];
    }

    if (!columns_.empty()) {
        for (Column& c : columns_) {
            if (!c.info->trivial) c.info->destroy(c.at(last));
        }
    }
    count_ = last;
    return moved;
}

// ---------------------------------------------------------------------------
// World
// ---------------------------------------------------------------------------

namespace {

// Build a key from the component IDs.
// Time O(components), space O(components).
std::string archetypeKey(const std::vector<ComponentId>& ids) {
    std::string key;
    key.reserve(ids.size() * 4);
    for (const ComponentId id : ids) {
        key += std::to_string(id);
        key += ',';
    }
    return key;
}

} // namespace

// Initialize the entity store.
// Time O(components log components), space O(components) (amortized).
World::World() {
    // Slot 0 is reserved so that no live handle can equal NULL_ENTITY.
    slots_.push_back(Slot{});
    // The empty archetype holds freshly created, component-less entities.
    getOrCreateArchetype({});
}

// Release the entities and their component storage.
// Time O(entities + archetypes), space O(1).
World::~World() = default;

// Create an entity with no components.
// Time O(1), space O(1) (amortized for fixed component types).
Entity World::create() {
    return createIn(*archetypes_.front());
}

Entity World::createIn(Archetype& target) {
    std::uint32_t index;
    if (!freeSlots_.empty()) {
        index = freeSlots_.back();
        freeSlots_.pop_back();
    } else {
        index = static_cast<std::uint32_t>(slots_.size());
        slots_.push_back(Slot{});
    }

    Slot& slot = slots_[index];
    const Entity e = makeEntity(index, slot.generation);
    slot.alive = true;
    slot.archetype = target.index();
    slot.row = static_cast<std::uint32_t>(target.addRow(e));

    ++liveCount_;
    ++structuralVersion_;
    return e;
}

// Remove an entity and recycle its slot.
// Time O(1), space O(1) (amortized for fixed component types).
bool World::destroy(Entity e) {
    if (!isAlive(e)) return false;
    const std::uint32_t index = entityIndex(e);
    Slot& slot = slots_[index];

    releaseRow(archetypes_[slot.archetype].get(), slot.row);

    slot.alive = false;
    // Wrapping the generation is fine: a handle only aliases after 2^32
    // recycles of the same slot, which no session reaches.
    ++slot.generation;

    freeSlots_.push_back(index);
    --liveCount_;
    ++structuralVersion_;
    return true;
}

// Require a live entity handle.
// Time O(1), space O(1).
void World::assertAlive(Entity e, const char* op) const {
    if (!isAlive(e)) {
        fail<std::runtime_error>(std::string(op) + "() on dead or invalid " + entityToString(e));
    }
}

// Find or create storage for a set of component types.
// Time O(components log components), space O(components) (expected lookup after sorting).
Archetype* World::getOrCreateArchetype(std::vector<ComponentId> ids) {
    std::sort(ids.begin(), ids.end());
    const std::string key = archetypeKey(ids);
    if (auto it = archetypeByKey_.find(key); it != archetypeByKey_.end()) {
        return archetypes_[it->second].get();
    }

    ComponentMask mask;
    for (const ComponentId id : ids) {
        if (mask.test(id)) fail<std::invalid_argument>("duplicate component type in archetype");
        mask.set(id);
    }

    auto archetype = std::make_unique<Archetype>(mask, std::move(ids));
    archetype->index_ = static_cast<std::uint32_t>(archetypes_.size());
    Archetype* raw = archetype.get();
    archetypeByKey_.emplace(key, archetype->index_);
    archetypes_.push_back(std::move(archetype));
    return raw;
}

// Move the entity to a different archetype.
// Time O(1), space O(1) (amortized for fixed component types).
void World::moveEntity(Entity e, Archetype* from, Archetype* to) {
    Slot& slot = slots_[entityIndex(e)];
    const std::size_t fromRow = slot.row;
    const std::size_t toRow = to->addRow(e);

    // Carry over every component the two archetypes share. Components only in
    // `from` are dropped; components only in `to` keep their fresh default.
    for (const ComponentId id : to->componentIds()) {
        Column* src = from->column(id);
        if (!src) continue;
        Column* dst = to->column(id);
        if (src->info->trivial) {
            std::memcpy(dst->at(toRow), src->at(fromRow), src->info->size);
        } else {
            src->info->moveAssign(dst->at(toRow), src->at(fromRow));
        }
    }

    slot.archetype = to->index();
    slot.row = static_cast<std::uint32_t>(toRow);
    releaseRow(from, fromRow);
}

// Free the row occupied by the entity.
// Time O(1), space O(1) (amortized for fixed component types).
void World::releaseRow(Archetype* archetype, std::size_t row) {
    const Entity moved = archetype->removeRow(row);
    if (moved != NULL_ENTITY) {
        slots_[entityIndex(moved)].row = static_cast<std::uint32_t>(row);
    }
}

} // namespace flix
