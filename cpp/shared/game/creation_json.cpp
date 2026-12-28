// sanitizeCreationEntry: what of a design's hand-written petals.json /
// mobs.json keys (CreationStats::entry) is let into the game.
//
// The skin studio's JSON editor lets a designer write any key the loader
// reads. The loader already holds every number to a range a data file may use
// (config.cpp), so what is left to decide here is which keys a PLAYER may set
// at all, and how far the ones that multiply bodies may go:
//
//   * kept as written: the behaviours (poison, heal, light, a projectile, a
//     petal ring, lightning, webs, ...) -- the loader bounds them;
//   * the studio's own: the name, the picture and the numbers its Stats view
//     sets. The editor moves those into CreationStats; here they are dropped,
//     so the studio's own limits on them stand;
//   * never: admin, trade and forge flags, NPC services, dungeons, biome
//     replacement, a random pet out of every mob, an untouchable mob;
//   * capped: anything that puts more bodies in the world per petal or per
//     mob -- shots, pets, summons, broods -- and the few numbers that make
//     one body enormous or blind the camera;
//   * any mob it names must be a design: the Custom mode's mobs are the
//     studio's, and a design that hatched a file boss would break that.
//
// Shared, so the studio says what the server will do before it is sent.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "shared/game/config.h"
#include "shared/game/skin_format.h"

