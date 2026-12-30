#pragma once
// Name styles: how a flower's name is coloured on its plate, unlocked by
// claiming achievements (shared/game/achievements.h). Every achievement pays
// exactly one style, so the table runs parallel to kAchievements -- same
// length, same order, each row naming the achievement it belongs to, and both
// checked at compile time.
//
// What a body wears travels as one byte (PlayerVisuals::nameStyle): 0 for the
// plain white name, i + 1 for kAchievements[i]'s style. The account keeps the
// achievement's ID instead (kNameStyleKey), which survives the table growing.
//
// Harder achievements pay showier styles: Easy a flat colour, Normal two
// colours across the name, Hard a pulse or a coloured rim, Expert a shimmer
// sweeping along it, Insane the rarest effects. Colours follow the
// achievement's theme (a bee is yellow, a queen ant gold on brown) or its
// rarity's tier colour.
//
// Drawn with flat colours only -- one outline for the whole run, then each
// glyph filled in its own colour -- never a canvas gradient or shadow. Animated
// styles step through kNameStyleSteps colours a cycle rather than easing
// continuously, so every coloured glyph repeats often enough for the text
// atlas to bake it (it bakes a run seen twice within 120 frames).

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cmath>
#include <cstdint>

#include "shared/game/achievements.h"

