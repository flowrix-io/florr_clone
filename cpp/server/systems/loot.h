#pragma once
// What a dead mob leaves behind, and who is allowed to take it.
//
// A drop is a real entity: it sits on the ground, it is replicated, it expires,
// and it is picked up by walking over it. That last part is the whole reason
// magnetism is a RADIUS and not a pull force -- dragging the item into the
// player consumes it before any snapshot ever carried it, and the client is
// left with nothing to animate.
//
// Eligibility exists so that killing a mob is worth doing. Only the ranked
// contributors are paid for a normal mob, and each of them rolls its table on
// their own; flowers whose rolls agree share one drop, each collecting it once.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "server/replication.h"
#include "server/squads.h"
#include "shared/core/types.h"
#include "shared/ecs/command_buffer.h"
#include "shared/ecs/components/bounty.h"
#include "shared/ecs/components/drop.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/mob.h"
#include "shared/ecs/components/player.h"
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/query.h"
#include "shared/ecs/world.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"
#include "shared/game/mob_drops.h"
#include "shared/game/rarity.h"
#include "shared/game/spatial.h"
#include "shared/game/terrain.h"

namespace flix {

// ---------------------------------------------------------------------------
// Tuning
// ---------------------------------------------------------------------------

/// TypeScript rarity-specific item expiry, in seconds.
/// Universal items use the Apex lifetime, including the Champion's Crown.
inline constexpr std::array<double, kRarityCount> kDropLifetimeByRarity = {
    10.0, 20.0, 30.0, 40.0, 50.0, 60.0, 80.0, 120.0, 300.0, 600.0, 600.0,
};

/// Collision radius a drop is given. It has no Motion and nothing pushes it;
/// the body exists so the broadphase files it and the pickup query finds it.
inline constexpr double kDropBodyRadius = 14.0;

/// Half-size the per-tick wall push resolves a drop with: the reference's
/// DROPPED_ITEM_RADIUS, a 30x30 hitbox. Deliberately not the body above -- that
/// one only has to be found by the pickup query, this one decides whether an
/// item ends up embedded in a rock.
inline constexpr double kDropWallRadius = 15.0;

// ---------------------------------------------------------------------------
// The drop table
// ---------------------------------------------------------------------------

/// JSON-authored mob drop tables resolved against loaded content: ids become
/// indices once, and the per-tick path is an array lookup. The source data is
/// data/mob_drops.json, staged into the build's data/ directory beside mobs.json.
class DropTables {
  public:
    /// What one authored row hands out.
    ///
    /// The `random` sentinel names no petal at all, yet stays in the table: a
    /// row is a drop this mob HAS. Mobs drop no consumables; load skips a
    /// `consumable` row outright.
    enum class Kind : std::uint8_t {
        Petal = 0,      ///< `petalIndex` names the item outright
        RandomPetal,    ///< resolved per copy against droppablePetals()
        ElementalStick, ///< resolved per copy against elementalSticks()
    };

    struct Entry {
        std::uint16_t petalIndex = kNoPetal;
        Kind kind = Kind::Petal;
        /// Authored rarity index (legacy field name). Read on a common or
        /// unusual mob, and on the one graded row of a rarer one; above
        /// unusual that row is graded against the mob that left it instead.
        int rarityOffset = 0;
        /// The chance of a drop on Common mobs, and for eggs and bonuses at
        /// every tier. Other rows always drop above Common and use this as
        /// their weight in the featured draw above Uncommon.
        double probability = 0.0;
        /// Only the mob's own egg. Once it drops it keeps its original unit
        /// weight, so the chance of finding it isn't applied twice.
        bool mobEgg = false;
        double featuredWeight() const { return mobEgg ? 1.0 : probability; }
        int minCount = 1;
        int maxCount = 1;
        /// `"bonus": true` -- a roll of its own on top of the mob's table,
        /// kept out of both tables below: at every mob tier it drops with
        /// `probability` and, when it does, is graded as the kill's featured
        /// drop is. So it never takes the featured slot from the mob's own
        /// loot, and the mob's own loot never dilutes it. See bonusForMob.
        bool bonus = false;
        /// Lowest mob tier that may roll this row, ordinary or bonus. It is
        /// filtered before the featured draw, so an ineligible row takes no
        /// weight from the mob's eligible loot.
        Rarity minMobRarity = Rarity::Common;
        Rarity maxMobRarity = Rarity::Apex;
        /// Bonus rows only: preserve the killed mob's tier rather than grade
        /// it, up to kTopDropRarity -- an apex's is an eternal. The mob gate
        /// above never lifts a low-tier kill into a reward.
        bool sameTier = false;
        /// Bonus rows only: pay the authored item rarity without grading it.
        bool fixedRarity = false;
        /// Bonus rows only: an event-specific chance; ordinary kills keep
        /// `probability`. Missing means the same chance for both.
        std::optional<double> universalProbability;
        /// A random row cannot use its own mob as the only source of a petal.
        std::uint16_t randomMob = kInvalidIndex;
    };

