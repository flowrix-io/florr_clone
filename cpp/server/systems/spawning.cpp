// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/systems/spawning.h"
#include <unordered_set>

#include "server/systems/movement.h"
#include "server/universal_petals.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

#include "shared/ecs/components/digger.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"
#include "shared/ecs/predicates.h"
#include "shared/ecs/prefabs/effect.h"
#include "shared/ecs/prefabs/mob.h"
#include "shared/game/content_report.h"
#include "shared/game/prestige.h"
#include "shared/game/waves.h"
#include "shared/game/worldgen.h"
#include "shared/game/universal_phase.h"

namespace flix {
namespace {

// Get the spawn radius.
// Time O(1), space O(1).
double spawnRadius(double radius, double visualScale, double sizeScale, double realmSize) {
    if (sizeScale == 1.0) return radius;
    // At unit zoom the smallest deliberate spawn is one pixel across. The
    // upper bound lets a giant cover the map without unbounded grid/render work.
    const double minimum = 0.5 / (visualScale > 0.0 ? visualScale : 1.0);
    return std::clamp(radius * sizeScale, minimum, std::max(minimum, realmSize));
}

/// Mobs that are never put to sleep and never recycled: they stay live
/// entities wherever they stand, however long nobody looks at them.
///
/// A BOSS is an event -- the whole server was told it appeared and the bots
/// were sent at it, so it has to be there when somebody arrives, doing what it
/// was doing. A target dummy is furniture someone walked away from, and the
/// DPS row has to be standing when they come back to it.
///
/// Nothing else qualifies, ULTRAS INCLUDED. An ultra out of everyone's sight
/// goes back to being a record like any other mob, which is not the same as
/// being destroyed: it is still on the map, at the same spot, and it comes
/// back to life when somebody returns. It costs nothing while nobody is there,
/// which is the whole point -- a difficulty-100 band is nearly all ultras, and
/// keeping that band's population simulated forever is exactly the bill this
/// system exists not to pay.
/// `prestige`: the mob stands in a prestige twin, where a super is not a
/// boss but the band's ordinary stock -- a difficulty-100 band there is nearly
/// all super (shared/game/prestige.h) -- so it sleeps when nobody is near
/// like any other band mob. Nothing above super ever stands in a twin.
/// Check the always awake.
/// Time O(1), space O(1).
bool alwaysAwake(const ContentRegistry& content, std::uint16_t mobIndex, Rarity rarity, bool prestige) {
    if (isBossRarity(rarity) && !prestige) return true;
    return mobIndex < content.mobCount() && content.mob(mobIndex).neverAmbient;
}

// Check the always awake.
// Time O(1), space O(1).
bool alwaysAwake(const ContentRegistry& content, const MobType& type, bool prestige) {
    return alwaysAwake(content, type.configIndex, type.rarity, prestige);
}

/// What a band's roll of `type` at `rarity` comes out as once the stand-ins --
/// the mobs with a `replace_chance`: the square, and in its biomes the magician
/// -- have had their chance to take its place. One draw however many stand-ins
/// there are, and none at all when the content has none, so a roster without a
/// square rolls exactly the stream it always did.
///
/// A permanent fixture is never replaced: the DPS row is furniture, and a
/// square standing in a dummy's plot would be one for good.
/// Find the roll stand in the selected area.
/// Time O(items + T), space O(1) (including replacesIn()).
std::uint16_t rollStandIn(const ContentRegistry& content, std::uint16_t type, Rarity rarity,
                          const std::string& biome, Rng& rng) {
    const std::vector<std::uint16_t>& standIns = content.standInMobs();
    if (standIns.empty() || content.mob(type).neverAmbient) return type;
    const std::size_t tier = static_cast<std::size_t>(ladderIndex(rarity));
    double roll = rng.unit();
    for (const std::uint16_t standIn : standIns) {
        // Never below a stand-in's own floor, the rule every other spawn obeys.
        if (rarityIndex(rarity) < rarityIndex(content.mob(standIn).minRarity)) continue;
        if (!content.mob(standIn).replacesIn(biome)) continue;
        roll -= content.mob(standIn).replaceChance[tier];
        if (roll < 0.0) return standIn;
    }
    return type;
}

/// Makes one wild body a wand's pet: the body and health a flower's wand would
/// have hatched at this tier (PetalSystem::hatchPetBody), not a wild animal's,
/// and no Bounty. The wild ladder makes each tier a wall worth climbing for its
/// loot, and a squad that pays nothing and is replaced for free is not one.
/// Damage is 3x a tier on both ladders, and mass stays the tier's, as a pet's
/// does. `head` is where its chain's head stands; the beads close up on it.
/// Tame the wand summon.
/// Time O(1), space O(1).
void tameWandSummon(World& world, const ContentRegistry& content, Entity body, Entity caster,
                    Vec2 head) {
    MobType& type = world.get<MobType>(body);
    const MobConfig& config = content.mob(type.configIndex);
    const double shrink = petBodyScale(type.rarity);
    const double ladder = petalStatScale(type.rarity);
    type.sizeJitter *= shrink;
    world.get<Body>(body).radius *= shrink;
    Transform& transform = world.get<Transform>(body);
    transform.position = head + (transform.position - head) * shrink;
    const double health = config.health * ladder * config.petHealthScale;
    world.get<Health>(body) = Health{health, health, 0.0, 0.0};
    if (ContactDamage* contact = world.tryGet<ContactDamage>(body)) {
        contact->amount = config.damage * ladder * config.petDamageScale;
    }
    if (BodySegment* link = world.tryGet<BodySegment>(body)) link->spacing *= shrink;
    world.remove<Bounty>(body);
    world.add<WandSummon>(body, WandSummon{caster});
}

/// The per-spawn size multiplier on the mob's nominal size: the `random_size`
/// roll, times the fixture ramp (MobConfig::fixtureSizeScale). Both factors
/// ride in the one number because the reference resolves them in the one
/// function (getEnemySizeScale), and everything that turns a mob's stat size
/// into world units multiplies by exactly that.
/// Roll for the size jitter.
/// Time O(1), space O(1).
double rollSizeJitter(const MobConfig& config, Rarity rarity, Rng& rng) {
    return config.rollRandomSize(rng) * config.fixtureSizeScale(rarity);
}

/// A mob whose body cannot hurt a player.
///
/// Matched by id because the reference states the rule that way -- there is no
/// JSON field for it, only `enemy.type !== 'item_spawner'` guarding the
/// contact-damage branch (src/server/playerState.ts:1695). An intangible mob is
/// the other kind: nothing touches it, so it has no touch to hurt with.
/// Check the harmless on contact.
/// Time O(1), space O(1).
bool harmlessOnContact(const MobConfig& config) {
    return config.id == "item_spawner" || config.intangible;
}

/// Where an escort appears: the centre of whatever spawned it, a hair off on a
/// bearing of its own. A hole's ants climb out of its mouth, a server's
/// glitches out of its middle and a queen's soldiers out of her body, rather
/// than materialising in a ring around the parent.
/// Get the escort spawn point.
/// Time O(1), space O(1).
Vec2 escortSpawnPoint(Vec2 anchor, Rng& rng) {
    return anchor + Vec2::fromAngle(rng.angle(), kEscortSpawnScatter);
}

/// A NEUTRAL child comes out already on `attacker`. Hostile ones find their
/// own target and passive ones never take one, so only neutral is handed it.
/// Provoke if neutral.
/// Time O(1), space O(1).
void provokeIfNeutral(World& world, Entity child, Entity attacker) {
    if (attacker == NULL_ENTITY) return;
    MobAi* brain = world.tryGet<MobAi>(child);
    if (brain != nullptr && brain->kind == AiKind::Neutral) brain->target = attacker;
}

/// Whether `e` is still somebody a mob can be sent after, in `realm`.
/// Check the attacker usable.
/// Time O(1), space O(1).
bool attackerUsable(World& world, Entity e, Realm realm) {
    if (!isStanding(world, e)) return false;
    const Transform* at = world.tryGet<Transform>(e);
    return at != nullptr && at->realm == realm;
}

/// The player who hit the nest since `seen` was taken: whoever's share of its
/// ledger grew the most, in the nest's own realm and still standing. `seen`
/// is brought up to date either way.
///
/// The ledger rather than the health bar, because the ledger is the only place
/// combat says WHO a hit came from -- petal, pet and projectile all credit the
/// flower behind them there.
/// Get the freshest attacker.
/// Time O(items + contributors + entities), space O(entities + items + contributors) (expected).
Entity freshestAttacker(World& world, const Bounty* bounty, Realm realm,
                        std::vector<Bounty::Share>& seen) {
    if (bounty == nullptr) {
        seen.clear();
        return NULL_ENTITY;
    }
    std::unordered_map<Entity, double> previous;
    previous.reserve(seen.size());
    for (const auto& old : seen)
        previous.emplace(old.player, old.damage);

    Entity best = NULL_ENTITY;
    double bestGrowth = 0.0;
    for (const auto& share : bounty->contributors()) {
        const auto found = previous.find(share.player);
        const double before = found == previous.end() ? 0.0 : found->second;
        const double growth = share.damage - before;
        if (!(growth > bestGrowth)) continue;
        if (!attackerUsable(world, share.player, realm)) continue;
        best = share.player;
        bestGrowth = growth;
    }
    seen.assign(bounty->contributors().begin(), bounty->contributors().end());
    return best;
}

/// How far a coordinate may sit from a flower and still BE that flower.
///
/// The runtime builds its position list out of these very transforms earlier
/// in the same tick, so the pairing is normally exact; the slack is for a
/// caller that snapshotted a moment before. Tighter than a flower's own body,
/// so the only pair it can confuse is two players standing inside each other,
/// who are owed the same neighbourhood anyway.
constexpr double kViewerMatchRadius = 24.0;

/// Whether a spawn in `realm` has to keep its distance from this flower: one
/// standing in it that has not gone AFK (kAfkMillis).
/// Check for a lap.
/// Time O(1), space O(1).
bool hasALap(const SpawnSystem::Viewer& viewer, Realm realm) {
    return viewer.realm == realm && !viewer.afk;
}

/// The flower closest to `at` in `realm` -- the first of equals -- or null when
/// nobody is in it. Its squared distance goes to `distSqOut` when one is given.
/// `lapsOnly` passes over the AFK flowers, for a caller placing something
/// clear of somebody's lap.
/// Find the nearest viewer.
/// Time O(viewers), space O(1).
const SpawnSystem::Viewer* nearestViewer(const std::vector<SpawnSystem::Viewer>& viewers, Realm realm,
                                         Vec2 at, double* distSqOut = nullptr, bool lapsOnly = false) {
    const SpawnSystem::Viewer* nearest = nullptr;
    double nearestSq = 0.0;
    for (const SpawnSystem::Viewer& viewer : viewers) {
        if (viewer.realm != realm || (lapsOnly && viewer.afk)) continue;
        const double distSq = distanceSq(viewer.position, at);
        if (nearest != nullptr && distSq >= nearestSq) continue;
        nearest = &viewer;
        nearestSq = distSq;
    }
    if (distSqOut != nullptr) *distSqOut = nearestSq;
    return nearest;
}

/// The luck a spawn placed at `at` is charged to: the closest flower to it in
/// the SAME realm. What the reference does for a zone fill, which belongs to
/// nobody's viewport (src/server/enemySpawner.ts:855-869). Distances are only
/// meaningful inside one coordinate space, so a flower standing at the same
/// numbers on another map is not "near" anything here.
/// Find the nearest viewer luck.
/// Time O(viewers), space O(1).
double nearestViewerLuck(const std::vector<SpawnSystem::Viewer>& viewers, Realm realm, Vec2 at) {
    const SpawnSystem::Viewer* nearest = nearestViewer(viewers, realm, at);
    return nearest == nullptr ? kNeutralSpawnLuck : nearest->luck;
}

/// The border band, which is the thickness of the boundary wall. A mob
/// standing in it is half inside the edge of the world, so the reference
/// refuses the point outright rather than moving it
/// (isInOutOfBoundsZone, src/server/shared/positions.ts:25-30).
///
/// `extent` is the rectangle of the realm the point is in: every map is its
/// own coordinate space with its own size -- the shipped maps run from 32 to
/// 128 tiles square -- so a single world constant is the wrong number for all
/// but one of them.
/// Check whether the point lies in the border band.
/// Time O(1), space O(1).
bool inBorderBand(Vec2 position, const Rect& realm) {
    return position.x < realm.left() + kWorldBoundaryThreshold ||
           position.x > realm.right() - kWorldBoundaryThreshold ||
           position.y < realm.top() + kWorldBoundaryThreshold ||
           position.y > realm.bottom() - kWorldBoundaryThreshold;
}

/// No spawn lands in anyone's lap, whoever asked for it.
///
/// `gap` is the clear ground between the two BODIES: the flower's hitbox and
/// the one the spawn will have are both added to it, so the rule means the
/// same thing for a soldier ant as for the ultra beetle that is five times its
/// size. A caller that does not know yet what it is placing passes the nominal
/// radius a placement is spaced by (kPreliminarySpawnRadius) and re-asks with
/// the real one once the type is rolled.
///
/// An AFK flower has no lap (kAfkMillis): a spawn may land right on top of it.
/// Check the near any player.
/// Time O(viewers), space O(1).
bool nearAnyPlayer(const std::vector<SpawnSystem::Viewer>& viewers, Realm realm, Vec2 position,
                   double gap, double bodyRadius) {
    for (const SpawnSystem::Viewer& viewer : viewers) {
        if (!hasALap(viewer, realm)) continue;
        const double reach = gap + bodyRadius + viewer.radius;
        if (distanceSq(viewer.position, position) < reach * reach) return true;
    }
    return false;
}

/// What a mob takes up the moment it appears, for the lap test.
///
/// The NOMINAL radius is not what appears. The size roll comes after the test
/// and makes some bodies twice the nominal size, so the test allows for the
/// largest body the roll can give. A chain head also brings its whole body,
/// laid out in a straight line behind it.
struct SpawnFootprint {
    double radius = kPreliminarySpawnRadius; ///< the head, at its largest
    double tail = 0.0;                       ///< how far the body reaches behind it
    double tailRadius = 0.0;                 ///< one body segment, at its largest
};

// Spawn the footprint.
// Time O(1), space O(1).
SpawnFootprint spawnFootprint(const ContentRegistry& content, std::uint16_t mobIndex, Rarity rarity,
                              double sizeScale = 1.0) {
    SpawnFootprint footprint;
    if (mobIndex >= content.mobCount()) return footprint;
    const MobConfig& config = content.mob(mobIndex);
    footprint.radius = content.mobStats(mobIndex, rarity).radius * config.maxRandomSize() * sizeScale;
    if (config.segmentCount > 0 && config.segmentBodyIndex < content.mobCount()) {
        // spawnBodyChain's own layout: segments stepped off the NOMINAL body.
        const double bodyRadius = content.mobStats(config.segmentBodyIndex, rarity).radius * sizeScale;
        footprint.tail = config.segmentCount * config.segmentSpacing(bodyRadius, bodyRadius);
        footprint.tailRadius = bodyRadius * content.mob(config.segmentBodyIndex).maxRandomSize();
    }
    return footprint;
}

// Get the distance to segment squared.
// Time O(1), space O(1).
double distanceToSegmentSq(Vec2 p, Vec2 a, Vec2 b) {
    const Vec2 ab = b - a;
    const double lengthSq = ab.lengthSq();
    if (!(lengthSq > 0.0)) return distanceSq(p, a);
    const Vec2 ap = p - a;
    const double t = clamp((ap.x * ab.x + ap.y * ab.y) / lengthSq, 0.0, 1.0);
    return distanceSq(p, a + ab * t);
}

/// The bearing from `at` TOWARDS the nearest flower with a lap, which lays a
/// chain head's body directly away from it. Unset when nobody is in the realm.
/// Get the facing nearest flower.
/// Time O(viewers), space O(1).
std::optional<double> facingNearestFlower(const std::vector<SpawnSystem::Viewer>& viewers, Realm realm,
                                          Vec2 at) {
    double nearestSq = 0.0;
    const SpawnSystem::Viewer* nearest = nearestViewer(viewers, realm, at, &nearestSq, true);
    if (nearest == nullptr || !(nearestSq > 0.0)) return std::nullopt;
    return (nearest->position - at).angle();
}

/// No mob appears in anyone's lap: `gap` of clear ground between every
/// flower's hitbox and every part of the animal, its largest head and, for a
/// chain, the body trailing behind `facing`. With no facing to lay a body
/// along, the body is allowed for in every direction.
/// Check that the proposed spawn is clear of all players.
/// Time O(viewers), space O(1).
bool clearOfEveryLap(const std::vector<SpawnSystem::Viewer>& viewers, Realm realm, Vec2 at,
                     const SpawnFootprint& footprint, std::optional<double> facing, double gap) {
    if (nearAnyPlayer(viewers, realm, at, gap, footprint.radius)) return false;
    if (!(footprint.tail > 0.0)) return true;
    if (!facing) return !nearAnyPlayer(viewers, realm, at, gap, footprint.tail + footprint.tailRadius);
    const Vec2 tailEnd = at + Vec2::fromAngle(*facing + kPi, footprint.tail);
    for (const SpawnSystem::Viewer& viewer : viewers) {
        if (!hasALap(viewer, realm)) continue;
        const double reach = gap + footprint.tailRadius + viewer.radius;
        if (distanceToSegmentSq(viewer.position, at, tailEnd) < reach * reach) return false;
    }
    return true;
}

/// The bearing a mob waking at `at` faces, for the lap test and for the spawn.
/// Unset for anything but a chain head, whose bearing then comes from the
/// spawn's own roll. A chain keeps a bearing of its own whenever its body
/// clears every lap that way. Otherwise it is turned to face the nearest
/// flower, so its body trails straight away from it. Then only the head has to
/// keep that flower's distance, rather than the record staying asleep for as
/// long as anyone stands within a body's length of it.
/// Get the waking facing.
/// Time O(viewers), space O(1).
std::optional<double> wakingFacing(const std::vector<SpawnSystem::Viewer>& viewers, Realm realm,
                                   Vec2 at, const SpawnFootprint& footprint, double gap, Rng& rng) {
    if (!(footprint.tail > 0.0)) return std::nullopt;
    const double rolled = rng.angle();
    if (clearOfEveryLap(viewers, realm, at, footprint, rolled, gap)) return rolled;
    const std::optional<double> towards = facingNearestFlower(viewers, realm, at);
    return towards ? towards : std::optional<double>(rolled);
}

/// True when a band's box overlaps any player's buffered viewport, grown by
/// `margin`.
///
/// The cheap half of waking the world: a band nobody is anywhere near is one
/// rectangle test per viewer, and its records are never walked at all.
/// Check the zone in view.
/// Time O(viewers), space O(1).
bool zoneInView(const Rect& bounds, Realm realm, const std::vector<SpawnSystem::Viewer>& viewers,
                double margin) {
    for (const SpawnSystem::Viewer& viewer : viewers) {
        // Same map first: two maps' coordinates overlap numerically, so a
        // viewport test alone would wake a second map because somebody was
        // standing at the same numbers in the first.
        if (viewer.realm != realm) continue;
        const Vec2 centre = viewer.viewCentre();
        if (bounds.left() < centre.x + viewer.half.x + margin &&
            bounds.right() > centre.x - viewer.half.x - margin &&
            bounds.top() < centre.y + viewer.half.y + margin &&
            bounds.bottom() > centre.y - viewer.half.y - margin) {
            return true;
        }
    }
    return false;
}

/// Only independent mobs occupy the biome's boss slots. Fixtures are always
/// available, and queens, Universal helpers and segments belong to their parent.
/// Time O(1), space O(1).
bool countsAsBiomeBoss(const World& world, Entity e) {
    if (world.has<PermanentFixture>(e) || world.has<NestQueen>(e) || world.has<UniversalEvent>(e)) {
        return false;
    }
    const BodySegment* link = world.tryGet<BodySegment>(e);
    return link == nullptr || link->chainHead == e;
}

/// Announcements held for a runtime that has not drained them. Two bosses a
/// minute at the very most, so this is a leak guard rather than a queue depth.
constexpr std::size_t kMaxPendingBossSpawns = 16;

/// A uniform point in `bounds`, clamped into the realm's own rectangle
/// (`extent`). The map's rectangles are allowed to hang over the edge and
/// several do.
/// Get the sample point in rectangle.
/// Time O(1), space O(1).
Vec2 samplePointInRect(const Rect& bounds, const Rect& realm, Rng& rng) {
    return {clamp(bounds.x + rng.unit() * bounds.w, realm.left(), realm.right()),
            clamp(bounds.y + rng.unit() * bounds.h, realm.top(), realm.bottom())};
}

/// A uniform point within `radius` of `around`, in the same rectangle.
/// Get the sample point.
/// Time O(1), space O(1).
Vec2 samplePointNear(Vec2 around, double radius, const Rect& realm, Rng& rng) {
    const Vec2 at = around + rng.insideCircle(radius);
    return {clamp(at.x, realm.left(), realm.right()), clamp(at.y, realm.top(), realm.bottom())};
}

} // namespace

bool isBossMob(const World& world, Entity mob, const MobType& type, const WorldMaps* maps) {
    if (type.rarity < kAnnouncedRarity || world.has<QuietBoss>(mob) || world.has<Pet>(mob))
        return false;
    // Only the root of a Universal encounter and the head of a chain count.
    if (const auto* event = world.tryGet<UniversalEvent>(mob); event && event->root != mob)
        return false;
    // As in announceIfNotable, Supers are ordinary stock in these realms.
    if (const auto* at = world.tryGet<Transform>(mob)) {
        if (maps && maps->isPrestige(at->realm)) return false;
        if (at->realm == kWavesRealm && type.rarity < Rarity::Eternal) return false;
    }
    return !content().mob(type.configIndex).chainBody;
}

// ---------------------------------------------------------------------------
// Binding
// ---------------------------------------------------------------------------

// Bind the spawn system to the world.
// Time O(1), space O(1).
void SpawnSystem::bind(World& world) {
    if (boundWorld_ == &world) return;
    boundWorld_ = &world;
    // Queries cache their matched archetypes and are meant to outlive a tick,
    // but they need a world to be constructed against and this system is built
    // before the server has one. Rebinding also covers a test that runs the
    // same system over a second world.
    ambient_.emplace(world);
    ambient_->without<Dead>();
    casualties_.emplace(world);
    escorts_.emplace(world);
    escorts_->without<Dead>();
    dependents_.emplace(world);
    dependents_->without<Dead>();
    spawners_.emplace(world);
    spawners_->without<Dead>();
    wandRings_.emplace(world);
    wandRings_->without<Dead>();
    wandSummons_.emplace(world);
    wandSummons_->without<Dead>();
    waveNests_.emplace(world);
    waveNests_->without<Dead>();
    allMobs_.emplace(world);
    allMobs_->without<Dead>();
    playerBodies_.emplace(world);
    ambushNests_.emplace(world);
    ambushNests_->without<Dead>();
    // A corpse lying at a hole's rim is nobody for the brood to come out at.
    livingFlowers_.emplace(world);
    livingFlowers_->without<Dead>();
    rituals_.emplace(world);
}

// ---------------------------------------------------------------------------
// Type and tier selection
// ---------------------------------------------------------------------------

// Choose the group mob.
// Time O(members), space O(1).
std::uint16_t SpawnSystem::chooseGroupMob(const ContentRegistry& content, std::uint16_t group,
                                          Rarity rarity, Rng& rng, bool noRare) const {
    if (group == kInvalidIndex || group >= content.mobGroupCount()) return kInvalidIndex;
    const MobGroup& members = content.mobGroup(group);
    if (members.members.empty()) return kInvalidIndex;

    // Two walks rather than a cached cumulative table, because eligibility is
    // per TIER: a mob with a min_rarity is in the group at legendary and out
    // of it at common, so a table built once would have to be built per tier
    // per group. A group holds a handful of mobs and this runs a few times a
    // second, so two passes over it is not worth caching away.
    //
    // A zero weight is how the data says "in this group, but never rolled":
    // centipede body segments belong to the garden and are only ever placed by
    // the head that owns them.
    // Check whether the spawning is eligible.
    // Callback time O(1), space O(1).
    const auto eligible = [&](const MobGroupMember& member) {
        if (!(member.weight > 0.0)) return false;
        if (noRare && member.weight < kRareGroupWeight) return false;
        return content.mobStats(member.mob, rarity).ambient;
    };
    double total = 0.0;
    for (const MobGroupMember& member : members.members) {
        if (eligible(member)) total += member.weight;
    }
    if (!(total > 0.0)) return kInvalidIndex;

    double roll = rng.unit() * total;
    std::uint16_t last = kInvalidIndex;
    for (const MobGroupMember& member : members.members) {
        if (!eligible(member)) continue;
        last = member.mob;
        roll -= member.weight;
        if (roll < 0.0) return member.mob;
    }
    return last;
}

std::uint16_t SpawnSystem::chooseDungeonMob(const ContentRegistry& content, Realm realm, Vec2 at,
                                            Rarity rarity, Rng& rng) {
    rebuildZones(content);
    // A region may roll a nest or a group with no eligible member at this
    // tier. Bound retries so an entirely unsuitable table cannot stall entry.
    for (int attempt = 0; attempt < 16; ++attempt) {
        const auto index = chooseRegionMobAt(content, realm, at, rarity, rng);
        if (index == kInvalidIndex) continue;
        const MobConfig& mob = content.mob(index);
        // A Server can produce a second queen even though it isn't a hole.
        if (!mob.hole && !mob.intangible && !mob.dungeon.present && mob.queenIndex == kInvalidIndex)
            return index;
    }
    return kInvalidIndex;
}

// Look up the choose region mob at the given position.
// Time O(regions + T), space O(1).
std::uint16_t SpawnSystem::chooseRegionMobAt(const ContentRegistry& content, Realm realm, Vec2 at,
                                             Rarity rarity, Rng& rng) {
    // The region standing on this ground. First match in map order, as every
    // other shape lookup here is.
    for (const SpawnZone& region : regions_) {
        if (region.realm != realm) continue;
        if (!zoneContains(region.bounds, region.polygon, at)) continue;
        return rollResolvedRows(content, region.resolved, rarity, rng);
    }
    // Outside every region: the map's own default group, which is the only
    // thing left that can say what belongs here.
    const MapData* map = worldMaps != nullptr ? worldMaps->forRealm(realm) : nullptr;
    if (map == nullptr) return kInvalidIndex;
    return chooseGroupMob(content, content.mobGroupIndex(map->defaultMobGroup()), rarity, rng);
}

// Check the permanent fixture exists.
// Time O(mobs), space O(1).
bool SpawnSystem::permanentFixtureExists(World& world, std::uint16_t mobIndex, Rarity rarity,
                                         Realm realm, int section) {
    bind(world);
    bool found = false;
    // Find the matching mob.
    // Callback time O(1), space O(1).
    allMobs_->each([&](Entity, MobTag&, Transform& transform, MobType& type) {
        if (found) return;
        if (type.configIndex != mobIndex || type.rarity != rarity) return;
        // Same map first: a dummy on the overworld says nothing about whether
        // a biome map has one, and the numeric section is the OVERWORLD's
        // grid. On any other map the fixture is one per tier per map.
        if (transform.realm != realm) return;
        if (realm == Realm::Overworld && sectionAt(transform.position) != section) return;
        found = true;
    });
    return found;
}

// Get the roll rarity.
// Time O(1), space O(1).
Rarity SpawnSystem::rollRarity(const MobConfig& config, double difficulty, double luck, Rng& rng) {
    const Rarity rolled = rollSpawnRarity(difficulty, luck, rng);
    return clampLadderRarity(std::max(rarityIndex(rolled), rarityIndex(config.minRarity)));
}

// Look up the difficulty at the given position.
// Time O(zones * vertices), space O(1).
double SpawnSystem::difficultyAt(Realm realm, Vec2 at) const {
    // A band, or nothing. The author drawing danger onto a shape is the only
    // way a square of the world is dangerous; a square no band covers grows no
    // mob at all, and zero is what that reads as. First match in map order, as
    // every other shape lookup here is.
    for (const SpawnZone& zone : zones_) {
        if (zone.realm != realm || zone.retired) continue;
        if (!zoneContains(zone.bounds, zone.polygon, at)) continue;
        return zone.difficulty;
    }
    return 0.0;
}

// ---------------------------------------------------------------------------
// Placing a mob
// ---------------------------------------------------------------------------

// Spawn the ring petals.
// Time O(T), space O(S) (including spawnMobRingSeeds()).
void SpawnSystem::spawnRingPetals(World& world, const ContentRegistry& content, Entity mob,
                                  const PetalRingSpec& spec, const MobStats& stats, Rarity rarity) {
    spawnMobRingSeeds(world, content, mob, spec, stats.damage, stats.mass, rarity,
                      // Assign a network ID when an allocator is available.
                      // Callback time O(1), space O(1).
                      [this]() -> std::uint32_t { return netIds != nullptr ? netIds->next() : 0; });
}

// Spawn the mob ring seeds.
// Time O(items + T), space O(items + S).
void spawnMobRingSeeds(World& world, const ContentRegistry& content, Entity mob,
                       const PetalRingSpec& spec, double contactDamage, double mass, Rarity rarity,
                       const std::function<std::uint32_t()>& nextNetId, double nowMillis) {
    if (spec.petalIndex == kInvalidIndex) return;
    // Graded at the MOB's tier, not at the tier the ring's config names: an
    // apex dandelion wears apex seeds, the same rule its shots are fired at.

    // Read once, up front: every create() below relocates this row.
    const MobPetalRing* ring = world.tryGet<MobPetalRing>(mob);
    if (ring == nullptr || ring->seats.empty()) return;
    const std::size_t count = ring->seats.size();
    const double orbit = ring->orbit;
    const double seedRadius = ring->seedRadius;
    const double phase = ring->phase;
    const auto seats = ring->seats;
    const auto reloads = ring->reloadAtMillis;
    const bool ownPetalStats = !ring->encounterPetals.empty();
    const Transform* at = world.tryGet<Transform>(mob);
    if (at == nullptr) return;
    const Vec2 centre = at->position;
    const Realm realm = at->realm;
    const Faction* faction = world.tryGet<Faction>(mob);
    const Faction side = faction != nullptr ? *faction : Faction{Team::Hostiles, false};
    UniversalAttack universal;
    if (const auto* event = world.tryGet<UniversalEvent>(mob);
        event != nullptr && rarity == Rarity::Universal) {
        if (const auto* boss = world.tryGet<UniversalBoss>(event->root)) {
            universal = UniversalAttack{event->root, boss->phase};
        }
    }

    for (std::size_t i = 0; i < count; ++i) {
        if (seats[i] != NULL_ENTITY || (i < reloads.size() && nowMillis < reloads[i])) continue;
        const auto petalIndex = spec.petalIndices.empty()
                                    ? spec.petalIndex
                                    : spec.petalIndices[i % spec.petalIndices.size()];
        const PetalStats seed = content.petalStats(petalIndex, rarity, scalingIn(realm));
        const double bearing = phase + i * (kTau / static_cast<double>(count));
        const double petalRadius =
            ownPetalStats ? std::max(seed.radius * kUniversalRingSizeScale, seedRadius) : seedRadius;
        // Each seed faces outwards and breaks independently. Unless the encounter
        // supplies petal stats, it hits on the same cadence as its mob.
        const Transform atSeat{centre + Vec2::fromAngle(bearing, orbit), bearing, realm};
        const Body body{petalRadius, ownPetalStats ? bodyMassForRadius(petalRadius) : mass};
        const ContactDamage damage{ownPetalStats ? seed.damage : contactDamage,
                                   ownPetalStats ? seed.damageIntervalMillis : kMobHitIntervalMillis};
        const Entity e =
            prefab::ringPetal(world, MobRingPetal{mob, i, seed.noHealDurationMillis}, atSeat, body,
                              side, Health{seed.health, seed.health}, damage, petalIndex, rarity);
        if (universal.root != NULL_ENTITY) world.add<UniversalAttack>(e, universal);
        if (ownPetalStats && seed.petalArmor > 0) world.add<Armor>(e, Armor{seed.petalArmor});
        if (nextNetId) {
            if (const std::uint32_t id = nextNetId()) world.add<NetId>(e, NetId{id});
        }
        // Re-fetched every time, never held: the create above moved it.
        if (MobPetalRing* live = world.tryGet<MobPetalRing>(mob)) live->seats[i] = e;
    }
}

// Spawn the mob.
// Time O(T), space O(S) (including spawnMobAt()).
Entity SpawnSystem::spawnMob(World& world, const Terrain& terrain, const ContentRegistry& content,
                             std::uint16_t mobIndex, Rarity rarity, Vec2 position, Realm realm,
                             double nowMillis, Rng& rng, bool clockGated, std::optional<double> facing,
                             MobSpawnOptions options) {
    // No band owns a mob somebody else asked for -- the arena, the maze, a
    // script, an operator's console -- so it is counted against no band's
    // target and is recycled the old way rather than going back to a record
    // there is no band to hold.
    return spawnMobAt(world, terrain, content, mobIndex, rarity, position, realm, nowMillis, rng, 0,
                      kInvalidIndex, facing, clockGated, options);
}

// Get the universal mob types.
// Time O(regions + mobs + T), space O(S).
std::vector<std::uint16_t> SpawnSystem::universalMobTypes(const ContentRegistry& content,
                                                          const SpawnZone& zone, const Vec2* position) {
    std::vector<std::uint16_t> result;
    // Add the next entry.
    // Callback time O(items), space O(1) (amortized).
    const auto add = [&](std::uint16_t index) {
        if (index >= content.mobCount()) return;
        const MobConfig& config = content.mob(index);
        // A dungeon entrance is a transport, not a fight on this map. Body
        // segments are admitted with their head, never as separate encounters.
        if (config.neverAmbient || config.npc.present || config.chainBody || config.dungeon.present ||
            harmlessOnContact(config) || rarityIndex(config.minRarity) > rarityIndex(Rarity::Apex))
            return;
        if (std::find(result.begin(), result.end(), index) == result.end()) result.push_back(index);
    };
    // Add the rows.
    // Callback time O(rows * members + items^2), space O(items).
    const auto addRows = [&](const std::vector<SpawnZone::ResolvedRow>& rows) {
        flattenResolvedRows(content, rows, Rarity::Apex, false);
        for (const BandShare& share : bandShares_)
            add(share.mob);
    };
    if (!zone.resolved.empty()) {
        addRows(zone.resolved);
    } else {
        bool matched = false;
        for (const SpawnZone& region : regions_) {
            if (region.realm != zone.realm) continue;
            if (position != nullptr && !zoneContains(region.bounds, region.polygon, *position)) {
                continue;
            }
            addRows(region.resolved);
            matched = true;
            if (position != nullptr) break;
        }
        // Enumeration considers every region and the map's remaining ground;
        // placement resolves only the region covering the actual point.
        if (!matched || position == nullptr) {
            const MapData* map = worldMaps != nullptr ? worldMaps->forRealm(zone.realm) : nullptr;
            if (map != nullptr) {
                const std::uint16_t group = content.mobGroupIndex(map->defaultMobGroup());
                if (group != kInvalidIndex) {
                    addRows({SpawnZone::ResolvedRow{group, kInvalidIndex, 1.0}});
                }
            }
        }
    }
    // Stand-ins such as the square and magician are normal wild mobs too.
    for (const std::uint16_t index : content.standInMobs()) {
        const MobConfig& config = content.mob(index);
        if (config.replacesIn(zone.biomeName) &&
            config.replaceChance[static_cast<std::size_t>(rarityIndex(Rarity::Apex))] > 0.0) {
            add(index);
        }
    }
    return result;
}

// Get the universal candidates.
// Time O(n^3 + T), space O(zones * types + S) (amortized).
std::vector<SpawnSystem::UniversalCandidate>
SpawnSystem::universalCandidates(const ContentRegistry& content) {
    rebuildZones(content);
    std::vector<UniversalCandidate> result;
    std::set<Realm> ultraRealms;
    for (const SpawnZone& zone : zones_) {
        if (zone.retired || zone.prestige || zone.supersAreStock || !isWorldRealm(zone.realm)) continue;
        // Use the same weighted blend as the minimap: an Ultra zone can
        // contain some Mythics or Supers without ceasing to be Ultra ground.
        if (dominantTierForDifficulty(zone.difficulty) == Rarity::Ultra) {
            ultraRealms.insert(zone.realm);
        }
    }
    for (const SpawnZone& zone : zones_) {
        if (zone.retired || zone.prestige || zone.supersAreStock || ultraRealms.count(zone.realm) == 0)
            continue;
        // A native mob keeps its place in the event pool even when its
        // ordinary habitat is a lower band in this biome.
        for (const std::uint16_t index : universalMobTypes(content, zone)) {
            // Check whether both entries match.
            // Callback time O(1), space O(1).
            const auto same = [&](const UniversalCandidate& candidate) {
                return candidate.mobIndex == index && candidate.realm == zone.realm;
            };
            if (std::none_of(result.begin(), result.end(), same)) result.push_back({index, zone.realm});
        }
    }
    return result;
}

// Spawn the universal mob.
// Time O(zones^2 + zones * types + T), space O(zones + S) (amortized).
Entity SpawnSystem::spawnUniversalMob(World& world, const Terrain& terrain,
                                      const ContentRegistry& content, std::uint16_t mobIndex,
                                      Realm realm, double nowMillis, Rng& rng) {
    bind(world);
    rebuildZones(content);
    if (hosted != nullptr && !hosted->hosts(realm)) return NULL_ENTITY;
    // A map can hold several areas with their own mobs (Ant Hell: ant, fire
    // ant and termite). The event goes to an Ultra zone of the mob's OWN area:
    // an Ultra zone that lists it, or -- for a mob that only lives in its own
    // zone, like a boss -- the Ultra zone nearest the zones that list it.
    std::vector<std::size_t> bands;
    std::vector<std::size_t> nativeZones;
    std::vector<std::size_t> ultraZones;
    for (std::size_t i = 0; i < zones_.size(); ++i) {
        const SpawnZone& zone = zones_[i];
        if (zone.realm != realm || zone.retired || zone.prestige || zone.supersAreStock ||
            !isWorldRealm(zone.realm))
            continue;
        const auto types = universalMobTypes(content, zone);
        const bool native = std::find(types.begin(), types.end(), mobIndex) != types.end();
        if (native) nativeZones.push_back(i);
        if (dominantTierForDifficulty(zone.difficulty) == Rarity::Ultra) {
            ultraZones.push_back(i);
            if (native) bands.push_back(i);
        }
    }
    if (nativeZones.empty() || ultraZones.empty()) return NULL_ENTITY;
    if (bands.empty()) {
        // Find the center of the spawn zone.
        // Callback time O(1), space O(1).
        const auto centre = [&](std::size_t i) {
            const Rect& r = zones_[i].bounds;
            return Vec2{r.x + r.w * 0.5, r.y + r.h * 0.5};
        };
        double best = std::numeric_limits<double>::infinity();
        std::size_t nearest = ultraZones.front();
        for (const std::size_t u : ultraZones) {
            for (const std::size_t n : nativeZones) {
                const Vec2 d = centre(u) - centre(n);
                const double distance = d.x * d.x + d.y * d.y;
                if (distance < best) {
                    best = distance;
                    nearest = u;
                }
            }
        }
        bands.push_back(nearest);
    }
    const Rect extent = terrain.realmBounds(realm);
    const SpawnFootprint footprint =
        spawnFootprint(content, mobIndex, Rarity::Apex, kUniversalMobSizeScale);
    for (int attempt = 0; attempt < kZonePlacementAttempts; ++attempt) {
        const SpawnZone& zone = zones_[bands[rng.below(static_cast<std::uint32_t>(bands.size()))]];
        const Vec2 sampled = samplePointInRect(zone.bounds, extent, rng);
        if (terrain.blocked(sampled, realm)) continue;
        const Vec2 at = terrain.resolveCircle(sampled, kMobWallRadius, realm);
        // Check the point's effective band too: an earlier lower band can
        // overlap this outline, and wall resolution must not move it there.
        if (!zoneContains(zone.bounds, zone.polygon, at) || inBorderBand(at, extent) ||
            terrain.blocked(at, realm) ||
            dominantTierForDifficulty(difficultyAt(realm, at)) != Rarity::Ultra)
            continue;
        const std::optional<double> facing =
            wakingFacing(viewers_, realm, at, footprint, kMinSpawnDistance, rng);
        if (!clearOfEveryLap(viewers_, realm, at, footprint, facing, kMinSpawnDistance)) continue;
        return spawnMobAt(world, terrain, content, mobIndex, Rarity::Universal, at, realm, nowMillis,
                          rng, 0, kInvalidIndex, facing, false, {}, Arrival::Universal);
    }
    return NULL_ENTITY;
}

// Drop a biome Super on a flower that has not moved for 30s on Ultra ground.
//
// "Not moved" is read off the controls, not the position: no movement input
// at all for the whole 30s (PlayerInput::stillMillis, kept every tick, so a
// macro's one-tick tap or a slow wiggle restarts it), and none being held now
// -- a key held against a wall is someone moving. A flower being shoved about
// by mobs while nobody touches it still counts as standing still.
// Time O(flowers + zones), space O(flowers).
void SpawnSystem::stepIdleUltraSupers(World& world, const Terrain& terrain,
                                      const ContentRegistry& content, double nowMillis, Rng& rng) {
    constexpr double kIdleUltraSuperMillis = 30000.0;
    constexpr double kIdleUltraSweepMillis = 1000.0;
    bind(world);
    // A clock that went back (a fresh world) sweeps at once.
    if (nowMillis < nextIdleUltraSweep_ && nextIdleUltraSweep_ - nowMillis <= kIdleUltraSweepMillis) {
        return;
    }
    nextIdleUltraSweep_ = nowMillis + kIdleUltraSweepMillis;
    rebuildZones(content);

    std::unordered_map<Entity, IdleWatch> next;
    // Collect the parked flowers.
    // Callback time O(zones + T), space O(1) (amortized).
    playerBodies_->each([&](Entity e, PlayerTag&, Transform& transform) {
        const Realm realm = transform.realm;
        // Authored biome maps only, prestige twins included, but never the
        // Infinite -- its Ultra zones are the point of the mode.
        if (!isWorldRealm(realm) || endlessRealm(realm)) return;
        if (!isStanding(world, e)) return;
        const Vec2 at = transform.position;

        IdleWatch watch;
        const auto prior = idleUltra_.find(e);
        if (prior != idleUltra_.end()) watch = prior->second;
        watch.pos = at;
        const PlayerInput* input = world.tryGet<PlayerInput>(e);
        if (input == nullptr || input->current.moveStrength > 0.0) {
            // Steering now, or no controls to read: not standing still.
            watch.stillSince = nowMillis;
        } else {
            // Still since the controls were last touched -- or since the last
            // Super, which re-arms the 30s, whichever is later.
            const double untouchedSince = nowMillis - std::max(0.0, input->stillMillis);
            watch.stillSince = prior == idleUltra_.end()
                                   ? untouchedSince
                                   : std::max(prior->second.stillSince, untouchedSince);
        }

        if (nowMillis - watch.stillSince >= kIdleUltraSuperMillis && census_.mobs < mobCap &&
            dominantTierForDifficulty(difficultyAt(realm, at)) == Rarity::Ultra) {
            // The band the flower stands in, and a mob that lives there.
            const SpawnZone* zone = nullptr;
            for (const SpawnZone& candidate : zones_) {
                if (candidate.realm != realm || candidate.retired) continue;
                if (!zoneContains(candidate.bounds, candidate.polygon, at)) continue;
                zone = &candidate;
                break;
            }
            if (zone != nullptr && dominantTierForDifficulty(zone->difficulty) == Rarity::Ultra) {
                std::vector<std::uint16_t> types = universalMobTypes(content, *zone, &at);
                types.erase(std::remove_if(types.begin(), types.end(),
                                           // Choose which types to remove.
                                           // Callback time O(1), space O(1).
                                           [&](std::uint16_t type) {
                                               return type >= content.mobCount() ||
                                                      content.mob(type).neverAmbient;
                                           }),
                            types.end());
                if (!types.empty()) {
                    const std::uint16_t mobIndex =
                        types[rng.below(static_cast<std::uint32_t>(types.size()))];
                    // A prestige biome raises every mob a tier; match it.
                    Rarity rarity = Rarity::Super;
                    if (prestigeRealm(realm)) rarity = prestigeRarity(rarity);
                    spawnMobAt(world, terrain, content, mobIndex, rarity, at, realm, nowMillis, rng, 0,
                               kInvalidIndex, std::nullopt, false, {}, Arrival::New);
                    // Re-arm: a flower that stays put keeps drawing them.
                    watch.stillSince = nowMillis;
                }
            }
        }
        next.emplace(e, watch);
    });
    idleUltra_.swap(next);
}

// Spawn the universal mob here.
// Time O(T), space O(S) (including rebuildZones() and spawnMobAt()).
Entity SpawnSystem::spawnUniversalMobHere(World& world, const Terrain& terrain,
                                          const ContentRegistry& content, std::uint16_t mobIndex,
                                          Vec2 position, Realm realm, double nowMillis, Rng& rng) {
    bind(world);
    rebuildZones(content);
    if (!isWorldRealm(realm) || prestigeRealm(realm) || (hosted && !hosted->hosts(realm)) ||
        !std::isfinite(position.x) || !std::isfinite(position.y))
        return NULL_ENTITY;
    return spawnMobAt(world, terrain, content, mobIndex, Rarity::Universal, position, realm, nowMillis,
                      rng, 0, kInvalidIndex, std::nullopt, false, {}, Arrival::Universal,
                      NULL_ENTITY, false, true);
}

// Spawn the universal helper.
// Time O(T), space O(S) (including spawnMobAt()).
Entity SpawnSystem::spawnUniversalHelper(World& world, const Terrain& terrain,
                                         const ContentRegistry& content, Entity root, Vec2 at,
                                         double nowMillis, Rng& rng) {
    const auto* event = world.tryGet<UniversalEvent>(root);
    const auto* type = world.tryGet<MobType>(root);
    const auto* transform = world.tryGet<Transform>(root);
    if (event == nullptr || event->root != root || type == nullptr || transform == nullptr ||
        type->rarity != Rarity::Universal || !world.has<UniversalBoss>(root) || world.has<Dead>(root) ||
        census_.mobs >= mobCap)
        return NULL_ENTITY;
    const std::uint16_t index = type->configIndex;
    const Realm realm = transform->realm;
    // Encounter guardians use the same species at Apex.
    // Normal spawns still enforce the authored floor in spawnMobAt.
    return spawnMobAt(world, terrain, content, index, Rarity::Apex, at, realm, nowMillis, rng, 1,
                      kInvalidIndex, std::nullopt, false, {}, Arrival::New, root, true);
}

// Convert the mob.
// Time O(items + spawns + T), space O(items + spawns + S).
Entity SpawnSystem::convertMob(World& world, const Terrain& terrain, const ContentRegistry& content,
                               Entity mob, std::uint16_t into, double nowMillis, Rng& rng) {
    if (into >= content.mobCount() || !world.isAlive(mob) || world.has<Dead>(mob) ||
        world.has<UniversalEvent>(mob)) {
        return NULL_ENTITY;
    }
    if (world.has<BodySegment>(mob) || world.has<MobPetalRing>(mob) || world.has<Spawner>(mob) ||
        world.has<NestWaves>(mob) || world.has<MobWandRing>(mob) || world.has<WandSummon>(mob)) {
        return NULL_ENTITY;
    }
    const MobType* type = world.tryGet<MobType>(mob);
    const Transform* transform = world.tryGet<Transform>(mob);
    const Health* wounds = world.tryGet<Health>(mob);
    if (type == nullptr || transform == nullptr || wounds == nullptr) return NULL_ENTITY;

    // Copied out first: the create below relocates the rows these live in.
    const Rarity rarity = type->rarity;
    const MobSpawnOptions options = type->spawnOptions;
    const Transform place = *transform;
    const Health before = *wounds;
    const Motion* motion = world.tryGet<Motion>(mob);
    const Vec2 velocity = motion != nullptr ? motion->velocity : Vec2{};
    const Knockback* knockback = world.tryGet<Knockback>(mob);
    const Knockback shove = knockback != nullptr ? *knockback : Knockback{};
    const Afflictions* afflictions = world.tryGet<Afflictions>(mob);
    const Afflictions ailing = afflictions != nullptr ? *afflictions : Afflictions{};
    const Bounty* bounty = world.tryGet<Bounty>(mob);
    std::vector<Bounty::Share> ledger =
        bounty != nullptr ? bounty->contributors() : std::vector<Bounty::Share>{};
    const AmbientMob* ambient = world.tryGet<AmbientMob>(mob);
    const std::optional<AmbientMob> slot =
        ambient != nullptr ? std::optional<AmbientMob>(*ambient) : std::nullopt;
    const DungeonDweller* dweller = world.tryGet<DungeonDweller>(mob);
    const std::optional<DungeonDweller> dungeon =
        dweller != nullptr ? std::optional<DungeonDweller>(*dweller) : std::nullopt;
    const bool keepAwake = world.has<KeepAwake>(mob);
    const bool quiet = world.has<QuietBoss>(mob);

    // Past the boss clock: an eternal turned is the eternal that was already
    // standing, not a new one asking to be let in.
    const std::size_t announced = bossSpawns.size();
    const Entity turned = spawnMobAt(world, terrain, content, into, rarity, place.position, place.realm,
                                     nowMillis, rng, 0, kInvalidIndex, place.angle, false, options,
                                     Arrival::Existing);
    if (turned == NULL_ENTITY) return NULL_ENTITY;
    bossSpawns.resize(announced);
    // Gone in the same breath, so nothing after -- a census, the cull of a
    // second eternal -- ever sees the two side by side.
    world.destroy(mob);
    if (isWorldRealm(place.realm)) {
        --census_.mobs;
        --census_.spawnedTotal;
    }

    Health& health = world.get<Health>(turned);
    health.current = health.max * before.fraction();
    health.flashUntilMillis = before.flashUntilMillis;
    health.invulnerableUntilMillis = before.invulnerableUntilMillis;
    health.hitCooldownUntilMillis = before.hitCooldownUntilMillis;
    world.get<Motion>(turned).velocity = velocity;
    world.get<Knockback>(turned) = shove;
    world.get<Afflictions>(turned) = ailing;
    world.get<Bounty>(turned).replaceContributors(std::move(ledger));
    // The band's slot passes to the new body, and the census list with it:
    // a band mob missing from the world is otherwise read as one that
    // vanished, and its band handed the slot a second time.
    if (slot) {
        world.get<AmbientMob>(turned) = *slot;
        const MobType* turnedType = world.tryGet<MobType>(turned);
        if (turnedType) censusMobs_.transform(mob, turned, turnedType->configIndex);
    } else {
        world.remove<AmbientMob>(turned);
    }
    if (dungeon) world.add<DungeonDweller>(turned, *dungeon);
    if (keepAwake) world.add<KeepAwake>(turned);
    // Announced (or not) as the mob it was: its spawn line is the one chat
    // already had, so its defeat follows that, not the turned spawn's own
    // answer, which the resize above threw away.
    if (quiet != world.has<QuietBoss>(turned)) {
        if (quiet) {
            world.add<QuietBoss>(turned);
        } else {
            world.remove<QuietBoss>(turned);
        }
    }
    return turned;
}

// Divide the mob.
// Time O(n^2 + T), space O(items + pieces + S) (amortized).
bool SpawnSystem::divideMob(World& world, const Terrain& terrain, const ContentRegistry& content,
                            Entity mob, int pieces, double nowMillis, Rng& rng) {
    if (pieces < 2 || !world.isAlive(mob) || !world.has<MobTag>(mob) || world.has<Dead>(mob) ||
        world.has<Undead>(mob) || world.has<Pet>(mob) || world.has<DividedMob>(mob) ||
        world.has<UniversalEvent>(mob)) {
        return false;
    }
    if (world.has<BodySegment>(mob) || world.has<MobPetalRing>(mob) || world.has<Spawner>(mob) ||
        world.has<NestWaves>(mob) || world.has<AmbushNest>(mob) || world.has<DungeonEntrance>(mob) ||
        world.has<MobWandRing>(mob) || world.has<WandSummon>(mob)) {
        return false;
    }
    const MobType* type = world.tryGet<MobType>(mob);
    const Transform* transform = world.tryGet<Transform>(mob);
    const Body* body = world.tryGet<Body>(mob);
    const Health* wounds = world.tryGet<Health>(mob);
    const Bounty* bounty = world.tryGet<Bounty>(mob);
    if (type == nullptr || transform == nullptr || body == nullptr || wounds == nullptr ||
        bounty == nullptr || type->configIndex >= content.mobCount()) {
        return false;
    }
    if (type->rarity == Rarity::Eternal || type->rarity == Rarity::Apex) return false;
    // What a death leaves behind would be left once per piece.
    const MobConfig& config = content.mob(type->configIndex);
    if (config.neverAmbient || harmlessOnContact(config) || config.deathSpawn.present ||
        !config.initialSpawns.empty()) {
        return false;
    }
    if (isWorldRealm(transform->realm) && census_.mobs + pieces - 1 > mobCap) return false;

    // Copied out first: the creates below relocate the rows these live in.
    const std::uint16_t mobIndex = type->configIndex;
    const Rarity rarity = type->rarity;
    const double sizeJitter = type->sizeJitter;
    const Transform place = *transform;
    const Body whole = *body;
    const Health before = *wounds;
    const double xp = bounty->xp;
    std::vector<Bounty::Share> ledger = bounty->contributors();
    const Motion* motion = world.tryGet<Motion>(mob);
    const Vec2 velocity = motion != nullptr ? motion->velocity : Vec2{};
    const MobAi* ai = world.tryGet<MobAi>(mob);
    const std::optional<MobAi> mind = ai != nullptr ? std::optional<MobAi>(*ai) : std::nullopt;
    const Afflictions* afflictions = world.tryGet<Afflictions>(mob);
    Afflictions ailing = afflictions != nullptr ? *afflictions : Afflictions{};
    const ContactDamage* contact = world.tryGet<ContactDamage>(mob);
    const double bite = contact != nullptr ? contact->amount : 0.0;
    const HoleTether* holeTether = world.tryGet<HoleTether>(mob);
    const std::optional<HoleTether> tether =
        holeTether != nullptr ? std::optional<HoleTether>(*holeTether) : std::nullopt;
    const DungeonDweller* dweller = world.tryGet<DungeonDweller>(mob);
    const std::optional<DungeonDweller> dungeon =
        dweller != nullptr ? std::optional<DungeonDweller>(*dweller) : std::nullopt;
    const Lifetime* timer = world.tryGet<Lifetime>(mob);
    const std::optional<Lifetime> lifetime =
        timer != nullptr ? std::optional<Lifetime>(*timer) : std::nullopt;
    const bool keepAwake = world.has<KeepAwake>(mob);
    const bool quiet = world.has<QuietBoss>(mob);
    const bool trial = world.has<TrialMob>(mob);

    std::vector<Entity> bodies{mob};
    for (int i = 1; i < pieces; ++i) {
        // kMaxNestDepth: no clock and no announcement, as the boss it already
        // was, and it brings nothing with it. kInvalidIndex: no band holds a
        // slot for a piece, so unseen it goes for good rather than to sleep.
        const Entity piece =
            spawnMobAt(world, terrain, content, mobIndex, rarity, place.position, place.realm,
                       nowMillis, rng, kMaxNestDepth, kInvalidIndex, place.angle, false);
        if (piece != NULL_ENTITY) bodies.push_back(piece);
    }
    if (bodies.size() < 2) return false;

    const double share = 1.0 / static_cast<double>(bodies.size());
    const double radius = whole.radius * share;
    const double mass = whole.mass * bodyMassForRadius(radius) / bodyMassForRadius(whole.radius);
    for (Bounty::Share& entry : ledger)
        entry.damage *= share;
    ailing.poisonPerSecond *= share;
    for (PoisonStack& stack : ailing.poisonStacks)
        stack.perSecond *= share;

    // Out to a ring whose neighbours just touch. Placed here rather than
    // shoved: the next petal to land replaces a shove, a rock takes none, and
    // two bodies on one exact spot have no direction for separation to push
    // them along, so they would stand stacked for good. Stepped, so a wall
    // stops a piece short rather than letting it out on the far side.
    const double spread = radius / std::sin(kPi * share);
    const double bearing = rng.angle();
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const Entity e = bodies[i];
        Health& health = world.get<Health>(e);
        health = before;
        health.max = before.max * share;
        health.current = before.current * share;
        world.get<Body>(e) = Body{radius, mass};
        world.get<MobType>(e).sizeJitter = sizeJitter * share;
        Bounty& pay = world.get<Bounty>(e);
        pay.xp = xp * share;
        pay.replaceContributors(ledger);
        if (Motion* moving = world.tryGet<Motion>(e)) moving->velocity = velocity;
        if (Afflictions* ailment = world.tryGet<Afflictions>(e)) *ailment = ailing;
        if (ContactDamage* touch = world.tryGet<ContactDamage>(e)) touch->amount = bite * share;
        Vec2 at = place.position;
        stepCollide(terrain, place.realm, at,
                    Vec2::fromAngle(bearing + kTau * static_cast<double>(i) * share, spread),
                    kMobWallRadius, 1.0, true, true);
        world.get<Transform>(e).position = at;
        world.add<DividedMob>(e, DividedMob{static_cast<int>(bodies.size())});
    }

