#pragma once
// Player-only visual flags shared by simulation, snapshots and rendering.
//
// All three travel on the wire in every Player record, and renderFlags is also
// persisted in the account database, so never renumber a value. (They began as
// a mirror of src/player.ts; see git history.) They are deliberately separate
// from the generic EntityState bits: EntityState is transient simulation
// state, while these describe the flower body and its cosmetics.

#include <cstdint>

namespace flix {

enum FaceFlag : std::uint8_t {
    FaceNone = 0,
    FacePoisoned = 1 << 0,
    FaceDandelioned = 1 << 1,
    FaceDeadEyes = 1 << 2,
    FaceSquareEyes = 1 << 3,
    FaceAttacking = 1 << 4,
    FaceDefending = 1 << 5,
    FaceHasCorruption = 1 << 6,
    /// A worn bandage is holding the flower up past a killing blow (florr's
    /// Undead): drawn in the undead green, wrapped in the bandage.
    FaceUndead = 1 << 7,
};

enum EquipFlag : std::uint16_t {
    EquipNone = 0,
    EquipCutter = 1 << 0,
    EquipThirdEye = 1 << 1,
    EquipObserver = 1 << 2,
    EquipAntennae = 1 << 3,
    EquipTest1 = 1 << 4,
    /// Set alongside EquipCutter for the lightning cutter, so the client can
    /// paint its cyan blade when a worn strike is configured.
    EquipLightningCutter = 1 << 5,
    /// The Champion's Crown, drawn on the flower's head.
    EquipCrown = 1 << 6,
    /// A disc, drawn as a black ring around the flower.
    EquipDisc = 1 << 7,
    /// A bandage, drawn wrapped round the flower for as long as it is worn
    /// (user, 2026-10-22) -- not only while it holds the flower Undead.
    EquipBandage = 1 << 8,
    /// Not equipment: the flower is underground (a popped shovel), drawn
    /// faded with its ring. Rides this word because it is per flower, sent in
    /// every Player record and had bits free; the face byte is full.
    EquipUnderground = 1 << 9,
    /// Not equipment either: newly corrupted and not yet able to damage other
    /// players (PlayerVisuals::corruptionHarmless), drawn as a red health bar.
    EquipCorruptionHarmless = 1 << 10,
    /// Not equipment: a moderator's "/mod invis". Only staff are ever sent
    /// such a flower, and they draw it see-through.
    EquipModInvisible = 1 << 11,
};

enum PlayerRenderFlag : std::uint32_t {
    PlayerRenderNone = 0,
    PlayerRenderGlitch = 1 << 2,
};

/// Bits 0 and 1 were the Pumpkin and Robot skins, removed 2026-11-02. The
/// database loader strips them from accounts saved while they existed.
inline constexpr std::uint32_t kRetiredRenderFlags = (1u << 0) | (1u << 1);

} // namespace flix
