// The wave survival mode's server half: the rift that leads to it, the flowers
// in it and the mobs it spawns. The rules are in shared/game/waves.h.
//
// One game at a time, on one disc, because one rift is what an admin opens.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>

#include "server/game_server.h"
#include "server/systems/movement.h"
#include "server/systems/spawning.h"
#include "server/text.h"
#include "shared/game/config.h"

namespace flix {
namespace {

// A portal is a pad of the default size: florr draws a warp at radius 100.
constexpr double kRiftRadius = kTeleporterArtRadius;
// Opened in front of the admin rather than under them, or the one typing the
// command would be through it a second later.
constexpr double kRiftOffset = 450.0;
constexpr double kRiftOffsetJitter = 100.0;
constexpr double kWaveSurveyMillis = 200.0;
// player_dead_camera.go: how long a dead flower waits between targets.
constexpr double kWaveSpectateSwitchMillis = 500.0;
constexpr int kWaveMaxCatchUpSteps = 8;
// The wire's u16, which is also as far as startNextWave counts.
constexpr int kWaveMaxStartWave = std::numeric_limits<
    int>::max(); // nobody would ever get to max, giving 1b stars if you manage to do it :)
constexpr std::size_t kWaveMaxIconGroups = 64;

// The hourly rift (user, 2026-11-13): at the top of every wall-clock hour with
// no game of waves open, one chance in five of a rift. It opens in a biome
// drawn evenly from every authored map that grows mobs -- not the Infinite
// realm and not the maze (user, 2026-12-12) -- in that map's common zone, its
// easiest spawn band, and its waves are that biome's.
constexpr double kHourlyRiftChance = 0.2;
constexpr std::int64_t kHourMillis = 60 * 60 * 1000;
// The process that rolls, in a sharded game: the one hosting the garden, so
// one hour has one roll however many shards there are.
constexpr const char* kHourlyRiftRollerMapId = "garden";
constexpr int kHourlyRiftStartWave = 1;

// `ant_hell` -> `Ant Hell`, for a map the picker has no label for.
// Get the readable ID.
// Time O(bytes), space O(bytes).
std::string readableId(const std::string& id) {
    std::string out;
    bool boundary = true;
    for (const char c : id) {
        if (c == '_' || c == '-') {
            out += ' ';
            boundary = true;
            continue;
        }
        out += boundary ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c;
        boundary = false;
    }
    return out;
}

// Read the wave number.
// Time O(1), space O(1).
bool readWaveNumber(const std::string& word, int& out) {
    const auto parsed = std::from_chars(word.data(), word.data() + word.size(), out);
    return parsed.ec == std::errc{} && parsed.ptr == word.data() + word.size() && out >= 1 &&
           out <= kWaveMaxStartWave;
}

} // namespace

// ---------------------------------------------------------------------------
// The console
// ---------------------------------------------------------------------------

// Run the start waves command.
// Time O(bytes + T), space O(bytes + S).
void GameServer::runStartWavesCommand(Session& admin, net::Connection& connection,
                                      const std::vector<std::string>& args) {
    // Append the next result.
    // Callback time O(bytes + frames), space O(bytes).
    const auto out = [&](const std::string& s) { sendSystem(connection, escapedMarkup(s)); };
    std::string biomes;
    for (const WaveBiomeInfo& info : kWaveBiomes)
        biomes += (biomes.empty() ? "" : "|") + std::string(info.id);
    const std::string usage = "Usage: start_waves [" + biomes + "] [starting wave]";
    if (args.size() > 2) {
        out(usage);
        return;
    }
    WaveBiome biome = WaveBiome::Garden;
    bool biomeGiven = false;
    int startWave = 1;
    std::size_t next = 0;
    if (next < args.size() && waveBiomeNamed(lowerCase(args[next]), biome)) {
        biomeGiven = true;
        ++next;
    }
    if (next < args.size() && !readWaveNumber(args[next++], startWave)) {
        out(usage);
        return;
    }
    if (next != args.size()) {
        out(usage);
        return;
    }

    if (waves_.phase == WavePhase::Open || waves_.phase == WavePhase::Playing) {
        out("A rift is already open. /admin stop_waves closes it.");
        return;
    }
    if (!admin.playing() || !world_.isAlive(admin.entity) || world_.has<Dead>(admin.entity)) {
        out("Join the world first: a rift opens in front of you.");
        return;
    }
    const Transform& at = world_.get<Transform>(admin.entity);
    // On an authored map, where a flower's way back is simply the map it came
    // from. The ring, the maze and a hosted game each run on an account of
    // their own, and what walking out mid-run means is theirs to say.
    if (!isWorldRealm(at.realm) || at.realm == kAdminArenaRealm) {
        out("A rift can only open on a map, not in the PVP arena, the maze or a hosted game.");
        return;
    }
    const Realm realm = at.realm;
    // Named or not, the waves are the biome's whose map the rift opens on.
    if (!biomeGiven) biome = waveBiomeOfRealm(realm);
    const Vec2 ahead{at.position.x + std::cos(at.angle) * kRiftOffset,
                     at.position.y + std::sin(at.angle) * kRiftOffset};
    openRift(biome, startWave, realm, terrain_->findOpenSpawn(rng_, ahead, kRiftOffsetJitter, realm),
             admin.username);
}

// Open the rift.
// Time O(bytes + T), space O(bytes + S).
void GameServer::openRift(WaveBiome biome, int startWave, Realm realm, Vec2 at, const std::string& by) {
    waves_ = WaveRun{};
    waves_.phase = WavePhase::Open;
    waves_.biome = biome;
    waves_.startWave = startWave;
    waves_.wave = startWave;
    waves_.riftOpen = true;
    waves_.riftRealm = realm;
    waves_.riftPosition = at;

    const std::string place = riftPlaceLabel(realm);
    std::printf("[waves] %s opened a %s rift at wave %d in %s (%.0f, %.0f)\n", by.c_str(),
                waveBiomeInfo(biome).id, startWave, place.c_str(), at.x, at.y);
    broadcastRiftState();
    broadcastChat(net::ChatChannel::System, "",
                  "<b style=\"color: #555555;\">A Mysterious rift has opened in the " +
                      escapedMarkup(place) + "!</b>");
}

// Format the rift place label.
// Time O(bytes + T), space O(bytes + S).
std::string GameServer::riftPlaceLabel(Realm realm) const {
    // What the picker calls the map: "Garden", "Ant Hell", "Prestige Desert".
    const std::string biome = biomeOfRealm(realm);
    std::string label = biomeLabel(biome);
    if (const MapData* map = worldMaps_.forRealm(realm); map != nullptr && label == biome) {
        // Nothing in the picker has this map's name (the pyramid, reached by
        // pad, or a dungeon copy): its own caption, or its id made readable.
        label = !map->displayName().empty() ? map->displayName() : readableId(map->templateId());
    }
    return label.empty() ? std::string("world") : label;
}

// Get the wave biome of realm.
// Time O(bytes), space O(bytes).
WaveBiome GameServer::waveBiomeOfRealm(Realm realm) const {
    // A map grows its biome's mobs, and a rift on it sends that biome's waves.
    // A map with no wave table of its own -- the ant hell, whose ants are the
    // garden's -- sends the garden's.
    WaveBiome biome = WaveBiome::Garden;
    if (const MapData* map = worldMaps_.forRealm(realm)) {
        if (!waveBiomeNamed(lowerCase(map->biome()), biome) &&
            !waveBiomeNamed(lowerCase(map->templateId()), biome)) {
            biome = WaveBiome::Garden;
        }
    }
    return biome;
}

// Get the hourly rift realms.
// Time O(maps * bytes + maps * elements), space O(maps) (amortized).
std::vector<Realm> GameServer::hourlyRiftRealms() const {
    // Every authored map that grows mobs: a biome. Not the Infinite realm,
    // whose world is generated rather than drawn; not a prestige twin, which
    // most flowers cannot enter; not a dungeon copy, the trial room or any
    // other map with no spawn band. The maze, the arenas and the trials are
    // not maps at all. A door the picker does not offer still counts: the
    // pyramid is reached by pad, and is a biome all the same.
    std::vector<Realm> realms;
    for (int slot = 0; slot < worldMaps_.count(); ++slot) {
        const Realm realm = worldRealm(slot);
        if (realm == kAdminArenaRealm || !hosted_.hosts(realm)) continue;
        const MapData* map = worldMaps_.forRealm(realm);
        if (map == nullptr || map->prestige() || map->endless() != nullptr) continue;
        if (map->id() != map->templateId()) continue;
        const bool grows =
            // Select spawn bands that can hold groups of mobs.
            // Callback time O(1), space O(1).
            std::any_of(map->elements().begin(), map->elements().end(), [](const MapElement& element) {
                return element.isSpawnBand() && !element.isSingularBand() && element.difficulty >= 0.0;
            });
        if (grows) realms.push_back(realm);
    }
    return realms;
}

// Advance the hourly rift.
// Time O(bytes + T), space O(bytes + S) (including realmOfId() and openHourlyRift()).
void GameServer::stepHourlyRift() {
    if (!config_.hourlyRifts) return;
    const std::int64_t hour = database_.nowMillis() / kHourMillis;
    // The first tick, or a wall clock set back: this hour has had its turn.
    if (riftHour_ < 0 || hour < riftHour_) {
        riftHour_ = hour;
        return;
    }
    if (hour == riftHour_) return;
    // One roll however many hours turned since the last tick: a server that
    // stalled over two of them is not owed two rifts.
    riftHour_ = hour;
    if (waves_.phase != WavePhase::Idle) return;
    bool found = false;
    const Realm roller = worldMaps_.realmOfId(kHourlyRiftRollerMapId, found);
    if (found && !hosted_.hosts(roller)) return;
    if (!(rng_.unit() < kHourlyRiftChance)) return;
    if (!openHourlyRift()) {
        std::printf("[waves] the hourly rift found no common ground to open on\n");
    }
}

// Open the hourly rift.
// Time O(n^2 + T), space O(iterations * elements + S) (amortized).
bool GameServer::openHourlyRift() {
    std::vector<Realm> realms = hourlyRiftRealms();
    // A biome whose map has no ground to open on is passed over for the next.
    while (!realms.empty()) {
        const std::size_t pick = rng_.below(static_cast<std::uint32_t>(realms.size()));
        const Realm realm = realms[pick];
        realms.erase(realms.begin() + static_cast<std::ptrdiff_t>(pick));
        const MapData* map = worldMaps_.forRealm(realm);
        if (map == nullptr) continue;
        // The common zone: the map's easiest band, which on every map drawn so
        // far is its difficulty-0 one. Weighted by area, so a zone drawn in
        // pieces is one zone.
        double easiest = std::numeric_limits<double>::infinity();
        for (const MapElement& element : map->elements()) {
            if (!element.isSpawnBand() || element.isSingularBand()) continue;
            if (element.difficulty >= 0.0) easiest = std::min(easiest, element.difficulty);
        }
        if (!std::isfinite(easiest)) continue;
        std::vector<const MapElement*> common;
        double total = 0.0;
        for (const MapElement& element : map->elements()) {
            if (!element.isSpawnBand() || element.isSingularBand()) continue;
            if (element.difficulty != easiest) continue;
            common.push_back(&element);
            total += element.area();
        }
        if (common.empty() || !(total > 0.0)) continue;
        constexpr int kAttempts = 20;
        for (int attempt = 0; attempt < kAttempts; ++attempt) {
            double roll = rng_.unit() * total;
            const MapElement* zone = common.back();
            for (const MapElement* candidate : common) {
                roll -= candidate->area();
                if (roll < 0.0) {
                    zone = candidate;
                    break;
                }
            }
            Vec2 at;
            if (!map->spawnInElement(*zone, rng_, *terrain_, at)) continue;
            openRift(waveBiomeOfRealm(realm), kHourlyRiftStartWave, realm, at, "the hour");
            return true;
        }
    }
    return false;
}

// Run the stop waves command.
// Time O(bytes + T), space O(S).
void GameServer::runStopWavesCommand(Session& admin, net::Connection& connection) {
    // Append the next result.
    // Callback time O(bytes + frames), space O(bytes).
    const auto out = [&](const std::string& s) { sendSystem(connection, escapedMarkup(s)); };
    if (waves_.phase == WavePhase::Idle) {
        out("No rift is open.");
        return;
    }
    std::printf("[waves] %s closed the rift at wave %d\n", admin.username.c_str(), waves_.wave);
    closeWaves();
    out("The rift is closed.");
}

// ---------------------------------------------------------------------------
// The rift
// ---------------------------------------------------------------------------

// Advance the rift portal.
// Time O(sessions + items + T), space O(sessions + S) (including stepCollide() and enterWaves()).
void GameServer::stepRiftPortal(double nowMillis, double dt) {
    if (!waves_.riftOpen) return;
    const double suction = kTeleporterSuctionRadius * kRiftRadius / kTeleporterArtRadius;
    const double reach = kTeleporterRadius * kRiftRadius / kTeleporterArtRadius;

    std::vector<net::ConnectionId> entering;
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (!session.playing() || session.realm != waves_.riftRealm) continue;
        const Entity body = session.entity;
        if (!world_.isAlive(body) || world_.has<Dead>(body)) continue;
        // ensure() can move the flower to another archetype, so it comes first.
        TeleporterState& state = world_.ensure<TeleporterState>(body);
        Transform* transform = world_.tryGet<Transform>(body);
        if (transform == nullptr || transform->realm != waves_.riftRealm) {
            state.chargingRift = false;
            session.riftChargeSinceMillis = 0;
            continue;
        }
        const Vec2 offset = transform->position - waves_.riftPosition;
        const double distance = offset.length();
        const bool onCooldown = nowMillis < state.cooldownUntilMillis;

        if (distance <= suction && !onCooldown && distance > 0.0) {
            // As a pad pulls. Through the wall resolver, though, where a pad's
            // pull is committed raw: a pad is authored on open ground, and a
            // rift is wherever the admin happened to be facing.
            const double pull = kTeleporterSuctionForce * (1.0 - distance / suction) * dt;
            const Body* shape = world_.tryGet<Body>(body);
            stepCollide(*terrain_, transform->realm, transform->position, offset * (-pull / distance),
                        shape ? shape->radius : kPlayerBaseRadius, 1.0, true, true);
        }
        if (distance > reach) {
            state.chargingRift = false;
            session.riftChargeSinceMillis = 0;
            continue;
        }
        state.chargingRift = true;
        if (session.riftChargeSinceMillis <= 0.0) session.riftChargeSinceMillis = nowMillis;
        if (!onCooldown && nowMillis - session.riftChargeSinceMillis >= kTeleporterDwellMillis) {
            entering.push_back(entry.first);
        }
    }
    for (const net::ConnectionId id : entering) {
        const auto found = sessions_.find(id);
        if (found != sessions_.end()) enterWaves(found->second, nowMillis);
    }
}

