// What a bot does.
//
// server/bot_ai.h carries the tuning and explains the shape; this is the
// behaviour. One tick of one bot, in order:
//
//   sense  ->  update the hunting ground  ->  unjam  ->  choose an activity
//   ->  run it
//
// The sensing pass is one broadphase query, and every decision below is
// answered out of it. That is not only cheaper than the four queries this used
// to run: it is what makes the targeting and the steering agree. The old
// controller filtered mobs out of its target search that its steering still
// pushed away from, and the gap between those two lists is precisely where a
// bot ends up shouldering through a field of mobs without ever hitting one.
//
// Everything a bot writes is its PlayerInput, which the ordinary player
// movement and petal pipeline then consumes. No system anywhere else knows a
// bot exists, which is the whole reason a bot is a plain player entity.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <string>

#include "server/bot_identity.h"
#include "server/systems/spawning.h"
#include "server/text.h"
#include "shared/game/config.h"
#include "shared/game/difficulty.h"

namespace flix {

namespace {

/// The mob kinds a bot must never treat as a target, an obstacle or a threat.
///
/// A target dummy cannot hurt anything and exists to be hit deliberately; an
/// item spawner is scenery, and steering around one would push bots off the
/// drops they are walking to. Resolved once -- content is immutable after load
/// and this is asked per candidate mob per bot per tick.
struct ExcludedMobs {
    std::uint16_t dummy = kInvalidIndex;
    std::uint16_t spawner = kInvalidIndex;
};

// Get the excluded mobs.
// Time O(bytes), space O(bytes).
const ExcludedMobs& excludedMobs() {
    static const ExcludedMobs kExcluded{content().mobIndex("target_dummy"),
                                        content().mobIndex("item_spawner")};
    return kExcluded;
}

// Get the excluded mob type.
// Time O(bytes), space O(bytes).
bool excludedMobType(std::uint16_t configIndex) {
    const ExcludedMobs& excluded = excludedMobs();
    if (configIndex == excluded.dummy || configIndex == excluded.spawner) return true;
    // Nothing can hit an intangible mob, so it is no target, and nothing bumps
    // into one, so it is no obstacle either.
    return configIndex < content().mobCount() && content().mob(configIndex).intangible;
}

/// Casual phrasings for a boss sighting.
///
/// Kept lower-case and inconsistently punctuated on purpose so bot chatter
/// blends in with the usual player chat. Every template names its tier as a
/// bare word, so a human retyping one triggers the chat handler's own raid the
/// same way. {tier} = "super"|"eternal"|"apex", {mob} = e.g. "beetle", {code} = squad
/// id -- and a {code} template is only drawn from when the announcer is
/// actually in a squad.
constexpr const char* const kBossShoutSuper[] = {
    "{tier} {mob}",
    "{tier} {mob} come",
    "{tier} {mob} lets go",
    "who wants {tier} {mob}",
    "need help {tier} {mob}",
    "{tier} {mob} anyone",
    "{mob} {tier} here",
    "{tier} {mob} spawn",
    "{tier} {mob} free",
    "{tier} {mob} free mzone",
    "{tier} {mob} free lzone",
    "super shiny",
    "free {tier} {mob}",
    "{tier} {mob} deep",
    "{tier} {mob} lured",
    "s{mob}",
    "s{mob} unfree",
    "less than 20 ppl at {tier} {mob}",
    "{tier} {mob} free carry",
    "I have previously said things which I regret. Now I ponder in silence.",
    "pls carry",
    "free carry {code}",
    "{tier} {mob} carry code {code}",
};

constexpr const char* const kBossShoutEternal[] = {
    "q{mob}",
    "how {tier} {mob}",
    "{tier} {mob} come",
    "{tier} {mob} lets go",
    "who wants {tier} {mob}",
    "{tier} {mob} anyone",
    "{mob} {tier} here",
    "{tier} {mob} so free",
    "WHAT {tier} {mob}",
    "q{mob} pls loot",
    "q{mob} pls carry",
    "{tier} {mob} pls carry",
    "{tier} {mob} pls loot",
    "q{mob} so free",
    "less than 20 ppl at {tier} {mob}",
    "I have previously said things which I regret. Now I ponder in silence.",
    "pls carry",
    "free carry {code}",
    "{tier} {mob} carry code {code}",
};

/// No "s{mob}"/"q{mob}" shorthand here: those letters are the super and
/// eternal slang, and an apex has none of its own.
constexpr const char* const kBossShoutApex[] = {
    "{tier} {mob}",
    "{tier} {mob} come",
    "WHAT {tier} {mob}",
    "who wants {tier} {mob}",
    "{tier} {mob} anyone",
    "{mob} {tier} here",
    "need help {tier} {mob}",
    "{tier} {mob} pls carry",
    "{tier} {mob} pls loot",
    "less than 20 ppl at {tier} {mob}",
    "pls carry",
    "{tier} {mob} carry code {code}",
};

// Replace the all.
// Time O(bytes), space O(bytes).
void replaceAll(std::string& text, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    for (std::size_t at = text.find(from); at != std::string::npos;
         at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
}

/// Wall-probe offsets, in order: straight on first, then progressively wider
/// to either side.
constexpr double kSteerOffsets[] = {
    0.0,       kPi / 6.0,  -kPi / 6.0,      kPi / 3.0,        -kPi / 3.0,
    kPi / 2.0, -kPi / 2.0, 2.0 * kPi / 3.0, -2.0 * kPi / 3.0,
};

/// 8-connected A* neighbourhood: orthogonal costs 1, diagonal costs root two.
constexpr double kSqrt2 = 1.41421356237309504880;
struct Neighbour {
    int dx, dy;
    double cost;
};
constexpr Neighbour kAStarNeighbours[] = {
    {1, 0, 1.0},    {-1, 0, 1.0},    {0, 1, 1.0},     {0, -1, 1.0},
    {1, 1, kSqrt2}, {1, -1, kSqrt2}, {-1, 1, kSqrt2}, {-1, -1, kSqrt2},
};

// Get the octile heuristic.
// Time O(1), space O(1).
double octileHeuristic(int ax, int ay, int bx, int by) {
    const double dx = std::abs(ax - bx);
    const double dy = std::abs(ay - by);
    return (dx + dy) + (kSqrt2 - 2.0) * std::min(dx, dy);
}

/// The bucket key raiders converging on one boss share. Rounded, so a boss
/// drifting by a pixel or two does not split its raid into two crowds.
/// Get the raid bucket key.
/// Time O(1), space O(1).
std::uint64_t raidBucketKey(Vec2 anchor) {
    const auto qx = static_cast<std::int32_t>(std::llround(anchor.x / 8.0));
    const auto qy = static_cast<std::int32_t>(std::llround(anchor.y / 8.0));
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(qx)) << 32) |
           static_cast<std::uint32_t>(qy);
}

/// Smooth per-bot noise in [-1, 1]. Two incommensurable sines, so the pattern
/// does not repeat on any interval a player would notice.
///
/// This exists because the old controller's "liveliness" was a fresh random
/// number every tick, which does not read as a living thing: it reads as
/// vibration. A slow continuous wobble reads as a hand on a mouse.
/// Get the bot noise.
/// Time O(1), space O(1).
double botNoise(double nowMillis, double phase) {
    return 0.6 * std::sin(nowMillis / 1300.0 + phase) + 0.4 * std::sin(nowMillis / 431.0 + phase * 2.7);
}

/// How much a bot wants to fight a mob of this tier, in the same units the
/// score below counts distance in. Rarer is worth walking further for.
/// Get the tier appetite.
/// Time O(1), space O(1).
double tierAppetite(Rarity rarity) {
    if (isBotBossTier(rarity)) return 6000.0;
    return static_cast<double>(rarityIndex(rarity)) * 230.0;
}

} // namespace

// Get the bot activity name.
// Time O(1), space O(1).
const char* botActivityName(BotActivity activity) {
    switch (activity) {
        case BotActivity::Roam:
            return "roam";
        case BotActivity::Travel:
            return "travel";
        case BotActivity::Hunt:
            return "hunt";
        case BotActivity::Fight:
            return "fight";
        case BotActivity::Loot:
            return "loot";
        case BotActivity::Retreat:
            return "retreat";
        case BotActivity::Revive:
            return "revive";
    }
    return "?";
}

// ---------------------------------------------------------------------------
// Population
// ---------------------------------------------------------------------------
//
// The reference keeps the world populated whether or not anyone else is
// online: it tops the flower count up to ~23 with server-owned players that
// hunt, wander, die and respawn. Without them a solo player meets an empty
// map -- no company, no competition for aggro or loot, and a leaderboard with
// one row on it.
//
// A bot here is an ORDINARY player entity with no Session behind it. That is
// the whole trick: combat, loot eligibility, replication and the death reaper
// all treat it as a flower without knowing bots exist, and the handful of
// places that need an account (banking a kill, a pickup, a persist) already
// walk the session table and simply find nothing.
//
// This section and the next are the POPULATION: the target, the jitter, the
// burst cap, idle retirement, which biome each bot belongs to, and the
// name-seeded level and loadout. What a bot DOES -- sensing, hunting grounds,
// and the activity machine over them -- is the rest of this file, and
// bot_ai.h explains its shape.

// Maintain the bots.
// Time O(n^2 + T), space O(bytes + bots + S) (amortized).
void GameServer::maintainBots(double nowMillis) {
    // A human in the world resets the idle clock. Past the grace period with
    // nobody online the bots are retired: there is nobody to see them, and the
    // tick gate has already stopped simulating anyway.
    //
    // Skipped entirely while `set_bot_count N` is in force: title-screen
    // sessions are not players, so an operator sitting on the menu would
    // otherwise set a count, watch nothing happen, and have no way to tell why.
    if (playerCount() > 0) {
        lastHumanSeenMillis_ = nowMillis;
    } else if (botCountOverride_ < 0 && nowMillis - lastHumanSeenMillis_ >= kBotIdleTimeoutMillis) {
        for (Bot& bot : bots_)
            destroyBot(bot);
        bots_.clear();
        return;
    }

    if (nowMillis < nextBotMaintainMillis_) return;
    nextBotMaintainMillis_ = nowMillis + kBotMaintainMillis;

    // Retire the bodies the world has already taken away -- a bot killed by a
    // mob is reaped like any other flower -- and hand the survivors a new one
    // once their respawn delay is up.
    // Collected ONCE for the whole pass, per realm: the placement test needs
    // every mob body in the realm being placed into, and asking for them per
    // bot is a walk over the world per bot -- which is what turned a large
    // `set_bot_count` into a visible stall. One walk fills every realm's list,
    // and the realms with no bot being placed in them cost an empty vector.
    std::vector<std::vector<MobDisc>> blockersByRealm(kMaxRealms);
    {
        Query<MobTag, Transform, Body> mobs{world_};
        // Collect matching mobs.
        // Callback time O(1), space O(1) (amortized).
        mobs.each([&](Entity, MobTag&, Transform& transform, Body& body) {
            blockersByRealm[realmIndex(transform.realm)].push_back({transform.position, body.radius});
        });
    }

    for (Bot& bot : bots_) {
        // Two ways a bot is down: its body was taken away outright (a mob's
        // kill on a flower nothing owns, an admin), or it is lying there as a
        // corpse waiting to be revived or replaced.
        const bool gone = bot.entity == NULL_ENTITY || !world_.isAlive(bot.entity);
        const bool down = !gone && world_.has<Dead>(bot.entity);
        if (gone) bot.entity = NULL_ENTITY;
        if ((gone || down) && bot.respawnAtMillis <= 0) {
            bot.respawnAtMillis = nowMillis + kBotRespawnDelayMillis;
        }
        if ((gone || down) && bot.respawnAtMillis > 0 && nowMillis >= bot.respawnAtMillis) {
            // Somewhere else entirely, but in the SAME biome: a bot belongs to
            // the biome it was assigned, and one that respawned wherever the
            // balance happened to be thinnest would drift the whole population
            // toward whichever biome kills fastest.
            const Vec2 spawn = pickBotSpawn(bot.realm, blockersByRealm[realmIndex(bot.realm)]);
            // Takes the corpse and its ring away, if one is still lying there.
            destroyBot(bot);
            bot.entity = createBotBody(bot.name, bot.realm, spawn);
            bot.deathAnnounced = false;
            bot.respawnAtMillis = 0;

            // The bot reappears somewhere else entirely, so everything derived
            // from where it used to be -- target, path, heading, hunting
            // ground -- is stale.
            BotAiState& ai = bot.ai;
            ai.activity = BotActivity::Roam;
            ai.activitySinceMillis = nowMillis;
            ai.hasHome = false;
            ai.homeReached = false;
            ai.target = NULL_ENTITY;
            ai.targetCommitted = false;
            ai.pickup = NULL_ENTITY;
            ai.lastHealth = -1.0;
            ai.hurtUntilMillis = 0;
            ai.fleeUntilMillis = 0;
            ai.hasHeading = false;
            ai.hasSlotAngle = false;
            ai.roamReady = false;
            ai.idleUntilMillis = 0;
            ai.stuckMillis = 0;
            ai.unstickUntilMillis = 0;
            // The swap bookkeeping described a loadout that no longer exists:
            // the body carrying it was destroyed, and the new one was rebuilt
            // from the name. Dropping the record rather than restoring it is
            // what stops the next unequip writing a dead body's slot back over
            // a live one.
            ai.powderSwapped = false;
            ai.yggSwapped = false;
            botClearPath(ai);
        }
    }

    // Drift the target by +-1 on a slow clock, bounded, so the population
    // wanders instead of sitting on an exact number -- and slowly enough that
    // the drift does not read as bots blinking in and out.
    if (nowMillis >= nextBotJitterMillis_) {
        nextBotJitterMillis_ = nowMillis + kBotJitterIntervalMillis;
        if (botRng_.chance(kBotJitterStepChance)) {
            botCountJitter_ += botRng_.chance(0.5) ? -1 : 1;
            botCountJitter_ = std::max(kBotJitterMin, std::min(kBotJitterMax, botCountJitter_));
        }
    }

    const int humans = static_cast<int>(playerCount());
    // A server of a sharded game keeps its share of the population: what the
    // whole game wants, by how many of the bots' biomes are its own.
    const int population = botPopulationTarget();
    // An override from `/admin set_bot_count` is an exact target, not a
    // correction to the formula: an operator asking for twelve bots wants
    // twelve, not twelve minus however many people are online.
    const bool overridden = botCountOverride_ >= 0;
    // Nowhere here for one to live: not even the jitter's one.
    const bool nowhere = !hosted_.all && botBiomes().empty();
    const int desired = nowhere ? 0
                        : overridden
                            ? std::min(kMaxBots, botOverrideShare())
                            : std::min(kMaxBots, std::max(0, population - humans + botCountJitter_));
    const int current = static_cast<int>(bots_.size());

    if (current < desired) {
        // The burst cap is about making a RESTART look like players arriving
        // rather than like a crowd appearing. An operator typing a number is
        // not a restart: an explicit target is filled in one pass.
        const int wanted =
            overridden ? desired - current : std::min(desired - current, kBotSpawnBurstCap);
        for (int i = 0; i < wanted; ++i) {
            Bot bot;
            bot.name = kBotNames[botRng_.below(static_cast<std::uint32_t>(std::size(kBotNames)))];
            // Its own identity, independent of the name: two bots that roll
            // the same name share a BUILD, but not a persona, a strafe
            // direction or a patch of ground.
            bot.id = static_cast<std::uint32_t>(botRng_.next());
            // Into whichever biome is currently thinnest, counted after every
            // bot placed so far this pass -- a burst of four must not all land
            // in the same one.
            bot.realm = pickBotRealm();
            const Vec2 spawn = pickBotSpawn(bot.realm, blockersByRealm[realmIndex(bot.realm)]);
            bot.entity = createBotBody(bot.name, bot.realm, spawn);
            bots_.push_back(std::move(bot));
        }
    } else if (current > desired) {
        // Cull out of the FULLEST biome, and within it the bot farthest from
        // any human. Both halves matter: taking whichever came first out of
        // the list routinely takes one standing next to a player, which simply
        // vanishes in front of them -- and taking the globally farthest empties
        // every biome nobody is standing in, which is exactly the spread this
        // population is here to keep.
        const std::size_t excess = static_cast<std::size_t>(current - desired);
        std::vector<bool> doomed(bots_.size(), false);
        countBotsPerBiome(botBiomeCounts_);
        for (std::size_t taken = 0; taken < excess; ++taken) {
            std::size_t victim = bots_.size();
            std::size_t victimBucket = 0;
            int bestCount = -1;
            double bestScore = 0;
            for (std::size_t i = 0; i < bots_.size(); ++i) {
                if (doomed[i]) continue;
                const std::size_t bucket = botBiomeBucket(bots_[i].realm);
                const int count = botBiomeCounts_[bucket];
                const double score = cullScore(bots_[i]);
                if (count > bestCount || (count == bestCount && score > bestScore)) {
                    victim = i;
                    victimBucket = bucket;
                    bestCount = count;
                    bestScore = score;
                }
            }
            if (victim >= bots_.size()) break;
            doomed[victim] = true;
            --botBiomeCounts_[victimBucket];
        }
        std::vector<Bot> kept;
        kept.reserve(bots_.size() - excess);
        for (std::size_t i = 0; i < bots_.size(); ++i) {
            if (doomed[i])
                destroyBot(bots_[i]);
            else
                kept.push_back(std::move(bots_[i]));
        }
        bots_ = std::move(kept);
    }
}

// Get the bot for entity.
// Time O(bots), space O(1).
GameServer::Bot* GameServer::botForEntity(Entity body) {
    for (Bot& bot : bots_) {
        if (bot.entity == body) return &bot;
    }
    return nullptr;
}