namespace flix {
namespace {

using Notes = std::vector<std::string>*;

// Note the creation JSON.
// Time O(1), space O(1) (amortized).
void note(Notes notes, std::string text) {
    if (notes != nullptr) notes->push_back(std::move(text));
}

// Get the quoted.
// Time O(bytes), space O(bytes).
std::string quoted(const std::string& key) {
    return "\"" + key + "\"";
}

// Format the number text.
// Time O(bytes), space O(1).
std::string numberText(double v) {
    if (v == std::floor(v) && std::fabs(v) < 1e15) return std::to_string(static_cast<long long>(v));
    std::string text = std::to_string(v);
    while (!text.empty() && text.back() == '0')
        text.pop_back();
    if (!text.empty() && text.back() == '.') text.pop_back();
    return text;
}

/// `value` held to lo..hi when it is a number; a number outside is moved in
/// and noted. Anything else is left for the loader to warn about.
/// Limit the value to the permitted range.
/// Time O(nodes + bytes), space O(nodes + bytes).
Json clamped(const std::string& path, const Json& value, double lo, double hi, Notes notes) {
    if (!value.isNumber()) return value;
    const double v = value.asDouble();
    if (!std::isfinite(v)) {
        note(notes, quoted(path) + " is not a finite number; set to " + numberText(lo));
        return Json(lo);
    }
    const double held = std::clamp(v, lo, hi);
    if (held != v) {
        note(notes, quoted(path) + " " + numberText(v) + " is past what a design may use; " +
                        numberText(held) + " instead");
    }
    return Json(held);
}

/// A mob id a design may name: another design's, never the file's.
/// Check the design mob.
/// Time O(bytes), space O(bytes).
bool designMob(const Json& value) {
    return value.isString() && isCustomMobId(value.asString());
}

// Get the mob ref refusal.
// Time O(bytes), space O(bytes).
std::string mobRefRefusal(const std::string& path, const Json& value) {
    const std::string named = value.isString() ? "\"" + value.asString() + "\"" : "that";
    return quoted(path) + ": " + named +
           " is not a mob design. Only designs spawn in the Custom mode: name one as "
           "\"" +
           std::string(kCustomMobPrefix) + "<its id>\" (its Browse card's Copy JSON).";
}

/// Copies the members of `in` the caller lists into `out`, a number among
/// them clamped to its bounds. Members not listed are kept as written: the
/// loader reads what it knows of a nested object and warns about the rest.
struct Bound {
    const char* key;
    double lo, hi;
};

// Get the bound object.
// Time O(n^3 + T), space O(bytes + nodes + S) (including clamped()).
Json boundObject(const std::string& path, const Json& in, std::initializer_list<Bound> bounds,
                 Notes notes) {
    Json out = Json::object();
    for (const std::string& key : in.keys()) {
        const Json& value = in[key];
        const Bound* bound = nullptr;
        for (const Bound& b : bounds) {
            if (key == b.key) bound = &b;
        }
        out[key] =
            bound != nullptr ? clamped(path + "." + key, value, bound->lo, bound->hi, notes) : value;
    }
    return out;
}

/// What to do with one key of an entry. `out` is unset when the key goes.
using Rule = bool (*)(const std::string& key, const Json& in, Json& out, SkinKind kind, Notes);

// Keep the creation JSON.
// Time O(1), space O(1).
bool keep(const std::string&, const Json& in, Json& out, SkinKind, Notes) {
    out = in;
    return true;
}

#define FLIX_CLAMP_RULE(name, lo, hi)                                                                  \
    bool name(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {              \
        out = clamped(key, in, lo, hi, notes);                                                         \
        return true;                                                                                   \
    }

/// The bodies one petal may bring: pets per petal, and their ceiling.
constexpr double kMaxPets = 4;
/// Shots per volley or burst, a mob's ring of petals, a brood.
constexpr double kMaxBodies = 8;
/// A light, a web, a radiation field: wide, but not the whole map.
constexpr double kMaxRadius = 2000;
/// The art's own scales: a petal's picture up to five times its body.
constexpr double kMaxArtScale = 5;

// Check the pet count rule.
// Time O(1), space O(1).
FLIX_CLAMP_RULE(petCountRule, 1, kMaxPets)
// Check the radius rule.
// Time O(1), space O(1).
FLIX_CLAMP_RULE(radiusRule, 0, kMaxRadius)
// Check the art scale rule.
// Time O(1), space O(1).
FLIX_CLAMP_RULE(artScaleRule, 0, kMaxArtScale)
// A wider view is a PVP advantage, and a far one costs every client what it
// draws: a little either way.
// Check the camera zoom rule.
// Time O(1), space O(1).
FLIX_CLAMP_RULE(cameraZoomRule, 0.5, 2)

// Check the mob ref rule.
// Time O(bytes), space O(bytes).
bool mobRefRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    if (!designMob(in)) {
        note(notes, mobRefRefusal(key, in));
        return false;
    }
    out = in;
    return true;
}

/// A list of mob designs, at most `most` of them.
/// Get the mob list.
/// Time O(items * bytes + items * nodes), space O(bytes + nodes).
Json mobList(const std::string& path, const Json& in, std::size_t most, Notes notes) {
    Json out = Json::array();
    if (!in.isArray()) return out;
    for (const Json& item : in.items()) {
        if (!designMob(item)) {
            note(notes, mobRefRefusal(path, item));
            continue;
        }
        if (out.size() >= most) {
            note(notes, quoted(path) + " holds at most " + std::to_string(most) + "; the rest dropped");
            break;
        }
        out.push(item);
    }
    return out;
}

// Check the mob list rule.
// Time O(items * bytes + items * nodes), space O(bytes + nodes).
bool mobListRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    out = mobList(key, in, static_cast<std::size_t>(kMaxBodies), notes);
    return out.size() > 0;
}

// Spawn the waves rule.
// Time O(items * bytes + T), space O(bytes + S) (including quoted() and mobList()).
bool spawnWavesRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    out = Json::array();
    if (!in.isArray()) return false;
    for (const Json& wave : in.items()) {
        if (out.size() >= 4) {
            note(notes, quoted(key) + " holds at most 4 waves; the rest dropped");
            break;
        }
        Json members = mobList(key, wave, static_cast<std::size_t>(kMaxBodies), notes);
        if (members.size() > 0) out.push(std::move(members));
    }
    return out.size() > 0;
}