// Stop the charging rift.
// Time O(sessions), space O(1).
void GameServer::stopChargingRift() {
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        session.riftChargeSinceMillis = 0;
        if (!session.playing()) continue;
        if (TeleporterState* state = world_.tryGet<TeleporterState>(session.entity)) {
            state->chargingRift = false;
        }
    }
}

// Enter the waves.
// Time O(T), space O(S) (including persistPlayer() and endControlOf()).
void GameServer::enterWaves(Session& session, double nowMillis) {
    const Entity body = session.entity;
    const Transform before = world_.get<Transform>(body);
    session.wavesHasReturn = true;
    session.wavesReturnRealm = before.realm;
    session.wavesReturnPosition = before.position;
    session.riftChargeSinceMillis = 0;
    session.waveSpectating = NULL_ENTITY;
    if (TeleporterState* state = world_.tryGet<TeleporterState>(body)) state->chargingRift = false;
    persistPlayer(session);
    endControlOf(session, "went through a rift", false);
    endSplit(session, clockMillis_, false);

    // The first flower through starts the clock.
    if (waves_.phase == WavePhase::Open) {
        waves_.phase = WavePhase::Playing;
        waves_.wave = waves_.startWave;
        waves_.timer = 0.0;
        waves_.redTimer = 0.0;
        waves_.red = false;
        waves_.stepCarryMillis = 0.0;
        waves_.spawner.next(waves_.biome, waves_.wave, rng_);
        terrain_->wavesRadius = waveRadius(waves_.wave);
    }

    // Wave_pool Start: anywhere from halfway out to the edge.
    const double angle = rng_.unit() * kTau;
    const double reach = (0.5 * rng_.unit() + 0.5) * terrain_->wavesRadius;
    const Vec2 arrival = terrain_->clampInside(
        {kWavesCentre.x + std::cos(angle) * reach, kWavesCentre.y + std::sin(angle) * reach},
        kPlayerBaseRadius, kWavesRealm);
    moveEntityToRealm(session.entity, kWavesRealm, arrival);
    // Mobs were spawned clear of the flowers already here, not of this one.
    if (Health* health = world_.tryGet<Health>(session.entity)) {
        health->invulnerableUntilMillis = nowMillis + kRespawnInvulnerabilitySeconds * 1000.0;
    }
    sendWaveState(session);
}