    // What the first body already has, the rest are handed.
    for (std::size_t i = 1; i < bodies.size(); ++i) {
        const Entity piece = bodies[i];
        if (mind) world.get<MobAi>(piece) = *mind;
        if (lifetime) world.add<Lifetime>(piece, *lifetime);
        if (dungeon) world.add<DungeonDweller>(piece, *dungeon);
        if (keepAwake) world.add<KeepAwake>(piece);
        // Pieces of a super that came in silently go out silently.
        if (quiet) world.add<QuietBoss>(piece);
        // Pieces of a chamber mob are the chamber's: the wave is not clear
        // until every one is down, and none of them pays out.
        if (trial) world.add<TrialMob>(piece);
        if (tether) {
            world.add<HoleTether>(piece, *tether);
            // A nest falls with the last of its brood, this piece included.
            if (AmbushNest* nest = world.tryGet<AmbushNest>(tether->hole)) {
                nest->brood.push_back(piece);
            }
        }
    }
    return true;
}

// Plan the sacrifice.
// Time O(zones + types + T), space O(S).
SpawnSystem::Sacrifice SpawnSystem::planSacrifice(World& world, const ContentRegistry& content,
                                                  Rarity rarity, Vec2 at, Realm realm, Rng& rng) {
    bind(world);
    // The band the flower fell in, first match in map order as difficultyAt
    // reads it: its difficulty is the "mob rarity" of the area, and its rows
    // are what lives there.
    const SpawnZone* zone = nullptr;
    for (const SpawnZone& candidate : zones_) {
        if (candidate.realm != realm || candidate.retired) continue;
        if (!zoneContains(candidate.bounds, candidate.polygon, at)) continue;
        zone = &candidate;
        break;
    }
    if (zone == nullptr) return Sacrifice{SacrificeOutcome::NoBand};
    if (!groundTakesSacrifice(zone->difficulty)) return Sacrifice{SacrificeOutcome::LowGround};

    // A Universal sacrifice answers with a Universal encounter: one of the
    // mobs a Universal event could bring here, on the Ultra ground an event
    // stands on. It is not the event clock's to give, so it leaves that clock
    // (universal_spawn.cpp) and every boss clock alone.
    if (rarity == Rarity::Universal) {
        if (prestigeRealm(realm) || zone->prestige) return Sacrifice{SacrificeOutcome::Prestige};
        if (dominantTierForDifficulty(zone->difficulty) != Rarity::Ultra) {
            return Sacrifice{SacrificeOutcome::LowGround};
        }
        std::vector<std::uint16_t> types = universalMobTypes(content, *zone, &at);
        types.erase(std::remove_if(types.begin(), types.end(),
                                   // Choose which types to remove.
                                   // Callback time O(1), space O(1).
                                   [&](std::uint16_t type) {
                                       return type >= content.mobCount() ||
                                              content.mob(type).neverAmbient;
                                   }),
                    types.end());
        if (types.empty()) return Sacrifice{SacrificeOutcome::NoMob};
        Sacrifice plan{SacrificeOutcome::Summoned};
        plan.mobIndex = types[rng.below(static_cast<std::uint32_t>(types.size()))];
        plan.rarity = Rarity::Universal;
        return plan;
    }

    rarity = ladderRarity(rarity);
    // A prestige biome raises the summons a tier as it raises every mob, and
    // refuses an eternal or an apex outright.
    if (prestigeRealm(realm)) {
        if (barredFromPrestige(rarity)) return Sacrifice{SacrificeOutcome::Prestige};
        rarity = prestigeRarity(rarity);
    }
    if ((rarity == Rarity::Eternal || rarity == Rarity::Apex) && topBossTaken(world, rarity, realm)) {
        return Sacrifice{SacrificeOutcome::Taken};
    }

    // A few rolls, because a band may name a permanent fixture outright -- the
    // target dummy -- and a DPS post is not a mob to fight.
    std::uint16_t type = kInvalidIndex;
    for (int attempt = 0; attempt < 8 && type == kInvalidIndex; ++attempt) {
        const std::uint16_t rolled = chooseZoneMobType(content, *zone, at, rarity, rng);
        if (rolled == kInvalidIndex || content.mob(rolled).neverAmbient) continue;
        type = rolled;
    }
    if (type == kInvalidIndex) return Sacrifice{SacrificeOutcome::NoMob};
    Sacrifice plan{SacrificeOutcome::Summoned};
    plan.mobIndex = type;
    // The tier it will actually stand at, the mob's own floor included.
    plan.rarity =
        clampLadderRarity(std::max(rarityIndex(rarity), rarityIndex(content.mob(type).minRarity)));
    if (barredFromPrestige(plan.rarity) && prestigeRealm(realm)) {
        return Sacrifice{SacrificeOutcome::Prestige};
    }
    return plan;
}

