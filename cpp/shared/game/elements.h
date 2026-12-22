#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace flix {

// Also carried by numbered damage events. Keep existing values stable.
enum class ElementalDamage : std::uint8_t {
    None,
    Pyro,
    Hydro,
    Cryo,
    Toxo,
    Electro,
    Glitch,
    Vaporize,
    Freeze,
    Melt,
    Conduct,
    Charged,
    Superconduct,
    Supercharged,
    RapidVaporization,
    DeepFreeze,
    Burning,
    ExtremeCold,
    Venom,
    Overload,
    Count
};

struct ElementalLabel {
    std::string_view name;
    std::uint32_t color;
};

inline constexpr std::array<ElementalLabel, static_cast<int>(ElementalDamage::Count)> kElementalLabels{{
    {"", 0xFFFFFFu},
    {"Pyro", 0xFF8A20u},
    {"Hydro", 0x5099FFu},
    {"Cryo", 0xA8EDFFu},
    {"Toxo", 0xC4E550u},
    {"Electro", 0xBD88FFu},
    {"Crypto", 0x35F1B9u},
    {"Vaporize", 0xFFA467u},
    {"Freeze", 0xB0EFFFu},
    {"Melt", 0xFFC07Cu},
    {"Conduct", 0xBFC1FFu},
    {"Charged", 0x80EBCDu},
    {"Superconduct", 0xD9B1FFu},
    {"Supercharged", 0x8AFFF1u},
    {"Rapid Vaporization", 0xFFD28Au},
    {"Deep Freeze", 0xCDF8FFu},
    {"Burning", 0xFF764Fu},
    {"Extreme Cold", 0xA8DBFFu},
    {"Venom", 0xDC94ECu},
    {"Overload", 0xFFD263u},
}};

// Format the elemental label.
// Time O(1), space O(1).
inline constexpr const ElementalLabel& elementalLabel(ElementalDamage kind) {
    return kElementalLabels[static_cast<int>(kind)];
}

// Check the bypasses elemental armor.
// Time O(1), space O(1).
inline constexpr bool bypassesElementalArmor(ElementalDamage element) {
    return element == ElementalDamage::Pyro || element == ElementalDamage::Hydro ||
           element == ElementalDamage::Electro || element == ElementalDamage::Toxo ||
           element == ElementalDamage::Overload;
}

// Calculate the elemental petal scale.
// Time O(1), space O(1).
inline constexpr double elementalPetalScale(bool usesMana) {
    return usesMana ? 1.25 : 0.85;
}

inline constexpr double kElementalDamageReduction = 2.0 / 3.0;

struct ElementalHit {
    ElementalDamage damage = ElementalDamage::None;
    double scale = 1.0;

    // Look up the entry for the poison.
    // Time O(1), space O(1).
    constexpr ElementalHit forPoison() const {
        // Toxo poison gets the balance adjustment, but skips the direct-hit mana scale.
        return damage == ElementalDamage::Toxo ? ElementalHit{damage, kElementalDamageReduction}
                                               : *this;
    }
};

} // namespace flix
