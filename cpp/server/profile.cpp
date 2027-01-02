// The Profile: what a client is told about its own account -- level, stars,
// the worn ring, the talent tree, the bag and the kill ledger -- sent whole or
// as a delta against what the client already holds (Session::ProfileShadow),
// and checked against the digest the client reports (ProfileCheck).

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>
#include <vector>

#include "server/game_server_internal.h"
#include "shared/core/civil_date.h"
#include "shared/game/config.h"
#include "shared/game/skills.h"

namespace flix {

namespace {

/// The closest together two ProfileChecks are each worth a walk of the bag.
/// The shipping client sends one every kProfileCheckMillis; one sooner is
/// dropped rather than paid for.
constexpr double kProfileCheckFloorMillis = net::kProfileCheckMillis * 0.5;

/// Every stack of the bag exactly as the Profile carries it, as
/// `visit(petalIndex, rarity, count)`. The inventory is a sparse dictionary of
/// rarity -> item name -> count. Anything whose name this build does not know
/// (an item from a newer server, or a non-petal) is skipped for the wire but
/// left untouched in the record, so it survives the next save. sendProfile
/// writes what this visits and profileDigest folds it, so the bag a client is
/// checked against is the bag it would be sent. `only` skips every tier that
/// is not it: the walk a ProfileDelta makes for one group, which has to see
/// exactly what the Profile's walk sees there.
/// Visit each profile stack.
/// Time O(stacks + T), space O(S) (including callbacks).
template <typename Visit>
void forEachProfileStack(const PlayerRecord& record, Realm realm, Visit&& visit,
                         std::optional<Rarity> only = std::nullopt) {
    forEachBagStack(
        record.inventory,
        // Process one inventory stack.
        // Callback time O(T + bytes), space O(S + bytes).
        [&](Rarity rarity, const std::string& key, int stack) {
            const auto count = static_cast<std::uint32_t>(stack);
            if (count == 0) return;
            const std::uint16_t index = petalIndexFromInventoryKey(key);
            if (!content().petalAllowedIn(index, realm)) return;
            visit(index, rarity, count);
        },
        only);
}

/// Every cell of the kill ledger exactly as the Profile carries it, as
/// `visit(mobIndex, rarity, count)`, in the order it is written: two entries
/// that land on one cell leave the client holding the later one. sendProfile
/// writes what this visits and a ProfileDelta's cells are read through it.
/// Visit each profile kill.
/// Time O(n^2 log n + T), space O(S).
template <typename Visit>
void forEachProfileKill(const PlayerRecord& record, Realm realm, Visit&& visit) {
    for (const std::string& mobId : record.mobKills.keys()) {
        const std::uint16_t index = content().mobIndex(mobId);
        if (!content().mobAllowedIn(index, realm)) continue;
        const Json& byTier = record.mobKills[mobId];
        if (!byTier.isObject()) continue;
        for (const std::string& tier : byTier.keys()) {
            const std::uint32_t count = static_cast<std::uint32_t>(std::max(0, byTier[tier].asInt()));
            if (count == 0) continue;
            visit(index, parseRarity(tier), count);
        }
    }
}

using ShadowCell = Session::ProfileShadow::Cell;

/// A bag or ledger cell's key in a ProfileShadow: sorting by it sorts by
/// petal or mob, then rarity.
/// Get the profile cell key.
/// Time O(1), space O(1).
std::uint32_t profileCellKey(std::uint16_t index, Rarity rarity) {
    return static_cast<std::uint32_t>(index) << 8 | static_cast<std::uint8_t>(rarity);
}

/// A cell's key back on the wire as profileCellKey took it: u16 index, u8 rarity.
/// Write the profile cell key.
/// Time O(1), space O(1).
void writeProfileCellKey(ByteWriter& w, std::uint32_t key) {
    w.u16(static_cast<std::uint16_t>(key >> 8));
    w.u8(static_cast<std::uint8_t>(key & 0xFF));
}

/// By key, keeping the walk's order inside one: a legacy record's two names
/// for one petal are two stacks, in the order the Profile wrote them.
/// Sort the profile cells.
/// Time O(cells log cells), space O(cells).
void sortProfileCells(std::vector<ShadowCell>& cells) {
    std::stable_sort(cells.begin(), cells.end(),
                     // Compare cells for sorting.
                     // Callback time O(1), space O(1).
                     [](const ShadowCell& a, const ShadowCell& b) { return a.key < b.key; });
}

/// The ledger as the client keeps it: one count a cell, the later of two
/// entries that land on one.
/// Keep last per cell.
/// Time O(cells log cells), space O(cells).
void keepLastPerCell(std::vector<ShadowCell>& cells) {
    sortProfileCells(cells);
    std::size_t kept = 0;
    for (std::size_t i = 0; i < cells.size(); ++i) {
        if (i + 1 < cells.size() && cells[i + 1].key == cells[i].key) continue;
        cells[kept++] = cells[i];
    }
    cells.resize(kept);
}

/// `visit(key, first, last)` for every key whose run of counts in `next`
/// differs from its run in `prev`, both sorted by sortProfileCells. The run
/// `[first, last)` is the key's in `next`, empty when it is gone.
/// Visit each changed run.
/// Time O(iterations * bytes + T), space O(S).
template <typename Visit>
void forEachChangedRun(const std::vector<ShadowCell>& prev, const std::vector<ShadowCell>& next,
                       Visit&& visit) {
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < prev.size() || j < next.size()) {
        const std::uint32_t key = i == prev.size()   ? next[j].key
                                  : j == next.size() ? prev[i].key
                                                     : std::min(prev[i].key, next[j].key);
        std::size_t iEnd = i;
        while (iEnd < prev.size() && prev[iEnd].key == key)
            ++iEnd;
        std::size_t jEnd = j;
        while (jEnd < next.size() && next[jEnd].key == key)
            ++jEnd;
        const bool same =
            iEnd - i == jEnd - j &&
            std::equal(prev.begin() + static_cast<std::ptrdiff_t>(i),
                       prev.begin() + static_cast<std::ptrdiff_t>(iEnd),
                       next.begin() + static_cast<std::ptrdiff_t>(j),
                       // Compare the stack counts.
                       // Callback time O(1), space O(1).
                       [](const ShadowCell& a, const ShadowCell& b) { return a.count == b.count; });
        if (!same) visit(key, next.data() + j, next.data() + jEnd);
        i = iEnd;
        j = jEnd;
    }
}

// Merge in key order. A missing run removes all old stacks for that key.
// Most updates change just one count and can leave the vector in place.
// Apply the changes.
// Time O(n^2), space O(n^2) (amortized).
void applyChanges(std::vector<ShadowCell>& cells, const Session::ProfileChanges& changes) {
    if (changes.order.empty()) return;
    if (changes.order.size() == 1) {
        const auto& [key, counts] = *changes.runs.begin();
        auto first =
            std::lower_bound(cells.begin(), cells.end(), key,
                             // Compare the profile cell with the requested key.
                             // Callback time O(1), space O(1).
                             [](const ShadowCell& cell, std::uint32_t k) { return cell.key < k; });
        auto last = first;
        while (last != cells.end() && last->key == key)
            ++last;
        if (counts.size() == static_cast<std::size_t>(last - first)) {
            for (const auto count : counts)
                (first++)->count = count;
            return;
        }
    }

    std::vector<ShadowCell> merged;
    merged.reserve(cells.size() + changes.order.size());
    auto old = cells.begin();
    for (const auto& [key, counts] : changes.runs) {
        while (old != cells.end() && old->key < key)
            merged.push_back(*old++);
        while (old != cells.end() && old->key == key)
            ++old;
        for (auto count : counts)
            merged.push_back({key, count});
    }
    merged.insert(merged.end(), old, cells.end());
    cells.swap(merged);
}

// Write the changed stacks.
// Time O(n^2 + T), space O(S).
void writeChangedStacks(ByteWriter& w, const PlayerRecord& record, Realm realm,
                        Session::ProfileChanges& changes) {
    w.u16(static_cast<std::uint16_t>(changes.order.size()));
    if (changes.order.empty()) return;

    // A single pickup only needs its own tier. When a batch spans several
    // tiers, read the bag once and keep the groups the client needs.
    const auto firstTier = static_cast<Rarity>(changes.order.front() & 0xff);
    // Check whether the entry matches.
    // Callback time O(1), space O(1).
    const bool oneTier = std::all_of(changes.order.begin(), changes.order.end(), [firstTier](auto key) {
        return static_cast<Rarity>(key & 0xff) == firstTier;
    });
    forEachProfileStack(
        record, realm,
        // Process one inventory stack.
        // Callback time O(log items), space O(1) (amortized).
        [&](std::uint16_t index, Rarity rarity, std::uint32_t count) {
            auto run = changes.runs.find(profileCellKey(index, rarity));
            if (run != changes.runs.end() && run->second.size() < 0xff) run->second.push_back(count);
        },
        oneTier ? std::optional<Rarity>{firstTier} : std::nullopt);

    for (const auto key : changes.order) {
        const auto& counts = changes.runs.at(key);
        writeProfileCellKey(w, key);
        w.u8(static_cast<std::uint8_t>(counts.size()));
        for (auto count : counts)
            w.u32(count);
    }
}

// Write the changed kills.
// Time O(changes * log items + T), space O(S).
void writeChangedKills(ByteWriter& w, const PlayerRecord& record, Realm realm,
                       Session::ProfileChanges& changes) {
    w.u16(static_cast<std::uint16_t>(changes.order.size()));
    if (changes.order.empty()) return;

    // Legacy names can resolve to the same cell. The last count wins, just
    // as it does when the client reads a full profile.
    // Process one kill record.
    // Callback time O(items), space O(items).
    forEachProfileKill(record, realm, [&](std::uint16_t index, Rarity rarity, std::uint32_t count) {
        auto run = changes.runs.find(profileCellKey(index, rarity));
        if (run != changes.runs.end()) run->second.assign(1, count);
    });
    for (const auto key : changes.order) {
        const auto& counts = changes.runs.at(key);
        writeProfileCellKey(w, key);
        w.u32(counts.empty() ? 0 : counts.front());
    }
}

/// u16 count, { u16 index, u8 rarity, u32 count }*: the Profile's bag and its
/// ledger.
/// Write the profile cells.
/// Time O(cells), space O(1).
void writeProfileCells(ByteWriter& w, const std::vector<ShadowCell>& cells) {
    w.u16(static_cast<std::uint16_t>(cells.size()));
    for (const ShadowCell& cell : cells) {
        writeProfileCellKey(w, cell.key);
        w.u32(cell.count);
    }
}

// Append the bytes.
// Time O(bytes), space O(bytes).
void appendBytes(ByteWriter& w, const ByteWriter& part) {
    w.raw(part.data(), part.size());
}

/// The numbers every Profile and ProfileDelta opens with: XP and level on the
/// track the flower is playing (the maze's, in the maze), stars and kill
/// coins.
struct Standing {
    double xp = 0;
    std::uint16_t level = 1;
    double stars = 0;
    double killCoins = 0;
};

// Get the standing.
// Time O(items), space O(1).
Standing standingOf(const Session& session, const PlayerRecord& record) {
    Standing standing;
    standing.xp = session.playingIn(Realm::Maze) ? record.mazeTotalXp : record.totalXp;
    standing.level = static_cast<std::uint16_t>(levelFromTotalXp(standing.xp).level);
    standing.stars = std::max(0.0, record.stars);
    standing.killCoins = std::max(0.0, record.killCoins);
    return standing;
}

/// A Profile's or a ProfileDelta's head: the message, the session's next
/// revision, and the standing.
/// Open the profile message.
/// Time O(1), space O(1).
void openProfileMessage(ByteWriter& w, net::ServerMessage kind, Session& session,
                        const Standing& standing) {
    w.u8(static_cast<std::uint8_t>(kind));
    w.u32(++session.profileRevision);
    w.f64(standing.xp);
    w.u16(standing.level);
    w.f64(standing.stars);
    w.f64(standing.killCoins);
}

} // namespace