// Calculate the cull score.
// Time O(sessions), space O(1).
double GameServer::cullScore(const Bot& bot) const {
    // Higher culls sooner. A body the world has already taken, or one nobody
    // is anywhere near, goes before one a player is standing next to.
    if (bot.entity == NULL_ENTITY || !world_.isAlive(bot.entity) || world_.has<Dead>(bot.entity)) {
        return std::numeric_limits<double>::max();
    }
    const Transform* transform = world_.tryGet<Transform>(bot.entity);
    if (transform == nullptr) return std::numeric_limits<double>::max();

    double nearest = std::numeric_limits<double>::max();
    for (const auto& entry : sessions_) {
        const Session& session = entry.second;
        if (!session.playing()) continue;
        const Transform* other = world_.tryGet<Transform>(session.entity);
        if (other == nullptr || other->realm != transform->realm) continue;
        nearest = std::min(nearest, distanceSq(other->position, transform->position));
    }
    // Nobody watching anyone: the order does not matter.
    return nearest == std::numeric_limits<double>::max() ? 0.0 : nearest;
}

// ---------------------------------------------------------------------------
// Which biome a bot belongs to
// ---------------------------------------------------------------------------
//
// Bots exist to make the world look inhabited, and the world is many maps
// (maps/maps.json). A population that all stood in the first one left every
// other biome a player could walk into with nobody playing in it.

/// Whether a realm has ground a standing population could actually live on:
/// at least one spawn band that is not dangerous (difficulty.h's own test,
/// the same one a bot's birthplace is chosen against).
///
/// This is what keeps the bots out of Hel. Hel's single band is RANDOM
/// difficulty, which reaches mythic anywhere on the map, and the door into it
/// is authored and pickable like any other -- so without this the balance
/// would keep a sixth of the population there, and what it would be keeping
/// is a rota of corpses: born at the door, killed by whatever wandered past,
/// replaced three seconds later. A biome a player VISITS deliberately, with a
/// build, is not a biome anybody LIVES in.
///
/// A band-less map fails this too, and should: nothing grows there, so a bot
/// posted to it would stand in an empty field for the life of the server.
/// Check the realm holds bots.
/// Time O(elements), space O(1).
bool GameServer::realmHoldsBots(Realm realm) const {
    const MapData* map = worldMaps_.forRealm(realm);
    // Nor an endless realm: a bot's path and heat grids are sized to the
    // whole realm, and that one has no edge to size them to.
    if (map == nullptr || map->endless() != nullptr) return false;
    for (const MapElement& element : map->elements()) {
        if (!element.isSpawnBand()) continue;
        if (element.isSingularBand()) continue; // one creature's range, not ground
        if (isDangerousGround(element.difficulty)) continue;
        return true;
    }
    return false;
}

// Get the bot biomes.
// Time O(n^2 + T), space O(bytes + S) (amortized).
const std::vector<GameServer::BotBiome>& GameServer::botBiomes() const {
    if (botBiomesReady_) return botBiomes_;
    botBiomesReady_ = true;
    // Every biome a PLAYER can join from the title screen, in the picker's own
    // order, and only those. A realm with no pickable door is somewhere the
    // game does not offer to put anyone, so it is not somewhere to put a bot.
    for (const SpawnChoice& choice : worldMaps_.spawnChoices()) {
        const std::string biome = biomeOfRealm(choice.realm);
        if (biome.empty()) continue;
        // On a sharded game, only the ones this server simulates.
        if (!hosted_.hosts(choice.realm)) continue;
        // ...and that somebody could live in. See realmHoldsBots().
        if (!realmHoldsBots(choice.realm)) continue;
        auto found = std::find_if(botBiomes_.begin(), botBiomes_.end(),
                                  // Check the entry against the requested name.
                                  // Callback time O(bytes), space O(1).
                                  [&](const BotBiome& entry) { return entry.name == biome; });
        if (found == botBiomes_.end()) {
            botBiomes_.push_back(BotBiome{biome, {choice.realm}});
            continue;
        }
        if (std::find(found->realms.begin(), found->realms.end(), choice.realm) ==
            found->realms.end()) {
            found->realms.push_back(choice.realm);
        }
    }
    return botBiomes_;
}

// Get the bot share.
// Time O(n^2 + T), space O(choices + S) (amortized).
int GameServer::botShareOf(int total) const {
    if (hosted_.all) return total;
    // Counted over the maps, as the biomes themselves are, so every server
    // works out the same whole and the shares add up to it.
    std::vector<std::string> all;
    for (const SpawnChoice& choice : worldMaps_.spawnChoices()) {
        const std::string biome = biomeOfRealm(choice.realm);
        if (biome.empty() || !realmHoldsBots(choice.realm)) continue;
        if (std::find(all.begin(), all.end(), biome) == all.end()) all.push_back(biome);
    }
    if (all.empty() || botBiomes().empty()) return 0;
    const double share = static_cast<double>(botBiomes().size()) / static_cast<double>(all.size());
    return static_cast<int>(std::lround(total * share));
}

// Get the bot population target.
// Time O(T), space O(S) (including botShareOf()).
int GameServer::botPopulationTarget() const {
    return botShareOf(kBotTargetTotalPlayers);
}

// Get the bot override share.
// Time O(T), space O(S) (including botShareOf()).
int GameServer::botOverrideShare() const {
    return botShareOf(botCountOverride_);
}

// Get the bot biome names.
// Time O(biomes + T), space O(biomes + S) (including botBiomes()).
std::vector<std::string> GameServer::botBiomeNames() const {
    std::vector<std::string> out;
    for (const BotBiome& biome : botBiomes())
        out.push_back(biome.name);
    return out;
}

// Get the bot biome bucket.
// Time O(biomes^2 + T), space O(S) (including botBiomes()).
std::size_t GameServer::botBiomeBucket(Realm realm) const {
    const std::vector<BotBiome>& biomes = botBiomes();
    for (std::size_t i = 0; i < biomes.size(); ++i) {
        if (std::find(biomes[i].realms.begin(), biomes[i].realms.end(), realm) !=
            biomes[i].realms.end()) {
            return i;
        }
    }
    return biomes.size();
}

// Count the bots per biome.
// Time O(bots + biomes + T), space O(biomes + S) (including botBiomes() and botBiomeBucket()).
void GameServer::countBotsPerBiome(std::vector<int>& out) const {
    out.assign(botBiomes().size() + 1, 0);
    for (const Bot& bot : bots_)
        ++out[botBiomeBucket(bot.realm)];
}

// Pick the bot realm.
// Time O(biomes + T), space O(S) (including botBiomes() and countBotsPerBiome()).
Realm GameServer::pickBotRealm() {
    const std::vector<BotBiome>& biomes = botBiomes();
    if (biomes.empty()) return Realm::Overworld; // an in-memory world with no doors
    countBotsPerBiome(botBiomeCounts_);

    // The thinnest biome, with the tie broken at random rather than by order:
    // a fixed order would fill the list front to back every restart and make
    // the last biome the one that is always a bot short.
    int fewest = std::numeric_limits<int>::max();
    int contenders = 0;
    std::size_t chosen = 0;
    for (std::size_t i = 0; i < biomes.size(); ++i) {
        const int count = botBiomeCounts_[i];
        if (count < fewest) {
            fewest = count;
            contenders = 1;
            chosen = i;
        } else if (count == fewest) {
            ++contenders;
            // Reservoir sampling over the ties, so every equally thin biome is
            // equally likely without collecting them into a list first.
            if (botRng_.below(static_cast<std::uint32_t>(contenders)) == 0) chosen = i;
        }
    }
    const std::vector<Realm>& realms = biomes[chosen].realms;
    return realms[botRng_.below(static_cast<std::uint32_t>(realms.size()))];
}

// Pick the bot spawn.
// Time O(T), space O(S) (including collectSpawnBlockers() and pickBotSpawn()).
Vec2 GameServer::pickBotSpawn(Realm realm) {
    std::vector<MobDisc> blockers;
    collectSpawnBlockers(realm, blockers);
    return pickBotSpawn(realm, blockers);
}

// Pick the bot spawn.
// Time O(n + T), space O(spawns + elements + S) (amortized).
Vec2 GameServer::pickBotSpawn(Realm realm, const std::vector<MobDisc>& blockers) {
    // EVERY area a real player can actually appear in on this map, and nothing
    // else: one of its player spawn rectangles, or a BEGINNER band -- one
    // whose difficulty stays below the first tier a fresh flower cannot fight.
    // That is exactly what the join handler allows, and it is why a bot never
    // turns up deep in high-difficulty ground where it is under attack from the
    // moment it appears.
    const MapData* map = worldMaps_.forRealm(realm);
    std::vector<const MapElement*> anchors;
    if (map != nullptr) {
        for (const MapElement* point : map->playerSpawns())
            anchors.push_back(point);
        for (const MapElement& element : map->elements()) {
            if (element.bounds.w <= 0 || element.bounds.h <= 0) continue;
            if (!element.isSpawnBand()) continue;
            if (isDangerousGround(element.difficulty)) continue;
            anchors.push_back(&element);
        }
    }

    // Several areas get a real number of attempts each, because they are large
    // and can be densely populated with mobs. Leaving the spawnable SET is
    // never one of the fallbacks: standing next to a mob for a tick is
    // recoverable (a fresh body spawns invulnerable), being dropped into Hel
    // is not.
    const int tries = std::min<int>(8, static_cast<int>(anchors.size()));
    Vec2 spawn;
    for (int i = 0; i < tries; ++i) {
        const MapElement* anchor = anchors[botRng_.below(static_cast<std::uint32_t>(anchors.size()))];
        if (map != nullptr && map->spawnInElement(*anchor, botRng_, *terrain_, spawn, &blockers)) {
            return spawn;
        }
    }
    if (!anchors.empty()) {
        // Every sampled area was crowded or walled over -- routine on a map
        // that is more than half solid. findOpenSpawn samples a disc around the
        // centre and then rings of tiles outward, so a bot is never born inside
        // a block the movement step cannot push it out of.
        const MapElement& area = *anchors[botRng_.below(static_cast<std::uint32_t>(anchors.size()))];
        const double reach = std::max(area.bounds.w, area.bounds.h) * 0.5;
        return terrain_->findOpenSpawn(botRng_, area.centre(), reach, realm);
    }
    if (map == nullptr) return terrain_->spawnPoint(realm);
    return map->defaultSpawn(botRng_, *terrain_, &blockers);
}

// Create the bot body.
// Time O(n^2), space O(bytes + slots).
Entity GameServer::createBotBody(const std::string& name, Realm realm, Vec2 spawn) {
    // Level and loadout are derived from the NAME, not from the spawn, so a
    // bot called "m28" is the same flower every time it appears. The rolls
    // come from server/bot_identity.h, which is also what the admin console's
    // /level-from-string and /loadout-from-string answer out of -- one roll,
    // so the console cannot describe a bot the world would not build.
    const BotIdentity identity = botIdentityForName(name, kLoadoutActiveSlots);
    const int level = identity.level;

    const Entity entity = world_.create();
    world_.add<PlayerTag>(entity);
    world_.add<Transform>(entity, Transform{spawn, 0.0, realm});
    world_.add<Motion>(entity);
    world_.add<Knockback>(entity);
    world_.add<Faction>(entity, Faction{Team::Players, false});
    world_.add<PlayerInput>(entity);
    world_.add<PlayerLocation>(entity);
    world_.add<PlayerModifiers>(entity);
    world_.add<PlayerVisuals>(entity);
    world_.add<PlayerSkillTree>(entity);
    world_.add<Loadout>(entity);
    world_.add<PetalRing>(entity);
    world_.add<ContactDamage>(entity, ContactDamage{bodyDamageForLevel(level), 0.0});
    world_.add<HitCooldowns>(entity);
    world_.add<Afflictions>(entity);
    world_.add<ShieldState>(entity);
    // No userId: a bot owns no account, so every path that banks progress --
    // kills, stars, pickups, the periodic persist -- walks the session table,
    // finds nothing, and skips it without needing to know what a bot is.
    world_.add<PlayerAccount>(entity, PlayerAccount{std::string(), name, 0, false});

    PlayerProgress progress;
    progress.level = level;
    for (int l = 1; l < level; ++l)
        progress.totalXp += xpForNextLevel(l);
    world_.add<PlayerProgress>(entity, progress);

    Body body;
    body.radius = playerRadiusForLevel(level);
    body.mass = 1.0;
    world_.add<Body>(entity, body);

    Health health;
    health.max = maxHealthForLevel(level);
    health.current = health.max;
    health.invulnerableUntilMillis = monotonicMillis() + kRespawnInvulnerabilitySeconds * 1000.0;
    world_.add<Health>(entity, health);

    // All ten active slots, matching a real player's maximum: a bot with five
    // petals reads as a beginner whatever its level says.
    Loadout& loadout = world_.get<Loadout>(entity);
    for (std::size_t i = 0; i < identity.slots.size(); ++i) {
        const BotIdentity::Slot& slot = identity.slots[i];
        if (slot.petalIndex == kInvalidIndex) continue;
        loadout.slots[i].configIndex = slot.petalIndex;
        loadout.slots[i].rarity = slot.rarity;
    }

    world_.add<NetId>(entity, NetId{netIds_.next()});
    Replicated replicated;
    replicated.kind = net::EntityKind::Player;
    world_.add<Replicated>(entity, replicated);
    return entity;
}

// Update the destroy bot.
// Time O(T), space O(S) (including removeBotFromSquad() and destroyBody()).
void GameServer::destroyBot(Bot& bot) {
    if (bot.entity == NULL_ENTITY) return;
    // Before the body goes: a squad holding a destroyed entity would rank a
    // corpse for loot, and the line its squadmates get needs its nameplate.
    removeBotFromSquad(bot.entity);
    botRaidSlots_.erase(bot.entity);
    // The ring and the pets belong to the body, not to the name, so they go
    // with it.
    destroyBody(bot.entity);
    bot.entity = NULL_ENTITY;
}

// ---------------------------------------------------------------------------
// Reach and gear
// ---------------------------------------------------------------------------

// Get the bot maximum rarity index.
// Time O(1), space O(1).
int GameServer::botMaxRarityIndex(const Bot& bot) const {
    const Loadout* loadout = world_.tryGet<Loadout>(bot.entity);
    if (loadout == nullptr) return 0;
    int best = 0;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const LoadoutSlot& slot = loadout->slots[static_cast<std::size_t>(i)];
        if (slot.empty()) continue;
        best = std::max(best, rarityIndex(slot.rarity));
    }
    return best;
}

// Get the bot map tier ceiling.
// Time O(maps * elements), space O(1).
int GameServer::botMapTierCeiling() const {
    if (botMapCeiling_ >= 0) return botMapCeiling_;
    double best = 0;
    for (const MapData& map : worldMaps_.maps()) {
        for (const MapElement& element : map.elements()) {
            if (!element.isSpawnBand()) continue;
            best = std::max(best, tierValueForDifficulty(element.difficulty));
        }
    }
    botMapCeiling_ = clamp(static_cast<int>(std::floor(best)), 0, kLadderRarityCount - 1);
    return botMapCeiling_;
}

// Get the bot petal reach.
// Time O(copies), space O(1).
double GameServer::botPetalReach(const Bot& bot, double ringGap) const {
    // The whole combat controller is built on this one number: the distance at
    // which the orbiting petals reach the mob being fought. It is DERIVED from
    // the ring's own geometry rather than mirrored, because a hand copy of a
    // formula does not fail when it drifts -- it goes on returning a number,
    // and a bot whose estimate is thirty units optimistic parks just outside
    // where its petals connect and orbits a mob it never damages, forever.
    const Loadout* loadout = world_.tryGet<Loadout>(bot.entity);
    if (loadout == nullptr) return kBotStandoffBuffer;

    const Body* body = world_.tryGet<Body>(bot.entity);
    const double playerRadius = body ? body->radius : kPlayerBaseRadius;

    // The third eye's reach rides the attacking ring only.
    double attackRange = 0.0;
    if (const PlayerModifiers* mods = world_.tryGet<PlayerModifiers>(bot.entity)) {
        if (ringGap == kPetalOrbitAttackGap) attackRange = std::max(0.0, mods->attackRange);
    }
    const double base = playerRadius + ringGap + attackRange;
    // A defendOnly petal (rose) never flies out on attack, so its radius is
    // capped at the resting orbit however far the ring is thrown.
    const double defendOnlyBase = playerRadius + std::min(ringGap, kPetalOrbitRestGap);
    const PlayerSkillTree* tree = world_.tryGet<PlayerSkillTree>(bot.entity);
    const SkillSet* skills = tree ? &tree->skills : nullptr;

    double farthest = 0;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const LoadoutSlot& slot = loadout->slots[static_cast<std::size_t>(i)];
        if (slot.empty()) continue;
        const PetalConfig& config = content().petal(slot.configIndex);
        // A noPhysics petal rides on the flower instead of taking a place on
        // the ring, so it contributes no reach at all.
        if (config.noPhysics) continue;
        const PetalStats stats = content().petalStats(slot.configIndex, slot.rarity);

        double radius =
            (config.defendOnly ? defendOnlyBase : base) * (config.range > 0.0 ? config.range : 1.0);
        // A clumped petal's grains fan out around their shared ring place, and
        // one of them points outward on every revolution.
        // The copies the ring actually fields, Duplicator's included.
        const int copies = petalCopies(stats.count, skills);
        if (config.clumped && copies > 1) {
            const double spacing = stats.radius * config.clumpSpacing;
            if (config.clumpOutsideRing) {
                // The centre sits one spacing out and the first grain points
                // back at the flower, so the farthest grain is whichever lies
                // nearest the outward bearing.
                const double hub = radius + spacing;
                double far = 0;
                for (int k = 0; k < copies; ++k) {
                    const double turn = kPi + kTau * k / copies;
                    far = std::max(
                        far, std::hypot(hub + spacing * std::cos(turn), spacing * std::sin(turn)));
                }
                radius = far;
            } else {
                radius += spacing;
            }
        }
        // Measured to the petal's far EDGE, which is what actually touches.
        farthest = std::max(farthest, radius + stats.radius);
    }
    return farthest + kBotStandoffBuffer;
}

// ---------------------------------------------------------------------------
// Steering primitives
// ---------------------------------------------------------------------------

