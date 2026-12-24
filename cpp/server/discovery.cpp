// The Infinite's discovered areas (shared/game/discovery.h): every area a
// flower has stood in while its player had the fullscreen map's Explore
// setting on (net::SetExploring), kept per endless realm for everybody, saved
// in the database's `discoveredAreas` table and handed to the fullscreen map a
// zone rectangle at a time. The player whose flower found one is told
// (AreaDiscovered), for the minimap and the map to celebrate it.
//
// The table is { "<map id>": "<encodeDiscoveredAreas string>" } -- a few
// bytes a zone. Tables written before that hold a list of hex keys instead,
// which is still read and is replaced by the string at the next write. It is
// written whole, so it is written seldom: the set is held here and copied into
// the table every kDiscoveryPersistMillis when something new was found, and
// before every save. A crash loses at most that long of discoveries, and the
// areas are found again the next time somebody explores them.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <unordered_set>
#include <utility>

#include "server/achievements.h"
#include "server/game_server_internal.h"
#include "shared/game/discovery.h"
#include "shared/game/generated_map.h"

namespace flix {

namespace {

constexpr const char* kDiscoveredAreasTable = "discoveredAreas";

// The map tracks areas by biome. Check the other biomes against the same
// saved set so only the first discovery of the whole zone earns credit.
bool firstAreaInZone(const std::unordered_set<std::uint64_t>& keys, std::uint64_t key) {
    int i, j;
    sectionKeyZone(key, i, j);
    for (int biome = 0; biome < worldgen::kBiomeCount; ++biome) {
        const auto other = sectionKey(i, j, biome);
        if (other != key && keys.count(other)) return false;
    }
    return true;
}

/// One key of the old list form.
/// Parse the key.
/// Time O(bytes), space O(1).
bool parseKey(const std::string& text, std::uint64_t& out) {
    if (text.empty() || text.size() > 16) return false;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text.c_str(), &end, 16);
    if (end == nullptr || *end != '\0' || value == 0) return false;
    out = static_cast<std::uint64_t>(value);
    return true;
}

} // namespace

// Restore the discovered areas.
// Time O(n^3 + T), space O(n + S) (expected).
void GameServer::restoreDiscoveredAreas() {
    discoveredAreasRestored_ = true;
    const Json& table = database_.storedTable(kDiscoveredAreasTable);
    if (!table.isObject()) return;
    for (const std::string& map : table.keys()) {
        const Json& stored = table[map];
        DiscoveredAreas& areas = discoveredAreas_[map];
        if (stored.isString()) {
            std::vector<std::uint64_t> keys;
            if (!decodeDiscoveredAreas(stored.asString(), keys)) {
                std::fprintf(stderr,
                             "[discovery] %s: the stored areas are damaged; keeping the %zu read\n",
                             map.c_str(), keys.size());
            }
            areas.keys.insert(keys.begin(), keys.end());
        } else if (stored.isArray()) {
            // The list form: rewritten as the string at the next persist.
            areas.keys.reserve(stored.size());
            for (const Json& entry : stored.items()) {
                std::uint64_t key = 0;
                if (entry.isString() && parseKey(entry.asString(), key)) areas.keys.insert(key);
            }
            areas.dirty = !areas.keys.empty();
        }
    }
}

// Persist the discovered areas.
// Time O(n^2 + T), space O(bytes + S).
void GameServer::persistDiscoveredAreas() {
    if (!discoveredAreasRestored_) return;
    for (auto& entry : discoveredAreas_) {
        DiscoveredAreas& areas = entry.second;
        if (!areas.dirty) continue;
        areas.dirty = false;
        // The same set always encodes to the same string, in whatever order
        // it was found.
        database_.rawTable(kDiscoveredAreasTable)[entry.first] = Json(
            encodeDiscoveredAreas(std::vector<std::uint64_t>(areas.keys.begin(), areas.keys.end())));
        database_.markDirty();
    }
}

