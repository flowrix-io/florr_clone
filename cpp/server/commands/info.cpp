// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/bot_identity.h"
#include "server/systems/spawning.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace flix {
using namespace command;

// Handle the info command.
// Time O(n^2 + T), space O(n + S) (expected).
bool GameServer::handleInfoCommand(Session& session, net::Connection& connection,
                                   const std::string& verb, const std::string& argument) {
    // Append the next result.
    // Callback time O(bytes + frames), space O(bytes).
    const auto out = [&](const std::string& text) { sendSystem(connection, text); };
    if (verb == "/biome") {
        if (gateway_) {
            out(biomeBreakdownFromServers());
            return true;
        }
        // Count live flowers by biome, including bots. A split flower counts once.
        std::unordered_set<Entity> parkedHalves;
        for (const auto& entry : sessions_) {
            if (entry.second.splitOther != NULL_ENTITY) parkedHalves.insert(entry.second.splitOther);
        }
        std::unordered_map<std::string, int> population;
        int total = 0;
        Query<PlayerTag, Transform> flowers{world_};
        // Count matching flowers.
        // Callback time O(bytes + T), space O(S) (including biomeOfEntity() and biomeLabel()).
        flowers.each([&](Entity entity, PlayerTag&, Transform&) {
            if (world_.has<Dead>(entity)) return;
            if (parkedHalves.count(entity)) return;
            const std::string biome = biomeOfEntity(entity);
            if (biome.empty()) return;
            const std::string label = biomeLabel(biome);
            if (label.empty()) return;
            ++population[label];
            ++total;
        });
        if (total == 0) {
            out("No players are currently in any biome.");
            return true;
        }
        std::vector<std::pair<std::string, int>> counts(population.begin(), population.end());
        // Compare counts by value.
        // Callback time O(1), space O(1).
        std::sort(counts.begin(), counts.end(), [](const auto& a, const auto& b) {
            if (a.second != b.second) return a.second > b.second;
            return a.first < b.first;
        });
        std::string breakdown;
        for (const auto& [label, count] : counts) {
            if (!breakdown.empty()) breakdown += "<br/>";
            breakdown += escapedMarkup(label) + ": " + std::to_string(count);
        }
        out(std::string("<span style=\"color: #4fc3f7;\">Most populated biome: <b>") +
            escapedMarkup(counts.front().first) + "</b> (" +
            plural(counts.front().second, "player", "players") + ")</span><br/>" + breakdown);
        return true;
    }

    if (verb == "/profile") {
        sendPlayerProfileView(session, connection, argument);
        return true;
    }

    if (verb == "/players-online") {
        // Count signed-in players here. A gateway sees remote sessions via elsewhere.
        int inGame = 0;
        int onTitle = 0;
        for (const auto& entry : sessions_) {
            const Session& session = entry.second;
            if (session.playing() || session.elsewhere.slot != 0)
                ++inGame;
            else if (session.authenticated())
                ++onTitle;
        }
        out(std::string("<span style=\"color: #4fc3f7;\">Players online: <b>") +
            std::to_string(inGame + onTitle) + "</b> (in game: <b>" + std::to_string(inGame) +
            "</b>, on title screen: <b>" + std::to_string(onTitle) + "</b>)</span>");
        return true;
    }

    if (verb == "/boss-timers") {
        if (gateway_) {
            out(bossTimersFromServers());
            return true;
        }
        // A ready clock lets the next Super roll for an upgrade.
        const auto& clocks = spawning_->bossClocks();
        std::string lines;
        for (const SpawnSystem::BiomeBossClock& clock : clocks) {
            if (!clock.scattered) continue;
            if (!lines.empty()) lines += "<br/>";
            lines += escapedMarkup(biomeLabel(clock.biome)) + ": eternal " +
                     clockWaitLabel(clock.eternalReadyMillis - clockMillis_) + ", apex " +
                     clockWaitLabel(clock.apexReadyMillis - clockMillis_);
        }
        if (lines.empty()) {
            out("No biome clocks yet (the spawner has not run).");
            return true;
        }
        out("<span style=\"color: #ffb74d;\">Boss cooldowns:</span><br/>" + lines);
        return true;
    }

    if (verb == "/level-from-string" || verb == "/loadout-from-string") {
        if (argument.empty()) {
            out("Usage: " + verb + " &lt;name&gt;");
            return true;
        }
        const BotIdentity identity = botIdentityForName(argument, kLoadoutActiveSlots);
        if (verb == "/level-from-string") {
            out("\"" + argument + "\" would be level " + std::to_string(identity.level) + ".");
            return true;
        }
        std::string lines;
        for (std::size_t i = 0; i < identity.slots.size(); ++i) {
            const BotIdentity::Slot& slot = identity.slots[i];
            const std::string petal = slot.petalIndex == kInvalidIndex
                                          ? std::string("(none)")
                                          : content().petal(slot.petalIndex).id;
            if (i > 0) lines += "<br/>";
            lines += "Slot " + std::to_string(i + 1) + ": " + rarityName(slot.rarity) + " " + petal;
        }
        out("\"" + argument + "\" loadout:<br/>" + lines);
        return true;
    }

    if (verb == "/help") {
        out(commandHelp(session));
        return true;
    }

    return false;
}

} // namespace flix
