// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/game/config.h"
#include "shared/game/stats.h"
#include "shared/game/petal_effects.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <sstream>

#include "shared/core/file.h"
#include "shared/core/json.h"
#include "shared/core/text.h"
#include "shared/net/protocol.h"
#include "shared/game/worldgen.h"
#include "shared/game/universal_phase.h"

namespace flix {
namespace {

// ---------------------------------------------------------------------------
// Sanitisation limits
// ---------------------------------------------------------------------------
//
// Reject non-finite values before they reach the simulation. Leave room for
// intentional extremes like negative Glitch damage and Sparkle's huge hit.

/// Still far below the point where rarity multiplication threatens a double,
/// while admitting sparkle's authored 9,999,999,999 exactly.
constexpr double kMaxBaseStat = 1e12;

/// A petal whose slot takes longer than this to come back is a dead slot, not
/// a slow one. Explicit scaling can supply a longer base for special effects.
constexpr double kMaxCooldownMillis = 60000.0;

constexpr double kMinSize = 0.01;
constexpr double kMaxSize = 1000.0;

/// Any farther than this and the value is not a draw offset -- it is someone
/// pushing a sprite off the world to hide it.
constexpr double kMaxVisualOffset = 500.0;
/// A mob's offset is in drawn radii, not units: ten of them puts the art
/// clean off its own body, which is already past anything that is alignment.
constexpr double kMaxMobVisualOffset = 10.0;

constexpr double kMaxSpeedUnits = 1e4;
constexpr double kMaxDurationMillis = 600000.0;

/// A spawner ticking faster than this is a spawn loop, not a nest.
constexpr double kMinSpawnIntervalMillis = 50.0;

/// Poison the JSON writes per millisecond; a full second's worth is the cap.
constexpr double kMaxPoisonPerMillis = 1000.0;

/// Exact reflection overrides may amplify damage, while still rejecting
/// unbounded authored multipliers. The legacy linear curve remains capped at 1.
constexpr double kMaxReflectionDamageMultiplier = 1000.0;

/// A weaving shot crosses its own axis twice per cycle, and the server steps
/// 20 times a second. Ten cycles a second is the Nyquist point, where the
/// weave aliases into a straight line with jitter on it; half of that still
/// leaves four samples a cycle, which draws as a curve.
constexpr double kMaxWaveFrequency = 5.0;

/// Amplitude is in multiples of the shot's own radius. A hundred of them is
/// already a shot travelling sideways faster than it travels forward.
constexpr double kMaxWaveAmplitude = 100.0;

/// A bad file could otherwise turn into a million strings. The warnings are a
/// report for a human, and a human stops reading long before this.
constexpr std::size_t kMaxWarnings = 512;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

/// Short-form number for a warning line. std::to_string would render -1e100
/// as a hundred and one digits.
/// Get the number.
/// Time O(bytes), space O(bytes).
std::string num(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%g", v);
    return buf;
}

// Get the type name.
// Time O(1), space O(1).
const char* typeName(const Json& v) {
    switch (v.type()) {
        case Json::Type::Null:
            return "null";
        case Json::Type::Bool:
            return "a boolean";
        case Json::Type::Number:
            return "a number";
        case Json::Type::String:
            return "a string";
        case Json::Type::Array:
            return "an array";
        case Json::Type::Object:
            return "an object";
    }
    return "unknown";
}

// Join the path.
// Time O(bytes), space O(bytes).
std::string joinPath(const std::string& dir, const char* file) {
    if (dir.empty()) return file;
    return dir.back() == '/' ? dir + file : dir + "/" + file;
}

/// Reading context: which entry is being parsed, and where its complaints go.
struct Ctx {
    std::vector<std::string>& warnings;
    std::vector<std::string>& errors;
    std::string subject;

    // Warn the context.
    // Time O(bytes), space O(bytes) (amortized).
    void warn(const std::string& text) {
        if (warnings.size() >= kMaxWarnings) return;
        warnings.push_back(subject + ": " + text);
    }

    /// A defect the entry cannot be loaded around, as opposed to one it can be
    /// loaded despite. Nothing here throws or returns early: the parse runs to
    /// the end so that a file with ten missing prices reports ten of them
    /// rather than the first, and loadFiles() refuses the whole load
    /// afterwards.
    /// Report the failure.
    /// Time O(bytes), space O(bytes) (amortized).
    void fail(const std::string& text) {
        if (errors.size() >= kMaxWarnings) return;
        errors.push_back(subject + ": " + text);
    }

    /// A number that MUST be there: absent, wrong-typed or out of range is a
    /// failed load rather than a default quietly standing in for it.
    /// Get the required.
    /// Time O(log fields + bytes), space O(bytes).
    double required(const Json& obj, const char* key, double lo, double hi) {
        if (!obj.contains(key)) {
            fail(std::string("has no ") + key);
            return lo;
        }
        const Json& node = obj[key];
        if (!node.isNumber()) {
            fail(std::string(key) + " is " + typeName(node) + ", not a number");
            return lo;
        }
        const double v = node.asDouble();
        if (!std::isfinite(v) || v < lo || v > hi) {
            fail(std::string(key) + " is " + num(v) + ", outside [" + num(lo) + ", " + num(hi) + "]");
            return lo;
        }
        return v;
    }

    /// A number forced into [lo, hi].
    ///
    /// An absent key is a default and says nothing. A key that is present but
    /// is not a finite number in range is a defect in the data, and is
    /// reported with the value that caused it.
    /// Get the range.
    /// Time O(log fields + bytes), space O(bytes).
    double range(const Json& obj, const char* key, double fallback, double lo, double hi) {
        if (!obj.contains(key)) return fallback;
        const Json& node = obj[key];
        if (!node.isNumber()) {
            warn(std::string(key) + " is " + typeName(node) + "; using " + num(fallback));
            return fallback;
        }
        const double v = node.asDouble();
        if (!std::isfinite(v)) {
            warn(std::string(key) + " is not a finite number; using " + num(fallback));
            return fallback;
        }
        if (v < lo) {
            warn(std::string(key) + " is " + num(v) + ", below the sane minimum " + num(lo) +
                 "; using " + num(lo));
            return lo;
        }
        if (v > hi) {
            warn(std::string(key) + " is " + num(v) + ", above the sane maximum " + num(hi) +
                 "; using " + num(hi));
            return hi;
        }
        return v;
    }

    // Get the integer.
    // Time O(log fields + bytes), space O(bytes).
    int integer(const Json& obj, const char* key, int fallback, int lo, int hi) {
        const double v = range(obj, key, static_cast<double>(fallback), static_cast<double>(lo),
                               static_cast<double>(hi));
        return static_cast<int>(std::lround(v));
    }

    // Check whether the context is boolean.
    // Time O(log fields + bytes), space O(bytes).
    bool boolean(const Json& obj, const char* key, bool fallback = false) {
        if (!obj.contains(key)) return fallback;
        const Json& node = obj[key];
        if (!node.isBool()) {
            warn(std::string(key) + " is " + typeName(node) + ", not true or false; ignored");
            return fallback;
        }
        return node.asBool();
    }

    // Get the text.
    // Time O(log fields + bytes), space O(bytes).
    std::string text(const Json& obj, const char* key, const std::string& fallback = {}) {
        if (!obj.contains(key)) return fallback;
        const Json& node = obj[key];
        if (!node.isString()) {
            warn(std::string(key) + " is " + typeName(node) + ", not a string; ignored");
            return fallback;
        }
        return node.asString();
    }

    /// A speed field. A negative speed is a direction, and direction is the
    /// AI's business -- `moth` ships -0.48 to mean "runs away", which the flee
    /// behaviour already expresses. Keep the magnitude.
    /// Get the speed.
    /// Time O(bytes + log fields), space O(bytes).
    double speed(const Json& obj, const char* key) {
        double v = range(obj, key, 0.0, -kMaxSpeedUnits, kMaxSpeedUnits);
        if (v < 0.0) {
            warn(std::string(key) + " is " + num(v) + "; a speed is a magnitude, so using " + num(-v));
            v = -v;
        }
        return v;
    }

    // Look up the rarity.
    // Time O(bytes + log fields), space O(bytes).
    Rarity rarity(const Json& obj, const char* key, Rarity fallback = Rarity::Common) {
        const std::string name = text(obj, key);
        if (name.empty()) return fallback;
        Rarity parsed = fallback;
        if (tryParseRarity(name, parsed)) return parsed;
        warn(std::string(key) + " names an unknown rarity '" + name + "'; using " +
             rarityName(fallback));
        return fallback;
    }

