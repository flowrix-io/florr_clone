#pragma once
// Admin tiers: how much of the console an admin reaches.
//
// Tier 1 is everything an admin could do before tiers existed. Each tier below
// it loses one more power and keeps every loss of the tiers above it:
//
//   owner   everything, and reaches tier 1 admins (below)
//   tier 1  everything
//   tier 2  cannot update the server, manage wave rooms, block addresses
//           from making guests, read who muted and unmuted a player or
//           rename accounts
//   tier 3  cannot update the server, manage wave rooms or give petals to
//           anyone but themselves
//   tier 4  cannot update the server, manage wave rooms, give petals to anyone
//           but themselves or spawn mobs
//
// "To themselves" is a database admin's own account, by id. A temporary grant
// at tier 3 or 4 gives nothing (chat_commands.cpp, `give`).
//
// A database admin's tier is the account's `adminTier` (absent means 1, which
// is what every admin from before tiers is), written in the database file on
// the server's own machine. In game, only `promote_admin` and `demote_admin`
// move it: a full admin raises an admin of a lower tier, up to their own tier
// and no further, or lowers one, down to the bottom.
// The database editor refuses it, as it refuses the `admin` flag. A temporary
// grant carries a tier of its own, chosen by the admin who lends it, at their
// own tier or below.
//
// The SERVER OWNER is a rank above tier 1, kOwnerAdminTier: tier 1's powers,
// and the one rank that stands over tier 1 admins, so it bans, unbans, demotes
// and promotes them as every tier does the tiers below it. It is the account's
// `"owner": true`, set only in the database file -- never in game, where no
// command names it as a tier to grant or promote to, and never from the
// editor -- and it is NOT a number in `adminTier`, whose strict read turns a
// mistyped value into the bottom tier, never the top.
//
// A full admin may also ban an admin of a LOWER tier from every admin power,
// and lift it (`ban_admin`, `unban_admin`): never their own tier or a higher
// one, so the owner is banned by nobody and tier 4 bans nobody. The ban is on
// the account (Account::adminBanned) and leaves its tier and flag where they
// are.
//
// Everything else the console does -- announce, the database editor's key,
// grant_admin -- keeps its own rule on top of this one (chat_commands.cpp).
// And no tier changes an admin's password (Database::setPassword).

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <string>

namespace flix {

/// The server owner's rank: above every tier, so it reaches tier 1.
inline constexpr int kOwnerAdminTier = 0;
inline constexpr int kTopAdminTier = 1;
inline constexpr int kBottomAdminTier = 4;
/// What GameServer::adminTier says of a session that holds no admin standing.
inline constexpr int kNotAnAdmin = -1;

enum class AdminPower {
    UpdateServer,   ///< `update`
    ManageWaves,    ///< `start_waves` and `stop_waves`: opening and closing the
                    ///< wave survival rift
    GivePetals,     ///< `give` to another account, the database editor, which
                    ///< can write any bag, and everything that becomes petals
                    ///< in somebody's bag: the star code verbs and `sacrifice`
    SpawnMobs,      ///< `spawn` and `spawn_npc`
    BlockGuests,    ///< `block_guests`, `unblock_guests`, `list_guest_blocks`,
                    ///< and the same for every kind of account: `block_signups`,
                    ///< `unblock_signups`, `list_signup_blocks`
    MuteHistory,    ///< `mute_history`: who muted and unmuted an account, when
    SkinVotes,      ///< `skin_votes` and `clear_skin_votes`: who voted on a
                    ///< skin, and taking a dislike-bomber's votes back off
    RenameAccounts, ///< `rename`: changing another account's username
    RenameGuilds,   ///< `guild rename`: changing a guild's tag
};

/// The lowest tier (the largest number) that still holds `power`.
/// Look up the lowest tier by its properties.
/// Time O(1), space O(1).
constexpr int lowestTierWith(AdminPower power) {
    switch (power) {
        case AdminPower::UpdateServer:
            return 1;
        case AdminPower::ManageWaves:
            return 1;
        case AdminPower::GivePetals:
            return 2;
        case AdminPower::SpawnMobs:
            return 3;
        case AdminPower::BlockGuests:
            return 1;
        case AdminPower::MuteHistory:
            return 1;
        case AdminPower::SkinVotes:
            return 1;
        case AdminPower::RenameAccounts:
            return 1;
        case AdminPower::RenameGuilds:
            return 1;
    }
    return kTopAdminTier;
}

/// A tier an admin can be given in game -- granted, promoted or demoted to:
/// 1 to 4. The owner's rank is not one of them.
/// Validate the admin tier.
/// Time O(1), space O(1).
constexpr bool validAdminTier(int tier) {
    return tier >= kTopAdminTier && tier <= kBottomAdminTier;
}

/// Whether an admin of `tier` holds `power`. Anything that is not a tier or
/// the owner's rank holds nothing, so "not an admin" is refused too.
/// Check the admin tier allows.
/// Time O(1), space O(1).
constexpr bool adminTierAllows(int tier, AdminPower power) {
    return tier >= kOwnerAdminTier && tier <= kBottomAdminTier && tier <= lowestTierWith(power);
}

/// "the server owner" or "tier 3", for "X is ..." and "(...)".
/// Get the admin tier label.
/// Time O(bytes), space O(bytes).
inline std::string adminTierLabel(int tier) {
    return tier == kOwnerAdminTier ? std::string("the server owner") : "tier " + std::to_string(tier);
}

/// "update the server", for a refusal's "Tier 3 admins cannot ...".
/// Get the admin power verb.
/// Time O(1), space O(1).
inline const char* adminPowerVerb(AdminPower power) {
    switch (power) {
        case AdminPower::UpdateServer:
            return "update the server";
        case AdminPower::ManageWaves:
            return "manage wave rooms";
        case AdminPower::GivePetals:
            return "give petals";
        case AdminPower::SpawnMobs:
            return "spawn mobs";
        case AdminPower::BlockGuests:
            return "block account creation";
        case AdminPower::MuteHistory:
            return "see who muted or unmuted a player";
        case AdminPower::SkinVotes:
            return "see or clear skin votes";
        case AdminPower::RenameAccounts:
            return "rename accounts";
        case AdminPower::RenameGuilds:
            return "rename guild tags";
    }
    return "do that";
}

/// "Tier 3 admins cannot give petals (tiers 1-2 only)."
/// Get the admin tier refusal.
/// Time O(bytes), space O(bytes).
inline std::string adminTierRefusal(int tier, AdminPower power) {
    const int lowest = lowestTierWith(power);
    return "Tier " + std::to_string(tier) + " admins cannot " + adminPowerVerb(power) +
           (lowest == kTopAdminTier ? std::string(" (tier 1 only).")
                                    : " (tiers 1-" + std::to_string(lowest) + " only).");
}

} // namespace flix
