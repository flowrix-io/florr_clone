#pragma once
// Per-client snapshot construction.
//
// Each client sees only what is near it, and is told about an entity in three
// stages: a SPAWN record carrying the immutable facts (kind, type, rarity,
// name), then per-tick UPDATE records carrying only the fields that changed,
// then a REMOVE when it leaves view or dies.
//
// Removals are derived, not evented: every tick the replicator diffs what the
// client is believed to know against what is actually in view. There is no
// one-shot "this entity went away" message that can be dropped and leave a
// permanent ghost -- the diff regenerates the removal for as long as the
// discrepancy exists.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "shared/ecs/components/player.h"
#include "shared/ecs/world.h"
#include "shared/net/bytebuffer.h"
#include "shared/net/protocol.h"

namespace flix {

/// Allocates the ids entities are known by on the wire.
///
/// Separate from Entity because Entity encodes a slot that gets recycled: a
/// client that has not yet processed a removal would otherwise apply an update
/// meant for a brand-new entity to the corpse of the old one. Net ids are
/// monotonic and never reused within a server's lifetime.
class NetIdAllocator {
  public:
    // Get the next value.
    // Time O(1), space O(1).
    std::uint32_t next() { return ++counter_; }
    /// Counts on from `base`. Two servers of a sharded game must never hand
    /// out one id between them: a client's chat bubbles name a flower by it
    /// whichever server that flower is on.
    /// Identify the source of the start.
    /// Time O(1), space O(1).
    void startFrom(std::uint32_t base) { counter_ = base; }

  private:
    std::uint32_t counter_ = 0;
};

// The last player appearance sent to a viewer. Strings go on the wire in
// full, but the change check only needs their hashes.
struct PlayerAppearance {
    std::uint32_t renderFlags = PlayerRenderNone;
    std::uint32_t arenaScore = 0;
    std::uint32_t skinHash = 0;
    std::uint32_t guildTagHash = 0;
    std::uint16_t equipFlags = EquipNone;
    std::uint16_t level = 1;
    std::uint16_t disguiseMob = PlayerVisuals::kNoDisguise;
    std::uint8_t faceFlags = FaceNone;
    Rarity bestRarity = Rarity::Common;
    Rarity disguiseRarity = Rarity::Common;
    std::uint8_t nameStyle = 0;
    std::uint8_t shield = 0; // fraction of max health, in 255ths

    // Get the fields.
    // Time O(1), space O(1).
    auto fields() const {
        return std::tie(renderFlags, arenaScore, skinHash, guildTagHash, equipFlags, level, disguiseMob,
                        faceFlags, bestRarity, disguiseRarity, nameStyle, shield);
    }
    // Check whether the player appearance values differ.
    // Time O(1), space O(1).
    bool operator!=(const PlayerAppearance& other) const { return fields() != other.fields(); }
};

/// What one client is believed to already know.
class ClientView {
  public:
    /// The last values sent for one entity, so the next tick can send only
    /// what actually changed.
    struct Tracked {
        Vec2 position;
        double angle = 0;
        /// The last health fraction SENT, and -1 until one has been.
        ///
        /// Held as the value quantized at its wire width
        /// (net::quantizeHealthFraction) -- exactly what the client decodes --
        /// and compared for exact equality against the next one, so anything a
        /// hit changes about a mob's pool that survives the wire is a change the
        /// client must see. A threshold here used to be the bug -- at 1/255 a
        /// petal taking a millionth of an apex mob read as "unchanged" and the
        /// bar sat still through the whole fight.
        double healthFraction = -1;
        double radius = -1;
        net::EntityStateBits state = UINT16_MAX;
        // Only players need a slot. All other entities share the same sentinel.
        std::uint32_t playerSlot = UINT32_MAX;
    };

    /// What this client is believed to hold, sorted by net id -- the order
    /// the snapshot names entities in -- so a build is one merge walk over it
    /// and the in-view list rather than a hash lookup per entity per viewer.
    struct Entry {
        std::uint32_t netId;
        Tracked value;
    };
    std::vector<Entry> tracked;
    std::vector<PlayerAppearance> players;

