#pragma once
// The star shop: what a petal costs, and what may be sold at all.
//
// The price itself is DATA -- `price` on the petal's entry in petals.json, the
// cost of one at the common tier -- and what lives here is the economy around
// it: the rarity ladder, the discount, what is not for sale at any price. It
// used to be a hand-kept table in this file that named thirty of the eighty-
// four petals and left the rest on a default, which meant a new petal was
// priced by forgetting to price it. The shop panel and the purchase handler
// both read the same field, so the client shows a price and the server
// recomputes it and ignores whatever the client claimed.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "shared/game/config.h"
#include "shared/game/rarity.h"

namespace flix {

/// Each tier is 3.5x the last, so the ladder outruns star income far faster
/// than crafting does -- buying your way to legendary is meant to be absurd.
/// Get the shop price.
/// Time O(1), space O(1).
inline double shopPrice(std::uint16_t petalIndex, Rarity rarity) {
    return std::floor(content().petal(petalIndex).price * std::pow(3.5, rarityIndex(rarity)));
}

/// By id. An id no petal answers to has no price at all and quotes zero --
/// there is no longer a default for it to fall through to, because the load
/// that would have needed one is refused (ContentRegistry::loadFiles).
/// Get the shop price.
/// Time O(bytes), space O(bytes).
inline double shopPrice(const std::string& petalId, Rarity rarity) {
    const std::uint16_t index = content().petalIndex(petalId);
    return index == kInvalidIndex ? 0.0 : shopPrice(index, rarity);
}

/// What may be bought off the ladder, by naming a petal and a tier rather than
/// clicking a card: up to super. Eternal and apex are the reward for crafting
/// and for killing things, and a standing star price would make both
/// pointless. The store's two eternal cards an hour (kShopOfferTiers) are the
/// one way stars buy an eternal. Universal is only ever given.
/// Check the shop sells rarity.
/// Time O(1), space O(1).
inline bool shopSellsRarity(Rarity rarity) {
    return rarityIndex(rarity) < rarityIndex(Rarity::Eternal);
}

/// Whether a petal may be sold at all, by stars or kill coins. Admin-only
/// petals never appear in the shop, whatever their price says -- and neither
/// does the egg of a mob its config forbids eggs for. Both filters
/// are the browser's (src/shop.ts:466-469): dropping either one lands the
/// catalogue on the wrong number of cards.
/// Check the petal sellable.
/// Time O(bytes), space O(bytes).
inline bool petalSellable(std::uint16_t petalIndex) {
    if (petalIndex >= content().filePetalCount()) return false;
    const PetalConfig& petal = content().petal(petalIndex);
    if (petal.isAdminPetal) return false;
    // Handed out by a rule of their own: the sacrifice, the crown.
    if (petalHasOwnSource(petal)) return false;
    constexpr char kEggSuffix[] = "_egg";
    constexpr std::size_t kEggSuffixLen = sizeof(kEggSuffix) - 1;
    if (petal.id.size() > kEggSuffixLen &&
        petal.id.compare(petal.id.size() - kEggSuffixLen, kEggSuffixLen, kEggSuffix) == 0) {
        const std::uint16_t mob =
            content().mobIndex(petal.id.substr(0, petal.id.size() - kEggSuffixLen));
        if (mob != kInvalidIndex && content().mob(mob).noEggDrop) return false;
    }
    return true;
}

/// The store's catalogue: petalSellable, less one that only comes from a
/// tier the shop does not sell, which has no card.
/// Check the shop sells petal.
/// Time O(bytes), space O(bytes).
inline bool shopSellsPetal(std::uint16_t petalIndex) {
    return petalSellable(petalIndex) && shopSellsRarity(content().petal(petalIndex).minRarity);
}

// ---------------------------------------------------------------------------
// The rotating store
// ---------------------------------------------------------------------------
//
// The shop does not sell the catalogue. It sells ten cards that change on the
// hour, some of them discounted, and both sides DERIVE those ten from the
// clock rather than one sending the other a list: the client draws a price the
// server will honour because the two ran the same generator over the same
// content, and a purchase carries only which card was clicked.

/// How long one set of offers stands. The panel counts down to the next
/// rotation against this and the server prices a purchase by the rotation the
/// clock is in, so the number is shared rather than spelled out twice.
inline constexpr std::int64_t kShopRotationSeconds = 3600;

/// Two rows of five. The panel's grid is built to this.
inline constexpr int kShopOfferCount = 10;
inline constexpr int kShopOfferColumns = 5;

/// The tier of each card, in the order the grid lays them out: two mythic,
/// two ultra, four super, two eternal. Fixed rather than rolled -- a rotation
/// changes which petals are offered and which cards are discounted, never how
/// many of each tier there are. Cheap to dear, so the top row is the cheap
/// one and the grid reads at a glance instead of as ten prices in no order.
inline constexpr std::array<Rarity, kShopOfferCount> kShopOfferTiers = {
    Rarity::Mythic, Rarity::Mythic, Rarity::Ultra, Rarity::Ultra,   Rarity::Super,
    Rarity::Super,  Rarity::Super,  Rarity::Super, Rarity::Eternal, Rarity::Eternal,
};

/// Seconds since the epoch: the one clock the offers hang off.
/// Get the shop clock now.
/// Time O(1), space O(1).
inline std::int64_t shopClockNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

/// Which rotation a moment falls in. Floor division, not the language's
/// truncation: a clock set before 1970 would otherwise give the two hours
/// either side of the epoch the same rotation.
/// Get the shop rotation.
/// Time O(1), space O(1).
inline std::int64_t shopRotation(std::int64_t unixSeconds) {
    const std::int64_t quotient = unixSeconds / kShopRotationSeconds;
    return (unixSeconds < 0 && quotient * kShopRotationSeconds != unixSeconds) ? quotient - 1
                                                                               : quotient;
}

/// When that rotation ends, in the same seconds-since-epoch.
/// Get the shop rotation end.
/// Time O(1), space O(1).
inline std::int64_t shopRotationEnd(std::int64_t rotation) {
    return (rotation + 1) * kShopRotationSeconds;
}

// ---------------------------------------------------------------------------
// The assemblers' hourly recipe
// ---------------------------------------------------------------------------
//
// Every assembler offers one ordinary recipe (beside the shared extras) and a
// new one each hour, drawn on its own: each station -- its map and its tier
// -- seeds the draw with the hour, so the twenty stations of the two computer
// maps change independently. Hung off the shop's clock and derived on both
// sides, as the store is, so the server never has to tell a client which.

/// An assembler offering no ordinary recipe at all.
inline constexpr std::uint8_t kNoAssemblerRecipe = 0xFF;

/// How long either side of the hour the server still honours the other
/// hour's recipe: a click that left a client just before the turn, or a
/// client clock a little off the server's.
inline constexpr std::int64_t kAssemblerRotationGraceSeconds = 60;

/// The ordinary recipe the assembler at `mapId`, `tier` offers in `rotation`
/// (shopRotation): one of the recipes that are not shared extras and that it
/// may make there at all (AssemblyRecipe::availableAt), uniformly.
/// Get the assembler recipe.
/// Time O(recipes + bytes + T), space O(recipes) (including availableAt()).
inline std::uint8_t assemblerRecipe(const std::vector<AssemblyRecipe>& recipes, std::int64_t rotation,
                                    const std::string& mapId, Rarity tier) {
    std::vector<std::uint8_t> pool;
    for (std::size_t i = 0; i < recipes.size() && i < kNoAssemblerRecipe; ++i) {
        if (!recipes[i].availableAtEveryStation && recipes[i].availableAt(tier, mapId)) {
            pool.push_back(static_cast<std::uint8_t>(i));
        }
    }
    if (pool.empty()) return kNoAssemblerRecipe;
    std::uint64_t station = 1469598103934665603ull; // FNV-1a over the map id
    for (const unsigned char c : mapId)
        station = (station ^ c) * 1099511628211ull;
    station ^= static_cast<std::uint64_t>(rarityIndex(tier) + 1) * 0xBF58476D1CE4E5B9ull;
    Rng rng(static_cast<std::uint64_t>(rotation) * 0x9E3779B97F4A7C15ull ^ station);
    return pool[rng.below(static_cast<std::uint32_t>(pool.size()))];
}

/// Whether that assembler offers ordinary recipe `index` at `unixSeconds`:
/// the hour's, or the neighbouring hour's within the grace of the turn.
/// Look up the assembler offers for this rotation.
/// Time O(T), space O(S).
inline bool assemblerOffersAt(const std::vector<AssemblyRecipe>& recipes, std::size_t index,
                              std::int64_t unixSeconds, const std::string& mapId, Rarity tier) {
    const std::int64_t rotation = shopRotation(unixSeconds);
    // Check the offers in the shop.
    // Callback time O(T), space O(S) (including assemblerRecipe()).
    const auto offers = [&](std::int64_t r) {
        return assemblerRecipe(recipes, r, mapId, tier) == index;
    };
    if (offers(rotation)) return true;
    const std::int64_t intoHour = unixSeconds - rotation * kShopRotationSeconds;
    if (intoHour < kAssemblerRotationGraceSeconds && offers(rotation - 1)) return true;
    if (kShopRotationSeconds - intoHour <= kAssemblerRotationGraceSeconds && offers(rotation + 1)) {
        return true;
    }
    return false;
}

/// One card in the store.
struct ShopOffer {
    std::uint16_t petalIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
    /// What it costs, discount already taken off. This IS the price: nothing
    /// that spends stars re-derives it from the two fields above.
    double price = 0;
    /// 0, or the 10/20/30 the discounted cards wear on their ribbon.
    int discountPercent = 0;
};

/// The ten cards a rotation offers, one per kShopOfferTiers entry.
///
/// Pure, and deterministic to the star: the same rotation index produces the
/// same cards on every machine that loaded the same petals.json. That is what
/// lets the client price a card the server will agree to.
/// Get the shop offers.
/// Time O(items * bytes), space O(items + bytes) (amortized).
inline std::vector<ShopOffer> shopOffers(std::int64_t rotation) {
    std::vector<ShopOffer> offers;

    std::vector<std::uint16_t> pool;
    for (const std::uint16_t index : content().petalDisplayOrder()) {
        if (shopSellsPetal(index)) pool.push_back(index);
    }
    if (pool.empty()) return offers;

    Rng rng(static_cast<std::uint64_t>(rotation));
    std::size_t taken = 0;
    std::vector<std::size_t> candidates;

    for (const Rarity rarity : kShopOfferTiers) {
        // Partial Fisher-Yates over the petals not yet offered that come at
        // this card's tier, so no petal is offered twice in one rotation and
        // none below its minRarity. A tier nothing is left for has no card.
        candidates.clear();
        for (std::size_t i = taken; i < pool.size(); ++i) {
            if (petalComesAt(content().petal(pool[i]), rarity)) candidates.push_back(i);
        }
        if (candidates.empty()) continue;
        const auto pick = candidates[rng.below(static_cast<std::uint32_t>(candidates.size()))];
        std::swap(pool[taken], pool[pick]);

        ShopOffer offer;
        offer.petalIndex = pool[taken++];
        offer.rarity = rarity;
        offer.discountPercent = rng.chance(0.2) ? 10 * (1 + static_cast<int>(rng.below(3))) : 0;
        offer.price = std::floor(shopPrice(offer.petalIndex, offer.rarity) *
                                 static_cast<double>(100 - offer.discountPercent) / 100.0);
        offers.push_back(offer);
    }
    return offers;
}

/// How long a lock holds the store, in rotations: a day. Long enough to come
/// back for a card after a session away, and short enough that one good hour
/// cannot be kept on sale for good -- a card can be bought any number of
/// times, so a lock with no end would be a standing price on an eternal.
inline constexpr std::int64_t kShopLockRotations = 24;

// ---------------------------------------------------------------------------
// Locking on a petal
// ---------------------------------------------------------------------------

/// The most petals one account may ask its store to lock on.
inline constexpr std::size_t kMaxShopWatches = 20;

/// A watch that any tier of its petal answers.
inline constexpr int kShopWatchAnyTier = -1;

/// A petal the account wants its store locked on, the hour it is offered.
struct ShopWatch {
    std::uint16_t petalIndex = kNoPetal;
    /// rarityIndex of the one tier wanted, or kShopWatchAnyTier.
    int tier = kShopWatchAnyTier;
    /// The first rotation not looked at for it yet.
    std::int64_t since = 0;

