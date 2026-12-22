#pragma once
// The guild record's shape, as pure functions over the JSON the database
// stores it in.
//
// Guilds live in the browser build's own `guilds` table -- an object keyed by
// the upper-cased five-character name, each value carrying {name,
// leaderUsername, memberUsernames, createdAt} -- and are held as JSON in that
// shape, which existing database files carry, rather than mirrored into a
// typed cache: a second copy is a second thing to keep true.
//
// Two optional fields ride beside those: `displayName`, the free-text name the
// panel heads the card with, and `description`. The five-character `name` is
// the guild's TAG -- its key, and what hangs under a nameplate in brackets. A
// record written before either field existed has neither, which reads as a
// display name equal to the tag and no description.
//
// Shared between the guild message handlers and the chat commands that reach
// the same records (`/guild-info`, `/guild-list`, `/admin guild_force_join`).

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>
#include <string>

#include "server/text.h"
#include "shared/core/json.h"

namespace flix {

inline constexpr std::size_t kMaxGuildSize = 200;
inline constexpr std::size_t kMaxGuildOfficers = 10;
/// A guild invitation lapses after a minute, as the reference's does.
inline constexpr std::int64_t kGuildInviteMillis = 60000;

/// A guild's name IS its key: trimmed and upper-cased, so "alpha" and " Alpha "
/// are the same guild and cannot both be created.
/// Normalize the guild name.
/// Time O(bytes), space O(bytes).
inline std::string normalizeGuildName(const std::string& raw) {
    std::string name = trimmed(raw);
    for (char& c : name)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return name;
}

/// A-Z or 0-9 for the tag under a nameplate. New guilds require five characters.
/// Validate the guild name.
/// Time O(bytes), space O(1).
inline bool validGuildName(const std::string& name, std::size_t minLength = 5) {
    if (name.size() < minLength || name.size() > 5) return false;
    for (const char c : name) {
        if (!(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9')) return false;
    }
    return true;
}

inline constexpr std::size_t kMaxGuildDisplayName = 20;
inline constexpr std::size_t kMaxGuildDescription = 120;

/// Printable ASCII and nothing else. The panel's prompts take only that, and
/// holding the server to it keeps a control character or a glyph the client's
/// one font cannot draw out of a card every member sees.
/// Check the printable ASCII.
/// Time O(bytes), space O(1).
inline bool printableAscii(const std::string& s) {
    for (const char c : s) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte > 0x7E) return false;
    }
    return true;
}

/// One to kMaxGuildDisplayName printable characters, already trimmed.
/// Validate the guild display name.
/// Time O(bytes), space O(1).
inline bool validGuildDisplayName(const std::string& name) {
    return !name.empty() && name.size() <= kMaxGuildDisplayName && printableAscii(name);
}

/// Up to kMaxGuildDescription printable characters. Empty is allowed: it is
/// how a leader clears one.
/// Validate the guild description.
/// Time O(bytes), space O(1).
inline bool validGuildDescription(const std::string& description) {
    return description.size() <= kMaxGuildDescription && printableAscii(description);
}

/// What the card is headed with: the display name, or the tag for a guild that
/// has none.
/// Get the guild display name.
/// Time O(bytes + log fields), space O(bytes).
inline std::string guildDisplayName(const Json& guild) {
    const std::string name = guild["displayName"].asString();
    return name.empty() ? guild["name"].asString() : name;
}

/// Position of `username` in a guild's member array, or -1.
/// Get the guild member index.
/// Time O(log fields + members * bytes), space O(bytes).
inline int guildMemberIndex(const Json& guild, const std::string& username) {
    const Json& members = guild["memberUsernames"];
    const std::string key = lowerCase(username);
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (lowerCase(members[i].asString()) == key) return static_cast<int>(i);
    }
    return -1;
}

/// Whether `username` leads `guild`. Case-blind, as every name match is.
/// Check whether the player is a guild leader.
/// Time O(bytes + log fields), space O(bytes).
inline bool isGuildLeader(const Json& guild, const std::string& username) {
    return lowerCase(guild["leaderUsername"].asString()) == lowerCase(username);
}

/// Position of `username` in the guild's officer array, or -1. A record
/// written before officers existed has no array, which reads as none.
/// Get the guild officer index.
/// Time O(log fields + items * bytes), space O(bytes).
inline int guildOfficerIndex(const Json& guild, const std::string& username) {
    const Json& officers = guild["officerUsernames"];
    const std::string key = lowerCase(username);
    for (std::size_t i = 0; i < officers.size(); ++i) {
        if (lowerCase(officers[i].asString()) == key) return static_cast<int>(i);
    }
    return -1;
}

// Check whether the player is a guild officer.
// Time O(log fields + items * bytes), space O(bytes).
inline bool isGuildOfficer(const Json& guild, const std::string& username) {
    return guildOfficerIndex(guild, username) >= 0;
}

/// Leader or officer: who may invite and edit the description.
/// Check whether the player can manage the guild.
/// Time O(log fields + items * bytes), space O(bytes).
inline bool canManageGuild(const Json& guild, const std::string& username) {
    return isGuildLeader(guild, username) || isGuildOfficer(guild, username);
}

} // namespace flix
