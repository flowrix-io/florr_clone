// An operator starts an event; one authority spends its global cooldown.
// A gateway owns this row even when the chosen biome runs on another server.
// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <map>

#include "server/cluster/link.h"
#include "server/systems/loot.h"
#include "server/systems/spawning.h"
#include "server/text.h"
#include "server/universal_loot.h"
#include "shared/ecs/components/universal.h"
#include "shared/ecs/predicates.h"
#include "shared/game/config.h"

namespace flix {
namespace {
constexpr const char* kUniversalSpawnTable = "universalSpawn";
constexpr const char* kUniversalBypassTable = "universalBypassRequests";
constexpr double kUniversalSpawnCooldown = 72.0 * 60.0 * 60.0 * 1000.0;

// Get the remaining cooldown.
// Time O(log fields), space O(1).
double remainingCooldown(const Json& state, double now) {
    const double ready = state["readyAt"].asDouble();
    if (!std::isfinite(ready)) return kUniversalSpawnCooldown;
    return std::max(0.0, ready - now);
}

// Format the cooldown label.
// Time O(bytes), space O(bytes).
std::string cooldownLabel(double remaining) {
    const auto seconds =
        static_cast<long long>(std::ceil(std::min(remaining, kUniversalSpawnCooldown) / 1000.0));
    return std::to_string(seconds / 3600) + "h " + std::to_string((seconds / 60) % 60) + "m " +
           std::to_string(seconds % 60) + "s";
}

// IDs and display names use the same comparison: "hel_centipede" and
// "Hel Centipede" both select the same mob, without fuzzy name matching.
// Get the mob choice key.
// Time O(bytes), space O(bytes).
std::string mobChoiceKey(const std::string& text) {
    const std::string value = lowerCase(trimmed(text));
    std::string key;
    bool space = false;
    for (const char c : value) {
        if (c == '_' || std::isspace(static_cast<unsigned char>(c))) {
            space = true;
            continue;
        }
        if (space && !key.empty()) key += ' ';
        key += c;
        space = false;
    }
    return key;
}
} // namespace

// Get the admin universal.
// Time O(n^2 + T), space O(n + S) (amortized).
std::string GameServer::adminUniversal(Session& session, const std::string& arguments) {
    // Chat at a shard goes through the gateway, which deliberately does not
    // route this command back. Never make a second authority from a replica.
    if (shard_) return "Universal events are controlled by the gateway.";
    const auto words = splitWords(arguments);
    const std::string action = words.empty() ? "status" : lowerCase(words.front());
    const bool bypass = action == "bypass";
    const bool here = action == "here" || (bypass && words.size() > 1 && words[1] == "here");
    if ((action != "status" && action != "list" && action != "spawn" && action != "here" && !bypass) ||
        (action != "spawn" && action != "here" && !bypass && words.size() > 1)) {
        return "Usage: /admin universal status | list | spawn [mob|random] | here [mob|random] | bypass [here] [mob|random]";
    }
    std::string requested;
    for (std::size_t i = (bypass && here ? 2 : 1); i < words.size(); ++i) {
        if (!requested.empty()) requested += ' ';
        requested += words[i];
    }
    if (requested.size() >= 2 && ((requested.front() == '"' && requested.back() == '"') ||
                                  (requested.front() == '\'' && requested.back() == '\''))) {
        requested = requested.substr(1, requested.size() - 2);
    }
    const std::string requestedKey = mobChoiceKey(requested);
    const bool random = requestedKey.empty() || requestedKey == "random";
    const double now = static_cast<double>(database_.nowMillis());
    const double remaining = remainingCooldown(database_.storedTable(kUniversalSpawnTable), now);
    if (action == "status") {
        return remaining > 0.0
                   ? "Universal cooldown: " + cooldownLabel(remaining) + " remaining."
                   : "Universal event ready. Use /admin universal spawn [mob], or /admin universal list.";
    }

    Realm hereRealm = session.realm;
    Vec2 herePosition{};
    if (here) {
        if (gateway_) {
            if (!session.elsewhere.state.playing || session.elsewhere.state.dead ||
                session.elsewhere.slot <= 0 || session.elsewhere.leaving || session.elsewhere.entering)
                return "Join a biome and stay alive before spawning a Universal here.";
            hereRealm = session.elsewhere.state.realm;
        } else {
            const auto* at = world_.tryGet<Transform>(session.entity);
            if (!session.playing() || !at || !isStanding(world_, session.entity))
                return "Join a biome and stay alive before spawning a Universal here.";
            hereRealm = at->realm;
            herePosition = at->position;
        }
        if (!isWorldRealm(hereRealm))
            return "A Universal can only spawn here in a regular world biome.";
    }

    // Both random and chosen mobs use native maps with Ultra ground. A mob
    // in several biomes gets the same random chance as one in only one biome.
    std::map<std::uint16_t, std::vector<Realm>> choices;
    for (const auto& candidate : spawning_->universalCandidates(content())) {
        if (gateway_ ? gwSlotOfRealm(candidate.realm) <= 0 : !hosted_.hosts(candidate.realm)) continue;
        if (loot_->dropTables().universalPetals(candidate.mobIndex).empty()) continue;
        auto& realms = choices[candidate.mobIndex];
        if (std::find(realms.begin(), realms.end(), candidate.realm) == realms.end()) {
            realms.push_back(candidate.realm);
        }
    }
    if (action == "list") {
        if (choices.empty()) return "No reachable Ultra zone has an eligible Universal mob.";
        std::vector<std::string> names;
        for (const auto& entry : choices) {
            const auto& mob = content().mob(entry.first);
            names.push_back(mob.name + " (" + mob.id + ")");
        }
        std::sort(names.begin(), names.end());
        std::string list = "Universal mobs available in Ultra zones: ";
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (i != 0) list += ", ";
            list += names[i];
        }
        return list + ". Use /admin universal spawn <mob>.";
    }
    auto selected = choices.begin();
    if (!random) {
        std::uint16_t mob = content().mobIndex(lowerCase(requested));
        if (mob == kInvalidIndex) {
            for (std::size_t i = 0; i < content().mobCount(); ++i) {
                const auto index = static_cast<std::uint16_t>(i);
                const auto& config = content().mob(index);
                if (mobChoiceKey(config.id) != requestedKey &&
                    mobChoiceKey(config.name) != requestedKey)
                    continue;
                if (mob != kInvalidIndex) {
                    return "That mob name is ambiguous. Use an exact mob ID from /admin universal list.";
                }
                mob = index;
            }
        }
        if (mob == kInvalidIndex) {
            return "Unknown mob \"" + requested + "\". Use /admin universal list.";
        }
        selected = choices.find(mob);
        if (selected == choices.end()) {
            return "No reachable Ultra zone supports that Universal mob. Use /admin universal list.";
        }
    } else if (choices.empty()) {
        return "No reachable Ultra zone has an eligible Universal mob.";
    }
    if (!bypass && remaining > 0.0) {
        return "Universal cooldown: " + cooldownLabel(remaining) + " remaining.";
    }
    if (random) std::advance(selected, rng_.below(static_cast<std::uint32_t>(choices.size())));
    const std::uint16_t mob = selected->first;
    const Realm realm =
        here ? hereRealm
             : selected->second[rng_.below(static_cast<std::uint32_t>(selected->second.size()))];
    const int slot = gateway_ ? (here ? session.elsewhere.slot : gwSlotOfRealm(realm)) : 0;
    const std::string request =
        std::to_string(database_.nowMillis()) + "-" + std::to_string(rng_.next());

