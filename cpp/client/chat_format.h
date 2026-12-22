#pragma once
// What the chat box's format bar does to the draft.
//
// The transcript already honours a player's own markup (shared/game/markup.h):
// <b>, <i>, <u>, <code>, <blink>, a colour and an <img> from a listed host. A
// player had to know the tags and type them. The format bar along the bottom
// of the open chat box (App::drawChatFormat) types them instead: each control
// wraps the selection, or drops an empty pair at the caret with the caret
// between them.
//
// Kept apart from the drawing so the editing can be tested without a window.
// Every tag is written in its shortest form the parser reads -- the draft is
// capped near 180 bytes, and a colour span spelled `<span style="color:
// #ff4444;">` would spend a sixth of it on one word.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstddef>
#include <cstdint>
#include <string>

#include "client/ui/text_input.h"

namespace flix {

enum class ChatFormat : std::uint8_t {
    Bold,
    Italic,
    Underline,
    Code,
    Blink,
    /// <font color=#rgb>, in the colour passed alongside.
    Colour,
    /// <img src="...">: the selection is the URL, or the caret lands between
    /// empty quotes for one to be pasted into.
    Image,
    /// Every tag inside the selection taken out -- the whole line's when
    /// nothing is selected.
    Clear,
};

/// The swatches the bar offers, left to right. Each channel is a doubled hex
/// digit, so the tag can spell it in three (#f44).
inline constexpr std::uint32_t kChatFormatColours[] = {
    0xFF4444u, 0xFFAA00u, 0xFFEE44u, 0x44DD44u, 0x44EEFFu, 0x4488FFu, 0xCC66FFu, 0xFF88CCu,
};
inline constexpr std::size_t kChatFormatColourCount =
    sizeof(kChatFormatColours) / sizeof(kChatFormatColours[0]);

/// "#f44" when every channel is a doubled digit, "#ff4411" otherwise.
/// Get the chat colour code.
/// Time O(bytes), space O(bytes) (amortized).
std::string chatColourCode(std::uint32_t rgb);

/// Applies `format` to `value` around `selection`, leaving the selection on the
/// same text inside the new tags (so a second style nests on the first).
///
/// A selection already wrapped in exactly that pair is unwrapped instead, so a
/// control pressed twice undoes itself; a colour pressed over another colour
/// replaces it. Returns false, changing nothing, when the result would not fit
/// in `maxBytes` or there was nothing to do.
/// Apply the chat format.
/// Time O(items * bytes + bytes^2), space O(bytes).
bool applyChatFormat(std::string& value, ui::TextSelection& selection, ChatFormat format,
                     std::uint32_t colour, std::size_t maxBytes);

/// `text` with every tag cut out -- "<" + optional "/" + a letter, through the
/// next ">". Character references and a bare "<" are left alone.
/// Remove markup from chat text.
/// Time O(bytes^2), space O(bytes) (amortized).
std::string stripChatTags(const std::string& text);

} // namespace flix
