// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/game/map_elements.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <unordered_map>

#include "shared/core/file.h"
#include "shared/core/json.h"
#include "shared/core/text.h"
#include "shared/game/prestige.h"
#include "shared/game/constants.h"
#include "shared/game/content_report.h"
#include "shared/game/terrain.h"

namespace flix {

namespace {

// Get the generated property.
// Time O(log fields + bytes), space O(bytes).
Json generatedProperty(const char* name, const char* type, Json value) {
    Json p = Json::object();
    p["name"] = name;
    p["type"] = type;
    p["value"] = std::move(value);
    return p;
}

/// The document an endless realm's MapData loads: its name, its biome and its
/// door, and nothing of its ground -- which is the world's chunks, baked as
/// they are walked (shared/game/generated_map.h). One tile big, so nothing
/// sized off it is: MapData::setEndless gives it the realm's dimensions.
/// Get the generated realm document.
/// Time O(log fields + bytes), space O(bytes).
Json generatedRealmDocument(const GeneratedMapSpec& spec, Vec2 door) {
    Json doc = Json::object();
    doc["type"] = "map";
    doc["orientation"] = "orthogonal";
    doc["renderorder"] = "right-down";
    doc["infinite"] = false;
    doc["tilewidth"] = static_cast<int>(kTileSize);
    doc["tileheight"] = static_cast<int>(kTileSize);
    doc["width"] = 1;
    doc["height"] = 1;
    Json properties = Json::array();
    properties.push(generatedProperty("displayName", "string", "Infinite"));
    properties.push(generatedProperty("biome", "string", spec.id));
    properties.push(generatedProperty("defaultMobGroup", "string", "garden"));
    doc["properties"] = std::move(properties);
    Json tilesets = Json::array();
    Json reference = Json::object();
    reference["firstgid"] = 1;
    reference["source"] = "tileset.tsj";
    tilesets.push(std::move(reference));
    doc["tilesets"] = std::move(tilesets);

    Json door_ = Json::object();
    door_["id"] = 1;
    door_["name"] = spec.id;
    door_["type"] = "player_spawn";
    door_["x"] = door.x - kTileSize;
    door_["y"] = door.y - kTileSize;
    door_["width"] = 2 * kTileSize;
    door_["height"] = 2 * kTileSize;
    door_["rotation"] = 0;
    door_["visible"] = true;
    Json doorProperties = Json::array();
    doorProperties.push(generatedProperty("label", "string", "Infinite"));
    doorProperties.push(generatedProperty("color", "color", "#ffff7ad9"));
    doorProperties.push(generatedProperty("biome", "string", spec.id));
    doorProperties.push(generatedProperty("backdrop", "string", spec.id));
    doorProperties.push(generatedProperty("order", "int", 9));
    door_["properties"] = std::move(doorProperties);
    Json objects = Json::array();
    objects.push(std::move(door_));
    Json layer = Json::object();
    layer["id"] = 1;
    layer["name"] = "player_spawns";
    layer["type"] = "objectgroup";
    layer["draworder"] = "topdown";
    layer["x"] = 0;
    layer["y"] = 0;
    layer["opacity"] = 1;
    layer["visible"] = true;
    layer["objects"] = std::move(objects);
    // One empty tile layer: a map has at least one. Not colliding; the
    // realm's walls are its chunks'.
    Json ground = Json::object();
    ground["id"] = 2;
    ground["name"] = "ground";
    ground["type"] = "tilelayer";
    ground["width"] = 1;
    ground["height"] = 1;
    ground["x"] = 0;
    ground["y"] = 0;
    ground["opacity"] = 1;
    ground["visible"] = true;
    Json data = Json::array();
    data.push(0);
    ground["data"] = std::move(data);
    Json layers = Json::array();
    layers.push(std::move(ground));
    layers.push(std::move(layer));
    doc["layers"] = std::move(layers);
    doc["nextlayerid"] = 3;
    doc["nextobjectid"] = 2;
    return doc;
}

/// Keeps a spawn clear of the rectangle's own edge, so a player never appears
/// half inside the wall that bounds their zone.
constexpr double kSpawnPadding = 50.0;

/// How many points to try inside a zone before giving up on it. The zones are
/// large and mostly open; a zone that fails fifty times is one the map has
/// since walled over.
constexpr int kSpawnAttempts = 50;

/// Candidates weighed for each point spreadAt() places (best-candidate
/// sampling). More is more even and costs more open-point searches; it runs
/// once per population, not per tick.
constexpr int kSpreadCandidates = 24;

/// A spot with more mobs than this inside kSpawnCrowdRadius is somewhere a
/// level-1 flower is surrounded the instant its invulnerability ends, so the
/// reference throws the candidate away rather than the player.
constexpr double kSpawnCrowdRadius = 200.0;
constexpr int kSpawnCrowdMaxMobs = 5;

/// True when the flower's BODY would overlap any authored collision shape.
///
/// A centre-only test passes a candidate twenty units from a wall face and
/// then hands the first movement substep a body already inside it. Off-grid
/// tiles read as air here rather than as wall, because that is what the
/// reference's grid answers and a zone drawn over the map edge should not be
/// rejected for tiles that do not exist.
///
/// Asked of the SHAPES, never of the coarse grid. The coarse grid calls a cell
/// Wall when its tile carries any shape at all, so a corridor whose every cell
/// has a thin rail along one edge -- the sewers' grate walkway -- reads as
/// solid rock there, every candidate in a door drawn on it is refused, and the
/// fallback puts the player down outside the walkway entirely.
/// Check the body inside wall.
/// Time O(T), space O(S) (including resolveWall()).
bool bodyInsideWall(const Terrain& terrain, Vec2 centre, double radius, Realm realm) {
    return terrain.resolveWall(centre, radius, realm).collided;
}

/// Somewhere a body can actually stand, as near `hint` as the map allows.
///
/// The last resort of every spawn picker below. Handing back a rectangle's
/// raw centre used to be that last resort, on the reasoning that the movement
/// step pushes a body out of a wall -- which is true of a wall FACE and not of
/// a body that started in the middle of a block. The shipped map is more than
/// half solid, so a rectangle whose fifty samples all missed is no longer an
/// exotic case and its centre is as likely to be inside a block as not.
///
/// Terrain::findOpenSpawn samples a disc around the hint and then, if that
/// fails, walks rings of tiles outward from it, so it always answers with open
/// ground when the realm has any within reach. `reach` is sized from the
/// rectangle, which keeps the answer inside the area the author drew whenever
/// that area has one open cell in it at all.
/// Get the open ground.
/// Time O(T), space O(S) (including findOpenSpawn()).
Vec2 openGroundNear(const Terrain& terrain, Realm realm, Rng& rng, const Rect& area) {
    const Vec2 centre{area.x + area.w * 0.5, area.y + area.h * 0.5};
    const double reach = std::max(area.w, area.h) * 0.5;
    return terrain.findOpenSpawn(rng, centre, reach, realm);
}

/// A colour property, as Tiled writes one. Its colour picker emits `#AARRGGBB`
/// (or `#RRGGBB`); a map may also just type a number. The alpha is dropped --
/// the buttons are opaque plates and a half-transparent one reads as broken.
/// Parse the color.
/// Time O(bytes), space O(bytes).
bool parseColor(const Json& value, std::uint32_t& out) {
    if (value.isNumber()) {
        out = static_cast<std::uint32_t>(value.asDouble()) & 0xFFFFFFu;
        return true;
    }
    std::string text = value.asString();
    if (text.empty()) return false;
    if (text[0] == '#') text.erase(0, 1);
    if (text.size() != 6 && text.size() != 8) return false;
    std::uint32_t packed = 0;
    for (const char c : text) {
        const int digit = hexDigit(c);
        if (digit < 0) return false;
        packed = (packed << 4) | static_cast<std::uint32_t>(digit);
    }
    out = packed & 0xFFFFFFu;
    return true;
}

/// `garden_east` -> `Garden East`. What a spawn button says when the map did
/// not bother to give it a label, which is most of them.
/// Get the title case.
/// Time O(bytes), space O(bytes) (amortized).
std::string titleCase(const std::string& id) {
    std::string out;
    out.reserve(id.size());
    bool boundary = true;
    for (const char c : id) {
        if (c == '_' || c == '-') {
            out.push_back(' ');
            boundary = true;
            continue;
        }
        out.push_back(boundary ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c);
        boundary = false;
    }
    return out;
}

// Check the overlaps mob.
// Time O(mobs), space O(1).
bool overlapsMob(const std::vector<MobDisc>& mobs, Vec2 centre, double halfSize) {
    for (const MobDisc& mob : mobs) {
        const double minDistance = halfSize + mob.radius;
        if (distanceSq(mob.position, centre) < minDistance * minDistance) return true;
    }
    return false;
}

/// True once a SIXTH mob is inside the crowd radius: the reference counts up
/// and refuses on `count > maxMobs`, so exactly five is still a legal spot,
/// and a mob sitting exactly on the radius counts.
/// Check the too many mobs nearby.
/// Time O(mobs), space O(1).
bool tooManyMobsNearby(const std::vector<MobDisc>& mobs, Vec2 centre) {
    int count = 0;
    for (const MobDisc& mob : mobs) {
        if (distanceSq(mob.position, centre) > kSpawnCrowdRadius * kSpawnCrowdRadius) continue;
        if (++count > kSpawnCrowdMaxMobs) return true;
    }
    return false;
}

bool clearOfMobs(Vec2 point, const std::vector<MobDisc>* mobs) {
    return !mobs || (!overlapsMob(*mobs, point, kPlayerBaseRadius) && !tooManyMobsNearby(*mobs, point));
}

// Close the outline and orient it so (dy, -dx) always points out of the band.
std::vector<Vec2> clockwiseOutline(const MapElement& band) {
    std::vector<Vec2> points = band.polygon;
    if (points.empty()) {
        const Rect& r = band.bounds;
        points = {
            {r.left(), r.top()}, {r.right(), r.top()}, {r.right(), r.bottom()}, {r.left(), r.bottom()}};
    }
    points.push_back(points.front());
    double area = 0;
    for (std::size_t i = 1; i < points.size(); ++i) {
        const Vec2 a = points[i - 1], b = points[i];
        area += a.x * b.y - a.y * b.x;
    }
    if (area < 0) std::reverse(points.begin(), points.end());
    return points;
}

/// How far off an edge still counts as on it, in world units.
constexpr double kEdgeEpsilon = 1e-6;

// Sample along the real outline of two bands, including concave polygons.
// Time O(edges * neighbour edges * samples), constant extra space.
template <class Visit>
void visitCrossings(const std::vector<Vec2>& outline, const std::vector<Vec2>& neighbour, Vec2 origin,
                    Visit visit) {
    for (std::size_t i = 1; i < outline.size(); ++i) {
        const Vec2 a = outline[i - 1], edge = outline[i] - a;
        const double length = edge.length();
        if (length <= kEdgeEpsilon) continue;
        const Vec2 along = edge / length;
        const Vec2 outward{along.y, -along.x};
        const auto project = [&](Vec2 p) { return (p.x - a.x) * along.x + (p.y - a.y) * along.y; };
        for (std::size_t j = 1; j < neighbour.size(); ++j) {
            // Facing edges run in opposite directions. Intersect their
            // spans along this edge, excluding mere corner contacts.
            const Vec2 b = neighbour[j], c = neighbour[j - 1];
            const double start = project(b), end = project(c);
            const double lo = std::max(0.0, start), hi = std::min(length, end);
            if (hi - lo <= kEdgeEpsilon) continue;

            // Check the projection of the exit point first, then search the
            // length of the crossing for a gap in walls or live mobs.
            // Bound the work even for an edge drawn far beyond the map.
            constexpr double maxSpan = 2 * kMaxTilesPerAxis * kTileSize;
            const int steps =
                static_cast<int>(std::ceil(std::min(hi - lo, maxSpan) / kPlayerBaseRadius));
            for (int k = 0; k <= steps; ++k) {
                const double s =
                    k == 0 ? std::clamp(project(origin), lo, hi) : lo + (hi - lo) * (k - 0.5) / steps;
                const Vec2 from = a + along * s;
                const Vec2 to = b + (c - b) * ((s - start) / (end - start));
                // Hand-drawn bands can leave a strip of unlabelled ground
                // (half a tile in Computer). Use the middle of that strip.
                const double gap = (to.x - from.x) * outward.x + (to.y - from.y) * outward.y;
                if (gap < -kEdgeEpsilon || gap > kTileSize) continue;
                visit(from, to, gap);
            }
        }
    }
}

/// True when `at` lies on the segment a-b.
/// Respond to the segment event.
/// Time O(1), space O(1).
bool onSegment(Vec2 a, Vec2 b, Vec2 at) {
    const double dx = b.x - a.x;
    const double dy = b.y - a.y;
    const double cross = (at.x - a.x) * dy - (at.y - a.y) * dx;
    const double length = std::sqrt(dx * dx + dy * dy);
    if (length <= 0.0) {
        return std::fabs(at.x - a.x) <= kEdgeEpsilon && std::fabs(at.y - a.y) <= kEdgeEpsilon;
    }
    if (std::fabs(cross) > kEdgeEpsilon * length) return false;
    const double dot = (at.x - a.x) * dx + (at.y - a.y) * dy;
    return dot >= -kEdgeEpsilon && dot <= length * length + kEdgeEpsilon;
}

/// `maps/garden.tmj` -> `garden`. A map's id is its file stem, so the manifest
/// need not repeat it and a teleporter's `targetMap` reads like a file name.
/// Get the stem.
/// Time O(bytes), space O(bytes).
std::string stemOf(const std::string& fileName) {
    const std::string base = fileNameOf(fileName);
    const std::size_t dot = base.find_last_of('.');
    return dot == std::string::npos ? base : base.substr(0, dot);
}

/// `Garden East!` -> `garden_east`. The inverse of titleCase(), and what a
/// door with no id of its own is called.
///
/// Tiled gives an object a NAME field and a property bag, and an author
/// filling in the label their button should say has already typed the only
/// human name the door has. Deriving an id from it beats refusing the door:
/// lower-cased, with every run of punctuation or space collapsed to one
/// underscore, so the id stays something a teleporter or a settings file can
/// hold. Empty when the label had no letters or digits at all.
/// Get the slug.
/// Time O(bytes), space O(bytes) (amortized).
std::string slugOf(const std::string& label) {
    std::string out;
    bool pending = false;
    for (const char c : label) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u)) {
            if (pending && !out.empty()) out.push_back('_');
            pending = false;
            out.push_back(lowerCase(c));
        } else {
            pending = true;
        }
    }
    return out;
}

} // namespace