// Check the bot ray hits wall.
// Time O(tiles + T), space O(S) (including wall checks).
bool GameServer::botRayHitsWall(Realm realm, Vec2 from, Vec2 to) const {
    // A sampled raycast, every half tile along the segment. Deliberately NOT
    // Terrain::segmentBlocked -- that one is an exact swept walk, and it
    // refuses the diagonal seams and narrow gaps this sampled test steers
    // through, which would visibly change where bots are willing to go.
    const Vec2 delta = to - from;
    const double dist = delta.length();
    // A zero, NaN or runaway distance means no hit: a ray toward a body flung
    // to an enormous coordinate would otherwise blow the step count up.
    if (!(dist > 0.0) || !std::isfinite(dist)) return false;
    const double step = kTileSize / 2.0;
    const int steps = std::min(1024, static_cast<int>(std::ceil(dist / step)));
    for (int i = 1; i <= steps; ++i) {
        const double t = static_cast<double>(i) / steps;
        if (terrain_->blocked(from + delta * t, realm)) return true;
    }
    return false;
}

// Steer the bot's around walls.
// Time O(T), space O(S) (including botRayHitsWall()).
Vec2 GameServer::botSteerAroundWalls(Realm realm, Vec2 from, Vec2 direction,
                                     double probeDistance) const {
    for (const double offset : kSteerOffsets) {
        const double c = std::cos(offset);
        const double s = std::sin(offset);
        const Vec2 rotated{direction.x * c - direction.y * s, direction.x * s + direction.y * c};
        if (!botRayHitsWall(realm, from, from + rotated * probeDistance)) return rotated;
    }
    return direction;
}

// Get the bot avoid mobs.
// Time O(n^2), space O(hits + bytes).
Vec2 GameServer::botAvoidMobs(Realm realm, Vec2 at, Entity except, Vec2 heading,
                              double sidePreference) {
    // A steering BIAS, not a hard constraint: summed with the requested
    // heading the same way bot-vs-bot separation is, and capped below one so
    // it can bend a heading around a mob but can never reverse the bot's
    // intent and leave it unable to reach a goal that happens to be guarded.
    Vec2 out{0, 0};
    // Which way the bot is trying to go, which is what decides whether a body
    // is an obstacle or just something nearby. Zero when the caller has no
    // heading yet, and then this degrades to the pure push-away it used to be.
    const double headingLength = heading.length();
    const bool steering = headingLength > 1e-9;
    const Vec2 forward = steering ? heading / headingLength : Vec2{0, 0};
    const Vec2 left{-forward.y, forward.x};
    botAvoidCandidates_.clear();
    grid_.query(realm, at, kBotMobAvoidQueryRadius, botAvoidCandidates_);
    for (const Entity candidate : botAvoidCandidates_) {
        if (candidate == except) continue;
        if (!world_.isAlive(candidate) || world_.has<Dead>(candidate)) continue;
        if (!world_.has<MobTag>(candidate)) continue;
        const MobType* type = world_.tryGet<MobType>(candidate);
        if (type == nullptr || excludedMobType(type->configIndex)) continue;
        const Transform* other = world_.tryGet<Transform>(candidate);
        const Body* body = world_.tryGet<Body>(candidate);
        if (other == nullptr || body == nullptr) continue;

        const Vec2 away = at - other->position;
        const double distSq = away.lengthSq();
        if (distSq == 0.0) continue;
        const double ring = kPlayerBaseRadius + body->radius + kBotMobAvoidMargin;
        const double outer = ring + kBotMobAvoidLookahead;
        if (distSq >= outer * outer) continue;
        const double dist = std::sqrt(distSq);
        // Zero at the outer edge, one at the ring, up to two once overlapping
        // -- so a bot already touching a mob pushes off far harder than one
        // just drifting close. Divided by the distance to normalise in the
        // same step.
        const double strength = std::min(2.0, (outer - dist) / kBotMobAvoidLookahead);
        Vec2 push = away * (strength / dist);

        // Straight away from a body the bot is walking STRAIGHT AT is the one
        // direction that does not go around it: the push lands opposite the
        // heading, the two cancel, and what the cap leaves is a flower leaning
        // into the mob at reduced speed until it is through it. That is the
        // "bots run into things on the way somewhere" shape exactly. So the
        // more head-on the body is, the more of the push becomes a SIDESTEP --
        // perpendicular, to whichever side the body is not on.
        if (steering) {
            const Vec2 toMob = other->position - at;
            const double ahead = toMob.x * forward.x + toMob.y * forward.y;
            if (ahead > 0.0) {
                const double headOn = clamp(ahead / dist, 0.0, 1.0);
                // Which way round it: away from the side the body sits on,
                // and for a body dead on the bot's line -- where that sign is
                // noise -- the bot's own preferred side.
                const double lateral = toMob.x * left.x + toMob.y * left.y;
                const double side = std::abs(lateral) > kBotMobAvoidSideDeadband
                                        ? (lateral >= 0.0 ? -1.0 : 1.0)
                                        : sidePreference;
                const Vec2 sidestep{left.x * side, left.y * side};
                const double blend = headOn * kBotMobAvoidTangent;
                push = push * (1.0 - blend) + sidestep * (strength * blend);
            }
        }
        out += push;
    }
    const double magnitude = out.length();
    if (magnitude > kBotMobAvoidMax) out = out * (kBotMobAvoidMax / magnitude);
    return out;
}

// Set the bot's petals.
// Time O(1), space O(1).
void GameServer::botSetPetals(Bot& bot, bool out, double nowMillis, bool defending) {
    PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    if (input == nullptr) return;
    BotAiState& ai = bot.ai;

    // Defend is immediate: it is what a player hits when something is about to
    // land on them, and a hold on it would be a hold on the reaction.
    if (defending) {
        ai.petalsOut = false;
        input->current.flags = static_cast<std::uint8_t>(net::InputDefend);
        return;
    }
    // Attack is held once flipped. Petals cost nothing to throw, so the AI
    // would happily toggle them every other tick -- and a ring snapping in and
    // out at fifteen hertz is the most visible bot tell there is.
    if (out != ai.petalsOut && nowMillis - ai.petalsFlippedMillis >= kBotPetalHoldMillis) {
        ai.petalsOut = out;
        ai.petalsFlippedMillis = nowMillis;
    }
    input->current.flags = ai.petalsOut ? static_cast<std::uint8_t>(net::InputAttack) : std::uint8_t{0};
}

// Update the bot hold.
// Time O(1), space O(1).
void GameServer::botHold(Bot& bot) {
    PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    if (input == nullptr) return;
    input->current.moveStrength = 0.0;
}

// Update the bot drive.
// Time O(n^2), space O(hits + bytes).
void GameServer::botDrive(Bot& bot, Vec2 direction, double speedMultiplier, double avoidStrength,
                          double agility, Entity engaging) {
    Transform* transform = world_.tryGet<Transform>(bot.entity);
    PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    if (transform == nullptr || input == nullptr) return;
    const Vec2 at = transform->position;
    BotAiState& ai = bot.ai;
    const BotPersona& persona = ai.persona;

    // Separation: push away from any other bot inside the separation radius,
    // weighted so near-touches dominate over mid-range neighbours. Keeps a
    // crowd from collapsing to a single point.
    Vec2 separation{0, 0};
    for (const Bot& other : bots_) {
        if (other.entity == bot.entity || other.entity == NULL_ENTITY) continue;
        if (other.realm != bot.realm) continue;
        if (!world_.isAlive(other.entity) || world_.has<Dead>(other.entity)) continue;
        const Transform* otherTransform = world_.tryGet<Transform>(other.entity);
        if (otherTransform == nullptr) continue;
        const Vec2 away = at - otherTransform->position;
        const double distSq = away.lengthSq();
        if (distSq == 0.0 || distSq > kBotSeparationRadius * kBotSeparationRadius) continue;
        const double dist = std::sqrt(distSq);
        separation += away * ((1.0 - dist / kBotSeparationRadius) / dist);
    }

    Vec2 out = direction + separation * kBotSeparationStrength;
    if (avoidStrength > 0.0) {
        out += botAvoidMobs(bot.realm, at, engaging, direction, persona.passSide) * avoidStrength;
    }

    // A slow lateral weave, perpendicular to where the bot is going. Small,
    // continuous, and per-bot: this is the difference between a flower walking
    // and a sprite being translated along a vector. Deliberately NOT a fresh
    // random number per tick, which is what the old controller used -- that
    // does not read as a living thing, it reads as vibration.
    const double weave = botNoise(clockMillis_, persona.noisePhase) * 0.07;
    out += Vec2{-direction.y, direction.x} * weave;

    const double magnitude = out.length();
    if (magnitude > 0.0)
        out = out / magnitude;
    else
        out = direction;

    // Turn-rate limiting. The AI can request any direction on any tick; a real
    // player's hand cannot. Easing the heading toward the request does two
    // things: movement reads as a flower arcing around rather than a turret
    // snapping, and a decision that flip-flops between two opposite directions
    // can no longer become visible per-tick vibration -- the heading hovers
    // near the midpoint until something breaks the tie.
    const Motion* motion = world_.tryGet<Motion>(bot.entity);
    const double speed = motion ? motion->velocity.length() : 0.0;
    if (!ai.hasHeading || speed < kBotFreeTurnSpeed) {
        ai.heading = out;
        ai.hasHeading = true;
    } else {
        const double current = std::atan2(ai.heading.y, ai.heading.x);
        const double wanted = std::atan2(out.y, out.x);
        // turnRate is per 30 Hz tick, the rate the personas were tuned at;
        // restated per this tick so a bot turns as fast in a second.
        const double maxTurn =
            persona.turnRate * agility * (30.0 / static_cast<double>(net::kTicksPerSecond));
        const double delta = clamp(wrapAngle(wanted - current), -maxTurn, maxTurn);
        ai.heading = Vec2::fromAngle(current + delta);
    }
    out = ai.heading;

    if (out.lengthSq() < 1e-12) {
        input->current.moveStrength = 0.0;
    } else {
        input->current.moveAngle = std::atan2(out.y, out.x);
        input->current.moveStrength = clamp(speedMultiplier, 0.0, 1.0);
    }
}

// Handle the bot's stuck.
// Time O(T), space O(S) (including botDrive() and botRayHitsWall()).
bool GameServer::botHandleStuck(Bot& bot, double nowMillis) {
    BotAiState& ai = bot.ai;
    if (nowMillis < ai.unstickUntilMillis) {
        botDrive(bot, ai.unstickDir, 0.85, kBotAvoidStrengthTravel, 2.2);
        return true;
    }

    // The one unambiguous fault: the bot ASKED to move last tick and did not.
    // Everything else the old trajectory watchdog looked for -- reversals,
    // circling -- is also what a bot orbiting a mob or working a patch looks
    // like, which is why answering those with a timed sprint in a random
    // direction threw bots out of fights they were winning.
    const PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    const Motion* motion = world_.tryGet<Motion>(bot.entity);
    const bool asked = input != nullptr && input->current.moveStrength > 0.05;
    const double speed = motion != nullptr ? motion->velocity.length() : 0.0;
    if (asked && speed < kBotStuckSpeed)
        ai.stuckMillis += net::kTickMillis;
    else
        ai.stuckMillis = 0;
    if (ai.stuckMillis < kBotStuckTripMillis) return false;
    ai.stuckMillis = 0;

    // Sidestep first -- perpendicular to the rut is the shortest way out --
    // then progressively wider, and finally straight back. The leading side is
    // randomised so a knot of stuck bots does not all peel off the same way.
    const Transform* transform = world_.tryGet<Transform>(bot.entity);
    const Vec2 at = transform != nullptr ? transform->position : ai.home;
    const double base = std::atan2(ai.heading.y, ai.heading.x);
    const double side = botRng_.chance(0.5) ? 1.0 : -1.0;
    const double offsets[] = {
        (kPi / 2.0) * side,
        -(kPi / 2.0) * side,
        (2.0 * kPi / 3.0) * side,
        -(2.0 * kPi / 3.0) * side,
        kPi,
        (kPi / 3.0) * side,
        -(kPi / 3.0) * side,
    };
    Vec2 escape = Vec2::fromAngle(base + kPi);
    // Full probe distance first, then progressively shorter: in a corner every
    // direction is blocked at the full distance, and the smaller question the
    // bot can actually act on is "which way is there any room at all?".
    bool found = false;
    for (const double probe :
         {kBotStuckProbeDist, kBotStuckProbeDist / 2.0, kBotStuckProbeDist / 4.0}) {
        for (const double offset : offsets) {
            const Vec2 direction = Vec2::fromAngle(base + offset);
            if (botRayHitsWall(bot.realm, at, at + direction * probe)) continue;
            escape = direction;
            found = true;
            break;
        }
        if (found) break;
    }

    ai.unstickDir = escape;
    ai.unstickUntilMillis = nowMillis + kBotUnstickHoldMillis;
    // The roam walk carries on from the escape heading rather than from the
    // one that jammed, so the bot does not simply turn back into it.
    ai.roamAngle = std::atan2(escape.y, escape.x);
    ai.roamReady = true;
    ai.hasHeading = true;
    ai.heading = escape;
    botClearPath(ai);
    botDrive(bot, escape, 0.85, kBotAvoidStrengthTravel, 2.2);
    return true;
}

// ---------------------------------------------------------------------------
// A*
// ---------------------------------------------------------------------------

// Clear the bot's path.
// Time O(1), space O(1).
void GameServer::botClearPath(BotAiState& ai) {
    ai.pathNodes.clear();
    ai.pathIndex = 0;
    ai.hasPath = false;
    ai.hasPathGoal = false;
    ai.pathCreatedMillis = 0;
}

// Build the bot's walk grid.
// Time O(n^2 + T), space O(steps + items * iterations + S) (including blocked() and botRayHitsWall()).
void GameServer::botBuildWalkGrid(Realm realm, BotPathScratch& scratch) const {
    // Built from the shapes, not from the tile grid. A tile with any collision
    // shape on it is a blocked tile there, and the maps edge every wall with
    // such tiles -- mostly ground, a sliver of rock -- so that grid had bots
    // standing on "walls" all the time: measured, more than four searches in
    // five began on one, and nearly all of them failed.
    const int cols = scratch.cols;
    const int rows = scratch.rows;
    // Look up the entry at these coordinates.
    // Callback time O(1), space O(1).
    const auto at = [cols](int tx, int ty) {
        return static_cast<std::size_t>(ty) * static_cast<std::size_t>(cols) +
               static_cast<std::size_t>(tx);
    };
    scratch.open.assign(scratch.stamp.size(), 0);
    scratch.steps.assign(scratch.stamp.size(), 0);
    for (int ty = 0; ty < rows; ++ty) {
        for (int tx = 0; tx < cols; ++tx) {
            const bool blocked = terrain_->blocked(Terrain::tileCenter(tx, ty), realm);
            scratch.open[at(tx, ty)] = blocked ? 0 : 1;
        }
    }
    // Each pair once, from the side that comes first; the step back is the
    // same straight line.
    constexpr std::size_t kForward[] = {0, 2, 4, 5}; // +x, +y, +x+y, +x-y
    constexpr std::size_t kBack[] = {1, 3, 7, 6};
    for (int ty = 0; ty < rows; ++ty) {
        for (int tx = 0; tx < cols; ++tx) {
            if (!scratch.open[at(tx, ty)]) continue;
            for (std::size_t f = 0; f < 4; ++f) {
                const Neighbour& step = kAStarNeighbours[kForward[f]];
                const int nx = tx + step.dx;
                const int ny = ty + step.dy;
                if (nx < 0 || ny < 0 || nx >= cols || ny >= rows) continue;
                if (!scratch.open[at(nx, ny)]) continue;
                // No corner cutting: a diagonal needs both orthogonals open.
                if (step.dx != 0 && step.dy != 0 &&
                    (!scratch.open[at(nx, ty)] || !scratch.open[at(tx, ny)])) {
                    continue;
                }
                const Vec2 from = Terrain::tileCenter(tx, ty);
                if (botRayHitsWall(realm, from, Terrain::tileCenter(nx, ny))) continue;
                scratch.steps[at(tx, ty)] |= static_cast<std::uint8_t>(1u << kForward[f]);
                scratch.steps[at(nx, ny)] |= static_cast<std::uint8_t>(1u << kBack[f]);
            }
        }
    }
    // The connected pieces, by flood fill over those same steps.
    scratch.region.assign(scratch.stamp.size(), 0);
    std::vector<std::size_t> pending;
    std::uint16_t next = 0;
    for (std::size_t seed = 0; seed < scratch.region.size(); ++seed) {
        if (!scratch.open[seed] || scratch.region[seed] != 0) continue;
        if (next == 0xFFFF) break; // a map cannot have this many; stop numbering
        ++next;
        scratch.region[seed] = next;
        pending.push_back(seed);
        while (!pending.empty()) {
            const std::size_t cell = pending.back();
            pending.pop_back();
            const int tx = static_cast<int>(cell % static_cast<std::size_t>(cols));
            const int ty = static_cast<int>(cell / static_cast<std::size_t>(cols));
            for (std::size_t k = 0; k < std::size(kAStarNeighbours); ++k) {
                if ((scratch.steps[cell] & (1u << k)) == 0) continue;
                const std::size_t n = at(tx + kAStarNeighbours[k].dx, ty + kAStarNeighbours[k].dy);
                if (scratch.region[n] != 0) continue;
                scratch.region[n] = next;
                pending.push_back(n);
            }
        }
    }
}

