// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/squads.h"

#include <algorithm>

namespace flix {

namespace {

/// `'squad_' + Math.random().toString(36).substr(2, 9)`, which is what the
/// reference mints. The alphabet and the length matter because the id is typed
/// back in as `/squad-join <id>`.
/// Time O(bytes), space O(bytes) (amortized).
std::string mintSquadId(Rng& rng) {
    static const char kAlphabet[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    std::string id = "squad_";
    id.reserve(15);
    for (int i = 0; i < 9; ++i)
        id.push_back(kAlphabet[rng.below(36)]);
    return id;
}

} // namespace

// Time O(members), space O(1).
bool Squad::contains(SquadMemberId who) const {
    return std::find(members.begin(), members.end(), who) != members.end();
}

// Time O(bytes), space O(1) (expected).
Squad* SquadRoster::find(const std::string& id) {
    const auto it = squads_.find(id);
    return it == squads_.end() ? nullptr : &it->second;
}

// Time O(squads * members), space O(1).
Squad* SquadRoster::forMember(SquadMemberId who) {
    if (!who.valid()) return nullptr;
    for (auto& entry : squads_) {
        if (entry.second.contains(who)) return &entry.second;
    }
    return nullptr;
}

// Time O(squads * bytes + squads * members), space O(bytes) (expected, amortized).
Squad* SquadRoster::create(SquadMemberId leader, bool isPublic, Rng& rng) {
    if (!leader.valid()) return nullptr;
    if (forMember(leader) != nullptr) return nullptr;

    Squad squad;
    // Minted until it is unused. One collision in 36^9 is not a thing that
    // happens, but a squad silently replacing another one if it did is.
    do {
        squad.id = mintSquadId(rng);
    } while (squads_.count(squad.id) != 0);
    squad.leader = leader;
    squad.members.push_back(leader);
    // A bot-led squad is always public, so humans can find and join it.
    squad.isPublic = leader.bot() ? true : isPublic;

    const std::string id = squad.id;
    squads_[id] = std::move(squad);
    return &squads_[id];
}

// Time O(n^3), space O(bytes) (expected).
Squad* SquadRoster::adopt(Squad squad) {
    if (squad.id.empty() || squad.members.empty() || squads_.count(squad.id) != 0) return nullptr;
    for (const SquadMemberId& member : squad.members) {
        if (forMember(member) != nullptr) return nullptr;
    }
    const std::string id = squad.id;
    return &(squads_[id] = std::move(squad));
}

// Time O(invites * bytes), space O(1) (expected).
void SquadRoster::disband(const std::string& id) {
    squads_.erase(id);
    for (auto it = invites_.begin(); it != invites_.end();) {
        it = it->second.squadId == id ? invites_.erase(it) : std::next(it);
    }
}

// Time O(bytes + squads * members), space O(1) (expected, amortized).
std::string SquadRoster::joinPublic(const std::string& squadId, SquadMemberId who) {
    Squad* squad = find(squadId);
    if (squad == nullptr) return "Squad not found.";
    if (!squad->isPublic) return "That squad is private.";
    if (squad->full()) return "Squad is full.";
    if (forMember(who) != nullptr) return "You are already in a squad.";
    squad->members.push_back(who);
    invites_.erase(who.connection);
    return {};
}

// Time O(bytes + squads * members), space O(1) (amortized).
std::string SquadRoster::addBot(const std::string& squadId, SquadMemberId bot) {
    Squad* squad = find(squadId);
    if (squad == nullptr) return "Squad not found.";
    if (squad->full()) return "Squad is full.";
    if (forMember(bot) != nullptr) return "Player already has a squad.";
    squad->members.push_back(bot);
    return {};
}

// Time O(squads * members), space O(1).
std::string SquadRoster::setVisibility(SquadMemberId leader, bool isPublic, Squad** out) {
    Squad* squad = forMember(leader);
    if (squad == nullptr) return "You are not in a squad.";
    if (!(squad->leader == leader)) return "Only the squad leader can change visibility.";
    squad->isPublic = isPublic;
    if (out != nullptr) *out = squad;
    return {};
}

// Time O(squads + items log items * bytes), space O(squads + log items) (amortized).
std::vector<const Squad*> SquadRoster::publicSquads() const {
    std::vector<const Squad*> out;
    for (const auto& entry : squads_) {
        if (entry.second.isPublic && !entry.second.full()) out.push_back(&entry.second);
    }
    // The map's own order is an implementation detail and the listing is read
    // by a person, so it is sorted into something stable.
    // Callback time O(bytes), space O(1).
    std::sort(out.begin(), out.end(), [](const Squad* a, const Squad* b) { return a->id < b->id; });
    return out;
}

// Time O(bytes + squads * members), space O(bytes) (expected).
std::string SquadRoster::invite(SquadMemberId from, SquadMemberId to, std::int64_t nowMillis) {
    Squad* squad = forMember(from);
    if (squad == nullptr) return "You are not in a squad.";
    if (!(squad->leader == from)) return "Only the squad leader can invite players.";
    if (squad->full()) return "Squad is full (max 4 players).";
    if (forMember(to) != nullptr) return "That player is already in a squad.";

    const auto pending = invites_.find(to.connection);
    if (pending != invites_.end() && pending->second.expiresAtMillis > nowMillis) {
        return "That player already has a pending invite.";
    }

    invites_[to.connection] = Invite{squad->id, nowMillis + kSquadInviteMillis};
    return {};
}

// Time O(bytes), space O(1) (expected).
const Squad* SquadRoster::pendingInviteSquad(SquadMemberId target, std::int64_t nowMillis) const {
    const auto it = invites_.find(target.connection);
    if (it == invites_.end() || nowMillis > it->second.expiresAtMillis) return nullptr;
    const auto squad = squads_.find(it->second.squadId);
    return squad == squads_.end() ? nullptr : &squad->second;
}

// Time O(bytes + squads * members), space O(bytes) (expected, amortized).
std::string SquadRoster::accept(SquadMemberId target, std::int64_t nowMillis, std::string& squadIdOut) {
    const auto it = invites_.find(target.connection);
    if (it == invites_.end()) return "No pending invite.";
    if (nowMillis > it->second.expiresAtMillis) {
        invites_.erase(it);
        return "Invite has expired.";
    }

    const std::string squadId = it->second.squadId;
    invites_.erase(it);

    Squad* squad = find(squadId);
    if (squad == nullptr) return "Squad no longer exists.";
    if (squad->full()) return "Squad is full.";
    if (forMember(target) != nullptr) return "You are already in a squad.";

    squad->members.push_back(target);
    squadIdOut = squadId;
    return {};
}

// Time O(1), space O(1) (expected).
bool SquadRoster::decline(SquadMemberId target) {
    return invites_.erase(target.connection) != 0;
}

// Time O(bytes + squads * members), space O(bytes) (expected).
SquadRoster::Departure SquadRoster::leave(SquadMemberId who) {
    Departure out;
    Squad* squad = forMember(who);
    // An invitation belongs to whoever was invited, not to the squad, so it is
    // dropped here as well: a player who left has not accepted anything.
    invites_.erase(who.connection);
    if (squad == nullptr) return out;

    out.wasMember = true;
    out.squadId = squad->id;
    squad->members.erase(std::remove(squad->members.begin(), squad->members.end(), who),
                         squad->members.end());

    if (squad->members.empty()) {
        out.disbanded = true;
        squads_.erase(out.squadId);
        return out;
    }

    if (squad->leader == who) {
        squad->leader = squad->members.front();
        // A bot that inherits a squad keeps it public, or the humans left in it
        // would be the last ones who could ever join.
        if (squad->leader.bot()) squad->isPublic = true;
        out.promoted = squad->leader;
    }
    return out;
}

// Time O(invites), space O(1) (expected).
void SquadRoster::expire(std::int64_t nowMillis) {
    for (auto it = invites_.begin(); it != invites_.end();) {
        if (it->second.expiresAtMillis <= nowMillis)
            it = invites_.erase(it);
        else
            ++it;
    }
}

} // namespace flix