    /// The tracked entry for `netId`, or null.
    /// Find the matching entry in the client view.
    /// Time O(log tracked), space O(1).
    const Tracked* find(std::uint32_t netId) const {
        const auto it =
            std::lower_bound(tracked.begin(), tracked.end(), netId,
                             // Compare tracked by network ID.
                             // Callback time O(1), space O(1).
                             [](const Entry& entry, std::uint32_t id) { return entry.netId < id; });
        return it != tracked.end() && it->netId == netId ? &it->value : nullptr;
    }

    /// The viewer's own figures as last sent (net::SelfFields), at the width
    /// they went out in. Meaningless until `selfSent`.
    struct SelfSent {
        float health = 0, maxHealth = 0;
        float mana = 0, maxMana = 0;
        float petalSpinFraction = 1, petalSpinRate = 0;
        double totalXp = 0;
        std::uint16_t level = 0;
        double stars = 0;
    };
    SelfSent self;
    bool selfSent = false;

    /// Cleared when the client re-joins, so a fresh session re-learns the world
    /// rather than inheriting a stale belief about it.
    /// Reset the client view.
    /// Time O(tracked), space O(1).
    void reset() {
        tracked.clear();
        players.clear();
        selfSent = false;
    }
};

/// Quantisation thresholds below which a field is considered unchanged.
///
/// These are the whole reason a snapshot is small. A mob drifting a hundredth
/// of a unit does not need eight bytes spent on it, and no player can see the
/// difference. Set them just under what a pixel represents at normal zoom.
/// Health is deliberately absent: it is compared exactly (see
/// ClientView::Tracked::healthFraction) rather than against a threshold,
/// because a mob's bar is read as a proportion of a pool that spans nine
/// orders of magnitude across the tier ladder, and any fixed fraction of it is
/// enormous at the top.
struct ReplicationTolerances {
    double position = 0.05; ///< world units
    double angle = 0.01;    ///< radians, ~0.6 degrees
    double radius = 0.05;
};

/// One transient thing that happened this tick, for effects the client plays
/// without the server streaming per-frame animation state.
struct WireEvent {
    net::EventKind kind = net::EventKind::Damage;
    std::uint32_t netId = 0;
    std::uint32_t otherNetId = 0;
    double amount = 0;
    Vec2 position;
    /// The space `position` is in. A positional event is only sent to viewers
    /// in the same realm: a damage number in the maze means nothing to a
    /// flower in the overworld whose window happens to cover the same numbers.
    Realm realm = Realm::Overworld;
    double radius = 0;
    std::uint8_t flag = 0;

    /// Damage only, and never on the wire as such: the flower the hit is
    /// credited to (CombatSystem::creditedPlayer) and its connection, 0 for a
    /// bot. The replicator turns them into net::DamageByViewer for the one
    /// viewer they belong to -- by connection as well as by body, so a hit
    /// from the parked half of a split still reads as the splitter's own.
    Entity dealtBy = NULL_ENTITY;
    net::ConnectionId dealtByConnection = 0;

    /// Damage only, and never on the wire: the body `netId` names. A
    /// squadmate's hits reach the viewer however far away they land, as the
    /// squadmate itself does (Replicator::Frame::alwaysVisible), so the party
    /// HUD's avatar flashes with every one of them.
    Entity struck = NULL_ENTITY;

    /// Damage only, and never on the wire as such: the flower whose loadout
    /// slot `wornSlot` holds the struck petal, NULL_ENTITY for anything that
    /// is not a worn petal. That flower's bar flashes the slot's tile, so on
    /// ITS wire `otherNetId` is written as 1 + `wornSlot` (see
    /// net::DamageFlashOnly), and the hit reaches it wherever the petal is.
    Entity wornBy = NULL_ENTITY;
    std::uint8_t wornSlot = 0;
    /// Sent to `wornBy` alone: the blow that broke the petal, which leaves
    /// nothing in the world to flash but the tile it leaves behind.
    bool wearerOnly = false;

