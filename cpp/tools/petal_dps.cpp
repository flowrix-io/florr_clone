// What every petal actually does in a fight, measured on the real server.
//
// For each petal (admin-only ones skipped) at each tier asked for, a flower
// wears a full row of it and holds attack beside rocks of the same tier,
// pinned in place with their health topped up every tick so nothing dies. The
// damage the rocks lose is the petal's damage per second -- contact, shots,
// poison, lightning, pets, everything the server does -- and the health the
// flower gains back from half is its heal per second.
//
// Builds: a plain row; the row with a lentil in its first slot, which pulls
// every attacking petal onto the nearest mob and holds it there (how most
// players actually fight); and `mana`, the lentil row with three magic orbs
// behind it to feed a petal that casts on mana. Two target sets: one rock, and a
// crowd of five, which is where area damage shows.
//
// The rocks are a real mob: their body hits back at the tier's mob damage, so
// a petal that breaks on contact pays for it in reload exactly as it does in
// the wild -- at `--mobdamage` (default 20, a typical mob's common-tier body
// damage) rather than a rock's 10. `armored` gives them the tier's armour for a
// mob authored at 10. A rock is held at full health, so a claw always crits
// and a bean is always alone: read those two as best cases.
//
// Usage: petal_dps [--petals a,b,c] [--tiers legendary,ultra,...] [--seconds 20]
//                  [--armored] [--mobdamage 20] [--level N] [--mobshift -1|0|1]
//                  [--targets 1,5] [--builds plain,lentil,mana]
//                  [--content <dir with petals.json/mobs.json>] [--dummy]
//                  [--talents damage=apex,reload=eternal,poison=apex]
//                  [--slots lentil,gas] (an exact loadout, the rest empty; the
//                   petal column then reads that list)
// Prints CSV: petal,tier,build,targets,dps,heal_per_s,shown_dps
//
// shown_dps is what the client would read: the sum of the damage numbers the
// server sent this viewer, flagged as its own (net::DamageByViewer), on the
// targets -- the figure a target dummy's "DPS:" line is built from. `--dummy`
// swaps the rocks for target-dummy NPCs (whose pool never moves, so only
// shown_dps means anything there).
// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "../tests/server_harness.h"
#include "server/db.h"
#include "server/systems/npcs.h"
#include "server/systems/spawning.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/loadout.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/world.h"
#include "shared/game/config.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

// Split the commas.
// Time O(bytes), space O(bytes) (amortized).
std::vector<std::string> splitCommas(const std::string& text) {
    std::vector<std::string> out;
    std::stringstream in(text);
    std::string item;
    while (std::getline(in, item, ',')) {
        if (!item.empty()) out.push_back(item);
    }
    return out;
}

// Set up the account.
// Time O(T), space O(S) (including load() and createUser()).
void seedAccount(const std::string& path) {
    Database db;
    std::string error;
    db.load(path, error);
    db.setPasswordCost(4);
    db.createUser("tester", "hunter2!");
    db.markDirty();
    db.save();
}

// Copy the values to the destination.
// Time O(1), space O(1).
bool copyOver(const std::string& from, const std::string& to) {
    std::ifstream in(from, std::ios::binary);
    if (!in) return false;
    std::ofstream out(to, std::ios::binary | std::ios::trunc);
    out << in.rdbuf();
    return static_cast<bool>(out);
}

struct Rock {
    Entity entity = NULL_ENTITY;
    Vec2 at{};
};

} // namespace

