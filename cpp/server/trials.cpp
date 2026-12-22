// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string_view>
#include <vector>

#include "server/game_server_internal.h"
#include "server/systems/combat.h"
#include "server/systems/spawning.h"

namespace flix {
namespace {

struct TrialProgressData {
    int season = 0;
    bool unlocked = false;
    struct Floor {
        // -1 means unattempted or failed. Zero is a valid clear.
        std::array<int, kTrialChambersPerFloor> rooms{-1, -1, -1};
        bool legacyCleared = false;
        int legacyBest = 0;
        bool grandfatheredUnlock = false;
        int claimedRooms = 0;
        bool claimedBonus = false;

        // Get the cleared rooms.
        // Time O(items), space O(1).
        int clearedRooms() const {
            if (legacyCleared) return kTrialChambersPerFloor;
            return static_cast<int>(
                // Check whether the entry matches.
                // Callback time O(1), space O(1).
                std::count_if(rooms.begin(), rooms.end(), [](int stars) { return stars >= 0; }));
        }
        // Check whether the room has been cleared.
        // Time O(items), space O(1).
        bool cleared() const { return clearedRooms() == kTrialChambersPerFloor; }
        // Get the best stars.
        // Time O(1), space O(1).
        int bestStars() const {
            int total = 0;
            for (int stars : rooms)
                total += std::max(0, stars);
            return std::max(legacyBest, total);
        }
        // Check the unlocks next.
        // Time O(items), space O(1).
        bool unlocksNext() const {
            return grandfatheredUnlock || (cleared() && bestStars() >= kTrialStarsToUnlockNextFloor);
        }
        // Check the earned bonus.
        // Time O(items), space O(1).
        bool earnedBonus() const { return cleared() && bestStars() == 9; }
        // Check whether the reward can be claimed.
        // Time O(items), space O(1).
        bool claimable() const {
            return claimedRooms < clearedRooms() || (earnedBonus() && !claimedBonus);
        }
    };
    std::array<Floor, kTrialFloorCount> floors{};
};

// New saves write flags as bitmasks (bit i = floor i + 1). Older saves used
// arrays of booleans for clears and bonuses, and 0/1/2 for claimed rewards.
static_assert(kTrialFloorCount <= 32, "trial floor masks are stored as u32");

// Get the saved floor flag.
// Time O(1), space O(1).
int savedFloorFlag(const Json& flags, std::size_t index) {
    if (flags.isArray()) {
        if (index >= flags.size()) return 0;
        const Json& flag = flags[index];
        return flag.isBool() ? static_cast<int>(flag.asBool()) : flag.asInt();
    }
    const double mask = flags.asDouble();
    if (mask <= 0.0) return 0;
    return (static_cast<std::uint32_t>(mask) >> index) & 1u;
}

// Read the progress.
// Time O(items + log fields), space O(1).
TrialProgressData readProgress(const PlayerRecord& record, int season) {
    TrialProgressData out;
    out.season = season;
    const Json& root = record.extra["trialGrounds"];
    if (!root.isObject()) return out;
    out.unlocked = root["unlocked"].asBool(false);
    const int storedSeason = root["season"].asInt(-1);
    const Json& cleared = root["cleared"];
    const Json& best = root["legacyBestStars"].isArray() ? root["legacyBestStars"] : root["bestStars"];
    const Json& claimed = root["claimedReward"];
    const Json& full = root["fullReward"];
    const Json& rooms = root["chamberStars"];
    const Json& claimedRooms = root["claimedChambers"];
    const Json& grandfathered = root["grandfatheredUnlocks"];
    // Saves from before the star gate advanced on a floor clear alone.
    bool legacyChain = grandfathered.isNull();
    for (int i = 0; i < kTrialFloorCount; ++i) {
        const bool seasonal = i >= kTrialPermanentFloorCount;
        if (seasonal && storedSeason != season) continue;
        auto& floor = out.floors[i];
        const auto index = static_cast<std::size_t>(i);
        floor.legacyCleared = savedFloorFlag(cleared, index) > 0;
        // Legacy totals were only earned on a clear. A dangling total from a
        // damaged save must not override new per-chamber progress.
        if (floor.legacyCleared && best.isArray() && index < best.size()) {
            floor.legacyBest = std::clamp(best[index].asInt(), 0, 9);
        }
        if (rooms.isArray() && index < rooms.size() && rooms[index].isArray()) {
            const Json& savedRooms = rooms[index];
            for (std::size_t j = 0; j < std::min(floor.rooms.size(), savedRooms.size()); ++j) {
                floor.rooms[j] = std::clamp(savedRooms[j].asInt(-1), -1, 3);
            }
        }
        legacyChain = legacyChain && floor.cleared();
        floor.grandfatheredUnlock = (legacyChain && floor.bestStars() < kTrialStarsToUnlockNextFloor) ||
                                    savedFloorFlag(grandfathered, index) > 0;
        const int rewardFlag = savedFloorFlag(claimed, index);
        floor.claimedBonus = savedFloorFlag(full, index) > 0 || rewardFlag >= 2;
        if (rewardFlag > 0 || floor.claimedBonus) {
            floor.claimedRooms = kTrialChambersPerFloor;
        } else if (claimedRooms.isArray() && index < claimedRooms.size()) {
            floor.claimedRooms = std::clamp(claimedRooms[index].asInt(), 0, kTrialChambersPerFloor);
        }
    }
    return out;
}

// Write the progress.
// Time O(log fields + items), space O(1).
void writeProgress(PlayerRecord& record, const TrialProgressData& data) {
    Json root = Json::object();
    root["season"] = data.season;
    root["unlocked"] = data.unlocked;
    std::uint32_t cleared = 0;
    std::uint32_t claimed = 0;
    std::uint32_t full = 0;
    std::uint32_t grandfathered = 0;
    Json best = Json::array();
    Json legacyBest = Json::array();
    Json rooms = Json::array();
    Json claimedRooms = Json::array();
    for (int i = 0; i < kTrialFloorCount; ++i) {
        const std::uint32_t bit = 1u << i;
        const auto& floor = data.floors[i];
        if (floor.cleared()) cleared |= bit;
        if (floor.claimedRooms == kTrialChambersPerFloor) claimed |= bit;
        if (floor.claimedBonus) full |= bit;
        if (floor.grandfatheredUnlock) grandfathered |= bit;
        best.push(floor.bestStars());
        legacyBest.push(floor.legacyBest);
        Json savedRooms = Json::array();
        for (int stars : floor.rooms)
            savedRooms.push(stars);
        rooms.push(std::move(savedRooms));
        claimedRooms.push(floor.claimedRooms);
    }
    root["cleared"] = static_cast<double>(cleared);
    root["bestStars"] = std::move(best);
    root["legacyBestStars"] = std::move(legacyBest);
    root["chamberStars"] = std::move(rooms);
    root["claimedChambers"] = std::move(claimedRooms);
    root["claimedReward"] = static_cast<double>(claimed);
    root["fullReward"] = static_cast<double>(full);
    root["grandfatheredUnlocks"] = static_cast<double>(grandfathered);
    record.extra["trialGrounds"] = std::move(root);
}

// Get the unlocked floor.
// Time O(iterations + items), space O(1).
int unlockedFloor(const TrialProgressData& data) {
    int unlocked = 1;
    while (unlocked < kTrialFloorCount && data.floors[unlocked - 1].unlocksNext())
        ++unlocked;
    return unlocked;
}

// Check the safe trial mob.
// Time O(bytes), space O(bytes).
bool safeTrialMob(std::string_view id) {
    // Chains, nests and fixtures can create bodies that are not part of the
    // chamber's TrialMob set. Keep the trial roster to self-contained mobs so
    // a clear cannot leave minions behind or accidentally pay their drops.
    return id != "centipede" && id != "desert_centipede" && id != "evil_centipede" && id != "leech" &&
           id != "tomb";
}

// Get the trial mob ID.
// Time O(mobs * bytes + rules), space O(mobs + bytes + rules) (amortized).
const char* trialMobId(WaveBiome biome, int floor, int chamber, int wave, Rng& roster) {
    if (floor == 20) {
        if (chamber == 2) return "crab";
        if (chamber == 3) return wave == 1 ? "jellyfish" : "leech";
        constexpr std::array kEasyOcean{"sponge", "bubble", "shell"};
        return kEasyOcean[roster.below(kEasyOcean.size())];
    }
    const std::vector<const char*> biomeMobs = waveMobIds(biome);
    std::vector<const char*> candidates;
    candidates.reserve(biomeMobs.size());
    for (const char* id : biomeMobs) {
        if (id == nullptr || !safeTrialMob(id)) continue;
        const std::string_view name(id);
        if (floor == 19 && (name == "c++" || name == "c--")) continue;
        candidates.push_back(id);
    }
    if (candidates.empty()) return "bee";
    const auto count = static_cast<std::uint32_t>(candidates.size());
    const auto pick = trialIsRefreshing(floor)
                          ? roster.below(count)
                          : static_cast<std::uint32_t>(trialRarityIndex(floor) + chamber + wave +
                                                       kPermanentTrialEdition) %
                                count;
    return candidates[pick];
}

// Get the chamber stars.
// Time O(1), space O(1).
int chamberStars(int floor, int chamber, int deaths, double elapsedSeconds) {
    if (trialChallenge(floor, chamber) == TrialChallenge::Defeat) {
        return std::max(0, 3 - deaths);
    }
    if (elapsedSeconds <= trialThreeStarSeconds(floor, chamber)) return 3;
    if (elapsedSeconds <= trialTwoStarSeconds(floor, chamber)) return 2;
    if (elapsedSeconds <= trialOneStarSeconds(floor, chamber)) return 1;
    return 0;
}

// A run the server stopped under -- a restart, an update -- kept on the
// account beside the scores (not inside "trialGrounds": writeProgress rewrites
// that whole) until the next start of a trial takes it.
constexpr const char* kParkedRunKey = "trialRun";

struct ParkedTrialRun {
    int floor = 0; // 0: nothing parked, or nothing this build can resume
    int chamber = 1;
    bool active = false; // false: parked in the chamber's Preparing room
    int stars = 0;
    int deaths = 0;
    int wave = 1;
    bool awaitingWave = false;
    double elapsedSeconds = 0.0;
    double arenaRadius = kTrialArenaRadius;
    Vec2 flower{};
    double flowerHealth = 1.0;
    std::vector<std::pair<Vec2, double>> mobs; // offset from kWavesCentre, health fraction
};

// Read the parked run.
// Time O(bytes + mobs * log fields), space O(bytes) (amortized).
ParkedTrialRun readParkedRun(const PlayerRecord& record) {
    ParkedTrialRun out;
    const Json& saved = record.extra[kParkedRunKey];
    if (!saved.isObject()) return out;
    const int floor = saved["floor"].asInt();
    const int chamber = saved["chamber"].asInt();
    if (floor < 1 || floor > kTrialFloorCount || chamber < 1 || chamber > kTrialChambersPerFloor) {
        return out;
    }
    // A trial update reshuffles the refreshing floors' rosters, so a run on
    // one of them is not the same run under a new season.
    if (trialIsRefreshing(floor) && saved["season"].asInt(-1) != kTrialSeason) return out;
    out.chamber = chamber;
    out.active = saved["active"].asBool(false);
    out.stars = std::clamp(saved["stars"].asInt(), 0, 3 * (chamber - 1));
    out.deaths = std::clamp(saved["deaths"].asInt(), 0, 99);
    out.wave = std::clamp(saved["wave"].asInt(1), 1, trialWaveCount(floor, chamber));
    out.awaitingWave = saved["awaitingWave"].asBool(false) && out.wave < trialWaveCount(floor, chamber);
    out.elapsedSeconds = std::max(0.0, saved["elapsed"].asDouble());
    out.arenaRadius = std::max(kTrialMinArenaRadius, saved["radius"].asDouble(kTrialArenaRadius));
    out.flower = {saved["x"].asDouble(), saved["y"].asDouble()};
    out.flowerHealth = std::clamp(saved["health"].asDouble(1.0), 0.05, 1.0);
    const Json& mobs = saved["mobs"];
    if (mobs.isArray()) {
        const auto most = static_cast<std::size_t>(trialMobsInWave(floor, chamber, out.wave));
        for (std::size_t i = 0; i < std::min(mobs.size(), most); ++i) {
            const Json& mob = mobs[i];
            out.mobs.push_back({{mob["x"].asDouble(), mob["y"].asDouble()},
                                std::clamp(mob["health"].asDouble(1.0), 0.001, 1.0)});
        }
    }
    out.floor = floor;
    return out;
}

} // namespace

// Get the unlocked trial floor.
// Time O(n), space O(1).
int GameServer::unlockedTrialFloor(Session& session) {
    const PlayerRecord* record = database_.findProgress(session.userId);
    return record != nullptr ? unlockedFloor(readProgress(*record, kTrialSeason)) : 1;
}

// Check whether the trial grounds are unlocked.
// Time O(log fields + bytes), space O(1).
bool GameServer::trialGroundsUnlocked(Session& session) {
    if (!session.authenticated()) return false;
    // Read-only: a non-const extra[...] would add the keys it looks for, and
    // the row would be marked changed by every look.
    const PlayerRecord* record = database_.findProgress(session.userId);
    return record != nullptr && record->extra["trialGrounds"]["unlocked"].asBool(false);
}

// Advance the trial secret discovery.
// Time O(sessions * log fields + T), space O(S).
void GameServer::stepTrialSecretDiscovery() {
    bool gardenFound = false;
    bool roomFound = false;
    const Realm garden = worldMaps_.realmOfId("garden", gardenFound);
    const Realm room = worldMaps_.realmOfId("trial_secret", roomFound);
    if (!gardenFound || !roomFound) return;

    // The hidden passage runs west along row 3 of Garden. The flower's rim
    // has to reach the edge of the map before we move it into the trial room.
    constexpr int kPassageRow = 3;
    constexpr double kEdgeSlack = 4.0;
    const Vec2 kRoomCentre{1.5 * kTileSize, 1.5 * kTileSize};
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (!session.playing() || !session.authenticated()) continue;
        Transform* transform = world_.tryGet<Transform>(session.entity);
        if (transform == nullptr || transform->realm != garden) continue;
        const Vec2 at = transform->position;
        const Body* body = world_.tryGet<Body>(session.entity);
        if (!body || at.x - body->radius > kEdgeSlack) continue;
        if (at.y < kPassageRow * kTileSize || at.y >= (kPassageRow + 1) * kTileSize) continue;

        PlayerRecord& record = database_.progress(session.userId);
        Json& progress = record.extra["trialGrounds"];
        if (!progress.isObject()) progress = Json::object();
        if (!progress["unlocked"].asBool(false)) {
            progress["unlocked"] = true;
            database_.markDirty();
        }
        moveEntityToRealm(session.entity, room, kRoomCentre);
        if (net::Connection* connection = listener_.find(session.connection)) {
            sendNotice(*connection, net::NoticeSeverity::Good,
                       "You have unlocked the Trial Grounds. Head to the home screen to view.");
            sendTrialProgress(session, connection);
        }
    }
}

