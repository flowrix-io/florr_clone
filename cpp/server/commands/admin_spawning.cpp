// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/commands/admin_command.h"

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/systems/npcs.h"
#include "server/systems/spawning.h"
#include "shared/game/prestige.h"

namespace flix {
using namespace command;

// Clear the mobs.
// Time O(mobs + bytes + T), space O(bytes + S).
void GameServer::AdminCommand::clearMobs() {
    int removed = 0;
    Query<MobTag> mobs{server.world_};
    mobs.without<Pet>();
    // Remove the matching mob.
    // Callback time O(T), space O(S) (including announceBossDefeat()).
    mobs.each([&](Entity entity, MobTag&) {
        if (server.world_.has<TrialMob>(entity)) return;
        // Removed outright rather than killed, so there is no death for
        // bankKills() to announce -- each boss gets its line here instead,
        // with nobody to credit.
        if (const MobType* type = server.world_.tryGet<MobType>(entity)) {
            server.announceBossDefeat(entity, *type, {});
        }
        server.commands_.destroy(entity);
        ++removed;
    });
    out("Killed " + plural(removed, "mob", "mobs") + " (pets left intact)");
}

// Spawn the requested mob.
// Time O(items * bytes + words * bytes + T), space O(bytes + words + S) (amortized).
void GameServer::AdminCommand::spawn() {
    if (lacks(AdminPower::SpawnMobs)) return;
    // Grammar, everything after <mob> <rarity> optional:
    //   spawn <mob> <rarity>                          -> 1 on you
    //   spawn <mob> <rarity> <amount> [stack|unstack] -> N on you
    //   spawn <mob> <rarity> <x> <y>                  -> 1 at (x,y)
    //   spawn <mob> <rarity> <x> <y> <amount> [stack] -> N at (x,y)
    // Check for a stack word.
    // Callback time O(bytes), space O(bytes).
    const auto isStackWord = [](const std::string& s) {
        const std::string k = lowerCase(s);
        return k == "stack" || k == "stacked";
    };
    // Check for an unstack word.
    // Callback time O(bytes), space O(bytes).
    const auto isUnstackWord = [](const std::string& s) {
        const std::string k = lowerCase(s);
        return k == "unstack" || k == "unstacked" || k == "nostack";
    };
    // Check for a stack flag.
    // Callback time O(bytes), space O(bytes).
    const auto isStackFlag = [&](const std::string& s) { return isStackWord(s) || isUnstackWord(s); };

    if (words.size() < 3) {
        std::string mobTypes;
        for (std::size_t i = 0; i < content().mobCount(); ++i) {
            if (!mobTypes.empty()) mobTypes += ", ";
            mobTypes += content().mob(static_cast<std::uint16_t>(i)).id;
        }
        out("Usage: spawn <mobType> <rarity> [x] [y] [amount] [stack|unstack]");
        out("  No x/y spawns on you (or randomly if run from the server console).");
        out("  amount: how many to spawn (default 1, max 500). stack piles them on");
        out("  one spot; the default (unstacked) spreads them via mob collision.");
        out("  Optional: size=<multiplier> speed=<multiplier> invisible=true|false.");
        out("  Examples:");
        out("    spawn bee rare");
        out("    spawn bee rare 10                (10 bees, spread apart)");
        out("    spawn bee rare 10 stack          (10 bees in a pile)");
        out("    spawn bee legendary 1000 2000    (1 bee at 1000,2000)");
        out("    spawn bee legendary 1000 2000 5  (5 bees at 1000,2000)");
        out("Available mob types: " + mobTypes);
        // Every name parseRarityStrict takes. Apex is the top of the mob
        // ladder; universal is a petal tier and spawns as apex
        // (SpawnSystem::spawnMobAt clamps it), so it is named as that.
        out("Valid rarities: common, uncommon, rare, epic, legendary, mythic, ultra, super, "
            "unique, apex (universal spawns as apex)");
        return;
    }

    MobSpawnOptions options;
    std::vector<std::string> args(words.begin(), words.begin() + 3);
    for (std::size_t i = 3; i < words.size(); ++i) {
        const std::string& word = words[i];
        const std::size_t equals = word.find('=');
        if (equals == std::string::npos) {
            args.push_back(word);
            continue;
        }
        const std::string key = lowerCase(word.substr(0, equals));
        const std::string value = word.substr(equals + 1);
        if (key == "size" || key == "speed") {
            double& scale = key == "size" ? options.sizeScale : options.speedScale;
            if (!parseNumber(value, scale) || scale < 0.0) {
                out("Invalid " + key + " multiplier. Enter a finite number of zero or more.");
                return;
            }
        } else if (key == "invisible") {
            const std::string flag = lowerCase(value);
            if (flag != "true" && flag != "false") {
                out("Invalid invisible value. Enter true or false.");
                return;
            }
            options.invisible = flag == "true";
        } else {
            out("Unknown spawn option \"" + key + "\".");
            return;
        }
    }

    // Invalid types and rarities go to the server log. Keep the usual chat acknowledgement.
    const std::uint16_t mobIndex = content().mobIndex(words[1]);
    Rarity rarity = Rarity::Common;
    const bool knownRarity = parseRarityStrict(words[2], rarity);
    if (mobIndex == kInvalidIndex) std::printf("Invalid mob type: %s\n", words[1].c_str());
    if (!knownRarity) std::printf("Invalid rarity: %s\n", words[2].c_str());

    // Coordinates are present only when BOTH slots 3 and 4 parse as
    // numbers. `spawn bee rare 10 stack` has a stack word in slot 4, so
    // slot 3 there is an amount, not an x.
    // Into the realm the admin is standing in: a spawn typed from inside
    // the maze lands in the maze, in maze coordinates -- so an explicit
    // point is judged against THAT realm's rectangle, not the overworld's.
    Realm spawnRealm = Realm::Overworld;
    if (session.playing()) {
        if (const Transform* mine = server.world_.tryGet<Transform>(session.entity)) {
            spawnRealm = mine->realm;
        }
    }
    double x = 0;
    double y = 0;
    bool hasCoords = false;
    std::size_t amountAt = 3;
    if (args.size() >= 5 && !isStackFlag(args[4]) && parseNumber(args[3], x) &&
        parseNumber(args[4], y)) {
        if (!saneCoordinateIn(*server.terrain_, spawnRealm, x, y)) {
            out("Coordinates out of range: (" + args[3] + ", " + args[4] + "). Your realm spans " +
                realmExtentText(*server.terrain_, spawnRealm) + ".");
            return;
        }
        const Vec2 point = server.terrain_->settled({x, y}, spawnRealm);
        x = point.x;
        y = point.y;
        hasCoords = true;
        amountAt = 5;
    }

    int count = 1;
    bool stack = false;
    std::size_t stackAt = amountAt + 1;
    if (amountAt < args.size() && !isStackFlag(args[amountAt])) {
        if (!parseInteger(args[amountAt], count) || count < 1) {
            out("Invalid amount \"" + args[amountAt] + "\". Amount must be a positive whole number.");
            return;
        }
    } else {
        stackAt = amountAt;
    }
    if (stackAt < args.size()) {
        if (isStackWord(args[stackAt])) {
            stack = true;
        } else if (!isUnstackWord(args[stackAt])) {
            out("Unknown option \"" + args[stackAt] + "\". Expected \"stack\" or \"unstack\".");
            return;
        }
    }
    constexpr int kMaxSpawnBatch = 500;
    count = std::min(count, kMaxSpawnBatch);

    // With no explicit coordinates the mobs land on whoever ran the
    // command, and on a random legal point when that player has no body --
    // a console command run from the title screen still has to put the mob
    // somewhere the world will accept.
    std::string where = hasCoords ? " at (" + args[3] + ", " + args[4] + ")" : std::string();
    bool placed = hasCoords;
    if (!placed && session.playing() && server.world_.isAlive(session.entity)) {
        if (const Transform* transform = server.world_.tryGet<Transform>(session.entity)) {
            x = transform->position.x;
            y = transform->position.y;
            where = " at your location";
            placed = true;
        }
    }
    if (!placed) {
        // In the realm the mob is being spawned into, which for a session
        // with no body is the overworld, exactly as `spawnRealm` above is.
        const Vec2 point = server.pickBotSpawn(spawnRealm);
        x = point.x;
        y = point.y;
        where = " at a random location";
    }

    if (mobIndex != kInvalidIndex && knownRarity) {
        // The console is held to the biome's boss clocks like every other
        // path: while one is cooling down, spawnMob refuses its tier
        // outright. Asked here only so the operator is told why nothing
        // appeared -- at the tier the mob would really stand at, its own
        // floor included.
        const Rarity standing = clampLadderRarity(
            std::max(rarityIndex(rarity), rarityIndex(content().mob(mobIndex).minRarity)));
        if (barredFromPrestige(standing) && server.spawning_->prestigeRealm(spawnRealm)) {
            out(std::string("Refused: no ") + adminRarityName(standing) +
                " can stand in a prestige biome");
            return;
        }
        const double cooling =
            server.spawning_->bossCooldownLeft(standing, spawnRealm, server.clockMillis_);
        if (cooling > 0.0) {
            const std::string biome = server.biomeOfRealm(spawnRealm);
            out(std::string("Refused: ") + (biome.empty() ? "this biome" : server.biomeLabel(biome)) +
                "'s " + adminRarityName(standing) + " clock is cooling down (ready in " +
                clockWaitLabel(cooling) + "; see /boss-timers)");
            return;
        }
        bool placedAny = false;
        for (int i = 0; i < count; ++i) {
            Vec2 at{x, y};
            if (!stack && count > 1) {
                // A ring rather than a pile: spawnMob pushes a point out of
                // the terrain but does nothing about mobs standing on each
                // other, so unstacked has to mean actually apart.
                const double angle = server.rng_.angle();
                const double radius = server.rng_.range(0.0, 40.0 + 8.0 * static_cast<double>(i));
                at = {x + std::cos(angle) * radius, y + std::sin(angle) * radius};
            }
            // The SIMULATION's clock, not the wall clock. Every timestamp
            // on a mob -- when it last saw a player, when it next decides,
            // when its nest is next due -- is compared against the
            // nowMillis the tick was handed, and a mob stamped from
            // somewhere else is a mob whose grace period has already
            // expired. In the server the two agree; in any harness driving
            // tick() on a clock of its own they do not, and an operator's
            // spawn was being recycled by the very next census.
            if (server.spawning_->spawnMob(server.world_, *server.terrain_, content(), mobIndex, rarity,
                                           at, spawnRealm, server.clockMillis_, server.rng_, true,
                                           std::nullopt, options) != NULL_ENTITY) {
                placedAny = true;
            }
        }
        // An admin's eternal or apex spends the biome's clock just as a
        // wild one does, so the next one there -- wild or typed -- waits a
        // full cooldown. Charged once, after the whole batch: charging on
        // the first would have spawnMob refuse the rest of `amount`, and
        // the extras of a batch are the population pass's to cull anyway.
        if (placedAny) {
            server.spawning_->chargeBossClock(standing, spawnRealm, server.clockMillis_);
            server.persistBossClocks();
        }
    }
    out("Spawned " + (count > 1 ? std::to_string(count) + "x " : std::string()) + words[2] + " " +
        words[1] + where + (count > 1 ? (stack ? ", stacked" : ", unstacked") : ""));
}

// Manage Universal spawns.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::universal() {
    if (lacks(AdminPower::SpawnMobs)) return;
    const std::string answer = server.adminUniversal(session, lowerCase(trimmed(rest)));
    if (!answer.empty()) out(answer);
}

