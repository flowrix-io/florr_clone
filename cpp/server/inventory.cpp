// An account's petals as the database keeps them: the bag, the worn ring and
// the kit a new account starts with. Declared in game_server_internal.h for the
// server files that move petals in and out of a record.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <optional>

#include "server/game_server_internal.h"
#include "shared/game/config.h"

namespace flix {

// The database stores petals by NAME, because that is the shape real accounts
// are already saved in; the wire uses a dense index, because a name in every
// snapshot would cost more than the whole rest of the message. These two
// functions are the only place the two spellings meet.
//
// Inventory keys additionally carry a "petal_" prefix that loadout entries do
// not. That is the old schema's one real wart, and it is load-bearing: change
// either side and every stored loadout is orphaned.
//
// A skin-studio petal design is the exception, in a namespace of its own: its
// id, `custom_petal:<skin id>`, is its whole key, with no `petal_` in front
// (kCustomPetalPrefix). Only a Custom-mode record ever holds one.

// Get the inventory key for petal ID.
// Time O(bytes), space O(bytes).
std::string inventoryKeyForPetalId(const std::string& petalId) {
    return isCustomPetalId(petalId) ? petalId : "petal_" + petalId;
}

// Get the inventory key.
// Time O(bytes), space O(bytes).
std::string inventoryKey(std::uint16_t petalIndex) {
    return inventoryKeyForPetalId(content().petal(petalIndex).id);
}

// Declared in game_server.h rather than game_server_internal.h, because the
// dashboard's view of a bag (server/admin_dashboard.cpp) reads these keys too.
// Derive the petal index from the inventory key.
// Time O(bytes), space O(bytes).
std::uint16_t petalIndexFromInventoryKey(const std::string& key) {
    if (key.rfind("petal_", 0) == 0) {
        const std::string id = key.substr(6);
        // `petal_custom_petal:...` is no key: the two namespaces never mix.
        return isCustomId(id) ? kInvalidIndex : content().petalIndex(id);
    }
    return content().petalIndex(key);
}

/// Takes `count` from the inventory, or nothing at all when short. Never
/// partially succeeds: a craft that consumed three of the five it needed and
/// then failed would quietly destroy them.
/// Take from inventory.
/// Time O(log fields + fields * bytes), space O(bytes).
bool takeFromInventory(PlayerRecord& record, std::uint16_t petalIndex, Rarity rarity, int count) {
    if (petalIndex == kNoPetal || count <= 0) return false;
    const std::string key = inventoryKey(petalIndex);
    if (record.itemCount(rarity, key) < count) return false;
    record.addItem(rarity, key, -count);
    return true;
}

// Give to inventory.
// Time O(log fields + fields * bytes), space O(bytes).
void giveToInventory(PlayerRecord& record, std::uint16_t petalIndex, Rarity rarity, int count) {
    if (petalIndex == kNoPetal || count <= 0) return;
    record.addItem(rarity, inventoryKey(petalIndex), count);
}

/// A slot holding `petalType` at `rarity`: what a preset remembers, and what
/// equipping puts on the bar. None of the per-instance state a worn slot can
/// carry.
/// Get the petal item.
/// Time O(bytes), space O(bytes).
StoredItem petalItem(const std::string& petalType, Rarity rarity) {
    StoredItem item;
    item.type = "petal";
    item.petalType = petalType;
    item.rarity = rarity;
    return item;
}

/// One loadout slot as a body in `realm` actually wears it.
///
/// The maze plays the account's ring one rarity DOWN, and an orbiting slot
/// still above mythic after that shift is benched -- left empty on the body
/// and untouched on the account, which is the reference's applyMazeLoadout.
/// The storage row behind the ring shifts too but is never capped: it orbits
/// nothing, so nothing can be over-tier in it.
///
/// Both the body and the profile the client draws its loadout bar from go
/// through here, or the bar would advertise a rarity the flower is not
/// actually swinging.
/// Get the worn slot.
/// Time O(bytes), space O(bytes).
WornSlot wornSlot(const PlayerRecord& record, std::size_t slot, Realm realm) {
    WornSlot worn;
    if (slot >= record.loadout.size() || !record.loadout[slot].has_value()) return worn;

    const StoredItem& item = *record.loadout[slot];
    worn.petalIndex = content().petalIndex(item.petalType);
    // A stored petal this build no longer has leaves the slot empty rather
    // than resolving to whatever index 0 happens to be.
    if (!content().petalAllowedIn(worn.petalIndex, realm)) return {};
    worn.rarity = item.rarity;

    if (realm == Realm::Maze && worn.petalIndex != kNoPetal) {
        worn.rarity = clampRarity(std::max(0, rarityIndex(worn.rarity) - 1));
        if (slot < kLoadoutActiveSlots && rarityIndex(worn.rarity) > rarityIndex(Rarity::Mythic)) {
            worn.petalIndex = kNoPetal;
            worn.rarity = Rarity::Common;
        }
    }
    return worn;
}

// Wear the starter kit.
// Time O(slots * bytes), space O(slots + bytes).
std::uint16_t wearStarterKit(PlayerRecord& record, int petals) {
    record.loadout.assign(kLoadoutSlots, std::nullopt);
    const std::uint16_t basic = content().petalIndex("basic");
    if (basic == kInvalidIndex) return basic;
    for (int i = 0; i < petals && i < kLoadoutActiveSlots; ++i) {
        record.loadout[i] = petalItem(content().petal(basic).id, Rarity::Common);
    }
    return basic;
}

/// What a brand-new account starts with.
///
/// An empty loadout is a flower that cannot fight anything, which makes the
/// first minute of the game a walk through a field of mobs that can only hurt
/// it. A whole bar of Basic petals -- every active slot full -- so a new
/// flower starts with a complete ring rather than half of one, and the five
/// spares beside them are exactly one craft batch -- a brand-new account can
/// walk to the crafting panel and roll its first Unusual.
/// Grant the starter kit.
/// Time O(n^2), space O(bytes + slots).
void grantStarterKit(PlayerRecord& record) {
    // A content set with no basic petal leaves a new account as it was made.
    if (content().petalIndex("basic") == kInvalidIndex) return;
    constexpr int kStartingSpares = 5;
    giveToInventory(record, wearStarterKit(record, kNewAccountStarterPetals), Rarity::Common,
                    kStartingSpares);
}

} // namespace flix