// Send the trial progress.
// Time O(T), space O(S) (including findProgress() and readProgress()).
void GameServer::sendTrialProgress(Session& session, net::Connection* connection) {
    if (!session.authenticated()) return;
    if (connection == nullptr) connection = listener_.find(session.connection);
    if (connection == nullptr) return;
    const PlayerRecord* record = database_.findProgress(session.userId);
    const TrialProgressData progress =
        record != nullptr ? readProgress(*record, kTrialSeason) : TrialProgressData{};
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::TrialProgress));
    w.u32(static_cast<std::uint32_t>(kTrialSeason));
    w.u8(progress.unlocked ? 1 : 0);
    w.u8(static_cast<std::uint8_t>(unlockedFloor(progress)));
    w.u8(static_cast<std::uint8_t>(kTrialActiveBuff));
    for (const auto& floor : progress.floors) {
        w.u8(floor.cleared() ? 1 : 0);
        w.u8(static_cast<std::uint8_t>(floor.bestStars()));
        w.u8(floor.claimable() ? 1 : 0);
    }
    // A run a restart parked, so the picker can offer to resume it.
    const ParkedTrialRun parked = record != nullptr ? readParkedRun(*record) : ParkedTrialRun{};
    w.u8(static_cast<std::uint8_t>(parked.floor));
    w.u8(static_cast<std::uint8_t>(parked.floor > 0 ? parked.chamber : 0));
    connection->send(w);
}