// Find a route for the bot.
// Time O(nodes log nodes + T), space O(nodes + S) (including grid setup and ray tests).
bool GameServer::botFindPath(Realm realm, Vec2 start, Vec2 goal, std::vector<Vec2>& out) {
    // 8-connected, octile heuristic, no corner cutting, over the walk grid
    // (botBuildWalkGrid), with each end moved onto it when it is not: the
    // start to the nearest tile the bot can see the centre of, the goal to
    // the nearest tile the start can reach. Bounded by kBotPathMaxNodes per
    // call and by a per-tick budget above that, so a whole raid replanning
    // together cannot dominate a frame.
    out.clear();
    // THIS REALM's own grid dimensions, asked of the terrain rather than
    // assumed: a map states its own size, the staged maps are four different
    // sizes, and sizing the search to another one's walks it off the end of
    // the world the bot is actually standing in.
    const int cols = terrain_->tileCols(realm);
    const int rows = terrain_->tileRows(realm);
    if (cols <= 0 || rows <= 0 || terrain_->isEndless(realm)) return false;

    // One scratch per realm: the tables are indexed by tile, so a shared one
    // would resize and clear itself on every search that followed a search in
    // a differently sized map. The walk grid is built with it, once: the
    // server never edits its terrain.
    if (botPath_.size() <= realmIndex(realm)) botPath_.resize(realmIndex(realm) + 1);
    BotPathScratch& scratch = botPath_[realmIndex(realm)];
    const std::size_t cells = static_cast<std::size_t>(cols) * static_cast<std::size_t>(rows);
    if (scratch.cols != cols || scratch.rows != rows || scratch.stamp.size() != cells) {
        scratch.cols = cols;
        scratch.rows = rows;
        scratch.gScore.assign(cells, 0.0);
        scratch.cameFrom.assign(cells, -1);
        scratch.stamp.assign(cells, 0);
        scratch.stampValue = 0;
        botBuildWalkGrid(realm, scratch);
    }
    // Check whether the bot can enter this tile.
    // Callback time O(1), space O(1).
    const auto open = [&](int tx, int ty) {
        return tx >= 0 && ty >= 0 && tx < cols && ty < rows &&
               scratch.open[static_cast<std::size_t>(ty) * cols + tx] != 0;
    };

    int sx = Terrain::toTileCoord(start.x);
    int sy = Terrain::toTileCoord(start.y);
    int gx = Terrain::toTileCoord(goal.x);
    int gy = Terrain::toTileCoord(goal.y);
    if (sx < 0 || sy < 0 || sx >= cols || sy >= rows) return false;

    // A bot is often in the open part of a tile whose centre is not -- along
    // every wall -- so the search may have to start a tile or two over. The
    // nearest such centre in plain sight, and that centre becomes the path's
    // first waypoint.
    bool startMoved = false;
    if (!open(sx, sy) || botRayHitsWall(realm, start, Terrain::tileCenter(sx, sy))) {
        int bestX = 0;
        int bestY = 0;
        double bestSq = -1.0;
        for (int r = 1; r <= 2 && bestSq < 0.0; ++r) {
            for (int dy = -r; dy <= r; ++dy) {
                for (int dx = -r; dx <= r; ++dx) {
                    if (std::abs(dx) != r && std::abs(dy) != r) continue;
                    if (!open(sx + dx, sy + dy)) continue;
                    const Vec2 centre = Terrain::tileCenter(sx + dx, sy + dy);
                    const double sq = distanceSq(start, centre);
                    if (bestSq >= 0.0 && sq >= bestSq) continue;
                    if (botRayHitsWall(realm, start, centre)) continue;
                    bestX = sx + dx;
                    bestY = sy + dy;
                    bestSq = sq;
                }
            }
        }
        if (bestSq < 0.0) return false;
        sx = bestX;
        sy = bestY;
        startMoved = true;
    }

    // The goal, likewise onto the grid -- and into the start's own piece of
    // it: a goal the bot cannot reach becomes the nearest point near it that
    // it can, and one with no such point fails here, unsearched.
    const std::uint16_t home = scratch.region[static_cast<std::size_t>(sy) * cols + sx];
    if (home == 0) return false;
    // Get the reachable.
    // Callback time O(1), space O(1).
    const auto reachable = [&](int tx, int ty) {
        return open(tx, ty) && scratch.region[static_cast<std::size_t>(ty) * cols + tx] == home;
    };
    if (!reachable(gx, gy)) {
        bool snapped = false;
        for (int r = 1; r <= 4 && !snapped; ++r) {
            for (int dy = -r; dy <= r && !snapped; ++dy) {
                for (int dx = -r; dx <= r && !snapped; ++dx) {
                    // Only the shell at radius r.
                    if (std::abs(dx) != r && std::abs(dy) != r) continue;
                    if (!reachable(gx + dx, gy + dy)) continue;
                    gx += dx;
                    gy += dy;
                    snapped = true;
                }
            }
        }
        if (!snapped) return false;
    }
    if (sx == gx && sy == gy) {
        // Already there, unless getting onto the grid was itself the move.
        if (!startMoved) return false;
        out.push_back(Terrain::tileCenter(sx, sy));
        return true;
    }
    // A wrap would make every stale entry suddenly "match", so the table is
    // cleared once in the four-billionth search rather than compared against a
    // live set every read.
    if (++scratch.stampValue == 0xFFFFFFFFu) {
        std::fill(scratch.stamp.begin(), scratch.stamp.end(), 0u);
        scratch.stampValue = 1;
    }
    const std::uint32_t stamp = scratch.stampValue;

    scratch.heapF.clear();
    scratch.heapX.clear();
    scratch.heapY.clear();
    scratch.heapSize = 0;
    // Update the heap push.
    // Callback time O(depth), space O(1) (amortized).
    const auto heapPush = [&](double f, int tx, int ty) {
        scratch.heapF.push_back(f);
        scratch.heapX.push_back(tx);
        scratch.heapY.push_back(ty);
        std::size_t i = scratch.heapSize++;
        while (i > 0) {
            const std::size_t parent = (i - 1) / 2;
            if (scratch.heapF[parent] <= scratch.heapF[i]) break;
            std::swap(scratch.heapF[parent], scratch.heapF[i]);
            std::swap(scratch.heapX[parent], scratch.heapX[i]);
            std::swap(scratch.heapY[parent], scratch.heapY[i]);
            i = parent;
        }
    };
    double popF = 0;
    int popX = 0;
    int popY = 0;
    // Update the heap pop.
    // Callback time O(iterations), space O(1).
    const auto heapPop = [&]() {
        popF = scratch.heapF[0];
        popX = scratch.heapX[0];
        popY = scratch.heapY[0];
        --scratch.heapSize;
        if (scratch.heapSize == 0) {
            scratch.heapF.clear();
            scratch.heapX.clear();
            scratch.heapY.clear();
            return;
        }
        scratch.heapF[0] = scratch.heapF[scratch.heapSize];
        scratch.heapX[0] = scratch.heapX[scratch.heapSize];
        scratch.heapY[0] = scratch.heapY[scratch.heapSize];
        scratch.heapF.pop_back();
        scratch.heapX.pop_back();
        scratch.heapY.pop_back();
        std::size_t i = 0;
        while (true) {
            const std::size_t left = 2 * i + 1;
            const std::size_t right = 2 * i + 2;
            std::size_t smallest = i;
            if (left < scratch.heapSize && scratch.heapF[left] < scratch.heapF[smallest]) {
                smallest = left;
            }
            if (right < scratch.heapSize && scratch.heapF[right] < scratch.heapF[smallest]) {
                smallest = right;
            }
            if (smallest == i) break;
            std::swap(scratch.heapF[i], scratch.heapF[smallest]);
            std::swap(scratch.heapX[i], scratch.heapX[smallest]);
            std::swap(scratch.heapY[i], scratch.heapY[smallest]);
            i = smallest;
        }
    };

    const std::size_t startIndex = static_cast<std::size_t>(sy) * cols + sx;
    scratch.gScore[startIndex] = 0.0;
    scratch.cameFrom[startIndex] = -1;
    scratch.stamp[startIndex] = stamp;
    heapPush(octileHeuristic(sx, sy, gx, gy), sx, sy);

    int expanded = 0;
    while (scratch.heapSize > 0 && expanded < kBotPathMaxNodes) {
        heapPop();
        const double f = popF;
        const int tx = popX;
        const int ty = popY;

        if (tx == gx && ty == gy) {
            // Reconstruct from the goal back to the start, exclusive.
            scratch.path.clear();
            std::size_t index = static_cast<std::size_t>(ty) * cols + tx;
            while (index != startIndex) {
                const int px = static_cast<int>(index % static_cast<std::size_t>(cols));
                const int py = static_cast<int>(index / static_cast<std::size_t>(cols));
                scratch.path.push_back(Terrain::tileCenter(px, py));
                if (scratch.stamp[index] != stamp) break;
                const std::int32_t previous = scratch.cameFrom[index];
                if (previous < 0) break;
                index = static_cast<std::size_t>(previous);
            }
            // Exclusive of the bot's own tile, but not of one it was moved to.
            if (startMoved) scratch.path.push_back(Terrain::tileCenter(sx, sy));
            out.assign(scratch.path.rbegin(), scratch.path.rend());
            return !out.empty();
        }
        ++expanded;

        const std::size_t index = static_cast<std::size_t>(ty) * cols + tx;
        // Stale heap entry: the node was re-pushed with a lower f.
        if (scratch.stamp[index] != stamp) continue;
        const double g = scratch.gScore[index];
        if (f > g + octileHeuristic(tx, ty, gx, gy) + 1e-9) continue;

        // Bounds, corners and walls were all settled when the grid was built.
        const std::uint8_t steps = scratch.steps[index];
        for (std::size_t k = 0; k < std::size(kAStarNeighbours); ++k) {
            if ((steps & (1u << k)) == 0) continue;
            const Neighbour& step = kAStarNeighbours[k];
            const int nx = tx + step.dx;
            const int ny = ty + step.dy;
            const double tentative = g + step.cost;
            const std::size_t neighbourIndex = static_cast<std::size_t>(ny) * cols + nx;
            const bool seen = scratch.stamp[neighbourIndex] == stamp;
            if (!seen || tentative < scratch.gScore[neighbourIndex]) {
                scratch.stamp[neighbourIndex] = stamp;
                scratch.gScore[neighbourIndex] = tentative;
                scratch.cameFrom[neighbourIndex] = static_cast<std::int32_t>(index);
                heapPush(tentative + octileHeuristic(nx, ny, gx, gy), nx, ny);
            }
        }
    }
    return false;
}

// Follow the bot's path.
// Time O(nodes + T), space O(S).
bool GameServer::botFollowPath(Bot& bot, double nowMillis, Vec2 goal, double speedMultiplier,
                               double avoidStrength, Entity engaging) {
    const Transform* transform = world_.tryGet<Transform>(bot.entity);
    if (transform == nullptr) return false;
    const Vec2 at = transform->position;
    BotAiState& ai = bot.ai;

    // Nothing between here and there: walk. A* is for getting around walls,
    // and running it for a goal in plain sight produces tile-centre waypoints
    // that are strictly worse than a straight line.
    if (!botRayHitsWall(bot.realm, at, goal)) {
        botClearPath(ai);
        const Vec2 toward = goal - at;
        const double dist = std::max(1e-6, toward.length());
        botDrive(bot, toward / dist, speedMultiplier, avoidStrength, 1.0, engaging);
        return true;
    }

    const int goalTx = Terrain::toTileCoord(goal.x);
    const int goalTy = Terrain::toTileCoord(goal.y);

    // A path walked to its end -- not the EMPTY one a failed search caches
    // below. Counted as walked out, that one went stale on the very next tick,
    // so the search it is there to save ran again every tick; back when nearly
    // every search failed, those reruns were most of what the bots cost the
    // server.
    const bool exhausted = ai.hasPath && !ai.pathNodes.empty() && ai.pathIndex >= ai.pathNodes.size();
    const bool goalMoved = !ai.hasPathGoal ||
                           std::abs(ai.pathGoalTileX - goalTx) > kBotPathGoalInvalidateTiles ||
                           std::abs(ai.pathGoalTileY - goalTy) > kBotPathGoalInvalidateTiles;

    bool stale =
        !ai.hasPath || nowMillis - ai.pathCreatedMillis > kBotPathStaleMillis || exhausted || goalMoved;

    // Staleness may not force a recompute more often than the repath floor:
    // the bot keeps following a slightly stale path meanwhile. A bot with NO
    // usable path is exempt -- without one it cannot move at all. Chasing a
    // moving boss otherwise invalidates the goal every couple of ticks and
    // drains the whole per-tick budget forever.
    const bool usable = ai.hasPath && !exhausted && !ai.pathNodes.empty();
    if (stale && usable && ai.hasRepathed &&
        nowMillis - ai.lastRepathMillis < kBotPathMinRepathMillis) {
        stale = false;
    }

    if (stale) {
        if (botPathBudget_ <= 0) return false;
        --botPathBudget_;
        ai.hasRepathed = true;
        ai.lastRepathMillis = nowMillis;
        ai.pathIndex = 0;
        ai.pathGoalTileX = goalTx;
        ai.pathGoalTileY = goalTy;
        ai.hasPathGoal = true;
        ai.pathCreatedMillis = nowMillis;
        ai.hasPath = true;
        // A failed search caches an EMPTY path rather than nothing, so a
        // blocked bot does not burn the budget every tick; it retries once the
        // cache goes stale.
        if (!botFindPath(bot.realm, at, goal, ai.pathNodes)) {
            ai.pathNodes.clear();
            return false;
        }
    }

    // Skip waypoints already reached; movement smoothing routinely overshoots.
    const double reachedSq = kBotPathWaypointReachedDist * kBotPathWaypointReachedDist;
    while (ai.pathIndex < ai.pathNodes.size() &&
           distanceSq(ai.pathNodes[ai.pathIndex], at) < reachedSq) {
        ++ai.pathIndex;
    }
    if (ai.pathIndex >= ai.pathNodes.size()) return false;

    // Greedy line-of-sight smoothing: skip ahead to the farthest waypoint in
    // sight. Without it bots steer tile centre to tile centre, which is a
    // visible zigzag that becomes fast left-right snapping under powder's
    // doubled speed. The full multi-ray pass only runs on its own interval;
    // between passes one ray re-validates the current waypoint and, if the bot
    // has slid behind a corner, the full pass runs immediately.
    const bool needFullSmooth = !ai.hasSmoothed ||
                                nowMillis - ai.lastSmoothMillis >= kBotPathSmoothIntervalMillis ||
                                botRayHitsWall(bot.realm, at, ai.pathNodes[ai.pathIndex]);
    if (needFullSmooth) {
        ai.hasSmoothed = true;
        ai.lastSmoothMillis = nowMillis;
        while (ai.pathIndex + 1 < ai.pathNodes.size() &&
               !botRayHitsWall(bot.realm, at, ai.pathNodes[ai.pathIndex + 1])) {
            ++ai.pathIndex;
        }
    }

    const Vec2 toward = ai.pathNodes[ai.pathIndex] - at;
    const double dist = std::max(1e-6, toward.length());
    botDrive(bot, toward / dist, speedMultiplier, avoidStrength, 1.0, engaging);
    return true;
}

// Get the bot strafe direction.
// Time O(1), space O(1).
int GameServer::botStrafeDirection(Bot& bot, double nowMillis) {
    BotAiState& ai = bot.ai;
    if (ai.strafeDir == 0) {
        ai.strafeDir = (bot.id & 1u) == 0u ? 1 : -1;
        ai.strafeFlipMillis =
            nowMillis + botRng_.range(kBotStrafeFlipMinMillis, kBotStrafeFlipMaxMillis);
    } else if (nowMillis >= ai.strafeFlipMillis) {
        ai.strafeDir = -ai.strafeDir;
        ai.strafeFlipMillis =
            nowMillis + botRng_.range(kBotStrafeFlipMinMillis, kBotStrafeFlipMaxMillis);
    }
    return ai.strafeDir;
}

// ---------------------------------------------------------------------------
// Per-tick indexes
// ---------------------------------------------------------------------------

// Note the boss sighting.
// Time O(items + entities), space O(1) (expected, amortized).
void GameServer::noteBossSighting(Entity boss, double nowMillis) {
    if (boss == NULL_ENTITY || !world_.isAlive(boss)) return;
    // The true spawn moment, from the system that did the spawning. The index
    // sweep below stamps first SIGHT, which for a boss that appeared while the
    // controller was between passes is a tick late and, for one that was
    // already standing when the server came up, is meaningless -- and "most
    // recently spawned" is exactly what a raid picker ranks on.
    botBossFirstSeen_[boss] = nowMillis;

    // Bounded, oldest dropped first: a callout is on a minute-long cooldown,
    // so what matters is that the newest events survive to be shouted about.
    constexpr std::size_t kMaxBossAlerts = 8;
    if (std::find(botBossAlerts_.begin(), botBossAlerts_.end(), boss) != botBossAlerts_.end()) {
        return;
    }
    if (botBossAlerts_.size() >= kMaxBossAlerts) botBossAlerts_.erase(botBossAlerts_.begin());
    botBossAlerts_.push_back(boss);
}

// Rebuild the bot boss index.
// Time O(items + bosses + mobs * bytes), space O(bytes) (expected).
void GameServer::rebuildBotBossIndex(double nowMillis) {
    botBosses_.clear();
    Query<MobTag, MobType, Transform> mobs{world_};
    // Collect matching mobs.
    // Callback time O(bytes), space O(bytes) (expected, amortized).
    mobs.each([&](Entity e, MobTag&, MobType& type, Transform& at) {
        if (!isBotBossTier(type.rarity)) return;
        // A wave's super is stock, on a disc no bot can reach.
        if (at.realm == kWavesRealm) return;
        if (world_.has<Dead>(e) || world_.has<Pet>(e)) return;
        if (excludedMobType(type.configIndex)) return;
        botBosses_.push_back(e);
        botBossFirstSeen_.emplace(e, nowMillis);
    });

    // Forget the ones that are gone, or both maps grow for the life of the
    // server. Handles carry a generation, so a recycled slot is a new key.
    if (botBossFirstSeen_.size() > 64) {
        for (auto it = botBossFirstSeen_.begin(); it != botBossFirstSeen_.end();) {
            it = (world_.isAlive(it->first) && !world_.has<Dead>(it->first))
                     ? std::next(it)
                     : botBossFirstSeen_.erase(it);
        }
    }
    if (botAnnouncedBosses_.size() > 32) {
        for (auto it = botAnnouncedBosses_.begin(); it != botAnnouncedBosses_.end();) {
            it = (world_.isAlive(it->first) && !world_.has<Dead>(it->first))
                     ? std::next(it)
                     : botAnnouncedBosses_.erase(it);
        }
    }
}

