// Rebalances petal stats against petal drop rates, anchored to the first C++
// version of the game.
//
// THE BASELINE. The C++ port landed in 99c0694e ("add cpp", 2026-08-30),
// whose content was src/petals.json and src/mobs.json plus the drop table in
// src/mob_drops.ts. 21c634bb moved that table verbatim into src/mob_drops.json
// a few hours later (all 103 rows identical), so the baseline is:
//
//   git show 99c0694e:src/petals.json    > base/petals.json
//   git show 99c0694e:src/mobs.json      > base/mobs.json
//   git show 21c634bb:src/mob_drops.json > base/mob_drops.json
//   petal_balance --snapshot base/petals.json base/mobs.json base/mob_drops.json \
//                 --out cpp/tools/petal_balance_baseline.json
//
// The snapshot keeps only what the model below reads, so the tool needs no
// git history to run. Re-snapshot only if the model starts reading a new field.
//
// THE MODEL. Two numbers per petal, computed the same way for both versions:
//
//   availability -- copies earned per point of mob health chewed through:
//       sum over every mob row that drops it of
//           probability * mean quantity * ladder(minMobRarity) / mob health
//       where ladder() is dropLadderChance(tier) / dropLadderChance(common): a
//       row only uncommon-and-up mobs roll is half as reachable, and so on.
//       The row's own `rarity` is not a discount: it is the TIER the copy
//       comes at, which is more power, not fewer copies.
//
//   power -- what one loadout slot of it is worth, per reload cycle:
//       max(count,1) * max(projectile.count,1)
//         * (damage + bodyDamage + elementalDamage + poison * poisonDuration
//            + health + burstHeal + burstShield + passiveHeal + killHeal)
//         / (cooldown seconds + 1)
//       The +1 s is the time a petal spends out before it breaks; without it a
//       1 ms cooldown would read as a thousand times anything else.
//
// Power is linear in every one of those magnitudes, so scaling them all by m
// scales power by m exactly: m is what the tool solves for.
//
// THE EXCHANGE RATE between copies and power is the game's own: the oracle
// turns kOracleCraftCost[common] = 7 copies into one at the next tier, worth
// petalStatScale = 3x. So power ~ availability^-e, e = ln 3 / ln 7 ~ 0.565.
// (Across the baseline's own petals drop rate and power are uncorrelated,
// r ~ -0.07, so the rate cannot be fitted from it; each petal is instead
// anchored to its OWN baseline point.)
//
//   default       target = P_base * (A_base / A_now)^e;  m = target / P_now
//                 -- a petal's power per unit of rarity goes back to what it
//                 was in the baseline, undoing stat drift and drop drift alike.
//   --drops-only  m = (A_base / A_now)^e -- keep today's stats, only move them
//                 along with the drop-rate change since the baseline.
//   --include-new petals with no baseline drop go on the baseline's median
//                 line: ln P = median(ln P_base + e ln A_base) - e ln A_now.
//
// m is then raised to --strength and clamped to [1/max-change, max-change].
// Petals that drop nothing now, or have nothing to scale (pure utility), are
// listed and left alone.
//
// Usage:
//   petal_balance [--data <dir with petals.json, mobs.json, mob_drops.json>]
//                 [--baseline <snapshot.json>] [--elasticity 0.565]
//                 [--max-change 2] [--strength 1] [--drops-only]
//                 [--include-new] [--threshold 0.02] [--csv] [--write]
//   petal_balance --snapshot <petals.json> <mobs.json> <mob_drops.json> --out <file>
//
// Without --write nothing is changed. With it, petals.json is patched in place:
// only the number literals of the scaled fields move, every other byte of the
// file (key order, artwork, indentation) is left as it was. An edit there
// changes the content hash -- rebuild and ship client and server together.
// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "shared/core/json.h"
#include "shared/game/rarity.h"

using namespace flix;