// Start the trial.
// Time O(n^2 + T), space O(bytes + mobs + S) (amortized).
void GameServer::startTrial(Session& session, int floor) {
    const int slot = trialRealmIndex(session.trialRealm);
    if (!session.playing() || floor < 1 || floor > kTrialFloorCount || slot < 0) {
        return;
    }
    TrialRun& trial = trials_[static_cast<std::size_t>(slot)];
    if (trial.phase != TrialPhase::Idle) return;
    trial = TrialRun{};
    trial.realm = session.trialRealm;
    trial.phase = TrialPhase::Preparing;
    trial.owner = session.connection;
    trial.floor = floor;
    trial.chamber = 1;
    // Randomized per trial update, identical for everyone and stable across retries.
    Rng roster(static_cast<std::uint64_t>(kTrialSeason) * kTrialFloorCount + floor);
    if (floor == 19) {
        trial.biome = WaveBiome::Computer;
    } else if (floor == 20) {
        trial.biome = WaveBiome::Ocean;
    } else {
        const int biomes = static_cast<int>(WaveBiome::Count);
        trial.biome = static_cast<WaveBiome>(trialIsRefreshing(floor)
                                                 ? roster.below(biomes)
                                                 : (kPermanentTrialEdition + floor) % biomes);
    }
    for (int chamber = 1; chamber <= kTrialChambersPerFloor; ++chamber) {
        auto& waves = trial.roster[chamber - 1];
        for (int wave = 1; wave <= trialWaveCount(floor, chamber); ++wave) {
            const char* id = trialMobId(trial.biome, floor, chamber, wave, roster);
            const auto mob = content().mobIndex(id);
            waves.push_back(mob != kInvalidIndex ? mob : content().mobIndex("bee"));
        }
    }
    world_.add<TrialBuff>(session.entity,
                          TrialBuff{static_cast<std::uint8_t>(trial.buff), clockMillis_});

    // A run a restart parked on the account is taken by whichever trial the
    // player starts next: picked up if it is the same floor, given up if not.
    ParkedTrialRun parked;
    if (const PlayerRecord* held = database_.findProgress(session.userId);
        held != nullptr && held->extra.contains(kParkedRunKey)) {
        parked = readParkedRun(*held);
        database_.progress(session.userId).extra.erase(kParkedRunKey);
        database_.markDirty();
        sendTrialProgress(session);
    }
    if (parked.floor != floor) {
        prepareTrialChamber(trial, clockMillis_, false);
        return;
    }

    trial.chamber = parked.chamber;
    trial.stars = parked.stars;
    prepareTrialChamber(trial, clockMillis_, false);
    if (parked.active) {
        const double now = clockMillis_;
        // The chamber clock carries on from where it stopped. Process-relative
        // millis, so this may well be below zero just after a boot.
        trial.phase = TrialPhase::Active;
        trial.deaths = parked.deaths;
        trial.chamberStartedMillis = now - parked.elapsedSeconds * 1000.0;
        if (Transform* at = world_.tryGet<Transform>(session.entity)) {
            at->position =
                terrain_->clampInside(kWavesCentre + parked.flower, kPlayerBaseRadius, trial.realm);
        }
        if (Health* health = world_.tryGet<Health>(session.entity)) {
            health->current = health->max * parked.flowerHealth;
        }
        terrain_->trialRadii[static_cast<std::size_t>(slot)] = parked.arenaRadius;
        if (parked.awaitingWave) {
            trial.wave = parked.wave;
            trial.awaitingWave = true;
            trial.nextWaveAtMillis = now + 1500.0;
        } else {
            std::vector<TrialMobSpot> standing;
            for (const auto& [offset, health] : parked.mobs)
                standing.push_back({offset, health});
            trial.wave = parked.wave - 1;
            spawnTrialWave(trial, now, &standing);
        }
        sendTrialState(session, trial);
    }
    if (net::Connection* connection = listener_.find(session.connection)) {
        sendNotice(*connection, net::NoticeSeverity::Good,
                   "Trial resumed where the server restart left it: Floor " + std::to_string(floor) +
                       ", chamber " + std::to_string(trial.chamber) +
                       (parked.active ? ", wave " + std::to_string(std::max(1, trial.wave)) : "") +
                       ".");
    }
}

