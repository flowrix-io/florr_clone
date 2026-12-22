// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "test.h"

#include "client/chat_format.h"
#include "shared/game/markup.h"

#include <string>

using flix::applyChatFormat;
using flix::ChatFormat;
using flix::ui::TextSelection;

// The chat box's format bar: what each control does to the draft and to the
// selection it leaves behind.

namespace {

// Get the range.
// Time O(1), space O(1).
TextSelection range(std::size_t begin, std::size_t end) {
    TextSelection s;
    s.anchor = begin;
    s.caret = end;
    return s;
}

constexpr std::size_t kRoom = 180;

} // namespace

// Check that chat format wraps the selection and keeps it on the text.
// Time O(items * bytes + bytes^2), space O(bytes).
TEST(chat_format_wraps_the_selection_and_keeps_it_on_the_text) {
    std::string draft = "say hello now";
    TextSelection sel = range(4, 9);
    CHECK(applyChatFormat(draft, sel, ChatFormat::Bold, 0, kRoom));
    CHECK_EQ(draft, std::string("say <b>hello</b> now"));
    CHECK_EQ(sel.of(draft), std::string("hello"));
}

// Check that chat format with no selection leaves the caret inside an empty pair.
// Time O(items * bytes + bytes^2), space O(bytes).
TEST(chat_format_with_no_selection_leaves_the_caret_inside_an_empty_pair) {
    std::string draft = "hi ";
    TextSelection sel = range(3, 3);
    CHECK(applyChatFormat(draft, sel, ChatFormat::Italic, 0, kRoom));
    CHECK_EQ(draft, std::string("hi <i></i>"));
    CHECK(sel.empty());
    CHECK_EQ(sel.caret, std::size_t{6});
}

// Check that chat format pressed twice undoes itself.
// Time O(items * bytes + bytes^2), space O(bytes).
TEST(chat_format_pressed_twice_undoes_itself) {
    std::string draft = "hello";
    TextSelection sel = range(0, 5);
    CHECK(applyChatFormat(draft, sel, ChatFormat::Underline, 0, kRoom));
    CHECK(applyChatFormat(draft, sel, ChatFormat::Underline, 0, kRoom));
    CHECK_EQ(draft, std::string("hello"));
    CHECK_EQ(sel.of(draft), std::string("hello"));
}

// Check that chat format styles nest on the same selection.
// Time O(bytes + T), space O(bytes + S) (including applyChatFormat() and parseMarkup()).
TEST(chat_format_styles_nest_on_the_same_selection) {
    std::string draft = "wow";
    TextSelection sel = range(0, 3);
    CHECK(applyChatFormat(draft, sel, ChatFormat::Bold, 0, kRoom));
    CHECK(applyChatFormat(draft, sel, ChatFormat::Blink, 0, kRoom));
    CHECK_EQ(draft, std::string("<b><blink>wow</blink></b>"));
    const auto spans = flix::parseMarkup(draft);
    CHECK_EQ(spans.size(), std::size_t{1});
    CHECK(spans[0].bold && spans[0].blink);
}

// Check that chat format colour is short and is read back by the parser.
// Time O(bytes + T), space O(bytes + S) (including applyChatFormat() and parseMarkup()).
TEST(chat_format_colour_is_short_and_is_read_back_by_the_parser) {
    CHECK_EQ(flix::chatColourCode(0xFF4444u), std::string("#f44"));
    CHECK_EQ(flix::chatColourCode(0x123456u), std::string("#123456"));
    std::string draft = "red";
    TextSelection sel = range(0, 3);
    CHECK(applyChatFormat(draft, sel, ChatFormat::Colour, 0xFF4444u, kRoom));
    CHECK_EQ(draft, std::string("<font color=#f44>red</font>"));
    const auto spans = flix::parseMarkup(draft);
    CHECK_EQ(spans.size(), std::size_t{1});
    CHECK(spans[0].hasColor);
    CHECK_EQ(spans[0].color, 0xFF4444u);
}

// Check that chat format a second colour replaces the first.
// Time O(items * bytes + bytes^2), space O(bytes).
TEST(chat_format_a_second_colour_replaces_the_first) {
    std::string draft = "hue";
    TextSelection sel = range(0, 3);
    CHECK(applyChatFormat(draft, sel, ChatFormat::Colour, 0xFF4444u, kRoom));
    CHECK(applyChatFormat(draft, sel, ChatFormat::Colour, 0x4488FFu, kRoom));
    CHECK_EQ(draft, std::string("<font color=#48f>hue</font>"));
    CHECK_EQ(sel.of(draft), std::string("hue"));
    CHECK(applyChatFormat(draft, sel, ChatFormat::Colour, 0x4488FFu, kRoom));
    CHECK_EQ(draft, std::string("hue"));
}

// Check that chat format image takes the selection as its URL.
// Time O(items * bytes + bytes^2), space O(bytes).
TEST(chat_format_image_takes_the_selection_as_its_url) {
    std::string draft = "look https://media.tenor.com/x.gif";
    TextSelection sel = range(5, draft.size());
    CHECK(applyChatFormat(draft, sel, ChatFormat::Image, 0, kRoom));
    CHECK_EQ(draft, std::string("look <img src=\"https://media.tenor.com/x.gif\">"));
    CHECK_EQ(sel.caret, draft.size());
}

// Check that chat format image with no URL waits between the quotes.
// Time O(items * bytes + bytes^2), space O(bytes).
TEST(chat_format_image_with_no_url_waits_between_the_quotes) {
    std::string draft;
    TextSelection sel;
    CHECK(applyChatFormat(draft, sel, ChatFormat::Image, 0, kRoom));
    CHECK_EQ(draft, std::string("<img src=\"\">"));
    CHECK_EQ(sel.caret, std::size_t{10});
}

// Check that chat format refuses what would not fit.
// Time O(items * bytes + bytes^2), space O(bytes).
TEST(chat_format_refuses_what_would_not_fit) {
    std::string draft(178, 'a');
    TextSelection sel = range(0, 4);
    CHECK(!applyChatFormat(draft, sel, ChatFormat::Bold, 0, kRoom));
    CHECK_EQ(draft, std::string(178, 'a'));
    CHECK_EQ(sel.of(draft), std::string("aaaa"));
}

// Check that chat format clear takes the tags around the selection too.
// Time O(items * bytes + bytes^2), space O(bytes).
TEST(chat_format_clear_takes_the_tags_around_the_selection_too) {
    std::string draft = "a <b><i>bold</i></b> c";
    TextSelection sel = range(8, 12);   // "bold"
    CHECK_EQ(sel.of(draft), std::string("bold"));
    CHECK(applyChatFormat(draft, sel, ChatFormat::Clear, 0, kRoom));
    CHECK_EQ(draft, std::string("a bold c"));
    CHECK_EQ(sel.of(draft), std::string("bold"));
}

// Check that chat format clear with nothing selected cleans the whole line.
// Time O(items * bytes + bytes^2), space O(bytes).
TEST(chat_format_clear_with_nothing_selected_cleans_the_whole_line) {
    std::string draft = "<b>x</b> 1 < 2 <font color=#f44>y</font>";
    TextSelection sel = range(3, 3);
    CHECK(applyChatFormat(draft, sel, ChatFormat::Clear, 0, kRoom));
    CHECK_EQ(draft, std::string("x 1 < 2 y"));
    CHECK_EQ(sel.caret, draft.size());
}
