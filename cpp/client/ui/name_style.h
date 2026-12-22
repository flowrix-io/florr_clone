#pragma once
// A player's name drawn in the name style they wear (shared/game/name_styles.h).
//
// Flat colours only, never a canvas gradient or shadow: the outline goes down
// once for the whole run, so the glyphs stay one connected word, and then each
// glyph is filled in its own colour at its own place in that run. A style
// whose glyphs all share one colour is a single ordinary text() call.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <cstdint>
#include <string>

#include "client/ui/draw.h"
#include "shared/game/name_styles.h"

namespace flix::ui {

/// text() for `s` in `style`, or exactly text() when `style` is null.
/// `base` sets the size, alignment and baseline; the style replaces its fill
/// and its outline colour.
/// Get the styled name.
/// Time O(bytes + T), space O(bytes + S) (including styled text rendering).
void styledName(Canvas&, const std::string& s, double x, double y, const TextStyle& base,
                const NameStyle* style, double timeSeconds);

/// The same, for the byte a body wears (RemoteEntity::nameStyle).
/// Get the styled name.
/// Time O(bytes + T), space O(bytes + S) (including styled text rendering).
inline void styledName(Canvas& canvas, const std::string& s, double x, double y, const TextStyle& base,
                       std::uint8_t worn, double timeSeconds) {
    styledName(canvas, s, x, y, base, nameStyleOf(worn), timeSeconds);
}

} // namespace flix::ui
