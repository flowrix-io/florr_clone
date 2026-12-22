// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/game/skin_format.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "shared/core/text.h"
#include "shared/core/types.h"
#include "shared/game/config.h"

namespace flix {

namespace {

/// A number that is not finite is not a number the clamp can rescue -- NaN
/// compares false against both bounds and would slip through. Mirrors the
/// reference's clampNum, whose `isFinite` guard does the same job.
/// Clamp the number.
/// Time O(1), space O(1).
double clampNum(double v, double lo, double hi, double fallback) {
    if (!std::isfinite(v)) return fallback;
    return clamp(v, lo, hi);
}

// Sanitize the color.
// Time O(bytes), space O(bytes).
std::string sanitizeColor(const std::string& raw) {
    if (!isSkinHexColor(raw)) return {};
    std::string out = raw;
    for (char& c : out) {
        if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

/// Printable ASCII only, runs of spaces as one, trimmed and cut: what every
/// player's font can draw, and nothing that could be read as markup.
/// Sanitize the line.
/// Time O(bytes), space O(bytes).
std::string sanitizeLine(const std::string& raw, std::size_t maxLen) {
    std::string out;
    bool space = false;
    for (const char c : raw) {
        const auto u = static_cast<unsigned char>(c);
        if (u == ' ' || u == '\t' || u == '\n' || u == '\r') {
            space = true;
            continue;
        }
        if (u < 0x20 || u > 0x7E) continue;
        if (space && !out.empty()) out += ' ';
        space = false;
        out += c;
        if (out.size() >= maxLen) break;
    }
    if (out.size() > maxLen) out.resize(maxLen);
    return out;
}

// Get the kind noun.
// Time O(1), space O(1).
const char* kindNoun(SkinKind kind) {
    switch (kind) {
        case SkinKind::Petal:
            return "Petal";
        case SkinKind::Mob:
            return "Mob";
        case SkinKind::Skin:
            break;
    }
    return "Skin";
}

} // namespace

// Get the skin kind name.
// Time O(1), space O(1).
const char* skinKindName(SkinKind kind) {
    switch (kind) {
        case SkinKind::Petal:
            return "petal";
        case SkinKind::Mob:
            return "mob";
        case SkinKind::Skin:
            break;
    }
    return "skin";
}

// Parse the skin kind.
// Time O(1), space O(1).
bool parseSkinKind(const std::string& word, SkinKind& out) {
    if (word.empty() || word == "skin") {
        out = SkinKind::Skin;
        return true;
    }
    if (word == "petal") {
        out = SkinKind::Petal;
        return true;
    }
    if (word == "mob") {
        out = SkinKind::Mob;
        return true;
    }
    return false;
}

// Get the creation AI name.
// Time O(1), space O(1).
const char* creationAiName(CreationAi ai) {
    switch (ai) {
        case CreationAi::Neutral:
            return "neutral";
        case CreationAi::Hostile:
            return "hostile";
        case CreationAi::Passive:
            break;
    }
    return "passive";
}

// Get the creation limits.
// Time O(1), space O(1).
CreationLimits creationLimits(SkinKind kind) {
    if (kind == SkinKind::Mob) return {0.0, 10000.0, 1.0, 1000000.0, 0.3, 10.0};
    return {0.0, 1000.0, 1.0, 10000.0, 0.3, 3.0};
}

// Get the default creation stats.
// Time O(1), space O(1).
CreationStats defaultCreationStats(SkinKind kind) {
    CreationStats stats;
    if (kind == SkinKind::Mob) {
        // A ladybug: harmless, slow, worth one XP at common.
        stats.damage = 10;
        stats.health = 60;
        stats.description = "A brand new mob.";
    } else {
        // A basic petal.
        stats.damage = 10;
        stats.health = 10;
        stats.description = "A brand new petal.";
    }
    return stats;
}

// Sanitize the creation stats.
// Time O(drops * bytes + T), space O(bytes + drops + S) (amortized).
CreationStats sanitizeCreationStats(SkinKind kind, CreationStats s) {
    const CreationLimits limits = creationLimits(kind);
    const CreationStats fallback = defaultCreationStats(kind);
    s.description = sanitizeLine(s.description, kMaxCreationDescriptionLen);
    s.damage = clampNum(s.damage, limits.minDamage, limits.maxDamage, fallback.damage);
    s.health = clampNum(s.health, limits.minHealth, limits.maxHealth, fallback.health);
    s.size = clampNum(s.size, limits.minSize, limits.maxSize, fallback.size);
    s.reloadSeconds = clampNum(s.reloadSeconds, kMinCreationReloadSeconds, kMaxCreationReloadSeconds,
                               fallback.reloadSeconds);
    s.count = std::clamp(s.count, 1, kMaxCreationCount);
    s.speed = clampNum(s.speed, 0.0, kMaxCreationSpeed, fallback.speed);
    if (s.ai != CreationAi::Passive && s.ai != CreationAi::Neutral && s.ai != CreationAi::Hostile) {
        s.ai = CreationAi::Passive;
    }
    s.xp = clampNum(s.xp, 0.0, kMaxCreationXp, fallback.xp);
    std::string group;
    for (const char c : lowerCase(s.group)) {
        const bool word = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (word && group.size() < kMaxCreationGroupLen) group += c;
    }
    s.group = std::move(group);
    std::vector<CreationDrop> drops;
    if (kind == SkinKind::Mob) {
        for (const CreationDrop& raw : s.drops) {
            if (static_cast<int>(drops.size()) >= kMaxCreationDrops) break;
            CreationDrop drop;
            // An id is kept as written: petals.json's keys are not all words
            // (`c++`, `c--`), and a design petal's is `custom_petal:<skin id>`.
            // Only what no key can hold goes: spaces, control bytes, quotes.
            for (const char c : raw.petal) {
                const auto u = static_cast<unsigned char>(c);
                const bool printable = u > 0x20 && u < 0x7F && c != '"' && c != '\\';
                if (printable && drop.petal.size() < kMaxCreationDropIdLen) drop.petal += c;
            }
            if (drop.petal.empty()) continue;
            if (isCustomId(drop.petal) && !isCustomPetalId(drop.petal)) continue;
            // In tenths of a percent, the finest step the studio shows.
            drop.chance = std::round(clampNum(raw.chance, 0.0, 1.0, 0.5) * 1000.0) / 1000.0;
            // The rules DropTables::load holds mob_drops.json to, met by
            // changing the row rather than refusing it: ladder tiers only,
            // and the grading options only on a bonus row.
            // Get the ladder.
            // Callback time O(1), space O(1).
            const auto ladder = [](Rarity r, Rarity fallback) {
                return rarityIndex(r) < kLadderRarityCount ? r : fallback;
            };
            drop.rarity = ladder(raw.rarity, Rarity::Common);
            drop.minQuantity = std::clamp(raw.minQuantity, 1, kMaxCreationDropQuantity);
            drop.maxQuantity = std::clamp(raw.maxQuantity, drop.minQuantity, kMaxCreationDropQuantity);
            drop.bonus = raw.bonus;
            drop.minMobRarity = ladder(raw.minMobRarity, Rarity::Common);
            if (drop.bonus) {
                drop.maxMobRarity = ladder(raw.maxMobRarity, kTopLadderRarity);
                if (rarityIndex(drop.maxMobRarity) < rarityIndex(drop.minMobRarity)) {
                    drop.maxMobRarity = drop.minMobRarity;
                }
                drop.sameTier = raw.sameTier;
                drop.fixedRarity = raw.fixedRarity && !raw.sameTier;
            }
            drops.push_back(std::move(drop));
        }
    }
    s.drops = std::move(drops);
    s.entry = sanitizeCreationEntry(kind, s.entry);
    return s;
}

// Get the skin shape type name.
// Time O(1), space O(1).
const char* skinShapeTypeName(SkinShapeType t) {
    switch (t) {
        case SkinShapeType::Circle:
            return "circle";
        case SkinShapeType::Ellipse:
            return "ellipse";
        case SkinShapeType::Rect:
            return "rect";
        case SkinShapeType::Polygon:
            return "polygon";
        case SkinShapeType::Line:
            return "line";
        case SkinShapeType::Curve:
            return "curve";
    }
    return "circle";
}

// Parse the skin shape type.
// Time O(1), space O(1).
bool parseSkinShapeType(const std::string& word, SkinShapeType& out) {
    if (word == "circle") {
        out = SkinShapeType::Circle;
        return true;
    }
    if (word == "ellipse") {
        out = SkinShapeType::Ellipse;
        return true;
    }
    if (word == "rect") {
        out = SkinShapeType::Rect;
        return true;
    }
    if (word == "polygon") {
        out = SkinShapeType::Polygon;
        return true;
    }
    if (word == "line") {
        out = SkinShapeType::Line;
        return true;
    }
    if (word == "curve") {
        out = SkinShapeType::Curve;
        return true;
    }
    return false;
}

// Get the skin gradient name.
// Time O(1), space O(1).
const char* skinGradientName(SkinGradient g) {
    switch (g) {
        case SkinGradient::Linear:
            return "linear";
        case SkinGradient::Radial:
            return "radial";
        case SkinGradient::None:
            break;
    }
    return "none";
}

// Parse the skin gradient.
// Time O(1), space O(1).
bool parseSkinGradient(const std::string& word, SkinGradient& out) {
    if (word == "none" || word.empty()) {
        out = SkinGradient::None;
        return true;
    }
    if (word == "linear") {
        out = SkinGradient::Linear;
        return true;
    }
    if (word == "radial") {
        out = SkinGradient::Radial;
        return true;
    }
    return false;
}

// Get the skin gradient mid.
// Time O(bytes), space O(bytes).
std::string skinGradientMid(const SkinShape& s) {
    if (s.grad == SkinGradient::None || !isSkinHexColor(s.fill) || !isSkinHexColor(s.fill2)) {
        return s.fill;
    }
    // Get the selected channel.
    // Callback time O(bytes), space O(bytes).
    const auto channel = [](const std::string& hex, int at) {
        return static_cast<int>(std::strtol(hex.substr(1 + at * 2, 2).c_str(), nullptr, 16));
    };
    char buf[8];
    std::snprintf(buf, sizeof buf, "#%02x%02x%02x", (channel(s.fill, 0) + channel(s.fill2, 0)) / 2,
                  (channel(s.fill, 1) + channel(s.fill2, 1)) / 2,
                  (channel(s.fill, 2) + channel(s.fill2, 2)) / 2);
    return buf;
}

// Check for a skin hex color.
// Time O(1), space O(1).
bool isSkinHexColor(const std::string& s) {
    if (s.size() != 7 || s[0] != '#') return false;
    for (std::size_t i = 1; i < 7; ++i) {
        const char c = s[i];
        const bool digit = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!digit) return false;
    }
    return true;
}

// Sanitize the skin name.
// Time O(bytes), space O(bytes).
std::string sanitizeSkinName(const std::string& raw) {
    std::string kept;
    for (const char c : raw) {
        const auto u = static_cast<unsigned char>(c);
        const bool word =
            (u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || u == '_';
        if (word || c == ' ' || c == '-') kept += c;
    }
    // `.replace(/\s+/g, ' ').trim()`: runs collapse to one space, and a run at
    // either end disappears -- which is why the space is emitted lazily,
    // before the next kept character rather than after the last one.
    std::string collapsed;
    bool space = false;
    for (const char c : kept) {
        if (c == ' ') {
            space = true;
            continue;
        }
        if (space && !collapsed.empty()) collapsed += ' ';
        space = false;
        collapsed += c;
    }
    if (collapsed.size() > kMaxSkinNameLen) collapsed.resize(kMaxSkinNameLen);
    return collapsed;
}

// Sanitize the skin shape.
// Time O(points + bytes), space O(bytes + points) (amortized).
bool sanitizeSkinShape(SkinShape s, SkinShape& out) {
    s.x = clampNum(s.x, -kSkinCoordLimit, kSkinCoordLimit, 0.0);
    s.y = clampNum(s.y, -kSkinCoordLimit, kSkinCoordLimit, 0.0);
    s.rot = clampNum(s.rot, -360.0, 360.0, 0.0);
    s.fill = sanitizeColor(s.fill);
    s.stroke = sanitizeColor(s.stroke);
    s.sw = clampNum(s.sw, 0.0, kMaxSkinStrokeWidth, 1.0);
    // A gradient needs both of its colours and something to fill; anything
    // short of that is the solid fill it would have drawn as.
    if (static_cast<int>(s.grad) >= kSkinGradientCount) s.grad = SkinGradient::None;
    s.fill2 = sanitizeColor(s.fill2);
    if (s.grad == SkinGradient::None || s.fill.empty() || s.fill2.empty() ||
        s.t == SkinShapeType::Line) {
        s.grad = SkinGradient::None;
        s.fill2.clear();
        s.gangle = 0;
    } else {
        s.gangle = s.grad == SkinGradient::Linear ? clampNum(s.gangle, -360.0, 360.0, 0.0) : 0.0;
    }
    switch (s.t) {
        case SkinShapeType::Circle:
            s.r = clampNum(s.r, 0.5, kSkinRadiusLimit, 8.0);
            break;
        case SkinShapeType::Ellipse:
        case SkinShapeType::Rect:
            s.rx = clampNum(s.rx, 0.5, kSkinRadiusLimit, 8.0);
            s.ry = clampNum(s.ry, 0.5, kSkinRadiusLimit, 8.0);
            break;
        case SkinShapeType::Line:
            s.x2 = clampNum(s.x2, -kSkinCoordLimit, kSkinCoordLimit, 0.0);
            s.y2 = clampNum(s.y2, -kSkinCoordLimit, kSkinCoordLimit, 0.0);
            if (s.stroke.empty()) s.stroke = "#000000";
            if (s.sw == 0) s.sw = 2;
            break;
        case SkinShapeType::Curve:
            s.x2 = clampNum(s.x2, -kSkinCoordLimit, kSkinCoordLimit, 0.0);
            s.y2 = clampNum(s.y2, -kSkinCoordLimit, kSkinCoordLimit, 0.0);
            s.cx1 = clampNum(s.cx1, -kSkinCoordLimit, kSkinCoordLimit, s.x);
            s.cy1 = clampNum(s.cy1, -kSkinCoordLimit, kSkinCoordLimit, s.y);
            s.cx2 = clampNum(s.cx2, -kSkinCoordLimit, kSkinCoordLimit, s.x2);
            s.cy2 = clampNum(s.cy2, -kSkinCoordLimit, kSkinCoordLimit, s.y2);
            // An unfilled curve is a stroked arc; only default the outline
            // when there is no fill either, so a filled blob stays outline-free.
            if (s.stroke.empty() && s.fill.empty()) {
                s.stroke = "#000000";
                if (s.sw == 0) s.sw = 2;
            }
            break;
        case SkinShapeType::Polygon: {
            std::vector<double> pts;
            for (std::size_t i = 0;
                 i + 1 < s.points.size() && pts.size() < static_cast<std::size_t>(kMaxPolyPoints) * 2;
                 i += 2) {
                pts.push_back(clampNum(s.points[i], -kSkinCoordLimit, kSkinCoordLimit, 0.0));
                pts.push_back(clampNum(s.points[i + 1], -kSkinCoordLimit, kSkinCoordLimit, 0.0));
            }
            if (pts.size() < 6) return false; // fewer than three points
            s.points = std::move(pts);
            break;
        }
    }
    // Neither fill nor outline would draw nothing at all; give it a fill.
    if (s.fill.empty() && s.stroke.empty()) s.fill = "#000000";
    out = std::move(s);
    return true;
}

// Sanitize the skin.
// Time O(items + bytes + T), space O(bytes + S) (amortized).
SkinCheck sanitizeSkin(const std::string& name, const std::vector<SkinShape>& shapes, SkinKind kind) {
    SkinCheck check;
    check.name = sanitizeSkinName(name);
    if (check.name.empty()) {
        check.error = std::string(kindNoun(kind)) + " needs a name.";
        return check;
    }
    if (shapes.empty()) {
        check.error = std::string(kindNoun(kind)) + " needs at least one shape.";
        return check;
    }
    const std::size_t limit = std::min(shapes.size(), static_cast<std::size_t>(kMaxSkinShapes));
    for (std::size_t i = 0; i < limit; ++i) {
        SkinShape kept;
        if (sanitizeSkinShape(shapes[i], kept)) check.shapes.push_back(std::move(kept));
    }
    if (check.shapes.empty()) {
        check.error = std::string("No valid shapes in ") + skinKindName(kind) + ".";
        check.name.clear();
    }
    return check;
}

// --- wire ------------------------------------------------------------------

// Write the skin shape.
// Time O(pairs + bytes), space O(bytes).
void writeSkinShape(ByteWriter& w, const SkinShape& s) {
    w.u8(static_cast<std::uint8_t>(s.t));
    w.f32(static_cast<float>(s.x));
    w.f32(static_cast<float>(s.y));
    w.f32(static_cast<float>(s.r));
    w.f32(static_cast<float>(s.rx));
    w.f32(static_cast<float>(s.ry));
    w.f32(static_cast<float>(s.x2));
    w.f32(static_cast<float>(s.y2));
    w.f32(static_cast<float>(s.cx1));
    w.f32(static_cast<float>(s.cy1));
    w.f32(static_cast<float>(s.cx2));
    w.f32(static_cast<float>(s.cy2));
    w.f32(static_cast<float>(s.rot));
    w.f32(static_cast<float>(s.sw));
    w.str(s.fill);
    w.str(s.stroke);
    // Whole pairs only, and exactly as many values as the count announces: a
    // stray odd value (or more than 255 pairs) would otherwise desync the
    // reader and garble every shape after this one.
    const std::size_t pairs = std::min<std::size_t>(s.points.size() / 2, 255);
    w.u8(static_cast<std::uint8_t>(pairs));
    for (std::size_t i = 0; i < pairs * 2; ++i)
        w.f32(static_cast<float>(s.points[i]));
    // The gradient: its kind, then -- only for a gradient -- the end colour
    // and the angle. A solid shape costs one byte more than it used to.
    w.u8(static_cast<std::uint8_t>(s.grad));
    if (s.grad != SkinGradient::None) {
        w.str(s.fill2);
        w.f32(static_cast<float>(s.gangle));
    }
}

// Read the skin shape.
// Time O(pairs + bytes), space O(bytes + pairs) (amortized).
bool readSkinShape(ByteReader& r, SkinShape& out) {
    const std::uint8_t type = r.u8();
    // Read the whole record before judging the type: a frame carrying a shape
    // this build does not know must still leave the cursor on the next one.
    SkinShape s;
    s.x = r.f32();
    s.y = r.f32();
    s.r = r.f32();
    s.rx = r.f32();
    s.ry = r.f32();
    s.x2 = r.f32();
    s.y2 = r.f32();
    s.cx1 = r.f32();
    s.cy1 = r.f32();
    s.cx2 = r.f32();
    s.cy2 = r.f32();
    s.rot = r.f32();
    s.sw = r.f32();
    s.fill = r.str();
    s.stroke = r.str();
    const std::uint8_t pointPairs = r.u8();
    s.points.reserve(static_cast<std::size_t>(pointPairs) * 2);
    for (int i = 0; i < pointPairs * 2; ++i)
        s.points.push_back(r.f32());
    // Any nonzero kind carries its colour and angle, so a kind this build
    // does not know still leaves the reader in step; it paints solid.
    const std::uint8_t grad = r.u8();
    if (grad != 0) {
        s.fill2 = r.str();
        s.gangle = r.f32();
    }
    s.grad = grad < kSkinGradientCount ? static_cast<SkinGradient>(grad) : SkinGradient::None;
    if (!r.ok() || type > static_cast<std::uint8_t>(SkinShapeType::Curve)) return false;
    s.t = static_cast<SkinShapeType>(type);
    out = std::move(s);
    return true;
}

// Write the creation stats.
// Time O(drops * bytes), space O(bytes).
void writeCreationStats(ByteWriter& w, const CreationStats& s) {
    w.str(s.description);
    w.f64(s.damage);
    w.f64(s.health);
    // Doubles, not the shapes' floats: an edit is told apart from a resend
    // by comparing these, and 0.1 does not survive a float.
    w.f64(s.size);
    w.f64(s.reloadSeconds);
    w.u8(static_cast<std::uint8_t>(std::clamp(s.count, 0, 255)));
    w.f64(s.speed);
    w.u8(static_cast<std::uint8_t>(s.ai));
    w.f64(s.xp);
    w.str(s.group);
    const std::size_t drops = std::min(s.drops.size(), static_cast<std::size_t>(kMaxCreationDrops));
    w.u8(static_cast<std::uint8_t>(drops));
    for (std::size_t i = 0; i < drops; ++i) {
        const CreationDrop& d = s.drops[i];
        w.str(d.petal);
        w.f64(d.chance);
        w.u8(static_cast<std::uint8_t>(d.rarity));
        w.u8(static_cast<std::uint8_t>(std::clamp(d.minQuantity, 0, 255)));
        w.u8(static_cast<std::uint8_t>(std::clamp(d.maxQuantity, 0, 255)));
        w.u8(static_cast<std::uint8_t>((d.bonus ? 1 : 0) | (d.sameTier ? 2 : 0) |
                                       (d.fixedRarity ? 4 : 0)));
        w.u8(static_cast<std::uint8_t>(d.minMobRarity));
        w.u8(static_cast<std::uint8_t>(d.maxMobRarity));
    }
    w.str(s.entry);
}

// Read the creation stats.
// Time O(drops * bytes), space O(bytes) (amortized).
bool readCreationStats(ByteReader& r, CreationStats& out) {
    CreationStats s;
    s.description = r.str();
    s.damage = r.f64();
    s.health = r.f64();
    s.size = r.f64();
    s.reloadSeconds = r.f64();
    s.count = r.u8();
    s.speed = r.f64();
    const std::uint8_t ai = r.u8();
    s.xp = r.f64();
    s.group = r.str();
    // Every row is read, so the reader stays in step; the sanitiser keeps
    // kMaxCreationDrops of them.
    const std::uint8_t drops = r.u8();
    // A tier byte this build does not know is read as one past the ladder,
    // which the sanitiser turns back into its default.
    // Look up the tier.
    // Callback time O(1), space O(1).
    const auto tier = [](std::uint8_t byte) {
        return byte < kRarityCount ? static_cast<Rarity>(byte) : Rarity::Admin;
    };
    for (int i = 0; i < drops && r.ok(); ++i) {
        CreationDrop drop;
        drop.petal = r.str();
        drop.chance = r.f64();
        drop.rarity = tier(r.u8());
        drop.minQuantity = r.u8();
        drop.maxQuantity = r.u8();
        const std::uint8_t flags = r.u8();
        drop.bonus = (flags & 1) != 0;
        drop.sameTier = (flags & 2) != 0;
        drop.fixedRarity = (flags & 4) != 0;
        drop.minMobRarity = tier(r.u8());
        drop.maxMobRarity = tier(r.u8());
        s.drops.push_back(std::move(drop));
    }
    s.entry = r.str();
    if (!r.ok()) return false;
    // An AI this build does not know is a passive one: the record was read
    // whole either way, so the reader is still in step.
    s.ai = ai <= static_cast<std::uint8_t>(CreationAi::Hostile) ? static_cast<CreationAi>(ai)
                                                                : CreationAi::Passive;
    out = std::move(s);
    return true;
}

// Write the custom skin.
// Time O(width + bytes + T), space O(bytes + S).
void writeCustomSkin(ByteWriter& w, const CustomSkin& skin) {
    w.str(skin.id);
    w.str(skin.name);
    w.str(skin.author);
    w.f64(skin.createdAt);
    w.f64(skin.editedAt);
    w.u32(skin.likes);
    w.u32(skin.dislikes);
    const std::size_t count = std::min(skin.shapes.size(), static_cast<std::size_t>(kMaxSkinShapes));
    w.u16(static_cast<std::uint16_t>(count)); // u16: kMaxSkinShapes is past a byte
    for (std::size_t i = 0; i < count; ++i)
        writeSkinShape(w, skin.shapes[i]);
    w.u8(static_cast<std::uint8_t>(skin.kind));
    if (skin.kind != SkinKind::Skin) writeCreationStats(w, skin.stats);
}

// Read the custom skin.
// Time O(n + T), space O(bytes + shapes + S) (amortized).
bool readCustomSkin(ByteReader& r, CustomSkin& out) {
    CustomSkin skin;
    skin.id = r.str();
    skin.name = r.str();
    skin.author = r.str();
    skin.createdAt = r.f64();
    skin.editedAt = r.f64();
    skin.likes = r.u32();
    skin.dislikes = r.u32();
    const std::uint16_t count = r.u16();
    skin.shapes.reserve(std::min<std::size_t>(count, kMaxSkinShapes));
    for (int i = 0; i < count; ++i) {
        SkinShape shape;
        // A shape that fails to decode is dropped, not fatal: the rest of the
        // catalog is still worth having, and the reader has stayed in step.
        if (readSkinShape(r, shape)) skin.shapes.push_back(std::move(shape));
    }
    const std::uint8_t kind = r.u8();
    // A kind this build does not know has a stats record it cannot size, so
    // nothing after it can be read: the skin is refused rather than guessed.
    if (kind >= kSkinKindCount) return false;
    skin.kind = static_cast<SkinKind>(kind);
    if (skin.kind != SkinKind::Skin) {
        if (!readCreationStats(r, skin.stats)) return false;
        skin.stats = sanitizeCreationStats(skin.kind, skin.stats);
    }
    if (!r.ok() || skin.id.empty()) return false;
    out = std::move(skin);
    return true;
}

// --- JSON ------------------------------------------------------------------

namespace {

/// Writes a number only when it carries information. The TypeScript build
/// omitted undefined fields, and a save that spelled every one of them out as
/// 0 would rewrite every skin in the file on first contact.
/// Write the field when the condition holds.
/// Time O(log fields + bytes), space O(bytes).
void putIf(Json& out, const char* key, double value, bool present) {
    if (present) out[key] = value;
}

} // namespace

// Serialize the skin as JSON.
// Time O(n^2 + T), space O(bytes + S).
Json skinToJson(const CustomSkin& skin) {
    Json out = Json::object();
    out["id"] = skin.id;
    out["name"] = skin.name;
    out["author"] = skin.author;
    Json shapes = Json::array();
    for (const SkinShape& s : skin.shapes) {
        Json j = Json::object();
        j["t"] = skinShapeTypeName(s.t);
        j["x"] = s.x;
        j["y"] = s.y;
        const bool circle = s.t == SkinShapeType::Circle;
        const bool boxed = s.t == SkinShapeType::Ellipse || s.t == SkinShapeType::Rect;
        const bool segment = s.t == SkinShapeType::Line || s.t == SkinShapeType::Curve;
        putIf(j, "r", s.r, circle);
        putIf(j, "rx", s.rx, boxed);
        putIf(j, "ry", s.ry, boxed);
        putIf(j, "x2", s.x2, segment);
        putIf(j, "y2", s.y2, segment);
        putIf(j, "cx1", s.cx1, s.t == SkinShapeType::Curve);
        putIf(j, "cy1", s.cy1, s.t == SkinShapeType::Curve);
        putIf(j, "cx2", s.cx2, s.t == SkinShapeType::Curve);
        putIf(j, "cy2", s.cy2, s.t == SkinShapeType::Curve);
        if (s.t == SkinShapeType::Polygon) {
            Json points = Json::array();
            for (const double v : s.points)
                points.push(Json(v));
            j["points"] = std::move(points);
        }
        j["rot"] = s.rot;
        j["fill"] = s.fill;
        j["stroke"] = s.stroke;
        j["sw"] = s.sw;
        // Only a gradient writes these, so a solid skin's row is unchanged.
        if (s.grad != SkinGradient::None) {
            j["grad"] = skinGradientName(s.grad);
            j["fill2"] = s.fill2;
            putIf(j, "gangle", s.gangle, s.grad == SkinGradient::Linear);
        }
        shapes.push(std::move(j));
    }
    out["shapes"] = std::move(shapes);
    out["createdAt"] = skin.createdAt;
    putIf(out, "editedAt", skin.editedAt, skin.editedAt > 0);
    if (skin.kind != SkinKind::Skin) {
        out["kind"] = skinKindName(skin.kind);
        out["stats"] = creationStatsToJson(skin.stats);
    }
    return out;
}

// Serialize the creation stats as JSON.
// Time O(n^2), space O(bytes + depth).
Json creationStatsToJson(const CreationStats& s) {
    Json out = Json::object();
    out["description"] = s.description;
    out["damage"] = s.damage;
    out["health"] = s.health;
    out["size"] = s.size;
    out["reload"] = s.reloadSeconds;
    out["count"] = s.count;
    out["speed"] = s.speed;
    out["ai"] = creationAiName(s.ai);
    out["xp"] = s.xp;
    out["group"] = s.group;
    // Only when there is one, so a design saved before drops existed and
    // never given any is written as it was.
    if (!s.drops.empty()) {
        Json drops = Json::array();
        for (const CreationDrop& drop : s.drops) {
            Json row = Json::object();
            row["petal"] = drop.petal;
            row["chance"] = drop.chance;
            // The rest only where it is not the default, so a row the Drops
            // view made is stored as it always was.
            const CreationDrop plain;
            if (drop.rarity != plain.rarity) row["rarity"] = rarityName(drop.rarity);
            if (drop.minQuantity != plain.minQuantity) row["minQuantity"] = drop.minQuantity;
            if (drop.maxQuantity != plain.maxQuantity) row["maxQuantity"] = drop.maxQuantity;
            if (drop.bonus) row["bonus"] = true;
            if (drop.minMobRarity != plain.minMobRarity) {
                row["minMobRarity"] = rarityName(drop.minMobRarity);
            }
            if (drop.maxMobRarity != plain.maxMobRarity) {
                row["maxMobRarity"] = rarityName(drop.maxMobRarity);
            }
            if (drop.sameTier) row["sameTier"] = true;
            if (drop.fixedRarity) row["fixedRarity"] = true;
            drops.push(std::move(row));
        }
        out["drops"] = std::move(drops);
    }
    if (!s.entry.empty()) {
        Json entry;
        std::string error;
        if (Json::parse(s.entry, entry, error) && entry.isObject()) out["entry"] = std::move(entry);
    }
    return out;
}

// Read the creation stats from JSON.
// Time O(n^2 + T), space O(bytes + S) (amortized).
CreationStats creationStatsFromJson(SkinKind kind, const Json& value) {
    CreationStats s = defaultCreationStats(kind);
    if (!value.isObject()) return s;
    s.description = value["description"].asString(s.description);
    s.damage = value["damage"].asDouble(s.damage);
    s.health = value["health"].asDouble(s.health);
    s.size = value["size"].asDouble(s.size);
    s.reloadSeconds = value["reload"].asDouble(s.reloadSeconds);
    s.count = value["count"].asInt(s.count);
    s.speed = value["speed"].asDouble(s.speed);
    const std::string ai = value["ai"].asString();
    s.ai = ai == "hostile"   ? CreationAi::Hostile
           : ai == "neutral" ? CreationAi::Neutral
                             : CreationAi::Passive;
    s.xp = value["xp"].asDouble(s.xp);
    s.group = value["group"].asString();
    const Json& drops = value["drops"];
    if (drops.isArray()) {
        for (const Json& row : drops.items()) {
            if (!row.isObject()) continue;
            CreationDrop drop;
            drop.petal = row["petal"].asString();
            drop.chance = row["chance"].asDouble(drop.chance);
            // Look up the tier.
            // Callback time O(log fields + bytes), space O(bytes).
            const auto tier = [&](const char* key, Rarity fallback) {
                Rarity out = fallback;
                return row[key].isString() && tryParseRarity(row[key].asString(), out) ? out : fallback;
            };
            drop.rarity = tier("rarity", drop.rarity);
            drop.minQuantity = row["minQuantity"].asInt(drop.minQuantity);
            drop.maxQuantity = row["maxQuantity"].asInt(drop.maxQuantity);
            drop.bonus = row["bonus"].asBool();
            drop.minMobRarity = tier("minMobRarity", drop.minMobRarity);
            drop.maxMobRarity = tier("maxMobRarity", drop.maxMobRarity);
            drop.sameTier = row["sameTier"].asBool();
            drop.fixedRarity = row["fixedRarity"].asBool();
            s.drops.push_back(std::move(drop));
        }
    }
    if (value["entry"].isObject()) s.entry = value["entry"].dump();
    return sanitizeCreationStats(kind, std::move(s));
}

// Read the skin from JSON.
// Time O(n^2 + T), space O(bytes + S) (amortized).
CustomSkin skinFromJson(const Json& value) {
    CustomSkin skin;
    if (!value.isObject()) return skin;
    skin.id = value["id"].asString();
    skin.name = value["name"].asString();
    skin.author = value["author"].asString();
    skin.createdAt = value["createdAt"].asDouble(0.0);
    skin.editedAt = value["editedAt"].asDouble(0.0);
    // An unknown kind is not a skin anybody may wear: such a row is left
    // without shapes below, which every reader already treats as no skin.
    if (!parseSkinKind(value["kind"].asString(), skin.kind)) return skin;
    if (skin.kind != SkinKind::Skin) skin.stats = creationStatsFromJson(skin.kind, value["stats"]);

    const Json& shapes = value["shapes"];
    if (!shapes.isArray()) return skin;
    for (const Json& j : shapes.items()) {
        if (!j.isObject()) continue;
        SkinShape s;
        if (!parseSkinShapeType(j["t"].asString(), s.t)) continue;
        s.x = j["x"].asDouble(0.0);
        s.y = j["y"].asDouble(0.0);
        s.r = j["r"].asDouble(0.0);
        s.rx = j["rx"].asDouble(0.0);
        s.ry = j["ry"].asDouble(0.0);
        s.x2 = j["x2"].asDouble(0.0);
        s.y2 = j["y2"].asDouble(0.0);
        s.cx1 = j["cx1"].asDouble(0.0);
        s.cy1 = j["cy1"].asDouble(0.0);
        s.cx2 = j["cx2"].asDouble(0.0);
        s.cy2 = j["cy2"].asDouble(0.0);
        s.rot = j["rot"].asDouble(0.0);
        s.fill = j["fill"].asString();
        s.stroke = j["stroke"].asString();
        s.sw = j["sw"].asDouble(0.0);
        if (!parseSkinGradient(j["grad"].asString(), s.grad)) s.grad = SkinGradient::None;
        s.fill2 = j["fill2"].asString();
        s.gangle = j["gangle"].asDouble(0.0);
        const Json& points = j["points"];
        if (points.isArray()) {
            for (const Json& p : points.items())
                s.points.push_back(p.asDouble(0.0));
        }
        SkinShape kept;
        // Everything on disk is re-sanitized on the way in: an older build --
        // this one's own past, or the TypeScript one that shared the file --
        // may have written a shape this one's limits no longer allow.
        if (sanitizeSkinShape(std::move(s), kept)) skin.shapes.push_back(std::move(kept));
    }
    return skin;
}

// Get the skin search needle.
// Time O(bytes), space O(bytes).
std::string skinSearchNeedle(const std::string& search) {
    std::string needle = lowerCase(trimmed(search));
    if (needle.size() > kMaxSkinSearchBytes) needle.resize(kMaxSkinSearchBytes);
    return needle;
}

// Check the skin matches search.
// Time O(bytes * pattern), space O(bytes).
bool skinMatchesSearch(const std::string& name, const std::string& author, const std::string& needle) {
    if (needle.empty()) return true;
    return lowerCase(name).find(needle) != std::string::npos ||
           lowerCase(author).find(needle) != std::string::npos;
}

} // namespace flix