    /// Parses `path`, then resolves its ids against `content`. The JSON's
    /// authored item rarities remain absolute rarity indices.
    /// Load the drop tables.
    /// Time O(n^3 + T), space O(bytes + keys * entries + S) (amortized).
    bool load(const ContentRegistry& content, const std::string& path, std::string& errorOut);

    /// Resolves previously loaded data against `content`. If callers did not
    /// explicitly load a table (unit tests), this finds the staged default.
    /// Link the drop tables.
    /// Time O(T), space O(S) (including loadDefault() and resolve()).
    void link(const ContentRegistry& content);

    // Check whether the connection leads to the requested server.
    // Time O(1), space O(1).
    bool linkedTo(const ContentRegistry& content) const;

    /// Spawn and pickup checks use the registry the table's indices came from.
    /// Check the allows drop.
    /// Time O(bytes), space O(bytes).
    bool allowsDrop(std::uint16_t petal, Realm realm) const {
        return (content_ ? *content_ : content()).petalAllowedIn(petal, realm);
    }

    /// The authored rows for a mob, one per line of JSON. Empty for a mob
    /// that drops nothing, and for an index the content does not define.
    /// This is the common-mob table: each row is an independent chance.
    /// Look up the entry for the mob.
    /// Time O(1), space O(1).
    const std::vector<Entry>& forMob(std::uint16_t mobIndex) const;

    /// The same table with one row per drop TYPE, for every mob above common.
    ///
    /// Those mobs hand out every regular row except a missed egg, so the habit of
    /// giving one petal two lines -- "rose common 0.5" beside "rose uncommon
    /// 0.1", which used to be two independent chances at one item -- would
    /// otherwise pay out two roses per kill. The lines merge into one drop
    /// whose probability is the chance that either of them would have fired.
    /// Only rows eligible at mobRarity contribute to that merge or its weight.
    /// Apex is the complete catalogue view used by table inspectors.
    /// Get the guaranteed for mob.
    /// Time O(1), space O(1).
    const std::vector<Entry>& guaranteedForMob(std::uint16_t mobIndex,
                                               Rarity mobRarity = Rarity::Apex) const;

    /// A table's `fullRarityChance` (default 1): the chance a kill's graded
    /// drop comes at the rarity it rolled. Otherwise it comes one rarity
    /// lower -- never nothing. How a mob whose short table would otherwise pay
    /// its few petals at full tier on every kill (Hel's) is held to the
    /// average.
    double dropChanceForMob(std::uint16_t mobIndex) const;

    /// The mob's `bonus` rows, each rolled on its own at every tier (see
    /// Entry::bonus). Empty for almost every mob.
    /// Get the bonus for mob.
    /// Time O(1), space O(1).
    const std::vector<Entry>& bonusForMob(std::uint16_t mobIndex) const;

    /// Distinct Eternal-compatible petals in this mob's Apex drop pool,
    /// including its eligible bonus rows. Random sentinels expose their
    /// possible outcomes here so spawning can reject an empty pool.
    /// Get the universal petals.
    /// Time O(items log items + entries * items), space O(log items).
    std::vector<std::uint16_t> universalPetals(std::uint16_t mobIndex) const;

