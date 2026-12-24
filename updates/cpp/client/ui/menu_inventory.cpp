// The petal inventory.
//
// The screen players spend the most time in, so the muscle memory is real and
// the layout is held to the reference shot: a five-column grid of 60px cells
// grouped under a centred tier label with a rule running out to either edge of
// the grid, a Stack toggle and a search box above them, and a scroll thumb in
// the strip the grid leaves free on the right.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "client/ease.h"
#include "client/ui/item_tile.h"
#include "client/ui/menu_theme.h"
#include "client/ui/menus.h"
#include "client/ui/petal_hover.h"
#include "client/ui/text.h"
#include "client/ui/text_input.h"
#include "shared/core/text.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"
#include "shared/game/hel.h"
#include "shared/game/petal_effects.h"

namespace flix {

using namespace flix::ui;

namespace {

/// The stack toggle's knob: a quarter of the way per 60 fps frame, the
/// browser's rate.
const double kStackToggleEaseSeconds = easeTimeConstant(0.25);

/// The grid's margins. NOT equal: the right one also has to clear the scroll
/// thumb, so the five columns sit a touch left of the panel's own centre and
/// the thumb rides in the strip they leave. Centring the block on the panel
/// instead puts the last column under the thumb.
constexpr double kGridPadding = 26.0;
constexpr double kGridGutter = 42.0;
/// The air above the first heading and below the last row. Its own constant
/// rather than kGridPadding: the side margins are set by the scroll thumb and
/// this one is not.
constexpr double kGridTopPad = 12.0;
constexpr double kSectionGap = 14.0;
/// The band a tier heading occupies, and how far the tiles under it clear its
/// baseline. Both grew with the cells: a 60px tile needs more air above it
/// than a 56px one before the heading stops looking stuck to it.
constexpr double kLabelHeight = 26.0;
constexpr double kLabelToGrid = 12.0;
constexpr int kColumns = 5;

/// The controls row and everything above it. Fixed, because the grid below
/// scrolls and the header must not.
constexpr double kHeaderHeight = 137.0;
constexpr double kControlsY = 91.0;
constexpr double kControlsHeight = 33.0;
constexpr double kToggleBoxSize = 29.0;
constexpr double kToggleHitWidth = 95.0;

/// The controls row's own inset, wider than `kMenuPadding`: the toggle lines
/// up with the grid's left margin rather than with the title's, so the header
/// and the cells under it share one left edge.
constexpr double kControlsPad = kGridPadding;
constexpr double kControlsRightPad = 22.0;
/// The word beside the toggle, and the tier heading over each run of cells.
/// Both sized to the taller controls and larger cells around them.
constexpr double kToggleLabelSize = 16.0;
constexpr double kSectionLabelSize = 15.0;

/// The height the scroll range, the cull and the scrollbar are all measured
/// against. Deliberately the panel's own bottom padding rather than the
/// kMenuBorder the content is CLIPPED to: the wider strip is reserved, so the
/// last few units of the clip rect are never scrolled into.
constexpr double kViewBottomPad = 14.0;

/// One wheel notch is a raw ~100px deltaY in the browser; SDL reports ±1, so
/// the step is spelled out here.
constexpr double kWheelStep = 100.0;

/// The thumb, and how far in from the panel's right edge its RIGHT side sits.
/// There is no track: the panel paints the thumb alone, in the skin's accent
/// so it reads as part of the frame rather than as content.
constexpr double kThumbWidth = 8.0;
constexpr double kThumbInset = 14.0;
constexpr double kThumbMinHeight = 20.0;

/// Long enough that no player reaches it. The field scrolls its own head out
/// of view rather than refusing keys, exactly as the DOM input does.
constexpr std::size_t kSearchLimit = 128;

/// The tier heading's rules: their ink, and the air they leave either side of
/// the word. Round-capped, so the gap reads as a gap and not as a cut.
constexpr double kRuleWidth = 5.0;
constexpr double kRuleGap = 13.0;

/// How wide the hover tooltip's body text wraps.
constexpr double kTooltipWrapWidth = 230.0;

/// One laid-out cell. In stacked mode a cell stands for a petal TYPE at the
/// best tier the account holds, rather than for one stack.
struct Cell {
    Rect rect;
    std::uint16_t petalIndex = kNoPetal;
    Rarity rarity = Rarity::Common;
    std::uint32_t count = 0;
};

struct Section {
    Rarity rarity = Rarity::Common;
    double labelY = 0;
    /// How many petals this tier holds among those the search lets through
    /// (every one, with the field empty: the figure /profile prints), shown
    /// beside the heading while ALT is held.
    double total = 0;
};

struct Grid {
    std::vector<Cell> cells;
    std::vector<Section> sections;
    double contentHeight = 0;
};

/// The favourite marker: a star centred this far in from the tile's corner.
constexpr double kFavoriteStarInset = 9.0;
constexpr double kFavoriteStarRadius = 6.5;
constexpr std::uint32_t kFavoriteStar = 0xFFE15Au;

// Check the matches search.
// Time O(bytes * pattern), space O(bytes).
bool matchesSearch(std::uint16_t petalIndex, const std::string& needle) {
    if (needle.empty()) return true;
    const PetalConfig& config = content().petal(petalIndex);
    return lowerCase(config.name).find(needle) != std::string::npos ||
           lowerCase(config.id).find(needle) != std::string::npos;
}

/// Orders a run of cells: favourited petal types first, then alphabetically
/// by display name, ignoring case. Ties (two petals sharing a name) fall back
/// to the petal index so the order never shuffles between frames.
/// Sort the grid cells.
/// Time O(entries log entries + T), space O(log entries + S).
void sortCells(std::vector<Cell>& entries, const ClientSettings& settings) {
    // Compare entries by is favorite petal and petal index.
    // Callback time O(bytes + petals), space O(bytes).
    std::sort(entries.begin(), entries.end(), [&](const Cell& a, const Cell& b) {
        const bool favA = settings.isFavoritePetal(content().petal(a.petalIndex).id);
        const bool favB = settings.isFavoritePetal(content().petal(b.petalIndex).id);
        if (favA != favB) return favA;
        const std::string nameA = lowerCase(content().petal(a.petalIndex).name);
        const std::string nameB = lowerCase(content().petal(b.petalIndex).name);
        if (nameA != nameB) return nameA < nameB;
        return a.petalIndex < b.petalIndex;
    });
}

/// Places `entries` as a centred five-column block starting at `y`, then
/// advances `y` past it. The last row is centred on its own, which is what
/// stops a trailing pair of petals from hugging the left edge.
/// Lay out the run.
/// Time O(entries), space O(1) (amortized).
void layoutRun(Grid& grid, const std::vector<Cell>& entries, double left, double innerWidth,
               double& y) {
    if (entries.empty()) return;
    const int rows = static_cast<int>((entries.size() + kColumns - 1) / kColumns);
    const int lastRowCount = static_cast<int>(entries.size()) - (rows - 1) * kColumns;
    const double fullWidth = kColumns * kCellSize + (kColumns - 1) * kCellGap;
    const double fullStart = left + (innerWidth - fullWidth) * 0.5;
    const double lastWidth = lastRowCount * kCellSize + (lastRowCount - 1) * kCellGap;
    const double lastStart = left + (innerWidth - lastWidth) * 0.5;

    for (std::size_t i = 0; i < entries.size(); ++i) {
        const int row = static_cast<int>(i) / kColumns;
        const int column = static_cast<int>(i) % kColumns;
        const double startX = (row == rows - 1) ? lastStart : fullStart;
        Cell cell = entries[i];
        cell.rect = {startX + column * (kCellSize + kCellGap), y + row * (kCellSize + kCellGap),
                     kCellSize, kCellSize};
        grid.cells.push_back(cell);
    }
    y += rows * kCellSize + (rows - 1) * kCellGap;
}

/// Builds the grid in CONTENT space: y = 0 is the top of the scrolling area,
/// so the scroll offset is applied once, when drawing, and never leaks into
/// the layout or the hit test.
///
/// Petals only, and not because the panel is unfinished: Profile::Stack
/// carries a petal index alone. Mobs drop no consumables, and the TypeScript
/// build's speed boosts, health potions and shields became powder, roses and
/// shells where an account loads (server/db.cpp).
/// Build the grid.
/// Time O(items + stacks + T), space O(items + stacks + S) (amortized).
Grid buildGrid(const Profile& profile, const ClientSettings& settings, double innerWidth, bool stacked,
               const std::string& needle) {
    Grid grid;
    double y = kGridTopPad;

    if (stacked) {
        // One cell per petal TYPE, shown at the best tier the account holds.
        // Deliberately no tier headings: the point of this mode is a compact
        // catalogue of what you own, not where it sits on the ladder. Favourites
        // first, then alphabetical by display name.
        std::vector<Cell> entries;
        for (std::size_t i = 0; i < content().petalCount(); ++i) {
            const auto petalIndex = static_cast<std::uint16_t>(i);
            if (!matchesSearch(petalIndex, needle)) continue;
            for (int tier = kRarityCount - 1; tier >= 0; --tier) {
                const Rarity rarity = clampRarity(tier);
                const std::uint32_t count = profile.stackCount(petalIndex, rarity);
                if (count == 0) continue;
                entries.push_back({Rect{}, petalIndex, rarity, count});
                break;
            }
        }
        sortCells(entries, settings);
        layoutRun(grid, entries, kGridPadding, innerWidth, y);
        y += kSectionGap;
        grid.contentHeight = y + kGridTopPad;
        return grid;
    }

    for (int tier = kRarityCount - 1; tier >= 0; --tier) {
        const Rarity rarity = clampRarity(tier);
        std::vector<Cell> entries;
        double total = 0;
        // Favourites first, then alphabetical by display name, within each tier.
        for (const Profile::Stack& stack : profile.inventory) {
            if (stack.rarity != rarity || stack.count == 0) continue;
            if (!matchesSearch(stack.petalIndex, needle)) continue;
            total += static_cast<double>(stack.count);
            entries.push_back({Rect{}, stack.petalIndex, stack.rarity, stack.count});
        }
        if (entries.empty()) continue;
        sortCells(entries, settings);

        y += kLabelHeight;
        grid.sections.push_back({rarity, y - kLabelToGrid, total});
        layoutRun(grid, entries, kGridPadding, innerWidth, y);
        y += kSectionGap;
    }

    grid.contentHeight = y + kGridTopPad;
    return grid;
}

/// The scroll thumb, and only the thumb: a square-cornered quarter-black bar
/// inset from the panel's right edge.
///
/// Local rather than ui::scrollbar(), whose rounded, tracked, opaque bar is
/// what the other panels are drawn with. This one has no track at all.
/// Scroll the thumb.
/// Time O(1), space O(1).
void scrollThumb(Canvas& canvas, Rect panel, double contentTop, double visibleH, double contentHeight,
                 double scroll) {
    if (contentHeight <= visibleH || visibleH <= 0) return;
    const double travel = contentHeight - visibleH;
    const double thumbHeight = std::max(kThumbMinHeight, visibleH * (visibleH / contentHeight));
    const double thumbY = contentTop + clamp(scroll / travel, 0.0, 1.0) * (visibleH - thumbHeight);
    setFill(canvas, kInventorySkin.accent);
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(panel.right() - kThumbInset - kThumbWidth),
                     static_cast<float>(thumbY), static_cast<float>(kThumbWidth),
                     static_cast<float>(thumbHeight), static_cast<float>(kThumbWidth * 0.5));
    canvas.fill();
}

/// A whole number with no separators, for the ALT variant of a stat row. The
/// browser prints the raw value there; commas would be a second abbreviation.
/// Get the exact number.
/// Time O(bytes), space O(bytes).
std::string exactNumber(double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.0f", value);
    return buffer;
}

/// A fraction as a percentage to a tenth, the tenth dropped when it is zero:
/// a golden leaf's 17.5% would round to a figure florr never prints.
/// Get the percent number.
/// Time O(bytes), space O(bytes).
std::string percentNumber(double fraction) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%g", std::round(fraction * 1000.0) / 10.0);
    return buffer;
}

