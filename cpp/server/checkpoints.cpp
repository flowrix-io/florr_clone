// The Infinite's checkpoints: placing one where the flower stands, teleporting
// back to one, and forgetting one. The rules are in shared/game/checkpoints.h;
// every one of them is checked here, whatever the client's dropdown showed.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <cmath>

#include "server/game_server_internal.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/game/checkpoints.h"
#include "shared/game/generated_map.h"

namespace flix {

namespace {

/// "29s", rounded up so the dropdown never says 0s while it still refuses.
/// Format the seconds text.
/// Time O(bytes), space O(bytes).
std::string secondsText(double millis) {
    return std::to_string(static_cast<long long>(std::ceil(millis / 1000.0))) + "s";
}

} // namespace

// Get the checkpoint map.
// Time O(1), space O(1).
const MapData* GameServer::checkpointMap(const Session& session, Vec2* position) const {
    if (!session.playing() || !world_.isAlive(session.entity) || world_.has<Dead>(session.entity))
        return nullptr;
    const Transform* body = world_.tryGet<Transform>(session.entity);
    if (body == nullptr) return nullptr;
    const MapData* map = worldMaps_.forRealm(body->realm);
    if (map == nullptr || map->endless() == nullptr) return nullptr;
    if (position != nullptr) *position = body->position;
    return map;
}

// Get the checkpoint slots.
// Time O(items * bytes), space O(items) (amortized).
std::vector<std::size_t> GameServer::checkpointSlots(const Session& session,
                                                     const std::string& map) const {
    std::vector<std::size_t> slots;
    const PlayerRecord* record = database_.findProgress(session.userId);
    if (record == nullptr) return slots;
    for (std::size_t i = 0; i < record->checkpoints.size(); ++i)
        if (record->checkpoints[i].map == map) slots.push_back(i);
    return slots;
}

// Send the checkpoints.
// Time O(slots * bytes + T), space O(bytes + S).
void GameServer::sendCheckpoints(Session& session, net::Connection& connection, bool ok,
                                 const std::string& reason) {
    const MapData* map = checkpointMap(session);
    const PlayerRecord* record = database_.findProgress(session.userId);
    const double wait = waitLeft(checkpointReadyAt_, session.userId, clockMillis_);

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Checkpoints));
    w.boolean(ok);
    w.str(reason);
    w.u32(static_cast<std::uint32_t>(std::clamp(std::ceil(wait), 0.0, 4.0e9)));
    std::vector<std::size_t> slots;
    if (map != nullptr && record != nullptr) slots = checkpointSlots(session, map->id());
    w.u8(static_cast<std::uint8_t>(slots.size()));
    for (const std::size_t slot : slots) {
        const SavedCheckpoint& checkpoint = record->checkpoints[slot];
        w.f64(checkpoint.x);
        w.f64(checkpoint.y);
        w.u64(checkpoint.section);
        w.str(checkpoint.name);
        w.u16(static_cast<std::uint16_t>(std::clamp(checkpoint.difficulty, 0, 65535)));
    }
    connection.send(w);
}