    /// Mob ids in the source table the loaded content does not define.
    /// Get the unresolved.
    /// Time O(1), space O(1).
    const std::vector<std::string>& unresolved() const { return unresolved_; }

    /// Ordinary loot with a named source or an explicit opt-in, in catalogue
    /// order. Pass the mob rolling a random row to exclude its exclusive drops.
    /// Time O(1), space O(1).
    const std::vector<std::uint16_t>& droppablePetals(std::uint16_t mob = kInvalidIndex) const {
        const auto found = randomByMob_.find(mob);
        return found == randomByMob_.end() ? droppable_ : found->second;
    }

    /// One uniformly chosen droppable petal, for the `random` sentinel rows.
    /// Rolled per COPY rather than per row, so an apex garbage leaves ten
    /// different petals rather than ten of one. Returns kNoPetal when no
    /// eligible petal comes at this rarity.
    /// Expected time O(1) for the shipped pool, worst O(petals), space O(1).
    std::uint16_t randomPetal(Rng& rng, Rarity rarity, std::uint16_t mob = kInvalidIndex) const;

    /// The petals an `elemental_stick` row may hand out (petalIsElementalStick),
    /// in catalogue order.
    /// Get the elemental sticks.
    /// Time O(1), space O(1).
    const std::vector<std::uint16_t>& elementalSticks() const { return elementalSticks_; }

    /// Whether a game mob's own drop row names this petal (generated eggs
    /// included): what the gallery would list as its source. An NPC's rows
    /// and `random` rows never count.
    bool namedDrop(std::uint16_t petal) const { return petal < named_.size() && named_[petal]; }

    /// Whether a `random` row (garbage, glitch...) can hand this petal out.
    bool inRandomPool(std::uint16_t petal) const {
        return petal < inPool_.size() && inPool_[petal];
    }

    /// One uniformly chosen elemental stick, per copy like randomPetal. A
    /// pick that does not come at `rarity` is drawn again; kNoPetal when none
    /// does (or the content has none), which drops nothing.
    /// Choose a random elemental stick.
    /// Time O(1), space O(1).
    std::uint16_t randomElementalStick(Rng& rng, Rarity rarity) const;

    /// What one copy of `entry` turns into: its named petal, or a fresh draw
    /// for a sentinel row.
    /// Find the petal.
    /// Time O(1), space O(1).
    std::uint16_t petalFor(const Entry& entry, Rng& rng, Rarity rarity) const;

  private:
    struct SourceEntry {
        std::string mobId;
        std::string petalId;
        Kind kind = Kind::Petal;
        int rarityOffset = 0; ///< authored rarity index (legacy field name)
        double probability = 0.0;
        int minCount = 1;
        int maxCount = 1;
        bool bonus = false;
        Rarity minMobRarity = Rarity::Common;
        Rarity maxMobRarity = Rarity::Apex;
        bool sameTier = false;
        bool fixedRarity = false;
        std::optional<double> universalProbability;
    };

    // Resolve the drop tables.
    // Time O(n^3 + T), space O(entries + bytes + S) (amortized).
    void resolve(const ContentRegistry& content);
    // Load the default.
    // Time O(bytes + T), space O(bytes + S) (including load() and resolve()).
    void loadDefault(const ContentRegistry& content);