namespace {

#ifndef FLIX_SOURCE_DIR
#define FLIX_SOURCE_DIR "data"
#endif
#ifndef FLIX_BASELINE_FILE
#define FLIX_BASELINE_FILE "petal_balance_baseline.json"
#endif

/// The magnitudes the tool scales, in the order a report lists them. Each is
/// one term of power() below; anything else -- durations, ranges, counts,
/// speeds, fractions like lifesteal -- is behaviour and is never touched.
const char* const kScaledFields[] = {
    "damage",    "bodyDamage",  "elementalDamage", "poison",   "health",
    "burstHeal", "burstShield", "passiveHeal",     "killHeal",
};

/// What the model reads off one petal entry.
struct PetalModel {
    std::map<std::string, double> magnitude; ///< kScaledFields present as numbers
    double count = 1;
    double projectileCount = 1;
    double cooldownMillis = 2500;
    double poisonDurationMillis = 0;
};

// Get the number.
// Time O(1), space O(1).
double num(const Json& j, double fallback = 0) {
    return j.isNumber() ? j.asDouble() : fallback;
}

// Get the model.
// Time O(log fields + bytes * log strings), space O(bytes).
PetalModel modelOf(const Json& petal) {
    PetalModel m;
    for (const char* field : kScaledFields) {
        if (petal[field].isNumber()) m.magnitude[field] = petal[field].asDouble();
    }
    m.count = num(petal["count"], 1);
    m.projectileCount = petal["projectile"].isObject() ? num(petal["projectile"]["count"], 1) : 1;
    m.cooldownMillis = num(petal["cooldown"], 2500);
    m.poisonDurationMillis = num(petal["poisonDuration"], 0);
    return m;
}

// Serialize the model as JSON.
// Time O(bytes * log strings + log fields), space O(bytes).
Json modelToJson(const PetalModel& m) {
    Json out = Json::object();
    for (const char* field : kScaledFields) {
        auto it = m.magnitude.find(field);
        if (it != m.magnitude.end()) out[field] = it->second;
    }
    out["count"] = m.count;
    out["projectileCount"] = m.projectileCount;
    out["cooldown"] = m.cooldownMillis;
    out["poisonDuration"] = m.poisonDurationMillis;
    return out;
}

// Read the model from JSON.
// Time O(log fields + bytes * log strings), space O(bytes).
PetalModel modelFromJson(const Json& j) {
    PetalModel m;
    for (const char* field : kScaledFields) {
        if (j[field].isNumber()) m.magnitude[field] = j[field].asDouble();
    }
    m.count = num(j["count"], 1);
    m.projectileCount = num(j["projectileCount"], 1);
    m.cooldownMillis = num(j["cooldown"], 2500);
    m.poisonDurationMillis = num(j["poisonDuration"], 0);
    return m;
}

// Get the magnitude.
// Time O(bytes * log strings), space O(1).
double magnitude(const PetalModel& m, const char* field) {
    auto it = m.magnitude.find(field);
    return it == m.magnitude.end() ? 0.0 : std::max(0.0, it->second);
}

// Get the power.
// Time O(bytes * log strings), space O(1).
double power(const PetalModel& m) {
    const double perPetal = magnitude(m, "damage") + magnitude(m, "bodyDamage") +
                            magnitude(m, "elementalDamage") +
                            magnitude(m, "poison") * m.poisonDurationMillis + magnitude(m, "health") +
                            magnitude(m, "burstHeal") + magnitude(m, "burstShield") +
                            magnitude(m, "passiveHeal") + magnitude(m, "killHeal");
    const double copies = std::max(1.0, m.count) * std::max(1.0, m.projectileCount);
    return copies * perPetal / (m.cooldownMillis / 1000.0 + 1.0);
}

/// A row reachable only on mobs of `tier` and up is as much rarer as the drop
/// ladder says that tier is.
/// Get the mob tier reach.
/// Time O(bytes), space O(1).
double mobTierReach(const std::string& minMobRarity) {
    Rarity tier = Rarity::Common;
    if (minMobRarity.empty() || !tryParseRarity(minMobRarity, tier)) return 1.0;
    return dropLadderChance(tier) / dropLadderChance(Rarity::Common);
}

/// The drop rows and mob health the availability is computed from, reduced to
/// what it reads. `drops` is the shape of mob_drops.json restricted to petals.
struct DropModel {
    std::map<std::string, double> mobHealth;
    Json drops = Json::object();
};

// Get the drop model.
// Time O(n^3), space O(bytes + nodes).
DropModel dropModelOf(const Json& mobs, const Json& mobDrops) {
    DropModel d;
    for (const std::string& mob : mobDrops.keys()) {
        if (mobs[mob]["health"].isNumber()) d.mobHealth[mob] = mobs[mob]["health"].asDouble();
        Json rows = Json::array();
        for (const Json& row : mobDrops[mob]["drops"].items()) {
            if (row["type"].asString() != "petal") continue;
            Json kept = Json::object();
            kept["itemType"] = row["itemType"].asString();
            kept["probability"] = num(row["probability"]);
            kept["minQuantity"] = num(row["minQuantity"], 1);
            kept["maxQuantity"] = num(row["maxQuantity"], 1);
            if (row["minMobRarity"].isString()) kept["minMobRarity"] = row["minMobRarity"].asString();
            rows.push(kept);
        }
        d.drops[mob] = rows;
    }
    return d;
}

// Get the availability.
// Time O(n^3 + T), space O(bytes) (including mobTierReach()).
std::map<std::string, double> availability(const DropModel& d, const char* which,
                                           std::vector<std::string>& warnings) {
    std::map<std::string, double> out;
    for (const std::string& mob : d.drops.keys()) {
        auto health = d.mobHealth.find(mob);
        if (health == d.mobHealth.end() || health->second <= 0) {
            warnings.push_back(std::string(which) + ": mob '" + mob +
                               "' has drops but no positive health (a stub?); its rows are skipped");
            continue;
        }
        for (const Json& row : d.drops[mob].items()) {
            const double quantity = (num(row["minQuantity"], 1) + num(row["maxQuantity"], 1)) / 2.0;
            out[row["itemType"].asString()] += num(row["probability"]) * quantity *
                                               mobTierReach(row["minMobRarity"].asString()) /
                                               health->second;
        }
    }
    return out;
}

// Read the JSON.
// Time O(bytes * log fields), space O(bytes + depth).
bool readJson(const std::string& path, Json& out) {
    std::string error;
    if (!Json::parseFile(path, out, error)) {
        std::fprintf(stderr, "petal_balance: %s: %s\n", path.c_str(), error.c_str());
        return false;
    }
    return true;
}

// Get the snapshot.
// Time O(n log n + T), space O(S).
int snapshot(const std::string& petalsPath, const std::string& mobsPath, const std::string& dropsPath,
             const std::string& outPath) {
    Json petals, mobs, drops;
    if (!readJson(petalsPath, petals) || !readJson(mobsPath, mobs) || !readJson(dropsPath, drops)) {
        return 1;
    }
    const DropModel d = dropModelOf(mobs, drops);
    Json out = Json::object();
    out["source"] = "petals.json and mobs.json at 99c0694e (the first C++ version), "
                    "mob_drops.json at 21c634bb (its src/mob_drops.ts table, extracted "
                    "verbatim). Written by petal_balance --snapshot.";
    Json petalModels = Json::object();
    for (const std::string& id : petals.keys())
        petalModels[id] = modelToJson(modelOf(petals[id]));
    out["petals"] = petalModels;
    Json health = Json::object();
    for (const auto& [mob, h] : d.mobHealth)
        health[mob] = h;
    out["mobHealth"] = health;
    out["drops"] = d.drops;
    if (!out.writeFile(outPath, 2)) {
        std::fprintf(stderr, "petal_balance: could not write %s\n", outPath.c_str());
        return 1;
    }
    std::printf("wrote %s: %zu petals, %zu drop tables\n", outPath.c_str(), petals.size(),
                d.drops.size());
    return 0;
}

// --- in-place patching -----------------------------------------------------
//
// The number literals of petals.json, located by (petal id, field) for the
// fields directly inside each petal's object. A hand-rolled scan rather than a
// parse-and-dump, so the rewrite moves those literals and nothing else.

struct Span {
    std::size_t begin = 0, end = 0;
};

class LiteralScanner {
  public:
    // Initialize the literal scanner.
    // Time O(1), space O(1).
    explicit LiteralScanner(const std::string& text) : s_(text) {}

