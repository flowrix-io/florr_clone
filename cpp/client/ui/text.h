#pragma once
// Text rendering: the face, its glyph outlines and what a run measures.
//
// Glyphs are decoded to outlines, which is what makes the game's
// stroked-then-filled text possible: the outline is a real stroke of the glyph
// contour, at any size. Painting a run is paintRun's business (draw.h) -- the
// native build draws these outlines and keeps the pixels they produced
// (text_cache.h), the web build hands the run to the page's own text engine
// (text_atlas.h) -- but both lay text out by what this face measures.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <string>

#include "canvas.h"

namespace flix::ui {

/// The process-wide typeface: Ubuntu Bold, and nothing else. gardn loads only
/// the 700 weight, so every label it draws is bold whatever it asks for; one
/// face here is that same look, and measuring and painting cannot disagree
/// about which face a run is in.
class Fonts {
  public:
    /// Loads the bundled face, or a platform fallback, for its outlines. The
    /// web build loads nothing: the page draws the glyphs, and the face's
    /// metrics are compiled in (face_metrics.h). Returns false only when no
    /// usable font exists at all, in which case text draws as nothing and the
    /// caller should say so.
    /// Time O(bytes + items), space O(bytes).
    static bool init(const std::string& dataDir, std::string& errorOut);
    // Time O(1), space O(1).
    static bool ready();
    /// The staged content directory init() was given.
    /// Time O(1), space O(1).
    static const std::string& dataDirectory();
};

#if !defined(__EMSCRIPTEN__)
/// Appends `text`'s glyph outlines to `path`, with the pen starting at the
/// text origin. `x`/`y` are the origin, not a bounding box. Native only: the
/// web build has no outlines.
/// Time O(bytes + points), space O(points) (including the paths).
void appendGlyphs(Path2D& path, const std::string& text, double x, double baselineY, double size);
#endif

// Time O(bytes), space O(bytes) (fixed font table, including cache inserts).
double measure(const std::string& text, double size);
// Time O(1), space O(1).
double ascent(double size);
// Time O(1), space O(1).
double descent(double size);

} // namespace flix::ui