// Leave the waves.
// Time O(T), space O(S) (including standUpWaveFlower() and spawnRealmFor()).
void GameServer::leaveWaves(Session& session, double nowMillis) {
    if (!session.playing() || !world_.isAlive(session.entity)) return;
    standUpWaveFlower(session, nowMillis);
    const Realm home = session.wavesHasReturn ? session.wavesReturnRealm : spawnRealmFor(session);
    const Vec2 around =
        session.wavesHasReturn ? session.wavesReturnPosition : terrain_->spawnPoint(home);
    session.wavesHasReturn = false;
    session.waveSpectating = NULL_ENTITY;
    moveEntityToRealm(session.entity, home, terrain_->findOpenSpawn(rng_, around, 0.0, home));
}

// ---------------------------------------------------------------------------
// The game
// ---------------------------------------------------------------------------

// Update the stand up wave flower.
// Time O(n), space O(bytes).
void GameServer::standUpWaveFlower(Session& session, double nowMillis) {
    const Entity body = session.entity;
    if (!world_.has<Dead>(body)) return;
    if (Health* health = world_.tryGet<Health>(body)) {
        health->current = health->max;
        health->invulnerableUntilMillis = nowMillis + kRespawnInvulnerabilitySeconds * 1000.0;
    }
    // A bandage's lock on being raised is against a yggdrasil, not a new wave.
    if (world_.has<Unrevivable>(body)) world_.remove<Unrevivable>(body);
    world_.remove<Dead>(body);
    session.waveSpectating = NULL_ENTITY;
    session.waveSpectateSinceMillis = 0;
    onPlayerRevived(body, NULL_ENTITY);
}