    std::vector<SourceEntry> source_;
    std::vector<std::pair<std::string, double>> sourceDropChance_;
    std::vector<double> dropChance_;
    std::vector<std::vector<Entry>> byMob_;
    std::array<std::vector<std::vector<Entry>>, kLadderRarityCount> mergedByTier_;
    std::vector<std::vector<Entry>> bonusByMob_;
    std::vector<std::string> unresolved_;
    std::vector<std::uint16_t> droppable_;
    std::unordered_map<std::uint16_t, std::vector<std::uint16_t>> randomByMob_;
    std::vector<std::uint16_t> elementalSticks_;
    /// By petal index: namedDrop() and inRandomPool().
    std::vector<bool> named_;
    std::vector<bool> inPool_;
    const ContentRegistry* content_ = nullptr;
    std::uint32_t contentHash_ = 0;
    /// ContentRegistry::creationRevision() as of the last resolve: a design
    /// put or retired re-resolves the tables, its drop rows included.
    std::uint32_t creationRevision_ = 0;
    bool loaded_ = false;
};

// ---------------------------------------------------------------------------
// LootSystem
// ---------------------------------------------------------------------------

/// The chance each flower an apex mob pays out to also finds the Universal
/// Champion's Crown: rolled per looter, on top of everything the table hands
/// them. Universal events have their own chance below. There is only ever one
/// (GameServer::bankPickups takes it from whoever held it before).
inline constexpr double kApexUniversalCrownChance = 0.001;
/// Each eligible Universal event looter's chance at the same exclusive Crown.
inline constexpr double kUniversalEventCrownChance = 0.01;

/// How long a fresh drop lies on the ground before a magnet may pull it in.
/// A flower walking over it still takes it at once.
inline constexpr double kMagnetPickupDelayMillis = 500.0;

class LootSystem {
  public:
    /// The tier of the best orb of each kind a flower wears, kRarityCount for
    /// none.
    struct WornOrbs {
        int magic = kRarityCount;
        int glitch = kRarityCount;
    };

    /// What one flower's copy of a drop becomes: the petal, and the highest
    /// tier it may come out at (kRarityCount for no cap).
    struct OrbForm {
        std::uint16_t petal = kNoPetal;
        int cap = kRarityCount;
        // Check two orb form values for equality.
        // Time O(1), space O(1).
        bool operator==(const OrbForm& other) const { return petal == other.petal && cap == other.cap; }
    };

    /// One petal that changed hands this tick. Applying it to the account is
    /// the runtime's job -- this system owns the world, not the database.
    struct Pickup {
        Entity player = NULL_ENTITY;
        std::uint16_t petalIndex = kNoPetal;
        Rarity rarity = Rarity::Common;
        /// Off an Eternal or Apex: see DropItem::fromBoss.
        bool fromBoss = false;
        Realm sourceRealm = Realm::Overworld; ///< The ground drop's or the corpse's realm.
        /// It had legs (SacrificeRunner): run down rather than found.
        bool caught = false;
    };

    /// Wire ids for the drops this system creates. Null in a unit test; the
    /// runtime must point it at the server's one allocator or drops are
    /// invisible to every client while still being pickable up.
    NetIdAllocator* netIds = nullptr;

    /// Who ranks together when a corpse is shared out. Null means nobody is
    /// squadded, which is the ordinary case and the whole of what a unit test
    /// needs; see server/loot_eligibility.h for what a squad changes.
    const SquadEntityIndex* squads = nullptr;

    /// Account-aware event eligibility, supplied by the server. A missing
    /// callback pays nobody; it never falls back to ordinary mob eligibility.
    std::function<std::vector<Entity>(Entity)> universalRecipients;

    /// Restoring a world must not itself trigger a journal write.
    void restoreDungeonKeyProgress(int kills) { apexKillsSinceKey_ = kills; }
    std::function<void(int)> onDungeonKeyProgress;

    /// The tile world the per-tick pass pushes drops out of. Null in a unit
    /// test, where there is no map; the runtime MUST point it at the server's
    /// terrain or a drop scattered into a rock or into water stays there for
    /// its whole lifetime, visible and out of reach.
    const Terrain* terrain = nullptr;

    /// Called for each pickup as it happens, in addition to pickups(). Either
    /// is enough; the callback exists for a runtime that would rather not walk
    /// the list, the list for one that would rather not own a closure.
    std::function<void(const Pickup&)> onPickup;
    /// The connection a body that is no longer in the world played for, or 0.
    ///
    /// A drop is reserved for its claimants' CONNECTIONS as well as their
    /// bodies, read off each body's PlayerAccount -- which a body between
    /// lives no longer has. A flower that died to the boss and is on the
    /// title screen when it falls is still owed its share; reserved for the
    /// gone body alone, that share could never be seen or picked up by the
    /// body they come back in. The server answers this from Session::lastBody.
    std::function<net::ConnectionId(Entity)> ownerOfGoneBody;

