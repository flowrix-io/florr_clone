// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "server/loot_eligibility.h"
#include "shared/ecs/components/player.h"

#include <unordered_map>

namespace flix {

namespace {

// Get the more damage.
// Time O(1), space O(1).
bool moreDamage(const Bounty::Share& a, const Bounty::Share& b) {
    return a.damage > b.damage;
}

struct Contender {
    Entity player;
    const std::vector<SquadBody>* squad;
    double score;
};

using Damage = std::unordered_map<Entity, double>;

// Get the damage.
// Time O(1), space O(1) (expected).
double damageOf(const Damage& damage, Entity body) {
    const auto found = damage.find(body);
    return found == damage.end() ? 0.0 : found->second;
}

// Rank squads by their contribution.
// Time O(groups + members + contributors log contributors), space O(groups + contributors) (expected).
std::vector<Contender> rankSquads(const std::vector<Bounty::Share>& contributors,
                                  const SquadEntityIndex& squads, Damage& damage) {
    std::vector<Contender> ranked;
    // Squad IDs are dense and local to this roster.
    const std::size_t unseen = contributors.size();
    std::vector<std::size_t> groupRows(squads.groups.size(), unseen);
    ranked.reserve(contributors.size());
    damage.reserve(contributors.size());

    for (const auto& share : contributors) {
        damage.emplace(share.player, share.damage);
        const auto group = squads.group.find(share.player);
        if (group == squads.group.end()) {
            ranked.push_back({share.player, nullptr, share.damage});
            continue;
        }
        auto& row = groupRows[group->second];
        if (row == unseen) {
            row = ranked.size();
            ranked.push_back({NULL_ENTITY, &squads.groups[group->second], 0.0});
        }
        ranked[row].score += share.damage;
    }

    // Everyone sharing a reward contributes to the divisor. A player between
    // lives counts only if their old flower took part in this fight.
    for (auto& row : ranked) {
        if (!row.squad) continue;
        // Count members who are present or dealt damage.
        // Callback time O(1), space O(1).
        const int people = contenderSize(*row.squad, [&](const SquadBody& member) {
            return !member.away || damageOf(damage, member.body) > 0;
        });
        row.score /= std::max(1, people);
    }
    std::stable_sort(ranked.begin(), ranked.end(),
                     // Compare ranked by score.
                     // Callback time O(1), space O(1).
                     [](const Contender& a, const Contender& b) { return a.score > b.score; });
    return ranked;
}

// An active player can share a squad's win without hitting the mob. A bot
// or a player between lives must have fought. If the cap splits a squad,
// the members who dealt the most damage get the remaining slots.
// Rank the squad members by damage.
// Time O(members log members), space O(members) (expected).
void rankMembers(const std::vector<SquadBody>& squad, const Damage& damage,
                 std::vector<SquadBody>& members) {
    members.clear();
    for (const auto& member : squad) {
        if ((!member.banks() || member.away) && damageOf(damage, member.body) <= 0) continue;
        members.push_back(member);
    }
    // Compare members by body.
    // Callback time O(1), space O(1).
    std::stable_sort(members.begin(), members.end(), [&](const SquadBody& a, const SquadBody& b) {
        return damageOf(damage, a.body) > damageOf(damage, b.body);
    });
}

} // namespace

// Rank damage contributors.
// Time O(contributors log contributors), space O(contributors) (linear when already sorted).
void rankContributors(const World& world, const Bounty* bounty, Credit credit,
                      std::vector<Bounty::Share>& ranked) {
    ranked.clear();
    if (!bounty) return;
    for (const auto& share : bounty->contributors()) {
        if (share.damage <= 0.0) continue;
        if (!world.has<PlayerTag>(share.player) &&
            (credit == Credit::ActivePlayers || world.isAlive(share.player)))
            continue;
        ranked.push_back(share);
    }
    if (!std::is_sorted(ranked.begin(), ranked.end(), moreDamage)) {
        std::stable_sort(ranked.begin(), ranked.end(), moreDamage);
    }
}

// Choose who receives the drops.
// Time O(contributors log contributors + members log members + groups), space O(contributors + members + groups).
// Expected.
void selectLootRecipients(const std::vector<Bounty::Share>& contributors, int slots,
                          const SquadEntityIndex* squads, std::vector<Entity>& out, double minScore) {
    out.clear();
    if (slots <= 0 || contributors.empty()) return;
    const auto limit = static_cast<std::size_t>(slots);
    // The output has at most 35 entries. Keep the common solo path allocation-free.
    // Check whether the reward was paid.
    // Callback time O(items), space O(1).
    const auto paid = [&](Entity player) {
        return std::find(out.begin(), out.end(), player) != out.end();
    };
    const bool hasSquad =
        squads && std::any_of(contributors.begin(), contributors.end(),
                              // Check the entry against the requested group and player.
                              // Callback time O(1), space O(1).
                              [&](const auto& hit) { return squads->group.count(hit.player) != 0; });
    if (!hasSquad) {
        std::vector<Bounty::Share> sorted;
        if (!std::is_sorted(contributors.begin(), contributors.end(), moreDamage)) {
            sorted = contributors;
            std::stable_sort(sorted.begin(), sorted.end(), moreDamage);
        }
        for (const auto& share : sorted.empty() ? contributors : sorted) {
            if (out.size() >= limit || share.damage < minScore) break;
            if (!paid(share.player)) out.push_back(share.player);
        }
        return;
    }

    Damage damage;
    std::vector<SquadBody> members;
    std::unordered_set<net::ConnectionId> owners;
    for (const auto& contender : rankSquads(contributors, *squads, damage)) {
        if (out.size() >= limit || contender.score < minScore) break;
        if (!contender.squad) {
            if (!paid(contender.player)) out.push_back(contender.player);
            continue;
        }
        rankMembers(*contender.squad, damage, members);
        for (const auto& member : members) {
            if (out.size() >= limit) break;
            if (paid(member.body)) continue;
            if (member.owner && !owners.insert(member.owner).second) continue;
            out.push_back(member.body);
        }
    }
}

} // namespace flix