// Update the revive wave flowers.
// Time O(sessions * n), space O(sessions + bytes) (amortized).
void GameServer::reviveWaveFlowers(double nowMillis) {
    std::vector<Vec2> standing;
    std::vector<Session*> fallen;
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (!session.playing() || session.realm != kWavesRealm) continue;
        if (!world_.isAlive(session.entity)) continue;
        if (world_.has<Dead>(session.entity)) {
            fallen.push_back(&session);
        } else if (const Transform* at = world_.tryGet<Transform>(session.entity)) {
            standing.push_back(at->position);
        }
    }
    // RevivePlayer: nobody up is nobody to get up beside, and the survey is about
    // to call it game over.
    if (standing.empty()) return;
    for (Session* session : fallen) {
        standUpWaveFlower(*session, nowMillis);
        const Vec2 beside = standing[rng_.below(static_cast<std::uint32_t>(standing.size()))];
        const double angle = rng_.unit() * kTau;
        const double reach = (0.5 * rng_.unit() + 0.5) * kWaveReviveDistance;
        if (Transform* at = world_.tryGet<Transform>(session->entity)) {
            at->position = terrain_->clampInside(
                {beside.x + std::cos(angle) * reach, beside.y + std::sin(angle) * reach},
                kPlayerBaseRadius, kWavesRealm);
        }
    }
}

