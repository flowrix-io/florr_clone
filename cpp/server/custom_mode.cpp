// The Custom mode: PVP ground (kCustomRealm) baked by the endless realm's
// generator but bounded, four times the arena across (WorldMaps::customWorld),
// whose only mobs are the Mob designs players publish in the skin studio --
// common to ultra, and an apex every five minutes (ModeSpawner::runCustom) --
// dropping what their designers chose: the game's petals, or Petal designs
// from the studio. Every thirty seconds somebody is playing, a random Petal
// design of a random tier, common to apex, also turns up on open ground
// (runCustomPetalDrops).
//
// Two halves live here.
//
// The designs. Every published Mob design is a runtime mob type
// (ContentRegistry::putCreationMob): its picture as the mob's SVG, its
// numbers as the entry creationEntry() writes for mobs.json, its drop rows
// resolved by DropTables like any mob_drops.json row. Every published Petal
// design is likewise a runtime petal type (putCreationPetal), and what a mob
// design's drop rows may name besides the ordinary loot. The server puts each
// on an index after the file's and tells every client which
// (ServerMessage::CreationDesigns), so the same index means the same type at
// both ends without touching the content hash. A deleted design is retired,
// never removed: whatever of it is already standing or held stays valid.
//
// The progress. A flower in the Custom mode plays on a record of its own --
// a ring of ten random Petal designs, empty bag, level 1, no stars -- that is
// not the account. It rides on Session::arena, so every rule that keeps a PVP
// run off the real account (the shop, the market, the sacrifice, the
// universals, pickups) keeps this off it too, but unlike a ring run it is not
// dropped when the body goes: it waits in customRuns_ for the next visit.
// Only memory holds it, so a server restart wipes everybody's Custom-mode
// progress, by design. Death there costs the three highest-rarity petals held
// -- never a Basic -- which fall for anybody.
//
// It plays as florr's Rift does (disable_levels, disable_talents): a flower's
// level buys no health or body damage there (statLevel) and no talent tree is
// worn or bought, and every petal and mob there is figured on the Rift's
// rarity ladders (StatScaling::Rift, scalingIn): a tier counts for far less.
// Its mobs wear no armour (CombatSystem::effectiveArmor). It
// has a titan of its own in the middle of its square, and its universals are
// its own: one of each petal among the mode's runs (takeCustomUniversals),
// apart from the main game's accounts. Nothing there is announced to the main
// game, and no kill or pickup is announced at all.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <utility>

#include "server/game_server_internal.h"
#include "server/systems/loot.h"
#include "server/systems/mode_spawning.h"
#include "shared/game/creation.h"
#include "shared/game/skin_format.h"