    /// Whether a flower's player is a chat moderator and no admin: who
    /// DropItem::notForModerators turns away. Null means nobody is.
    std::function<bool(Entity)> playerIsModerator;

    /// Told of a flower that grabbed a sacrifice's fake (SacrificeRunner::decoyOf).
    std::function<void(Entity)> onDecoyTouched;

    /// Whether a body that is no longer in the world still makes a kill pay
    /// out, as the credited flower. Null, or false, keeps the reference's
    /// gate: a mob whose credit has left pays nothing. A server of a sharded
    /// game answers true for a player who has gone to another server, whose
    /// Eternal+ drops it then banks for them (GameServer::shBankAbsentLoot).
    std::function<bool(Entity)> creditsGoneBody;
    /// Whether a claimant that is DOWN when the mob falls -- dying this very
    /// tick, or already between lives -- gets Eternal+ drops in its bag. A
    /// long boss fight kills people, and the body they come back in is
    /// usually a long walk from where the boss fell: their share left on the
    /// ground there mostly expires unseen. Null, or false, leaves it on the
    /// ground, reserved by connection (ownerOfGoneBody); a sharded server
    /// answers false for a gone body, whose Eternal+ drops shBankAbsentLoot banks.
    /// The realm is the corpse's.
    std::function<bool(Entity, Realm)> banksDownedBody;

    /// Whether this flower may roll the Universal Champion's Crown off an Apex
    /// kill or Universal event: a signed-in player, outside an arena run or
    /// a hosted kit, who does not hold it already. Null means every looter may,
    /// which is what a unit test wants.
    std::function<bool(Entity)> mayFindUniversalCrown;
    /// Credit Eternal+ drops directly to offscreen and eligible downed players.
    /// When disabled, all drops land on the ground.
    bool creditOffScreen = false;
    /// kApexUniversalCrownChance, as a field so a test can make it certain.
    double universalCrownChance = kApexUniversalCrownChance;
    /// Independent of the ordinary Apex rate, including in tests.
    double universalEventCrownChance = kUniversalEventCrownChance;

    /// Loads the shared JSON table during server startup. A missing or invalid
    /// file is fatal there instead of silently leaving every mob lootless.
    /// Load the tables.
    /// Time O(T), space O(S) (including load()).
    bool loadTables(const ContentRegistry& content, const std::string& path, std::string& errorOut) {
        return tables_.load(content, path, errorOut);
    }

    // Spawn the public mob loot.
    // Time O(rows + items + T), space O(S).
    void spawnPublicMobLoot(World&, const ContentRegistry&, Rng&, std::uint16_t mob, Rarity, Vec2,
                            Realm);

    // Drop the tables.
    // Time O(1), space O(1).
    const DropTables& dropTables() const { return tables_; }

    // Process drops and pickups.
    // Time O(items + bytes + T), space O(bytes + S).
    void run(World& world, const SpatialGrid& grid, const ContentRegistry& content, Rng& rng,
             double nowMillis, double dt, CommandBuffer& commands, EventQueue& events);

    /// Everything picked up during the last run(). Cleared at the start of each.
    /// Get the pickups.
    /// Time O(1), space O(1).
    const std::vector<Pickup>& pickups() const { return pickups_; }

    /// Places one drop and returns it. `eligible` may be empty, which means
    /// anyone may take it immediately.
    /// Spawn the drop.
    /// Time O(n + T), space O(items + S + bytes) (including allowsDrop()).
    Entity spawnDrop(World& world, std::uint16_t petalIndex, Rarity rarity, Vec2 position, Realm realm,
                     const std::vector<Entity>& eligible);

    /// Apply the whole drop rarity pipeline to one GRADED table row -- the
    /// one drop a kill is measured by. See pickFeatured for which row that is.
    /// Get the roll drop rarity.
    /// Time O(1), space O(1).
    static Rarity rollDropRarity(Rarity authoredRarity, Rarity mobRarity, Rng& rng);