// Spawn the wave mob.
// Time O(n + T), space O(bytes + sessions + S) (including mobIndex() and spawnMob()).
void GameServer::spawnWaveMob(const WaveMob& mob, double nowMillis) {
    const std::uint16_t index = content().mobIndex(mob.id);
    if (index == kInvalidIndex) return;
    // GetRandomSafeCoordinate: a point clear of every living flower, and no mob
    // at all when a hundred tries find none. Clear of the mob's own body too,
    // which flooooio's mythics were small enough to leave out and a super is not.
    const double reach = content().mobStats(index, mob.rarity).radius;
    constexpr int kAttempts = 100;
    std::vector<std::pair<Vec2, double>> flowers;
    for (const auto& entry : sessions_) {
        const Session& session = entry.second;
        if (!session.playing() || session.realm != kWavesRealm) continue;
        if (!world_.isAlive(session.entity) || world_.has<Dead>(session.entity)) continue;
        const Transform* at = world_.tryGet<Transform>(session.entity);
        const Body* body = world_.tryGet<Body>(session.entity);
        if (at != nullptr) {
            flowers.push_back({at->position, body != nullptr ? body->radius : kPlayerBaseRadius});
        }
    }
    const double inside = std::max(0.0, terrain_->wavesRadius - kWaveSpawnSafety);
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        // Evenly over the disc's area (the square root), where flooooio's,
        // uniform in distance, crowds the middle.
        const double heading = rng_.unit() * kTau;
        const double out = std::sqrt(rng_.unit()) * inside;
        const Vec2 spot{kWavesCentre.x + std::cos(heading) * out,
                        kWavesCentre.y + std::sin(heading) * out};
        // Check whether the entry matches.
        // Callback time O(1), space O(1).
        const bool clear = std::none_of(flowers.begin(), flowers.end(), [&](const auto& flower) {
            const double gap = kWaveSpawnSafety + flower.second + reach;
            return distanceSq(spot, flower.first) < gap * gap;
        });
        if (!clear) continue;
        const Entity spawned = spawning_->spawnMob(world_, *terrain_, content(), index, mob.rarity,
                                                   spot, kWavesRealm, nowMillis, rng_);
        if (spawned != NULL_ENTITY) {
            // flooooio's hostile mobs notice a flower 2000 away, which on its
            // 1500 disc is all of it. The disc grows here, and a mob that only
            // looked as far as it does in the wild would wander the far side
            // for the rest of the wave. So it sees as far as any mob ever does.
            if (MobAi* ai = world_.tryGet<MobAi>(spawned);
                ai != nullptr && ai->kind == AiKind::Hostile) {
                ai->aggroRange = std::max(ai->aggroRange, kMobTargetRetainRadius);
            }
            ++waves_.mobs;
            waves_.bodyArea += kPi * reach * reach;
            waves_.spawnedSinceSurvey = true;
        }
        return;
    }
}

