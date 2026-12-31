#pragma once
// Squads: the four-flower party the browser build's `/squad` commands make.
//
// A squad is a conversation, not a record. It lives in memory, it is keyed by
// the CONNECTION rather than by the account, and nothing about it survives a
// restart -- exactly as src/server/squadManager.ts holds it. Split out of
// GameServer because every rule in here ("only the leader may invite", "an
// invite lapses after thirty seconds", "the leader leaving promotes the next
// member") is testable without a socket, and because two roads reach it: the
// `/squad-*` chat commands, and the guild panel's own squad buttons.
//
// Members are named by SquadMemberId rather than by entity: a human's body is
// destroyed and rebuilt on every death, and a party that lost its members each
// time somebody died would not be a party. A bot has no connection, so it is
// named by the one thing it does have, its body.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// n bounds the size of each input or loop range, including nested ranges.
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "shared/ecs/entity.h"
#include "shared/core/types.h"
#include "shared/net/protocol.h"

namespace flix {

/// The reference's MAX_SQUAD_SIZE. Quoted back in half the refusals below, so
/// it is named rather than written out four times.
inline constexpr std::size_t kMaxSquadSize = 4;

/// An invitation lapses after thirty seconds, as the reference's does.
inline constexpr std::int64_t kSquadInviteMillis = 30000;

/// The allowed gap grows by five at each multiple of 50, up to 35.
inline constexpr int squadLevelLimit(int level) {
    return level >= 300 ? 35 : 5 * (1 + level / 50);
}

struct SquadLevelRange {
    int min;
    int max;

    bool contains(int level) const { return min <= level && level <= max; }
    std::string label() const { return std::to_string(min) + "-" + std::to_string(max); }
};

/// Inclusive levels that can squad with this leader.
SquadLevelRange squadLevelRange(int leaderLevel);

/// One squad member: a connected session, or a server-owned bot.
///
/// Connection ids start at 1 (net::Listener::nextId_), so 0 is free to mean
/// "not a connection" and a member is a bot exactly when it has none.
struct SquadMemberId {
    net::ConnectionId connection = 0;
    Entity entity = NULL_ENTITY;

    // Identify a squad member by session.
    // Time O(1), space O(1).
    static SquadMemberId ofSession(net::ConnectionId id) { return {id, NULL_ENTITY}; }
    // Identify a squad member by bot entity.
    // Time O(1), space O(1).
    static SquadMemberId ofBot(Entity body) { return {0, body}; }

    // Check whether the player is a bot.
    // Time O(1), space O(1).
    bool bot() const { return connection == 0; }
    // Check whether the squad member ID is valid.
    // Time O(1), space O(1).
    bool valid() const { return connection != 0 || entity != NULL_ENTITY; }
};

// Check two squads values for equality.
// Time O(1), space O(1).
inline bool operator==(const SquadMemberId& a, const SquadMemberId& b) {
    return a.connection == b.connection && a.entity == b.entity;
}
// Check whether the squads values differ.
// Time O(1), space O(1).
inline bool operator!=(const SquadMemberId& a, const SquadMemberId& b) {
    return !(a == b);
}

struct Squad {
    /// "squad_" plus nine base-36 characters, which is the shape the reference
    /// mints -- `/squad-join <id>` has to be typeable, and the id is printed
    /// in the public listing for exactly that.
    std::string id;
    SquadMemberId leader;
    std::vector<SquadMemberId> members;
    bool isPublic = false;

    // Check whether the squad is full.
    // Time O(1), space O(1).
    bool full() const { return members.size() >= kMaxSquadSize; }
    // Check whether the squad contains the requested value.
    // Time O(members), space O(1).
    bool contains(SquadMemberId who) const;
};

/// Every squad on the server, and the invitations waiting on an answer.
///
/// Every mutator returns the reference's own refusal text, or an empty string
/// on success: the wording is part of the command surface and belongs beside
/// the rule that produced it, not spread over the four call sites that print
/// it.
class SquadRoster {
  public:
    /// Creates a squad led by `leader`. Null when they are already in one,
    /// which is the reference's "You are already in a squad."
    /// Create a squad for the new leader.
    /// Time O(squads * bytes + squads * members), space O(bytes) (expected, amortized).
    Squad* create(SquadMemberId leader, bool isPublic, Rng& rng);

    /// Files a squad made on another server of a sharded game, under the id it
    /// already has. Null when that id, or a member, is taken here.
    /// Restore an existing squad.
    /// Time O(n^3), space O(bytes) (expected).
    Squad* adopt(Squad squad);
    /// Drops a squad and its invitations without a word to anybody in it.
    /// Build the disband.
    /// Time O(invites * bytes), space O(1) (expected).
    void disband(const std::string& id);

    // Find the matching entry in the squad roster.
    // Time O(bytes), space O(1) (expected).
    Squad* find(const std::string& id);
    // Look up the entry for the member.
    // Time O(squads * members), space O(1).
    Squad* forMember(SquadMemberId who);

    /// Joins a public squad without an invite. Bot-led squads are always
    /// public, which is what makes them joinable at all.
    /// Join the public.
    /// Time O(bytes + squads * members), space O(1) (expected, amortized).
    std::string joinPublic(const std::string& squadId, SquadMemberId who);