// Trigger the spawn.
// Time O(words * bytes + T), space O(bytes + S).
void GameServer::AdminCommand::triggerSpawn() {
    if (lacks(AdminPower::SpawnMobs)) return;
    // A biome's own spawn, made to happen now: the mob its bands would
    // grow at that tier, somewhere in one of them (SpawnSystem::
    // triggerSpawn). `spawn` puts a mob of your choosing where you say;
    // this is the natural one, and an eternal or apex is the biome's boss
    // for the next cooldown. The biome and the tier in either order, both
    // optional: the biome you stand in, and its apex.
    Rarity rarity = Rarity::Apex;
    bool rarityGiven = false;
    std::string biomeName;
    for (std::size_t i = 1; i < words.size(); ++i) {
        Rarity parsed = Rarity::Common;
        if (!rarityGiven && parseRarityStrict(words[i], parsed)) {
            rarity = parsed;
            rarityGiven = true;
            continue;
        }
        if (!biomeName.empty()) biomeName += " ";
        biomeName += words[i];
    }
    // Biome names: every staged map's, once each, in map order.
    // Get the biome list.
    // Callback time O(n^2), space O(maps + bytes) (amortized).
    const auto biomeList = [&] {
        std::vector<std::string> names;
        for (int i = 0; i < server.worldMaps_.count(); ++i) {
            const std::string name = server.biomeOfRealm(worldRealm(i));
            if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end()) {
                names.push_back(name);
            }
        }
        std::string text;
        for (const std::string& name : names)
            text += (text.empty() ? "" : ", ") + name;
        return text;
    };

    std::vector<Realm> realms;
    if (biomeName.empty()) {
        if (session.playing() && server.world_.isAlive(session.entity)) {
            realms = server.realmsOfBiome(server.biomeOfRealm(realmOf(server.world_, session.entity)));
        }
        if (realms.empty()) {
            out("Usage: triggerspawn [biome] [rarity]");
            out("  Spawns the mob that biome's bands grow at that rarity, in one of its bands,");
            out("  now. Default: the biome you stand in, and apex. An eternal or apex ignores");
            out("  a cooling clock, then restarts it as a wild one would.");
            out("Biomes: " + biomeList());
            return;
        }
    } else {
        realms = server.realmsOfBiome(biomeName);
        if (realms.empty()) {
            out("Unknown biome \"" + biomeName + "\". Biomes: " + biomeList());
            return;
        }
    }

    const std::string label = server.biomeLabel(server.biomeOfRealm(realms.front()));
    using Outcome = SpawnSystem::TriggeredSpawn::Outcome;
    const SpawnSystem::TriggeredSpawn spawned = server.spawning_->triggerSpawn(
        server.world_, *server.terrain_, content(), realms, rarity, server.rng_, server.clockMillis_);
    switch (spawned.outcome) {
        case Outcome::Placed:
            if (spawned.rarity == Rarity::Eternal || spawned.rarity == Rarity::Apex) {
                server.persistBossClocks();
            }
            out(std::string("Spawned ") + adminRarityName(spawned.rarity) + " " +
                content().mob(spawned.mobIndex).id + " in " + label + " at (" +
                std::to_string(static_cast<long long>(spawned.at.x)) + ", " +
                std::to_string(static_cast<long long>(spawned.at.y)) + ")");
            return;
        case Outcome::NoBand:
            out(label + " has no spawn bands on this server.");
            return;
        case Outcome::BossStanding:
            out(std::string("Refused: ") + label + " already has a wild " + adminRarityName(rarity) +
                " standing (a second would be despawned)");
            return;
        case Outcome::Prestige:
            out(std::string("Refused: no ") + adminRarityName(rarity) +
                " can stand in a prestige biome");
            return;
        case Outcome::NoRoom:
            out("No room: every spot tried in " + label +
                "'s bands was walled in, crowded or too close to a flower. Try again.");
            return;
    }
}

