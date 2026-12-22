#pragma once
// Compiled artwork: mobs, petals, and the tiles a map is painted with.
//
// Almost every sprite in the game is an inline SVG document inside mobs.json /
// petals.json. Those are parsed ONCE at startup into retained SvgDocuments and
// drawn straight to the canvas thereafter -- there is no bitmap bake. Baking
// mobs to bitmaps was tried in the original and cost more than it saved: a
// rarity-scaled mob needs a bitmap per size, the cache thrashes as soon as a
// crowd is on screen, and the vector path is fast enough.
//
// The exceptions are the mobs whose `image` names a PAINTER rather than
// declaring a document -- `$rock`, `$cactus` -- because their picture is a
// function of their radius and a document can only be magnified. This cache
// resolves that marker once at build time and dispatches to mob_art.h, so
// every call site keeps one way to draw a mob whichever kind it is.
//
// The map tiles are the same idea one step out, but their palette is the
// MAP's, not this file's: a Tiled tileset names one artwork per tile, the
// build stages `maps/tiles/` flat into the data directory, and this cache
// loads one by bare file name the first time a map asks for it. Nothing here
// ever builds a file name, and nothing here knows what a tile MEANS -- which
// edge or corner picture belongs in a cell was decided by the author's
// terrain brush and is in the map file already.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "canvas.h"
#include "client/render/mob_art.h"
#include "shared/core/types.h"
#include "shared/game/rarity.h"
#include "svg.h"

namespace flix {

class ContentRegistry;

/// The turn a bestiary tile draws a PAINTED mob at -- one drawn by a painter
/// in mob_art.h, which is gardn's drawing code -- 135 degrees counter-clockwise
/// on screen (the canvas's y runs down, so a negative angle), which points a
/// mob that faces +x up and to the left: gardn's GalleryMob
/// `ctx.rotate(-3 * M_PI / 4)`. A mob drawn from an SVG document is not
/// gardn's and stands upright (SpriteCache::mobPictureTilt).
inline constexpr double kMobPictureTilt = -3.0 * kPi / 4.0;

class SpriteCache {
  public:
    /// Compiles every mob and petal image in `content`, and remembers
    /// `dataDir` as where tile artwork is staged. Returns false only if
    /// content itself is unusable; an individual sprite that fails to parse is
    /// recorded as a warning and drawn as a coloured disc instead, so one bad
    /// document never takes the game down.
    /// Build the sprite cache.
    /// Time O(n + T), space O(n + S) (including compilePetal() and compileMob()).
    bool build(const ContentRegistry& content, const std::string& dataDir = "data");

    /// Compiles mob `index` again from `content`, growing the cache to the
    /// registry first: a skin-studio design the server has just put there
    /// (ContentRegistry::putCreationMob), new or edited.
    /// Refresh the mob.
    /// Time O(mobs + items + T), space O(mobs + items + S) (including compileMob()).
    void refreshMob(const ContentRegistry& content, std::uint16_t index);
    /// The same for petal `index` (ContentRegistry::putCreationPetal).
    /// Refresh the petal.
    /// Time O(petals + items + T), space O(petals + items + S) (including compilePetal()).
    void refreshPetal(const ContentRegistry& content, std::uint16_t index);

    /// Paints a mob whose picture the WORLD RENDERER owns -- a `$flower`
    /// (drawn by the flower renderer: a face, its ring, a digger's cutter) or
    /// `$garbage` (a pile of petals) -- about the origin at drawn radius
    /// `radius`, already turned and mirrored. The world renderer installs it
    /// (WorldRenderer::setSprites) so a bestiary tile, a wave icon or a boss
    /// bar shows exactly what the world does. With none installed,
    /// paintMobArt's stand-in is drawn (a plain face; nothing for garbage).
    using RendererPainter = std::function<void(Canvas&, std::uint16_t mobIndex, Rarity rarity,
                                               double radius, double timeSeconds)>;
    /// `owner` is who installed it; clearRendererPainter(owner) removes it only
    /// if it is still theirs, so one of two renderers sharing a cache going
    /// away does not unhook the other.
    /// Set the renderer painter.
    /// Time O(1), space O(1).
    void setRendererPainter(RendererPainter painter, const void* owner) const {
        rendererPainter_ = std::move(painter);
        rendererPainterOwner_ = owner;
    }
    // Clear the renderer painter.
    // Time O(1), space O(1).
    void clearRendererPainter(const void* owner) const {
        if (rendererPainterOwner_ != owner) return;
        rendererPainter_ = nullptr;
        rendererPainterOwner_ = nullptr;
    }