namespace flix {

enum class NameEffect : std::uint8_t {
    Solid,   ///< the whole name in `a`
    Duo,     ///< `a` at the first glyph blending to `b` at the last
    Pulse,   ///< the whole name swinging between `a` and `b`
    Shimmer, ///< `a`, with a band of `b` sweeping along it
    Rainbow, ///< every hue, rolling along the name
};

struct NameStyle {
    /// The kAchievements id whose claim unlocks this style.
    const char* achievement;
    NameEffect effect;
    std::uint32_t a;
    std::uint32_t b = 0xFFFFFFu;
    /// The glyph outline. Black, like every other name, unless the style
    /// says otherwise.
    std::uint32_t rim = 0x000000u;
};

/// One per row of kAchievements, in its order. APPEND ONLY, with the row.
inline constexpr NameStyle kNameStyles[] = {
    // --- First steps (Easy): a flat colour ----------------------------------
    {"first_blood", NameEffect::Solid, 0xFF6B6Bu},
    {"level_10", NameEffect::Solid, 0x8BE36Bu},
    {"ladybug_100", NameEffect::Solid, 0xEB4034u},
    {"bee_100", NameEffect::Solid, 0xFFE763u},
    {"petal_rare", NameEffect::Solid, 0x7A7EFFu},
    {"streak_3", NameEffect::Solid, 0xFFB347u},
    {"dress_up", NameEffect::Solid, 0xFF8AD8u},

    // --- Getting stronger (Normal): two colours across the name -------------
    {"level_30", NameEffect::Duo, 0x8BE36Bu, 0x2FA85Au},
    {"kills_1000", NameEffect::Duo, 0xFF6B6Bu, 0xFFB347u},
    {"kill_legendary", NameEffect::Duo, 0xFF4A4Au, 0xFFD0D0u},
    {"petal_epic", NameEffect::Duo, 0xA24BFFu, 0xFF8AD8u},
    {"species_15", NameEffect::Duo, 0x4FD1C5u, 0x8BE36Bu},
    {"petals_10", NameEffect::Duo, 0xFF8AD8u, 0xFFE763u},
    {"talents_10", NameEffect::Duo, 0x4FA8F0u, 0xB08CFFu},
    {"streak_7", NameEffect::Duo, 0xFFB347u, 0xFF5E5Eu},
    {"trial_1", NameEffect::Duo, 0xD8DEE8u, 0x6A8CFFu},
    {"hornet_250", NameEffect::Duo, 0xFFD34Eu, 0xFF8A1Cu},

    // --- Seasoned (Hard): a pulse, or a coloured rim ------------------------
    {"level_60", NameEffect::Solid, 0xE8FFD8u, 0xFFFFFFu, 0x2FA85Au},
    {"kills_10000", NameEffect::Pulse, 0xFF4D4Du, 0xFFB347u},
    {"kill_mythic", NameEffect::Solid, 0xD8FFFFu, 0xFFFFFFu, 0x1A9AC8u},
    {"petal_legendary", NameEffect::Pulse, 0xDE1F1Fu, 0xFF9A9Au},
    {"queen_ant_50", NameEffect::Solid, 0xFFD700u, 0xFFFFFFu, 0x9A5222u},
    {"species_30", NameEffect::Pulse, 0x3FD0B5u, 0xA8F07Au},
    {"petals_25", NameEffect::Solid, 0xFFE0F6u, 0xFFFFFFu, 0xC042A8u},
    {"stars_1000", NameEffect::Solid, 0xFFF2A0u, 0xFFFFFFu, 0xB08400u},
    {"streak_30", NameEffect::Pulse, 0xFF9A2Eu, 0xFFE763u},
    {"trial_6", NameEffect::Solid, 0xE0E8FFu, 0xFFFFFFu, 0x4A64D8u},
    {"maze_10", NameEffect::Pulse, 0x8A8AFFu, 0x4FD1C5u},

    // --- Veteran (Expert): a shimmer sweeping along the name ----------------
    {"level_100", NameEffect::Shimmer, 0x3FAE5Au, 0xE8FFD0u},
    {"kills_100000", NameEffect::Shimmer, 0xC22424u, 0xFFB0B0u},
    {"kill_ultra", NameEffect::Shimmer, 0xFF2B75u, 0xFFD0E0u},
    {"petal_mythic", NameEffect::Shimmer, 0x1FB8DEu, 0xD8FFFFu},
    {"overmind_25", NameEffect::Shimmer, 0x9A6230u, 0xFFC880u},
    {"stars_25000", NameEffect::Shimmer, 0xFFC400u, 0xFFFFFFu, 0x8A6400u},
    {"trial_12", NameEffect::Shimmer, 0x6A8CFFu, 0xFFFFFFu},
    {"half_done", NameEffect::Shimmer, 0xB8BEC8u, 0xFFFFFFu, 0x50566Au},

    // --- Legend (Insane): the showiest --------------------------------------
    {"kill_super", NameEffect::Shimmer, 0x2BFFA3u, 0xFFFFFFu, 0x10845Au},
    {"petal_super", NameEffect::Pulse, 0x2BFFA3u, 0x7FE8FFu, 0x107A8Au},
    {"kills_1000000", NameEffect::Shimmer, 0xD02020u, 0xFF8080u, 0x480000u},
    {"kill_eternal", NameEffect::Shimmer, 0xEEEEEEu, 0xFFE680u, 0x606060u},
    {"petal_eternal", NameEffect::Pulse, 0xFFFFFFu, 0xB8B8D0u, 0x707088u},
    {"kill_apex", NameEffect::Rainbow, 0xFF00FFu},
    {"completionist", NameEffect::Rainbow, 0xFFD700u, 0xFFFFFFu, 0x8A6400u},

    // --- Secret (Universal) ---------------------------------------------------
    {"apex_500", NameEffect::Shimmer, 0x6A3CFFu, 0xFFFFFFu, 0x1A0A50u},

    // --- Appended, in kAchievements' order --------------------------------------
    {"species_50", NameEffect::Shimmer, 0x1FDBDEu, 0xFFFFFFu, 0x0A4A4Bu},
    {"level_150", NameEffect::Shimmer, 0x5A9A2Eu, 0xE0C080u, 0x2A1A08u},
    {"craft_ultra", NameEffect::Pulse, 0xFF2B75u, 0xFFD0E0u, 0x5A0A28u},
    {"petal_universal", NameEffect::Shimmer, 0x777777u, 0xFFFFFFu, 0x111111u},
    {"apex_hoard", NameEffect::Shimmer, 0xFF00FFu, 0xFFB0FFu, 0x3A003Au},
    {"infinite_10", NameEffect::Solid, 0x76E3B5u},
    {"infinite_100", NameEffect::Duo, 0x76E3B5u, 0x54B8FFu},
    {"infinite_500", NameEffect::Pulse, 0x54B8FFu, 0xC3A0FFu},
    {"infinite_1000", NameEffect::Shimmer, 0x986FFFu, 0xAEFFEAu},
    {"infinite_5000", NameEffect::Rainbow, 0xAEFFEAu, 0xFFFFFFu, 0x352064u},
    {"afk_25", NameEffect::Pulse, 0x8C929Cu, 0xD8DCE2u},
    {"afk_close_call", NameEffect::Duo, 0xFF5E5Eu, 0xFFE763u},
    {"afk_100", NameEffect::Shimmer, 0x6A707Cu, 0xE2E6ECu, 0x1E2128u},
    {"eternal_1000", NameEffect::Pulse, 0xFFFFFFu, 0xFFE27Au, 0x6E5A1Cu},
    {"eternal_2500", NameEffect::Shimmer, 0xFFD24Au, 0xFFFFFFu, 0x4A3A0Au},
    {"og", NameEffect::Solid, 0xD9C38Eu, 0xFFFFFFu, 0x3E3018u},
    {"joined_2026", NameEffect::Duo, 0x7FD4FFu, 0xFFFFFFu, 0x0E3A52u},
    {"unlisted_petal", NameEffect::Shimmer, 0xB07CFFu, 0xFFFFFFu, 0x22104Au},
    {"undropped_petal", NameEffect::Rainbow, 0x161616u, 0xFFFFFFu, 0x000000u},
};

inline constexpr int kNameStyleCount = static_cast<int>(sizeof(kNameStyles) / sizeof(kNameStyles[0]));

namespace name_style_detail {
// Compare the IDs.
// Time O(iterations), space O(1).
constexpr bool sameId(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
// Check the table matches.
// Time O(iterations), space O(1).
constexpr bool tableMatches() {
    for (int i = 0; i < kAchievementCount; ++i) {
        if (!sameId(kNameStyles[i].achievement, kAchievements[i].id)) return false;
    }
    return true;
}
} // namespace name_style_detail

static_assert(kNameStyleCount == kAchievementCount,
              "every achievement pays exactly one name style: add its row to kNameStyles");
static_assert(name_style_detail::tableMatches(),
              "kNameStyles must list the achievements in kAchievements' order");
/// The worn style rides one byte, with 0 for none.
static_assert(kAchievementCount < 255, "the worn name style no longer fits its byte");

/// The record key the worn style is kept under: the id of the achievement
/// that paid it, or absent for the plain name. Unknown to db.cpp, so it rides
/// in PlayerRecord::extra.
inline constexpr const char* kNameStyleKey = "nameStyle";

/// The wire's "no style": the plain white name.
inline constexpr std::uint8_t kNoNameStyle = 0;

/// The style a body's `worn` byte names, or null for the plain name.
/// Get the name style.
/// Time O(1), space O(1).
inline const NameStyle* nameStyleOf(std::uint8_t worn) {
    return worn == kNoNameStyle || worn > kNameStyleCount ? nullptr : &kNameStyles[worn - 1];
}

/// The worn byte for kAchievements[index]'s style.
/// Get the name style byte.
/// Time O(1), space O(1).
inline constexpr std::uint8_t nameStyleByte(int achievementIndex) {
    return achievementIndex < 0 || achievementIndex >= kNameStyleCount
               ? kNoNameStyle
               : static_cast<std::uint8_t>(achievementIndex + 1);
}

// --- colour ------------------------------------------------------------------

/// Seconds an animated style takes to come round, and the colours it steps
/// through on the way (see the header on the atlas).
inline constexpr double kNameStyleCycleSeconds = 1.6;
inline constexpr int kNameStyleSteps = 16;

namespace name_style_detail {
// Get the mix.
// Time O(1), space O(1).
inline std::uint32_t mix(std::uint32_t a, std::uint32_t b, double t) {
    t = t < 0 ? 0 : (t > 1 ? 1 : t);
    // Get the selected channel.
    // Callback time O(1), space O(1).
    const auto channel = [&](int shift) {
        const double x = static_cast<double>((a >> shift) & 0xFFu);
        const double y = static_cast<double>((b >> shift) & 0xFFu);
        return static_cast<std::uint32_t>(std::lround(x + (y - x) * t)) << shift;
    };
    return channel(16) | channel(8) | channel(0);
}
/// A fully saturated, bright hue; `turn` in [0, 1).
/// Get the hue.
/// Time O(1), space O(1).
inline std::uint32_t hue(double turn) {
    const double h = (turn - std::floor(turn)) * 6.0;
    const double x = 1.0 - std::fabs(std::fmod(h, 2.0) - 1.0);
    double r = 0, g = 0, b = 0;
    switch (static_cast<int>(h)) {
        case 0:
            r = 1;
            g = x;
            break;
        case 1:
            r = x;
            g = 1;
            break;
        case 2:
            g = 1;
            b = x;
            break;
        case 3:
            g = x;
            b = 1;
            break;
        case 4:
            r = x;
            b = 1;
            break;
        default:
            r = 1;
            b = x;
            break;
    }
    // Lifted toward white a little, so the darkest hues stay legible on the
    // black outline.
    // Process the next byte.
    // Callback time O(1), space O(1).
    const auto byte = [](double v) {
        return static_cast<std::uint32_t>(std::lround(70.0 + v * 185.0));
    };
    return (byte(r) << 16) | (byte(g) << 8) | byte(b);
}
} // namespace name_style_detail

/// Where an animated style is in its cycle at `timeSeconds`, in [0, 1), held
/// on one of kNameStyleSteps steps.
/// Get the name style phase.
/// Time O(1), space O(1).
inline double nameStylePhase(double timeSeconds) {
    const double cycles = timeSeconds / kNameStyleCycleSeconds;
    const double turn = cycles - std::floor(cycles);
    return std::floor(turn * kNameStyleSteps) / kNameStyleSteps;
}

/// Whether every glyph of a name in `style` is the same colour, so the name
/// can be filled as one run.
/// Check the name style uniform.
/// Time O(1), space O(1).
inline bool nameStyleUniform(const NameStyle& style) {
    return style.effect == NameEffect::Solid || style.effect == NameEffect::Pulse;
}

/// The fill of a glyph `along` the name (0 at its first glyph, 1 at its last)
/// at `timeSeconds`.
/// Get the name style color.
/// Time O(1), space O(1).
inline std::uint32_t nameStyleColor(const NameStyle& style, double along, double timeSeconds) {
    using namespace name_style_detail;
    const double phase = nameStylePhase(timeSeconds);
    switch (style.effect) {
        case NameEffect::Solid:
            return style.a;
        case NameEffect::Duo:
            return mix(style.a, style.b, along);
        case NameEffect::Pulse: {
            // There and back once a cycle.
            const double swing = 0.5 - 0.5 * std::cos(phase * 2.0 * 3.14159265358979323846);
            return mix(style.a, style.b, swing);
        }
        case NameEffect::Shimmer: {
            // A band a third of the name wide, entering from the left and
            // leaving off the right, with a pause between passes while it is
            // out of sight.
            const double centre = phase * 2.0 - 0.5;
            const double distance = std::fabs(along - centre);
            const double band = distance < 0.3 ? 1.0 - distance / 0.3 : 0.0;
            return mix(style.a, style.b, band);
        }
        case NameEffect::Rainbow:
            // The whole wheel spread over the name, turning once a cycle.
            return hue(along * 0.6 - phase);
    }
    return style.a;
}

} // namespace flix
