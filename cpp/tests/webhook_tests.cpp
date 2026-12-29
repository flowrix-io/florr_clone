#include "test.h"
#include "server_harness.h"
#include "server/systems/spawning.h"

using namespace flix;
using namespace flix::testsupport;

TEST(webhooks_publish_only_accepted_global_chat_and_completed_craft_pools) {
    std::vector<Json> chat, crafts;
    Harness h("webhook-player", [](const std::string& path) {
        seedUser(path, "smith", "password7");
        seedUser(path, "friend", "password7");
        seedStack(path, "smith", "petal_rose", Rarity::Common, 40);
    }, dataDir(), 0, [&](ServerConfig& config) {
        config.webhookMask = [] { return 3; };
        config.publishWebhook = [&](const std::string& type, const std::string& json) {
            CHECK(type == "chat.message" || type == "craft.result");
            (type == "chat.message" ? chat : crafts).push_back(Json::parseOrNull(json));
        };
    });
    if (!h.ready) { CHECK(false); return; }
    NetClient smith, other;
    CHECK(loginAs(h, smith, "smith", "password7"));
    CHECK(say(h, smith, "hello everyone"));
    CHECK(loginAs(h, other, "friend", "password7"));
    CHECK(sawText(other, "hello everyone")); // History isn't a second event.
    smith.joinGame(1920, 1080, {}, "Smith");
    CHECK(h.stepUntil({&smith, &other}, [&] { return smith.status() == NetClient::Status::Playing; }));
    h.step(60, {&smith, &other});
    smith.sendChat("/w friend private words");
    CHECK(h.stepUntil({&smith, &other}, [&] { return sawText(other, "private words"); }));
    h.step(60, {&smith, &other});
    CHECK(say(h, smith, "/l only here"));
    CHECK(sawText(smith, "only here"));
    smith.sendChat("/help");
    smith.sendChat("hello everyone"); // Repeated within the moderation window.
    h.step(10, {&smith, &other});
    CHECK_EQ(chat.size(), std::size_t(1));
    if (!chat.empty()) {
        CHECK_EQ(chat[0]["text"].asString(), "hello everyone");
        CHECK_EQ(chat[0]["author"].asString(), "smith");
        CHECK_EQ(chat[0]["channel"].asString(), "global");
        CHECK_EQ(chat[0].size(), std::size_t(3));
    }

    const auto rose = content().petalIndex("rose");
    smith.requestCraft(rose, Rarity::Common, 40);
    CHECK(h.stepUntil({&smith}, [&] { return smith.craftOutcome().pending; }));
    const CraftOutcome result = smith.craftOutcome();
    smith.craftOutcome().pending = false;
    smith.requestCraft(rose, Rarity::Common, 40); // Insufficient inventory.
    CHECK(h.stepUntil({&smith}, [&] { return smith.craftOutcome().pending; }));
    CHECK_EQ(crafts.size(), std::size_t(1));
    if (crafts.empty()) return;
    const Json& data = crafts.front();
    CHECK_EQ(data["player"].asString(), "smith");
    CHECK_EQ(data["method"].asString(), "table");
    CHECK_EQ(data["success"].asBool(), result.success);
    CHECK_EQ(data["returned"].asInt(), result.petalsReturned);
    const auto& inputs = data["inputs"].items();
    const auto& outputs = data["outputs"].items();
    CHECK_EQ(inputs.size(), std::size_t(1));
    if (!inputs.empty()) {
        CHECK_EQ(inputs.front()["petal"].asString(), "rose");
        CHECK_EQ(inputs.front()["count"].asInt(), 40);
    }
    CHECK_EQ(outputs.size(), std::size_t(result.success));
    if (!outputs.empty()) {
        CHECK_EQ(outputs.front()["rarity"].asString(), "uncommon");
        CHECK_EQ(outputs.front()["count"].asInt(), result.crafted);
    }
}

TEST(webhooks_report_one_spawn_per_mob_and_skip_hidden_or_private_spawns) {
    std::uint16_t mask = 0;
    std::vector<Json> events;
    Harness h("webhook-mob", {}, dataDir(), 0, [&](ServerConfig& config) {
        config.webhookMask = [&] { return mask; };
        config.publishWebhook = [&](const std::string& type, const std::string& json) {
            CHECK_EQ(type, "mob.spawn");
            events.push_back(Json::parseOrNull(json));
        };
    });
    if (!h.ready) { CHECK(false); return; }
    auto& spawner = GameServerPeer::spawning(h.server);
    Rng rng;
    const auto spawn = [&](const char* id, Realm realm, bool invisible = false) {
        MobSpawnOptions options;
        options.invisible = invisible;
        return spawner.spawnMob(h.server.world(), h.server.terrain(), content(), content().mobIndex(id),
                                Rarity::Rare, {500, 500}, realm, 0, rng, false, {}, options);
    };
    CHECK(spawn("bee", Realm::Overworld) != NULL_ENTITY);
    mask = 4 << rarityIndex(Rarity::Rare);
    CHECK(spawn("bee", kFirstTrialRealm) != NULL_ENTITY);
    CHECK(spawn("bee", kAdminArenaRealm) != NULL_ENTITY);
    CHECK(spawn("bee", Realm::Overworld, true) != NULL_ENTITY);
    CHECK(spawn("missing-mob", Realm::Overworld) == NULL_ENTITY);
    CHECK(events.empty());
    CHECK(spawn("centipede", Realm::Overworld) != NULL_ENTITY);
    CHECK_EQ(events.size(), std::size_t(1));
    if (events.empty()) return;
    CHECK_EQ(events[0]["mob"].asString(), "centipede");
    CHECK_EQ(events[0]["rarity"].asString(), "rare");
    CHECK_EQ(events[0]["biome"].asString(), "garden");
    CHECK_EQ(events[0].size(), std::size_t(3));
}
