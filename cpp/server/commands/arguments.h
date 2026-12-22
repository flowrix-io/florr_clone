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
// Parse the integer.
// Time O(bytes), space O(1).
bool parseInteger(const std::string& text, int& out);
// Parse the number.
// Time O(bytes), space O(1).
bool parseNumber(const std::string& text, double& out);
// Get the whole number.
// Time O(bytes), space O(bytes).
std::string wholeNumber(double value);
// Find the sane coordinate in the selected area.
// Time O(1), space O(1).
bool saneCoordinateIn(const Terrain& terrain, Realm realm, double x, double y);
// Format the realm extent text.
// Time O(bytes), space O(bytes).
std::string realmExtentText(const Terrain& terrain, Realm realm);
// Get the realm.
// Time O(1), space O(1).
Realm realmOf(const World& world, Entity entity);
// Parse the rarity strict.
// Time O(bytes), space O(bytes).
bool parseRarityStrict(const std::string& text, Rarity& out);
// Get the admin rarity name.
// Time O(1), space O(1).
const char* adminRarityName(Rarity rarity);
// Get the rarity list.
// Time O(bytes), space O(bytes).
std::string rarityList();
// Get the joined.
// Time O(words * bytes), space O(bytes).
std::string joined(const std::vector<std::string>& words, std::size_t from);
// Get the argument.
// Time O(bytes), space O(bytes).
std::string argumentOf(const std::string& line);
// Parse the duration time in milliseconds.
// Time O(iterations * bytes), space O(bytes).
bool parseDurationMillis(const std::string& text, double& out);
// Get the kilobytes.
// Time O(bytes), space O(bytes).
std::string kilobytes(std::size_t bytes);
// Get the verb.
// Time O(bytes^2), space O(bytes).
std::string verbOf(const std::string& line);
// Get the plural.
// Time O(bytes), space O(bytes).
std::string plural(int n, const char* singular, const char* many);
// Format the ago label.
// Time O(bytes), space O(bytes).
std::string agoLabel(std::int64_t millis);
// Format the clock wait label.
// Time O(bytes), space O(bytes).
std::string clockWaitLabel(double leftMillis);
// Get the locale timestamp.
// Time O(bytes), space O(bytes).
std::string localeTimestamp(std::int64_t millis);
// Get the UTC timestamp.
// Time O(bytes), space O(bytes).
std::string utcTimestamp(std::int64_t millis);
// Get the mint code.
// Time O(iterations * bytes), space O(bytes) (amortized).
std::string mintCode();
// Get the invalid tier.
// Time O(bytes), space O(bytes).
std::string invalidTier(const std::string& word);
} // namespace command
} // namespace flix
