#pragma once
// Checkpoints in the Infinite: places a player marks on the endless realm and
// teleports back to from the dropdown under the minimap.
//
// The rules live here so the server, which enforces them, and the client,
// which greys out what the server would refuse, read the same numbers:
//
//   - at most kMaxCheckpoints per account, saved with the account
//     (PlayerRecord::checkpoints), so they outlast a logout and a restart;
//   - placed only where the ground is easier than kCheckpointDifficultyLimit
//     -- the difficulty of the SECTION the flower stands in
//     (GeneratedSection::difficulty, 0..130 on the endless realm);
//   - at most one per section: a section is one biome inside one zone, the
//     named area the minimap caption shows ("Verdant Glade");
//   - kCheckpointCooldownMillis between two teleports, per account.
//
// The server checks every one of these again: what the client shows is a
// courtesy.

#include <cstdint>

namespace flix {

inline constexpr int kMaxCheckpoints = 3;
/// A checkpoint goes down only where the section's difficulty is BELOW this.
inline constexpr double kCheckpointDifficultyLimit = 45.0;
inline constexpr double kCheckpointCooldownMillis = 30000.0;

/// net::ClientMessage::Checkpoint's op.
enum class CheckpointOp : std::uint8_t {
    List = 0,       ///< send the list back; changes nothing
    Place = 1,      ///< a checkpoint where the flower stands
    Teleport = 2,   ///< to checkpoint `slot`
    Remove = 3,     ///< forget checkpoint `slot`
};

} // namespace flix