// Rebuild the bot mob heat.
// Time O(n^2 + T), space O(rows + S).
void GameServer::rebuildBotMobHeat() {
    // One grid per realm THAT HAS A BOT IN IT. A single world-wide grid was
    // fine while every bot stood on one map; with the population spread over
    // the biomes it would have a desert mob's cell voting on where a garden
    // bot should work, because the two maps' coordinates overlap exactly.
    botMobHeat_.resize(kMaxRealms);
    std::vector<bool> wanted(kMaxRealms, false);
    for (const Bot& bot : bots_)
        if (!terrain_->isEndless(bot.realm)) wanted[realmIndex(bot.realm)] = true;
    for (std::size_t i = 0; i < botMobHeat_.size(); ++i) {
        BotHeatGrid& grid = botMobHeat_[i];
        if (!wanted[i]) {
            // A biome the population has left. Emptied rather than zeroed, so
            // the sweep below can skip its mobs on the cheap test.
            grid.cells.clear();
            grid.cols = 0;
            grid.rows = 0;
            continue;
        }
        const Vec2 extent = terrain_->realmExtent(static_cast<Realm>(i));
        const int cols = std::max(1, static_cast<int>(std::ceil(extent.x / kBotHeatCellSize)));
        const int rows = std::max(1, static_cast<int>(std::ceil(extent.y / kBotHeatCellSize)));
        if (grid.cols != cols || grid.rows != rows) {
            grid.cols = cols;
            grid.rows = rows;
            grid.cells.assign(static_cast<std::size_t>(cols) * rows, 0);
        } else {
            std::fill(grid.cells.begin(), grid.cells.end(), std::uint16_t{0});
        }
    }

    Query<MobTag, MobType, Transform> mobs{world_};
    // Count matching mobs.
    // Callback time O(items + bytes), space O(bytes).
    mobs.each([&](Entity e, MobTag&, MobType& type, Transform& transform) {
        BotHeatGrid& grid = botMobHeat_[realmIndex(transform.realm)];
        if (grid.cells.empty()) return; // no bot works this realm
        if (world_.has<Dead>(e) || world_.has<Pet>(e)) return;
        if (excludedMobType(type.configIndex)) return;
        // A mob a person is standing next to is not one a bot may take
        // (kBotPlayerClaimRadius), so counting it here would send bots to work
        // ground whose mobs they are not allowed to touch.
        for (const RealmPoint& spot : botHumanSpots_) {
            if (spot.realm != transform.realm) continue;
            if (distanceSq(spot.position, transform.position) <
                kBotPlayerClaimRadius * kBotPlayerClaimRadius) {
                return;
            }
        }
        const int cx = static_cast<int>(transform.position.x / kBotHeatCellSize);
        const int cy = static_cast<int>(transform.position.y / kBotHeatCellSize);
        if (cx < 0 || cy < 0 || cx >= grid.cols || cy >= grid.rows) return;
        std::uint16_t& cell = grid.cells[static_cast<std::size_t>(cy) * grid.cols + cx];
        if (cell < 0xFFFFu) ++cell;
    });
}

// Look up the bot mob heat at the given position.
// Time O(1), space O(1).
int GameServer::botMobHeatAt(Realm realm, Vec2 at) const {
    if (botMobHeat_.size() <= realmIndex(realm)) return 0;
    const BotHeatGrid& grid = botMobHeat_[realmIndex(realm)];
    if (grid.cells.empty()) return 0;
    const int cx = static_cast<int>(at.x / kBotHeatCellSize);
    const int cy = static_cast<int>(at.y / kBotHeatCellSize);
    if (cx < 0 || cy < 0 || cx >= grid.cols || cy >= grid.rows) return 0;
    // The cell and its eight neighbours: a bot works a patch about this wide,
    // so what matters is what is around the point rather than what is in the
    // one cell it happens to land in.
    int total = 0;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            const int nx = cx + dx;
            const int ny = cy + dy;
            if (nx < 0 || ny < 0 || nx >= grid.cols || ny >= grid.rows) continue;
            total += grid.cells[static_cast<std::size_t>(ny) * grid.cols + nx];
        }
    }
    return total;
}

// Compute the bot raid slots.
// Time O(bots + targets + T), space O(bots + targets + S) (including raid assignment).
void GameServer::computeBotRaidSlots(double nowMillis) {
    // Each raiding bot owns a fixed angular slot around its rally point, so a
    // raid spreads evenly around the boss rather than stacking on one side,
    // and the crowd is sized off how many of them there are.
    botRaidSlots_.clear();

    std::unordered_map<std::uint64_t, std::vector<std::size_t>> buckets;
    for (std::size_t i = 0; i < bots_.size(); ++i) {
        const Bot& bot = bots_[i];
        if (bot.entity == NULL_ENTITY || !world_.isAlive(bot.entity)) continue;
        if (world_.has<Dead>(bot.entity)) continue;

        Vec2 anchor;
        if (!activeForcedRaidAnchor(nowMillis, bot.realm, anchor)) {
            double distance = 0;
            if (!botNearestBoss(bot, anchor, distance)) continue;
        }
        // Keyed by realm as well as by point: two maps' coordinates overlap
        // exactly, so a garden crowd and a desert crowd standing on the same
        // numbers would be handed slots out of one ring.
        buckets[raidBucketKey(anchor) ^ (static_cast<std::uint64_t>(realmIndex(bot.realm)) << 1)]
            .push_back(i);
    }

    for (auto& entry : buckets) {
        std::vector<std::size_t>& members = entry.second;
        // Sorted by id, so the slots do not shuffle from tick to tick.
        std::sort(members.begin(), members.end(),
                  // Compare members for sorting.
                  // Callback time O(1), space O(1).
                  [&](std::size_t a, std::size_t b) { return bots_[a].id < bots_[b].id; });
        const double count = static_cast<double>(members.size());
        const double crowd = std::max(kBotRaidRingMin, count * kBotRaidRingPerRaider);
        for (std::size_t i = 0; i < members.size(); ++i) {
            botRaidSlots_[bots_[members[i]].entity] =
                BotRaidSlot{(static_cast<double>(i) / count) * kTau, crowd};
        }
    }
}

// ---------------------------------------------------------------------------
// Raids
// ---------------------------------------------------------------------------

namespace {

/// Squared distance to the nearest live human, or the largest double when
/// nobody is connected -- in which case recency alone decides the raid target.
/// Get the dist squared to nearest human.
/// Time O(sessions), space O(1).
double distSqToNearestHuman(const World& world,
                            const std::unordered_map<net::ConnectionId, Session>& sessions,
                            RealmPoint at) {
    double best = std::numeric_limits<double>::max();
    for (const auto& entry : sessions) {
        const Session& session = entry.second;
        if (!session.playing()) continue;
        if (world.has<Dead>(session.entity)) continue;
        const Transform* transform = world.tryGet<Transform>(session.entity);
        if (transform == nullptr || transform->realm != at.realm) continue;
        best = std::min(best, distanceSq(transform->position, at.position));
    }
    return best;
}

} // namespace

// Get the best raid boss.
// Time O(bosses * sessions), space O(1) (expected).
Entity GameServer::bestRaidBoss(std::optional<Realm> realm, std::optional<Vec2> within,
                                bool humanTieBreak) const {
    Entity best = NULL_ENTITY;
    bool preferEternal = false;
    double bestSeen = 0;
    double bestHumanDistSq = 0;

    for (const Entity boss : botBosses_) {
        if (!world_.isAlive(boss) || world_.has<Dead>(boss)) continue;
        const MobType* type = world_.tryGet<MobType>(boss);
        const Transform* bossAt = world_.tryGet<Transform>(boss);
        if (type == nullptr || bossAt == nullptr) continue;
        if (realm && bossAt->realm != *realm) continue;
        // Gated BEFORE the preference below: an eternal out of reach must not
        // discard the supers that are in it.
        if (within && distanceSq(bossAt->position, *within) > kBotBossRallyRange * kBotBossRallyRange) {
            continue;
        }
        // An eternal outranks every super outright: the first one seen discards
        // whatever supers were collected, and supers stop counting from then
        // on.
        const bool eternal = type->rarity == Rarity::Eternal;
        if (!eternal && preferEternal) continue;
        if (eternal && !preferEternal) {
            preferEternal = true;
            best = NULL_ENTITY;
        }
        // Apex is a boss tier for the notice table and for target priority,
        // but the raid POOL only ever admits supers and eternals.
        if (!eternal && type->rarity != Rarity::Super) continue;

        const auto seenIt = botBossFirstSeen_.find(boss);
        const double seen = seenIt == botBossFirstSeen_.end() ? 0.0 : seenIt->second;
        // Only walked when it can decide something: it is a pass over every
        // session per candidate.
        const double humanDistSq =
            humanTieBreak ? distSqToNearestHuman(world_, sessions_, {bossAt->position, bossAt->realm})
                          : 0.0;
        if (best == NULL_ENTITY || seen > bestSeen ||
            (humanTieBreak && seen == bestSeen && humanDistSq < bestHumanDistSq)) {
            best = boss;
            bestSeen = seen;
            bestHumanDistSq = humanDistSq;
        }
    }
    return best;
}

// Check the bot nearest boss.
// Time O(bosses * sessions), space O(1).
bool GameServer::botNearestBoss(const Bot& bot, Vec2& out, double& distOut) {
    // Only bosses within rally range of THIS bot. Without the range gate every
    // bot in the world rallies on any boss anywhere, which is a map-wide
    // stampede rather than a raid. Among those in range, eternals beat supers,
    // then most recently seen, then proximity to a human.
    const Transform* transform = world_.tryGet<Transform>(bot.entity);
    if (transform == nullptr) return false;
    const Vec2 at = transform->position;

    // In this bot's own realm, too. Another biome's boss is not a boss this
    // bot can walk to: the two maps are separate coordinate spaces, and a
    // rally onto one would send the bot to an empty field with the same
    // numbers on it.
    const Entity best = bestRaidBoss(transform->realm, at, true);
    if (best == NULL_ENTITY) return false;
    out = world_.get<Transform>(best).position;
    distOut = (out - at).length();
    return true;
}

// Trigger the bot raid.
// Time O(bots + bosses * sessions), space O(1).
bool GameServer::triggerBotRaid(double nowMillis) {
    // The best boss in the WORLD, ignoring distance: eternals strictly first,
    // then most recently seen, then whichever is closest to a human. That
    // makes bots commit to a fresh boss bothering somebody rather than to
    // whatever stale one happens to come first out of the world.
    const Entity best = bestRaidBoss(std::nullopt, std::nullopt, true);

    if (best == NULL_ENTITY) {
        botForcedRaid_.active = false;
        return false;
    }
    botForcedRaid_.active = true;
    botForcedRaid_.at = world_.get<Transform>(best).position;
    botForcedRaid_.realm = world_.get<Transform>(best).realm;
    botForcedRaid_.untilMillis = nowMillis + kBotForcedRaidMillis;
    // Every cached path IN THAT BIOME now aims at the wrong place. The bots
    // working the other biomes were not called and carry on as they were.
    for (Bot& bot : bots_) {
        if (bot.realm != botForcedRaid_.realm) continue;
        botClearPath(bot.ai);
        bot.ai.homeReached = false;
    }
    return true;
}

// Get the active forced raid anchor.
// Time O(bosses * sessions), space O(1).
bool GameServer::activeForcedRaidAnchor(double nowMillis, Realm realm, Vec2& out) {
    if (!botForcedRaid_.active) return false;
    if (nowMillis > botForcedRaid_.untilMillis) {
        botForcedRaid_.active = false;
        return false;
    }
    // A rally is one boss standing in one biome. The bots in the others were
    // never called: they cannot reach it, and marching them to the same
    // coordinates in their own map is how a raid becomes a crowd of flowers
    // standing on nothing.
    if (realm != botForcedRaid_.realm) return false;
    // Refresh the rally point to a live boss of the preferred tier, so bots
    // home in on something that is still there rather than on a stale point.
    // With no human tie-break, as this refresh has always been: between two
    // bosses first seen on the same tick it keeps whichever it met first,
    // where the pick that called the raid takes the one nearer a human. Kept
    // deliberately rather than aligned -- the two disagree only on an exact
    // tie, and aligning them would change which boss a running rally follows.
    const Entity best = bestRaidBoss(realm, std::nullopt, false);
    if (best == NULL_ENTITY) {
        botForcedRaid_.active = false;
        return false;
    }
    botForcedRaid_.at = world_.get<Transform>(best).position;
    out = botForcedRaid_.at;
    return true;
}

// Announce new bosses.
// Time O(n^2 + T), space O(bytes + S) (expected, amortized).
void GameServer::announceNewBosses(double nowMillis) {
    // First pass: silently absorb every boss that was already alive when the
    // controller came up, so a restart does not produce a burst of callouts
    // for the whole standing wave.
    if (!botBossAnnounceReady_) {
        for (const Entity boss : botBosses_)
            botAnnouncedBosses_[boss] = true;
        botBossAnnounceReady_ = true;
        // A full cooldown before the very first real announcement, too.
        botNextBossAnnounceMillis_ =
            nowMillis + botRng_.range(kBotBossAnnounceMinMillis, kBotBossAnnounceMaxMillis);
        return;
    }
    // What the spawner reported, before whatever the sweep found: a boss that
    // appeared thirty seconds ago is worth shouting about, and one that has
    // been standing in a corner since the map was stocked is not news. Dead
    // ones are dropped here rather than left to age out.
    while (!botBossAlerts_.empty()) {
        const Entity front = botBossAlerts_.front();
        if (world_.isAlive(front) && !world_.has<Dead>(front) &&
            botAnnouncedBosses_.count(front) == 0) {
            break;
        }
        botBossAlerts_.erase(botBossAlerts_.begin());
    }

    if (nowMillis < botNextBossAnnounceMillis_) return;

    botCalloutQueue_.clear();
    botCalloutQueue_.insert(botCalloutQueue_.end(), botBossAlerts_.begin(), botBossAlerts_.end());
    botCalloutQueue_.insert(botCalloutQueue_.end(), botBosses_.begin(), botBosses_.end());

    for (const Entity boss : botCalloutQueue_) {
        if (!world_.isAlive(boss) || world_.has<Dead>(boss)) continue;
        if (botAnnouncedBosses_.count(boss) != 0) continue;
        const MobType* type = world_.tryGet<MobType>(boss);
        const Transform* transform = world_.tryGet<Transform>(boss);
        if (type == nullptr || transform == nullptr) continue;

        // The nearest live bot IN THAT BIOME does the shouting: the callout
        // is what rallies the bots onto the boss, and only the ones standing
        // in its map can go. A boss in a biome with no bots in it is left for
        // a later pass rather than shouted about by someone who cannot see it.
        const Bot* announcer = nullptr;
        double bestDistSq = std::numeric_limits<double>::max();
        for (const Bot& bot : bots_) {
            if (bot.entity == NULL_ENTITY || !world_.isAlive(bot.entity)) continue;
            if (world_.has<Dead>(bot.entity)) continue;
            const Transform* botTransform = world_.tryGet<Transform>(bot.entity);
            if (botTransform == nullptr || botTransform->realm != transform->realm) continue;
            const double distSq = distanceSq(botTransform->position, transform->position);
            if (distSq < bestDistSq) {
                bestDistSq = distSq;
                announcer = &bot;
            }
        }
        if (announcer == nullptr) continue;

        const char* tierWord = "super";
        const char* const* pool = kBossShoutSuper;
        std::size_t poolSize = std::size(kBossShoutSuper);
        if (type->rarity == Rarity::Eternal) {
            tierWord = "eternal";
            pool = kBossShoutEternal;
            poolSize = std::size(kBossShoutEternal);
        } else if (type->rarity == Rarity::Apex) {
            tierWord = "apex";
            pool = kBossShoutApex;
            poolSize = std::size(kBossShoutApex);
        }
        const Squad* squad = squads_.forMember(SquadMemberId::ofBot(announcer->entity));

        // A {code} template only makes sense from a bot that is in a squad.
        std::string shout;
        for (int attempt = 0; attempt < 8; ++attempt) {
            shout = pool[botRng_.below(static_cast<std::uint32_t>(poolSize))];
            if (squad != nullptr || shout.find("{code}") == std::string::npos) break;
        }
        if (squad == nullptr && shout.find("{code}") != std::string::npos) {
            shout = "{tier} {mob}";
        }
        replaceAll(shout, "{tier}", tierWord);
        // Typed the way a player types it: the display name, lower case.
        replaceAll(shout, "{mob}", lowerCase(content().mob(type->configIndex).name));
        if (squad != nullptr) replaceAll(shout, "{code}", squad->id);

        broadcastChat(net::ChatChannel::Global, announcer->name, shout);
        botAnnouncedBosses_[boss] = true;
        botBossAlerts_.erase(std::remove(botBossAlerts_.begin(), botBossAlerts_.end(), boss),
                             botBossAlerts_.end());
        botNextBossAnnounceMillis_ =
            nowMillis + botRng_.range(kBotBossAnnounceMinMillis, kBotBossAnnounceMaxMillis);
        // Rally everyone: the chat handler's own trigger cannot fire for a
        // line the server emitted itself. Not for an apex: apex never
        // rallies anybody, and the raid would land on some other boss.
        if (type->rarity != Rarity::Apex) triggerBotRaid(nowMillis);
        return; // One announcement per pass.
    }
}

// ---------------------------------------------------------------------------
// Squads
// ---------------------------------------------------------------------------