// Start next wave.
// Time O(sessions * n), space O(sessions + bytes).
void GameServer::startNextWave(double nowMillis) {
    reviveWaveFlowers(nowMillis);
    waves_.red = false;
    waves_.redTimer = 0.0;
    waves_.timer = 0.0;
    waves_.wave = waves_.wave + 1;
    waves_.spawner.next(waves_.biome, waves_.wave, rng_);
    // Out from the middle, so whatever stood at the old edge stands where it
    // was; the client eases its own edge out after it.
    terrain_->wavesRadius = waveRadius(waves_.wave);
}

// Advance the wave clock.
// Time O(waves + T), space O(S).
void GameServer::stepWaveClock(double nowMillis) {
    // A full disc holds the spawner where it is rather than dropping what it
    // would have placed: the wave's mobs are owed, and come once there is room.
    const bool full = waves_.bodyArea >= kWaveMaxBodyArea || waves_.mobs >= kWaveMaxMobs;
    if (!waves_.red && !full) {
        waves_.spawner.step(waves_.biome, waves_.wave, rng_, waves_.due);
        for (const WaveMob& mob : waves_.due)
            spawnWaveMob(mob, nowMillis);
    }
    // The count is only trusted once it has seen the last spawn: spawning adds
    // one to it, and a centipede is ten bodies.
    if (waves_.spawner.finished() && !waves_.spawnedSinceSurvey &&
        waves_.mobs <= kWaveClearedMobCount) {
        startNextWave(nowMillis);
        return;
    }
    const double step = 1.0 / kWaveStepsPerSecond;
    const double length = waveLength(waves_.wave);
    if (waves_.timer < length) {
        waves_.timer = std::min(length, waves_.timer + step);
        return;
    }
    if (waves_.redTimer < length && waves_.mobs > kWaveRedMobCount) {
        // Red spawns nothing, so the wave is what is on the disc now, and
        // clearing it ends the wave as clearing any other does.
        if (!waves_.red) waves_.spawner.forfeit();
        waves_.red = true;
        waves_.redTimer = std::min(length, waves_.redTimer + step);
        return;
    }
    startNextWave(nowMillis);
}