// Note the profile changes.
// Time O(log items), space O(1) (amortized).
void Session::ProfileChanges::note(std::uint16_t index, Rarity rarity) {
    const auto key = profileCellKey(index, rarity);
    if (runs.try_emplace(key).second) order.push_back(key);
}

struct GameServer::ProfileParts {
    Standing standing;
    /// Each ProfileSection as the bytes it goes on the wire as.
    ByteWriter identity, bar, skills, waits, presets;
    /// The bag and the ledger in the order the walks give them.
    std::vector<ShadowCell> stacks, kills;

    /// Hands the small sections to `shadow` once they are sent: they are what
    /// the client holds now. The waits are not kept -- they go every time.
    /// Remember the sections.
    /// Time O(1), space O(1).
    void rememberSections(Session::ProfileShadow& shadow) {
        shadow.identity = std::move(identity.buffer());
        shadow.bar = std::move(bar.buffer());
        shadow.skills = std::move(skills.buffer());
        shadow.presets = std::move(presets.buffer());
    }
};

// Gather the profile.
// Time O(slots * parts + bytes + T), space O(bytes + slots + S) (amortized).
void GameServer::gatherProfile(Session& session, ProfileParts& parts) {
    // The bag and ring the body is playing with (the arena run's, in the
    // ring), and the progression track it is on (the maze's, in the maze) --
    // so the panels show what the flower actually has and the talent menu
    // spends the points the body actually earned.
    const PlayerRecord& record = viewRecord(session);
    parts.standing = standingOf(session, record);
    const SkillSet& skills = session.playingIn(Realm::Maze) ? record.mazeSkills : record.skills;

    std::uint8_t accountFlags = 0;
    if (const Account* account = std::as_const(database_).findUserById(session.userId)) {
        if (account->guest) accountFlags |= net::kAccountGuest;
        if (!account->passwordChosen) accountFlags |= net::kAccountNoPassword;
        if (account->profileHidden) accountFlags |= net::kAccountProfileHidden;
        if (account->profileShowsBuilds) accountFlags |= net::kAccountProfileShowsBuilds;
    }
    parts.identity.str(session.username);
    parts.identity.u8(accountFlags);

    // The ring the flower is actually wearing, which in the maze is the
    // account's shifted down a tier: a bar advertising the rarity the account
    // owns while the body swings one below it is a bar that lies.
    const Realm realm = session.accountRealm();
    parts.bar.u8(static_cast<std::uint8_t>(kLoadoutSlots));
    for (std::size_t i = 0; i < kLoadoutSlots; ++i) {
        const WornSlot worn = wornSlot(record, i, realm);
        parts.bar.u16(worn.petalIndex);
        parts.bar.u8(static_cast<std::uint8_t>(worn.rarity));
    }

    // The talent tree. Only branches that have been bought are sent; the
    // balance is derived on both sides from the level, so it is not on the
    // wire at all and cannot arrive disagreeing with the tiers beside it.
    const std::size_t skillCountAt = parts.skills.reserveU16();
    std::uint16_t skillCount = 0;
    for (int i = 0; i < kSkillCount; ++i) {
        const int tier = skills.tier[static_cast<std::size_t>(i)];
        if (tier < 0) continue;
        parts.skills.u8(static_cast<std::uint8_t>(i));
        parts.skills.u8(static_cast<std::uint8_t>(tier));
        ++skillCount;
    }
    parts.skills.patchU16(skillCountAt, skillCount);

    // How long until the account may use an oracle again, as a DURATION: the
    // client's clock is not the server's, so a deadline would arrive already
    // wrong by whatever the two disagree by.
    const double wait = oracleWaitMillis(session.userId);
    parts.waits.u32(static_cast<std::uint32_t>(clamp<double>(std::ceil(wait), 0.0, 4294967295.0)));
    // And until it may trade again, the same way. A day is 86.4 million
    // milliseconds, well inside the u32.
    const double tradeWait = traderWaitMillis(session.userId);
    parts.waits.u32(static_cast<std::uint32_t>(clamp<double>(std::ceil(tradeWait), 0.0, 4294967295.0)));

    // The arena has a temporary bag, but XP and the daily allowance belong
    // to the account. Custom runs keep their own progress.
    const PlayerRecord* account = database_.findProgress(session.userId);
    const auto now = database_.nowMillis();
    const auto day = utcDayNumber(now);
    const PlayerRecord& owner = session.customRun || !account ? record : *account;
    const AbsorbUsage usage = owner.absorbedOn(day);
    parts.waits.u16(static_cast<std::uint16_t>(usage.level));
    parts.waits.f64(usage.baseXp);
    parts.waits.u32(static_cast<std::uint32_t>((day + 1) * kUtcDayMillis - now));

    // The saved loadouts, for the row the bar shows while K or L is held --
    // only the ones that exist. The ACCOUNT's, even from inside an arena run:
    // presets are never the run's.
    std::vector<std::pair<int, const std::vector<std::optional<StoredItem>>*>> presets;
    if (account != nullptr) {
        for (const auto& [name, slots] : account->loadoutPresets) {
            const int preset = loadoutPresetIndex(name);
            if (preset >= 0) presets.emplace_back(preset, &slots);
        }
    }
    parts.presets.u8(static_cast<std::uint8_t>(presets.size()));
    for (const auto& [preset, slots] : presets) {
        parts.presets.u8(static_cast<std::uint8_t>(preset));
        const std::size_t count = std::min<std::size_t>(slots->size(), kLoadoutSlots);
        parts.presets.u8(static_cast<std::uint8_t>(count));
        for (std::size_t i = 0; i < count; ++i) {
            const std::optional<StoredItem>& item = (*slots)[i];
            const std::uint16_t index = item ? content().petalIndex(item->petalType) : kNoPetal;
            parts.presets.u16(index < content().filePetalCount() ? index : kNoPetal);
            parts.presets.u8(static_cast<std::uint8_t>(item ? item->rarity : Rarity::Common));
        }
    }

    // Process one inventory stack.
    // Callback time O(1), space O(1) (amortized).
    forEachProfileStack(record, realm, [&](std::uint16_t index, Rarity rarity, std::uint32_t count) {
        parts.stacks.push_back({profileCellKey(index, rarity), count});
    });
    // The mob-kill ledger, for the gallery. Mob ids this build does not know
    // are skipped for the wire and left in the record, exactly as the
    // inventory is: a gallery cell is worth less than an account's history.
    // Process one kill record.
    // Callback time O(1), space O(1) (amortized).
    forEachProfileKill(record, realm, [&](std::uint16_t index, Rarity rarity, std::uint32_t count) {
        parts.kills.push_back({profileCellKey(index, rarity), count});
    });
}