// Update the bot squads.
// Time O(bots * items + bots * bytes + T), space O(bytes + S).
void GameServer::updateBotSquads(double nowMillis) {
    for (Bot& bot : bots_) {
        if (bot.entity == NULL_ENTITY || !world_.isAlive(bot.entity)) continue;
        if (world_.has<Dead>(bot.entity)) continue;

        if (nowMillis < bot.ai.nextSquadMillis) continue;
        // Jittered, so bots do not all evaluate on the same tick.
        bot.ai.nextSquadMillis = nowMillis + kBotSquadTickMillis + botRng_.unit() * 4000.0;

        const SquadMemberId member = SquadMemberId::ofBot(bot.entity);
        if (squads_.forMember(member) != nullptr) continue;

        // Joining an existing public squad comes first: a bot that hosts is
        // only useful once somebody can find it. Only the squads in this
        // bot's own biome: a squad is one party working one map, and the
        // party HUD of a squad whose bot is three biomes away shows a dot
        // nobody can walk to.
        std::vector<const Squad*> open = squads_.publicSquads();
        open.erase(
            std::remove_if(open.begin(), open.end(),
                           // Choose which open to remove.
                           // Callback time O(T), space O(S) (including squadAcceptsBiome()).
                           [&](const Squad* squad) { return !squadAcceptsBiome(*squad, member); }),
            open.end());
        if (!open.empty() && botRng_.chance(kBotSquadJoinChance)) {
            const std::string id = open[botRng_.below(static_cast<std::uint32_t>(open.size()))]->id;
            if (squads_.addBot(id, member).empty()) {
                if (Squad* joined = squads_.find(id)) {
                    sendSquadSystem(*joined, bot.name + " has joined the squad.");
                    broadcastSquadUpdate(*joined);
                }
            }
            continue;
        }

        // Occasionally host one. The bot advertises the code on its next boss
        // callout, through the {code} templates.
        if (botRng_.chance(kBotSquadCreateChance)) squads_.create(member, true, botRng_);
    }
}

// ---------------------------------------------------------------------------
// Loadout swaps
// ---------------------------------------------------------------------------

namespace {

/// The tier a swapped-in petal is rolled at: the best the bot already wears,
/// so an apex bot does not walk around with a permanently rolled apex petal
/// nobody else can craft, and a common bot is not handed something it could
/// never own.
/// Swap the rarity.
/// Time O(1), space O(1).
Rarity swapRarity(const Loadout& loadout, int floorIndex) {
    int best = 0;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const LoadoutSlot& slot = loadout.slots[static_cast<std::size_t>(i)];
        if (slot.empty()) continue;
        best = std::max(best, rarityIndex(slot.rarity));
    }
    return static_cast<Rarity>(std::max(floorIndex, best));
}

} // namespace

// Equip the bot's powder.
// Time O(bytes), space O(bytes).
void GameServer::botEquipPowder(Bot& bot) {
    BotAiState& ai = bot.ai;
    if (ai.powderSwapped) return;
    Loadout* loadout = world_.tryGet<Loadout>(bot.entity);
    if (loadout == nullptr) return;
    const std::uint16_t powder = content().petalIndex("powder");
    if (powder == kInvalidIndex) return;

    LoadoutSlot& slot = loadout->slots[0];
    // Already carrying one -- nothing to swap, and nothing to remember.
    if (slot.configIndex == powder) return;

    ai.powderOriginal = slot;
    ai.powderSwapped = true;
    slot = LoadoutSlot{};
    slot.configIndex = powder;
    slot.rarity = swapRarity(*loadout, kBotPowderMinRarityIndex);
}

// Update the bot unequip powder.
// Time O(1), space O(1).
void GameServer::botUnequipPowder(Bot& bot) {
    BotAiState& ai = bot.ai;
    if (!ai.powderSwapped) return;
    ai.powderSwapped = false;
    if (Loadout* loadout = world_.tryGet<Loadout>(bot.entity)) {
        loadout->slots[0] = ai.powderOriginal;
    }
}

// Equip the bot's yggdrasil.
// Time O(bytes), space O(bytes).
void GameServer::botEquipYggdrasil(Bot& bot) {
    BotAiState& ai = bot.ai;
    if (ai.yggSwapped) return;
    Loadout* loadout = world_.tryGet<Loadout>(bot.entity);
    if (loadout == nullptr) return;
    const std::uint16_t yggdrasil = content().petalIndex("yggdrasil");
    if (yggdrasil == kInvalidIndex) return;

    LoadoutSlot& slot = loadout->slots[1];
    if (slot.configIndex == yggdrasil) return;

    ai.yggOriginal = slot;
    ai.yggSwapped = true;
    slot = LoadoutSlot{};
    slot.configIndex = yggdrasil;
    slot.rarity = swapRarity(*loadout, 0);
}

// Update the bot unequip yggdrasil.
// Time O(1), space O(1).
void GameServer::botUnequipYggdrasil(Bot& bot) {
    BotAiState& ai = bot.ai;
    if (!ai.yggSwapped) return;
    ai.yggSwapped = false;
    if (Loadout* loadout = world_.tryGet<Loadout>(bot.entity)) {
        loadout->slots[1] = ai.yggOriginal;
    }
}

// Check the bot has nearby buddy.
// Time O(bots), space O(1).
bool GameServer::botHasNearbyBuddy(const Bot& bot, double range) const {
    const Transform* transform = world_.tryGet<Transform>(bot.entity);
    if (transform == nullptr) return false;
    const double rangeSq = range * range;
    for (const Bot& other : bots_) {
        if (other.entity == bot.entity || other.entity == NULL_ENTITY) continue;
        if (!world_.isAlive(other.entity) || world_.has<Dead>(other.entity)) continue;
        if (other.realm != bot.realm) continue;
        const Transform* otherTransform = world_.tryGet<Transform>(other.entity);
        if (otherTransform == nullptr) continue;
        if (distanceSq(otherTransform->position, transform->position) <= rangeSq) return true;
    }
    return false;
}

// Find the bot's revive target.
// Time O(bots + bytes), space O(bytes).
Entity GameServer::botFindReviveTarget(const Bot& bot, double nowMillis) const {
    // No yggdrasil, no revive capability, and no reason to make the trip. The
    // swap is checked first; a bot whose NATIVE loadout rolled a yggdrasil
    // also seeks corpses, because the petal works either way.
    if (!bot.ai.yggSwapped) {
        const Loadout* loadout = world_.tryGet<Loadout>(bot.entity);
        if (loadout == nullptr) return NULL_ENTITY;
        const std::uint16_t yggdrasil = content().petalIndex("yggdrasil");
        bool carries = false;
        for (int i = 0; i < kLoadoutActiveSlots && !carries; ++i) {
            carries = loadout->slots[static_cast<std::size_t>(i)].configIndex == yggdrasil;
        }
        if (!carries) return NULL_ENTITY;
    }

    const Transform* transform = world_.tryGet<Transform>(bot.entity);
    if (transform == nullptr) return NULL_ENTITY;
    const double rangeSq = kBotYggReviveSeekRange * kBotYggReviveSeekRange;

    Entity best = NULL_ENTITY;
    double bestDistSq = std::numeric_limits<double>::max();
    for (const Bot& other : bots_) {
        if (other.entity == bot.entity || other.entity == NULL_ENTITY) continue;
        if (!world_.isAlive(other.entity) || !world_.has<Dead>(other.entity)) continue;
        if (other.realm != bot.realm) continue;
        // A body its bandage carried through Undead cannot be raised yet; a
        // trip to it would only stand there.
        if (const Unrevivable* lock = world_.tryGet<Unrevivable>(other.entity)) {
            if (lock->active(nowMillis)) continue;
        }
        const Transform* otherTransform = world_.tryGet<Transform>(other.entity);
        if (otherTransform == nullptr) continue;
        const double distSq = distanceSq(otherTransform->position, transform->position);
        if (distSq > rangeSq || distSq >= bestDistSq) continue;
        best = other.entity;
        bestDistSq = distSq;
    }
    return best;
}

// ---------------------------------------------------------------------------
// Senses
// ---------------------------------------------------------------------------

// Update the bot sense.
// Time O(candidates + T), space O(S).
void GameServer::botSense(Bot& bot, double nowMillis, BotSenses& out) {
    out = BotSenses{};
    const Transform* transform = world_.tryGet<Transform>(bot.entity);
    if (transform == nullptr) return;
    BotAiState& ai = bot.ai;

    out.at = transform->position;
    const Body* body = world_.tryGet<Body>(bot.entity);
    out.bodyRadius = body != nullptr ? body->radius : kPlayerBaseRadius;
    out.reach = botPetalReach(bot, kPetalOrbitAttackGap);

    // Damage taken since last tick. Nothing tells the controller it was hit,
    // and nothing needs to: the health it remembers from last tick is the
    // whole signal, and it costs one comparison.
    const Health* health = world_.tryGet<Health>(bot.entity);
    if (health != nullptr) {
        out.healthRatio = health->max > 0 ? clamp(health->current / health->max, 0.0, 1.0) : 1.0;
        if (ai.lastHealth >= 0.0 && health->current < ai.lastHealth - 1e-6) {
            ai.hurtUntilMillis = nowMillis + kBotAggressorMemoryMillis;
            // Being hit is when a player jukes. Rate-limited by the strafe
            // timer itself, so a mob chewing on a bot cannot make it stutter.
            if (botRng_.chance(0.3) && nowMillis + 900.0 < ai.strafeFlipMillis) {
                ai.strafeDir = -ai.strafeDir;
                ai.strafeFlipMillis =
                    nowMillis + botRng_.range(kBotStrafeFlipMinMillis, kBotStrafeFlipMaxMillis);
            }
        }
        ai.lastHealth = health->current;
    }

    // How far off its patch a target may be before it is somebody else's
    // problem. A boss, a blocker and anything actively hunting the bot are
    // exempt: those are not choices about where to farm.
    const double leash = (ai.hasHome ? ai.homeRadius : kBotHomeRadius) + 900.0;
    const double leashSq = leash * leash;
    // Capped at what this world actually grows: a bot geared past the map's
    // best band still has to farm something, and standards nothing can meet
    // are standards that produce a flower walking past every mob it sees.
    const int gearIndex = std::min(botMaxRarityIndex(bot), botMapTierCeiling());

    double bestScore = -std::numeric_limits<double>::max();
    // A drop the bot is already walking to competes with a discount, so two
    // drops at similar range do not trade places every tick and leave the bot
    // shuffling between them.
    double bestPickupScore = kBotItemSeekRange;
    double nearestBlocker = std::numeric_limits<double>::max();
    double nearestThreat = std::numeric_limits<double>::max();
    // Check the claimed by a human.
    // Callback time O(items), space O(1).
    const auto claimedByAHuman = [&](Vec2 at) {
        for (const RealmPoint& spot : botHumanSpots_) {
            if (spot.realm != bot.realm) continue;
            if (distanceSq(spot.position, at) < kBotPlayerClaimRadius * kBotPlayerClaimRadius) {
                return true;
            }
        }
        return false;
    };

    botCandidates_.clear();
    grid_.query(bot.realm, out.at, kBotSenseRadius, botCandidates_);
    for (const Entity candidate : botCandidates_) {
        if (candidate == bot.entity) continue;
        if (!world_.isAlive(candidate)) continue;
        const Transform* other = world_.tryGet<Transform>(candidate);
        if (other == nullptr) continue;
        const double dist = (other->position - out.at).length();

        // -- ground loot ---------------------------------------------------
        if (const DropItem* drop = world_.tryGet<DropItem>(candidate)) {
            // A bot owns no connection, so its claims are keyed by its body
            // alone -- which is right: a bot's body is not rebuilt for the
            // same player, it is replaced by a different flower entirely.
            if (claimed(drop->pickedUpBy, bot.entity, 0)) continue;
            if (drop->humansOnly) continue;
            // Only chase what this bot actually earned: a drop with a
            // reservation list is reserved.
            if (!drop->eligible.empty() && !claimed(drop->eligible, bot.entity, 0)) continue;
            const double scored = (candidate == ai.pickup ? dist - kBotPickupStickiness : dist) /
                                  std::max(0.35, ai.persona.greed);
            if (scored < bestPickupScore) {
                bestPickupScore = scored;
                out.pickup = candidate;
            }
            continue;
        }

        // -- mobs ----------------------------------------------------------
        if (world_.has<Dead>(candidate)) continue;
        if (!world_.has<MobTag>(candidate) || world_.has<Pet>(candidate)) continue;
        const MobType* type = world_.tryGet<MobType>(candidate);
        if (type == nullptr || excludedMobType(type->configIndex)) continue;
        const Body* mobBody = world_.tryGet<Body>(candidate);
        const double mobRadius = mobBody != nullptr ? mobBody->radius : kMobBaseRadius;
        ++out.mobsInRange;

        // Skin to skin, which is the distance that decides a collision. A
        // giant mob's centre can be far away while its edge is touching.
        const double gap = dist - out.bodyRadius - mobRadius;
        const bool blocking = gap < kBotBlockerMargin;
        if (blocking && dist < nearestBlocker) {
            nearestBlocker = dist;
            out.blocker = candidate;
        }

        const MobAi* mobAi = world_.tryGet<MobAi>(candidate);
        const bool hunting = mobAi != nullptr && mobAi->target == bot.entity;
        if (hunting && dist < nearestThreat) {
            nearestThreat = dist;
            out.threat = candidate;
        }

        const bool boss = isBotBossTier(type->rarity);
        const bool forced = blocking || hunting;
        if (!forced && dist > botNoticeRangeForTier(type->rarity)) continue;
        // Somebody real is farming this one. See kBotPlayerClaimRadius: the
        // bots exist to make the world look inhabited, not to strip it in
        // front of the person who came to play in it.
        if (!forced && claimedByAHuman(other->position)) continue;
        // Beneath this bot's notice. See kBotTierFloorBelowGear.
        if (!forced && !boss && rarityIndex(type->rarity) < gearIndex - kBotTierFloorBelowGear) {
            continue;
        }
        if (!forced && !boss && ai.hasHome && distanceSq(ai.home, other->position) > leashSq) {
            continue;
        }

        // Score in distance units, so every term is readable as "worth this
        // many units of walking".
        double score = tierAppetite(type->rarity) - dist;
        // Something already touching the bot is not a choice: it is in the
        // way, and walking past it is free damage for the mob. This is the
        // term that stops bots shouldering through a field of mobs.
        if (blocking) score += 2800.0;
        // And something already biting is what a player turns around for.
        if (hunting) score += 1500.0;
        if (candidate == ai.target) score += kBotTargetStickiness;
        // A mob at or near the bot's own tier is what its build is for.
        const int mobIndex = rarityIndex(type->rarity);
        if (mobIndex >= gearIndex - 1 && mobIndex <= gearIndex + 1) score += 260.0;

        if (score > bestScore) {
            bestScore = score;
            out.target = candidate;
            out.targetDist = dist;
            out.targetRadius = mobRadius;
            out.targetIsBoss = boss;
        }
    }

    if (out.mobsInRange > 0) ai.lastMobSeenMillis = nowMillis;
}

// ---------------------------------------------------------------------------
// Hunting grounds
// ---------------------------------------------------------------------------

