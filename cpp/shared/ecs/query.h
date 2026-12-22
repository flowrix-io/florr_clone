#pragma once

#include <cstddef>
#include <cstdint>
#include <tuple>
#include <vector>

#include "shared/ecs/world.h"

namespace flix {

/// A cached set of archetypes matching a component filter.
///
/// Build one per system and reuse it every tick: the matched-archetype list is
/// rebuilt only when the world grows a new archetype, so steady-state iteration
/// costs nothing beyond the loop. Constructing a Query per tick throws that
/// away, and is the one way to make this slow.
template <class... Ts>
class Query {
  public:
    explicit Query(World& world) : world_(&world), all_(maskOf<Ts...>()) {}

    /// Excludes entities carrying any of `Es`. Chainable at construction:
    ///     Query<Position, Velocity> movers{world}; movers.without<Frozen>();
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
    std::vector<Entity>& collect(std::vector<Entity>& out) {
        out.clear();
        refresh();
        for (const std::uint32_t ai : matched_) {
            Archetype& a = *world_->archetypes()[ai];
            out.insert(out.end(), a.entities(), a.entities() + a.count());
        }
        return out;
    }

    std::vector<Entity> collect() {
        std::vector<Entity> out;
        collect(out);
        return out;
    }

    std::size_t count() {
        refresh();
        std::size_t n = 0;
        for (const std::uint32_t ai : matched_)
            n += world_->archetypes()[ai]->count();
        return n;
    }

    /// The first matching entity, or NULL_ENTITY. For singletons.
    Entity first() {
        refresh();
        for (const std::uint32_t ai : matched_) {
            Archetype& a = *world_->archetypes()[ai];
            if (a.count() > 0) return a.entities()[0];
        }
        return NULL_ENTITY;
    }

  private:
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

} // namespace flix