// Spawn an NPC.
// Time O(items * bytes + words * bytes + T), space O(bytes + S).
void GameServer::AdminCommand::spawnNpc() {
    // A mob all the same, and `hostile` stands it on the mobs' side.
    if (lacks(AdminPower::SpawnMobs)) return;
    // The NPC half of a creature `spawn` makes an enemy of: the same
    // mobs.json entry, standing still (or cruising, if it flies like a
    // bee) with a pool that never moves, where the admin is standing. ANY
    // mob: one with an `npc` block stands on the side it names and offers
    // its service, one without stands as an empty block would have it, on
    // the players' side offering nothing -- and a side typed after the
    // name overrides either, which is how any creature becomes a dummy to
    // test a build on. For the places a map cannot put one -- the maze and
    // the arena are generated -- and for trying an NPC out before drawing
    // it into a map. Not persisted: the maps are where a permanent one
    // belongs.
    if (words.size() < 2) {
        std::string npcTypes;
        for (std::size_t i = 0; i < content().mobCount(); ++i) {
            const MobConfig& mob = content().mob(static_cast<std::uint16_t>(i));
            if (!mob.npc.present) continue;
            if (!npcTypes.empty()) npcTypes += ", ";
            npcTypes += mob.id;
        }
        out("Usage: spawn_npc <mobType> [rarity] [players|hostile|neutral]");
        out("  Places any mob as an NPC where you stand. `spawn` makes it a wild enemy.");
        out("  The side defaults to the mob's `npc` block, else players (can't be hit).");
        out("Mobs with an `npc` block: " + (npcTypes.empty() ? std::string("none") : npcTypes));
        return;
    }
    const std::uint16_t mobIndex = content().mobIndex(words[1]);
    if (mobIndex == kInvalidIndex) {
        out("Unknown mob type \"" + words[1] + "\".");
        return;
    }
    // The tier and the side, in either order: each word is one or the
    // other, and a word that is neither is a typo worth saying so about.
    Rarity rarity = Rarity::Common;
    std::optional<Team> side;
    for (std::size_t i = 2; i < words.size(); ++i) {
        const std::string& word = words[i];
        if (word == "players")
            side = Team::Players;
        else if (word == "hostile")
            side = Team::Hostiles;
        else if (word == "neutral")
            side = Team::Neutral;
        else if (!parseRarityStrict(word, rarity)) {
            out("\"" + word + "\" is neither a rarity nor a side (players, hostile, neutral).");
            return;
        }
    }
    const Transform* mine = session.playing() && server.world_.isAlive(session.entity)
                                ? server.world_.tryGet<Transform>(session.entity)
                                : nullptr;
    if (mine == nullptr) {
        out("spawn_npc puts the NPC where you are standing; join a game first.");
        return;
    }
    // Copied out: the spawn's create relocates rows under the pointer.
    const Vec2 at = mine->position;
    const Realm realm = mine->realm;
    const Entity npc = server.npcs_->spawnNpc(server.world_, *server.terrain_, content(), mobIndex,
                                              rarity, at, realm, server.clockMillis_, side);
    // Read back rather than echoed: the mob's own floor may have raised
    // the tier, and the side may have come from its `npc` block.
    const Rarity placed = server.world_.isAlive(npc) ? server.world_.get<Npc>(npc).rarity : rarity;
    const Team team = server.world_.isAlive(npc) ? server.world_.get<Faction>(npc).team : Team::Players;
    const char* sideName = team == Team::Players    ? "players'"
                           : team == Team::Hostiles ? "hostile"
                                                    : "neutral";
    out("Placed a " + std::string(adminRarityName(placed)) + " " + words[1] + " NPC (" + sideName +
        " side) at your location");
}

// Clear the NPCs.
// Time O(n^2), space O(bytes).
void GameServer::AdminCommand::clearNpcs() {
    // Every NPC, map-placed or not. The map's own are back on the next
    // tick -- they are part of the map -- so what this really clears is
    // whatever spawn_npc put down.
    int removed = 0;
    Query<NpcTag> npcs{server.world_};
    // Count matching NPCs.
    // Callback time O(n), space O(1).
    npcs.each([&](Entity entity, NpcTag&) {
        // As a flower's body goes: a titan's ring and anything it summoned
        // go with it, rather than orbiting nothing.
        server.destroyBody(entity);
        ++removed;
    });
    out("Removed " + plural(removed, "NPC", "NPCs") + " (the ones the maps place come straight back)");
}

} // namespace flix
