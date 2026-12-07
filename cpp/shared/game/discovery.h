#pragma once
// The Infinite's DISCOVERED AREAS: every area (GeneratedSection, the named
// biome-in-a-zone the minimap caption shows) that any flower has ever stood
// in. The server keeps one set per endless realm, for everybody, and saves it
// with the database (the `discoveredAreas` table); the fullscreen map draws
// the discovered areas in colour and the rest greyed out.
//
// Nothing of an area's shape travels: the client bakes the outlines from the
// realm's seed, as it bakes the ground, and the server sends only keys.

#include <cstdint>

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

} // namespace flix
