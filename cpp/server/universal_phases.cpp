// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "server/game_server.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/components/universal.h"
#include "shared/ecs/predicates.h"

#include <algorithm>
#include <cmath>
#include "server/systems/spawning.h"
#include "server/systems/combat.h"
#include "server/universal_petals.h"

namespace flix {

// The encounter no longer has stat phases, a domain wave, or lasers. The only
// health-triggered change is a single, persistent ring at half health.
// Process the universal petal rings.
// Time O(entities + bosses * (petals + players)), space O(bosses + players + petals).
void GameServer::serviceUniversalPetalRings(double nowMillis) {
    std::vector<Entity> roots;
    Query<UniversalBoss> bosses{world_};
    bosses.collect(roots);
    for (Entity root : roots) {
        const auto* boss = world_.tryGet<UniversalBoss>(root);
        const auto* health = world_.tryGet<Health>(root);
        const auto* body = world_.tryGet<Body>(root);
        const auto* type = world_.tryGet<MobType>(root);
        if (!boss || boss->petalRingActivated || !health || !body || !type ||
            type->rarity != Rarity::Universal || !isStanding(world_, root) || health->fraction() > .5)
            continue;
        const auto pool = universalPetalPool(content());
        if (pool.empty()) continue;
        const double radius = body->radius;
        const double visualScale = content().mob(type->configIndex).visualScale;
        MobPetalRing ring;
        ring.orbiting = true;
        ring.seats.assign(kUniversalPetalRingCount, NULL_ENTITY);
        ring.reloadAtMillis.assign(kUniversalPetalRingCount, 0);
        // A normal-sized petal disappears next to a five-times-Apex hull.
        // Enlarge its visible/collision footprint together, preserving combat stats.
        ring.seedRadius = std::clamp(radius * .04, 48.0, 180.0) * kUniversalRingSizeScale;
        double largest = ring.seedRadius;
        for (std::size_t i = 0; i < kUniversalPetalRingCount; ++i) {
            const auto petal = pool[rng_.below(static_cast<std::uint32_t>(pool.size()))];
            ring.encounterPetals.push_back(petal);
            largest = std::max(largest, content().petalStats(petal, Rarity::Universal).radius *
                                            kUniversalRingSizeScale);
        }
        ring.orbit = radius * std::max(1.0, visualScale) + largest * 2.0;
        // Keep room between petals even around the smallest species.
        ring.orbit = std::max(ring.orbit, largest * 1.1 / std::sin(kPi / kUniversalPetalRingCount));
        ring.phase = std::fmod(nowMillis * .001 * kUniversalRingOrbitSpeed, kTau);
        // Replace an authored ammunition/combat ring without leaving old seeds.
        std::vector<Entity> oldSeeds;
        if (const auto* old = world_.tryGet<MobPetalRing>(root)) oldSeeds = old->seats;
        for (Entity seed : oldSeeds)
            if (world_.isAlive(seed)) world_.destroy(seed);
        world_.add<MobPetalRing>(root, ring);
        world_.get<UniversalBoss>(root).petalRingActivated = true;
        const auto spec = universalPetalRingSpec(ring.encounterPetals);
        spawnMobRingSeeds(
            // Allocate a network ID for the new entity.
            // Callback time O(1), space O(1).
            world_, content(), root, spec, 0, 0, Rarity::Universal, [this]() { return netIds_.next(); },
            nowMillis);

        // Only an enemy's ring launches nearby flowers outwards.
        if (onPlayerTeam(world_, root)) continue;
        // Use normal knockback movement (including walls and Rubber), with no
        // damage, announcement, overlay, or screen effect.
        const auto* at = world_.tryGet<Transform>(root);
        if (!at) continue;
        const Transform origin = *at;
        const double reach = ring.orbit + largest + 1200.0;
        std::vector<Entity> players;
        Query<PlayerTag, Transform>{world_}.collect(players);
        for (Entity player : players) {
            const auto* target = world_.tryGet<Transform>(player);
            if (!target || target->realm != origin.realm || !isStanding(world_, player) ||
                world_.has<Intangible>(player) || world_.has<ProjectileTag>(player))
                continue;
            if (const auto* afflictions = world_.tryGet<Afflictions>(player);
                afflictions && (afflictions->burrowed || afflictions->modInvisible))
                continue;
            Vec2 offset = target->position - origin.position;
            if (!std::isfinite(offset.lengthSq()) || offset.lengthSq() > reach * reach) continue;
            if (offset.lengthSq() < 1e-12) offset = Vec2::fromAngle(target->angle, 1.0);
            const double strength = 1200.0 * bodyMass(world_.tryGet<Body>(player));
            combat_->applyKnockback(world_, player, offset, strength);
        }
    }
}
} // namespace flix