    /// Lightning only: where each bolt ends, in world space. Empty for every
    /// other kind, and the only variable-length thing on the event wire.
    std::vector<Vec2> points;

    /// Only clients in the same realm whose streamed box contains `position`
    /// are sent the event; every EventQueue factory sets it. A damage number
    /// on the far side of the map is bytes nobody will see.
    bool positional = false;
    /// Encounter captions reach the whole realm, not only the viewport.
    bool realmWide = false;
};

/// Collects the tick's events, then hands each client the ones it can see.
class EventQueue {
  public:
    // Clear the event queue.
    // Time O(events), space O(1).
    void clear() { events_.clear(); }

    /// `flags` is a net::DamageEventFlags mask. Poison is called out on the
    /// wire because the client colours and offsets a tick differently from a
    /// petal hit, and only the server knows which one landed. `dealtBy` and
    /// `dealtByConnection` name the flower behind the hit, if any; see
    /// WireEvent::dealtBy. `share` is what the hit took as a fraction of the
    /// victim's max health, which is how bright the client flashes it.
    /// `struck` is the body `netId` names; see WireEvent::struck. Returns the
    /// event, for the fields only some hits carry (WireEvent::wornBy).
    /// Get the damage.
    /// Time O(1), space O(1) (amortized).
    WireEvent& damage(std::uint32_t netId, double amount, Vec2 at, Realm realm, std::uint8_t flags = 0,
                      Entity dealtBy = NULL_ENTITY, net::ConnectionId dealtByConnection = 0,
                      double share = 0, Entity struck = NULL_ENTITY) {
        WireEvent e;
        e.kind = net::EventKind::Damage;
        e.netId = netId;
        e.amount = amount;
        // A Damage event has no reach, so its radius slot carries the share
        // (see net::EventKind::Damage).
        e.radius = share;
        e.position = at;
        e.realm = realm;
        e.flag = flags;
        e.dealtBy = dealtBy;
        e.dealtByConnection = dealtByConnection;
        e.struck = struck;
        e.positional = true;
        events_.push_back(e);
        return events_.back();
    }

    // Build the killed.
    // Time O(1), space O(1) (amortized).
    void killed(std::uint32_t netId, Vec2 at, Realm realm) {
        WireEvent e;
        e.kind = net::EventKind::Killed;
        e.netId = netId;
        e.position = at;
        e.realm = realm;
        e.positional = true;
        events_.push_back(e);
    }

    /// `petalIndex` and `rarity` are the drop's LOOK, carried so the client can
    /// play the pickup for an item it never held: magnetism is a pickup radius,
    /// and loot that lands inside it is collected on the tick it spawned --
    /// before any snapshot has carried the entity. See net::EventKind::PickedUp.
    /// Update the picked up.
    /// Time O(1), space O(1) (amortized).
    void pickedUp(std::uint32_t dropNetId, std::uint32_t byNetId, Vec2 at, Realm realm,
                  std::uint16_t petalIndex, Rarity rarity) {
        WireEvent e;
        e.kind = net::EventKind::PickedUp;
        e.netId = dropNetId;
        e.otherNetId = byNetId;
        e.amount = static_cast<double>(petalIndex);
        e.flag = static_cast<std::uint8_t>(rarityIndex(rarity));
        e.position = at;
        e.realm = realm;
        e.positional = true;
        events_.push_back(e);
    }

    /// A petal's blast: `radius` is its reach, which is what the client
    /// throws the smoke and sparks out to. See net::EventKind::Explosion.
    /// `by` and `byConnection` name the flower whose bomb it was, if any.
    /// Build the explosion.
    /// Time O(1), space O(1) (amortized).
    void explosion(Vec2 at, double radius, Realm realm, Entity by = NULL_ENTITY,
                   net::ConnectionId byConnection = 0) {
        WireEvent e;
        e.kind = net::EventKind::Explosion;
        e.position = at;
        e.radius = radius;
        e.realm = realm;
        e.dealtBy = by;
        e.dealtByConnection = byConnection;
        e.positional = true;
        events_.push_back(e);
    }