    /// Draws mob `index` centred at (x, y), fitted to `diameter` pixels, with
    /// `rotation` radians applied about its centre. `mirrored` flips the art
    /// across its own vertical axis AFTER the rotation, which is what the
    /// browser build's `reversed` mobs do -- turning them by pi instead
    /// rotates asymmetric artwork rather than reflecting it.
    ///
    /// `worldRadius` is the body's radius in WORLD units, and only the mobs
    /// drawn by code read it: a rock's facets and a cactus's spines are cut
    /// from how big the mob IS, never from how big it happens to be on this
    /// screen, so zooming out gives you a smaller rock rather than a smoother
    /// one. Zero means "the same as the drawn radius", which is what a call
    /// site with no world behind it -- a bestiary tile, a contact sheet -- has
    /// to say.
    ///
    /// `gaze` is where a painted eye looks, in the art's frame -- see
    /// MobArtAttributes::gaze. Only a painter with an eye reads it.
    ///
    /// `motion` is the creature's own clock and stride (the world renderer's
    /// mobMotion). Null -- a bestiary tile -- is a mob standing still whose
    /// clock is `timeSeconds`.
    ///
    /// `rarity` is the mob's tier. Only a mob drawn as a petal (`$petal:<id>`)
    /// reads it, to wear that petal's repaint for the tier as the petal does.
    /// Render the mob.
    /// Time O(T), space O(S) (including drawMobSprite()).
    void drawMob(Canvas&, std::uint16_t index, Rarity rarity, double x, double y, double diameter,
                 double rotation, double timeSeconds, bool mirrored = false, double worldRadius = 0.0,
                 Vec2 gaze = {1.0, 0.0}, const MobMotion* motion = nullptr) const;

    /// Draws mob `index` as a picture inside the square of side `box` centred
    /// on (x, y) -- a bestiary tile's job. Turned by mobPictureTilt and
    /// standing still on `timeSeconds`, its body `diameter` across, unless
    /// the WHOLE picture --
    /// legs, wings, a sting -- would then spill out of the box, in which case
    /// just small enough to fit. Centred on what it paints rather than on its
    /// body, so an ant's mandibles or a leech's trailing segment do not push
    /// it off one side.
    ///
    /// How far the picture reaches is measured, not authored: the art is
    /// rasterised once per mob, over its idle animation, the first time it is
    /// asked for, so new artwork never needs a number entered for it.
    /// `worldRadius` is as for drawMob. The measurement is in multiples of
    /// the drawn radius, which a painter's detail does not move, so it is
    /// taken once whatever radius later calls pass.
    /// Render the mob picture.
    /// Time O(T), space O(S) (including pictureBounds() and drawMobSprite()).
    void drawMobPicture(Canvas&, std::uint16_t index, Rarity rarity, double x, double y, double box,
                        double diameter, double timeSeconds, double worldRadius = 0.0) const;

    /// How far drawMobPicture's picture of mob `index` reaches along its
    /// longer side, in multiples of the drawn radius -- the same measurement
    /// it centres and fits by, so a caller can ask for a picture of a given
    /// span: `diameter = 2 * span / mobPictureSpan(...)`. `worldRadius` is as
    /// for drawMobPicture. 2 (the body's circle) for art that paints nothing.
    /// Get the mob picture span.
    /// Time O(T), space O(S) (including pictureBounds()).
    double mobPictureSpan(std::uint16_t index, double worldRadius = 0.0) const;

    /// The turn drawMobPicture draws mob `index` at: kMobPictureTilt for a
    /// painted mob (gardn's code), none for one drawn from an SVG document --
    /// its own or a petal's (`$petal:<id>`) -- nor for one the world renderer
    /// paints (a flower stands upright; a garbage pile was an SVG).
    /// Get the mob picture tilt.
    /// Time O(1), space O(1).
    double mobPictureTilt(std::uint16_t index) const;