// Process the checkpoint request.
// Time O(n + T), space O(bytes + S) (expected, amortized).
void GameServer::handleCheckpoint(Session& session, net::Connection& connection, ByteReader& reader) {
    const auto op = static_cast<CheckpointOp>(reader.u8());
    const std::uint8_t slot = reader.u8();
    if (!reader.ok() || !session.authenticated()) return;
    // Reject the request with an explanation.
    // Callback time O(T), space O(S) (including sendCheckpoints()).
    const auto refuse = [&](const std::string& reason) {
        sendCheckpoints(session, connection, false, reason);
    };

    Vec2 at;
    const MapData* map = checkpointMap(session, &at);
    if (op == CheckpointOp::List) {
        sendCheckpoints(session, connection, true, "");
        return;
    }
    if (map == nullptr) {
        // Short: the answer is shown on one line under the dropdown.
        const bool corpse =
            session.playing() && world_.isAlive(session.entity) && world_.has<Dead>(session.entity);
        refuse(corpse ? "Not while dead" : "Only in the Infinite");
        return;
    }
    const std::vector<std::size_t> slots = checkpointSlots(session, map->id());

    switch (op) {
        case CheckpointOp::Place: {
            // The record's whole list, not this realm's: the cap is per account.
            const PlayerRecord* stored = database_.findProgress(session.userId);
            if (stored != nullptr &&
                stored->checkpoints.size() >= static_cast<std::size_t>(kMaxCheckpoints)) {
                refuse("All " + std::to_string(kMaxCheckpoints) + " checkpoints used");
                return;
            }
            const GeneratedSection section = map->endless()->sectionAt(at);
            if (section.key == 0) {
                refuse("No checkpoint can go here");
                return;
            }
            if (section.difficulty >= kCheckpointDifficultyLimit) {
                refuse("Difficulty must be under " +
                       std::to_string(static_cast<int>(kCheckpointDifficultyLimit)));
                return;
            }
            if (stored != nullptr) {
                for (const std::size_t i : slots) {
                    // The same area, that is, not a copy of it a period away.
                    const SavedCheckpoint& had = stored->checkpoints[i];
                    if (had.section == section.key && std::fabs(had.x - at.x) < kEndlessPeriod * 0.5 &&
                        std::fabs(had.y - at.y) < kEndlessPeriod * 0.5) {
                        refuse("Already one in this area");
                        return;
                    }
                }
            }
            SavedCheckpoint checkpoint;
            checkpoint.map = map->id();
            checkpoint.x = at.x;
            checkpoint.y = at.y;
            checkpoint.section = section.key;
            checkpoint.name = section.name;
            checkpoint.difficulty = static_cast<int>(section.difficulty);
            database_.progress(session.userId).checkpoints.push_back(std::move(checkpoint));
            database_.markDirty();
            sendCheckpoints(session, connection, true, "");
            return;
        }
        case CheckpointOp::Remove: {
            if (slot >= slots.size()) {
                refuse("Checkpoint not found");
                return;
            }
            std::vector<SavedCheckpoint>& list = database_.progress(session.userId).checkpoints;
            list.erase(list.begin() + static_cast<std::ptrdiff_t>(slots[slot]));
            database_.markDirty();
            sendCheckpoints(session, connection, true, "");
            return;
        }
        case CheckpointOp::Teleport: {
            if (slot >= slots.size()) {
                refuse("Checkpoint not found");
                return;
            }
            const double wait = waitLeft(checkpointReadyAt_, session.userId, clockMillis_);
            if (wait > 0.0) {
                refuse("Teleport ready in " + secondsText(wait));
                return;
            }
            const PlayerRecord* stored = database_.findProgress(session.userId);
            if (stored == nullptr) return;
            const SavedCheckpoint& checkpoint = stored->checkpoints[slots[slot]];
            const Realm realm = map->realm();
            // Where it was put down was open ground, but the realm's seed can
            // change under a saved checkpoint: land on the nearest open tile,
            // pushed clear of the walls round it.
            Vec2 to = terrain_->settled(Vec2{checkpoint.x, checkpoint.y}, realm);
            if (terrain_->blocked(to, realm) && !terrain_->nearestOpenPoint(to, to, realm)) {
                refuse("That checkpoint cannot be reached");
                return;
            }
            const Body* body = world_.tryGet<Body>(session.entity);
            to = terrain_->resolveCircle(to, body != nullptr ? body->radius : kPlayerBaseRadius, realm);
            teleportEntity(session.entity, to);
            checkpointReadyAt_[session.userId] = clockMillis_ + kCheckpointCooldownMillis;
            sendCheckpoints(session, connection, true, "");
            return;
        }
        case CheckpointOp::List:
            break;
    }
    refuse("Unknown checkpoint request");
}

} // namespace flix