// Parse the mob distribution.
// Time O(bytes^2), space O(bytes) (amortized).
std::vector<ZoneMobEntry> parseMobDistribution(const std::string& text, std::string* warningOut) {
    std::vector<ZoneMobEntry> rows;
    // Append a warning about the mob distribution.
    // Callback time O(bytes), space O(bytes).
    const auto warn = [&](const std::string& message) {
        if (warningOut == nullptr) return;
        if (!warningOut->empty()) *warningOut += "; ";
        *warningOut += message;
    };

    // Tokenised on anything that is not part of a name or a number, so commas,
    // percent signs and newlines all just separate. `garden 50% hornet 50%`,
    // `garden 50, hornet 50` and `garden 1 hornet 1` are the same distribution.
    std::size_t at = 0;
    // Skip the separators.
    // Callback time O(bytes), space O(1).
    const auto skipSeparators = [&] {
        while (at < text.size()) {
            const char c = text[at];
            const bool part =
                std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '-';
            if (part) break;
            ++at;
        }
    };

    while (true) {
        skipSeparators();
        if (at >= text.size()) break;

        // A name: letters, digits and underscores, starting with a letter.
        if (!std::isalpha(static_cast<unsigned char>(text[at]))) {
            const std::size_t start = at;
            while (at < text.size() && !std::isspace(static_cast<unsigned char>(text[at])))
                ++at;
            warn("expected a mob or group name, found \"" + text.substr(start, at - start) + "\"");
            continue;
        }
        const std::size_t nameStart = at;
        while (at < text.size() &&
               (std::isalnum(static_cast<unsigned char>(text[at])) || text[at] == '_')) {
            ++at;
        }
        const std::string name = text.substr(nameStart, at - nameStart);

        // An optional weight. Its absence means 1, so a bare name is a band of
        // nothing but that.
        double weight = 1.0;
        std::size_t lookahead = at;
        while (lookahead < text.size() && (text[lookahead] == ' ' || text[lookahead] == '\t' ||
                                           text[lookahead] == '=' || text[lookahead] == ':')) {
            ++lookahead;
        }
        if (lookahead < text.size() &&
            (std::isdigit(static_cast<unsigned char>(text[lookahead])) || text[lookahead] == '.')) {
            // strtod rather than stod: an emscripten build never catches, so
            // the throw stod makes of "." or "1e999" would end the program.
            // Neither parses here, and the weight stays 1, as it did when the
            // throw was caught.
            const std::string rest = text.substr(lookahead);
            char* end = nullptr;
            errno = 0;
            const double parsed = std::strtod(rest.c_str(), &end);
            const std::size_t consumed = static_cast<std::size_t>(end - rest.c_str());
            if (consumed > 0 && errno != ERANGE) {
                weight = parsed;
                at = lookahead + consumed;
            }
        }
        if (!(weight > 0.0) || !std::isfinite(weight)) {
            warn("\"" + name + "\" has a weight of " + std::to_string(weight) + "; skipped");
            continue;
        }

        ZoneMobEntry row;
        row.weight = weight;
        // Whether this is a GROUP or a mob id is the spawner's question: only
        // the content registry knows what groups exist, and the map layer must
        // not depend on mobs.json to be readable.
        row.name = name;
        rows.push_back(std::move(row));
    }
    return rows;
}