// Spectate the waves.
// Time O(sessions * entities), space O(1).
void GameServer::spectateWaves(double nowMillis) {
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (!session.playing() || session.realm != kWavesRealm) continue;
        const Entity body = session.entity;
        if (!world_.isAlive(body) || !world_.has<Dead>(body)) continue;

        // Check the target gone.
        // Callback time O(1), space O(1).
        const auto targetGone = [&] {
            return session.waveSpectating == NULL_ENTITY || !world_.isAlive(session.waveSpectating) ||
                   world_.has<Dead>(session.waveSpectating) ||
                   world_.tryGet<Transform>(session.waveSpectating) == nullptr ||
                   world_.get<Transform>(session.waveSpectating).realm != kWavesRealm;
        };
        if (targetGone()) {
            if (session.waveSpectating != NULL_ENTITY || session.waveSpectateSinceMillis <= 0.0) {
                session.waveSpectating = NULL_ENTITY;
                session.waveSpectateSinceMillis = nowMillis;
                continue;
            }
            if (nowMillis - session.waveSpectateSinceMillis < kWaveSpectateSwitchMillis) continue;
            // The nearest enemy or flower still up: FindNearestEntity over
            // findCameraTargets. A plain walk, and only while looking for one.
            const Vec2 from = world_.get<Transform>(body).position;
            double best = std::numeric_limits<double>::infinity();
            Query<Transform, Body> everything{world_};
            everything.without<Dead, ProjectileTag>();
            // Process each body.
            // Callback time O(1), space O(1).
            everything.each([&](Entity e, Transform& at, Body&) {
                if (at.realm != kWavesRealm || e == body) return;
                const bool flower = world_.has<PlayerTag>(e);
                const bool enemy = world_.has<MobTag>(e) && !world_.has<Pet>(e);
                if (!flower && !enemy) return;
                const double d = distanceSq(at.position, from);
                if (d < best) {
                    best = d;
                    session.waveSpectating = e;
                }
            });
            session.waveSpectateSinceMillis = nowMillis;
            if (targetGone()) continue;
        }
        world_.get<Transform>(body).position = world_.get<Transform>(session.waveSpectating).position;
    }
}

// Survey the waves.
// Time O(n^2 + T), space O(n + S) (amortized).
void GameServer::surveyWaves(double nowMillis) {
    (void)nowMillis;
    // What is left on the disc: the red clock's question, and the HUD's icons.
    int mobs = 0;
    double area = 0.0;
    std::map<std::pair<std::uint16_t, std::uint8_t>, std::uint16_t> groups;
    Query<MobTag, Transform, MobType, Body> enemies{world_};
    enemies.without<Dead, Pet>();
    // Count matching enemies.
    // Callback time O(log items), space O(1).
    enemies.each([&](Entity, MobTag&, Transform& at, MobType& type, Body& body) {
        if (at.realm != kWavesRealm) return;
        ++mobs;
        area += kPi * body.radius * body.radius;
        // A chain is one animal on the HUD, and its head stands for it.
        if (content().mob(type.configIndex).chainBody) return;
        auto& count = groups[{type.configIndex, static_cast<std::uint8_t>(type.rarity)}];
        // Saturates at the wire's u16 rather than wrapping to 0; not a cap on
        // the mobs, only on the number the HUD can show.
        if (count < std::numeric_limits<std::uint16_t>::max()) ++count;
    });
    waves_.mobs = mobs;
    waves_.bodyArea = area;
    waves_.spawnedSinceSurvey = false;
    waves_.groups.clear();
    for (const auto& group : groups) {
        if (waves_.groups.size() >= kWaveMaxIconGroups) break;
        waves_.groups.push_back({group.first.first, group.first.second, group.second});
    }

    int inside = 0;
    int standing = 0;
    for (const auto& entry : sessions_) {
        const Session& session = entry.second;
        if (!session.playing() || session.realm != kWavesRealm) continue;
        ++inside;
        if (world_.isAlive(session.entity) && !world_.has<Dead>(session.entity)) ++standing;
    }

    if (inside == 0) {
        if (waves_.phase == WavePhase::Playing) {
            // Everybody walked out. One flower leaving must not take an admin's
            // rift away from everyone still on their way to it, so it stays open
            // and the game starts over for whoever comes through next.
            clearWaveRealm();
            waves_.spawner = WaveSpawner{};
            waves_.phase = WavePhase::Open;
            waves_.wave = waves_.startWave;
            waves_.timer = 0.0;
            waves_.redTimer = 0.0;
            waves_.red = false;
        }
        return;
    }
    if (waves_.phase == WavePhase::Playing && standing == 0) {
        // Nobody standing: the game is over and the room closes, everyone back
        // where they went in. The disc is cleared and the rift goes with it.
        const int reached = waves_.wave;
        std::vector<net::ConnectionId> players;
        for (const auto& entry : sessions_) {
            if (entry.second.playingIn(kWavesRealm)) {
                players.push_back(entry.first);
            }
        }
        std::printf("[waves] game over at wave %d\n", reached);
        closeWaves();
        for (const net::ConnectionId id : players) {
            if (net::Connection* connection = listener_.find(id)) {
                sendSystem(*connection, "Game over! You reached wave " + std::to_string(reached) +
                                            ". The rift has closed.");
            }
        }
        return;
    }
    for (auto& entry : sessions_) {
        if (entry.second.playingIn(kWavesRealm)) {
            sendWaveState(entry.second);
        }
    }
}

