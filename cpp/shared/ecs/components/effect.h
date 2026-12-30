#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "shared/core/types.h"
#include "shared/ecs/component.h"
#include "shared/ecs/entity.h"
#include "shared/game/elements.h"
#include "shared/game/rarity.h"

namespace flix {

struct GroundEffectTag {};

/// `Sacrifice` is not a field at all -- nothing reads a GroundEffect for it --
/// but it rides the Effect wire kind with the others: see SacrificeRitual.
enum class GroundEffectKind : std::uint8_t {
    Poison = 0,
    Web = 1,
    Radiation = 2,
    Sacrifice = 3,
    /// What is left of a tomb once it is broken open: see MobRemains.
    OpenTomb = 4,
    /// A web that zaps what it catches: behaves as Web in every system
    /// (slow, discrete-hit tick, replication, hide-others) and differs only
    /// in that the client strokes it light-blue and it fires a lightning
    /// strike from its centre. Appended so existing wire values are untouched.
    ElectricWeb = 5,
};

/// What is left lying where a mob with `remains_ms` died -- florr's opened
/// tomb, its lid gone and its insides dark. Nothing touches it and it
/// touches nothing: streamed as an Effect of kind OpenTomb at `radius` (the
/// dead mob's DRAWN radius) and its last facing, until its Lifetime runs out.
struct MobRemains {
    double radius = 0;
};

/// A sacrifice being answered: the ritual laid where a flower died wearing one.
///
/// Streamed as an Effect of kind Sacrifice at `radius`, turned to a random
/// angle. The client draws a grey star of that radius -- five times the
/// mob's -- that turns everything under it grey but flowers, petals and the
/// summoned mob itself (net::SpawnSacrificed), and over it a pentagram in
/// legendary red the size of the mob, traced over kSacrificeRitualMillis. When
/// the tracing is done the server summons the mob at the centre, and the
/// ritual stands until that mob is dead.
struct SacrificeRitual {
    std::uint16_t mobIndex = 0;
    Rarity rarity = Rarity::Common;
    double summonAtMillis = 0;
    /// The grey star's: kSacrificeRitualRadiusScale times the summoned mob's
    /// radius, the nominal one until it stands, then its body's.
    double radius = 0;
    /// The mob, once summoned. NULL_ENTITY while the pentagram is being drawn.
    Entity mob = NULL_ENTITY;
    /// Who spent it, for the notices: their connection, or 0.
    std::uint32_t ownerConnection = 0;
};

/// How long the pentagram takes to draw before the mob is summoned.
inline constexpr double kSacrificeRitualMillis = 5000.0;
/// The grey star's radius over the summoned mob's. The red pentagram is the
/// mob's own size: the star's radius over this.
inline constexpr double kSacrificeRitualRadiusScale = 5.0;
/// The grey star's inner corners over its points: where a pentagram's lines
/// cross, the golden-ratio inset 1 / phi^2.
inline constexpr double kSacrificeStarInner = 0.38196601125;

/// Whether `point` lies inside the grey star of a ritual at `centre`, turned
/// to `facing` (point 0 along it) with its points at `radius` -- the shape the
/// client fills, not its circle. The star is drawn round its centre, so the
/// point is inside exactly when it is on the centre's side of the one edge
/// whose wedge it falls in.
/// Check the inside sacrifice star.
/// Time O(1), space O(1).
inline bool insideSacrificeStar(Vec2 centre, double facing, double radius, Vec2 point) {
    const Vec2 offset = point - centre;
    if (!(offset.lengthSq() <= radius * radius)) return false;
    constexpr double kStep = kTau / 10.0;
    double along = std::fmod(offset.angle() - facing, kTau);
    if (along < 0.0) along += kTau;
    const int corner = std::min(9, static_cast<int>(along / kStep));
    // Look up the entry at these coordinates.
    // Callback time O(1), space O(1).
    const auto at = [&](int k) {
        return Vec2::fromAngle(facing + k * kStep, k % 2 == 0 ? radius : radius * kSacrificeStarInner);
    };
    const Vec2 a = at(corner);
    const Vec2 edge = at(corner + 1) - a;
    // Get the cross.
    // Callback time O(1), space O(1).
    const auto cross = [&](Vec2 v) { return edge.x * v.y - edge.y * v.x; };
    return cross(offset - a) * cross(-a) >= 0.0;
}

/// Marks a one-tick damage field as a LIGHTNING strike's, so the hit it
/// resolves is reported in the strike's own cyan rather than as an ordinary
/// petal hit.
///
/// A tag beside the effect rather than a fourth GroundEffectKind: the kind
/// decides how a field is drawn, how wide it reaches for its victim and which
/// side of the rim counts as inside, and a strike wants every one of those to
/// stay exactly what the burst already had. All it wants is a different colour
/// on the number.
///
/// `glitch` is a glitch form's strike (glitch_lightning): each victim's hit is
/// rolled as a glitch petal's is and reported green instead of cyan.
struct LightningBurst {
    bool glitch = false;
    /// The only victims this strike may land on, picked when it was thrown
    /// (the plain lightning petal's tier + 2 nearest). Empty is the uncapped
    /// strike: everything the field's reach covers, as before.
    std::vector<Entity> targets;
};

struct GroundEffect {
    GroundEffectKind kind = GroundEffectKind::Poison;
    Entity owner = NULL_ENTITY;
    double radius = 0;
    double damagePerSecond = 0;
    double slowFactor = 1.0;
    Rarity rarity = Rarity::Common;
    /// A field with an interval deals one discrete hit per victim on that
    /// cadence; pollen sets it to its whole lifetime, so once each. A uranium
    /// cloud deals it once, the tick it is laid, scaled down with each
    /// victim's distance from the petal, and then zeroes it (see
    /// CombatSystem::tickGroundEffects).
    double damagePerHit = 0;
    double damageIntervalMillis = 0;
    /// The slow lands on flowers too. Set on the web a MOB lays (gardn's
    /// alloc_web), whose whole job is to catch the flower chasing through it;
    /// a Web petal's field keeps the reference's rule and slows mobs only.
    bool slowsFlowers = false;
    /// How long the bite a uranium cloud puts on its wearer lasts. See
    /// RadiationSpec.
    double poisonDurationMillis = 0;
    /// Uranium poisons its wearer as well: `owner` at this rate, for
    /// poisonDurationMillis, every tick the field stands, anywhere in its realm.
    double ownerPoisonPerSecond = 0;
    /// What a dropped pollen has left to take: every mob it bites hits it
    /// back for its own damage, as any petal pays to land a hit, and the puff
    /// is gone once this runs out. Zero for a field nothing can break -- a
    /// web, a uranium cloud, a bumble bee's trail.
    double health = 0;
    ElementalHit elemental;
    /// An instant area hit standing in as a field (PetalSystem::emitDamageBurst
    /// -- a lightning strike, a battery's discharge, a blast, a raindrop
    /// pulse): resolved on exactly one field pass, the first, and then gone.
    /// Not a Lifetime, which is paid in the tick's dt: once a slow server's
    /// smoothed step passed the 1.5 ticks such a burst was given, it expired
    /// before the pass that should have landed it, and a strike did nothing.
    bool oneShot = false;
    /// The electric web's per-strike damage and its next-strike clock. The web
    /// does no per-victim field damage (damagePerHit stays 0); every
    /// damageIntervalMillis it fires one real lightning strike from its centre
    /// instead (CombatSystem::tickGroundEffects).
    double lightningDamage = 0;
    double nextStrikeMillis = 0;
};

/// The share of a uranium pulse that lands `gap` from the petal in a cloud of
/// `radius`: all of it on the petal and none at the rim, with most of it
/// close in -- (1 - gap/radius)^3, so a quarter of the way out takes 42% and
/// half way out an eighth. The server scales the pulse's damage by it and
/// the client draws the cloud's glow on it, so what you see is what lands.
/// Get the radiation strength.
/// Time O(1), space O(1).
inline double radiationStrength(double gap, double radius) {
    if (!(radius > 0.0)) return 0.0;
    const double left = std::fmin(1.0, std::fmax(0.0, 1.0 - gap / radius));
    return left * left * left;
}

} // namespace flix

FLIX_COMPONENT(flix::GroundEffectTag);
FLIX_COMPONENT(flix::MobRemains);
FLIX_COMPONENT(flix::SacrificeRitual);
FLIX_COMPONENT(flix::LightningBurst);
FLIX_COMPONENT(flix::GroundEffect);
