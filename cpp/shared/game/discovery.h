#pragma once
// The Infinite's DISCOVERED AREAS: every area (GeneratedSection, the named
// biome-in-a-zone the minimap caption shows) that a flower has stood in while
// its player had the fullscreen map's Explore setting on (SetExploring). The
// server keeps one set per endless realm, for everybody, and saves it with the
// database (the `discoveredAreas` table, one encodeDiscoveredAreas string per
// realm); the fullscreen map draws the discovered areas in colour over the
// ground and the rest greyed out.
//
// Nothing of an area's shape travels: the client bakes the outlines from the
// realm's seed, as it bakes the ground, and the server sends only keys.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// n bounds the size of each input or loop range, including nested ranges.
#include <cstdint>
#include <string>
#include <vector>

namespace flix {

/// The most zones (kSectionZoneTiles a side) the fullscreen map shows across
/// either axis at its farthest zoom: what bounds how much it bakes.
inline constexpr int kWorldMapMaxZonesAcross = 40;
/// The most zones a side the server answers one RequestDiscoveredAreas for. The
/// map never shows more than kWorldMapMaxZonesAcross zones across, and asks
/// for a margin round what it shows.
inline constexpr int kDiscoveryQueryMaxZones = 96;
static_assert(kDiscoveryQueryMaxZones >= kWorldMapMaxZonesAcross * 2 + 4);
/// The most keys one DiscoveredAreas carries (8 bytes each, inside a frame).
inline constexpr std::uint32_t kDiscoveryQueryMaxKeys = 60000;
/// How often the server looks at where every flower in an endless realm
/// stands.
inline constexpr double kDiscoveryCheckMillis = 500.0;
/// How often newly discovered areas are written into the database table
/// (and whenever the database is saved).
inline constexpr double kDiscoveryPersistMillis = 10000.0;

/// A set of section keys (GeneratedSection::key) as the `discoveredAreas`
/// table stores it: "d1." and then, in unpadded URL-safe base64, the zones
/// that hold any of them in order of (j, i), each as
///
///   varint zigzag(j - previous j), then
///   on the same row: varint (i - previous i - 1); on a new row (or the
///   first): varint zigzag(i); then
///   varint mask -- bit b for the section of biome b.
///
/// Explored ground is mostly whole runs of neighbouring zones, so a zone is
/// three or four bytes where its keys written out in hex were about twenty.
/// Duplicates are dropped and the order of `keys` does not matter; a key that
/// no section could have (its biome byte 0 or past 64) is left out.
/// Encode the discovered areas.
/// Time O(n^2), space O(keys + zones + bytes) (amortized).
std::string encodeDiscoveredAreas(std::vector<std::uint64_t> keys);
/// Reads encodeDiscoveredAreas's string back. False, with `out` holding what
/// was read before the fault, for anything else.
/// Decode the discovered areas.
/// Time O(bytes), space O(bytes) (amortized).
bool decodeDiscoveredAreas(const std::string& text, std::vector<std::uint64_t>& out);

} // namespace flix
