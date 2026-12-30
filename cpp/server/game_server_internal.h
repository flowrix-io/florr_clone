#pragma once
// Helpers the GameServer's own source files share, and nothing else does.
//
// GameServer is one class split over many files (game_server.cpp lists them).
// What two or more of those files need that is not a member lives here, once,
// rather than as a private copy in each: two copies of how a petal is filed in
// the bag are two places for that to stop being true.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "server/db.h"
#include "server/game_server.h"
#include "server/session.h"
#include "shared/ecs/world.h"
#include "shared/game/config.h"
#include "shared/game/mob_drops.h"
#include "shared/game/rarity.h"

namespace flix {

/// One counter per simulation. The gateway stores remote counters by the
/// server's stable journal key, never by the slot assigned on connection.
inline constexpr char kDungeonKeyProgressTable[] = "dungeonKeyProgress";

inline int dungeonKeyProgress(const Json& table, const std::string& key = "local") {
    const double kills = table[key].asDouble();
    return kills >= 0 && kills < kApexKillsPerDungeonKey && kills == static_cast<int>(kills)
               ? static_cast<int>(kills)
               : 0;
}

/// How long `userId` has left to wait in `readyAt` as of `now`, 0 when it
/// need not. A lapsed wait is forgotten on the way. The per-account cooldowns
/// kept in server memory: the oracle's, the trader's, the checkpoints'.
/// Calculate the remaining wait.
/// Time O(bytes), space O(1) (expected).
inline double waitLeft(std::unordered_map<std::string, double>& readyAt, const std::string& userId,
                       double now) {
    const auto found = readyAt.find(userId);
    if (found == readyAt.end()) return 0.0;
    const double wait = found->second - now;
    if (wait > 0.0) return wait;
    readyAt.erase(found);
    return 0.0;
}

// --- the bag (inventory.cpp) ------------------------------------------------

/// The key a stack of `petalIndex` is filed under in the bag ("petal_rose").
/// Get the inventory key.
/// Time O(bytes), space O(bytes).
std::string inventoryKey(std::uint16_t petalIndex);
/// The bag key for a petal id: `petal_<id>`, or a petal design's own
/// `custom_petal:<skin id>` as it is (kCustomPetalPrefix).
/// Get the inventory key for petal ID.
/// Time O(bytes), space O(bytes).
std::string inventoryKeyForPetalId(const std::string& petalId);

/// Takes `count` from the bag, or nothing at all when short.
/// Take from inventory.
/// Time O(log fields + fields * bytes), space O(bytes).
bool takeFromInventory(PlayerRecord& record, std::uint16_t petalIndex, Rarity rarity, int count);

/// Adds `count` to the bag; nothing for no petal or a count of none.
/// Give to inventory.
/// Time O(log fields + fields * bytes), space O(bytes).
void giveToInventory(PlayerRecord& record, std::uint16_t petalIndex, Rarity rarity, int count);

/// Whether the account holds `petalIndex` at universal anywhere: in the bag
/// or worn in a loadout slot. One of each petal may exist at universal, and
/// both are where it can be. (crafting.cpp)
/// Check the holds universal.
/// Time O(slots * bytes + log fields), space O(bytes).
bool holdsUniversal(const PlayerRecord& record, std::uint16_t petalIndex);
/// Takes every universal of `petalIndex` out of `record`, bag and loadout;
/// returns how many went.
/// Strip the universal.
/// Time O(n^2), space O(bytes).
std::int64_t stripUniversal(PlayerRecord& record, std::uint16_t petalIndex);

/// A worn or saved slot holding `petalType` at `rarity`, and nothing else.
/// Get the petal item.
/// Time O(bytes), space O(bytes).
StoredItem petalItem(const std::string& petalType, Rarity rarity);

/// One loadout slot as a body in `realm` actually wears it.
/// Get the worn slot.
/// Time O(bytes), space O(bytes).
WornSlot wornSlot(const PlayerRecord& record, std::size_t slot, Realm realm);

/// Common basics on the bar and nothing else worn: the kit a new account
/// (kNewAccountStarterPetals) and an arena run (kArenaStarterPetals) start
/// from. Returns the basic petal's index, or kInvalidIndex when the content
/// has none (and then the bar is left empty).
/// The mob the Custom mode's titan is (GameServer::init places it).
inline constexpr const char* kCustomTitanMobId = "titan";

/// How many common Basics a brand-new account wears: the whole active bar.
inline constexpr int kNewAccountStarterPetals = 10;
/// How many the arena hands a run: the reference's enterPvpArena kit.
inline constexpr int kArenaStarterPetals = 5;
/// Puts `petals` common Basics on the first active slots and clears the rest.
/// Wear the starter kit.
/// Time O(slots * bytes), space O(slots + bytes).
std::uint16_t wearStarterKit(PlayerRecord& record, int petals);

/// What a brand-new account starts with.
/// Grant the starter kit.
/// Time O(n^2), space O(bytes + slots).
void grantStarterKit(PlayerRecord& record);

/// Every stack in a bag (PlayerRecord::inventory: rarity -> key -> count) as
/// `visit(rarity, key, count)`, in the order the file has them, keys this
/// build does not know included. `only` skips every tier that is not it
/// without walking it.
/// Visit each bag stack.
/// Time O(n^2 log n + T), space O(S) (including parseRarity()).
template <typename Visit>
void forEachBagStack(const Json& bag, Visit&& visit, std::optional<Rarity> only = std::nullopt) {
    for (const std::string& rarityName : bag.keys()) {
        const Rarity rarity = parseRarity(rarityName);
        if (only && rarity != *only) continue;
        const Json& byType = bag[rarityName];
        for (const std::string& key : byType.keys()) {
            visit(rarity, key, PlayerRecord::stackCount(byType[key]));
        }
    }
}

// --- the body (players.cpp) -------------------------------------------------

/// The viewport a flower may claim: what its client reported, clamped to what
/// that flower can honestly be drawing.
/// Get the claimable viewport.
/// Time O(items * bytes), space O(bytes).
Vec2 claimableViewport(World& world, Entity body, const ContentRegistry& content, double width,
                       double height);

// --- chat (chat.cpp) --------------------------------------------------------

/// A Chat message: `speakerNetId` is the flower the line floats over, 0 for
/// none (the server's own lines, or a speaker with no body).
/// Get the chat message.
/// Time O(bytes), space O(bytes).
ByteWriter chatMessage(net::ChatChannel channel, const std::string& author, const std::string& text,
                       std::uint32_t speakerNetId, std::uint64_t messageId = 0);

// --- markup -----------------------------------------------------------------

/// `<b style="color: #rrggbb;">` in the tier's own colour, the one every other
/// surface draws it in: how each chat line about a boss, a craft or a find
/// opens.
/// Get the rarity bold tag.
/// Time O(bytes), space O(bytes).
inline std::string rarityBoldTag(Rarity rarity) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "<b style=\"color: #%06x;\">",
                  static_cast<unsigned>(rarityColor(rarity)));
    return buffer;
}

} // namespace flix