// Get the endless apex mob.
// Time O(mobs + T), space O(1) (including replacesIn()).
std::uint16_t SpawnSystem::endlessApexMob(const ContentRegistry& content, const std::string& biome) {
    if (biome.empty()) return kInvalidIndex;
    const std::size_t apex = static_cast<std::size_t>(ladderIndex(Rarity::Apex));
    for (const std::uint16_t standIn : content.standInMobs()) {
        const MobConfig& config = content.mob(standIn);
        if (config.minRarity != Rarity::Apex) continue;
        if (config.replaceBiomes.empty() || !config.replacesIn(biome)) continue;
        if (config.replaceChance[apex] > 0.0) return standIn;
    }
    return kInvalidIndex;
}

// Roll for the disguise.
// Time O(zones + T), space O(1).
SpawnSystem::Disguise SpawnSystem::rollDisguise(const ContentRegistry& content, Vec2 at, Realm realm,
                                                Rng& rng) {
    // The band under the flower, first match in map order as difficultyAt
    // reads it.
    const SpawnZone* zone = nullptr;
    for (const SpawnZone& candidate : zones_) {
        if (candidate.realm != realm || candidate.retired) continue;
        if (!zoneContains(candidate.bounds, candidate.polygon, at)) continue;
        zone = &candidate;
        break;
    }
    if (zone == nullptr) return Disguise{};

    // The band fill's own tier roll (stockZone): the ground's difficulty at
    // neutral luck, stopped at super, and a tier up in a prestige twin. A
    // disguise is meant to blend in, so it is what the band grows and not
    // whatever the wearer's clovers would have made of it.
    Rarity rarity = rollSpawnRarity(zone->difficulty, kNeutralSpawnLuck, rng);
    if (rarityIndex(rarity) > rarityIndex(Rarity::Super)) rarity = Rarity::Super;
    if (zone->prestige) rarity = prestigeRarity(rarity);

    // A few rolls, as the sacrifice takes them: a band may name a permanent
    // fixture outright, and a target dummy is not a mob to pass for.
    for (int attempt = 0; attempt < 8; ++attempt) {
        const std::uint16_t type = chooseZoneMobType(content, *zone, at, rarity, rng);
        if (type == kInvalidIndex || type >= content.mobCount() || content.mob(type).neverAmbient) {
            continue;
        }
        Disguise disguise;
        disguise.mobIndex = type;
        // The tier it would actually stand at, the mob's own floor included.
        disguise.rarity =
            clampLadderRarity(std::max(rarityIndex(rarity), rarityIndex(content.mob(type).minRarity)));
        return disguise;
    }
    return Disguise{};
}

// Spawn the sacrifice.
// Time O(T), space O(S) (including spawnMobAt()).
Entity SpawnSystem::spawnSacrifice(World& world, const Terrain& terrain, const ContentRegistry& content,
                                   const Sacrifice& plan, Vec2 at, Realm realm, double nowMillis,
                                   Rng& rng) {
    if (plan.outcome != SacrificeOutcome::Summoned || plan.mobIndex >= content.mobCount()) {
        return NULL_ENTITY;
    }
    // A Universal sacrifice brings a full Universal encounter -- its stats, its
    // loot, its gallery kill -- and charges no clock at all.
    if (plan.rarity == Rarity::Universal) {
        return spawnMobAt(world, terrain, content, plan.mobIndex, Rarity::Universal, at, realm,
                          nowMillis, rng, 0, kInvalidIndex, std::nullopt, false, {}, Arrival::Universal);
    }
    // Nobody's band: the summon is not part of any band's population, and like
    // every boss it stays live wherever it stands.
    const Entity mob = spawnMobAt(world, terrain, content, plan.mobIndex, plan.rarity, at, realm,
                                  nowMillis, rng, 0, kInvalidIndex, std::nullopt, false);
    if (mob != NULL_ENTITY) chargeBossClock(plan.rarity, realm, nowMillis);
    return mob;
}

// Summon the sacrifice.
// Time O(T), space O(S) (including planSacrifice() and spawnSacrifice()).
SpawnSystem::Sacrifice SpawnSystem::summonSacrifice(World& world, const Terrain& terrain,
                                                    const ContentRegistry& content, Rarity rarity,
                                                    Vec2 at, Realm realm, double nowMillis, Rng& rng) {
    Sacrifice plan = planSacrifice(world, content, rarity, at, realm, rng);
    if (plan.outcome != SacrificeOutcome::Summoned) return plan;
    plan.mob = spawnSacrifice(world, terrain, content, plan, at, realm, nowMillis, rng);
    if (plan.mob == NULL_ENTITY) plan.outcome = SacrificeOutcome::NoMob;
    return plan;
}

// Choose a random band point.
// Time O(zones + T), space O(S) (including zoneContains() and blocked()).
bool SpawnSystem::randomBandPoint(const Terrain& terrain, Realm realm, Rng& rng, Vec2& out) const {
    // Weighted by population, which is area: a point uniform over the realm's
    // bands rather than over the band list.
    double total = 0.0;
    for (const SpawnZone& zone : zones_) {
        if (zone.realm == realm) total += static_cast<double>(zone.targetMobs);
    }
    if (!(total > 0.0)) return false;
    const Rect extent = terrain.realmBounds(realm);
    for (int attempt = 0; attempt < 200; ++attempt) {
        double roll = rng.unit() * total;
        const SpawnZone* zone = nullptr;
        for (const SpawnZone& candidate : zones_) {
            if (candidate.realm != realm || candidate.retired) continue;
            zone = &candidate;
            roll -= static_cast<double>(candidate.targetMobs);
            if (roll < 0.0) break;
        }
        if (zone == nullptr) return false;
        const Vec2 candidate = samplePointInRect(zone->bounds, extent, rng);
        if (!zoneContains(zone->bounds, zone->polygon, candidate)) continue;
        if (inBorderBand(candidate, extent)) continue;
        if (terrain.blocked(candidate, realm)) continue;
        out = candidate;
        return true;
    }
    return false;
}

// Trigger the spawn.
// Time O(zones + bands + T), space O(zones + S) (amortized).
SpawnSystem::TriggeredSpawn SpawnSystem::triggerSpawn(World& world, const Terrain& terrain,
                                                      const ContentRegistry& content,
                                                      const std::vector<Realm>& realms, Rarity rarity,
                                                      Rng& rng, double nowMillis) {
    using Outcome = TriggeredSpawn::Outcome;
    TriggeredSpawn result;
    bind(world);
    rarity = clampLadderRarity(rarityIndex(rarity));
    const bool topTier = rarity == Rarity::Eternal || rarity == Rarity::Apex;
    // What a band's own roll is weighed and its mob chosen at: a band never
    // rolls past super, and an eternal or apex is the super it upgraded.
    const Rarity bandTier = rarityIndex(rarity) > rarityIndex(Rarity::Super) ? Rarity::Super : rarity;

    // Check whether the spawning is eligible.
    // Callback time O(items), space O(1).
    const auto eligible = [&](const SpawnZone& zone) {
        if (zone.retired) return false;
        if (hosted != nullptr && !hosted->hosts(zone.realm)) return false;
        return std::find(realms.begin(), realms.end(), zone.realm) != realms.end();
    };
    // Drawn as overdueApexBand draws: by how much of the tier each band grows,
    // and a tier down at a time when no band grows it at all -- a gentle
    // biome's apex still comes out of its best band.
    std::vector<std::pair<std::uint16_t, double>> bands;
    for (int tier = rarityIndex(bandTier); tier >= 0 && bands.empty(); --tier) {
        for (std::size_t i = 0; i < zones_.size(); ++i) {
            const SpawnZone& zone = zones_[i];
            if (!eligible(zone)) continue;
            const double weight = spawnChanceAtLeast(zone.difficulty, static_cast<Rarity>(tier)) *
                                  static_cast<double>(zone.targetMobs);
            if (weight > 0.0) bands.emplace_back(static_cast<std::uint16_t>(i), weight);
        }
    }
    if (bands.empty()) {
        // No band grows anything at any tier: any band at all, by size.
        for (std::size_t i = 0; i < zones_.size(); ++i) {
            if (eligible(zones_[i])) {
                bands.emplace_back(static_cast<std::uint16_t>(i),
                                   std::max(1.0, static_cast<double>(zones_[i].targetMobs)));
            }
        }
    }
    if (bands.empty()) return result;

    if (topTier) {
        const SpawnZone& any = zones_[bands.front().first];
        if (any.prestige) {
            result.outcome = Outcome::Prestige;
            return result;
        }
        if (topBossTaken(world, rarity, any.realm)) {
            result.outcome = Outcome::BossStanding;
            return result;
        }
    }

    double total = 0.0;
    for (const auto& band : bands)
        total += band.second;
    result.outcome = Outcome::NoRoom;
    for (int attempt = 0; attempt < kZonePlacementAttempts; ++attempt) {
        double roll = rng.unit() * total;
        std::uint16_t zoneIndex = bands.back().first;
        for (const auto& band : bands) {
            roll -= band.second;
            if (roll < 0.0) {
                zoneIndex = band.first;
                break;
            }
        }
        SpawnZone& zone = zones_[zoneIndex];
        const Rect extent = terrain.realmBounds(zone.realm);
        const Vec2 at = samplePointInRect(zone.bounds, extent, rng);
        if (!zoneContains(zone.bounds, zone.polygon, at)) continue;
        if (inBorderBand(at, extent)) continue;
        if (terrain.blocked(at, zone.realm)) continue;
        if (nearAnyPlayer(viewers_, zone.realm, at, kMinSpawnDistance, kPreliminarySpawnRadius)) {
            continue;
        }
        if (crowdedAt(zone.realm, at, kPreliminarySpawnRadius, kMinMobSpawnSpacing, zone)) continue;

        const std::uint16_t type = chooseBandMobType(content, zone, zoneIndex, at, bandTier, rng);
        if (type == kInvalidIndex) continue;
        // A fixture is a DPS post, never a band's boss.
        if (topTier && content.mob(type).neverAmbient) continue;
        const Rarity standing =
            clampLadderRarity(std::max(rarityIndex(rarity), rarityIndex(content.mob(type).minRarity)));
        if (zone.prestige && barredFromPrestige(standing)) continue;

        const SpawnFootprint footprint = spawnFootprint(content, type, standing);
        const std::optional<double> facing =
            wakingFacing(viewers_, zone.realm, at, footprint, kMinSpawnDistance, rng);
        if (!clearOfEveryLap(viewers_, zone.realm, at, footprint, facing, kMinSpawnDistance)) {
            continue;
        }
        const Entity spawned = spawnMobAt(world, terrain, content, type, standing, at, zone.realm,
                                          nowMillis, rng, 0, kInvalidIndex, facing, false);
        if (spawned == NULL_ENTITY) continue;
        // The biome's boss for the next cooldown, as a wild one would be.
        restartBossClock(zone.biome, standing, nowMillis);
        result.outcome = Outcome::Placed;
        result.entity = spawned;
        result.mobIndex = type;
        result.rarity = standing;
        result.realm = zone.realm;
        if (const Transform* placed = world.tryGet<Transform>(spawned)) {
            result.at = placed->position;
        } else {
            result.at = at;
        }
        return result;
    }
    return result;
}