// Pick the bot's hunting ground.
// Time O(n^2 + T), space O(n^2 + S) (including spawnInElement()).
bool GameServer::botPickHuntingGround(const Bot& bot, Vec2& out) {
    const Transform* self = world_.tryGet<Transform>(bot.entity);
    const Vec2 at = self != nullptr ? self->position : Vec2{};
    // This bot's OWN map: the bands it may work are the ones under its feet,
    // and a band read off another biome's map is a rectangle of coordinates
    // that happens to exist here too.
    const MapData* map = worldMaps_.forRealm(bot.realm);
    if (map == nullptr) return false;

    // Where the humans are. Not because a bot wants to stand next to one --
    // it leaves the mobs around a player alone (kBotPlayerClaimRadius) -- but
    // because a band a human is standing in is ground somebody is playing on,
    // and a bot working it is one they can come across. Mobs are no reason to
    // prefer it: every band is stocked whole at all times, as latent records
    // that any viewer wakes, a bot included (systems/spawning.h;
    // SpawnSystem::stockSpawnZones). And a bot that hugs the player is
    // standing in the part of that band the player is already fighting over.
    std::vector<Entity> humans;
    for (const auto& entry : sessions_) {
        const Session& session = entry.second;
        if (!session.playing() || world_.has<Dead>(session.entity)) continue;
        const Transform* transform = world_.tryGet<Transform>(session.entity);
        if (transform == nullptr || transform->realm != bot.realm) continue;
        humans.push_back(session.entity);
    }

    // The bands a human's screen reaches. The box is the spawner's default
    // viewport (kSpawnViewportHalfWidth/Height) -- a client reports its own, so
    // this is an estimate, but it is an estimate against bands thousands of
    // units across, and being a few hundred out cannot change the answer.
    std::vector<const MapElement*> live;
    std::vector<const MapElement*> all;
    for (const MapElement& element : map->elements()) {
        if (!element.isSpawnBand()) continue;
        // Never a SINGULAR band. It covers a district and stocks one mob, so a
        // bot that picked it would spread itself over thousands of units of
        // ground with nothing on it and report the hunting ground as dead.
        if (element.singular) continue;
        if (element.bounds.w <= 0 || element.bounds.h <= 0) continue;
        all.push_back(&element);
        for (const Entity human : humans) {
            const Vec2 at = world_.get<Transform>(human).position;
            if (element.bounds.left() < at.x + kSpawnViewportHalfWidth &&
                element.bounds.right() > at.x - kSpawnViewportHalfWidth &&
                element.bounds.top() < at.y + kSpawnViewportHalfHeight &&
                element.bounds.bottom() > at.y - kSpawnViewportHalfHeight) {
                live.push_back(&element);
                break;
            }
        }
    }

    // No human's screen is on a band of this map -- nobody here, or everybody
    // standing on ground no band covers. Fall back to every band, weighted by
    // what this bot's gear suits, so that when somebody does arrive the world
    // already looks inhabited.
    std::vector<const MapElement*>& pool = live.empty() ? all : live;
    if (pool.empty()) return false;

    const MapElement* band = nullptr;
    if (pool.size() == 1) {
        band = pool.front();
    } else {
        // Weighted by how well the band's tier suits the bot's gear, with the
        // bot's own roll breaking the tie. A strict "closest tier wins" pick
        // gives every bot on the server the same answer, which is how the old
        // controller marched the whole population onto one coordinate.
        const double wanted = std::min(static_cast<double>(rarityIndex(Rarity::Ultra)),
                                       static_cast<double>(botMaxRarityIndex(bot)) + 1.0);
        double total = 0;
        std::vector<double> weights;
        weights.reserve(pool.size());
        for (const MapElement* element : pool) {
            const double miss = std::abs(tierValueForDifficulty(element->difficulty) - wanted);
            // Never zero: a bot whose tier nothing on the map matches still has
            // to farm somewhere, and the alternative is it standing still.
            const double weight = 1.0 / (1.0 + miss * miss);
            weights.push_back(weight);
            total += weight;
        }
        double roll = botRng_.unit() * total;
        for (std::size_t i = 0; i < pool.size(); ++i) {
            roll -= weights[i];
            if (roll <= 0.0) {
                band = pool[i];
                break;
            }
        }
        if (band == nullptr) band = pool.back();
    }

    // A spot INSIDE the outline -- a band is a hand-drawn polygon several
    // thousand units across and its bounding-box centre may not even be in it
    // -- chosen at roughly the distance from the nearest player that this bot
    // likes to work at. That keeps the population spread over ground that
    // actually grows mobs while still putting some of them where a player can
    // see them, which is the whole reason bots exist.
    // How far out this bot works, measured from the nearest player. The range
    // is the BAND'S OWN SIZE, not a fixed number of units, and that is the
    // whole trick: mobs are stocked uniformly over the band, so a population
    // that all sits within a couple of thousand units of the player occupies a
    // fifth of the stocked ground and crowds onto its mobs, while the other
    // four fifths stand full with nobody working them. Spreading the bots over
    // the band is what puts each of them next to something to kill.
    //
    // The tempers pull in opposite directions on purpose. A hunter ranges over
    // the whole band, which is where the mobs are; a drifter stays within
    // sight of whoever is online. Both are needed: a population that ALL
    // ranges wide leaves a player who has just joined looking at an empty
    // field and concluding the server is dead, and one that all crowds the
    // door starves.
    const BotPersona& persona = bot.ai.persona;
    const double pull = persona.temper == BotTemper::Hunter       ? 1.0
                        : persona.temper == BotTemper::Skirmisher ? 0.75
                        : persona.temper == BotTemper::Forager    ? 0.5
                                                                  : 0.22;
    const double span = std::max(kBotHumanOrbitMax, 0.55 * std::max(band->bounds.w, band->bounds.h));
    const double preferred =
        kBotHumanOrbitMin + (span - kBotHumanOrbitMin) * pull * std::sqrt(botRng_.unit());

    Vec2 best;
    bool haveBest = false;
    double bestScore = 0;
    for (int attempt = 0; attempt < 20; ++attempt) {
        Vec2 candidate;
        if (!map->spawnInElement(*band, botRng_, *terrain_, candidate)) continue;
        double miss = 0;
        if (!humans.empty()) {
            double nearest = std::numeric_limits<double>::max();
            for (const Entity human : humans) {
                const double dist = (world_.get<Transform>(human).position - candidate).length();
                nearest = std::min(nearest, dist);
            }
            miss = std::abs(nearest - preferred);
        }
        // What is standing there, less what it costs to get there, less how
        // far it is from where this bot likes to work. A bot that picks its
        // patch by geometry alone finds out whether anything lives on it by
        // walking there; one that picks by heat alone spends its life walking
        // to wherever was busiest a minute ago.
        const double commute = (candidate - at).length();
        const double score = static_cast<double>(botMobHeatAt(bot.realm, candidate)) * kBotHeatWorth -
                             commute - miss * 0.5;
        if (!haveBest || score > bestScore) {
            best = candidate;
            bestScore = score;
            haveBest = true;
        }
    }
    if (!haveBest) {
        out = band->centre();
        return true;
    }
    out = best;
    return true;
}

// Update the bot's home.
// Time O(T), space O(S) (including activeForcedRaidAnchor() and botNearestBoss()).
void GameServer::botUpdateHome(Bot& bot, double nowMillis, const BotSenses& senses) {
    BotAiState& ai = bot.ai;

    // A rally overrides the patch entirely, and is re-read every tick so the
    // crowd follows a boss that moves. The crowd radius comes from the slot
    // table, which sized it off how many raiders there are.
    Vec2 rally;
    double bossDist = 0;
    bool rallied = activeForcedRaidAnchor(nowMillis, bot.realm, rally);
    if (!rallied) rallied = botNearestBoss(bot, rally, bossDist);
    if (rallied) {
        const auto slot = botRaidSlots_.find(bot.entity);
        ai.home = rally;
        ai.homeRadius = slot != botRaidSlots_.end() ? slot->second.crowdRadius : kBotRaidRingMin;
        ai.hasHome = true;
        ai.homeReached = false;
        // Short, so the moment the boss is gone the bot re-picks properly
        // rather than working the empty ground it died on.
        ai.homeUntilMillis = nowMillis + 1000.0;
        return;
    }

    if (ai.hasHome && !ai.homeReached &&
        distanceSq(ai.home, senses.at) < ai.homeRadius * ai.homeRadius) {
        // Arrived. Now the real working clock starts -- until here it was
        // running on the much shorter "can this bot even get there?" one.
        ai.homeReached = true;
        ai.homeUntilMillis = nowMillis + botRng_.range(kBotHomeMinMillis, kBotHomeMaxMillis) *
                                             (2.0 - ai.persona.restlessness);
    }

    // A patch with nothing living on it is not a patch. Only judged once the
    // bot is actually standing on it: everywhere looks barren from two
    // thousand units away, and re-rolling mid-walk is how a bot ends up
    // oscillating between two destinations forever.
    const bool barren = ai.homeReached && senses.mobsInRange == 0 &&
                        nowMillis - ai.lastMobSeenMillis > kBotBarrenPatienceMillis;
    if (ai.hasHome && !barren && nowMillis < ai.homeUntilMillis) return;

    Vec2 picked;
    if (!botPickHuntingGround(bot, picked)) {
        // No map, no people: work where it stands rather than freezing.
        if (!ai.hasHome) {
            ai.home = senses.at;
            ai.homeRadius = kBotHomeRadius;
            ai.hasHome = true;
            ai.homeReached = true;
        }
        ai.homeUntilMillis = nowMillis + kBotHomeUnreachedMillis;
        return;
    }

    ai.home = picked;
    ai.homeRadius = kBotHomeRadius;
    ai.hasHome = true;
    ai.homeReached = distanceSq(picked, senses.at) < kBotHomeRadius * kBotHomeRadius;
    ai.homeUntilMillis =
        nowMillis + (ai.homeReached ? botRng_.range(kBotHomeMinMillis, kBotHomeMaxMillis)
                                    : kBotHomeUnreachedMillis);
    ai.lastMobSeenMillis = nowMillis;
    botClearPath(ai);
}

// ---------------------------------------------------------------------------
// The activities
// ---------------------------------------------------------------------------

// Update the bot enter.
// Time O(1), space O(1).
void GameServer::botEnter(Bot& bot, BotActivity activity, double nowMillis) {
    BotAiState& ai = bot.ai;
    if (ai.activity == activity) return;
    ai.activity = activity;
    ai.activitySinceMillis = nowMillis;
    // A path is only ever about getting somewhere far. Every other activity
    // steers locally, and a stale path outliving the trip that made it is a
    // bot walking to where it used to be going.
    if (activity != BotActivity::Travel && activity != BotActivity::Hunt) botClearPath(ai);
    if (activity == BotActivity::Roam) {
        // Carry on in the direction it was already facing rather than snapping
        // to a fresh random heading: a fight that ends should leave the flower
        // drifting off, not pivoting.
        if (ai.hasHeading) ai.roamAngle = std::atan2(ai.heading.y, ai.heading.x);
        ai.roamReady = true;
    }
    if (activity != BotActivity::Roam) ai.idleUntilMillis = 0;
}

// Update the bot fight.
// Time O(n^2), space O(hits + bytes) (expected).
void GameServer::botFight(Bot& bot, const BotSenses& senses, double nowMillis) {
    PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    if (input == nullptr || senses.target == NULL_ENTITY) return;
    BotAiState& ai = bot.ai;
    const BotPersona& persona = ai.persona;

    const Vec2 targetAt = world_.get<Transform>(senses.target).position;
    const Vec2 toward = targetAt - senses.at;
    const double dist = std::max(1e-6, toward.length());
    const Vec2 direction = toward / dist;

    // Petals point at what the bot is fighting, with a slow drift on the aim
    // so the ring is not welded to the mob's centre.
    const double aimWobble = botNoise(nowMillis, persona.noisePhase * 1.7) * 0.05;
    input->current.aimAngle = std::atan2(toward.y, toward.x) + aimWobble;

    // The true maximum hit distance, centre to centre, is where a petal's far
    // edge just touches the mob's edge: reach, less the buffer folded into it,
    // plus the mob's radius. Stand about ten units inside that so position
    // jitter still lands hits -- without the subtraction the buffer is counted
    // twice and the bot parks just outside real reach.
    const double baseStandoff = senses.reach - kBotStandoffBuffer + senses.targetRadius - 10.0;
    const double dangerDist = senses.bodyRadius + senses.targetRadius + 6.0;
    // The persona's radial bias spreads the equilibrium ring so neighbouring
    // bots do not all sit at one distance and get shoved in and out of it
    // together by separation. Floored above dangerDist: the bias reaches -40
    // and a defend-only build's reach is around 98, so the two together can
    // put the ring INSIDE the mob's collision circle -- and the controller
    // then has two branches fighting each other every tick, which from outside
    // is a bot repeatedly ramming the mob it is fighting.
    const double standoff = std::max(dangerDist + 8.0, baseStandoff + persona.standoffBias);

    // In the fight: petals out. The hold inside botSetPetals keeps this from
    // chattering when the distance crosses back and forth.
    botSetPetals(bot, true, nowMillis);

    if (dist < dangerDist) {
        // Too close -- shove off, but stay in attack state so the petals stay
        // extended while killing it. High agility: this is the one case where
        // an instant direction change is right.
        botDrive(bot, -direction, 1.0, kBotAvoidStrengthFight, 3.0, senses.target);
        return;
    }

    const double strafe = static_cast<double>(botStrafeDirection(bot, nowMillis));
    Vec2 move;
    double speedMultiplier;

    // A boss raider owns an angular slot around the boss, so a raid spreads
    // out instead of stacking on one side.
    const auto slot = senses.targetIsBoss ? botRaidSlots_.find(bot.entity) : botRaidSlots_.end();
    if (slot != botRaidSlots_.end()) {
        // Ease toward the assigned slot. The raw assignment jumps every time a
        // raider joins or dies -- the slots are redealt -- and snapping to the
        // new angle sent bots sprinting around the boss, or, with two raiders
        // trading slots, back and forth forever.
        double use = slot->second.angle;
        if (ai.hasSlotAngle) {
            use = ai.slotAngle + clamp(wrapAngle(slot->second.angle - ai.slotAngle), -0.06, 0.06);
        }
        ai.slotAngle = use;
        ai.hasSlotAngle = true;

        const Vec2 toSlot = targetAt + Vec2::fromAngle(use, standoff) - senses.at;
        const double slotDist = toSlot.length();
        if (slotDist > 12.0) {
            // Speed tapers continuously to the strafe speed as the bot settles
            // in, so there is no threshold to flip across.
            move = toSlot / slotDist;
            speedMultiplier = std::min(0.8, 0.15 + slotDist / 300.0);
        } else {
            move = Vec2{-direction.y * strafe, direction.x * strafe};
            speedMultiplier = 0.18;
        }
    } else {
        // A continuous orbit controller, not a ladder of discrete distance
        // bands: a bot whose distance wobbled across a band edge would flip
        // between backing off and closing in every tick, which is the
        // in-combat form of the two-position shuffle. The radial correction is
        // proportional to how far off the ring the bot is and passes smoothly
        // through zero at the ring itself, so there is nothing to flip
        // between.
        const double error = dist - standoff; // positive = too far out
        const double radial = clamp(error / kBotOrbitRadialGain, -1.0, 1.0);
        // Circle hardest when settled on the ring, less while correcting.
        const double tangential = 1.0 - 0.55 * std::min(1.0, std::fabs(radial));
        move = Vec2{direction.x * radial + (-direction.y * strafe) * tangential,
                    direction.y * radial + (direction.x * strafe) * tangential}
                   .normalized();
        if (move.lengthSq() < 1e-12) move = direction;
        speedMultiplier = 0.28 + 0.45 * std::min(1.0, std::fabs(error) / 110.0);
    }

    // Close range: cancel the bot's aggregate speed modifier (powder and
    // friends) so per-tick movement matches what the controller was tuned for.
    // A powder-wearing bot moving at double speed through the standoff zone
    // otherwise overshoots the ring every tick and ping-pongs across it
    // instead of orbiting.
    double speedMod = 1.0;
    if (const PlayerModifiers* mods = world_.tryGet<PlayerModifiers>(bot.entity)) {
        speedMod = mods->speedScale;
    }
    const double effective = speedMod > 1.0 ? speedMultiplier / speedMod : speedMultiplier;
    botDrive(bot, move, effective, kBotAvoidStrengthFight, 1.0, senses.target);
}

// Update the bot hunt.
// Time O(T), space O(S) (including botFollowPath() and botDrive()).
void GameServer::botHunt(Bot& bot, const BotSenses& senses, double nowMillis) {
    PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    if (input == nullptr || senses.target == NULL_ENTITY) return;

    const Vec2 targetAt = world_.get<Transform>(senses.target).position;
    const Vec2 toward = targetAt - senses.at;
    const double dist = std::max(1e-6, toward.length());
    input->current.aimAngle = std::atan2(toward.y, toward.x);

    // Petals carried neutral on the way in, thrown out as the bot arrives.
    // A flower sprinting across a field with its ring at full extension is not
    // something a player does; one that flares them as it closes is. The
    // exception is something already inside the ring: a bot crossing a field
    // with a mob scraping along its side and its petals tucked in is taking
    // free damage no player would stand for.
    const double flare = senses.reach + senses.targetRadius + 90.0;
    botSetPetals(bot, dist < flare || senses.blocker != NULL_ENTITY, nowMillis);

    // Mob repulsion by how far there is still to go. Over the last stretch it
    // is fight strength, because a hunter that dodged every mob near its
    // target could never close on it. Further out the bot is travelling, and
    // steers like it -- see kBotHuntApproachBand for why the promotion rule
    // does not cover the long chases on its own.
    const double approach = senses.reach + senses.targetRadius + kBotHuntApproachBand;
    const double ramp = clamp((dist - approach) / kBotHuntAvoidRampDistance, 0.0, 1.0);
    const double avoid =
        kBotAvoidStrengthFight + (kBotAvoidStrengthTravel - kBotAvoidStrengthFight) * ramp;
    if (dist > kTileSize * 2.0 && botFollowPath(bot, nowMillis, targetAt, 0.95, avoid, senses.target)) {
        return;
    }
    botDrive(bot, botSteerAroundWalls(bot.realm, senses.at, toward / dist), 0.95, avoid, 1.0,
             senses.target);
}

// Update the bot loot.
// Time O(T), space O(S) (including botDrive() and botSteerAroundWalls()).
void GameServer::botLoot(Bot& bot, const BotSenses& senses, double nowMillis) {
    PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    if (input == nullptr || senses.pickup == NULL_ENTITY) return;
    bot.ai.pickup = senses.pickup;

    const Vec2 toward = world_.get<Transform>(senses.pickup).position - senses.at;
    const double dist = std::max(1e-6, toward.length());
    const Vec2 direction = toward / dist;
    input->current.aimAngle = std::atan2(direction.y, direction.x);
    botSetPetals(bot, false, nowMillis);
    // Only steer around walls when the drop is far enough that one could
    // genuinely be in the way; close-range pickup does not need it.
    botDrive(bot, dist > kTileSize ? botSteerAroundWalls(bot.realm, senses.at, direction) : direction,
             0.9, kBotAvoidStrengthTravel);
}

// Update the bot retreat.
// Time O(T), space O(S) (including botDrive() and botSteerAroundWalls()).
void GameServer::botRetreat(Bot& bot, const BotSenses& senses, double nowMillis) {
    PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    if (input == nullptr) return;
    BotAiState& ai = bot.ai;

    const Entity from = senses.threat != NULL_ENTITY ? senses.threat : senses.target;
    Vec2 away = ai.hasHeading ? ai.heading : Vec2{1, 0};
    if (from != NULL_ENTITY && world_.isAlive(from) && world_.has<Transform>(from)) {
        const Vec2 delta = senses.at - world_.get<Transform>(from).position;
        if (delta.lengthSq() > 1e-9) away = delta.normalized();
    }

    // Break away at an angle rather than straight back: a dead-straight
    // retreat line from a chasing mob is a bot tell, and the angle is also
    // what gets a flower around the thing rather than backed into a wall.
    const double strafe = static_cast<double>(botStrafeDirection(bot, nowMillis));
    Vec2 escape{away.x + (-away.y) * 0.4 * strafe, away.y + away.x * 0.4 * strafe};

    // Bias the run back toward its own ground, which is also where the other
    // bots are. A hurt player runs toward their friends, not into the dark.
    if (ai.hasHome) {
        const Vec2 toHome = ai.home - senses.at;
        const double homeDist = toHome.length();
        if (homeDist > 1.0) escape += (toHome / homeDist) * 0.45;
    }

    // Petals in: the retracted ring is the smaller target, and it is what a
    // player holds while running.
    botSetPetals(bot, false, nowMillis, true);
    input->current.aimAngle = std::atan2(escape.y, escape.x);
    botDrive(bot, botSteerAroundWalls(bot.realm, senses.at, escape.normalized()), 1.0,
             kBotAvoidStrengthTravel, 1.6);
}

