#pragma once

// Petal elements and the reactions two of them make.
//
// A petal may name an element in petals.json (`"element": "fire"`). A hit from
// it -- its body, its shots, the fields it leaves -- leaves that element on the
// victim as an AURA for a while. A second element landing while an aura is on
// makes a REACTION, which consumes both and then, for kReactionMillis, turns
// every hit of either of its elements into that reaction's damage: scaled by
// it, carrying its rider (a slow, an armour strip, a burn), and reported in its
// colour.
//
//   Pyro  + Hydro    Vaporize           Glitch: Rapid Vaporization
//   Pyro  + Cryo     Lesser Vaporize
//   Hydro + Cryo     Freeze             Glitch: Deep Freeze
//   Cryo  + Electro  Conduct            Glitch: Superconduct
//   Hydro + Electro  Charged            Glitch: Supercharged
//   Pyro  + Pyro     Burning
//   Cryo  + Cryo     Extreme Cold
//   Toxo  + Toxo     Venom
//
// Glitch makes nothing of its own and leaves no aura: a glitch hit on a
// victim with a reaction running upgrades it to its enhanced form, keeping its
// clock. Wind has no reaction at all and is inert.
//
// Everything here is pure: the state lives on Afflictions (components.h) and
// CombatSystem::reactToElement applies the outcome.

#include "shared/core/entity.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace flix {

/// The order is the wire's and the table's below: append only.
enum class Element : std::uint8_t {
    None = 0,
    Fire,       ///< Pyro
    Water,      ///< Hydro
    Ice,        ///< Cryo
    Lightning,  ///< Electro
    Poison,     ///< Toxo
    Glitch,
    Wind,
};
inline constexpr std::size_t kElementCount = 8;

/// The order is the wire's (the low bits of a Damage event's reaction byte):
/// append only, and below kReactionTriggeredBit.
enum class Reaction : std::uint8_t {
    None = 0,
    Vaporize,
    LesserVaporize,
    Freeze,
    Conduct,
    Charged,
    Burning,
    ExtremeCold,
    Venom,
    // What glitch turns the four above them into.
    RapidVaporize,
    DeepFreeze,
    Superconduct,
    Supercharged,
};
inline constexpr std::size_t kReactionCount = 13;

/// Set on a Damage event's reaction byte for the hit that STARTED (or, for a
/// glitch hit, enhanced) the reaction: the client pops the reaction's name.
inline constexpr std::uint8_t kReactionTriggeredBit = 0x80;

/// How long an element stays on a victim after the hit that left it, waiting
/// for a second element to react with.
inline constexpr double kElementAuraMillis = 6000.0;
/// How long a reaction converts its elements' damage once it has triggered.
/// Not refreshed by the hits it converts: it runs out, and the next pair of
/// auras starts the next one.
inline constexpr double kReactionMillis = 5000.0;

/// What one reaction does to the damage it converts.
struct ReactionSpec {
    const char* name = "";
    /// The two elements that make it; equal for the same-element ones.
    Element a = Element::None;
    Element b = Element::None;
    /// Multiplies every hit it converts, the one that triggered it included.
    double damageScale = 1.0;
    /// A converted hit slows the victim to this factor of its speed for this
    /// long: mobs through applySlow, flowers through slowFlower.
    double slowFactor = 1.0;
    double slowMillis = 0.0;
    /// A converted hit strips this share of its own (scaled) damage off the
    /// victim's armour, for kArmorShredMillis. Armour is a mob stat, so
    /// flowers are untouched by it.
    double armorShredShare = 0.0;
    /// A converted hit sets the victim burning: this share of the hit per
    /// second for dotMillis, added to whatever burn is already on it.
    double dotShare = 0.0;
    double dotMillis = 0.0;
    /// What a glitch hit upgrades this reaction to, or None.
    Reaction enhanced = Reaction::None;
    std::uint32_t color = 0xFFFFFFu;
};