// Advance the waves.
// Time O(steps + T), space O(S).
void GameServer::stepWaves(double nowMillis) {
    stepHourlyRift();
    if (waves_.phase == WavePhase::Idle) return;
    const double elapsed =
        waves_.lastTickMillis >= 0.0 ? std::clamp(nowMillis - waves_.lastTickMillis, 0.0, 1000.0) : 0.0;
    waves_.lastTickMillis = nowMillis;

    stepRiftPortal(nowMillis, elapsed / 1000.0);
    spectateWaves(nowMillis);
    if (waves_.phase == WavePhase::Playing) {
        waves_.stepCarryMillis += elapsed;
        int steps = 0;
        while (waves_.stepCarryMillis >= kWaveStepMillis && steps < kWaveMaxCatchUpSteps) {
            waves_.stepCarryMillis -= kWaveStepMillis;
            stepWaveClock(nowMillis);
            ++steps;
        }
        // Behind by more than the catch-up allows is lost, not owed.
        if (steps == kWaveMaxCatchUpSteps) waves_.stepCarryMillis = 0.0;
    }
    if (nowMillis >= waves_.nextSurveyMillis) {
        waves_.nextSurveyMillis = nowMillis + kWaveSurveyMillis;
        surveyWaves(nowMillis);
    }
}

// Clear the wave realm.
// Time O(entities * n), space O(1).
void GameServer::clearWaveRealm() {
    std::vector<Entity> remove;
    Query<Transform> everything{world_};
    // Collect matching entities.
    // Callback time O(1), space O(1) (amortized).
    everything.each([&](Entity e, Transform& at) {
        if (at.realm != kWavesRealm || world_.has<PlayerTag>(e) || world_.has<Pet>(e) ||
            world_.has<PetalInstance>(e)) {
            return;
        }
        remove.push_back(e);
    });
    for (const Entity e : remove)
        destroyBody(e);
}

// Close the waves.
// Time O(sessions + T), space O(S).
void GameServer::closeWaves() {
    const double now = clockMillis_;
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (session.playingIn(kWavesRealm)) leaveWaves(session, now);
    }
    clearWaveRealm();
    stopChargingRift();
    waves_ = WaveRun{};
    terrain_->wavesRadius = kWavesStartRadius;
    broadcastRiftState();
}

// ---------------------------------------------------------------------------
// The wire
// ---------------------------------------------------------------------------

// Send the rift state.
// Time O(bytes + frames), space O(bytes).
void GameServer::sendRiftState(net::Connection& connection) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::RiftState));
    w.u8(waves_.riftOpen ? 1 : 0);
    w.u8(static_cast<std::uint8_t>(waves_.riftRealm));
    w.position(waves_.riftPosition);
    w.f32(static_cast<float>(kRiftRadius));
    connection.send(w);
}

// Broadcast the rift state.
// Time O(T), space O(S) (including each()).
void GameServer::broadcastRiftState() {
    // Check the matching connection.
    // Callback time O(bytes + frames), space O(bytes).
    listener_.each([&](net::Connection& connection) {
        const Session* session = sessionFor(connection.id());
        if (session != nullptr && hearsHere(*session)) sendRiftState(connection);
    });
}

// Send the wave state.
// Time O(n), space O(bytes).
void GameServer::sendWaveState(Session& session) {
    net::Connection* connection = listener_.find(session.connection);
    if (connection == nullptr) return;
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::WaveState));
    w.u8(static_cast<std::uint8_t>(waves_.phase));
    w.u8(static_cast<std::uint8_t>(waves_.biome));
    w.u16(static_cast<std::uint16_t>(waves_.wave));
    w.f32(static_cast<float>(waves_.timer));
    w.f32(static_cast<float>(waves_.redTimer));
    w.f32(static_cast<float>(terrain_->wavesRadius));
    w.u16(static_cast<std::uint16_t>(waves_.groups.size()));
    for (const WaveRun::Group& group : waves_.groups) {
        w.u16(group.mobIndex);
        w.u8(group.rarity);
        w.u16(group.count);
    }
    connection->send(w);
}

} // namespace flix