/// One decimal, dropped when it is zero: a blueberry's 1.2 mana would read as
/// 1 through abbreviate().
/// Get one decimal.
/// Time O(bytes), space O(bytes).
std::string oneDecimal(double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.1f", value);
    std::string text = buffer;
    if (text.size() > 2 && text.compare(text.size() - 2, 2, ".0") == 0) text.erase(text.size() - 2);
    return text;
}

/// A stat that can be small and fractional -- a grape's 3.1 poison -- with one
/// decimal below ten, where rounding would lose most of it, and like every
/// other row from there up.
/// Get the fine number.
/// Time O(bytes), space O(bytes).
std::string fineNumber(double value) {
    return std::fabs(value) < 10.0 ? oneDecimal(value) : abbreviate(value);
}

/// fineNumber's ALT variant: the whole number where the row abbreviates.
/// Get the fine exact.
/// Time O(bytes), space O(bytes).
std::string fineExact(double value) {
    return std::fabs(value) < 10.0 ? oneDecimal(value) : exactNumber(value);
}

// Get the elemental number.
// Time O(bytes), space O(bytes).
std::string elementalNumber(double value, bool exact = false) {
    if (std::fabs(value) < 1000.0) return oneDecimal(value);
    return exact ? exactNumber(value) : abbreviate(value);
}

/// Seconds as florr's header prints them: always one decimal, "2.0s".
/// Reload the seconds.
/// Time O(bytes), space O(bytes).
std::string reloadSeconds(double millis) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.1fs", millis / 1000.0);
    return buffer;
}

/// The same to the millisecond, for ALT: "0.07s" where the header rounds to
/// "0.1s". Never fewer than the header's one decimal.
std::string exactReloadSeconds(double millis) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.3f", millis / 1000.0);
    std::string text = buffer;
    while (text.back() == '0' && text[text.size() - 2] != '.') text.pop_back();
    return text + "s";
}

/// florr's colour markup around `text`, for a TooltipLine with `markup` set.
/// Get the colour markup.
/// Time O(bytes), space O(bytes).
std::string colourMarkup(const std::string& text, std::uint32_t rgb) {
    char open[24];
    std::snprintf(open, sizeof open, "<c val=\"#%06X\">", rgb & 0xFFFFFFu);
    return open + text + "</c>";
}