// Park the trial runs.
// Time O(n log n), space O(bytes) (expected).
void GameServer::parkTrialRuns() {
    for (TrialRun& trial : trials_) {
        if (trial.phase != TrialPhase::Preparing && trial.phase != TrialPhase::Active) continue;
        const auto found = sessions_.find(trial.owner);
        if (found == sessions_.end()) continue;
        const Session& session = found->second;
        if (session.userId.empty() || session.eventKit || !session.playing()) continue;
        Json saved = Json::object();
        saved["season"] = kTrialSeason;
        saved["floor"] = trial.floor;
        saved["chamber"] = trial.chamber;
        saved["stars"] = trial.stars;
        const bool active = trial.phase == TrialPhase::Active;
        saved["active"] = active;
        if (active) {
            saved["deaths"] = trial.deaths;
            saved["wave"] = std::max(1, trial.wave);
            saved["awaitingWave"] = trial.awaitingWave;
            saved["elapsed"] = std::max(0.0, (clockMillis_ - trial.chamberStartedMillis) / 1000.0);
            const int slot = trialRealmIndex(trial.realm);
            if (slot >= 0) saved["radius"] = terrain_->trialRadii[static_cast<std::size_t>(slot)];
            // A flower down when the server stopped comes back up at the
            // centre, its death already counted, as the revive would have.
            const Transform* at = world_.tryGet<Transform>(session.entity);
            const Health* health = world_.tryGet<Health>(session.entity);
            if (at != nullptr && health != nullptr && health->max > 0.0 &&
                !world_.has<Dead>(session.entity)) {
                saved["x"] = at->position.x - kWavesCentre.x;
                saved["y"] = at->position.y - kWavesCentre.y;
                saved["health"] = std::clamp(health->current / health->max, 0.0, 1.0);
            }
            Json mobs = Json::array();
            if (!trial.awaitingWave) {
                Query<TrialMob> standing{world_};
                // Inspect the health of the standing.
                // Callback time O(log fields), space O(1).
                standing.each([&](Entity mob, TrialMob&) {
                    const BodySegment* segment = world_.tryGet<BodySegment>(mob);
                    if (segment != nullptr && !segment->head) return;
                    const Transform* where = world_.tryGet<Transform>(mob);
                    if (where == nullptr || where->realm != trial.realm || world_.has<Dead>(mob)) {
                        return;
                    }
                    const Health* life = world_.tryGet<Health>(mob);
                    Json spot = Json::object();
                    spot["x"] = where->position.x - kWavesCentre.x;
                    spot["y"] = where->position.y - kWavesCentre.y;
                    spot["health"] = life != nullptr && life->max > 0.0
                                         ? std::clamp(life->current / life->max, 0.0, 1.0)
                                         : 1.0;
                    mobs.push(std::move(spot));
                });
            }
            saved["mobs"] = std::move(mobs);
        }
        database_.progress(session.userId).extra[kParkedRunKey] = std::move(saved);
        database_.markDirty();
    }
}

