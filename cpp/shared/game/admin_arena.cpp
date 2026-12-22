// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/game/admin_arena.h"

#include <algorithm>

#include "shared/core/file.h"
#include "shared/game/constants.h"
#include "shared/game/map_elements.h"
#include "shared/game/tiled_map.h"

namespace flix {
namespace {

// Get the directory part.
// Time O(bytes), space O(bytes).
std::string directoryPart(const std::string& path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

// Resolve against.
// Time O(bytes), space O(bytes).
std::string resolveAgainst(const std::string& file, const std::string& reference) {
    if (!reference.empty() && (reference[0] == '/' || reference[0] == '\\')) return reference;
    return directoryPart(file) + "/" + reference;
}

/// The gid that paints the tile whose art is `image`, through whichever of the
/// document's tilesets holds it. 0 when none does.
/// Get the gid of art.
/// Time O(n^3 + T), space O(bytes + S).
std::uint32_t gidOfArt(const Json& tilesets, const std::string& docPath, const std::string& image,
                       std::string& errorOut) {
    for (const Json& reference : tilesets.items()) {
        const int firstGid = reference["firstgid"].asInt();
        const std::string source = reference["source"].asString();
        Json loaded;
        if (!source.empty()) {
            std::string parseError;
            if (!Json::parseFile(resolveAgainst(docPath, source), loaded, parseError)) {
                errorOut = "could not read tileset " + source + ": " + parseError;
                return 0;
            }
        }
        const Json& tileset = source.empty() ? reference : loaded;
        for (const Json& tile : tileset["tiles"].items()) {
            if (fileNameOf(tile["image"].asString()) == image)
                return static_cast<std::uint32_t>(firstGid + tile["id"].asInt());
        }
    }
    errorOut = "no tileset holds the tile " + image;
    return 0;
}

// Get the property.
// Time O(log fields + bytes), space O(bytes).
Json property(const char* name, bool value) {
    Json p = Json::object();
    p["name"] = name;
    p["type"] = "bool";
    p["value"] = value;
    return p;
}

// Get the tile layer.
// Time O(items + log fields + bytes), space O(bytes).
Json tileLayer(int id, const char* name, bool collides, const std::vector<std::uint32_t>& gids,
               int cols, int rows) {
    Json layer = Json::object();
    layer["id"] = id;
    layer["name"] = name;
    layer["type"] = "tilelayer";
    layer["width"] = cols;
    layer["height"] = rows;
    layer["x"] = 0;
    layer["y"] = 0;
    layer["opacity"] = 1;
    layer["visible"] = true;
    Json properties = Json::array();
    properties.push(property(kLayerCollisionProperty, collides));
    layer["properties"] = std::move(properties);
    Json data = Json::array();
    for (std::uint32_t gid : gids)
        data.push(static_cast<double>(gid));
    layer["data"] = std::move(data);
    return layer;
}

// Flatten the tile layers.
// Time O(nodes + bytes + T), space O(depth + bytes + S) (including nested values).
void flattenTileLayers(const Json& list, std::vector<const Json*>& out) {
    for (const Json& layer : list.items()) {
        if (!layer.isObject()) continue;
        const std::string type = layer["type"].asString();
        if (type == "group")
            flattenTileLayers(layer["layers"], out);
        else if (type == "tilelayer")
            out.push_back(&layer);
    }
}

} // namespace

// Build the admin arena map.
// Time O(n^2 + T), space O(bytes + nodes + S).
bool buildAdminArenaMap(const AdminArenaLayout& layout, const WorldMaps& maps, TiledMap& out,
                        std::string& pathOut, std::string& errorOut) {
    if (!layout.valid()) {
        errorOut = "the arena layout is not a valid size, theme or edit grid";
        return false;
    }
    const int cols = layout.cols;
    const int rows = layout.rows;
    const std::size_t cellCount = static_cast<std::size_t>(cols) * static_cast<std::size_t>(rows);

    const MapData* base = nullptr;
    if (!layout.base.empty()) {
        for (const MapData& map : maps.maps())
            if (map.id() == layout.base) {
                base = &map;
                break;
            }
        if (base == nullptr || base->sourcePath().empty()) {
            errorOut = "the arena's base map \"" + layout.base + "\" is not staged";
            return false;
        }
        if (base->width() != cols || base->height() != rows) {
            errorOut = "the arena is " + std::to_string(cols) + "x" + std::to_string(rows) +
                       " but its base map \"" + layout.base + "\" is " + std::to_string(base->width()) +
                       "x" + std::to_string(base->height());
            return false;
        }
    }
    // Beside the staged maps, whose tilesets are named relative to themselves.
    std::string stagedFrom;
    if (base != nullptr) stagedFrom = base->sourcePath();
    for (const MapData& map : maps.maps()) {
        if (!stagedFrom.empty()) break;
        stagedFrom = map.sourcePath();
    }
    if (stagedFrom.empty()) {
        errorOut = "no staged map to find the tileset beside";
        return false;
    }
    pathOut = directoryPart(stagedFrom) + "/" + kAdminArenaMapId + ".tmj";

    Json source;
    if (base != nullptr) {
        std::string parseError;
        if (!Json::parseFile(base->sourcePath(), source, parseError)) {
            errorOut = "could not read " + base->sourcePath() + ": " + parseError;
            return false;
        }
    }

    Json doc = Json::object();
    doc["type"] = "map";
    doc["orientation"] = "orthogonal";
    doc["renderorder"] = "right-down";
    doc["infinite"] = false;
    doc["tilewidth"] = static_cast<int>(kTileSize);
    doc["tileheight"] = static_cast<int>(kTileSize);
    doc["width"] = cols;
    doc["height"] = rows;
    Json mapProperties = Json::array();
    {
        Json name = Json::object();
        name["name"] = "displayName";
        name["type"] = "string";
        name["value"] = "Admin Arena";
        mapProperties.push(std::move(name));
    }
    doc["properties"] = std::move(mapProperties);
    if (base != nullptr) {
        doc["tilesets"] = source["tilesets"];
    } else {
        Json tilesets = Json::array();
        Json reference = Json::object();
        reference["firstgid"] = 1;
        reference["source"] = "tileset.tsj";
        tilesets.push(std::move(reference));
        doc["tilesets"] = std::move(tilesets);
    }

    const AdminArenaTheme& floorTheme = kAdminArenaThemes[layout.floor];
    const AdminArenaTheme& wallTheme = kAdminArenaThemes[layout.wall];
    const std::uint32_t floorGid = gidOfArt(doc["tilesets"], pathOut, floorTheme.floor, errorOut);
    if (floorGid == 0) return false;
    const std::uint32_t wallGid = gidOfArt(doc["tilesets"], pathOut, wallTheme.wall, errorOut);
    if (wallGid == 0) return false;

    // Read the edit at this position in the arena layout.
    // Callback time O(1), space O(1).
    const auto edit = [&](std::size_t i) { return static_cast<AdminArenaEdit>(layout.edits[i]); };

    Json layers = Json::array();
    int nextId = 1;
    layers.push(tileLayer(nextId++, "arena_floor", false,
                          std::vector<std::uint32_t>(cellCount, floorGid), cols, rows));
    if (base != nullptr) {
        std::vector<const Json*> baseLayers;
        flattenTileLayers(source["layers"], baseLayers);
        for (const Json* from : baseLayers) {
            std::vector<std::uint32_t> gids;
            if (!decodeTiledLayerData(*from, base->sourcePath(), gids, errorOut)) return false;
            if (gids.size() != cellCount) {
                errorOut = base->sourcePath() + ": layer \"" + (*from)["name"].asString() +
                           "\" is not the map's size";
                return false;
            }
            const Json properties = tiledPropertiesOf(*from);
            const bool collides = properties[kLayerCollisionProperty].asBool() &&
                                  !properties[kLayerNegateProperty].asBool();
            if (collides) {
                for (std::size_t i = 0; i < cellCount; ++i)
                    if (edit(i) == AdminArenaEdit::Open) gids[i] = 0;
            }
            Json layer = *from;
            layer["id"] = nextId++;
            layer.erase("encoding");
            layer.erase("compression");
            Json data = Json::array();
            for (std::uint32_t gid : gids)
                data.push(static_cast<double>(gid));
            layer["data"] = std::move(data);
            layers.push(std::move(layer));
        }
    }
    std::vector<std::uint32_t> walls(cellCount, 0);
    for (std::size_t i = 0; i < cellCount; ++i)
        if (edit(i) == AdminArenaEdit::Wall) walls[i] = wallGid;
    // Respond to the border event.
    // Callback time O(1), space O(1).
    const auto onBorder = [&](int x, int y) {
        return x == 0 || y == 0 || x == cols - 1 || y == rows - 1;
    };
    // A plain floor is walled all the way round. A base map has its own
    // boundary; only a boundary cell it left open is walled, and which cells
    // those are is the loaded map's answer, so it is asked below.
    if (base == nullptr) {
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < cols; ++x)
                if (onBorder(x, y)) walls[static_cast<std::size_t>(y) * cols + x] = wallGid;
    }
    const int wallLayer = static_cast<int>(layers.size());
    layers.push(tileLayer(nextId++, "arena_walls", true, walls, cols, rows));
    doc["layers"] = std::move(layers);
    doc["nextlayerid"] = nextId;
    doc["nextobjectid"] = 1;

