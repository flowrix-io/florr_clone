#include "server/game_server.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>
#include <unordered_map>
#include <utility>

#include "server/systems/combat.h"
#include "server/systems/spawning.h"
#include "server/universal_helpers.h"
#include "shared/game/config.h"
#include "shared/game/universal_phase.h"
#include "shared/game/universal_laser.h"

namespace flix {
namespace {

void scaleUniversalBody(World& world, Entity entity, std::uint8_t phase) {
    auto* event = world.tryGet<UniversalEvent>(entity);
    auto* type = world.tryGet<MobType>(entity);
    if (event == nullptr || type == nullptr || type->rarity != Rarity::Universal) return;
    if (event->appliedPhase == phase) return;
    const Entity root = event->root;
    const auto before = universalPhaseStats(event->appliedPhase);
    const auto after = universalPhaseStats(phase);
    const double size = after.sizeScale / before.sizeScale;
    const double damage = after.bodyDamageScale / before.bodyDamageScale;
    event->appliedPhase = phase;
    if (Body* body = world.tryGet<Body>(entity)) {
        body->radius *= size;
        body->mass *= size * size;
    }
    type->sizeJitter *= size;
    if (ContactDamage* contact = world.tryGet<ContactDamage>(entity)) contact->amount *= damage;
    if (BodySegment* segment = world.tryGet<BodySegment>(entity)) segment->spacing *= size;
    std::vector<Entity> seats;
    if (MobPetalRing* ring = world.tryGet<MobPetalRing>(entity)) {
        ring->orbit *= size;
        ring->seedRadius *= size;
        seats = ring->seats;
    }
    // Copy the seat list before adding attack markers: component additions
    // can relocate rows, including the owning mob's on a later refactor.
    for (const Entity seed : seats) {
        if (!world.isAlive(seed) || world.has<Dead>(seed)) continue;
        if (Body* body = world.tryGet<Body>(seed)) {
            body->radius *= size;
            body->mass *= size * size;
        }
        if (ContactDamage* contact = world.tryGet<ContactDamage>(seed)) contact->amount *= damage;
        world.ensure<UniversalAttack>(seed) = UniversalAttack{root, phase};
    }
}

} // namespace

void GameServer::expireUniversalBosses(double nowMillis) {
    std::vector<Entity> roots;
    Query<UniversalBoss> bosses{world_};
    bosses.collect(roots);
    for (const Entity root : roots) {
        const auto* boss = world_.tryGet<UniversalBoss>(root);
        const auto* health = world_.tryGet<Health>(root);
        if (boss == nullptr || health == nullptr || world_.has<Dead>(root) || boss->phase >= 4 ||
            universalPhaseForHealth(health->fraction()) >= 4 ||
            nowMillis - boss->spawnedAtMillis < kUniversalBossTimeoutMillis)
            continue;
        if (const Transform* at = world_.tryGet<Transform>(root)) {
            const auto* net = world_.tryGet<NetId>(root);
            events_.universalPhase(net != nullptr ? net->value : 0, at->position, at->realm, 0, 0);
        }

        // This is a despawn, not a kill. A Dead root would pay its reward pool.
        // Include innate offspring and all their rings, webs and projectiles.
        std::unordered_set<Entity> members;
        Query<UniversalEvent> encounters{world_};
        encounters.each([&](Entity entity, UniversalEvent& event) {
            if (event.root == root) members.insert(entity);
        });
        std::vector<Entity> extra;
        Query<Projectile> shots{world_};
        shots.each([&](Entity entity, Projectile& shot) {
            if (members.count(shot.owner) != 0) extra.push_back(entity);
        });
        Query<GroundEffect> effects{world_};
        effects.each([&](Entity entity, GroundEffect& effect) {
            if (members.count(effect.owner) != 0) extra.push_back(entity);
        });
        Query<MobRingPetal> seeds{world_};
        seeds.each([&](Entity entity, MobRingPetal& seed) {
            if (members.count(seed.mob) != 0) extra.push_back(entity);
        });
        for (const Entity entity : extra)
            world_.destroy(entity);
        for (const Entity entity : members)
            world_.destroy(entity);
    }
}

void GameServer::serviceUniversalBossPhases(double nowMillis) {
    std::vector<Entity> roots;
    Query<UniversalBoss> bosses{world_};
    bosses.collect(roots);
    for (const Entity root : roots) {
        auto* boss = world_.tryGet<UniversalBoss>(root);
        const auto* health = world_.tryGet<Health>(root);
        if (boss == nullptr || health == nullptr || world_.has<Dead>(root) || !(health->current > 0.0))
            continue;
        const std::uint8_t target = std::max(boss->phase, universalPhaseForHealth(health->fraction()));
        const bool initial = !boss->announced;
        const std::uint8_t first = initial ? boss->phase : static_cast<std::uint8_t>(boss->phase + 1);
        boss->announced = true;
        // Visit every crossed boundary once, even when one hit skips a phase.
        for (std::uint8_t phase = first; phase <= target; ++phase) {
            boss = world_.tryGet<UniversalBoss>(root);
            if (boss == nullptr) break;
            if (phase != boss->phase) boss->phaseStartedAtMillis = nowMillis;
            boss->phase = phase;
            std::vector<Entity> bodies;
            Query<UniversalEvent> encounter{world_};
            encounter.each([&](Entity entity, UniversalEvent& event) {
                if (event.root == root) bodies.push_back(entity);
            });
            for (const Entity entity : bodies)
                scaleUniversalBody(world_, entity, phase);
            const Transform* at = world_.tryGet<Transform>(root);
            const Body* body = world_.tryGet<Body>(root);
            if (at == nullptr || body == nullptr) continue;
            const double radius = phase == 3 ? 2.0 * body->radius : 0.0;
            if (phase == 3) {
                // Retire the boss's old shots; reflected player-owned shots and
                // the Apex guardians' independent ammunition stay in flight.
                std::vector<Entity> oldShots;
                Query<Projectile, UniversalAttack> shots{world_};
                shots.each([&](Entity shot, Projectile&, UniversalAttack& attack) {
                    if (attack.root == root &&
                        CombatSystem::creditedPlayer(world_, shot) == NULL_ENTITY)
                        oldShots.push_back(shot);
                });
                for (Entity shot : oldShots)
                    commands_.destroy(shot);
                boss = world_.tryGet<UniversalBoss>(root);
                boss->domainWavePending = true;
                boss->domainWavePosition = at->position;
                boss->domainWaveRadius = radius;
            }
            const auto* net = world_.tryGet<NetId>(root);
            events_.universalPhase(net != nullptr ? net->value : 0, at->position, at->realm, phase,
                                   radius);
        }
        boss = world_.tryGet<UniversalBoss>(root);
        if (boss == nullptr) continue;
        const std::uint8_t phase = boss->phase;
        if (phase < 3) continue;

        const auto stillLiving = [&](Entity helper) {
            return isStanding(world_, helper) && !commands_.destroying(helper);
        };
        if (nowMillis < boss->helperRetryAtMillis) continue;
        const auto* at = world_.tryGet<Transform>(root);
        const auto* body = world_.tryGet<Body>(root);
        const auto* type = world_.tryGet<MobType>(root);
        if (at == nullptr || body == nullptr || type == nullptr) continue;
        const auto& config = content().mob(type->configIndex);
        const double helperRadius = content().mobStats(type->configIndex, Rarity::Apex).radius *
                                    config.maxRandomSize() * config.fixtureSizeScale(Rarity::Apex);
        const UniversalHelperRing ring = universalHelperRing(body->radius, helperRadius);
        if (ring.count == 0) continue;
        auto slots = boss->helpers;
        slots.resize(std::max(slots.size(), ring.count), NULL_ENTITY);
        std::vector<std::size_t> missing;
        for (std::size_t i = 0; i < slots.size(); ++i)
            if (!stillLiving(slots[i])) missing.push_back(i);
        if (missing.empty()) continue;
        const auto previousCohort = boss->helperCohort;
        const Vec2 centre = at->position;
        const double angle = boss->helperOrbitAngle;
        boss->helperRetryAtMillis = nowMillis + kUniversalHelperRetryMillis;
        // Do not deliberately create a partial ring. Body chains and initial
        // escorts can consume additional slots, checked by the spawn path.
        if (static_cast<double>(spawning_->census().mobs) + missing.size() > spawning_->mobCap)
            continue;
        std::unordered_set<Entity> existing;
        Query<UniversalEvent> encounters{world_};
        encounters.each([&](Entity entity, UniversalEvent& event) {
            if (event.root == root) existing.insert(entity);
        });
        std::vector<Entity> helpers;
        helpers.reserve(missing.size());
        for (std::size_t slot : missing) {
            const Vec2 position =
                centre + Vec2::fromAngle(angle + slot * kTau / slots.size(), ring.radius);
            const Entity helper = spawning_->spawnUniversalHelper(world_, *terrain_, content(), root,
                                                                  position, nowMillis, rng_);
            if (helper == NULL_ENTITY) break;
            helpers.push_back(helper);
        }
        std::vector<Entity> cohort = helpers;
        std::vector<int> segmentCounts(helpers.size(), 0);
        std::unordered_map<Entity, std::size_t> helperIndex;
        for (std::size_t i = 0; i < helpers.size(); ++i)
            helperIndex.emplace(helpers[i], i);
        Query<BodySegment, MobType, UniversalEvent> segments{world_};
        segments.each(
            [&](Entity entity, BodySegment& segment, MobType& segmentType, UniversalEvent& event) {
                if (segment.head || event.root != root || segmentType.rarity != Rarity::Apex) return;
                const auto owner = helperIndex.find(segment.chainHead);
                if (owner == helperIndex.end()) return;
                cohort.push_back(entity);
                ++segmentCounts[owner->second];
            });
        // A chain spawn can return its head after the cap cut off its tail,
        // including inside the final helper when every head did fit.
        const bool completeChains =
            std::all_of(segmentCounts.begin(), segmentCounts.end(),
                        [&](int count) { return count == config.segmentCount; });
        if (helpers.size() != missing.size() || !completeChains) {
            // A nest/chain exhausted capacity mid-cohort. Retire only what
            // this attempt created, without deaths, rewards or death spawns.
            std::unordered_set<Entity> created;
            encounters.each([&](Entity entity, UniversalEvent& event) {
                if (event.root == root && existing.count(entity) == 0) created.insert(entity);
            });
            std::vector<Entity> seeds;
            Query<MobRingPetal> ringSeats{world_};
            ringSeats.each([&](Entity entity, MobRingPetal& seat) {
                if (created.count(seat.mob) != 0) seeds.push_back(entity);
            });
            for (const Entity seed : seeds)
                world_.destroy(seed);
            for (const Entity entity : created)
                world_.destroy(entity);
            continue;
        }
        // Retire old chain segments belonging to replaced heads, without a
        // death/reward event. Surviving guardians retain their identity/health.
        std::unordered_set<Entity> retired;
        for (std::size_t slot : missing) {
            const Entity old = slots[slot];
            if (old == NULL_ENTITY) continue;
            for (Entity part : previousCohort) {
                const auto* segment = world_.tryGet<BodySegment>(part);
                if (segment && segment->chainHead == old && part != old) retired.insert(part);
            }
        }
        std::vector<Entity> retiredSeeds;
        Query<MobRingPetal> oldSeats{world_};
        oldSeats.each([&](Entity seed, MobRingPetal& seat) {
            if (retired.count(seat.mob)) retiredSeeds.push_back(seed);
        });
        for (Entity seed : retiredSeeds)
            world_.destroy(seed);
        for (Entity part : retired)
            world_.destroy(part);
        for (Entity part : previousCohort)
            if (stillLiving(part)) cohort.push_back(part);
        for (std::size_t i = 0; i < missing.size(); ++i)
            slots[missing[i]] = helpers[i];
        // Every spawn can relocate the root's component storage.
        if (auto* current = world_.tryGet<UniversalBoss>(root)) {
            current->helpers = std::move(slots);
            current->helperCohort = std::move(cohort);
            current->helperRetryAtMillis = 0;
        }
    }
    positionUniversalHelpers(nowMillis);
}

void GameServer::positionUniversalHelpers(double nowMillis) {
    Query<UniversalBoss, Transform, Body> bosses{world_};
    bosses.each([&](Entity root, UniversalBoss& boss, Transform& at, Body& body) {
        if (boss.phase < 3 || !isStanding(world_, root) || boss.helpers.empty()) return;
        double largest = 0;
        for (Entity helper : boss.helpers)
            if (const Body* b = world_.tryGet<Body>(helper)) largest = std::max(largest, b->radius);
        if (!(largest > 0)) return;
        const double radius = universalHelperRing(body.radius, largest).radius;
        if (boss.helperOrbitAtMillis > 0)
            boss.helperOrbitAngle =
                std::fmod(boss.helperOrbitAngle + std::max(0.0, nowMillis - boss.helperOrbitAtMillis) *
                                                      .001 * universalOrbitRate(boss.phase),
                          kTau);
        boss.helperOrbitAtMillis = nowMillis;
        const double turn = boss.helperOrbitAngle;
        for (std::size_t i = 0; i < boss.helpers.size(); ++i) {
            const Entity helper = boss.helpers[i];
            if (!isStanding(world_, helper)) continue;
            auto* t = world_.tryGet<Transform>(helper);
            if (!t) continue;
            const double angle = turn + kTau * i / boss.helpers.size();
            const Vec2 destination = at.position + Vec2::fromAngle(angle, radius);
            const Vec2 delta = destination - t->position;
            t->position = destination;
            t->angle = angle + kPi * .5;
            if (auto* motion = world_.tryGet<Motion>(helper)) motion->velocity = {};
            for (Entity part : boss.helperCohort) {
                const auto* segment = world_.tryGet<BodySegment>(part);
                if (!segment || segment->head || segment->chainHead != helper) continue;
                if (auto* segmentAt = world_.tryGet<Transform>(part)) segmentAt->position += delta;
                if (auto* motion = world_.tryGet<Motion>(part)) motion->velocity = {};
            }
        }
    });
}

void GameServer::applyUniversalBossWaves(double nowMillis) {
    std::vector<Entity> roots;
    Query<UniversalBoss> bosses{world_};
    bosses.collect(roots);
    for (const Entity root : roots) {
        auto* boss = world_.tryGet<UniversalBoss>(root);
        const auto* at = world_.tryGet<Transform>(root);
        if (boss == nullptr || !boss->domainWavePending || at == nullptr || world_.has<Dead>(root))
            continue;
        const Vec2 position = boss->domainWavePosition;
        const double radius = boss->domainWaveRadius;
        const Realm realm = at->realm;
        boss->domainWavePending = false;
        combat_->universalDomainWave(world_, root, position, realm, radius, nowMillis);
    }
}

void GameServer::applyUniversalBossLasers(double nowMillis) {
    std::vector<Entity> roots;
    Query<UniversalBoss> bosses{world_};
    bosses.collect(roots);
    for (Entity root : roots) {
        auto* boss = world_.tryGet<UniversalBoss>(root);
        const auto* type = world_.tryGet<MobType>(root);
        if (!boss || !type || !isStanding(world_, root)) continue;
        const auto& config = content().mob(type->configIndex);
        if (!universalUsesLasers(config, boss->phase)) continue;
        const double from = std::max(boss->laserCheckedAtMillis, boss->phaseStartedAtMillis);
        boss->laserCheckedAtMillis = nowMillis;
        combat_->universalLasers(world_, root, config.visualScale, from, nowMillis);
    }
}

} // namespace flix
