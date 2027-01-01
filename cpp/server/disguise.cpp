// The Disguise petal: a flower wearing one looks like a mob of the ground it
// put the petal on, and that mob's kind does not seek it out.
//
// The look is rolled here, once, the first tick the petal is on the active bar
// with its reload served -- every equip, swap and new body puts a worn petal
// through its full reload first (PetalSystem), 20 s up to ultra and shorter
// above -- and the flower stands in a spawn band (SpawnSystem::rollDisguise).
// It is
// kept wherever the flower walks afterwards -- it is the mob of the place the
// petal took effect in, not of wherever the flower happens to be -- and it is
// dropped the tick the petal leaves the active bar. A new body starts
// undisguised, so a flower that dies and comes back rolls again. Ground no
// band covers (a town, the arena, the maze) grows no mob, so there is nothing
// to pass for there; the roll waits until the flower walks into a band.
//
// What the disguise DOES is MobAiSystem's: a hostile mob of the disguise's
// kind, of a tier BELOW the petal's and no higher than ultra, does not acquire
// the flower, and lets go of it unless the flower is the one that hurt it.
// Everything neutral about the mob -- turning on whatever hurt it, a bulb's
// glow -- still applies. A mob of the petal's tier or above, or any super or
// higher, sees through it and hunts as ever (PlayerVisuals::fools).

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/game_server.h"
#include "shared/ecs/predicates.h"

#include "server/game_server_internal.h"
#include "server/systems/spawning.h"

namespace flix {

// Process the disguises.
// Time O(players + T), space O(S).
void GameServer::serviceDisguises() {
    const ContentRegistry& registry = content();
    Query<PlayerTag, Transform, Loadout, PlayerVisuals> players{world_};
    // Count matching players.
    // Callback time O(T), space O(S) (including equippedPetal() and rollDisguise()).
    players.each([&](Entity body, PlayerTag&, Transform& at, Loadout& loadout, PlayerVisuals& visuals) {
        // A mimic beside a disguise is a disguise too, at the mimic's tier, as
        // it is every other worn effect (equippedPetal). Two worn: the better
        // one sets the tier, and the second is a spare. One still serving its
        // reload is not worn yet: the disguise is up only once it has reloaded.
        bool worn = false;
        Rarity best = Rarity::Common;
        for (int i = 0; !loadout.disabled(clockMillis_) && i < kLoadoutActiveSlots; ++i) {
            if (loadout.slots[static_cast<std::size_t>(i)].broken) continue;
            const EquippedPetal equipped = equippedPetal(registry, loadout, i);
            if (equipped.empty() || equipped.configIndex >= registry.petalCount() ||
                !petalDisguises(registry.petal(equipped.configIndex))) {
                continue;
            }
            if (!worn || rarityIndex(equipped.rarity) > rarityIndex(best)) best = equipped.rarity;
            worn = true;
        }
        if (!worn) {
            visuals.disguiseMob = PlayerVisuals::kNoDisguise;
            visuals.disguisePetalRarity = Rarity::Common;
            return;
        }
        visuals.disguisePetalRarity = best;
        if (visuals.disguised() || !isStanding(world_, body)) return;
        const SpawnSystem::Disguise rolled =
            spawning_->rollDisguise(registry, at.position, at.realm, rng_);
        if (rolled.mobIndex == kInvalidIndex) return;
        visuals.disguiseMob = rolled.mobIndex;
        visuals.disguiseRarity = rolled.rarity;
    });
}

} // namespace flix
