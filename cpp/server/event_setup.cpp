// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"
#include "server/text.h"
#include "shared/game/admin_arena.h"
#include "shared/game/config.h"
#include "shared/game/hosted_teams.h"
#include "shared/game/tiled_map.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace flix {

// Run the event setup.
// Time O(n^3 + T), space O(n + S) (amortized).
void GameServer::runEventSetup(Session& host, net::Connection& peer, const Json& q) {
    const auto kind = q["kind"].asString(), action = q["action"].asString();
    // Report why the operation failed.
    // Callback time O(T), space O(S) (including sendAdminTools()).
    const auto fail = [&](const std::string& msg) { sendAdminTools(host, peer, kind, false, msg); };
    if (!host.admin || !adminMay(host, AdminPower::SpawnMobs)) {
        fail("Full admin hosting permission required.");
        return;
    }
    if (kind != "event" && kind != "arena") {
        fail("Invalid tool.");
        return;
    }
    std::string message = "Event presets and temporary kits";
    if (kind == "arena" && action != "stroke" && action != "update") {
        fail("Unknown arena action.");
        return;
    }
    if (kind == "arena" && action == "update") {
        refreshHostedArena(false);
        if (!database_.save()) {
            fail("Map updated but could not be saved to disk.");
            return;
        }
        sendAdminTools(host, peer, "arena", true, "Map updated for everyone and saved.");
        return;
    }
    if (action == "rules") {
        if (!adminMay(host, AdminPower::GivePetals)) {
            fail("Event restrictions require tier 1-2 access.");
            return;
        }
        const Json rules = q["rules"];
        const double max = rules["maxRarity"].asDouble(-1), slots = rules["activeSlots"].asDouble(-1);
        if (!rules.isObject() || !std::isfinite(max) || max < 0 || max >= kRarityCount ||
            std::floor(max) != max || !std::isfinite(slots) || slots < 1 ||
            slots > kLoadoutActiveSlots || std::floor(slots) != slots ||
            !rules["bannedPetals"].isArray() || rules["bannedPetals"].size() > 128 ||
            !rules["bannedRarities"].isArray() || rules["bannedRarities"].size() > kRarityCount) {
            fail("Invalid event rules.");
            return;
        }
        for (const auto& id : rules["bannedPetals"].items())
            if (content().petalIndex(id.asString()) == kInvalidIndex) {
                fail("Unknown banned petal.");
                return;
            }
        for (const auto& r : rules["bannedRarities"].items()) {
            const double n = r.asDouble(-1);
            if (!std::isfinite(n) || n < 0 || n >= kRarityCount || std::floor(n) != n) {
                fail("Invalid banned rarity.");
                return;
            }
        }
        if (rules.contains("petalBans")) {
            if (!rules["petalBans"].isArray() || rules["petalBans"].size() > 256) {
                fail("Invalid petal bans.");
                return;
            }
            for (const auto& ban : rules["petalBans"].items()) {
                const double r = ban["rarity"].asDouble(-2);
                if (content().petalIndex(ban["id"].asString()) == kInvalidIndex || !std::isfinite(r) ||
                    r < -1 || r >= kRarityCount || std::floor(r) != r) {
                    fail("Invalid petal ban.");
                    return;
                }
            }
        }
        hostedArenaRules_ = rules;
        rebuildHostedRules();
        saveHostedArena();
        message = "Rules applied and autosaved. Restricted gear is removed from temporary bags only.";
    }
    if (action == "petal_ban") {
        if (!adminMay(host, AdminPower::GivePetals)) {
            fail("Event restrictions require tier 1-2 access.");
            return;
        }
        const auto name = trimmed(q["item"].asString());
        const double r = q["rarity"].asDouble(-2);
        if (name.empty() || name.size() > 128 || !std::isfinite(r) || r < -1 || r >= kRarityCount ||
            std::floor(r) != r) {
            fail("Choose a petal name and a rarity (or all rarities).");
            return;
        }
        auto index = content().petalIndex(name);
        if (index == kInvalidIndex) {
            for (std::uint16_t i = 0; i < content().petalCount(); ++i)
                if (lowerCase(content().petal(i).name) == lowerCase(name)) {
                    if (index != kInvalidIndex) {
                        fail("Ambiguous petal name; select a search result.");
                        return;
                    }
                    index = i;
                }
        }
        if (index == kInvalidIndex) {
            fail("Petal name not found.");
            return;
        }
        const auto& petal = content().petal(index);
        Json bans = Json::array();
        for (const auto& ban : hostedArenaRules_["petalBans"].items())
            if (ban["id"].asString() != petal.id || ban["rarity"].asInt(-2) != int(r)) bans.push(ban);
        if (!q["remove"].asBool()) {
            if (bans.size() >= 256) {
                fail("Maximum 256 petal bans.");
                return;
            }
            Json ban = Json::object();
            ban["id"] = petal.id;
            ban["rarity"] = int(r);
            bans.push(ban);
        } else if (r == -1) {
            Json legacy = Json::array();
            for (const auto& id : hostedArenaRules_["bannedPetals"].items())
                if (id.asString() != petal.id) legacy.push(id);
            hostedArenaRules_["bannedPetals"] = legacy;
        }
        hostedArenaRules_["petalBans"] = bans;
        rebuildHostedRules();
        saveHostedArena();
        message = std::string(q["remove"].asBool() ? "Unbanned " : "Banned ") + petal.name + " / " +
                  (r == -1 ? "all rarities" : rarityLabel(Rarity(int(r))));
    }
    if (action == "team_mode" || action == "team_assign") {
        const auto mode = q["mode"].asString();
        if (action == "team_mode") {
            if (mode != "none" && mode != "ffa" && mode != "solo" && mode != "admins" &&
                mode != "manual") {
                fail("Unknown team mode.");
                return;
            }
            if (mode == "none") hostedArenaTeams_ = Json::object();
            hostedArenaTeams_["mode"] = mode;
            if (mode == "solo") hostedArenaTeams_["leader"] = host.userId;
        } else {
            const double n = q["team"].asDouble(-1);
            const auto id = q["player"].asString();
            bool present = false;
            for (const auto& [cid, s] : sessions_)
                if (s.authenticated() && s.userId == id && s.realm == kAdminArenaRealm) present = true;
            if (!present || !std::isfinite(n) || n < 1 || n > 4 || std::floor(n) != n) {
                fail("Select an arena participant and team.");
                return;
            }
            // Freeze automatic sides before a manual adjustment, so one edit
            // never silently moves everybody else's team.
            if (hostedArenaTeams_["mode"].asString() != "manual") {
                Json assignments = Json::object();
                for (const auto& [cid, s] : sessions_)
                    if (s.authenticated() && s.realm == kAdminArenaRealm)
                        assignments[s.userId] = hostedTeamFor(s) ? hostedTeamFor(s) : 2;
                hostedArenaTeams_["assignments"] = assignments;
            }
            hostedArenaTeams_["mode"] = "manual";
            hostedArenaTeams_["assignments"][id] = int(n);
        }
        const bool normal = action == "team_mode" && mode == "none";
        if (!normal) hostedArenaPvp_ = true;
        for (auto& [cid, s] : sessions_)
            if (s.playing() && s.realm == kAdminArenaRealm) {
                applyHostedTeam(s);
                for (Entity e : bodiesOf(s))
                    syncKitPvp(e, hostedArenaPvp_);
                if (auto* c = listener_.find(cid))
                    sendSystem(*c,
                               normal ? "Teams disabled. Normal PvP rules apply."
                               : hostedTeamFor(s)
                                   ? "Arena team: " + std::string(kHostedTeamNames[hostedTeamFor(s)]) +
                                         ". Teammates cannot damage one another."
                                   : "Arena: free for all.");
            }
        saveHostedArena();
        message = normal ? "Teams cleared and autosaved. PvP unchanged."
                         : "Teams applied and autosaved. PvP enabled.";
    }
    if (action == "save_current") {
        saveHostedArena();
        if (!database_.save()) {
            fail("Could not save arena to disk.");
            return;
        }
        message = "Arena saved to disk.";
    }

    if (kind == "arena" && action == "stroke") {
        const auto& points = q["points"];
        const double size = q["size"].asDouble();
        if (!points.isArray() || points.size() > 512 || !std::isfinite(size) || size < 1 || size > 16 ||
            std::floor(size) != size) {
            fail("Invalid brush stroke.");
            return;
        }
        const int cols = terrain_->tileCols(kAdminArenaRealm),
                  rows = terrain_->tileRows(kAdminArenaRealm);
        AdminArenaLayout layout = terrain_->adminArena;
        const std::uint8_t paint =
            std::uint8_t(q["erase"].asBool() ? AdminArenaEdit::Open : AdminArenaEdit::Wall);
        for (const auto& point : points.items()) {
            if (!point.isArray() || point.size() != 2) {
                fail("Invalid brush point.");
                return;
            }
            const double x = point[0].asDouble(-1), y = point[1].asDouble(-1);
            if (!std::isfinite(x) || !std::isfinite(y) || x < 1 || y < 1 || x >= cols - 1 ||
                y >= rows - 1 || std::floor(x) != x || std::floor(y) != y) {
                fail("Brush point outside map.");
                return;
            }
            for (int row = int(y); row < std::min(rows - 1, int(y + size)); ++row)
                for (int col = int(x); col < std::min(cols - 1, int(x + size)); ++col)
                    layout.edits[std::size_t(row) * cols + col] = paint;
        }
        std::string error;
        if (!installHostedArena(std::move(layout), error)) {
            fail(error);
            return;
        }
        refreshHostedArena(false);
        sendAdminTools(host, peer, kind, true, "Brush applied.");
        return;
    }
    if (kind == "arena") {
        fail("Unknown arena action.");
        return;
    }
    const auto name = q["name"].asString();
    const bool validName =
        !name.empty() && name.size() <= 32 &&
        name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") ==
            std::string::npos;
    if (action == "save" || action == "load" || action == "delete") {
        if (!validName) {
            fail("Event name: 1-32 letters, digits, _ or -.");
            return;
        }
        if (action == "save") {
            const auto& events = database_.storedTable("adminEvents");
            if (events.size() >= 50 && !events.contains(name)) {
                fail("Maximum 50 saved events.");
                return;
            }
            saveHostedArena();
            database_.rawTable("adminEvents")[name] = database_.storedTable("adminArena");
            message = "Saved event " + name;
        } else if (action == "delete") {
            database_.rawTable("adminEvents").erase(name);
            message = "Deleted event " + name;
        } else {
            const auto event = database_.storedTable("adminEvents")[name];
            if (!event.isObject()) {
                fail("Event not found.");
                return;
            }
            if ((event["kit"].isObject() || event["rules"].size() > 0) &&
                !adminMay(host, AdminPower::GivePetals)) {
                fail("This event's kit requires tier 1-2 admin access.");
                return;
            }
            database_.rawTable("adminArena") = event;
            initHostedArena();
            refreshHostedArena(true);
            message = "Loaded event " + name;
        }
        database_.markDirty();
    }
    const bool kitAction = action == "capture" || action == "clear" || action == "off" ||
                           action == "add" || action == "slot" || action == "remove" ||
                           action == "clear_slot";
    if (kitAction) {
        if (!adminMay(host, AdminPower::GivePetals)) {
            fail("Temporary kits require tier 1-2 admin access.");
            return;
        }
        PlayerRecord kit =
            hostedArenaKit_.isObject() ? parsePlayerRecord(hostedArenaKit_) : PlayerRecord{};
        if (action == "capture" && host.customRun) {
            fail("Custom runs cannot be used as event kits.");
            return;
        }
        if (action == "capture") {
            kit = liveRecord(host);
            kit.stars = 0;
        } else if (action == "clear")
            kit = PlayerRecord{};
        else if (action == "clear_slot") {
            const double slot = q["slot"].asDouble(-1);
            if (!std::isfinite(slot) || slot < 0 || slot >= kLoadoutSlots || std::floor(slot) != slot) {
                fail("Invalid kit slot.");
                return;
            }
            kit.loadout.resize(kLoadoutSlots);
            kit.loadout[int(slot)].reset();
        } else if (action == "add" || action == "slot" || action == "remove") {
            const auto item = q["item"].asString();
            const auto type = content().petalIndex(item);
            const double r = q["rarity"].asDouble(-1), n = q["amount"].asDouble(-1);
            if (isCustomId(item)) {
                fail("Custom petals cannot be used in event kits.");
                return;
            }
            if (type == kInvalidIndex || !std::isfinite(r) || !std::isfinite(n) || r < 0 ||
                r >= kRarityCount || std::floor(r) != r || n < 1 || n > 1000000 || std::floor(n) != n) {
                fail("Invalid kit item, rarity or amount.");
                return;
            }
            if (action == "remove")
                kit.addItem(Rarity(int(r)), "petal_" + item, -int(n));
            else if (action == "add")
                kit.addItem(Rarity(int(r)), "petal_" + item, int(n));
            else {
                const double slot = q["slot"].asDouble(-1);
                if (!std::isfinite(slot) || slot < 0 || slot >= kLoadoutSlots ||
                    std::floor(slot) != slot) {
                    fail("Invalid kit slot.");
                    return;
                }
                kit.loadout.resize(kLoadoutSlots);
                StoredItem stored;
                stored.petalType = item;
                stored.rarity = Rarity(int(r));
                kit.loadout[int(slot)] = stored;
            }
        }
        if (action == "off")
            hostedArenaKit_ = Json{};
        else {
            const Json stored = playerRecordJson(kit);
            hostedArenaKit_ = Json::object();
            hostedArenaKit_["inventory"] = stored["inventory"];
            hostedArenaKit_["loadout"] = stored["loadout"];
            hostedArenaKit_["loadoutInInventory"] = stored["loadoutInInventory"];
        }
        saveHostedArena();
        message = "Temporary event kit updated. Normal inventories stay saved.";
    }
    if (kitAction || action == "load" || action == "rules" || action == "petal_ban")
        for (auto& [id, s] : sessions_)
            if (s.playing() && s.realm == kAdminArenaRealm) {
                persistPlayer(s);
                if (action == "rules" || action == "petal_ban") {
                    clearHostedGear(s);
                    enforceHostedRules(s);
                } else
                    applyHostedKit(s);
                applyAccountToSession(s);
                if (auto* c = listener_.find(id)) sendProfile(s, *c);
            }
    Json data = Json::object(), events = Json::array();
    for (const auto& key : database_.storedTable("adminEvents").keys())
        events.push(key);
    data["rules"] = hostedArenaRules_;
    data["teams"] = hostedArenaTeams_;
    std::vector<Json> roster;
    for (const auto& [cid, s] : sessions_)
        if (s.authenticated() && s.realm == kAdminArenaRealm) {
            Json row = Json::object();
            row["id"] = s.userId;
            row["name"] = s.username;
            row["team"] = hostedTeamFor(s);
            roster.push_back(row);
        }
    std::sort(roster.begin(), roster.end(),
              // Compare roster for sorting.
              // Callback time O(bytes + log fields), space O(bytes).
              [](const Json& a, const Json& b) { return a["name"].asString() < b["name"].asString(); });
    int offset = std::clamp(q["offset"].asInt(), 0, int(roster.size()));
    Json players = Json::array();
    for (int i = offset; i < int(roster.size()) && i < offset + 6; ++i)
        players.push(roster[i]);
    data["players"] = players;
    data["playerCount"] = int(roster.size());
    data["offset"] = offset;
    data["events"] = events;
    data["kitEnabled"] = hostedArenaKit_.isObject();
    data["kit"] = hostedArenaKit_;
    sendAdminTools(host, peer, "event", true, message, data);
}
}