// Prepare the trial chamber.
// Time O(n^2), space O(bytes) (expected).
void GameServer::prepareTrialChamber(TrialRun& trial, double nowMillis, bool playTransition) {
    auto found = sessions_.find(trial.owner);
    if (found == sessions_.end() || !found->second.playing()) return;
    Session& session = found->second;
    clearTrialMobs(trial);
    trial.phase = TrialPhase::Preparing;
    trial.deaths = 0;
    trial.chamberStars = 0;
    trial.killed = 0;
    trial.deathCounted = false;
    trial.awaitingWave = false;
    trial.wave = 0;
    trial.waveCount = trialWaveCount(trial.floor, trial.chamber);
    trial.reviveAtMillis = 0.0;
    trial.nextWaveAtMillis = 0.0;
    trial.chamberStartedMillis = 0.0;
    const int slot = trialRealmIndex(trial.realm);
    if (slot >= 0) {
        terrain_->trialRadii[static_cast<std::size_t>(slot)] = kTrialArenaRadius;
    }
    standUpWaveFlower(session, nowMillis);
    teleportEntity(session.entity, kWavesCentre, playTransition);
    sendTrialState(session, trial);
}

// Spawn the trial chamber.
// Time O(T), space O(S) (including clearTrialMobs() and spawnTrialWave()).
void GameServer::spawnTrialChamber(TrialRun& trial, double nowMillis) {
    auto found = sessions_.find(trial.owner);
    if (found == sessions_.end() || !found->second.playing()) return;
    clearTrialMobs(trial);
    trial.phase = TrialPhase::Active;
    trial.deaths = 0;
    trial.deathCounted = false;
    trial.awaitingWave = false;
    trial.wave = 0;
    trial.killed = 0;
    trial.waveCount = trialWaveCount(trial.floor, trial.chamber);
    trial.reviveAtMillis = 0.0;
    trial.nextWaveAtMillis = 0.0;
    trial.chamberStartedMillis = nowMillis;
    spawnTrialWave(trial, nowMillis);
    sendTrialState(found->second, trial);
}

// Handle a request to start a trial chamber.
// Time O(T), space O(S) (including spawnTrialChamber()).
void GameServer::handleStartTrialChamber(Session& session, ByteReader& reader) {
    const int chamber = reader.u8();
    const auto phase = static_cast<TrialPhase>(reader.u8());
    const int slot = trialRealmIndex(session.trialRealm);
    if (!reader.ok() || slot < 0 || !session.playing()) return;
    TrialRun& trial = trials_[static_cast<std::size_t>(slot)];
    if (trial.owner != session.connection || trial.chamber != chamber || trial.phase != phase) {
        return;
    }
    if (phase == TrialPhase::Preparing) spawnTrialChamber(trial, clockMillis_);
}