/// Name / tier / description / HP / damage, in the shared petal tooltip's
/// order. Damage and poison are the whole slot's -- every piece of a
/// multi-piece petal added up. HP and damage carry the account's skill tiers, since that is the
/// number the player will actually see in the field, and the reload carries
/// `reloadScale` -- the Reload talent and the bar's golden leaves -- for the
/// same reason.
/// Get the petal tooltip lines.
/// Time O(bytes), space O(bytes) (amortized).
std::vector<TooltipLine> petalTooltipLines(std::uint16_t petalIndex, Rarity rarity,
                                           const SkillSet& skills, const ReloadScale& reloadScale,
                                           double flowerHealth) {
    const PetalConfig& config = content().petal(petalIndex);
    const PetalStats stats = content().petalStats(petalIndex, rarity);
    const double health = std::round(stats.health * skills.healthScale(SkillId::PetalHealth));
    // A slot that fields several pieces -- sand, peas, grapes, a mythic
    // stinger, and Duplicator's extras -- shows what the whole slot hits for:
    // every piece's damage added up, not one piece's. HP stays per piece,
    // since each piece breaks on its own.
    const int pieces = std::max(1, skills.petalCopies(stats.count));
    const double talentDamage = skills.effectScale(SkillId::Damage);
    const double pieceDamage = std::round(stats.damage * talentDamage);
    const double damage = std::round(stats.damage * talentDamage * pieces);
    const ElementalHit elementalHit = config.elementalHit();
    const bool typed = elementalHit.damage != ElementalDamage::None;
    const auto& element = elementalLabel(elementalHit.damage);
    const bool rollsGlitchDamage = content().isGlitchForm(petalIndex);
    const bool hasPoison = stats.poisonPerSecond > 0.0 && stats.poisonDurationMillis > 0.0;

    std::vector<TooltipLine> lines;
    // Add the elemental damage.
    // Callback time O(bytes), space O(bytes) (amortized).
    const auto addElementalDamage = [&](double base, const std::string& suffix = {}) {
        const double amount = base * talentDamage * elementalHit.scale * pieces;
        // Format the damage shown for this petal.
        // Callback time O(bytes), space O(bytes).
        const auto format = [&](bool exact) {
            if (rollsGlitchDamage && amount > 0.0) {
                return elementalNumber(amount * 0.5, exact) + " ~ " +
                       elementalNumber(amount * 1.7625, exact);
            }
            return elementalNumber(amount, exact);
        };
        const std::string label = std::string(element.name) + " elemental damage: ";
        TooltipLine line{label + format(false) + suffix, 12.0};
        line.altText = label + format(true) + suffix;
        line.labelColor = element.color;
        lines.push_back(std::move(line));
    };
    // florr's header: on the name's right, what bringing the petal out costs
    // in mana and how long its reload is, then the wait between spawning and
    // acting -- a rose's heal, an orb's mana -- when it has one ("3.5s +
    // 1.5s"). A worn petal has no reload and florr prints nothing for it.
    TooltipLine title{config.name, 20.0};
    if (config.id == "corruption") {
        title.badges.push_back({corruptionSpentOnUse(rarity) ? "1 use" : "Reusable", kPaper});
    } else if (!config.noPhysics) {
        if (stats.requiredMana > 0.0) {
            // Paid on spawn, not on use -- see PetalConfig::requiredMana.
            title.badges.push_back({oneDecimal(stats.requiredMana), kStatMana, TooltipIcon::Mana});
            title.badges.push_back({" +"});
        }
        const double reloadMillis = reloadScale.apply(stats, stats.reloadMillis);
        std::string reload = reloadSeconds(reloadMillis);
        std::string exactReload = exactReloadSeconds(reloadMillis);
        // An egg or a stick waits out a SECOND timer once it is on the ring
        // before the pet comes out (PetalSystem's actionIntervalMillis: the
        // petal's own unscaled reload times petSummonIntervalScale), so an
        // egg reads "5s + 0.5s". A shooter's is its arm delay: "2s + 0.5s".
        const double charge =
            config.id == "dark_mark"                 ? darkMarkActivationMillis(rarity)
            : stats.mana > 0.0                       ? stats.manaChargeMillis
            : (stats.heal > 0.0 || stats.shield > 0.0) ? stats.healChargeMillis
            : config.hatchesPets() ? stats.reloadMillis * config.petSummonIntervalScale
            : config.projectile.present ? config.projectile.armMillis
            : config.id == "bubble"     ? bubbleArmMillis(rarity)
                                   : 0.0;
        if (charge > 0.0) {
            reload += " + " + reloadSeconds(charge);
            exactReload += " + " + exactReloadSeconds(charge);
        }
        title.badges.push_back({reload, kPaper, TooltipIcon::Reload, exactReload});
    }
    lines.push_back(title);
    lines.push_back({rarityLabel(rarity), 14.0, rarityColor(rarity)});
    if (!config.description.empty()) {
        // florr's descriptions, from its English table, colour markup and
        // all. "{rarity}" is the card's own tier in its colour, as florr's
        // {0:rarity} is: a champion's crown hands out a Basic of whatever tier
        // the crown is.
        std::string description = config.description;
        if (rarity == Rarity::Admin) {
            if (config.id == "glitch")
                description = "Fully heals touched mobs. Healing lockouts still apply.";
            else if (config.id == "powder")
                description = "Grants extreme movement speed.";
            else if (config.id == "magic_orb")
                description =
                    "Grants unlimited mana while equipped. Mana stays full and abilities cost no mana.";
            else if (config.id == "cursor")
                description =
                    "Admins: hold left-click to drag mobs or non-admin players. Release to let go. Players are protected while held and briefly after release. Requires spawn privileges.";
            else if (config.id == "faster")
                description = "Rapidly spins petals in a stable orbit.";
            else if (config.id == "pincer")
                description = "Slows mobs to 5% movement speed for an extended duration.";
            else if (config.id == "web")
                description = "Creates a huge, long-lasting web that slows mobs to 5% movement speed.";
        }
        // The triangle's description is its numbers: what each other one
        // worn adds to it at this tier (triangleStackScale).
        if (petalStacksWithCopies(config)) {
            const double bonus = pieceDamage * kTriangleStackBonus;
            description = "Each other Triangle equipped adds +" +
                          (bonus < 1000.0 ? oneDecimal(bonus) : abbreviate(bonus)) +
                          " damage to every Triangle.";
        }
        if (config.id == "icosahedron") {
            description += "\nRicochets through up to " + std::to_string(icosahedronMaxHits(rarity)) +
                           " mobs. The second target can be anywhere in the same realm.";
        }
        static const std::string kRaritySlot = "{rarity}";
        // The crown's is the tier of the Basic it lends, which for the
        // Universal crown is apex (crownLentRarity).
        const Rarity named = petalLendsBasic(config) ? crownLentRarity(rarity) : rarity;
        for (std::size_t at = description.find(kRaritySlot); at != std::string::npos;
             at = description.find(kRaritySlot, at)) {
            const std::string tier = colourMarkup(rarityLabel(named), rarityColor(named));
            description.replace(at, kRaritySlot.size(), tier);
            at += tier.size();
        }
        TooltipLine body{description, 12.0};
        body.gapBefore = 10.0;
        body.maxWidth = kTooltipWrapWidth;
        body.markup = true;
        lines.push_back(body);
    }

    // The stat block is spaced off the description when there is one, off the
    // tier row when there is not. The gap goes on whichever stat row turns out
    // to be first (see the end), since HP and Damage are not always there.
    const double statGap = config.description.empty() ? 10.0 : 4.0;
    const std::size_t firstStat = lines.size();

    // Dimmed to gardn's 0xffffff90 rather than a pre-mixed grey.
    TooltipLine hp{"HP: " + abbreviate(health), 12.0};
    hp.alpha = 0.56;
    hp.labelColor = kStatHealth;
    hp.altText = "HP: " + exactNumber(health);

    const std::string damageLabel = "Damage: ";
    TooltipLine hit{damageLabel + abbreviate(damage), 12.0};
    hit.alpha = 0.56;
    hit.labelColor = kStatDamage;
    hit.altText = damageLabel + exactNumber(damage);
    if (config.id == "domino") {
        const double maximum = std::round(stats.damage * talentDamage * pieces * 36);
        hit.text = damageLabel + "0 ~ " + abbreviate(maximum);
        hit.altText = damageLabel + "0 ~ " + exactNumber(maximum) + " (rolled each reload)";
    } else if (config.id == "card") {
        const double maximum = std::round(stats.damage * talentDamage * pieces * 4);
        hit.text = damageLabel + abbreviate(damage) + " ~ " + abbreviate(maximum);
        hit.altText = damageLabel + exactNumber(damage) + " ~ " + exactNumber(maximum) + " (by suit)";
        hp.text = "HP: " + abbreviate(health * .5) + " ~ " + abbreviate(health);
        hp.altText = "HP: " + exactNumber(health * .5) + " ~ " + exactNumber(health) + " (by suit)";
    }
    // A tomato's hit grows while it is out, so the card gives the range it
    // grows through, as florr's does.
    if (petalGrowsOverTime(config)) {
        const double grown = std::round(damage * kTomatoMaxGrowth);
        hit.text = damageLabel + abbreviate(damage) + " ~ " + abbreviate(grown);
        hit.altText = damageLabel + exactNumber(damage) + " ~ " + exactNumber(grown);
    }
    // A bean hits harder with no other flower in view (CombatSystem's
    // standsAlone), so the card gives both figures.
    if (petalHitsHarderAlone(config)) {
        const double alone = damage * kBeanAloneDamageScale;
        hit.text = damageLabel + abbreviate(damage) + " (" + abbreviate(alone) + " when alone)";
        hit.altText = damageLabel + exactNumber(damage) + " (" + exactNumber(alone) + " when alone)";
    }
    // Blueberries land every hit as lightning: florr's
    // Petal/Attribute/Damage/Lightning, "Damage: X (lightning)" with the
    // note in lightning cyan.
    if (config.lightningDamage) {
        const std::string label = colourMarkup("Damage:", kStatDamage);
        const std::string note = " " + colourMarkup("(lightning)", kStatLightning);
        hit.text = label + " " + abbreviate(damage) + note;
        hit.altText = label + " " + exactNumber(damage) + note;
        hit.markup = true;
    }
    // A glitch form rolls every hit (glitchDamageScale): half, the plain
    // figure, or +76.25%. The card gives that range rather than one number.
    if (rollsGlitchDamage && !config.lightningDamage) {
        const double low = std::round(damage * 0.5);
        const double high = std::round(damage * 1.7625);
        hit.text = damageLabel + abbreviate(low) + " ~ " + abbreviate(high);
        hit.altText = damageLabel + exactNumber(low) + " ~ " + exactNumber(high);
    }
    // A worn lightning cutter's damage is a strike round the flower twice a
    // second, not a hit with its body.
    if (config.id == "lightning_cutter") {
        hit.text = "Lightning: " + abbreviate(damage) + " every " +
                   oneDecimal(kLightningCutterIntervalMillis / 1000.0) + "s";
        hit.altText = "Lightning: " + exactNumber(damage) + " every " +
                      oneDecimal(kLightningCutterIntervalMillis / 1000.0) + "s";
    }
    if (rarity == Rarity::Admin && config.id == "glitch") {
        hit.text = "Healing: Full mob health";
        hit.altText = hit.text;
        hit.labelColor = kStatHealth;
    }
    if (config.damageFromMobBody) {
        const double share = config.projectileReflection.present ? stats.reflectionBodyMultiplier : 1.0;
        hit.text = damageLabel + percentNumber(share) + "% of target mob's body damage";
        hit.altText = hit.text;
        hit.labelColor = kStatDamage;
        hit.markup = false;
    }
    if (!petalWardsHits(config)) {
        // A row only for a stat the petal has, as gardn's card does: an iris
        // hits with nothing but its poison and a gas has no health pool, and a
        // "0" on either reads as a petal that does nothing. Damage is tested
        // against zero rather than above it -- a glitch's is negative, and
        // that is a heal it has to show.
        // A privet's point of health is there only so that anything breaks
        // it; florr's card has no HP row for it, and neither does this one.
        if (stats.health > 0.0 && !petalSpentOnHit(config)) lines.push_back(hp);
        if ((!typed && (stats.damage != 0.0 || config.damageFromMobBody)) || stats.damage < 0.0) {
            lines.push_back(hit);
        }
        const bool hasSeparateDamageLine = config.id == "bomb" || config.id == "explosive" ||
                                           config.id == "battery" || config.id == "capacitor";
        if (typed && !hasSeparateDamageLine && (stats.damage > 0.0 || !hasPoison)) {
            std::string suffix;
            double base = std::max(0.0, stats.damage);
            const bool cutter = config.id == "lightning_cutter";
            if (cutter || config.id == "lightning" || config.id == "glitch_lightning") {
                if (base == 0.0 && !config.elementalDamage) {
                    base = kLightningFallbackDamage * petalStrengthScale(rarity);
                }
                suffix = cutter ? " every " + oneDecimal(kLightningCutterIntervalMillis / 1000.0) + "s"
                                : " per strike";
            } else if (config.id == "raindrop") {
                suffix = " per aura hit";
            } else if (config.radiation.present) {
                suffix = " max per pulse";
            }
            addElementalDamage(base, suffix);
        }
        // The plain lightning's strike lands on this many mobs, its nearest
        // (florr's Petal/Attribute/Bounces). Its glitch form is uncapped.
        if (config.id == "lightning") {
            TooltipLine reach{"Targets: " + std::to_string(lightningStrikeTargets(rarity)), 12.0};
            reach.alpha = 0.56;
            reach.labelColor = kStatGeneric;
            lines.push_back(reach);
        }
        // Every other strike -- the glitch lightning's, a battery's, a
        // capacitor's, a lightning cutter's -- lands on everything in reach.
        if (config.id == "glitch_lightning" || config.id == "battery" || config.id == "capacitor" ||
            config.id == "lightning_cutter") {
            TooltipLine reach{
                "Targets: All within " + abbreviate(kLightningRadius * adminReachScale(rarity)), 12.0};
            reach.alpha = 0.56;
            reach.labelColor = kStatGeneric;
            lines.push_back(reach);
        }
    } else {
        // A nazar has neither a health pool nor a hit: florr's card shows its
        // charges in their place. An admin petal holds three times as many.
        const int held = kNazarCharges * (rarity == Rarity::Admin ? 3 : 1);
        TooltipLine charges{"Charges: " + std::to_string(held), 12.0};
        charges.alpha = 0.56;
        charges.labelColor = kStatGeneric;
        lines.push_back(charges);
    }

    // florr's Petal/Attribute/Poison, "Poison: 69 (23/s)": the whole dose one
    // hit leaves, then the rate it ticks at. Gated the way applyPoison is: a
    // rate with no duration never lands, so it is not printed either. The
    // rate carries the Poison talent, as the server's does; the Damage talent
    // is not applied -- the server's poison does not carry it.
    if (hasPoison) {
        // Summed over the slot's pieces, like the damage row: a bunch of
        // grapes poisons with all four.
        const double perSecond =
            stats.poisonPerSecond * skills.poisonScale() * elementalHit.forPoison().scale * pieces;
        const double total = perSecond * stats.poisonDurationMillis / 1000.0;
        const std::string label =
            typed ? std::string(element.name) + " elemental damage over time: " : "Poison: ";
        // Format the stat value for the inventory.
        // Callback time O(bytes), space O(bytes).
        const auto format = [&](bool exact) {
            // Get the number.
            // Callback time O(bytes), space O(bytes).
            const auto number = [&](double value) {
                if (typed) return elementalNumber(value, exact);
                return exact ? fineExact(value) : fineNumber(value);
            };
            return label + number(total) + " (" + number(perSecond) + "/s)";
        };
        TooltipLine poison{format(false), 12.0};
        if (!typed) poison.alpha = 0.56;
        poison.labelColor = typed ? element.color : kStatPoison;
        poison.altText = format(true);
        lines.push_back(poison);
        // One dose per petal on a mob, all ticking together; the same petal
        // hitting again refreshes its own (CombatSystem::applyPoison).
        TooltipLine stacks{"Poison stacks with every petal", 12.0};
        stacks.alpha = 0.56;
        stacks.labelColor = kStatPoison;
        lines.push_back(stacks);
    }

    // Privet, florr's Petal/Attribute/ExtraPoison, "Extra Poison: 0.2s": how
    // much longer each hit keeps the victim's existing poison running.
    if (stats.extraPoisonMillis > 0.0) {
        char span[32];
        std::snprintf(span, sizeof span, "%g", std::round(stats.extraPoisonMillis / 10.0) / 100.0);
        TooltipLine extra{"Extra Poison: " + std::string(span) + "s", 12.0};
        extra.alpha = 0.56;
        extra.labelColor = kStatPoison;
        lines.push_back(extra);
    }

    // Shovel: how long a pop keeps the flower underground. florr prints this
    // as the "+2.0s" beside its reload instead.
    if (stats.burrowMillis > 0.0) {
        char span[32];
        std::snprintf(span, sizeof span, "%g", std::round(stats.burrowMillis / 10.0) / 100.0);
        TooltipLine duration{"Duration: " + std::string(span) + "s", 12.0};
        duration.alpha = 0.56;
        duration.labelColor = kStatDuration;
        lines.push_back(duration);
    }

    // Lotus, florr's Petal/Attribute/PoisonResistance: the poison the flower
    // shrugs off each second, and the whole of what the petal does.
    if (stats.modifiers.poisonArmor > 0.0) {
        const double armor = stats.modifiers.poisonArmor;
        TooltipLine resist{"Poison Resistance: " + fineNumber(armor) + "/s", 12.0};
        resist.alpha = 0.56;
        resist.labelColor = kStatPoison;
        resist.altText = "Poison Resistance: " + fineExact(armor) + "/s";
        lines.push_back(resist);
    }

    // Relic. The whole petal is this one number.
    if (petalSharesFlowerDamage(config)) {
        TooltipLine bonus{
            "Flower Health: +" + exactNumber((stats.modifiers.maxHealth - 1.0) * 100.0) + "%", 12.0};
        bonus.alpha = 0.56;
        bonus.labelColor = kStatHealth;
        lines.push_back(bonus);
    }

    // Rubber. Its price is printed beside what it buys.
    if (stats.flowerKnockback > 0.0) {
        TooltipLine shove{"Flower Knockback: +" + exactNumber(stats.flowerKnockback * 100.0) + "%",
                          12.0};
        shove.alpha = 0.56;
        shove.labelColor = kStatGeneric;
        lines.push_back(shove);
    }

    // Amulet. florr's own line, and the whole of what the petal does.
    if (stats.overhealShield > 0.0) {
        TooltipLine convert{"Overheal Conversion: +" + exactNumber(stats.overhealShield * 100.0) + "%",
                            12.0};
        convert.alpha = 0.56;
        convert.labelColor = kStatGeneric;
        lines.push_back(convert);
    }

    // Basil. florr's own line, and the whole of what the petal does.
    if (stats.healBonus > 0.0) {
        TooltipLine bonus{"Heal Bonus: +" + percentNumber(stats.healBonus) + "%", 12.0};
        bonus.alpha = 0.56;
        bonus.labelColor = kStatHeal;
        lines.push_back(bonus);
    }
    if (stats.manaRestoreBonus > 0.0) {
        TooltipLine bonus{"Mana Recovery: +" + percentNumber(stats.manaRestoreBonus) + "%", 12.0};
        bonus.labelColor = kStatMana;
        lines.push_back(bonus);
    }

    // What a healing petal is worth, in the two shapes healing comes in. A
    // petal that is used up to heal -- a rose flying home to the flower --
    // heals once per use, so its line is a flat amount; one that heals just
    // by being worn -- a leaf -- heals every second, so its line is a rate.
    // Both carry the Healing talent, as the server applies it to both.
    {
        const double talent = skills.effectScale(SkillId::Healing);
        // Heal the line.
        // Callback time O(bytes), space O(bytes) (amortized).
        const auto healLine = [&](const std::string& label, double amount, const std::string& unit) {
            const bool small = amount < 1000.0;
            TooltipLine line{label + (small ? oneDecimal(amount) : abbreviate(amount)) + unit, 12.0};
            line.alpha = 0.56;
            line.labelColor = kStatHeal;
            line.altText = label + (small ? oneDecimal(amount) : exactNumber(amount)) + unit;
            lines.push_back(line);
        };
        if (stats.heal > 0.0) healLine("Heal: ", stats.heal * talent, "");
        if (stats.passiveHealPerSecond > 0.0) {
            healLine(config.passiveHealRadius > 0.0 ? "Max Heal: " : "Passive Heal: ",
                     stats.passiveHealPerSecond * talent, "/s");
        }
    }

    // Totem, florr's two lines in florr's order: how long a kill keeps it
    // healing, then how much. The heal carries the Healing talent, as florr's
    // does.
    if (stats.killHealPerSecond > 0.0) {
        char span[32];
        std::snprintf(span, sizeof span, "%g", std::round(stats.killHealDurationMillis / 10.0) / 100.0);
        TooltipLine duration{"Duration: " + std::string(span) + "s", 12.0};
        duration.alpha = 0.56;
        duration.labelColor = kStatDuration;
        lines.push_back(duration);
        const double perSecond = stats.killHealPerSecond * skills.effectScale(SkillId::Healing);
        const bool small = perSecond < 1000.0;
        TooltipLine heal{"Heal: " + (small ? oneDecimal(perSecond) : abbreviate(perSecond)) + "/s",
                         12.0};
        heal.alpha = 0.56;
        heal.labelColor = kStatHeal;
        heal.altText = "Heal: " + (small ? oneDecimal(perSecond) : exactNumber(perSecond)) + "/s";
        lines.push_back(heal);
    }

    // Golden leaf, florr's line: what it takes off the rest of the bar.
    if (stats.reloadCut > 0.0) {
        TooltipLine cut{"Reload: -" + percentNumber(stats.reloadCut) + "%", 12.0};
        cut.alpha = 0.56;
        cut.labelColor = kStatGeneric;
        lines.push_back(cut);
    }

    // Disc, florr's line, and the whole of what the petal does.
    if (stats.collisionResist > 0.0) {
        TooltipLine resist{
            "Collision Damage Resistance: +" + percentNumber(stats.collisionResist) + "%", 12.0};
        resist.alpha = 0.56;
        resist.labelColor = kStatGeneric;
        lines.push_back(resist);
    }

    // Bandage, florr's three lines: how long Undead lasts, what the body hits
    // for meanwhile, and how long the flower then cannot be revived.
    if (stats.undeadMillis > 0.0) {
        // Get the seconds.
        // Callback time O(bytes), space O(bytes).
        const auto seconds = [](double millis) {
            char buffer[32];
            std::snprintf(buffer, sizeof buffer, "%g", std::round(millis / 10.0) / 100.0);
            return std::string(buffer) + "s";
        };
        TooltipLine undead{"Undead: " + seconds(stats.undeadMillis), 12.0};
        undead.alpha = 0.56;
        undead.labelColor = kStatUndead;
        lines.push_back(undead);
        TooltipLine body{"Body Damage: -" + percentNumber(stats.undeadBodyDamageCut) + "%", 12.0};
        body.alpha = 0.56;
        body.labelColor = kStatDamage;
        lines.push_back(body);
        TooltipLine lock{"Unrevivable: " + seconds(stats.unrevivableMillis), 12.0};
        lock.alpha = 0.56;
        lock.labelColor = kStatDanger;
        lines.push_back(lock);
    }

    // Bur alone. Its description says the petal debuffs armour and cannot say
    // by how much, and how much is the entire question a player has about it:
    // whether this one out-strips the tier standing in front of them.
    // A compass's needle: what it finds (PetalSystem::compassBearing).
    if (petalIsCompass(config)) {
        TooltipLine aim{"Points to: nearest Apex in your biome", 12.0};
        aim.alpha = 0.56;
        aim.labelColor = kStatGeneric;
        lines.push_back(aim);
    }

    if (stats.armorReduction > 0.0) {
        TooltipLine strip{"Armor Debuff: -" + abbreviate(stats.armorReduction), 12.0};
        strip.alpha = 0.56;
        strip.labelColor = kStatArmor;
        strip.altText = "Armor Debuff: -" + exactNumber(stats.armorReduction);
        lines.push_back(strip);
    }

    // Bone. Its armour is the whole of what the petal is for and it climbs the
    // mob armour ladder, so the figure a player is weighing belongs here.
    if (stats.petalArmor > 0.0) {
        TooltipLine armor{"Armor: " + abbreviate(stats.petalArmor), 12.0};
        armor.alpha = 0.56;
        armor.labelColor = kStatArmor;
        armor.altText = "Armor: " + exactNumber(stats.petalArmor);
        lines.push_back(armor);
    }

    // Claw. Petal damage like the line above, so it carries the same talent.
    if (stats.critDamage > 0.0) {
        const double crit = std::round(stats.critDamage * skills.effectScale(SkillId::Damage));
        TooltipLine bonus{"Crit Damage: +" + abbreviate(crit), 12.0};
        bonus.alpha = 0.56;
        bonus.labelColor = kStatDamage;
        bonus.altText = "Crit Damage: +" + exactNumber(crit);
        lines.push_back(bonus);
    }

    // Fang. A fraction of what it deals, so it reads as a percentage.
    if (stats.lifesteal > 0.0) {
        TooltipLine steal{"Lifesteal: " + exactNumber(stats.lifesteal * 100.0) + "%", 12.0};
        steal.alpha = 0.56;
        steal.labelColor = kStatHeal;
        lines.push_back(steal);
    }

    // Talisman. The chance grows a step every tier and nothing in play shows
    // it -- a dodge is a hit that simply did not happen -- so it is printed.
    if (stats.modifiers.evasion > 0.0) {
        TooltipLine dodge{"Evasion: " + exactNumber(stats.modifiers.evasion * 100.0) + "%", 12.0};
        dodge.alpha = 0.56;
        dodge.labelColor = kStatGeneric;
        lines.push_back(dodge);
    }

    if (stats.reflectionSpeedMultiplier > 0.0) {
        char speed[32];
        std::snprintf(speed, sizeof speed, "%g", stats.reflectionSpeedMultiplier);
        TooltipLine reflect{"Reflected Projectile Speed: " + std::string(speed) + "x", 12.0};
        reflect.alpha = 0.56;
        reflect.labelColor = kStatReflection;
        lines.push_back(reflect);
        TooltipLine damage{
            "Reflected Damage: " + exactNumber(stats.reflectionDamageMultiplier * 100.0) + "%", 12.0};
        damage.alpha = 0.56;
        damage.labelColor = kStatReflection;
        lines.push_back(damage);
        if (stats.reflectionDamageCap > 0.0) {
            TooltipLine cap{"Damage Cap: " + abbreviate(stats.reflectionDamageCap), 12.0};
            cap.altText = "Damage Cap: " + exactNumber(stats.reflectionDamageCap);
            cap.alpha = 0.56;
            cap.labelColor = kStatReflection;
            lines.push_back(cap);
        }
    }

    // Salt. What it repays depends on who bit, so the card states the one
    // fixed point -- an attacker of this card's own tier -- and the
    // description says how the rest of the ladder runs from there.
    if (stats.modifiers.damageReflection > 0.0) {
        TooltipLine reflect{"Reflection: " + exactNumber(stats.modifiers.damageReflection * 100.0) +
                                "% vs " + rarityLabel(rarity),
                            12.0};
        reflect.alpha = 0.56;
        reflect.labelColor = kStatReflection;
        lines.push_back(reflect);
    }

    // The magic petals. Every one of these figures moves with rarity and none
    // of them can be read off the ring in play -- a player comparing two orbs
    // has nothing else to go on -- so they belong on the card. What a reload
    // costs is in the header, beside the reload; see the title above.
    //
    // The magic stick: paid per storm rather than per reload of the petal,
    // and the storm's span is what the payment buys. florr's
    // Petal/Attribute/SpawnManaCost, "Spawn Cost: X mana".
    if (stats.petManaCost > 0.0) {
        // A rolled squad (the magic wand) pays for each pet it rolls.
        const bool perPet = config.petMobRandom && !(config.petLifetimeMillis > 0.0);
        const std::string label =
            colourMarkup(perPet ? "Spawn Cost (per pet):" : "Spawn Cost:", kStatGeneric) + " ";
        const std::string unit = " " + colourMarkup("mana", kStatMana);
        TooltipLine summon{label + abbreviate(stats.petManaCost) + unit, 12.0};
        summon.alpha = 0.56;
        summon.markup = true;
        summon.altText = label + exactNumber(stats.petManaCost) + unit;
        lines.push_back(summon);
    }
    // The badge already shows an egg's hatch time; a timed summoner (the magic
    // stick) also gets it spelled out beside its lifetime.
    if (config.hatchesPets() && config.petSummonIntervalScale != 1.0 &&
        config.petLifetimeMillis > 0.0) {
        TooltipLine every{
            "Spawn Time: " +
                exactNumber(std::round(stats.reloadMillis * config.petSummonIntervalScale / 100.0) /
                            10.0) +
                "s",
            12.0};
        every.alpha = 0.56;
        every.labelColor = kStatDuration;
        lines.push_back(every);
    }
    if (config.petLifetimeMillis > 0.0) {
        TooltipLine span{"Summon Lifetime: " + exactNumber(config.petLifetimeMillis / 1000.0) + "s",
                         12.0};
        span.alpha = 0.56;
        span.labelColor = kStatDuration;
        lines.push_back(span);
    }
    if (stats.maxMana > 0.0) {
        TooltipLine pool{"Max Mana: +" + abbreviate(stats.maxMana), 12.0};
        pool.alpha = 0.56;
        pool.labelColor = kStatMana;
        pool.altText = "Max Mana: +" + exactNumber(stats.maxMana);
        lines.push_back(pool);
    }
    if (stats.mana > 0.0) {
        TooltipLine burst{"Mana Restored: " + abbreviate(stats.mana), 12.0};
        burst.alpha = 0.56;
        burst.labelColor = kStatMana;
        burst.altText = "Mana Restored: " + exactNumber(stats.mana);
        lines.push_back(burst);
    }
    if (stats.passiveManaPerSecond > 0.0) {
        TooltipLine regen{"Mana/s: " + abbreviate(stats.passiveManaPerSecond), 12.0};
        regen.alpha = 0.56;
        regen.labelColor = kStatMana;
        regen.altText = "Mana/s: " + exactNumber(stats.passiveManaPerSecond);
        lines.push_back(regen);
    }

    if (config.id == kMagicEyePetalId) {
        const double coefficient = magicEyeDamagePerMana(rarity) * skills.effectScale(SkillId::Damage);
        TooltipLine power{"Damage / mana: " + oneDecimal(coefficient), 12.0};
        power.alpha = 0.56;
        power.labelColor = kStatLightning;
        power.altText = "Damage / mana: " + exactNumber(coefficient);
        lines.push_back(power);
        TooltipLine cost{"Mana cost: 50% of current mana", 12.0};
        cost.alpha = 0.56;
        cost.labelColor = kStatMana;
        lines.push_back(cost);
        TooltipLine targets{"Lightning targets: 7", 12.0};
        targets.alpha = 0.56;
        targets.labelColor = kStatLightning;
        lines.push_back(targets);
    }

    // Everything else a petal changes about the flower or what it touches,
    // each as the number it actually is at this tier. The description says
    // WHAT a petal does; these say how much, which is the whole of what a
    // player comparing two tiers of it needs. One line per stat, only when
    // the petal moves it, in the stat's own colour.
    {
        // Get the stat line.
        // Callback time O(bytes), space O(bytes) (amortized).
        const auto statLine = [&](const std::string& body, std::uint32_t colour,
                                  const std::string& alt = std::string()) {
            TooltipLine line{body, 12.0};
            line.alpha = 0.56;
            line.labelColor = colour;
            if (!alt.empty()) line.altText = alt;
            lines.push_back(line);
        };
        // A multiplier as the change it makes: 1.25 is "+25%", 0.8 "-20%".
        // Show the modifier as a percentage.
        // Callback time O(bytes), space O(bytes).
        const auto change = [](double factor) {
            const double percent = (factor - 1.0) * 100.0;
            char buffer[32];
            std::snprintf(buffer, sizeof buffer, "%s%g%%", percent >= 0.0 ? "+" : "-",
                          std::round(std::fabs(percent) * 10.0) / 10.0);
            return std::string(buffer);
        };
        const PetalModifiers& mods = stats.modifiers;
        // As health, not as a factor: what this flower, at its level and with
        // its Flower Health talent, actually gains from wearing it. The relic
        // states its own share above.
        if (mods.maxHealth != 1.0 && !petalSharesFlowerDamage(config)) {
            const double extra = flowerHealth * (mods.maxHealth - 1.0);
            const std::string sign = extra >= 0.0 ? "+" : "-";
            statLine("Extra Health: " + sign + abbreviate(std::fabs(extra)), kStatHealth,
                     "Extra Health: " + sign + exactNumber(std::fabs(extra)));
        }
        if (mods.speed != 1.0) statLine("Movement Speed: " + change(mods.speed), kStatGeneric);
        if (mods.damage != 1.0) statLine("Damage: " + change(mods.damage), kStatDamage);
        if (mods.playerRadius != 1.0) {
            statLine("Flower Size: " + change(mods.playerRadius), kStatGeneric);
        }
        if (mods.rotationSpeed != 1.0) {
            statLine("Rotation Speed: " + change(mods.rotationSpeed), kStatGeneric);
        }
        if (mods.aggroRange != 1.0) {
            statLine("Mob Aggro Range: " + change(mods.aggroRange), kStatGeneric);
        }
        if (mods.aggroRadius > 0.0) {
            statLine("Mob Aggro Radius: +" + abbreviate(mods.aggroRadius), kStatGeneric);
        }
        if (mods.attackRange > 0.0) {
            statLine("Attack Range: +" + abbreviate(mods.attackRange), kStatGeneric);
        }
        if (mods.luck > 0.0) statLine("Luck: +" + fineNumber(mods.luck), kStatGeneric);
        if (mods.magnetism > 0.0) {
            statLine("Pickup Range: +" + abbreviate(mods.magnetism), kStatGeneric);
        }
        if (mods.petalAttractionRadius > 0.0) {
            statLine("Attraction Range: +" + abbreviate(mods.petalAttractionRadius), kStatGeneric);
        }
        // Vision: how many times as much world the bar shows with it on, the
        // same figure the camera applies (petalCameraZoom).
        const double zoom = petalCameraZoom(content(), petalIndex, rarity);
        if (zoom > 0.0 && zoom < 1.0) {
            char buffer[32];
            std::snprintf(buffer, sizeof buffer, "x%g", std::round(100.0 / zoom) / 100.0);
            statLine("Vision: " + std::string(buffer), kStatGeneric);
        }
        if (stats.armorPerStack > 0.0) {
            statLine("Armor per Stack: " + abbreviate(stats.armorPerStack), kStatArmor,
                     "Armor per Stack: " + exactNumber(stats.armorPerStack));
        }
        if (stats.shield > 0.0) {
            statLine("Shield: " + abbreviate(stats.shield), kStatHealth,
                     "Shield: " + exactNumber(stats.shield));
        }
        // Get the seconds.
        // Callback time O(bytes), space O(bytes).
        const auto seconds = [](double millis) {
            char buffer[32];
            std::snprintf(buffer, sizeof buffer, "%gs", std::round(millis / 100.0) / 10.0);
            return std::string(buffer);
        };
        if (stats.noHealDurationMillis > 0.0) {
            statLine("Heal Block: " + seconds(stats.noHealDurationMillis), kStatDanger);
        }
        if (stats.slowFactor < 1.0 && stats.slowDurationMillis > 0.0) {
            statLine("Slow: " + change(stats.slowFactor) + " for " + seconds(stats.slowDurationMillis),
                     kStatDuration);
        }
        if (stats.spongeDamageDurationMillis > 0.0) {
            statLine("Damage Spread: " + seconds(stats.spongeDamageDurationMillis), kStatDuration);
        }
        if (stats.webRadius > 0.0) {
            statLine("Web Radius: " + abbreviate(stats.webRadius), kStatGeneric);
        }
        if (config.passiveHealRadius > 0.0 && stats.passiveHealPerSecond > 0.0) {
            statLine("Heal Radius: " + abbreviate(config.passiveHealRadius), kStatHeal);
        }
        // Only where the petal sets its own: every petal shoves a little, and
        // a line on every card saying so would bury the ones built for it.
        static const double kDefaultKnockback = PetalConfig{}.knockback;
        if (stats.knockback > 0.0 && config.knockback != kDefaultKnockback) {
            statLine("Knockback: " + fineNumber(stats.knockback), kStatGeneric);
        }
    }

    // What the petals whose effect is code rather than a stat actually do:
    // their strikes, blasts, self-costs, volleys and summons, at this tier,
    // from the same figures PetalSystem runs on (petal_effects.h).
    {
        // Get the effect line.
        // Callback time O(bytes), space O(bytes) (amortized).
        const auto effectLine = [&](const std::string& body, std::uint32_t colour,
                                    const std::string& alt = std::string()) {
            TooltipLine line{body, 12.0};
            line.alpha = 0.56;
            line.labelColor = colour;
            if (!alt.empty()) line.altText = alt;
            lines.push_back(line);
        };
        const double strength = petalStrengthScale(rarity);
        const double reach = adminReachScale(rarity);
        // Get the seconds.
        // Callback time O(bytes), space O(bytes).
        const auto secs = [](double millis) {
            char buffer[32];
            std::snprintf(buffer, sizeof buffer, "%gs", std::round(millis / 100.0) / 10.0);
            return std::string(buffer);
        };

        if (config.id == "bomb" || config.id == "explosive") {
            const double base = config.elementalDamage ? stats.damage : kBombBlastDamage * strength;
            if (typed) {
                addElementalDamage(base, " per blast");
            } else {
                const double blast = std::round(base * talentDamage);
                effectLine("Blast Damage: " + abbreviate(blast), kStatDamage,
                           "Blast Damage: " + exactNumber(blast));
            }
            effectLine("Blast Radius: " + abbreviate(stats.size * reach * kExplosionRadiusPerSize),
                       kStatGeneric);
        }
        if (config.id == "battery") {
            const double base = stats.damage > 0.0 ? stats.damage : kLightningFallbackDamage * strength;
            const double strike = config.elementalDamage ? stats.damage : base * kBatteryStrikeScale;
            if (typed) {
                addElementalDamage(strike, " per discharge");
            } else {
                effectLine("Lightning: " + abbreviate(strike * talentDamage), kStatLightning,
                           "Lightning: " + exactNumber(strike * talentDamage));
            }
            effectLine("Charges: " + std::to_string(kBatteryCharges), kStatGeneric);
        }
        if (config.id == "capacitor") {
            const double base = config.elementalDamage ? stats.damage : kCapacitorMaxCharge * strength;
            if (typed) {
                addElementalDamage(base, " max per discharge");
            } else {
                const double strike = std::round(base * talentDamage);
                effectLine("Lightning: up to " + abbreviate(strike), kStatLightning,
                           "Lightning: up to " + exactNumber(strike));
            }
        }
        if (config.id == "raindrop") {
            const double radius =
                (kRaindropAuraBaseRadius + ladderIndex(rarity) * kRaindropAuraRadiusPerRarity) * reach;
            effectLine("Aura: every " + secs(kRaindropAuraDamageIntervalMillis) + ", radius " +
                           abbreviate(radius),
                       kStatGeneric);
        }
        if (config.radiation.present) {
            const double interval =
                config.radiation.intervalMillis * (rarity == Rarity::Admin ? 0.5 : 1.0);
            effectLine("Pulse: every " + secs(interval) + ", radius " +
                           abbreviate(config.radiation.radius * reach),
                       kStatGeneric);
            const double bite = pieceDamage * config.radiation.selfPoisonScale;
            if (rarity != Rarity::Admin && bite > 0.0 && config.radiation.poisonDurationMillis > 0.0) {
                effectLine("Self Poison: " + fineNumber(bite) + "/s for " +
                               secs(config.radiation.poisonDurationMillis),
                           kStatDanger);
            }
        }
        if (config.id == "blood_leaf") {
            const double base =
                config.elementalDamage ? stats.damage : kBloodLeafBlastDamage * strength;
            if (typed) {
                addElementalDamage(base, " per blast");
                effectLine("Blast Radius: " + abbreviate(stats.size * reach * kExplosionRadiusPerSize),
                           kStatGeneric);
            } else {
                const double blast = std::round(base * talentDamage);
                effectLine("Explosion: " + abbreviate(blast) + ", radius " +
                               abbreviate(stats.size * reach * kExplosionRadiusPerSize),
                           kStatDamage);
            }
            if (rarity != Rarity::Admin) {
                const double cost = std::pow(std::sqrt(3.0), ladderIndex(rarity)) *
                                    skills.effectScale(SkillId::Healing) * kBehaviourHealScale;
                effectLine("Self Damage: " + oneDecimal(cost), kStatDanger);
            }
        }
        if (config.id == "blood_stinger" && rarity != Rarity::Admin) {
            effectLine("Self Damage: " + abbreviate(kBloodStingerSelfDamage * strength), kStatDanger);
        }
        if (stats.webRadius > 0.0) {
            const double slow = rarity == Rarity::Admin ? kAdminWebSlowFactor : kWebSlowFactor;
            effectLine("Web Slow: -" + exactNumber((1.0 - slow) * 100.0) + "% for " +
                           secs(kWebLifetimeSeconds * 1000.0 * reach),
                       kStatDuration);
        }
        if (stats.damageIntervalMillis > 0.0) {
            effectLine("Hit Interval: " + secs(stats.damageIntervalMillis), kStatGeneric);
        }
        if (stats.attractionForce > 0.0) {
            effectLine("Attraction Force: " + abbreviate(stats.attractionForce), kStatGeneric);
        }
        if (petalDividesMobs(config)) {
            effectLine(std::string("Divides: ") + rarityLabel(rarity) + " mobs and below into " +
                           std::to_string(dividerPieces(rarity)),
                       kStatGeneric);
        }
        if (config.unshotDamage < 1.0) {
            effectLine(config.unshotDamage <= 0.0
                           ? std::string("No damage until shot")
                           : "Damage before shot: " + exactNumber(config.unshotDamage * 100.0) + "%",
                       kStatGeneric);
        }
        if (config.maxEquipped > 0) {
            effectLine("Limit: " + std::to_string(config.maxEquipped) + " per build", kStatGeneric);
        }
        if (config.projectile.present) {
            const int shots = rarity == Rarity::Admin
                                  ? std::min(32, std::max(1, config.projectile.count) * 3)
                                  : std::max(1, config.projectile.count);
            if (shots > 1) effectLine("Shots: " + std::to_string(shots), kStatGeneric);
            if (config.projectile.summonMax > 0) {
                effectLine("Max Summons: " + std::to_string(config.projectile.summonMax), kStatGeneric);
            }
        }

        // Summons: what comes out, how many, and how hard. A pet climbs the
        // PETAL ladder from its mob's base (PetalSystem::hatchPetBody), at the
        // petal's tier -- an apex one is three eternal pets instead.
        // Update the pet lines.
        // Callback time O(bytes), space O(bytes).
        const auto petLines = [&](std::uint16_t mobIndex, int count, bool scaled) {
            if (mobIndex == kInvalidIndex) return;
            const MobConfig& mob = content().mob(mobIndex);
            const bool apex = ladderRarity(rarity) == Rarity::Apex;
            const Rarity petTier = apex ? Rarity::Eternal : rarity;
            // A squad hatches three at apex (an egg five, a universal egg ten)
            // and three times over at Admin; the flower's crack is always its
            // fixed three.
            const int multiple = scaled ? (apex ? apexPetCountFor(config.id, rarity) : 1) *
                                              (rarity == Rarity::Admin ? 3 : 1)
                                        : 1;
            effectLine("Pets: " + std::to_string(count * multiple + (scaled ? stats.extraPets : 0)) +
                           "x " + rarityLabel(petTier) + " " + mob.name,
                       kStatGeneric);
            const double ladder = petalStatScale(petTier) * strengthBoost(rarity);
            const double hp =
                mob.health * ladder * mob.petHealthScale * skills.healthScale(SkillId::PetHealth);
            // The summoning petal's own scale on top (PetalConfig::petDamageScale).
            const double bite = mob.damage * ladder * mob.petDamageScale * config.petDamageScale;
            effectLine("Pet HP: " + abbreviate(hp), kStatHealth, "Pet HP: " + exactNumber(hp));
            effectLine("Pet Damage: " + abbreviate(bite), kStatDamage,
                       "Pet Damage: " + exactNumber(bite));
        };
        if (config.petMobRandom) {
            const bool apex = ladderRarity(rarity) == Rarity::Apex;
            const int multiple =
                (apex ? apexPetCountFor(config.id, rarity) : 1) * (rarity == Rarity::Admin ? 3 : 1);
            const int least = std::max(0, config.petCount);
            effectLine(
                "Pets: " + std::to_string(least * multiple + stats.extraPets) + "-" +
                    std::to_string(std::max(least, config.petCountMax) * multiple + stats.extraPets) +
                    " random",
                kStatGeneric);
        } else if (config.petMobIndex != kInvalidIndex) {
            petLines(config.petMobIndex, std::max(0, config.petCount), true);
        }
        if (config.id == "flower") {
            petLines(content().mobIndex(kFlowerPetMobId), kFlowerPetCount, false);
            effectLine("Corrupt Chance: " + exactNumber(kFlowerCorruptChance * 100.0) + "%",
                       kStatDanger);
        }
    }

    // Only the cutters have one, and theirs moves with rarity, so the number
    // has to be on the card -- the description alone cannot say how much.
    if (stats.bodyDamage > 0.0) {
        const double body = std::round(stats.bodyDamage);
        TooltipLine slam{"Body Damage: +" + abbreviate(body), 12.0};
        slam.alpha = 0.56;
        slam.labelColor = kStatDamage;
        slam.altText = "Body Damage: +" + exactNumber(body);
        lines.push_back(slam);
    }
    if (lines.size() > firstStat) lines[firstStat].gapBefore = statGap;
    return lines;
}

} // namespace