/// An object whose `mobType` must be a design and whose counts are capped.
/// Spawn the spec.
/// Time O(n + T), space O(bytes + items + S).
bool spawnSpec(const std::string& key, const Json& in, Json& out, Notes notes,
               std::initializer_list<Bound> bounds) {
    if (!in.isObject()) {
        out = in; // the loader warns and ignores it
        return true;
    }
    if (!designMob(in["mobType"])) {
        note(notes, mobRefRefusal(key + ".mobType", in["mobType"]));
        return false;
    }
    out = boundObject(key, in, bounds, notes);
    return true;
}

// Check the periodic spawn rule.
// Time O(T), space O(S) (including spawnSpec()).
bool periodicSpawnRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    // At most a few alive at once per parent, and not faster than once a
    // second: a design naming itself would otherwise double every interval.
    return spawnSpec(key, in, out, notes, {{"maxAlive", 0, kMaxBodies}, {"intervalMs", 1000, 1e9}});
}

// Check the death spawn rule.
// Time O(T), space O(S) (including spawnSpec()).
bool deathSpawnRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    return spawnSpec(key, in, out, notes, {{"count", 0, kMaxBodies}});
}

// Check the ambush rule.
// Time O(T), space O(S) (including spawnSpec()).
bool ambushRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    return spawnSpec(key, in, out, notes, {{"count", 0, kMaxBodies}});
}

// Disguise the rule.
// Time O(log fields + bytes), space O(bytes).
bool disguiseRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    if (!in.isObject()) {
        out = in;
        return true;
    }
    if (!designMob(in["as"])) {
        note(notes, mobRefRefusal(key + ".as", in["as"]));
        return false;
    }
    out = in;
    return true;
}

// Check the projectile rule.
// Time O(log fields + bytes + T), space O(bytes + S).
bool projectileRule(const std::string& key, const Json& in, Json& out, SkinKind kind, Notes notes) {
    if (!in.isObject()) {
        out = in;
        return true;
    }
    out = boundObject(
        key, in, {{"count", 1, kMaxBodies}, {"burstCount", 1, kMaxBodies}, {"summonMax", 1, kMaxPets}},
        notes);
    // A petal's shot may summon where it lands: a design, like every mob.
    if (kind == SkinKind::Petal && out.contains("summonMobType") && !designMob(out["summonMobType"])) {
        note(notes, mobRefRefusal(key + ".summonMobType", out["summonMobType"]));
        out.erase("summonMobType");
        out.erase("summonMax");
    }
    return true;
}

// Check the petal ring rule.
// Time O(T), space O(S) (including boundObject()).
bool petalRingRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    if (!in.isObject()) {
        out = in;
        return true;
    }
    out = boundObject(key, in,
                      {{"count", 0, kMaxBodies}, {"maxCount", 0, kMaxBodies}, {"countPerRarity", 0, 1}},
                      notes);
    return true;
}

// Check the rarity counts rule.
// Time O(n^2 + T), space O(bytes + S) (including clamped()).
bool rarityCountsRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    if (!in.isObject()) {
        out = in;
        return true;
    }
    out = Json::object();
    for (const std::string& tier : in.keys()) {
        out[tier] = clamped(key + "." + tier, in[tier], 1, kMaxCreationCount, notes);
    }
    return true;
}

// Check the rarity buffs rule.
// Time O(n^2 + T), space O(bytes + nodes + S) (including boundObject()).
bool rarityBuffsRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    if (!in.isObject()) {
        out = in;
        return true;
    }
    out = Json::object();
    for (const std::string& tier : in.keys()) {
        const Json& buff = in[tier];
        out[tier] =
            buff.isObject() ? boundObject(key + "." + tier, buff, {{"extraPets", 0, 2}}, notes) : buff;
    }
    return true;
}

