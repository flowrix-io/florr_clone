// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/chat_format.h"

#include <cctype>

namespace flix {

namespace {

// Check whether the character is a letter.
// Time O(1), space O(1).
bool isLetter(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) != 0;
}

/// The end (one past '>') of the tag opening at `at`, or npos when the '<'
/// there starts no tag. The same test stripChatTags applies.
/// Get the tag end.
/// Time O(bytes), space O(1).
std::size_t tagEnd(const std::string& s, std::size_t at) {
    if (at >= s.size() || s[at] != '<') return std::string::npos;
    std::size_t i = at + 1;
    if (i < s.size() && s[i] == '/') ++i;
    if (i >= s.size() || !isLetter(s[i])) return std::string::npos;
    const std::size_t close = s.find('>', i);
    return close == std::string::npos ? std::string::npos : close + 1;
}

/// The start of an OPENING tag that ends exactly at `end`, or npos.
/// Look up the open tag ending at the given position.
/// Time O(bytes), space O(1).
std::size_t openTagEndingAt(const std::string& s, std::size_t end) {
    if (end == 0 || s[end - 1] != '>') return std::string::npos;
    const std::size_t open = s.rfind('<', end - 1);
    if (open == std::string::npos || open + 1 >= s.size() || s[open + 1] == '/') {
        return std::string::npos;
    }
    return tagEnd(s, open) == end ? open : std::string::npos;
}

/// The end of a CLOSING tag that starts exactly at `at`, or npos.
/// Look up the close tag at the given position.
/// Time O(bytes), space O(1).
std::size_t closeTagAt(const std::string& s, std::size_t at) {
    if (at + 1 >= s.size() || s[at] != '<' || s[at + 1] != '/') return std::string::npos;
    return tagEnd(s, at);
}

// Check for the expected prefix.
// Time O(bytes), space O(1).
bool startsWithAt(const std::string& s, std::size_t at, const std::string& prefix) {
    return at <= s.size() && s.compare(at, prefix.size(), prefix) == 0;
}

// Select the chat format.
// Time O(1), space O(1).
void select(ui::TextSelection& selection, std::size_t begin, std::size_t end) {
    selection.anchor = begin;
    selection.caret = end;
}

/// Wraps [begin, end) in open..close, or unwraps it when it is already wrapped
/// in exactly that pair.
/// Wrap the chat format.
/// Time O(bytes), space O(1) (amortized).
bool wrap(std::string& value, ui::TextSelection& selection, const std::string& open,
          const std::string& close, std::size_t maxBytes) {
    const std::size_t begin = selection.begin();
    const std::size_t end = selection.end();
    if (begin >= open.size() && startsWithAt(value, begin - open.size(), open) &&
        startsWithAt(value, end, close)) {
        value.erase(end, close.size());
        value.erase(begin - open.size(), open.size());
        select(selection, begin - open.size(), end - open.size());
        return true;
    }
    if (value.size() + open.size() + close.size() > maxBytes) return false;
    value.insert(end, close);
    value.insert(begin, open);
    select(selection, begin + open.size(), end + open.size());
    return true;
}

// Check the text color.
// Time O(bytes), space O(bytes).
bool colour(std::string& value, ui::TextSelection& selection, std::uint32_t rgb, std::size_t maxBytes) {
    const std::string open = "<font color=" + chatColourCode(rgb) + ">";
    const std::string close = "</font>";
    const std::size_t begin = selection.begin();
    const std::size_t end = selection.end();
    // Already in a colour: swap it for this one rather than nesting a second
    // span that would hide the first. The same colour again falls through to
    // wrap(), which takes the pair off.
    const std::size_t existing = openTagEndingAt(value, begin);
    if (existing != std::string::npos && startsWithAt(value, existing, "<font color=") &&
        startsWithAt(value, end, close) && value.compare(existing, begin - existing, open) != 0) {
        const std::size_t oldLength = begin - existing;
        if (value.size() - oldLength + open.size() > maxBytes) return false;
        value.replace(existing, oldLength, open);
        select(selection, existing + open.size(), existing + open.size() + (end - begin));
        return true;
    }
    return wrap(value, selection, open, close, maxBytes);
}

// Trim whitespace from both ends.
// Time O(bytes), space O(bytes).
std::string trimmed(const std::string& s) {
    std::size_t first = 0;
    std::size_t last = s.size();
    while (first < last && std::isspace(static_cast<unsigned char>(s[first])) != 0)
        ++first;
    while (last > first && std::isspace(static_cast<unsigned char>(s[last - 1])) != 0)
        --last;
    return s.substr(first, last - first);
}

// Check for an image.
// Time O(bytes), space O(bytes).
bool image(std::string& value, ui::TextSelection& selection, std::size_t maxBytes) {
    static const std::string kOpen = "<img src=\"";
    static const std::string kClose = "\">";
    const std::size_t begin = selection.begin();
    const std::size_t end = selection.end();
    const std::string url = trimmed(value.substr(begin, end - begin));
    // A selection that cannot be a URL inside quotes is not made into one.
    if (url.find_first_of("\"<>") != std::string::npos) return false;
    const std::string tag = kOpen + url + kClose;
    if (value.size() - (end - begin) + tag.size() > maxBytes) return false;
    value.replace(begin, end - begin, tag);
    // With no URL yet, the caret waits between the quotes for one to be
    // pasted; with one, it goes past the tag to carry on typing.
    selection.collapse(url.empty() ? begin + kOpen.size() : begin + tag.size());
    return true;
}

// Clear the chat format.
// Time O(items * bytes + bytes^2), space O(bytes).
bool clear(std::string& value, ui::TextSelection& selection) {
    std::size_t begin = selection.begin();
    std::size_t end = selection.end();
    if (begin == end) {
        begin = 0;
        end = value.size();
    }
    // A selection made of the text BETWEEN a pair -- which is what the bar
    // leaves selected after a style -- takes the pairs around it too.
    for (;;) {
        const std::size_t open = openTagEndingAt(value, begin);
        const std::size_t close = closeTagAt(value, end);
        if (open == std::string::npos || close == std::string::npos) break;
        begin = open;
        end = close;
    }
    const std::string inside = value.substr(begin, end - begin);
    const std::string plain = stripChatTags(inside);
    if (plain == inside) return false;
    value.replace(begin, end - begin, plain);
    if (selection.empty()) {
        selection.collapse(value.size());
    } else {
        select(selection, begin, begin + plain.size());
    }
    return true;
}

} // namespace