/// Indexed by Reaction. Every balance figure for reactions is here.
inline constexpr std::array<ReactionSpec, kReactionCount> kReactions{{
    /* None */ {},
    /* Vaporize */
    {"Vaporize", Element::Fire, Element::Water, 1.5, 1.0, 0.0, 0.0, 0.0, 0.0,
     Reaction::RapidVaporize, 0xFFA040u},
    /* LesserVaporize */
    {"Lesser Vaporize", Element::Fire, Element::Ice, 1.25, 1.0, 0.0, 0.0, 0.0, 0.0,
     Reaction::None, 0xFFC890u},
    /* Freeze */
    {"Freeze", Element::Water, Element::Ice, 1.1, 0.35, 1500.0, 0.0, 0.0, 0.0,
     Reaction::DeepFreeze, 0x9FE8FFu},
    /* Conduct */
    {"Conduct", Element::Ice, Element::Lightning, 1.15, 1.0, 0.0, 0.25, 0.0, 0.0,
     Reaction::Superconduct, 0xB49CFFu},
    /* Charged */
    {"Charged", Element::Water, Element::Lightning, 1.2, 1.0, 0.0, 0.0, 0.25, 2000.0,
     Reaction::Supercharged, 0xC77DFFu},
    /* Burning */
    {"Burning", Element::Fire, Element::Fire, 1.0, 1.0, 0.0, 0.0, 0.3, 3000.0,
     Reaction::None, 0xFF5A1Fu},
    /* ExtremeCold */
    {"Extreme Cold", Element::Ice, Element::Ice, 1.15, 0.6, 1500.0, 0.0, 0.0, 0.0,
     Reaction::None, 0xD8F6FFu},
    /* Venom */
    {"Venom", Element::Poison, Element::Poison, 1.35, 1.0, 0.0, 0.0, 0.0, 0.0,
     Reaction::None, 0x8E3FBFu},
    /* RapidVaporize */
    {"Rapid Vaporization", Element::Fire, Element::Water, 2.0, 1.0, 0.0, 0.0, 0.0, 0.0,
     Reaction::None, 0xFF7A1Au},
    /* DeepFreeze */
    {"Deep Freeze", Element::Water, Element::Ice, 1.25, 0.1, 2000.0, 0.0, 0.0, 0.0,
     Reaction::None, 0x5FC8FFu},
    /* Superconduct */
    {"Superconduct", Element::Ice, Element::Lightning, 1.3, 1.0, 0.0, 0.5, 0.0, 0.0,
     Reaction::None, 0x9A6BFFu},
    /* Supercharged */
    {"Supercharged", Element::Water, Element::Lightning, 1.4, 1.0, 0.0, 0.0, 0.4, 2000.0,
     Reaction::None, 0xE040FFu},
}};

/// The reactions two auras can START, in the order they are tried. The
/// enhanced forms are reached only through glitch.
inline constexpr std::array<Reaction, 8> kBaseReactions{
    Reaction::Vaporize, Reaction::LesserVaporize, Reaction::Freeze, Reaction::Conduct,
    Reaction::Charged,  Reaction::Burning,        Reaction::ExtremeCold, Reaction::Venom,
};

inline constexpr const ReactionSpec& reactionSpec(Reaction reaction) {
    const auto index = static_cast<std::size_t>(reaction);
    return kReactions[index < kReactionCount ? index : 0];
}

/// Whether `element` is one of the two `reaction` is made of, and so has its
/// damage converted while the reaction runs.
inline constexpr bool reactionUses(Reaction reaction, Element element) {
    const ReactionSpec& spec = reactionSpec(reaction);
    return reaction != Reaction::None && (spec.a == element || spec.b == element);
}

/// Whether `element` leaves an aura and takes part in reactions as an
/// ingredient. Glitch only enhances; wind and None do nothing.
inline constexpr bool elementReacts(Element element) {
    return element == Element::Fire || element == Element::Water || element == Element::Ice ||
           element == Element::Lightning || element == Element::Poison;
}

/// The petals.json spelling, and the names the reactions are described in.
/// False for anything else, leaving `out` alone. An empty string is None.
inline bool parseElement(std::string_view text, Element& out) {
    struct Name {
        std::string_view text;
        Element element;
    };
    static constexpr Name kNames[] = {
        {"", Element::None},           {"none", Element::None},
        {"fire", Element::Fire},       {"pyro", Element::Fire},
        {"water", Element::Water},     {"hydro", Element::Water},
        {"ice", Element::Ice},         {"cryo", Element::Ice},
        {"lightning", Element::Lightning}, {"electro", Element::Lightning},
        {"poison", Element::Poison},   {"toxo", Element::Poison},
        {"glitch", Element::Glitch},   {"wind", Element::Wind},
    };
    for (const Name& name : kNames) {
        if (name.text == text) {
            out = name.element;
            return true;
        }
    }
    return false;
}

/// What a player is shown: the reaction names' vocabulary.
inline constexpr const char* elementDisplayName(Element element) {
    switch (element) {
        case Element::Fire: return "Pyro";
        case Element::Water: return "Hydro";
        case Element::Ice: return "Cryo";
        case Element::Lightning: return "Electro";
        case Element::Poison: return "Toxo";
        case Element::Glitch: return "Glitch";
        case Element::Wind: return "Wind";
        case Element::None: break;
    }
    return "";
}

