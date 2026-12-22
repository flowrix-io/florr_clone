#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>
#include <string>
#include <vector>

#include "shared/core/entity.h"
#include "shared/game/rarity.h"
#include "shared/game/realm.h"

namespace flix {
class Terrain;
class World;

namespace command {
// Time O(bytes), space O(1).
bool parseInteger(const std::string& text, int& out);
// Time O(bytes), space O(1).
bool parseNumber(const std::string& text, double& out);
// Time O(bytes), space O(bytes).
std::string wholeNumber(double value);
// Time O(1), space O(1).
bool saneCoordinateIn(const Terrain& terrain, Realm realm, double x, double y);
// Time O(bytes), space O(bytes).
std::string realmExtentText(const Terrain& terrain, Realm realm);
// Time O(1), space O(1).
Realm realmOf(const World& world, Entity entity);
// Time O(bytes), space O(bytes).
bool parseRarityStrict(const std::string& text, Rarity& out);
// Time O(1), space O(1).
const char* adminRarityName(Rarity rarity);
// Time O(bytes), space O(bytes).
std::string rarityList();
// Time O(words * bytes), space O(bytes).
std::string joined(const std::vector<std::string>& words, std::size_t from);
// Time O(bytes), space O(bytes).
std::string argumentOf(const std::string& line);
// Time O(iterations * bytes), space O(bytes).
bool parseDurationMillis(const std::string& text, double& out);
// Time O(bytes), space O(bytes).
std::string kilobytes(std::size_t bytes);
// Time O(bytes^2), space O(bytes).
std::string verbOf(const std::string& line);
// Time O(bytes), space O(bytes).
std::string plural(int n, const char* singular, const char* many);
// Time O(bytes), space O(bytes).
std::string agoLabel(std::int64_t millis);
// Time O(bytes), space O(bytes).
std::string clockWaitLabel(double leftMillis);
// Time O(bytes), space O(bytes).
std::string localeTimestamp(std::int64_t millis);
// Time O(bytes), space O(bytes).
std::string utcTimestamp(std::int64_t millis);
// Time O(iterations * bytes), space O(bytes) (amortized).
std::string mintCode();
// Time O(bytes), space O(bytes).
std::string invalidTier(const std::string& word);
} // namespace command
} // namespace flix