// Get the preferred width.
// Time O(1), space O(1).
double InventoryPanel::preferredWidth() {
    // Five cells, their gaps, and the two unequal margins. The panel is sized
    // to the grid rather than the grid fitted to the panel, so a change to the
    // cell size moves the card's edge instead of crowding its contents.
    return kColumns * kCellSize + (kColumns - 1) * kCellGap + kGridPadding + kGridGutter;
}

// Reset the inventory panel.
// Time O(1), space O(1).
void InventoryPanel::reset() {
    // Only the hover and the field's focus. Scroll position, search text and
    // Stack mode all survive a close and reopen in the browser -- the panel is
    // a window onto the account, not a wizard that starts over.
    searchField_.blur();
}

// Render the inventory panel.
// Time O(n^2 + T), space O(bytes + S).
bool InventoryPanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    const Profile& profile = ctx.net.profile();
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();
    const bool altHeld = ctx.window.keyDown(Key::LeftAlt) || ctx.window.keyDown(Key::RightAlt);
    // The grid's own span, and its centre. Not the panel's: the scroll thumb
    // takes a strip off the right, so the cells -- and the tier headings and
    // rules that introduce them -- sit slightly left of the card's middle.
    const double gridLeft = panel.x + kGridPadding;
    const double gridRight = panel.right() - kGridGutter;
    const double centre = (gridLeft + gridRight) * 0.5;

    panelCard(canvas, panel, kInventorySkin);
    panelTitle(canvas, panel, "Inventory", "Drag a petal to equip it");

    // --- header controls ---------------------------------------------------
    const Rect closeRect = closeButtonRect(panel);
    const Rect toggleBoxRect{panel.x + kControlsPad,
                             panel.y + kControlsY + (kControlsHeight - kToggleBoxSize) * 0.5,
                             kToggleBoxSize, kToggleBoxSize};
    const Rect toggleHit{panel.x + kControlsPad, panel.y + kControlsY, kToggleHitWidth,
                         kControlsHeight};
    const double searchX = panel.x + kControlsPad + kToggleHitWidth;
    const Rect searchRect{searchX, panel.y + kControlsY,
                          std::max(60.0, panel.right() - kControlsRightPad - searchX), kControlsHeight};

    // Eased rather than snapped: the toggle is the only animated control on
    // the panel and a hard flip reads as a redraw glitch. The rate matches the
    // browser's per-frame quarter-of-the-gap at 60fps.
    const double target = stacked_ ? 1.0 : 0.0;
    easeToward(stackLerp_, target, kStackToggleEaseSeconds);
    if (std::fabs(stackLerp_ - target) < 0.01) stackLerp_ = target;

    toggleBox(canvas, toggleBoxRect, stackLerp_);
    TextStyle toggleLabel;
    toggleLabel.size = kToggleLabelSize;
    toggleLabel.roundJoin = true;
    text(canvas, "Stack", toggleBoxRect.right() + 5.0, toggleBoxRect.y + kToggleBoxSize * 0.5 + 1.0,
         toggleLabel);

    // No placeholder: the browser's field is a bare white box until it is typed
    // into, and a grey "Search" there reads as a value the filter is applying.
    inputField(canvas, searchRect, search_, "", searchField_.focused, ctx.timeSeconds, &searchField_);
    panelClose(canvas, closeRect, closeRect.contains(mouse));

    // --- content -----------------------------------------------------------
    const Rect view{panel.x + kMenuBorder, panel.y + kHeaderHeight, panel.w - kMenuBorder * 2,
                    std::max(0.0, panel.bottom() - (panel.y + kHeaderHeight) - kMenuBorder)};
    const double visibleH = std::max(0.0, panel.bottom() - (panel.y + kHeaderHeight) - kViewBottomPad);
    const double innerWidth = panel.w - kGridPadding - kGridGutter;
    // Leading and trailing whitespace is dropped before matching: the browser
    // trims the field's value, so a stray space must not filter the grid
    // empty. The shared trim takes spaces, tabs, CRs and LFs, which is every
    // blank this field can hold -- editText lets no other control byte into a
    // single-line field.
    const Grid grid =
        buildGrid(profile, ctx.settings, innerWidth, stacked_, trimmed(lowerCase(search_)));

    scroll_.contentHeight = grid.contentHeight;
    scroll_.viewHeight = visibleH;
    // The browser's wheel listener is on the whole canvas, so the title and the
    // controls row scroll the grid too.
    if (panel.contains(mouse)) scroll_.offset -= ctx.wheel() * kWheelStep;
    // A finger drags the grid itself, not the header: the search field and
    // the toggle keep answering the moment they are touched.
    scroll_.offset -= touchScroll(ctx.window, view, scroll_.maxOffset() > 0);
    scroll_.offset = clamp(scroll_.offset, 0.0, scroll_.maxOffset());

    const double originX = panel.x;
    const double originY = view.y - scroll_.offset;
    const double viewBottom = view.y + visibleH;

    // The browser rejects the header strip and then tests every laid-out cell,
    // including one the cull below will not paint, so the hit test is its own
    // pass rather than a side effect of drawing.
    int hovered = -1;
    Rect hoveredRect{};
    if (panel.contains(mouse) && mouse.y >= view.y) {
        for (std::size_t i = 0; i < grid.cells.size(); ++i) {
            const Cell& cell = grid.cells[i];
            const Rect rect{originX + cell.rect.x, originY + cell.rect.y, cell.rect.w, cell.rect.h};
            if (!rect.contains(mouse)) continue;
            hovered = static_cast<int>(i);
            hoveredRect = rect;
            break;
        }
    }
    hoveredPetal_ = hovered >= 0 ? grid.cells[static_cast<std::size_t>(hovered)].petalIndex : kNoPetal;

    canvas.save();
    canvas.beginPath();
    canvas.rect(static_cast<float>(view.x), static_cast<float>(view.y), static_cast<float>(view.w),
                static_cast<float>(view.h));
    canvas.clip();

    for (const Section& section : grid.sections) {
        const double labelY = originY + section.labelY;
        if (labelY < view.y - kLabelHeight || labelY >= viewBottom) continue;

        TextStyle label;
        label.size = kSectionLabelSize;
        label.align = Align::Centre;
        label.baseline = Baseline::Bottom;
        label.fill = rarityColor(section.rarity);
        // "Eternal (376)" while ALT is held: how many the tier holds among
        // the petals the search shows. Otherwise just the tier's name.
        std::string caption = rarityLabel(section.rarity);
        if (altHeld) caption += " (" + withSeparators(section.total) + ")";

        // The heading's outline is 60% black, not solid -- solid reads a whole
        // weight heavier. TextStyle carries no stroke alpha, so the outlined
        // text goes down once under a global alpha and the fill is then laid
        // over it opaque, which leaves exactly the browser's two layers.
        canvas.setGlobalAlpha(0.6f);
        text(canvas, caption, centre, labelY, label);
        canvas.setGlobalAlpha(1.0f);
        label.strokeWidth = 0.0;
        text(canvas, caption, centre, labelY, label);

        // Rules out to the grid's own edges, stopping clear of the text. They
        // are what makes a tier read as a section rather than a stray heading,
        // and running them to the GRID rather than to the panel is what keeps
        // the heading centred over the cells it introduces.
        const double half = measure(caption, label.size) * 0.5;
        const double ruleY = labelY - 6.0;
        setStroke(canvas, kInventorySkin.accent);
        canvas.setLineWidth(static_cast<float>(kRuleWidth));
        canvas.setLineCap("round");
        if (centre - half - kRuleGap > gridLeft) {
            canvas.beginPath();
            canvas.moveTo(static_cast<float>(gridLeft), static_cast<float>(ruleY));
            canvas.lineTo(static_cast<float>(centre - half - kRuleGap), static_cast<float>(ruleY));
            canvas.moveTo(static_cast<float>(centre + half + kRuleGap), static_cast<float>(ruleY));
            canvas.lineTo(static_cast<float>(gridRight), static_cast<float>(ruleY));
            canvas.stroke();
        }
        canvas.setLineCap("butt");
    }

    for (std::size_t i = 0; i < grid.cells.size(); ++i) {
        const Cell& cell = grid.cells[i];
        const Rect rect{originX + cell.rect.x, originY + cell.rect.y, cell.rect.w, cell.rect.h};
        if (rect.bottom() <= view.y || rect.y >= viewBottom) continue;

        ItemTile tile;
        tile.petalIndex = cell.petalIndex;
        tile.rarity = cell.rarity;
        // The badge is how many the ACCOUNT owns; the cluster the tile draws is
        // how many one equipped slot spawns. Two different counts, deliberately.
        tile.badge = cell.count > 1 ? ("x" + stackCountText(cell.count)) : std::string();
        // No hover wash: the pointer turning into a hand is what says a cell
        // can be picked up (below), and the tile itself stays its own colour.
        tile.timeSeconds = ctx.timeSeconds;
        // Its tooltip is named below, from the hover the grid worked out.
        tile.tooltip = false;
        drawItemTile(canvas, ctx.sprites, rect, tile);
        // A gold star in the free top-left corner marks a favourite; the count
        // badge holds the top-right one.
        if (ctx.settings.isFavoritePetal(content().petal(cell.petalIndex).id)) {
            const Vec2 at{rect.x + kFavoriteStarInset, rect.y + kFavoriteStarInset};
            fillStar(canvas, at, kFavoriteStarRadius + 1.5, kInk);
            fillStar(canvas, at, kFavoriteStarRadius, kFavoriteStar);
        }
    }
    canvas.restore();

    scrollThumb(canvas, panel, view.y, visibleH, grid.contentHeight, scroll_.offset);

    // --- tooltip -----------------------------------------------------------
    // The cell under the pointer, handed to the shared petal tooltip (see
    // petal_hover.h), which paints it after the dwell at the end of the frame
    // as it does for every other surface. Named here rather than left to the
    // tile, because `hovered` already knows what the clip and the scroll
    // allow: a cell scrolled half out of the view answers only for its
    // visible half.
    if (hovered >= 0) {
        const Cell& cell = grid.cells[static_cast<std::size_t>(hovered)];
        notePetalHoverAt(hoveredRect, cell.petalIndex, cell.rarity);
    }

    // --- input -------------------------------------------------------------
    // The field's pointer handling runs unless Close or Stack is taking this
    // press: neither of those disturbs the caret in the browser, and blurring
    // on them would lose a half-typed filter to a stray click on the toggle.
    const Rect closeHit = closeButtonHit(panel, ctx.window);
    if (!(ctx.pressed() && (closeHit.contains(mouse) || toggleHit.contains(mouse)))) {
        trackTextMouse(ctx.window, searchField_, searchRect,
                       inputFieldRun(searchRect, search_, searchField_), search_, ctx.timeSeconds);
    }
    if (searchField_.focused) {
        ctx.wantsText = true;
        TextEditOptions typing;
        typing.maxBytes = kSearchLimit;
        editText(ctx.window, search_, searchField_, ctx.timeSeconds, typing);
        if (ctx.window.keyPressed(Key::Enter) || ctx.window.keyPressed(Key::Escape)) {
            searchField_.blur();
        }
    }
    if (searchRect.contains(mouse)) ctx.window.setCursorShape(CursorShape::Text);
    // Held through a press as well: a drag starts on the press, and the hand
    // flipping back to an arrow the moment a petal is picked up reads as lost.
    if (hovered >= 0) ctx.window.setCursorShape(CursorShape::Hand);

    if (ctx.pressed()) {
        // Close and Stack act on PRESS, as the browser's mousedown handler
        // does. Both also swallow the press rather than letting it reach the
        // field or a cell, and neither disturbs the search focus -- the
        // browser's preventDefault leaves the input focused where it was.
        if (closeHit.contains(mouse)) return false;
        if (toggleHit.contains(mouse)) {
            // Scroll survives the flip: it is re-clamped against the new
            // content height on the next frame, which is all the browser does.
            stacked_ = !stacked_;
            return true;
        }
        // The field answered for its own press above.
        if (searchRect.contains(mouse)) return true;
        if (hovered >= 0 && !ctx.drag.active()) {
            const Cell& cell = grid.cells[static_cast<std::size_t>(hovered)];
            ctx.drag.source = DragState::Source::Inventory;
            ctx.drag.petalIndex = cell.petalIndex;
            ctx.drag.rarity = cell.rarity;
            ctx.drag.slot = -1;
        }
    }

    if (ctx.released() && hovered >= 0 && ctx.drag.source == DragState::Source::Inventory &&
        ctx.drag.petalIndex == grid.cells[static_cast<std::size_t>(hovered)].petalIndex &&
        ctx.drag.rarity == grid.cells[static_cast<std::size_t>(hovered)].rarity) {
        // Released on the cell it was picked up from: a click, not a drag.
        // Equip it into the first free slot, which is what a player wants nine
        // times out of ten and saves the trip to the bar.
        for (std::size_t slot = 0; slot < kLoadoutSlots; ++slot) {
            if (slot < profile.loadout.size() && !profile.loadout[slot].empty()) continue;
            ctx.net.setLoadoutSlot(static_cast<int>(slot), ctx.drag.petalIndex, ctx.drag.rarity);
            break;
        }
        ctx.drag.clear();
    }
    return true;
}

namespace ui {

// Get the petal tooltip.
// Time O(bytes), space O(bytes).
std::vector<TooltipLine> petalTooltip(std::uint16_t petalIndex, Rarity rarity, const SkillSet& skills,
                                      const ReloadScale& reloadScale, double flowerHealth) {
    return petalTooltipLines(petalIndex, rarity, skills, reloadScale, flowerHealth);
}

} // namespace ui

} // namespace flix