// Update the bot travel.
// Time O(T), space O(S) (including botFollowPath() and botDrive()).
void GameServer::botTravel(Bot& bot, const BotSenses& senses, double nowMillis, Vec2 goal) {
    PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    if (input == nullptr) return;
    // Ring in for the walk, out for whatever it brushes on the way: a long
    // trip -- a raid on a boss the far side of the map is the common one --
    // otherwise crosses a stocked field with the petals tucked in, and every
    // mob it clips is free damage.
    botSetPetals(bot, senses.blocker != NULL_ENTITY, nowMillis);

    const Vec2 toward = goal - senses.at;
    const double dist = std::max(1e-6, toward.length());
    input->current.aimAngle = std::atan2(toward.y, toward.x);

    if (botFollowPath(bot, nowMillis, goal, 1.0, kBotAvoidStrengthTravel)) return;
    botDrive(bot, botSteerAroundWalls(bot.realm, senses.at, toward / dist), 1.0,
             kBotAvoidStrengthTravel);
}

// Update the bot roam.
// Time O(T), space O(S) (including botSteerAroundWalls() and botDrive()).
void GameServer::botRoam(Bot& bot, const BotSenses& senses, double nowMillis) {
    PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    if (input == nullptr) return;
    BotAiState& ai = bot.ai;
    const BotPersona& persona = ai.persona;

    botSetPetals(bot, false, nowMillis);

    // Stops. Considered on its own clock rather than per tick, so the chance
    // means "how often does this bot pause" rather than "what fraction of
    // ticks is it frozen".
    if (nowMillis >= ai.roamPauseCheckMillis) {
        ai.roamPauseCheckMillis = nowMillis + kBotRoamPauseCheckMillis * botRng_.range(0.6, 1.6);
        if (botRng_.chance(persona.stillness)) {
            ai.idleUntilMillis =
                nowMillis + botRng_.range(kBotRoamPauseMinMillis, kBotRoamPauseMaxMillis);
        }
    }
    if (nowMillis < ai.idleUntilMillis) {
        botHold(bot);
        // Standing still on purpose is not being stuck.
        ai.stuckMillis = 0;
        // Look around while stopped: the aim drifts rather than staying
        // welded to the last heading.
        // 0.06 rad per 20 Hz tick, so 1.2 rad a second at the noise's peak
        // whatever the tick rate.
        input->current.aimAngle =
            wrapAngle(input->current.aimAngle +
                      botNoise(nowMillis, persona.noisePhase) * 1.2 * net::kTickSeconds);
        return;
    }
    ai.idleUntilMillis = 0;

    if (!ai.roamReady) {
        ai.roamAngle = std::atan2(persona.bias.y, persona.bias.x);
        ai.roamReady = true;
    }

    // The walk itself: the heading DRIFTS. It is not re-picked, which is what
    // makes the path a curve instead of a sequence of straight dashes with
    // hard corners and dead stops between them.
    //
    // A random walk, so its spread over a second goes with the square root of
    // the steps taken in it, not with their number: a step of rate * dt would
    // walk a faster server's bots straighter. Each step is scaled by the root
    // of dt over a 20 Hz tick, which is dt itself at 20 Hz.
    constexpr double dt = net::kTickSeconds;
    const double drift = kBotRoamDriftRate * std::sqrt(dt / 20.0);
    ai.roamAngle = wrapAngle(ai.roamAngle + botRng_.range(-1.0, 1.0) * drift);

    // Near the edge of its ground, the heading is pulled back toward the
    // middle -- continuously, in proportion to how far out it is, so there is
    // no boundary to bounce off.
    if (ai.hasHome) {
        const Vec2 offset = senses.at - ai.home;
        const double distance = offset.length();
        const double edge = ai.homeRadius * kBotRoamEdgeFraction;
        if (distance > edge && distance > 1.0) {
            const double over =
                clamp((distance - edge) / std::max(1.0, ai.homeRadius - edge), 0.0, 1.0);
            const double inward = std::atan2(-offset.y, -offset.x);
            ai.roamAngle = lerpAngle(ai.roamAngle, inward, std::min(1.0, over * kBotRoamHomePull * dt));
        }
    }

    // A wall ahead turns the walk rather than stopping it, and the turn is
    // adopted, so the bot carries on the new way instead of grinding back into
    // the wall next tick.
    const Vec2 steered = botSteerAroundWalls(bot.realm, senses.at, Vec2::fromAngle(ai.roamAngle));
    ai.roamAngle = std::atan2(steered.y, steered.x);

    // Per-bot cruise speed with a slow drift, so a field of wandering bots
    // does not move like one formation at a single fixed pace.
    const double cruise = persona.cruise * (0.88 + 0.12 * botNoise(nowMillis, persona.noisePhase));
    input->current.aimAngle = ai.roamAngle;
    botDrive(bot, steered, cruise, kBotAvoidStrengthTravel);
}

// Update the bot revive.
// Time O(T), space O(S) (including botDrive() and botSteerAroundWalls()).
void GameServer::botRevive(Bot& bot, const BotSenses& senses, double nowMillis, Entity downed) {
    PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    if (input == nullptr || downed == NULL_ENTITY) return;
    // The revive fires when an orbiting petal touches the body, so all the bot
    // has to do is get the corpse inside its ring -- which is why it stands
    // right on top of it with petals extended.
    const Vec2 toward = world_.get<Transform>(downed).position - senses.at;
    const double dist = std::max(1e-6, toward.length());
    input->current.aimAngle = std::atan2(toward.y, toward.x);
    botSetPetals(bot, true, nowMillis);
    botDrive(bot, botSteerAroundWalls(bot.realm, senses.at, toward / dist), 0.95,
             kBotAvoidStrengthFight);
}

// ---------------------------------------------------------------------------
// The pass
// ---------------------------------------------------------------------------

// Advance the bots.
// Time O(n + T), space O(S) (amortized).
void GameServer::stepBots(double nowMillis) {
    if (bots_.empty()) return;

    // Where the people are. Read once for the whole pass: it gates every
    // candidate mob of every bot, and it changes at walking pace.
    botHumanSpots_.clear();
    for (const auto& entry : sessions_) {
        const Session& session = entry.second;
        if (!session.playing() || world_.has<Dead>(session.entity)) continue;
        const Transform* transform = world_.tryGet<Transform>(session.entity);
        if (transform == nullptr) continue;
        botHumanSpots_.push_back({transform->position, transform->realm});
    }

    rebuildBotBossIndex(nowMillis);
    rebuildBotMobHeat();
    updateBotSquads(nowMillis);
    // Reset the per-tick A* budget, so one tick cannot be dominated by
    // simultaneous recomputes -- a whole raid replanning at once.
    botPathBudget_ = kBotPathMaxPerTick;
    announceNewBosses(nowMillis);
    computeBotRaidSlots(nowMillis);

    for (Bot& bot : bots_) {
        if (bot.entity == NULL_ENTITY || !world_.isAlive(bot.entity)) continue;
        stepOneBot(bot, nowMillis);
    }
}

// Advance one bot.
// Time O(T), space O(S) (including botSense() and botUpdateHome()).
void GameServer::stepOneBot(Bot& bot, double nowMillis) {
    Transform* transform = world_.tryGet<Transform>(bot.entity);
    PlayerInput* input = world_.tryGet<PlayerInput>(bot.entity);
    if (transform == nullptr || input == nullptr) return;
    BotAiState& ai = bot.ai;
    // The body is the authority on where the bot is. Nothing moves a bot
    // between realms -- pads refuse them -- so this is agreement, not a
    // transition: every terrain and broadphase question below is asked about
    // bot.realm, and a roster that disagreed with the body would ask them all
    // about the wrong map.
    bot.realm = transform->realm;

    // The persona: how this bot plays, rolled once and held, seeded off its id
    // so it survives a death and is reproducible when debugging one.
    if (!ai.personaReady) {
        ai.personaReady = true;
        BotRng rng(bot.id);
        const double temper = rng.unit();
        ai.persona.temper = temper < 0.34   ? BotTemper::Hunter
                            : temper < 0.62 ? BotTemper::Skirmisher
                            : temper < 0.85 ? BotTemper::Forager
                                            : BotTemper::Drifter;
        ai.persona.bias = Vec2::fromAngle(rng.unit() * kTau);
        ai.persona.noisePhase = rng.unit() * kTau;
        ai.persona.standoffBias = -(2.0 + rng.unit() * 38.0); // 2-40 units inside max reach
        ai.persona.reactionMillis = 110.0 + rng.unit() * 300.0;
        ai.persona.turnRate = 0.26 + rng.unit() * 0.22; // rad per 30 Hz tick
        ai.persona.cruise = 0.42 + rng.unit() * 0.32;
        ai.persona.aggression = 0.85 + rng.unit() * 0.30;
        ai.persona.restlessness = 0.7 + rng.unit() * 0.6;
        ai.persona.stillness = rng.unit() * 0.4;
        ai.persona.greed = 0.7 + rng.unit() * 0.7;
        ai.persona.passSide = rng.unit() < 0.5 ? 1.0 : -1.0;

        // The tempers, applied. These are the parts that make two bots pick
        // DIFFERENTLY rather than pick the same thing at different speeds.
        switch (ai.persona.temper) {
            case BotTemper::Hunter:
                ai.persona.aggression *= 1.35;
                ai.persona.restlessness *= 0.8;
                break;
            case BotTemper::Skirmisher:
                ai.persona.standoffBias *= 0.4; // fights at arm's length
                ai.persona.aggression *= 0.75;
                break;
            case BotTemper::Forager:
                ai.persona.greed *= 1.9;
                ai.persona.aggression *= 0.9;
                break;
            case BotTemper::Drifter:
                ai.persona.cruise *= 0.85;
                ai.persona.stillness += 0.25;
                ai.persona.restlessness *= 1.4;
                break;
        }
    }
    const BotPersona& persona = ai.persona;

    // A corpse holds still and waits to be replaced; maintainBots owns the
    // replacement. The traversal petals go back first, so the rebuilt body is
    // not the one that inherits them.
    if (world_.has<Dead>(bot.entity)) {
        botUnequipPowder(bot);
        botUnequipYggdrasil(bot);
        botHold(bot);
        input->current.flags = 0;
        if (bot.respawnAtMillis <= 0) bot.respawnAtMillis = nowMillis + kBotRespawnDelayMillis;
        return;
    }
    // Alive, so any pending respawn deadline is void.
    //
    // Not defensive tidying: a yggdrasil petal revives a bot without the
    // controller knowing, and bots equip yggdrasil whenever another is nearby
    // and actively path to each other's corpses, so this happens constantly. A
    // revived bot that kept a deadline in the past would, the next time it
    // died, satisfy it on the very tick of death -- warping to a spawn zone at
    // full health with no corpse and no wait, which reads as a healthy bot
    // teleporting to spawn rather than dying.
    bot.respawnAtMillis = 0;
    bot.deathAnnounced = false;

    // ONE sensing pass, which every decision below is answered out of. The
    // leash it applies is last tick's hunting ground, because the ground is
    // updated from what the senses found -- a tick of lag on a number that
    // moves at walking pace.
    BotSenses senses;
    botSense(bot, nowMillis, senses);
    botUpdateHome(bot, nowMillis, senses);

    const double homeDist = ai.hasHome ? (ai.home - senses.at).length() : 0.0;

    // Traversal gear. Powder only while genuinely crossing ground: a bot that
    // wears it in a fight moves at double speed through its own standoff ring
    // and cannot hold an orbit.
    if (ai.hasHome && homeDist > kBotPowderEquipDist)
        botEquipPowder(bot);
    else if (!ai.hasHome || homeDist < kBotPowderUnequipDist)
        botUnequipPowder(bot);

    // Yggdrasil buddy swap: when another bot is close enough that it could
    // plausibly need a revive, slot 1 becomes a yggdrasil. Dropped at a WIDER
    // range than it was equipped, so the swap cannot chatter.
    if (botHasNearbyBuddy(bot, ai.yggSwapped ? kBotYggBuddyDropRange : kBotYggBuddyRange)) {
        botEquipYggdrasil(bot);
    } else {
        botUnequipYggdrasil(bot);
    }

    // Commitment and the reaction delay. A player does not lock on the instant
    // a mob crosses into range -- but they do react instantly to something
    // that is already touching them or already biting.
    if (senses.target != ai.target) {
        ai.target = senses.target;
        ai.targetNoticedMillis = nowMillis;
        ai.targetCommitted = false;
    }
    if (!ai.targetCommitted) {
        const bool urgent = senses.target != NULL_ENTITY &&
                            (senses.target == senses.blocker || senses.target == senses.threat);
        if (urgent || nowMillis - ai.targetNoticedMillis >= persona.reactionMillis) {
            ai.targetCommitted = true;
        }
    }
    const Entity target = ai.targetCommitted ? ai.target : NULL_ENTITY;

    // Flee hysteresis. Sitting exactly on the threshold flips the decision
    // every tick -- back off, heal a sliver, re-engage, get hit, back off --
    // which is the two-position shuffle driven by health rather than geometry.
    // A boss is too valuable to run from: commit unless critically low.
    const double baseFlee = kBotFleeHealthRatio * (2.0 - persona.aggression);
    const double fleeThreshold = senses.targetIsBoss ? baseFlee * 0.5 : baseFlee;
    bool fleeing = nowMillis < ai.fleeUntilMillis;
    if (fleeing) {
        if (senses.healthRatio > fleeThreshold * kBotFleeRecoverRatio) {
            ai.fleeUntilMillis = 0;
            fleeing = false;
        }
    } else if (senses.healthRatio < fleeThreshold) {
        ai.fleeUntilMillis = nowMillis + kBotFleeMinMillis;
        fleeing = true;
    }

    const Entity downed = botFindReviveTarget(bot, nowMillis);

    // --- what to do ------------------------------------------------------
    //
    // One pass, top down. Each case is a reason to be doing something rather
    // than a filter on the last one, and whatever it picks is held for a dwell
    // period so a reason that is momentarily true cannot make the bot twitch.
    const double engageBand = senses.reach + senses.targetRadius + kBotEngageSlack;
    const double pursue =
        (senses.targetIsBoss ? kBotBossPursueRange : kBotPursueRange) * persona.aggression;

    // "Under attack" includes being shot by something the senses never found:
    // a projectile from off-screen takes health off a bot whose threat and
    // target are both empty, and a bot that answered that by carrying on
    // wandering would be a flower being whittled down in plain sight.
    const bool underAttack =
        senses.threat != NULL_ENTITY || target != NULL_ENTITY || nowMillis < ai.hurtUntilMillis;

    BotActivity want;
    if (fleeing && underAttack) {
        want = BotActivity::Retreat;
    } else if (downed != NULL_ENTITY && senses.blocker == NULL_ENTITY) {
        // Reviving outranks farming, but not something already standing on the
        // bot: nobody walks off to a corpse while being chewed on, and a bot
        // that did would arrive at the corpse as a second one.
        want = BotActivity::Revive;
    } else if (target != NULL_ENTITY && senses.targetDist <= engageBand) {
        want = BotActivity::Fight;
    } else if (target != NULL_ENTITY && senses.targetDist <= pursue) {
        want = BotActivity::Hunt;
    } else if (senses.pickup != NULL_ENTITY) {
        want = BotActivity::Loot;
    } else if (ai.hasHome && homeDist > kBotTravelDistance) {
        want = BotActivity::Travel;
    } else {
        want = BotActivity::Roam;
    }

    // Whether what it is ALREADY doing still makes sense. An activity whose
    // subject has gone -- the mob died, the drop was taken -- is swapped out
    // immediately; the dwell is about indecision, not about staleness.
    bool valid = true;
    switch (ai.activity) {
        case BotActivity::Fight:
        case BotActivity::Hunt:
            valid = target != NULL_ENTITY && senses.targetDist <= pursue;
            break;
        case BotActivity::Loot:
            valid = senses.pickup != NULL_ENTITY;
            break;
        case BotActivity::Revive:
            valid = downed != NULL_ENTITY && senses.blocker == NULL_ENTITY;
            break;
        case BotActivity::Retreat:
            valid = fleeing;
            break;
        // The trip runs until the bot is actually HOME, not until it is back
        // inside the radius that started it: equal thresholds either side of a
        // decision are a decision that flips.
        case BotActivity::Travel:
            valid = ai.hasHome && homeDist > ai.homeRadius;
            break;
        case BotActivity::Roam:
            valid = true;
            break;
    }
    // Emergencies pre-empt the dwell; everything else waits its turn.
    const bool urgent =
        want == BotActivity::Retreat || want == BotActivity::Fight || want == BotActivity::Revive;
    if (want != ai.activity &&
        (urgent || !valid || nowMillis - ai.activitySinceMillis >= kBotActivityDwellMillis)) {
        botEnter(bot, want, nowMillis);
    }

    // A bot with something inside its own ring is not stuck, however slowly it
    // is moving: that is an orbit, and shoving it sideways for half a second
    // would be shoving it out of a fight it is winning.
    const bool fightingClose = ai.activity == BotActivity::Fight && target != NULL_ENTITY &&
                               senses.targetDist < senses.reach + senses.targetRadius;
    if (fightingClose)
        ai.stuckMillis = 0;
    else if (botHandleStuck(bot, nowMillis))
        return;

    ai.pickup = senses.pickup;

    switch (ai.activity) {
        case BotActivity::Fight:
            botFight(bot, senses, nowMillis);
            break;
        case BotActivity::Hunt:
            botHunt(bot, senses, nowMillis);
            break;
        case BotActivity::Loot:
            botLoot(bot, senses, nowMillis);
            break;
        case BotActivity::Retreat:
            botRetreat(bot, senses, nowMillis);
            break;
        case BotActivity::Revive:
            botRevive(bot, senses, nowMillis, downed);
            break;
        case BotActivity::Travel:
            botTravel(bot, senses, nowMillis, ai.home);
            break;
        case BotActivity::Roam:
            botRoam(bot, senses, nowMillis);
            break;
    }
}

} // namespace flix
