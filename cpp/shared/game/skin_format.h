#pragma once
// The shared, render-free model for user-created player skins.
//
// A skin is DATA, not code: a short list of drawing primitives that a client
// turns into plain canvas calls. Nothing here draws, so the server links the
// very same validator the client trusts -- and it must, because a published
// skin ends up on EVERY player's screen. Untrusted input goes through
// sanitizeSkin() before it is stored or broadcast: shape types are
// whitelisted, every number is clamped, and a colour is accepted only as
// #rrggbb. The renderer never treats a skin string as anything but a fill or
// stroke style.
//
// Ported from src/skin_format.ts, limits included, so the skins the
// TypeScript build saved keep loading. The two builds shared a database while
// both ran, and a payload one accepted and the other rejected would have been
// a skin that rendered on half the players.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "shared/core/json.h"
#include "shared/game/rarity.h"
#include "shared/net/bytebuffer.h"

namespace flix {

inline constexpr int kMaxSkinShapes = 320;
inline constexpr std::size_t kMaxSkinNameLen = 24;
inline constexpr int kMaxPolyPoints = 16;
/// Per author, not per server: the catalog is shared, so one player cannot
/// fill it.
inline constexpr int kMaxSkinsPerUser = 64;
/// Per account. Favourites are only a bookmark list, but they ride every
/// sign-in's SkinCatalog and sit on the account's row in the file.
inline constexpr int kMaxFavoriteSkins = 256;

/// Local-space bound. The flower body radius is ~25, so 64 leaves room for a
/// skin that overhangs it without letting one cover the screen.
inline constexpr double kSkinCoordLimit = 64.0;
inline constexpr double kSkinRadiusLimit = 64.0;
inline constexpr double kMaxSkinStrokeWidth = 14.0;

enum class SkinShapeType : std::uint8_t { Circle, Ellipse, Rect, Polygon, Line, Curve };

/// How a shape's fill is painted: one colour, or `fill` running into `fill2`.
/// Linear runs along `gangle`; Radial runs from the shape's middle outwards.
enum class SkinGradient : std::uint8_t { None, Linear, Radial };
inline constexpr int kSkinGradientCount = 3;
// Get the skin gradient name.
// Time O(1), space O(1).
const char* skinGradientName(SkinGradient);
// Parse the skin gradient.
// Time O(1), space O(1).
bool parseSkinGradient(const std::string& word, SkinGradient& out);

/// One drawing primitive, in player-local space.
///
/// Colours stay strings because "" -- no fill, no outline -- is a distinct and
/// meaningful value that no packed RGB can carry, and because the studio's
/// text editor round-trips them verbatim.
struct SkinShape {
    SkinShapeType t = SkinShapeType::Circle;
    double x = 0, y = 0;
    double r = 0, rx = 0, ry = 0;
    double x2 = 0, y2 = 0;
    double cx1 = 0, cy1 = 0, cx2 = 0, cy2 = 0;
    std::vector<double> points; ///< polygon: flat [x0,y0,x1,y1,...]
    double rot = 0;             ///< degrees
    std::string fill;
    std::string stroke;
    double sw = 0;
    /// A gradient fill. Only meaningful with both colours set; sanitizing
    /// turns a gradient with either one missing back into a solid fill.
    SkinGradient grad = SkinGradient::None;
    std::string fill2;
    double gangle = 0; ///< degrees, Linear only: the direction fill -> fill2
};

/// The colour halfway along a gradient, as #rrggbb: what a solid-colour
/// reader (an SVG export, the likeness check) paints a gradient as.
/// Get the skin gradient mid.
/// Time O(bytes), space O(bytes).
std::string skinGradientMid(const SkinShape& s);

/// What a catalogue entry is a picture OF. The studio draws all three with the
/// same shapes; only a Skin can be worn. A Petal or a Mob is a design for new
/// content: it carries CreationStats beside its picture, exports as a
/// petals.json / mobs.json entry (shared/game/creation.h), and in the offline
/// page can be added to that page's own game. Online it is only shown.
enum class SkinKind : std::uint8_t { Skin, Petal, Mob };
inline constexpr int kSkinKindCount = 3;

/// "skin", "petal", "mob": the database's spelling, and the word a message
/// to the author uses.
/// Get the skin kind name.
/// Time O(1), space O(1).
const char* skinKindName(SkinKind);
// Parse the skin kind.
// Time O(1), space O(1).
bool parseSkinKind(const std::string& word, SkinKind& out);

/// How a designed mob behaves -- the three `ai_type`s worth offering a
/// designer. The others (sandstorm, stationary) are content's own business.
enum class CreationAi : std::uint8_t { Passive, Neutral, Hostile };
// Get the creation AI name.
// Time O(1), space O(1).
const char* creationAiName(CreationAi);

inline constexpr std::size_t kMaxCreationDescriptionLen = 120;
/// A mob group's id, as mobs.json spells them ("garden", "ant_hell").
inline constexpr std::size_t kMaxCreationGroupLen = 32;

/// How many drop rows a mob design may list, and the id length one may name.
inline constexpr int kMaxCreationDrops = 8;
inline constexpr std::size_t kMaxCreationDropIdLen = 64;

/// The most copies one drop row may hand out per kill (its maxQuantity).
inline constexpr int kMaxCreationDropQuantity = 10;

/// One row of a mob design's drop table: a data/mob_drops.json row, field for
/// field, and graded exactly as one (DropTables). The Drops view sets the
/// petal and the chance; its JSON editor the rest. Untrusted like everything
/// else: the id is cut to printable ASCII, the chance clamped to 0..1, the
/// tiers to the ladder, the quantities to 1..kMaxCreationDropQuantity, and the
/// options mob_drops.json allows only on a bonus row are cleared on any other
/// (sanitizeCreationStats). A petal the content cannot drop from a mob is
/// skipped where the table is resolved.
struct CreationDrop {
    std::string petal;
    /// `probability`.
    double chance = 0.5;
    /// `rarity`: the tier the row is authored at.
    Rarity rarity = Rarity::Common;
    /// `minQuantity` / `maxQuantity`.
    int minQuantity = 1;
    int maxQuantity = 1;
    /// `bonus`, `minMobRarity`, `maxMobRarity`, `sameTier`, `fixedRarity`.
    bool bonus = false;
    Rarity minMobRarity = Rarity::Common;
    Rarity maxMobRarity = Rarity::Apex;
    bool sameTier = false;
    bool fixedRarity = false;