// Check the zone contains.
// Time O(vertices), space O(1).
bool zoneContains(const Rect& bounds, const std::vector<Vec2>& polygon, Vec2 at) {
    // Inclusive on every edge, as the reference's own rectangle test is.
    const bool inBox = at.x >= bounds.left() && at.x <= bounds.right() && at.y >= bounds.top() &&
                       at.y <= bounds.bottom();
    if (polygon.size() < 3) return inBox;
    // The box first: this is asked of every mob on the map against every zone
    // on it, and eight ninths of those pairs are nowhere near each other.
    if (!inBox) return false;

    bool inside = false;
    for (std::size_t i = 0, j = polygon.size() - 1; i < polygon.size(); j = i++) {
        const Vec2 a = polygon[j];
        const Vec2 b = polygon[i];
        if (onSegment(a, b, at)) return true;
        if ((b.y > at.y) != (a.y > at.y) && at.x < b.x + ((at.y - b.y) / (a.y - b.y)) * (a.x - b.x)) {
            inside = !inside;
        }
    }
    return inside;
}

// Get the zone area.
// Time O(vertices), space O(1).
double zoneArea(const Rect& bounds, const std::vector<Vec2>& polygon) {
    if (polygon.size() < 3) return bounds.w * bounds.h;
    double twice = 0.0;
    for (std::size_t i = 0, j = polygon.size() - 1; i < polygon.size(); j = i++) {
        twice += (polygon[j].x + polygon[i].x) * (polygon[j].y - polygon[i].y);
    }
    return std::fabs(twice) * 0.5;
}

// Reset the map.
// Time O(n), space O(1).
void MapData::reset(Realm realm) {
    elements_.clear();
    playerSpawns_.clear();
    displayName_.clear();
    biome_.clear();
    defaultMobGroup_.clear();
    minimap_ = true;
    dark_ = false;
    darkColor_ = 0;
    glitchDamagePerSecond_ = 0.0;
    artFiles_.clear();
    layers_.clear();
    tileShapes_.clear();
    sourcePath_.clear();
    endless_.reset();
    width_ = height_ = 0;
    realm_ = realm;
}

// Load the Tiled.
// Time O(T), space O(S) (including load() and reset()).
bool MapData::loadTiled(const std::string& path, std::string& errorOut, Realm realm, MapArt art) {
    TiledMap map;
    if (!map.load(path, errorOut)) {
        reset(realm);
        return false;
    }
    return loadTiled(map, path, errorOut, realm, art);
}

// Load the Tiled.
// Time O(n^2 + T), space O(bytes + tiles + S) (amortized).
bool MapData::loadTiled(const TiledMap& map, const std::string& path, std::string& errorOut,
                        Realm realm, MapArt art) {
    (void)errorOut; // nothing past the read can fail
    reset(realm);
    sourcePath_ = path;

    // The id is the file stem unless a caller already named this map. It is
    // needed BEFORE the defaults below, because two of them fall back to it.
    if (id_.empty()) id_ = stemOf(path);

    const Json& properties = map.properties();
    displayName_ = properties["displayName"].asString();
    // A map that never says which biome it is IS its own biome. The picker's
    // first row is biomes, so a silent map would otherwise share a nameless
    // tab with every other silent map -- and `garden.tmj` should not have to
    // write "garden" into a property bag to be the garden.
    biome_ = properties["biome"].asString();
    if (biome_.empty()) biome_ = id_;
    // And a map's default mob group is its biome unless it says otherwise:
    // mobs.json's groups are named after biomes, so the two agree by default
    // and only a map that deliberately disagrees has to say so.
    defaultMobGroup_ = properties["defaultMobGroup"].asString();
    if (defaultMobGroup_.empty()) defaultMobGroup_ = biome_;
    // florr's own property, and its default: a map has a minimap unless it
    // says otherwise.
    minimap_ = properties["minimap"].asBool(true);
    dark_ = parseColor(properties["darkness"], darkColor_);
    glitchDamagePerSecond_ = std::max(0.0, properties["glitchDamagePerSecond"].asDouble());
    if (!std::isfinite(glitchDamagePerSecond_)) glitchDamagePerSecond_ = 0.0;
    // There is deliberately NO map-wide difficulty property. Difficulty is a
    // band's, and a band is the only thing that spawns anything: a number for
    // "the ground no band covers" would configure nothing, because that ground
    // never grows a mob to roll it against.

    adopt(map.elements());

    if (art == MapArt::Keep) {
        artFiles_ = map.artFiles();
        layers_ = map.layers();
        tileShapes_.reserve(map.palette().size());
        for (const TiledTileType& type : map.palette())
            tileShapes_.push_back(type.shapes);
    }
    width_ = map.width();
    height_ = map.height();

    // What the file resolved to, once, at load. An author who leaves every
    // property blank still gets told which biome and which mob group their map
    // ended up being, and which door ids the picker will offer -- otherwise the
    // defaults above are invisible until something spawns wrong.
    std::string doors;
    for (const MapElement* point : playerSpawns_) {
        if (!doors.empty()) doors += ", ";
        doors += point->spawnId;
        if (!point->pickable) doors += " (not pickable)";
    }
    // The bands, said out loud -- see bandSummary() for why in those words.
    const std::string zones = bandSummary();
    int regions = 0;
    // The NPCs, by the mob they wear, when there are any. Named rather than
    // counted: an author who typed the id wrong reads it back here before the
    // server says it placed nothing.
    std::string npcs;
    for (const MapElement& element : elements_) {
        if (element.isMobRegion()) ++regions;
        if (element.kind != MapElementKind::Npc) continue;
        npcs += npcs.empty() ? ", npcs: " : ", ";
        npcs += element.npcId;
    }

    // stdout, not stderr: this is what the map RESOLVED to, not something
    // wrong with it. stderr stays the channel that means a map needs fixing,
    // so "no [map] lines on stderr" is still a meaningful thing to check.
    contentNote("[map] %s: %dx%d tiles, biome \"%s\", mobs \"%s\", %s, %d region%s, "
                "%d art files, %d layers, doors: %s%s\n",
                id_.c_str(), width_, height_, biome_.c_str(), defaultMobGroup_.c_str(), zones.c_str(),
                regions, regions == 1 ? "" : "s", static_cast<int>(map.artFiles().size()),
                static_cast<int>(map.layers().size()), doors.empty() ? "none" : doors.c_str(),
                npcs.c_str());
    return true;
}

// Access the generated world for this map.
// Time O(1), space O(1).
const GeneratedMapSpec* MapData::generated() const {
    return endless_ ? &endless_->spec() : nullptr;
}

// Set the endless.
// Time O(1), space O(1).
void MapData::setEndless(std::shared_ptr<GeneratedWorld> world) {
    endless_ = std::move(world);
    if (endless_) width_ = height_ = kEndlessTiles;
}

// Get the band summary.
// Time O(elements + bytes), space O(bytes).
std::string MapData::bandSummary() const {
    // A difficulty band is invisible in the art -- it is a shape on an object
    // layer with one number on it -- so an author who brushes danger onto a map
    // otherwise has nothing but the mobs that turn up to tell them whether the
    // engine read it. The range is printed with the tier each end resolves to,
    // because "difficulty 15" only means something once you know it is uncommon
    // ground.
    //
    // And a map with NO band is worth saying outright rather than as an
    // absence: bands are the only source of ambient mobs there are, so such a
    // map grows nothing at all, and an author who sees an empty world needs to
    // be told it is their data rather than the spawner.
    //
    // A RANDOM band (kRandomDifficulty) is counted apart from the range rather
    // than folded into it: it is not a point on the curve, and -1 at the soft
    // end of a printed range would read as a typo instead of as the whole
    // spread the author asked for.
    int bands = 0, graded = 0, random = 0, singular = 0;
    double softest = 0.0;
    double hardest = 0.0;
    for (const MapElement& element : elements_) {
        if (!element.isSpawnBand()) continue;
        ++bands;
        if (element.singular) ++singular;
        if (isRandomDifficulty(element.difficulty)) {
            ++random;
            continue;
        }
        if (graded == 0) softest = hardest = element.difficulty;
        softest = std::min(softest, element.difficulty);
        hardest = std::max(hardest, element.difficulty);
        ++graded;
    }
    if (bands == 0) return "NO SPAWN BANDS -- no mobs will spawn on this map";

    // A SINGULAR band is counted apart too, and for the same reason the random
    // ones are: it is in the range but it is not a population, so a map whose
    // hardest number comes from a band holding exactly one mob reads as far
    // more dangerous ground than it is unless the line says how many of its
    // bands are hunts rather than habitats.
    char singularText[48] = "";
    if (singular > 0) std::snprintf(singularText, sizeof(singularText), ", %d singular", singular);

    char text[256];
    if (graded == 0) {
        // Every band on the map is a random one, so there is no range to print
        // at all -- just what random ground grows.
        std::snprintf(text, sizeof(text), "%d band%s, all random (common..%s)%s", bands,
                      bands == 1 ? "" : "s", rarityName(hardestNaturalRarity()), singularText);
        return text;
    }
    char randomText[64] = "";
    if (random > 0) {
        std::snprintf(randomText, sizeof(randomText), ", %d random (common..%s)", random,
                      rarityName(hardestNaturalRarity()));
    }
    std::snprintf(text, sizeof(text), "%d band%s difficulty %g (%s)..%g (%s)%s%s", bands,
                  bands == 1 ? "" : "s", softest, rarityName(dominantTierForDifficulty(softest)),
                  hardest, rarityName(dominantTierForDifficulty(hardest)), randomText, singularText);
    return text;
}