    /// `targets` is where the bolts end -- whatever the strike hit, read
    /// before the damage lands -- and the strike is drawn to the
    /// net::kMaxLightningTargets of them nearest `at` when there are more than
    /// fit. Nearest, not first: a plain truncation would take whatever order
    /// the archetypes happen to hold, which is a direction rather than a disc
    /// -- the browser build shipped that bug, and every bolt in a dense pile
    /// fanned the same way. Only the drawing is trimmed; what the strike
    /// damages is the caller's own list. `flag` rides the event's flag byte:
    /// net::DamageGlitch draws the bolts green.
    /// Build the lightning.
    /// Time O(targets log targets), space O(log targets) (amortized).
    /// `by` is the flower whose strike it was, for "Hide Other Players'
    /// Petals" (net::ExplosionForeign rides a Lightning event too).
    void lightning(Vec2 at, double radius, Realm realm, std::vector<Vec2> targets,
                   std::uint8_t flag = 0, Entity by = NULL_ENTITY,
                   net::ConnectionId byConnection = 0) {
        if (targets.size() > net::kMaxLightningTargets) {
            const auto cap = static_cast<std::ptrdiff_t>(net::kMaxLightningTargets);
            std::partial_sort(
                targets.begin(), targets.begin() + cap, targets.end(),
                // Compare targets by distance from the viewer.
                // Callback time O(1), space O(1).
                [at](const Vec2& a, const Vec2& b) { return distanceSq(a, at) < distanceSq(b, at); });
            targets.resize(net::kMaxLightningTargets);
        }
        WireEvent e;
        e.kind = net::EventKind::Lightning;
        e.position = at;
        e.radius = radius;
        e.flag = flag;
        e.dealtBy = by;
        e.dealtByConnection = byConnection;
        e.realm = realm;
        e.points = std::move(targets);
        e.positional = true;
        events_.push_back(std::move(e));
    }

    void jellyfishWave(Vec2 at, double bellRadius, Realm realm, double nowMillis) {
        WireEvent e;
        e.kind = net::EventKind::JellyfishWave;
        e.position = at;
        e.radius = bellRadius;
        e.realm = realm;
        e.amount = nowMillis;
        e.positional = true;
        events_.push_back(e);
    }

    // Update the universal phase.
    // Time O(1), space O(1) (amortized).
    void universalPhase(std::uint32_t netId, Vec2 at, Realm realm, std::uint8_t phase,
                        double waveRadius) {
        if (phase > 4) return;
        WireEvent e;
        e.kind = net::EventKind::UniversalPhase;
        e.netId = netId;
        e.position = at;
        e.realm = realm;
        e.flag = phase;
        e.radius = waveRadius;
        e.positional = true;
        e.realmWide = true;
        events_.push_back(std::move(e));
    }

    // Get the events.
    // Time O(1), space O(1).
    const std::vector<WireEvent>& events() const { return events_; }