// Look up the spawn mob at the given position.
// Time O(n + T), space O(slots + squads + S).
Entity SpawnSystem::spawnMobAt(World& world, const Terrain& terrain, const ContentRegistry& content,
                               std::uint16_t mobIndex, Rarity rarity, Vec2 position, Realm realm,
                               double nowMillis, Rng& rng, int depth, std::uint16_t zone,
                               std::optional<double> facing, bool clockGated, MobSpawnOptions options,
                               Arrival arrival, Entity universalRoot, bool exactEternalHelper,
                               bool universalHere) {
    const bool inherited = arrival == Arrival::Inherited;
    const bool universalEvent = rarity == Rarity::Universal &&
                                (arrival == Arrival::Universal || inherited);
    if (!content.mobAllowedIn(mobIndex, realm)) return NULL_ENTITY;

    const MobConfig& config = content.mob(mobIndex);
    // A deleted design (or a blank holding its place) never comes back, by
    // whatever path asks: another design's brood naming it, a summon.
    if (config.creationRetired) return NULL_ENTITY;
    // A queen or sameRarity death spawn copies a tier already in the world,
    // even below the species floor or above Apex. Resolve this before stats.
    const bool eternalHelper = exactEternalHelper && universalRoot != NULL_ENTITY &&
                               rarity == Rarity::Eternal;
    if (!inherited && !universalEvent && !eternalHelper) {
        rarity = clampLadderRarity(std::max(rarityIndex(rarity), rarityIndex(config.minRarity)));
    }

    // A prestige biome has no boss clocks and never fields an eternal or an
    // apex, whoever asks -- the console and a sacrifice included, which is why
    // this is not under `clockGated`.
    if (barredFromPrestige(rarity) && prestigeRealm(realm)) return NULL_ENTITY;

    // A wild eternal or apex is its biome's clock's to hand out, and nobody
    // else's. One asked for any other way while that clock is still cooling
    // down -- an operator's console, a band naming a mob whose floor sits
    // above super, a path nobody has written yet -- is gone before it exists:
    // no entity, no announcement, nothing on the wire. The clock's own upgrade
    // only ever asks while it is ready, so it always passes. After the floor,
    // because that is the tier the mob would actually stand at; roots only,
    // as with the announcement, because a centipede's segments carry the
    // head's tier and the head was already let in.
    if (depth == 0 && clockGated && !config.neverAmbient &&
        bossCooldownLeft(rarity, realm, nowMillis) > 0.0) {
        return NULL_ENTITY;
    }

    // On the Rift's ladders in the Custom mode (scalingIn).
    const MobStats stats = rarity == Rarity::Universal
                               ? content.universalMobStats(mobIndex)
                               : content.mobStats(mobIndex, rarity, scalingIn(realm));

    const double jitter = rollSizeJitter(config, rarity, rng);
    const double radius = spawnRadius(stats.radius * jitter, config.visualScale, options.sizeScale,
                                      terrain.realmSize(realm));

    // A mob meets walls as a point, so any open spot will do; resolveCircle
    // is for the callers -- a nest, a script, a summon -- that hand over a
    // point inside one.
    const Vec2 at = universalHere ? position : terrain.resolveCircle(position, kMobWallRadius, realm);
    // A second wall resolution can move a root again at a complex corner.
    // Reject it before creating the encounter if it leaves Ultra ground;
    // segments and summons may extend beyond their root's band as usual.
    if (universalEvent && !universalHere && universalRoot == NULL_ENTITY &&
        dominantTierForDifficulty(difficultyAt(realm, at)) != Rarity::Ultra) {
        return NULL_ENTITY;
    }

    // Held rather than passed straight through: a centipede's body is laid out
    // along its head's facing, and the chain is built once the head is whole.
    // Rolled even when the caller chose it, so the stream stays the same.
    const double rolledAngle = rng.angle();
    const double angle = facing ? *facing : rolledAngle;

    // Mass is area, but it is the TIER's area: the reference derives mass from
    // the config size and the rarity step alone, so a mob that rolled a big
    // body is no harder to knock back than one that rolled a small one.
    const double mass = options.sizeScale == 1.0 ? stats.mass
                                                 : stats.mass * bodyMassForRadius(radius) /
                                                       bodyMassForRadius(stats.radius * jitter);
    // The waves disc's eternals and apexes are many times as tough as a wild one.
    const double maxHealth = stats.health * (realm == kWavesRealm ? waveHealthScale(rarity) : 1.0);
    const double sizeJitter =
        options.sizeScale != 1.0 && stats.radius > 0.0 ? radius / stats.radius : jitter;
    MobAi ai;
    ai.kind = stats.ai;
    ai.aggroRange = stats.aggroRange;
    ai.wanderAngle = rng.angle();
    ai.disguised = config.disguise.present;
    if (realm == kCustomRealm && !customSpawns.reserveMob(world, nowMillis)) return NULL_ENTITY;
    // A wild Digger is an independent ally, with no pet owner or leash.
    const Team team = config.id == "digger" ? Team::Players : Team::Hostiles;
    const Entity e =
        prefab::mob(world, MobType{mobIndex, rarity, sizeJitter, options}, Transform{at, angle, realm},
                    Body{radius, mass}, Faction{team, config.petalRing.combatOrbit},
                    Health{maxHealth, maxHealth}, Armor{stats.armor}, ai);
    if (config.creation) {
        const double lifetime = rarity == Rarity::Apex ? kCustomApexLifetimeMillis
                                                       : kCustomMobLifetimeMillis;
        world.add<CustomSpawn>(e, CustomSpawn{CustomSpawn::Kind::Mob, NULL_ENTITY, nowMillis + lifetime});
    }
    if (stats.evasion > 0.0) world.add<Evasion>(e, Evasion{stats.evasion});
    // The config's cooldown is the gap between deliberate ATTACKS, which the AI
    // owns; touching a mob is throttled by the same rule for every mob.
    //
    // The item spawner is the one mob that is furniture rather than an enemy:
    // the reference excludes it from the contact-damage branch by name, so its
    // `damage: 50` never lands on anyone who walks into it.
    if (!harmlessOnContact(config)) {
        world.add<ContactDamage>(e, ContactDamage{stats.damage, kMobHitIntervalMillis});
    }
    const bool encounter = universalEvent || universalRoot != NULL_ENTITY;
    if (team == Team::Players) world.add<WildDigger>(e);
    if (encounter || team == Team::Players) world.add<KeepAwake>(e);
    if (encounter) {
        const Entity root = universalRoot != NULL_ENTITY ? universalRoot : e;
        world.add<UniversalEvent>(e, UniversalEvent{root});
        if (root == e && rarity == Rarity::Universal) {
            UniversalBoss boss;
            boss.spawnedAtMillis = nowMillis;
            boss.phaseStartedAtMillis = nowMillis;
            world.add<UniversalBoss>(e, boss);
        }
    }
    if (const double undead = mobUndeadMillis(config, rarity); undead > 0.0 && !encounter) {
        world.add<RisesUndead>(e, RisesUndead{undead});
    }
    if (config.intangible) world.add<Intangible>(e);
    if (config.colony) world.add<ColonyMember>(e);

    const bool chainHead = config.segmentCount > 0 && config.segmentBodyIndex != kInvalidIndex;
    if (chainHead) {
        // A head is a segment of its own chain. The follow pass walks from
        // whatever has nothing ahead of it, so a head carrying no link would
        // not be a chain root at all and its body would never be placed.
        BodySegment link;
        link.head = true;
        link.chainHead = e;
        link.sharedHealth = config.sharedSegmentHealth;
        world.add<BodySegment>(e, link);
    }

    // A mob pays the XP of the tier it actually stands at, in any realm.
    Bounty bounty;
    bounty.xp = stats.xp;
    bounty.spawnedAtMillis = nowMillis;
    world.add<Bounty>(e, std::move(bounty));

    world.add<AmbientMob>(e, AmbientMob{nowMillis, zone, nextSpawnOrder_++});
    if (config.neverAmbient) world.add<PermanentFixture>(e);
    if (netIds != nullptr) world.add<NetId>(e, NetId{netIds->next()});

    // The census is the population of the authored MAPS, every one of them --
    // what takeCensus counts, and so what mobCap is held against. Counted
    // here for every map, or a pass waking mobs on any map but the overworld
    // would go straight past the cap before the next census noticed. The arena
    // and the maze are counted by the spawner that fills them.
    if (isWorldRealm(realm)) {
        ++census_.mobs;
        ++census_.spawnedTotal;
    }

    // A ring that is AMMUNITION is fitted at spawn rather than on the first
    // tick the mob thinks: a dandelion standing beyond the AI's LOD stride can
    // still be shot at, and a ring handed out lazily would owe its first seed
    // to whenever the mob next got a turn.
    //
    // The SEATS are resolved here, against this mob's own body; the seeds
    // themselves are created at the very bottom of this function, with the
    // rest of the creates, for the reason stated there.
    if (config.petalRing.present && (config.petalRing.shootOnHit || config.petalRing.combatOrbit)) {
        MobPetalRing ring;
        ring.seats.assign(static_cast<std::size_t>(config.petalRing.countAt(rarity)), NULL_ENTITY);
        ring.reloadAtMillis.assign(ring.seats.size(), 0);
        ring.orbiting = config.petalRing.combatOrbit;
        ring.orbit = radius * config.petalRing.orbitScale;
        ring.seedRadius = radius * config.petalRing.hitScale;
        world.add<MobPetalRing>(e, ring);
    }

    if (depth < kMaxNestDepth) {
        // Universal queens fight with their petal ring, without soldier escorts.
        if (config.periodicSpawn.present &&
            !(rarity == Rarity::Universal && config.id == "queen_ant")) {
            Spawner spawner;
            spawner.childConfigIndex = config.periodicSpawn.mobIndex;
            spawner.rarityOffset = config.periodicSpawn.rarityOffset;
            spawner.intervalMillis = config.periodicSpawn.intervalMillis;
            // Due immediately. The reference starts the clock at zero against a
            // wall-clock `now`, so a queen has a soldier out on the tick she
            // appears rather than standing alone for her first interval.
            spawner.nextSpawnMillis = nowMillis;
            spawner.childLifetimeMillis = config.periodicSpawn.lifetimeMillis;
            spawner.maxAlive = config.periodicSpawn.maxAlive;
            world.add<Spawner>(e, std::move(spawner));
        }
        if (!config.spawnWaves.empty() && (!config.bossSelfWaves || isBossRarity(rarity))) {
            NestWaves waves;
            waves.mobIndex = mobIndex;
            // Seeded full: the first band fires on the first damage the hole
            // takes, and never before it.
            waves.previousHealth = maxHealth;
            world.add<NestWaves>(e, std::move(waves));
        }
        // Armed, with nothing out: the brood waits for a flower (runNests).
        if (config.ambush.present) world.add<AmbushNest>(e);
        // Its wands are what they are on a flower's loadout, and the ring is
        // still only drawn. A ring of ammunition is real bodies and is the
        // other thing entirely.
        if (config.petalRing.present && !config.petalRing.shootOnHit &&
            config.petalRing.petalIndex != kInvalidIndex &&
            content.petal(config.petalRing.petalIndex).hatchesPets()) {
            MobWandRing wands;
            wands.squads.resize(static_cast<std::size_t>(config.petalRing.count));
            world.add<MobWandRing>(e, std::move(wands));
        }
        // Unclaimed: the dungeon is built the first time a flower walks in
        // (DungeonSystem).
        if (config.dungeon.present) world.add<DungeonEntrance>(e).portal = config.dungeon.portal;
    }

    // Last, because each of these is a create() that can relocate the rows the
    // adds above were writing into. Nothing may touch `e` after this -- the
    // chain takes it by value, as a link, and never reads its components.
    //
    // A body is laid out whatever the nesting depth: it is not nest content but
    // the rest of the same animal, so a centipede that is itself an escort
    // still arrives whole rather than as a floating head.
    if (chainHead) {
        spawnBodyChain(world, terrain, content, e, config, rarity, at, realm, angle, nowMillis, rng,
                       depth + 1, options);
    }
    // Here with the other creates, and never above: every one of these
    // relocates the rows the adds at the top of this function were writing
    // into, which is why nothing may touch `e` by component pointer past this
    // line. The ring is re-fetched inside.
    if (config.petalRing.present && (config.petalRing.shootOnHit || config.petalRing.combatOrbit)) {
        spawnRingPetals(world, content, e, config.petalRing, stats, rarity);
    }
    if (depth < kMaxNestDepth) {
        for (const std::uint16_t child : config.initialSpawns) {
            spawnEscort(world, terrain, content, child, rarity, escortSpawnPoint(at, rng), realm, e,
                        nowMillis, rng, depth + 1);
        }
    }

    // EVERY path that puts a mob in the world comes through here, so this is
    // the one place a boss can be announced from and there is no way to add a
    // spawn path that quietly produces one in silence.
    //
    // Apex queens and Diggers get their own line when they emerge. Ordinary
    // escorts, body segments and Universal encounter helpers stay quiet.
    if (depth == 0 || (inherited && rarity == Rarity::Apex && !encounter)) {
        announceIfNotable(world, content, e, mobIndex, rarity, at, realm, zone);
    }
    // Spawn webhooks report only newly active roots.
    if (depth == 0 && onSpawn && arrival != Arrival::Existing && !options.invisible &&
        !config.neverAmbient) {
        onSpawn(mobIndex, rarity, realm);
    }

    return e;
}

// Spawn the body chain.
// Time O(items + T), space O(S) (including spawnMobAt()).
void SpawnSystem::spawnBodyChain(World& world, const Terrain& terrain, const ContentRegistry& content,
                                 Entity head, const MobConfig& config, Rarity rarity, Vec2 headPosition,
                                 Realm realm, double headAngle, double nowMillis, Rng& rng, int depth,
                                 MobSpawnOptions options) {
    // The body's own stats at the HEAD's tier: a mythic centipede is one long
    // mythic animal, not a big head towing a string of common beads.
    const MobStats bodyStats =
        rarity == Rarity::Universal
            ? content.universalMobStats(config.segmentBodyIndex)
            : content.mobStats(config.segmentBodyIndex, rarity, scalingIn(realm));
    const UniversalEvent* encounter = world.tryGet<UniversalEvent>(head);
    const Entity universalRoot = encounter != nullptr ? encounter->root : NULL_ENTITY;
    if (!(bodyStats.radius > 0.0)) return;
    const double segmentRadius =
        spawnRadius(bodyStats.radius, content.mob(config.segmentBodyIndex).visualScale,
                    options.sizeScale, terrain.realmSize(realm));
    // The first bead is spaced off the head's own body, the rest off a bead.
    const Body* headBody = world.tryGet<Body>(head);
    double leaderRadius = headBody != nullptr ? headBody->radius : bodyStats.radius;

    // Straight back from the head's facing, and stepped from the REQUESTED
    // points rather than the resolved ones: a segment nudged out of a wall must
    // not bend the rest of the body around it. The chain pass owns the shape
    // from the next tick onwards, and it starts from a straight animal.
    const Vec2 back = Vec2::fromAngle(headAngle + kPi);

    const Arrival arrival = rarity == Rarity::Universal ? Arrival::Universal : Arrival::New;
    Entity ahead = head;
    Vec2 at = headPosition;
    for (int i = 1; i <= config.segmentCount; ++i) {
        if (census_.mobs >= mobCap) break;
        const double spacing = config.segmentSpacing(leaderRadius, segmentRadius);
        leaderRadius = segmentRadius;
        at = at + back * spacing;
        // Segments belong to the animal, not to the band: the head is the one
        // thing the band counted, and the chain is rebuilt from scratch every
        // time that head comes back to life.
        const Entity segment = spawnMobAt(world, terrain, content, config.segmentBodyIndex, rarity, at,
                                          realm, nowMillis, rng, depth, kInvalidIndex, std::nullopt,
                                          true, options, arrival, universalRoot);
        if (segment == NULL_ENTITY) break;

        BodySegment link;
        link.ahead = ahead;
        link.spacing = spacing;
        link.chainHead = head;
        link.segmentIndex = i;
        link.sharedHealth = config.sharedSegmentHealth;
        world.add<BodySegment>(segment, link);
        // After the add, which relocated the row the spawn had just written.
        // A segment faces the way its head does or the body starts out kinked.
        if (Transform* transform = world.tryGet<Transform>(segment)) transform->angle = headAngle;
        // Both directions, here rather than only in the AI pass that maintains
        // them: a shared-health chain hit on its very first tick has to be
        // walkable from the head before anything has had a chance to think.
        if (BodySegment* leader = world.tryGet<BodySegment>(ahead)) leader->behind = segment;
        ahead = segment;
    }
}

// Update the answer deaths.
// Time O(entities * items + mobs + T), space O(S).
void SpawnSystem::answerDeaths(World& world, const Terrain& terrain, const ContentRegistry& content,
                               const std::vector<Entity>& dead, Rng& rng, double nowMillis, double dt,
                               CommandBuffer& commands) {
    // The remains already lying about grow older first, so what is laid
    // below keeps every second of its own time.
    Query<MobRemains, Lifetime> remains{world};
    // Remove the matching remain.
    // Callback time O(1), space O(1).
    remains.each([&](Entity e, MobRemains&, Lifetime& lifetime) {
        lifetime.remainingSeconds -= dt;
        if (lifetime.remainingSeconds <= 0.0) commands.destroy(e);
    });

    for (const Entity e : dead) {
        const MobType* type = world.tryGet<MobType>(e);
        const Transform* transform = world.tryGet<Transform>(e);
        if (type == nullptr || transform == nullptr) continue;
        const MobConfig& config = content.mob(type->configIndex);
        if (!config.deathSpawn.present && !(config.remainsMillis > 0.0)) continue;
        // Copied out: everything created below may move the corpse's row.
        const Rarity rarity = type->rarity;
        const UniversalEvent* encounter = world.tryGet<UniversalEvent>(e);
        const Entity universalRoot = encounter != nullptr ? encounter->root : NULL_ENTITY;
        const Vec2 at = transform->position;
        const double angle = transform->angle;
        const Realm realm = transform->realm;
        const Body* body = world.tryGet<Body>(e);
        const double drawnRadius = (body != nullptr ? body->radius : 0.0) * config.visualScale;

        if (!type->spawnOptions.invisible && config.remainsMillis > 0.0 && drawnRadius > 0.0 &&
            (!config.creation || customSpawns.reserveField(e))) {
            double seconds = config.remainsMillis / 1000.0;
            if (config.creation) seconds = std::min(kCustomFieldLifetimeSeconds, seconds);
            const Entity shell =
                prefab::remains(world, MobRemains{drawnRadius}, Transform{at, angle, realm}, rarity,
                                Lifetime{seconds});
            if (config.creation) {
                world.add<CustomSpawn>(shell, CustomSpawn{CustomSpawn::Kind::Field, e,
                                                          nowMillis + kCustomFieldLifetimeSeconds * 1000.0});
            }
            if (netIds != nullptr) world.add<NetId>(shell, NetId{netIds->next()});
        }

        if (config.deathSpawn.present && rng.chance(config.deathSpawn.chance)) {
            // Emerge from the dead mob's centre. Ordinary death spawns use
            // the escort ladder; sameRarity explicitly preserves the tier.
            for (int i = 0; i < config.deathSpawn.count; ++i) {
                if (census_.mobs >= mobCap) break;
                // A Digger emerging from a nest keeps the nest's exact
                // rarity, including above Ultra. It is an independent mob,
                // not a helper tied to the now-dead nest.
                const Entity child = config.deathSpawn.sameRarity
                    ? spawnMobAt(world, terrain, content, config.deathSpawn.mobIndex, rarity,
                                 escortSpawnPoint(at, rng), realm, nowMillis, rng, 1,
                                 kInvalidIndex, std::nullopt, false, {}, Arrival::Inherited,
                                 NULL_ENTITY, false, rarity == Rarity::Universal)
                    : spawnEscort(world, terrain, content, config.deathSpawn.mobIndex, rarity,
                                  escortSpawnPoint(at, rng), realm, NULL_ENTITY, nowMillis, rng, 1,
                                  universalRoot);
                if (child == NULL_ENTITY) break;   // the global cap, nothing else
                if (world.has<WildDigger>(child)) world.add<DiggerSpawn>(e, DiggerSpawn{child});
            }
        }
    }
    // Helpers belong to one encounter, including independent centipede
    // segments that would ordinarily become new heads. Removing them is not
    // another death and cannot produce more loot or death-spawned children.
    Query<UniversalEvent> encounters{world};
    // Find the matching encounter.
    // Callback time O(pending), space O(1).
    encounters.each([&](Entity entity, UniversalEvent& event) {
        if (entity == event.root) return;
        if (!world.isAlive(event.root) || world.has<Dead>(event.root) ||
            commands.destroying(event.root)) {
            commands.destroy(entity);
        }
    });
}

Entity SpawnSystem::spawnNestBoss(World& world, const Terrain& terrain, const ContentRegistry& content,
                                  Entity nest, std::uint16_t bossIndex, Vec2 position, Realm realm,
                                  double nowMillis, Rng& rng, int depth) {
    const auto* type = world.tryGet<MobType>(nest);
    if (!type || bossIndex == kInvalidIndex) return NULL_ENTITY;
    const auto* door = world.tryGet<DungeonEntrance>(nest);
    const Rarity tier = door && door->keyRarity ? *door->keyRarity : type->rarity;
    // A Universal queen shares its nest's encounter. A Universal Key starts
    // its own encounter at the selected dungeon location.
    const auto* event = world.tryGet<UniversalEvent>(nest);
    const Entity child = tier == Rarity::Universal && !event
        ? spawnUniversalMobHere(world, terrain, content, bossIndex, position, realm, nowMillis, rng)
        : spawnMobAt(world, terrain, content, bossIndex, tier, position, realm, nowMillis, rng,
                     depth, kInvalidIndex, std::nullopt, false, {}, Arrival::Inherited,
                     event ? event->root : NULL_ENTITY);
    if (child != NULL_ENTITY) world.add<NestQueen>(child);
    return child;
}