    /// Which painter draws mob `index`, or MobArt::None for a document. The
    /// world renderer asks so it can feed a painted eye the gaze it eases.
    /// Get the mob art.
    /// Time O(1), space O(1).
    MobArt mobArt(std::uint16_t index) const;

    /// Draws petal `index` as its `rarity` looks: the same artwork at every
    /// tier unless petals.json repaints it from one up (`rarityFills`). A call
    /// site with no tier behind it -- the title screen's drift, a flower's
    /// cutter -- passes Common.
    ///
    /// `motion` is a petal IN THE WORLD (its clock and its id as the seed);
    /// only a painted petal reads it -- the dice rolls its face from it.
    /// Null is a picture: an icon, a drop, a card.
    /// Render the petal.
    /// Time O(n^2), space O(bytes).
    void drawPetal(Canvas&, std::uint16_t index, Rarity rarity, double x, double y, double diameter,
                   double rotation, double timeSeconds, const MobMotion* motion = nullptr) const;

    /// True when the sprite compiled; false when the fallback disc is used.
    /// Check the mob drawable.
    /// Time O(1), space O(1).
    bool mobDrawable(std::uint16_t index) const;
    // Check the petal drawable.
    // Time O(1), space O(1).
    bool petalDrawable(std::uint16_t index) const;

    /// True when this petal's artwork moves on its own clock, in which case a
    /// caller must not bake it into a bitmap -- the bake would freeze it.
    /// Check the petal animated.
    /// Time O(1), space O(1).
    bool petalAnimated(std::uint16_t index) const;

    /// Where the petal document's own (0, 0) lands relative to the centre of
    /// the box drawPetal fits it into, as a fraction of that box's side and
    /// before any rotation. A document ported from gardn keeps gardn's origin,
    /// which is the point gardn places a petal BY; drawPetal centres the
    /// viewBox instead, and the two differ wherever the viewBox is lopsided --
    /// the stinger's is, by 1.75 of its 15.5 units. Zero for a symmetric box,
    /// and for art that is not a document. Assumes the default xMidYMid meet.
    /// Get the petal origin.
    /// Time O(1), space O(1).
    Vec2 petalOrigin(std::uint16_t index) const;

    /// How much of the box drawPetal fits petal `index` into its artwork
    /// actually paints, along the longer side: 1 for a document whose
    /// viewBox hugs its picture, under 1 for a padded one -- splitter's disc
    /// covers 0.88 of its box -- and over 1 for art that strokes outside it.
    ///
    /// Measured, not authored, as drawMobPicture's reach is: the common tier's
    /// art is rasterised once, over the same clock moments, the first time it
    /// is asked for. 1 for art that cannot be measured.
    /// Get the petal coverage.
    /// Time O(n^2), space O(bytes).
    double petalCoverage(std::uint16_t index) const;

    /// The artwork of one map tile, by the BARE file name its tileset names
    /// (`grass_c_0.svg`). Read out of the data directory the first time it is
    /// asked for and kept thereafter, so a frame never touches the disk twice
    /// for the same tile.
    ///
    /// Null when the file is not there or will not parse -- one warning per
    /// name, and the cell simply draws nothing. A map is free to name art that
    /// has not been drawn yet, and that must cost that cell its picture, never
    /// the frame.
    /// Get the tile art.
    /// Time O(bytes), space O(bytes) (expected, amortized).
    const SvgDocument* tileArt(const std::string& file) const;

    // Get the warnings.
    // Time O(1), space O(1).
    const std::vector<std::string>& warnings() const { return warnings_; }

    /// Forgets what it has measured by reading a probe back: during a lost
    /// canvas context the answer can be an empty picture, and it is kept for
    /// good. See App::dropCanvasCaches.
    /// Mobs drawn in the world at or under this many DEVICE pixels across are
    /// drawn from a baked, still picture of themselves (web build only): a
    /// crowd of path-heavy painters rebuilt every frame is what costs the
    /// frame, and at that size the stride is not readable anyway. Zero turns
    /// it off. Set by the world renderer each frame from how many mobs it is
    /// drawing; a mob flashing from a hit is always drawn live.
    /// Set the mob bake below.
    /// Time O(1), space O(1).
    void setMobBakeBelow(double devicePixels) const { mobBakeBelow_ = devicePixels; }