  private:
    std::vector<WireEvent> events_;
};

// Strings are borrowed only while the current snapshot is being written.
struct PlayerVisualState : PlayerAppearance {
    const std::string* equippedSkinId = nullptr;
    /// Borrowed likewise. Null is "in no guild".
    const std::string* guildTag = nullptr;
};

/// The id a visual state names, or "" when it names none.
/// Get the skin ID.
/// Time O(1), space O(1).
inline const std::string& skinIdOf(const PlayerVisualState& visuals) {
    static const std::string none;
    return visuals.equippedSkinId ? *visuals.equippedSkinId : none;
}

/// The guild tag a visual state carries, or "" when it carries none.
/// Get the guild tag.
/// Time O(1), space O(1).
inline const std::string& guildTagOf(const PlayerVisualState& visuals) {
    static const std::string none;
    return visuals.guildTag ? *visuals.guildTag : none;
}

/// Builds the Snapshot message for one client.
class Replicator {
  public:
    /// Everything the snapshot needs that is not in the world.
    struct Frame {
        std::uint32_t tick = 0;
        /// Counts SNAPSHOTS, not ticks: the wire runs slower than the
        /// simulation and on its own clock, so a cadence expressed in ticks
        /// would land unevenly on the frames that actually go out.
        std::uint32_t snapshotIndex = 0;
        double nowMillis = 0;
        /// Added to nowMillis for the stamp on the wire, which is when the bodies
        /// were moved to rather than when that was: GameServer::motionLeadMillis_.
        double motionLeadMillis = 0;
        const EventQueue* events = nullptr;
        /// This client's own pickup cues from snapshots it was not sent, because
        /// its connection was backed up (GameServer::replicate). Each is an item
        /// already in the viewer's bag. Without this cue the client never counts
        /// it in "Collected this run" and never plays its flight, so the drop
        /// just vanishes on the next snapshot that does go out. They are written
        /// ahead of this tick's events and are not culled to the view. Null
        /// when there are none.
        const std::vector<WireEvent>* heldEvents = nullptr;
        /// Bodies streamed to this client however far away they are.
        ///
        /// The viewer's squadmates, and nothing else: the reference's own
        /// visibility test lets a squad member through the viewport box, which
        /// is what makes the party HUD and the pink minimap dots work at a
        /// distance. Null when the viewer squads alone, which is the ordinary
        /// case and costs the gather nothing.
        const std::vector<Entity>* alwaysVisible = nullptr;
        /// The window to cull to, when it is not the viewer body's own claim
        /// (PlayerLocation::viewport). Set for an admin steering another
        /// player's flower: the stream is built around THAT flower, but in the
        /// box the admin's own client reported -- the steered player's claim is
        /// their own screen's, and it keeps culling their own stream.
        std::optional<Vec2> viewport;
        /// The middle of that window, measured from the viewer's body: where
        /// the client's camera is (Terrain::cameraCentre).
        Vec2 viewOffset;
        /// The viewer is a moderator or admin, and is sent the flowers of
        /// moderators under "/mod invis" (drawn see-through). Everyone else is
        /// sent nothing of them, so no modified client can show them.
        bool seesModInvisible = false;
    };

    /// Appends a complete Snapshot payload (message id included) to `out`.
    ///
    /// `viewer` must be a live player entity. `view` is mutated to record what
    /// this snapshot told the client.
    /// Build a snapshot for one viewer.
    /// Time O(cells + candidates + tracked + events + bytes + T), space O(candidates + tracked + bytes + S).
    /// Per viewer, including visibility checks.
    void build(World& world, Entity viewer, ClientView& view, const Frame& frame, ByteWriter& out);

    /// Brackets one snapshot pass -- the builds for every client on the same
    /// tick -- so the world's replicated entities are listed once for all of
    /// them instead of once per client. Between the two the world must not
    /// change: nothing a build does touches it. A build outside a pass lists
    /// them itself, through the same code.
    /// Prepare the world for this round of snapshots.
    /// Time O(entities + cells), space O(entities + cells).
    /// Sorting takes O(entities log entities) at 2^24 rows or more.
    void beginPass(World& world, double nowMillis);
    // End the pass.
    // Time O(1), space O(1).
    void endPass() { passIndexed_ = false; }

    ReplicationTolerances tolerances;

    /// Per-AXIS half-extent of the replicated region, as a multiple of the
    /// client's own reported viewport.
    ///
    /// Two decisions live in this one number. It is a RECTANGLE rather than a
    /// circle, because the screen is one and a radius that covers the corners
    /// over-serves the edges; and it is two viewports rather than half of one,
    /// because the reference streams a box four screens wide so an entity is
    /// known long before it is drawn. Anything tighter pops mobs in at the
    /// screen edge as soon as the player zooms out or enlarges the window.
    ///
    /// Exact up to the default screen. On a bigger one (a camera petal) the
    /// margin past the drawn half stops growing at the default screen's, so
    /// the box is everything drawn plus the same distance a default screen
    /// gets. Without that cap, eternal antennae's tenfold view would stream the
    /// whole map.
    double viewportReach = 2.0;