// Get the tile shapes.
// Time O(1), space O(1).
const std::vector<TiledShape>& MapData::tileShapes(std::int32_t type) const {
    static const std::vector<TiledShape> kNone;
    if (type < 0 || static_cast<std::size_t>(type) >= tileShapes_.size()) return kNone;
    return tileShapes_[static_cast<std::size_t>(type)];
}

// Look up the cell at the given position.
// Time O(1), space O(1).
TiledCell MapData::cellAt(std::size_t layer, int tx, int ty) const {
    if (layer >= layers_.size()) return {};
    if (tx < 0 || ty < 0 || tx >= width_ || ty >= height_) return {};
    return layers_[layer].cells[static_cast<std::size_t>(ty) * static_cast<std::size_t>(width_) +
                                static_cast<std::size_t>(tx)];
}

/// The one element parser.
///
/// `array` is the MAP_ELEMENTS shape the TypeScript bundle used: the Tiled
/// reader rebuilds its objects into it rather than growing a second parser
/// here, so there is exactly one place that decides what an annotation means.
/// Adopt the map.
/// Time O(n^2 log n + T), space O(n + S) (amortized).
void MapData::adopt(const Json& array) {
    for (const Json& value : array.items()) {
        if (!value.isObject()) continue;
        MapElement element;
        const std::string kind = value["type"].asString();
        if (kind == "spawn")
            element.kind = MapElementKind::Spawn;
        else if (kind == "player_spawn")
            element.kind = MapElementKind::PlayerSpawn;
        else if (kind == "teleporter")
            element.kind = MapElementKind::Teleporter;
        else if (kind == "npc")
            element.kind = MapElementKind::Npc;
        else
            continue; // an annotation this build has no meaning for
        element.bounds = {value["x"].asDouble(), value["y"].asDouble(), value["width"].asDouble(),
                          value["height"].asDouble()};
        // An outline, when the element has one. The bounding box is recomputed
        // from it rather than trusted: the two are written by the same tool,
        // but a hand-edited map whose box and outline disagree would put the
        // broadphase and the containment test on different shapes, and the
        // failure mode is a band that quietly spawns nothing.
        const Json& outline = value["polygon"];
        if (outline.isArray() && outline.size() >= 3) {
            element.polygon.reserve(outline.size());
            for (const Json& point : outline.items()) {
                element.polygon.push_back({point["x"].asDouble(), point["y"].asDouble()});
            }
            double minX = element.polygon[0].x, maxX = minX;
            double minY = element.polygon[0].y, maxY = minY;
            for (const Vec2 point : element.polygon) {
                minX = std::min(minX, point.x);
                maxX = std::max(maxX, point.x);
                minY = std::min(minY, point.y);
                maxY = std::max(maxY, point.y);
            }
            element.bounds = {minX, minY, maxX - minX, maxY - minY};
        }
        // A zero-sized rectangle is a mistake in a mob band or a spawn point,
        // but it is how EVERY teleporter is authored: the pad is a point, so
        // its width and height are both 0. Discarding those left the
        // annotation layer with no teleporters at all -- no dots on the
        // minimap, and no glow in the world.
        // An NPC is a point for the same reason: it stands somewhere, and has
        // no extent of its own until the content says how big it is.
        if (element.kind != MapElementKind::Teleporter && element.kind != MapElementKind::Npc &&
            (element.bounds.w <= 0 || element.bounds.h <= 0)) {
            continue;
        }

        const Json& properties = value["properties"];
        if (properties.isObject()) {
            // A `spawn` object with a `difficulty` is a BAND; one without is a
            // mob region. Tested by presence, not by value, because zero is a
            // real difficulty -- a band of commons.
            //
            // Tiled writes an int and a float property as the same JSON number,
            // so both spellings land here. Anything else -- a difficulty typed
            // as a string, most likely -- is reported rather than read as zero,
            // which would silently turn an author's hard band into a common
            // one.
            if (properties.contains("difficulty")) {
                const Json& authored = properties["difficulty"];
                if (authored.isNumber()) {
                    element.difficulty = authored.asDouble();
                    element.hasDifficulty = true;
                    element.checkpointLayer = value["checkpointLayer"].asInt();
                    element.checkpoint = value["checkpoint"].asBool();
                } else {
                    contentWarning("[map] a spawn object's `difficulty` is not a number; the band "
                                   "was read as a mob region\n");
                }
            }
            const std::string mobs = properties["mobs"].asString();
            if (!mobs.empty()) {
                std::string warning;
                element.mobDistribution = parseMobDistribution(mobs, &warning);
                if (!warning.empty()) {
                    contentWarning("[map] spawn band \"%s\": %s\n", mobs.c_str(), warning.c_str());
                }
            }
            // One mob for the whole shape instead of a population sized by its
            // area. Only a BAND owns a population, so the flag means nothing on
            // a region and is said out loud rather than ignored: an author who
            // ticked it on the wrong object drew a shape that grows a hundred
            // of the mob they wanted one of, and nothing else would tell them.
            if (properties.contains("singular")) {
                element.singular = properties["singular"].asBool();
                if (element.singular && !element.hasDifficulty) {
                    contentWarning("[map] a spawn object is marked `singular` but has no "
                                   "`difficulty`, so it is a mob region and owns no population; "
                                   "the flag does nothing\n");
                }
            }

            if (properties.contains("respawnSeconds")) {
                element.respawnMillis = std::max(0.0, properties["respawnSeconds"].asDouble()) * 1000.0;
                if (!element.hasDifficulty) {
                    contentWarning("[map] a spawn object has `respawnSeconds` but no "
                                   "`difficulty`, so it owns no population; the property "
                                   "does nothing\n");
                }
            }

            if (properties.contains("density")) {
                const double density = properties["density"].asDouble(1.0);
                element.density = std::isfinite(density) && density > 0.0 ? density : 1.0;
                if (!element.hasDifficulty) {
                    contentWarning("[map] a spawn object has `density` but no "
                                   "`difficulty`, so it owns no population; the property "
                                   "does nothing\n");
                }
            }

            element.spawnId = properties["spawnId"].asString();
            element.label = properties["label"].asString();
            element.backdrop = properties["backdrop"].asString();
            element.biome = properties["biome"].asString();
            if (properties.contains("pickable")) element.pickable = properties["pickable"].asBool();
            element.hasColor = parseColor(properties["color"], element.color);
            element.order = properties["order"].asDouble(0.0);

            element.targetMap = properties["targetMap"].asString();
            element.targetSpawn = properties["targetSpawn"].asString();
            const Json& destination = properties["teleportTo"];
            if (destination.isObject()) {
                element.teleportTo = {destination["x"].asDouble(), destination["y"].asDouble()};
                element.hasTeleportTo = true;
            }
            if (element.kind == MapElementKind::Teleporter) {
                // A pad's name: its `id`, or else the object's Tiled name,
                // which the reader hands over as `spawnId`.
                element.padId = properties["id"].asString();
                if (element.padId.empty()) element.padId = element.spawnId;
                element.toPad = properties["to"].asString();
                if (properties.contains("radius")) {
                    const double radius = properties["radius"].asDouble(0.0);
                    if (radius > 0.0) {
                        element.padRadius = radius;
                    } else {
                        contentWarning("[map] teleporter \"%s\" has a radius of %g, which is no "
                                       "size; it keeps the default %g\n",
                                       element.padId.c_str(), radius, kTeleporterArtRadius);
                    }
                }
            }

            element.npcId = properties["npc"].asString();
            if (properties.contains("rarity")) {
                // Lower-cased: Tiled is where an author types "Epic", and the
                // tier table is spelled the way mobs.json spells it.
                const std::string tier = lowerCase(properties["rarity"].asString());
                // A tier it does not know stands at common, which for an NPC
                // is a silently small one: said out loud instead.
                if (tier == "all") {
                    element.npcEveryRarity = true;
                } else if (!tryParseRarity(tier, element.npcRarity)) {
                    element.npcRarity = Rarity::Common;
                    contentWarning("[map] an npc's `rarity` \"%s\" is not a tier; it stands at "
                                   "common\n",
                                   tier.c_str());
                }
            }
        }
        if (element.kind == MapElementKind::Npc && element.npcId.empty()) {
            contentWarning("[map] an npc object names no `npc`; nothing will stand there\n");
            continue;
        }
        elements_.push_back(std::move(element));
    }

    // Every door needs an id: it is how a teleporter aims at one, how a saved
    // preference names one, and how a join request asks for one. Three places
    // an author might have put it, in order, so a map drawn entirely with
    // Tiled's default fields still has working doors:
    //
    //   1. the `spawnId` property, or the object's NAME (tiled_map folds the
    //      name into the property before it gets here);
    //   2. a slug of the door's `label` -- if they typed "Garden" on the
    //      button, the door is `garden`;
    //   3. the MAP's id, which every map has.
    //
    // Only a map with several unnamed doors can now collide, and that shows up
    // as a duplicate id rather than as a door that silently vanished.
    for (MapElement& element : elements_) {
        if (element.kind != MapElementKind::PlayerSpawn) continue;
        if (element.spawnId.empty()) element.spawnId = slugOf(element.label);
        if (element.spawnId.empty()) element.spawnId = id_;
        if (element.spawnId.empty()) {
            contentWarning("[map] a player spawn rectangle has no spawnId; ignored\n");
            continue;
        }
    }
    for (const MapElement& element : elements_) {
        if (element.kind != MapElementKind::PlayerSpawn || element.spawnId.empty()) continue;
        playerSpawns_.push_back(&element);
    }
    // Stable, so `order` breaks ties by map order rather than arbitrarily: two
    // buttons an author left at the default 0 keep the order they were drawn.
    std::stable_sort(playerSpawns_.begin(), playerSpawns_.end(),
                     // Compare player spawns by order.
                     // Callback time O(1), space O(1).
                     [](const MapElement* a, const MapElement* b) { return a->order < b->order; });
}