// An escort is placed by its NEST, not by a band. It comes up at the parent's
// own centre (escortSpawnPoint, a unit off on a bearing of its own) and walks
// out from there, so it is routinely standing over the band's edge on ground
// no band covers soon after -- which is legal, and deliberately ungated: the
// band chose the nest, and the nest chose these. The same is true of a
// centipede's body segments (spawnBodyChain).
// Spawn the escort.
// Time O(T), space O(S) (including spawnMobAt()).
Entity SpawnSystem::spawnEscort(World& world, const Terrain& terrain, const ContentRegistry& content,
                                std::uint16_t childIndex, Rarity minionTier, Vec2 at, Realm realm,
                                Entity parent, double nowMillis, Rng& rng, int depth,
                                Entity universalRoot) {
    if (census_.mobs >= mobCap) return NULL_ENTITY;
    if (const UniversalEvent* encounter = world.tryGet<UniversalEvent>(parent)) {
        universalRoot = encounter->root;
    }
    // The nest's queen: the first child of the type its config names, by
    // whichever path asks first. She stands at the nest's own tier.
    bool queen = false;
    if (parent != NULL_ENTITY && !world.has<QueenLaid>(parent)) {
        if (const MobType* nest = world.tryGet<MobType>(parent)) {
            queen = nest->configIndex < content.mobCount() &&
                    content.mob(nest->configIndex).queenIndex == childIndex;
        }
    }
    // Only minions take the spawn path's rarity offset and Ultra cap.
    const Entity child = queen
        ? spawnNestBoss(world, terrain, content, parent, childIndex, at, realm, nowMillis, rng, depth)
        : spawnMobAt(world, terrain, content, childIndex, minionRarity(minionTier), at, realm,
                     nowMillis, rng, depth, kInvalidIndex, std::nullopt, true, {}, Arrival::New,
                     universalRoot);
    if (child == NULL_ENTITY || parent == NULL_ENTITY) return child;
    if (queen) world.add<QueenLaid>(parent);

    // The leash, on all three paths that put a child into the world. Dragged
    // past the retreat radius from whatever made it, an escort drops its target
    // and walks back, so a hole cannot be stripped of its defenders by leading
    // them away one at a time (src/ecs/systems/enemyAI.ts:485).
    //
    // The parent's position is read out before the add, which relocates the row
    // it points into.
    Vec2 home = at;
    if (const Transform* anchor = world.tryGet<Transform>(parent)) home = anchor->position;
    // Emerging: it was put down in the middle of its parent, and the two must
    // not shove each other apart while it climbs out.
    world.add<HoleTether>(child, HoleTether{parent, home, false, true});
    return child;
}

// ---------------------------------------------------------------------------
// The tick
// ---------------------------------------------------------------------------

// Update spawn zones and populate visible areas.
// Time O(zones + mobs * viewers + T), space O(mobs + zones + S) (on census ticks, including spawning).
void SpawnSystem::run(World& world, const Terrain& terrain, const ContentRegistry& content,
                      const std::vector<RealmPoint>& players, Rng& rng, double nowMillis, double dt,
                      CommandBuffer& commands) {
    bind(world);
    rebuildZones(content);
    scatterBossClocks(nowMillis);
    gatherViewers(world, players);
    countGlitchCompasses(world, content);

    expireEscorts(dt, commands);
    runNests(world, terrain, content, rng, nowMillis);
    runWandRings(world, terrain, content, rng, nowMillis, commands);

    // EVERY tick, unlike everything else here, because a corpse does not wait:
    // combat marks a mob dead earlier in this very tick and the runtime reaps
    // it at the end of it, so a band that only looked twice a second would
    // miss nineteen kills in twenty and hand their slots to the band-wide
    // top-up instead -- which is to say, to somewhere else entirely.
    bankCasualties(world, terrain, content, viewers_, rng, nowMillis);

    // The census is O(mobs x players) and nothing about a population of a few
    // hundred changes meaningfully inside half a second. Stocking and waking
    // ride with it, in that order, so the whole thing is one pass. The census
    // says what is alive, the top-up writes records for whatever is missing,
    // and waking brings every record somebody can see to life, the new ones
    // included. A band that comes up short is full and awake again within
    // half a second, and the first tick of a cold server is a full map.
    if (nowMillis >= nextPopulationMillis_) {
        nextPopulationMillis_ = nowMillis + kPopulationIntervalMillis;
        cullExtraTopBosses(world, commands);
        spacing_.reset(terrain);
        takeCensus(world, content, viewers_, nowMillis, commands);
        refreshEndlessZones(content, terrain);
        returnVanished(world, terrain, content, viewers_, rng, nowMillis);
        // The one ambient spawn path, and it runs whether or not anybody is
        // anywhere near: the map is full at all times, and that is the whole
        // difference between this and a spawner that follows the players
        // around.
        stockSpawnZones(world, terrain, content, viewers_, rng, nowMillis);
        spawnOverdueApexes(world, terrain, content, viewers_, rng, nowMillis);
        promoteLatent(world, terrain, content, viewers_, viewers_, rng, nowMillis);
        wokenFrom_ = viewers_;
    } else {
        wakeAhead(world, terrain, content, rng, nowMillis);
    }

    // A flower parked on Ultra ground draws a Super of the biome onto itself.
    stepIdleUltraSupers(world, terrain, content, nowMillis, rng);

    // And that is all of it. There is no second pass behind the bands covering
    // the ground the author left unbanded -- a square no band covers grows
    // nothing, which is the point.
    //
    // The ARENA and the MAZE are not that rule's business: they are generated
    // realms with no object layer to draw a band on, and ModeSpawner
    // (mode_spawning.h) fills each one whole, twice a second
    // (kModeSpawnIntervalMillis), through spawnMob().
    // Their mobs are kept alive by the realm-occupied branch of takeCensus
    // rather than by any band, and none of them is ever latent.
}

// Gather the viewers.
// Time O(players * viewers + bodies), space O(players) (amortized).
void SpawnSystem::gatherViewers(World& world, const std::vector<RealmPoint>& players) {
    // Every flower on an authored map, with the two facts a coordinate cannot
    // carry. A client that reported nothing keeps the default box, exactly as
    // the reference's `player.viewportWidth || VIEWPORT_WIDTH` does.
    worldViewers_.clear();
    // Collect matching players.
    // Callback time O(1), space O(1) (amortized).
    playerBodies_->each([&](Entity e, PlayerTag&, Transform& transform) {
        // Every flower on an authored MAP, not only the overworld's: spawn
        // bands exist on every map and each one is stocked for the people
        // looking at it. The arena and the maze are populated whole, by
        // ModeSpawner, so their flowers are not viewers here.
        if (!isWorldRealm(transform.realm)) return;
        Viewer viewer;
        viewer.position = transform.position;
        viewer.realm = transform.realm;
        if (const PlayerLocation* location = world.tryGet<PlayerLocation>(e)) {
            viewer.half = {location->viewport.x * 0.5 + kViewportBuffer,
                           location->viewport.y * 0.5 + kViewportBuffer};
            viewer.viewOffset = location->viewOffset;
        }
        if (const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(e)) {
            viewer.luck = modifiers->luck;
        }
        // The hitbox the spawn clearance is measured from. Size modifiers put
        // it several times over the base, and a spawn gap measured from the
        // centre of a flower that big lands inside it.
        if (const Body* body = world.tryGet<Body>(e)) viewer.radius = body->radius;
        if (const PlayerInput* input = world.tryGet<PlayerInput>(e)) {
            viewer.afk = afkForSpawns(*input);
        }
        worldViewers_.push_back(viewer);
    });

    // The caller's list stays the list -- it decides WHO the bands are stocked
    // and the population kept for -- and each entry is only paired with the
    // flower standing on it. One that pairs with nothing is a bare coordinate
    // from a harness, and keeps the defaults above.
    viewers_.clear();
    viewers_.reserve(players.size());
    realmOccupied_.fill(false);
    for (const RealmPoint& player : players) {
        realmOccupied_[realmIndex(player.realm)] = true;
        if (!isWorldRealm(player.realm)) continue;
        const Vec2 position = player.position;
        Viewer viewer;
        viewer.position = position;
        // The realm is the caller's fact about the point, not something the
        // pairing below discovers: a coordinate on a second map's door and
        // the same numbers in the overworld are two different places, and a
        // viewer filed under the wrong one stocks the wrong map.
        viewer.realm = player.realm;
        double nearestDistSq = kViewerMatchRadius * kViewerMatchRadius;
        for (const Viewer& candidate : worldViewers_) {
            if (candidate.realm != player.realm) continue;
            const double distSq = distanceSq(candidate.position, position);
            if (distSq > nearestDistSq) continue;
            nearestDistSq = distSq;
            viewer.half = candidate.half;
            viewer.viewOffset = candidate.viewOffset;
            viewer.luck = candidate.luck;
            viewer.radius = candidate.radius;
            viewer.afk = candidate.afk;
        }
        viewers_.push_back(viewer);
    }
}

// Count the glitch compasses.
// Time O(clocks + bodies + bytes), space O(clocks + bytes).
void SpawnSystem::countGlitchCompasses(World& world, const ContentRegistry& content) {
    glitchCompassCut_.assign(bossClocks_.size(), 0.0);
    const std::uint16_t glitch = content.petalIndex("glitch_compass");
    if (glitch == kInvalidIndex) return;
    // Process each player.
    // Callback time O(1), space O(1).
    playerBodies_->each([&](Entity e, PlayerTag&, Transform& transform) {
        if (world.has<Dead>(e)) return;
        const std::uint16_t slot = realmBiome_[realmIndex(transform.realm)];
        if (slot >= glitchCompassCut_.size()) return;
        const Loadout* loadout = world.tryGet<Loadout>(e);
        if (loadout == nullptr) return;
        // The active row only: a compass in storage is carried, not worn.
        for (int i = 0; i < kLoadoutActiveSlots; ++i) {
            const LoadoutSlot& worn = loadout->slots[static_cast<std::size_t>(i)];
            if (worn.configIndex == glitch) {
                glitchCompassCut_[slot] += glitchCompassApexCutMillis(worn.rarity);
            }
        }
    });
}

// Get the luckiest band centre.
// Time O(zones * viewers), space O(1).
bool SpawnSystem::luckiestBandCentre(Realm realm, Vec2 from, Vec2& out) const {
    bool found = false;
    double bestScore = 0.0;
    double bestGap = 0.0;
    for (const SpawnZone& zone : zones_) {
        if (zone.realm != realm || zone.retired) continue;
        // The bounding box's centre: the same point the band's luck is
        // charged from (spawnInZone).
        const Vec2 centre{zone.bounds.x + zone.bounds.w * 0.5, zone.bounds.y + zone.bounds.h * 0.5};
        const double score = tierValueForDifficulty(zone.difficulty) +
                             luckTierDrift(nearestViewerLuck(worldViewers_, realm, centre));
        const double gap = distanceSq(centre, from);
        const bool better =
            !found || score > bestScore + 1e-9 || (score > bestScore - 1e-9 && gap < bestGap);
        if (!better) continue;
        found = true;
        bestScore = score;
        bestGap = gap;
        out = centre;
    }
    return found;
}

// Get the apex cooldown maximum time in milliseconds.
// Time O(1), space O(1).
double SpawnSystem::apexCooldownMaxMillis(std::uint16_t slot) const {
    return std::max(kApexSpawnCooldownMinMillis,
                    kApexSpawnCooldownMaxMillis - glitchCompassCutMillis(slot));
}

// Expire the escorts.
// Time O(entities), space O(1).
void SpawnSystem::expireEscorts(double dt, CommandBuffer& commands) {
    doomed_.clear();
    // Collect matching entities.
    // Callback time O(1), space O(1) (amortized).
    escorts_->each([&](Entity e, AmbientMob&, Lifetime& lifetime) {
        // A zero remainder means "no timer": only nest escorts are given one,
        // and an ambient mob must not evaporate because the field defaulted.
        if (lifetime.remainingSeconds <= 0.0) return;
        lifetime.remainingSeconds -= dt;
        if (lifetime.remainingSeconds <= 0.0) doomed_.push_back(e);
    });
    // Destroyed, not killed: an escort running out of time is bookkeeping, and
    // marking it Dead would pay out XP and loot for a mob nobody fought.
    for (const Entity e : doomed_)
        commands.destroy(e);
}

// Count the mobs in each spawn band.
// Time O(mobs * viewers + cellRefs + T), space O(mobs + cellRefs + S) (including placement checks).
void SpawnSystem::takeCensus(World& world, const ContentRegistry& content,
                             const std::vector<Viewer>& viewers, double nowMillis,
                             CommandBuffer& commands) {
    census_.mobs = 0;
    doomed_.clear();

    // Band mobs the last census counted that are gone now. A KILLED one was
    // banked and taken off the list the tick it died, and one put to sleep was
    // never put on it, so anything missing was removed some other way -- an
    // operator's killall, the cull of a second eternal -- and its band is owed
    // the slot back where it stood (returnVanished).
    vanished_.clear();
    for (const CensusMob& tracked : censusMobs_) {
        if (!world.isAlive(tracked.entity)) vanished_.push_back(tracked);
    }
    censusMobs_.clear();

    // Recounted from the world rather than tracked through every death: a mob
    // dies in combat, is reaped by the runtime and is never reported here, so
    // a running total would drift downward forever and its band would stop
    // replacing anything.
    for (SpawnZone& zone : zones_)
        zone.liveMobs = 0;

    // Nobody connected means nobody has failed to see anything. The reference's
    // near-a-player test answers true when its box list is empty, and that
    // permissive default is what keeps an unattended server populated instead
    // of emptying itself and handing the next arrival a barren map.
    const bool unattended = viewers.empty();

    ambient_->each(
        // Count matching mobs.
        // Callback time O(viewers + cells + newSlots), space O(S) (including seenBy() and add()).
        [&](Entity e, MobTag&, Transform& transform, Body& body, MobType& type, AmbientMob& ambient) {
            // An arena or maze mob is kept for as long as anyone is in its realm:
            // those realms are populated whole rather than by viewport, and the
            // reference exempts their mobs from the distance despawn on the same
            // condition (mazeSpawner.ts hasMazePlayers). Once the realm empties
            // the usual grace period runs and the population drains.
            if (!isWorldRealm(transform.realm)) {
                if (realmOccupied_[realmIndex(transform.realm)] || world.has<WildDigger>(e)) {
                    ambient.lastNearPlayerMillis = nowMillis;
                } else if (nowMillis - ambient.lastNearPlayerMillis >= kMobDespawnDelayMillis) {
                    doomed_.push_back(e);
                }
                return;
            }
            // Each flower's OWN box, not one 1920x1080 rectangle for everybody: a
            // mob at the edge of an ultrawide screen is being drawn, and starting
            // its recycle clock is what makes it blink out in front of its owner
            // (src/server/playerState.ts:1041). Grown past the WAKE box by
            // kLatentSleepMargin, so nothing promoteLatent wakes is already
            // outside it.
            // An Undead mob is dying on a clock and owes its killer a death: it
            // stays up until it has had it, rather than going back to a record
            // that would wake whole.
            const bool nearAnyone = unattended || world.has<KeepAwake>(e) || world.has<Undead>(e) ||
                                    seenBy(viewers, transform.realm, transform.position,
                                           kLatentWakeMargin + kLatentSleepMargin);

            // A band mob goes back to being a record, which loses nothing, so it
            // goes soon; anything else is destroyed for good, so it gets longer.
            const bool sleeps = ambient.zone < zones_.size();
            const double graceMillis = sleeps ? kLatentSleepDelayMillis : kMobDespawnDelayMillis;
            // An endless realm's super is its stock (SpawnZone::supersAreStock) --
            // and so is one there that no band holds: a centipede's segments, a
            // nest's queen, a chain's promoted head. Judged by the realm, not the
            // band, or those were boss-awake forever, simulated wherever they
            // were left and re-baking the far terrain under them every tick.
            const bool stockSuper =
                type.rarity == Rarity::Super &&
                ((sleeps && zones_[ambient.zone].supersAreStock) || endlessRealm(transform.realm));
            if (nearAnyone) {
                ambient.lastNearPlayerMillis = nowMillis;
            } else if (nowMillis - ambient.lastNearPlayerMillis >= graceMillis &&
                       !alwaysAwake(content, type, prestigeRealm(transform.realm) || stockSuper)) {
                // Nobody has been near it for the grace period, so it stops being
                // an entity. Whether that is the END of it depends on whether a
                // band is holding a slot for it: one the band placed goes back
                // into that band's records AT THE POSITION IT WANDERED TO, so the
                // map stays exactly as full as it was and the mob is still there
                // to be found. A nest's escort, a centipede's segment, an arena
                // mob or something an operator conjured has no band, and is simply
                // destroyed as it always was.
                if (sleeps) {
                    SpawnZone& zone = zones_[ambient.zone];
                    zone.latent.push_back(
                        LatentMob{transform.position, nowMillis, type.configIndex, type.rarity, true});
                    ++census_.demotedTotal;
                    sleepers_.push_back(e);
                }
                // Left out of the counts on purpose: it is on its way out, and
                // counting it would suppress the replacement spawn for one pass.
                doomed_.push_back(e);
                return;
            }

            ++census_.mobs;
            if (ambient.zone < zones_.size()) {
                ++zones_[ambient.zone].liveMobs;
                censusMobs_.add(CensusMob{e, transform.position, ambient.zone, type.configIndex});
            }
            // The placement record the stocking pass spaces its next spawns
            // against.
            spacing_.add(transform.realm, transform.position, body.radius);
        });

    // What a sleeping mob brought with it goes to sleep with it: a centipede's
    // body and a nest's escorts hold no slot of their own, and the record
    // wakes with a fresh set. Left to their own, longer clock they would
    // outlive their head by up to half a minute -- counted against the cap,
    // and a headless chain promotes its first bead to a head of its own.
    if (!sleepers_.empty()) {
        std::sort(sleepers_.begin(), sleepers_.end());
        // Already going, on its own clock or as a sleeper, and so not counted.
        std::sort(doomed_.begin(), doomed_.end());
        const std::size_t goneAlready = doomed_.size();
        // Get the slept.
        // Callback time O(log items), space O(1).
        const auto slept = [&](Entity parent) {
            return std::binary_search(sleepers_.begin(), sleepers_.end(), parent);
        };
        // Mark the follower for removal and update the mob count.
        // Callback time O(1), space O(1) (amortized).
        const auto follow = [&](Entity e) {
            doomed_.push_back(e);
            --census_.mobs; // it was counted on the walk above
        };
        // Process each mob.
        // Callback time O(log items), space O(1).
        dependents_->each([&](Entity e, MobTag&, AmbientMob&) {
            if (std::binary_search(doomed_.begin(),
                                   doomed_.begin() + static_cast<std::ptrdiff_t>(goneAlready), e)) {
                return;
            }
            const BodySegment* link = world.tryGet<BodySegment>(e);
            if (link != nullptr && link->chainHead != e && slept(link->chainHead)) {
                follow(e);
                return;
            }
            const HoleTether* tether = world.tryGet<HoleTether>(e);
            if (tether != nullptr && slept(tether->hole)) follow(e);
        });
        sleepers_.clear();
    }

    for (const Entity e : doomed_)
        commands.destroy(e);
    census_.despawnedTotal += static_cast<int>(doomed_.size());

    census_.latent = latentCount();
}

// Check for nearby mobs at the proposed spawn point.
// Time O(cells + entries + latent), space O(candidates).
bool SpawnSystem::crowdedAt(Realm realm, Vec2 position, double halfSize, double extraGap,
                            const SpawnZone& zone) const {
    if (spacing_.occupied(realm, position, halfSize, extraGap)) return true;
    // The band's own records. They carry no radius -- a record is a type and a
    // point, and the body it will grow is rolled when it wakes -- so they are
    // spaced by the same nominal gap two spawn ATTEMPTS are, which is what
    // keeps a stocked band from settling into clumps.
    const double reach = halfSize + kPreliminarySpawnRadius + extraGap;
    const double reachSq = reach * reach;
    for (const LatentMob& record : zone.latent) {
        if (distanceSq(record.position, position) < reachSq) return true;
    }
    return false;
}

// Note the live band mob.
// Time O(cells + newSlots), space O(S) (including add()).
void SpawnSystem::noteLiveBandMob(World& world, Entity e, std::uint16_t zone) {
    const Transform* transform = world.tryGet<Transform>(e);
    if (transform == nullptr) return;
    const Body* body = world.tryGet<Body>(e);
    spacing_.add(transform->realm, transform->position, body != nullptr ? body->radius : 0.0);
    if (zone < zones_.size()) {
        const MobType* type = world.tryGet<MobType>(e);
        censusMobs_.add(CensusMob{e, transform->position, zone,
                                  type != nullptr ? type->configIndex : kInvalidIndex});
    }
}

// Check whether a viewer can see the position.
// Time O(viewers), space O(1).
bool SpawnSystem::seenBy(const std::vector<Viewer>& viewers, Realm realm, Vec2 position,
                         double margin) const {
    for (const Viewer& viewer : viewers) {
        if (viewer.realm != realm) continue;
        const Vec2 offset = position - viewer.viewCentre();
        if (std::abs(offset.x) <= viewer.half.x + margin &&
            std::abs(offset.y) <= viewer.half.y + margin) {
            return true;
        }
    }
    return false;
}

// Forget the realm.
// Time O(items + zones * mobs + T), space O(S) (including removeIf()).
void SpawnSystem::forgetRealm(Realm realm) {
    // Check the in realm.
    // Callback time O(1), space O(1).
    const auto inRealm = [&](const CensusMob& tracked) {
        return tracked.zone < zones_.size() && zones_[tracked.zone].realm == realm;
    };
    censusMobs_.removeIf(inRealm);
    vanished_.erase(std::remove_if(vanished_.begin(), vanished_.end(), inRealm), vanished_.end());
    for (SpawnZone& zone : zones_) {
        if (zone.realm != realm) continue;
        zone.latent.clear();
        zone.liveMobs = 0;
    }
}

// Run the wand rings.
// Time O(n^3 + T), space O(n^2 + S) (amortized).
void SpawnSystem::runWandRings(World& world, const Terrain& terrain, const ContentRegistry& content,
                               Rng& rng, double nowMillis, CommandBuffer& commands) {
    // Found from the summon's side, as a dandelion's orphaned seeds are: a
    // caster that despawned is destroyed with no chance to run anything. It
    // goes the way its caster went, so a kill pops the lot and a mob being
    // recycled takes them along without a word.
    wandSummons_->collect(scratchChildren_);
    for (const Entity summon : scratchChildren_) {
        const Entity caster = world.get<WandSummon>(summon).caster;
        if (!world.isAlive(caster))
            commands.destroy(summon);
        else if (world.has<Dead>(caster))
            world.add<Dead>(summon);
    }

    // Snapshotted, and every pointer below read afresh after a spawn, for the
    // reason runNests gives.
    wandRings_->collect(scratchChildren_);
    for (const Entity caster : scratchChildren_) {
        MobWandRing* ring = world.tryGet<MobWandRing>(caster);
        const Transform* transform = world.tryGet<Transform>(caster);
        const MobType* type = world.tryGet<MobType>(caster);
        const MobAi* brain = world.tryGet<MobAi>(caster);
        if (ring == nullptr || transform == nullptr || type == nullptr || brain == nullptr ||
            ring->squads.empty()) {
            continue;
        }
        for (std::vector<Entity>& squad : ring->squads) {
            std::size_t kept = 0;
            for (const Entity pet : squad) {
                if (world.isAlive(pet) && !world.has<Dead>(pet)) squad[kept++] = pet;
            }
            squad.resize(kept);
        }

        // A wand is raised at somebody. A boss stays awake with nobody near,
        // and a squad out in an empty field would only stand there until the
        // no-band rule took it, for the next one to replace.
        if (brain->target == NULL_ENTITY || nowMillis < ring->nextRollMillis) continue;
        const std::uint16_t wandIndex = content.mob(type->configIndex).petalRing.petalIndex;
        const double reload = content.petalStats(wandIndex, type->rarity).reloadMillis;
        ring->nextRollMillis = nowMillis + reload / static_cast<double>(ring->squads.size());
        const std::size_t wand = ring->nextWand;
        ring->nextWand = (wand + 1) % ring->squads.size();
        if (!ring->squads[wand].empty()) continue;

        const std::vector<std::uint16_t> fighters =
            content.randomPetFighters(minionRarity(type->rarity));
        if (fighters.empty()) continue;

        const Rarity rarity = type->rarity;
        const Vec2 anchor = transform->position;
        const Realm realm = transform->realm;
        const Entity target = brain->target;
        const double sight = brain->aggroRange;
        const auto choices = static_cast<std::uint32_t>(fighters.size());
        const int count = content.petal(wandIndex).rollPetCount(rng);
        std::vector<Entity> squad;
        for (int i = 0; i < count; ++i) {
            // kMaxNestDepth: what comes out brings nothing with it. A queen out
            // of a wand lays no soldiers of her own, and those would pay.
            const Entity pet = spawnEscort(world, terrain, content, fighters[rng.below(choices)],
                                           rarity, escortSpawnPoint(anchor, rng), realm, caster,
                                           nowMillis, rng, kMaxNestDepth);
            if (pet == NULL_ENTITY) break;
            // Fights for the caster whatever it is in the wild, as a flower's
            // pet does: a neutral one would otherwise stand by until it was hit.
            if (MobAi* mind = world.tryGet<MobAi>(pet)) {
                if (mind->kind == AiKind::Neutral) mind->kind = AiKind::Hostile;
                mind->aggroRange = std::max(mind->aggroRange, sight);
                mind->target = target;
            }
            // The whole animal. A centipede's every segment carries a bounty of
            // its own, and each would pay out for a body nothing else does.
            const Vec2 head = world.get<Transform>(pet).position;
            for (Entity body = pet; body != NULL_ENTITY;) {
                tameWandSummon(world, content, body, caster, head);
                squad.push_back(body);
                const BodySegment* link = world.tryGet<BodySegment>(body);
                body = link != nullptr ? link->behind : NULL_ENTITY;
            }
        }
        if (MobWandRing* again = world.tryGet<MobWandRing>(caster)) again->squads[wand] = squad;
    }
}