    /// How far out an entity still gets an update EVERY snapshot, as a
    /// multiple of the viewport per axis.
    ///
    /// The streamed box is four screens across (viewportReach above), and the
    /// screen inside it is one -- so fifteen sixteenths of everything streamed
    /// is, at any moment, being described to a client that is not drawing it.
    /// Those entities are streamed so they are KNOWN before they are drawn,
    /// which is a statement about existence, not about being current to the
    /// tick: a mob two screens away can be a tenth of a second stale without a
    /// single pixel being wrong.
    ///
    /// The viewport a client reports is the world rectangle it DRAWS -- it
    /// divides by its own zoom before sending, so a wide loadout lens widens
    /// this box rather than seeing past it. The drawn rectangle is therefore
    /// 0.5 of it per axis, and 0.75 leaves a quarter-screen margin all round:
    /// 640 world units at 1440p, which the fastest thing in the game takes two
    /// seconds to cross and the far band is never more than a fifth of a
    /// second stale. Nothing reaches the drawn edge without having been at
    /// full rate for a long while first. That holds because the box is tested
    /// against the edge of an entity's body, not its centre: a big mob is
    /// wider than the margin. Its margin is capped the same way viewportReach's
    /// is, and the drawn half is never capped.
    double nearReach = 0.75;

    /// One snapshot in this many carries the far band. Staggered by net id, so
    /// the band's cost is spread evenly over the snapshots rather than landing
    /// on every fourth one as a spike. Four at 20 snapshots a second is the
    /// far band at 5 Hz.
    int farSnapshotStride = 4;

    /// Ceiling on entities in one snapshot.
    ///
    /// A frame-size backstop, NOT a cull rule: the reference caps nothing, and
    /// this sits far above what a four-screen box ever holds, so the nearest-
    /// wins tiebreak below should never actually fire in play. It exists only
    /// so a pathological world cannot ask the server to build a frame past the
    /// transport's limit.
    std::size_t maxEntities = 8000;

  private:
    struct Candidate {
        Entity entity;
        std::uint32_t netId;
        double distanceSq;
        /// Where the entity sits in index_, so its Facts are found without a
        /// lookup.
        std::uint32_t at;
    };

    /// One replicated entity, as the gather reads it: everything the in-view
    /// test needs without a component lookup. Sorted by realm, then net id,
    /// so a client scans only its own realm's run, and that run is already in
    /// the net id order the snapshot is written in.
    struct Indexed {
        Entity entity;
        Vec2 position;
        std::uint32_t netId;
        Realm realm;
        bool drop;                   ///< carries a DropItem, whose claims are per viewer
        bool market;                 ///< a market NPC, streamed from any distance
        bool modInvisible = false;   ///< a "/mod invis" flower: sent only to staff and itself
        double bodyReach = 0.0; ///< an apex, a Universal or a scaled mob: seen by its edge, not its centre
    };
    // Index the entities that can appear in snapshots.
    // Time O(entities + cells), space O(entities + cells).
    // Sorting takes O(entities log entities) at 2^24 rows or more.
    void indexWorld(World& world, double nowMillis);

    /// What an update or spawn record says about an entity that does not
    /// depend on who is looking: the same for every viewer in a pass. Worked
    /// out the first time any viewer of the pass needs it -- rather than once
    /// per viewer, which with a crowd of flowers in one place was most of the
    /// pass -- and never for an entity nobody sees. Parallel to index_.
    struct Facts {
        bool ready = false;
        bool hasHealth = false;
        bool healthWide = false;
        bool hasBody = false;
        net::EntityKind kind = net::EntityKind::Mob;
        net::EntityStateBits state = 0;
        double angle = 0;
        double radius = 10;        ///< replicatedRadius: what a spawn says
        double bodyRadius = 0;     ///< the Body's, when hasBody: what an update compares
        double healthFraction = 1; ///< raw, as written
        double healthSent = -1;    ///< quantized at its width, as compared
        std::uint32_t playerSlot = UINT32_MAX;
    };
    // Look up cached entity details.
    // Time O(slots + bytes), space O(1) (constant on a cache hit).
    const Facts& factsOf(World& world, std::uint32_t at);