// Get the player spawn.
// Time O(spawns * bytes), space O(1).
const MapElement* MapData::playerSpawn(const std::string& spawnId) const {
    for (const MapElement* element : playerSpawns_) {
        if (element->spawnId == spawnId) return element;
    }
    return nullptr;
}

// Advance the teleporters.
// Time O(elements + portals), space O(1).
MapData::TeleportStep MapData::stepTeleporters(Vec2 centre, double deltaSeconds, double nowMillis,
                                               TeleporterState& state,
                                               const std::vector<Portal>& portals) const {
    TeleportStep step;
    step.position = centre;

    const bool onCooldown = nowMillis < state.cooldownUntilMillis;
    // The first pad under the flower owns the charge, whether it came from
    // the map or was opened by a player.
    const auto visit = [&](Vec2 at, double scale, int pad, Entity portal) {
        const Vec2 offset = step.position - at;
        const double distSq = offset.lengthSq();
        const double suction = kTeleporterSuctionRadius * scale;
        const double reach = kTeleporterRadius * scale;

        // Suction reads the distance from BEFORE its own pull, and the pull of
        // one pad is carried into the next pad's measurement. Both fall out of
        // the reference walking the list with a running position; between two
        // pads close enough to overlap it is the difference between being
        // dragged onto one and being held between them.
        if (distSq <= suction * suction && !onCooldown) {
            const double dist = std::sqrt(distSq);
            // A flower exactly on the centre has no direction to be pulled in;
            // the reference's `|| 1` keeps the division finite and the offset
            // is zero anyway.
            const double safe = dist > 0.0 ? dist : 1.0;
            const double pull = kTeleporterSuctionForce * (1.0 - safe / suction) * deltaSeconds;
            step.position -= offset / safe * pull;
        }

        if (distSq > reach * reach) return false;

        // The pad a jump put the flower down on does not charge: its clock is
        // held at zero until the flower has left it (see `arriving`).
        if (state.pad != pad || state.portal != portal || state.arriving) {
            state.pad = pad;
            state.portal = portal;
            state.enteredAtMillis = nowMillis;
        }
        // The cooldown blocks the jump but NOT the charge-up: a flower that
        // walks back onto the pad it arrived on still spins, it just does not
        // go anywhere until the five seconds are up.
        if (nowMillis - state.enteredAtMillis >= kTeleporterDwellMillis && !onCooldown) {
            state.cooldownUntilMillis = nowMillis + kTeleporterCooldownMillis;
            state.clearCharge();
            step.fired = pad;
            step.firedPortal = portal;
        }
        return true;
    };

    for (std::size_t i = 0; i < elements_.size(); ++i) {
        const MapElement& element = elements_[i];
        // A pad with no destination map is scenery.
        if (element.kind != MapElementKind::Teleporter || element.targetMap.empty()) continue;
        if (visit(element.centre(), element.padScale(), static_cast<int>(i), NULL_ENTITY)) return step;
    }
    for (const Portal& portal : portals) {
        if (portal.realm == realm_ && visit(portal.position, 1.0, -1, portal.entity)) return step;
    }
    state.clearCharge();
    state.arriving = false;
    return step;
}

// Find the open point.
// Time O(T), space O(S) (including contains() and bodyInsideWall()).
bool MapData::findOpenPoint(const MapElement& area, Rng& rng, const Terrain& terrain, Vec2& out,
                            const std::vector<MobDisc>* mobs) const {
    const double width = area.bounds.w - kSpawnPadding * 2;
    const double height = area.bounds.h - kSpawnPadding * 2;
    if (width <= 0 || height <= 0) return false;

    for (int attempt = 0; attempt < kSpawnAttempts; ++attempt) {
        const Vec2 candidate{area.bounds.x + kSpawnPadding + rng.unit() * width,
                             area.bounds.y + kSpawnPadding + rng.unit() * height};
        // Rejection sampling over the bounding box, so the distribution stays
        // uniform over the outline rather than being biased by however a
        // triangulation happened to cut it up. The padded box is sampled and
        // the OUTLINE is tested, so a point in the corner the polygon does not
        // cover is thrown away like any other unusable candidate.
        if (!area.contains(candidate)) continue;
        // The reference's three-part safety test, in its order: the geometry
        // the body sits in, then the mob it would be sitting inside, then the
        // crowd around it.
        if (bodyInsideWall(terrain, candidate, kPlayerBaseRadius, realm_)) continue;
        if (!clearOfMobs(candidate, mobs)) continue;
        out = candidate;
        return true;
    }
    return false;
}

std::optional<Vec2> MapData::checkpointSpawn(Vec2 origin, const Terrain& terrain,
                                             const std::vector<MobDisc>* mobs) const {
    // The first ground band in map order owns an overlap. A singular hunt
    // overlaid on it is a creature's range, not a different zone.
    const auto groundAt = [&](Vec2 point) {
        return std::find_if(elements_.begin(), elements_.end(), [&](const MapElement& band) {
            return band.isSpawnBand() && !band.singular && band.contains(point);
        });
    };
    const auto source = groundAt(origin);
    if (source == elements_.end() || !source->checkpointLayer) return std::nullopt;

    // An exact match uses the actual exit band, even if the same difficulty
    // also occurs elsewhere. Beyond a checkpoint, use the highest one reached.
    double level = -1;
    for (const MapElement& band : elements_) {
        if (band.checkpoint && !band.singular && band.checkpointLayer == source->checkpointLayer &&
            band.difficulty <= source->difficulty)
            level = std::max(level, band.difficulty);
    }
    if (level < 0) return std::nullopt;
    std::optional<Vec2> nearest;
    for (const MapElement& here : elements_) {
        if (!here.checkpoint || here.singular || here.checkpointLayer != source->checkpointLayer ||
            here.difficulty != level || (source->checkpoint && &here != &*source))
            continue;
        // The next lower difficulty must actually border this zone. A higher
        // number on a remote island (e.g. Jungle's termite nest) is irrelevant.
        const auto outline = clockwiseOutline(here);
        std::optional<Vec2> best;
        double below = -1, bestDistance = std::numeric_limits<double>::infinity();
        for (const MapElement& other : elements_) {
            if (!other.isSpawnBand() || other.singular ||
                other.checkpointLayer != here.checkpointLayer || other.difficulty < 0 ||
                other.difficulty >= here.difficulty || other.difficulty < below)
                continue;
            const auto neighbour = clockwiseOutline(other);
            visitCrossings(outline, neighbour, origin, [&](Vec2 from, Vec2 to, double gap) {
                const Vec2 point = (from + to) * 0.5;
                const double d = distanceSq(point, origin);
                if (other.difficulty == below && d >= bestDistance) return;
                if (!(terrain.clampInside(point, kPlayerBaseRadius, realm_) == point) ||
                    terrain.segmentBlocked(from, to, realm_) ||
                    bodyInsideWall(terrain, point, kPlayerBaseRadius, realm_))
                    return;
                // Only bridge unmarked ground. A narrow third zone between the
                // outlines is an intervening neighbour, even when it is walkable.
                if (gap > kEdgeEpsilon) {
                    const int steps = static_cast<int>(std::ceil(gap / kPlayerBaseRadius));
                    for (int i = 0; i < steps; ++i) {
                        const Vec2 at = from + (to - from) * ((i + 0.5) / steps);
                        if (groundAt(at) != elements_.end()) return;
                    }
                }

                // A crowd can close a crossing, but cannot change which
                // difficulty is immediately below this one.
                if (other.difficulty > below) {
                    below = other.difficulty;
                    bestDistance = std::numeric_limits<double>::infinity();
                    best.reset();
                }
                if (!clearOfMobs(point, mobs)) return;
                bestDistance = d;
                best = point;
            });
        }
        if (best && (!nearest || bestDistance < distanceSq(*nearest, origin))) nearest = best;
    }
    return nearest;
}