// Process the discovered areas.
// Time O(sessions * bytes + T), space O(S) (expected).
void GameServer::serviceDiscoveredAreas(double nowMillis) {
    if (!discoveredAreasRestored_) restoreDiscoveredAreas();
    if (nowMillis >= nextDiscoveryCheckMillis_) {
        nextDiscoveryCheckMillis_ = nowMillis + kDiscoveryCheckMillis;
        for (const auto& entry : sessions_) {
            const Session& session = entry.second;
            // Only a player exploring: the rest walk the Infinite without
            // drawing its map for everybody.
            if (!session.exploring) continue;
            // A living flower only: a corpse lying in an area has not walked
            // into it, and a spectator is not there at all.
            Vec2 at;
            const MapData* map = checkpointMap(session, &at);
            if (map == nullptr) continue;
            const GeneratedSection section = map->endless()->sectionAt(at);
            if (section.key == 0) continue;
            DiscoveredAreas& areas = discoveredAreas_[map->id()];
            if (!areas.keys.insert(section.key).second) continue;
            areas.dirty = true;
            if (map->id() == "infinite" && firstAreaInZone(areas.keys, section.key)) {
                recordInfiniteZone(database_.progress(session.userId));
                database_.markDirty();
            }
            if (net::Connection* connection = listener_.find(session.connection)) {
                ByteWriter w;
                w.u8(static_cast<std::uint8_t>(net::ServerMessage::AreaDiscovered));
                w.u64(section.key);
                connection->send(w);
            }
        }
    }
    if (nowMillis >= nextDiscoveryPersistMillis_) {
        nextDiscoveryPersistMillis_ = nowMillis + kDiscoveryPersistMillis;
        persistDiscoveredAreas();
    }
}

// Handle the request discovered areas message.
// Time O(keys + bytes + T), space O(keys + S) (including restoreDiscoveredAreas() and send()).
void GameServer::handleRequestDiscoveredAreas(Session& session, net::Connection& connection,
                                              ByteReader& reader) {
    std::int32_t x0 = reader.i32();
    std::int32_t y0 = reader.i32();
    std::int32_t x1 = reader.i32();
    std::int32_t y1 = reader.i32();
    if (!reader.ok() || !session.authenticated()) return;
    if (!discoveredAreasRestored_) restoreDiscoveredAreas();

    const MapData* map = checkpointMap(session);
    if (map == nullptr || x1 < x0 || y1 < y0) {
        // Nothing to show: an empty rectangle says so.
        x0 = y0 = 0;
        x1 = y1 = -1;
    } else {
        // At most kDiscoveryQueryMaxZones a side, kept round the middle of
        // what was asked for. In 64 bits: the corners are the client's.
        // Clamp the span.
        // Callback time O(1), space O(1).
        const auto clampSpan = [](std::int32_t& lo, std::int32_t& hi) {
            const std::int64_t span = static_cast<std::int64_t>(hi) - lo + 1;
            if (span <= kDiscoveryQueryMaxZones) return;
            const std::int64_t mid = (static_cast<std::int64_t>(lo) + hi) / 2;
            lo = static_cast<std::int32_t>(mid - kDiscoveryQueryMaxZones / 2);
            hi = static_cast<std::int32_t>(lo + kDiscoveryQueryMaxZones - 1);
        };
        clampSpan(x0, x1);
        clampSpan(y0, y1);
    }

    // Zones from `from` on to the next copy of `zone`.
    // Callback time O(1), space O(1).
    const auto zonesPast = [](std::int64_t zone, std::int64_t from) {
        constexpr std::int64_t period = kEndlessTiles / kSectionZoneTiles;
        const std::int64_t past = (zone - from) % period;
        return past < 0 ? past + period : past;
    };
    std::vector<std::uint64_t> keys;
    std::uint32_t total = 0;
    if (map != nullptr && x1 >= x0) {
        const auto found = discoveredAreas_.find(map->id());
        if (found != discoveredAreas_.end()) {
            total = static_cast<std::uint32_t>(found->second.keys.size());
            for (const std::uint64_t key : found->second.keys) {
                int i = 0, j = 0;
                sectionKeyZone(key, i, j);
                // Any copy of the zone in the rectangle: a map open near where
                // the world comes round asks past the end of the numbering.
                if (zonesPast(i, x0) > x1 - x0 || zonesPast(j, y0) > y1 - y0) continue;
                keys.push_back(key);
                if (keys.size() >= kDiscoveryQueryMaxKeys) break;
            }
        }
    }

    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::DiscoveredAreas));
    w.i32(x0);
    w.i32(y0);
    w.i32(x1);
    w.i32(y1);
    w.u32(total);
    w.u32(static_cast<std::uint32_t>(keys.size()));
    for (const std::uint64_t key : keys)
        w.u64(key);
    connection.send(w);
}

} // namespace flix
