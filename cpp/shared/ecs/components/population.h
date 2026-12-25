#pragma once

#include <cstdint>
#include <vector>

#include "shared/ecs/component.h"
#include "shared/ecs/components/bounty.h"
#include "shared/ecs/entity.h"
#include "shared/game/constants.h"

namespace flix {

/// Bookkeeping for a mob the population controller owns.
///
/// Carrying it is what makes a mob "ambient". A pet, a boss placed by a
/// script, or anything else spawned outside this system has none, so it is
/// neither counted against the caps nor recycled out from under its owner.
struct AmbientMob {
    /// Last time the mob was inside any player's buffered viewport. Stamped at
    /// spawn, so a mob placed into an empty world still gets the full grace period rather
    /// than being recycled on the very next pass.
    double lastNearPlayerMillis = 0;
    /// The spawn band that owns this mob, or kInvalidIndex when nothing does.
    ///
    /// It is what makes a live mob and a latent record the same thing seen in
    /// two states: the band counts both against its target, and a mob nobody
    /// has been near goes back into THIS band's records rather than
    /// disappearing. kInvalidIndex is everything a band did not place -- a
    /// nest's escorts, a centipede's body, the arena and maze populations, a
    /// mob an operator conjured -- and such a mob is recycled the old way,
    /// destroyed outright, because no band is keeping a slot for it.
    std::uint16_t zone = kInvalidIndex;
    /// When this mob appeared relative to every other, counting up from one.
    /// What "the extra one" means when a biome holds two eternals (or two
    /// apexes): the later of them is the one that goes. A sequence rather
    /// than a time, because a band stocks dozens in one tick.
    std::uint64_t spawnOrder = 0;
};

/// A nest working through the escalating `spawn_waves` list in its config.
///
/// Distinct from Spawner, which repeats ONE child type on a timer: a wave is a
/// heterogeneous group and the list gets harder as it goes. Kept as its own
/// component rather than widened into Spawner because two mobs in the whole
/// data set have waves, and every other nest would carry the empty vector.
struct NestWaves {
    std::uint16_t mobIndex = 0; ///< the nest's own config, where the list lives
    /// The health the nest had when its bands were last weighed.
    ///
    /// A wave is released by DAMAGE, never by a clock: the band is a pure
    /// function of how much health is left, so an untouched hole stays silent
    /// and one big hit fires every band it crossed at once. That is the whole
    /// shape of the ant-hole fight.
    double previousHealth = 0;
    /// Deepest band released so far. Nothing is scheduled from it -- the band
    /// is recomputed from current health on every drop -- it is the nest's
    /// phase, for anything reporting on a hole.
    std::uint16_t nextWave = 0;
    /// The nest's damage ledger as it stood when it was last weighed, so the
    /// player who landed THIS tick's hit can be told apart from everyone who
    /// has ever chipped at it. A neutral mob the wave sends out turns straight
    /// on that player rather than waiting to be hit itself.
    std::vector<Bounty::Share> ledgerSeen;
    /// Live escorts from previous waves, pruned as they die. Holding handles
    /// rather than a count is what makes the brood survive a mob dying: a stale
    /// counter would leak the slot forever.
    std::vector<Entity> children;
};

/// A target dummy placed as a mob. It belongs to the population but never
/// occupies the biome's Eternal or Apex slot.
struct PermanentFixture {};

/// A boss whose spawn was not announced (kQuietBossChance), so its defeat is
/// not either: chat never mourns a boss nobody was told about. Set once at the
/// spawn and carried to whatever the mob turns or divides into, so the answer
/// is the ground it was born on, not the ground it happens to die on.
struct QuietBoss {};

} // namespace flix

FLIX_COMPONENT(flix::AmbientMob);
FLIX_COMPONENT(flix::NestWaves);
FLIX_COMPONENT(flix::PermanentFixture);
FLIX_COMPONENT(flix::QuietBoss);