    /// The first half of that pipeline: above uncommon, a 90% chance the row
    /// drops at one tier below the MOB instead of its authored rarity. Rolled
    /// once per graded row, upstream of the apex quantity loop, which is why
    /// it is separable at all -- ten apex copies share one base rarity.
    /// Scale the drop rarity.
    /// Time O(1), space O(1).
    static Rarity scaleDropRarity(Rarity authoredRarity, Rarity mobRarity, Rng& rng);

    /// The second half: the mutually exclusive upgrade/downgrade roll, the
    /// mob's rarity floor and the apex item cap. Rolled per copy.
    /// Finish the drop rarity.
    /// Time O(1), space O(1).
    static Rarity finishDropRarity(Rarity baseRarity, Rarity mobRarity, Rng& rng);

    /// What every row that is NOT the graded drop lands at: two tiers below
    /// the mob, flat. These are the rows guaranteed drops added on top of the
    /// one item a kill used to hand out, so they sit at the bottom of the
    /// mob's band where they cannot change how fast anyone progresses. A
    /// super's comes out one tier higher at chaffUpgradeChance.
    /// Get the chaff drop rarity.
    /// Time O(1), space O(1).
    static Rarity chaffDropRarity(Rarity mobRarity, Rng& rng);

    /// Remote pickup uses the final petal tier, including any orb cap.
    static constexpr bool canAutoPickUp(Rarity rarity) {
        return rarityIndex(rarity) >= rarityIndex(Rarity::Eternal);
    }

    /// Whether this flower may take a copy. `owner` is the connection behind
    /// the body (0 for a bot): a reservation follows the PLAYER, not the body
    /// they happened to be wearing when it was made, because a body does not
    /// survive its owner's death.
    /// Check the may pick up.
    /// Time O(claims), space O(1).
    static bool mayPickUp(const DropItem& drop, Entity player, net::ConnectionId owner);