    Json state = Json::object();
    if (!bypass) state["readyAt"] = now + kUniversalSpawnCooldown;
    state["requestedAt"] = now;
    state["requestId"] = request;
    state["pending"] = true;
    state["here"] = here;
    state["mob"] = content().mob(mob).id;
    state["realm"] = static_cast<int>(realmIndex(realm));
    state["slot"] = slot;
    state["client"] = static_cast<double>(session.connection);
    state["requestedBy"] = session.userId;
    if (bypass) {
        // A bypass must neither overwrite an in-flight normal request nor
        // start, shorten, or clear its durable cooldown.
        database_.rawTable(kUniversalBypassTable)[request] = std::move(state);
    } else {
        database_.rawTable(kUniversalSpawnTable) = std::move(state);
    }
    database_.markDirty();
    // The request is durable BEFORE a server can put a mob in the world.
    // A lost acknowledgement leaves it spent; a confirmed placement failure
    // releases it. A restart must never make a second event free.
    database_.flushJournal();
    std::printf("[universal] %s requested %s in %s (%s)%s\n", session.userId.c_str(),
                content().mob(mob).id.c_str(), biomeOfRealm(realm).c_str(), request.c_str(),
                bypass ? " with cooldown bypass" : "");
    if (gateway_) {
        ByteWriter w;
        w.u8(static_cast<std::uint8_t>(cluster::ToServer::UniversalSpawn));
        w.str(request);
        w.u16(mob);
        w.u8(static_cast<std::uint8_t>(realm));
        w.boolean(here);
        if (here) {
            w.u32(session.connection);
            w.u32(session.elsewhere.lease);
        }
        gwSend(slot, w);
        return bypass ? "Universal bypass requested. The normal cooldown is unchanged."
                      : "Universal spawn requested. The global 72-hour cooldown is reserved.";
    }
    const Entity spawned =
        here ? spawning_->spawnUniversalMobHere(world_, *terrain_, content(), mob, herePosition, realm,
                                                clockMillis_, rng_)
             : spawning_->spawnUniversalMob(world_, *terrain_, content(), mob, realm, clockMillis_,
                                            rng_);
    if (spawned != NULL_ENTITY) {
        world_.ensure<UniversalDamageLedger>(spawned).initialMaxHealth =
            world_.get<Health>(spawned).max;
    }
    completeUniversalSpawn(request, spawned != NULL_ENTITY, 0);
    return {};
}