    /// Resolves a content id to its index, complaining when it names nothing.
    /// Get the link.
    /// Time O(bytes), space O(bytes) (expected).
    std::uint16_t link(const std::unordered_map<std::string, std::uint16_t>& table,
                       const std::string& id, const char* what) {
        if (id.empty()) return kInvalidIndex;
        auto it = table.find(id);
        if (it == table.end()) {
            warn(std::string(what) + " '" + id + "' is not defined; the reference is dropped");
            return kInvalidIndex;
        }
        return it->second;
    }
};

// ---------------------------------------------------------------------------
// Colours
// ---------------------------------------------------------------------------

/// Parses `#rgb`, `#rrggbb`, `#rrggbbaa`, `rgb(...)` and `rgba(...)` into
/// 0xRRGGBBAA. `bubble` is genuinely `rgba(255, 255, 255, 0)` and means it, so
/// alpha is carried rather than assumed opaque.
/// Parse the color.
/// Time O(items + bytes^2), space O(bytes) (amortized).
bool parseColor(const std::string& in, Rgba& out) {
    std::string s;
    s.reserve(in.size());
    for (const char c : in) {
        if (c != ' ' && c != '\t') s.push_back(c);
    }
    if (s.size() >= 2 && s[0] == '#') {
        const std::string body = s.substr(1);
        int d[8];
        if (body.size() != 3 && body.size() != 6 && body.size() != 8) return false;
        for (std::size_t i = 0; i < body.size(); ++i) {
            d[i] = hexDigit(body[i]);
            if (d[i] < 0) return false;
        }
        if (body.size() == 3) {
            // Expand a four-bit color channel to eight bits.
            // Callback time O(1), space O(1).
            const auto expand = [&](int i) { return static_cast<std::uint32_t>(d[i] * 17); };
            out = (expand(0) << 24) | (expand(1) << 16) | (expand(2) << 8) | 0xFFu;
        } else {
            const std::uint32_t r = static_cast<std::uint32_t>(d[0] * 16 + d[1]);
            const std::uint32_t g = static_cast<std::uint32_t>(d[2] * 16 + d[3]);
            const std::uint32_t b = static_cast<std::uint32_t>(d[4] * 16 + d[5]);
            const std::uint32_t a =
                body.size() == 8 ? static_cast<std::uint32_t>(d[6] * 16 + d[7]) : 0xFFu;
            out = (r << 24) | (g << 16) | (b << 8) | a;
        }
        return true;
    }

    const bool hasAlpha = s.rfind("rgba(", 0) == 0;
    if (!hasAlpha && s.rfind("rgb(", 0) != 0) return false;
    const std::size_t open = s.find('(');
    const std::size_t close = s.find(')', open);
    if (close == std::string::npos) return false;
    double parts[4] = {0, 0, 0, 1};
    int count = 0;
    std::stringstream fields(s.substr(open + 1, close - open - 1));
    std::string field;
    while (std::getline(fields, field, ',') && count < 4) {
        char* end = nullptr;
        const double v = std::strtod(field.c_str(), &end);
        if (end == field.c_str() || !std::isfinite(v)) return false;
        parts[count++] = v;
    }
    if (count < 3 || (hasAlpha && count < 4)) return false;
    // Process the next byte.
    // Callback time O(1), space O(1).
    const auto byte = [](double v, double scale) {
        return static_cast<std::uint32_t>(clamp(v * scale, 0.0, 255.0) + 0.5);
    };
    out = (byte(parts[0], 1.0) << 24) | (byte(parts[1], 1.0) << 16) | (byte(parts[2], 1.0) << 8) |
          byte(parts[3], 255.0);
    return true;
}

// Read the color.
// Time O(log fields + items + bytes^2), space O(bytes).
Rgba readColor(Ctx& ctx, const Json& obj, const char* key, std::string& raw) {
    raw = ctx.text(obj, key);
    if (raw.empty()) return kOpaqueWhite;
    Rgba packed = kOpaqueWhite;
    if (!parseColor(raw, packed)) {
        ctx.warn(std::string(key) + " '" + raw + "' is not a colour; using white");
        return kOpaqueWhite;
    }
    return packed;
}

// ---------------------------------------------------------------------------
// Enum parsing
// ---------------------------------------------------------------------------

// Parse the AI.
// Time O(bytes), space O(bytes).
AiKind parseAi(Ctx& ctx, const std::string& text) {
    if (text == "passive") return AiKind::Passive;
    if (text == "neutral") return AiKind::Neutral;
    if (text == "hostile") return AiKind::Hostile;
    if (text == "sandstorm") return AiKind::Sandstorm;
    if (text == "stationary") return AiKind::Stationary;
    ctx.warn("ai_type '" + text + "' is not a behaviour this build knows; treating it as neutral");
    return AiKind::Neutral;
}

// Parse the equip flags.
// Time O(1), space O(1).
std::uint16_t parseEquipFlags(const std::string& text) {
    if (text == "Cutter") return EquipCutter;
    if (text == "ThirdEye") return EquipThirdEye;
    if (text == "Observer") return EquipObserver;
    if (text == "Antennae") return EquipAntennae;
    if (text == "Test1") return EquipTest1;
    if (text == "Crown") return EquipCrown;
    if (text == "Disc") return EquipDisc;
    if (text == "Bandage") return EquipBandage;
    // No flag is a perfectly good outcome for an ordinary petal.
    return EquipNone;
}

// ---------------------------------------------------------------------------
// Nested specs
// ---------------------------------------------------------------------------

// Parse the projectile reflection.
// Time O(log fields + bytes), space O(bytes).
ProjectileReflectionSpec parseProjectileReflection(Ctx& ctx, const Json& owner) {
    ProjectileReflectionSpec spec;
    if (!owner.contains("projectileReflection")) return spec;
    const Json& node = owner["projectileReflection"];
    if (!node.isObject()) {
        ctx.warn(std::string("projectileReflection is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.present = true;
    spec.speedMultiplier = ctx.range(node, "speedMultiplier", 1.5, 1.0, 10.0);
    spec.speedMultiplierPerRarity = ctx.range(node, "speedMultiplierPerRarity", 0.25, 0.0, 1.0);
    spec.damageMultiplier = ctx.range(node, "damageMultiplier", 0.1, 0.0, 1.0);
    spec.damageMultiplierPerRarity = ctx.range(node, "damageMultiplierPerRarity", 0.1, 0.0, 1.0);
    spec.damageCap = ctx.range(node, "damageCap", 0.0, 0.0, kMaxBaseStat);
    if (node.contains("damageMultiplierByRarity")) {
        const Json& shares = node["damageMultiplierByRarity"];
        if (!shares.isObject()) {
            ctx.warn(std::string("damageMultiplierByRarity is ") + typeName(shares) +
                     ", not an object; ignored");
        } else {
            for (int tier = 0; tier < kLadderRarityCount; ++tier) {
                const char* name = kRarityNames[static_cast<std::size_t>(tier)];
                if (!shares.contains(name)) continue;
                const double fallback =
                    std::min(1.0, spec.damageMultiplier + spec.damageMultiplierPerRarity * tier);
                spec.damageMultiplierByRarity[static_cast<std::size_t>(tier)] =
                    ctx.range(shares, name, fallback, 0.0, kMaxReflectionDamageMultiplier);
            }
        }
    }
    if (node.contains("bodyDamageMultiplierByRarity")) {
        const Json& shares = node["bodyDamageMultiplierByRarity"];
        if (!shares.isObject()) {
            ctx.warn(std::string("bodyDamageMultiplierByRarity is ") + typeName(shares) +
                     ", not an object; ignored");
        } else {
            for (int tier = 0; tier < kLadderRarityCount; ++tier) {
                const char* name = kRarityNames[static_cast<std::size_t>(tier)];
                if (!shares.contains(name)) continue;
                spec.bodyDamageMultiplierByRarity[static_cast<std::size_t>(tier)] =
                    ctx.range(shares, name, 1.0, 0.0, kMaxReflectionDamageMultiplier);
            }
        }
    }
    spec.reloadDivisorPerRarity = ctx.range(node, "reloadDivisorPerRarity", 1.35, 1.0, 2.0);
    if (node.contains("reloadReductionMillisByRarity")) {
        const Json& reductions = node["reloadReductionMillisByRarity"];
        if (!reductions.isObject()) {
            ctx.warn(std::string("reloadReductionMillisByRarity is ") + typeName(reductions) +
                     ", not an object; ignored");
        } else {
            for (int tier = 0; tier < kRarityCount; ++tier) {
                const char* name = kRarityNames[static_cast<std::size_t>(tier)];
                spec.reloadReductionMillisByRarity[static_cast<std::size_t>(tier)] =
                    ctx.range(reductions, name, 0.0, 0.0, kMaxDurationMillis);
            }
        }
    }
    return spec;
}

// Parse the projectile.
// Time O(log fields + bytes), space O(bytes).
ProjectileSpec parseProjectile(Ctx& ctx, const Json& owner,
                               const std::unordered_map<std::string, std::uint16_t>* petalIds,
                               const std::unordered_map<std::string, std::uint16_t>* mobIds = nullptr) {
    ProjectileSpec spec;
    if (!owner.contains("projectile")) return spec;
    const Json& node = owner["projectile"];
    if (!node.isObject()) {
        ctx.warn(std::string("projectile is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.present = true;
    spec.count = ctx.integer(node, "count", 1, 1, 64);
    spec.distance = ctx.range(node, "distance", 0.0, 0.0, kWorldSize);
    spec.speed = ctx.range(node, "speed", 0.0, 0.0, kMaxSpeedUnits);
    spec.seekRange = ctx.range(node, "seekRange", 0.0, 0.0, kWorldSize);
    // An omitted cone is a quarter turn, not "home on anything": the reference
    // defaults it at the firing site and a seeking shot only ever corrects
    // toward something already roughly ahead of it.
    spec.seekCone = ctx.range(node, "seekCone", kPi * 0.25, 0.0, kPi);

    // The step between adjacent shots, in RADIANS, used exactly as written.
    // `flower` ships 72, which looks like degrees and is not: the reference
    // feeds the raw number to cos/sin, so its five shots wrap to roughly
    // {+0.51, -2.89, 0, +2.89, -0.51} rad off the bearing. Reading it as
    // degrees produces a tidy five-way star that hits different mobs.
    spec.spreadAngle = ctx.range(node, "spreadAngle", 0.2, -1e4, 1e4);
    if (node.contains("fanAngle")) {
        spec.fanAngle = ctx.range(node, "fanAngle", 0.0, 0.0, kTau);
    }

    // Sequential shots off one cooldown; see ProjectileSpec. The interval is
    // only read when there is a burst to space out, and an omitted one is the
    // default rather than zero: a burst fired on consecutive ticks is a single
    // fat shot as far as the player can see.
    spec.armMillis = ctx.range(node, "armDelay", kDefaultProjectileArmMillis, 0.0, 60000.0);
    spec.burstCount = ctx.integer(node, "burstCount", 1, 1, 16);
    spec.burstIntervalMillis =
        spec.burstCount > 1
            ? ctx.range(node, "burstInterval", kDefaultBurstIntervalMillis, 1.0, 10000.0)
            : 0.0;

    if (petalIds != nullptr) {
        spec.ammoPetalId = ctx.text(node, "petalType");
        spec.ammoPetalIndex = ctx.link(*petalIds, spec.ammoPetalId, "projectile petalType");
    }
    // A cap is only read beside a summon that resolved, so a mob named wrong
    // leaves a plain shot rather than one that summons nothing up to a cap.
    if (mobIds != nullptr) {
        spec.summonMobId = ctx.text(node, "summonMobType");
        spec.summonMobIndex = ctx.link(*mobIds, spec.summonMobId, "projectile summonMobType");
        spec.summonMax =
            spec.summonMobIndex != kInvalidIndex ? ctx.integer(node, "summonMax", 1, 1, 64) : 0;
    }
    return spec;
}

// Parse the petal ring.
// Time O(log fields + entries * bytes + T), space O(bytes + S) (amortized).
PetalRingSpec parsePetalRing(Ctx& ctx, const Json& owner,
                             const std::unordered_map<std::string, std::uint16_t>& petalIds) {
    PetalRingSpec spec;
    if (!owner.contains("petal_ring")) return spec;
    const Json& node = owner["petal_ring"];
    if (!node.isObject()) {
        ctx.warn(std::string("petal_ring is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.petalId = ctx.text(node, "petalType");
    spec.petalIndex = ctx.link(petalIds, spec.petalId, "petal_ring petalType");
    spec.count = ctx.integer(node, "count", 0, 0, 64);
    spec.combatOrbit = ctx.boolean(node, "combatOrbit");
    spec.countPerRarity = ctx.integer(node, "countPerRarity", 0, 0, 16);
    spec.maxCount = ctx.integer(node, "maxCount", 64, 1, 64);
    spec.orbitSpeed = ctx.range(node, "orbitSpeed", 1.5, 0.0, 10.0);
    spec.reloadMillis = ctx.range(node, "reloadMillis", 2500, 250, 60000);
    for (const Json& entry : node["petalTypes"].items()) {
        const auto index = ctx.link(petalIds, entry.asString(), "petal_ring petalTypes");
        if (index != kInvalidIndex) spec.petalIndices.push_back(index);
    }
    spec.orbitScale = ctx.range(node, "orbit", kMobPetalRingOrbitScale, 0.0, 16.0);
    spec.petalScale = ctx.range(node, "petalScale", kMobPetalRingPetalScale, 0.0, 16.0);
    spec.hitScale = ctx.range(node, "hitScale", kMobPetalRingHitScale, 0.0, 16.0);
    // Both default to what the ring already did, so a ring that says neither
    // draws exactly as it did before either was a knob.
    spec.spins = ctx.boolean(node, "spin", true);
    spec.followRotation = ctx.boolean(node, "follow", false);
    spec.flowerFace = ctx.boolean(node, "face");
    if (node.contains("faceColor")) {
        std::string raw;
        spec.faceColor = readColor(ctx, node, "faceColor", raw) >> 8;
    }
    spec.squareEyes = ctx.boolean(node, "squareEyes", true);
    spec.leaves = ctx.integer(node, "leaves", 0, 0, 32);
    spec.shootOnHit = ctx.boolean(node, "shootOnHit");
    spec.shotSpeed = ctx.range(node, "shotSpeed", 0.0, 0.0, kMaxSpeedUnits);
    spec.shotDistance = ctx.range(node, "shotDistance", 0.0, 0.0, kWorldSize);
    spec.present = spec.petalIndex != kInvalidIndex && spec.count > 0;
    // A face and no petals: drawn, and nothing else. See PetalRingSpec.
    if (!spec.present && spec.flowerFace && spec.petalId.empty()) {
        spec.present = true;
        spec.count = 0;
        spec.countPerRarity = 0;
        spec.combatOrbit = false;
        spec.shootOnHit = false;
        return spec;
    }
    // A ring that is ammunition has to hold still. Everything the server does
    // with one -- placing a seat to collide from, knowing which seat a shed
    // seed left -- needs the petals to be where it says they are, and a
    // spinning ring's phase is the viewer's own clock. Refused here, once, so
    // no pass downstream has to carry the combination.
    if (spec.combatOrbit) spec.shootOnHit = false;
    if (spec.shootOnHit && spec.spins) {
        ctx.warn("petal_ring is shootOnHit but spins; a ring that is ammunition must "
                 "declare \"spin\": false. Treating it as decoration");
        spec.shootOnHit = false;
    }
    return spec;
}

// Parse the periodic spawn.
// Time O(log fields + bytes), space O(bytes).
PeriodicSpawnSpec parsePeriodicSpawn(Ctx& ctx, const Json& owner,
                                     const std::unordered_map<std::string, std::uint16_t>& mobIds) {
    PeriodicSpawnSpec spec;
    if (!owner.contains("periodic_spawn")) return spec;
    const Json& node = owner["periodic_spawn"];
    if (!node.isObject()) {
        ctx.warn(std::string("periodic_spawn is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.mobId = ctx.text(node, "mobType");
    spec.mobIndex = ctx.link(mobIds, spec.mobId, "periodic_spawn mobType");
    spec.intervalMillis = ctx.range(node, "intervalMs", kMinSpawnIntervalMillis,
                                    kMinSpawnIntervalMillis, kMaxDurationMillis);
    spec.lifetimeMillis = ctx.range(node, "lifetimeMs", 0.0, 0.0, kMaxDurationMillis);
    spec.maxAlive = ctx.integer(node, "maxAlive", 0, 0, 1000);
    spec.rarityOffset =
        ctx.integer(node, "spawnRarityOffset", 0, -(kLadderRarityCount - 1), kLadderRarityCount - 1);
    spec.present = spec.mobIndex != kInvalidIndex && spec.maxAlive > 0;
    return spec;
}

// Parse the death spawn.
// Time O(log fields + bytes), space O(bytes).
DeathSpawnSpec parseDeathSpawn(Ctx& ctx, const Json& owner,
                               const std::unordered_map<std::string, std::uint16_t>& mobIds) {
    DeathSpawnSpec spec;
    if (!owner.contains("death_spawn")) return spec;
    const Json& node = owner["death_spawn"];
    if (!node.isObject()) {
        ctx.warn(std::string("death_spawn is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.mobId = ctx.text(node, "mobType");
    spec.sameRarity = ctx.boolean(node, "sameRarity");
    spec.mobIndex = ctx.link(mobIds, spec.mobId, "death_spawn mobType");
    spec.chance = ctx.range(node, "chance", 1.0, 0.0, 1.0);
    spec.count = ctx.integer(node, "count", 1, 0, 100);
    spec.present = spec.mobIndex != kInvalidIndex && spec.count > 0 && spec.chance > 0.0;
    return spec;
}

/// A trigger gap this many of the nest's own radii wide reaches past the
/// screen of anyone standing next to a big hole.
constexpr double kMaxAmbushTriggerRadiusScale = 20.0;

// Parse the ambush.
// Time O(log fields + bytes), space O(bytes).
AmbushSpec parseAmbush(Ctx& ctx, const Json& owner,
                       const std::unordered_map<std::string, std::uint16_t>& mobIds) {
    AmbushSpec spec;
    if (!owner.contains("ambush")) return spec;
    const Json& node = owner["ambush"];
    if (!node.isObject()) {
        ctx.warn(std::string("ambush is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.mobId = ctx.text(node, "mobType");
    spec.mobIndex = ctx.link(mobIds, spec.mobId, "ambush mobType");
    spec.count = ctx.integer(node, "count", 0, 0, 1000);
    spec.triggerRadiusScale =
        ctx.range(node, "triggerRadiusScale", 0.0, 0.0, kMaxAmbushTriggerRadiusScale);
    spec.present = spec.mobIndex != kInvalidIndex && spec.count > 0;
    return spec;
}

// Parse the dungeon.
// Time O(log fields + items * bytes + T), space O(bytes + S) (amortized).
DungeonSpec parseDungeon(Ctx& ctx, const Json& owner,
                         const std::unordered_map<std::string, std::uint16_t>& mobIds) {
    DungeonSpec spec;
    if (!owner.contains("dungeon")) return spec;
    const Json& node = owner["dungeon"];
    if (!node.isObject()) {
        ctx.warn(std::string("dungeon is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.mapId = ctx.text(node, "map");
    if (spec.mapId.empty()) {
        ctx.warn("dungeon names no map; ignored");
        return spec;
    }
    spec.portal = ctx.boolean(node, "portal");
    spec.mobsPerRegion = ctx.integer(node, "mobsPerRegion", 0, 0, 200);
    if (spec.mobsPerRegion > 0 && !node.contains("brood")) {
        spec.present = true;
        return spec;
    }
    const Json& brood = node["brood"];
    if (!brood.isArray()) {
        ctx.warn(std::string("dungeon brood is ") + typeName(brood) + ", not a list; ignored");
        return spec;
    }
    for (const Json& row : brood.items()) {
        if (!row.isObject()) {
            ctx.warn(std::string("a dungeon brood row is ") + typeName(row) +
                     ", not an object; ignored");
            continue;
        }
        DungeonSpec::Entry entry;
        entry.mobId = ctx.text(row, "mobType");
        entry.mobIndex = ctx.link(mobIds, entry.mobId, "dungeon brood mobType");
        entry.count = ctx.integer(row, "count", 1, 0, 200);
        entry.door = ctx.text(row, "door");
        if (entry.mobIndex != kInvalidIndex && entry.count > 0) spec.brood.push_back(entry);
    }
    spec.present = !spec.brood.empty() || spec.mobsPerRegion > 0;
    return spec;
}

// Parse the lightning.
// Time O(log fields + bytes), space O(bytes).
LightningSpec parseLightning(Ctx& ctx, const Json& owner) {
    LightningSpec spec;
    if (!owner.contains("lightning")) return spec;
    const Json& node = owner["lightning"];
    if (!node.isObject()) {
        ctx.warn(std::string("lightning is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.radius = ctx.range(node, "radius", 0.0, 0.0, kWorldSize);
    spec.damage = ctx.range(node, "damage", 0.0, 0.0, kMaxBaseStat);
    spec.onContact = ctx.boolean(node, "onContact");
    // An omitted `range` is the strike's own reach -- a mob that states only
    // how far its shock carries strikes at exactly the flowers the shock would
    // reach, which is the whole of what a jellyfish wants and one number to
    // author instead of two that have to be kept in step -- UNLESS the mob
    // already named a trigger. A firefly writes `onContact` and nothing else
    // and means exactly that: it shocks what touches it and never reaches out.
    spec.strikeRange = ctx.range(node, "range", spec.onContact ? 0.0 : spec.radius, 0.0, kWorldSize);
    spec.cooldownMillis = ctx.range(node, "cooldownMs", 0.0, 0.0, kMaxDurationMillis);
    // A strike with no reach is not a strike. Both triggers measure from the
    // bolt outwards, so a zero radius would land on nobody however it fired.
    spec.present = spec.radius > 0.0 && (spec.onContact || spec.strikeRange > 0.0);
    return spec;
}

/// A web as large as this many of its layer's own body radii is not a web any
/// more, it is the whole screen.
constexpr double kMaxWebRadiusScale = 20.0;

// Parse the web.
// Time O(log fields + bytes), space O(bytes).
WebSpec parseWeb(Ctx& ctx, const Json& owner) {
    WebSpec spec;
    if (!owner.contains("web")) return spec;
    const Json& node = owner["web"];
    if (!node.isObject()) {
        ctx.warn(std::string("web is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.intervalMillis =
        ctx.range(node, "intervalMs", 1000.0, kMinSpawnIntervalMillis, kMaxDurationMillis);
    spec.lifetimeMillis = ctx.range(node, "lifetimeMs", 10000.0, 0.0, kMaxDurationMillis);
    spec.radiusScale = ctx.range(node, "radiusScale", 0.0, 0.0, kMaxWebRadiusScale);
    spec.slowFactor = ctx.range(node, "slowFactor", 0.5, 0.0, 1.0);
    spec.minRarity = ctx.rarity(node, "minRarity");
    // A web nobody can stand in, that never lasts, or that slows nothing is
    // not a web; refused here so the AI never lays one.
    spec.present = spec.radiusScale > 0.0 && spec.lifetimeMillis > 0.0 && spec.slowFactor < 1.0;
    return spec;
}

// Parse the drop projectile.
// Time O(log fields + bytes), space O(bytes).
DropProjectileSpec parseDropProjectile(Ctx& ctx, const Json& owner,
                                       const std::unordered_map<std::string, std::uint16_t>& petalIds) {
    DropProjectileSpec spec;
    if (!owner.contains("dropProjectile")) return spec;
    const Json& node = owner["dropProjectile"];
    if (!node.isObject()) {
        ctx.warn(std::string("dropProjectile is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.petalId = ctx.text(node, "petalType");
    spec.petalIndex = ctx.link(petalIds, spec.petalId, "dropProjectile petalType");
    // Defaults are the bumble bee's pollen: one a second, each lying three.
    spec.intervalMillis =
        ctx.range(node, "intervalMs", 1000.0, kMinSpawnIntervalMillis, kMaxDurationMillis);
    spec.lifetimeMillis = ctx.range(node, "lifetimeMs", 3000.0, 0.0, kMaxDurationMillis);
    // Nothing to drop, or a drop that is gone the tick it lands, is refused
    // here so the AI never lays one.
    spec.present = spec.petalIndex != kInvalidIndex && spec.lifetimeMillis > 0.0;
    return spec;
}

// Parse the recover.
// Time O(log fields + bytes), space O(bytes).
RecoverSpec parseRecover(Ctx& ctx, const Json& owner) {
    RecoverSpec spec;
    if (!owner.contains("recover")) return spec;
    const Json& node = owner["recover"];
    if (!node.isObject()) {
        ctx.warn(std::string("recover is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    // Defaults are the starfish's: under 40%, whole again ten seconds later.
    spec.belowFraction = ctx.range(node, "below", 0.4, 0.0, 1.0);
    spec.durationMillis = ctx.range(node, "durationMs", 10000.0, 0.0, kMaxDurationMillis);
    // A line nothing falls under, or a heal that lands all at once, is refused
    // here so the AI never starts one.
    spec.present = spec.belowFraction > 0.0 && spec.durationMillis > 0.0;
    return spec;
}

// Parse the jump.
// Time O(log fields + bytes), space O(bytes).
JumpSpec parseJump(Ctx& ctx, const Json& owner) {
    JumpSpec spec;
    if (!owner.contains("jump")) return spec;
    const Json& node = owner["jump"];
    if (!node.isObject()) {
        ctx.warn(std::string("jump is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    // Defaults are the shell's: 50 units a jump, a second on the ground
    // between them.
    spec.distance = ctx.range(node, "distance", 50.0, 0.0, kWorldSize);
    spec.pauseMillis = ctx.range(node, "pauseMs", 1000.0, 0.0, kMaxDurationMillis);
    // A jump that goes nowhere would leave the mob sitting still for good,
    // target or not.
    spec.present = spec.distance > 0.0;
    return spec;
}

// Parse the disguise.
// Time O(log fields + bytes), space O(bytes).
DisguiseSpec parseDisguise(Ctx& ctx, const Json& owner,
                           const std::unordered_map<std::string, std::uint16_t>& mobIds) {
    DisguiseSpec spec;
    if (!owner.contains("disguise")) return spec;
    const Json& node = owner["disguise"];
    if (!node.isObject()) {
        ctx.warn(std::string("disguise is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.mobId = ctx.text(node, "as");
    spec.mobIndex = ctx.link(mobIds, spec.mobId, "disguise as");
    spec.speed = ctx.speed(node, "speed");
    spec.hideRotation = ctx.boolean(node, "hideRotation");
    spec.present = spec.mobIndex != kInvalidIndex;
    return spec;
}

// Parse the radiation.
// Time O(log fields + bytes), space O(bytes).
RadiationSpec parseRadiation(Ctx& ctx, const Json& owner) {
    RadiationSpec spec;
    if (!owner.contains("radiation")) return spec;
    const Json& node = owner["radiation"];
    if (!node.isObject()) {
        ctx.warn(std::string("radiation is ") + typeName(node) + ", not an object; ignored");
        return spec;
    }
    spec.radius = ctx.range(node, "radius", 0.0, 0.0, kWorldSize);
    spec.intervalMillis = ctx.range(node, "intervalMs", kMinSpawnIntervalMillis,
                                    kMinSpawnIntervalMillis, kMaxDurationMillis);
    spec.poisonDurationMillis = ctx.range(node, "poisonDurationMs", 0.0, 0.0, kMaxDurationMillis);
    spec.selfPoisonScale = ctx.range(node, "selfPoisonScale", 0.0, 0.0, 100.0);
    spec.present = spec.radius > 0.0;
    return spec;
}

// Parse the modifiers.
// Time O(log fields + keys * bytes), space O(bytes).
PetalModifiers parseModifiers(Ctx& ctx, const Json& owner) {
    PetalModifiers mods;
    if (!owner.contains("playerModifiers")) return mods;
    const Json& node = owner["playerModifiers"];
    if (!node.isObject()) {
        ctx.warn(std::string("playerModifiers is ") + typeName(node) + ", not an object; ignored");
        return mods;
    }
    // Multipliers may be negative on purpose: a -1 rotationSpeed reverses the
    // ring rather than slowing it.
    mods.maxHealth = ctx.range(node, "maxHealth", 1.0, -100.0, 100.0);
    mods.speed = ctx.range(node, "speed", 1.0, -100.0, 100.0);
    mods.rotationSpeed = ctx.range(node, "rotationSpeed", 1.0, -100.0, 100.0);
    mods.playerRadius = ctx.range(node, "playerRadius", 1.0, -100.0, 100.0);
    mods.damage = ctx.range(node, "damage", 1.0, -100.0, 100.0);
    // Not signed like the others: a negative notice range means nothing.
    // Below 1 it hides the flower (poo), above 1 it draws mobs in (bulb); mob
    // AI widens its broadphase query by the largest one worn.
    mods.aggroRange = ctx.range(node, "aggroRange", 1.0, 0.0, 10.0);

    mods.attackRange = ctx.range(node, "attackRange", 0.0, 0.0, kWorldSize);
    mods.luck = ctx.range(node, "luck", 0.0, -100.0, 100.0);
    mods.magnetism = ctx.range(node, "magnetism", 0.0, 0.0, kWorldSize);
    mods.aggroRadius = ctx.range(node, "aggroRadius", 0.0, -kWorldSize, kWorldSize);
    mods.petalAttractionRadius = ctx.range(node, "petalAttractionRadius", 0.0, 0.0, kWorldSize);
    mods.poisonArmor = ctx.range(node, "poisonArmor", 0.0, 0.0, kMaxBaseStat);
    mods.evasion = ctx.range(node, "evasion", 0.0, 0.0, 1.0);
    mods.damageReflection = ctx.range(node, "damageReflection", 0.0, 0.0, 1.0);

    for (const std::string& key : node.keys()) {
        static const char* kKnown[] = {
            "maxHealth",
            "speed",
            "attackRange",
            "rotationSpeed",
            "playerRadius",
            "damage",
            "aggroRange",
            "luck",
            "magnetism",
            "aggroRadius",
            "petalAttractionRadius",
            "poisonArmor",
            "evasion",
            "damageReflection",
        };
        bool known = false;
        for (const char* k : kKnown)
            known = known || key == k;
        if (!known) ctx.warn("playerModifiers has an unknown key '" + key + "'; ignored");
    }
    return mods;
}

// ---------------------------------------------------------------------------
// Entries
// ---------------------------------------------------------------------------

/// Reads one mob's `groups` and files it into the registry's group table.
///
/// The groups are the union of the names the mobs use, in first-mention order,
/// which is why this both reads and WRITES: there is no separate list of legal
/// group names to check against, and inventing one would mean a new group had
/// to be declared in two places.
///
/// Two spellings, because they answer different questions:
///
///   "groups": ["garden", "jungle"]          -- in both, at `spawn_weight`
///   "groups": {"garden": 1, "jungle": 0.4}  -- weighted per group
///
/// A weight of zero is meaningful and kept: a centipede's body segments belong
/// to the garden -- tools and the editor should say so -- but are only ever
/// spawned by the head, never rolled.
/// Parse the mob groups.
/// Time O(n^3), space O(bytes).
void parseMobGroups(Ctx& ctx, MobConfig& m, std::uint16_t mobIndex, const Json& src,
                    std::vector<MobGroup>& groups,
                    std::unordered_map<std::string, std::uint16_t>& groupIds) {
    if (!src.contains("groups")) return;
    const Json& node = src["groups"];

    // Add the next entry.
    // Callback time O(groups * bytes), space O(bytes) (expected, amortized).
    const auto add = [&](const std::string& name, double weight) {
        if (name.empty()) {
            ctx.warn("has a group with no name; ignored");
            return;
        }
        if (!std::isfinite(weight) || weight < 0.0) {
            ctx.warn("group '" + name + "' has a weight of " + num(weight) + "; using 1");
            weight = 1.0;
        }
        std::uint16_t index = 0;
        const auto found = groupIds.find(name);
        if (found != groupIds.end()) {
            index = found->second;
        } else {
            if (groups.size() >= kInvalidIndex) {
                ctx.warn("group '" + name + "' does not fit in the group table; ignored");
                return;
            }
            index = static_cast<std::uint16_t>(groups.size());
            groups.push_back(MobGroup{name, {}});
            groupIds.emplace(name, index);
        }
        for (const MobGroupMember& existing : m.groups) {
            if (existing.group == index) {
                ctx.warn("is listed in group '" + name + "' twice; the first wins");
                return;
            }
        }
        const MobGroupMember member{index, mobIndex, weight};
        m.groups.push_back(member);
        groups[index].members.push_back(member);
    };

    if (node.isArray()) {
        for (const Json& entry : node.items())
            add(entry.asString(), m.spawnWeight);
        return;
    }
    if (node.isObject()) {
        for (const std::string& name : node.keys())
            add(name, node[name].asDouble(m.spawnWeight));
        return;
    }
    ctx.warn(std::string("groups is ") + typeName(node) +
             ", not a list or an object; the mob will not spawn");
}

/// The mandatory `xp` table: what killing this mob is worth, per tier.
///
/// Every tier from common to eternal must be there and must be a finite,
/// non-negative number. It used to live in its own file (cpp/data/mob_xp.json)
/// where a mob could simply be missing, and eleven of them were -- silently
/// worth one XP at every tier including eternal, which reads as a balance
/// decision and never was one. Requiring it here means a new mob cannot be
/// added without saying what it is worth.
///
/// Apex is the ONE derived tier: the tables stop at eternal, and apex is a 3x
/// step above eternal everywhere else in the game, so deriving it keeps an apex
/// kill from paying the same as a common one without asking every entry to
/// write the multiplication out.
/// Parse the XP.
/// Time O(log fields + bytes), space O(bytes).
std::array<double, kLadderRarityCount> parseXp(Ctx& ctx, const Json& src) {
    constexpr std::size_t kEternal = static_cast<std::size_t>(Rarity::Eternal);
    constexpr std::size_t kApex = static_cast<std::size_t>(Rarity::Apex);
    std::array<double, kLadderRarityCount> xp{};
    xp.fill(1.0);
    xp[kApex] = 3.0;

    if (!src.contains("xp")) {
        ctx.fail("has no xp table");
        return xp;
    }
    const Json& row = src["xp"];
    if (!row.isObject()) {
        ctx.fail(std::string("xp is ") + typeName(row) + ", not an object");
        return xp;
    }
    for (std::size_t i = 0; i <= kEternal; ++i) {
        const char* tier = kRarityNames[i];
        if (!row.contains(tier)) {
            ctx.fail(std::string("xp has no ") + tier + " tier");
            continue;
        }
        const Json& value = row[tier];
        if (!value.isNumber()) {
            ctx.fail(std::string("xp for ") + tier + " is " + typeName(value) + ", not a number");
            continue;
        }
        const double v = value.asDouble();
        if (!std::isfinite(v) || v < 0.0) {
            ctx.fail(std::string("xp for ") + tier + " is " + num(v) + "; must be finite and >= 0");
            continue;
        }
        xp[i] = v;
    }
    if (row.contains("apex")) {
        ctx.warn("xp names an apex tier; apex is derived as 3x eternal and the value is ignored");
    }
    xp[kApex] = xp[kEternal] * 3.0;
    return xp;
}

/// `"replace_chance": {"common": 0.00001, "super": 0.0001}` -- see
/// MobConfig::replaceChance. Resolved to one figure per rung: each tier takes
/// the entry at or below it that is nearest. A tier that is not a ladder rung,
/// or a figure that is not a chance, is dropped with a warning; a mob that
/// spawned a hundred times too often is not a typo to load around quietly.
/// Parse the replace chance.
/// Time O(keys * bytes + keys * log fields), space O(bytes).
std::array<double, kLadderRarityCount> parseReplaceChance(Ctx& ctx, const Json& src) {
    std::array<double, kLadderRarityCount> chance{};
    if (!src.contains("replace_chance")) return chance;
    const Json& node = src["replace_chance"];
    if (!node.isObject()) {
        ctx.warn(std::string("replace_chance is ") + typeName(node) + "; ignored");
        return chance;
    }
    std::array<std::optional<double>, kLadderRarityCount> stated{};
    for (const std::string& key : node.keys()) {
        Rarity tier = Rarity::Common;
        if (!tryParseRarity(key, tier) || rarityIndex(tier) >= kLadderRarityCount) {
            ctx.warn("replace_chance names '" + key + "', which is no mob's tier; ignored");
            continue;
        }
        const Json& value = node[key];
        const double v = value.isNumber() ? value.asDouble() : -1.0;
        if (!std::isfinite(v) || v < 0.0 || v > 1.0) {
            ctx.warn("replace_chance." + key + " is not a chance between 0 and 1; ignored");
            continue;
        }
        stated[static_cast<std::size_t>(rarityIndex(tier))] = v;
    }
    double carried = 0.0;
    for (std::size_t i = 0; i < chance.size(); ++i) {
        if (stated[i]) carried = *stated[i];
        chance[i] = carried;
    }
    return chance;
}

/// `"replace_biomes": ["desert", "computer"]` -- see MobConfig::replaceBiomes.
/// Parse the replace biomes.
/// Time O(log fields + entries * bytes), space O(bytes + entries) (amortized).
std::vector<std::string> parseReplaceBiomes(Ctx& ctx, const Json& src) {
    std::vector<std::string> biomes;
    if (!src.contains("replace_biomes")) return biomes;
    const Json& node = src["replace_biomes"];
    if (!node.isArray()) {
        ctx.warn(std::string("replace_biomes is ") + typeName(node) + "; ignored");
        return biomes;
    }
    for (const Json& entry : node.items()) {
        if (entry.isString())
            biomes.push_back(entry.asString());
        else
            ctx.warn(std::string("replace_biomes holds a ") + typeName(entry) + "; ignored");
    }
    return biomes;
}

/// The `npc` block: `{ "service": "oracle" }` for the oracle, `{ "service":
/// "trader" }` for the trader, `{ "team": "hostile" }` for the target dummy,
/// and `{ "service": "assembler", "recipes": [...] }` for an assembler.
/// Both keys are optional -- an empty block
/// is a friendly NPC that offers nothing -- and a value this build does not
/// know is reported and read as its default, never as a reason to drop the
/// NPC: a map that places one would otherwise stand nothing there in silence.
/// Parse the NPC spec.
/// Time O(n^2 + T), space O(bytes + S) (amortized).
NpcSpec parseNpcSpec(Ctx& ctx, const Json& owner,
                     const std::unordered_map<std::string, std::uint16_t>& petalIds) {
    NpcSpec spec;
    if (!owner.contains("npc")) return spec;
    const Json& node = owner["npc"];
    if (!node.isObject()) {
        ctx.warn(std::string("npc is ") + typeName(node) + ", not an object; the mob is not an NPC");
        return spec;
    }
    spec.present = true;
    const std::string service = ctx.text(node, "service");
    spec.service = parseNpcService(service);
    if (!service.empty() && spec.service == NpcService::None) {
        ctx.warn("npc service '" + service + "' is not one this build offers; it offers nothing");
    }
    const std::string team = ctx.text(node, "team", "players");
    if (team == "players")
        spec.team = Team::Players;
    else if (team == "hostile")
        spec.team = Team::Hostiles;
    else if (team == "neutral")
        spec.team = Team::Neutral;
    else {
        ctx.warn("npc team '" + team +
                 "' is not players, hostile or neutral; it stands with the "
                 "players");
    }
    // The ring: a list of petal ids, one loadout slot each, worn at one tier.
    // A name that is not a petal is dropped with a line rather than leaving an
    // empty seat in the ring, and the active row is all a ring has.
    if (node.contains("petals")) {
        const Json& petals = node["petals"];
        if (!petals.isArray()) {
            ctx.warn(std::string("npc petals is ") + typeName(petals) +
                     ", not an array; it wears none");
        } else {
            for (std::size_t i = 0; i < petals.size(); ++i) {
                const std::string id = petals[i].isString() ? petals[i].stringRef() : std::string();
                const std::uint16_t index = ctx.link(petalIds, id, "npc petals entry");
                if (index == kInvalidIndex) continue;
                if (spec.petals.size() >= static_cast<std::size_t>(kLoadoutActiveSlots)) {
                    ctx.warn("npc petals lists more than " + std::to_string(kLoadoutActiveSlots) +
                             "; the rest are not worn");
                    break;
                }
                spec.petals.push_back(index);
            }
        }
    }
    spec.petalRarity = ctx.rarity(node, "petalRarity", Rarity::Universal);
    // An assembler's recipes: `{ "from": [...], "to": ... }` each, a stack
    // being a petal id (one of it) or `{ "petal": id, "count": n }`, and `to`
    // one stack or a list of them. A recipe naming a petal that does not
    // exist is dropped whole, with a line -- half a recipe would make
    // something out of less than it says.
    if (node.contains("recipes")) {
        const Json& recipes = node["recipes"];
        if (!recipes.isArray()) {
            ctx.warn(std::string("npc recipes is ") + typeName(recipes) +
                     ", not an array; it offers none");
        } else {
            for (std::size_t i = 0; i < recipes.size(); ++i) {
                const Json& entry = recipes[i];
                const std::string where = "npc recipe " + std::to_string(i);
                if (!entry.isObject() || !entry["from"].isArray() || !entry.contains("to")) {
                    ctx.warn(where + " is not { \"from\": [...], \"to\": ... }; dropped");
                    continue;
                }
                if (spec.recipes.size() >= kAssemblerMaxRecipes) {
                    ctx.warn("npc recipes lists more than " + std::to_string(kAssemblerMaxRecipes) +
                             "; the rest are dropped");
                    break;
                }
                bool whole = true;
                // Get the stack.
                // Callback time O(bytes + log fields), space O(bytes).
                const auto stack = [&](const Json& value, const std::string& what) {
                    AssemblyRecipe::Stack out;
                    std::string id;
                    if (value.isString()) {
                        id = value.stringRef();
                    } else if (value.isObject()) {
                        id = ctx.text(value, "petal");
                        const Json& count = value["count"];
                        if (value.contains("count") &&
                            (!count.isNumber() || count.asDouble() < 1.0 ||
                             count.asDouble() > kAssemblerMaxStack ||
                             count.asDouble() != std::floor(count.asDouble()))) {
                            ctx.warn(where + " " + what + " count is not a whole number from 1 to " +
                                     std::to_string(kAssemblerMaxStack));
                            whole = false;
                        } else if (value.contains("count")) {
                            out.count = static_cast<std::int64_t>(count.asDouble());
                        }
                    }
                    out.petal = ctx.link(petalIds, id, (where + " " + what).c_str());
                    if (out.petal == kInvalidIndex) whole = false;
                    return out;
                };
                AssemblyRecipe recipe;
                // A malformed restriction must not broaden a recipe's access.
                if (entry.contains("availableAtEveryStation") &&
                    !entry["availableAtEveryStation"].isBool()) {
                    ctx.warn(where + " availableAtEveryStation is not a boolean; dropped");
                    continue;
                }
                recipe.availableAtEveryStation = ctx.boolean(entry, "availableAtEveryStation");
                // Read the tier.
                // Callback time O(log fields + bytes), space O(bytes).
                const auto readTier = [&](const char* key, Rarity& out) {
                    if (!entry.contains(key)) return true;
                    if (entry[key].isString() && tryParseRarity(entry[key].stringRef(), out) &&
                        rarityIndex(out) < kLadderRarityCount)
                        return true;
                    ctx.warn(where + " " + key + " is not a ladder rarity; dropped");
                    return false;
                };
                if (!readTier("minRarity", recipe.minRarity) ||
                    !readTier("maxRarity", recipe.maxRarity))
                    continue;
                if (rarityIndex(recipe.minRarity) > rarityIndex(recipe.maxRarity)) {
                    ctx.warn(where + " minRarity exceeds maxRarity; dropped");
                    continue;
                }
                if (entry.contains("maps")) {
                    const Json& maps = entry["maps"];
                    bool validMaps = maps.isArray() && maps.size() > 0;
                    if (validMaps) {
                        for (std::size_t k = 0; k < maps.size(); ++k) {
                            const Json& map = maps[k];
                            if (!map.isString() || map.stringRef().empty()) {
                                validMaps = false;
                                break;
                            }
                            recipe.maps.push_back(map.stringRef());
                        }
                    }
                    if (!validMaps) {
                        ctx.warn(where + " maps is not a nonempty list of map ids; dropped");
                        continue;
                    }
                }
                const Json& from = entry["from"];
                for (std::size_t k = 0; k < from.size(); ++k) {
                    recipe.inputs.push_back(stack(from[k], "input"));
                }
                const Json& to = entry["to"];
                if (to.isArray()) {
                    for (std::size_t k = 0; k < to.size(); ++k) {
                        recipe.outputs.push_back(stack(to[k], "output"));
                    }
                } else {
                    recipe.outputs.push_back(stack(to, "output"));
                }
                if (recipe.inputs.empty() || recipe.inputs.size() > kAssemblerMaxInputs) {
                    ctx.warn(where + " takes " + std::to_string(recipe.inputs.size()) +
                             " petals; a recipe takes 1 to " + std::to_string(kAssemblerMaxInputs) +
                             "; dropped");
                    continue;
                }
                if (recipe.outputs.empty() || recipe.outputs.size() > kAssemblerMaxOutputs) {
                    ctx.warn(where + " makes " + std::to_string(recipe.outputs.size()) +
                             " petals; a recipe makes 1 to " + std::to_string(kAssemblerMaxOutputs) +
                             "; dropped");
                    continue;
                }
                if (!whole) {
                    ctx.warn(where + " names a petal that does not exist; dropped");
                    continue;
                }
                spec.recipes.push_back(std::move(recipe));
            }
        }
    }
    if (!spec.recipes.empty() && spec.service != NpcService::Assembler) {
        ctx.warn("npc recipes are only an assembler's; this NPC offers none of them");
        spec.recipes.clear();
    }
    spec.still = ctx.boolean(node, "still");
    return spec;
}

// Parse the mob.
// Time O(log fields + items * bytes + T), space O(bytes + S) (expected, amortized).
MobConfig parseMob(Ctx& ctx, const std::string& id, const Json& src,
                   const std::unordered_map<std::string, std::uint16_t>& mobIds,
                   const std::unordered_map<std::string, std::uint16_t>& petalIds,
                   std::vector<MobGroup>& groups,
                   std::unordered_map<std::string, std::uint16_t>& groupIds) {
    MobConfig m;
    m.id = id;
    m.name = ctx.text(src, "name", id);
    m.description = ctx.text(src, "description");
    m.image = ctx.text(src, "image");
    m.colorRgba = readColor(ctx, src, "color", m.color);

    m.damage = ctx.range(src, "damage", 0.0, 0.0, kMaxBaseStat);
    m.health = ctx.range(src, "health", 1.0, 0.0, kMaxBaseStat);
    // Negative is allowed and means a mob that takes MORE from every hit --
    // the same axis armour already runs on once a bur has stripped it, so
    // there is no reason content cannot author a mob that starts there.
    m.armor = ctx.range(src, "armor", 1.0, -kMaxBaseStat, kMaxBaseStat);
    m.evasion = ctx.range(src, "evasion", 0.0, 0.0, 1.0);
    m.size = ctx.range(src, "size", 1.0, 0.0, kMaxSize);
    m.speed = ctx.speed(src, "speed");
    m.cooldownMillis = ctx.range(src, "cooldown", 0.0, 0.0, kMaxDurationMillis);
    m.range = ctx.range(src, "range", 0.0, 0.0, kWorldSize);
    m.visualScale = ctx.range(src, "visual_scale", 1.0, 0.0, kMaxSize);
    m.visualOffsetX = ctx.range(src, "visualOffsetX", 0.0, -kMaxMobVisualOffset, kMaxMobVisualOffset);
    m.visualOffsetY = ctx.range(src, "visualOffsetY", 0.0, -kMaxMobVisualOffset, kMaxMobVisualOffset);

    m.ai = parseAi(ctx, ctx.text(src, "ai_type", "neutral"));

    // Before the groups: the array spelling of `groups` takes this as its
    // weight, so it has to be read first.
    m.spawnWeight = ctx.range(src, "spawn_weight", 1.0, 0.0, 1000.0);
    m.minRarity = ctx.rarity(src, "min_rarity");
    m.replaceChance = parseReplaceChance(ctx, src);
    m.replaceBiomes = parseReplaceBiomes(ctx, src);
    if (src.contains("section")) {
        ctx.warn("still declares `section`, which the 3x3 grid used to index; "
                 "spawning is by named `groups` now and the field is ignored");
    }
    {
        const auto found = mobIds.find(id);
        parseMobGroups(ctx, m, found == mobIds.end() ? std::uint16_t{0} : found->second, src, groups,
                       groupIds);
    }

    m.npc = parseNpcSpec(ctx, src, petalIds);
    m.hideRotation = ctx.boolean(src, "hideRotation");
    m.noEggDrop = ctx.boolean(src, "noEggDrop");
    m.reversed = ctx.boolean(src, "reversed");
    m.noMobCollision = ctx.boolean(src, "no_mob_collision");
    m.collidesWithOwnKind = ctx.boolean(src, "collides_with_own_kind");
    m.petsCollideWithOwnKind = ctx.boolean(src, "pets_collide_with_own_kind");
    m.hole = ctx.boolean(src, "hole");
    m.intangible = ctx.boolean(src, "intangible");
    m.colony = ctx.boolean(src, "colony");
    // Untouchable means by other mobs too, whether or not the entry says so
    // twice.
    if (m.intangible) {
        m.noMobCollision = true;
        m.collidesWithOwnKind = false;
        m.petsCollideWithOwnKind = false;
    }
    m.stingerShooter = ctx.boolean(src, "stinger");
    {
        const std::string bee = ctx.text(src, "bee_ai");
        if (bee == "idle" || bee == "always") {
            m.beeFlight = true;
            m.beeChaseWeave = bee == "always";
        } else if (!bee.empty()) {
            ctx.warn("bee_ai '" + bee + "' is neither \"idle\" nor \"always\"; the mob hops");
        }
    }
    m.cruiseSpeed = ctx.speed(src, "cruiseSpeed");
    m.chaseSpeed = ctx.speed(src, "chase_speed");
    m.crabStrafe = ctx.boolean(src, "crab_ai");
    m.centipedeCrawl = ctx.boolean(src, "centipede_ai");
    m.diggerAi = ctx.boolean(src, "digger_ai");
    m.hornetStrafe = ctx.boolean(src, "hornet_ai");
    m.gardnMotion = ctx.boolean(src, "gardn_ai");

    // Rules the reference states by NAME rather than in the JSON. They are
    // resolved once here so no spawner, no combat path, no summon and no
    // despawn sweep has to repeat a string compare per tick.
    m.neverAmbient = id == "target_dummy";
    m.glitchInfecting = id == "glitch" || id == "glitch_flower";
    // A summoned copy's health and damage over the wild animal's, from the
    // JSON (default 1), so an egg can be tuned without touching the mob.
    m.petHealthScale = ctx.range(src, "petHealthScale", 1.0, 0.0, 1000.0);
    m.petDamageScale = ctx.range(src, "petDamageScale", 1.0, 0.0, 1000.0);
    if (id == "digger") {
        m.petHealthScale *= 0.5;
        m.petDamageScale *= 0.5;
    }
    if (id == "centipede" || id == "desert_centipede" || id == "evil_centipede" ||
        id == "hel_centipede" || id == "leech") {
        m.segmentBodyIndex = ctx.link(mobIds, id + "_body", "body segment");
        m.segmentCount = m.segmentBodyIndex != kInvalidIndex ? kCentipedeSegmentCount : 0;
    }
    // A leech is one animal wearing ten bodies: the segments share a health
    // pool, so hitting the tail hurts the head and the whole chain dies
    // together. A centipede is the opposite and keeps a pool per bead.
    m.sharedSegmentHealth = id == "leech" || id == "leech_body";
    // gardn's centipedes are bodies like any other; see MobConfig::gardnChain.
    // The beads carry it too: they are what collides and what gets pushed.
    for (const char* centipede : {"centipede", "desert_centipede", "evil_centipede", "hel_centipede"}) {
        if (id == centipede || id == std::string(centipede) + "_body") m.gardnChain = true;
    }

    if (src.contains("random_size")) {
        const Json& jitter = src["random_size"];
        if (!jitter.isArray() || jitter.size() != 2 || !jitter[std::size_t(0)].isNumber() ||
            !jitter[std::size_t(1)].isNumber()) {
            ctx.warn("random_size is not a [min, max] pair; the mob spawns at its base size");
        } else {
            double lo = jitter[std::size_t(0)].asDouble();
            double hi = jitter[std::size_t(1)].asDouble();
            if (!std::isfinite(lo) || !std::isfinite(hi) || lo <= 0.0 || hi <= 0.0) {
                ctx.warn("random_size [" + num(lo) + ", " + num(hi) +
                         "] is not a usable range; ignored");
            } else {
                if (lo > hi) std::swap(lo, hi);
                m.randomSizeMin = clamp(lo, kMinSize, kMaxSize);
                m.randomSizeMax = clamp(hi, kMinSize, kMaxSize);
            }
        }
    }

    // Read the mob list.
    // Callback time O(entries * bytes), space O(bytes + entries) (amortized).
    const auto readMobList = [&](const Json& list, std::vector<std::uint16_t>& out) {
        for (const Json& entry : list.items()) {
            if (!entry.isString()) {
                ctx.warn(std::string("a spawn list holds ") + typeName(entry) +
                         " where a mob id belongs; ignored");
                continue;
            }
            const std::uint16_t index = ctx.link(mobIds, entry.asString(), "spawned mob");
            if (index != kInvalidIndex) out.push_back(index);
        }
    };

    if (src.contains("initial_spawns")) {
        const Json& list = src["initial_spawns"];
        if (!list.isArray())
            ctx.warn(std::string("initial_spawns is ") + typeName(list) + ", not a list; ignored");
        else
            readMobList(list, m.initialSpawns);
    }
    if (src.contains("spawn_waves")) {
        const Json& waves = src["spawn_waves"];
        if (!waves.isArray()) {
            ctx.warn(std::string("spawn_waves is ") + typeName(waves) + ", not a list; ignored");
        } else {
            for (const Json& wave : waves.items()) {
                if (!wave.isArray()) {
                    ctx.warn(std::string("a spawn wave is ") + typeName(wave) +
                             ", not a list; ignored");
                    continue;
                }
                std::vector<std::uint16_t> members;
                readMobList(wave, members);
                m.spawnWaves.push_back(std::move(members));
            }
        }
    } else if (const int count = ctx.integer(src, "boss_self_waves", 0, 0, 100); count > 0) {
        m.bossSelfWaves = true;
        m.spawnWaves.assign(static_cast<std::size_t>(count), {mobIds.at(id)});
    }

    if (src.contains("queen")) {
        const Json& queen = src["queen"];
        if (!queen.isString())
            ctx.warn(std::string("queen is ") + typeName(queen) + ", not a mob id; ignored");
        else
            m.queenIndex = ctx.link(mobIds, queen.asString(), "queen");
    }

    m.projectile = parseProjectile(ctx, src, &petalIds);
    m.petalRing = parsePetalRing(ctx, src, petalIds);
    m.periodicSpawn = parsePeriodicSpawn(ctx, src, mobIds);
    m.deathSpawn = parseDeathSpawn(ctx, src, mobIds);
    m.remainsMillis = ctx.range(src, "remains_ms", 0.0, 0.0, kMaxDurationMillis);
    m.undeadMillis = ctx.range(src, "undead_ms", 0.0, 0.0, kMaxDurationMillis);
    m.undeadCommonMillis =
        ctx.range(src, "undead_common_ms", m.undeadMillis / 8.0, 0.0, kMaxDurationMillis);
    if (src.contains("undead_common_ms") && !(m.undeadMillis > 0.0)) {
        ctx.warn("undead_common_ms without undead_ms; the mob does not rise");
    }
    m.ambush = parseAmbush(ctx, src, mobIds);
    m.dungeon = parseDungeon(ctx, src, mobIds);
    m.lightning = parseLightning(ctx, src);
    m.web = parseWeb(ctx, src);
    m.dropProjectile = parseDropProjectile(ctx, src, petalIds);
    m.recover = parseRecover(ctx, src);
    m.jump = parseJump(ctx, src);
    m.disguise = parseDisguise(ctx, src, mobIds);
    if (m.disguise.present && m.projectile.present) {
        // See DisguiseSpec: the two would share a bit of the state byte.
        ctx.warn("a disguise on a mob that shoots; the disguise is ignored");
        m.disguise = DisguiseSpec{};
    }

    // The JSON states poison as damage per millisecond; the simulation thinks
    // in seconds, and converting once here keeps that unit out of every
    // affliction site.
    m.poisonPerSecond = ctx.range(src, "poison", 0.0, 0.0, kMaxPoisonPerMillis) * 1000.0;
    m.poisonDurationMillis = ctx.range(src, "poisonDuration", 0.0, 0.0, kMaxDurationMillis);

    m.emissive = ctx.boolean(src, "emissive");
    m.lightColorRgba = readColor(ctx, src, "light_color", m.lightColor);
    m.lightRadius = ctx.range(src, "light_radius", 0.0, 0.0, kWorldSize);

    m.xp = parseXp(ctx, src);
    return m;
}

/// `"rarityFills": {"super": "#8AFF69"}` -- see PetalConfig::rarityFills. An
/// entry naming no tier or no colour is dropped with a warning rather than
/// guessed at: repainting a petal the wrong colour is worse than not at all.
/// Parse the rarity fills.
/// Time O(n^2 + T), space O(n + S) (amortized).
std::vector<PetalConfig::RarityFill> parseRarityFills(Ctx& ctx, const Json& src) {
    std::vector<PetalConfig::RarityFill> fills;
    if (!src.contains("rarityFills")) return fills;
    const Json& node = src["rarityFills"];
    if (!node.isObject()) {
        ctx.warn(std::string("rarityFills is ") + typeName(node) + "; ignored");
        return fills;
    }
    for (const std::string& key : node.keys()) {
        Rarity tier = Rarity::Common;
        if (!tryParseRarity(key, tier)) {
            ctx.warn("rarityFills names an unknown rarity '" + key + "'; ignored");
            continue;
        }
        PetalConfig::RarityFill fill;
        fill.from = tier;
        fill.fill = node[key].asString();
        if (!parseColor(fill.fill, fill.fillRgba)) {
            ctx.warn("rarityFills." + key + " '" + fill.fill + "' is not a colour; ignored");
            continue;
        }
        fills.push_back(std::move(fill));
    }
    // Compare fills by source.
    // Callback time O(1), space O(1).
    std::sort(fills.begin(), fills.end(), [](const auto& a, const auto& b) { return a.from < b.from; });
    return fills;
}

/// `"rarityCounts": {"rare": 2, "eternal": 3}` -- see PetalConfig::rarityCounts.
/// An entry naming no tier, or a count that is not a whole number from 1 to
/// 64 (count's own bounds), is dropped with a warning.
/// Parse the rarity counts.
/// Time O(n^2), space O(bytes + keys + log counts) (amortized).
std::vector<PetalConfig::RarityCount> parseRarityCounts(Ctx& ctx, const Json& src) {
    std::vector<PetalConfig::RarityCount> counts;
    if (!src.contains("rarityCounts")) return counts;
    const Json& node = src["rarityCounts"];
    if (!node.isObject()) {
        ctx.warn(std::string("rarityCounts is ") + typeName(node) + "; ignored");
        return counts;
    }
    for (const std::string& key : node.keys()) {
        Rarity tier = Rarity::Common;
        if (!tryParseRarity(key, tier)) {
            ctx.warn("rarityCounts names an unknown rarity '" + key + "'; ignored");
            continue;
        }
        const Json& value = node[key];
        const double n = value.isNumber() ? value.asDouble() : 0.0;
        if (n < 1.0 || n > 64.0 || n != std::floor(n)) {
            ctx.warn("rarityCounts." + key + " is not a whole number from 1 to 64; ignored");
            continue;
        }
        counts.push_back({tier, static_cast<int>(n)});
    }
    std::sort(counts.begin(), counts.end(),
              // Compare counts by source.
              // Callback time O(1), space O(1).
              [](const auto& a, const auto& b) { return a.from < b.from; });
    return counts;
}

/// `"rarityBuffs": {"eternal": {"damage": 1.3}}` -- see PetalConfig::RarityBuff.
/// An entry naming no tier, or one that is not an object, is dropped with a
/// warning; an unknown field inside one is warned about and ignored.
/// Parse the rarity buffs.
/// Time O(n^3 + T), space O(n + S) (amortized).
std::vector<PetalConfig::RarityBuff> parseRarityBuffs(Ctx& ctx, const Json& src) {
    std::vector<PetalConfig::RarityBuff> buffs;
    if (!src.contains("rarityBuffs")) return buffs;
    const Json& node = src["rarityBuffs"];
    if (!node.isObject()) {
        ctx.warn(std::string("rarityBuffs is ") + typeName(node) + "; ignored");
        return buffs;
    }
    static const char* const kFields[] = {
        "damage",          "health",   "critDamage", "heal",         "poisonArmor",
        "attractionRange", "reloadMs", "extraPets",  "healsOwnPets", "mana",
    };
    for (const std::string& key : node.keys()) {
        Rarity tier = Rarity::Common;
        if (!tryParseRarity(key, tier)) {
            ctx.warn("rarityBuffs names an unknown rarity '" + key + "'; ignored");
            continue;
        }
        const Json& entry = node[key];
        if (!entry.isObject()) {
            ctx.warn("rarityBuffs." + key + " is " + typeName(entry) + "; ignored");
            continue;
        }
        for (const std::string& field : entry.keys()) {
            if (std::find_if(std::begin(kFields), std::end(kFields),
                             // Check whether the field name is recognized.
                             // Callback time O(bytes), space O(1).
                             [&](const char* known) { return field == known; }) == std::end(kFields)) {
                ctx.warn("rarityBuffs." + key + " has an unknown field '" + field + "'; ignored");
            }
        }
        PetalConfig::RarityBuff buff;
        buff.from = tier;
        buff.damage = ctx.range(entry, "damage", 1.0, 0.0, 1000.0);
        buff.health = ctx.range(entry, "health", 1.0, 0.0, 1000.0);
        buff.critDamage = ctx.range(entry, "critDamage", 1.0, 0.0, 1000.0);
        buff.heal = ctx.range(entry, "heal", 1.0, 0.0, 1000.0);
        buff.mana = ctx.range(entry, "mana", 1.0, 0.0, 1000.0);
        buff.poisonArmor = ctx.range(entry, "poisonArmor", 1.0, 0.0, 1000.0);
        buff.attractionRange = ctx.range(entry, "attractionRange", 1.0, 0.0, 1000.0);
        buff.reloadMillis = ctx.range(entry, "reloadMs", 0.0, 0.0, kMaxDurationMillis);
        buff.extraPets = ctx.integer(entry, "extraPets", 0, 0, 64);
        buff.healsOwnPets = ctx.boolean(entry, "healsOwnPets");
        buffs.push_back(buff);
    }
    // Compare buffs by source.
    // Callback time O(1), space O(1).
    std::sort(buffs.begin(), buffs.end(), [](const auto& a, const auto& b) { return a.from < b.from; });
    return buffs;
}

// Only catalogue entries can opt into mechanics that affect other entities.
// Resolve the fields and links here, before building either set of stat rows.
void parsePetalEffect(Ctx& ctx, PetalEffect& effect, const Json& node) {
    if (!node.isObject()) {
        ctx.fail("effect must be an object");
        return;
    }
    for (const std::string& key : node.keys()) {
        const char* field = key.c_str();
        if (key == "onSpawn") effect.onSpawn = ctx.boolean(node, field);
        else if (key == "requireAttackOnSpawn") effect.requireAttackOnSpawn = ctx.boolean(node, field);
        else if (key == "onCollision") effect.onCollision = ctx.boolean(node, field);
        else if (key == "consumeOnCollision") effect.consumeOnCollision = ctx.boolean(node, field);
        else if (key == "onBreak") effect.onBreak = ctx.boolean(node, field);
        else if (key == "intervalMs") effect.intervalMs = ctx.required(node, field, 1, kMaxDurationMillis);
        else if (key == "blastDamage") effect.blastDamage = ctx.required(node, field, 0, kMaxBaseStat);
        else if (key == "heal") effect.heal = ctx.required(node, field, -kMaxBaseStat, kMaxBaseStat);
        else if (key == "selfDamage") effect.selfDamage = ctx.required(node, field, 0, kMaxBaseStat);
        else if (key == "shield") effect.shield = ctx.required(node, field, 0, kMaxBaseStat);
        else if (key == "lightning") {
            const auto target = ctx.text(node, field);
            if (target == "all") effect.lightning = PetalEffect::Lightning::All;
            else if (target == "nearest") effect.lightning = PetalEffect::Lightning::Nearest;
            else ctx.fail("effect.lightning must be 'all' or 'nearest'");
        } else ctx.fail("unknown effect field '" + key + "'");
    }
    if (!effect.onSpawn && !effect.onCollision && !effect.onBreak && !effect.intervalMs)
        ctx.fail("effect has no trigger");
    if (effect.consumeOnCollision && !effect.onCollision)
        ctx.fail("effect.consumeOnCollision requires onCollision");
    if (effect.requireAttackOnSpawn && !effect.onSpawn)
        ctx.fail("effect.requireAttackOnSpawn requires onSpawn");
    if (effect.lightning == PetalEffect::Lightning::None && !effect.blastDamage && !effect.heal &&
        !effect.shield && !effect.selfDamage)
        ctx.fail("effect has no action");
}

using ContentIds = std::unordered_map<std::string, std::uint16_t>;

void parsePetalMechanics(Ctx& ctx, PetalMechanics& m, const Json& node,
                         const ContentIds& mobs, const ContentIds& petals) {
    if (!node.isObject()) {
        ctx.fail("mechanics must be an object");
        return;
    }
    for (const std::string& key : node.keys()) {
        const char* field = key.c_str();
        if (key == "splitOnClick") m.splitOnClick = ctx.boolean(node, field);
        else if (key == "looseBody") m.looseBody = ctx.boolean(node, field);
        else if (key == "anchorRing") m.anchorRing = ctx.boolean(node, field);
        else if (key == "ignoreGoldenLeaf") m.ignoreGoldenLeaf = ctx.boolean(node, field);
        else if (key == "ignorePetalHealth") m.ignorePetalHealth = ctx.boolean(node, field);
        else if (key == "latchOntoMobs") m.latchOntoMobs = ctx.boolean(node, field);
        else if (key == "shoveMobs") m.shoveMobs = ctx.boolean(node, field);
        else if (key == "mimicLeft") m.mimicLeft = ctx.boolean(node, field);
        else if (key == "bounceShots") m.bounceShots = ctx.boolean(node, field);
        else if (key == "soakLightning") m.soakLightning = ctx.boolean(node, field);
        else if (key == "shareFlowerDamage") m.shareFlowerDamage = ctx.boolean(node, field);
        else if (key == "spentOnHit") m.spentOnHit = ctx.boolean(node, field);
        else if (key == "cycleRingSpin") m.cycleRingSpin = ctx.boolean(node, field);
        else if (key == "invertCpp") m.invertCpp = ctx.boolean(node, field);
        else if (key == "divideMobs") m.divideMobs = ctx.boolean(node, field);
        else if (key == "compass") m.compass = ctx.boolean(node, field);
        else if (key == "glitchCompass") m.glitchCompass = ctx.boolean(node, field);
        else if (key == "controlPets") m.controlPets = ctx.boolean(node, field);
        else if (key == "disguise") m.disguise = ctx.boolean(node, field);
        else if (key == "sacrifice") m.sacrifice = ctx.boolean(node, field);
        else if (key == "lendBasic") m.lendBasic = ctx.boolean(node, field);
        else if (key == "soakOwnerDamage") m.soakOwnerDamage = ctx.boolean(node, field);
        else if (key == "keepOnHatch") m.keepOnHatch = ctx.boolean(node, field);
        else if (key == "petsFight") m.petsFight = ctx.boolean(node, field);
        else if (key == "ricochet") m.ricochet = ctx.boolean(node, field);
        else if (key == "additiveSpeed") m.additiveSpeed = ctx.boolean(node, field);
        else if (key == "adminInfiniteMana") m.adminInfiniteMana = ctx.boolean(node, field);
        else if (key == "rarityShove") m.rarityShove = ctx.boolean(node, field);
        else if (key == "randomForm") m.randomForm = ctx.boolean(node, field);
        else if (key == "unrestrictedZoom") m.unrestrictedZoom = ctx.boolean(node, field);
        else if (key == "bestCopyOnly") m.bestCopyOnly = ctx.boolean(node, field);
        else if (key == "aimPop") m.aimPop = ctx.boolean(node, field);
        else if (key == "growthStepMs") m.growthStepMs = ctx.required(node, field, 1, kMaxDurationMillis);
        else if (key == "maxGrowth") m.maxGrowth = ctx.required(node, field, 1, 1000);
        else if (key == "throwSpeed") m.throwSpeed = ctx.required(node, field, 1, kMaxSpeedUnits);
        else if (key == "throwFriction") m.throwFriction = ctx.required(node, field, 0.01, 1000);
        else if (key == "throwDistance") m.throwDistance = ctx.required(node, field, 1, kWorldSize);
        else if (key == "recallGlideMs")
            m.recallGlideMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "wardHitScale") m.wardHitScale = ctx.required(node, field, 0, 1);
        else if (key == "manaStrikeTargets") m.manaStrikeTargets = ctx.integer(node, field, 0, 1, 64);
        else if (key == "manaStrikeFraction") m.manaStrikeFraction = ctx.required(node, field, 0, 1);
        else if (key == "damagePerMana") m.damagePerMana = ctx.required(node, field, 0, kMaxBaseStat);
        else if (key == "damagePerManaGrowth")
            m.damagePerManaGrowth = ctx.required(node, field, 0.01, 10);
        else if (key == "corruptChance") m.corruptChance = ctx.required(node, field, 0, 1);
        else if (key == "slamIntervalMs")
            m.slamIntervalMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "slamDamageScale") m.slamDamageScale = ctx.required(node, field, 0, 1000);
        else if (key == "chargePerMs") m.chargePerMs = ctx.required(node, field, 0, kMaxBaseStat);
        else if (key == "maxCharge") m.maxCharge = ctx.required(node, field, 0, kMaxBaseStat);
        else if (key == "chargeWindowMs")
            m.chargeWindowMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "wornStrikeIntervalMs")
            m.wornStrikeIntervalMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "lungeReach") m.lungeReach = ctx.required(node, field, 0, kWorldSize);
        else if (key == "lungeRate") m.lungeRate = ctx.required(node, field, 0, 1000);
        else if (key == "puffRadiusPerSize") m.puffRadiusPerSize = ctx.required(node, field, 0, 1000);
        else if (key == "puffLifetimeMs")
            m.puffLifetimeMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "popDistance") m.popDistance = ctx.required(node, field, 0, kWorldSize);
        else if (key == "armDelayMs") m.armDelayMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "armReductionMs")
            m.armReductionMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "reviveRadius") m.reviveRadius = ctx.required(node, field, 0, kWorldSize);
        else if (key == "evasion") m.evasion = ctx.required(node, field, 0, 1);
        else if (key == "auraRadius") m.auraRadius = ctx.required(node, field, 0, kWorldSize);
        else if (key == "auraRadiusPerTier")
            m.auraRadiusPerTier = ctx.required(node, field, 0, kWorldSize);
        else if (key == "auraIntervalMs")
            m.auraIntervalMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "lureRadius") m.lureRadius = ctx.required(node, field, 0, kWorldSize);
        else if (key == "lureRadiusPerTier")
            m.lureRadiusPerTier = ctx.required(node, field, 0, kWorldSize);
        else if (key == "shotDamageScale") m.shotDamageScale = ctx.required(node, field, 0, 1000);
        else if (key == "aloneDamageScale") m.aloneDamageScale = ctx.required(node, field, 0, 1000);
        else if (key == "damagePerCopy") m.damagePerCopy = ctx.required(node, field, 0, 1000);
        else if (key == "critChance") m.critChance = ctx.required(node, field, 0, 1);
        else if (key == "critChancePerLuck") m.critChancePerLuck = ctx.required(node, field, 0, 1);
        else if (key == "critMultiplier") m.critMultiplier = ctx.required(node, field, 0, 1000);
        else if (key == "charges") m.charges = ctx.integer(node, field, 0, 1, 85);
        else if (key == "summonCount") m.summonCount = ctx.integer(node, field, 1, 1, 64);
        else if (key == "mimickedAs")
            m.mimickedAs = ctx.link(petals, ctx.text(node, field), field);
        else if (key == "contactSummon")
            m.contactSummon = ctx.link(mobs, ctx.text(node, field), field);
        else if (key == "dungeonOnEquip")
            m.dungeonOnEquip = ctx.link(mobs, ctx.text(node, field), field);
        else if (key == "reloadRoll") {
            const auto kind = ctx.text(node, field);
            if (kind == "domino") m.reloadRoll = ReloadRoll::Domino;
            else if (kind == "card") m.reloadRoll = ReloadRoll::Card;
            else ctx.fail("mechanics.reloadRoll must be 'domino' or 'card'");
        } else ctx.fail("unknown mechanics field '" + key + "'");
    }
    // Admin triples charges in a byte. Ward and slam share that counter.
    if (m.wardHitScale < 1 && m.slamIntervalMs > 0)
        ctx.fail("wardHitScale and slamIntervalMs cannot share charges");
    if ((m.wardHitScale < 1 || m.slamIntervalMs > 0) != (m.charges > 0))
        ctx.fail("charges require a ward or a slam and vice versa");
    if ((m.maxCharge > 0) != (m.chargePerMs > 0) || (m.maxCharge > 0) != (m.chargeWindowMs > 0))
        ctx.fail("a discharge needs maxCharge, chargePerMs and chargeWindowMs");
    if ((m.puffRadiusPerSize > 0) != (m.puffLifetimeMs > 0))
        ctx.fail("a puff needs puffRadiusPerSize and puffLifetimeMs");
    if ((m.auraRadius > 0) != (m.auraIntervalMs > 0))
        ctx.fail("an aura needs auraRadius and auraIntervalMs");
    if ((m.throwSpeed > 0) != (m.throwFriction > 0) || (m.throwSpeed > 0) != (m.throwDistance > 0))
        ctx.fail("a throw needs throwSpeed, throwFriction and throwDistance");
    if ((m.manaStrikeTargets > 0) != (m.damagePerMana > 0) ||
        (m.manaStrikeTargets > 0) != (m.manaStrikeFraction > 0))
        ctx.fail("a mana strike needs manaStrikeTargets, manaStrikeFraction and damagePerMana");
    if ((m.growthStepMs > 0) != (m.maxGrowth > 1))
        ctx.fail("damage growth needs growthStepMs and maxGrowth");
    if ((m.lungeReach > 0) != (m.lungeRate > 0))
        ctx.fail("a lunge needs lungeReach and lungeRate");
}

void parsePetalScaling(Ctx& ctx, PetalScaling& s, const Json& node) {
    if (!node.isObject()) {
        ctx.fail("scaling must be an object");
        return;
    }
    for (const std::string& key : node.keys()) {
        const char* field = key.c_str();
        if (key == "flatDamage") s.flatDamage = ctx.boolean(node, field);
        else if (key == "poisonArmorByStrength") s.poisonArmorByStrength = ctx.boolean(node, field);
        else if (key == "reloadBaseMs")
            s.reloadBaseMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "reloadFactor") s.reloadFactor = ctx.required(node, field, 0.01, 10);
        else if (key == "reloadStepMs")
            s.reloadStepMs = ctx.required(node, field, -kMaxDurationMillis, kMaxDurationMillis);
        else if (key == "minReloadMs") s.minReloadMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "surfaceMs") s.surfaceMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "radiusPerTier") s.radiusPerTier = ctx.required(node, field, 0, kWorldSize);
        else if (key == "slowDurationGrowth") s.slowDurationGrowth = ctx.required(node, field, 0, 1000);
        else if (key == "flowerKnockbackPerTier")
            s.flowerKnockbackPerTier = ctx.required(node, field, 0, 1000);
        else if (key == "overhealShieldPerTier")
            s.overhealShieldPerTier = ctx.required(node, field, 0, 1000);
        else if (key == "healBonus") s.healBonus = ctx.required(node, field, 0, 1000);
        else if (key == "healBonusPerTier") s.healBonusPerTier = ctx.required(node, field, 0, 1000);
        else if (key == "manaRestoreBonus") s.manaRestoreBonus = ctx.required(node, field, 0, 1000);
        else if (key == "manaRestoreBonusPerTier")
            s.manaRestoreBonusPerTier = ctx.required(node, field, 0, 1000);
        else if (key == "reloadCutPerTier") s.reloadCutPerTier = ctx.required(node, field, 0, 1);
        else if (key == "collisionResistPerTier")
            s.collisionResistPerTier = ctx.required(node, field, 0, 1);
        else if (key == "undeadMs") s.undeadMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "undeadGrowth") s.undeadGrowth = ctx.required(node, field, 0.01, 10);
        else if (key == "unrevivableMs")
            s.unrevivableMs = ctx.required(node, field, 0, kMaxDurationMillis);
        else if (key == "undeadBodyDamageCut") s.undeadBodyDamageCut = ctx.required(node, field, 0, 1);
        else if (key == "maxHealthPerTier") s.maxHealthPerTier = ctx.required(node, field, 0, 1000);
        else if (key == "adminAttractionWorldFraction")
            s.adminAttractionWorldFraction = ctx.required(node, field, 0, 1);
        else if (key == "adminPower") s.adminPower = ctx.required(node, field, 0, 1e20);
        else if (key == "reloadCapTier") s.reloadCapTier = ctx.rarity(node, field, Rarity::Apex);
        else ctx.fail("unknown scaling field '" + key + "'");
    }
}

void parsePetalCurves(Ctx& ctx, PetalConfig& p, const Json& node) {
    if (!node.isObject()) {
        ctx.fail("rarityStats must be an object");
        return;
    }
    for (const std::string& key : node.keys()) {
        PetalStatCurve curve;
        if (key == "knockback") curve.stat = &PetalStats::knockback;
        else if (key == "attractionForce") curve.stat = &PetalStats::attractionForce;
        else if (key == "cameraZoom") curve.stat = &PetalStats::cameraZoom;
        else if (key == "luck") curve.modifier = &PetalModifiers::luck;
        else if (key == "rotationSpeed") curve.modifier = &PetalModifiers::rotationSpeed;
        else if (key == "speed") curve.modifier = &PetalModifiers::speed;
        else if (key == "playerRadius") curve.modifier = &PetalModifiers::playerRadius;
        else if (key == "petalAttractionRadius") curve.modifier = &PetalModifiers::petalAttractionRadius;
        else {
            ctx.fail("unknown rarityStats field '" + key + "'");
            continue;
        }
        const auto& values = node[key];
        if (!values.isArray() || values.size() != curve.values.size()) {
            ctx.fail("rarityStats." + key + " needs one value per tier from Common through Apex");
            continue;
        }
        // Use the same bounds as the corresponding base stat or modifier.
        double lo = curve.stat ? -kMaxBaseStat : -100.0;
        double hi = curve.stat ? kMaxBaseStat : 100.0;
        if (curve.stat == &PetalStats::cameraZoom) {
            // Down to the 0.05 an admin petal is floored at (stats.cpp), so a
            // tier above Eternal's 0.1 can still see farther.
            lo = 0.05;
            hi = 10.0;
        } else if (curve.modifier == &PetalModifiers::petalAttractionRadius) {
            lo = 0;
            hi = kWorldSize;
        }
        for (std::size_t i = 0; i < values.size(); ++i) {
            const Json& v = values[i];
            if (v.isNull()) continue;
            const double n = v.asDouble();
            if (!v.isNumber() || !std::isfinite(n) || n < lo || n > hi) {
                ctx.fail("invalid rarityStats." + key + " at " + kRarityNames[i]);
                continue;
            }
            curve.values[i] = n;
        }
        p.rarityStats.push_back(curve);
    }
}

// Parse the petal.
// Time O(bytes + log fields + T), space O(bytes + S).
PetalConfig parsePetal(Ctx& ctx, const std::string& id, const Json& src,
                       const ContentIds& mobIds, const ContentIds* petalIds = nullptr) {
    PetalConfig p;
    p.id = id;
    p.egg = isEggPetalId(id);
    p.name = ctx.text(src, "name", id);
    p.description = ctx.text(src, "description");
    p.image = ctx.text(src, "image");
    p.colorRgba = readColor(ctx, src, "color", p.color);
    p.rarityFills = parseRarityFills(ctx, src);
    p.rarityCounts = parseRarityCounts(ctx, src);
    p.rarityBuffs = parseRarityBuffs(ctx, src);

    // What one costs in the shop at the COMMON tier; shopPrice() runs the
    // rarity ladder up from here. Mandatory, for the reason the mob XP table
    // is: the price used to live in a hand-kept table in shop.h that named
    // thirty of the eighty-four petals, and the other fifty-four all cost the
    // same ten stars -- not because anyone priced them at ten, but because
    // that was what a missing entry cost. A petal nobody has priced should
    // stop the load, not quietly become cheap.
    p.price = ctx.required(src, "price", 0.0, kMaxBaseStat);

    p.damage = ctx.range(src, "damage", 0.0, -kMaxBaseStat, kMaxBaseStat);
    p.damageFromMobBody = ctx.boolean(src, "damageFromMobBody");

    // A missing or null health is not a petal with no hit points -- ten
    // entries use it to mean "this thing has no health pool at all" (pure
    // modifiers, projectile emitters). Zeroing it would break them on the
    // first tick, so the absence becomes a flag instead of a number.
    const bool hasHealthPool = src.contains("health") && src["health"].isNumber();
    if (src.contains("health") && !src["health"].isNumber()) {
        ctx.warn(std::string("health is ") + typeName(src["health"]) +
                 "; treating the petal as unbreakable");
    }
    p.breakable = hasHealthPool;
    p.health = hasHealthPool ? ctx.range(src, "health", 1.0, 0.0, kMaxBaseStat) : 0.0;

    p.size = ctx.range(src, "size", 1.0, kMinSize, kMaxSize);
    // Same key and same bounds as a mob's: a petal's artwork can be grown or
    // shrunk without moving the body the server damages from.
    p.visualScale = ctx.range(src, "visual_scale", 1.0, 0.0, kMaxSize);
    p.worldScale = ctx.range(src, "world_scale", 1.0, 0.0, kMaxSize);
    p.iconScale = ctx.range(src, "icon_scale", 1.0, 0.0, kMaxSize);
    p.iconRing = ctx.range(src, "icon_ring", 1.0, 0.0, kMaxSize);
    p.cooldownMillis = ctx.range(src, "cooldown", kDefaultPetalReloadMillis, 0.0, kMaxCooldownMillis);
    p.count = ctx.integer(src, "count", 1, 0, 64);
    p.isAdminPetal = ctx.boolean(src, "isAdminPetal");
    p.ownSource = ctx.boolean(src, "ownSource");
    if (ctx.boolean(src, "inDevelopment") || ctx.boolean(src, "unobtainable"))
        p.obtainable = false;
    else if (src.contains("obtainable"))
        p.obtainable = ctx.boolean(src, "obtainable");
    p.faceOutward = ctx.boolean(src, "faceOutward");
    p.forgesInto = ctx.text(src, "forgesInto");
    p.minRarity = ctx.rarity(src, "minRarity");
    p.tradable = ctx.boolean(src, "tradable", true);

    p.modifiers = parseModifiers(ctx, src);

    p.knockback = ctx.range(src, "knockback", p.knockback, -kMaxBaseStat, kMaxBaseStat);
    p.projectile = parseProjectile(ctx, src, nullptr, &mobIds);
    p.projectileReflection = parseProjectileReflection(ctx, src);
    p.range = ctx.range(src, "range", 0.0, 0.0, kWorldSize);
    p.bodyDamage = ctx.range(src, "bodyDamage", 0.0, 0.0, kMaxBaseStat);
    p.armorReduction = ctx.range(src, "armorReduction", 0.0, 0.0, kMaxBaseStat);
    p.armorPerStack = ctx.range(src, "armorPerStack", 0.0, 0.0, kMaxBaseStat);
    p.petalArmor = ctx.range(src, "petalArmor", 0.0, 0.0, kMaxBaseStat);
    p.petDamageScale = ctx.range(src, "petDamageScale", 1.0, 0.0, 1000.0);
    p.flatHealth = ctx.boolean(src, "flatHealth");
    p.clawCritDamage = ctx.range(src, "clawCritDamage", 0.0, 0.0, kMaxBaseStat);
    p.bonusMobGroup = ctx.text(src, "bonusMobGroup");
    p.bonusMobGroupDamage = ctx.range(src, "bonusMobGroupDamage", 1.0, 0.0, kMaxBaseStat);
    // A FRACTION, not a percentage: 0.35 heals a third of the hit. Above one
    // is legal -- gardn's mythic fang heals three times what it deals -- and
    // the bound only keeps a typo from reading as a full heal on every graze.
    p.lifesteal = ctx.range(src, "lifesteal", 0.0, 0.0, 100.0);
    p.equipFlags = parseEquipFlags(ctx.text(src, "equipFlags"));
    if (petalIds) {
        if (src.contains("effect")) parsePetalEffect(ctx, p.effect, src["effect"]);
        if (src.contains("mechanics"))
            parsePetalMechanics(ctx, p.mechanics, src["mechanics"], mobIds, *petalIds);
        if (src.contains("scaling")) parsePetalScaling(ctx, p.scaling, src["scaling"]);
        if (src.contains("rarityStats")) parsePetalCurves(ctx, p, src["rarityStats"]);
        if (p.mechanics.wornStrikeIntervalMs > 0 && (p.equipFlags & EquipCutter))
            p.equipFlags |= EquipLightningCutter;
        if (p.effect.onCollision && src["mechanics"].contains("contactSummon"))
            ctx.fail("contactSummon and effect.onCollision cannot share the first collision");
    }

    p.poisonPerSecond = ctx.range(src, "poison", 0.0, 0.0, kMaxPoisonPerMillis) * 1000.0;
    p.poisonDurationMillis = ctx.range(src, "poisonDuration", 0.0, 0.0, kMaxDurationMillis);
    p.extraPoisonMillis = ctx.range(src, "extraPoisonDuration", 0.0, 0.0, kMaxDurationMillis);
    p.noHealDurationMillis = ctx.range(src, "noHealDuration", 0.0, 0.0, kMaxDurationMillis);
    p.burrowMillis = ctx.range(src, "burrowDuration", 0.0, 0.0, kMaxDurationMillis);

    p.speed = ctx.range(src, "speed", 0.0, -kMaxSpeedUnits, kMaxSpeedUnits);
    p.noPhysics = ctx.boolean(src, "noPhysics");
    p.defendOnly = ctx.boolean(src, "defendOnly");
    p.ignoresMobs = ctx.boolean(src, "ignoresMobs");
    p.clumped = ctx.boolean(src, "clumped");
    p.clumpFacesInward = ctx.boolean(src, "clumpFacesInward");
    p.clumpSpacing = ctx.range(src, "clumpSpacing", 1.0, 0.0, kMaxSize);
    p.clumpOutsideRing = ctx.boolean(src, "clumpOutsideRing");
    p.independentHealth = ctx.boolean(src, "independentHealth");
    p.perPieceStats = ctx.boolean(src, "perPieceStats");
    p.wallCollide = ctx.boolean(src, "wallCollide");
    p.emissive = ctx.boolean(src, "emissive");

    p.burstHeal = ctx.range(src, "burstHeal", 0.0, 0.0, kMaxBaseStat);
    p.burstHealChargeMillis = ctx.range(src, "burstHealChargeMs", 0.0, 0.0, kMaxDurationMillis);
    p.passiveHeal = ctx.range(src, "passiveHeal", 0.0, 0.0, kMaxBaseStat);
    p.passiveHealRadius = ctx.range(src, "passiveHealRadius", 0.0, 0.0, kWorldSize);
    p.passiveHealDefendOnly = ctx.boolean(src, "passiveHealDefendOnly");
    p.passiveHealBelow = ctx.range(src, "passiveHealBelow", 0.0, 0.0, 1.0);
    p.killHeal = ctx.range(src, "killHeal", 0.0, 0.0, kMaxBaseStat);
    p.killHealDurationMillis = ctx.range(src, "killHealDuration", 0.0, 0.0, kMaxDurationMillis);
    p.burstShield = ctx.range(src, "burstShield", 0.0, 0.0, kMaxBaseStat);

    p.baseMaxMana = ctx.range(src, "baseMaxMana", 0.0, 0.0, kMaxBaseStat);
    p.burstMana = ctx.range(src, "burstMana", 0.0, 0.0, kMaxBaseStat);
    p.burstManaChargeMillis = ctx.range(src, "burstManaChargeMs", 0.0, 0.0, kMaxDurationMillis);
    p.passiveMana = ctx.range(src, "passiveMana", 0.0, 0.0, kMaxBaseStat);
    p.requiredMana = ctx.range(src, "requiredMana", 0.0, 0.0, kMaxBaseStat);
    p.manaCostGrowth = ctx.range(src, "manaCostGrowth", 0.0, 0.0, 10.0);
    p.unshotDamage = ctx.range(src, "unshotDamage", 1.0, 0.0, 1.0);
    p.maxEquipped = ctx.integer(src, "maxEquipped", 0, 0, kLoadoutActiveSlots);
    p.lightningDamage = ctx.boolean(src, "lightningDamage");
    if (src.contains("element")) {
        const std::string name = ctx.text(src, "element");
        for (int i = static_cast<int>(ElementalDamage::Pyro);
             i <= static_cast<int>(ElementalDamage::Glitch); ++i) {
            const auto element = static_cast<ElementalDamage>(i);
            if (name == elementalLabel(element).name ||
                (element == ElementalDamage::Glitch && name == "Glitch")) {
                p.element = element;
            }
        }
        if (p.element == ElementalDamage::None) ctx.warn("unknown petal element: " + name);
    }
    const double elementalDamage = ctx.range(src, "elementalDamage", -1.0, 0.0, kMaxBaseStat);
    if (p.element != ElementalDamage::None && elementalDamage >= 0.0) {
        p.elementalDamage = elementalDamage;
    }

    if (src.contains("fixedDirection")) {
        p.hasFixedDirection = true;
        p.fixedDirection = wrapAngle(ctx.range(src, "fixedDirection", 0.0, -1e4, 1e4));
    }

    p.visualOffsetX = ctx.range(src, "visualOffsetX", 0.0, -kMaxVisualOffset, kMaxVisualOffset);
    if (src.contains("visualOffsetY")) {
        const Json& node = src["visualOffsetY"];
        const double raw = node.isNumber() ? node.asDouble() : 0.0;
        if (!node.isNumber()) {
            ctx.warn(std::string("visualOffsetY is ") + typeName(node) + "; ignored");
        } else if (!std::isfinite(raw) || std::fabs(raw) > kMaxVisualOffset) {
            // -1e100 is not an offset, it is a way of shoving a sprite off the
            // world to hide it. Say what it meant; propagating the number
            // would turn every transform it touches into an infinity.
            ctx.warn("visualOffsetY " + num(raw) +
                     " is not a drawable offset; hiding the petal instead");
            p.hidden = true;
        } else {
            p.visualOffsetY = raw;
        }
    }

    p.damageIntervalMillis =
        ctx.range(src, "damageCooldown", kPetalHitIntervalMillis, 0.0, kMaxDurationMillis);
    p.damageCooldownPerMob = ctx.boolean(src, "damageCooldownPerMob");
    p.cameraZoom = ctx.range(src, "cameraZoom", 1.0, 0.1, 10.0);
    p.lightRadius = ctx.range(src, "lightRadius", 0.0, 0.0, kWorldSize);
    p.lightColorRgba = readColor(ctx, src, "lightColor", p.lightColor);

    p.petMobId = ctx.text(src, "petMobType");
    p.petMobIndex = ctx.link(mobIds, p.petMobId, "petMobType");
    p.petMobRarity = ctx.rarity(src, "petMobRarity");
    p.petCount = ctx.integer(src, "petCount", 1, 1, 64);
    p.petMobRandom = ctx.boolean(src, "petMobRandom");
    p.petCountMax = ctx.integer(src, "petCountMax", p.petCount, p.petCount, 64);
    p.petLifetimeMillis = ctx.range(src, "petLifetimeMs", 0.0, 0.0, kMaxDurationMillis);
    p.petManaCost = ctx.range(src, "petManaCost", 0.0, 0.0, kMaxBaseStat);
    p.petSummonIntervalScale = ctx.range(src, "petSummonIntervalScale", 1.0, 0.01, 100.0);
    p.maxHealthGrowth = ctx.range(src, "maxHealthGrowth", 0.0, 0.0, 10.0);

    p.slowFactor = ctx.range(src, "slowFactor", 1.0, 0.0, 1.0);
    p.slowDurationMillis = ctx.range(src, "slowDuration", 0.0, 0.0, kMaxDurationMillis);

    p.spongeDamageDurationMillis = ctx.range(src, "spongeDamageDuration", 0.0, 0.0, kMaxDurationMillis);
    // A weave needs BOTH numbers to mean anything: an amplitude at no frequency
    // is a shot held permanently off-axis, and a frequency at no amplitude is
    // a straight line with a phase nobody reads. Either one missing leaves the
    // petal flying straight rather than half-curving.
    p.waveAmplitude = ctx.range(src, "waveAmplitude", 0.0, 0.0, kMaxWaveAmplitude);
    p.waveFrequency = ctx.range(src, "waveFrequency", 0.0, 0.0, kMaxWaveFrequency);
    if (p.waveAmplitude <= 0.0 || p.waveFrequency <= 0.0) {
        p.waveAmplitude = 0.0;
        p.waveFrequency = 0.0;
    }
    p.attractionForce = ctx.range(src, "attractionForce", 0.0, -kMaxBaseStat, kMaxBaseStat);
    p.webRadius = ctx.range(src, "webRadius", 0.0, 0.0, kWorldSize);
    p.radiation = parseRadiation(ctx, src);
    return p;
}

/// The object keys whose value is an object, twice over.
///
/// `sorted` is what indices are assigned from, so that a server and a client
/// reading the same file necessarily agree on what entry 17 is. `source` is
/// the file's own key order, which is what the browser iterates when it lays
/// out a catalogue -- `Object.keys(PETAL_CONFIG)` is insertion order, and a
/// shop sorted alphabetically is a different shop.
struct KeySet {
    std::vector<std::string> sorted;
    std::vector<std::string> source;
};

// Get the usable keys.
// Time O(n^2), space O(keys + bytes) (amortized).
KeySet usableKeys(const Json& doc, const char* what, Ctx& ctx) {
    KeySet keys;
    keys.source.reserve(doc.keys().size());
    for (const std::string& key : doc.keys()) {
        if (doc[key].isObject()) {
            keys.source.push_back(key);
        } else {
            ctx.subject = std::string(what) + " '" + key + "'";
            ctx.warn(std::string("is ") + typeName(doc[key]) + ", not an object; skipped");
        }
    }
    keys.sorted = keys.source;
    std::sort(keys.sorted.begin(), keys.sorted.end());
    return keys;
}

// Check for the expected suffix.
// Time O(bytes), space O(1).
bool endsWith(const std::string& text, const char* suffix) {
    const std::size_t n = std::strlen(suffix);
    return text.size() >= n && text.compare(text.size() - n, n, suffix) == 0;
}

/// The browser's darkenColor(hex, 0.7) (src/petals.ts:757-775): each channel
/// floored to 70%, re-emitted as `#rrggbb`. Only ever fed a mob's own colour,
/// which every entry in mobs.json writes as six hex digits; anything else
/// keeps its own value rather than becoming the string "NaN" as the reference
/// would.
/// Darken the hex.
/// Time O(bytes), space O(bytes).
std::string darkenHex(const std::string& hex) {
    if (hex.size() != 7 || hex[0] != '#') return hex;
    char out[8] = "#000000";
    for (int i = 0; i < 3; ++i) {
        const int hi = hexDigit(hex[1 + i * 2]);
        const int lo = hexDigit(hex[2 + i * 2]);
        if (hi < 0 || lo < 0) return hex;
        const int channel = static_cast<int>((hi * 16 + lo) * 0.7);
        static const char kDigits[] = "0123456789abcdef";
        out[1 + i * 2] = kDigits[(channel >> 4) & 0xF];
        out[2 + i * 2] = kDigits[channel & 0xF];
    }
    return std::string(out);
}

/// Stars per point of the mob's common-tier XP, and the floor under that.
///
/// Ten and ten, so the ordinary mob -- common XP of 1 -- still hatches from a
/// ten-star egg, which is what every egg cost when eggs fell through to the
/// shop's default price. A mob worth more than that costs more; a mob worth
/// nothing at all still does not hand out free pets.
inline constexpr double kEggStarsPerXp = 10.0;
inline constexpr double kMinEggPrice = 10.0;
/// A generated egg's secondary reload: how often it hatches once on the ring.
inline constexpr double kEggHatchMillis = 500.0;
/// A generated egg's first reload: how long it takes to come back on the ring.
inline constexpr double kEggReloadMillis = 10000.0;

/// One synthesised `<mob>_egg`, exactly as src/petals.ts:784-820 builds it.
///
/// The eggs are not in petals.json and never have been: the TypeScript build
/// generated one per non-pet mob at import time, and every surface that lists
/// petals -- the shop, the gallery, the drop tables, the crafting grid --
/// treats them as ordinary entries. Generating them here rather than editing
/// the JSON is what kept that build and this one reading one file.
/// Get the egg petal.
/// Time O(bytes), space O(bytes) (expected).
PetalConfig eggPetal(const std::string& mobId, const MobConfig& mob,
                     const ContentIds& mobIds) {
    PetalConfig p;
    p.id = mobId + "_egg";
    p.egg = true;
    p.name = mob.name + " Egg";
    p.description = "A petal that spawns a " + lowerCase(mob.name) + " pet";
    p.color = "#000000";
    p.colorRgba = 0x000000FFu;
    p.image = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"32\" height=\"32\" "
              "viewBox=\"0 0 32 32\" fill=\"none\">\n<circle r=\"13\" cx=\"16\" cy=\"16\" fill=\"" +
              mob.color + "\" stroke=\"" + darkenHex(mob.color) + "\" stroke-width=\"4\"/>\n</svg>";
    p.damage = 10.0;
    p.health = 10.0;
    p.size = 1.0;
    // 10 s to come back on the ring (2026-12-14; was 5 s).
    p.cooldownMillis = kEggReloadMillis;
    // The secondary reload -- how long the egg waits on the ring before its
    // pet hatches again -- is half a second, not the full ten-second reload
    // (user's rule, 2026-12-02).
    p.petSummonIntervalScale = kEggHatchMillis / p.cooldownMillis;
    p.count = 1;
    // The one price nobody can write down, because the petal itself is not
    // written down -- so it is derived from what the mob is WORTH. The mob's
    // COMMON tier is the one to read: a base price is a common-tier price and
    // the shop's ladder scales it from there, so an egg tracks its mob up the
    // ladder instead of being flat at ten stars the way every egg used to be.
    const double worth = mob.xp[static_cast<std::size_t>(Rarity::Common)];
    p.price = std::max(kMinEggPrice, kEggStarsPerXp * worth);
    // A pet variant is preferred where the mob has one -- the sun does -- and
    // otherwise the egg hatches the mob itself.
    const std::string petId = mobId + "_pet";
    p.petMobId = mobIds.count(petId) != 0 ? petId : mobId;
    const auto it = mobIds.find(p.petMobId);
    p.petMobIndex = it == mobIds.end() ? kInvalidIndex : it->second;
    p.petMobRarity = Rarity::Common;
    return p;
}

} // namespace

// ---------------------------------------------------------------------------
// ContentRegistry
// ---------------------------------------------------------------------------

// Load the content registry.
// Time O(T), space O(S) (including loadFiles() and joinPath()).
bool ContentRegistry::load(const std::string& dataDir, std::string& errorOut) {
    if (!loadFiles(joinPath(dataDir, "mobs.json"), joinPath(dataDir, "petals.json"), errorOut)) {
        return false;
    }
    // mob_drops.json is not parsed here -- the server's loot system and the
    // client's gallery each read it for themselves -- but BOTH sides read it,
    // so its bytes belong in the hash: a client holding an older drop table
    // would otherwise shake hands and quote drop chances the server no longer
    // rolls. Folded after petals.json and before the maps, always in that
    // order; a directory without the file folds nothing, which still differs
    // from one that has it.
    std::string dropsText;
    if (readFile(joinPath(dataDir, "mob_drops.json"), dropsText)) {
        hash_ = net::contentHash(dropsText, hash_);
    }
    foldMapsIntoHash(dataDir);
    return true;
}

// Combine the maps into hash.
// Time O(n^3 + T), space O(bytes + S).
void ContentRegistry::foldMapsIntoHash(const std::string& dataDir) {
    // The manifest's own bytes first -- its ORDER is the realm order -- then
    // every map it names, in that order. Both sides stage the same files
    // flat beside the manifest (CMake copies them by basename), so the same
    // bytes are hashed on the client and the server. A map the manifest
    // names but the directory lacks folds an empty string: still a
    // difference from a directory that has it, which is the point.
    std::string manifestText;
    if (!readFile(joinPath(dataDir, "maps.json"), manifestText)) return;
    hash_ = net::contentHash(manifestText, hash_);
    Json manifest;
    std::string parseError;
    if (!Json::parse(manifestText, manifest, parseError) || !manifest.contains("maps")) return;
    for (const Json& entry : manifest["maps"].items()) {
        // A GENERATED map has no file: the manifest's bytes above already say
        // its seed and size, and what those bake into is the generator's code,
        // so its version is what is folded. The tileset it paints with is
        // folded too, as any map's is: the same staged tileset.tsj.
        if (entry.isObject() && entry.contains("generated")) {
            hash_ = net::contentHash("worldgen v" + std::to_string(worldgen::kWorldGenVersion), hash_);
            std::string tilesetText;
            readFile(joinPath(dataDir, "tileset.tsj"), tilesetText);
            hash_ = net::contentHash(tilesetText, hash_);
            continue;
        }
        const std::string file = entry.isObject() ? entry["file"].asString() : entry.asString();
        if (file.empty()) continue;
        std::string mapText;
        readFile(joinPath(dataDir, file.c_str()), mapText);
        hash_ = net::contentHash(mapText, hash_);
        // AND THE TILESETS THE MAP NAMES. A .tmj references its palette
        // externally, and everything a body actually collides with -- every
        // collision shape the Tile Collision Editor writes, and the `water` tag
        // that says which of them are water -- lives in that file rather than
        // in the map. Hashing the map alone let a server and a client hold
        // DIFFERENT GEOMETRY and shake hands, which is precisely what the
        // client's own collision leans on this hash to rule out: editing a
        // wall's shape in Tiled touches the .tsj and nothing else.
        //
        // By BASENAME beside the manifest, because that is how both sides stage
        // them (cpp/CMakeLists.txt reads the same references out of the maps).
        // A tileset named by two maps is folded once per naming, on both sides
        // alike, so the order is still a function of the manifest.
        Json map;
        std::string mapError;
        if (!Json::parse(mapText, map, mapError)) continue;
        for (const Json& tileset : map["tilesets"].items()) {
            const std::string source = tileset["source"].asString();
            if (source.empty()) continue; // an embedded palette is in the map's own bytes
            std::string tilesetText;
            readFile(joinPath(dataDir, fileNameOf(source).c_str()), tilesetText);
            hash_ = net::contentHash(tilesetText, hash_);
        }
    }
}

namespace {
/// One petal's or mob's stats at every tier, on one set of ladders.
/// Get the petal page.
/// Time O(T), space O(S) (including buildPetalStats()).
std::array<PetalStats, kRarityCount> petalPage(const PetalConfig& c, StatScaling scaling) {
    std::array<PetalStats, kRarityCount> page;
    for (int t = 0; t < kRarityCount; ++t) {
        page[static_cast<std::size_t>(t)] = buildPetalStats(c, static_cast<Rarity>(t), scaling);
    }
    return page;
}
// Get the mob page.
// Time O(1), space O(1).
std::array<MobStats, kRarityCount> mobPage(const MobConfig& c, StatScaling scaling) {
    std::array<MobStats, kRarityCount> page;
    for (int t = 0; t < kRarityCount; ++t) {
        page[static_cast<std::size_t>(t)] = buildMobStats(c, static_cast<Rarity>(t), scaling);
    }
    return page;
}
} // namespace

// Load the files.
// Time O(n^2 + T), space O(n + S) (expected, amortized).
bool ContentRegistry::loadFiles(const std::string& mobsPath, const std::string& petalsPath,
                                std::string& errorOut) {
    // Everything is built into locals and only committed at the end: a failed
    // reload has to leave a running server with the content it already had.
    std::string mobsText, petalsText;
    if (!readFile(mobsPath, mobsText)) {
        errorOut = "cannot read " + mobsPath;
        return false;
    }
    if (!readFile(petalsPath, petalsText)) {
        errorOut = "cannot read " + petalsPath;
        return false;
    }

    Json mobsDoc, petalsDoc;
    std::string parseError;
    if (!Json::parse(mobsText, mobsDoc, parseError)) {
        errorOut = mobsPath + ": " + parseError;
        return false;
    }
    if (!Json::parse(petalsText, petalsDoc, parseError)) {
        errorOut = petalsPath + ": " + parseError;
        return false;
    }
    if (!mobsDoc.isObject()) {
        errorOut = mobsPath + ": top level is not an object";
        return false;
    }
    if (!petalsDoc.isObject()) {
        errorOut = petalsPath + ": top level is not an object";
        return false;
    }

    std::vector<std::string> warnings;
    std::vector<std::string> errors;
    Ctx ctx{warnings, errors, {}};

    // Read through const references: Json's non-const operator[] INSERTS, and
    // a missing key would otherwise grow the document while it is scanned.
    const Json& mobsRoot = mobsDoc;
    const Json& petalsRoot = petalsDoc;

    const KeySet mobKeys = usableKeys(mobsRoot, "mob", ctx);
    const KeySet petalKeys = usableKeys(petalsRoot, "petal", ctx);
    if (mobKeys.sorted.empty()) {
        errorOut = mobsPath + ": no mob definitions";
        return false;
    }
    if (petalKeys.sorted.empty()) {
        errorOut = petalsPath + ": no petal definitions";
        return false;
    }

    // The mobs whose egg petal has to be synthesised, in the mob file's own
    // order. A pet is not something that lays an egg, and a hand-written
    // `<mob>_egg` in petals.json wins over a generated one.
    std::vector<std::string> eggMobIds;
    for (const std::string& mobId : mobKeys.source) {
        if (endsWith(mobId, "_pet")) continue;
        if (std::binary_search(petalKeys.sorted.begin(), petalKeys.sorted.end(), mobId + "_egg")) {
            continue;
        }
        eggMobIds.push_back(mobId);
    }

    // One index space over the file's petals and the generated eggs together,
    // still assigned in sorted order so that both ends of the wire agree.
    std::vector<std::string> petalIdList = petalKeys.sorted;
    petalIdList.reserve(petalIdList.size() + eggMobIds.size());
    for (const std::string& mobId : eggMobIds)
        petalIdList.push_back(mobId + "_egg");
    std::sort(petalIdList.begin(), petalIdList.end());

    if (mobKeys.sorted.size() > kInvalidIndex || petalIdList.size() > kInvalidIndex) {
        errorOut = "content has more entries than an index can name";
        return false;
    }
    // Reserve custom_ even for malformed or unknown design prefixes.
    for (const std::string& key : mobKeys.sorted) {
        if (isCustomId(key)) {
            errorOut = "mob '" + key + "' uses a skin-studio design prefix";
            return false;
        }
    }
    for (const std::string& key : petalIdList) {
        if (isCustomId(key)) {
            errorOut = "petal '" + key + "' uses a skin-studio design prefix";
            return false;
        }
    }

    // Ids are mapped before anything is parsed so that cross-references
    // (a nest's escorts, a petal's pet, a mob's ammunition) resolve in one
    // pass instead of needing a fixup afterwards.
    std::unordered_map<std::string, std::uint16_t> mobIds, petalIds;
    for (std::size_t i = 0; i < mobKeys.sorted.size(); ++i) {
        mobIds[mobKeys.sorted[i]] = static_cast<std::uint16_t>(i);
    }
    for (std::size_t i = 0; i < petalIdList.size(); ++i) {
        petalIds[petalIdList[i]] = static_cast<std::uint16_t>(i);
    }

    std::vector<MobConfig> mobs;
    std::vector<PetalConfig> petals;
    std::vector<MobGroup> mobGroups;
    std::unordered_map<std::string, std::uint16_t> mobGroupIds;
    // Room for the skin-studio designs too: see putCreationMob.
    mobs.reserve(mobKeys.sorted.size() + kMaxCreationMobs);
    petals.reserve(petalIdList.size() + kMaxCreationPetals);

    // Mobs are walked in SORTED key order, so the group table's order -- first
    // mention wins -- is a function of the file's contents rather than of its
    // key order. Two builds of the same data therefore number the groups
    // identically, which matters because a group index is what a spawn band's
    // resolved distribution holds.
    for (const std::string& key : mobKeys.sorted) {
        ctx.subject = "mob '" + key + "'";
        mobs.push_back(parseMob(ctx, key, mobsRoot[key], mobIds, petalIds, mobGroups, mobGroupIds));
    }
    // Only after the loop: a head sorts before its `_body`, so the body's
    // config does not exist yet when the head's link is resolved.
    for (const MobConfig& head : mobs) {
        if (head.segmentBodyIndex < mobs.size()) mobs[head.segmentBodyIndex].chainBody = true;
    }
    for (const std::string& key : petalIdList) {
        if (std::binary_search(petalKeys.sorted.begin(), petalKeys.sorted.end(), key)) {
            ctx.subject = "petal '" + key + "'";
            petals.push_back(parsePetal(ctx, key, petalsRoot[key], mobIds, &petalIds));
            const auto entrance = petals.back().mechanics.dungeonOnEquip;
            if (petalsRoot[key]["mechanics"].contains("dungeonOnEquip") &&
                (entrance >= mobs.size() || !mobs[entrance].dungeon.present)) {
                ctx.fail("dungeonOnEquip must name a mob with a dungeon");
            }
            const std::string& bonusGroup = petals.back().bonusMobGroup;
            if (!bonusGroup.empty() && mobGroupIds.find(bonusGroup) == mobGroupIds.end()) {
                ctx.fail("bonusMobGroup '" + bonusGroup + "' is no mob's group");
            }
            continue;
        }
        // Generated: the id is `<mob>_egg` and the mob is one this build has,
        // because that is the only way the id got onto the list.
        const std::string mobId = key.substr(0, key.size() - 4);
        petals.push_back(eggPetal(mobId, mobs[mobIds[mobId]], mobIds));
    }

    // Catalogue order: the file's own keys first, then the eggs in mob-file
    // order, because that is where the browser appends them to
    // BASE_PETAL_CONFIGS and therefore where Object.keys() reports them.
    std::vector<std::uint16_t> petalOrder;
    petalOrder.reserve(petalIdList.size());
    for (const std::string& key : petalKeys.source)
        petalOrder.push_back(petalIds[key]);
    for (const std::string& mobId : eggMobIds)
        petalOrder.push_back(petalIds[mobId + "_egg"]);

    // The same mobs the drop tables hand an egg out for (DropTables), hatched
    // the way that egg hatches them: the sun's is its pet variant.
    std::vector<std::uint16_t> randomPetMobs;
    for (const std::string& mobId : mobKeys.source) {
        if (endsWith(mobId, "_pet") || mobs[mobIds[mobId]].noEggDrop) continue;
        const auto egg = petalIds.find(mobId + "_egg");
        if (egg == petalIds.end()) continue;
        const std::uint16_t hatches = petals[egg->second].petMobIndex;
        if (hatches != kInvalidIndex) randomPetMobs.push_back(hatches);
    }

    // A mandatory field nobody supplied is not something to load around: the
    // whole load is refused and the registry keeps what it already had. A
    // handful of the complaints go into the message and the rest are counted,
    // because a file saved without prices produces one of these per petal and
    // the point is to name the problem, not to print it eighty-four times.
    if (!errors.empty()) {
        constexpr std::size_t kMaxReported = 5;
        const std::size_t shown = std::min(errors.size(), kMaxReported);
        errorOut.clear();
        for (std::size_t i = 0; i < shown; ++i) {
            if (i != 0) errorOut += "; ";
            errorOut += errors[i];
        }
        if (errors.size() > shown) {
            errorOut += " (and " + std::to_string(errors.size() - shown) + " more)";
        }
        return false;
    }

    std::uint32_t hash = net::contentHash(mobsText);
    hash = net::contentHash(petalsText, hash);

    mobs_ = std::move(mobs);
    petals_ = std::move(petals);
    // The files are everything again: no design survives a load.
    creationMobIds_.clear();
    creationPetalIds_.clear();
    creationMobSources_.clear();
    creationPetalSources_.clear();
    mobGroups_ = std::move(mobGroups);
    mobGroupIds_ = std::move(mobGroupIds);
    mobIds_ = std::move(mobIds);
    petalIds_ = std::move(petalIds);
    petalOrder_ = std::move(petalOrder);
    randomPetMobs_ = std::move(randomPetMobs);

    standIns_.clear();
    for (std::size_t i = 0; i < mobs_.size(); ++i) {
        if (mobs_[i].replacesMobs()) standIns_.push_back(static_cast<std::uint16_t>(i));
    }

    // The orb conversion tables, built once here rather than looked up per
    // drop: a mob dying is a hot path and this is a straight index.
    // Build the forms.
    // Callback time O(petals * bytes), space O(petals + bytes) (expected).
    const auto buildForms = [this](const std::string& prefix, std::vector<std::uint16_t>& form,
                                   std::vector<std::uint16_t>& source) {
        form.assign(petals_.size(), kInvalidIndex);
        source.assign(petals_.size(), kInvalidIndex);
        const std::string orb = prefix + "orb";
        for (std::size_t i = 0; i < petals_.size(); ++i) {
            const std::string& id = petals_[i].id;
            if (id.compare(0, prefix.size(), prefix) != 0) continue;
            // See ContentRegistry::magicFormOf for why the orb is the one
            // pairing that is spelled out instead of derived.
            const std::string base = id == orb ? "rose" : id.substr(prefix.size());
            // `glitch_egg` is the generated egg of the mob called glitch, not a
            // form of the petal called egg.
            if (base == "egg") continue;
            // `glitch_stick` is the Crypto elemental stick, not a glitch form
            // of the plain stick: it hits for its listed elemental damage and
            // drops only through the `elemental_stick` row.
            if (petalIsElementalStick(petals_[i])) continue;
            const auto found = petalIds_.find(base);
            if (found == petalIds_.end()) continue;
            form[found->second] = static_cast<std::uint16_t>(i);
            source[i] = found->second;
        }
    };
    // Third Eye's magic form is magic_third_eye, found like any other.
    buildForms("magic_", magicForm_, magicSource_);
    buildForms("glitch_", glitchForm_, glitchSource_);
    // Likewise every petal's stats at every tier: see petalStats().
    // Each on the game's ladders and on the Rift's (StatScaling).
    petalStats_.clear();
    petalStats_.reserve(petals_.size() + kMaxCreationPetals);
    riftPetalStats_.clear();
    riftPetalStats_.reserve(petals_.size() + kMaxCreationPetals);
    filePetalCount_ = petals_.size();
    for (std::size_t i = 0; i < petals_.size(); ++i) {
        petalStats_.push_back(petalPage(petals_[i], StatScaling::Normal));
        riftPetalStats_.push_back(petalPage(petals_[i], StatScaling::Rift));
    }
    // And every mob's: see mobStats().
    mobStats_.clear();
    mobStats_.reserve(mobs_.size() + kMaxCreationMobs);
    riftMobStats_.clear();
    riftMobStats_.reserve(mobs_.size() + kMaxCreationMobs);
    fileMobCount_ = mobs_.size();
    ++creationRevision_;
    for (std::size_t i = 0; i < mobs_.size(); ++i) {
        mobStats_.push_back(mobPage(mobs_[i], StatScaling::Normal));
        riftMobStats_.push_back(mobPage(mobs_[i], StatScaling::Rift));
    }
    warnings_ = std::move(warnings);
    hash_ = hash;
    errorOut.clear();
    return true;
}

// Get the mob group index.
// Time O(bytes), space O(1) (expected).
std::uint16_t ContentRegistry::mobGroupIndex(const std::string& id) const {
    const auto found = mobGroupIds_.find(id);
    return found == mobGroupIds_.end() ? kInvalidIndex : found->second;
}

// Get the creation link mobs.
// Time O(ids * bytes), space O(bytes) (expected).
std::unordered_map<std::string, std::uint16_t>
ContentRegistry::creationLinkMobs(const std::string& selfMob, std::uint16_t selfIndex) const {
    std::unordered_map<std::string, std::uint16_t> ids;
    for (const auto& [skinId, index] : creationMobIds_) {
        if (index < mobs_.size() && !mobs_[index].creationRetired) ids[creationMobId(skinId)] = index;
    }
    if (!selfMob.empty()) ids[selfMob] = selfIndex;
    return ids;
}

// Get the creation link petals.
// Time O(items + ids * bytes), space O(items + bytes) (expected).
std::unordered_map<std::string, std::uint16_t>
ContentRegistry::creationLinkPetals(const std::string& selfPetal, std::uint16_t selfIndex) const {
    std::unordered_map<std::string, std::uint16_t> ids = petalIds_;
    for (const auto& [skinId, index] : creationPetalIds_) {
        if (index < petals_.size() && !petals_[index].creationRetired) {
            ids[creationPetalId(skinId)] = index;
        }
    }
    if (!selfPetal.empty()) ids[selfPetal] = selfIndex;
    return ids;
}

// Parse the creation mob.
// Time O(n + T), space O(nodes + bytes + S).
bool ContentRegistry::parseCreationMob(std::uint16_t index, const std::string& skinId,
                                       const Json& entry, MobConfig& out, std::string& errorOut,
                                       std::vector<std::string>* warningsOut) const {
    // Parsed by the file's own reader, against a scratch group table so the
    // design joins none of the file's groups.
    const std::string id = creationMobId(skinId);
    Json source = entry;
    source.erase("groups");
    source["noEggDrop"] = true;
    std::vector<std::string> warnings, errors;
    Ctx ctx{warnings, errors, "design '" + skinId + "'"};
    std::vector<MobGroup> scratchGroups;
    std::unordered_map<std::string, std::uint16_t> scratchGroupIds;
    out = parseMob(ctx, id, source, creationLinkMobs(id, index), creationLinkPetals({}, 0),
                   scratchGroups, scratchGroupIds);
    if (warningsOut != nullptr) *warningsOut = std::move(warnings);
    if (!errors.empty()) {
        errorOut = errors.front();
        return false;
    }
    out.groups.clear();
    out.noEggDrop = true;
    out.creation = true;
    out.creationSkinId = skinId;
    return true;
}

// Parse the creation petal.
// Time O(bytes + T), space O(bytes + S).
bool ContentRegistry::parseCreationPetal(std::uint16_t index, const std::string& skinId,
                                         const Json& entry, PetalConfig& out, std::string& errorOut,
                                         std::vector<std::string>* warningsOut) const {
    std::vector<std::string> warnings, errors;
    Ctx ctx{warnings, errors, "design '" + skinId + "'"};
    // The petal's own id is not among what it links to: a design petal
    // naming itself as its own ammunition would be a loop, not a shot.
    (void)index;
    out = parsePetal(ctx, creationPetalId(skinId), entry, creationLinkMobs({}, 0));
    if (warningsOut != nullptr) *warningsOut = std::move(warnings);
    if (!errors.empty()) {
        errorOut = errors.front();
        return false;
    }
    // Nothing a design can name reaches past its own numbers.
    out.bonusMobGroup.clear();
    out.creation = true;
    out.creationSkinId = skinId;
    return true;
}

// Relink the creations.
// Time O(n^3 + T), space O(bytes + S).
void ContentRegistry::relinkCreations(const std::string& id, std::uint16_t exceptMob,
                                      std::uint16_t exceptPetal) {
    const std::string needle = jsonEscape(id);
    for (auto& [index, source] : creationMobSources_) {
        if (index == exceptMob || index >= mobs_.size()) continue;
        MobConfig& held = mobs_[index];
        if (held.creationRetired || held.creationSkinId.empty()) continue;
        if (source.text.find(needle) == std::string::npos) continue;
        MobConfig config;
        std::string error;
        if (!parseCreationMob(index, held.creationSkinId, source.entry, config, error)) continue;
        config.creationRetired = held.creationRetired;
        config.creationDrops = held.creationDrops;
        held = std::move(config);
        mobStats_[index] = mobPage(held, StatScaling::Normal);
        riftMobStats_[index] = mobPage(held, StatScaling::Rift);
        ++creationRevision_;
    }
    for (auto& [index, source] : creationPetalSources_) {
        if (index == exceptPetal || index >= petals_.size()) continue;
        PetalConfig& held = petals_[index];
        if (held.creationRetired || held.creationSkinId.empty()) continue;
        if (source.text.find(needle) == std::string::npos) continue;
        PetalConfig config;
        std::string error;
        if (!parseCreationPetal(index, held.creationSkinId, source.entry, config, error)) continue;
        config.creationRetired = held.creationRetired;
        held = std::move(config);
        petalStats_[index] = petalPage(held, StatScaling::Normal);
        riftPetalStats_[index] = petalPage(held, StatScaling::Rift);
        ++creationRevision_;
    }
}

// Store the creation mob.
// Time O(n + T), space O(bytes + nodes + S) (expected, amortized).
std::uint16_t ContentRegistry::putCreationMob(std::uint16_t index, const std::string& skinId,
                                              const Json& entry, bool retired,
                                              std::vector<CreationDrop> drops, std::string& errorOut,
                                              bool relocate) {
    if (index != kInvalidIndex && index < fileMobCount_) {
        errorOut = "index " + std::to_string(index) + " is one of the file's mobs";
        return kInvalidIndex;
    }
    if (index == kInvalidIndex) index = static_cast<std::uint16_t>(mobs_.size());
    if (index >= fileMobCount_ + kMaxCreationMobs) {
        errorOut = "the design table is full";
        return kInvalidIndex;
    }
    if (!entry.isObject() || !isDesignSkinId(skinId)) {
        errorOut = "not a mob entry";
        return kInvalidIndex;
    }
    const std::string id = creationMobId(skinId);
    // The same design somewhere else would leave two indices answering to it.
    const auto held = creationMobIds_.find(skinId);
    if (held != creationMobIds_.end() && held->second != index) {
        if (!relocate) {
            errorOut = "design " + skinId + " is already at index " + std::to_string(held->second);
            return kInvalidIndex;
        }
        const std::uint16_t was = held->second;
        creationMobIds_.erase(held);
        creationMobSources_.erase(was);
        MobConfig& old = mobs_[was];
        old.id = kCustomMobPrefix;
        old.creationSkinId.clear();
        old.creationRetired = true;
    }

    MobConfig config;
    creationWarnings_.clear();
    if (!parseCreationMob(index, skinId, entry, config, errorOut, &creationWarnings_)) {
        return kInvalidIndex;
    }
    config.creationRetired = retired;
    config.creationDrops = std::move(drops);

    // A gap -- an index past the end -- is filled with retired blanks, so
    // every index below this one still names something.
    padCreationBlanks(index);
    const std::array<MobStats, kRarityCount> stats = mobPage(config, StatScaling::Normal);
    const std::array<MobStats, kRarityCount> rift = mobPage(config, StatScaling::Rift);
    if (index == mobs_.size()) {
        mobs_.push_back(std::move(config));
        mobStats_.push_back(stats);
        riftMobStats_.push_back(rift);
    } else {
        // An edit, or a blank being filled: in place, so the index and every
        // entity carrying it stay put.
        const std::string& was = mobs_[index].creationSkinId;
        if (!was.empty() && was != skinId) creationMobIds_.erase(was);
        mobs_[index] = std::move(config);
        mobStats_[index] = stats;
        riftMobStats_[index] = rift;
    }
    creationMobIds_[skinId] = index;
    creationMobSources_[index] = CreationSource{entry, entry.dump()};
    ++creationRevision_;
    relinkCreations(id, index, kInvalidIndex);
    errorOut.clear();
    return index;
}

// Check the petal is design drop.
// Time O(bytes), space O(bytes).
bool petalIsDesignDrop(const ContentRegistry& content, std::uint16_t index) {
    if (index >= content.petalCount()) return false;
    const PetalConfig& petal = content.petal(index);
    if (petal.creation) return !petal.creationRetired && !petal.creationSkinId.empty();
    return petalIsMobLoot(content, index);
}

// Store the creation petal.
// Time O(n + T), space O(bytes + nodes + S) (expected, amortized).
std::uint16_t ContentRegistry::putCreationPetal(std::uint16_t index, const std::string& skinId,
                                                const Json& entry, bool retired, std::string& errorOut,
                                                bool relocate) {
    if (index != kInvalidIndex && index < filePetalCount_) {
        errorOut = "index " + std::to_string(index) + " is one of the file's petals";
        return kInvalidIndex;
    }
    if (index == kInvalidIndex) index = static_cast<std::uint16_t>(petals_.size());
    if (index >= filePetalCount_ + kMaxCreationPetals) {
        errorOut = "the petal design table is full";
        return kInvalidIndex;
    }
    if (!entry.isObject() || !isDesignSkinId(skinId)) {
        errorOut = "not a petal entry";
        return kInvalidIndex;
    }
    const std::string id = creationPetalId(skinId);
    const auto held = creationPetalIds_.find(skinId);
    if (held != creationPetalIds_.end() && held->second != index) {
        if (!relocate) {
            errorOut = "design " + skinId + " is already at index " + std::to_string(held->second);
            return kInvalidIndex;
        }
        const std::uint16_t was = held->second;
        creationPetalIds_.erase(held);
        creationPetalSources_.erase(was);
        PetalConfig& old = petals_[was];
        old.id = kCustomPetalPrefix;
        old.creationSkinId.clear();
        old.creationRetired = true;
    }

    PetalConfig config;
    creationWarnings_.clear();
    if (!parseCreationPetal(index, skinId, entry, config, errorOut, &creationWarnings_)) {
        return kInvalidIndex;
    }
    config.creationRetired = retired;

    padCreationPetalBlanks(index);
    const std::array<PetalStats, kRarityCount> stats = petalPage(config, StatScaling::Normal);
    const std::array<PetalStats, kRarityCount> rift = petalPage(config, StatScaling::Rift);
    if (index == petals_.size()) {
        petals_.push_back(std::move(config));
        petalStats_.push_back(stats);
        riftPetalStats_.push_back(rift);
    } else {
        const std::string& was = petals_[index].creationSkinId;
        if (!was.empty() && was != skinId) creationPetalIds_.erase(was);
        petals_[index] = std::move(config);
        petalStats_[index] = stats;
        riftPetalStats_[index] = rift;
    }
    creationPetalIds_[skinId] = index;
    creationPetalSources_[index] = CreationSource{entry, entry.dump()};
    ++creationRevision_;
    relinkCreations(id, kInvalidIndex, index);
    errorOut.clear();
    return index;
}

// Pad the creation petal blanks.
// Time O(petals * bytes + T), space O(bytes + S) (including petalPage()).
void ContentRegistry::padCreationPetalBlanks(std::size_t size) {
    size = std::min(size, filePetalCount_ + kMaxCreationPetals);
    while (petals_.size() < size) {
        PetalConfig blank;
        // A blank answers to no id: it holds a place, nothing more.
        blank.id = kCustomPetalPrefix;
        blank.name = "Unknown";
        blank.creation = true;
        blank.creationRetired = true;
        petalStats_.push_back(petalPage(blank, StatScaling::Normal));
        riftPetalStats_.push_back(petalPage(blank, StatScaling::Rift));
        petals_.push_back(std::move(blank));
        ++creationRevision_;
    }
}

// Retire the creation petal.
// Time O(T), space O(S) (including padCreationPetalBlanks()).
void ContentRegistry::retireCreationPetal(std::uint16_t index, bool retired) {
    if (index < filePetalCount_) return;
    if (index >= petals_.size()) padCreationPetalBlanks(static_cast<std::size_t>(index) + 1);
    if (index >= petals_.size()) return;
    if (petals_[index].creationRetired == retired) return;
    petals_[index].creationRetired = retired;
    ++creationRevision_;
}

// Get the creation petal index.
// Time O(bytes), space O(1) (expected).
std::uint16_t ContentRegistry::creationPetalIndex(const std::string& skinId) const {
    const auto found = creationPetalIds_.find(skinId);
    return found == creationPetalIds_.end() ? kInvalidIndex : found->second;
}

// Pad the creation blanks.
// Time O(mobs * bytes), space O(bytes) (amortized).
void ContentRegistry::padCreationBlanks(std::size_t size) {
    size = std::min(size, fileMobCount_ + kMaxCreationMobs);
    while (mobs_.size() < size) {
        MobConfig blank;
        // A blank answers to no id: it holds a place, nothing more.
        blank.id = kCustomMobPrefix;
        blank.name = "Unknown";
        blank.noEggDrop = true;
        blank.creation = true;
        blank.creationRetired = true;
        mobStats_.push_back(mobPage(blank, StatScaling::Normal));
        riftMobStats_.push_back(mobPage(blank, StatScaling::Rift));
        mobs_.push_back(std::move(blank));
        ++creationRevision_;
    }
}

// Retire the creation mob.
// Time O(mobs * bytes), space O(bytes).
void ContentRegistry::retireCreationMob(std::uint16_t index, bool retired) {
    if (index < fileMobCount_) return;
    // A client told only that an index it never had is retired keeps the
    // indices above it in step with a blank.
    if (index >= mobs_.size()) padCreationBlanks(static_cast<std::size_t>(index) + 1);
    if (index >= mobs_.size()) return;
    if (mobs_[index].creationRetired == retired) return;
    mobs_[index].creationRetired = retired;
    ++creationRevision_;
}

// Get the creation mob index.
// Time O(bytes), space O(1) (expected).
std::uint16_t ContentRegistry::creationMobIndex(const std::string& skinId) const {
    const auto found = creationMobIds_.find(skinId);
    return found == creationMobIds_.end() ? kInvalidIndex : found->second;
}

// Check the petal is mob loot.
// Time O(bytes), space O(bytes).
bool petalIsMobLoot(const ContentRegistry& content, std::uint16_t index) {
    if (index >= content.petalCount()) return false;
    const PetalConfig& petal = content.petal(index);
    if (petal.creation) return false;
    if (petal.isAdminPetal) return false;
    if (petal.id == "cutter" || petal.id == "lightning_cutter") return false;
    // Prism is made from Glass in the crafting panel, not mob loot.
    if (petal.id == "prism_mirror") return false;
    // The Apex kill counter awards Keys. Keep them out of random and studio
    // drops without excluding them from the star shop.
    if (petal.id == kDungeonKeyPetalId) return false;
    // Handed out by a rule of their own: the sacrifice, the crown.
    if (petalHasOwnSource(petal)) return false;
    // A magic petal is CONVERTED into, never dropped. Leaving it in the
    // pool would put an apex magic leaf in front of a flower wearing a
    // common orb, straight past the gate the orb exists to be. A glitch
    // petal likewise.
    if (content.isMagicForm(index) || content.isGlitchForm(index)) return false;
    if (petal.id.size() > 4 && petal.id.compare(petal.id.size() - 4, 4, "_egg") == 0) {
        const std::uint16_t layer = content.mobIndex(petal.id.substr(0, petal.id.size() - 4));
        if (layer != kInvalidIndex && content.mob(layer).noEggDrop) return false;
    }
    return true;
}

// Get the mob group.
// Time O(1), space O(1).
const MobGroup& ContentRegistry::mobGroup(std::uint16_t index) const {
    static const MobGroup kMissing{"<unknown>", {}};
    if (index >= mobGroups_.size()) return kMissing;
    return mobGroups_[index];
}

// Look up the mob.
// Time O(1), space O(1).
const MobConfig& ContentRegistry::mob(std::uint16_t index) const {
    // Prepare the fallback values.
    // Callback time O(1), space O(1).
    static const MobConfig kMissing = [] {
        MobConfig m;
        m.id = "<unknown>";
        m.name = "Unknown";
        return m;
    }();
    return index < mobs_.size() ? mobs_[index] : kMissing;
}

// Look up the petal.
// Time O(1), space O(1).
const PetalConfig& ContentRegistry::petal(std::uint16_t index) const {
    // Prepare the fallback values.
    // Callback time O(1), space O(1).
    static const PetalConfig kMissing = [] {
        PetalConfig p;
        p.id = "<unknown>";
        p.name = "Unknown";
        p.breakable = false;
        return p;
    }();
    return index < petals_.size() ? petals_[index] : kMissing;
}

namespace {
// Get the matches design ID.
// Time O(bytes), space O(bytes).
bool matchesDesignId(std::string_view id, std::string_view prefix, std::string_view skinId) {
    return !skinId.empty() && id.rfind(prefix, 0) == 0 && id.substr(prefix.size()) == skinId;
}
} // namespace

// Check whether the mob is allowed in this realm.
// Time O(bytes), space O(bytes).
bool ContentRegistry::mobAllowedIn(std::uint16_t index, Realm realm) const {
    if (index < fileMobCount_) return true;
    if (realm != kCustomRealm || index >= mobs_.size()) return false;
    const MobConfig& mob = mobs_[index];
    return mob.creation && matchesDesignId(mob.id, kCustomMobPrefix, mob.creationSkinId);
}

// Check whether the petal is allowed in this realm.
// Time O(bytes), space O(bytes).
bool ContentRegistry::petalAllowedIn(std::uint16_t index, Realm realm) const {
    if (index < filePetalCount_) return true;
    if (realm != kCustomRealm || index >= petals_.size()) return false;
    const PetalConfig& petal = petals_[index];
    return petal.creation && matchesDesignId(petal.id, kCustomPetalPrefix, petal.creationSkinId);
}

// Get the mob index.
// Time O(bytes), space O(bytes) (expected).
std::uint16_t ContentRegistry::mobIndex(const std::string& id) const {
    if (isCustomMobId(id)) return creationMobIndex(id.substr(std::string(kCustomMobPrefix).size()));
    auto it = mobIds_.find(id);
    return it == mobIds_.end() ? kInvalidIndex : it->second;
}

// Get the petal index.
// Time O(bytes), space O(bytes) (expected).
std::uint16_t ContentRegistry::petalIndex(const std::string& id) const {
    if (isCustomPetalId(id)) {
        return creationPetalIndex(id.substr(std::string(kCustomPetalPrefix).size()));
    }
    auto it = petalIds_.find(id);
    if (it == petalIds_.end() && id == kLegacyMagicEyePetalId) it = petalIds_.find(kMagicEyePetalId);
    if (it == petalIds_.end() && id == kLegacyKeyPetalId) it = petalIds_.find(kDungeonKeyPetalId);
    return it == petalIds_.end() ? kInvalidIndex : it->second;
}

// Choose a random pet fighters.
// Time O(mobs), space O(mobs) (amortized).
std::vector<std::uint16_t> ContentRegistry::randomPetFighters(Rarity rarity) const {
    std::vector<std::uint16_t> fighters;
    for (const std::uint16_t mob : randomPetMobs_) {
        if (mobStats(mob, rarity).ai != AiKind::Passive) fighters.push_back(mob);
    }
    return fighters;
}

// Get the mob stats.
// Time O(1), space O(1).
const MobStats& ContentRegistry::mobStats(std::uint16_t index, Rarity r) const {
    // Every tier past the ends reads as the end it is past, which is what
    // buildMobStats() does with one too.
    const auto tier = static_cast<std::size_t>(rarityIndex(clampRarity(rarityIndex(r))));
    if (index < mobStats_.size()) return mobStats_[index][tier];
    // An unknown index is the placeholder mob(), as everywhere else.
    // Prepare the fallback values.
    // Callback time O(1), space O(1).
    static const std::array<MobStats, kRarityCount> kMissing = [this] {
        std::array<MobStats, kRarityCount> stats;
        for (int t = 0; t < kRarityCount; ++t) {
            stats[static_cast<std::size_t>(t)] =
                buildMobStats(mob(kInvalidIndex), static_cast<Rarity>(t));
        }
        return stats;
    }();
    return kMissing[tier];
}

// Get the mob stats.
// Time O(1), space O(1).
const MobStats& ContentRegistry::mobStats(std::uint16_t index, Rarity r, StatScaling scaling) const {
    if (scaling != StatScaling::Rift || index >= riftMobStats_.size()) return mobStats(index, r);
    return riftMobStats_[index][static_cast<std::size_t>(rarityIndex(clampRarity(rarityIndex(r))))];
}

// Get the universal mob stats.
// Time O(1), space O(1).
MobStats ContentRegistry::universalMobStats(std::uint16_t index) const {
    MobStats stats = mobStats(index, Rarity::Apex);
    stats.health *= kUniversalBossHealthScale;
    stats.damage *= universalPhaseStats(1).bodyDamageScale;
    stats.poisonPerSecond *= universalPhaseStats(1).bodyDamageScale;
    // Follow the usual radius-to-mass rule, retaining anchored mobs' mass
    // multiplier rather than making their larger bodies easier to push.
    const double massScale = stats.mass / bodyMassForRadius(stats.radius);
    stats.radius *= kUniversalMobSizeScale;
    stats.mass = bodyMassForRadius(stats.radius) * massScale;
    const double speedScale = universalMobSpeedScale(mob(index).id);
    stats.speed *= speedScale;
    stats.chaseSpeed *= speedScale;
    stats.cruiseSpeed *= speedScale;
    stats.disguiseSpeed *= speedScale;
    return stats;
}

// Get the petal stats.
// Time O(1), space O(1) (after fallback initialization).
const PetalStats& ContentRegistry::petalStats(std::uint16_t index, Rarity r) const {
    // Every tier past the ends reads as the end it is past, which is what
    // buildPetalStats() does with one too.
    const auto tier = static_cast<std::size_t>(rarityIndex(clampRarity(rarityIndex(r))));
    if (index < petalStats_.size()) return petalStats_[index][tier];
    // An unknown index is the placeholder petal(), as everywhere else.
    // Prepare the fallback values.
    // Callback time O(T), space O(S) (including buildPetalStats()).
    static const std::array<PetalStats, kRarityCount> kMissing = [this] {
        std::array<PetalStats, kRarityCount> stats;
        for (int t = 0; t < kRarityCount; ++t) {
            stats[static_cast<std::size_t>(t)] =
                buildPetalStats(petal(kInvalidIndex), static_cast<Rarity>(t));
        }
        return stats;
    }();
    return kMissing[tier];
}

// Get the petal stats.
// Time O(1), space O(1) (after fallback initialization).
const PetalStats& ContentRegistry::petalStats(std::uint16_t index, Rarity r,
                                              StatScaling scaling) const {
    if (scaling != StatScaling::Rift || index >= riftPetalStats_.size()) {
        return petalStats(index, r);
    }
    return riftPetalStats_[index][static_cast<std::size_t>(rarityIndex(clampRarity(rarityIndex(r))))];
}

// ---------------------------------------------------------------------------
// Process-wide content
// ---------------------------------------------------------------------------

namespace {
// Get the registry.
// Time O(1), space O(1).
ContentRegistry& registry() {
    static ContentRegistry instance;
    return instance;
}
} // namespace

// Get the petal camera zoom.
// Time O(1), space O(1).
double petalCameraZoom(const ContentRegistry& registry, std::uint16_t petalIndex, Rarity rarity) {
    if (petalIndex >= registry.petalCount()) return 1.0;
    constexpr double kFloor = 0.3;
    const double asked = registry.petalStats(petalIndex, rarity).cameraZoom;
    // No positive-only guard: a tier that takes the figure through zero lands
    // on the floor, not back on 1.
    return registry.petal(petalIndex).mechanics.unrestrictedZoom ? asked : std::max(kFloor, asked);
}

// Get the content.
// Time O(1), space O(1).
const ContentRegistry& content() {
    return registry();
}
// Get the mutable content.
// Time O(1), space O(1).
ContentRegistry& mutableContent() {
    return registry();
}

// Load the content.
// Time O(T), space O(S) (including load()).
bool loadContent(const std::string& dataDir, std::string& errorOut) {
    return registry().load(dataDir, errorOut);
}

// Get the mob undead time in milliseconds.
// Time O(1), space O(1).
double mobUndeadMillis(const MobConfig& config, Rarity rarity) {
    if (!(config.undeadMillis > 0.0)) return 0.0;
    const double tier = static_cast<double>(static_cast<int>(rarity));
    const double superTier = static_cast<double>(static_cast<int>(Rarity::Super));
    const double rise = config.undeadMillis - config.undeadCommonMillis;
    return std::max(0.0, config.undeadCommonMillis + rise * tier / superTier);
}

} // namespace flix