// Run the petal DPS tool.
// Time O(n^6 + T), space O(n^2 + S) (amortized).
int main(int argc, char** argv) {
    std::vector<std::string> petalFilter;
    std::vector<std::string> tierNames = {"legendary", "ultra", "eternal", "apex"};
    double seconds = 20.0;
    bool armored = false;
    bool dummy = false;
    bool noAttack = false;
    double mobDamage = 20.0;
    int level = 0;
    int mobShift = 0;
    std::string contentDir;
    std::vector<int> targetSets = {1, 5};
    std::vector<std::string> builds = {"plain", "lentil"};
    std::vector<std::string> talentArgs;
    std::vector<std::string> slotNames;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--petals" && i + 1 < argc) petalFilter = splitCommas(argv[++i]);
        else if (arg == "--tiers" && i + 1 < argc) tierNames = splitCommas(argv[++i]);
        else if (arg == "--seconds" && i + 1 < argc) seconds = std::atof(argv[++i]);
        else if (arg == "--armored") armored = true;
        else if (arg == "--dummy") dummy = true;
        else if (arg == "--noattack") noAttack = true;
        else if (arg == "--mobdamage" && i + 1 < argc) mobDamage = std::atof(argv[++i]);
        else if (arg == "--level" && i + 1 < argc) level = std::atoi(argv[++i]);
        else if (arg == "--mobshift" && i + 1 < argc) mobShift = std::atoi(argv[++i]);
        else if (arg == "--content" && i + 1 < argc) contentDir = argv[++i];
        else if (arg == "--talents" && i + 1 < argc) talentArgs = splitCommas(argv[++i]);
        else if (arg == "--slots" && i + 1 < argc) slotNames = splitCommas(argv[++i]);
        else if (arg == "--targets" && i + 1 < argc) {
            targetSets.clear();
            for (const std::string& n : splitCommas(argv[++i]))
                targetSets.push_back(std::atoi(n.c_str()));
        } else if (arg == "--builds" && i + 1 < argc) {
            builds.clear();
            for (const std::string& b : splitCommas(argv[++i]))
                builds.push_back(b);
        }
    }

    // An empty walled room: no bands, so no wild mob ever wanders into the
    // measurement, and the lentil has nothing to pull towards but the rocks.
    const int cells = 40;
    const double mid = cells * kTileSize * 0.5;
    const std::string dir = stageDataDir(
        "petal-dps",
        {{"arena", fixtureMap(cells, cells,
                              fixtureDoor("arena", "Arena", mid - kTileSize * 0.5,
                                          mid - kTileSize * 0.5, kTileSize, kTileSize, true),
                              // Select the edge cells for the test door.
                              // Callback time O(1), space O(1).
                              {}, {}, [&](int x, int y) {
                                  return x == 0 || y == 0 || x == cells - 1 || y == cells - 1;
                              })}});
    if (dir.empty()) {
        std::fprintf(stderr, "could not stage the arena\n");
        return 1;
    }
    // Tuning reads the source tree's JSON, so an edit is measured without a
    // rebuild.
    if (!contentDir.empty()) {
        for (const char* file : {"petals.json", "mobs.json", "mob_drops.json"}) {
            if (!copyOver(contentDir + "/" + file, dir + "/" + file)) {
                std::fprintf(stderr, "could not copy %s from %s\n", file, contentDir.c_str());
                return 1;
            }
        }
    }

    Harness h("petal-dps", seedAccount, dir, 0);
    if (!h.ready) return 1;
    NetClient client;
    if (!loginAs(h, client, "tester", "hunter2!")) {
        std::fprintf(stderr, "login failed\n");
        return 1;
    }
    client.joinGame(1920, 1080, {}, "tester");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; })) {
        std::fprintf(stderr, "never reached Playing\n");
        return 1;
    }

    World& world = h.server.world();
    const Entity body = bodyNamed(world, "tester");
    if (body == NULL_ENTITY) return 1;
    {
        SkillSet& skills = world.ensure<PlayerSkillTree>(body).skills;
        for (const std::string& t : talentArgs) {
            const std::size_t eq = t.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = t.substr(0, eq);
            Rarity r = Rarity::Common;
            if (!tryParseRarity(t.substr(eq + 1), r)) {
                std::fprintf(stderr, "bad talent tier %s\n", t.c_str());
                return 1;
            }
            bool found = false;
            for (int k = 0; k < kSkillCount; ++k) {
                if (key == kSkillKeys[static_cast<std::size_t>(k)] || key == kSkillLabels[static_cast<std::size_t>(k)]) {
                    skills.set(static_cast<SkillId>(k), std::min(rarityIndex(r), kSkillTiers[static_cast<std::size_t>(k)] - 1));
                    found = true;
                }
            }
            if (!found) {
                std::fprintf(stderr, "unknown talent %s\n", key.c_str());
                return 1;
            }
        }
    }
    std::vector<std::uint16_t> slotPetals;
    std::string slotLabel;
    for (const std::string& name : slotNames) {
        const std::uint16_t index = content().petalIndex(name);
        if (index == kInvalidIndex) {
            std::fprintf(stderr, "unknown petal %s\n", name.c_str());
            return 1;
        }
        slotPetals.push_back(index);
        slotLabel += (slotLabel.empty() ? "" : "+") + name;
    }
    const Realm realm = world.get<Transform>(body).realm;
    const Vec2 home{mid, mid};
    SpawnSystem& spawner = GameServerPeer::spawning(h.server);
    const std::uint16_t rockIndex = content().mobIndex(dummy ? "target_dummy" : "rock");
    const std::uint16_t lentil = content().petalIndex("lentil");
    const std::uint16_t orb = content().petalIndex("magic_orb");
    if (rockIndex == kInvalidIndex || lentil == kInvalidIndex) return 1;

    std::vector<std::uint16_t> petals;
    for (std::size_t i = 0; i < content().petalCount(); ++i) {
        const PetalConfig& config = content().petal(static_cast<std::uint16_t>(i));
        if (config.isAdminPetal) continue;
        if (!petalFilter.empty() &&
            std::find(petalFilter.begin(), petalFilter.end(), config.id) == petalFilter.end()) {
            continue;
        }
        petals.push_back(static_cast<std::uint16_t>(i));
    }

    if (!slotPetals.empty()) {
        petals = {slotPetals.front()};
        builds = {"custom"};
    }
    std::fprintf(stderr, "measuring %zu petals\n", petals.size());
    std::printf("petal,tier,build,targets,dps,heal_per_s,shown_dps\n");
    std::fflush(stdout);

    net::InputFrame input;
    input.flags = noAttack ? 0 : net::InputAttack;
    input.viewportWidth = 1920;
    input.viewportHeight = 1080;
    input.aimAngle = 0.0;
    input.aimDistance = 400.0;
    std::uint32_t sequence = 0;

    // Pin the player.
    // Callback time O(1), space O(1).
    const auto pinPlayer = [&] {
        Transform& at = world.get<Transform>(body);
        at.position = home;
        if (Motion* m = world.tryGet<Motion>(body)) m->velocity = Vec2{};
        Health& health = world.get<Health>(body);
        health.invulnerableUntilMillis = std::numeric_limits<double>::infinity();
        // A deep pool, so a strong heal is measured rather than capped by a
        // level-one flower's 110.
        if (level > 0) world.get<PlayerProgress>(body).level = level;
    };

    // Clear the loadout.
    // Callback time O(1), space O(1).
    const auto clearLoadout = [&] {
        Loadout& loadout = world.get<Loadout>(body);
        for (int slot = 0; slot < kLoadoutActiveSlots; ++slot)
            loadout.slots[slot] = LoadoutSlot{};
    };

    // Advance the simulation by one step.
    // Callback time O(ticks + T), space O(S).
    const auto step = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            input.sequence = ++sequence;
            client.sendInput(input);
            client.poll(0);
            h.server.serviceNetwork(0);
            pinPlayer();
            h.clock += net::kTickMillis;
            h.server.tick(h.clock);
            h.server.serviceNetwork(0);
            client.poll(0);
        }
    };

    for (const std::string& tierName : tierNames) {
        Rarity tier = Rarity::Common;
        if (!tryParseRarity(tierName, tier)) {
            std::fprintf(stderr, "unknown tier %s\n", tierName.c_str());
            return 1;
        }
        // The rocks' tier: the petal's, or `--mobshift` tiers away from it, so
        // a petal can be set against the mob a tier above or below its own.
        const Rarity mobTier = static_cast<Rarity>(
            std::clamp(rarityIndex(tier) + mobShift, 0, rarityIndex(Rarity::Universal)));
        for (const int targets : targetSets) {
            for (const std::string& build : builds) {
                const bool withLentil = build != "plain";
                const bool withMana = build == "mana";
                for (const std::uint16_t petal : petals) {
                    const PetalConfig& config = content().petal(petal);
                    if (withLentil && slotPetals.empty() && petal == lentil) continue;
                    if (slotPetals.empty() && !petalComesAt(config, tier)) continue;

                    // Fresh rocks for every case: no poison, shred or debt
                    // carried over from the petal before.
                    clearLoadout();
                    step(static_cast<int>(600.0 / net::kTickMillis));
                    std::vector<Rock> rocks;
                    for (int r = 0; r < targets; ++r) {
                        const Entity rock =
                            dummy ? GameServerPeer::npcs(h.server).spawnNpc(
                                        world, h.server.terrain(), content(), rockIndex, mobTier,
                                        home + Vec2{0, 3000}, realm, h.clock)
                                  : spawner.spawnMob(world, h.server.terrain(), content(), rockIndex,
                                                     mobTier, home + Vec2{3000, 0}, realm, h.clock,
                                                     h.probeRng, false);
                        if (rock == NULL_ENTITY) continue;
                        rocks.push_back({rock, {}});
                    }
                    if (rocks.empty()) {
                        std::fprintf(stderr, "no rock at %s\n", tierName.c_str());
                        return 1;
                    }
                    // Placed just clear of the flower, on its aim: the first
                    // straight ahead, the crowd fanned beside and behind it.
                    const double reach = world.get<Body>(rocks[0].entity).radius;
                    const double playerRadius = world.get<Body>(body).radius;
                    for (std::size_t r = 0; r < rocks.size(); ++r) {
                        const double angle =
                            (r == 0) ? 0.0 : ((r % 2 == 1) ? 1.0 : -1.0) * (0.35 * ((r + 1) / 2));
                        const double distance = playerRadius + reach + 60.0 + 40.0 * (r / 2);
                        rocks[r].at = home + Vec2{std::cos(angle), std::sin(angle)} * distance;
                    }
                    // Pin the rocks.
                    // Callback time O(items), space O(1).
                    const auto pinRocks = [&] {
                        for (Rock& rock : rocks) {
                            if (!world.isAlive(rock.entity)) continue;
                            Transform& at = world.get<Transform>(rock.entity);
                            at.position = rock.at;
                            if (Motion* m = world.tryGet<Motion>(rock.entity)) m->velocity = Vec2{};
                            Health& health = world.get<Health>(rock.entity);
                            if (!dummy) {
                                health.max = 1e15;
                                health.current = 1e15;
                            }
                            // A typical mob's body hit, not a rock's soft 10:
                            // what a petal survives decides how often it hits.
                            if (ContactDamage* hit = world.tryGet<ContactDamage>(rock.entity)) {
                                hit->amount = mobDamage * mobDamageScale(mobTier);
                            }
                            if (armored) {
                                world.ensure<Armor>(rock.entity).amount =
                                    10.0 *
                                    kMobArmorScale[static_cast<std::size_t>(ladderIndex(mobTier))];
                            } else if (Armor* armor = world.tryGet<Armor>(rock.entity)) {
                                armor->amount = 0.0;
                            }
                        }
                    };
                    pinRocks();

                    Loadout& loadout = world.get<Loadout>(body);
                    for (int slot = 0; slot < kLoadoutActiveSlots && !slotPetals.empty(); ++slot) {
                        loadout.slots[slot] = static_cast<std::size_t>(slot) < slotPetals.size()
                                                  ? LoadoutSlot{slotPetals[static_cast<std::size_t>(slot)], tier, 0.0, false}
                                                  : LoadoutSlot{};
                    }
                    for (int slot = 0; slot < kLoadoutActiveSlots && slotPetals.empty(); ++slot) {
                        const std::uint16_t wear = (withLentil && slot == 0) ? lentil
                                                 : (withMana && slot >= 1 && slot <= 3) ? orb
                                                                                       : petal;
                        loadout.slots[slot] = LoadoutSlot{wear, tier, 0.0, false};
                    }

                    const int warm = static_cast<int>(3000.0 / net::kTickMillis);
                    const int measured = static_cast<int>(seconds * 1000.0 / net::kTickMillis);
                    double dealt = 0.0, healed = 0.0, shown = 0.0;
                    std::vector<std::uint32_t> rockIds;
                    for (const Rock& rock : rocks) {
                        if (const NetId* id = world.tryGet<NetId>(rock.entity))
                            rockIds.push_back(id->value);
                    }
                    for (int t = 0; t < warm + measured; ++t) {
                        pinRocks();
                        Health& flower = world.get<Health>(body);
                        flower.current = flower.max * 0.5;
                        client.view().events().clear();
                        step(1);
                        if (t < warm) continue;
                        for (const ViewEvent& event : client.view().events()) {
                            if (event.kind != net::EventKind::Damage ||
                                (event.flag & net::DamageByViewer) == 0)
                                continue;
                            if (std::find(rockIds.begin(), rockIds.end(), event.netId) != rockIds.end())
                                shown += event.amount;
                        }
                        healed += std::max(0.0, world.get<Health>(body).current - flower.max * 0.5);
                        for (const Rock& rock : rocks) {
                            if (!world.isAlive(rock.entity)) continue;
                            if (!dummy) dealt += 1e15 - world.get<Health>(rock.entity).current;
                        }
                    }
                    std::printf("%s,%s,%s,%d,%.6g,%.6g,%.6g\n",
                                slotPetals.empty() ? config.id.c_str() : slotLabel.c_str(), tierName.c_str(),
                                build.c_str(), targets, dealt / seconds,
                                healed / seconds, shown / seconds);
                    std::fflush(stdout);
                    for (const Rock& rock : rocks) {
                        if (world.isAlive(rock.entity)) world.destroy(rock.entity);
                    }
                }
            }
        }
    }
    clearLoadout();
    removeDataDir(dir);
    return 0;
}