  private:
    // Bind the loot system to the world.
    // Time O(1), space O(1).
    void bind(World& world);
    // Collect the pickups.
    // Time O(entities + T), space O(S).
    void collectPickups(World& world, const SpatialGrid& grid, CommandBuffer& commands,
                        EventQueue& events);
    /// The drops awardDeaths has just made, swept without the broadphase.
    ///
    /// The grid this system is handed was built before it ran, so a drop born
    /// this tick is not in it. The reference has no broadphase here at all --
    /// it re-walks the live item list per player, inside the same pipeline step
    /// that killed the mob -- so its loot is taken on the tick it spawns.
    /// Collect the fresh.
    /// Time O(entities + T), space O(S).
    void collectFresh(World& world, CommandBuffer& commands, EventQueue& events);
    /// One flower against one drop: the shared body of both pickup passes.
    /// `playerRealm` is the flower's map, which the drop must be on too.
    /// `reachSq` is the flower's whole reach, magnet included; `baseReachSq`
    /// what it reaches without one, which is all a drop younger than its
    /// magnetReadyAtMillis answers to.
    /// Try to collect the drop.
    /// Time O(T + bytes + items * claims), space O(S + bytes) (amortized).
    void tryCollect(World& world, Entity player, Vec2 playerPosition, Realm playerRealm, double reachSq,
                    double baseReachSq, Entity candidate, CommandBuffer& commands, EventQueue& events);
    /// Per-tick item maintenance, in the reference's order: wall push, bounds,
    /// expiry. The push is not a nicety -- nothing resolves the spawn scatter.
    /// Maintain the drops.
    /// Time O(entities + drops + T), space O(S).
    void maintainDrops(double dt, CommandBuffer& commands);
    // Award the deaths.
    // Time O(entities * items + T), space O(entities + S).
    void awardDeaths(World& world, const ContentRegistry& content, Rng& rng, EventQueue& events);
    bool countApexKill();
    net::ConnectionId lootOwner(const World& world, Entity body) const;
    /// Index into eligible_, with one chance per player on this kill.
    std::optional<std::uint32_t> pickDungeonKeyRecipient(const World& world, Rng& rng) const;
    // Award the universal.
    // Time O(T), space O(S) (including rollMobRewards() and placeOutcomes()).
    void awardUniversal(World& world, const ContentRegistry& content, Entity corpse,
                        std::uint16_t mobIndex, Vec2 at, Realm realm, Rng& rng, EventQueue& events);
    /// Shared table, rarity, bonus and orb rules for normal mobs and events.
    /// Roll for the mob rewards.
    /// Time O(n^3 + T), space O(bytes + S) (amortized).
    void rollMobRewards(World&, const ContentRegistry&, std::uint16_t mobIndex, Rarity mobRarity,
                        int copies, double dropShare, double crownChance, Rng&,
                        bool universalEvent = false);
    /// Set around placeOutcomes while the loot is an Eternal's or Apex's.
    bool placingBossLoot_ = false;
    // Place the rolled drops or credit them directly.
    // Time O(drops^2 + T), space O(drops + S) (including repeated claimant scans and awards).
    void placeOutcomes(World& world, Vec2 at, Realm realm, Rng& rng, EventQueue& events);
    /// One copy of `petal` at `rarity` straight into `player`'s bag, with the
    /// pickup cue its client counts and animates: the share of a flower that
    /// could not see the corpse when it fell (see awardDeaths).
    /// Credit the directly.
    /// Time O(T), space O(S).
    void creditDirectly(World& world, Entity player, std::uint16_t petal, Rarity rarity,
                        Realm sourceRealm, EventQueue& events);
    /// One full pass of a mob's table into `selected_`. The caller picks
    /// which table: the authored rows for a common mob, the merged one for
    /// every mob above it. The mob's egg rolls once in either table.
    /// Roll for the table.
    /// Time O(entries), space O(1) (amortized).
    void rollTable(const std::vector<DropTables::Entry>& table, Rarity mobRarity, Rng& rng);
    /// Which row of `selected_` is the kill's graded drop, drawn by featuredWeight().
    /// Only meaningful above uncommon, where one item per kill is graded and
    /// the rest are chaff; below that every row is graded.
    /// Pick the featured.
    /// Time O(entries + items), space O(1).
    std::size_t pickFeatured(Rng& rng) const;

    World* boundWorld_ = nullptr;
    int apexKillsSinceKey_ = 0;
    /// The clock run() was last handed: what a drop's magnetReadyAtMillis is
    /// stamped from and checked against.
    double nowMillis_ = 0.0;
    /// Resolved from the active content each tick; Sacrifice only uses body reach.
    std::uint16_t sacrificeIndex_ = kNoPetal;
    std::optional<Query<PlayerTag, Transform, PlayerModifiers>> collectors_;
    std::optional<Query<DropTag, Transform, Lifetime, DropItem>> drops_;
    std::optional<Query<MobTag, Dead, MobType, Transform>> corpses_;

    DropTables tables_;
    std::vector<Pickup> pickups_;

    /// Reused every tick so the steady state does not allocate.
    std::vector<Entity> candidates_;
    std::vector<Entity> expired_;
    std::vector<Entity> fresh_;
    std::vector<Entity> corpseList_;
    std::vector<Bounty::Share> ranked_;
    std::vector<Entity> eligible_;
    /// One item one flower's roll of a kill came out as. `who` indexes
    /// eligible_.
    struct RolledDrop {
        std::uint16_t petal = kNoPetal;
        Rarity rarity = Rarity::Common;
        std::uint32_t who = 0;
    };
    /// Every eligible flower's roll of the corpse in hand.
    std::vector<RolledDrop> outcomes_;
    /// The flowers sharing one placed drop: those whose rolls agreed.
    std::vector<Entity> claimants_;
    /// Those of claimants_ with the corpse on screen, who get the drop on
    /// the ground.
    std::vector<Entity> onScreen_;
    std::vector<const DropTables::Entry*> selected_;
};

} // namespace flix