// Check the player modifiers rule.
// Time O(T), space O(S) (including boundObject()).
bool playerModifiersRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    if (!in.isObject()) {
        out = in;
        return true;
    }
    // A flower a hundred times its size would sit on half the Custom map.
    out = boundObject(
        key, in,
        {{"playerRadius", 0.25, 4}, {"magnetism", 0, kMaxRadius}, {"attackRange", 0, kMaxRadius}},
        notes);
    return true;
}

// Check the radiation rule.
// Time O(T), space O(S) (including boundObject()).
bool radiationRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    if (!in.isObject()) {
        out = in;
        return true;
    }
    out = boundObject(key, in, {{"radius", 0, kMaxRadius}}, notes);
    return true;
}

// Choose a random size rule.
// Time O(nodes + bytes), space O(nodes + bytes).
bool randomSizeRule(const std::string& key, const Json& in, Json& out, SkinKind kind, Notes notes) {
    out = Json::array();
    if (!in.isArray() || in.size() != 2) {
        out = in; // the loader warns and spawns it at its base size
        return true;
    }
    const CreationLimits limits = creationLimits(kind);
    for (std::size_t i = 0; i < 2; ++i) {
        out.push(clamped(key, in[i], limits.minSize, limits.maxSize, notes));
    }
    return true;
}

// Equip the flags rule.
// Time O(bytes), space O(bytes).
bool equipFlagsRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    static const char* const kAllowed[] = {"Cutter",   "ThirdEye", "Observer",
                                           "Antennae", "Disc",     "Bandage"};
    const std::string flag = in.asString();
    for (const char* allowed : kAllowed) {
        if (flag == allowed) {
            out = in;
            return true;
        }
    }
    note(notes, quoted(key) + " \"" + flag + "\" can't be set on a design");
    return false;
}

// Check the mob minimum rarity rule.
// Time O(bytes), space O(bytes).
bool mobMinRarityRule(const std::string& key, const Json& in, Json& out, SkinKind, Notes notes) {
    // The Custom mode fields common to ultra and an apex on its own clock: a
    // floor above ultra would make every one of its crowd a boss.
    Rarity tier = Rarity::Common;
    if (!in.isString() || !tryParseRarity(in.asString(), tier)) {
        out = in;
        return true;
    }
    if (rarityIndex(tier) > rarityIndex(Rarity::Ultra)) {
        note(notes, quoted(key) + " is at most \"ultra\" on a design");
        out = Json("ultra");
        return true;
    }
    out = in;
    return true;
}

struct KeyRule {
    const char* key;
    Rule rule;
};

