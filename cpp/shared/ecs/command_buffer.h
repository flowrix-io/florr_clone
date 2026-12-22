#pragma once

#include <functional>
#include <utility>
#include <vector>

#include "shared/ecs/world.h"

namespace flix {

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
    explicit CommandBuffer(World& world) : world_(&world) {}

    void destroy(Entity e) { destroys_.push_back(e); }

    /// Runs `fn(World&)` at flush time. The general escape hatch for "spawn
    /// this thing, but not from inside the loop that decided to".
    void defer(std::function<void(World&)> fn) { deferred_.push_back(std::move(fn)); }

    template <class T>
    void addComponent(Entity e, T value) {
        deferred_.push_back([e, v = std::move(value)](World& w) mutable {
            if (w.isAlive(e)) w.add<T>(e, std::move(v));
        });
    }

    template <class T>
    void removeComponent(Entity e) {
        deferred_.push_back([e](World& w) {
            if (w.isAlive(e)) w.remove<T>(e);
        });
    }

    bool empty() const { return destroys_.empty() && deferred_.empty(); }

    /// Whether `e` is queued to be destroyed at the next flush: still alive to
    /// every query, but already gone as far as anything about to be saved is
    /// concerned. A linear scan, for the odd entity rather than a whole pass.
    bool destroying(Entity e) const {
        for (const Entity queued : destroys_) {
            if (queued == e) return true;
        }
        return false;
    }

    /// Applies deferred work, then destroys. Destroys run last so a command
    /// that spawns a replacement for a dying entity is not itself undone.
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
