// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/game/creation.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>

#include "shared/core/file.h"
#include "shared/core/text.h"
#include "shared/game/rarity.h"

namespace flix {

namespace {

/// The studio board's body radius, which renderSkinShapes scales an authored
/// skin onto and creationSvg's viewBox is cut to.
constexpr double kBodyRadius = 25.0;

/// A mob's XP per tier over its common XP, common through eternal: the ladder
/// most of mobs.json writes out (a bee's, a ladybug's). The loader derives
/// apex from eternal.
constexpr double kXpLadder[] = {1, 3, 30, 270, 1400, 32000, 150000, 1200000, 6800000};

/// A number as an SVG or JSON-ready token: at most four decimals, none when
/// it is whole, never "-0".
/// Get the number.
/// Time O(iterations + bytes), space O(bytes).
std::string num(double v) {
    if (!std::isfinite(v)) v = 0;
    double r = std::round(v * 10000.0) / 10000.0;
    if (r == 0) r = 0; // -0 -> 0
    char buf[48];
    std::snprintf(buf, sizeof buf, "%.4f", r);
    std::string s = buf;
    while (!s.empty() && s.back() == '0')
        s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

/// Rounded as a designer would write the figure, so an export does not carry
/// a stepper's 0.30000000000000004.
/// Clean up the input text.
/// Time O(1), space O(1).
double tidy(double v) {
    return std::round(v * 1000.0) / 1000.0;
}

/// The design's own extra keys (CreationStats::entry, already sanitised) over
/// what the studio derived: the JSON editor's word is the last.
/// Get the lay entry.
/// Time O(n log n), space O(bytes + depth).
void layEntryOver(Json& out, const std::string& entry) {
    if (entry.empty()) return;
    Json extra;
    std::string error;
    if (!Json::parse(entry, extra, error) || !extra.isObject()) return;
    for (const std::string& key : extra.keys())
        out[key] = extra[key];
}

/// One drop row as data/mob_drops.json writes it: the six fields every row
/// has, and the bonus options only where they are set.
/// Drop the row.
/// Time O(log fields + bytes), space O(bytes).
Json dropRow(const CreationDrop& drop) {
    Json row = Json::object();
    row["type"] = "petal";
    row["itemType"] = drop.petal;
    row["rarity"] = rarityName(drop.rarity);
    row["probability"] = drop.chance;
    row["minQuantity"] = drop.minQuantity;
    row["maxQuantity"] = drop.maxQuantity;
    if (drop.bonus) row["bonus"] = true;
    if (drop.minMobRarity != Rarity::Common) row["minMobRarity"] = rarityName(drop.minMobRarity);
    if (drop.bonus && drop.maxMobRarity != kTopLadderRarity) {
        row["maxMobRarity"] = rarityName(drop.maxMobRarity);
    }
    if (drop.sameTier) row["sameTier"] = true;
    if (drop.fixedRarity) row["fixedRarity"] = true;
    return row;
}

/// The renderer's fallback for a zero radius.
/// Substitute one for a missing value.
/// Time O(1), space O(1).
double orOne(double v) {
    return v != 0 ? v : 1.0;
}

// Append the shape.
// Time O(points * bytes + T), space O(bytes + S) (including skinGradientMid() and num()).
void appendShape(std::string& out, const SkinShape& s) {
    const bool line = s.t == SkinShapeType::Line;
    std::string paint;
    // The game's SVG reader has no gradients, so a gradient exports as the
    // colour halfway along it.
    paint += " fill=\"" + (line || s.fill.empty() ? std::string("none") : skinGradientMid(s)) + "\"";
    if (!s.stroke.empty() && s.sw > 0) {
        paint += " stroke=\"" + s.stroke + "\" stroke-width=\"" + num(s.sw) +
                 "\" stroke-linejoin=\"round\" stroke-linecap=\"round\"";
    }
    // The renderer moves the origin onto (x, y) and turns it there; every
    // element below is drawn about that origin, as it is.
    std::string transform = "translate(" + num(s.x) + " " + num(s.y) + ")";
    if (s.rot != 0) transform += " rotate(" + num(s.rot) + ")";
    out += "<g transform=\"" + transform + "\">";
    switch (s.t) {
        case SkinShapeType::Circle:
            out += "<circle r=\"" + num(orOne(s.r)) + "\"" + paint + "/>";
            break;
        case SkinShapeType::Ellipse:
            out += "<ellipse rx=\"" + num(orOne(s.rx)) + "\" ry=\"" + num(orOne(s.ry)) + "\"" + paint +
                   "/>";
            break;
        case SkinShapeType::Rect: {
            const double rx = orOne(s.rx), ry = orOne(s.ry);
            out += "<rect x=\"" + num(-rx) + "\" y=\"" + num(-ry) + "\" width=\"" + num(rx * 2) +
                   "\" height=\"" + num(ry * 2) + "\"" + paint + "/>";
            break;
        }
        case SkinShapeType::Line:
            // The endpoint is absolute local space, as the renderer has it.
            out += "<line x1=\"0\" y1=\"0\" x2=\"" + num(s.x2 - s.x) + "\" y2=\"" + num(s.y2 - s.y) +
                   "\"" + paint + "/>";
            break;
        case SkinShapeType::Curve:
            // Filled, an open path closes on its chord in SVG exactly as the
            // canvas closes it: the blob the board shows.
            out += "<path d=\"M0 0C" + num(s.cx1 - s.x) + " " + num(s.cy1 - s.y) + " " +
                   num(s.cx2 - s.x) + " " + num(s.cy2 - s.y) + " " + num(s.x2 - s.x) + " " +
                   num(s.y2 - s.y) + "\"" + paint + "/>";
            break;
        case SkinShapeType::Polygon: {
            if (s.points.size() < 6) break;
            std::string points;
            for (std::size_t i = 0; i + 1 < s.points.size(); i += 2) {
                if (i) points += " ";
                points += num(s.points[i]) + "," + num(s.points[i + 1]);
            }
            out += "<polygon points=\"" + points + "\"" + paint + "/>";
            break;
        }
    }
    out += "</g>";
}

/// What a petal costs in the shop at common: a figure that grows with what it
/// does, never under the cheapest petal's ten stars.
/// Get the petal price.
/// Time O(1), space O(1).
double petalPrice(const CreationStats& s) {
    return std::max(10.0, std::round(10.0 + (s.damage + s.health) * 0.25 * s.count));
}

} // namespace

// Get the creation ID.
// Time O(bytes), space O(bytes).
std::string creationId(const std::string& name) {
    std::string out;
    bool gap = false;
    for (const char raw : name) {
        const char c = lowerCase(raw);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            if (gap && !out.empty()) out += '_';
            gap = false;
            out += c;
        } else {
            gap = true;
        }
    }
    return out;
}

// Get the creation SVG.
// Time O(shapes + bytes + T), space O(bytes + S) (including num() and appendShape()).
std::string creationSvg(const std::vector<SkinShape>& shapes) {
    const std::string side = num(kBodyRadius * 2);
    const std::string origin = num(-kBodyRadius);
    std::string out = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"32\" height=\"32\" "
                      "viewBox=\"" +
                      origin + " " + origin + " " + side + " " + side + "\" fill=\"none\">";
    for (const SkinShape& shape : shapes)
        appendShape(out, shape);
    out += "</svg>";
    return out;
}

// Get the creation color.
// Time O(shapes * bytes), space O(bytes).
std::string creationColor(const std::vector<SkinShape>& shapes) {
    for (const SkinShape& s : shapes) {
        if (s.t != SkinShapeType::Line && isSkinHexColor(s.fill)) return lowerCase(s.fill);
        if (isSkinHexColor(s.stroke)) return lowerCase(s.stroke);
    }
    return "#ffffff";
}

// Get the creation entry.
// Time O(log fields + bytes + T), space O(bytes + S).
Json creationEntry(SkinKind kind, const std::string& name, const std::vector<SkinShape>& shapes,
                   const CreationStats& raw) {
    const CreationStats s = sanitizeCreationStats(kind, raw);
    const std::string color = creationColor(shapes);
    Json out = Json::object();
    out["name"] = sanitizeSkinName(name);
    out["damage"] = tidy(s.damage);
    out["health"] = tidy(s.health);
    out["size"] = tidy(s.size);
    if (kind == SkinKind::Mob) {
        out["speed"] = tidy(s.speed);
        // A mob that moves chases at the speed most of the file's do.
        if (s.speed > 0) out["chase_speed"] = 0.975;
        out["cooldown"] = 2000;
        Json xp = Json::object();
        for (std::size_t i = 0; i < std::size(kXpLadder); ++i) {
            xp[kRarityNames[i]] = tidy(s.xp * kXpLadder[i]);
        }
        out["xp"] = std::move(xp);
        out["description"] = s.description;
        out["color"] = color;
        out["image"] = creationSvg(shapes);
        out["ai_type"] = creationAiName(s.ai);
        out["range"] = s.ai == CreationAi::Hostile ? 300 : 100;
        if (!s.group.empty()) {
            Json groups = Json::array();
            groups.push(Json(s.group));
            out["groups"] = std::move(groups);
        }
        layEntryOver(out, s.entry);
        return out;
    }
    out["cooldown"] = tidy(s.reloadSeconds * 1000.0);
    out["price"] = petalPrice(s);
    out["description"] = s.description;
    out["color"] = color;
    out["count"] = s.count;
    out["image"] = creationSvg(shapes);
    layEntryOver(out, s.entry);
    return out;
}

// Get the creation drop entry.
// Time O(drops + log fields + T), space O(S).
Json creationDropEntry(const CreationStats& raw) {
    const CreationStats s = sanitizeCreationStats(SkinKind::Mob, raw);
    if (s.drops.empty()) return Json();
    Json rows = Json::array();
    for (const CreationDrop& drop : s.drops)
        rows.push(dropRow(drop));
    Json out = Json::object();
    out["drops"] = std::move(rows);
    return out;
}

// Format the creation export text.
// Time O(log fields + bytes^2 + T), space O(bytes + S).
std::string creationExportText(SkinKind kind, const std::string& name,
                               const std::vector<SkinShape>& shapes, const CreationStats& stats) {
    Json doc = Json::object();
    const std::string id = creationId(name);
    doc[id.empty() ? std::string(skinKindName(kind)) : id] = creationEntry(kind, name, shapes, stats);
    // The document's own braces off: what is left is the one member, indented
    // as the data files are, ready to sit between two of theirs.
    std::string text = doc.dump(4);
    const std::size_t open = text.find('{');
    const std::size_t close = text.rfind('}');
    if (open == std::string::npos || close == std::string::npos || close <= open) return text;
    text = text.substr(open + 1, close - open - 1);
    while (!text.empty() && (text.front() == '\n' || text.front() == '\r'))
        text.erase(0, 1);
    while (!text.empty() && (text.back() == '\n' || text.back() == ' '))
        text.pop_back();
    return text;
}

// Get the creation ID refusal.
// Time O(bytes), space O(bytes).
std::string creationIdRefusal(SkinKind kind, const std::string& id) {
    const char* noun = kind == SkinKind::Mob ? "mob" : "petal";
    if (id.empty()) return std::string("Give the ") + noun + " a name with letters or digits in it.";
    // Check the end of the input.
    // Callback time O(bytes), space O(bytes).
    const auto ends = [&](const char* suffix) {
        const std::string tail = suffix;
        return id.size() >= tail.size() && id.compare(id.size() - tail.size(), tail.size(), tail) == 0;
    };
    // Check for the expected prefix.
    // Callback time O(bytes), space O(1).
    const auto starts = [&](const char* prefix) { return id.rfind(prefix, 0) == 0; };
    if (ends("_egg") || ends("_pet") || ends("_body")) {
        return std::string("A ") + noun +
               "'s name can't end in \"egg\", \"pet\" or \"body\": "
               "the game gives those names a meaning of their own.";
    }
    if (starts("magic_") || starts("glitch_")) {
        return std::string("A ") + noun +
               "'s name can't start with \"magic\" or \"glitch\": "
               "the game gives those names a meaning of their own.";
    }
    return {};
}

// --- the studio's JSON editor ----------------------------------------------

namespace {

/// What the JSON editor leaves out of the entry it shows: the picture (the
/// board is the picture), the name (the footer's box) and a petal's price
/// (worked out from its numbers).
/// Get the editor entry.
/// Time O(T), space O(S) (including creationEntry() and erase()).
Json editorEntry(SkinKind kind, const std::string& name, const std::vector<SkinShape>& shapes,
                 const CreationStats& stats) {
    Json entry = creationEntry(kind, name, shapes, stats);
    entry.erase("image");
    entry.erase("name");
    if (kind == SkinKind::Petal) entry.erase("price");
    return entry;
}

// Read the number.
// Time O(bytes), space O(bytes) (amortized).
bool readNumber(const Json& value, const std::string& key, double& out,
                std::vector<std::string>& notes) {
    if (value.isNumber() && std::isfinite(value.asDouble())) {
        out = value.asDouble();
        return true;
    }
    notes.push_back("\"" + key + "\" must be a number; left as it was");
    return false;
}

// Get the figure.
// Time O(iterations + bytes), space O(bytes).
std::string figure(double v) {
    return num(v);
}

/// Notes for every studio number the sanitiser moved.
/// Note the clamps.
/// Time O(bytes + iterations), space O(bytes).
void noteClamps(const CreationStats& asked, const CreationStats& kept, SkinKind kind,
                std::vector<std::string>& notes) {
    // Report a mismatch in the creation settings.
    // Callback time O(bytes + iterations), space O(bytes) (amortized).
    const auto check = [&](const char* key, double a, double k) {
        if (a != k) {
            notes.push_back(std::string("\"") + key + "\" " + figure(a) +
                            " is past what a design may use; " + figure(k) + " instead");
        }
    };
    check("damage", asked.damage, kept.damage);
    check("health", asked.health, kept.health);
    check("size", asked.size, kept.size);
    if (kind == SkinKind::Petal) {
        check("cooldown", asked.reloadSeconds * 1000.0, kept.reloadSeconds * 1000.0);
        check("count", asked.count, kept.count);
    } else {
        check("speed", asked.speed, kept.speed);
        check("xp", asked.xp, kept.xp);
    }
}

} // namespace

// Format the creation editor text.
// Time O(T), space O(S) (including dump() and editorEntry()).
std::string creationEditorText(SkinKind kind, const std::string& name,
                               const std::vector<SkinShape>& shapes, const CreationStats& stats) {
    return editorEntry(kind, name, shapes, stats).dump(2);
}

// Apply the creation editor text.
// Time O(n^2 + T), space O(bytes + S) (amortized).
bool applyCreationEditorText(SkinKind kind, const std::string& name,
                             const std::vector<SkinShape>& shapes, const std::string& text,
                             const CreationStats& shownFrom, CreationStats& stats,
                             std::vector<std::string>& notes, std::string& error) {
    notes.clear();
    Json doc;
    if (!Json::parse(text, doc, error)) return false;
    if (!doc.isObject()) {
        error = "the entry must be one JSON object: { ... }";
        return false;
    }
    error.clear();
    const bool mob = kind == SkinKind::Mob;
    CreationStats next = stats;
    next.entry.clear();
    Json extra = Json::object();
    Json xpTable;
    for (const std::string& key : doc.keys()) {
        const Json& value = doc[key];
        if (key == "name") {
            notes.push_back("\"name\" is the name box under the board; ignored here");
        } else if (key == "image") {
            notes.push_back("\"image\" is drawn on the board; ignored here");
        } else if (!mob && key == "price") {
            notes.push_back("\"price\" is worked out from the petal's numbers; ignored");
        } else if (key == "description") {
            if (value.isString())
                next.description = value.asString();
            else
                notes.push_back("\"description\" must be text; left as it was");
        } else if (key == "damage") {
            readNumber(value, key, next.damage, notes);
        } else if (key == "health") {
            readNumber(value, key, next.health, notes);
        } else if (key == "size") {
            readNumber(value, key, next.size, notes);
        } else if (!mob && key == "cooldown") {
            double millis = next.reloadSeconds * 1000.0;
            if (readNumber(value, key, millis, notes)) next.reloadSeconds = millis / 1000.0;
        } else if (!mob && key == "count") {
            double count = next.count;
            if (readNumber(value, key, count, notes)) {
                next.count = static_cast<int>(std::lround(std::clamp(count, -1e6, 1e6)));
            }
        } else if (mob && key == "speed") {
            readNumber(value, key, next.speed, notes);
        } else if (mob && key == "xp") {
            if (value.isObject()) {
                readNumber(value["common"], "xp.common", next.xp, notes);
                xpTable = value;
            } else {
                readNumber(value, key, next.xp, notes);
            }
        } else if (mob && key == "groups") {
            if (value.isArray() && value.size() == 0) {
                next.group.clear();
            } else if (value.isArray() && value[std::size_t(0)].isString()) {
                next.group = value[std::size_t(0)].asString();
                if (value.size() > 1) notes.push_back("a design joins one group; the first kept");
            } else {
                notes.push_back("\"groups\" must be a list of group names; left as it was");
            }
        } else if (mob && key == "ai_type" && value.isString() &&
                   (value.asString() == "passive" || value.asString() == "neutral" ||
                    value.asString() == "hostile")) {
            const std::string ai = value.asString();
            next.ai = ai == "hostile"   ? CreationAi::Hostile
                      : ai == "neutral" ? CreationAi::Neutral
                                        : CreationAi::Passive;
        } else {
            extra[key] = value;
        }
    }
    CreationStats kept = sanitizeCreationStats(kind, next);
    noteClamps(next, kept, kind, notes);
    // What the studio derives is no extra of the design's: a key the text
    // holds as the studio would write it now, or as it showed it -- a mob's
    // chase speed, its range, a colour -- follows the numbers when they
    // change, rather than being pinned where it stood. Only a key that was
    // the design's own when shown stays its own as it was.
    const Json derived = creationEntry(kind, name, shapes, kept);
    CreationStats bare = shownFrom;
    bare.entry.clear();
    const Json shown = creationEntry(kind, name, shapes, bare);
    Json shownOwn;
    std::string ignored;
    if (shownFrom.entry.empty() || !Json::parse(shownFrom.entry, shownOwn, ignored)) {
        shownOwn = Json::object();
    }
    // Check whether both entries match.
    // Callback time O(bytes + nodes * log fields), space O(depth + bytes).
    const auto same = [](const Json& a, const Json& b) { return a.dump() == b.dump(); };
    Json own = Json::object();
    for (const std::string& key : extra.keys()) {
        if (derived.contains(key) && same(derived[key], extra[key])) continue;
        if (!shownOwn.contains(key) && shown.contains(key) && same(shown[key], extra[key])) continue;
        own[key] = extra[key];
    }
    if (xpTable.isObject() && !same(xpTable, derived["xp"]) && !same(xpTable, shown["xp"])) {
        notes.push_back("only \"xp.common\" is read: the other tiers follow the usual ladder "
                        "from it");
    }
    kept.entry = own.size() > 0 ? sanitizeCreationEntry(kind, own.dump(), &notes) : std::string();
    stats = kept;
    return true;
}

// Format the creation drops editor text.
// Time O(drops + log fields + T), space O(S) (including dropRow() and dump()).
std::string creationDropsEditorText(const CreationStats& stats) {
    Json rows = Json::array();
    for (const CreationDrop& drop : stats.drops)
        rows.push(dropRow(drop));
    Json doc = Json::object();
    doc["drops"] = std::move(rows);
    return doc.dump(2);
}

// Apply the creation drops editor text.
// Time O(n^3 + T), space O(bytes + items + S) (amortized).
bool applyCreationDropsEditorText(const std::string& text, CreationStats& stats,
                                  std::vector<std::string>& notes, std::string& error) {
    notes.clear();
    Json doc;
    if (!Json::parse(text, doc, error)) return false;
    const Json* rows = nullptr;
    if (doc.isArray())
        rows = &doc;
    else if (doc.isObject() && doc["drops"].isArray())
        rows = &doc["drops"];
    if (rows == nullptr) {
        error = "write the table as { \"drops\": [ ... ] }, one object per row";
        return false;
    }
    if (doc.isObject()) {
        for (const std::string& key : doc.keys()) {
            if (key == "drops") continue;
            if (key == "guaranteed") {
                notes.push_back("\"guaranteed\" is the file's own bookkeeping; ignored");
            } else {
                notes.push_back("\"" + key + "\" is not part of a drop table; ignored");
            }
        }
    }
    error.clear();
    static const char* const kRowKeys[] = {
        "type",  "itemType",     "rarity",       "probability", "minQuantity", "maxQuantity",
        "bonus", "minMobRarity", "maxMobRarity", "sameTier",    "fixedRarity",
    };
    std::vector<CreationDrop> drops;
    int number = 0;
    for (const Json& row : rows->items()) {
        ++number;
        const std::string where = "row " + std::to_string(number) + ": ";
        if (!row.isObject()) {
            notes.push_back(where + "not an object; skipped");
            continue;
        }
        for (const std::string& key : row.keys()) {
            bool known = false;
            for (const char* k : kRowKeys)
                known = known || key == k;
            if (key == "universalProbability") {
                notes.push_back(where + "\"universalProbability\" is for Universal events, which "
                                        "the Custom mode has none of; ignored");
            } else if (!known) {
                notes.push_back(where + "\"" + key + "\" is not a drop row key; ignored");
            }
        }
        if (row.contains("type") && row["type"].asString() != "petal") {
            notes.push_back(where + "only \"petal\" rows drop from a mob; skipped");
            continue;
        }
        if (!row["itemType"].isString() || row["itemType"].asString().empty()) {
            notes.push_back(where + "\"itemType\" names the petal it drops; skipped without one");
            continue;
        }
        if (!row["probability"].isNumber()) {
            notes.push_back(where + "\"probability\" (0 to 1) is missing; skipped");
            continue;
        }
        CreationDrop drop;
        drop.petal = row["itemType"].asString();
        drop.chance = row["probability"].asDouble();
        // Look up the tier.
        // Callback time O(log fields + bytes), space O(bytes) (amortized).
        const auto tier = [&](const char* key, Rarity& out) {
            if (!row.contains(key)) return;
            Rarity parsed = out;
            if (!row[key].isString() || !tryParseRarity(row[key].asString(), parsed) ||
                rarityIndex(parsed) >= kLadderRarityCount) {
                notes.push_back(where + "\"" + key +
                                "\" must be a tier from \"common\" to "
                                "\"apex\"; left at " +
                                rarityName(out));
                return;
            }
            out = parsed;
        };
        tier("rarity", drop.rarity);
        tier("minMobRarity", drop.minMobRarity);
        tier("maxMobRarity", drop.maxMobRarity);
        drop.minQuantity = row["minQuantity"].asInt(drop.minQuantity);
        drop.maxQuantity = row["maxQuantity"].asInt(drop.minQuantity);
        drop.bonus = row["bonus"].asBool();
        drop.sameTier = row["sameTier"].asBool();
        drop.fixedRarity = row["fixedRarity"].asBool();
        if (!drop.bonus && (row.contains("maxMobRarity") || drop.sameTier || drop.fixedRarity)) {
            notes.push_back(where + "\"maxMobRarity\", \"sameTier\" and \"fixedRarity\" are for "
                                    "\"bonus\": true rows only; ignored");
        }
        if (drop.sameTier && drop.fixedRarity) {
            notes.push_back(where + "\"fixedRarity\" and \"sameTier\" don't go together; "
                                    "sameTier kept");
        }
        if (drop.maxQuantity > kMaxCreationDropQuantity || drop.minQuantity < 1) {
            notes.push_back(where + "quantities run from 1 to " +
                            std::to_string(kMaxCreationDropQuantity));
        }
        if (!(drop.chance >= 0.0 && drop.chance <= 1.0)) {
            notes.push_back(where + "\"probability\" runs from 0 to 1");
        }
        if (static_cast<int>(drops.size()) >= kMaxCreationDrops) {
            notes.push_back("a design drops at most " + std::to_string(kMaxCreationDrops) +
                            " rows; the rest dropped");
            break;
        }
        drops.push_back(std::move(drop));
    }
    CreationStats next = stats;
    next.drops = std::move(drops);
    stats = sanitizeCreationStats(SkinKind::Mob, std::move(next));
    return true;
}

// Parse the creation store.
// Time O(bytes * log fields), space O(bytes + depth).
CreationStore CreationStore::parse(const std::string& text) {
    CreationStore store;
    Json doc;
    std::string error;
    if (!Json::parse(text, doc, error) || !doc.isObject()) return store;
    const Json& in = doc;
    if (in["petals"].isObject()) store.petals = in["petals"];
    if (in["mobs"].isObject()) store.mobs = in["mobs"];
    return store;
}

// Get the text.
// Time O(bytes + nodes * log fields), space O(depth + bytes).
std::string CreationStore::text() const {
    Json doc = Json::object();
    doc["petals"] = petals;
    doc["mobs"] = mobs;
    return doc.dump();
}

// Merge the creations.
// Time O(n^2 + T), space O(nodes + bytes + S).
bool mergeCreations(const std::string& dataDir, const CreationStore& store, std::string& errorOut) {
    if (store.empty()) return true;
    struct File {
        const char* name;
        const Json* entries;
        Json doc;
        std::string path;
        std::string original;
        int added = 0;
    };
    // A mob's drop rows ride inside its entry (kCreationDropsKey) and are
    // filed in mob_drops.json, the one place the loot tables read.
    Json drops = Json::object();
    Json mobs = Json::object();
    for (const std::string& id : store.mobs.keys()) {
        Json entry = store.mobs[id];
        if (entry.isObject() && entry.contains(kCreationDropsKey)) {
            if (entry[kCreationDropsKey].isObject()) drops[id] = entry[kCreationDropsKey];
            entry.erase(kCreationDropsKey);
        }
        mobs[id] = std::move(entry);
    }
    File files[] = {{"petals.json", &store.petals, {}, {}, {}, 0},
                    {"mobs.json", &mobs, {}, {}, {}, 0},
                    {"mob_drops.json", &drops, {}, {}, {}, 0}};
    // Everything read and parsed before anything is written, so a bad file
    // leaves both as they were.
    for (File& file : files) {
        file.path = dataDir + "/" + file.name;
        // No drop rows to file: the drop table need not even be there.
        if (file.entries->size() == 0) continue;
        if (!readFile(file.path, file.original)) {
            errorOut = "cannot read " + file.path;
            return false;
        }
        std::string error;
        if (!Json::parse(file.original, file.doc, error) || !file.doc.isObject()) {
            errorOut = file.path + ": " + (error.empty() ? "not an object" : error);
            return false;
        }
        for (const std::string& id : file.entries->keys()) {
            const Json& entry = (*file.entries)[id];
            // The shipped entry wins: a design can add to the game, never
            // replace what it already has.
            if (!entry.isObject() || file.doc.contains(id)) continue;
            file.doc[id] = entry;
            ++file.added;
        }
    }
    for (File& file : files) {
        if (file.added == 0) continue;
        if (!file.doc.writeFile(file.path)) {
            errorOut = "cannot write " + file.path;
            // Put back whatever was already replaced.
            for (File& done : files) {
                if (&done == &file) break;
                if (done.added == 0) continue;
                if (std::FILE* f = std::fopen(done.path.c_str(), "wb")) {
                    std::fwrite(done.original.data(), 1, done.original.size(), f);
                    std::fclose(f);
                }
            }
            return false;
        }
    }
    return true;
}

} // namespace flix
