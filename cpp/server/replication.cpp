// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/replication.h"
#include "server/systems/observers.h"

#include <algorithm>
#include <cmath>

#include "server/systems/combat.h"
#include "server/systems/petals.h"
#include "shared/core/integer_sort.h"
#include "shared/ecs/components/drop.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/projectile.h"
#include "shared/ecs/components/replication.h"
#include "shared/game/constants.h"

namespace flix {

namespace {

/// A position as the client decodes it from ByteWriter::position: the double
/// itself. What Tracked holds, so that a FieldPositionDelta is measured from
/// the very value the client will add it to.
/// Get the wire position.
/// Time O(1), space O(1).
Vec2 wirePosition(Vec2 p) {
    return p;
}

// Most changes in facing already fall inside this range.
// Wrap the angle fast.
// Time O(1), space O(1).
inline double wrapAngleFast(double a) {
    if (a > -kPi && a <= kPi) return a;
    return wrapAngle(a);
}

// Hash the bytes of a string.
// Time O(bytes), space O(1).
std::uint32_t stringHash(const std::string& id) {
    std::uint32_t h = 2166136261u;
    for (const char c : id) {
        h ^= static_cast<std::uint8_t>(c);
        h *= 16777619u;
    }
    return h;
}

// Write the player visuals.
// Time O(bytes), space O(bytes) (including the packet).
void writePlayerVisuals(ByteWriter& out, const PlayerVisualState& visuals) {
    out.u8(visuals.faceFlags);
    out.u16(visuals.equipFlags);
    out.u32(visuals.renderFlags);
    out.u16(visuals.level);
    out.u8(static_cast<std::uint8_t>(visuals.bestRarity));
    out.u32(visuals.arenaScore);
    out.u8(visuals.shield);
    out.u16(visuals.disguiseMob);
    out.u8(static_cast<std::uint8_t>(visuals.disguiseRarity));
    out.str(skinIdOf(visuals));
    out.str(guildTagOf(visuals));
    out.u8(visuals.nameStyle);
}

/// The radius an entity is described at: its body's, or 10 for one without.
///
/// A web and a uranium cloud are the exceptions. Neither has a body -- each is
/// a patch of ground, not a thing -- and each is drawn at the reach of its
/// field (gardn's RenderWeb.cc scales the art by `ent.radius / 10`; the cloud
/// fades out to its rim), so that is what they are sent at. The other fields
/// keep the 10: a pollen puff's disc is the grain lying on the ground, not the
/// reach of its dust.
/// Calculate the replicated radius.
/// Time O(1), space O(1).
double replicatedRadius(World& world, Entity e) {
    if (const Body* body = world.tryGet<Body>(e)) return body->radius;
    // A sacrifice's star, which is twice the mob it summons.
    if (const SacrificeRitual* ritual = world.tryGet<SacrificeRitual>(e)) return ritual->radius;
    // An opened tomb, at the size the tomb was drawn.
    if (const MobRemains* remains = world.tryGet<MobRemains>(e)) return remains->radius;
    if (const GroundEffect* effect = world.tryGet<GroundEffect>(e)) {
        if ((effect->kind == GroundEffectKind::Web ||
             effect->kind == GroundEffectKind::ElectricWeb ||
             effect->kind == GroundEffectKind::Radiation) &&
            effect->radius > 0.0) {
            return effect->radius;
        }
    }
    return 10.0;
}

/// The facing an entity is described at: its transform's, except for a
/// flower's petal, which is sent the way its INSTANCE faces. That is the same
/// number for every petal but a clump's grain, whose transform holds the
/// clump's shared ring bearing while the grain itself faces out along its own
/// sub-bearing -- and the client needs the latter to turn a stinger's grains
/// in towards the middle of their clump.
/// Calculate the replicated angle.
/// Time O(1), space O(1).
double replicatedAngle(World& world, Entity e, const Transform& transform) {
    if (const PetalInstance* instance = world.tryGet<PetalInstance>(e)) {
        return instance->facingAngle;
    }
    return transform.angle;
}

} // namespace

// Compute the entity state.
// Time O(1), space O(1).
net::EntityStateBits computeEntityState(World& world, Entity e, double nowMillis) {
    net::EntityStateBits state = 0;

    if (const Health* health = world.tryGet<Health>(e)) {
        if (nowMillis < health->flashUntilMillis) state |= net::StateHurt;
        if (nowMillis < health->invulnerableUntilMillis) state |= net::StateInvulnerable;
    }
    if (const Afflictions* afflictions = world.tryGet<Afflictions>(e)) {
        if (afflictions->poisoned(nowMillis)) state |= net::StatePoisoned;
        if (afflictions->slowed(nowMillis)) state |= net::StateSlowed;
    }
    if (const PlayerInput* input = world.tryGet<PlayerInput>(e)) {
        if (input->current.attacking()) state |= net::StateAttacking;
        if (input->current.defending()) state |= net::StateDefending;
    }
    const MobRingPetal* ringPetal = world.tryGet<MobRingPetal>(e);
    const MobType* mob = world.tryGet<MobType>(ringPetal ? ringPetal->mob : e);
    if (mob && mob->spawnOptions.invisible) {
        state |= net::StateMobInvisible;
    }
    if (mob) {
        const auto* clock = world.tryGet<LightningClock>(e);
        if (clock && clock->shakingTentacles(nowMillis)) state |= net::StateTentaclesShaking;
    }
    if (const MobAi* ai = world.tryGet<MobAi>(e)) {
        // A mending mob holds its target only to run from it, and a starfish
        // spinning as if it were hunting would say the opposite. So does a
        // digger on its last tenth.
        if (ai->target != NULL_ENTITY && !(ai->recoverPerSecond > 0.0) && !ai->fleeing) {
            state |= net::StateChasing;
        }
        if (nowMillis < ai->stingLoadedAtMillis) state |= net::StateUnloaded;
        if (ai->stingerSpinTick < 0) state |= net::StateStingShaking;
        if (ai->stingerSpinTick > 0 || ai->webSpinTicksLeft > 0) state |= net::StateMobSpinning;
        if (ai->disguised) state |= net::StateDisguised;
    }
    // On a pad and charging it -- which the pad a jump put the flower down on
    // is not, until the flower has stepped off it. A cooldown blocks the jump,
    // not the charge, so a flower back on that pad spins all the same.
    if (const TeleporterState* pads = world.tryGet<TeleporterState>(e)) {
        if (pads->charging()) state |= net::StatePadCharging;
    }
    if (world.has<Dead>(e)) state |= net::StateDead;
    // A sacrifice whose pentagram is drawn and whose mob is out. See
    // net::StateRitualComplete.
    if (const SacrificeRitual* ritual = world.tryGet<SacrificeRitual>(e)) {
        if (ritual->mob != NULL_ENTITY) state |= net::StateRitualComplete;
    }

    return state;
}

// Compute the player visuals.
// Time O(1), space O(1).
PlayerVisualState computePlayerVisuals(World& world, Entity e, double nowMillis) {
    PlayerVisualState out;
    if (!world.has<PlayerTag>(e)) return out;

    if (const PlayerVisuals* visuals = world.tryGet<PlayerVisuals>(e)) {
        out.faceFlags = visuals->faceFlags;
        out.equipFlags = visuals->equipFlags;
        out.renderFlags = visuals->renderFlags;
        // Borrowed, not copied; see PlayerVisualState::equippedSkinId.
        if (!visuals->equippedSkinId.empty()) out.equippedSkinId = &visuals->equippedSkinId;
        if (!visuals->guildTag.empty()) out.guildTag = &visuals->guildTag;
        out.nameStyle = visuals->nameStyle;
        if (visuals->glitched) out.renderFlags |= PlayerRenderGlitch;
        // Corruption is a FACE, not a skin: the flower that cracked a Flower
        // petal open turns on everyone, and the face is the only warning the
        // players around it get before its ring starts biting them.
        if (visuals->isCorrupted()) out.faceFlags |= FaceHasCorruption;
        if (visuals->corruptionHarmless) out.equipFlags |= EquipCorruptionHarmless;
        out.disguiseMob = visuals->disguiseMob;
        out.disguiseRarity = visuals->disguiseRarity;
    }
    if (const Afflictions* afflictions = world.tryGet<Afflictions>(e)) {
        if (afflictions->poisoned(nowMillis)) out.faceFlags |= FacePoisoned;
        // A dandelion's lockout, which the client washes the body toward white
        // for. Derived from the timer rather than stored on PlayerVisuals for
        // the reason poison is: the affliction expires on its own clock, and a
        // flag written when it landed would need a second writer to clear it.
        if (afflictions->healBlocked(nowMillis)) out.faceFlags |= FaceDandelioned;
    }
    if (const PlayerInput* input = world.tryGet<PlayerInput>(e)) {
        // The ring itself gives defend precedence when both keys are held, so
        // the face must make the same choice rather than advertising a lunge.
        if (input->current.defending())
            out.faceFlags |= FaceDefending;
        else if (input->current.attacking())
            out.faceFlags |= FaceAttacking;
    }
    if (world.has<Dead>(e)) out.faceFlags |= FaceDeadEyes;
    // A bandage's Undead, which everyone sees: the flower is wrapped in it.
    if (world.has<Undead>(e)) out.faceFlags |= FaceUndead;
    if (const PlayerProgress* progress = world.tryGet<PlayerProgress>(e)) {
        out.level = static_cast<std::uint16_t>(std::max(1, progress->level));
    }
    // Shell's shield, measured against the pool it is protecting: the bar the
    // client draws it on is the health bar, so max health is the only scale it
    // can be quantised against.
    if (const ShieldState* shield = world.tryGet<ShieldState>(e)) {
        const Health* health = world.tryGet<Health>(e);
        if (shield->active() && health != nullptr && health->max > 0) {
            out.shield = static_cast<std::uint8_t>(
                std::lround(clamp(shield->amount / health->max, 0.0, 1.0) * 255.0));
        }
    }
    if (const ArenaScore* arena = world.tryGet<ArenaScore>(e)) {
        out.arenaScore =
            static_cast<std::uint32_t>(clamp(arena->score, 0.0, static_cast<double>(0xFFFFFFFFu)));
    }
    if (const Loadout* loadout = world.tryGet<Loadout>(e)) {
        // The best rarity ANYWHERE in the loadout, empty slots ignored: the
        // level label under the flower is tinted with it, which is how a
        // passing flower advertises what it is carrying.
        for (const LoadoutSlot& slot : loadout->slots) {
            if (slot.empty()) continue;
            if (static_cast<int>(slot.rarity) > static_cast<int>(out.bestRarity)) {
                out.bestRarity = slot.rarity;
            }
        }
    }
    return out;
}

// Index the entities that can appear in snapshots.
// Time O(entities + cells), space O(entities + cells).
// Sorting takes O(entities log entities) at 2^24 rows or more.
void Replicator::indexWorld(World& world, double nowMillis) {
    index_.clear();
    Query<NetId, Replicated, Transform> replicated{world};
    // Collect matching replicated entities.
    // Callback time O(1), space O(1) (amortized).
    replicated.each([&](Entity e, NetId& id, Replicated& record, Transform& transform) {
        Indexed entry{e, transform.position, id.value, transform.realm, world.has<DropItem>(e), false};
        if (record.kind == net::EntityKind::Player) {
            const Afflictions* afflictions = world.tryGet<Afflictions>(e);
            entry.modInvisible = afflictions != nullptr && afflictions->modInvisible;
        }
        if (record.kind == net::EntityKind::Mob) {
            const MobType* mob = world.tryGet<MobType>(e);
            // An apex or a Universal can be wider than the streamed box, so
            // its centre leaves it while its body still fills the screen.
            // Few enough ever stand for every one to be tested by its edge.
            const bool wide = rarityIndex(record.rarity) >= rarityIndex(Rarity::Apex);
            if (wide || (mob && mob->spawnOptions.sizeScale > 1.0)) {
                const double visual = mob && mob->configIndex < content().mobCount()
                                          ? content().mob(mob->configIndex).visualScale
                                          : 1.0;
                // The quarter is what kDrawnReachPerRadius allows a body too.
                entry.bodyReach = replicatedRadius(world, e) * std::max(wide ? 1.25 : 1.0, visual);
            }
        }
        index_.push_back(entry);
    });
    // A realm's snapshot encodes gaps between consecutive net IDs. The low
    // three bytes hold the original row, already in order when we pack it.
    static_assert(kMaxRealms <= 256, "the realm takes the top byte of the key");
    if (index_.size() < (std::size_t{1} << 24)) {
        sortKeys_.resize(index_.size());
        for (std::size_t i = 0; i < index_.size(); ++i) {
            sortKeys_[i] = (static_cast<std::uint64_t>(index_[i].realm) << 56) |
                           (static_cast<std::uint64_t>(index_[i].netId) << 24) | i;
        }
        sortUnsigned<3>(sortKeys_, keyScratch_);
        sorted_.resize(index_.size());
        for (std::size_t i = 0; i < sortKeys_.size(); ++i) {
            sorted_[i] = index_[sortKeys_[i] & 0xFFFFFFu];
        }
        index_.swap(sorted_);
    } else {
        // Compare index by realm and network ID.
        // Callback time O(1), space O(1).
        std::sort(index_.begin(), index_.end(), [](const Indexed& a, const Indexed& b) {
            if (a.realm != b.realm) return static_cast<int>(a.realm) < static_cast<int>(b.realm);
            return a.netId < b.netId;
        });
    }
    facts_.assign(index_.size(), Facts{});
    playerVisuals_.clear();
    spawnFacts_.assign(index_.size(), SpawnFacts{});
    indexedAtMillis_ = nowMillis;
    fileIndex();
}

namespace {

/// The cell edge the index is filed at. A default screen's streamed box is a
/// few of them across, so a viewer reads a handful of cells, and an empty one
/// costs two loads.
constexpr double kIndexCellSize = 512.0;
/// The most cells one realm is filed over; past it the cells grow instead.
constexpr std::int64_t kMaxIndexCells = std::int64_t{1} << 18;
/// Coordinates past this are left out of the cells and looked at by every
/// build instead: no world is anywhere near it.
/// (An endless realm reaches about +-2.7e11: shared/game/generated_map.h.)
constexpr double kMaxFiledCoord = 1.0e12;
constexpr std::uint32_t kLooseCell = 0xFFFFFFFFu;

// Check whether the position fits the spatial index.
// Time O(1), space O(1).
bool fileable(Vec2 p) {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::fabs(p.x) <= kMaxFiledCoord &&
           std::fabs(p.y) <= kMaxFiledCoord;
}

} // namespace

// Group indexed entities by spatial cell.
// Time O(entities + cells), space O(entities + cells).
void Replicator::fileIndex() {
    realmCells_.assign(kMaxRealms, RealmCells{});
    looseItems_.clear();
    itemCell_.assign(index_.size(), kLooseCell);
    std::uint32_t cells = 0;
    for (std::size_t begin = 0; begin < index_.size();) {
        const Realm realm = index_[begin].realm;
        std::size_t end = begin;
        double minX = 0, minY = 0, maxX = 0, maxY = 0;
        bool any = false;
        for (; end < index_.size() && index_[end].realm == realm; ++end) {
            const Vec2 p = index_[end].position;
            if (index_[end].market || index_[end].bodyReach > 0.0 || !fileable(p)) continue;
            if (!any) {
                minX = maxX = p.x;
                minY = maxY = p.y;
                any = true;
            } else {
                minX = std::min(minX, p.x);
                maxX = std::max(maxX, p.x);
                minY = std::min(minY, p.y);
                maxY = std::max(maxY, p.y);
            }
        }
        RealmCells& grid = realmCells_[static_cast<std::size_t>(realm)];
        if (any) {
            double size = kIndexCellSize;
            std::int64_t cols = 0, rows = 0;
            for (;;) {
                cols = static_cast<std::int64_t>((maxX - minX) / size) + 1;
                rows = static_cast<std::int64_t>((maxY - minY) / size) + 1;
                if (cols * rows <= kMaxIndexCells) break;
                size *= 2.0;
            }
            grid.filed = true;
            grid.originX = minX;
            grid.originY = minY;
            grid.size = size;
            grid.cols = static_cast<int>(cols);
            grid.rows = static_cast<int>(rows);
            grid.firstCell = cells;
            cells += static_cast<std::uint32_t>(cols * rows);
        }
        for (std::size_t at = begin; at < end; ++at) {
            const Vec2 p = index_[at].position;
            if (index_[at].market || index_[at].bodyReach > 0.0 || !fileable(p)) {
                looseItems_.push_back(static_cast<std::uint32_t>(at));
                continue;
            }
            const int cx =
                std::clamp(static_cast<int>((p.x - grid.originX) / grid.size), 0, grid.cols - 1);
            const int cy =
                std::clamp(static_cast<int>((p.y - grid.originY) / grid.size), 0, grid.rows - 1);
            itemCell_[at] = grid.firstCell +
                            static_cast<std::uint32_t>(cy) * static_cast<std::uint32_t>(grid.cols) +
                            static_cast<std::uint32_t>(cx);
        }
        begin = end;
    }
    // A counting sort by cell, stable, so each cell lists its entries in
    // index order.
    cellStart_.assign(static_cast<std::size_t>(cells) + 1, 0);
    for (const std::uint32_t cell : itemCell_) {
        if (cell != kLooseCell) ++cellStart_[cell + 1];
    }
    for (std::size_t c = 1; c < cellStart_.size(); ++c)
        cellStart_[c] += cellStart_[c - 1];
    cellItems_.resize(cellStart_.back());
    gathered_.assign(cellStart_.begin(), cellStart_.end() - 1); // a write cursor per cell
    for (std::size_t at = 0; at < itemCell_.size(); ++at) {
        const std::uint32_t cell = itemCell_[at];
        if (cell != kLooseCell) cellItems_[gathered_[cell]++] = static_cast<std::uint32_t>(at);
    }
    gathered_.clear();
}

// Prepare the world for this round of snapshots.
// Time O(entities + cells), space O(entities + cells).
// Sorting takes O(entities log entities) at 2^24 rows or more.
void Replicator::beginPass(World& world, double nowMillis) {
    indexWorld(world, nowMillis);
    passIndexed_ = true;
}

// Look up cached entity details.
// Time O(slots + bytes), space O(1) (constant on a cache hit).
const Replicator::Facts& Replicator::factsOf(World& world, std::uint32_t at) {
    Facts& facts = facts_[at];
    if (facts.ready) return facts;
    const Entity e = index_[at].entity;
    const double nowMillis = indexedAtMillis_;
    facts.ready = true;
    facts.kind = world.get<Replicated>(e).kind;
    facts.angle = replicatedAngle(world, e, world.get<Transform>(e));
    facts.radius = replicatedRadius(world, e);
    if (const Body* body = world.tryGet<Body>(e)) {
        facts.hasBody = true;
        facts.bodyRadius = body->radius;
    }
    if (const Health* health = world.tryGet<Health>(e)) {
        facts.hasHealth = true;
        facts.healthWide = net::healthFieldIsWide(health->max);
        facts.healthFraction = health->fraction();
        facts.healthSent = net::quantizeHealthFraction(facts.healthFraction, facts.healthWide);
    }
    facts.state = computeEntityState(world, e, nowMillis);
    if (facts.kind == net::EntityKind::Player) {
        facts.playerSlot = static_cast<std::uint32_t>(playerVisuals_.size());
        auto& visuals = playerVisuals_.emplace_back(computePlayerVisuals(world, e, nowMillis));
        visuals.skinHash = stringHash(skinIdOf(visuals));
        visuals.guildTagHash = stringHash(guildTagOf(visuals));
    }
    return facts;
}

// Look up the details sent when an entity first appears.
// Time O(1), space O(1).
const Replicator::SpawnFacts& Replicator::spawnFactsOf(World& world, std::uint32_t at) {
    SpawnFacts& facts = spawnFacts_[at];
    if (facts.ready) return facts;
    const Entity e = index_[at].entity;
    facts.ready = true;
    const Replicated& info = world.get<Replicated>(e);
    facts.kind = info.kind;
    facts.typeIndex = info.typeIndex;
    facts.rarity = info.rarity;
    facts.spawnFlags = info.spawnFlags;
    // Whose a record is: a petal names its flower and a pet its owner. A shot
    // names both the body that fired it and the player it credits, which
    // differ exactly when a pet fired it -- and it can outlive either, so a
    // shot is judged by its own side first: a wild mob's is never on the
    // players' team. Nothing else is owned.
    if (const PetalInstance* instance = world.tryGet<PetalInstance>(e)) {
        facts.owned = true;
        facts.ownerPlayer = instance->owner;
    } else if (const Pet* pet = world.tryGet<Pet>(e)) {
        facts.owned = true;
        facts.ownerPlayer = pet->owner;
    } else if (const Projectile* shot = world.tryGet<Projectile>(e)) {
        const Faction* side = world.tryGet<Faction>(e);
        if (side != nullptr && side->team == Team::Players) {
            facts.owned = true;
            facts.ownerPlayer = shot->creditTo;
            if (shot->owner != shot->creditTo) facts.ownerFlags |= net::SpawnIsPet;
        }
    } else if (const GroundEffect* field = world.tryGet<GroundEffect>(e);
               field != nullptr && field->kind != GroundEffectKind::Sacrifice &&
               field->kind != GroundEffectKind::OpenTomb) {
        // A flower's web, gas or the like hides with its petals; a pet's with
        // the pets. A mob's field belongs to nobody. A sacrifice or a tomb is
        // never hidden: everyone needs to see those.
        if (world.isAlive(field->owner) && world.has<PlayerTag>(field->owner)) {
            facts.owned = true;
            facts.ownerPlayer = field->owner;
        } else if (const Pet* pet = world.isAlive(field->owner) ? world.tryGet<Pet>(field->owner) : nullptr) {
            facts.owned = true;
            facts.ownerPlayer = pet->owner;
            facts.ownerFlags |= net::SpawnIsPet;
        }
    } else if (const MobRingPetal* seed = world.tryGet<MobRingPetal>(e)) {
        // A seed on a PET's ring -- a summoned dandelion's -- is that pet's,
        // so it hides with it under "Hide Other Players' Pets". A wild mob's
        // seeds belong to nobody.
        if (const Pet* pet = world.tryGet<Pet>(seed->mob)) {
            facts.owned = true;
            facts.ownerPlayer = pet->owner;
            facts.ownerFlags |= net::SpawnIsPet;
        }
    }
    if (facts.owned) {
        if (const PlayerAccount* account = world.tryGet<PlayerAccount>(facts.ownerPlayer)) {
            facts.ownerHasAccount = true;
            facts.ownerConnection = account->connection;
        }
    }
    if (const PlayerAccount* account = world.tryGet<PlayerAccount>(e)) {
        if (!account->username.empty()) facts.username = &account->username;
        if (!account->handle.empty()) facts.handle = &account->handle;
    }
    if (info.kind == net::EntityKind::Petal) {
        Entity owner = NULL_ENTITY;
        if (const PetalInstance* instance = world.tryGet<PetalInstance>(e)) {
            owner = instance->owner;
        } else if (const MobRingPetal* seed = world.tryGet<MobRingPetal>(e)) {
            owner = seed->mob;
        }
        if (const NetId* ownerId = world.tryGet<NetId>(owner)) facts.petalOwnerNetId = ownerId->value;
    }
    if (info.kind == net::EntityKind::Npc) {
        const Npc* npc = world.tryGet<Npc>(e);
        facts.npcRecipe = npc != nullptr ? npc->recipe : 0;
    }
    return facts;
}

// Build a snapshot for one viewer.
// Time O(cells + candidates + tracked + events + bytes + T), space O(candidates + tracked + bytes + S).
// Per viewer, including visibility checks.
void Replicator::build(World& world, Entity viewer, ClientView& view, const Frame& frame,
                       ByteWriter& out) {
    const Transform* viewerTransform = world.tryGet<Transform>(viewer);
    if (!viewerTransform) return;

    // The middle of the client's SCREEN: the viewer's flower, until the camera
    // locks at a side of the map.
    const Vec2 centre = viewerTransform->position + frame.viewOffset;
    // The viewer sees its own realm and nothing else. Every realm's
    // coordinates start at (0, 0), so a position alone says nothing about
    // whether an entity is anywhere near this client -- it has to be in the
    // same space first.
    const Realm realm = viewerTransform->realm;
    Vec2 viewport{kViewportWidth, kViewportHeight};
    if (frame.viewport) {
        viewport = *frame.viewport;
    } else if (const PlayerLocation* location = world.tryGet<PlayerLocation>(viewer)) {
        viewport = location->viewport;
    }
    // A RECTANGLE, per axis, sized off the window the client says it is
    // drawing: the reference builds the same box every frame from the viewport
    // reported by the latest input packet, so a resize or a zoom widens what is
    // streamed on the very next tick rather than at the next join. The bound is
    // exclusive at exactly the edge, as the reference's `>=` test is.
    //
    // The drawn half, plus a margin. Up to the default screen the margin
    // scales with the viewport, so the box is exactly viewportReach viewports.
    // Past it, the margin stops growing. The margin exists so an entity is
    // known before it comes on screen, and things move at the same speed in
    // world units however far out the camera is. A ten-screen antennae view
    // still has to stream every entity it draws (all of the drawn half), but
    // not a margin ten screens wide: that would be the whole map.
    // streamedHalfExtent (observers.h) is the same box the mob simulation
    // calls "seen": a mob is simulated exactly while some client is sent it.
    const Vec2 reach = streamedHalfExtent(viewport, viewportReach);
    const double reachX = reach.x;
    const double reachY = reach.y;

    // Get the outside view.
    // Callback time O(1), space O(1).
    const auto outsideView = [&](Vec2 at, double extent = 0.0) {
        const double dx = at.x - centre.x;
        const double dy = at.y - centre.y;
        return (dx < 0 ? -dx : dx) >= reachX + extent || (dy < 0 ? -dy : dy) >= reachY + extent;
    };
    // The inner box, on the same axes: inside it an entity is drawn, or close
    // enough to being drawn that it has to be current. Built the same way, so
    // everything on a big screen is updated every snapshot and the margin
    // around it stays the default screen's.
    const Vec2 nearHalf = streamedHalfExtent(viewport, nearReach);
    const double nearX = nearHalf.x;
    const double nearY = nearHalf.y;
    // Measured to the nearest edge of the BODY, not its centre. The margin is
    // a quarter screen, 270 units top and bottom, and an ultra is a radius of
    // 300 and more: tested on its centre, one can stand half on screen while
    // it is still in the far band, and step there at a quarter rate. The
    // extra quarter covers art drawn past the hitbox (visual_scale reaches
    // ~1.16) and the bar under the body.
    constexpr double kDrawnReachPerRadius = 1.25;
    // Get the outside near box.
    // Callback time O(1), space O(1).
    const auto outsideNearBox = [&](Vec2 at, double radius) {
        const double reach = radius * kDrawnReachPerRadius;
        const double dx = at.x - centre.x;
        const double dy = at.y - centre.y;
        return (dx < 0 ? -dx : dx) - reach >= nearX || (dy < 0 ? -dy : dy) - reach >= nearY;
    };
    // At most three entries, scanned linearly: a set for a squad would cost
    // more to build each tick than it could ever save looking through.
    // Check whether this entity bypasses the visibility filter.
    // Callback time O(items), space O(1).
    const auto exempt = [&](Entity e) {
        // Public market hosts need current positions even beyond the viewport
        // so their minimap markers follow wandering and admin dragging.
        if (const auto* npc = world.tryGet<Npc>(e)) {
            if (npc->service == NpcService::Market) return true;
        }
        return frame.alwaysVisible != nullptr &&
               std::find(frame.alwaysVisible->begin(), frame.alwaysVisible->end(), e) !=
                   frame.alwaysVisible->end();
    };

    // --- gather what is in view ------------------------------------------
    candidates_.clear();
    // The connection behind the viewer's body, which is what a drop's
    // reservation is keyed by -- a body dies, a claim does not. Read once
    // rather than per candidate entity.
    const PlayerAccount* viewerAccount = world.tryGet<PlayerAccount>(viewer);
    const net::ConnectionId viewerOwner = viewerAccount != nullptr ? viewerAccount->connection : 0;
    // Outside a pass the listing is this build's own, and so are its facts.
    if (!passIndexed_) indexWorld(world, frame.nowMillis);
    // Find where the requested realm begins.
    // Callback time O(1), space O(1).
    const auto runBegin = std::partition_point(index_.begin(), index_.end(), [&](const Indexed& x) {
        return static_cast<int>(x.realm) < static_cast<int>(realm);
    });
    const auto runEnd = std::partition_point(runBegin, index_.end(),
                                             // Find where the requested realm ends.
                                             // Callback time O(1), space O(1).
                                             [&](const Indexed& x) { return x.realm == realm; });
    // Only the viewer's own realm: nothing in another is ever streamed to it --
    // the viewer is always in this one, and a squadmate or market NPC is
    // exempt from the box only within it.
    //
    // What could be in the box is read off the cells it covers (fileIndex),
    // with the realm's loose entries and the exempt bodies, and put back in
    // index order: the order the whole run used to be walked in, so what is
    // written does not change.
    gathered_.clear();
    const RealmCells& grid = realmCells_[static_cast<std::size_t>(realm)];
    // A box no cell walk can describe -- a viewer standing at a coordinate
    // that is not a number -- is tested against every entry, as it was, and
    // so is one the walk would not save anything on (below).
    const bool boxed = fileable(centre) && std::isfinite(reachX) && std::isfinite(reachY) &&
                       reachX < kMaxFiledCoord && reachY < kMaxFiledCoord;
    int cx0 = 0, cx1 = -1, cy0 = 0, cy1 = -1;
    bool scanRun = !boxed;
    if (boxed && grid.filed) {
        // Look up the cell.
        // Callback time O(1), space O(1).
        const auto cellOf = [&](double v, double origin, int count) {
            return std::clamp(static_cast<int>(std::floor((v - origin) / grid.size)), 0, count - 1);
        };
        cx0 = cellOf(centre.x - reachX, grid.originX, grid.cols);
        cx1 = cellOf(centre.x + reachX, grid.originX, grid.cols);
        cy0 = cellOf(centre.y - reachY, grid.originY, grid.rows);
        cy1 = cellOf(centre.y + reachY, grid.originY, grid.rows);
        // A box over most of the realm -- a crowd, everyone in everyone's
        // view -- gathers nearly every entry and would then have to sort them
        // all back into order: walking the run in order is cheaper there.
        std::size_t covered = 0;
        for (int cy = cy0; cy <= cy1; ++cy) {
            const std::uint32_t row =
                grid.firstCell + static_cast<std::uint32_t>(cy) * static_cast<std::uint32_t>(grid.cols);
            covered += cellStart_[row + static_cast<std::uint32_t>(cx1) + 1] -
                       cellStart_[row + static_cast<std::uint32_t>(cx0)];
        }
        if (covered * 3 > static_cast<std::size_t>(runEnd - runBegin)) scanRun = true;
    }
    // What gets past the box: a drop's claims, and then the candidate list.
    // Build the admit.
    // Callback time O(claims), space O(1) (amortized).
    const auto admit = [&](std::uint32_t at) {
        const Indexed& entry = index_[at];
        const Entity e = entry.entity;
        // A drop's claims after the box: both only ever turn an entity away,
        // and every drop on the map is out of nearly every viewer's box, where
        // reading its claims was a component lookup per drop per viewer.
        // A "/mod invis" flower, to anyone but staff and the moderator's own
        // connection (both halves of a split are theirs).
        if (entry.modInvisible && !frame.seesModInvisible && e != viewer) {
            const PlayerAccount* account = world.tryGet<PlayerAccount>(e);
            if (account == nullptr || account->connection != viewerOwner || viewerOwner == 0) return;
        }
        if (entry.drop) {
            const DropItem* drop = world.tryGet<DropItem>(e);
            if (!drop->eligible.empty() && !claimed(drop->eligible, viewer, viewerOwner)) return;
            if (claimed(drop->pickedUpBy, viewer, viewerOwner)) return;
        }
        // Nothing that is seen by its edge is ever cut for being far away.
        const double away = entry.bodyReach > 0.0 ? 0.0 : flix::distanceSq(entry.position, centre);
        candidates_.push_back({e, entry.netId, away, at});
    };
    if (scanRun) {
        for (auto it = runBegin; it != runEnd; ++it) {
            const Indexed& entry = *it;
            if (entry.entity != viewer && outsideView(entry.position, entry.bodyReach) &&
                !entry.market &&
                !(frame.alwaysVisible != nullptr &&
                  std::find(frame.alwaysVisible->begin(), frame.alwaysVisible->end(), entry.entity) !=
                      frame.alwaysVisible->end())) {
                continue;
            }
            admit(static_cast<std::uint32_t>(it - index_.begin()));
        }
    } else {
        if (grid.filed) {
            for (int cy = cy0; cy <= cy1; ++cy) {
                const std::uint32_t row = grid.firstCell + static_cast<std::uint32_t>(cy) *
                                                               static_cast<std::uint32_t>(grid.cols);
                const std::uint32_t last = cellStart_[row + static_cast<std::uint32_t>(cx1) + 1];
                for (std::uint32_t k = cellStart_[row + static_cast<std::uint32_t>(cx0)]; k < last;
                     ++k) {
                    const std::uint32_t at = cellItems_[k];
                    if (!outsideView(index_[at].position)) gathered_.push_back(at);
                }
            }
        }
        // Market NPCs, wherever they stand, and the box's own test for the
        // rest of the loose entries.
        for (const std::uint32_t at : looseItems_) {
            const Indexed& entry = index_[at];
            if (entry.realm == realm &&
                (entry.market || !outsideView(entry.position, entry.bodyReach))) {
                gathered_.push_back(at);
            }
        }
        // The viewer's own body is always replicated, however the camera sits:
        // losing it would leave the client with no flower of its own to draw,
        // and no SpawnIsSelf record to learn which net id is its own.
        // A squadmate is exempt for its own reason -- see Frame::alwaysVisible
        // -- but only within the viewer's realm: a party member in the maze has
        // no position that means anything on an overworld screen.
        // Get the exempt body.
        // Callback time O(log items), space O(1) (amortized).
        const auto exemptBody = [&](Entity e) {
            const NetId* id = world.tryGet<NetId>(e);
            if (id == nullptr) return;
            const auto it =
                std::lower_bound(runBegin, runEnd, id->value,
                                 // Compare entries by network ID.
                                 // Callback time O(1), space O(1).
                                 [](const Indexed& x, std::uint32_t netId) { return x.netId < netId; });
            if (it != runEnd && it->netId == id->value && it->entity == e) {
                gathered_.push_back(static_cast<std::uint32_t>(it - index_.begin()));
            }
        };
        exemptBody(viewer);
        if (frame.alwaysVisible != nullptr) {
            for (const Entity e : *frame.alwaysVisible)
                exemptBody(e);
        }
        // The grid no longer needs its per-item cell numbers after fileIndex.
        sortUnsigned(gathered_, itemCell_);
        gathered_.erase(std::unique(gathered_.begin(), gathered_.end()), gathered_.end());
        for (const std::uint32_t at : gathered_)
            admit(at);
    }

    if (candidates_.size() > maxEntities) {
        // Nearest wins. That is both the cheapest useful rule and the one that
        // matches what the player is actually looking at.
        std::nth_element(
            candidates_.begin(), candidates_.begin() + static_cast<std::ptrdiff_t>(maxEntities),
            candidates_.end(),
            // Compare distances from the viewer.
            // Callback time O(1), space O(1).
            [](const Candidate& a, const Candidate& b) { return a.distanceSq < b.distanceSq; });
        candidates_.resize(maxEntities);
        // In net id order, so each record can name its entity by the gap from
        // the one before (see the Snapshots layout in protocol.h). The realm's
        // run is already in that order, so only a cut list needs sorting.
        std::sort(candidates_.begin(), candidates_.end(),
                  // Compare candidates by network ID.
                  // Callback time O(1), space O(1).
                  [](const Candidate& a, const Candidate& b) { return a.netId < b.netId; });
    }

    // --- header -----------------------------------------------------------
    out.u8(static_cast<std::uint8_t>(net::ServerMessage::Snapshot));
    out.u32(frame.tick);
    out.f64(frame.nowMillis + frame.motionLeadMillis);

    // The viewer's own position, always: the camera eases toward it every
    // frame, so it never goes through the change-mask path.
    out.position(viewerTransform->position);

    // The viewer's own figures, at the exact values the HUD prints, but only
    // the groups that moved since this viewer was last told (net::SelfFields).
    // They sit still far more than they change, and restating all of them was
    // 34 bytes of every snapshot. Compared at the width they go out in, as
    // a health fraction is, so a change the wire cannot carry is no change.
    ClientView::SelfSent self;
    if (const Health* health = world.tryGet<Health>(viewer)) {
        self.health = static_cast<float>(health->current);
        self.maxHealth = static_cast<float>(health->max);
    }
    // A zero max is a flower wearing nothing that grants a pool, which is
    // almost all of them, and is what tells the client to draw no mana bar.
    if (const ManaPool* mana = world.tryGet<ManaPool>(viewer)) {
        self.mana = static_cast<float>(mana->current);
        self.maxMana = static_cast<float>(mana->max);
    }
    self.level = 1;
    if (const PlayerProgress* progress = world.tryGet<PlayerProgress>(viewer)) {
        self.totalXp = progress->totalXp;
        self.level = static_cast<std::uint16_t>(progress->level);
        self.stars = std::max(0.0, progress->stars);
    }
    if (const PlayerInput* input = world.tryGet<PlayerInput>(viewer))
        self.petalSpinFraction = static_cast<float>(input->petalSpinFraction);
    if (const PetalRing* ring = world.tryGet<PetalRing>(viewer))
        self.petalSpinRate = static_cast<float>(ring->spinRate);
    const ClientView::SelfSent& last = view.self;
    std::uint8_t selfMask = 0;
    if (!view.selfSent || self.health != last.health || self.maxHealth != last.maxHealth) {
        selfMask |= net::SelfHealth;
    }
    if (!view.selfSent || self.mana != last.mana || self.maxMana != last.maxMana) {
        selfMask |= net::SelfMana;
    }
    if (!view.selfSent || self.totalXp != last.totalXp || self.level != last.level ||
        self.stars != last.stars) {
        selfMask |= net::SelfProgress;
    }
    if (!view.selfSent || self.petalSpinFraction != last.petalSpinFraction ||
        self.petalSpinRate != last.petalSpinRate) {
        selfMask |= net::SelfPetalSpin;
    }
    const Loadout* viewerLoadout = world.tryGet<Loadout>(viewer);
    if (viewerLoadout && viewerLoadout->disabled(frame.nowMillis)) {
        selfMask |= net::SelfLoadoutDisabled;
    }
    out.u8(selfMask);
    if (selfMask & net::SelfHealth) {
        out.f32(self.health);
        out.f32(self.maxHealth);
    }
    if (selfMask & net::SelfMana) {
        out.f32(self.mana);
        out.f32(self.maxMana);
    }
    if (selfMask & net::SelfProgress) {
        out.f64(self.totalXp);
        out.u16(self.level);
        out.f64(self.stars);
    }
    if (selfMask & net::SelfPetalSpin) {
        out.f32(self.petalSpinFraction);
        out.f32(self.petalSpinRate);
    }
    if (selfMask & net::SelfLoadoutDisabled) {
        out.u16(static_cast<std::uint16_t>(std::min(65535.0,
            std::ceil(viewerLoadout->disabledUntilMillis - frame.nowMillis))));
    }
    view.self = self;
    view.selfSent = true;

    // Which of the viewer's own slots are reloading or hurt, and by how much.
    // Only the owner's own bar draws the wedge and the drained tile, so this
    // rides the self block rather than the player's replicated visuals.
    //
    // Streamed rather than evented on purpose: a break event that a client
    // missed would leave its wedge sweeping forever, or its tile drained on a
    // petal long since back at full health.
    static_assert(net::kMaxReportedSlots == kLoadoutActiveSlots,
                  "the wire caps the slot list at the number of orbiting slots");
    const PetalSlotState* viewerSlots = world.tryGet<PetalSlotState>(viewer);

    struct SlotReport {
        double reloadRemaining = 0;
        double health = 1.0;
        /// The whole number the bar prints inside the slot's top border, or
        /// net::kNoSlotCounter for a petal that has none. Rounded UP, so a
        /// sponge still holding a sliver of a hit reads as 1 rather than
        /// dropping to 0 a moment early.
        std::uint32_t counter = net::kNoSlotCounter;
        std::uint16_t terminalForm = kNoPetal;
        /// Not counting down: the flower is underground, where nothing on
        /// the bar reloads (PetalSystem::holdReloads).
        bool held = false;
    };
    const bool viewerBurrowed = CombatSystem::burrowed(world, viewer);
    // Check which equipped petals to report to the viewer.
    // Callback time O(entities), space O(1).
    const auto report = [&](int i, SlotReport& out) {
        if (viewerLoadout == nullptr) return false;
        const auto index = static_cast<std::size_t>(i);
        const LoadoutSlot& slot = viewerLoadout->slots[index];
        if (slot.empty()) return false;
        out.terminalForm = slot.terminalForm;
        const PetalSlotState::Slot* live =
            viewerSlots != nullptr ? &viewerSlots->slots[index] : nullptr;

        // A clump -- sand, light, dahlia -- loses and reloads its grains one at
        // a time, and `slot.broken` only goes up once the LAST one is gone. The
        // bar reports the missing grain instead: the wedge runs while any
        // instance is out.
        //
        // Sized by the instance that returns LAST, not the first: taking the
        // soonest would complete the sweep while grains are still missing and
        // then snap it backwards to the next one's remainder.
        if (live != nullptr && live->independent) {
            for (const double readyAt : live->instanceReadyAtMillis) {
                out.reloadRemaining = std::max(out.reloadRemaining, readyAt - frame.nowMillis);
            }
        } else if (slot.broken) {
            out.reloadRemaining = slot.reloadReadyAtMillis - frame.nowMillis;
        }
        out.reloadRemaining = std::max(0.0, out.reloadRemaining);
        out.held = viewerBurrowed && out.reloadRemaining > 0.0;
        if (live != nullptr) out.health = live->healthFraction;
        if (live != nullptr && live->counter >= 0.0) {
            out.counter = static_cast<std::uint32_t>(std::clamp(
                std::ceil(live->counter), 0.0, static_cast<double>(net::kNoSlotCounter - 1)));
        }

        // A slot with a counter is reported every snapshot, even sitting at
        // zero with a whole petal: the number is a gauge, and a gauge that
        // vanishes while it reads empty is one the player learns to distrust.
        return out.reloadRemaining > 0.0 || out.health < 1.0 || out.counter != net::kNoSlotCounter ||
               out.terminalForm != kNoPetal;
    };
    // Counted before it is written: the count leads the list, and ten slots is
    // cheaper to walk twice than a patch-back is to add to the writer.
    std::uint8_t reportCount = 0;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        SlotReport slotReport;
        if (report(i, slotReport)) ++reportCount;
    }
    out.u8(reportCount);
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        SlotReport slotReport;
        if (!report(i, slotReport)) continue;
        const bool terminal = slotReport.terminalForm != kNoPetal;
        out.u8(static_cast<std::uint8_t>(i) | (slotReport.held ? net::kSlotReloadHeld : 0) |
               (terminal ? net::kSlotTerminalForm : 0));
        // A reload past a minute is one the bar cannot show meaningfully
        // anyway; clamping keeps the field two bytes.
        out.u16(static_cast<std::uint16_t>(std::min(slotReport.reloadRemaining, 65535.0)));
        out.unitByte(slotReport.health);
        out.u32(slotReport.counter);
        if (terminal) out.u16(slotReport.terminalForm);
    }

    // --- spawns and updates ----------------------------------------------
    const std::size_t spawnCountAt = out.reserveU16();
    std::uint16_t spawnCount = 0;
    const std::size_t updateCountAt = out.reserveU16();
    std::uint16_t updateCount = 0;

    // Two passes over the same candidate list rather than two gathers: the
    // client must create an entity before it can be updated, and interleaving
    // the two record types would force it to tolerate either order.
    //
    // Both lists are in net id order, so this pass is a merge: a candidate the
    // view does not hold is spawned, one it holds is carried over, and a held
    // entry no candidate matches has left view or died -- a removal, found
    // already in the order it is written in. nextTracked_ ends up exactly one
    // entry per candidate, in the same order, for the update pass to walk.
    removals_.clear();
    nextTracked_.clear();
    nextPlayers_.clear();
    // Remember the player.
    // Callback time O(1), space O(1) (amortized).
    const auto rememberPlayer = [&](const PlayerAppearance& appearance) {
        nextPlayers_.push_back(appearance);
        return static_cast<std::uint32_t>(nextPlayers_.size() - 1);
    };
    nextTracked_.reserve(candidates_.size());
    auto held = view.tracked.begin();
    const auto heldEnd = view.tracked.end();
    std::uint32_t previousSpawnId = 0;
    for (const Candidate& candidate : candidates_) {
        while (held != heldEnd && held->netId < candidate.netId) {
            removals_.push_back(held->netId);
            ++held;
        }
        if (held != heldEnd && held->netId == candidate.netId) {
            auto& tracked = nextTracked_.emplace_back(*held).value;
            // Carry the last sent appearance forward even if this player
            // skips the update pass because they are far from the camera.
            if (tracked.playerSlot != UINT32_MAX) {
                tracked.playerSlot = rememberPlayer(view.players[tracked.playerSlot]);
            }
            ++held;
            continue;
        }

        const SpawnFacts& info = spawnFactsOf(world, candidate.at);
        const Facts& facts = factsOf(world, candidate.at);
        const Vec2 position = index_[candidate.at].position;
        const double radius = facts.radius;

        std::uint8_t flags = info.spawnFlags;
        if (candidate.entity == viewer) flags |= net::SpawnIsSelf;
        // Whose it is, from the viewer's side: nothing for an entity no player
        // owns, and nothing more for the viewer's own -- matched by connection
        // as well as by body, because a splitter's parked half is not
        // `viewer` and is still the viewer's own -- and SpawnForeign for
        // anyone else's. SpawnIsPet rides along on a shot a pet fired.
        if (info.owned) {
            flags |= info.ownerFlags;
            if (info.ownerPlayer != viewer &&
                !(info.ownerHasAccount && viewerOwner != 0 && info.ownerConnection == viewerOwner)) {
                flags |= net::SpawnForeign;
            }
        }
        // Decided here rather than beside the field itself: `flags` is written
        // near the top of the record and the health fraction near the bottom,
        // and the flag is what tells the reader how many bytes the latter is.
        const bool spawnWide = facts.hasHealth && facts.healthWide;
        if (spawnWide) flags |= net::SpawnHealthWide;
        if (info.username != nullptr) flags |= net::SpawnHasName;

        out.varU32(candidate.netId - previousSpawnId);
        previousSpawnId = candidate.netId;
        out.u8(static_cast<std::uint8_t>(info.kind));
        out.u16(info.typeIndex);
        out.u8(static_cast<std::uint8_t>(info.rarity));
        out.u8(flags);
        const double angle = facts.angle;
        out.position(position);
        out.angle(angle);
        out.f32(static_cast<float>(radius));
        // Current health and state travel WITH the spawn. Without them an
        // entity that enters view already hurt draws a full health bar until
        // it next changes, which for a fleeing mob may be never.
        const double spawnFraction = facts.hasHealth ? facts.healthFraction : 1.0;
        const double spawnSent = net::writeHealthFraction(out, spawnFraction, spawnWide);
        out.varU32(facts.state);
        ClientView::Tracked tracked;
        if (info.kind == net::EntityKind::Player) {
            const auto& visuals = playerVisuals_[facts.playerSlot];
            writePlayerVisuals(out, visuals);
            tracked.playerSlot = rememberPlayer(visuals);
            out.str(info.handle != nullptr ? *info.handle : std::string());
        }
        if (info.kind == net::EntityKind::Petal) {
            // Petals are placed on an absolute ring around the owner's SERVER
            // position every tick, while the owner is drawn at its own eased
            // or predicted one. Without the owner's id the client cannot put
            // the two back together and the ring visibly trails the flower.
            // A flower's petal names its flower; a mob's ring seed names its
            // mob. Both anchor the same way on the client, which is the whole
            // reason a seed is replicated as a Petal at all.
            out.u32(info.petalOwnerNetId);
        }
        if (info.kind == net::EntityKind::Npc) {
            // Which of its mob's recipes an assembler makes; 0 for any other.
            out.u8(info.npcRecipe);
        }
        if (flags & net::SpawnHasName) out.str(*info.username);
        ++spawnCount;

        // Seed the tracked values from what the spawn record just carried, so
        // this tick's update pass has nothing left to say about it.
        tracked.position = wirePosition(position);
        tracked.angle = angle;
        tracked.radius = radius;
        tracked.healthFraction = spawnSent;
        tracked.state = facts.state;
        nextTracked_.push_back({candidate.netId, tracked});
    }
    for (; held != heldEnd; ++held)
        removals_.push_back(held->netId);
    out.patchU16(spawnCountAt, spawnCount);

    const int farStride = std::max(1, farSnapshotStride);
    std::uint32_t previousUpdateId = 0;
    for (std::size_t i = 0; i < candidates_.size(); ++i) {
        const Candidate& candidate = candidates_[i];
        ClientView::Tracked& tracked = nextTracked_[i].value;

        const Vec2 position = index_[candidate.at].position;
        // Off-screen and not due this snapshot: say nothing about it at all.
        //
        // Skipping the whole record rather than trimming its fields is the
        // point -- the id gap and the mask are bytes spent before a single
        // field is named, at a hundred-odd entities a snapshot. `tracked` is
        // left exactly as it was, so whenever this entity IS described the
        // diff is still measured against what the client actually holds, and
        // the spawn pass has already carried it over, so skipping it never
        // reads as a removal.
        //
        // The viewer is exempt for the obvious reason, and a squadmate because
        // it is streamed from any distance precisely so the HUD can point at
        // it (see Frame::alwaysVisible). The radius is the one the client
        // holds, which is the size it draws the body at.
        // The market flag is the index's reading of exempt()'s own NPC test.
        if (candidate.entity != viewer && !index_[candidate.at].market &&
            !(frame.alwaysVisible != nullptr &&
              std::find(frame.alwaysVisible->begin(), frame.alwaysVisible->end(), candidate.entity) !=
                  frame.alwaysVisible->end()) &&
            outsideNearBox(position, tracked.radius) &&
            (frame.snapshotIndex + candidate.netId) % static_cast<std::uint32_t>(farStride) != 0) {
            continue;
        }
        const Facts& facts = factsOf(world, candidate.at);
        const auto state = facts.state;

        std::uint8_t mask = 0;
        if (distanceSq(position, tracked.position) > tolerances.position * tolerances.position) {
            mask |= net::FieldPosition;
        }
        const double angle = facts.angle;
        if (std::fabs(wrapAngleFast(angle - tracked.angle)) > tolerances.angle) {
            mask |= net::FieldAngle;
        }
        // Compared AT THE WIDTH it would be sent in, which is the only
        // comparison that means anything: judged against the unrounded double,
        // a pool healing by a hundredth of a step would put bytes on the wire
        // every snapshot that decode to the value the client already holds.
        // Judged against a fixed threshold -- as a 1/255 tolerance once was --
        // a petal taking a millionth of an apex mob reads as no change at all,
        // and the bar sits still through the whole fight.
        const bool healthWide = facts.hasHealth && facts.healthWide;
        const double healthFraction = facts.hasHealth ? facts.healthSent : -1.0;
        if (facts.hasHealth && healthFraction != tracked.healthFraction) {
            mask |= net::FieldHealth;
            if (healthWide) mask |= net::FieldHealthWide;
        }
        if (state != tracked.state) mask |= net::FieldState;
        if (facts.hasBody && std::fabs(facts.bodyRadius - tracked.radius) > tolerances.radius) {
            mask |= net::FieldSize;
        }
        if (facts.kind == net::EntityKind::Player &&
            (tracked.playerSlot == UINT32_MAX ||
             nextPlayers_[tracked.playerSlot] != playerVisuals_[facts.playerSlot])) {
            mask |= net::FieldPlayerVisuals;
        }
        // The move as FieldPositionDelta would carry it, rounded to its step.
        // `tracked` advances by exactly what the client will add, so the two
        // stay in step however many deltas are chained.
        const double deltaX = std::round((position.x - tracked.position.x) * net::kPositionDeltaScale);
        const double deltaY = std::round((position.y - tracked.position.y) * net::kPositionDeltaScale);
        if ((mask & net::FieldPosition) && std::fabs(deltaX) <= 32767.0 &&
            std::fabs(deltaY) <= 32767.0) {
            mask |= net::FieldPositionDelta;
        }
        if (mask == 0) continue;

        out.varU32(candidate.netId - previousUpdateId);
        previousUpdateId = candidate.netId;
        out.u8(mask);
        if (mask & net::FieldPositionDelta) {
            out.i16(static_cast<std::int16_t>(deltaX));
            out.i16(static_cast<std::int16_t>(deltaY));
            tracked.position.x += deltaX / net::kPositionDeltaScale;
            tracked.position.y += deltaY / net::kPositionDeltaScale;
        } else if (mask & net::FieldPosition) {
            out.position(position);
            tracked.position = wirePosition(position);
        }
        if (mask & net::FieldAngle) {
            out.angle(angle);
            tracked.angle = angle;
        }
        if (mask & net::FieldHealth) {
            net::writeHealthFraction(out, facts.healthFraction, healthWide);
            tracked.healthFraction = healthFraction;
        }
        if (mask & net::FieldState) {
            out.varU32(state);
            tracked.state = state;
        }
        if (mask & net::FieldSize) {
            out.f32(static_cast<float>(facts.bodyRadius));
            tracked.radius = facts.bodyRadius;
        }
        if (mask & net::FieldPlayerVisuals) {
            const auto& visuals = playerVisuals_[facts.playerSlot];
            writePlayerVisuals(out, visuals);
            if (tracked.playerSlot == UINT32_MAX)
                tracked.playerSlot = rememberPlayer(visuals);
            else
                nextPlayers_[tracked.playerSlot] = visuals;
        }
        ++updateCount;
    }
    out.patchU16(updateCountAt, updateCount);

    // --- removals ---------------------------------------------------------
    //
    // Anything tracked that this tick did not see has left view or died. The
    // erase happens only after the removal is written, and the transport is
    // ordered and reliable, so the client cannot be left believing in an
    // entity the server has forgotten.
    // removals_ was filled, in order, by the spawn pass's merge.
    out.u16(static_cast<std::uint16_t>(std::min<std::size_t>(removals_.size(), 0xFFFF)));
    std::uint32_t previousRemovalId = 0;
    for (const std::uint32_t netId : removals_) {
        out.varU32(netId - previousRemovalId);
        previousRemovalId = netId;
    }
    // The old list's storage becomes next build's scratch.
    view.tracked.swap(nextTracked_);
    view.players.swap(nextPlayers_);

    // --- events -----------------------------------------------------------
    const std::size_t eventCountAt = out.reserveU16();
    std::uint16_t eventCount = 0;
    if (frame.events) {
        // Which hits are this viewer's own. By connection as well as by body
        // -- the viewerOwner the gather above read -- because a splitter's two
        // halves are one person, and the parked half's ring is still theirs.
        // A bot's connection is 0, and so matches nobody.
        // Check the dealt by viewer.
        // Callback time O(1), space O(1).
        const auto dealtByViewer = [&](const WireEvent& event) {
            if ((event.kind != net::EventKind::Damage && event.kind != net::EventKind::Explosion &&
                 event.kind != net::EventKind::Lightning) ||
                event.dealtBy == NULL_ENTITY) {
                return false;
            }
            return event.dealtBy == viewer ||
                   (event.dealtByConnection != 0 && event.dealtByConnection == viewerOwner);
        };
        // Events are cosmetic and one-shot. Scoping them to the same reach as
        // entities keeps a busy fight on the far side of the map from costing
        // every client bytes for numbers they will never see. A hit on a
        // squadmate goes out wherever it lands -- the party HUD's avatar
        // flashes with it -- under the same exemption, and in the same realm
        // only, that streams the squadmate itself; marked, so it puts no
        // number in a world nobody is looking at.
        // Check the squadmate hit.
        // Callback time O(items), space O(1).
        const auto squadmateHit = [&](const WireEvent& event) {
            return event.kind == net::EventKind::Damage && event.struck != NULL_ENTITY &&
                   exempt(event.struck);
        };
        // A hit on one of this viewer's own worn petals flashes its tile on the
        // bar, which is the HUD and not the world: it goes out wherever the
        // petal is -- a wax left behind off screen, or in another realm -- and
        // the blow that broke it goes to the wearer alone.
        // Check the own tile.
        // Callback time O(1), space O(1).
        const auto ownTile = [&](const WireEvent& event) {
            return event.kind == net::EventKind::Damage && event.wornBy != NULL_ENTITY &&
                   event.wornBy == viewer;
        };
        // The viewer's own pickup goes out wherever the drop lay. A magnet's
        // reach can be wider than the streamed box, and the cue is how the
        // client learns an item entered its bag ("Collected this run"), not a
        // number floating over the world.
        const NetId* viewerId = world.tryGet<NetId>(viewer);
        const std::uint32_t viewerNetId = viewerId != nullptr ? viewerId->value : 0;
        // Check the own pickup.
        // Callback time O(1), space O(1).
        const auto ownPickup = [&](const WireEvent& event) {
            return event.kind == net::EventKind::PickedUp && viewerNetId != 0 &&
                   event.otherNetId == viewerNetId;
        };
        // Write the next entry.
        // Callback time O(items), space O(1).
        const auto write = [&](const WireEvent& event, bool tile, bool offView) {
            std::uint8_t flag = event.flag;
            // Damage only: other kinds carry something else in the flag byte
            // (a pickup's rarity, for one).
            if (event.kind == net::EventKind::Damage) {
                if (dealtByViewer(event)) flag |= net::DamageByViewer;
                if (offView) flag |= net::DamageOffView;
            }
            if ((event.kind == net::EventKind::Explosion || event.kind == net::EventKind::Lightning) &&
                event.dealtBy != NULL_ENTITY && !dealtByViewer(event)) {
                flag |= net::ExplosionForeign;
            }
            out.u8(static_cast<std::uint8_t>(event.kind));
            out.u32(event.netId);
            out.u32(tile ? event.wornSlot + 1u : event.otherNetId);
            out.f64(event.amount);
            out.position(event.position);
            out.f32(static_cast<float>(event.radius));
            out.u8(flag);
            // The one kind with a tail. Written after the fixed fields, so a
            // reader that has already taken the kind byte knows whether to
            // expect it; nothing else on this wire is variable-length.
            if (event.kind == net::EventKind::Lightning) {
                const std::size_t count = std::min(event.points.size(), net::kMaxLightningTargets);
                out.u8(static_cast<std::uint8_t>(count));
                for (std::size_t i = 0; i < count; ++i)
                    out.position(event.points[i]);
            }
            ++eventCount;
        };
        // What the skipped snapshots owed it, first, in the order it happened.
        if (frame.heldEvents != nullptr) {
            for (const WireEvent& event : *frame.heldEvents) {
                if (eventCount == 0xFFFF) break;
                write(event, false, false);
            }
        }
        for (const WireEvent& event : frame.events->events()) {
            if (eventCount == 0xFFFF) break;
            const bool tile = ownTile(event);
            if (event.wearerOnly && !tile) continue;
            // The front can cross the screen even if the jellyfish is outside it.
            const double extent = event.kind == net::EventKind::JellyfishWave
                                      ? event.radius + kJellyfishWaveReach : 0.0;
            const bool offView = event.positional && outsideView(event.position, extent);
            if (event.positional && !tile && !(ownPickup(event) && event.realm == realm) &&
                (event.realm != realm || (offView && !event.realmWide && !squadmateHit(event)))) {
                continue;
            }
            write(event, tile, offView);
        }
    }
    out.patchU16(eventCountAt, eventCount);

    // Preserve the protocol trailer; phased encounters are no longer emitted.
    out.u16(0);
}

} // namespace flix
