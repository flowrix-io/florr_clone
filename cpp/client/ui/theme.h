#pragma once
// The game's visual language, in one place.
//
// The look is flat and high-contrast: saturated fills, thick dark outlines,
// generous corner radii, and text that is always stroked before it is filled
// so it stays readable over any background. Every panel and widget derives
// from these values rather than picking its own, which is what makes a screen
// assembled from separate pieces read as one design.

#include <cstdint>

namespace flix::ui {

// --- palette ----------------------------------------------------------------

inline constexpr std::uint32_t kInk = 0x000000u;    ///< every outline
inline constexpr std::uint32_t kPaper = 0xFFFFFFu;  ///< text and highlights
inline constexpr std::uint32_t kPanel = 0x599FDCu;  ///< inventory-blue panel body
inline constexpr std::uint32_t kAccent = 0x1DD129u; ///< Ready / primary action
/// Every continue-style button that is not the death screen's Continue (which
/// stays kAccent): gardn's blue button fill (Ui/TitleScreen/MainScreen.cc
/// 0xff5a9fdb).
inline constexpr std::uint32_t kContinue = 0x5A9FDBu;
inline constexpr std::uint32_t kDanger = 0xFF4444u;
inline constexpr std::uint32_t kWarning = 0xFFE65Du;
/// Every green bar in the game is this one green -- the HUD's track, a
/// squadmate's, a mob's plate and the boss bar. rysteria_gardn's health bar
/// green is the same 0xff75dd34. Florr's own bar fill, read out
/// of its native client (~/florr_images/client): the one bar painter
/// (0x10078cb60, three callers) strokes the fill in a lerp whose t=0 end is
/// 117/221/52 -- bytes in __const at 0x100a94e64 and 0x100a93360. It is NOT
/// the tooltip's "Colors/health" (kStatHealth): florr keeps the two apart.
inline constexpr std::uint32_t kHealth = 0x75DD34u;
/// Decoded from the reference, not guessed: its HUD is one flattened layer
/// over the world at kHudLayerAlpha, so a screenshot reads
/// `alpha*colour + (1-alpha)*ground` and the ground cancels out of two samples
/// over different floors.
inline constexpr std::uint32_t kHealthBack = 0x000000u;
/// The red trail of health just lost in every health bar: rysteria_gardn's
/// render_health (Client/Render/RenderHealth.cc) -- see ui::healthBar.
inline constexpr std::uint32_t kHealthLag = 0xED2F31u;
inline constexpr std::uint32_t kXpBar = 0xECF857u;
/// The mana bar, in the cyan petals.json paints every magic petal: the
/// resource and the petals that feed it have to read as one thing.
inline constexpr std::uint32_t kMana = 0x42E3F5u;
/// The boss bar's track is the one dark plate that is NOT ink: a charcoal
/// pill, which the same decode puts at 28 on all three channels.
inline constexpr std::uint32_t kBossTrack = 0x1C1C1Cu;
/// What the whole top-left block and the boss bars are composited at. The
/// reference's HUD is slightly see-through: its plate over a 140 floor reads
/// 19 and over a 185 one reads 25, and the slope between them is this.
inline constexpr double kHudLayerAlpha = 0.865;
/// The in-game furniture that stands on a plate of its own over the world --
/// the minimap's backdrop and the loadout bar -- is this opaque, so the world
/// under the corner and the bottom edge still shows faintly through.
inline constexpr double kOverlayPlateAlpha = 0.9;
/// The green the browser build's auth form is made of (InputLook::Auth).
inline constexpr std::uint32_t kField = 0x18CE18u;
/// Every other text input, in the inventory search's look (ui::inputField): a
/// square frame of kInputFrame around a square band of kInputFill.
inline constexpr std::uint32_t kInputFrame = 0x3A3A3Au;
inline constexpr std::uint32_t kInputFill = 0xEEEEEEu;
inline constexpr std::uint32_t kInputPlaceholder = 0x8A8A8Au;
/// The wash behind selected text in a field, under the field's own ink text.
inline constexpr std::uint32_t kSelection = 0x3D7DD8u;
/// The plate behind selected PAGE text -- a panel's labels, a chat line.
///
/// Opaque and much darker than any panel body, with the glyphs redrawn on top
/// in white. It cannot be a wash: these runs land on eleven different panel
/// colours in turn, and a blue one over the inventory's own blue is invisible
/// at a glance even though it is technically there.
inline constexpr std::uint32_t kSelectionPlate = 0x1E3A63u;

/// What a stat is ABOUT, as the name of a tooltip stat row is coloured:
/// "HP:" in health green, "Damage:" in damage red. Florr's `Colors/<name>`
/// string table, verbatim from its web build (~/florr_images/client.wasm),
/// whose `<Petal|Mob>/Attribute/<stat>` strings also say which stat takes
/// which colour. `generic` names the stats that are about nothing in
/// particular (Evasion, Reload, Spawn Cost). The floating damage numbers are
/// painted in the damage, poison and lightning ones, and in kStatGlitch.
inline constexpr std::uint32_t kStatGeneric = 0xFFE763u;
inline constexpr std::uint32_t kStatHealth = 0x66FF66u;
inline constexpr std::uint32_t kStatDamage = 0xFF6666u;
inline constexpr std::uint32_t kStatArmor = 0x666666u;
inline constexpr std::uint32_t kStatDuration = 0x6666FFu;
inline constexpr std::uint32_t kStatHeal = 0xFF94C9u;
inline constexpr std::uint32_t kStatPoison = 0xCE76DBu;
inline constexpr std::uint32_t kStatLightning = 0x36FFE7u;
inline constexpr std::uint32_t kStatMana = 0x42E3F5u;
inline constexpr std::uint32_t kStatDanger = 0xFF3333u;
inline constexpr std::uint32_t kStatReflection = 0x999999u;
inline constexpr std::uint32_t kStatPsionic = 0xC7A138u;
inline constexpr std::uint32_t kStatUndead = 0x83B05Du;
/// Not one of florr's: a glitch petal's damage number, in those petals' own
/// #00ff00, which is further from health's green than a shade of it would be.
inline constexpr std::uint32_t kStatGlitch = 0x00FF00u;

/// Menus and the title screen sit on this; the world has its own biome ground.
inline constexpr std::uint32_t kBackdrop = 0x00D885u;

// --- metrics ----------------------------------------------------------------

/// Outline width as a fraction of the element it surrounds. A constant ratio
/// rather than constant pixels, so a large panel and a small button read as
/// the same design.
inline constexpr double kOutlineRatio = 0.06;
inline constexpr double kMinOutline = 2.0;
inline constexpr double kMaxOutline = 6.0;

/// Text outline width per pixel of font size: gardn's `TextArgs::stroke_scale`,
/// which every label there is drawn with. A fixed pixel width is heavier than
/// this on anything under 25px and reads as a black blob, not an outline.
inline constexpr double kTextStrokeRatio = 0.12;

inline constexpr double kPanelRadius = 8.0;

// --- type scale -------------------------------------------------------------

inline constexpr double kHeadingSize = 22.0;
inline constexpr double kBodySize = 15.0;
/// The browser build's `drawGardnButton` default. Every button label in the
/// game is this size unless its box is too small to hold it.
inline constexpr double kButtonTextSize = 18.0;

// --- helpers ----------------------------------------------------------------

/// Multiplies a colour's channels, for pressed and disabled states.
///
/// Rounds rather than truncates: the browser build's `darken()` ends in
/// `Math.round`, and truncating instead shifts every derived border one step
/// darker -- enough that a slot's edge and the same slot's edge in a sibling
/// panel no longer match.
/// Adjust the brightness of a color.
/// Time O(1), space O(1).
inline constexpr std::uint32_t shade(std::uint32_t rgb, double factor) {
    // Get the selected channel.
    // Callback time O(1), space O(1).
    const auto channel = [factor](std::uint32_t c) -> std::uint32_t {
        const double v = static_cast<double>(c) * factor + 0.5;
        return static_cast<std::uint32_t>(v < 0 ? 0 : (v > 255.0 ? 255 : v));
    };
    return (channel((rgb >> 16) & 0xFF) << 16) | (channel((rgb >> 8) & 0xFF) << 8) |
           channel(rgb & 0xFF);
}

/// Scales a colour's HSV *value* -- what the browser build's buttons do to
/// derive their hover, press and outline shades.
///
/// Not the same as scaling the channels: past full brightness the value clamps
/// and hue and saturation are kept, so brightening a saturated colour moves it
/// toward its own pure form rather than washing it out toward white.
/// Calculate the HSV scale.
/// Time O(1), space O(1).
inline constexpr std::uint32_t hsvScale(std::uint32_t rgb, double factor) {
    const std::uint32_t r = (rgb >> 16) & 0xFF;
    const std::uint32_t g = (rgb >> 8) & 0xFF;
    const std::uint32_t b = rgb & 0xFF;
    const std::uint32_t peak = r > g ? (r > b ? r : b) : (g > b ? g : b);
    if (peak == 0) return rgb;
    const double value = static_cast<double>(peak) / 255.0;
    const double scaled = value * factor;
    const double clamped = scaled < 0 ? 0 : (scaled > 1 ? 1 : scaled);
    return shade(rgb, clamped / value);
}

// Get the darken.
// Time O(1), space O(1).
inline constexpr std::uint32_t darken(std::uint32_t rgb, double amount = 0.25) {
    return shade(rgb, 1.0 - amount);
}

// Get the lighten.
// Time O(1), space O(1).
inline constexpr std::uint32_t lighten(std::uint32_t rgb, double amount = 0.25) {
    // Get the selected channel.
    // Callback time O(1), space O(1).
    const auto channel = [amount](std::uint32_t c) -> std::uint32_t {
        const double v = c + (255.0 - c) * amount + 0.5;
        return static_cast<std::uint32_t>(v > 255.0 ? 255 : v);
    };
    return (channel((rgb >> 16) & 0xFF) << 16) | (channel((rgb >> 8) & 0xFF) << 8) |
           channel(rgb & 0xFF);
}

/// How much darker a UI border is than the fill it surrounds: gardn's
/// `Ui::Element::Style::stroke_hsv` default (Client/Ui/Element.hh), which every
/// gardn panel, button and slot is stroked with via `Renderer::HSV`.
inline constexpr double kBorderShade = 0.8;

/// The border of a UI element filled `fill` -- EVERY one: panels, buttons,
/// chips, slots, strip icons, windows. Never pick a border by hand; derive it
/// here so every edge in the game is the same step darker than its face.
///
/// gardn's `Renderer::HSV(c, v)` exactly: `MIX(black, c, v)`, each channel
/// scaled and truncated to a byte.
/// Get the border.
/// Time O(1), space O(1).
inline constexpr std::uint32_t borderOf(std::uint32_t fill) {
    // Get the selected channel.
    // Callback time O(1), space O(1).
    const auto channel = [](std::uint32_t c) -> std::uint32_t {
        return static_cast<std::uint32_t>(static_cast<double>(c) * kBorderShade);
    };
    return (channel((fill >> 16) & 0xFF) << 16) | (channel((fill >> 8) & 0xFF) << 8) |
           channel(fill & 0xFF);
}

/// The panel border that goes with kPanel.
inline constexpr std::uint32_t kPanelDark = borderOf(kPanel);

/// Outline width for an element of the given size, kept within sane bounds so
/// a tiny icon is not swallowed by its own border.
/// Find the outline.
/// Time O(1), space O(1).
inline double outlineFor(double size) {
    const double w = size * kOutlineRatio;
    return w < kMinOutline ? kMinOutline : (w > kMaxOutline ? kMaxOutline : w);
}

} // namespace flix::ui