// Spawn the trial wave.
// Time O(items * iterations + T), space O(S) (including clearTrialMobs() and spawnMob()).
void GameServer::spawnTrialWave(TrialRun& trial, double nowMillis,
                                const std::vector<TrialMobSpot>* resume) {
    clearTrialMobs(trial);
    trial.awaitingWave = false;
    trial.nextWaveAtMillis = 0.0;
    ++trial.wave;
    const std::uint16_t mob = trial.roster[trial.chamber - 1][trial.wave - 1];
    // The arena is sized for the whole wave, whatever is left of it.
    const int count = trialMobsInWave(trial.floor, trial.chamber, trial.wave);
    const int spawnCount = resume != nullptr ? static_cast<int>(resume->size()) : count;
    const Rarity rarity = trialRarity(trial.floor);
    const double mobRadius = mob == kInvalidIndex ? 0.0
                                                  : content().mobStats(mob, rarity).radius *
                                                        content().mob(mob).maxRandomSize();
    // Keep every mob outside the flower/loadout area, keep simultaneous mobs
    // apart on their ring, and size the chamber from those mobs.
    const double spawnRadius = trialSpawnRadius(mobRadius, count);
    const std::size_t realmSlot = static_cast<std::size_t>(trialRealmIndex(trial.realm));
    double arenaRadius = trialChamberRadius(mobRadius, count);
    if (mob != kInvalidIndex) {
        const MobConfig& config = content().mob(mob);
        if (config.segmentCount > 0 && config.segmentBodyIndex < content().mobCount()) {
            const double bodyRadius = content().mobStats(config.segmentBodyIndex, rarity).radius;
            const double tail =
                config.segmentSpacing(mobRadius, bodyRadius) +
                (config.segmentCount - 1) * config.segmentSpacing(bodyRadius, bodyRadius);
            arenaRadius = std::max(
                arenaRadius, spawnRadius + tail +
                                 bodyRadius * content().mob(config.segmentBodyIndex).maxRandomSize() +
                                 500.0);
        }
    }
    terrain_->trialRadii[realmSlot] = arenaRadius;
    double awayFromPlayer = 0.0;
    if (const auto owner = sessions_.find(trial.owner); owner != sessions_.end()) {
        if (const Transform* flower = world_.tryGet<Transform>(owner->second.entity)) {
            const Vec2 offset = flower->position - kWavesCentre;
            awayFromPlayer = std::atan2(offset.y, offset.x) + kPi;
        }
    }
    const double angularStep =
        count > 1 ? 2.0 * std::asin(std::clamp((mobRadius + 200.0) / spawnRadius, 0.0, 1.0)) : 0.0;
    const double firstAngle = awayFromPlayer - angularStep * (count - 1) * 0.5;
    for (int i = 0; i < spawnCount && mob != kInvalidIndex; ++i) {
        // Lay the wave out on the half of the arena opposite the flower's
        // current position. Later waves remain safe even if the player left
        // the centre after the chamber began. A resumed wave stands where it
        // stood, facing the middle.
        double angle = firstAngle + angularStep * i;
        Vec2 at{kWavesCentre.x + std::cos(angle) * spawnRadius,
                kWavesCentre.y + std::sin(angle) * spawnRadius};
        if (resume != nullptr) {
            const Vec2 offset = (*resume)[static_cast<std::size_t>(i)].offset;
            at = kWavesCentre + offset;
            angle = std::atan2(offset.y, offset.x);
        }
        const Entity spawned = spawning_->spawnMob(world_, *terrain_, content(), mob, rarity, at,
                                                   trial.realm, nowMillis, rng_, true, angle + kPi);
        if (spawned == NULL_ENTITY) continue;
        // A private Trial realm gets the mob's ordinary rarity-scaled health,
        // less the apex balance buffs (trialMobHealthScale). The Waves-only
        // boss multiplier is not applied by spawnMob here.
        const double healthScale = trialMobHealthScale(rarity);
        const double left = resume != nullptr ? (*resume)[static_cast<std::size_t>(i)].health : 1.0;
        // Register the body as a trial mob and adjust its health.
        // Callback time O(1), space O(1).
        const auto enlist = [&](Entity body) {
            world_.add<TrialMob>(body);
            if (Health* health = world_.tryGet<Health>(body); health && healthScale != 1.0) {
                health->max *= healthScale;
                health->current *= healthScale;
            }
            if (Health* health = world_.tryGet<Health>(body); health && resume != nullptr) {
                health->current = health->max * left;
            }
        };
        enlist(spawned);
        Entity segment = spawned;
        while (const auto* link = world_.tryGet<BodySegment>(segment)) {
            segment = link->behind;
            if (segment == NULL_ENTITY) break;
            enlist(segment);
        }
        if (MobAi* ai = world_.tryGet<MobAi>(spawned)) ai->aggroRange = kMobTargetRetainRadius;
    }
}

// Advance the trials.
// Time O(T), space O(S) (including stepTrial()).
void GameServer::stepTrials(double nowMillis) {
    for (TrialRun& trial : trials_) {
        if (trial.phase != TrialPhase::Idle) stepTrial(trial, nowMillis);
    }
}

// Advance the trial.
// Time O(items + mobs + T), space O(S) (expected).
void GameServer::stepTrial(TrialRun& trial, double nowMillis) {
    auto found = sessions_.find(trial.owner);
    if (found == sessions_.end() || !found->second.playing()) {
        clearTrialMobs(trial);
        const int slot = trialRealmIndex(trial.realm);
        if (slot >= 0) terrain_->trialRadii[static_cast<std::size_t>(slot)] = kTrialArenaRadius;
        trial = TrialRun{};
        return;
    }
    Session& session = found->second;
    if (trial.phase != TrialPhase::Active) return;

    const bool dead = world_.has<Dead>(session.entity);
    if (dead && !trial.deathCounted) {
        trial.deathCounted = true;
        ++trial.deaths;
        trial.reviveAtMillis = nowMillis + kTrialReviveMillis;
        if (trialChallenge(trial.floor, trial.chamber) == TrialChallenge::Defeat && trial.deaths >= 4) {
            finishTrial(trial, false, "Four deaths in one chamber.");
            return;
        }
    }
    if (dead && trial.reviveAtMillis > 0.0 && nowMillis >= trial.reviveAtMillis) {
        standUpWaveFlower(session, nowMillis);
        trial.deathCounted = false;
        trial.reviveAtMillis = 0.0;
        if (Transform* at = world_.tryGet<Transform>(session.entity)) at->position = kWavesCentre;
    }

    const double elapsed = (nowMillis - trial.chamberStartedMillis) / 1000.0;
    if (trialChallenge(trial.floor, trial.chamber) == TrialChallenge::Timed &&
        elapsed > trialFailureSeconds(trial.floor, trial.chamber)) {
        finishTrial(trial, false, "The final time limit expired.");
        return;
    }

    if (trial.awaitingWave) {
        if (nowMillis >= trial.nextWaveAtMillis) spawnTrialWave(trial, nowMillis);
        if (nowMillis >= trial.nextStateMillis) {
            trial.nextStateMillis = nowMillis + 200.0;
            sendTrialState(session, trial);
        }
        return;
    }

    int living = 0;
    Query<TrialMob> mobs{world_};
    // Process each mob.
    // Callback time O(1), space O(1).
    mobs.each([&](Entity mob, TrialMob&) {
        const Transform* at = world_.tryGet<Transform>(mob);
        const BodySegment* segment = world_.tryGet<BodySegment>(mob);
        if (segment != nullptr && !segment->head) return;
        if (at != nullptr && at->realm == trial.realm && !world_.has<Dead>(mob)) ++living;
    });
    // A shared-health leech counts once, by its head.
    int before = 0;
    for (int wave = 1; wave < trial.wave; ++wave) {
        before += trialMobsInWave(trial.floor, trial.chamber, wave);
    }
    trial.killed =
        before + std::max(0, trialMobsInWave(trial.floor, trial.chamber, trial.wave) - living);
    if (living == 0) {
        if (trial.wave < trial.waveCount) {
            clearTrialMobs(trial);
            trial.awaitingWave = true;
            trial.nextWaveAtMillis = nowMillis + 1500.0;
            return;
        }
        saveTrialChamber(session, trial,
                         chamberStars(trial.floor, trial.chamber, trial.deaths, elapsed));
        if (trial.chamber >= kTrialChambersPerFloor) {
            finishTrial(trial, true, "Floor cleared!");
            return;
        }
        ++trial.chamber;
        prepareTrialChamber(trial, nowMillis, true);
        return;
    }
    if (nowMillis >= trial.nextStateMillis) {
        trial.nextStateMillis = nowMillis + 200.0;
        sendTrialState(session, trial);
    }
}

