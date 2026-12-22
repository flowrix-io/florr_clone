#pragma once
// The native build's stand-in for a browser's glyph cache.
//
// A browser keeps rasterized glyphs and reuses them; this client hands the
// rasterizer a freshly built Path2D of contours for every run, every frame,
// and then STROKES it as well as filling it. Measured in a game frame, that
// was half the frame -- and four fifths of it was the stroke pass, whose
// outline over a whole run puts hundreds of crossings on every scanline for
// the coverage walk to sort.
//
// So a run that has been drawn once is kept as the pixels it produced, keyed
// by everything that decides those pixels, and blitted next time. See
// paintRunCached for what "everything" is and why the key can be finite.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// n bounds the size of each input or loop range, including nested ranges.
#include <string>

#include "canvas.h"

#include "client/ui/draw.h"

#ifndef __EMSCRIPTEN__

namespace flix::ui {

/// Paints a run through the raster cache. Returns false when this run cannot
/// be cached -- a rotated, skewed or non-uniform transform, a size outside the
/// range worth baking, or geometry the bounds pass does not recognise -- in
/// which case the caller must draw it directly instead.
///
/// `strokeWidth` is already resolved (the caller has applied the size ratio).
/// Render the run cached.
/// Time O(n^2), space O(bytes + points) (expected).
bool paintRunCached(Canvas& canvas, const std::string& s, double penX, double baseline,
                    const TextStyle& style, double strokeWidth, double strokeAlpha, double fillAlpha,
                    bool fillFirst);

/// Builds the run's outlines and strokes then fills them, straight onto the
/// canvas. What the cache bakes with, and what the caller falls back to.
/// Render the run direct.
/// Time O(bytes + points), space O(points + bytes).
void paintRunDirect(Canvas& canvas, const std::string& s, double penX, double baseline,
                    const TextStyle& style, double strokeWidth, double strokeAlpha, double fillAlpha,
                    bool fillFirst);

/// Drops every entry, so that a test starts from an empty cache. Nothing in
/// the client needs it: the face never changes once loaded, and the display
/// scale is part of the key already.
/// Clear the text cache.
/// Time O(entries), space O(1).
void clearTextCache();

/// Entries held and the bytes they occupy, for the tests.
/// Update the text cache stats.
/// Time O(1), space O(1).
void textCacheStats(std::size_t& entries, std::size_t& bytes);

} // namespace flix::ui

#endif // __EMSCRIPTEN__
