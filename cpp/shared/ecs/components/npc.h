#pragma once

#include <cstdint>

#include "shared/core/types.h"
#include "shared/ecs/component.h"
#include "shared/game/npc.h"
#include "shared/game/rarity.h"

namespace flix {

/// An NPC. Deliberately NOT a MobTag entity, although it wears a mob's config:
/// see shared/game/npc.h for everything that buys.
struct NpcTag {};

/// The whole state of one bee cruise, for a mover that is not a mob -- an NPC
/// -- and so carries none of the mob components the AI keeps it in. The step
/// itself is stepBeeCruise() in server/systems/mob_ai.h, the same one a bee's
/// idle drift runs.
struct BeeCruise {
    /// The base heading the weave swings about, and when it was last re-picked.
    double heading = 0;
    double headingPickedMillis = 0;
    /// The drift store: friction and the clamp are applied to it each step.
    Vec2 velocity;
    /// This cruiser's offset into the weave, so two are never in step.
    double phase = 0;
};

/// What makes an NpcTag entity an NPC: which mob it wears, and where it lives.
///
/// The mob config and tier are here rather than in a MobType because an NPC is
/// not a mob, and MobType is what several systems read to decide that
/// something IS one. Replicated carries the same two numbers to the client.
struct Npc {
    std::uint16_t configIndex = 0;
    Rarity rarity = Rarity::Common;
    NpcService service = NpcService::None;
    /// Where it was put down. An NPC has no Motion and nothing moves it, so
    /// this is also where it stands; it is kept apart from the Transform so
    /// that a respawn puts it back on its mark whatever the Transform says.
    Vec2 home;
    /// When its idle glance next moves on. Only read by an NPC that stands
    /// still, and only while no flower is inside kNpcWatchRange -- with one
    /// there, it looks at the nearest. One that cruises looks where it goes.
    double nextGlanceMillis = 0;
    double nextMarketGiftMillis = 0;
    /// Whether it cruises about its home the way a bee does, and on what
    /// thrust and under what ceiling (units a second): its mob's `bee_ai`,
    /// `speed` and `cruiseSpeed`, resolved at spawn through beeCruiseDrive().
    /// An NPC whose mob does not fly like a bee stands still -- a target dummy
    /// that wandered off would not be one.
    bool cruises = false;
    double speed = 0;
    double cruiseCeiling = 0;
    BeeCruise cruise;
    /// Its mob's `npc.still`: it neither cruises nor turns to watch anybody,
    /// facing east -- its drawing's own pose -- where it was put down.
    bool still = false;
    /// An assembler's one recipe: an index into its mob's `npc.recipes`,
    /// rolled when it is put down, as florr's assemblers each offer one.
    /// Replicated with the NPC, so the window shows the recipe this one
    /// makes. 0 for every other NPC.
    /// A recipe this one station is made to offer on top of its hourly one
    /// (assemblerRecipe) -- kNoAssemblerRecipe (0xFF) unless a test sets it.
    std::uint8_t recipe = 0xFF;
};

} // namespace flix

FLIX_COMPONENT(flix::NpcTag);
FLIX_COMPONENT(flix::Npc);