    /// Fills `out[id][field]` for every numeric member at depth 2.
    /// Scan the literal scanner.
    /// Time O(T), space O(S) (including skipWs()).
    bool scan(std::map<std::string, std::map<std::string, Span>>& out) {
        out_ = &out;
        skipWs();
        if (!value(0, "")) return false;
        skipWs();
        return i_ == s_.size();
    }

  private:
    const std::string& s_;
    std::size_t i_ = 0;
    std::map<std::string, std::map<std::string, Span>>* out_ = nullptr;
    std::string petal_;

    // Skip the WebSocket.
    // Time O(iterations + bytes), space O(1).
    void skipWs() {
        while (i_ < s_.size() && std::strchr(" \t\r\n", s_[i_]) != nullptr)
            ++i_;
    }
    // Check for a string value.
    // Time O(iterations + bytes), space O(bytes).
    bool string(std::string* text) {
        if (i_ >= s_.size() || s_[i_] != '"') return false;
        const std::size_t start = ++i_;
        while (i_ < s_.size() && s_[i_] != '"')
            i_ += s_[i_] == '\\' ? 2 : 1;
        if (i_ >= s_.size()) return false;
        if (text) *text = s_.substr(start, i_ - start);
        ++i_;
        return true;
    }
    // Read the stored value.
    // Time O(n^2 + T), space O(bytes + depth + S).
    bool value(int depth, const std::string& key) {
        skipWs();
        if (i_ >= s_.size()) return false;
        const char c = s_[i_];
        if (c == '{' || c == '[') {
            const bool object = c == '{';
            ++i_;
            skipWs();
            if (i_ < s_.size() && s_[i_] == (object ? '}' : ']')) return ++i_, true;
            while (true) {
                std::string member;
                if (object) {
                    skipWs();
                    if (!string(&member)) return false;
                    skipWs();
                    if (i_ >= s_.size() || s_[i_++] != ':') return false;
                    if (depth == 0) petal_ = member;
                }
                if (!value(depth + 1, object ? member : std::string())) return false;
                skipWs();
                if (i_ < s_.size() && s_[i_] == ',') {
                    ++i_;
                    continue;
                }
                if (i_ < s_.size() && s_[i_] == (object ? '}' : ']')) return ++i_, true;
                return false;
            }
        }
        if (c == '"') return string(nullptr);
        const std::size_t start = i_;
        while (i_ < s_.size() && std::strchr(",}] \t\r\n", s_[i_]) == nullptr)
            ++i_;
        if (i_ == start) return false;
        if (depth == 2 && (c == '-' || (c >= '0' && c <= '9'))) {
            (*out_)[petal_][key] = Span{start, i_};
        }
        return true;
    }
};

/// The new literal for `original` scaled by `factor`: an integer stays an
/// integer (and a positive one stays at least 1), anything else keeps four
/// significant figures.
/// Get the scaled literal.
/// Time O(bytes), space O(bytes).
std::string scaledLiteral(const std::string& original, double factor) {
    const double value = std::strtod(original.c_str(), nullptr) * factor;
    char buffer[64];
    if (original.find_first_of(".eE") == std::string::npos) {
        double rounded = std::round(value);
        if (value > 0 && rounded < 1) rounded = 1;
        std::snprintf(buffer, sizeof buffer, "%.0f", rounded);
    } else {
        std::snprintf(buffer, sizeof buffer, "%.4g", value);
        if (std::strpbrk(buffer, ".eE") == nullptr) std::strcat(buffer, ".0");
    }
    return buffer;
}

// --- the balance -----------------------------------------------------------

struct Options {
    std::string dataDir = FLIX_SOURCE_DIR;
    std::string baselinePath = FLIX_BASELINE_FILE;
    double elasticity = std::log(petalStatScale(Rarity::Uncommon)) /
                        std::log(static_cast<double>(oracleCraftCost(Rarity::Common)));
    double maxChange = 2.0;
    double strength = 1.0;
    double threshold = 0.02;
    bool dropsOnly = false;
    bool includeNew = false;
    bool csv = false;
    bool write = false;
};

struct Row {
    std::string id;
    double baseAvail = 0, nowAvail = 0;
    double basePower = 0, nowPower = 0;
    double target = 0;
    double multiplier = 1; ///< after strength and clamp
    std::string status;    ///< empty when it is rebalanced
    bool clamped = false;
    /// The literals as written: the baseline's, today's petals.json's, and what
    /// --write puts there ("-" for a field the petal does not have). Taken
    /// from the same edits --write applies, so the report is exactly the file.
    std::string baseHp = "-", baseDamage = "-";
    std::string nowHp = "-", nowDamage = "-";
    std::string newHp = "-", newDamage = "-";
    std::string otherChanges; ///< "poison 0.0125->0.015, ..." for the rest
};

/// A baseline figure, printed the way a person would have authored it.
/// Get the figure.
/// Time O(bytes), space O(bytes).
std::string figure(const Json& value) {
    if (!value.isNumber()) return "-";
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.10g", value.asDouble());
    return buffer;
}

// Get the median.
// Time O(items log items), space O(log items).
double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const std::size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

// Print command-line help.
// Time O(1), space O(1).
int usage() {
    std::fprintf(stderr, "usage: petal_balance [--data DIR] [--baseline FILE] [--elasticity E]\n"
                         "                     [--max-change X] [--strength S] [--threshold T]\n"
                         "                     [--drops-only] [--include-new] [--csv] [--write]\n"
                         "       petal_balance --snapshot PETALS MOBS MOB_DROPS --out FILE\n");
    return 2;
}

// Get the balance.
// Time O(n^2 log n + T), space O(n + S) (amortized).
int balance(const Options& opt) {
    Json baseline, petals, mobs, drops;
    const std::string petalsPath = opt.dataDir + "/petals.json";
    if (!readJson(opt.baselinePath, baseline) || !readJson(petalsPath, petals) ||
        !readJson(opt.dataDir + "/mobs.json", mobs) ||
        !readJson(opt.dataDir + "/mob_drops.json", drops)) {
        return 1;
    }

    std::string text;
    {
        std::ifstream in(petalsPath, std::ios::binary);
        std::stringstream buffer;
        buffer << in.rdbuf();
        text = buffer.str();
    }
    std::map<std::string, std::map<std::string, Span>> literals;
    if (!LiteralScanner(text).scan(literals)) {
        std::fprintf(stderr, "petal_balance: could not scan %s\n", petalsPath.c_str());
        return 1;
    }
    // Look up the literal.
    // Callback time O(bytes * log strings), space O(1).
    auto literalOf = [&](const std::string& id, const char* field) -> const Span* {
        auto petal = literals.find(id);
        if (petal == literals.end()) return nullptr;
        auto lit = petal->second.find(field);
        return lit == petal->second.end() ? nullptr : &lit->second;
    };
    // Format the span text.
    // Callback time O(bytes), space O(bytes).
    auto spanText = [&](const Span& span) { return text.substr(span.begin, span.end - span.begin); };

    std::vector<std::string> warnings;
    DropModel baseDrops;
    for (const std::string& mob : baseline["mobHealth"].keys()) {
        baseDrops.mobHealth[mob] = num(baseline["mobHealth"][mob]);
    }
    baseDrops.drops = baseline["drops"];
    const auto baseAvail = availability(baseDrops, "baseline", warnings);
    const auto nowAvail = availability(dropModelOf(mobs, drops), "current", warnings);

    // The baseline's line, for --include-new: ln P + e ln A, per anchored petal.
    std::vector<double> intercepts;
    for (const auto& [id, a] : baseAvail) {
        if (!baseline["petals"][id].isObject() || a <= 0) continue;
        const double p = power(modelFromJson(baseline["petals"][id]));
        if (p > 0) intercepts.push_back(std::log(p) + opt.elasticity * std::log(a));
    }
    const double lineIntercept = median(intercepts);

    std::vector<Row> rows;
    for (const std::string& id : petals.keys()) {
        Row r;
        r.id = id;
        const PetalModel now = modelOf(petals[id]);
        r.nowPower = power(now);
        if (auto it = nowAvail.find(id); it != nowAvail.end()) r.nowAvail = it->second;
        const bool anchored =
            baseAvail.count(id) && baseAvail.at(id) > 0 && baseline["petals"][id].isObject();
        if (anchored) {
            r.baseAvail = baseAvail.at(id);
            r.basePower = power(modelFromJson(baseline["petals"][id]));
        }

        if (petals[id]["isAdminPetal"].asBool()) {
            r.status = "admin petal";
            rows.push_back(r);
            continue;
        }
        if (r.nowAvail <= 0) {
            r.status = "drops from no mob";
            rows.push_back(r);
            continue;
        }
        if (r.nowPower <= 0) {
            r.status = "nothing to scale";
            rows.push_back(r);
            continue;
        }

        double raw;
        if (anchored && opt.dropsOnly) {
            raw = std::pow(r.baseAvail / r.nowAvail, opt.elasticity);
            r.target = r.nowPower * raw;
        } else if (anchored && r.basePower > 0) {
            r.target = r.basePower * std::pow(r.baseAvail / r.nowAvail, opt.elasticity);
            raw = r.target / r.nowPower;
        } else if (anchored) {
            r.status = "no scalable stats in baseline";
            rows.push_back(r);
            continue;
        } else if (opt.includeNew) {
            r.target = std::exp(lineIntercept - opt.elasticity * std::log(r.nowAvail));
            raw = r.target / r.nowPower;
        } else {
            r.status = "new since baseline (--include-new)";
            rows.push_back(r);
            continue;
        }
        double m = std::pow(raw, opt.strength);
        const double clamped = std::clamp(m, 1.0 / opt.maxChange, opt.maxChange);
        r.clamped = clamped != m;
        r.multiplier = clamped;
        if (std::fabs(std::log(r.multiplier)) < std::log1p(opt.threshold))
            r.status = "within threshold";
        rows.push_back(r);
    }

    std::vector<std::pair<Span, std::string>> edits;
    for (Row& r : rows) {
        const Json& base = baseline["petals"][r.id];
        r.baseHp = figure(base["health"]);
        r.baseDamage = figure(base["damage"]);
        for (const char* field : kScaledFields) {
            const Span* lit = literalOf(r.id, field);
            if (!lit) continue;
            const std::string original = spanText(*lit);
            std::string updated = original;
            if (r.status.empty() && std::strtod(original.c_str(), nullptr) > 0) {
                updated = scaledLiteral(original, r.multiplier);
                if (updated != original) edits.push_back({*lit, updated});
            }
            if (std::strcmp(field, "health") == 0) {
                r.nowHp = original, r.newHp = updated;
            } else if (std::strcmp(field, "damage") == 0) {
                r.nowDamage = original, r.newDamage = updated;
            } else if (updated != original) {
                if (!r.otherChanges.empty()) r.otherChanges += ", ";
                r.otherChanges += std::string(field) + " " + original + "->" + updated;
            }
        }
        // health: null is an unbreakable petal, not a missing figure.
        if (petals[r.id].contains("health") && petals[r.id]["health"].isNull())
            r.nowHp = r.newHp = "none";
    }

    // Compare rows by status and multiplier.
    // Callback time O(1), space O(1).
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if (a.status.empty() != b.status.empty()) return a.status.empty();
        return std::fabs(std::log(a.multiplier)) > std::fabs(std::log(b.multiplier));
    });

    for (const std::string& w : warnings)
        std::fprintf(stderr, "warning: %s\n", w.c_str());
    if (opt.csv) {
        std::printf("petal,base_hp,now_hp,new_hp,base_damage,now_damage,new_damage,base_avail,"
                    "now_avail,base_power,now_power,target_power,multiplier,clamped,other_changes,"
                    "status\n");
        for (const Row& r : rows) {
            std::printf("%s,%s,%s,%s,%s,%s,%s,%.6g,%.6g,%.6g,%.6g,%.6g,%.4f,%d,\"%s\",%s\n",
                        r.id.c_str(), r.baseHp.c_str(), r.nowHp.c_str(), r.newHp.c_str(),
                        r.baseDamage.c_str(), r.nowDamage.c_str(), r.newDamage.c_str(), r.baseAvail,
                        r.nowAvail, r.basePower, r.nowPower, r.target, r.multiplier, r.clamped ? 1 : 0,
                        r.otherChanges.c_str(), r.status.c_str());
        }
    } else {
        std::printf("petal_balance: elasticity %.3f, max change x%.2f, strength %.2f, mode %s%s\n",
                    opt.elasticity, opt.maxChange, opt.strength,
                    opt.dropsOnly ? "drops-only" : "anchor-to-baseline",
                    opt.includeNew ? " + new petals on the baseline line" : "");
        std::printf("HP and damage are exact figures: the baseline's (99c0694e), today's, and what "
                    "--write writes.\n");
        std::printf("%-20s %8s %8s %8s   %8s %8s %8s  %8s %8s  %s\n", "petal", "HP base", "HP now",
                    "HP new", "DMG base", "DMG now", "DMG new", "drops x", "mult", "note");
        for (const Row& r : rows) {
            char ratio[16] = "-";
            if (r.baseAvail > 0 && r.nowAvail > 0)
                std::snprintf(ratio, sizeof ratio, "%.3g", r.nowAvail / r.baseAvail);
            std::string note = r.status;
            if (r.clamped) note = "clamped";
            if (!r.otherChanges.empty()) note += (note.empty() ? "" : "; ") + r.otherChanges;
            std::printf("%-20s %8s %8s %8s   %8s %8s %8s  %8s %7.3fx  %s\n", r.id.c_str(),
                        r.baseHp.c_str(), r.nowHp.c_str(), r.newHp.c_str(), r.baseDamage.c_str(),
                        r.nowDamage.c_str(), r.newDamage.c_str(), ratio, r.multiplier, note.c_str());
        }
    }

    if (!opt.write) {
        int changes = 0;
        for (const Row& r : rows)
            changes += r.status.empty();
        std::fprintf(stderr, "%d petals would change; pass --write to apply to %s\n", changes,
                     petalsPath.c_str());
        return 0;
    }

    std::sort(edits.begin(), edits.end(),
              // Compare edits by key.
              // Callback time O(1), space O(1).
              [](const auto& a, const auto& b) { return a.first.begin > b.first.begin; });
    for (const auto& [span, literal] : edits)
        text.replace(span.begin, span.end - span.begin, literal);

    Json check;
    std::string error;
    if (!Json::parse(text, check, error)) {
        std::fprintf(stderr, "petal_balance: the patched file does not parse (%s); nothing written\n",
                     error.c_str());
        return 1;
    }
    std::ofstream out(petalsPath, std::ios::binary | std::ios::trunc);
    out << text;
    if (!out) {
        std::fprintf(stderr, "petal_balance: could not write %s\n", petalsPath.c_str());
        return 1;
    }
    std::fprintf(stderr, "wrote %zu literals to %s -- rebuild and ship client and server together\n",
                 edits.size(), petalsPath.c_str());
    return 0;
}

} // namespace