// Send the profile.
// Time O(items + T), space O(items + S).
void GameServer::sendProfile(Session& session, net::Connection& connection) {
    // Told by whichever server has its row: here, for a client whose flower
    // is elsewhere, the row is a copy behind the one it is playing on.
    if (!profileIsOurs(session)) return;
    // A Profile is the whole account -- 8 KB at the 90th percentile of the
    // live database, 14 KB at the top, nearly all of it the bag and the kill
    // ledger -- and every equip, swap, craft, absorb, trade and talent used to
    // send one. Dragging petals around the bar was most of a busy player's
    // traffic. What changed since the client was last told is a few cells.
    Session::ProfileShadow& shadow = session.profileShadow;
    if (!shadow.known) {
        sendFullProfile(session, connection);
        return;
    }
    ProfileParts parts;
    gatherProfile(session, parts);
    std::vector<ShadowCell> stacks = parts.stacks;
    std::vector<ShadowCell> kills = parts.kills;
    sortProfileCells(stacks);
    keepLastPerCell(kills);

    ByteWriter changes;
    const std::size_t groupCountAt = changes.reserveU16();
    std::size_t groups = 0;
    forEachChangedRun(shadow.stacks, stacks,
                      // Process the changed range.
                      // Callback time O(items), space O(1).
                      [&](std::uint32_t key, const ShadowCell* first, const ShadowCell* last) {
                          writeProfileCellKey(changes, key);
                          // Two names for one petal in one tier is a legacy record's oddity,
                          // and 255 of them is not a record at all.
                          const auto n = std::min<std::ptrdiff_t>(last - first, 0xFF);
                          changes.u8(static_cast<std::uint8_t>(n));
                          for (std::ptrdiff_t i = 0; i < n; ++i)
                              changes.u32(first[i].count);
                          ++groups;
                      });
    const std::size_t killCountAt = changes.reserveU16();
    std::size_t cells = 0;
    forEachChangedRun(shadow.kills, kills,
                      // Process the changed range.
                      // Callback time O(1), space O(1).
                      [&](std::uint32_t key, const ShadowCell* first, const ShadowCell* last) {
                          writeProfileCellKey(changes, key);
                          // Gone from the ledger is a cell the Profile would leave at zero.
                          changes.u32(first != last ? first->count : 0);
                          ++cells;
                      });
    // A new arena run's kit, or an admin's edit to half the bag, can change
    // more than the whole Profile would cost to send.
    const std::size_t wholeBytes = 4 + 7 * (parts.stacks.size() + parts.kills.size());
    if (changes.size() >= wholeBytes || groups > 0xFFFF || cells > 0xFFFF) {
        writeFullProfile(session, connection, parts);
        return;
    }
    changes.patchU16(groupCountAt, static_cast<std::uint16_t>(groups));
    changes.patchU16(killCountAt, static_cast<std::uint16_t>(cells));

    // The waits are durations, different every time, and nine bytes; every
    // other section goes only when it is not what the client already holds.
    // Compare the updated profile with the previous one.
    // Callback time O(1), space O(1).
    const auto differs = [](const ByteWriter& now, const std::vector<std::byte>& told) {
        return now.buffer() != told;
    };
    std::uint8_t sections = net::kProfileWaits;
    if (differs(parts.identity, shadow.identity)) sections |= net::kProfileIdentity;
    if (differs(parts.bar, shadow.bar)) sections |= net::kProfileBar;
    if (differs(parts.skills, shadow.skills)) sections |= net::kProfileSkills;
    if (differs(parts.presets, shadow.presets)) sections |= net::kProfilePresets;

    ByteWriter w(32 + changes.size());
    openProfileMessage(w, net::ServerMessage::ProfileDelta, session, parts.standing);
    w.u8(sections);
    if (sections & net::kProfileIdentity) appendBytes(w, parts.identity);
    if (sections & net::kProfileBar) appendBytes(w, parts.bar);
    if (sections & net::kProfileSkills) appendBytes(w, parts.skills);
    appendBytes(w, parts.waits);
    if (sections & net::kProfilePresets) appendBytes(w, parts.presets);
    appendBytes(w, changes);
    connection.send(w);

    shadow.stacks = std::move(stacks);
    shadow.kills = std::move(kills);
    parts.rememberSections(shadow);
    clearProfileDue(session);
}