    // Forget the measurements.
    // Time O(items), space O(items).
    void forgetMeasurements() {
        mobPictureBounds_.assign(mobPictureBounds_.size(), PictureBounds{});
        petalCoverage_.assign(petalCoverage_.size(), 0.0);
    }

  private:
    struct Sprite {
        std::shared_ptr<SvgDocument> document;
        /// The same document in a summon's colours (kPetBodyColor), drawn in
        /// its place for a pet. Only a palette marker can say which of a
        /// document's colours is the body, so this is null for every other
        /// document, and a pet wearing one looks like the wild mob.
        std::shared_ptr<SvgDocument> petDocument;
        /// Every palette of a marker that names more than one, the first being
        /// `document` itself; empty otherwise. A mob in the world wears
        /// palettes[netId % size] -- flooooio's sponge is one of three colours
        /// by `id % 3` -- and everywhere else wears `document`.
        std::vector<std::shared_ptr<SvgDocument>> palettes;
        /// Set when the mob's `image` names a painter instead of declaring a
        /// document; `document` is then null and never consulted.
        MobArt art = MobArt::None;
        /// Set when the mob's `image` is `$petal:<id>`: it is drawn as that
        /// petal is, at the mob's tier, and nothing else here is consulted.
        std::optional<std::uint16_t> petal;
        /// The volley a stinger shooter wears loaded on its tail, for a
        /// picture to draw -- in the world, WorldRenderer::drawLoadedSting
        /// draws it at the live mob's tier and reload. Set only where the
        /// painter does not draw a sting of its own off-world (the hornet's
        /// and the wasp's do). Lengths are in multiples of the drawn body
        /// radius, at the common tier.
        struct LoadedVolley {
            std::uint16_t ammo = 0;
            int count = 1;
            double spacing = 0.0; ///< radians between neighbouring stings
            double length = 0.0;  ///< each sting's drawn length
            double muzzle = 0.0;  ///< body centre to each sting's centre
        };
        std::optional<LoadedVolley> volley;
        /// The mob's or petal's own `color`, which is both what a painter
        /// bodies its artwork in and what a sprite that would not compile is
        /// drawn as. One field because it is one fact about the entry.
        std::uint32_t color = 0xFFFFFFu;
        bool usable = false;
        /// The artwork declares nothing to draw, so neither does this: several
        /// petals and mobs ship a literally empty <svg/>, and the browser's
        /// rasterised canvas for one of those is blank. Distinct from `usable`
        /// because a document we merely failed to build still gets the
        /// coloured stand-in.
        bool blank = false;
    };

    // Render the sprite cache.
    // Time O(n^2), space O(bytes).
    void draw(Canvas&, const Sprite&, double x, double y, double diameter, double rotation,
              double timeSeconds, bool mirrored, double worldRadius, Vec2 gaze = {1.0, 0.0},
              const MobMotion* motion = nullptr) const;

    /// Parses one optional document, recording a warning instead of failing.
    /// Compile the art.
    /// Time O(strings * bytes), space O(bytes) (amortized).
    std::shared_ptr<SvgDocument> compileArt(const std::string& source, const std::string& label);

    /// A petal's artwork repainted from tier `from` up; see drawPetal.
    struct PetalRepaint {
        Rarity from = Rarity::Common;
        Sprite sprite;
    };

