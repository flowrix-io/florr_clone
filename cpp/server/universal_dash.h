#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <algorithm>
#include <cmath>
#include <limits>

#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/components/universal.h"
#include "shared/ecs/predicates.h"
#include "shared/ecs/query.h"
#include "shared/ecs/world.h"
#include "shared/game/config.h"

namespace flix {
// Run after AI and before movement. A dash locks its heading for 650 ms;
// normal steering resumes afterwards. Only encounter roots get this attack.
// Run the universal dashes.
// Time O(entities + T), space O(entities + S) (including target checks).
inline void runUniversalDashes(World& world, const ContentRegistry& content,
                               double nowMillis, Rng& rng) {
    std::vector<Entity> roots;
    Query<UniversalBoss>{world}.collect(roots);
    for (Entity root : roots) {
        if (!isStanding(world, root) || !world.has<Motion>(root) ||
            !world.has<Transform>(root) || !world.has<MobType>(root)) continue;
        const auto type = world.get<MobType>(root);
        if (type.rarity != Rarity::Universal) continue;
        auto& dash = world.ensure<UniversalDash>(root);
        if (dash.nextAtMillis == 0) {
            dash.nextAtMillis = nowMillis + 8000 + rng.below(4001);
            continue;
        }
        if (nowMillis < dash.untilMillis) {
            world.get<Motion>(root).velocity = dash.velocity;
            continue;
        }
        if (nowMillis < dash.nextAtMillis) continue;
        const auto at = world.get<Transform>(root);
        double nearest = std::numeric_limits<double>::infinity();
        Vec2 direction{};
        Query<PlayerTag, Transform> players{world};
        // Process each player.
        // Callback time O(1), space O(1).
        players.each([&](Entity player, PlayerTag&, Transform& target) {
            if (target.realm != at.realm || !isStanding(world, player) ||
                world.has<Intangible>(player) || world.has<ProjectileTag>(player)) return;
            if (const auto* afflictions = world.tryGet<Afflictions>(player);
                afflictions && afflictions->burrowed) return;
            const Vec2 delta = target.position - at.position;
            const double d = delta.lengthSq();
            if (std::isfinite(d) && d > 1e-6 && d < nearest) {
                nearest = d;
                direction = delta * (1.0 / std::sqrt(d));
            }
        });
        if (!std::isfinite(nearest)) {
            dash.nextAtMillis = nowMillis + 1000;
            continue;
        }
        const auto stats = content.universalMobStats(type.configIndex);
        const double speed = std::max({stats.speed, stats.chaseSpeed, 300.0}) * 2.5;
        dash.velocity = direction * speed;
        dash.untilMillis = nowMillis + 650;
        dash.nextAtMillis = dash.untilMillis + 8000 + rng.below(4001);
        world.get<Motion>(root).velocity = dash.velocity;
    }
}
} // namespace flix