// Send the profile.
// Time O(T), space O(S) (including find() and sendProfile()).
void GameServer::sendProfile(Session& session) {
    if (net::Connection* connection = listener_.find(session.connection)) {
        sendProfile(session, *connection);
    }
}

// Send the full profile.
// Time O(T), space O(S) (including gatherProfile() and writeFullProfile()).
void GameServer::sendFullProfile(Session& session, net::Connection& connection) {
    // Told by whichever server has its row: here, for a client whose flower
    // is elsewhere, the row is a copy behind the one it is playing on.
    if (!profileIsOurs(session)) return;
    ProfileParts parts;
    gatherProfile(session, parts);
    writeFullProfile(session, connection, parts);
}

// Write the full profile.
// Time O(T), space O(S) (including appendBytes() and writeProfileCells()).
void GameServer::writeFullProfile(Session& session, net::Connection& connection, ProfileParts& parts) {
    ByteWriter w(64 + parts.identity.size() + parts.presets.size() +
                 7 * (parts.stacks.size() + parts.kills.size()));
    openProfileMessage(w, net::ServerMessage::Profile, session, parts.standing);
    appendBytes(w, parts.identity);
    appendBytes(w, parts.bar);
    appendBytes(w, parts.skills);
    appendBytes(w, parts.waits);
    appendBytes(w, parts.presets);
    writeProfileCells(w, parts.stacks);
    writeProfileCells(w, parts.kills);
    connection.send(w);

    // A Profile replaces whatever the client held, so this is now all of it.
    Session::ProfileShadow& shadow = session.profileShadow;
    shadow.known = true;
    shadow.stacks = std::move(parts.stacks);
    sortProfileCells(shadow.stacks);
    shadow.kills = std::move(parts.kills);
    keepLastPerCell(shadow.kills);
    parts.rememberSections(shadow);
    clearProfileDue(session);
}