    /// Petal `index` as its `rarity` looks: the highest repaint at or below
    /// the tier, or the base artwork.
    /// Get the petal sprite.
    /// Time O(items), space O(1).
    const Sprite& petalSprite(std::uint16_t index, Rarity rarity) const;
    /// Mob `index` as its `rarity` looks: its own artwork, or the petal's it
    /// is drawn as.
    /// Get the mob sprite.
    /// Time O(items), space O(1).
    const Sprite& mobSprite(std::uint16_t index, Rarity rarity) const;
    /// The loaded volley a picture of mob `index` wears (Sprite::volley).
    /// Get the loaded volley.
    /// Time O(bytes), space O(bytes).
    static std::optional<Sprite::LoadedVolley> loadedVolley(const ContentRegistry& content,
                                                            std::uint16_t index);
    /// Draws `volley` fanned on the tail of a body of `radius` centred on
    /// (x, y) and turned by `rotation`, as WorldRenderer::drawLoadedSting does.
    /// Render the loaded volley.
    /// Time O(items + T), space O(S) (including drawPetal()).
    void drawLoadedVolley(Canvas&, const Sprite::LoadedVolley& volley, Rarity rarity, double x,
                          double y, double radius, double rotation, bool mirrored,
                          double timeSeconds) const;

    /// Where a mob's still picture paints, in multiples of its drawn radius
    /// about the point drawMob centres it on (+X the way it faces). The
    /// default is the body's own circle, which is also what art that paints
    /// nothing keeps.
    struct PictureBounds {
        bool measured = false;
        double minX = -1.0, minY = -1.0, maxX = 1.0, maxY = 1.0;
    };
    // Get the picture bounds.
    // Time O(rows * columns + T), space O(S) (including drawMobSprite()).
    const PictureBounds& pictureBounds(std::uint16_t index, double worldRadius) const;

    /// build()'s steps: one artwork into `out`, one petal's sprites (its
    /// repaints too), and one mob's sprite.
    /// Compile the sprite.
    /// Time O(strings * bytes + items), space O(bytes) (amortized).
    void compileSprite(const std::string& source, std::uint32_t colorRgba, const std::string& label,
                       Sprite& out);
    // Compile the petal.
    // Time O(items * bytes + T), space O(bytes + S).
    void compilePetal(const ContentRegistry& content, std::size_t index);
    // Compile the mob.
    // Time O(items * bytes + T), space O(bytes + items + S) (amortized).
    void compileMob(const ContentRegistry& content, std::size_t index);

    /// draw() for mob `index` at `rarity`, except that a mob the world
    /// renderer paints (rendererDrawn) goes to the installed RendererPainter.
    /// Render the mob sprite.
    /// Time O(T), space O(S) (including draw calls).
    void drawMobSprite(Canvas&, std::uint16_t index, Rarity rarity, double x, double y, double diameter,
                       double rotation, double timeSeconds, bool mirrored, double worldRadius,
                       Vec2 gaze = {1.0, 0.0}, const MobMotion* motion = nullptr) const;

    /// Set by the world renderer, which owns the flower drawing; mutable
    /// because installing it changes no picture this cache holds.
    mutable RendererPainter rendererPainter_;
    mutable const void* rendererPainterOwner_ = nullptr;

    std::vector<Sprite> mobs_;
    /// Per mob, filled on first use by pictureBounds(). Mutable for the
    /// reason tileArt_ is: it reports what the artwork already paints.
    mutable std::vector<PictureBounds> mobPictureBounds_;
    mutable double mobBakeBelow_ = 0.0;
    /// drawMobSprite's baked path; false when it drew nothing.
    /// Render the mob baked.
    /// Time O(1), space O(1).
    bool drawMobBaked(Canvas&, std::uint16_t index, Rarity rarity, double x, double y, double diameter,
                      double rotation, bool mirrored, double worldRadius, Vec2 gaze,
                      const MobMotion& motion) const;
    std::vector<Sprite> petals_;
    /// Per petal, filled on first use by petalCoverage(); 0 is "not yet".
    mutable std::vector<double> petalCoverage_;
    /// Per petal, ascending by `from`. Empty for almost every petal.
    std::vector<std::vector<PetalRepaint>> petalRepaints_;
    /// Where tile artwork is staged, from build().
    std::string dataDir_ = "data";
    /// Tile artwork by file name, filled on demand. A name that failed is kept
    /// with a null document, which is what makes the warning fire exactly
    /// once. Mutable because tileArt() is a const read of a lazily filled
    /// cache -- it reports what the data directory holds, it does not change
    /// what the cache means.
    mutable std::unordered_map<std::string, std::shared_ptr<SvgDocument>> tileArt_;
    mutable std::vector<std::string> warnings_;
};

} // namespace flix
