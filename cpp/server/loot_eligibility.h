#pragma once
// XP, loot, the gallery and the damage board share the same payout rules.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>
#include <unordered_set>

#include "server/squads.h"
#include "shared/ecs/entity.h"
#include "shared/core/types.h"
#include "shared/ecs/components/bounty.h"
#include "shared/ecs/components/combat.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/world.h"
#include "shared/net/protocol.h"

namespace flix {

// Higher tiers leave room for more players.
// Get the loot slots for rarity.
// Time O(1), space O(1).
inline int lootSlotsForRarity(Rarity rarity) {
    if (rarity == Rarity::Ultra) return 15;
    if (rarity == Rarity::Super) return 20;
    if (rarity == Rarity::Eternal) return 25;
    if (rarity == Rarity::Apex) return 35;
    return 4;
}

// Multiply by the exact percentage before dividing by 100. A hit right on
// the threshold must qualify even when the fraction rounds up in binary.
inline constexpr double kLootDamageFloorPercent = 5.0;
inline constexpr double kApexLootDamageFloorPercent = 0.75;
// Get the loot damage floor percent.
// Time O(1), space O(1).
inline double lootDamageFloorPercent(Rarity rarity) {
    return rarity == Rarity::Apex ? kApexLootDamageFloorPercent : kLootDamageFloorPercent;
}
// Get the loot damage floor.
// Time O(1), space O(1).
inline double lootDamageFloor(double mobMaxHealth, Rarity rarity) {
    return mobMaxHealth > 0.0 ? mobMaxHealth * lootDamageFloorPercent(rarity) / 100.0 : 0.0;
}

// A split flower counts once. Each bot has owner zero and counts separately.
// Get the contender size.
// Time O(members), space O(members) (expected).
template <class Counts>
int contenderSize(const std::vector<SquadBody>& group, Counts counts) {
    // A squad has four players and each can have two bodies. Keep those
    // few IDs on the stack, even on bosses that attract many squads.
    std::array<net::ConnectionId, 2 * kMaxSquadSize> owners;
    auto end = owners.begin();
    std::unordered_set<net::ConnectionId> overflow;
    int people = 0;
    for (const auto& member : group) {
        if (!counts(member)) continue;
        if (member.owner) {
            if (std::find(owners.begin(), end, member.owner) != end) continue;
            if (end != owners.end())
                *end++ = member.owner;
            else if (!overflow.insert(member.owner).second)
                continue;
        }
        ++people;
    }
    return people;
}

// Get the contender size.
// Time O(members), space O(members).
inline int contenderSize(const std::vector<SquadBody>& group) {
    // Include every member in the count.
    // Callback time O(1), space O(1).
    return contenderSize(group, [](const SquadBody&) { return true; });
}

enum class Credit { ActivePlayers, IncludeDeparted };

// Rank damage contributors.
// Time O(contributors log contributors), space O(contributors) (linear when already sorted).
void rankContributors(const World& world, const Bounty* bounty, Credit credit,
                      std::vector<Bounty::Share>& ranked);

// A squad competes on average damage. Once it qualifies, each player it
// pays uses one slot. Ties go to whoever hit first.
// Choose who receives the drops.
// Time O(contributors log contributors + members log members + groups), space O(contributors + members + groups).
// Expected.
void selectLootRecipients(const std::vector<Bounty::Share>& contributors, int slots,
                          const SquadEntityIndex* squads, std::vector<Entity>& out,
                          double minScore = 0.0);

/// Damage follows a player across respawns, but Custom has a separate record.
/// Check after squad expansion so passengers obey the same rule and a spent
/// slot stays spent. A player between lives has no active Custom run.
/// Select the mob reward recipients.
/// Time O(entities + items + T), space O(S) (including selectLootRecipients()).
inline void selectMobRewardRecipients(const World& world, Entity mob, Rarity rarity,
                                      const std::vector<Bounty::Share>& ranked,
                                      const SquadEntityIndex* squads, std::vector<Entity>& out) {
    const Health* health = world.tryGet<Health>(mob);
    selectLootRecipients(ranked, lootSlotsForRarity(rarity), squads, out,
                         lootDamageFloor(health != nullptr ? health->max : 0.0, rarity));
    // Check the in custom.
    // Callback time O(1), space O(1).
    const auto inCustom = [&](Entity entity) {
        const Transform* at = world.tryGet<Transform>(entity);
        return at != nullptr && at->realm == kCustomRealm;
    };
    const bool custom = inCustom(mob);
    out.erase(std::remove_if(out.begin(), out.end(),
                             // Choose which entries to remove.
                             // Callback time O(1), space O(1).
                             [&](Entity player) { return inCustom(player) != custom; }),
              out.end());
}

} // namespace flix
