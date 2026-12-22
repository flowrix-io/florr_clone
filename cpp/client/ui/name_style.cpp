// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "client/ui/name_style.h"

#include <algorithm>
#include <cstddef>

#include "client/ui/text.h"

namespace flix::ui {

namespace {

/// The byte length of the UTF-8 sequence `lead` starts; a stray continuation
/// byte counts as one, so a malformed name still advances.
/// Get the sequence length.
/// Time O(1), space O(1).
std::size_t sequenceLength(unsigned char lead) {
    if (lead >= 0xF0) return 4;
    if (lead >= 0xE0) return 3;
    if (lead >= 0xC0) return 2;
    return 1;
}

} // namespace

// Get the styled name.
// Time O(bytes + T), space O(bytes + S) (including styled text rendering).
void styledName(Canvas& canvas, const std::string& s, double x, double y, const TextStyle& base,
                const NameStyle* style, double timeSeconds) {
    if (style == nullptr) {
        text(canvas, s, x, y, base);
        return;
    }
    TextStyle outlined = base;
    outlined.stroke = style->rim;
    if (nameStyleUniform(*style)) {
        outlined.fill = nameStyleColor(*style, 0.0, timeSeconds);
        text(canvas, s, x, y, outlined);
        return;
    }
    if (s.empty() || !Fonts::ready()) return;

    // The outline of the whole run first, with no fill, so no glyph's outline
    // can eat into the fill of the glyph beside it.
    const Vec2 pen = textPen(s, x, y, outlined);
    paintRun(canvas, s, pen.x, pen.y, outlined, 1.0, 0.0);

    TextStyle glyph = outlined;
    glyph.strokeWidth = 0;
    const double total = measure(s, base.size);
    for (std::size_t at = 0; at < s.size();) {
        const std::size_t length =
            std::min(sequenceLength(static_cast<unsigned char>(s[at])), s.size() - at);
        const std::string one = s.substr(at, length);
        if (one != " ") {
            const double left = measure(s.substr(0, at), base.size);
            const double width = measure(one, base.size);
            const double along = total > 0 ? (left + width * 0.5) / total : 0.5;
            glyph.fill = nameStyleColor(*style, along, timeSeconds);
            paintRun(canvas, one, pen.x + left, pen.y, glyph);
        }
        at += length;
    }
}

} // namespace flix::ui
