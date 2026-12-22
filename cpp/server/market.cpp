// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"
#include "server/text.h"
#include "server/collection_ranks.h"
#include "server/systems/npcs.h"
#include "shared/game/economy.h"
#include "shared/game/skin_format.h"
#include <algorithm>
#include <cmath>
namespace flix {
namespace {
// Check for an integer value.
// Time O(1), space O(1).
bool integer(const Json& j, int lo, int hi, int& out) {
    const double v = j.asDouble(-1);
    if (!std::isfinite(v) || v < lo || v > hi || std::floor(v) != v) return false;
    out = int(v);
    return true;
}
/// The bag key a row's petal goes back under. A row saved before a petal was
/// renamed holds the old id (magic_eye), which petalIndex() still resolves:
/// returned under it, it would sit in the bag as a second stack of the petal.
/// Get the market key.
/// Time O(bytes), space O(bytes).
std::string marketKey(const std::string& item) {
    const std::uint16_t index = content().petalIndex(item);
    return "petal_" + (index == kInvalidIndex ? item : content().petal(index).id);
}
}
// Synchronize the commerce account.
// Time O(sessions * bytes + T), space O(S) (including find() and sendProfile()).
void GameServer::syncCommerceAccount(const std::string& id) {
    const auto& record = database_.progress(id);
    for (auto& [cid, s] : sessions_)
        if (s.userId == id && !s.arena && !s.eventKit) {
            for (Entity e : {s.entity, s.splitOther})
                if (auto* live = world_.tryGet<PlayerProgress>(e)) live->stars = record.stars;
            if (auto* peer = listener_.find(cid)) sendProfile(s, *peer);
        }
}
// Expire the market listings.
// Time O(n^2 + T), space O(n + S) (expected).
void GameServer::expireMarketListings() {
    const double now = double(database_.nowMillis());
    const auto keys = database_.storedTable("petalMarket").keys();
    std::unordered_set<std::string> changed;
    for (const auto& id : keys) {
        const Json row = database_.storedTable("petalMarket")[id];
        if (!row.isObject() || row["orders"].asBool()) continue;
        double expires = row["expiresAt"].asDouble();
        if (!std::isfinite(expires) || expires <= 0) {
            double created = row["createdAt"].asDouble();
            if (!std::isfinite(created) || created <= 0) {
                created = now;
                // Older listings encode their server timestamp in the ID.
                const auto split = id.find('_');
                if (split != std::string::npos && split > 0 && split <= 16 &&
                    id.substr(0, split).find_first_not_of("0123456789") == std::string::npos) {
                    try {
                        const double stamp = std::stod(id.substr(0, split));
                        if (stamp > 0 && stamp <= now) created = stamp;
                    } catch (...) {
                    }
                }
            }
            expires = created + kMarketListingLifetimeMillis;
            auto& saved = database_.rawTable("petalMarket")[id];
            saved["createdAt"] = created;
            saved["expiresAt"] = expires;
            database_.markDirty();
        }
        if (now < expires) continue;
        int rarity = 0, remaining = 0;
        const auto owner = row["owner"].asString(), item = row["item"].asString();
        if (!integer(row["rarity"], 0, kLadderRarityCount - 1, rarity) ||
            !integer(row["quantity"], 1, 1000000, remaining) || item.empty() || item.size() > 64 ||
            !database_.findUserById(owner))
            continue;
        auto& record = database_.progress(owner);
        const auto key = marketKey(item);
        // Full bags retain the escrow for retry; expired stock stays unbuyable.
        if (record.itemCount(Rarity(rarity), key) > kMaxStackCount - remaining) continue;
        record.addItem(Rarity(rarity), key, remaining);
        database_.rawTable("petalMarket").erase(id);
        database_.markDirty();
        changed.insert(owner);
    }
    for (const auto& owner : changed)
        syncCommerceAccount(owner);
}
// Run the market.
// Time O(n^2 + T), space O(n + S) (amortized).
void GameServer::runMarket(Session& s, net::Connection& peer, const Json& q) {
    expireMarketListings();
    const bool standing = s.playing() && world_.isAlive(s.entity) && !world_.has<Dead>(s.entity);
    const auto* body = standing ? world_.tryGet<Transform>(s.entity) : nullptr;
    if (body && npcs_->findService(world_, NpcService::Market, body->position, body->realm,
                                   kNpcServiceReach + kNpcServiceSlack) != NULL_ENTITY)
        s.marketAccess = true;
    // A sharded game's gateway has no body to look at: the server that has it
    // said, when this request was fenced, whether it stands at Mr. Bee.
    if (gateway_ ? !(playingElsewhere(s) && s.elsewhere.atMarket) : (!body || !s.marketAccess)) {
        sendAdminTools(s, peer, "market", false,
                       "Visit Mr. Bee near Garden spawn to use the marketplace.");
        return;
    }
    const auto action = q["action"].asString();
    if (s.controlling || s.controlledBy || s.arena || s.eventKit) {
        sendAdminTools(s, peer, "market", false,
                       "Unavailable with a temporary event inventory or flower control.");
        return;
    }
    if (action != "browse" && action != "post" && action != "take" && action != "cancel") {
        sendAdminTools(s, peer, "market", false, "Unknown market action.");
        return;
    }
    const bool orders = q["orders"].asBool();
    // Report why the operation failed.
    // Callback time O(T), space O(S) (including sendAdminTools()).
    const auto fail = [&](const std::string& text) { sendAdminTools(s, peer, "market", false, text); };
    if (q["filter"].asString().size() > 64 || q["rarityFilter"].asString().size() > 32 ||
        q["item"].asString().size() > 64 || q["id"].asString().size() > 80) {
        fail("Market request is too long.");
        return;
    }
    int minimum = 0, maximum = kLadderRarityCount - 1;
    if (!collectionRarityFilter(q["rarityFilter"].asString(), minimum, maximum)) {
        fail("Rarity filter: Mythic, Ultra+, Rare-, or All.");
        return;
    }
    if (action != "browse") persistPlayer(s);
    auto& account = database_.progress(s.userId);
    if (!validBalance(account.stars)) {
        fail("Invalid star balance. Ask an admin to review it.");
        return;
    }
    const auto tableName = "petalMarket";
    std::string message;
    if (action == "post") {
        int rarity = 0, quantity = 0;
        const auto name = lowerCase(trimmed(q["item"].asString()));
        auto index = content().petalIndex(name);
        if (index == kInvalidIndex)
            for (std::size_t i = 0; i < content().filePetalCount(); ++i)
                if (lowerCase(content().petal(i).name) == name) {
                    if (index != kInvalidIndex) {
                        fail("Ambiguous petal name; select a suggestion with its ID.");
                        return;
                    }
                    index = static_cast<std::uint16_t>(i);
                }
        if (index >= content().filePetalCount()) {
            fail("Choose a regular petal.");
            return;
        }
        const auto item = content().petal(index).id;
        const double price = q["price"].asDouble(-1);
        if (content().petal(index).isAdminPetal ||
            !integer(q["rarity"], 0, kLadderRarityCount - 1, rarity) ||
            !integer(q["quantity"], 1, 1000000, quantity) || !validMoney(price) ||
            price < marketMinimum(Rarity(rarity)) || price * quantity > kEconomyMax) {
            fail(
                "Invalid item, amount or price. Minimum is 1 star for Common, x3 each rarity. Admin and Universal petals cannot be traded.");
            return;
        }
        const auto& rows = database_.storedTable(tableName);
        int mine = 0;
        for (const auto& key : rows.keys())
            if (rows[key]["owner"].asString() == s.userId) ++mine;
        if (rows.size() >= 2000 || mine >= 25) {
            fail("Market limit reached (25 entries per account).");
            return;
        }
        const auto key = "petal_" + item;
        if (orders ? account.stars < price * quantity
                   : account.itemCount(Rarity(rarity), key) < quantity) {
            fail(orders ? "Not enough stars to fund the order." : "Not enough unequipped petals.");
            return;
        }
        if (orders)
            account.stars = creditStars(account.stars, -price * quantity);
        else
            account.addItem(Rarity(rarity), key, -quantity);
        Json row = Json::object();
        const auto id = std::to_string(database_.nowMillis()) + "_" + std::to_string(rng_.next());
        row["id"] = id;
        row["owner"] = s.userId;
        row["item"] = item;
        row["rarity"] = rarity;
        row["quantity"] = quantity;
        row["price"] = price;
        row["orders"] = orders;
        row["createdAt"] = double(database_.nowMillis());
        if (!orders) row["expiresAt"] = row["createdAt"].asDouble() + kMarketListingLifetimeMillis;
        database_.rawTable(tableName)[id] = row;
        database_.markDirty();
        syncCommerceAccount(s.userId);
        message = orders ? "Order funded. Stars held until filled or cancelled."
                         : "Listing posted. Petals held until sold or cancelled.";
    } else if (action == "take" || action == "cancel") {
        const auto id = q["id"].asString();
        const Json row = database_.storedTable(tableName)[id];
        if (!row.isObject()) {
            fail("That entry is already gone. Refresh the market.");
            return;
        }
        if (!row["orders"].asBool() && row["expiresAt"].asDouble() <= double(database_.nowMillis())) {
            fail(
                "Listing expired. Unsold petals are returning to their owner when inventory has space.");
            return;
        }
        int rarity = 0, remaining = 0, quantity = 0;
        const auto ownerId = row["owner"].asString(), item = row["item"].asString(),
                   key = marketKey(item);
        if (action == "take" && isCustomId(item)) {
            fail("Custom petals cannot be traded.");
            return;
        }
        const double price = row["price"].asDouble(-1);
        const bool isOrder = row["orders"].asBool();
        if (!integer(row["rarity"], 0, kLadderRarityCount - 1, rarity) ||
            !integer(row["quantity"], 1, 1000000, remaining) || !validMoney(price) ||
            price < marketMinimum(Rarity(rarity)) || price * remaining > kEconomyMax ||
            !database_.findUserById(ownerId)) {
            fail("Invalid market entry.");
            return;
        }
        for (auto& [cid, live] : sessions_)
            if (live.userId == ownerId && !live.arena && !live.eventKit) persistPlayer(live);
        auto& owner = database_.progress(ownerId);
        if (!validBalance(owner.stars)) {
            fail("Owner balance unavailable.");
            return;
        }
        if (action == "cancel") {
            if (ownerId != s.userId) {
                fail("Only the creator can cancel this entry.");
                return;
            }
            if (isOrder) {
                if (owner.stars > kEconomyMax - price * remaining) {
                    fail("Star balance limit reached.");
                    return;
                }
                owner.stars = creditStars(owner.stars, price * remaining);
            } else {
                if (owner.itemCount(Rarity(rarity), key) > kMaxStackCount - remaining) {
                    fail("Inventory is full. Free space before cancelling.");
                    return;
                }
                owner.addItem(Rarity(rarity), key, remaining);
            }
            database_.rawTable(tableName).erase(id);
            message = "Cancelled. Remaining escrow returned without tax.";
        } else {
            if (ownerId == s.userId) {
                fail("Use Cancel for your own entry.");
                return;
            }
            if (!integer(q["quantity"], 1, remaining, quantity)) {
                fail("Choose an amount within the remaining quantity.");
                return;
            }
            auto& buyer = isOrder ? owner : account;
            auto& seller = isOrder ? account : owner;
            const double gross = price * quantity, net = sellerProceeds(gross);
            if ((!isOrder && buyer.stars < gross) ||
                (isOrder && seller.itemCount(Rarity(rarity), key) < quantity) ||
                buyer.itemCount(Rarity(rarity), key) > kMaxStackCount - quantity ||
                seller.stars > kEconomyMax - net) {
                fail("Not enough funds/petals or destination balance is full.");
                return;
            }
            if (!isOrder)
                buyer.stars = creditStars(buyer.stars, -gross);
            else
                seller.addItem(Rarity(rarity), key, -quantity);
            buyer.addItem(Rarity(rarity), key, quantity);
            seller.stars = creditStars(seller.stars, net);
            if (quantity == remaining)
                database_.rawTable(tableName).erase(id);
            else
                database_.rawTable(tableName)[id]["quantity"] = remaining - quantity;
            message = "Trade completed. Seller received 80%; 20% tax.";
        }
        database_.markDirty();
        syncCommerceAccount(ownerId);
        syncCommerceAccount(s.userId);
    }
    Json page = Json::object(), rows = Json::array();
    int offset = 0, total = 0;
    integer(q["offset"], 0, 2000, offset);
    const auto filter = lowerCase(trimmed(q["filter"].asString()));
    int sorting = 1;
    integer(q["sort"], 0, 2, sorting);
    if (sorting == 1 && collectionRanks_.empty())
        collectionRanks_ = collectionBaseRanks(content(), loot_->dropTables());
    std::vector<Json> sorted;
    const auto& entries = database_.storedTable(tableName);
    for (const auto& id : entries.keys()) {
        const auto& row = entries[id];
        if (row["orders"].asBool() != orders) continue;
        if (!orders && row["expiresAt"].asDouble() <= double(database_.nowMillis())) continue;
        const auto index = content().petalIndex(row["item"].asString());
        if (index >= content().filePetalCount()) continue;
        if (!filter.empty() && row["item"].asString().find(filter) == std::string::npos &&
            lowerCase(content().petal(index).name).find(filter) == std::string::npos)
            continue;
        const int rarity = row["rarity"].asInt(-1);
        if (rarity < minimum || rarity > maximum || !validMoney(row["price"].asDouble(-1)) ||
            row["price"].asDouble() < 1)
            continue;
        sorted.push_back(row);
    }
    // Compare entries for sorting.
    // Callback time O(log fields + bytes), space O(bytes).
    std::sort(sorted.begin(), sorted.end(), [&](const Json& a, const Json& b) {
        const double ap = a["price"].asDouble(), bp = b["price"].asDouble();
        const int ar = a["rarity"].asInt(), br = b["rarity"].asInt();
        if (sorting == 2 && ar != br) return ar > br;
        if (sorting == 1) {
            const double as = std::max(
                1.0, collectionUnitScore(content(), collectionRanks_,
                                         content().petalIndex(a["item"].asString()), Rarity(ar)));
            const double bs = std::max(
                1.0, collectionUnitScore(content(), collectionRanks_,
                                         content().petalIndex(b["item"].asString()), Rarity(br)));
            const double av = orders ? ap / as : as / ap, bv = orders ? bp / bs : bs / bp;
            if (av != bv) return av > bv;
        }
        if (ap != bp) return orders ? ap > bp : ap < bp;
        if (ar != br) return ar > br;
        return a["id"].asString() < b["id"].asString();
    });
    // Sales/cancellations may remove the last page between refreshes.
    offset = std::min(offset / 5, std::max(0, (int(sorted.size()) - 1) / 5)) * 5;
    for (const auto& row : sorted) {
        if (total++ < offset || rows.size() >= 5) continue;
        Json view = row;
        view.erase("owner");
        view["mine"] = row["owner"].asString() == s.userId;
        const auto* owner = database_.findUserById(row["owner"].asString());
        view["seller"] = owner ? owner->username : "Unknown";
        rows.push(view);
    }
    page["orders"] = orders;
    page["rows"] = rows;
    page["offset"] = offset;
    page["total"] = total;
    sendAdminTools(s, peer, "market", true, message, page);
}

} // namespace flix