// Clear the profile due.
// Time O(items), space O(1).
void GameServer::clearProfileDue(Session& session) {
    // Whatever was owed is in what was just sent.
    session.stacksDue.clear();
    session.killsDue.clear();
    session.profileDue = false;
}

// Send the profile delta.
// Time O(T), space O(S) (including viewRecord() and standingOf()).
void GameServer::sendProfileDelta(Session& session, net::Connection& connection) {
    // Read exactly as sendProfile reads them -- the same record, the same
    // track, the same walkers -- so a client that applies this holds what the
    // whole Profile would have given it, and the digests still agree.
    const PlayerRecord& record = viewRecord(session);
    const Realm realm = session.accountRealm();

    ByteWriter w;
    openProfileMessage(w, net::ServerMessage::ProfileDelta, session, standingOf(session, record));
    // None of the small sections: a kill or a pickup moves none of them.
    w.u8(0);

    writeChangedStacks(w, record, realm, session.stacksDue);
    writeChangedKills(w, record, realm, session.killsDue);

    auto& shadow = session.profileShadow;
    if (shadow.known) {
        applyChanges(shadow.stacks, session.stacksDue);
        applyChanges(shadow.kills, session.killsDue);
    }

    connection.send(w);
    clearProfileDue(session);
}

// Send the due profiles.
// Time O(sessions + T), space O(S).
void GameServer::sendDueProfiles() {
    // A Profile is the whole account -- every stack and the whole kill ledger,
    // 8 KB at the 90th percentile of the live database and 14 KB at the top --
    // and banking used to send one per kill and per pickup. An AoE tick that
    // kills ten mobs put 140 KB in front of that player's next snapshot, and
    // `banking` stood out in prod's slow-tick log. Now a snapshot tick sends
    // what changed since the last one: the touched stacks and ledger cells,
    // tens of bytes, in the same flush as the snapshot that shows the kill.
    // A client that drifts anyway is caught by ProfileCheck and sent the whole
    // Profile, which is the only repair a delta needs.
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (!session.profileDue) continue;
        if (!profileIsOurs(session)) {
            clearProfileDue(session);
            continue;
        }
        if (net::Connection* connection = listener_.find(entry.first)) {
            sendProfileDelta(session, *connection);
        } else {
            clearProfileDue(session);
        }
    }
}