// Save the trial chamber.
// Time O(T), space O(S) (including readProgress() and writeProgress()).
void GameServer::saveTrialChamber(Session& session, TrialRun& trial, int stars) {
    PlayerRecord& record = database_.progress(session.userId);
    TrialProgressData progress = readProgress(record, kTrialSeason);
    auto& floor = progress.floors[trial.floor - 1];
    int& best = floor.rooms[trial.chamber - 1];
    best = std::max(best, stars);
    trial.chamberStars = stars;
    trial.stars += stars;
    writeProgress(record, progress);
    database_.markDirty();
    sendTrialProgress(session);
}

// Leave the trial.
// Time O(T), space O(S) (including finishTrial()).
bool GameServer::leaveTrial(Session& session) {
    const int slot = trialRealmIndex(session.trialRealm);
    if (slot < 0) return false;
    TrialRun& trial = trials_[static_cast<std::size_t>(slot)];
    if (trial.phase == TrialPhase::Idle || trial.owner != session.connection) return false;
    finishTrial(trial, false, "Trial abandoned.");
    return true;
}

// Finish the trial.
// Time O(bytes + T), space O(bytes + S) (expected).
void GameServer::finishTrial(TrialRun& trial, bool success, const std::string& reason) {
    auto found = sessions_.find(trial.owner);
    if (found == sessions_.end()) {
        clearTrialMobs(trial);
        trial = TrialRun{};
        return;
    }
    Session& session = found->second;
    const int floor = trial.floor;
    trial.phase = success ? TrialPhase::Complete : TrialPhase::Failed;
    sendTrialState(session, trial);
    if (session.playing()) {
        standUpWaveFlower(session, clockMillis_);
        leaveWorld(session);
    } else {
        abandonTrial(session);
    }

    session.spawnChoice.clear();
    if (net::Connection* connection = listener_.find(session.connection)) {
        const PlayerRecord* record = database_.findProgress(session.userId);
        const int stars =
            record != nullptr ? readProgress(*record, kTrialSeason).floors[floor - 1].bestStars() : 0;
        sendNotice(*connection, success ? net::NoticeSeverity::Good : net::NoticeSeverity::Bad,
                   reason + "  Saved floor score: " + std::to_string(stars) + "/9.");
        sendFullProfile(session, *connection);
        sendTrialProgress(session, connection);
        ByteWriter w;
        w.u8(static_cast<std::uint8_t>(net::ServerMessage::LeftWorld));
        connection->send(w);
    }
}

