// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "client/render/art_cache.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <utility>

namespace flix {

#ifdef __EMSCRIPTEN__

namespace {

/// A tile smaller than this is not worth a texture: the path work it saves is
/// less than the blit costs to set up.
constexpr int kMinSide = 8;
/// One bitmap's limit. The ground tile is 400 units at up to a 2x display
/// scale and a 1.6x zoom, so ~1300 is the real ceiling; this leaves room and
/// refuses anything that would be a surprise allocation.
constexpr int kMaxSide = 4096;

/// Total texture budget. The live set is one bitmap per biome section plus one
/// per textured tile kind at one size each -- a couple of dozen at ~2.5MB
/// apiece in the worst case. The cap is what stops a window being dragged
/// slowly across a display boundary from keeping every intermediate size.
constexpr std::size_t kMaxBytes = 96u << 20;

/// How finely the sub-pixel phase is bucketed. Two per pixel on each axis is
/// four bitmaps per picture per size, which is the most the texture budget
/// will carry for something as large as a skin; the picture can then be a
/// quarter of a device pixel from where the direct draw would have put it.
constexpr int kPhaseBuckets = 2;

struct Key {
    const void* owner = nullptr;
    /// Which picture this owner is asking for. Zero for an SvgDocument, whose
    /// address is identity enough; a caller that bakes several pictures under
    /// one owner -- or whose owner pointer could be reused for different
    /// content -- distinguishes them here.
    std::uint64_t variant = 0;
    int width = 0, height = 0;
    int phaseX = 0, phaseY = 0;
    // Check two art cache values for equality.
    // Time O(1), space O(1).
    bool operator==(const Key& o) const {
        return owner == o.owner && variant == o.variant && width == o.width && height == o.height &&
               phaseX == o.phaseX && phaseY == o.phaseY;
    }
};

struct KeyHash {
    // Hash the lookup key.
    // Time O(1), space O(1).
    std::size_t operator()(const Key& k) const {
        std::size_t h = std::hash<const void*>{}(k.owner);
        h ^= std::hash<std::uint64_t>{}(k.variant) + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= static_cast<std::size_t>(k.width) * 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= static_cast<std::size_t>(k.height) * 0x85ebca6bu + (h << 6) + (h >> 2);
        h ^= static_cast<std::size_t>(k.phaseX * kPhaseBuckets + k.phaseY) * 0xc2b2ae35u + (h << 6) +
             (h >> 2);
        return h;
    }
};

struct Entry {
    Canvas bitmap;
    std::size_t bytes = 0;
    std::uint64_t lastUsed = 0;
};

struct Cache {
    std::unordered_map<Key, Entry, KeyHash> entries;
    std::size_t bytes = 0;
    std::uint64_t clock = 0;
};

bool zoomEasing = false;
/// Pictures baked so far; see artCacheBakeCount().
std::size_t bakeCount = 0;

/// `scale` rounded up to the next quarter octave: four bakes per doubling of
/// the zoom, each drawn at most 19% smaller than it was baked.
/// Quantize the scale up.
/// Time O(1), space O(1).
double quantiseScaleUp(double scale) {
    return std::exp2(std::ceil(std::log2(scale) * 4.0 - 1e-9) / 4.0);
}

// Access the shared artwork cache.
// Time O(1), space O(1).
Cache& cache() {
    static Cache instance;
    return instance;
}

// Free old entries until the cache fits.
// Time O(evictions * entries), space O(1) (one scan per eviction).
void evictIfNeeded() {
    Cache& c = cache();
    // Least recently used, one at a time. The live set is tiny and every
    // member of it was touched this frame, so this only ever reaches sizes
    // nothing is drawing at any more.
    while (c.bytes > kMaxBytes && c.entries.size() > 1) {
        auto oldest = c.entries.begin();
        for (auto it = c.entries.begin(); it != c.entries.end(); ++it) {
            if (it->second.lastUsed < oldest->second.lastUsed) oldest = it;
        }
        c.bytes -= oldest->second.bytes;
        c.entries.erase(oldest);
    }
}

} // namespace

namespace {

/// The shared half: size the bitmap from the REAL transform, bake it once
/// through `paint`, blit it.
///
/// `quarterTurns` also accepts a transform that turns the box by a multiple of
/// 90 degrees and/or mirrors it, blitting the UNTURNED bake through it. Only
/// for a caller that puts the box on whole device pixels itself: such a blit
/// is then a texel-for-pixel copy in a different order, and nothing is
/// resampled. Never together with `snapToDevice`, whose snap assumes an
/// unturned box.
///
/// `bakeBoxW` x `bakeBoxH` is the user-space box the picture is baked into,
/// and normally the box (w, h) it is drawn into. When the bake is the larger, only
/// its top-left w x h is blitted: a crop, for a cell of a grid whose cells are
/// a pixel apart in size (drawCachedArtCell). Never together with
/// `snapToDevice`, whose blit is the whole padded bitmap.
/// Render artwork through the bitmap cache.
/// Time O(pixels + evictions * entries + T), space O(pixels + S) (including painting on cache misses).
bool drawCached(Canvas& canvas, const void* owner, std::uint64_t variant, double x, double y, double w,
                double h, double bakeBoxW, double bakeBoxH, bool snapToDevice, bool quarterTurns,
                const std::function<void(Canvas&, int, int)>& paint) {
    if (!(w > 0.0) || !(h > 0.0)) return false;
    // A colour tint (a hit flash) is applied as the styles are set, and a blit
    // sets none: the picture is drawn the long way while one is on.
    if (canvas.colorTint().a != 0) return false;

    // How many device pixels one user unit is worth, HERE -- not at the
    // frame's base transform. A caller inside a scale of its own (a flower's
    // artwork space, a tile plate) would otherwise bake at the wrong size and
    // have the browser stretch the result, which is visible as a soft edge on
    // every shape in it.
    const std::array<float, 6> m = canvas.currentTransform();
    double scaleX = std::hypot(m[0], m[1]);
    double scaleY = std::hypot(m[2], m[3]);
    if (!(scaleX > 0.0) || !(scaleY > 0.0)) return false;
    // A zoom in motion: a quantised bake drawn down into the box, unsnapped
    // (see setArtCacheZoomEasing). Downscaled, so nothing is magnified.
    if (zoomEasing) {
        snapToDevice = false;
        scaleX = quantiseScaleUp(scaleX);
        scaleY = quantiseScaleUp(scaleY);
    }
    // A rotated, skewed or mirrored blit resamples the bake. Refused rather
    // than accepted with a quality loss: the whole point of baking at device
    // resolution is that the picture does not change. A quarter turn or a
    // mirror of a pixel-aligned box resamples nothing, and is let through
    // for the caller that asked.
    const bool upright = std::abs(m[1]) <= 1e-4 * scaleX && std::abs(m[2]) <= 1e-4 * scaleY;
    const bool sideways = std::abs(m[0]) <= 1e-4 * scaleX && std::abs(m[3]) <= 1e-4 * scaleY;
    if (quarterTurns && !snapToDevice) {
        if (!upright && !sideways) return false;
    } else {
        if (!upright) return false;
        if (!(m[0] > 0.0) || !(m[3] > 0.0)) return false;
    }

    const int bakeW = static_cast<int>(std::lround(bakeBoxW * scaleX));
    const int bakeH = static_cast<int>(std::lround(bakeBoxH * scaleY));
    // The part of the bake that is blitted, in its texels.
    const int cropW = static_cast<int>(std::lround(w * scaleX));
    const int cropH = static_cast<int>(std::lround(h * scaleY));
    const bool cropped = cropW != bakeW || cropH != bakeH;
    if (cropped && (snapToDevice || cropW <= 0 || cropH <= 0 || cropW > bakeW || cropH > bakeH)) {
        return false;
    }

    // Where the box lands on the device grid, and the fraction of a pixel it
    // sits past the last whole one. Baking always puts the picture at the same
    // phase inside its bitmap, so a bitmap blitted to a whole pixel draws the
    // picture at phase zero however the caller was placed -- every edge in it
    // lands its antialiasing somewhere slightly different from the direct
    // draw. Carrying the phase in the KEY and baking it into the bitmap is
    // what makes the two agree; it is the same trick the native text cache
    // plays on glyph runs, at the same sort of bucket size.
    const double deviceX = m[0] * x + m[4];
    const double deviceY = m[3] * y + m[5];
    int phaseX = 0;
    int phaseY = 0;
    if (snapToDevice) {
        phaseX = static_cast<int>(std::floor((deviceX - std::floor(deviceX)) * kPhaseBuckets));
        phaseY = static_cast<int>(std::floor((deviceY - std::floor(deviceY)) * kPhaseBuckets));
        phaseX = std::min(std::max(phaseX, 0), kPhaseBuckets - 1);
        phaseY = std::min(std::max(phaseY, 0), kPhaseBuckets - 1);
    }
    if (bakeW < kMinSide || bakeH < kMinSide || bakeW > kMaxSide || bakeH > kMaxSide) {
        return false;
    }

    // A SNAPPED picture is baked a pixel wider and taller than the box,
    // because it is shifted into its bitmap by up to a whole pixel and the
    // shift must not push its far edge out, and the blit below grows the box
    // to match. An unsnapped one is blitted into exactly w x h, so its bitmap
    // must be exactly the box: a padded one is squashed into it, the empty
    // last row and column filtered into the picture's edge. On the ground that
    // edge is where a tile meets its neighbour, and the black backdrop showed
    // through it along every tile boundary on screen, as a grid.
    const int pad = snapToDevice ? 1 : 0;

    Cache& c = cache();
    const Key key{owner, variant, bakeW, bakeH, phaseX, phaseY};
    auto found = c.entries.find(key);
    if (found == c.entries.end()) {
        // Baked at DEVICE resolution and drawn back into a user-space box of
        // exactly w x h, so the browser samples it one texel to one pixel.
        Canvas bitmap = Canvas::createVirtual(bakeW + pad, bakeH + pad);
        if (phaseX != 0 || phaseY != 0) {
            bitmap.translate(static_cast<float>(static_cast<double>(phaseX) / kPhaseBuckets),
                             static_cast<float>(static_cast<double>(phaseY) / kPhaseBuckets));
        }
        paint(bitmap, bakeW, bakeH);
        Entry entry{std::move(bitmap), static_cast<std::size_t>(bakeW + pad) * (bakeH + pad) * 4, 0};
        c.bytes += entry.bytes;
        ++bakeCount;
        found = c.entries.emplace(key, std::move(entry)).first;
        evictIfNeeded();
        // evictIfNeeded cannot have dropped what was just inserted: it stops at
        // one entry, and this one is stamped as the most recent below.
        found = c.entries.find(key);
        if (found == c.entries.end()) return false;
    }
    found->second.lastUsed = ++c.clock;

    if (snapToDevice) {
        // Onto whole device pixels, so the blit is a texel-for-pixel copy
        // rather than a resample. The bitmap is already the right SIZE -- the
        // scale above came from the live transform -- but the box it lands in
        // is wherever the caller happens to be, a fraction of a pixel off, and
        // the browser filters the bitmap on the way down to meet it. That
        // shows up as a soft edge on every shape in the picture.
        //
        // The whole picture can therefore sit up to half a device pixel from
        // where the vector version would have. At a 2x backing store that is a
        // quarter of a CSS pixel, for the entire picture at once -- a shift,
        // not a distortion.
        //
        // The transform has already been checked to be axis-aligned and
        // unmirrored, so a device position is just m[0]*x + m[4].
        x = (std::floor(deviceX) - m[4]) / m[0];
        y = (std::floor(deviceY) - m[5]) / m[3];
        w = (bakeW + pad) / scaleX;
        h = (bakeH + pad) / scaleY;
    }
    if (cropped) {
        canvas.drawCanvas(found->second.bitmap, 0.0f, 0.0f, static_cast<float>(cropW),
                          static_cast<float>(cropH), static_cast<float>(x), static_cast<float>(y),
                          static_cast<float>(w), static_cast<float>(h));
        return true;
    }
    canvas.drawCanvas(found->second.bitmap, static_cast<float>(x), static_cast<float>(y),
                      static_cast<float>(w), static_cast<float>(h));
    return true;
}

} // namespace

// Render cached vector artwork.
// Time O(pixels + evictions * entries + T), space O(pixels + S) (including painting on cache misses).
bool drawCachedArt(Canvas& canvas, const SvgDocument& art, double x, double y, double w, double h) {
    // Time-dependent ink cannot be baked.
    if (art.animated()) return false;
    bool rendered = true;
    const bool drawn = drawCached(canvas, &art, 0, x, y, w, h, w, h, /*snapToDevice=*/false,
                                  // Render the artwork into the cache.
                                  // Callback time O(1), space O(1).
                                  /*quarterTurns=*/true, [&](Canvas& bitmap, int bw, int bh) {
                                      rendered =
                                          art.renderFitted(bitmap, 0.0f, 0.0f, static_cast<float>(bw),
                                                           static_cast<float>(bh), 0.0f);
                                  });
    return drawn && rendered;
}

// Render a cached cell of artwork.
// Time O(pixels + evictions * entries + T), space O(pixels + S) (including painting on cache misses).
bool drawCachedArtCell(Canvas& canvas, const SvgDocument& art, double x, double y, double w, double h,
                       double side) {
    if (art.animated()) return false;
    bool rendered = true;
    const bool drawn =
        drawCached(canvas, &art, 0, x, y, w, h, side, side,
                   // Render the artwork into the cache.
                   // Callback time O(1), space O(1).
                   /*snapToDevice=*/false, /*quarterTurns=*/true, [&](Canvas& bitmap, int bw, int bh) {
                       rendered = art.renderFitted(bitmap, 0.0f, 0.0f, static_cast<float>(bw),
                                                   static_cast<float>(bh), 0.0f);
                   });
    return drawn && rendered;
}

// Render a cached picture.
// Time O(pixels + evictions * entries + T), space O(pixels + S) (including painting on cache misses).
bool drawCachedPicture(Canvas& canvas, const void* owner, std::uint64_t variant, double x, double y,
                       double w, double h, const std::function<void(Canvas&)>& paint) {
    return drawCached(canvas, owner, variant, x, y, w, h, w, h, /*snapToDevice=*/true,
                      // Render the artwork into the cache.
                      // Callback time O(1), space O(1).
                      /*quarterTurns=*/false, [&](Canvas& bitmap, int bw, int bh) {
                          // The callback draws in the BOX's user space, so the device scale the
                          // bake was sized at goes on first.
                          bitmap.save();
                          bitmap.scale(static_cast<float>(bw / w), static_cast<float>(bh / h));
                          paint(bitmap);
                          bitmap.restore();
                      });
}

// Render a cached sprite.
// Time O(pixels + evictions * entries + T), space O(pixels + S) (including painting on cache misses).
bool drawCachedSprite(Canvas& canvas, const void* owner, std::uint64_t variant, double x, double y,
                      double w, double h, const std::function<void(Canvas&)>& paint) {
    if (!(w > 0.0) || !(h > 0.0)) return false;
    if (canvas.colorTint().a != 0) return false;
    const std::array<float, 6> m = canvas.currentTransform();
    const double scale = std::max(std::hypot(m[0], m[1]), std::hypot(m[2], m[3]));
    if (!(scale > 0.0)) return false;
    const double q = quantiseScaleUp(scale);
    const int bakeW = static_cast<int>(std::ceil(w * q));
    const int bakeH = static_cast<int>(std::ceil(h * q));
    if (bakeW < kMinSide || bakeH < kMinSide || bakeW > kMaxSide || bakeH > kMaxSide) {
        return false;
    }
    Cache& c = cache();
    // Phase -1 keeps these keys apart from drawCached's, which never use it.
    const Key key{owner, variant, bakeW, bakeH, -1, -1};
    auto found = c.entries.find(key);
    if (found == c.entries.end()) {
        Canvas bitmap = Canvas::createVirtual(bakeW, bakeH);
        bitmap.save();
        bitmap.scale(static_cast<float>(bakeW / w), static_cast<float>(bakeH / h));
        paint(bitmap);
        bitmap.restore();
        Entry entry{std::move(bitmap), static_cast<std::size_t>(bakeW) * bakeH * 4, 0};
        c.bytes += entry.bytes;
        ++bakeCount;
        c.entries.emplace(key, std::move(entry));
        evictIfNeeded();
        found = c.entries.find(key);
        if (found == c.entries.end()) return false;
    }
    found->second.lastUsed = ++c.clock;
    canvas.drawCanvas(found->second.bitmap, static_cast<float>(x), static_cast<float>(y),
                      static_cast<float>(w), static_cast<float>(h));
    return true;
}

// Get the art cache stats.
// Time O(1), space O(1).
void artCacheStats(std::size_t& entries, std::size_t& bytes) {
    entries = cache().entries.size();
    bytes = cache().bytes;
}

// Empty the artwork cache.
// Time O(entries), space O(1).
void resetArtCache() {
    cache().entries.clear();
    cache().bytes = 0;
}

// Set the art cache zoom easing.
// Time O(1), space O(1).
void setArtCacheZoomEasing(bool easing) {
    zoomEasing = easing;
}

// Get the art cache bake count.
// Time O(1), space O(1).
std::size_t artCacheBakeCount() {
    return bakeCount;
}

#else

// Render cached vector artwork.
// Time O(1), space O(1) (native stub).
bool drawCachedArt(Canvas&, const SvgDocument&, double, double, double, double) {
    return false;
}

// Render a cached cell of artwork.
// Time O(1), space O(1) (native stub).
bool drawCachedArtCell(Canvas&, const SvgDocument&, double, double, double, double, double) {
    return false;
}

// Render a cached picture.
// Time O(1), space O(1) (native stub).
bool drawCachedPicture(Canvas&, const void*, std::uint64_t, double, double, double, double,
                       const std::function<void(Canvas&)>&) {
    return false;
}

// Render a cached sprite.
// Time O(1), space O(1) (native stub).
bool drawCachedSprite(Canvas&, const void*, std::uint64_t, double, double, double, double,
                      const std::function<void(Canvas&)>&) {
    return false;
}

// Update the art cache stats.
// Time O(1), space O(1).
void artCacheStats(std::size_t& entries, std::size_t& bytes) {
    entries = 0;
    bytes = 0;
}

// Empty the artwork cache.
// Time O(1), space O(1).
void resetArtCache() {
}

// Set the art cache zoom easing.
// Time O(1), space O(1).
void setArtCacheZoomEasing(bool) {
}

// Get the art cache bake count.
// Time O(1), space O(1).
std::size_t artCacheBakeCount() {
    return 0;
}

#endif // __EMSCRIPTEN__

} // namespace flix