// Run the nests.
// Time O(n^3 + T), space O(entities + S) (amortized).
void SpawnSystem::runNests(World& world, const Terrain& terrain, const ContentRegistry& content,
                           Rng& rng, double nowMillis) {
    // Both loops snapshot their nests first: spawning an escort creates
    // entities, which relocates the very columns the query would be walking.
    spawners_->collect(scratchChildren_);
    for (const Entity nest : scratchChildren_) {
        Spawner* spawner = world.tryGet<Spawner>(nest);
        const Transform* transform = world.tryGet<Transform>(nest);
        const MobType* type = world.tryGet<MobType>(nest);
        if (spawner == nullptr || transform == nullptr || type == nullptr) continue;

        // Handles rather than a counter: a counter leaks a slot every time a
        // child dies somewhere else, and the nest goes quiet forever.
        std::size_t live = 0;
        for (const Entity child : spawner->children) {
            if (world.isAlive(child)) spawner->children[live++] = child;
        }
        spawner->children.resize(live);

        // Weighed every tick, not only when a child is due, so "the last
        // player to hit it" means the last one and not the biggest hitter
        // over a whole interval.
        const Entity hitter =
            freshestAttacker(world, world.tryGet<Bounty>(nest), transform->realm, spawner->ledgerSeen);
        if (hitter != NULL_ENTITY) spawner->lastAttacker = hitter;

        if (nowMillis < spawner->nextSpawnMillis) continue;
        spawner->nextSpawnMillis = nowMillis + std::max(1.0, spawner->intervalMillis);
        if (static_cast<int>(live) >= spawner->maxAlive) continue;

        // Read everything out before spawning: `spawner` points into an
        // archetype column and does not survive a create().
        const std::uint16_t childIndex = spawner->childConfigIndex;
        const Rarity childRarity = clampLadderRarity(rarityIndex(type->rarity) + spawner->rarityOffset);
        const double lifetimeMillis = spawner->childLifetimeMillis;
        const Vec2 anchor = transform->position;
        const Realm nestRealm = transform->realm;
        const Entity attacker = attackerUsable(world, spawner->lastAttacker, nestRealm)
                                    ? spawner->lastAttacker
                                    : NULL_ENTITY;

        // Out of the middle of her, like every other escort. gardn lays a
        // queen's soldier one body radius behind her; this game's rule is that
        // anything a mob spawns comes up out of its centre.
        const Entity child =
            spawnEscort(world, terrain, content, childIndex, childRarity, escortSpawnPoint(anchor, rng),
                        nestRealm, nest, nowMillis, rng, 1);
        if (child == NULL_ENTITY) continue;
        provokeIfNeutral(world, child, attacker);
        if (lifetimeMillis > 0.0) {
            world.add<Lifetime>(child, Lifetime{lifetimeMillis / 1000.0});
        }
        if (Spawner* again = world.tryGet<Spawner>(nest)) again->children.push_back(child);
    }

    waveNests_->collect(scratchChildren_);
    for (const Entity nest : scratchChildren_) {
        NestWaves* waves = world.tryGet<NestWaves>(nest);
        const Transform* transform = world.tryGet<Transform>(nest);
        const MobType* type = world.tryGet<MobType>(nest);
        const Health* health = world.tryGet<Health>(nest);
        if (waves == nullptr || transform == nullptr || type == nullptr || health == nullptr) {
            continue;
        }

        std::size_t live = 0;
        for (const Entity child : waves->children) {
            if (world.isAlive(child)) waves->children[live++] = child;
        }
        waves->children.resize(live);

        // A hole answers damage, not a clock. Healing (or being spawned) only
        // moves the mark, so an untouched hole never sends anything at all.
        const double current = health->current;
        const double previous = waves->previousHealth;
        waves->previousHealth = current;
        // Weighed every tick, band or no band, so a share's growth is always
        // this tick's hit and never a heal or a refused swing banked earlier.
        const Entity attacker =
            freshestAttacker(world, world.tryGet<Bounty>(nest), transform->realm, waves->ledgerSeen);
        if (current >= previous) continue;

        const MobConfig& config = content.mob(waves->mobIndex);
        if (config.spawnWaves.empty()) continue;

        // Everything the nest owns is read out here: `waves`, `health` and
        // `transform` all point into an archetype column and do not survive the
        // first create() below. The wave lists live in the registry rather than
        // in the world, so they are safe to walk while entities are appearing.
        const int lastWave = static_cast<int>(config.spawnWaves.size()) - 1;
        const double maxHealth = health->max > 0.0 ? health->max : 1.0;
        const Rarity nestRarity = type->rarity;
        const Vec2 anchor = transform->position;
        const Realm nestRealm = transform->realm;

        // Both ends are clamped into the list. An overkill drives `current` far
        // negative, and an unclamped end index turns the loop below into
        // millions of iterations that all just skip -- a flat-heap CPU hang.
        const int startBand =
            std::min(lastWave, static_cast<int>(std::floor(previous / maxHealth * lastWave)));
        const int endBand = std::max(0, static_cast<int>(std::ceil(current / maxHealth * lastWave)));

        // Counted DOWN from the health the hole had, so the band escalates as it
        // is worn away and one big hit releases every band it crossed at once.
        for (int band = startBand; band >= endBand; --band) {
            const int index = lastWave - band;
            if (index < 0 || index > lastWave) continue;
            const auto& wave = config.spawnWaves[static_cast<std::size_t>(index)];
            // Healing can cross a band again. A dedicated queen wave fires
            // once, even when the nest has healed since she emerged.
            if (wave.size() == 1 && wave.front() == config.queenIndex && world.has<QueenLaid>(nest)) {
                continue;
            }
            for (const std::uint16_t member : wave) {
                const Vec2 at = escortSpawnPoint(anchor, rng);
                const Entity child =
                    spawnEscort(world, terrain, content, member, nestRarity, at, nestRealm, nest,
                                nowMillis, rng, 1);
                if (child == NULL_ENTITY) break; // the global cap, nothing else
                if (config.bossSelfWaves) {
                    // Rocks and Bubbles cannot walk out. Launch along the escort's
                    // random bearing until both bodies clear the collision buffer.
                    const double clearance = world.get<Body>(nest).radius +
                                             world.get<Body>(child).radius + kMobCollisionBuffer;
                    world.get<HoleTether>(child).launchRemaining =
                        (at - anchor).normalized() * clearance;
                }
                // Already angry with whoever dug into the nest this tick.
                provokeIfNeutral(world, child, attacker);
                if (NestWaves* again = world.tryGet<NestWaves>(nest)) {
                    again->children.push_back(child);
                }
            }
        }

        if (NestWaves* again = world.tryGet<NestWaves>(nest)) {
            again->nextWave = static_cast<std::uint16_t>(std::max(0, lastWave - endBand));
        }
    }

    // Ambush nests. Silent until a flower comes right up to one, then the
    // whole brood at once, and nothing after that. The nest's DEATH is not
    // decided here: it falls on the tick its last defender does, in combat
    // (CombatSystem::collapseClearedNest), so all this pass owns is when it
    // opens and what becomes of one whose brood went away unbeaten.
    ambushNests_->collect(scratchChildren_);
    for (const Entity nest : scratchChildren_) {
        AmbushNest* ambush = world.tryGet<AmbushNest>(nest);
        const Transform* transform = world.tryGet<Transform>(nest);
        const Body* body = world.tryGet<Body>(nest);
        const MobType* type = world.tryGet<MobType>(nest);
        if (ambush == nullptr || transform == nullptr || body == nullptr || type == nullptr) {
            continue;
        }

        if (ambush->released) {
            std::size_t live = 0;
            for (const Entity member : ambush->brood) {
                if (world.isAlive(member) && !world.has<Dead>(member)) {
                    ambush->brood[live++] = member;
                }
            }
            ambush->brood.resize(live);
            if (live > 0) continue;
            // Out, every one of them gone, and the nest still standing: they
            // were taken away rather than beaten -- recycled with nobody near,
            // or removed by an operator -- because a brood killed to the last
            // takes its nest with it before this pass ever runs. Armed again,
            // on a clean ledger: credit for a fight nobody finished is no
            // share of the next one.
            ambush->released = false;
            ambush->broodHealth = 0;
            if (Bounty* bounty = world.tryGet<Bounty>(nest)) bounty->replaceContributors({});
            // A fresh brood brings a fresh queen. Last: the remove moves the
            // row `ambush` points into.
            if (world.has<QueenLaid>(nest)) world.remove<QueenLaid>(nest);
            continue;
        }

        const MobConfig& config = content.mob(type->configIndex);
        const AmbushSpec& spec = config.ambush;
        if (!spec.present) continue;
        // Read out before the first create() below, which relocates every row
        // these point into.
        const Vec2 mouth = transform->position;
        const Realm nestRealm = transform->realm;
        // One soldier fire ant is the queen. Its siblings come out a tier
        // lower, stopping at Common.
        const Rarity minionTier = spec.mobIndex == config.queenIndex
            ? downgradeRarity(type->rarity) : type->rarity;
        const double rim = body->radius * (1.0 + spec.triggerRadiusScale);

        // Edge to edge, so a flower grown huge by its petals springs it from
        // as far off as it LOOKS; the gap itself is in the hole's own radii,
        // so it grows with the hole -- size roll included -- and a super hole
        // isn't sprung only by a flower already standing on its rim.
        Entity intruder = NULL_ENTITY;
        livingFlowers_->each(
            // Inspect the health of the player.
            // Callback time O(1), space O(1).
            [&](Entity flower, PlayerTag&, Transform& at, Body& flowerBody, Health& health) {
                if (intruder != NULL_ENTITY || at.realm != nestRealm || !health.alive()) return;
                const double reach = rim + flowerBody.radius;
                if (distanceSq(at.position, mouth) <= reach * reach) intruder = flower;
            });
        if (intruder == NULL_ENTITY) continue;

        double broodHealth = 0;
        for (int i = 0; i < spec.count; ++i) {
            const Entity child =
                spawnEscort(world, terrain, content, spec.mobIndex, minionTier,
                            escortSpawnPoint(mouth, rng), nestRealm, nest, nowMillis, rng, 1);
            if (child == NULL_ENTITY) break; // the global cap, nothing else
            // A hostile brood finds the flower on its own; a neutral one is
            // told who walked up.
            provokeIfNeutral(world, child, intruder);
            if (const Health* health = world.tryGet<Health>(child)) broodHealth += health->max;
            if (AmbushNest* again = world.tryGet<AmbushNest>(nest)) again->brood.push_back(child);
        }
        // Released even when the cap let nothing out: the empty brood re-arms
        // it on the next pass, which is the retry.
        if (AmbushNest* again = world.tryGet<AmbushNest>(nest)) {
            again->released = true;
            again->broodHealth = broodHealth;
        }
    }
}

// ---------------------------------------------------------------------------
// Spawn rectangles
// ---------------------------------------------------------------------------

// Resolve the zone rows.
// Time O(n^2 log n), space O(rows + bytes) (amortized).
void SpawnSystem::resolveZoneRows(SpawnZone& zone, const std::vector<ZoneMobEntry>& rows,
                                  const std::string& mapId, const ContentRegistry& content) {
    zone.resolved.clear();
    zone.resolved.reserve(rows.size());
    for (const ZoneMobEntry& row : rows) {
        SpawnZone::ResolvedRow resolved;
        resolved.weight = row.weight;
        resolved.group = content.mobGroupIndex(row.name);
        // Groups win over mob ids, so naming a group is unambiguous
        // even if some mob shares its name.
        if (resolved.group == kInvalidIndex) resolved.mob = content.mobIndex(row.name);
        if (resolved.group == kInvalidIndex && resolved.mob == kInvalidIndex &&
            unknownZoneMobs_.insert(row.name).second) {
            contentWarning("[spawn] map \"%s\" names \"%s\", which is neither a mob group "
                           "nor a mob\n",
                           mapId.c_str(), row.name.c_str());
        }
        zone.resolved.push_back(resolved);
    }
}

namespace {

/// How near a viewer an endless section's zone seed has to be for the section
/// to become a band, and how far away it has to get before the band retires.
/// Apart, so a flower pacing along the line does not make and unmake it.
constexpr double kEndlessBandReach = 48.0 * kTileSize;
constexpr double kEndlessBandKeep = 80.0 * kTileSize;

/// What a section's band is filed under: its key, told apart from the same
/// section's other copies in the repeating world.
/// Time O(1), space O(1).
std::uint64_t endlessBandKey(const GeneratedSection& section) {
    const auto lap = [](double v) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(v)); };
    return section.key ^ (lap(section.lap.x) * 0x9e3779b97f4a7c15ull) ^
           (lap(section.lap.y) * 0xc2b2ae3d27d4eb4full);
}

} // namespace

// Open the ground area.
// Time O(rows * columns + T), space O(S) (including zoneContains() and blocked()).
double openGroundArea(const Terrain& terrain, Realm realm, const Rect& bounds,
                      const std::vector<Vec2>& polygon) {
    // Tile centres on the realm's own grid, whatever the outline's box is
    // aligned to; zoneContains is even-odd, so an endless outline's bridges
    // cancel and its holes stay holes.
    const long long tx0 = static_cast<long long>(std::floor(bounds.x / kTileSize));
    const long long ty0 = static_cast<long long>(std::floor(bounds.y / kTileSize));
    const long long tx1 = static_cast<long long>(std::ceil(bounds.right() / kTileSize));
    const long long ty1 = static_cast<long long>(std::ceil(bounds.bottom() / kTileSize));
    long long open = 0;
    for (long long ty = ty0; ty < ty1; ++ty) {
        for (long long tx = tx0; tx < tx1; ++tx) {
            const Vec2 centre{(static_cast<double>(tx) + 0.5) * kTileSize,
                              (static_cast<double>(ty) + 0.5) * kTileSize};
            if (!zoneContains(bounds, polygon, centre)) continue;
            if (!terrain.blocked(centre, realm)) ++open;
        }
    }
    return static_cast<double>(open) * kTileSize * kTileSize;
}

// Get the endless biome crowding.
// Time O(1), space O(1).
double endlessBiomeCrowding(const std::string& sectionBiome) {
    // A fifth more: thicker, not a wall of ants.
    if (sectionBiome == "ant_hell" || sectionBiome == "fire_ant_hell") return 1.2;
    return 1.0;
}

// Get the endless band target.
// Time O(T), space O(S) (including openGroundArea()).
int endlessBandTarget(const Terrain& terrain, Realm realm, const Rect& bounds,
                      const std::vector<Vec2>& polygon, double density) {
    return static_cast<int>(
        std::ceil(kTargetMobDensity * density * openGroundArea(terrain, realm, bounds, polygon)));
}

// Refresh the endless zones.
// Time O(maps * viewers + sections + T), space O(sections + S) (including nearby zone queries).
void SpawnSystem::refreshEndlessZones(const ContentRegistry& content, const Terrain& terrain) {
    if (worldMaps == nullptr) return;
    for (const MapData& map : worldMaps->maps()) {
        GeneratedWorld* world = map.endless();
        if (world == nullptr) continue;
        const Realm realm = map.realm();
        if (hosted != nullptr && !hosted->hosts(realm)) continue;

        // What to keep: every section within the keep reach of a viewer. What
        // to make: the ones within the nearer reach.
        std::unordered_map<std::uint64_t, const GeneratedSection*> wanted;
        std::vector<std::vector<GeneratedSection>> near;
        std::unordered_map<std::uint64_t, bool> kept;
        for (const Viewer& viewer : viewers_) {
            if (viewer.realm != realm) continue;
            for (const GeneratedSection& section :
                 world->sectionsNear(viewer.position, kEndlessBandKeep))
                kept[endlessBandKey(section)] = true;
            near.push_back(world->sectionsNear(viewer.position, kEndlessBandReach));
            for (const GeneratedSection& section : near.back())
                wanted.emplace(endlessBandKey(section), &section);
        }

        // Retire what nobody is near and nothing of is alive. A band with a
        // live mob waits for the census to put it to sleep first, and one with
        // a mob that vanished since the last census for returnVanished to have
        // its slot back, so nothing ever points at a slot that has become
        // another band.
        std::unordered_map<std::uint16_t, bool> owed;
        for (const CensusMob& lost : vanished_)
            owed[lost.zone] = true;
        for (auto it = endlessSlots_.begin(); it != endlessSlots_.end();) {
            SpawnZone& zone = zones_[it->second];
            if (zone.realm != realm || kept.count(it->first) || zone.liveMobs > 0 ||
                owed.count(it->second)) {
                ++it;
                continue;
            }
            zone = SpawnZone();
            zone.realm = realm;
            zone.retired = true;
            zone.targetMobs = 0;
            freeEndlessSlots_.push_back(it->second);
            it = endlessSlots_.erase(it);
        }

        // Make what somebody has come near.
        for (const auto& [key, section] : wanted) {
            if (endlessSlots_.count(key)) continue;
            std::uint16_t slot = 0;
            if (!freeEndlessSlots_.empty()) {
                slot = freeEndlessSlots_.back();
                freeEndlessSlots_.pop_back();
            } else {
                // The band index is a u16 on every mob; a world this busy
                // waits for a slot to retire.
                if (zones_.size() >= kInvalidIndex) break;
                slot = static_cast<std::uint16_t>(zones_.size());
                zones_.emplace_back();
            }
            SpawnZone& zone = zones_[slot];
            zone = SpawnZone();
            zone.endlessKey = key;
            zone.realm = realm;
            zone.bounds = section->bounds;
            zone.polygon = section->polygon;
            zone.difficulty = section->difficulty;
            // Supers here are the bands' stock, as on a prestige twin.
            zone.supersAreStock = true;
            zone.noRareMobs = section->noRareMobs;
            zone.biomeName = map.biome();
            zone.sectionBiome = worldgen::biomeInfo(section->biome).id;
            zone.apexMob = endlessApexMob(content, zone.sectionBiome);
            zone.biome = realmBiome_[realmIndex(realm)];
            resolveZoneRows(zone, parseMobDistribution(section->mobs, nullptr), map.id(), content);
            zone.targetMobs =
                endlessBandTarget(terrain, realm, zone.bounds, zone.polygon,
                                  section->density * endlessBiomeCrowding(zone.sectionBiome));
            endlessSlots_[key] = slot;
        }
    }
}

// Rebuild the zones.
// Time O(zones + maps + elements + T), space O(zones + S) (including map element conversion).
void SpawnSystem::rebuildZones(const ContentRegistry& content) {
    if (zoneMaps_ == worldMaps && zoneContentHash_ == content.contentHash()) return;
    zoneMaps_ = worldMaps;
    zoneContentHash_ = content.contentHash();
    zones_.clear();
    endlessSlots_.clear();
    freeEndlessSlots_.clear();
    regions_.clear();
    // Band indices are about to mean other bands, so a slot owed to one of
    // the old ones is owed to nobody.
    censusMobs_.clear();
    vanished_.clear();
    realmBiome_.fill(kInvalidIndex);
    if (worldMaps == nullptr) return;

    // Every staged map's bands, each tagged with the realm it belongs to. One
    // flat list rather than a list per map: the passes that walk it are already
    // filtering (by viewport, by realm, by tier), and a second level of
    // indirection would buy nothing at these counts.
    for (const MapData& map : worldMaps->maps()) {
        // Every map's biome, banded or not: the one-eternal rule has to know
        // which biome an operator's spawn landed in wherever it landed.
        // Except a prestige twin's, which has no clock to keep: nothing
        // there is ever upgraded, and an eternal or apex never stands in one.
        // An endless realm keeps one, though its supers are stock, as a twin's
        // are (SpawnZone::supersAreStock): it upgrades none of them, and hands
        // out only the apexes a stand-in claims (SpawnZone::apexMob).
        const std::uint16_t biome = map.prestige() ? kInvalidIndex : bossClockFor(map.biome());
        realmBiome_[realmIndex(map.realm())] = biome;
        for (const MapElement& element : map.elements()) {
            if (!element.isSpawnBand() && !element.isMobRegion()) continue;
            SpawnZone zone;
            zone.bounds = element.bounds;
            zone.polygon = element.polygon;
            zone.difficulty = element.difficulty;
            zone.realm = map.realm();
            zone.singular = element.singular;
            zone.respawnMillis = element.respawnMillis;
            zone.prestige = map.prestige();
            zone.biomeName = map.biome();

            // The rows are resolved to indices ONCE, here, rather than on every
            // spawn: a group name is a hash probe and a busy band rolls several
            // times a second. It is also the only moment both halves are in
            // hand -- the map, which has the names, and the content, which has
            // the groups -- so it is where a typo can be reported.
            resolveZoneRows(zone, element.mobDistribution, map.id(), content);
            if (element.isMobRegion()) {
                // A region owns no population, so none of the bookkeeping
                // below applies to it: no target, no fill.
                regions_.push_back(std::move(zone));
                continue;
            }
            zone.biome = biome;

            // The OUTLINE's area, not the bounding box's: a diagonal band
            // covers about half its box, and sizing its population by the box
            // would pack it at twice the density of a rectangular band next
            // door.
            //
            // Rounded UP and never zero: the smallest bands on the map are a
            // few hundred units across and would otherwise be permanently
            // empty.
            //
            // Unless the band is SINGULAR, which is the one band whose size
            // says nothing about its population: it is drawn over everywhere
            // its one mob may be, so area buys reach, not numbers.
            zone.targetMobs =
                element.singular
                    ? 1
                    : std::max(1, static_cast<int>(
                                      std::ceil(kTargetMobDensity * element.density * element.area())));
            zones_.push_back(std::move(zone));
        }

        // A map with no band on it grows NOTHING. That is the rule, not a
        // failure -- the author draws where the mobs are -- but the symptom is
        // an empty world, which reads as a bug in the spawner rather than as a
        // gap in the data, so it is said out loud here as well as on the map's
        // own load line.
        //
        // Not at BOOT, though: this runs from SpawnSystem::run, and the server
        // returns out of its tick while nobody is playing, so an idle server
        // never reaches it. What an author staging a map sees in the boot log
        // is the map's own `[map] ... NO SPAWN BANDS` line (map_elements.cpp);
        // this one adds what to DO about it, the first time anyone joins.
        // Check the entry against the requested realm.
        // Callback time O(1), space O(1).
        const bool hasBand = std::any_of(zones_.begin(), zones_.end(), [&](const SpawnZone& band) {
            return band.realm == map.realm();
        });
        // An endless realm's bands come and go with the people in it.
        if (!hasBand && map.endless() == nullptr) {
            if (unknownZoneMobs_.insert("<" + map.id() + ":bands>").second) {
                contentWarning("[spawn] map \"%s\" has no spawn band on it, so no mob will ever "
                               "spawn there -- draw a `spawn` object with a `difficulty` to "
                               "populate it\n",
                               map.id().c_str());
            }
            continue;
        }

        // It has bands, but nothing anywhere says WHAT they grow: no band
        // names a roster, no region draws over the map and it declares no
        // `defaultMobGroup`. Every fill will roll kInvalidIndex and place
        // nothing, which looks identical to having no bands at all.
        const bool saysSomething =
            !map.defaultMobGroup().empty() ||
            std::any_of(regions_.begin(), regions_.end(),
                        // Check the entry against the requested realm.
                        // Callback time O(1), space O(1).
                        [&](const SpawnZone& region) { return region.realm == map.realm(); }) ||
            // Check the entry against the requested realm and resolved.
            // Callback time O(1), space O(1).
            std::any_of(zones_.begin(), zones_.end(), [&](const SpawnZone& band) {
                return band.realm == map.realm() && !band.resolved.empty();
            });
        if (!saysSomething && unknownZoneMobs_.insert("<" + map.id() + ":default>").second) {
            contentWarning("[spawn] map \"%s\" names no mob group anywhere -- no `mobs` on any "
                           "band, no mob region and no `defaultMobGroup`; its bands will stay "
                           "empty\n",
                           map.id().c_str());
        }
    }
}