    // Check two creation drop values for equality.
    // Time O(bytes), space O(1).
    bool operator==(const CreationDrop& o) const {
        return petal == o.petal && chance == o.chance && rarity == o.rarity &&
               minQuantity == o.minQuantity && maxQuantity == o.maxQuantity && bonus == o.bonus &&
               minMobRarity == o.minMobRarity && maxMobRarity == o.maxMobRarity &&
               sameTier == o.sameTier && fixedRarity == o.fixedRarity;
    }
    // Check whether the creation drop values differ.
    // Time O(bytes), space O(1).
    bool operator!=(const CreationDrop& o) const { return !(*this == o); }
};

/// The longest a design's extra entry keys (CreationStats::entry) may be,
/// as compact JSON.
inline constexpr std::size_t kMaxCreationEntryBytes = 4096;

/// The numbers a Petal or Mob design carries beside its picture: the part of
/// its petals.json / mobs.json entry a designer chooses. Everything else in
/// the entry is derived (creation.h). A petal reads damage, health, size,
/// reloadSeconds and count; a mob reads damage, health, size, speed, ai, xp
/// and group. Both keep every field, so switching nothing loses nothing.
///
/// Untrusted like the shapes: sanitizeCreationStats() clamps every number
/// into the range below and filters both strings, on the server as in the
/// studio.
struct CreationStats {
    std::string description;
    double damage = 10;
    double health = 10;
    double size = 1;
    // A petal's:
    double reloadSeconds = 2.5;
    int count = 1;
    // A mob's:
    /// mobs.json units: a ladybug's 0.1, a spider's 0.95.
    double speed = 0.1;
    CreationAi ai = CreationAi::Passive;
    /// What a COMMON one is worth; the other tiers follow the usual ladder.
    double xp = 1;
    /// The mob group it spawns with, "" for none (spawned only by hand).
    std::string group;
    /// What it drops, at most kMaxCreationDrops rows. A mob's only.
    std::vector<CreationDrop> drops;
    /// The rest of its petals.json / mobs.json entry, as compact JSON: the
    /// keys the studio's JSON editor set beyond the numbers above (poison,
    /// a projectile, summons, light, ...), laid over the entry creationEntry
    /// derives. "" for none. Only the keys sanitizeCreationEntry lets
    /// through, capped where it caps them.
    std::string entry;