// Handle the request for the trial reward.
// Time O(bytes + T), space O(bytes + S).
void GameServer::handleClaimTrialReward(Session& session, net::Connection& connection,
                                        ByteReader& reader) {
    const int floor = reader.u8();
    bool ok = false;
    std::uint32_t stars = 0;
    double xp = 0.0;
    std::string petal;
    std::uint32_t petals = 0;
    bool fullBonus = false;
    std::string reason;

    if (!reader.ok() || !session.authenticated() || floor < 1 || floor > kTrialFloorCount) {
        reason = "That Trial Grounds floor is not available.";
    } else {
        PlayerRecord& record = database_.progress(session.userId);
        TrialProgressData progress = readProgress(record, kTrialSeason);
        auto& saved = progress.floors[floor - 1];
        const int cleared = saved.clearedRooms();
        if (!saved.claimable()) {
            reason = "There are no new rewards to claim on this floor.";
        } else {
            petal = trialRewardPetal(floor);
            if (saved.claimedRooms < cleared) {
                // Cumulative shares keep the exact floor total even when a
                // reward cannot be divided evenly into three whole items.
                const int unpaid = cleared - saved.claimedRooms;
                // Get the share.
                // Callback time O(1), space O(1).
                const auto share = [&](int total) {
                    return static_cast<std::uint32_t>(total * cleared / kTrialChambersPerFloor -
                                                      total * saved.claimedRooms /
                                                          kTrialChambersPerFloor);
                };
                stars += share(trialBaseRewardStars(floor));
                xp += trialBaseRewardXp(floor) * unpaid / kTrialChambersPerFloor;
                petals += share(trialBaseRewardPetals(floor));
                saved.claimedRooms = cleared;
            }
            if (saved.earnedBonus() && !saved.claimedBonus) {
                stars += static_cast<std::uint32_t>(trialFullRewardStars(floor));
                xp += trialFullRewardXp(floor);
                petals += static_cast<std::uint32_t>(trialFullRewardPetals(floor));
                fullBonus = true;
                saved.claimedBonus = true;
            }
            record.stars += stars;
            if (petals > 0) {
                record.addItem(trialRewardRarity(floor), std::string("petal_") + petal, petals);
            }
            // A flower in the world holds the live XP and stars, and its
            // record is brought into line with IT every tick: paid only onto
            // the record, the reward was overwritten by the flower's older
            // figures at the next sync. Paid where crafting pays its XP.
            const bool hasBody = !session.eventKit && session.playing() &&
                                 world_.isAlive(session.entity) &&
                                 world_.has<PlayerProgress>(session.entity);
            if (hasBody) {
                for (const Entity body : bodiesOf(session)) {
                    if (body == NULL_ENTITY || !world_.isAlive(body)) continue;
                    if (PlayerProgress* live = world_.tryGet<PlayerProgress>(body))
                        live->stars = record.stars;
                }
                // A flower in the maze is on the maze's own track; this XP
                // belongs to the outside one, which no body is holding.
                if (xp > 0.0 && session.realm == Realm::Maze) {
                    record.totalXp += xp;
                } else if (xp > 0.0) {
                    if (!world_.has<Dead>(session.entity)) {
                        CombatSystem::grantXp(world_, session.entity, xp);
                    } else {
                        PlayerProgress& live = world_.get<PlayerProgress>(session.entity);
                        live.totalXp += xp;
                        live.level = levelFromTotalXp(live.totalXp).level;
                    }
                }
                persistPlayer(session);
            } else {
                record.totalXp += xp;
            }
            writeProgress(record, progress);
            database_.markDirty();
            ok = true;
        }
    }

    ByteWriter response;
    response.u8(static_cast<std::uint8_t>(net::ServerMessage::TrialRewardClaimed));
    response.u8(ok ? 1 : 0);
    response.u8(static_cast<std::uint8_t>(std::clamp(floor, 0, kTrialFloorCount)));
    response.u32(stars);
    response.f64(xp);
    response.str(petal);
    response.u32(petals);
    response.u8(fullBonus ? 1 : 0);
    response.str(reason);
    connection.send(response);
    if (ok) sendFullProfile(session, connection);
    sendTrialProgress(session, &connection);
}

// Abandon the trial.
// Time O(n^2), space O(1).
void GameServer::abandonTrial(Session& session) {
    const int slot = trialRealmIndex(session.trialRealm);
    if (slot < 0) return;
    TrialRun& trial = trials_[static_cast<std::size_t>(slot)];
    if (trial.phase == TrialPhase::Idle || trial.owner != session.connection) return;
    clearTrialMobs(trial);
    trial = TrialRun{};
    session.trialFloor = 0;
    session.trialRealm = Realm::Overworld;
    terrain_->trialRadii[static_cast<std::size_t>(slot)] = kTrialArenaRadius;
}

// Clear the trial mobs.
// Time O(n^2), space O(1).
void GameServer::clearTrialMobs(TrialRun& trial) {
    // Every wild mob in the chamber, not only the TrialMob roster: what the
    // roster made of itself -- a pharaoh beetle's mummies -- goes with it.
    // A flower's own pets stay with the flower.
    std::vector<Entity> remove;
    Query<MobTag> mobs{world_};
    mobs.without<Pet>();
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity entity, MobTag&) {
        const Transform* at = world_.tryGet<Transform>(entity);
        if (at != nullptr && at->realm == trial.realm) remove.push_back(entity);
    });
    for (Entity entity : remove)
        destroyBody(entity);
}

// Send the trial state.
// Time O(connections + bytes + frames), space O(bytes).
void GameServer::sendTrialState(Session& session, const TrialRun& trial) {
    net::Connection* connection = listener_.find(session.connection);
    if (connection == nullptr) return;
    const double now = clockMillis_;
    // Not `> 0`: a chamber resumed after a restart started before this
    // process's clock did, so its start is below zero.
    const double elapsed = trial.chamberStartedMillis != 0.0
                               ? std::max(0.0, (now - trial.chamberStartedMillis) / 1000.0)
                               : 0.0;
    const double revive = trial.reviveAtMillis > now ? (trial.reviveAtMillis - now) / 1000.0 : 0.0;
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::TrialState));
    w.u8(static_cast<std::uint8_t>(trial.phase));
    w.u8(static_cast<std::uint8_t>(trial.floor));
    w.u8(static_cast<std::uint8_t>(trial.chamber));
    w.u8(static_cast<std::uint8_t>(trialChallenge(trial.floor, trial.chamber)));
    w.u8(static_cast<std::uint8_t>(trial.stars));
    w.u8(static_cast<std::uint8_t>(trial.deaths));
    w.u8(static_cast<std::uint8_t>(trial.biome));
    w.u8(static_cast<std::uint8_t>(trial.buff));
    w.f32(static_cast<float>(elapsed));
    w.f32(static_cast<float>(trialThreeStarSeconds(trial.floor, trial.chamber)));
    w.f32(static_cast<float>(trialFailureSeconds(trial.floor, trial.chamber)));
    w.f32(static_cast<float>(revive));
    const int slot = trialRealmIndex(trial.realm);
    const double radius =
        slot >= 0 ? terrain_->trialRadii[static_cast<std::size_t>(slot)] : kTrialArenaRadius;
    w.f32(static_cast<float>(radius));
    w.u8(static_cast<std::uint8_t>(std::clamp(trial.killed, 0, 255)));
    w.u8(static_cast<std::uint8_t>(std::clamp(trialMobCount(trial.floor, trial.chamber), 0, 255)));
    w.u8(static_cast<std::uint8_t>(trial.chamberStars));
    connection->send(w);
}

} // namespace flix
