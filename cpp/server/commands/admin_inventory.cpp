// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/commands/admin_command.h"

#include <algorithm>
#include <array>
#include <utility>

#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/guilds.h"

namespace flix {
using namespace command;

// Replace the account's overworld level and possessions, never its permissions.
// Time O(petalCount * tiers + copies * log(petalCount) + T), space O(petalCount * tiers + S).
void GameServer::AdminCommand::alt() {
    const bool toAnyone = server.adminMay(session, AdminPower::GivePetals);
    if (!toAnyone && !session.admin) {
        out("Temporary admins at this tier cannot replace inventories.");
        return;
    }
    if (words.size() > 2) {
        out("Usage: alt [username] (default: yourself; replaces level, inventory and equipped petals)");
        return;
    }
    const Account* account = words.size() == 1
        ? std::as_const(server.database_).findUserById(session.userId)
        : std::as_const(server.database_).findUser(words[1]);
    if (!toAnyone && (!account || account->id != session.userId)) {
        out("Admins at this tier can use alt only on themselves.");
        return;
    }
    if (!account) {
        out("Player not found.");
        return;
    }
    if (account->id != session.userId && account->admin &&
        account->adminTier <= server.adminTier(session)) {
        out("Only a higher-ranked admin can replace another admin's inventory.");
        return;
    }
    const std::string userId = account->id;
    const std::string username = account->username;
    Session* target = server.sessionForUser(username);
    // Remote and temporary run state must not restore an old bag after this edit.
    if (target && (server.playingElsewhere(*target) || target->arena || target->eventKit ||
                   target->customRun || target->playingIn(Realm::Maze))) {
        out("Leave the run and join this server's overworld, or sign out, before using alt.");
        return;
    }

    constexpr std::array<int, 9> totals = {
        175406, 170517, 168702, 170698, 233829, 19856, 6308, 573, 392,
    };
    PlayerRecord replacement;
    for (std::size_t tier = 0; tier < totals.size(); ++tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        std::vector<std::uint16_t> pool;
        std::vector<double> cumulativeWeights;
        double totalWeight = 0.0;
        for (std::size_t i = 0; i < content().filePetalCount(); ++i) {
            const auto index = static_cast<std::uint16_t>(i);
            const PetalConfig& petal = content().petal(index);
            if (rarity == Rarity::Eternal &&
                (petal.id == "square" || petal.id == "splitter" ||
                 petal.id == "c++" || petal.id == "c--")) continue;
            // Use the normal loot pool: no admin/design petals, unobtainable eggs,
            // restricted special sources, or forms outside their rarity gates.
            if (petal.id != "sparkle" && !petal.creationRetired &&
                petalIsMobLoot(content(), index) && petalComesAt(petal, rarity)) {
                pool.push_back(index);
                // Base price is a commonness proxy, not a simulated farming drop rate.
                // Everyday petals get more copies; expensive and unusual ones stay scarce.
                totalWeight += 10.0 / std::max(10.0, petal.price);
                cumulativeWeights.push_back(totalWeight);
            }
        }
        if (pool.empty()) {
            out("No obtainable petals for one of the requested rarities. Nothing changed.");
            return;
        }
        std::vector<int> counts(pool.size(), 0);
        for (int copy = 0; copy < totals[tier]; ++copy) {
            const auto selected = std::upper_bound(cumulativeWeights.begin(), cumulativeWeights.end(),
                                                   server.rng_.unit() * totalWeight);
            // Floating-point multiplication can round the last draw up to totalWeight.
            const auto offset = static_cast<std::size_t>(selected - cumulativeWeights.begin());
            ++counts[std::min(offset, pool.size() - 1)];
        }
        for (std::size_t i = 0; i < pool.size(); ++i)
            if (counts[i] > 0)
                replacement.addItem(rarity, "petal_" + content().petal(pool[i]).id, counts[i]);
    }
    double xp = 0;
    for (int level = 1; level < 289; ++level) xp += xpForNextLevel(level);
    if (target) server.persistPlayer(*target);
    {
        PlayerRecord& record = server.database_.progress(userId);
        record.totalXp = xp;
        record.inventory = std::move(replacement.inventory);
        for (auto& worn : record.loadout) worn.reset();
        record.loadoutPresets.clear();
        record.loadoutPresetSkills.clear();
        record.activeLoadoutPreset = -1;
        // A lowered level cannot retain more spent talent points than it earns.
        if (record.skills.spent() > 289) record.skills = SkillSet{};
        server.database_.markDirty();
    }
    server.adminDbRefreshLive(userId);
    out("Set " + username + " to level 289 and replaced their inventory with the randomized alt kit. "
        "Equipped petals and saved loadouts were cleared.");
    audit("replaced " + username + "'s overworld level and inventory with the level-289 alt kit");
}

// Give the XP.
// Time O(bytes + T), space O(bytes + S).
void GameServer::AdminCommand::giveXp() {
    // Reuse the existing give permission, including full lower-tier
    // admins' self-only exception; no additional rank or privilege.
    const bool toAnyone = server.adminMay(session, AdminPower::GivePetals);
    if (!toAnyone && !session.admin) {
        out("Temporary admins at this tier cannot give XP.");
        return;
    }
    double amount = 0;
    if (words.size() < 2 || words.size() > 3 || !parseNumber(words[1], amount) || amount == 0 ||
        std::floor(amount) != amount) {
        out("Usage: give_xp <signed whole XP amount> [username] (default: yourself)");
        return;
    }
    Session* target = words.size() == 2 ? &session : server.sessionForUser(words[2]);
    const Account* account =
        target ? server.database_.findUserById(target->userId) : server.database_.findUser(words[2]);
    if (!toAnyone && (!account || account->id != session.userId)) {
        out("Admins at this tier can give XP only to themselves.");
        return;
    }
    if (!account) {
        out("Player not found.");
        return;
    }
    // Removing progress follows the database editor's existing rank rule.
    if (amount < 0 && account->id != session.userId && account->admin &&
        account->adminTier <= server.adminTier(session)) {
        out("Only a higher-ranked admin can remove XP from another admin.");
        return;
    }
    if (target && (target->arena || target->eventKit || target->elsewhere.state.arena ||
                   target->elsewhere.state.eventKit)) {
        out("XP cannot be granted during an arena run. Leave the arena first.");
        return;
    }
    const bool maze =
        target && (target->playingIn(Realm::Maze) ||
                   (playingElsewhere(*target) && target->elsewhere.state.realm == Realm::Maze));
    PlayerRecord& record = server.database_.progress(account->id);
    const PlayerProgress* live =
        target && target->playing() ? server.world_.tryGet<PlayerProgress>(target->entity) : nullptr;
    const double before = live ? live->totalXp : maze ? record.mazeTotalXp : record.totalXp;
    const double after = std::max(0.0, before + amount);
    if (!std::isfinite(before) || before < 0 || !std::isfinite(after) || after == before) {
        out("XP grant refused: invalid balance, overflow, or amount too small for this total.");
        return;
    }
    // Bank earned XP first, then use the editor's existing refresh path
    // to update both split bodies, levels, stats and the online profile.
    if (target) server.persistPlayer(*target);
    (maze ? record.mazeTotalXp : record.totalXp) = after;
    server.database_.markDirty();
    server.adminDbRefreshLive(account->id);
    out("Gave " + words[1] + (maze ? " maze XP to " : " XP to ") + account->username +
        ". Level: " + std::to_string(levelFromTotalXp(after).level) + ".");
    audit("gave " + words[1] + (maze ? " maze XP to " : " XP to ") + account->username);
}

// Give the petals.
// Time O(n^3 + T), space O(bytes + S).
void GameServer::AdminCommand::givePetals() {
    // A tier that may give petals gives them to anyone. A database admin
    // of a lower tier gives them to their own account only -- "own" by
    // the session's account id, never by a name. A temporary grant below
    // the giving tiers gives nothing at all: otherwise a tier 3 admin
    // could hand petals to anyone by lending them the console.
    const bool toAnyone = server.adminMay(session, AdminPower::GivePetals);
    const std::string givingTiers = "tiers 1-" + std::to_string(lowestTierWith(AdminPower::GivePetals));
    if (!toAnyone && !session.admin) {
        out("A temporary tier " + std::to_string(server.adminTier(session)) +
            " admin cannot give petals (" + givingTiers + " only).");
        return;
    }
    // Asked before "not found", so a refused tier learns nothing of which
    // offline accounts exist.
    // Check the reason for the refusal.
    // Callback time O(bytes + frames), space O(bytes).
    const auto refusedFor = [&](const std::string& userId) {
        if (toAnyone || (!userId.empty() && userId == session.userId)) return false;
        out("Tier " + std::to_string(server.adminTier(session)) +
            " admins can give petals only to themselves (" + givingTiers + " give to anyone).");
        return true;
    };
    if (words.size() >= 2 && lowerCase(words[1]) == "all") {
        Rarity rarity = Rarity::Common;
        int amount = 0;
        if (words.size() < 4 || !parseRarityStrict(lowerCase(words[2]), rarity) ||
            !parseInteger(words[3], amount) || amount < 1 || amount > kMaxStackCount) {
            out("Usage: give all <rarity> <amount> [username] [--exclude <petal> ...] (1 to " +
                std::to_string(kMaxStackCount) + ")");
            return;
        }
        std::size_t next = 4;
        const bool self = next == words.size() || words[next] == "--exclude";
        const std::string username = self ? std::string() : words[next++];
        std::vector<bool> excluded(content().petalCount(), false);
        std::string excludedNames;
        if (next < words.size()) {
            if (words[next++] != "--exclude" || next == words.size()) {
                out("Usage: give all <rarity> <amount> [username] [--exclude <petal> ...]");
                return;
            }
            for (; next < words.size(); ++next) {
                // Accept space-separated IDs and comma-separated lists.
                std::size_t begin = 0;
                do {
                    const std::size_t comma = words[next].find(',', begin);
                    const std::string name = lowerCase(words[next].substr(begin, comma - begin));
                    const std::uint16_t index = content().petalIndex(name);
                    if (name.empty() || index == kInvalidIndex) {
                        out("Unknown excluded petal \"" + name + "\". Nothing was given.");
                        return;
                    }
                    if (!excluded[index]) {
                        excluded[index] = true;
                        excludedNames += (excludedNames.empty() ? "" : ", ") + name;
                    }
                    if (comma == std::string::npos) break;
                    begin = comma + 1;
                } while (true);
            }
        }
        CommandTarget target;
        target.session = !self ? server.sessionForUser(username) : nullptr;
        const bool online = target.session != nullptr;
        const Account* offline = !self && !online ? server.database_.findUser(username) : nullptr;
        const std::string userId = self                 ? session.userId
                                   : online             ? target.session->userId
                                   : offline != nullptr ? offline->id
                                                        : std::string();
        if (refusedFor(userId)) return;
        if (userId.empty()) {
            out("Player \"" + username + "\" not found.");
            return;
        }
        PlayerRecord& record = server.database_.progress(userId);
        // The files' petals: a petal design is the Custom mode's alone.
        for (std::size_t i = 0; i < content().filePetalCount(); ++i) {
            if (excluded[i]) continue;
            record.addItem(rarity, "petal_" + content().petal(i).id, amount);
        }
        server.database_.markDirty();
        // One profile for the whole batch, rather than one per petal.
        if (self)
            server.sendProfile(session, connection);
        else if (online)
            server.sendProfile(*target.session);
        out("Gave " + std::to_string(amount) + "x every " + adminRarityName(rarity) + " petal" +
            (excludedNames.empty() ? std::string() : " except " + excludedNames) + " to " +
            (self ? std::string("yourself") : username) + ".");
        audit("gave " + std::to_string(amount) + "x every " + adminRarityName(rarity) + " petal" +
              (excludedNames.empty() ? std::string() : " except " + excludedNames) + " to " +
              (self ? session.username : server.database_.canonicalUsername(username)));
        return;
    }
    if (words.size() < 4 || words.size() > 5) {
        out("Usage: give <username> <itemType> <rarity> [amount]");
        out("       give all <rarity> <amount> [username] [--exclude <petal> ...]");
        out("  amount: how many to give (default 1).");
        out("  Works for online players and offline accounts alike, by account name");
        out("  \xE2\x80\x94 offline gives are saved directly to the account.");
        out("  Examples:");
        out("    give Username basic rare");
        out("    give Username rose legendary 5");
        out("  Item types:");
        out("    Petals: any petal type (e.g., basic, rose, stinger)");
        out("  Valid rarities: " + rarityList());
        return;
    }
    int amount = 1;
    if (words.size() == 5 && (!parseInteger(words[4], amount) || amount < 1)) {
        out("Invalid amount \"" + words[4] + "\". Amount must be a whole number from 1 to " +
            std::to_string(kMaxStackCount) + ".");
        return;
    }
    const std::string itemType = lowerCase(words[2]);
    const std::string rarityText = lowerCase(words[3]);
    Rarity rarity = Rarity::Common;
    if (!parseRarityStrict(rarityText, rarity)) {
        out("Invalid rarity. Valid rarities: " + rarityList());
        return;
    }
    // A skin-studio petal design lives only in the Custom mode's records,
    // never an account's bag: it is no item type here.
    const std::uint16_t petalIndex =
        isCustomPetalId(itemType) ? kInvalidIndex : content().petalIndex(itemType);
    if (petalIndex == kInvalidIndex) {
        out("Petal type \"" + itemType + "\" does not exist or does not have rarity \"" + rarityText +
            "\"");
        return;
    }

    // Online by account name, otherwise straight into the persisted
    // account: a give that only worked for people currently logged in is
    // half a command, and the live inventory is rebuilt from the record on
    // the next connection anyway.
    CommandTarget target;
    target.session = server.sessionForUser(words[1]);
    const bool online = target.session != nullptr;
    if (online) target.name = target.session->username;
    // Find the account for the selected player.
    // Callback time O(bytes), space O(bytes).
    const std::string userId = online ? target.session->userId : [&] {
        const Account* account = server.database_.findUser(words[1]);
        return account != nullptr ? account->id : std::string();
    }();
    if (refusedFor(userId)) return;
    if (userId.empty()) {
        out("Player \"" + words[1] +
            "\" not found. Use list-players to see online players, "
            "or double-check the username for offline accounts.");
        return;
    }

    PlayerRecord& record = server.database_.progress(userId);
    record.addItem(rarity, "petal_" + content().petal(petalIndex).id, amount);
    server.database_.markDirty();
    if (online) server.sendProfile(*target.session);
    const std::string amountLabel = amount > 1 ? std::to_string(amount) + "x " : std::string();
    out("Gave " + amountLabel + adminRarityName(rarity) + " " + itemType + " petal to " +
        (online ? target.name + " (" + std::to_string(target.session->connection) + ")"
                : server.database_.canonicalUsername(words[1]) + " (offline)"));
    audit("gave " + std::to_string(amount) + "x " + adminRarityName(rarity) + " " + itemType + " to " +
          (online ? target.name : server.database_.canonicalUsername(words[1]) + " (offline)"));
}

// Take the petals.
// Time O(items * bytes + T), space O(bytes + S).
void GameServer::AdminCommand::takePetals() {
    // The reverse of give, under the same power: tiers that may give to
    // anyone may take from anyone. Taking from another admin follows the
    // database editor's rank rule, as removing XP does. The bag is
    // emptied first, then worn copies are taken off the bar.
    if (words.size() < 4 || words.size() > 5) {
        out("Usage: take <username> <petal> <rarity|all> [amount|all]");
        out("  amount: how many to take (default 1); \"all\" takes every copy.");
        out("  Takes from the bag first, then from equipped slots.");
        out("  Examples: take Username rose legendary 5   take Username mjolnir all all");
        out("  Valid rarities: " + rarityList());
        return;
    }
    if (!server.adminMay(session, AdminPower::GivePetals)) {
        out("Tier " + std::to_string(server.adminTier(session)) +
            " admins cannot take petals (tiers 1-" +
            std::to_string(lowestTierWith(AdminPower::GivePetals)) + " only).");
        return;
    }
    const std::string itemType = lowerCase(words[2]);
    // A skin-studio petal design lives only in the Custom mode's records,
    // never an account's bag: it is no item type here.
    const std::uint16_t petalIndex =
        isCustomPetalId(itemType) ? kInvalidIndex : content().petalIndex(itemType);
    if (petalIndex == kInvalidIndex) {
        out("Petal type \"" + itemType + "\" does not exist.");
        return;
    }
    const std::string rarityText = lowerCase(words[3]);
    const bool everyRarity = rarityText == "all";
    Rarity only = Rarity::Common;
    if (!everyRarity && !parseRarityStrict(rarityText, only)) {
        out("Invalid rarity. Valid rarities: " + rarityList() + ", or all");
        return;
    }
    const bool takeAll = words.size() == 5 && lowerCase(words[4]) == "all";
    int amount = 1;
    if (words.size() == 5 && !takeAll && (!parseInteger(words[4], amount) || amount < 1)) {
        out("Invalid amount \"" + words[4] + "\". Use a whole number from 1, or all.");
        return;
    }
    Session* online = server.sessionForUser(words[1]);
    const Account* account =
        online ? server.database_.findUserById(online->userId) : server.database_.findUser(words[1]);
    if (!account) {
        out("Player \"" + words[1] + "\" not found.");
        return;
    }
    if (account->id != session.userId && account->admin &&
        account->adminTier <= server.adminTier(session)) {
        out("Only a higher-ranked admin can take petals from another admin.");
        return;
    }
    const std::string key = "petal_" + content().petal(petalIndex).id;
    PlayerRecord& record = server.database_.progress(account->id);
    std::int64_t taken = 0;
    std::string detail;
    for (int tier = 0; tier < kRarityCount; ++tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        if (!everyRarity && rarity != only) continue;
        int left = takeAll ? std::numeric_limits<int>::max() : amount;
        int here = 0;
        const int inBag = std::min(left, record.itemCount(rarity, key));
        if (inBag > 0) {
            record.addItem(rarity, key, -inBag);
            left -= inBag;
            here += inBag;
        }
        // Then off the bar, the secondary row before the active one.
        for (std::size_t slot = record.loadout.size(); slot-- > 0 && left > 0;) {
            std::optional<StoredItem>& worn = record.loadout[slot];
            if (!worn || worn->petalType != content().petal(petalIndex).id || worn->rarity != rarity) {
                continue;
            }
            worn.reset();
            --left;
            ++here;
        }
        if (here > 0) {
            taken += here;
            detail +=
                (detail.empty() ? "" : ", ") + std::to_string(here) + "x " + adminRarityName(rarity);
        }
    }
    if (taken == 0) {
        out(account->username + " has no " + itemType +
            (everyRarity ? std::string() : std::string(" at ") + adminRarityName(only)) + " to take.");
        return;
    }
    server.database_.markDirty();
    // Rebuilds the live flower's petals from the edited bar and sends the
    // profile, as the database editor does after a loadout edit.
    server.adminDbRefreshLive(account->id);
    out("Took " + detail + " " + itemType + " from " + account->username +
        (online ? std::string() : " (offline)") + ".");
    audit("took " + detail + " " + itemType + " from " + account->username);
}

} // namespace flix