// Get the chat colour code.
// Time O(bytes), space O(bytes) (amortized).
std::string chatColourCode(std::uint32_t rgb) {
    static const char kHex[] = "0123456789abcdef";
    const unsigned channels[3] = {(rgb >> 16) & 0xFFu, (rgb >> 8) & 0xFFu, rgb & 0xFFu};
    bool doubled = true;
    for (const unsigned c : channels)
        doubled = doubled && (c >> 4) == (c & 0xFu);
    std::string out = "#";
    for (const unsigned c : channels) {
        out.push_back(kHex[c >> 4]);
        if (!doubled) out.push_back(kHex[c & 0xFu]);
    }
    return out;
}

// Apply the chat format.
// Time O(items * bytes + bytes^2), space O(bytes).
bool applyChatFormat(std::string& value, ui::TextSelection& selection, ChatFormat format,
                     std::uint32_t rgb, std::size_t maxBytes) {
    // A selection off the end -- the field's state outliving a draft that was
    // swapped under it -- is pulled back rather than indexed past.
    if (selection.caret > value.size()) selection.caret = value.size();
    if (selection.anchor > value.size()) selection.anchor = value.size();
    switch (format) {
        case ChatFormat::Bold:
            return wrap(value, selection, "<b>", "</b>", maxBytes);
        case ChatFormat::Italic:
            return wrap(value, selection, "<i>", "</i>", maxBytes);
        case ChatFormat::Underline:
            return wrap(value, selection, "<u>", "</u>", maxBytes);
        case ChatFormat::Code:
            return wrap(value, selection, "<code>", "</code>", maxBytes);
        case ChatFormat::Blink:
            return wrap(value, selection, "<blink>", "</blink>", maxBytes);
        case ChatFormat::Colour:
            return colour(value, selection, rgb, maxBytes);
        case ChatFormat::Image:
            return image(value, selection, maxBytes);
        case ChatFormat::Clear:
            return clear(value, selection);
    }
    return false;
}

// Remove markup from chat text.
// Time O(bytes^2), space O(bytes) (amortized).
std::string stripChatTags(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t end = tagEnd(text, at);
        if (end == std::string::npos) {
            out.push_back(text[at++]);
        } else {
            at = end;
        }
    }
    return out;
}

} // namespace flix