// ---------------------------------------------------------------------------
// Boss clocks
// ---------------------------------------------------------------------------

// Find the boss clock.
// Time O(clocks * bytes + clocks^2), space O(bytes) (amortized).
std::uint16_t SpawnSystem::bossClockFor(const std::string& biome) {
    for (std::size_t i = 0; i < bossClocks_.size(); ++i) {
        if (bossClocks_[i].biome == biome) return static_cast<std::uint16_t>(i);
    }
    BiomeBossClock clock;
    clock.biome = biome;
    for (auto it = restoredBossClocks_.begin(); it != restoredBossClocks_.end(); ++it) {
        if (it->biome != biome) continue;
        clock = std::move(*it);
        restoredBossClocks_.erase(it);
        break;
    }
    bossClocks_.push_back(std::move(clock));
    return static_cast<std::uint16_t>(bossClocks_.size() - 1);
}

// Restore the boss clock.
// Time O(clocks * bytes), space O(bytes) (amortized).
void SpawnSystem::restoreBossClock(const std::string& biome, double eternalReadyMillis,
                                   double apexReadyMillis, double apexDueMillis,
                                   std::uint16_t pendingEndlessApex) {
    BiomeBossClock restored;
    restored.biome = biome;
    restored.eternalReadyMillis = eternalReadyMillis;
    restored.apexReadyMillis = apexReadyMillis;
    restored.apexDueMillis = apexDueMillis;
    restored.pendingEndlessApex = pendingEndlessApex;
    restored.scattered = true;
    for (BiomeBossClock& clock : bossClocks_) {
        if (clock.biome == biome) {
            clock = std::move(restored);
            return;
        }
    }
    for (BiomeBossClock& pending : restoredBossClocks_) {
        if (pending.biome == biome) {
            pending = std::move(restored);
            return;
        }
    }
    restoredBossClocks_.push_back(std::move(restored));
}

// Scatter the boss clocks.
// Time O(clocks + items), space O(clocks) (amortized).
void SpawnSystem::scatterBossClocks(double nowMillis) {
    std::vector<std::size_t> fresh;
    for (std::size_t i = 0; i < bossClocks_.size(); ++i) {
        if (!bossClocks_[i].scattered) fresh.push_back(i);
    }
    if (fresh.empty()) return;

    // Evenly spaced rather than each drawn uniformly: n independent draws
    // bunch up by chance, and the whole point is that two biomes' bosses do
    // not arrive together. A fresh order per tier, so the biome first in line
    // for an eternal is not also first in line for an apex. The phase keeps the
    // first slot off zero -- nothing is ready the moment the server starts,
    // when every band is stocking cold and supers are being placed by the
    // dozen.
    // Build the deal.
    // Callback time O(items), space O(1).
    const auto deal = [&](double cooldownMillis, bool apex) {
        for (std::size_t i = fresh.size(); i > 1; --i) {
            std::swap(fresh[i - 1], fresh[bossRng_.below(static_cast<std::uint32_t>(i))]);
        }
        const double phase = bossRng_.unit();
        const double slots = static_cast<double>(fresh.size());
        for (std::size_t slot = 0; slot < fresh.size(); ++slot) {
            const double ready =
                nowMillis + cooldownMillis * (static_cast<double>(slot) + phase) / slots;
            BiomeBossClock& clock = bossClocks_[fresh[slot]];
            (apex ? clock.apexReadyMillis : clock.eternalReadyMillis) = ready;
        }
    };
    deal(kEternalSpawnCooldownMillis, false);
    // Dealt over the longest apex wait, so no fresh biome waits longer for
    // its first apex than a restarted clock could.
    deal(kApexSpawnCooldownMaxMillis, true);
    for (const std::size_t i : fresh)
        bossClocks_[i].scattered = true;
}

// Roll for the boss upgrade.
// Time O(entities), space O(1).
Rarity SpawnSystem::rollBossUpgrade(World& world, const SpawnZone& zone, double nowMillis) {
    if (zone.biome >= bossClocks_.size()) return Rarity::Super;
    const BiomeBossClock& clock = bossClocks_[zone.biome];
    // Only a READY clock draws at all, so the stream is untouched for every
    // super spawned while both are cooling down. A ready clock whose tier is
    // already standing in the biome does not draw either: it stays ready, and
    // the first super after that one dies gets the roll.
    // Get the rolls.
    // Callback time O(entities), space O(1).
    const auto rolls = [&](double readyMillis, Rarity tier) {
        return nowMillis >= readyMillis && !topBossTaken(world, tier, zone.realm) &&
               bossRng_.chance(kBossUpgradeChance);
    };
    if (rolls(clock.apexReadyMillis, Rarity::Apex)) return Rarity::Apex;
    if (rolls(clock.eternalReadyMillis, Rarity::Eternal)) return Rarity::Eternal;
    return Rarity::Super;
}

// Check the prestige realm.
// Time O(1), space O(1).
bool SpawnSystem::prestigeRealm(Realm realm) const {
    return worldMaps != nullptr && worldMaps->isPrestige(realm);
}

// Check the endless realm.
// Time O(1), space O(1).
bool SpawnSystem::endlessRealm(Realm realm) const {
    const MapData* map = worldMaps != nullptr ? worldMaps->forRealm(realm) : nullptr;
    return map != nullptr && map->endless() != nullptr;
}

// Get the boss cooldown left.
// Time O(1), space O(1).
double SpawnSystem::bossCooldownLeft(Rarity rarity, Realm realm, double nowMillis) const {
    if (rarity != Rarity::Eternal && rarity != Rarity::Apex) return 0.0;
    const std::uint16_t slot = realmBiome_[realmIndex(realm)];
    if (slot >= bossClocks_.size()) return 0.0;
    const BiomeBossClock& clock = bossClocks_[slot];
    const double ready = rarity == Rarity::Apex ? clock.apexReadyMillis : clock.eternalReadyMillis;
    return std::max(0.0, ready - nowMillis);
}

// Charge the boss clock.
// Time O(1), space O(1).
void SpawnSystem::chargeBossClock(Rarity rarity, Realm realm, double nowMillis) {
    restartBossClock(realmBiome_[realmIndex(realm)], rarity, nowMillis);
}

// Restart the boss clock.
// Time O(1), space O(1).
void SpawnSystem::restartBossClock(std::uint16_t slot, Rarity rarity, double nowMillis) {
    if (slot >= bossClocks_.size()) return;
    BiomeBossClock& clock = bossClocks_[slot];
    if (rarity == Rarity::Apex) {
        clock.apexReadyMillis =
            nowMillis + bossRng_.range(kApexSpawnCooldownMinMillis, apexCooldownMaxMillis(slot));
        clock.apexDueMillis = 0;
        clock.pendingEndlessApex = kInvalidIndex;
    } else if (rarity == Rarity::Eternal) {
        clock.eternalReadyMillis = nowMillis + kEternalSpawnCooldownMillis;
    }
}

// Spawn the overdue apexes.
// Time O(clocks + T), space O(S) (including overdueApexBand() and stockZone()).
void SpawnSystem::spawnOverdueApexes(World& world, const Terrain& terrain,
                                     const ContentRegistry& content, const std::vector<Viewer>& viewers,
                                     Rng& rng, double nowMillis) {
    for (std::size_t slot = 0; slot < bossClocks_.size(); ++slot) {
        BiomeBossClock& clock = bossClocks_[slot];
        // The standing flag is this pass's own (cullExtraTopBosses), and a
        // band's upgrade since then has restarted the clock.
        if (nowMillis < clock.apexReadyMillis || clock.apexStanding) {
            clock.apexDueMillis = 0;
            continue;
        }
        if (clock.apexDueMillis <= 0) {
            clock.apexDueMillis =
                nowMillis + bossRng_.range(kApexOverdueMinMillis, kApexOverdueMaxMillis);
            continue;
        }
        if (nowMillis < clock.apexDueMillis) continue;
        // A few goes, the band drawn afresh each time: a crowded one, or a
        // fixture rolled off its table, is not a reason to wait.
        for (int attempt = 0; attempt < 8; ++attempt) {
            const std::uint16_t band = overdueApexBand(static_cast<std::uint16_t>(slot), content);
            if (band == kInvalidIndex) break;
            if (stockZone(world, terrain, content, zones_[band], band, viewers, rng, nowMillis,
                          Slot::OverdueApex)) {
                break;
            }
        }
    }
}

// Each species gets one share, even if its biome covers many sections or
// nobody is there yet. Waiting for the matching biome preserves those odds.
std::uint16_t SpawnSystem::pendingEndlessApex(std::uint16_t slot, const ContentRegistry& content) {
    auto& pending = bossClocks_[slot].pendingEndlessApex;
    if (pending != kInvalidIndex) return pending;

    std::vector<std::uint16_t> candidates;
    double total = 0.0;
    for (int biome = 0; biome < worldgen::kBiomeCount; ++biome) {
        const auto mob = endlessApexMob(content, worldgen::biomeInfo(biome).id);
        if (mob == kInvalidIndex || std::find(candidates.begin(), candidates.end(), mob) != candidates.end())
            continue;
        candidates.push_back(mob);
        total += content.mob(mob).replaceChance[ladderIndex(Rarity::Apex)];
    }
    double roll = bossRng_.unit() * total;
    for (const auto mob : candidates) {
        pending = mob;
        roll -= content.mob(mob).replaceChance[ladderIndex(Rarity::Apex)];
        if (roll < 0.0) break;
    }
    return pending;
}

// Get the overdue apex band.
// Time O(zones), space O(1).
std::uint16_t SpawnSystem::overdueApexBand(std::uint16_t slot, const ContentRegistry& content) {
    for (int tier = rarityIndex(Rarity::Super); tier >= 0; --tier) {
        // Get the weight.
        // Callback time O(1), space O(1).
        const auto weight = [&](const SpawnZone& zone) {
            if (zone.biome != slot) return 0.0;
            if (hosted != nullptr && !hosted->hosts(zone.realm)) return 0.0;
            if (zone.supersAreStock && (zone.apexMob == kInvalidIndex ||
                                        zone.apexMob != pendingEndlessApex(slot, content))) return 0.0;
            return spawnChanceAtLeast(zone.difficulty, static_cast<Rarity>(tier)) *
                   static_cast<double>(zone.targetMobs);
        };
        double total = 0.0;
        for (const SpawnZone& zone : zones_)
            total += weight(zone);
        if (!(total > 0.0)) continue;
        double roll = bossRng_.unit() * total;
        std::uint16_t last = kInvalidIndex;
        for (std::size_t i = 0; i < zones_.size(); ++i) {
            const double share = weight(zones_[i]);
            if (!(share > 0.0)) continue;
            last = static_cast<std::uint16_t>(i);
            roll -= share;
            if (roll < 0.0) break;
        }
        return last;
    }
    return kInvalidIndex;
}

// Get the biome key.
// Time O(1), space O(1).
std::uint32_t SpawnSystem::biomeKey(Realm realm) const {
    const std::uint16_t slot = realmBiome_[realmIndex(realm)];
    // Past every clock slot, so a map-less realm never matches a biome.
    return slot != kInvalidIndex ? slot : 0x10000u + static_cast<std::uint32_t>(realmIndex(realm));
}

// Check the top boss taken.
// Time O(entities), space O(1).
bool SpawnSystem::topBossTaken(World& world, Rarity rarity, Realm realm) {
    const std::uint32_t key = biomeKey(realm);
    bool taken = false;
    // Process each mob.
    // Callback time O(1), space O(1).
    ambient_->each([&](Entity e, MobTag&, Transform& transform, Body&, MobType& type, AmbientMob&) {
        if (taken || type.rarity != rarity || !countsAsBiomeBoss(world, e)) return;
        taken = isWorldRealm(transform.realm) && biomeKey(transform.realm) == key;
    });
    return taken;
}

// Note the standing bosses.
// Time O(n^2), space O(1).
void SpawnSystem::noteStandingBosses(World& world, const CommandBuffer& commands) {
    // The final save can come before the spawner has ever run -- a server
    // nobody joined -- and the query is only made on the first bind.
    bind(world);
    // Pets never appear here: a pet carries no AmbientMob, and this is the
    // spawner's own population. Nor do the arena and the maze, which are not
    // biomes and never field an eternal anyway.
    topBosses_.clear();
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    ambient_->each([&](Entity e, MobTag&, Transform& transform, Body&, MobType& type,
                       AmbientMob& ambient) {
        if (type.rarity != Rarity::Eternal && type.rarity != Rarity::Apex) return;
        if (!isWorldRealm(transform.realm) || !countsAsBiomeBoss(world, e)) return;
        topBosses_.push_back(TopBoss{biomeKey(transform.realm), type.rarity, ambient.spawnOrder, e});
    });
    for (BiomeBossClock& clock : bossClocks_)
        clock.eternalStanding = clock.apexStanding = false;
    // One already queued for removal -- an admin's killall, say -- is gone
    // by the end of the tick, and a save before then must not keep it alive.
    for (const TopBoss& boss : topBosses_) {
        if (!commands.destroying(boss.entity)) markStanding(boss.biome, boss.rarity);
    }
    // A pentagram still being drawn has spent its clock on a boss that is not
    // out yet, and a restart loses that boss just the same.
    // Queue changes for the entity.
    // Callback time O(pending), space O(1).
    rituals_->each([&](Entity e, SacrificeRitual& ritual, Transform& transform) {
        if (ritual.mob != NULL_ENTITY || commands.destroying(e)) return;
        markStanding(biomeKey(transform.realm), ritual.rarity);
    });
}

// Mark the standing.
// Time O(1), space O(1).
void SpawnSystem::markStanding(std::uint32_t biome, Rarity rarity) {
    if (biome >= bossClocks_.size()) return;
    BiomeBossClock& clock = bossClocks_[biome];
    if (rarity == Rarity::Apex) clock.apexStanding = true;
    if (rarity == Rarity::Eternal) clock.eternalStanding = true;
}

// Update the cull extra top bosses.
// Time O(n^2), space O(log bosses) (amortized).
void SpawnSystem::cullExtraTopBosses(World& world, CommandBuffer& commands) {
    // The extras culled below leave the first of each tier standing, so the
    // flags this sets hold after the cull too.
    noteStandingBosses(world, commands);
    if (topBosses_.size() < 2) return;

    // Compare top bosses by biome and rarity.
    // Callback time O(1), space O(1).
    std::sort(topBosses_.begin(), topBosses_.end(), [](const TopBoss& a, const TopBoss& b) {
        if (a.biome != b.biome) return a.biome < b.biome;
        if (a.rarity != b.rarity) return rarityIndex(a.rarity) < rarityIndex(b.rarity);
        return a.order < b.order;
    });
    culled_.clear();
    for (std::size_t i = 1; i < topBosses_.size(); ++i) {
        const TopBoss& first = topBosses_[i - 1];
        const TopBoss& extra = topBosses_[i];
        if (extra.biome == first.biome && extra.rarity == first.rarity) {
            culled_.push_back(extra.entity);
        }
    }
    if (culled_.empty()) return;

    // The body goes with its head. A boss is never recycled, so an eternal
    // centipede's segments left behind would stand there for good -- and the
    // first of them would promote itself to a head of its own.
    Query<BodySegment> segments{world};
    segments.without<Dead>();
    const std::unordered_set<Entity> heads(culled_.begin(), culled_.end());
    // Collect matching segments.
    // Callback time O(1), space O(1) (expected, amortized).
    segments.each([&](Entity e, BodySegment& link) {
        if (link.chainHead != e && heads.count(link.chainHead)) culled_.push_back(e);
    });
    for (const Entity e : culled_)
        commands.destroy(e);
    census_.despawnedTotal += static_cast<int>(heads.size());
}

// Roll for the resolved rows.
// Time O(rows + members), space O(1).
std::uint16_t SpawnSystem::rollResolvedRows(const ContentRegistry& content,
                                            const std::vector<SpawnZone::ResolvedRow>& rows,
                                            Rarity rarity, Rng& rng, bool noRare) const {
    if (rows.empty()) return kInvalidIndex;

    double total = 0.0;
    for (const SpawnZone::ResolvedRow& row : rows)
        total += std::max(0.0, row.weight);
    // A table nobody weighted still spawns something rather than nothing.
    const SpawnZone::ResolvedRow* chosen = &rows.front();
    if (total > 0.0) {
        double roll = rng.unit() * total;
        for (const SpawnZone::ResolvedRow& row : rows) {
            roll -= std::max(0.0, row.weight);
            if (roll <= 0.0) {
                chosen = &row;
                break;
            }
        }
    }

    // A group defers to that group's own weights, so `ocean` in a garden band
    // spawns exactly what the ocean would.
    if (chosen->group != kInvalidIndex) {
        return chooseGroupMob(content, chosen->group, rarity, rng, noRare);
    }
    // Named outright, which bypasses the group roll entirely -- that roll
    // excludes `neverAmbient` mobs, and this is how a BAND puts one in the
    // world: the spawner's only way to. Not the only way there is. The target
    // dummy also stands as a map NPC -- the jungle's DPS row is a line of
    // `npcs` objects, placed by NpcSystem, not by any band -- and the console
    // puts one down with spawn_npc, or as a mob with spawn.
    if (chosen->mob == kInvalidIndex || chosen->mob >= content.mobCount()) return kInvalidIndex;
    return chosen->mob;
}

// Choose the zone mob type.
// Time O(T), space O(1) (including chooseRegionMobAt() and rollResolvedRows()).
std::uint16_t SpawnSystem::chooseZoneMobType(const ContentRegistry& content, const SpawnZone& zone,
                                             Vec2 at, Rarity rarity, Rng& rng) {
    // No distribution of its own: whatever this ground grows anyway. That is
    // what a band saying only `difficulty: 50` means -- the same mobs as the
    // meadow beside it, three tiers up.
    if (zone.resolved.empty()) return chooseRegionMobAt(content, zone.realm, at, rarity, rng);
    return rollResolvedRows(content, zone.resolved, rarity, rng, zone.noRareMobs);
}

// Flatten the resolved rows.
// Time O(items + rows * members), space O(items).
void SpawnSystem::flattenResolvedRows(const ContentRegistry& content,
                                      const std::vector<SpawnZone::ResolvedRow>& rows, Rarity rarity,
                                      bool noRare) {
    for (const auto& share : bandShares_)
        shareByMob_[share.mob] = -1;
    bandShares_.clear();
    shareByMob_.resize(content.mobCount(), -1);
    double total = 0.0;
    for (const SpawnZone::ResolvedRow& row : rows)
        total += std::max(0.0, row.weight);
    // Add the next entry.
    // Callback time O(1), space O(1) (amortized).
    const auto add = [&](std::uint16_t mob, double share) {
        if (mob == kInvalidIndex || mob >= content.mobCount() || !(share > 0.0)) return;
        auto& index = shareByMob_[mob];
        if (index >= 0) {
            bandShares_[index].share += share;
            return;
        }
        index = static_cast<int>(bandShares_.size());
        bandShares_.push_back(BandShare{mob, share, 0});
    };
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const SpawnZone::ResolvedRow& row = rows[i];
        // The same rule rollResolvedRows has: an unweighted table is its
        // first row.
        const double rowShare = total > 0.0 ? std::max(0.0, row.weight) / total : (i == 0 ? 1.0 : 0.0);
        if (!(rowShare > 0.0)) continue;
        if (row.group == kInvalidIndex) {
            add(row.mob, rowShare);
            continue;
        }
        if (row.group >= content.mobGroupCount()) continue;
        // chooseGroupMob's eligibility, member for member.
        const MobGroup& members = content.mobGroup(row.group);
        // Check whether the spawning is eligible.
        // Callback time O(1), space O(1).
        const auto eligible = [&](const MobGroupMember& member) {
            if (!(member.weight > 0.0)) return false;
            if (noRare && member.weight < kRareGroupWeight) return false;
            return content.mobStats(member.mob, rarity).ambient;
        };
        double groupTotal = 0.0;
        for (const MobGroupMember& member : members.members) {
            if (eligible(member)) groupTotal += member.weight;
        }
        if (!(groupTotal > 0.0)) continue;
        for (const MobGroupMember& member : members.members) {
            if (!eligible(member)) continue;
            add(member.mob, rowShare * member.weight / groupTotal);
        }
    }
}

// Choose the band mob type.
// Time O(items + mobs + T), space O(S).
std::uint16_t SpawnSystem::chooseBandMobType(const ContentRegistry& content, const SpawnZone& zone,
                                             std::uint16_t zoneIndex, Vec2 at, Rarity rarity,
                                             Rng& rng) {
    // The plain roll first, and it keeps its say on whether there is a spawn
    // at all: a row that admits nothing at this tier is still "no spawn this
    // attempt", with the same odds it always had.
    const std::uint16_t rolled = chooseZoneMobType(content, zone, at, rarity, rng);
    if (rolled == kInvalidIndex || zone.resolved.empty() || zone.singular) return rolled;

    flattenResolvedRows(content, zone.resolved, rarity, zone.noRareMobs);
    if (bandShares_.size() < 2) return rolled;
    if (rolled >= shareByMob_.size() || shareByMob_[rolled] < 0) return rolled;

    double shareTotal = 0.0;
    int held = 0;
    for (auto& share : bandShares_) {
        shareTotal += share.share;
        share.count = censusMobs_.count(zoneIndex, share.mob);
        held += share.count;
    }
    for (const auto& record : zone.latent) {
        if (record.mobIndex >= shareByMob_.size()) continue;
        const int index = shareByMob_[record.mobIndex];
        if (index < 0) continue;
        ++bandShares_[index].count;
        ++held;
    }
    if (held == 0) return rolled;

    // Each mob's shortfall against its share of the band as it will be with
    // this one added. Over the mobs this tier can roll the shortfalls sum to
    // exactly one, so at least one is positive; a band right on its table has
    // every shortfall equal to the table's own odds.
    double deficitTotal = 0.0;
    for (const BandShare& share : bandShares_) {
        const double target = share.share / shareTotal * static_cast<double>(held + 1);
        deficitTotal += std::max(0.0, target - static_cast<double>(share.count));
    }
    if (!(deficitTotal > 0.0)) return rolled;
    double roll = rng.unit() * deficitTotal;
    std::uint16_t last = rolled;
    for (const BandShare& share : bandShares_) {
        const double target = share.share / shareTotal * static_cast<double>(held + 1);
        const double deficit = std::max(0.0, target - static_cast<double>(share.count));
        if (!(deficit > 0.0)) continue;
        last = share.mob;
        roll -= deficit;
        if (roll < 0.0) return share.mob;
    }
    return last;
}

// ---------------------------------------------------------------------------
// Stocking the map
// ---------------------------------------------------------------------------