    if (!out.load(doc, pathOut, errorOut)) return false;
    if (base == nullptr) return true;

    bool sealed = true;
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * cols + x;
            if (onBorder(x, y) && out.tiles()[i] == static_cast<std::uint8_t>(Tile::Open)) {
                walls[i] = wallGid;
                sealed = false;
            }
        }
    if (sealed) return true;
    doc["layers"][static_cast<std::size_t>(wallLayer)] =
        tileLayer(wallLayer + 1, "arena_walls", true, walls, cols, rows);
    return out.load(doc, pathOut, errorOut);
}

// Serialize the admin arena edits as text.
// Time O(items + bytes), space O(bytes) (amortized).
std::string adminArenaEditsToText(const std::vector<std::uint8_t>& edits) {
    std::string text;
    text.reserve(edits.size());
    for (std::uint8_t e : edits)
        text.push_back(static_cast<char>('0' + std::min<std::uint8_t>(e, kAdminArenaEditMax)));
    return text;
}

// Read the admin arena edits from text.
// Time O(bytes + items), space O(items + bytes) (amortized).
bool adminArenaEditsFromText(const std::string& text, std::size_t expected,
                             std::vector<std::uint8_t>& out) {
    out.clear();
    if (text.size() != expected) return false;
    out.reserve(expected);
    for (char c : text) {
        if (c < '0' || c > static_cast<char>('0' + kAdminArenaEditMax)) {
            out.clear();
            return false;
        }
        out.push_back(static_cast<std::uint8_t>(c - '0'));
    }
    return true;
}

} // namespace flix