// Get the default spawn.
// Time O(n + T), space O(elements + S) (amortized).
Vec2 MapData::defaultSpawn(Rng& rng, const Terrain& terrain, const std::vector<MobDisc>* mobs) const {
    // The map's own front door first: the first player spawn rectangle in
    // button order is what a player who picked nothing gets, and it is
    // authored rather than inferred -- which is the whole point of the layer.
    Vec2 spawn;
    for (const MapElement* point : playerSpawns_) {
        if (findOpenPoint(*point, rng, terrain, spawn, mobs)) return spawn;
    }

    // No spawn rectangle would take anyone. A BEGINNER band is the next best
    // guess: ground the map calls safe -- a difficulty below the first one that
    // can roll a mob a fresh flower cannot fight (kDangerousGroundDifficulty)
    // -- even if nobody drew a door onto it.
    std::vector<const MapElement*> common;
    for (const MapElement& element : elements_) {
        if (!element.isSpawnBand()) continue;
        if (isDangerousGround(element.difficulty)) continue;
        common.push_back(&element);
    }
    for (std::size_t i = common.size(); i > 1; --i) {
        std::swap(common[i - 1], common[rng.below(static_cast<std::uint32_t>(i))]);
    }
    for (const MapElement* zone : common) {
        if (findOpenPoint(*zone, rng, terrain, spawn, mobs)) return spawn;
    }

    // Every candidate inside every door and every beginner band was solid or
    // crowded. The first door is still where the author meant people to
    // arrive, so the search starts from it -- but it starts, rather than
    // stopping there: see openGroundNear().
    if (!playerSpawns_.empty()) {
        return openGroundNear(terrain, realm_, rng, playerSpawns_.front()->bounds);
    }
    if (!common.empty()) return openGroundNear(terrain, realm_, rng, common.front()->bounds);
    const Rect bounds = terrain.realmBounds(realm_);
    return terrain.findOpenSpawn(rng, {bounds.x + bounds.w * 0.5, bounds.y + bounds.h * 0.5}, 600.0,
                                 realm_);
}

// Spawn in element.
// Time O(T), space O(S) (including findOpenPoint()).
bool MapData::spawnInElement(const MapElement& element, Rng& rng, const Terrain& terrain, Vec2& out,
                             const std::vector<MobDisc>* mobs) const {
    return findOpenPoint(element, rng, terrain, out, mobs);
}

// Look up the spawn at the given position.
// Time O(T), space O(S) (including playerSpawn() and findOpenPoint()).
bool MapData::spawnAt(const std::string& spawnId, Rng& rng, const Terrain& terrain, Vec2& out,
                      const std::vector<MobDisc>* mobs) const {
    const MapElement* point = playerSpawn(spawnId);
    if (point == nullptr) return false;
    if (findOpenPoint(*point, rng, terrain, out, mobs)) return true;
    // The rectangle exists but nothing inside it was clear. Its centre is
    // still where the author meant people to arrive, so that is where the
    // search for standable ground starts -- on a map that is mostly wall the
    // centre itself is often solid, and a body started inside a block is one
    // the movement step cannot reliably push out.
    out = openGroundNear(terrain, realm_, rng, point->bounds);
    return true;
}

// Look up the spread at the given position.
// Time O(bytes * points + T), space O(bytes + points + S) (amortized).
bool MapData::spreadAt(const std::string& spawnId, int count, Rng& rng, const Terrain& terrain,
                       std::vector<Vec2>& out) const {
    const MapElement* point = playerSpawn(spawnId);
    if (point == nullptr) return false;
    std::vector<Vec2> chosen;
    for (int i = 0; i < count; ++i) {
        Vec2 best;
        double bestGapSq = -1.0;
        for (int c = 0; c < kSpreadCandidates; ++c) {
            Vec2 candidate;
            if (!findOpenPoint(*point, rng, terrain, candidate, nullptr)) break;
            double gapSq = std::numeric_limits<double>::infinity();
            for (const Vec2& placed : chosen)
                gapSq = std::min(gapSq, distanceSq(candidate, placed));
            if (gapSq > bestGapSq) {
                best = candidate;
                bestGapSq = gapSq;
            }
        }
        // Nothing in the shape was open: the same fallback spawnAt() takes.
        if (bestGapSq < 0.0) best = openGroundNear(terrain, realm_, rng, point->bounds);
        chosen.push_back(best);
    }
    out.insert(out.end(), chosen.begin(), chosen.end());
    return true;
}

// ---------------------------------------------------------------------------
// WorldMaps
// ---------------------------------------------------------------------------

// Adopt the single.
// Time O(maps + T), space O(S) (including setId() and index()).
void WorldMaps::adoptSingle(MapData map) {
    maps_.clear();
    if (map.id().empty()) map.setId("world");
    maps_.push_back(std::move(map));
    index();
}

// Adopt the maps.
// Time O(maps * bytes + T), space O(bytes + S) (including setId() and index()).
void WorldMaps::adoptMaps(std::vector<MapData> maps) {
    maps_ = std::move(maps);
    for (std::size_t i = 0; i < maps_.size(); ++i) {
        if (maps_[i].id().empty()) maps_[i].setId(i == 0 ? "world" : "map_" + std::to_string(i));
    }
    index();
}

