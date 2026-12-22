#pragma once
// Rasterised tile artwork, for the WEB build only.
//
// The ground, the textured map tiles and the title backdrop are all the same
// shape of work: one SvgDocument fitted into an axis-aligned box, repeated
// across the screen, identical every frame. Drawn straight, each tile hands the
// browser its whole tessellated geometry again -- on the title screen alone
// that is ~1,800 arcs and ~2,300 fills a frame for fifteen copies of one
// picture, against the ~90 drawImage calls the reference client spends on the
// same screen, because the reference bakes its static map into offscreen
// canvases and blits them.
//
// So: rasterise the document once at the size it is actually drawn, keep the
// OffscreenCanvas, and blit it thereafter.
//
// **This is deliberately web-only, and must stay that way.** The native build
// rasterises on the CPU, where `drawImage` inverse-maps and filters every pixel
// while the software rasterizer's opaque span path fills flat artwork at nearly
// memcpy speed. Caching these same tiles for the native client was measured at
// FOUR TIMES SLOWER and reverted. The browser is the opposite case: a blit is a
// GPU texture copy and the path work is what costs. `drawCachedArt` therefore
// compiles to `return false` off the web, and every caller keeps its direct
// `renderFitted` fallback.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <cstdint>
#include <functional>

#include "canvas.h"
#include "svg.h"

namespace flix {

/// Draws `art` fitted into the user-space box (x, y, w, h), through a cached
/// rasterisation of it.
///
/// The current transform may turn the box by quarter turns or mirror it --
/// a map tile's flip bits -- and the one unturned bitmap is blitted through
/// it. That is exact only when the box lands on whole device pixels, which is
/// the caller's job: the terrain snaps every tile box before it gets here.
///
/// Returns false when this document cannot be served from the cache -- it
/// animates, the box is degenerate, or the bitmap it would need is out of
/// range -- in which case NOTHING has been drawn and the caller must render the
/// document itself. Always false on a non-web build.
/// Render cached vector artwork.
/// Time O(pixels + evictions * entries + T), space O(pixels + S) (including painting on cache misses).
bool drawCachedArt(Canvas& canvas, const SvgDocument& art, double x, double y, double w, double h);

/// drawCachedArt for one cell of a tile grid whose cells are not all the same
/// size: `art` is baked fitted into a `side` x `side` box and only the top-left
/// `w` x `h` of that bake is blitted, into the box (x, y, w, h).
///
/// A grid whose pitch is a fraction of a device pixel cannot put every cell
/// on whole pixels at one size: snapped, its cells come out a pixel apart in
/// width and height, four sizes in all. Baked at each, a tile picture would
/// take four bitmaps; baked once at the largest and cropped, it takes one, and
/// the picture in a cell a pixel short is a pixel short of its far edge -- a
/// copy of texels either way, never a resample. `w` and `h` must not exceed
/// `side`. The same quarter turns and mirrors drawCachedArt accepts are
/// accepted here, the crop being taken in the box's own (turned) space.
/// Render a cached cell of artwork.
/// Time O(pixels + evictions * entries + T), space O(pixels + S) (including painting on cache misses).
bool drawCachedArtCell(Canvas& canvas, const SvgDocument& art, double x, double y, double w, double h,
                       double side);

/// Draws whatever `paint` draws, through a cached rasterisation of it.
///
/// The generalisation of drawCachedArt: the picture is not one SVG but
/// whatever the callback puts in the box. It is for artwork that is expensive
/// to build and identical frame after frame -- a player's custom skin, which
/// is a list of authored shapes repainted from scratch on every flower on
/// screen, every frame.
///
/// `owner` and `variant` are the identity of the picture: same pair, same
/// pixels, forever. A caller whose picture can animate must not use this.
/// `paint` is handed a canvas whose user space is the box, with (0,0) at its
/// top-left corner, and is called only on a miss.
///
/// Returns false when the picture cannot be served from a bitmap -- including
/// when the caller's transform is rotated, skewed or mirrored, because a blit
/// through one of those resamples the bake and softens it, and while the
/// canvas has a colour tint on (Canvas::setColorTint), which a blit would skip. Nothing has been
/// drawn in that case and the caller must draw it the long way.
/// Render a cached picture.
/// Time O(pixels + evictions * entries + T), space O(pixels + S) (including painting on cache misses).
bool drawCachedPicture(Canvas& canvas, const void* owner, std::uint64_t variant, double x, double y,
                       double w, double h, const std::function<void(Canvas&)>& paint);

/// Draws whatever `paint` draws through a cached bitmap, like
/// drawCachedPicture, but for a sprite that moves: the ambient transform may
/// rotate, mirror or scale it, and the bake is blitted through that as it is
/// (resampled). The bake is sized at the box's device scale rounded UP to the
/// next quarter octave, so a picture breathing a few percent, or eased in and
/// out, reuses one bitmap instead of baking a new one every frame.
///
/// For drops and for mobs drawn in a crowd, where hundreds of path-heavy
/// pictures a frame were being rebuilt from scratch. Refused (false, nothing
/// drawn) while a colour tint is on, and always off the web.
/// Render a cached sprite.
/// Time O(pixels + evictions * entries + T), space O(pixels + S) (including painting on cache misses).
bool drawCachedSprite(Canvas& canvas, const void* owner, std::uint64_t variant, double x, double y,
                      double w, double h, const std::function<void(Canvas&)>& paint);

/// Bitmaps held and the bytes they occupy, for the stats readout and the tests.
///
/// A display-scale change does not need the cache emptied: entries are keyed by
/// the pixel size they were baked at, so the old sizes simply stop being asked
/// for and age out through the byte budget.
/// Update the art cache stats.
/// Time O(1), space O(1).
void artCacheStats(std::size_t& entries, std::size_t& bytes);

/// Pictures rasterised into the cache since the program started (each one a
/// cache miss: an SVG drawn into a new bitmap). The stats overlay reads the
/// difference frame to frame -- a zoom that re-rasterises the ground every
/// frame shows up here as hundreds a frame.
/// Get the art cache bake count.
/// Time O(1), space O(1).
std::size_t artCacheBakeCount();

/// Forgets every bitmap, for when the page has lost their pixels
/// (canvasCheckContexts). The one thing that does need the cache emptied: what
/// is lost looks the same as what is there, under the same key.
/// Empty the artwork cache.
/// Time O(entries), space O(1).
void resetArtCache();

/// While the camera's zoom is easing (antennae going on or off), a picture --
/// a flower skin, a tile painted straight -- is baked at a device
/// scale rounded UP to the next quarter octave and drawn down into its box,
/// instead of at the exact scale: every frame of the ease is a new scale, and
/// an exact bake would be a new bitmap (and a GPU flush) per picture per
/// frame. Set only around the world's draw.
/// Set the art cache zoom easing.
/// Time O(1), space O(1).
void setArtCacheZoomEasing(bool easing);

} // namespace flix