// Complete the universal spawn.
// Time O(n + T), space O(nodes + bytes + S).
void GameServer::completeUniversalSpawn(const std::string& request, bool placed, int slot) {
    if (shard_) return;
    // Copy before writing/sending: a database row reference never crosses a
    // send, and an old or duplicate result cannot release a later reservation.
    Json state = database_.storedTable(kUniversalSpawnTable);
    const bool bypass = state["requestId"].asString() != request;
    if (bypass) state = database_.storedTable(kUniversalBypassTable)[request];
    if (state["requestId"].asString() != request || !state["pending"].asBool() ||
        state["slot"].asInt() != slot)
        return;
    state["pending"] = false;
    state["placed"] = placed;
    if (!placed && !bypass) state["readyAt"] = 0;
    const auto client = static_cast<net::ConnectionId>(state["client"].asDouble());
    const Realm realm = realmFromByte(static_cast<std::uint8_t>(state["realm"].asInt()));
    const std::uint16_t mob = content().mobIndex(state["mob"].asString());
    std::string answer;
    if (placed && mob != kInvalidIndex) {
        const std::string message = content().mob(mob).id == "queen_ant"
            ? "The 2027 Queen Ant Has Spawned Somewhere!"
            : "A Universal " + content().mob(mob).name + " has spawned " +
            (state["here"].asBool() ? std::string("at an administrator’s location in ")
                                    : std::string("in an Ultra zone in ")) +
            biomeLabel(biomeOfRealm(realm)) + "!";
        addNotification("universal_spawn", message, content().mob(mob).id);
        answer = message + (bypass ? " Cooldown bypassed; the normal Universal cooldown is unchanged."
                                   : " The next Universal event is available in 72 hours.");
    } else {
        answer =
            bypass
                ? "The requested Universal could not be placed. The normal Universal cooldown is unchanged; try again."
                : "The requested Universal could not be placed. The Universal cooldown was not spent; try again.";
    }
    if (bypass) {
        // A duplicate result finds no pending row and cannot announce twice.
        database_.rawTable(kUniversalBypassTable).erase(request);
    } else {
        database_.rawTable(kUniversalSpawnTable) = std::move(state);
    }
    database_.markDirty();
    if (net::Connection* connection = listener_.find(client)) {
        sendSystem(*connection, escapedMarkup(answer));
    }
}

// Update the universal spawn result on the gateway.
// Time O(T), space O(S) (including completeUniversalSpawn()).
void GameServer::gwUniversalSpawnResult(int slot, ByteReader& reader) {
    const std::string request = reader.str();
    const bool placed = reader.boolean();
    if (reader.ok()) completeUniversalSpawn(request, placed, slot);
}

// Handle a Universal spawn on the shard.
// Time O(bytes + T), space O(bytes + S) (expected).
void GameServer::shUniversalSpawn(ByteReader& reader) {
    const std::string request = reader.str();
    const std::uint16_t mob = reader.u16();
    const Realm realm = realmFromByte(reader.u8());
    const bool here = reader.boolean();
    const auto client = here ? reader.u32() : 0;
    const auto lease = here ? reader.u32() : 0;
    if (!reader.ok() || request.empty() || !shard_) return;
    auto result = universalSpawnResults_.find(request);
    if (result == universalSpawnResults_.end()) {
        Entity spawned = NULL_ENTITY;
        if (hosted_.hosts(realm)) {
            if (here) {
                // Resolve the flower on its authoritative shard. Never accept
                // coordinates from a client or a stale/transferred lease.
                const Session* actor = sessionFor(client);
                const Transform* at = actor ? world_.tryGet<Transform>(actor->entity) : nullptr;
                if (actor && actor->lease == lease && actor->playing() && at && at->realm == realm &&
                    isStanding(world_, actor->entity)) {
                    const Vec2 position = at->position;
                    spawned = spawning_->spawnUniversalMobHere(world_, *terrain_, content(), mob,
                                                               position, realm, clockMillis_, rng_);
                }
            } else {
                spawned = spawning_->spawnUniversalMob(world_, *terrain_, content(), mob, realm,
                                                       clockMillis_, rng_);
            }
        }
        result = universalSpawnResults_.emplace(request, spawned != NULL_ENTITY).first;
        if (spawned != NULL_ENTITY) {
            world_.ensure<UniversalDamageLedger>(spawned).initialMaxHealth =
                world_.get<Health>(spawned).max;
        }
    }
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(cluster::ToGateway::UniversalSpawnResult));
    w.str(request);
    w.boolean(result->second);
    shSend(w);
}
} // namespace flix