// Stock the spawn zones.
// Time O(zones * items + T), space O(S) (including stockZone()).
void SpawnSystem::stockSpawnZones(World& world, const Terrain& terrain, const ContentRegistry& content,
                                  const std::vector<Viewer>& viewers, Rng& rng, double nowMillis) {
    // No band anywhere means no ambient mob anywhere. There is no second pass
    // behind this one that would cover the ground the author left unbanded.
    if (zones_.empty()) return;

    for (std::size_t index = 0; index < zones_.size(); ++index) {
        SpawnZone& zone = zones_[index];
        if (hosted != nullptr && !hosted->hosts(zone.realm)) continue;
        // The band's whole population, awake and asleep. Nothing about a
        // viewport appears in this test: a band on the far side of the map is
        // stocked to exactly the same number as the one under the player's
        // feet, which is the change this whole file is built around.
        //
        // A full band costs one subtraction per pass, which is what makes it
        // affordable to ask the question of every band on every map twice a
        // second. A short one is paid off in FULL, not a chunk a pass: a
        // record is a few dozen bytes, and a band left to fill itself over
        // half a minute is half a minute of a player watching mobs trickle in.
        const int owed = zone.targetMobs - static_cast<int>(zone.latent.size()) - zone.liveMobs;
        for (int n = 0; n < owed; ++n) {
            if (!stockZone(world, terrain, content, zone, static_cast<std::uint16_t>(index), viewers,
                           rng, nowMillis)) {
                // The outline had nowhere to put this one, so it has nowhere
                // to put the next either: drop the rest of the debt rather
                // than spinning on a band the terrain has since walled over.
                break;
            }
        }
    }
}

// Stock the zone.
// Time O(T), space O(S) (including zoneContains() and blocked()).
bool SpawnSystem::stockZone(World& world, const Terrain& terrain, const ContentRegistry& content,
                            SpawnZone& zone, std::uint16_t zoneIndex,
                            const std::vector<Viewer>& viewers, Rng& rng, double nowMillis, Slot slot,
                            Vec2 lostAt) {
    if (hosted != nullptr && !hosted->hosts(zone.realm)) return false;
    if (zone.retired) return false;
    // Everything about this happens in the band's OWN realm: the map it is
    // drawn on has its own size, its own walls and its own population, and the
    // same numbers on the overworld describe somewhere else entirely.
    const Rect extent = terrain.realmBounds(zone.realm);
    // A singular band gets its one mob back ANYWHERE in its outline. The
    // scatter exists to keep a big band evenly full, and a band of one has no
    // evenness to keep; handing the slot back where it fell would put the next
    // queen in the room the last one was killed in, every time, which turns a
    // hunt across the map into a farm at one coordinate.
    const bool handedBack = slot == Slot::Killed || slot == Slot::Vanished;
    const double scatter = handedBack && !zone.singular ? kRespawnScatter : 0.0;
    Vec2 at;
    bool placed = false;
    for (int attempt = 0; attempt < kZonePlacementAttempts; ++attempt) {
        // Near where the last one was lost, or anywhere in the outline. See
        // kRespawnScatter: the difference between the two is the difference
        // between a band that is evenly full and one that is full on paper.
        const Vec2 candidate = scatter > 0.0 ? samplePointNear(lostAt, scatter, extent, rng)
                                             : samplePointInRect(zone.bounds, extent, rng);
        // Rejection sampling over the bounding box keeps the distribution
        // uniform over the outline. A candidate in a corner the polygon does
        // not cover is thrown away like any other unusable one, so a zone that
        // fills little of its box simply spends more of its attempts -- which
        // is why there are attempts rather than one shot.
        if (!zoneContains(zone.bounds, zone.polygon, candidate)) continue;
        if (inBorderBand(candidate, extent)) continue;
        if (terrain.blocked(candidate, zone.realm)) continue;
        // The nominal body, because the type is not rolled until a point has
        // been chosen. Whatever this places is measured again against its real
        // size below (an entity) or when it wakes (a record).
        if (nearAnyPlayer(viewers, zone.realm, candidate, kMinSpawnDistance, kPreliminarySpawnRadius)) {
            continue;
        }
        if (crowdedAt(zone.realm, candidate, kPreliminarySpawnRadius, kMinMobSpawnSpacing, zone)) {
            continue;
        }
        at = candidate;
        placed = true;
        break;
    }
    if (!placed) return false;

    // A band belongs to nobody's viewport, so anything charged to luck is
    // charged to whoever is standing nearest its centre -- the reference's own
    // attribution rule for a zone fill. The bounding box's centre, which for a
    // concave band is not inside it; it is an attribution tiebreak, not a
    // placement, so that costs nothing. With nobody near the band at all --
    // which is now the usual case, because a band stocks itself whether or not
    // anyone is there -- this is neutral luck, and neutral luck is exactly
    // what the difficulty anchors are stated at.
    const Vec2 centre{zone.bounds.x + zone.bounds.w * 0.5, zone.bounds.y + zone.bounds.h * 0.5};
    const double luck = nearestViewerLuck(viewers, zone.realm, centre);

    // The band's own DIFFICULTY, run through the one curve: this is where the
    // map's rarity progression comes from, and where every super in the world
    // comes from -- a difficulty-200 band is full of supers because its author
    // said so, not because a separate pass decided the world was owed one.
    //
    // Stopped at super. Everything above it belongs to the biome's clocks
    // (below): a band steep enough to roll eternals on its own would spawn them
    // far faster than kEternalSpawnCooldownMillis allows.
    //
    // An overdue apex is the super its biome never rolled.
    const bool overdue = slot == Slot::OverdueApex;
    Rarity rarity = overdue ? Rarity::Super : rollSpawnRarity(zone.difficulty, luck, rng);
    if (rarityIndex(rarity) > rarityIndex(Rarity::Super)) rarity = Rarity::Super;
    // A prestige twin's band grows what the plain band would, a tier up --
    // and still never past super (shared/game/prestige.h).
    if (zone.prestige) rarity = prestigeRarity(rarity);
    std::uint16_t type = chooseBandMobType(content, zone, zoneIndex, at, rarity, rng);
    if (type == kInvalidIndex) return false;
    // A band naming a mob outright can name one below its own tier; the mob's
    // floor wins, exactly as it does on every other spawn path. Read the tier
    // AFTER the floor, because that is the tier that decides whether this is a
    // record or an event.
    rarity = clampLadderRarity(std::max(rarityIndex(rarity), rarityIndex(content.mob(type).minRarity)));
    // A mob whose floor sits above super cannot stand in a twin at all; the
    // slot goes back to the band and is rolled afresh.
    if (zone.prestige && barredFromPrestige(rarity)) return false;

    // Once in a while the band does not grow what it rolled: a square stands
    // there instead, one spawn in 100,000 and one super in 10,000, or in its
    // own biomes a magician, one super in twenty. At the tier the band rolled,
    // and before the boss upgrade below, so a super square can come out the
    // biome's eternal like any other super.
    // Not in a band that keeps no rare finds (the Infinite).
    if (!zone.noRareMobs) type = rollStandIn(content, type, rarity, zone.biomeName, rng);

    // A super may come out an eternal or an apex instead, if its biome's clock
    // for that tier has run down. After the type roll, which is safe because a
    // mob that is ambient at super is ambient at every tier above it; and never
    // for a permanent fixture, which is a DPS post rather than an event. Never
    // in a prestige twin, which has no clocks.
    bool upgraded = false;
    if (rarity == Rarity::Super && !zone.prestige && !zone.supersAreStock &&
        !content.mob(type).neverAmbient) {
        rarity = overdue ? Rarity::Apex : rollBossUpgrade(world, zone, nowMillis);
        upgraded = rarity != Rarity::Super;
    } else if (rarity == Rarity::Super && zone.supersAreStock && zone.apexMob != kInvalidIndex &&
               !content.mob(type).neverAmbient) {
        // A natural upgrade and an overdue placement use the same choice.
        // A super in any other section stays stock and leaves the clock ready.
        if ((overdue || rollBossUpgrade(world, zone, nowMillis) == Rarity::Apex) &&
            zone.apexMob == pendingEndlessApex(zone.biome, content)) {
            type = zone.apexMob;
            rarity = Rarity::Apex;
            upgraded = true;
        }
    }
    // A fixture, or a mob whose own floor is above super: not an apex.
    if (overdue && !upgraded) return false;

    if (!alwaysAwake(content, type, rarity,
                     zone.prestige || (zone.supersAreStock && rarity == Rarity::Super))) {
        // The ordinary case, and the whole reason the map can be full: a
        // position, a type and a tier. No entity, no components, no wire id.
        //
        // WHEN it may wake is the one subtlety. A REPLACEMENT for something
        // just killed waits if it lands where somebody can see it: without the
        // wait, clearing the mobs around you would refill them in front of you
        // within half a second. Nothing else waits, wherever it lands. A
        // top-up is a cold start and a returned slot is a refill, and the map
        // does not wait to be full: the first player onto a server, or an
        // operator after a killall, sees the band full on the next pass, on
        // their own screen too.
        const double delay = slot == Slot::Killed && seenBy(viewers, zone.realm, at, 0.0)
                                 ? (zone.respawnMillis >= 0.0
                                        ? zone.respawnMillis
                                        : rng.range(kInViewRespawnMinMillis, kInViewRespawnMaxMillis))
                                 : 0.0;
        zone.latent.push_back(LatentMob{at, nowMillis + delay, type, rarity});
        return true;
    }

    // A boss, or a permanent fixture. Neither is ever a record: a boss is an
    // event the whole server is told about the moment it happens and has to be
    // standing where it was announced, and a dummy is the DPS row.
    //
    // Now that the body is known, the lap test again with the real one: this
    // branch puts an ENTITY on the ground this instant, and a boss is the one
    // spawn whose radius is nothing like the nominal figure the point was
    // chosen with -- a super centipede brings ten of them. Refusing returns
    // the slot to the band, which tries again somewhere else on its next pass.
    const SpawnFootprint footprint = spawnFootprint(content, type, rarity);
    const std::optional<double> facing =
        wakingFacing(viewers, zone.realm, at, footprint, kMinSpawnDistance, rng);
    if (!clearOfEveryLap(viewers, zone.realm, at, footprint, facing, kMinSpawnDistance)) {
        return false;
    }

    const int section = sectionAt(at);
    if (content.mob(type).neverAmbient &&
        permanentFixtureExists(world, type, rarity, zone.realm, section)) {
        return false;
    }
    if (census_.mobs >= mobCap && !overdue) return false;

    const Entity spawned = spawnMobAt(world, terrain, content, type, rarity, at, zone.realm, nowMillis,
                                      rng, 0, overdue ? kInvalidIndex : zoneIndex, facing);
    if (spawned == NULL_ENTITY) return false;
    // Charged only now that the boss is standing. Every refusal above hands
    // the slot back to the band and rolls it afresh on a later pass, and a
    // clock spent on a spawn that never happened would be a whole cooldown
    // with no boss in it.
    if (upgraded) restartBossClock(zone.biome, rarity, nowMillis);
    if (overdue) return true;
    ++zone.liveMobs;
    // Counted straight away, so the rest of this pass spaces itself against
    // what it has just placed rather than against the last census alone --
    // in the band's realm, or crowdedAt() would never see it.
    noteLiveBandMob(world, spawned, zoneIndex);
    return true;
}

// Bank the casualties.
// Time O(items + entities + T), space O(S) (including stockZone()).
void SpawnSystem::bankCasualties(World& world, const Terrain& terrain, const ContentRegistry& content,
                                 const std::vector<Viewer>& viewers, Rng& rng, double nowMillis) {
    if (zones_.empty()) return;

    casualtyList_.clear();
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    casualties_->each([&](Entity e, MobTag&, Transform& transform, AmbientMob& ambient, Dead&) {
        if (ambient.zone >= zones_.size()) return;
        casualtyList_.push_back(Casualty{e, transform.position, ambient.zone});
        // Mark the corpse now so it only earns one replacement.
        ambient.zone = kInvalidIndex;
    });

    // Restocking can create entities and invalidate the query above.
    for (const Casualty& casualty : casualtyList_) {
        censusMobs_.remove(casualty.entity);
        stockZone(world, terrain, content, zones_[casualty.zone], casualty.zone, viewers, rng,
                  nowMillis, Slot::Killed, casualty.position);
    }
}

// Return the vanished.
// Time O(mobs + T), space O(S) (including stockZone()).
void SpawnSystem::returnVanished(World& world, const Terrain& terrain, const ContentRegistry& content,
                                 const std::vector<Viewer>& viewers, Rng& rng, double nowMillis) {
    // Before the top-up, so the band is not short by the time it looks and the
    // slots go back where they were lost rather than anywhere in the outline.
    // A killall empties exactly the ground people were looking at; a uniform
    // top-up would hand each screen its area's share of the refill and pile
    // the rest onto ground that was never short.
    //
    // Ready at once, unlike a kill's replacement: nobody fought for this
    // ground, so there is no cleared screen to keep clear. Whatever cannot be
    // placed falls through to the top-up, as a casualty does.
    for (const CensusMob& lost : vanished_) {
        if (lost.zone >= zones_.size()) continue;
        stockZone(world, terrain, content, zones_[lost.zone], lost.zone, viewers, rng, nowMillis,
                  Slot::Vanished, lost.position);
    }
    vanished_.clear();
}

// ---------------------------------------------------------------------------
// Waking it up
// ---------------------------------------------------------------------------

// Wake the ahead.
// Time O(viewers * items + T), space O(S) (including promoteLatent()).
void SpawnSystem::wakeAhead(World& world, const Terrain& terrain, const ContentRegistry& content,
                            Rng& rng, double nowMillis) {
    // kLatentWakeMargin covers a WALK between passes. A bubble, a teleporter or
    // a join covers thousands of units in one tick, and waking only on the pass
    // left a flower arriving that way on an empty screen for up to half a
    // second, then filled it all at once. So a viewer that has come more than
    // half the margin from every point a wake was done from this pass is woken
    // round now -- and only that viewer: re-walking every band for everyone
    // every tick cost a sixth of a busy tick.
    constexpr double kOutranSq = (kLatentWakeMargin * 0.5) * (kLatentWakeMargin * 0.5);
    wakeSeers_.clear();
    for (const Viewer& viewer : viewers_) {
        bool covered = false;
        for (const Viewer& woken : wokenFrom_) {
            if (woken.realm == viewer.realm &&
                distanceSq(woken.position, viewer.position) <= kOutranSq) {
                covered = true;
                break;
            }
        }
        if (!covered) wakeSeers_.push_back(viewer);
    }
    if (wakeSeers_.empty()) return;
    promoteLatent(world, terrain, content, wakeSeers_, viewers_, rng, nowMillis);
    wokenFrom_.insert(wokenFrom_.end(), wakeSeers_.begin(), wakeSeers_.end());
}

// Promote the latent.
// Time O(records * viewers + candidates log candidates + T), space O(candidates + S).
// Including spawn attempts.
void SpawnSystem::promoteLatent(World& world, const Terrain& terrain, const ContentRegistry& content,
                                const std::vector<Viewer>& seers, const std::vector<Viewer>& viewers,
                                Rng& rng, double nowMillis) {
    // Nobody is looking at anything, so nothing has to be awake. This is also
    // what keeps an unattended server from paying for the population it holds:
    // the whole map is stocked and not one of it is simulated.
    if (seers.empty()) return;

    // Gathered first and woken nearest-first. There is no allowance per band:
    // a player arriving through a door, or wearing antennae that show half the
    // map, sees the whole of what is in front of them at once rather than
    // watching it fill in over several seconds. mobCap is the only limit, and
    // when it binds the order decides what stays asleep -- the far edge of the
    // widest view, never the ground somebody is standing on.
    wakeList_.clear();
    for (std::size_t index = 0; index < zones_.size(); ++index) {
        SpawnZone& zone = zones_[index];
        if (zone.latent.empty()) continue;
        // The cheap rejection, and the reason this is affordable at all: one
        // rectangle test per viewer says whether the band's records are worth
        // walking, and on a map with two dozen bands almost none of them are.
        if (!zoneInView(zone.bounds, zone.realm, seers, kLatentWakeMargin)) continue;

        for (std::size_t i = 0; i < zone.latent.size(); ++i) {
            const LatentMob& record = zone.latent[i];
            if (nowMillis < record.readyMillis ||
                !seenBy(seers, zone.realm, record.position, kLatentWakeMargin)) {
                continue;
            }
            // Nobody's lap, at the moment the body actually appears.
            //
            // The record's own placement test was made against where the
            // players were when it was WRITTEN, which for a replacement is up
            // to twelve seconds and three thousand units ago, and for a record
            // stocked cold is before anybody had arrived at all. Waking one on
            // the spot a flower is standing on materialises a mob already
            // touching it, and body damage is dealt on the tick after that --
            // which is the "a mob spawned on me and killed me" report.
            //
            // LEFT LATENT rather than dropped or moved: the band's population
            // is correct where it stands, and the record wakes on a later pass
            // the moment the player has taken a step away. Its own footprint,
            // because a mob whose body is a hundred units across has to keep
            // its edge as far off as a small one does -- the largest body its
            // size roll can give it, and a centipede's whole body, laid out
            // along the bearing it wakes facing (wakingFacing).
            const SpawnFootprint footprint = spawnFootprint(content, record.mobIndex, record.rarity);
            const std::optional<double> facing =
                wakingFacing(viewers, zone.realm, record.position, footprint, kMinSpawnDistance, rng);
            if (!clearOfEveryLap(viewers, zone.realm, record.position, footprint, facing,
                                 kMinSpawnDistance)) {
                continue;
            }
            double nearestSq = std::numeric_limits<double>::infinity();
            for (const Viewer& viewer : seers) {
                if (viewer.realm != zone.realm) continue;
                nearestSq = std::min(nearestSq, distanceSq(viewer.position, record.position));
            }
            wakeList_.push_back(WakeCandidate{static_cast<std::uint16_t>(index),
                                              static_cast<std::uint32_t>(i), nearestSq, facing});
        }
    }
    if (wakeList_.empty()) return;
    // Compare wake list by distance squared.
    // Callback time O(1), space O(1).
    std::sort(wakeList_.begin(), wakeList_.end(), [](const WakeCandidate& a, const WakeCandidate& b) {
        return a.distanceSq < b.distanceSq;
    });

    std::size_t attempted = 0;
    for (; attempted < wakeList_.size() && census_.mobs < mobCap; ++attempted) {
        const WakeCandidate& candidate = wakeList_[attempted];
        SpawnZone& zone = zones_[candidate.zone];
        const LatentMob& record = zone.latent[candidate.index];
        const Entity spawned =
            spawnMobAt(world, terrain, content, record.mobIndex, record.rarity, record.position,
                       zone.realm, nowMillis, rng, 0, candidate.zone, candidate.facing, true, {},
                       record.previouslyActive ? Arrival::Existing : Arrival::New);
        if (spawned == NULL_ENTITY) continue;
        // census_.mobs is spawnMobAt's to raise -- it is the cap every spawn
        // path shares, and counting it twice here would halve the ceiling for
        // everything else in the same pass.
        ++zone.liveMobs;
        ++census_.promotedTotal;
        noteLiveBandMob(world, spawned, candidate.zone);
    }

    // Every record that was tried is gone from the records, woken or not: one
    // whose type the content no longer defines cannot be woken and must not be
    // retried every pass forever, and dropping it lets the band stock a
    // replacement it can actually place. Removed highest index first within
    // each band, so a swap with the back never moves a record still to go.
    wakeList_.resize(attempted);
    // Compare wake list by zone.
    // Callback time O(1), space O(1).
    std::sort(wakeList_.begin(), wakeList_.end(), [](const WakeCandidate& a, const WakeCandidate& b) {
        return a.zone != b.zone ? a.zone < b.zone : a.index > b.index;
    });
    for (const WakeCandidate& candidate : wakeList_) {
        std::vector<LatentMob>& latent = zones_[candidate.zone].latent;
        latent[candidate.index] = latent.back();
        latent.pop_back();
    }
}

// ---------------------------------------------------------------------------
// Reading the latent population back
// ---------------------------------------------------------------------------

// Get the number of latents.
// Time O(zones), space O(1).
int SpawnSystem::latentCount() const {
    std::size_t total = 0;
    for (const SpawnZone& zone : zones_)
        total += zone.latent.size();
    return static_cast<int>(total);
}

// Update the latent sites.
// Time O(zones * mobs), space O(zones * mobs) (amortized).
void SpawnSystem::latentSites(Realm realm, std::vector<LatentSite>& out) const {
    for (const SpawnZone& zone : zones_) {
        if (zone.realm != realm) continue;
        for (const LatentMob& record : zone.latent) {
            out.push_back(LatentSite{record.position, record.mobIndex, record.rarity, zone.difficulty});
        }
    }
}

// ---------------------------------------------------------------------------
// Announcements
// ---------------------------------------------------------------------------

// Look up the boss chance at the given position.
// Time O(zones * vertices), space O(1).
double SpawnSystem::bossChanceAt(Realm realm, Vec2 at, std::uint16_t zone) const {
    const double difficulty = zone < zones_.size() ? zones_[zone].difficulty : difficultyAt(realm, at);
    return spawnChanceAtLeast(difficulty, kAnnouncedRarity);
}

// Announce if notable.
// Time O(spawns + zones * vertices), space O(1) (amortized).
void SpawnSystem::announceIfNotable(World& world, const ContentRegistry& content, Entity entity,
                                    std::uint16_t mobIndex, Rarity rarity, Vec2 position, Realm realm,
                                    std::uint16_t zone) {
    if (rarityIndex(rarity) < rarityIndex(kAnnouncedRarity)) return;
    // A prestige twin's supers are its bands' everyday stock, not events: the
    // server would announce one every few seconds.
    if (prestigeRealm(realm)) return;
    // Nor an endless realm's, for the same reason: they are its stock, as a
    // twin's are. Tagged, so the defeat goes as quietly.
    if (rarity == Rarity::Super && endlessRealm(realm)) {
        world.add<QuietBoss>(entity);
        return;
    }
    // Nor are the waves': from wave 250 every mob there is one. Their eternals
    // and apexes are a 1% and 0.1% chance on top of that, and are news
    // wherever they stand (user, 2026-11-13).
    if (realm == kWavesRealm && rarityIndex(rarity) < rarityIndex(Rarity::Eternal)) return;
    // A permanent fixture is not an event. A dummy reaches this through a band
    // that names it outright, up to eternal, or the console's spawn, and
    // announcing those would put a line in chat for a post nobody has to
    // fight. (The shipped DPS row is the jungle's map NPCs, which NpcSystem
    // places and which never come through here.)
    if (mobIndex >= content.mobCount() || content.mob(mobIndex).neverAmbient) return;
    // Nor is a super on ground that grows them as more than kQuietBossChance
    // of its stock (user, 2026-11-13): there it is what the band is for, not
    // an event. Tagged, so its defeat goes as quietly. Eternals and apexes are
    // clock-rationed and announce wherever they stand.
    if (rarityIndex(rarity) < rarityIndex(Rarity::Eternal) &&
        bossChanceAt(realm, position, zone) > kQuietBossChance) {
        world.add<QuietBoss>(entity);
        return;
    }
    // Oldest first, so a server that never drains this keeps the announcements
    // somebody might still care about instead of the ones from an hour ago --
    // but lowest tier first of all. A band restocking in bulk (after a
    // killall, say) places dozens of supers in one pass, and the eternal its
    // biome's clock made out of one of them must not be pushed out by the
    // rest.
    if (bossSpawns.size() >= kMaxPendingBossSpawns) {
        const auto victim = std::min_element(bossSpawns.begin(), bossSpawns.end(),
                                             // Compare boss spawns by rarity.
                                             // Callback time O(1), space O(1).
                                             [](const BossSpawn& a, const BossSpawn& b) {
                                                 return rarityIndex(a.rarity) < rarityIndex(b.rarity);
                                             });
        if (rarityIndex(rarity) < rarityIndex(victim->rarity)) return;
        bossSpawns.erase(victim);
    }
    bossSpawns.push_back(BossSpawn{entity, mobIndex, rarity, position, realm});
}

} // namespace flix
