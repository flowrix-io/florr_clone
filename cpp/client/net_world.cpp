// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "client/net_client.h"

#include <algorithm>
#include <utility>

#include "client/console_log.h"
#include "shared/game/map_elements.h"
#include "shared/game/tiled_map.h"

namespace flix {

// Install the local collision.
// Time O(bytes + T), space O(bytes + S).
void NetClient::installLocalCollision(Realm realm) {
    // The wire has just installed this realm's COARSE grid, which is
    // authoritative and is what the minimap paints and what every shape test
    // fast-rejects against. What it cannot carry is the geometry: a cell blocks
    // with the shapes its tile was drawn with -- a triangle under a diagonal, an
    // L inside a hut -- and there are thousands of them. Those live in the map
    // file, which this client already stages for its art, and which the
    // handshake's content hash has proved identical to the server's copy --
    // the TILESET the map names included, since that is where the shapes
    // themselves live (ContentRegistry::foldMapsIntoHash).
    //
    // So the exact answer is rebuilt here, from the file, through the SAME
    // function the server loads with (Terrain::setCollisionShapes, by way of
    // loadCollisionShapes). There is one place that turns a map into collision
    // and this is not a second one.
    terrain_.clearCollisionShapes(realm);

    if (realm == kAdminArenaRealm) {
        // Not a staged file: built from the layout that came with the grid,
        // over the staged base map and tileset, by the server's own builder.
        *adminArenaMap_ = MapData{};
        ++adminArenaRevision_;
        if (worldMaps_ == nullptr) return;
        TiledMap built;
        std::string path, error;
        if (!buildAdminArenaMap(terrain_.adminArena, *worldMaps_, built, path, error) ||
            !terrain_.setCollisionShapes(built, realm)) {
            clientLog(LogLevel::Warning, "[map] could not build the admin arena (%s); drawing its grid",
                      error.empty() ? "its size does not match the grid" : error.c_str());
            return;
        }
        adminArenaMap_->setId(kAdminArenaMapId);
        adminArenaMap_->loadTiled(built, path, error, realm);
        return;
    }

    if (realm == kCustomRealm) {
        // The Custom mode's ground: no map entry and no grid, but the endless
        // generator, bounded, from the world this client's own WorldMaps made
        // off the same manifest the server's did.
        if (worldMaps_ != nullptr && worldMaps_->customWorld()) {
            terrain_.setEndlessWorld(realm, worldMaps_->customWorld(), kCustomReachTiles);
        }
        return;
    }

    const MapData* map = worldMaps_ != nullptr ? worldMaps_->forRealm(realm) : nullptr;
    const std::string path = map != nullptr ? map->sourcePath() : std::string();
    if (path.empty()) {
        // No local map for this realm: this client collides against whole
        // cells, straight off the wire's grid. That is the SAFE direction to be
        // wrong in -- a cell that blocks anywhere is treated as blocking
        // everywhere, so this client believes in more wall than there is, never
        // less. It loses a body-width of ground at a slope and it never draws a
        // flower standing inside something solid. The realms with no map file
        // at all (the arena, the maze) answer for their own geometry and never
        // come through here.
        return;
    }

    if (map->endless() != nullptr) {
        // An endless realm has no file and was sent no grid: its chunks are
        // baked here, as they are needed, by the same world the server bakes
        // them with -- the one this client's own WorldMaps made.
        terrain_.setEndlessWorld(realm, map->endlessWorld());
        return;
    }
    std::string error;
    if (!terrain_.loadCollisionShapes(path, error, realm)) {
        // Worth a line: it means this client is playing with coarser collision
        // than the server is enforcing, which is playable but visibly wrong at
        // every authored edge.
        clientLog(LogLevel::Warning,
                  "[map] %s: could not read the collision shapes (%s); this client falls back "
                  "to whole-cell collision",
                  path.c_str(), error.c_str());
    }
}

// Handle a request to join an accepted.
// Time O(T), space O(S) (including readMapGrid() and installLocalCollision()).
void NetClient::handleJoinAccepted(ByteReader& reader) {
    // Joining resets nothing on the server's session, but a reconnect makes a
    // new one that wants the board; forget what was sent so the next frame
    // restates the setting.
    mobDamageBoardPrefsSent_ = 3;
    exploringSent_ = -1;
    trial_ = TrialView{};
    reader.u32(); // the body's net id: the first snapshot names it (SpawnIsSelf)
    const Vec2 spawn = reader.position();
    reader.u32(); // tick, informational
    const std::int64_t mazeDay = reader.i64();
    // Answered, whether or not what follows is usable.
    joinPending_ = false;

    // The map the body was put in: which realm it is, how big it is, and its
    // coarse grid. All three travel together because the server is the one that
    // decides which world a body went into, and maps are not all one size. The
    // exact shapes inside those cells are not on the wire; they are rebuilt from
    // the local file below.
    Realm realm = Realm::Overworld;
    std::string mapError;
    if (!readMapGrid(reader, terrain_, realm, mapError)) {
#if NDEBUG
        status_ = Status::Failed;
        lastError_ = "Server sent an invalid map: " + mapError;
        dialer_.disconnect();
        return;
#endif
    }

    // The grid is in; give the realm its exact geometry from the local file.
    installLocalCollision(realm);

    status_ = Status::Playing;
    dead_ = false;
    revived = false;
    view_.clear();
    chatBubbles_.clear();
    // After the clear, which resets it: the realm is the one thing about the
    // new body the snapshot stream never restates. The maze is built from the
    // server's day number so the walls drawn are the walls collided with.
    view_.setRealm(realm);
    setActiveMazeDay(mazeDay);
    // Where the body is until the first snapshot says so: the App pins the
    // camera here rather than on the view's zeroed self. Not flagged as a
    // realm change -- the join's own snap (App::enterGame) covers the camera.
    realmArrival_ = spawn;
}

// Handle the realm change message.
// Time O(T), space O(S) (including readMapGrid() and clientLog()).
void NetClient::handleRealmChange(ByteReader& reader, bool preserveView) {
    const Vec2 arrival = reader.position();
    Realm realm = Realm::Overworld;
    std::string mapError;
    if (!readMapGrid(reader, terrain_, realm, mapError)) {
        // A malformed grid is not worth dropping the connection over the way a
        // join is: the flower is already in the world, and the next snapshot
        // will still draw it. Keeping the old map would draw the WRONG walls,
        // so the realm is left alone and the jump simply does not take here.
        clientLog(LogLevel::Error, "[net] realm change carried an invalid map: %s", mapError.c_str());
        return;
    }
    // A new realm is a new map: its shapes have to be built from ITS file, and
    // the realm left behind keeps the ones it already had, because a pad leads
    // back.
    installLocalCollision(realm);
    // The view holds entities in the realm it was streaming; every one of them
    // is in another coordinate space now and none of them will be restated.
    if (!preserveView || view_.realm() != realm) {
        view_.clear();
        chatBubbles_.clear();
    }
    view_.setRealm(realm);
    // The camera must not ease across two worlds. The App snaps it to the
    // arrival on the frame it sees the realm change, which is what this flag
    // is for -- the snapshot stream restates the body a moment later, and
    // between the two there would otherwise be nothing to look at.
    realmArrival_ = arrival;
    realmChanged_ = true;
}

// Handle the rift state message.
// Time O(1), space O(1).
void NetClient::handleRiftState(ByteReader& reader) {
    RiftView rift;
    rift.open = reader.u8() != 0;
    rift.realm = realmFromByte(reader.u8());
    rift.position = reader.position();
    rift.radius = reader.f32();
    if (reader.ok()) rift_ = rift;
}

// Handle the wave state message.
// Time O(groups), space O(groups) (amortized).
void NetClient::handleWaveState(ByteReader& reader) {
    WaveView wave;
    wave.known = true;
    const std::uint8_t phase = reader.u8();
    const std::uint8_t biome = reader.u8();
    wave.wave = reader.u16();
    wave.timer = reader.f32();
    wave.redTimer = reader.f32();
    wave.radius = reader.f32();
    const std::uint16_t groups = reader.u16();
    if (!reader.ok() || phase > static_cast<std::uint8_t>(WavePhase::Playing) ||
        biome >= static_cast<std::uint8_t>(WaveBiome::Count)) {
        return;
    }
    wave.phase = static_cast<WavePhase>(phase);
    wave.biome = static_cast<WaveBiome>(biome);
    wave.groups.reserve(groups);
    for (std::uint16_t i = 0; i < groups; ++i) {
        WaveView::Group group;
        group.mobIndex = reader.u16();
        const std::uint8_t rarity = reader.u8();
        group.count = reader.u16();
        if (!reader.ok() || rarity >= kRarityCount || group.mobIndex >= content().mobCount()) return;
        group.rarity = static_cast<Rarity>(rarity);
        wave.groups.push_back(group);
    }
    // The client's own copy of the disc, which is what its collision and
    // placement questions about this realm are answered from.
    if (std::isfinite(wave.radius) && wave.radius > 0.0) {
        wave.radius = std::min<double>(wave.radius, kWavesMaxRadius);
        terrain_.wavesRadius = wave.radius;
    }
    wave_ = std::move(wave);
}

// Handle the trial progress message.
// Time O(1), space O(1).
void NetClient::handleTrialProgress(ByteReader& reader) {
    TrialProgressView progress;
    progress.known = true;
    progress.season = reader.u32();
    progress.discovered = reader.u8() != 0;
    progress.unlockedFloor = reader.u8();
    const std::uint8_t buff = reader.u8();
    if (buff >= static_cast<std::uint8_t>(TrialBuffKind::Count)) return;
    progress.buff = static_cast<TrialBuffKind>(buff);
    for (int i = 0; i < kTrialFloorCount; ++i) {
        progress.cleared[i] = reader.u8() != 0;
        progress.bestStars[i] = std::min<int>(reader.u8(), 9);
        progress.claimable[i] = reader.u8() != 0;
    }
    progress.parkedFloor = reader.u8();
    progress.parkedChamber = reader.u8();
    if (progress.parkedFloor > kTrialFloorCount) progress.parkedFloor = 0;
    if (!reader.ok()) return;
    if (trialProgress_.known && trialProgress_.season != progress.season &&
        trialIsRefreshing(trialReward_.floor)) {
        trialReward_ = TrialRewardReceipt{};
    }
    trialProgress_ = progress;
}

// Handle the trial reward claimed message.
// Time O(bytes), space O(bytes).
void NetClient::handleTrialRewardClaimed(ByteReader& reader) {
    TrialRewardReceipt receipt;
    receipt.known = true;
    receipt.ok = reader.u8() != 0;
    receipt.floor = reader.u8();
    receipt.stars = reader.u32();
    receipt.xp = reader.f64();
    receipt.petal = reader.str();
    receipt.petals = reader.u32();
    receipt.fullBonus = reader.u8() != 0;
    receipt.reason = reader.str();
    if (reader.ok()) trialReward_ = std::move(receipt);
}

// Handle the trial state message.
// Time O(1), space O(1).
void NetClient::handleTrialState(ByteReader& reader) {
    TrialView trial;
    trial.known = true;
    const std::uint8_t phase = reader.u8();
    trial.floor = reader.u8();
    trial.chamber = reader.u8();
    const std::uint8_t challenge = reader.u8();
    trial.stars = reader.u8();
    trial.deaths = reader.u8();
    const std::uint8_t biome = reader.u8();
    const std::uint8_t buff = reader.u8();
    trial.elapsed = reader.f32();
    trial.threeStar = reader.f32();
    trial.failure = reader.f32();
    trial.reviveRemaining = reader.f32();
    trial.radius = reader.f32();
    trial.killed = reader.u8();
    trial.total = reader.u8();
    trial.chamberStars = reader.u8();
    if (!reader.ok() || phase > static_cast<std::uint8_t>(TrialPhase::Failed) ||
        challenge > static_cast<std::uint8_t>(TrialChallenge::Timed) ||
        biome >= static_cast<std::uint8_t>(WaveBiome::Count) ||
        buff >= static_cast<std::uint8_t>(TrialBuffKind::Count) || trial.floor < 1 ||
        trial.floor > kTrialFloorCount || trial.chamber < 1 || trial.chamber > kTrialChambersPerFloor ||
        trial.chamberStars > 3 || !std::isfinite(trial.radius) || trial.radius <= 0.0) {
        return;
    }
    trial.phase = static_cast<TrialPhase>(phase);
    trial.challenge = static_cast<TrialChallenge>(challenge);
    trial.biome = static_cast<WaveBiome>(biome);
    trial.buff = static_cast<TrialBuffKind>(buff);
    const int slot = trialRealmIndex(view_.realm());
    if (slot >= 0) terrain_.trialRadii[static_cast<std::size_t>(slot)] = trial.radius;
    trial_ = trial;
}

// Handle the maze info message.
// Time O(cells), space O(cells).
void NetClient::handleMazeInfo(ByteReader& reader) {
    const std::int64_t day = reader.i64();
    if (!reader.ok()) return;
    setActiveMazeDay(day);
}

// Show the result of the player's death.
// Time O(bytes), space O(bytes).
void NetClient::handleDied(ByteReader& reader) {
    killerName_ = reader.str();
    reader.u32(); // xp lost
    reader.u32(); // ticks survived
    if (!reader.ok()) return;
    dead_ = true;
}

// Restore the player's state after revival.
// Time O(bytes + T), space O(bytes + S) (including addSystemMessage()).
void NetClient::handleRevived(ByteReader& reader) {
    std::string reviverName = reader.str();
    if (!reader.ok()) return;
    dead_ = false;
    killerName_.clear();
    revived = true;
    addSystemMessage(reviverName.empty() ? std::string("You were revived.")
                                         : "You were revived by " + reviverName + ".");
}

} // namespace flix