    // Check two creation stats values for equality.
    // Time O(bytes), space O(1).
    bool operator==(const CreationStats& o) const {
        return description == o.description && damage == o.damage && health == o.health &&
               size == o.size && reloadSeconds == o.reloadSeconds && count == o.count &&
               speed == o.speed && ai == o.ai && xp == o.xp && group == o.group && drops == o.drops &&
               entry == o.entry;
    }
    // Check whether the creation stats values differ.
    // Time O(bytes), space O(1).
    bool operator!=(const CreationStats& o) const { return !(*this == o); }
};

/// The bounds sanitizeCreationStats() holds the numbers to.
struct CreationLimits {
    double minDamage, maxDamage, minHealth, maxHealth, minSize, maxSize;
};
// Get the creation limits.
// Time O(1), space O(1).
CreationLimits creationLimits(SkinKind);
inline constexpr double kMinCreationReloadSeconds = 0.1;
inline constexpr double kMaxCreationReloadSeconds = 30.0;
inline constexpr int kMaxCreationCount = 5;
inline constexpr double kMaxCreationSpeed = 2.0;
inline constexpr double kMaxCreationXp = 10000.0;

/// A fresh design's numbers: a basic petal's, a ladybug's.
/// Get the default creation stats.
/// Time O(1), space O(1).
CreationStats defaultCreationStats(SkinKind);
/// Every number clamped into creationLimits() (a NaN becomes the default),
/// the description cut to printable ASCII and kMaxCreationDescriptionLen, the
/// group to [a-z0-9_] and kMaxCreationGroupLen. A mob's drops are cut to
/// kMaxCreationDrops, each id cut to printable ASCII with no spaces or quotes
/// (an empty one dropped; `c++` stays `c++`) and each chance clamped to 0..1;
/// a petal's are cleared.
/// `entry` cut to sanitizeCreationEntry's.
/// Sanitize the creation stats.
/// Time O(drops * bytes + T), space O(bytes + drops + S) (amortized).
CreationStats sanitizeCreationStats(SkinKind, CreationStats);

/// A design's extra entry keys made safe to load (creation_json.cpp): an
/// object, or nothing. Only keys the loader reads for `kind` are kept, less
/// the ones the studio owns (the name, the picture, the numbers above) and
/// the ones a player has no business setting -- admin, trade and forge flags,
/// NPCs, dungeons, biome replacement. Every mob it names must be a design
/// (kCustomMobPrefix): the Custom mode's mobs are the studio's. Counts that
/// multiply bodies -- shots, pets, summons, spawned broods -- are capped.
/// A note per key dropped or number changed goes to `notes` when given.
/// Compact JSON, or "" for nothing left or more than kMaxCreationEntryBytes.
/// Sanitize the creation entry.
/// Time O(bytes + T), space O(bytes + S).
std::string sanitizeCreationEntry(SkinKind kind, const std::string& text,
                                  std::vector<std::string>* notes = nullptr);
/// The same over a parsed object; null for nothing left.
/// Sanitize the creation entry JSON.
/// Time O(keys * log fields + keys * bytes), space O(bytes).
Json sanitizeCreationEntryJson(SkinKind kind, const Json& entry,
                               std::vector<std::string>* notes = nullptr);

/// A published skin. `id` and `createdAt` are the server's to assign; a client
/// that invents them gets them overwritten.
struct CustomSkin {
    std::string id;
    std::string name;
    std::string author;
    std::vector<SkinShape> shapes;
    /// Skin for everything published before petals and mobs could be.
    SkinKind kind = SkinKind::Skin;
    /// Meaningful for a Petal or a Mob only; a Skin's is left at the default
    /// and neither sent nor stored.
    CreationStats stats;
    /// Unix milliseconds. Double rather than int64 because it round-trips
    /// through the JSON database the TypeScript build wrote.
    double createdAt = 0;
    /// Unix milliseconds of the author's last edit, 0 for a skin never edited.
    /// An edit keeps the id, so this is what tells a picture baked from the
    /// old shapes that it is stale. Stored only when set.
    double editedAt = 0;
    /// How many accounts like and dislike it. Wire only, never in the skin's
    /// JSON: every vote lives on the VOTER's account row, so these are the
    /// server's tally of those, filled in as the skin is sent.
    std::uint32_t likes = 0;
    std::uint32_t dislikes = 0;
};

/// One account's vote on one skin. On the wire as a u8; in the database as
/// +1 / -1 under the voter's `skinVotes`, with None stored as no entry.
enum class SkinVote : std::uint8_t { None, Like, Dislike };

/// The studio's Browse orders, as BrowseSkins asks for one. The server sorts:
/// a client holds only the pages it has loaded, so it cannot.
/// - Newest: createdAt, newest first.
/// - Top: likes minus dislikes, then likes, then newest.
/// - Favorites: the account's starred skins only, newest first.
enum class SkinSort : std::uint8_t { Newest, Top, Favorites };

/// How many skins one Browse page holds at most. A page of unusually large
/// skins stops short of it at the frame's byte budget, and the next request
/// carries on from there.
inline constexpr int kSkinPageSize = 200;
/// The Browse search: longer than any skin name or username it can match.
inline constexpr std::size_t kMaxSkinSearchBytes = 32;
/// Ids per FetchSkins request.
inline constexpr int kMaxSkinFetch = 16;

/// The search as both ends run it: trimmed, lower-cased and cut to
/// kMaxSkinSearchBytes. Empty matches everything.
/// Get the skin search needle.
/// Time O(bytes), space O(bytes).
std::string skinSearchNeedle(const std::string& search);
/// Whether a skin named `name` by `author` holds `needle` (a
/// skinSearchNeedle) in either, in any case. Ids are not searched; players
/// never see one.
/// Check the skin matches search.
/// Time O(bytes * pattern), space O(bytes).
bool skinMatchesSearch(const std::string& name, const std::string& author, const std::string& needle);

// Get the skin shape type name.
// Time O(1), space O(1).
const char* skinShapeTypeName(SkinShapeType);
// Parse the skin shape type.
// Time O(1), space O(1).
bool parseSkinShapeType(const std::string& word, SkinShapeType& out);

/// True for exactly "#rrggbb". Anything else -- a named colour, a gradient
/// spelling, a script fragment -- is not a colour as far as a skin is
/// concerned.
/// Check for a skin hex color.
/// Time O(1), space O(1).
bool isSkinHexColor(const std::string&);

/// Collapses a name to a safe, length-limited display string. The reference's
/// filter is `/[^\w \-]/g`, and its `\w` is ASCII only, so a multi-byte letter
/// is dropped rather than kept.
/// Sanitize the skin name.
/// Time O(bytes), space O(bytes).
std::string sanitizeSkinName(const std::string& raw);

/// Clamps one shape into range, or returns false when it is unusable. Only two
/// things are rejected outright: an unknown type, and a polygon with fewer
/// than three points. Everything else is brought into range.
/// Sanitize the skin shape.
/// Time O(points + bytes), space O(bytes + points) (amortized).
bool sanitizeSkinShape(SkinShape in, SkinShape& out);

/// The outcome of validating an authored payload. `error` is the FIRST problem
/// and is player-facing text; the name and shapes are the sanitized ones,
/// valid only when it is empty.
struct SkinCheck {
    std::string error;
    std::string name;
    std::vector<SkinShape> shapes;