namespace flix {

namespace {

/// How many petals a death in the Custom mode drops.
constexpr int kCustomDeathDrops = 3;
/// Never among them: the petal every flower starts with is not a prize.
constexpr const char* kNeverDroppedPetalId = "basic";
/// How far from the corpse they land: apart enough to read as three.
constexpr double kCustomDeathScatter = 40.0;

/// The tiers runCustomPetalDrops rolls, by index (Rarity::Common ..
/// Rarity::Apex): every one equally likely.
constexpr std::array<double, rarityIndex(Rarity::Apex) + 1> kCustomPetalDropTierWeights = {
    {1, 1, 1, 1, 1, 1, 1, 1, 1, 1}};

/// How many Petal designs a fresh run wears: the whole active bar.
constexpr int kCustomStarterPetals = kLoadoutActiveSlots;

/// A reply's designs are packed under this, like the skin catalogue's.
constexpr std::size_t kCreationFrameBudget = net::kMaxFrameBytes - 64 * 1024;

// Get the design kind.
// Time O(1), space O(1).
std::uint8_t designKind(SkinKind kind) {
    return kind == SkinKind::Petal ? net::kCreationDesignPetal : net::kCreationDesignMob;
}

// Write the entry.
// Time O(T), space O(S) (including writeCustomSkin()).
void writeEntry(ByteWriter& w, std::uint8_t kind, std::uint16_t index, const CustomSkin* skin,
                bool retired) {
    w.u8(kind);
    w.u16(index);
    std::uint8_t flags = 0;
    if (retired) flags |= net::kCreationDesignRetired;
    if (skin != nullptr) flags |= net::kCreationDesignHasSkin;
    w.u8(flags);
    if (skin != nullptr) writeCustomSkin(w, *skin);
}

// Check for a design.
// Time O(1), space O(1).
bool isDesign(const CustomSkin& skin) {
    return !skin.id.empty() && !skin.shapes.empty() &&
           (skin.kind == SkinKind::Petal || skin.kind == SkinKind::Mob);
}

/// Puts `count` common Petal designs, drawn at random from the published
/// ones, on the first active slots and clears the rest. Each design is
/// drawn once before any is drawn again, so a catalogue of ten or more
/// fills the bar with ten different ones. False, and the record untouched,
/// when no design is published.
/// Every Petal design that is not retired, by petal index.
/// Get the live petal designs.
/// Time O(items), space O(items) (amortized).
std::vector<std::uint16_t> livePetalDesigns() {
    const ContentRegistry& registry = content();
    std::vector<std::uint16_t> designs;
    for (std::size_t i = registry.filePetalCount(); i < registry.petalCount(); ++i) {
        const PetalConfig& petal = registry.petal(static_cast<std::uint16_t>(i));
        if (petal.creation && !petal.creationRetired && !petal.creationSkinId.empty()) {
            designs.push_back(static_cast<std::uint16_t>(i));
        }
    }
    return designs;
}

// Get the roll custom petal drop tier.
// Time O(1), space O(1).
Rarity rollCustomPetalDropTier(Rng& rng) {
    double total = 0.0;
    for (const double w : kCustomPetalDropTierWeights)
        total += w;
    double roll = rng.unit() * total;
    for (std::size_t i = 0; i < kCustomPetalDropTierWeights.size(); ++i) {
        roll -= kCustomPetalDropTierWeights[i];
        if (roll < 0.0) return static_cast<Rarity>(i);
    }
    return Rarity::Apex;
}

// Wear the random designs.
// Time O(items + slots * bytes), space O(slots + items + bytes).
bool wearRandomDesigns(PlayerRecord& record, int count, Rng& rng) {
    const ContentRegistry& registry = content();
    const std::vector<std::uint16_t> designs = livePetalDesigns();
    if (designs.empty()) return false;
    record.loadout.assign(kLoadoutSlots, std::nullopt);
    std::vector<std::uint16_t> deck;
    for (int slot = 0; slot < count && slot < kLoadoutActiveSlots; ++slot) {
        if (deck.empty()) deck = designs;
        const std::size_t pick = rng.below(static_cast<std::uint32_t>(deck.size()));
        std::swap(deck[pick], deck.back());
        record.loadout[static_cast<std::size_t>(slot)] =
            petalItem(registry.petal(deck.back()).id, Rarity::Common);
        deck.pop_back();
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// The designs
// ---------------------------------------------------------------------------

// Store the creation design.
// Time O(items + bytes + T), space O(items + bytes + S).
bool GameServer::putCreationDesign(const CustomSkin& skin, std::string* problemOut) {
    if (!isDesign(skin)) return false;
    const Json entry = creationEntry(skin.kind, skin.name, skin.shapes, skin.stats);
    std::string error;
    std::uint16_t index = kInvalidIndex;
    if (skin.kind == SkinKind::Petal) {
        index = mutableContent().putCreationPetal(content().creationPetalIndex(skin.id), skin.id, entry,
                                                  /*retired=*/false, error);
    } else {
        index = mutableContent().putCreationMob(content().creationMobIndex(skin.id), skin.id, entry,
                                                /*retired=*/false, skin.stats.drops, error);
    }
    if (index == kInvalidIndex) {
        std::printf("[custom] %s design \"%s\" (%s) was not added: %s\n", skinKindName(skin.kind),
                    skin.name.c_str(), skin.id.c_str(), error.c_str());
        if (problemOut != nullptr) *problemOut = error;
        return false;
    }
    // Loaded, but with something of it ignored: the designer hears the first.
    if (problemOut != nullptr) {
        const std::vector<std::string>& warnings = content().lastCreationWarnings();
        problemOut->clear();
        if (!warnings.empty()) {
            *problemOut = warnings.front();
            if (warnings.size() > 1) {
                *problemOut += " (and " + std::to_string(warnings.size() - 1) + " more)";
            }
        }
    }
    CustomSkin sent = skin;
    fillTally(sent);
    broadcastCreationDesign(designKind(skin.kind), index, &sent);
    return true;
}

// Load the creation designs.
// Time O(n log n + T), space O(keys + log items + S) (amortized).
void GameServer::loadCreationDesigns() {
    const Json& table = database_.storedTable("customSkins");
    if (!table.isObject()) return;
    std::vector<CustomSkin> designs;
    for (const std::string& id : table.keys()) {
        CustomSkin skin = skinFromJson(table[id]);
        if (isDesign(skin)) designs.push_back(std::move(skin));
    }
    // Petals first -- a mob's drop rows name them, though DropTables resolves
    // whenever either moves -- then oldest first, ties to the id: the same
    // catalogue numbers its designs the same way every start.
    // Compare designs by kind and creation time.
    // Callback time O(bytes), space O(1).
    std::sort(designs.begin(), designs.end(), [](const CustomSkin& a, const CustomSkin& b) {
        if (a.kind != b.kind) return a.kind == SkinKind::Petal;
        if (a.createdAt != b.createdAt) return a.createdAt < b.createdAt;
        return a.id < b.id;
    });
    int petals = 0, mobs = 0;
    for (const CustomSkin& skin : designs) {
        const bool petal = skin.kind == SkinKind::Petal;
        if (petal && static_cast<std::size_t>(petals) >= kMaxCreationPetals) continue;
        if (!petal && static_cast<std::size_t>(mobs) >= kMaxCreationMobs) continue;
        if (!putCreationDesign(skin)) continue;
        ++(petal ? petals : mobs);
    }
    if (petals + mobs > 0) {
        std::printf("[custom] %d petal and %d mob design(s) loaded for the Custom mode\n", petals,
                    mobs);
    }
}

// Retire the creation design.
// Time O(T), space O(S) (including creationPetalIndex() and retireCreationPetal()).
void GameServer::retireCreationDesign(const std::string& skinId) {
    const std::uint16_t petal = content().creationPetalIndex(skinId);
    if (petal != kInvalidIndex) {
        mutableContent().retireCreationPetal(petal, true);
        broadcastCreationDesign(net::kCreationDesignPetal, petal, nullptr);
    }
    const std::uint16_t mob = content().creationMobIndex(skinId);
    if (mob != kInvalidIndex) {
        mutableContent().retireCreationMob(mob, true);
        broadcastCreationDesign(net::kCreationDesignMob, mob, nullptr);
    }
}

// Broadcast the creation design.
// Time O(T), space O(S) (including writeEntry() and each()).
void GameServer::broadcastCreationDesign(std::uint8_t kind, std::uint16_t index,
                                         const CustomSkin* skin) {
    const bool retired = kind == net::kCreationDesignPetal ? content().petal(index).creationRetired
                                                           : content().mob(index).creationRetired;
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::CreationDesigns));
    w.u16(1);
    writeEntry(w, kind, index, skin, skin == nullptr || retired);
    // Every connection past its Welcome, signed in or not: each was sent
    // the whole list then (sendCreationDesigns), and this keeps it current.
    // Check the matching connection.
    // Callback time O(bytes + frames), space O(bytes).
    listener_.each([&](net::Connection& connection) {
        const Session* session = sessionFor(connection.id());
        if (session != nullptr && session->stage != SessionStage::Greeting) connection.send(w);
    });
}

// Send the creation designs.
// Time O(items + T), space O(S).
void GameServer::sendCreationDesigns(net::Connection& connection) {
    const ContentRegistry& registry = content();
    if (registry.mobCount() <= registry.fileMobCount() &&
        registry.petalCount() <= registry.filePetalCount()) {
        return;
    }
    const Json& table = database_.storedTable("customSkins");

    ByteWriter w;
    std::size_t countAt = 0;
    std::uint16_t count = 0;
    // Start a packet for the custom game mode.
    // Callback time O(1), space O(1).
    const auto begin = [&] {
        w = ByteWriter();
        w.u8(static_cast<std::uint8_t>(net::ServerMessage::CreationDesigns));
        countAt = w.reserveU16();
        count = 0;
    };
    // Write the pending output.
    // Callback time O(bytes + frames), space O(bytes).
    const auto flush = [&] {
        if (count == 0) return;
        w.patchU16(countAt, count);
        connection.send(w);
    };
    // Add the next entry.
    // Callback time O(log fields + width + T), space O(width + S).
    const auto add = [&](std::uint8_t kind, std::uint16_t index, const std::string& skinId,
                         bool retired) {
        CustomSkin skin;
        if (!skinId.empty()) skin = skinFromJson(table[skinId]);
        const SkinKind want = kind == net::kCreationDesignPetal ? SkinKind::Petal : SkinKind::Mob;
        const bool known = isDesign(skin) && skin.kind == want;
        if (known) fillTally(skin);
        const std::size_t before = w.size();
        writeEntry(w, kind, index, known ? &skin : nullptr, retired || !known);
        if (w.size() > kCreationFrameBudget && count > 0) {
            w.buffer().resize(before);
            flush();
            begin();
            writeEntry(w, kind, index, known ? &skin : nullptr, retired || !known);
        }
        ++count;
    };
    begin();
    for (std::size_t i = registry.filePetalCount(); i < registry.petalCount(); ++i) {
        const PetalConfig& config = registry.petal(static_cast<std::uint16_t>(i));
        add(net::kCreationDesignPetal, static_cast<std::uint16_t>(i), config.creationSkinId,
            config.creationRetired);
    }
    for (std::size_t i = registry.fileMobCount(); i < registry.mobCount(); ++i) {
        const MobConfig& config = registry.mob(static_cast<std::uint16_t>(i));
        add(net::kCreationDesignMob, static_cast<std::uint16_t>(i), config.creationSkinId,
            config.creationRetired);
    }
    flush();
}

// ---------------------------------------------------------------------------
// The progress
// ---------------------------------------------------------------------------

// Get the custom spawn point.
// Time O(T), space O(S) (including findOpenSpawn()).
Vec2 GameServer::customSpawnPoint() {
    const Rect bounds = terrain_->realmBounds(kCustomRealm);
    // A random point of the square, then the open ground nearest it: the
    // generator's walls and water are no place to arrive.
    const double inset = std::min(bounds.w, bounds.h) * 0.1;
    const Vec2 around{rng_.range(bounds.left() + inset, bounds.right() - inset),
                      rng_.range(bounds.top() + inset, bounds.bottom() - inset)};
    return terrain_->findOpenSpawn(rng_, around, 3.0 * kTileSize, kCustomRealm);
}

// Check the hears custom news.
// Time O(bytes), space O(1).
bool GameServer::hearsCustomNews(const Session& session) const {
    if (!session.authenticated()) return false;
    if (session.playing()) {
        // Where the body is, not where it joined: a body an admin carried to
        // a hosted game is not in the mode any more.
        const Transform* transform = world_.tryGet<Transform>(session.entity);
        return transform != nullptr && transform->realm == kCustomRealm;
    }
    return session.titlePick == kCustomSpawnChoice;
}

// Announce to custom.
// Time O(sessions + T), space O(S).
void GameServer::announceToCustom(const std::string& line) {
    for (auto& entry : sessions_) {
        if (!hearsCustomNews(entry.second)) continue;
        net::Connection* connection = listener_.find(entry.first);
        if (connection != nullptr) sendChatTo(*connection, net::ChatChannel::System, "", line);
    }
}

// Take the custom run.
// Time O(items + slots * bytes), space O(bytes + slots + items) (expected).
std::unique_ptr<PlayerRecord> GameServer::takeCustomRun(const Session& session) {
    std::unique_ptr<PlayerRecord> run;
    const auto held = customRuns_.find(session.userId);
    if (held != customRuns_.end() && held->second) {
        run = std::move(held->second);
        customRuns_.erase(held);
    } else {
        // A fresh start: a ring of random Petal designs, an empty bag, level
        // 1 and no stars. Nothing of the account's but its looks. With no
        // design published yet, the arena's starter ring of Basics.
        run = std::make_unique<PlayerRecord>();
        if (!wearRandomDesigns(*run, kCustomStarterPetals, rng_)) {
            wearStarterKit(*run, kArenaStarterPetals);
        }
    }
    // The looks follow the account every visit: a skin worn since is worn here.
    if (const PlayerRecord* account = std::as_const(database_).findProgress(session.userId)) {
        run->renderFlags = account->renderFlags;
        run->equippedSkinId = account->equippedSkinId;
    }
    return run;
}

// Stash the custom run.
// Time O(bytes), space O(1) (expected).
void GameServer::stashCustomRun(Session& session) {
    if (!session.customRun) return;
    session.customRun = false;
    if (!session.arena) return;
    // A guest's name is its id for this process too; one with no account
    // at all has nowhere to keep anything.
    if (session.userId.empty()) {
        session.arena.reset();
        return;
    }
    customRuns_[session.userId] = std::move(session.arena);
}

// Run the custom petal drops.
// Time O(players + T), space O(S).
void GameServer::runCustomPetalDrops(double nowMillis) {
    bool anyoneIn = false;
    for (const RealmPoint& player : humanPlayers_) {
        if (player.realm == kCustomRealm) anyoneIn = true;
    }
    if (!anyoneIn) {
        nextCustomPetalDropMillis_ = 0.0;
        return;
    }
    if (nextCustomPetalDropMillis_ <= 0.0) {
        nextCustomPetalDropMillis_ = nowMillis + kCustomPetalDropIntervalMillis;
    }
    if (nowMillis < nextCustomPetalDropMillis_) return;
    nextCustomPetalDropMillis_ = nowMillis + kCustomPetalDropIntervalMillis;

    const std::vector<std::uint16_t> designs = livePetalDesigns();
    if (designs.empty()) return;
    const std::uint16_t petal = designs[rng_.below(static_cast<std::uint32_t>(designs.size()))];
    const Rarity rarity = rollCustomPetalDropTier(rng_);
    // One copy in all, like a death's: whoever reaches it first.
    const Entity drop = loot_->spawnDrop(world_, petal, rarity, customSpawnPoint(), kCustomRealm, {});
    if (drop != NULL_ENTITY) {
        if (DropItem* item = world_.tryGet<DropItem>(drop)) item->singleCopy = true;
    }
}

// Take the custom universals.
// Time O(n^3 + T), space O(S).
int GameServer::takeCustomUniversals(std::uint16_t petalIndex, const std::string& keeperId,
                                     UniversalTaken how) {
    if (petalIndex >= content().petalCount()) return 0;
    const std::string& name = content().petal(petalIndex).name;
    const bool forged = how == UniversalTaken::Forged;

    // Takes it out of one run; how many went, the refund already paid.
    // Remove Universal items and calculate the refund.
    // Callback time O(n^2), space O(bytes).
    const auto strip = [&](PlayerRecord& run, int& refund) {
        refund = 0;
        const std::int64_t lost = stripUniversal(run, petalIndex);
        if (lost <= 0) return lost;
        // A forge refunds, as the main game's does; a find was paid for by
        // nobody, and simply changes hands.
        if (forged) {
            refund = static_cast<int>(std::min<std::int64_t>(lost * kTitanForgeRefund, kMaxStackCount));
            giveToInventory(run, petalIndex, Rarity::Apex, refund);
        }
        return lost;
    };
    // Get the told.
    // Callback time O(bytes), space O(bytes).
    const auto told = [&](int refund) {
        return forged ? "Another player forged the Universal " + name +
                            " in the Custom mode. You received " + std::to_string(refund) + " Apex " +
                            name + " back there."
                      : "Another player found the Universal " + name +
                            " in the Custom mode. It has been taken from your run there.";
    };

    std::int64_t taken = 0;
    // The flowers in the mode now: their run rides on the session.
    for (auto& entry : sessions_) {
        Session& other = entry.second;
        if (!other.customRun || !other.arena || other.userId == keeperId) continue;
        if (!tracksUniversals(other.userId)) continue;
        int refund = 0;
        const std::int64_t lost = strip(*other.arena, refund);
        if (lost <= 0) continue;
        taken += lost;
        if (other.playing()) applyAccountToSession(other);
        if (net::Connection* peer = listener_.find(entry.first)) {
            sendProfile(other, *peer);
            sendNotice(*peer, net::NoticeSeverity::Warning, told(refund));
        }
    }
    // And the runs waiting for their next visit; their owners hear of it
    // wherever they are signed in.
    for (auto& [userId, run] : customRuns_) {
        if (!run || userId == keeperId || !tracksUniversals(userId)) continue;
        int refund = 0;
        const std::int64_t lost = strip(*run, refund);
        if (lost <= 0) continue;
        taken += lost;
        for (auto& entry : sessions_) {
            if (!entry.second.authenticated() || entry.second.userId != userId) continue;
            if (net::Connection* peer = listener_.find(entry.first)) {
                sendNotice(*peer, net::NoticeSeverity::Warning, told(refund));
            }
        }
    }
    if (taken > 0) {
        std::printf("[CUSTOM] took %lld universal %s from other Custom-mode runs\n",
                    static_cast<long long>(taken), content().petal(petalIndex).id.c_str());
    }
    refreshCustomTerminal();
    return static_cast<int>(std::min<std::int64_t>(taken, kMaxStackCount));
}

// Count the actual possessions of every run, including those between visits.
// Terminal itself never contributes to the score. Ties keep the incumbent
// if still in first place, otherwise wait until there is a single leader.
void GameServer::refreshCustomTerminal() {
    const auto terminal = content().petalIndex(kTerminalPetalId);
    if (terminal == kInvalidIndex) return;
    struct Run {
        PlayerRecord* record = nullptr;
        Session* session = nullptr;
    };
    Run holder, leader;
    std::int64_t best = 0;
    bool tied = false;
    const auto consider = [&](const std::string& id, PlayerRecord& record, Session* session) {
        const bool owns = holdsUniversal(record, terminal);
        if (owns) holder = {&record, session};
        if (!tracksUniversals(id)) return;
        std::int64_t count = 0;
        forEachBagStack(record.inventory, [&](Rarity, const std::string& key, int copies) {
            const auto petal = petalIndexFromInventoryKey(key);
            if (petal != kInvalidIndex && petal != terminal) count += copies;
        }, Rarity::Universal);
        for (const auto& item : record.loadout) {
            if (item && item->type == "petal" && item->rarity == Rarity::Universal &&
                item->petalType != kTerminalPetalId)
                ++count;
        }
        if (count <= 0 || count < best) return;
        tied = count == best;
        if (!tied || owns) leader = {&record, session};
        best = count;
    };
    for (auto& [connection, session] : sessions_) {
        if (session.customRun && session.arena)
            consider(session.userId, *session.arena, &session);
    }
    for (auto& [id, run] : customRuns_) {
        if (run) consider(id, *run, nullptr);
    }
    if (tied && leader.record != holder.record) leader = {};
    if (holder.record == leader.record) return;

    const auto update = [&](Session* session, bool gained) {
        if (!session) return;
        if (!gained && session->playing()) applyAccountToSession(*session);
        if (auto* peer = listener_.find(session->connection)) {
            sendProfile(*session, *peer);
            sendNotice(*peer, gained ? net::NoticeSeverity::Good : net::NoticeSeverity::Warning,
                       gained ? "You have the most Universals in Custom. You received Terminal!"
                              : "You lost the lead in Custom and no longer have Terminal.");
        }
    };
    if (holder.record) {
        stripUniversal(*holder.record, terminal);
        update(holder.session, false);
    }
    if (leader.record) {
        giveToInventory(*leader.record, terminal, Rarity::Universal, 1);
        update(leader.session, true);
    }
}

// Get the custom universal holder name.
// Time O(sessions + players + T), space O(S).
std::string GameServer::customUniversalHolderName(std::uint16_t petalIndex) const {
    // Match the entry by name.
    // Callback time O(slots * bytes + log fields), space O(bytes).
    const auto named = [&](const std::string& userId, const PlayerRecord& run) -> std::string {
        if (!holdsUniversal(run, petalIndex) || !tracksUniversals(userId)) return {};
        const Account* account = database_.findUserById(userId);
        return account != nullptr ? account->username : userId;
    };
    for (const auto& entry : sessions_) {
        const Session& other = entry.second;
        if (!other.customRun || !other.arena) continue;
        std::string holder = named(other.userId, *other.arena);
        if (!holder.empty()) return holder;
    }
    for (const auto& [userId, run] : customRuns_) {
        if (!run) continue;
        std::string holder = named(userId, *run);
        if (!holder.empty()) return holder;
    }
    return {};
}

// Settle the custom death.
// Time O(n^2 + T), space O(n + S) (amortized).
void GameServer::settleCustomDeath(Session& victim) {
    if (!victim.customRun || !victim.arena) return;
    PlayerRecord& run = *victim.arena;

    // Terminal follows the lead after the loss. It never falls as loot.
    const std::uint16_t basic = content().petalIndex(kNeverDroppedPetalId);
    const std::uint16_t terminal = content().petalIndex(kTerminalPetalId);
    struct Held {
        std::uint16_t petal = kInvalidIndex;
        Rarity rarity = Rarity::Common;
        int slot = -1; ///< the loadout slot it is worn in, -1 for the bag
    };
    std::vector<Held> held;
    // Process one inventory stack.
    // Callback time O(drops + bytes), space O(bytes) (amortized).
    forEachBagStack(run.inventory, [&](Rarity rarity, const std::string& key, int count) {
        const std::uint16_t petal = petalIndexFromInventoryKey(key);
        if (petal == kInvalidIndex || petal == basic || petal == terminal) return;
        for (int i = 0; i < std::min(count, kCustomDeathDrops); ++i) {
            held.push_back({petal, rarity, -1});
        }
    });
    for (std::size_t slot = 0; slot < run.loadout.size(); ++slot) {
        const std::optional<StoredItem>& item = run.loadout[slot];
        if (!item || item->type != "petal") continue;
        const std::uint16_t petal = content().petalIndex(item->petalType);
        if (petal == kInvalidIndex || petal == basic || petal == terminal) continue;
        held.push_back({petal, item->rarity, static_cast<int>(slot)});
    }
    // Highest rarity first; on a tie the bag goes before the ring, so a
    // spare is lost before the petal a flower fights with.
    // Compare held by rarity and slot.
    // Callback time O(1), space O(1).
    std::stable_sort(held.begin(), held.end(), [](const Held& a, const Held& b) {
        if (a.rarity != b.rarity) return rarityIndex(a.rarity) > rarityIndex(b.rarity);
        return (a.slot < 0) && (b.slot >= 0);
    });
    if (held.size() > static_cast<std::size_t>(kCustomDeathDrops)) held.resize(kCustomDeathDrops);
    if (held.empty()) return;

    const Transform* transform = world_.tryGet<Transform>(victim.entity);
    const Vec2 at = transform != nullptr ? transform->position : terrain_->spawnPoint(kCustomRealm);
    const Realm realm = transform != nullptr ? transform->realm : kCustomRealm;
    std::string lost;
    for (std::size_t i = 0; i < held.size(); ++i) {
        const Held& petal = held[i];
        if (petal.slot >= 0) {
            run.loadout[static_cast<std::size_t>(petal.slot)].reset();
        } else if (!takeFromInventory(run, petal.petal, petal.rarity, 1)) {
            continue;
        }
        const double angle = kPi * 2.0 * static_cast<double>(i) / static_cast<double>(held.size());
        const Vec2 spot{at.x + std::cos(angle) * kCustomDeathScatter,
                        at.y + std::sin(angle) * kCustomDeathScatter};
        // Nobody's reservation, and one copy in all: the flower that won the
        // fight, a passer-by or the victim back from the dead, whoever gets
        // there first. (An open drop is otherwise one copy PER flower.)
        const Entity drop = loot_->spawnDrop(world_, petal.petal, petal.rarity,
                                             terrain_->clampInside(spot, 0.0, realm), realm, {});
        if (drop != NULL_ENTITY) {
            if (DropItem* item = world_.tryGet<DropItem>(drop)) item->singleCopy = true;
        }
        if (!lost.empty()) lost += ", ";
        lost += std::string(rarityName(petal.rarity)) + " " + content().petal(petal.petal).name;
    }
    if (std::any_of(held.begin(), held.end(), [](const Held& item) {
            return item.rarity == Rarity::Universal;
        })) refreshCustomTerminal();
    sendProfile(victim);
    if (net::Connection* connection = listener_.find(victim.connection); connection && !lost.empty()) {
        sendNotice(*connection, net::NoticeSeverity::Warning, "You dropped " + lost + ".");
    }
}

} // namespace flix