    /// What a SPAWN record says about an entity that does not depend on who
    /// is looking, beside Facts and worked out the same way: the first time
    /// any viewer of the pass spawns it. A spawn used to look every one of
    /// these up again per viewer, and in a crowd every viewer spawns the same
    /// fresh volleys of shots each snapshot.
    struct SpawnFacts {
        bool ready = false;
        net::EntityKind kind = net::EntityKind::Mob;
        std::uint16_t typeIndex = 0;
        Rarity rarity = Rarity::Common;
        std::uint8_t spawnFlags = 0;
        /// ownershipFlags' inputs: whether anyone owns it, the player who
        /// does, SpawnIsPet when a pet fired it, and that player's connection.
        bool owned = false;
        Entity ownerPlayer = NULL_ENTITY;
        std::uint8_t ownerFlags = 0;
        bool ownerHasAccount = false;
        net::ConnectionId ownerConnection = 0;
        /// The entity's own name, or null for none (SpawnHasName). Borrowed
        /// from its PlayerAccount, which nothing changes during a pass.
        const std::string* username = nullptr;
        /// A flower's account name (PlayerAccount::handle), or null for none.
        const std::string* handle = nullptr;
        /// A petal's flower or a ring seed's mob, by net id; 0 for none.
        std::uint32_t petalOwnerNetId = 0;
        /// An NPC's recipe.
        std::uint8_t npcRecipe = 0;
    };
    // Look up the details sent when an entity first appears.
    // Time O(1), space O(1).
    const SpawnFacts& spawnFactsOf(World& world, std::uint32_t at);
    std::vector<SpawnFacts> spawnFacts_;

    std::vector<Indexed> index_;

    /// index_ filed by where each entry stands, so a build reads the cells
    /// its view box covers instead of its whole realm: the realm's entries,
    /// tested one by one for every viewer, were most of a snapshot's cost on
    /// a full map. Each realm's run is bucketed over its own bounding box, in
    /// compressed rows: cell `c`'s entries are cellItems_[cellStart_[c] ..
    /// cellStart_[c + 1]), in index order. Rebuilt with the index.
    struct RealmCells {
        bool filed = false;
        double originX = 0, originY = 0;
        double size = 0;
        int cols = 0, rows = 0;
        std::uint32_t firstCell = 0;
    };
    // Group indexed entities by spatial cell.
    // Time O(entities + cells), space O(entities + cells).
    void fileIndex();
    std::vector<RealmCells> realmCells_;
    std::vector<std::uint32_t> cellStart_;
    std::vector<std::uint32_t> cellItems_;
    /// Entries a build of their realm always looks at: a position no cell can
    /// hold (not a sane number), and the market NPCs, streamed from any
    /// distance.
    std::vector<std::uint32_t> looseItems_;
    /// fileIndex's scratch, and a build's list of what it gathered.
    std::vector<std::uint32_t> itemCell_;
    std::vector<std::uint32_t> gathered_;
    /// indexWorld()'s sort scratch, kept for its capacity.
    std::vector<std::uint64_t> sortKeys_;
    std::vector<std::uint64_t> keyScratch_;
    std::vector<Indexed> sorted_;
    std::vector<Facts> facts_;
    std::vector<PlayerVisualState> playerVisuals_;
    double indexedAtMillis_ = 0;
    bool passIndexed_ = false;
    std::vector<Candidate> candidates_;
    std::vector<std::uint32_t> removals_;
    /// The view's next tracked list, built beside the old one and swapped in.
    std::vector<ClientView::Entry> nextTracked_;
    std::vector<PlayerAppearance> nextPlayers_;
};

/// Derives the EntityState bits the client draws from. Called once per
/// replicated entity per tick.
/// Compute the entity state.
/// Time O(1), space O(1).
net::EntityStateBits computeEntityState(World& world, Entity e, double nowMillis);

// Compute the player visuals.
// Time O(1), space O(1).
PlayerVisualState computePlayerVisuals(World& world, Entity e, double nowMillis);

} // namespace flix