// Run the petal balance tool.
// Time O(arguments * bytes + T), space O(bytes + arguments + S) (amortized).
int main(int argc, char** argv) {
    Options opt;
    std::vector<std::string> snapshotFiles;
    std::string snapshotOut;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        // Read the next value.
        // Callback time O(bytes), space O(1).
        auto next = [&](const char* what) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "petal_balance: %s needs a value\n", what);
                std::exit(usage());
            }
            return argv[++i];
        };
        // Get the positive.
        // Callback time O(bytes), space O(1).
        auto positive = [&](const char* what) {
            const double v = std::atof(next(what));
            if (!(v > 0)) {
                std::fprintf(stderr, "petal_balance: %s must be positive\n", what);
                std::exit(usage());
            }
            return v;
        };
        if (arg == "--data")
            opt.dataDir = next("--data");
        else if (arg == "--baseline")
            opt.baselinePath = next("--baseline");
        else if (arg == "--elasticity")
            opt.elasticity = positive("--elasticity");
        else if (arg == "--max-change")
            opt.maxChange = std::max(1.0, positive("--max-change"));
        else if (arg == "--strength")
            opt.strength = positive("--strength");
        else if (arg == "--threshold")
            opt.threshold = std::atof(next("--threshold"));
        else if (arg == "--drops-only")
            opt.dropsOnly = true;
        else if (arg == "--include-new")
            opt.includeNew = true;
        else if (arg == "--csv")
            opt.csv = true;
        else if (arg == "--write")
            opt.write = true;
        else if (arg == "--snapshot") {
            for (int k = 0; k < 3; ++k)
                snapshotFiles.push_back(next("--snapshot"));
        } else if (arg == "--out")
            snapshotOut = next("--out");
        else
            return usage();
    }
    if (!snapshotFiles.empty()) {
        if (snapshotOut.empty()) return usage();
        return snapshot(snapshotFiles[0], snapshotFiles[1], snapshotFiles[2], snapshotOut);
    }
    return balance(opt);
}