// Load the world maps.
// Time O(files + maps + T), space O(maps + S) (including parsing and collision data).
bool WorldMaps::load(const std::string& dataDir, Terrain* terrain, std::string& errorOut, MapArt art) {
    maps_.clear();
    realmById_.clear();
    spawnChoices_.clear();
    warnings_.clear();

    // The manifest, which is required (below). Its ORDER is the realm order,
    // and that is why the set is not discovered by scanning the directory: a
    // client and a server that sorted the same files differently would
    // disagree about which realm is which map, and a player would arrive in
    // the wrong world.
    std::vector<std::string> files;
    // Per entry: what to bake when it is a generated map rather than a file
    // (shared/game/generated_map.h), keyed by the name it stands in `files`
    // under -- `<id>.tmj`, the file it would have been.
    std::vector<std::pair<std::string, GeneratedMapSpec>> generated;
    // How many realms each file is loaded into: 1, or the entry's `copies`.
    std::vector<int> copies;
    // Whether the entry also loads a prestige twin (`"prestige": true`).
    std::vector<bool> prestigeTwins;
    Json manifest;
    std::string manifestError;
    std::string manifestText;
    if (readFile(dataDir + "/maps.json", manifestText)) {
        if (!Json::parse(manifestText, manifest, manifestError)) {
            errorOut = dataDir + "/maps.json did not parse: " + manifestError;
            return false;
        }
        for (const Json& entry : manifest["maps"].items()) {
            if (isGeneratedMapEntry(entry)) {
                GeneratedMapSpec spec;
                std::string specError;
                if (!parseGeneratedMapEntry(entry, spec, specError)) {
                    errorOut = dataDir + "/maps.json: " + specError;
                    return false;
                }
                files.push_back(spec.id + ".tmj");
                generated.emplace_back(files.back(), std::move(spec));
            } else {
                files.push_back(entry.isObject() ? entry["file"].asString() : entry.asString());
            }
            // An instanced map -- a dungeon a party enters privately -- is one
            // file loaded into several realms. The copies sit together in the
            // manifest's order, so a client and a server that read the same
            // manifest still agree on which realm is which.
            int count = 1;
            if (entry.isObject() && entry.contains("copies")) {
                count = entry["copies"].asInt(0);
                if (count < 1) {
                    errorOut =
                        dataDir + "/maps.json: " + files.back() + " asks for fewer than one copy";
                    return false;
                }
            }
            copies.push_back(count);
            // A prestige twin (shared/game/prestige.h) is a whole second
            // world, which an instanced dungeon is not: its brood takes its
            // tier from the mob the party walked in through.
            const bool prestige = entry.isObject() && entry["prestige"].asBool(false);
            if (prestige && count != 1) {
                errorOut = dataDir + "/maps.json: " + files.back() +
                           " is loaded as copies and cannot also have a prestige twin";
                return false;
            }
            prestigeTwins.push_back(prestige);
        }
        if (files.empty()) {
            errorOut = dataDir + "/maps.json names no maps";
            return false;
        }
    } else {
        // The manifest is not optional. It is the only thing that says which
        // realm is which map, and a directory without one is a staging bug
        // rather than a shape to guess at -- guessing is what let a server
        // boot with a realm missing.
        errorOut = dataDir + "/maps.json is missing; it is what names the maps";
        return false;
    }

    // One realm per COPY, not per entry.
    std::vector<std::string> slots;
    std::vector<int> copyOf;
    for (std::size_t i = 0; i < files.size(); ++i) {
        for (int k = 0; k < copies[i]; ++k) {
            slots.push_back(files[i]);
            copyOf.push_back(k);
        }
    }
    // Then the prestige twin of every entry that asks for one, after ALL of
    // the manifest's own realms, so turning prestige on renumbered nothing
    // that was already there. Marked with copyOf -1.
    for (std::size_t i = 0; i < files.size(); ++i) {
        if (!prestigeTwins[i]) continue;
        slots.push_back(files[i]);
        copyOf.push_back(-1);
    }
    if (static_cast<int>(slots.size()) > kMaxWorldMaps) {
        errorOut = "the manifest names " + std::to_string(slots.size()) +
                   " maps, copies included; at most " + std::to_string(kMaxWorldMaps) +
                   " can be loaded at once";
        return false;
    }

    maps_.resize(slots.size());
    // Each FILE is read once, however many realms it fills -- the dungeon's
    // copies, a map and its prestige twin -- and both halves of a realm, its
    // walls and its annotations, install from that one read. A read per half
    // per slot was most of a server's boot. Realms are independent of each
    // other, so going file by file changes only the order the load report
    // prints in, and one file is held at a time, as it always was: a boot on
    // a box with no memory to spare depends on that.
    std::vector<bool> done(slots.size(), false);
    for (std::size_t first = 0; first < slots.size(); ++first) {
        if (done[first]) continue;
        // A manifest entry is a file name beside the manifest; one that
        // already holds a '/' is taken as the path it is.
        const std::string path =
            slots[first].find('/') == std::string::npos ? dataDir + "/" + slots[first] : slots[first];
        // A file that does not read leaves `file` null, and the loaders below
        // then read it for themselves, failing with the reason as they always
        // have.
        TiledMap read;
        std::string readError;
        const GeneratedMapSpec* bake = nullptr;
        for (const auto& entry : generated)
            if (entry.first == slots[first]) bake = &entry.second;
        const TiledMap* file = nullptr;
        std::shared_ptr<GeneratedWorld> world;
        if (bake != nullptr) {
            // No file at all. The world bakes its ground chunk by chunk as it
            // is walked; what loads here is its door and its name, and a world
            // that cannot start is as fatal as a map that will not read.
            world = GeneratedWorld::create(*bake, dataDir, readError);
            if (!world || !read.load(generatedRealmDocument(*bake, world->door()), path, readError)) {
                errorOut = dataDir + "/maps.json: " + readError;
                return false;
            }
            file = &read;
        } else if (read.load(path, readError)) {
            file = &read;
        }
        for (std::size_t i = first; i < slots.size(); ++i) {
            if (done[i] || slots[i] != slots[first]) continue;
            done[i] = true;
            const Realm realm = worldRealm(static_cast<int>(i));
            if (terrain != nullptr && world) {
                terrain->setEndlessWorld(realm, world);
            } else if (terrain != nullptr &&
                       !(file != nullptr ? terrain->loadTiledMap(*file, path, errorOut, realm)
                                         : terrain->loadTiledMap(path, errorOut, realm))) {
                return false;
            }
            const std::string stem = stemOf(slots[i]);
            const bool twin = copyOf[i] < 0;
            // The first copy keeps the plain stem, so a teleporter or an admin
            // naming the map still finds one; the rest are numbered from 2. A
            // twin loads under the plain stem too, so every default the loader
            // derives from the id -- the biome, the mob group, an unnamed
            // door's spawn id -- comes out the same as the plain map's, and is
            // renamed once it is in.
            maps_[i].setId(copyOf[i] <= 0 ? stem : stem + "#" + std::to_string(copyOf[i] + 1));
            maps_[i].setTemplateId(stem);
            std::string annotationError;
            if (!(file != nullptr ? maps_[i].loadTiled(*file, path, annotationError, realm, art)
                                  : maps_[i].loadTiled(path, annotationError, realm, art))) {
                // The annotation layer is optional: a map without one still
                // has walls and can be walked around. Losing it silently is
                // what is not acceptable.
                warnings_.push_back(path + ": " + annotationError +
                                    "; this map has no spawns or teleporters");
            }
            if (world) maps_[i].setEndless(world);
            if (twin) {
                MapData& map = maps_[i];
                map.prestige_ = true;
                map.setId(kPrestigeMapPrefix + stem);
                map.displayName_ = std::string(kPrestigeLabel) + " " +
                                   (map.displayName_.empty() ? titleCase(stem) : map.displayName_);
            }
        }
    }

    // The Custom mode's ground: the same generator, seeded off the manifest's
    // first generated realm (so the content hash covers it, as it covers that
    // seed) but to a world of its own, bounded to kCustomReachTiles. A
    // manifest with no generated realm leaves the mode without ground.
    customWorld_.reset();
    std::string customError;
    if (!generated.empty()) {
        GeneratedMapSpec spec;
        spec.id = kCustomSpawnChoice;
        spec.seed = "FLOWRIX2";
        customWorld_ = GeneratedWorld::create(spec, dataDir, customError);
        if (customWorld_ && terrain != nullptr) {
            terrain->setEndlessWorld(kCustomRealm, customWorld_, kCustomReachTiles);
        }
    }

    index();
    // After index(), which starts the list afresh.
    if (!customError.empty()) warnings_.push_back("the Custom mode's ground: " + customError);
    return true;
}

// Look up the entry for the realm.
// Time O(1), space O(1).
const MapData* WorldMaps::forRealm(Realm realm) const {
    const int slot = worldMapSlot(realm);
    if (slot < 0 || slot >= static_cast<int>(maps_.size())) return nullptr;
    return &maps_[static_cast<std::size_t>(slot)];
}

// Look up the entry for the realm.
// Time O(1), space O(1).
MapData* WorldMaps::forRealm(Realm realm) {
    const int slot = worldMapSlot(realm);
    if (slot < 0 || slot >= static_cast<int>(maps_.size())) return nullptr;
    return &maps_[static_cast<std::size_t>(slot)];
}

// Get the realm of ID.
// Time O(bytes), space O(1) (expected).
Realm WorldMaps::realmOfId(const std::string& mapId, bool& found) const {
    const auto realm = realmById_.find(mapId);
    found = realm != realmById_.end();
    return found ? realm->second : Realm::Overworld;
}

// Get the copies.
// Time O(maps * bytes), space O(maps) (amortized).
std::vector<Realm> WorldMaps::copiesOf(const std::string& templateId) const {
    std::vector<Realm> out;
    for (std::size_t i = 0; i < maps_.size(); ++i) {
        // A twin is the same file but not an instance of the same place: it
        // is a world of its own, never a dungeon slot to hand a party.
        if (maps_[i].prestige()) continue;
        if (maps_[i].templateId() == templateId) out.push_back(worldRealm(static_cast<int>(i)));
    }
    return out;
}

// Get the prestige realm.
// Time O(1), space O(1).
Realm WorldMaps::prestigeRealm(Realm plain, bool& found) const {
    const int slot = worldMapSlot(plain);
    found = slot >= 0 && slot < static_cast<int>(twinSlot_.size()) &&
            twinSlot_[static_cast<std::size_t>(slot)] >= 0;
    return found ? worldRealm(twinSlot_[static_cast<std::size_t>(slot)]) : plain;
}

// Check for a prestige.
// Time O(1), space O(1).
bool WorldMaps::isPrestige(Realm realm) const {
    const MapData* map = forRealm(realm);
    return map != nullptr && map->prestige();
}

// Retarget the prestige pads.
// Time O(maps + elements * keyBytes + T), space O(S) (including pad updates).
void WorldMaps::retargetPrestigePads() {
    for (MapData& map : maps_) {
        if (!map.prestige()) continue;
        for (MapElement& pad : map.elements_) {
            if (pad.kind != MapElementKind::Teleporter || pad.targetMap.empty()) continue;
            bool found = false;
            const Realm plain = realmOfId(pad.targetMap, found);
            if (!found) continue;
            const Realm twin = prestigeRealm(plain, found);
            if (found) pad.targetMap = forRealm(twin)->id();
        }
    }
}