    /// Adds a bot straight to `squadId`, bypassing the invite flow: a bot has
    /// nobody to answer an invitation.
    /// Add the bot.
    /// Time O(bytes + squads * members), space O(1) (amortized).
    std::string addBot(const std::string& squadId, SquadMemberId bot);

    /// Leader-only visibility toggle. On success `out` is the squad.
    /// Set the visibility.
    /// Time O(squads * members), space O(1).
    std::string setVisibility(SquadMemberId leader, bool isPublic, Squad** out);

    /// Public squads with room left, in creation order.
    /// Get the public squads.
    /// Time O(squads + items log items * bytes), space O(squads + log items) (amortized).
    std::vector<const Squad*> publicSquads() const;

    /// Invites `to` into `from`'s squad. Returns the refusal, or "" once the
    /// invitation is pending.
    /// Get the invite.
    /// Time O(bytes + squads * members), space O(bytes) (expected).
    std::string invite(SquadMemberId from, SquadMemberId to, std::int64_t nowMillis);

    /// The squad whose invitation is waiting on this member's answer, or
    /// null when there is none or it has lapsed.
    ///
    /// Check live biomes and levels before accept() commits the join.
    /// Either can change over the thirty seconds an invitation lives.
    /// Get the pending invite squad.
    /// Time O(bytes), space O(1) (expected).
    const Squad* pendingInviteSquad(SquadMemberId target, std::int64_t nowMillis) const;

    /// Answers the one pending invitation. On success `squadIdOut` names the
    /// squad joined.
    /// Accept the squad invitation.
    /// Time O(bytes + squads * members), space O(bytes) (expected, amortized).
    std::string accept(SquadMemberId target, std::int64_t nowMillis, std::string& squadIdOut);
    // Decline the invitation.
    // Time O(1), space O(1) (expected).
    bool decline(SquadMemberId target);

    /// What leaving did, so the caller can say it out loud. `wasMember` false
    /// means there was nothing to leave.
    struct Departure {
        bool wasMember = false;
        std::string squadId;
        /// The squad emptied and is gone: nobody is left to be told.
        bool disbanded = false;
        /// Set when the leader left and the next member was promoted.
        SquadMemberId promoted;
    };
    // Get the leave.
    // Time O(bytes + squads * members), space O(bytes) (expected).
    Departure leave(SquadMemberId who);

    /// Drops invitations that have lapsed. Called on the server's own clock
    /// rather than from a timer per invite, which is a timer that has to be
    /// cancelled when the target disconnects.
    /// Expire the squad roster.
    /// Time O(invites), space O(1) (expected).
    void expire(std::int64_t nowMillis);

    // Access the registered squads.
    // Time O(1), space O(1).
    const std::unordered_map<std::string, Squad>& all() const { return squads_; }
    // Check whether the squad roster is empty.
    // Time O(1), space O(1).
    bool empty() const { return squads_.empty(); }

  private:
    struct Invite {
        std::string squadId;
        std::int64_t expiresAtMillis = 0;
    };

    std::unordered_map<std::string, Squad> squads_;
    /// Keyed by connection: only a human is ever invited, because only a human
    /// can answer.
    std::unordered_map<net::ConnectionId, Invite> invites_;
};

/// One body in a squad, as the reward rules see it.
///
/// The OWNER matters as much as the body. A squad is paid as one -- every
/// member shares, fought or not -- and a bot cannot hold anything: it owns no
/// account, so an item handed to one is an item nobody receives and a slot no
/// player gets. A bot is still a full member for everything else here, which
/// is the point: it pools its damage into the squad's score, and the humans
/// squadded with it are paid for what it killed. That is what a party of bots
/// is FOR on a server with nobody else on it.
struct SquadBody {
    Entity body = NULL_ENTITY;
    /// The connection behind it, or 0 for a bot.
    net::ConnectionId owner = 0;
    /// A member between lives -- dead, on the title screen, loading back in
    /// -- filed by the body they last played (Session::lastBody). Counted for
    /// a mob only if that body actually hit it: a member who left before the
    /// fight is not paid for it, and does not dilute the squad's score.
    bool away = false;

    /// Whether a free share given to this member goes anywhere.
    /// Check whether the reward goes into storage.
    /// Time O(1), space O(1).
    bool banks() const { return owner != 0; }
};

/// Who ranks together when a mob's rewards are shared out.
///
/// The loot and XP rules cap their payouts in PLAYERS but rank in CONTENDERS,
/// and a squad is one contender -- see cpp/server/loot_eligibility.h. Both
/// systems read this by pointer once per corpse, so it is a flat table rebuilt
/// from the roster rather than the roster itself, which is keyed by connection
/// and knows nothing about bodies.
struct SquadEntityIndex {
    std::unordered_map<Entity, std::size_t> group;
    std::vector<std::vector<SquadBody>> groups;

    // Clear the squad entity index.
    // Time O(entities + groups), space O(1).
    void clear() {
        group.clear();
        groups.clear();
    }
    // Check whether the squad entity index is empty.
    // Time O(1), space O(1).
    bool empty() const { return groups.empty(); }

    /// The bodies sharing `player`'s squad, or null when they squad alone.
    /// List the members of the group.
    /// Time O(1), space O(1) (expected).
    const std::vector<SquadBody>* membersOf(Entity player) const {
        const auto it = group.find(player);
        return it == group.end() ? nullptr : &groups[it->second];
    }
};

} // namespace flix