inline constexpr std::uint32_t elementColor(Element element) {
    switch (element) {
        case Element::Fire: return 0xFF7043u;
        case Element::Water: return 0x4FC3F7u;
        case Element::Ice: return 0xB3ECFFu;
        case Element::Lightning: return 0x36FFE7u;
        case Element::Poison: return 0xCE76DBu;
        case Element::Glitch: return 0x00FF00u;
        case Element::Wind: return 0xA8F0C8u;
        case Element::None: break;
    }
    return 0xFFFFFFu;
}

/// One victim's elements: the auras waiting to react, the reaction running,
/// and the burn a Burning or Charged left. Lives on Afflictions.
struct ElementalState {
    /// Per Element: until when its aura is on. Only reacting elements are set.
    std::array<double, kElementCount> auraUntilMillis{};
    Reaction active = Reaction::None;
    double activeUntilMillis = 0;

    /// The burn: one pool, topped up by every converted hit that has one and
    /// paid out evenly until `dotUntilMillis`. Credited to `dotSource`, the
    /// player behind the latest top-up, as poison is.
    double dotPerSecond = 0;
    double dotUntilMillis = 0;
    Entity dotSource = NULL_ENTITY;
    Reaction dotReaction = Reaction::None;

    bool hasAura(Element element, double nowMillis) const {
        return nowMillis < auraUntilMillis[static_cast<std::size_t>(element)];
    }
    Reaction running(double nowMillis) const {
        return nowMillis < activeUntilMillis ? active : Reaction::None;
    }

    /// Adds `perSecond * millis` to the burn and stretches it to run for
    /// `millis` from now: what was left keeps paying, only spread anew.
    void addBurn(double perSecond, double millis, Entity source, Reaction reaction,
                 double nowMillis) {
        if (!(perSecond > 0.0) || !(millis > 0.0)) return;
        const double left =
            nowMillis < dotUntilMillis ? dotPerSecond * (dotUntilMillis - nowMillis) / 1000.0
                                       : 0.0;
        const double total = left + perSecond * millis / 1000.0;
        dotUntilMillis = nowMillis + millis;
        dotPerSecond = total / (millis / 1000.0);
        dotSource = source;
        dotReaction = reaction;
    }
};

/// What one elemental hit did to a victim's state.
struct ElementOutcome {
    /// The reaction this hit counts as, or None: it was converted, it started
    /// one, or (glitch) it enhanced one.
    Reaction reaction = Reaction::None;
    /// This hit started or enhanced `reaction`, rather than only being
    /// converted by one already running.
    bool triggered = false;
    /// The hit's damage is the reaction's (scaled, with its rider). False for
    /// the glitch hit that enhances: glitch changes nothing of its own damage.
    bool converts = false;
};

/// Lands `element` on `state`. `landed` is a landed hit: only those leave
/// auras and start reactions. A drip -- poison, a burn -- is only ever
/// converted by a reaction already running.
///
/// A hit that can start a reaction with an aura on the victim does so, even
/// with another reaction running (the newer replaces it). Otherwise a hit of
/// one of the running reaction's elements is converted by it, and anything
/// else leaves its aura.
inline ElementOutcome resolveElementHit(ElementalState& state, Element element, bool landed,
                                        double nowMillis) {
    ElementOutcome out;
    const Reaction running = state.running(nowMillis);
    if (running == Reaction::None) state.active = Reaction::None;

    if (element == Element::Glitch) {
        if (!landed || running == Reaction::None) return out;
        const Reaction enhanced = reactionSpec(running).enhanced;
        if (enhanced == Reaction::None) return out;
        state.active = enhanced;
        out.reaction = enhanced;
        out.triggered = true;
        return out;
    }
    if (!elementReacts(element)) return out;

    if (landed) {
        for (const Reaction candidate : kBaseReactions) {
            const ReactionSpec& spec = reactionSpec(candidate);
            Element other;
            if (spec.a == element) {
                other = spec.b;
            } else if (spec.b == element) {
                other = spec.a;
            } else {
                continue;
            }
            if (!state.hasAura(other, nowMillis)) continue;
            state.auraUntilMillis[static_cast<std::size_t>(spec.a)] = 0;
            state.auraUntilMillis[static_cast<std::size_t>(spec.b)] = 0;
            state.active = candidate;
            state.activeUntilMillis = nowMillis + kReactionMillis;
            out.reaction = candidate;
            out.triggered = true;
            out.converts = true;
            return out;
        }
    }

    if (reactionUses(running, element)) {
        out.reaction = running;
        out.converts = true;
        return out;
    }
    if (landed) {
        state.auraUntilMillis[static_cast<std::size_t>(element)] = nowMillis + kElementAuraMillis;
    }
    return out;
}

} // namespace flix