// Look up the index in the world maps.
// Time O(maps + elements + doors + T), space O(maps + elements + S) (including link construction).
void WorldMaps::index() {
    spawnChoices_.clear();
    doors_.clear();

    // Joining a prestige map uses its plain map's doors. Count every plain
    // door, even hidden ones, so pads and admin commands agree on which
    // spawn IDs need a map prefix.
    realmById_.clear();
    std::unordered_map<std::string, int> twins;
    std::unordered_map<std::string, int> idCounts;
    for (std::size_t i = 0; i < maps_.size(); ++i) {
        const auto& map = maps_[i];
        realmById_.emplace(map.id(), worldRealm(static_cast<int>(i)));
        if (map.prestige()) {
            twins[stripPrestigePrefix(map.id())] = static_cast<int>(i);
            continue;
        }
        for (const auto* spawn : map.playerSpawns())
            ++idCounts[spawn->spawnId];
    }

    twinSlot_.assign(maps_.size(), -1);
    for (std::size_t slot = 0; slot < maps_.size(); ++slot) {
        const MapData& map = maps_[slot];
        if (map.prestige()) continue;
        const auto twin = twins.find(map.id());
        if (twin != twins.end()) twinSlot_[slot] = twin->second;
        for (const MapElement* point : map.playerSpawns()) {
            const bool unique = idCounts.at(point->spawnId) == 1;
            SpawnChoice choice;
            choice.id = unique ? point->spawnId : map.id() + ":" + point->spawnId;
            choice.label = point->label.empty() ? titleCase(point->spawnId) : point->label;
            choice.color = point->color;
            choice.realm = worldRealm(static_cast<int>(slot));
            choice.backdrop = point->backdrop.empty() ? point->spawnId : point->backdrop;
            // The map's own biome already defaults to its id, so a door that
            // says nothing lands in its map's tab.
            choice.biome = point->biome.empty() ? map.biome() : point->biome;
            // playerSpawns() points directly into the map's element array.
            choice.element = static_cast<int>(point - map.elements().data());
            choice.pickable = point->pickable;
            // Sublevel doors are arrival points, not buttons: every door is a
            // door, only the pickable ones are choices.
            if (choice.pickable) spawnChoices_.push_back(choice);
            doors_.push_back(std::move(choice));
        }
    }

    const auto arrivals = linkPads();
    retargetPrestigePads();

    // Teleporters are checked HERE, once, rather than when a player stands on
    // one: a pad aimed at a map nobody staged is a map bug, and the moment to
    // find out is when the server starts, not when somebody falls through it.
    for (const MapData& map : maps_) {
        for (const MapElement& element : map.elements()) {
            if (element.kind != MapElementKind::Teleporter) continue;
            const std::string where = "[" + map.id() + "] teleporter at (" +
                                      std::to_string(static_cast<long>(element.centre().x)) + ", " +
                                      std::to_string(static_cast<long>(element.centre().y)) + ")";
            if (element.targetMap.empty()) {
                // A broken `to` was reported by linkPads; a pad that is only
                // ever arrived at is an exit, not a mistake.
                const bool arrivedAt = arrivals.count(&element) != 0;
                if (element.toPad.empty() && !arrivedAt) {
                    warnings_.push_back(where + " names no `to` and no targetMap; it leads nowhere");
                }
                continue;
            }
            bool found = false;
            const Realm target = realmOfId(element.targetMap, found);
            if (!found) {
                warnings_.push_back(where + " leads to map \"" + element.targetMap +
                                    "\", which is not staged");
                continue;
            }
            const MapData* destination = forRealm(target);
            if (destination != nullptr && !element.targetSpawn.empty() &&
                destination->playerSpawn(element.targetSpawn) == nullptr) {
                warnings_.push_back(where + " arrives at spawn point \"" + element.targetSpawn +
                                    "\", which map \"" + element.targetMap + "\" does not define");
            }
        }
    }
}

// Link the pads.
// Time O(maps + elements + T), space O(pads + S) (including destination lookup).
std::unordered_set<const MapElement*> WorldMaps::linkPads() {
    struct Pad {
        const MapData* map;
        const MapElement* element;
    };
    using Index = std::unordered_map<std::string, std::vector<Pad>>;
    std::vector<Index> local(maps_.size());
    Index global;
    for (std::size_t i = 0; i < maps_.size(); ++i) {
        const auto& map = maps_[i];
        for (const auto& pad : map.elements()) {
            if (pad.kind != MapElementKind::Teleporter) continue;
            local[i][pad.padId].push_back({&map, &pad});
            // A dungeon copy can link internally but never competes with
            // the original for a link from another map.
            if (map.id() == map.templateId()) global[pad.padId].push_back({&map, &pad});
        }
    }

    std::unordered_set<const MapElement*> arrivals;
    for (std::size_t from = 0; from < maps_.size(); ++from) {
        for (MapElement& pad : maps_[from].elements_) {
            if (pad.kind != MapElementKind::Teleporter || pad.toPad.empty()) continue;
            // An explicit `targetMap` is the older way of saying where a pad
            // goes, and the author wrote it on purpose.
            if (!pad.targetMap.empty()) continue;

            // `<map id>:<pad id>` names one map; a bare id is looked for on the
            // pad's own map first -- so a dungeon copy's pads pair within the
            // copy -- and then on every map in load order, which puts a copied
            // map's first copy ahead of the rest.
            std::string wantMap;
            std::string wantPad = pad.toPad;
            const std::size_t colon = wantPad.find(':');
            if (colon != std::string::npos) {
                wantMap = wantPad.substr(0, colon);
                wantPad = wantPad.substr(colon + 1);
            }
            const MapData* targetMap = nullptr;
            const MapElement* target = nullptr;
            int matches = 0;
            // Find a destination for the teleporter pad.
            // Callback time O(candidates * bytes), space O(1).
            const auto search = [&](const Index& index) {
                const auto candidates = index.find(wantPad);
                if (candidates == index.end()) return;
                for (const Pad& other : candidates->second) {
                    if (other.element == &pad) continue;
                    if (!wantMap.empty() && other.map->id() != wantMap) continue;
                    if (!target) {
                        targetMap = other.map;
                        target = other.element;
                    }
                    ++matches;
                }
            };
            search(local[from]);
            if (!target) search(global);

            const std::string where = "[" + maps_[from].id() + "] teleporter \"" + pad.padId +
                                      "\" at (" + std::to_string(static_cast<long>(pad.centre().x)) +
                                      ", " + std::to_string(static_cast<long>(pad.centre().y)) + ")";
            if (target == nullptr) {
                warnings_.push_back(where + " leads to pad \"" + pad.toPad +
                                    "\", which no staged map defines; it leads nowhere");
                continue;
            }
            if (matches > 1) {
                warnings_.push_back(
                    where + " leads to pad \"" + pad.toPad + "\", which " + std::to_string(matches) +
                    " pads are called; it goes to the one in \"" + targetMap->id() + "\"");
            }
            pad.targetMap = targetMap->id();
            pad.teleportTo = target->centre();
            pad.hasTeleportTo = true;
            arrivals.insert(target);
        }
    }
    return arrivals;
}

namespace {

// Find the door.
// Time O(entries * bytes), space O(1).
const SpawnChoice* findDoor(const std::vector<SpawnChoice>& list, const std::string& id) {
    for (const SpawnChoice& entry : list) {
        if (entry.id == id) return &entry;
    }
    // A bare spawn id when the choice was qualified, so a client that stored
    // `entrance` before a second map claimed the name still reaches one.
    for (const SpawnChoice& entry : list) {
        const std::size_t colon = entry.id.find(':');
        if (colon != std::string::npos && entry.id.compare(colon + 1, std::string::npos, id) == 0) {
            return &entry;
        }
    }
    return nullptr;
}

} // namespace

// Check the selected option.
// Time O(entries * bytes), space O(1).
const SpawnChoice* WorldMaps::choice(const std::string& id) const {
    return findDoor(spawnChoices_, id);
}

// Look up the door.
// Time O(entries * bytes), space O(1).
const SpawnChoice* WorldMaps::door(const std::string& id) const {
    return findDoor(doors_, id);
}

// Resolve the teleporter.
// Time O(T), space O(S) (including realmOfId() and spawnAt()).
bool WorldMaps::resolveTeleporter(const MapElement& pad, Rng& rng, const Terrain& terrain,
                                  Destination& out, const std::vector<MobDisc>* mobs) const {
    bool found = false;
    const Realm target = realmOfId(pad.targetMap, found);
    if (!found) return false;
    const MapData* destination = forRealm(target);
    if (destination == nullptr) return false;

    out.realm = target;
    if (!pad.targetSpawn.empty() &&
        destination->spawnAt(pad.targetSpawn, rng, terrain, out.position, mobs)) {
        return true;
    }
    if (pad.hasTeleportTo) {
        // An explicit point, resolved out of whatever it landed in: the pad
        // author picked a coordinate, not a tile, and the map may have grown a
        // wall there since.
        out.position = terrain.resolveCircle(pad.teleportTo, kPlayerBaseRadius, target);
        return true;
    }
    out.position = destination->defaultSpawn(rng, terrain, mobs);
    return true;
}

} // namespace flix
