#pragma once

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
bool parseInteger(const std::string& text, int& out);
bool parseNumber(const std::string& text, double& out);
std::string wholeNumber(double value);
bool saneCoordinateIn(const Terrain& terrain, Realm realm, double x, double y);
std::string realmExtentText(const Terrain& terrain, Realm realm);
Realm realmOf(const World& world, Entity entity);
bool parseRarityStrict(const std::string& text, Rarity& out);
const char* adminRarityName(Rarity rarity);
std::string rarityList();
std::string joined(const std::vector<std::string>& words, std::size_t from);
std::string argumentOf(const std::string& line);
bool parseDurationMillis(const std::string& text, double& out);
std::string kilobytes(std::size_t bytes);
std::string verbOf(const std::string& line);
std::string plural(int n, const char* singular, const char* many);
std::string agoLabel(std::int64_t millis);
std::string clockWaitLabel(double leftMillis);
std::string localeTimestamp(std::int64_t millis);
std::string utcTimestamp(std::int64_t millis);
std::string mintCode();
std::string invalidTier(const std::string& word);
} // namespace command
} // namespace flix
