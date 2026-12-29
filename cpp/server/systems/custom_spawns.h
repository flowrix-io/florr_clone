#pragma once

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <vector>

#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/query.h"
#include "shared/game/realm.h"

namespace flix {

// Server limits for player-authored designs. An equipped petal is a slot on
// the ring, never a temporary spawn. Its shots and fields have their own cap.
inline constexpr double kCustomMobLifetimeMillis = 120000.0;
inline constexpr double kCustomApexLifetimeMillis = 300000.0;
inline constexpr double kCustomSummonLifetimeMillis = 60000.0;
inline constexpr double kCustomShotLifetimeSeconds = 10.0;
inline constexpr double kCustomFieldLifetimeSeconds = 10.0;
inline constexpr int kCustomRealmMobCeiling = 400;
inline constexpr int kCustomMaxShots = 1024;
inline constexpr int kCustomMaxFields = 256;
inline constexpr int kCustomShotsPerPlayer = 128;
inline constexpr int kCustomShotsPerMob = 32;
inline constexpr int kCustomFieldsPerOwner = 16;

// A server-only deadline in addition to the ordinary range/flight and field
// clocks. Fixed simulation steps can fall far behind real time during a stall.
struct CustomSpawn {
    enum class Kind { Shot, Field, Summon, Mob };
    Kind kind = Kind::Mob;
    Entity owner = NULL_ENTITY;
    double expiresAtMillis = 0.0;
};

} // namespace flix

FLIX_COMPONENT(flix::CustomSpawn);

namespace flix {

class CustomSpawnLimits {
  public:
    // Recount from the world so early hits, recalls and despawns release their
    // slots without a hook in every removal path. Expiry is never a kill.
    void beginTick(World& world, double nowMillis) {
        bind(world);
        nowMillis_ = nowMillis;
        total_ = {};
        owners_.clear();
        expired_.clear();
        live_->each([&](Entity e, CustomSpawn& spawn) {
            if (!(spawn.expiresAtMillis > nowMillis) ||
                (spawn.kind == CustomSpawn::Kind::Summon && !world.isAlive(spawn.owner))) {
                expired_.push_back(e);
            } else if (spawn.kind == CustomSpawn::Kind::Shot) {
                ++total_.shots;
                ++owners_[spawn.owner].shots;
            } else if (spawn.kind == CustomSpawn::Kind::Field) {
                ++total_.fields;
                ++owners_[spawn.owner].fields;
            }
        });
        for (Entity e : expired_) world.destroy(e);
    }

    // Check before paying mana or recalling a squad to make room for a new one.
    bool hasMobRoom(World& world, double nowMillis) {
        bind(world);
        if (countedAt_ != nowMillis) {
            countedAt_ = nowMillis;
            mobCount_ = 0;
            mobs_->each([&](Entity, MobTag&, Transform& at) {
                if (at.realm == kCustomRealm) ++mobCount_;
            });
        }
        return mobCount_ < kCustomRealmMobCeiling;
    }

    // Every path to a Custom mob, including a player's pets and nested
    // broods, reserves the body before it can spawn any children.
    bool reserveMob(World& world, double nowMillis) {
        if (!hasMobRoom(world, nowMillis)) return false;
        ++mobCount_;
        return true;
    }

    // Reserve before creating anything. Mob fire is deferred until the end of
    // the tick and must count even while it is still in the command buffer.
    int reserveShots(Entity owner, int requested, int perOwner) {
        int& used = owners_[owner].shots;
        const int count = std::max(0, std::min({requested, perOwner - used,
                                                kCustomMaxShots - total_.shots}));
        used += count;
        total_.shots += count;
        return count;
    }

    bool reserveField(Entity owner) {
        if (total_.fields >= kCustomMaxFields) return false;
        int& used = owners_[owner].fields;
        if (used >= kCustomFieldsPerOwner) return false;
        ++used;
        ++total_.fields;
        return true;
    }

    double nowMillis() const { return nowMillis_; }

  private:
    void bind(World& world) {
        if (world_ == &world) return;
        world_ = &world;
        countedAt_ = -1.0;
        live_.emplace(world);
        mobs_.emplace(world);
    }

    struct Counts {
        int shots = 0;
        int fields = 0;
    };
    World* world_ = nullptr;
    std::optional<Query<CustomSpawn>> live_;
    std::optional<Query<MobTag, Transform>> mobs_;
    double countedAt_ = -1;
    int mobCount_ = 0;
    std::vector<Entity> expired_;
    std::unordered_map<Entity, Counts> owners_;
    Counts total_;
    double nowMillis_ = 0.0;
};

} // namespace flix