/// Every petals.json key parsePetal reads that a design may set.
const KeyRule kPetalKeys[] = {
    {"color", keep},
    {"rarityFills", keep},
    {"rarityCounts", rarityCountsRule},
    {"rarityBuffs", rarityBuffsRule},
    {"damageFromMobBody", keep},
    {"visual_scale", artScaleRule},
    {"world_scale", artScaleRule},
    {"icon_scale", artScaleRule},
    {"icon_ring", artScaleRule},
    {"ownSource", keep},
    {"faceOutward", keep},
    {"minRarity", keep},
    {"playerModifiers", playerModifiersRule},
    {"knockback", keep},
    {"projectile", projectileRule},
    {"projectileReflection", keep},
    {"range", keep},
    {"bodyDamage", keep},
    {"armorReduction", keep},
    {"armorPerStack", keep},
    {"petalArmor", keep},
    {"petDamageScale", keep},
    {"flatHealth", keep},
    {"clawCritDamage", keep},
    {"lifesteal", keep},
    {"equipFlags", equipFlagsRule},
    {"poison", keep},
    {"poisonDuration", keep},
    {"extraPoisonDuration", keep},
    {"noHealDuration", keep},
    {"burrowDuration", keep},
    {"speed", keep},
    {"noPhysics", keep},
    {"defendOnly", keep},
    {"ignoresMobs", keep},
    {"clumped", keep},
    {"clumpFacesInward", keep},
    {"clumpSpacing", keep},
    {"clumpOutsideRing", keep},
    {"independentHealth", keep},
    {"perPieceStats", keep},
    {"wallCollide", keep},
    {"emissive", keep},
    {"burstHeal", keep},
    {"burstHealChargeMs", keep},
    {"passiveHeal", keep},
    {"passiveHealDefendOnly", keep},
    {"passiveHealBelow", keep},
    {"killHeal", keep},
    {"killHealDuration", keep},
    {"burstShield", keep},
    {"baseMaxMana", keep},
    {"burstMana", keep},
    {"burstManaChargeMs", keep},
    {"passiveMana", keep},
    {"requiredMana", keep},
    {"manaCostGrowth", keep},
    {"unshotDamage", keep},
    {"maxEquipped", keep},
    {"lightningDamage", keep},
    {"element", keep},
    {"elementalDamage", keep},
    {"fixedDirection", keep},
    {"visualOffsetX", keep},
    {"visualOffsetY", keep},
    {"damageCooldown", keep},
    {"damageCooldownPerMob", keep},
    {"cameraZoom", cameraZoomRule},
    {"lightRadius", radiusRule},
    {"lightColor", keep},
    {"petMobType", mobRefRule},
    {"petMobRarity", keep},
    {"petCount", petCountRule},
    {"petCountMax", petCountRule},
    {"petLifetimeMs", keep},
    {"petManaCost", keep},
    {"petSummonIntervalScale", keep},
    {"maxHealthGrowth", keep},
    {"slowFactor", keep},
    {"slowDuration", keep},
    {"spongeDamageDuration", keep},
    {"waveAmplitude", keep},
    {"waveFrequency", keep},
    {"attractionForce", keep},
    {"webRadius", radiusRule},
    {"radiation", radiationRule},
};

/// Every mobs.json key parseMob reads that a design may set.
const KeyRule kMobKeys[] = {
    {"color", keep},
    {"armor", keep},
    {"evasion", keep},
    {"cooldown", keep},
    {"range", keep},
    {"visual_scale", artScaleRule},
    {"visualOffsetX", keep},
    {"visualOffsetY", keep},
    {"ai_type", keep},
    {"min_rarity", mobMinRarityRule},
    {"hideRotation", keep},
    {"reversed", keep},
    {"no_mob_collision", keep},
    {"collides_with_own_kind", keep},
    {"pets_collide_with_own_kind", keep},
    {"hole", keep},
    {"colony", keep},
    {"stinger", keep},
    {"bee_ai", keep},
    {"cruiseSpeed", keep},
    {"chase_speed", keep},
    {"crab_ai", keep},
    {"centipede_ai", keep},
    {"digger_ai", keep},
    {"hornet_ai", keep},
    {"gardn_ai", keep},
    {"petHealthScale", keep},
    {"petDamageScale", keep},
    {"random_size", randomSizeRule},
    {"initial_spawns", mobListRule},
    {"spawn_waves", spawnWavesRule},
    {"queen", mobRefRule},
    {"projectile", projectileRule},
    {"petal_ring", petalRingRule},
    {"periodic_spawn", periodicSpawnRule},
    {"death_spawn", deathSpawnRule},
    {"remains_ms", keep},
    {"undead_ms", keep},
    {"undead_common_ms", keep},
    {"ambush", ambushRule},
    {"lightning", keep},
    {"web", keep},
    {"dropProjectile", keep},
    {"recover", keep},
    {"jump", keep},
    {"disguise", disguiseRule},
    {"poison", keep},
    {"poisonDuration", keep},
    {"emissive", keep},
    {"light_color", keep},
    {"light_radius", radiusRule},
};

/// Keys the studio's own fields set (the footer's name, the board's picture,
/// the Stats view's numbers): the editor moves them into CreationStats.
const char* const kPetalStudioKeys[] = {"name", "image",    "description", "damage", "health",
                                        "size", "cooldown", "count",       "price"};
