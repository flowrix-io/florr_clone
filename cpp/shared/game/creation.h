#pragma once
// A Petal or Mob design from the skin studio, as game content.
//
// The studio draws a petal or a mob with the very shapes it draws a skin
// with, and gives it a few numbers (CreationStats, skin_format.h). This is
// what turns the two into the entry data/petals.json or data/mobs.json would
// hold for it -- the picture as an inline SVG `image`, the numbers under the
// keys the loader reads, and everything the loader insists on (a petal's
// `price`, a mob's `xp` table) derived from them. So an exported design pastes
// straight into the file, and is the same thing the offline page adds to its
// own game.
//
// Render-free, so the server, the offline page and the tests can all use it.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <string>
#include <vector>

#include "shared/core/json.h"
#include "shared/game/skin_format.h"

namespace flix {

/// The key a design is filed under: its name lower-cased, every run of
/// anything but a letter or a digit one underscore, none at either end.
/// "Big Rock!" is `big_rock`. "" when nothing is left.
/// Get the creation ID.
/// Time O(bytes), space O(bytes).
std::string creationId(const std::string& name);

/// The shapes as one standalone SVG document, drawn exactly as
/// renderSkinShapes draws them. Its viewBox is the studio board's body circle
/// (radius 25, centred), so the dashed circle on the board is the petal's or
/// the mob's body in the game: the sprite cache fits the viewBox to it.
/// Get the creation SVG.
/// Time O(shapes + bytes + T), space O(bytes + S) (including num() and appendShape()).
std::string creationSvg(const std::vector<SkinShape>& shapes);

/// The colour content tools and tooltips read for it: the first shape's
/// fill, or its outline, or white.
/// Get the creation color.
/// Time O(shapes * bytes), space O(bytes).
std::string creationColor(const std::vector<SkinShape>& shapes);

/// The entry itself, without its key. `kind` must be Petal or Mob; `stats`
/// is sanitised for it here, so any caller's numbers come out in range.
/// Get the creation entry.
/// Time O(log fields + bytes + T), space O(bytes + S).
Json creationEntry(SkinKind kind, const std::string& name, const std::vector<SkinShape>& shapes,
                   const CreationStats& stats);

/// A mob design's drop rows as the data/mob_drops.json entry they would be:
/// `{"drops": [{"type": "petal", "itemType": id, "rarity": "common",
/// "probability": chance, ...}]}`, or null for a design with none.
/// Get the creation drop entry.
/// Time O(drops + log fields + T), space O(S).
Json creationDropEntry(const CreationStats& stats);

/// The skin studio's JSON editor (its Stats view's JSON button): the entry
/// creationEntry() makes, less the picture (the board), the name (the footer)
/// and a petal's price (derived), indented.
/// Format the creation editor text.
/// Time O(T), space O(S) (including dump() and editorEntry()).
std::string creationEditorText(SkinKind kind, const std::string& name,
                               const std::vector<SkinShape>& shapes, const CreationStats& stats);

/// Reads that editor's text back into `stats`. The keys the studio's own
/// fields hold (damage, health, size, a petal's cooldown and count, a mob's
/// speed, xp, groups and passive/neutral/hostile ai_type, the description)
/// go to those fields; every other key is the design's own (`entry`),
/// through sanitizeCreationEntry -- less the ones the studio derives, as it
/// would write them now or as the text showed them when written from
/// `shownFrom` (the stats creationEditorText was given), so a derived key
/// nobody touched follows the numbers. `notes` says what was ignored,
/// dropped or capped. False, with `error`, for text that is not one JSON
/// object -- `stats` is then untouched.
/// Apply the creation editor text.
/// Time O(n^2 + T), space O(bytes + S) (amortized).
bool applyCreationEditorText(SkinKind kind, const std::string& name,
                             const std::vector<SkinShape>& shapes, const std::string& text,
                             const CreationStats& shownFrom, CreationStats& stats,
                             std::vector<std::string>& notes, std::string& error);

/// The Drops view's JSON: `{"drops": [...]}`, each row as mob_drops.json
/// writes one.
/// Format the creation drops editor text.
/// Time O(drops + log fields + T), space O(S) (including dropRow() and dump()).
std::string creationDropsEditorText(const CreationStats& stats);

/// Reads it back into `stats.drops` (a bare array is taken too). A row with
/// no itemType or probability, or of another type, is skipped; the rest are
/// held to sanitizeCreationStats' rules. False, with `error`, for text that
/// is not JSON or holds no rows list.
/// Apply the creation drops editor text.
/// Time O(n^3 + T), space O(bytes + items + S) (amortized).
bool applyCreationDropsEditorText(const std::string& text, CreationStats& stats,
                                  std::vector<std::string>& notes, std::string& error);

/// The key the offline page's Add to game carries a mob design's
/// creationDropEntry under, inside its mobs.json entry: mergeCreations takes
/// it out again and files it in mob_drops.json.
inline constexpr const char* kCreationDropsKey = "studio_drops";

/// `"<id>": { ... }` -- what Export copies, ready to paste between two
/// entries of the file (a comma after the one before it is the paster's).
/// Format the creation export text.
/// Time O(log fields + bytes^2 + T), space O(bytes + S).
std::string creationExportText(SkinKind kind, const std::string& name,
                               const std::vector<SkinShape>& shapes, const CreationStats& stats);

/// Why `id` cannot be added to a game as a new `kind`, or "" when it can.
/// The loader reads meaning into some ids -- `<mob>_egg` is generated for
/// every mob, `<mob>_pet` is a summon, `magic_X` and `glitch_X` are an orb's
/// forms of X -- and a design called one of those would not be what it looks
/// like. Ids the game already has are checked by whoever holds the content.
/// Get the creation ID refusal.
/// Time O(bytes), space O(bytes).
std::string creationIdRefusal(SkinKind kind, const std::string& id);

/// What the offline page keeps of the designs added to its game: a document
/// `{"petals": {id: entry}, "mobs": {id: entry}}`.
struct CreationStore {
    Json petals = Json::object();
    Json mobs = Json::object();

    // Parse the creation store.
    // Time O(bytes * log fields), space O(bytes + depth).
    static CreationStore parse(const std::string& text);
    // Get the text.
    // Time O(bytes + nodes * log fields), space O(depth + bytes).
    std::string text() const;
    // Check whether the creation store is empty.
    // Time O(1), space O(1).
    bool empty() const { return petals.size() == 0 && mobs.size() == 0; }
};

/// Writes every stored design into `dataDir`'s petals.json and mobs.json, an
/// entry the shipped file already has being left as the file has it. A mob
/// entry's kCreationDropsKey goes into mob_drops.json instead, where the mob
/// has no table already. Run
/// before the content is loaded, so every table either half builds from it
/// counts the designs as it counts anything else. False, with `errorOut`, when
/// a file cannot be read, parsed or written; the files are then as they were.
/// Merge the creations.
/// Time O(n^2 + T), space O(nodes + bytes + S).
bool mergeCreations(const std::string& dataDir, const CreationStore& store, std::string& errorOut);

} // namespace flix