// Resynchronize the profile.
// Time O(T), space O(S) (including sendFullProfile()).
void GameServer::resyncProfile(Session& session, net::Connection& connection) {
    // Whole: the client is showing something it was never sent, so what it
    // holds is not the shadow and a diff against that would repair nothing.
    sendFullProfile(session, connection);
}

// Get the profile digest.
// Time O(T), space O(S) (including viewRecord() and forEachProfileStack()).
std::uint32_t GameServer::profileDigest(Session& session) {
    const PlayerRecord& record = viewRecord(session);
    const Realm realm = session.accountRealm();
    net::ProfileDigest digest;
    // Process one inventory stack.
    // Callback time O(1), space O(1).
    forEachProfileStack(record, realm, [&](std::uint16_t index, Rarity rarity, std::uint32_t count) {
        digest.stack(index, static_cast<std::uint8_t>(rarity), count);
    });
    // The bar as sendProfile writes it: the maze's ring is the account's one
    // tier down.
    for (std::size_t i = 0; i < kLoadoutSlots; ++i) {
        const WornSlot worn = wornSlot(record, i, realm);
        digest.slot(i, worn.petalIndex, static_cast<std::uint8_t>(worn.rarity));
    }
    return digest.value();
}

// Check whether the client needs a profile update.
// Time O(T), space O(S) (including profileDigest() and sendFullProfile()).
void GameServer::handleProfileCheck(Session& session, net::Connection& connection, ByteReader& reader) {
    const std::uint32_t revision = reader.u32();
    const std::uint32_t claimed = reader.u32();
    if (!reader.ok() || !session.authenticated()) return;
    if (clockMillis_ < session.nextProfileCheckMillis) return;
    session.nextProfileCheckMillis = clockMillis_ + kProfileCheckFloorMillis;

    // Folded before the last Profile or delta landed: it describes a bag the
    // server has since changed and told the client about, so a mismatch
    // proves nothing. Nor does one while a change is banked and owed to the
    // next snapshot. Either way the next check, two seconds on, is judged.
    if (revision != session.profileRevision || session.profileDue) return;
    if (claimed == profileDigest(session)) return;
    sendFullProfile(session, connection);
}

} // namespace flix
