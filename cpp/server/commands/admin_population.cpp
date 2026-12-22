// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/commands/admin_command.h"

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/bot_identity.h"
#include "server/systems/spawning.h"
#include "shared/game/prestige.h"

namespace flix {
using namespace command;

// Set the enemy limit.
// Time O(bytes + frames), space O(bytes).
void GameServer::AdminCommand::setMaxEnemies() {
    int count = 0;
    if (words.size() < 2 || !parseInteger(words[1], count) || count < 0) {
        out("Invalid enemy count. Please provide a valid number.");
        return;
    }
    server.spawning_->mobCap = count;
    // Lowering the cap does not cull: every path that creates an entity
    // tests it, so the simulated population drains through the ordinary
    // despawn rather than a few hundred mobs vanishing in front of whoever
    // is fighting them.
    //
    // And it is the SIMULATED population, not the map's. The bands hold
    // what their area buys whatever this is set to; the rest of it is
    // asleep and costs nothing. An operator turning this down is asking
    // for less of the world to be awake at once, which is the knob they
    // actually want when a box is struggling.
    out("Max enemies set to " + std::to_string(count) + " (simulated at once; the map holds " +
        std::to_string(server.spawning_->census().latent + server.spawning_->census().mobs) +
        " mobs, " + std::to_string(server.spawning_->census().latent) + " of them asleep)");
}

// Set the bot count.
// Time O(bytes + frames), space O(bytes).
void GameServer::AdminCommand::setBotCount() {
    if (words.size() >= 2 && lowerCase(words[1]) == "default") {
        server.botCountOverride_ = -1;
        server.nextBotMaintainMillis_ = 0;
        out("Bot count override cleared (using default formula, was " +
            plural(static_cast<int>(server.bots_.size()), "bot", "bots") + ").");
        return;
    }
    int requested = 0;
    if (words.size() < 2 || !parseInteger(words[1], requested) || requested < 0) {
        out("Usage: set_bot_count <0-" + std::to_string(kMaxBots) +
            "|default> \xE2\x80\x94 current override: " +
            (server.botCountOverride_ < 0 ? std::string("default")
                                          : std::to_string(server.botCountOverride_)));
        return;
    }
    const int applied = std::min(requested, kMaxBots);
    server.botCountOverride_ = applied;
    // Apply the new target on the next tick.
    server.nextBotMaintainMillis_ = 0;
    std::string reply = "Bot count target set to " + std::to_string(applied);
    if (applied != requested) {
        reply += " (requested " + std::to_string(requested) + ", capped at " +
                 std::to_string(kMaxBots) + ")";
    }
    // The count still reflects the previous tick.
    reply += " (was " + plural(static_cast<int>(server.bots_.size()), "bot", "bots") + ").";
    out(reply);
}

// List the active squads.
// Time O(n^3 + T), space O(bytes + S).
void GameServer::AdminCommand::squads() {
    // What the REWARD RULE sees, which is the question a report of
    // "squad loot is not working" is actually asking. The party bar is
    // drawn from the roster; loot and XP are ranked off the per-tick
    // index, and the two can legitimately disagree -- a member with no
    // body, a bot, a squad of one. Printing both side by side is what
    // tells an operator which of those it is.
    if (server.squads_.empty()) {
        out("No squads.");
        return;
    }
    for (const auto& entry : server.squads_.all()) {
        const Squad& squad = entry.second;
        std::string line = squad.id + (squad.isPublic ? " [public]" : " [private]") + ":";
        int inWorld = 0; // members with a body, bots included
        int bodiless = 0;
        bool pooled = false;
        for (const SquadMemberId& member : squad.members) {
            const Entity body = server.squadEntityOf(member);
            line += " " + escapedMarkup(server.squadDisplayName(member)) + "(";
            if (body == NULL_ENTITY) {
                ++bodiless;
                line += "no body";
            } else {
                ++inWorld;
                if (member.bot()) line += "bot, ";
                const std::string biome = server.biomeOfEntity(body);
                line += biome.empty() ? "?" : server.biomeLabel(biome);
                if (server.squadIndex_.membersOf(body) != nullptr) {
                    pooled = true;
                    // A bot pools its damage in but is never handed a
                    // free share, so it is not "shares" either way.
                    line += member.bot() ? ", pools" : ", shares";
                } else {
                    line += ", ALONE";
                }
            }
            line += ")";
        }
        out(line);
        // The VERDICT, and when it is no, the reason -- which is the
        // whole point of the command. "It says ALONE" is not something
        // anybody should have to bring back here to have interpreted.
        if (pooled) {
            out("  -> pooled: loot and XP are shared across this squad "
                "(bots pool their damage in but are paid nothing they did not earn)");
        } else if (inWorld >= 2) {
            out("  -> NOT pooled, and it should be. This is a bug; say so.");
        } else {
            std::string why = "  -> not pooled: a squad needs two members in the world "
                              "at once";
            if (bodiless > 0) {
                why += "; " + plural(bodiless, "member has", "members have") +
                       " no body right now (title screen)";
            }
            out(why + ".");
        }
    }
}

// Manage the server's bots.
// Time O(bots + biomes * bytes + T), space O(bytes + S).
void GameServer::AdminCommand::bots() {
    // What the population is DOING, not how big it is. A field of bots
    // that all report "roam" is a field of bots with nothing to fight,
    // which is a fact about the map's mob supply rather than about the
    // controller -- and it is otherwise invisible from inside the game.
    std::array<int, 7> tally{};
    int alive = 0;
    int dead = 0;
    for (const Bot& bot : server.bots_) {
        if (bot.entity == NULL_ENTITY || !server.world_.isAlive(bot.entity)) {
            ++dead;
            continue;
        }
        if (server.world_.has<Dead>(bot.entity)) {
            ++dead;
            continue;
        }
        ++alive;
        const auto slot = static_cast<std::size_t>(bot.ai.activity);
        if (slot < tally.size()) ++tally[slot];
    }
    std::string line = plural(alive, "bot", "bots") + " alive";
    if (dead > 0) line += ", " + std::to_string(dead) + " down";
    line += ":";
    for (std::size_t i = 0; i < tally.size(); ++i) {
        if (tally[i] == 0) continue;
        line += " " + std::to_string(tally[i]) + " " + botActivityName(static_cast<BotActivity>(i));
    }
    if (alive == 0) line = "No bots.";
    out(line);
    // And WHERE they are. The population is spread evenly over the
    // biomes, and "evenly" is a claim an operator should be able to hold
    // to the light rather than take on trust.
    std::vector<int> perBiome;
    server.countBotsPerBiome(perBiome);
    std::string spread;
    for (std::size_t i = 0; i < server.botBiomes().size(); ++i) {
        if (!spread.empty()) spread += ", ";
        spread += server.biomeLabel(server.botBiomes()[i].name) + " " + std::to_string(perBiome[i]);
    }
    if (!perBiome.empty() && perBiome.back() > 0) {
        spread +=
            (spread.empty() ? "" : ", ") + std::string("elsewhere ") + std::to_string(perBiome.back());
    }
    if (!spread.empty()) out("By biome: " + spread);
}

// Report the current boss status.
// Time O(n^2 + T), space O(bytes + sessions + S) (amortized).
void GameServer::AdminCommand::bossStatus() {
    // Two questions an operator asks together: is a boss of the top tier
    // loose somewhere, and who is in the Trial Grounds right now. Both
    // walk only what this server simulates; reading changes nothing.
    constexpr std::size_t kShown = 30;
    // Find the position of the entry.
    // Callback time O(bytes + T), space O(bytes + S) (including biomeOfRealm() and biomeLabel()).
    const auto placeOf = [&](Realm realm) {
        const std::string biome = server.biomeOfRealm(realm);
        return biome.empty() ? "realm " + std::to_string(realmIndex(realm)) : server.biomeLabel(biome);
    };

    // -- apex mobs: wild, summoned by the console or laid by an event,
    // but not a pet (a flower's apex summon), not a trial chamber's (those
    // are counted under their run below) and one row for a whole chain.
    std::vector<std::string> apexRows;
    int inChambers = 0;
    Query<MobTag, Transform, MobType> mobs{server.world_};
    mobs.without<Pet>();
    // Collect matching mobs.
    // Callback time O(bytes + T), space O(bytes + S).
    mobs.each([&](Entity entity, MobTag&, Transform& at, MobType& type) {
        if (rarityIndex(type.rarity) < rarityIndex(Rarity::Apex)) return;
        if (server.world_.has<Dead>(entity)) return;
        if (const BodySegment* segment = server.world_.tryGet<BodySegment>(entity);
            segment != nullptr && !segment->head) {
            return;
        }
        if (server.world_.has<TrialMob>(entity)) {
            ++inChambers;
            return;
        }
        std::string row = std::string(rarityLabel(type.rarity)) + " " +
                          content().mob(type.configIndex).name + " - " + placeOf(at.realm) + " (" +
                          std::to_string(std::lround(at.position.x)) + ", " +
                          std::to_string(std::lround(at.position.y)) + ")";
        if (const Health* health = server.world_.tryGet<Health>(entity); health && health->max > 0) {
            row += ", " +
                   std::to_string(std::lround(100.0 * std::max(0.0, health->current) / health->max)) +
                   "% health";
        }
        apexRows.push_back(std::move(row));
    });
    if (apexRows.empty()) {
        out("No apex mobs alive.");
    } else {
        out("Apex mobs alive (" + std::to_string(apexRows.size()) + "):");
        for (std::size_t i = 0; i < apexRows.size() && i < kShown; ++i) {
            out("  " + apexRows[i]);
        }
        if (apexRows.size() > kShown) {
            out("  ... and " + std::to_string(apexRows.size() - kShown) + " more");
        }
    }
    if (inChambers > 0) {
        out("  (plus " + std::to_string(inChambers) + " apex in Trial Grounds chambers)");
    }

    // -- the Trial Grounds: every account on a run, with where its run is
    // when this server holds it.
    // Get the phase name.
    // Callback time O(1), space O(1).
    const auto phaseName = [](TrialPhase phase) {
        switch (phase) {
            case TrialPhase::Idle:
                return "idle";
            case TrialPhase::Active:
                return "fighting";
            case TrialPhase::Intermission:
                return "between waves";
            case TrialPhase::Preparing:
                return "waiting to start";
            case TrialPhase::Complete:
                return "floor complete";
            case TrialPhase::Failed:
                return "failed";
        }
        return "?";
    };
    std::vector<std::string> trialRows;
    for (const auto& entry : server.sessions_) {
        const Session& other = entry.second;
        if (!other.inTrial()) continue;
        const TrialRun* run = nullptr;
        for (const TrialRun& trial : server.trials_) {
            if (trial.phase != TrialPhase::Idle && trial.owner == entry.first) run = &trial;
        }
        std::string row = other.username;
        if (other.nameplate() != other.username) row += " (" + other.nameplate() + ")";
        if (run != nullptr) {
            row += " - floor " + std::to_string(run->floor) + " (" +
                   rarityLabel(trialRarity(run->floor)) + "), chamber " + std::to_string(run->chamber) +
                   "/" + std::to_string(kTrialChambersPerFloor);
            if (run->phase == TrialPhase::Active || run->phase == TrialPhase::Intermission) {
                row += ", wave " + std::to_string(run->wave) + "/" + std::to_string(run->waveCount);
            }
            row +=
                ", " + std::string(phaseName(run->phase)) + ", " + plural(run->stars, "star", "stars");
            if (run->deaths > 0) row += ", " + plural(run->deaths, "death", "deaths");
            if (run->chamberStartedMillis > 0 && run->phase == TrialPhase::Active) {
                row += ", " +
                       std::to_string(
                           std::lround((server.clockMillis_ - run->chamberStartedMillis) / 1000.0)) +
                       "s in";
            }
        } else {
            // Picked a floor and not yet in it here, or playing it on
            // another server of a sharded game.
            if (other.trialFloor > 0) row += " - floor " + std::to_string(other.trialFloor);
            row += playingElsewhere(other) ? " (on a linked server)" : " (joining)";
        }
        trialRows.push_back(std::move(row));
    }
    if (trialRows.empty()) {
        out("Nobody is in the Trial Grounds.");
    } else {
        out("In the Trial Grounds (" + std::to_string(trialRows.size()) + "):");
        for (const std::string& row : trialRows)
            out("  " + row);
    }
    if (server.gateway_ || server.shard_) {
        out("Apex mobs are this server's only: each linked server simulates its own "
            "biomes.");
    }
}

} // namespace flix