const char* const kMobStudioKeys[] = {"name", "image", "description", "damage", "health",
                                      "size", "speed", "xp",          "groups"};

/// Keys the loader reads that no design may set, and why.
struct Barred {
    const char* key;
    const char* why;
};
const Barred kBarred[] = {
    {"isAdminPetal", "admin petals are the server's"},
    {"tradable", "a design never leaves the Custom mode"},
    {"forgesInto", "a design never leaves the Custom mode"},
    {"bonusMobGroup", "designs belong to no group"},
    {"bonusMobGroupDamage", "designs belong to no group"},
    {"petMobRandom", "a random pet could be any mob, not a design"},
    {"intangible", "a mob nobody can hurt would hold its place forever"},
    {"npc", "NPC services are the map's"},
    {"dungeon", "dungeons are the map's"},
    {"replace_chance", "a design spawns only in the Custom mode"},
    {"replace_biomes", "a design spawns only in the Custom mode"},
    {"spawn_weight", "a design spawns only in the Custom mode"},
    {"noEggDrop", "a design has no egg"},
};

} // namespace

// Sanitize the creation entry JSON.
// Time O(keys * log fields + keys * bytes), space O(bytes).
Json sanitizeCreationEntryJson(SkinKind kind, const Json& entry, std::vector<std::string>* notes) {
    if (kind != SkinKind::Petal && kind != SkinKind::Mob) return Json();
    if (!entry.isObject()) {
        if (!entry.isNull()) note(notes, "the entry is not a JSON object; nothing of it kept");
        return Json();
    }
    const bool mob = kind == SkinKind::Mob;
    Json out = Json::object();
    for (const std::string& key : entry.keys()) {
        const Json& value = entry[key];
        bool studio = false;
        if (mob) {
            for (const char* k : kMobStudioKeys)
                studio = studio || key == k;
        } else {
            for (const char* k : kPetalStudioKeys)
                studio = studio || key == k;
        }
        if (studio) {
            note(notes, quoted(key) + " is set by the studio itself; ignored here");
            continue;
        }
        const Barred* barred = nullptr;
        for (const Barred& b : kBarred) {
            if (key == b.key) barred = &b;
        }
        if (barred != nullptr) {
            note(notes, quoted(key) + " can't be set on a design: " + barred->why);
            continue;
        }
        Rule rule = nullptr;
        if (mob) {
            for (const KeyRule& r : kMobKeys) {
                if (key == r.key) rule = r.rule;
            }
        } else {
            for (const KeyRule& r : kPetalKeys) {
                if (key == r.key) rule = r.rule;
            }
        }
        if (rule == nullptr) {
            note(notes, quoted(key) + " is not a key the game reads for a " +
                            std::string(mob ? "mob" : "petal") + "; dropped");
            continue;
        }
        Json kept;
        if (rule(key, value, kept, kind, notes)) out[key] = std::move(kept);
    }
    if (out.size() == 0) return Json();
    return out;
}

// Sanitize the creation entry.
// Time O(bytes + T), space O(bytes + S).
std::string sanitizeCreationEntry(SkinKind kind, const std::string& text,
                                  std::vector<std::string>* notes) {
    if (text.empty()) return {};
    Json parsed;
    std::string error;
    if (!Json::parse(text, parsed, error)) {
        note(notes, "the entry is not valid JSON: " + error);
        return {};
    }
    const Json kept = sanitizeCreationEntryJson(kind, parsed, notes);
    if (kept.isNull()) return {};
    std::string compact = kept.dump();
    if (compact.size() > kMaxCreationEntryBytes) {
        note(notes, "the extra keys come to " + std::to_string(compact.size()) + " bytes, past the " +
                        std::to_string(kMaxCreationEntryBytes) +
                        " a design may hold; none of them kept");
        return {};
    }
    return compact;
}

} // namespace flix
