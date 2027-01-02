// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/net_client.h"

#include <algorithm>
#include <utility>

#include "shared/game/achievements.h"

namespace flix {

namespace {

// Full profiles and deltas use the same format for each section.
// Read the profile section.
// Time O(items * slots + bytes), space O(bytes + items * slots) (amortized).
void readProfileSection(ByteReader& reader, std::uint8_t section, Profile& profile) {
    switch (section) {
        case net::kProfileIdentity: {
            profile.username = reader.str();
            const std::uint8_t accountFlags = reader.u8();
            profile.guest = (accountFlags & net::kAccountGuest) != 0;
            profile.hasPassword = (accountFlags & net::kAccountNoPassword) == 0;
            profile.profileHidden = (accountFlags & net::kAccountProfileHidden) != 0;
            profile.profileShowsBuilds = (accountFlags & net::kAccountProfileShowsBuilds) != 0;
            break;
        }
        case net::kProfileBar: {
            const std::uint8_t slotCount = reader.u8();
            profile.loadout.clear();
            profile.loadout.reserve(slotCount);
            for (std::uint8_t i = 0; i < slotCount; ++i) {
                Profile::Slot slot;
                slot.petalIndex = reader.u16();
                slot.rarity = clampRarity(reader.u8());
                profile.loadout.push_back(slot);
            }
            break;
        }
        case net::kProfileSkills: {
            profile.skills = SkillSet{};
            const std::uint16_t skillCount = reader.u16();
            for (std::uint16_t i = 0; i < skillCount; ++i) {
                const std::uint8_t id = reader.u8();
                const std::uint8_t tier = reader.u8();
                if (id < kSkillCount && tier < kLadderRarityCount) {
                    profile.skills.set(static_cast<SkillId>(id), tier);
                }
            }
            break;
        }
        case net::kProfileWaits:
            profile.oracleCooldownMillis = reader.u32();
            profile.traderCooldownMillis = reader.u32();
            profile.absorbUsage.level = reader.u16();
            profile.absorbUsage.baseXp = reader.f64();
            profile.absorbResetAtMillis = renderClockMillis() + reader.u32();
            break;
        case net::kProfilePresets: {
            for (std::vector<Profile::Slot>& preset : profile.presets)
                preset.clear();
            const std::uint8_t presetCount = reader.u8();
            for (std::uint8_t i = 0; i < presetCount; ++i) {
                const std::uint8_t preset = reader.u8();
                const std::uint8_t presetSlots = reader.u8();
                std::vector<Profile::Slot> slots;
                slots.reserve(presetSlots);
                for (std::uint8_t s = 0; s < presetSlots; ++s) {
                    Profile::Slot slot;
                    slot.petalIndex = reader.u16();
                    slot.rarity = clampRarity(reader.u8());
                    slots.push_back(slot);
                }
                if (preset < kLoadoutPresetCount) profile.presets[preset] = std::move(slots);
            }
            break;
        }
        default:
            break;
    }
}

} // namespace

// Update the player's profile.
// Time O(n + T), space O(kills + S).
void NetClient::handleProfile(ByteReader& reader) {
    Profile next;
    next.revision = reader.u32();
    next.totalXp = reader.f64();
    next.level = reader.u16();
    next.stars = reader.f64();
    next.killCoins = reader.f64();
    for (std::uint8_t section = 1; section & net::kProfileAllSections; section <<= 1) {
        readProfileSection(reader, section, next);
    }

    const std::uint16_t stackCount = reader.u16();
    next.inventory.reserve(stackCount);
    for (std::uint16_t i = 0; i < stackCount; ++i) {
        Profile::Stack stack;
        stack.petalIndex = reader.u16();
        stack.rarity = clampRarity(reader.u8());
        stack.count = reader.u32();
        next.inventory.push_back(stack);
    }

    next.mobKills.assign(content().mobCount() * kRarityCount, 0);
    const std::uint16_t killEntries = reader.u16();
    for (std::uint16_t i = 0; i < killEntries; ++i) {
        const std::uint16_t mobIndex = reader.u16();
        const Rarity rarity = clampRarity(reader.u8());
        const std::uint32_t count = reader.u32();
        const std::size_t at = static_cast<std::size_t>(mobIndex) * kRarityCount + rarityIndex(rarity);
        if (at < next.mobKills.size()) next.mobKills[at] = count;
    }

    // Replace wholesale only once the whole message decoded. A partially
    // applied inventory is how duplication bugs start.
    if (!reader.ok()) return;
    profile_ = std::move(next);
    oracleReadyAtMillis_ = renderClockMillis() + static_cast<double>(profile_.oracleCooldownMillis);
    traderReadyAtMillis_ = renderClockMillis() + static_cast<double>(profile_.traderCooldownMillis);
}

// Handle the profile delta message.
// Time O(n^2 + T), space O(counts + bytes + S) (including readProfileSection() and apply()).
void NetClient::handleProfileDelta(ByteReader& reader) {
    const std::uint32_t revision = reader.u32();
    const double totalXp = reader.f64();
    const int level = reader.u16();
    const double stars = reader.f64();
    const double killCoins = reader.f64();
    // The sections it carries, read into a scratch profile and copied over
    // only once the whole message has decoded.
    const std::uint8_t sections = reader.u8();
    Profile head;
    for (std::uint8_t section = 1; section & net::kProfileAllSections; section <<= 1) {
        if (sections & section) readProfileSection(reader, section, head);
    }

    std::vector<Inventory::Update> groups(reader.u16());
    for (auto& group : groups) {
        group.petalIndex = reader.u16();
        group.rarity = clampRarity(reader.u8());
        group.counts.resize(reader.u8());
        for (std::uint32_t& count : group.counts)
            count = reader.u32();
    }
    struct Cell {
        std::uint16_t mobIndex;
        Rarity rarity;
        std::uint32_t count;
    };
    std::vector<Cell> cells(reader.u16());
    for (Cell& cell : cells) {
        cell.mobIndex = reader.u16();
        cell.rarity = clampRarity(reader.u8());
        cell.count = reader.u32();
    }
    // Whole or not at all, as a Profile is.
    if (!reader.ok()) return;

    profile_.revision = revision;
    profile_.totalXp = totalXp;
    profile_.level = level;
    profile_.stars = stars;
    profile_.killCoins = killCoins;
    if (sections & net::kProfileIdentity) {
        profile_.username = std::move(head.username);
        profile_.guest = head.guest;
        profile_.hasPassword = head.hasPassword;
        profile_.profileHidden = head.profileHidden;
        profile_.profileShowsBuilds = head.profileShowsBuilds;
    }
    if (sections & net::kProfileBar) profile_.loadout = std::move(head.loadout);
    if (sections & net::kProfileSkills) profile_.skills = head.skills;
    if (sections & net::kProfileWaits) {
        profile_.oracleCooldownMillis = head.oracleCooldownMillis;
        profile_.traderCooldownMillis = head.traderCooldownMillis;
        profile_.absorbUsage = head.absorbUsage;
        profile_.absorbResetAtMillis = head.absorbResetAtMillis;
        oracleReadyAtMillis_ = renderClockMillis() + static_cast<double>(profile_.oracleCooldownMillis);
        traderReadyAtMillis_ = renderClockMillis() + static_cast<double>(profile_.traderCooldownMillis);
    }
    if (sections & net::kProfilePresets) profile_.presets = std::move(head.presets);

    profile_.inventory.apply(groups);
    for (const Cell& cell : cells) {
        const std::size_t at =
            static_cast<std::size_t>(cell.mobIndex) * kRarityCount + rarityIndex(cell.rarity);
        if (at < profile_.mobKills.size()) profile_.mobKills[at] = cell.count;
    }
}

// Handle a request to change a password result.
// Time O(bytes), space O(bytes).
void NetClient::handleChangePasswordResult(ByteReader& reader) {
    PasswordOutcome outcome;
    outcome.ok = reader.boolean();
    const std::string token = reader.str();
    outcome.message = reader.str();
    if (!reader.ok()) return;

    // The change revoked every token the account had, this client's included.
    // Adopting the replacement is not optional: keep the old one and the next
    // resume is refused, on a session that is otherwise perfectly alive.
    if (outcome.ok && !token.empty()) {
        sessionToken_ = token;
        sessionTokenRenewed = true;
    }
    outcome.pending = true;
    passwordOutcome_ = std::move(outcome);
}

// Handle a request to set a username result.
// Time O(bytes), space O(bytes).
void NetClient::handleSetUsernameResult(ByteReader& reader) {
    UsernameOutcome outcome;
    outcome.ok = reader.boolean();
    const std::string username = reader.str();
    outcome.message = reader.str();
    if (!reader.ok()) return;

    // Renamed here as well as by the Profile behind it, so a reconnection's
    // resume -- which answers with the new name -- reads as the same account
    // rather than as a sign-in to another one (handleAuthResult).
    if (outcome.ok && !username.empty()) profile_.username = username;
    outcome.pending = true;
    usernameOutcome_ = std::move(outcome);
}

// Handle the request for the leaderboard.
// Time O(rows + items * bytes), space O(rows + bytes + items) (amortized).
void NetClient::handleLeaderboard(ByteReader& reader) {
    std::vector<LeaderboardRow> rows;
    const std::uint8_t count = reader.u8();
    const std::uint32_t total = reader.u32();
    const std::uint32_t dau = reader.u32();
    rows.reserve(count);
    for (std::uint8_t i = 0; i < count; ++i) {
        LeaderboardRow row;
        row.name = reader.str();
        row.level = reader.u16();
        row.totalXp = reader.f64();
        rows.push_back(std::move(row));
    }
    if (!reader.ok()) return;
    leaderboard_ = std::move(rows);
    totalAccounts_ = total;
    dailyActiveUsers_ = dau;
    leaderboardPending_ = false;
}

// Handle the player profile view message.
// Time O(n), space O(n) (amortized).
void NetClient::handlePlayerProfileView(ByteReader& reader) {
    // A number off the wire the panel will format and divide by: a non-finite
    // one is the server's bug, shown as zero rather than as "nan".
    // Check whether the value is finite.
    // Callback time O(1), space O(1).
    const auto finite = [](double value) { return std::isfinite(value) ? value : 0.0; };

    PlayerProfileView next;
    next.name = reader.str();
    const std::uint8_t viewFlags = reader.u8();
    next.online = (viewFlags & net::kProfileViewOnline) != 0;
    next.muted = (viewFlags & net::kProfileViewMuted) != 0;
    next.lastSeenAgoMillis = finite(reader.f64());
    next.joined = reader.str();
    next.totalXp = finite(reader.f64());
    next.level = reader.u16();
    next.stars = finite(reader.f64());
    next.mobsKilled = finite(reader.f64());
    next.streak = reader.u16();
    next.mazeLevel = reader.u16();
    next.guild = reader.str();

    const std::size_t petals = content().petalCount();
    const std::uint8_t slotCount = reader.u8();
    next.loadout.reserve(slotCount);
    for (std::uint8_t i = 0; i < slotCount; ++i) {
        Profile::Slot slot;
        slot.petalIndex = reader.u16();
        slot.rarity = clampRarity(reader.u8());
        // A petal this build has no entry for is an empty slot, not a crash.
        if (slot.petalIndex >= petals) slot.petalIndex = 0xFFFF;
        next.loadout.push_back(slot);
    }

    const std::uint16_t stackCount = reader.u16();
    next.inventory.reserve(stackCount);
    for (std::uint16_t i = 0; i < stackCount; ++i) {
        Profile::Stack stack;
        stack.petalIndex = reader.u16();
        stack.rarity = clampRarity(reader.u8());
        stack.count = reader.u32();
        if (stack.petalIndex < petals && stack.count > 0) next.inventory.push_back(stack);
    }

    const std::size_t mobs = content().mobCount();
    next.mobKills.assign(mobs * kRarityCount, 0);
    const std::uint16_t killCells = reader.u16();
    for (std::uint16_t i = 0; i < killCells; ++i) {
        const std::uint16_t mobIndex = reader.u16();
        const int tier = reader.u8();
        const std::uint32_t count = reader.u32();
        // A mob or tier this build has no entry for is skipped, not a crash.
        if (mobIndex >= mobs || tier >= kRarityCount) continue;
        next.mobKills[static_cast<std::size_t>(mobIndex) * kRarityCount +
                      static_cast<std::size_t>(tier)] = count;
    }

    // The saved loadouts the owner lets the card show (none unless they do).
    const std::uint8_t buildCount = reader.u8();
    next.builds.reserve(buildCount);
    for (std::uint8_t i = 0; i < buildCount; ++i) {
        const int preset = reader.u8();
        const std::uint8_t slotCount2 = reader.u8();
        std::vector<Profile::Slot> slots;
        slots.reserve(slotCount2);
        for (std::uint8_t s = 0; s < slotCount2; ++s) {
            Profile::Slot slot;
            slot.petalIndex = reader.u16();
            slot.rarity = clampRarity(reader.u8());
            if (slot.petalIndex >= petals) slot.petalIndex = 0xFFFF;
            slots.push_back(slot);
        }
        if (preset < kLoadoutPresetCount) next.builds.emplace_back(preset, std::move(slots));
    }
    // Compare builds by preset.
    // Callback time O(1), space O(1).
    std::sort(next.builds.begin(), next.builds.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    // Replace only once the whole message decoded.
    if (!reader.ok()) return;
    playerProfileView_ = std::move(next);
    playerProfileRequested_ = true;
}

} // namespace flix