    // Check for a matching shop watch.
    // Time O(1), space O(1).
    bool matches(const ShopOffer& offer) const {
        return offer.petalIndex == petalIndex &&
               (tier == kShopWatchAnyTier || tier == rarityIndex(offer.rarity));
    }
};

/// Whether the store can ever show this petal at this tier, kShopWatchAnyTier
/// meaning at any of them: what may be watched for at all.
/// Check the shop may offer.
/// Time O(bytes), space O(bytes).
inline bool shopMayOffer(std::uint16_t petalIndex, int tier) {
    if (!shopSellsPetal(petalIndex)) return false;
    for (const Rarity offered : kShopOfferTiers) {
        if (tier != kShopWatchAnyTier && tier != rarityIndex(offered)) continue;
        if (petalComesAt(content().petal(petalIndex), offered)) return true;
    }
    return false;
}

/// The rotation these watches lock the store on at `current`, or -1: the
/// earliest one a watch has not looked at that offers what it wants. Only the
/// rotations a lock would still be holding are looked at, so the answer is
/// the same whether or not anybody was signed in when the petal appeared.
/// Get the watched shop rotation.
/// Time O(rotations * offers * watches + T), space O(offers + S) (including offer comparisons).
inline std::int64_t watchedShopRotation(const std::vector<ShopWatch>& watches, std::int64_t current) {
    std::int64_t first = current + 1;
    for (const ShopWatch& watch : watches)
        first = std::min(first, watch.since);
    first = std::max(first, current - kShopLockRotations + 1);
    for (std::int64_t rotation = first; rotation <= current; ++rotation) {
        for (const ShopOffer& offer : shopOffers(rotation)) {
            for (const ShopWatch& watch : watches) {
                if (watch.since <= rotation && watch.matches(offer)) return rotation;
            }
        }
    }
    return -1;
}

// ---------------------------------------------------------------------------
// Star challenges
// ---------------------------------------------------------------------------

/// Stars awarded for killing a mob of this tier. Mythic is the floor: below it
/// a kill is worth XP and loot only, which is what makes a star mean something.
/// Get the stars for kill.
/// Time O(1), space O(1).
inline int starsForKill(Rarity mobRarity) {
    switch (mobRarity) {
        case Rarity::Mythic:
            return 1;
        case Rarity::Ultra:
            return 5;
        case Rarity::Super:
            return 25;
        case Rarity::Eternal:
            return 500;
        case Rarity::Apex:
            return 3000;
        default:
            return 0;
    }
}

// ---------------------------------------------------------------------------
// Kill coins
// ---------------------------------------------------------------------------
//
// The shop's second currency. Stars buy what the store happens to show; kill
// coins buy a ROLL -- one random petal, at a tier drawn from kKillCoinRollOdds
// -- and they come only from the top of the ladder: eternal and above. Kept
// on the account's record alone (PlayerRecord::killCoins), never on the body,
// so nothing has to level them between a flower and its row each tick.

/// Kill coins for one kill of a mob of this tier, paid to each player with
/// loot rights on it, as starsForKill is. Universal is the event boss.
/// Kill the coins for kill.
/// Time O(1), space O(1).
inline int killCoinsForKill(Rarity mobRarity) {
    switch (mobRarity) {
        case Rarity::Eternal:
            return 1;
        case Rarity::Apex:
            return 4;
        case Rarity::Universal:
            return 10;
        default:
            return 0;
    }
}

/// What one roll costs.
inline constexpr int kKillCoinRollCost = 5;

/// The chance of each ladder tier on a roll, in percent, common to apex. Each
/// is rarer than the one below it; they sum to 100. The panel prints these.
inline constexpr std::array<double, kLadderRarityCount> kKillCoinRollOdds = {
    28.0, 22.0, 17.0, 12.0, 8.0, // common .. legendary
    6.0,  4.0,  2.0,  0.8,  0.2, // mythic .. apex
};

struct KillCoinRoll {
    std::uint16_t petalIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
};

/// One roll: a tier by kKillCoinRollOdds, then a petal that comes at that
/// tier, uniformly. A tier no petal comes at falls to the next one down.
/// kNoPetal only when no petal may be rolled at all.
/// Roll for the kill coin petal.
/// Time O(items * bytes), space O(items + bytes) (amortized).
inline KillCoinRoll rollKillCoinPetal(Rng& rng) {
    double total = 0.0;
    for (const double odds : kKillCoinRollOdds)
        total += odds;
    double pick = rng.unit() * total;
    int tier = 0;
    for (; tier < kLadderRarityCount - 1; ++tier) {
        pick -= kKillCoinRollOdds[static_cast<std::size_t>(tier)];
        if (pick < 0.0) break;
    }
    std::vector<std::uint16_t> pool;
    for (; tier >= 0; --tier) {
        const Rarity rarity = static_cast<Rarity>(tier);
        pool.clear();
        for (const std::uint16_t index : content().petalDisplayOrder()) {
            if (petalSellable(index) && petalComesAt(content().petal(index), rarity)) {
                pool.push_back(index);
            }
        }
        if (pool.empty()) continue;
        return {pool[rng.below(static_cast<std::uint32_t>(pool.size()))], rarity};
    }
    return {};
}

} // namespace flix