    // Check whether the operation succeeded.
    // Time O(1), space O(1).
    bool ok() const { return error.empty(); }
};

/// `kind` only words the errors ("Petal needs a name.").
/// Sanitize the skin.
/// Time O(items + bytes + T), space O(bytes + S) (amortized).
SkinCheck sanitizeSkin(const std::string& name, const std::vector<SkinShape>& shapes,
                       SkinKind kind = SkinKind::Skin);

// --- wire --------------------------------------------------------------
// Whole-struct, no deltas: a skin crosses the wire on publish and on login,
// never per frame, so there is nothing here worth compressing.

// Write the skin shape.
// Time O(pairs + bytes), space O(bytes).
void writeSkinShape(ByteWriter&, const SkinShape&);
// Read the skin shape.
// Time O(pairs + bytes), space O(bytes + pairs) (amortized).
bool readSkinShape(ByteReader&, SkinShape& out);
// Write the creation stats.
// Time O(drops * bytes), space O(bytes).
void writeCreationStats(ByteWriter&, const CreationStats&);
/// Reads one whole record, so the reader stays in step; the numbers are as
/// sent, to be sanitised by whoever trusts them.
/// Read the creation stats.
/// Time O(drops * bytes), space O(bytes) (amortized).
bool readCreationStats(ByteReader&, CreationStats& out);
/// The skin, then `u8 kind`, then -- for a Petal or a Mob -- its
/// CreationStats. (Version 119.)
/// Write the custom skin.
/// Time O(width + bytes + T), space O(bytes + S).
void writeCustomSkin(ByteWriter&, const CustomSkin&);
// Read the custom skin.
// Time O(n + T), space O(bytes + shapes + S) (amortized).
bool readCustomSkin(ByteReader&, CustomSkin& out);

// --- JSON --------------------------------------------------------------
// The database's on-disk shape, as the TypeScript build also wrote it.
// Optional fields are omitted rather than written as zero, so a file this
// build saves still diffs cleanly against one the old server wrote. A Petal
// or a Mob adds `kind` and `stats`; a Skin writes neither.

// Serialize the creation stats as JSON.
// Time O(n^2), space O(bytes + depth).
Json creationStatsToJson(const CreationStats&);
/// Sanitised for `kind`, as every number read off disk is.
/// Read the creation stats from JSON.
/// Time O(n^2 + T), space O(bytes + S) (amortized).
CreationStats creationStatsFromJson(SkinKind kind, const Json&);
// Serialize the skin as JSON.
// Time O(n^2 + T), space O(bytes + S).
Json skinToJson(const CustomSkin&);
// Read the skin from JSON.
// Time O(n^2 + T), space O(bytes + S) (amortized).
CustomSkin skinFromJson(const Json&);

} // namespace flix
