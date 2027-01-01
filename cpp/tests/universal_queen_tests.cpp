#include "test.h"
#include "test_data.h"
#include "server_harness.h"
#include "server/systems/spawning.h"

using namespace flix;

TEST(universal_queen_has_no_soldier_spawner_and_keeps_the_half_health_petal_ring) {
    testsupport::Harness h("universal-queen-ring", {}, testsupport::dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    World& w = h.server.world();
    Terrain terrain; SpawnSystem spawns; Rng rng{42};
    Entity queen = spawns.spawnUniversalMobHere(w, terrain, content(),
        content().mobIndex("queen_ant"), {20000,20000}, Realm::Overworld, 1000, rng);
    CHECK(queen != NULL_ENTITY); if (queen == NULL_ENTITY) return;
    CHECK(!w.has<Spawner>(queen));
    w.createWith(PlayerTag{}, Transform{{27000,20000},0}, Health{100,100});
    w.get<Health>(queen).current *= .5;
    testsupport::GameServerPeer::universalPhases(h.server, 1000);
    CHECK(w.has<MobPetalRing>(queen));
    const auto seats = w.get<MobPetalRing>(queen).seats;
    CHECK(!seats.empty());
    for (double now : {11000.0, 31000.0, 61000.0}) {
        testsupport::GameServerPeer::universalPhases(h.server, now);
        CHECK(w.get<MobPetalRing>(queen).seats == seats);
        for (Entity petal : seats) CHECK(w.isAlive(petal));
        Query<MobType>{w}.each([&](Entity, const MobType& type) {
            CHECK(type.configIndex != content().mobIndex("soldier_ant"));
        });
    }
}

TEST(universal_queen_spawn_notification_uses_2027_name_for_normal_and_here_spawns) {
    testsupport::Harness h("universal-queen-notice", {}, testsupport::dataDir(), 0);
    CHECK(h.ready); if (!h.ready) return;
    for (bool here : {false, true}) {
        Json request = Json::object();
        request["requestId"] = here ? "queen-here" : "queen-normal";
        request["pending"] = true;
        request["here"] = here;
        request["mob"] = "queen_ant";
        request["realm"] = static_cast<int>(realmIndex(Realm::Overworld));
        request["slot"] = 0;
        request["client"] = 0;
        testsupport::GameServerPeer::seedUniversalSpawnRequest(h.server, request, here);
        testsupport::GameServerPeer::completeUniversalSpawn(h.server, request["requestId"].asString(), true, 0);
        const auto& feed = h.server.database().storedTable("notifications");
        CHECK(!feed.items().empty());
        if (!feed.items().empty()) {
            const auto& notice = feed.items().back();
            CHECK_EQ(notice["message"].asString(), "The 2027 Queen Ant Has Spawned Somewhere!");
            CHECK_EQ(notice["type"].asString(), "universal_spawn");
            CHECK_EQ(notice["subject"].asString(), "queen_ant");
        }
    }
}
