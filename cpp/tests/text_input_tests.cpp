// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// n bounds the size of each input or loop range, including nested ranges.
#include "test.h"

#include "client/ui/text.h"
#include "client/ui/text_input.h"
#include "render_rig.h"

#include <cmath>
#include <string>

using flix::ui::editText;
using flix::ui::followCaret;
using flix::ui::TextEditFrame;
using flix::ui::TextEditOptions;
using flix::ui::TextEditResult;
using flix::ui::TextFieldState;
using flix::ui::TextSelection;
using flix::ui::utf8Next;
using flix::ui::utf8Prev;
using flix::ui::wordBegin;
using flix::ui::wordEnd;

// The one keyboard path every text field in the client runs through.
//
// These are frame-by-frame tests on purpose. An early version of this code
// re-seated the caret at the top of every frame with
// utf8Prev(utf8Next(caret)) -- identity in the middle of a string, but a whole
// character backwards at the END of one, which is where an append-only field's
// caret always is. Every field in the game typed in reverse, and none of the
// pure helpers was wrong, so nothing short of driving successive frames could
// have caught it.

namespace {

/// One frame carrying only typed text.
/// Get the typed.
/// Time O(bytes), space O(bytes).
TextEditFrame typed(const std::string& text) {
    TextEditFrame frame;
    frame.typed = text;
    return frame;
}

/// Types `text` one character per frame, as a keyboard actually delivers it.
/// Set up the type out.
/// Time O(n^3), space O(bytes).
void typeOut(std::string& value, TextSelection& selection, const std::string& text,
             const TextEditOptions& options = {}) {
    for (const char c : text) editText(typed(std::string(1, c)), value, selection, options);
}

/// A selection anchored at `from` and dragged to `to`.
/// Get the spanning.
/// Time O(1), space O(1).
TextSelection spanning(std::size_t from, std::size_t to) {
    TextSelection selection;
    selection.anchor = from;
    selection.caret = to;
    return selection;
}

const std::string kEAcute = "\xc3\xa9";        // U+00E9, two bytes
const std::string kStar = "\xe2\x98\x85";      // U+2605, three bytes

} // namespace

// --- typing and the caret ---------------------------------------------------

// Check that typing appends in order.
// Time O(n^3), space O(bytes).
TEST(typing_appends_in_order) {
    std::string value;
    TextSelection selection;
    typeOut(value, selection, "hello");
    CHECK_EQ(value, std::string("hello"));
    CHECK_EQ(selection.caret, value.size());
    CHECK(selection.empty());
}

// Check that an idle frame leaves the caret alone.
// Time O(events * bytes), space O(bytes).
TEST(an_idle_frame_leaves_the_caret_alone) {
    // The reversed-typing regression, in one assertion: with the caret at the
    // end of the value, a frame that carries nothing must not move it.
    std::string value = "abc";
    TextSelection selection;
    selection.collapse(value.size());
    editText(TextEditFrame{}, value, selection, {});
    CHECK_EQ(selection.caret, std::size_t{3});
    editText(TextEditFrame{}, value, selection, {});
    CHECK_EQ(selection.caret, std::size_t{3});
    CHECK_EQ(value, std::string("abc"));
}

// Check that typing continues after a multibyte character.
// Time O(n^3), space O(bytes).
TEST(typing_continues_after_a_multibyte_character) {
    std::string value;
    TextSelection selection;
    typeOut(value, selection, "a");
    editText(typed(kEAcute), value, selection, {});
    editText(typed(kStar), value, selection, {});
    editText(typed("z"), value, selection, {});
    CHECK_EQ(value, "a" + kEAcute + kStar + "z");
    CHECK_EQ(selection.caret, value.size());
}

// Check that typing inserts at the caret.
// Time O(events * bytes), space O(bytes).
TEST(typing_inserts_at_the_caret) {
    std::string value = "ac";
    TextSelection selection;
    selection.collapse(1);
    editText(typed("b"), value, selection, {});
    CHECK_EQ(value, std::string("abc"));
    CHECK_EQ(selection.caret, std::size_t{2});
}

// Check that a caret inside a character snaps to its start.
// Time O(events * bytes), space O(bytes).
TEST(a_caret_inside_a_character_snaps_to_its_start) {
    std::string value = "a" + kEAcute + "b";     // byte 2 is a continuation
    TextSelection selection;
    selection.collapse(2);
    editText(TextEditFrame{}, value, selection, {});
    CHECK_EQ(selection.caret, std::size_t{1});
}

// Check that a caret past the end is pulled back.
// Time O(events * bytes), space O(bytes).
TEST(a_caret_past_the_end_is_pulled_back) {
    std::string value = "abc";
    TextSelection selection;
    selection.collapse(99);
    editText(TextEditFrame{}, value, selection, {});
    CHECK_EQ(selection.caret, std::size_t{3});
}

// Check that backspace erases a whole character.
// Time O(events * bytes), space O(bytes).
TEST(backspace_erases_a_whole_character) {
    std::string value = "a" + kStar;
    TextSelection selection;
    selection.collapse(value.size());
    TextEditFrame frame;
    frame.backspace = true;
    CHECK(editText(frame, value, selection, {}).changed);
    CHECK_EQ(value, std::string("a"));
    CHECK_EQ(selection.caret, std::size_t{1});
}

// Check that a phone keyboards correction erases before it inserts.
// Time O(events * bytes), space O(bytes).
TEST(a_phone_keyboards_correction_erases_before_it_inserts) {
    // What Android sends for autocorrect: not keys, but "take back two, put
    // in three" -- "helo " becomes "hello ". Inserting first and erasing
    // after, which is the order a Backspace key and typing share, would eat
    // the correction it had just made.
    std::string value = "say helo ";
    TextSelection selection;
    selection.collapse(value.size());
    TextEditFrame frame;
    frame.eraseBefore = 2;
    frame.typed = "lo ";
    editText(frame, value, selection);
    CHECK_EQ(value, std::string("say hello "));
    CHECK_EQ(selection.caret, value.size());
}

// Check that a phone keyboards erase counts characters not bytes.
// Time O(events * bytes), space O(bytes).
TEST(a_phone_keyboards_erase_counts_characters_not_bytes) {
    std::string value = "caf" + kEAcute + kStar;
    TextSelection selection;
    selection.collapse(value.size());
    TextEditFrame frame;
    frame.eraseBefore = 2;
    editText(frame, value, selection);
    CHECK_EQ(value, std::string("caf"));

    // Past the start it stops, rather than wrapping or underflowing.
    frame.eraseBefore = 10;
    editText(frame, value, selection);
    CHECK_EQ(value, std::string());
    CHECK_EQ(selection.caret, std::size_t(0));
}

// Check that delete erases forward.
// Time O(events * bytes), space O(bytes).
TEST(delete_erases_forward) {
    std::string value = "a" + kStar + "b";
    TextSelection selection;
    selection.collapse(1);
    TextEditFrame frame;
    frame.erase = true;
    editText(frame, value, selection, {});
    CHECK_EQ(value, std::string("ab"));
    CHECK_EQ(selection.caret, std::size_t{1});
}

// Check that arrows step by character not byte.
// Time O(events * bytes), space O(bytes).
TEST(arrows_step_by_character_not_byte) {
    std::string value = "a" + kStar + "b";
    TextSelection selection;
    TextEditFrame right;
    right.right = true;
    editText(right, value, selection, {});
    CHECK_EQ(selection.caret, std::size_t{1});
    editText(right, value, selection, {});
    CHECK_EQ(selection.caret, std::size_t{4});     // the whole 3-byte sequence
    TextEditFrame left;
    left.left = true;
    editText(left, value, selection, {});
    CHECK_EQ(selection.caret, std::size_t{1});
}

// --- selection --------------------------------------------------------------

// Check that shift arrows grow a selection and a bare arrow drops it.
// Time O(events * bytes), space O(bytes).
TEST(shift_arrows_grow_a_selection_and_a_bare_arrow_drops_it) {
    std::string value = "hello";
    TextSelection selection;

    TextEditFrame shiftRight;
    shiftRight.right = true;
    shiftRight.shift = true;
    editText(shiftRight, value, selection, {});
    editText(shiftRight, value, selection, {});
    CHECK_EQ(selection.begin(), std::size_t{0});
    CHECK_EQ(selection.end(), std::size_t{2});
    CHECK_EQ(selection.of(value), std::string("he"));

    // Unshifted, the caret goes to the selection's far edge rather than one
    // step past where it happened to be.
    TextEditFrame right;
    right.right = true;
    editText(right, value, selection, {});
    CHECK(selection.empty());
    CHECK_EQ(selection.caret, std::size_t{2});
}

// Check that a selection reverses through its anchor.
// Time O(events * bytes), space O(bytes).
TEST(a_selection_reverses_through_its_anchor) {
    std::string value = "hello";
    TextSelection selection;
    selection.collapse(3);

    TextEditFrame shiftLeft;
    shiftLeft.left = true;
    shiftLeft.shift = true;
    editText(shiftLeft, value, selection, {});
    editText(shiftLeft, value, selection, {});
    CHECK_EQ(selection.of(value), std::string("el"));
    CHECK_EQ(selection.caret, std::size_t{1});
    CHECK_EQ(selection.anchor, std::size_t{3});
}

// Check that shift home and end select to the edges.
// Time O(events * bytes), space O(bytes).
TEST(shift_home_and_end_select_to_the_edges) {
    std::string value = "abcdef";
    TextSelection selection;
    selection.collapse(3);

    TextEditFrame shiftHome;
    shiftHome.home = true;
    shiftHome.shift = true;
    editText(shiftHome, value, selection, {});
    CHECK_EQ(selection.of(value), std::string("abc"));

    selection.collapse(3);
    TextEditFrame shiftEnd;
    shiftEnd.end = true;
    shiftEnd.shift = true;
    editText(shiftEnd, value, selection, {});
    CHECK_EQ(selection.of(value), std::string("def"));
}

// Check that select all takes the whole value.
// Time O(events * bytes), space O(bytes).
TEST(select_all_takes_the_whole_value) {
    std::string value = "abcdef";
    TextSelection selection;
    TextEditFrame frame;
    frame.selectAll = true;
    editText(frame, value, selection, {});
    CHECK_EQ(selection.of(value), value);
}

// Check that typing over a selection replaces it.
// Time O(events * bytes), space O(bytes).
TEST(typing_over_a_selection_replaces_it) {
    std::string value = "hello world";
    TextSelection selection = spanning(0, 5);
    editText(typed("bye"), value, selection, {});
    CHECK_EQ(value, std::string("bye world"));
    CHECK_EQ(selection.caret, std::size_t{3});
    CHECK(selection.empty());
}

// Check that a paste over a full field replaces rather than being refused.
// Time O(events * bytes), space O(bytes).
TEST(a_paste_over_a_full_field_replaces_rather_than_being_refused) {
    // Room is measured against what is left AFTER the selection goes, or
    // selecting a full field and pasting would do nothing at all.
    TextEditOptions options;
    options.maxBytes = 5;
    std::string value = "aaaaa";
    TextSelection selection;
    selection.selectAll(value);
    TextEditFrame frame;
    frame.pasted = "bbbbb";
    editText(frame, value, selection, options);
    CHECK_EQ(value, std::string("bbbbb"));
}

// Check that backspace and delete take the selection whole.
// Time O(events * bytes), space O(bytes).
TEST(backspace_and_delete_take_the_selection_whole) {
    std::string value = "hello world";
    TextSelection selection = spanning(5, 11);
    TextEditFrame frame;
    frame.backspace = true;
    editText(frame, value, selection, {});
    CHECK_EQ(value, std::string("hello"));
    CHECK_EQ(selection.caret, std::size_t{5});

    value = "hello world";
    selection = spanning(0, 6);
    TextEditFrame del;
    del.erase = true;
    editText(del, value, selection, {});
    CHECK_EQ(value, std::string("world"));
    CHECK_EQ(selection.caret, std::size_t{0});
}

// Check that copy takes the selection when there is one.
// Time O(events * bytes), space O(bytes).
TEST(copy_takes_the_selection_when_there_is_one) {
    std::string value = "hello world";
    TextSelection selection = spanning(6, 11);
    TextEditFrame frame;
    frame.copy = true;
    const TextEditResult result = editText(frame, value, selection, {});
    CHECK_EQ(result.clipboard, std::string("world"));
    CHECK(!result.changed);
    CHECK_EQ(value, std::string("hello world"));
}

// Check that copy with nothing selected takes nothing.
// Time O(events * bytes), space O(bytes).
TEST(copy_with_nothing_selected_takes_nothing) {
    // Deliberately NOT "the whole field". A field holds the caret for as long
    // as it is focused -- the chat box, the whole time it is open -- and a
    // Ctrl+C that copied its empty draft would overwrite whatever the player
    // had just highlighted in the transcript behind it.
    std::string value = "code-42";
    TextSelection selection;
    selection.collapse(value.size());
    TextEditFrame frame;
    frame.copy = true;
    const TextEditResult result = editText(frame, value, selection, {});
    CHECK_EQ(result.clipboard, std::string(""));
    CHECK(!result.changed);
    CHECK_EQ(value, std::string("code-42"));
}

// Check that cut removes what it copied.
// Time O(events * bytes), space O(bytes).
TEST(cut_removes_what_it_copied) {
    std::string value = "hello world";
    TextSelection selection = spanning(0, 6);
    TextEditFrame frame;
    frame.cut = true;
    const TextEditResult result = editText(frame, value, selection, {});
    CHECK_EQ(result.clipboard, std::string("hello "));
    CHECK(result.changed);
    CHECK_EQ(value, std::string("world"));
    CHECK_EQ(selection.caret, std::size_t{0});

    // With nothing selected there is nothing to cut, and the value stands.
    selection.collapse(value.size());
    const TextEditResult again = editText(frame, value, selection, {});
    CHECK_EQ(again.clipboard, std::string(""));
    CHECK_EQ(value, std::string("world"));
}

// Check that a masked field refuses to copy itself.
// Time O(events * bytes), space O(bytes).
TEST(a_masked_field_refuses_to_copy_itself) {
    TextEditOptions options;
    options.copyable = false;
    std::string value = "hunter2";
    TextSelection selection;
    selection.selectAll(value);

    TextEditFrame copy;
    copy.copy = true;
    CHECK_EQ(editText(copy, value, selection, options).clipboard, std::string(""));

    TextEditFrame cut;
    cut.cut = true;
    editText(cut, value, selection, options);
    CHECK_EQ(value, std::string("hunter2"));

    // Pasting INTO one is still allowed: reading the field back out is what a
    // mask is there to stop.
    selection.collapse(value.size());
    TextEditFrame paste;
    paste.pasted = "!";
    editText(paste, value, selection, options);
    CHECK_EQ(value, std::string("hunter2!"));
}

// Check that a word is a run of word bytes or a run of anything else.
// Time O(iterations * bytes + bytes^2), space O(1).
TEST(a_word_is_a_run_of_word_bytes_or_a_run_of_anything_else) {
    const std::string s = "one two-three";
    CHECK_EQ(wordBegin(s, 5), std::size_t{4});
    CHECK_EQ(wordEnd(s, 5), std::size_t{7});
    // A boundary is ambiguous, and the character BEFORE it wins when it is a
    // word one -- so a click at the end of "two" takes "two", not the dash.
    CHECK_EQ(wordBegin(s, 7), std::size_t{4});
    CHECK_EQ(wordEnd(s, 7), std::size_t{7});
    CHECK_EQ(wordBegin(s, 3), std::size_t{0});
    CHECK_EQ(wordEnd(s, 0), std::size_t{3});
    // A run of separators is still a "word" when nothing else is beside it.
    const std::string gaps = "a  b";
    CHECK_EQ(wordBegin(gaps, 2), std::size_t{1});
    CHECK_EQ(wordEnd(gaps, 2), std::size_t{3});
}

// --- filters and limits -----------------------------------------------------

// Check that the byte cap stops typing and trims a paste.
// Time O(n^3), space O(bytes).
TEST(the_byte_cap_stops_typing_and_trims_a_paste) {
    TextEditOptions options;
    options.maxBytes = 4;

    std::string value;
    TextSelection selection;
    typeOut(value, selection, "abcdef", options);
    CHECK_EQ(value, std::string("abcd"));

    // A paste is cut on a character boundary rather than mid-sequence, and it
    // is TRUNCATED rather than sieved: the first character that will not fit
    // ends the paste, instead of being skipped so a later, smaller one can
    // slip in ahead of the text it followed.
    TextEditOptions wider;
    wider.maxBytes = 6;
    std::string room4 = "ab";
    TextSelection at4;
    at4.collapse(room4.size());
    TextEditFrame frame;
    frame.pasted = kStar + "z";
    editText(frame, room4, at4, wider);
    CHECK_EQ(room4, "ab" + kStar + "z");
    CHECK_EQ(at4.caret, room4.size());

    wider.maxBytes = 5;
    std::string room3 = "ab";
    TextSelection at3;
    at3.collapse(room3.size());
    editText(frame, room3, at3, wider);
    CHECK_EQ(room3, "ab" + kStar);

    std::string room2 = "ab";
    TextSelection at2;
    at2.collapse(room2.size());
    editText(frame, room2, at2, options);
    CHECK_EQ(room2, std::string("ab"));
}

// Check that ASCII only drops wider characters.
// Time O(events * bytes), space O(bytes).
TEST(ascii_only_drops_wider_characters) {
    TextEditOptions options;
    options.asciiOnly = true;
    std::string value;
    TextSelection selection;
    TextEditFrame frame;
    frame.pasted = "na" + kEAcute + "ve!";
    editText(frame, value, selection, options);
    CHECK_EQ(value, std::string("nave!"));
    CHECK_EQ(selection.caret, value.size());
}

// Check that a paste is filtered for the kind of field.
// Time O(events * bytes), space O(bytes).
TEST(a_paste_is_filtered_for_the_kind_of_field) {
    TextEditFrame frame;
    frame.pasted = "one\r\ntwo\tthree";

    std::string single;
    TextSelection selection;
    editText(frame, single, selection, {});
    CHECK_EQ(single, std::string("onetwothree"));

    TextEditOptions options;
    options.multiline = true;
    std::string multi;
    TextSelection other;
    editText(frame, multi, other, options);
    CHECK_EQ(multi, std::string("one\ntwothree"));
}

// Check that control characters never reach the value.
// Time O(events * bytes), space O(bytes).
TEST(control_characters_never_reach_the_value) {
    std::string value;
    TextSelection selection;
    TextEditFrame frame;
    frame.typed = std::string("a\tb\x01") + "\x7f" + "c";
    editText(frame, value, selection, {});
    CHECK_EQ(value, std::string("abc"));
}

// --- multiline --------------------------------------------------------------

// Check that enter is a newline only in a multiline field.
// Time O(events * bytes), space O(bytes).
TEST(enter_is_a_newline_only_in_a_multiline_field) {
    TextEditFrame frame;
    frame.enter = true;

    std::string single = "ab";
    TextSelection selection;
    selection.collapse(single.size());
    CHECK(!editText(frame, single, selection, {}).changed);
    CHECK_EQ(single, std::string("ab"));

    TextEditOptions options;
    options.multiline = true;
    std::string multi = "ab";
    TextSelection other;
    other.collapse(multi.size());
    CHECK(editText(frame, multi, other, options).changed);
    CHECK_EQ(multi, std::string("ab\n"));
}

// Check that home and end are the lines ends when multiline.
// Time O(events * bytes), space O(bytes).
TEST(home_and_end_are_the_lines_ends_when_multiline) {
    TextEditOptions options;
    options.multiline = true;
    std::string value = "one\ntwo";
    TextSelection selection;
    selection.collapse(5);                  // inside "two"

    TextEditFrame home;
    home.home = true;
    editText(home, value, selection, options);
    CHECK_EQ(selection.caret, std::size_t{4});

    TextEditFrame end;
    end.end = true;
    editText(end, value, selection, options);
    CHECK_EQ(selection.caret, std::size_t{7});

    // A single-line field reads both as the value's ends instead.
    selection.collapse(2);
    editText(home, value, selection, {});
    CHECK_EQ(selection.caret, std::size_t{0});
    editText(end, value, selection, {});
    CHECK_EQ(selection.caret, value.size());
}

// Check that up and down keep the column.
// Time O(events * bytes), space O(bytes).
TEST(up_and_down_keep_the_column) {
    TextEditOptions options;
    options.multiline = true;
    std::string value = "abcd\nef\nghij";
    TextSelection selection;
    selection.collapse(3);                  // "abc|d"

    TextEditFrame down;
    down.down = true;
    editText(down, value, selection, options);
    // The middle line is shorter than the column, so the caret parks at its end.
    CHECK_EQ(selection.caret, std::size_t{7});

    editText(down, value, selection, options);
    CHECK_EQ(selection.caret, std::size_t{10});       // "gh|ij", column 2

    TextEditFrame up;
    up.up = true;
    editText(up, value, selection, options);
    CHECK_EQ(selection.caret, std::size_t{7});
}

// Check that shift down selects across lines.
// Time O(events * bytes), space O(bytes).
TEST(shift_down_selects_across_lines) {
    TextEditOptions options;
    options.multiline = true;
    std::string value = "one\ntwo\nthree";
    TextSelection selection;
    TextEditFrame frame;
    frame.down = true;
    frame.shift = true;
    editText(frame, value, selection, options);
    CHECK_EQ(selection.of(value), std::string("one\n"));
}

// Check that up and down go to the ends of a single line field.
// Time O(events * bytes), space O(bytes).
TEST(up_and_down_go_to_the_ends_of_a_single_line_field) {
    // What a browser's <input> does: there is no line to move to, so the
    // caret goes to that end of the value.
    std::string value = "abcd";
    TextSelection selection;
    selection.collapse(2);
    TextEditFrame up;
    up.up = true;
    editText(up, value, selection, {});
    CHECK_EQ(selection.caret, std::size_t{0});
    CHECK(selection.empty());

    TextEditFrame down;
    down.down = true;
    editText(down, value, selection, {});
    CHECK_EQ(selection.caret, value.size());
    CHECK(selection.empty());

    // Shift extends to the end like any other caret move.
    selection.collapse(1);
    TextEditFrame shiftUp = up;
    shiftUp.shift = true;
    editText(shiftUp, value, selection, {});
    CHECK_EQ(selection.of(value), std::string("a"));
}

// Check that up on the first line and down on the last go to the ends.
// Time O(events * bytes), space O(bytes).
TEST(up_on_the_first_line_and_down_on_the_last_go_to_the_ends) {
    TextEditOptions options;
    options.multiline = true;
    std::string value = "abcd\nef";
    TextSelection selection;
    selection.collapse(2);                  // "ab|cd", the first line

    TextEditFrame up;
    up.up = true;
    editText(up, value, selection, options);
    CHECK_EQ(selection.caret, std::size_t{0});

    selection.collapse(6);                  // "e|f", the last line
    TextEditFrame down;
    down.down = true;
    editText(down, value, selection, options);
    CHECK_EQ(selection.caret, value.size());
}

// Check that up and down can be left to the fields owner.
// Time O(events * bytes), space O(bytes).
TEST(up_and_down_can_be_left_to_the_fields_owner) {
    // The chat line hands its arrows to the command list while that is open.
    TextEditOptions options;
    options.upDown = false;
    std::string value = "/adm";
    TextSelection selection;
    selection.collapse(2);
    TextEditFrame frame;
    frame.up = true;
    editText(frame, value, selection, options);
    CHECK_EQ(selection.caret, std::size_t{2});
    frame.up = false;
    frame.down = true;
    editText(frame, value, selection, options);
    CHECK_EQ(selection.caret, std::size_t{2});
}

// --- scrolling ---------------------------------------------------------------

namespace {

/// followCaret measures, and `measure` answers 0 with no typeface loaded --
/// every check below would pass with the view never moving.
/// Check whether the fonts are loaded.
/// Time O(bytes + items), space O(bytes).
bool fontsLoaded() { return flix::testsupport::fontsReady(); }

constexpr double kScrollSize = 14.0;

// Get the width.
// Time O(bytes), space O(bytes).
double widthOf(const std::string& text) { return flix::ui::measure(text, kScrollSize); }

} // namespace

// Check that the view only moves when the caret would leave it.
// Time O(bytes + items), space O(bytes).
TEST(the_view_only_moves_when_the_caret_would_leave_it) {
    CHECK(fontsLoaded());
    const std::string value = "the quick brown fox jumps over the lazy dog";
    const double span = widthOf("the quick brown");
    TextFieldState state;

    // At the end: the tail is in view, the caret on the right edge.
    state.selection.collapse(value.size());
    const double atEnd = followCaret(state, value, kScrollSize, span);
    CHECK(std::fabs(atEnd - (widthOf(value) - span)) < 1e-6);

    // Back a few characters, still inside the view: nothing moves. The old
    // stateless scroll slid the text under a caret glued to the right edge.
    state.selection.collapse(value.size() - 4);
    CHECK_EQ(followCaret(state, value, kScrollSize, span), atEnd);

    // Past the left edge: the view follows, just far enough.
    state.selection.collapse(4);
    CHECK(std::fabs(followCaret(state, value, kScrollSize, span) - widthOf("the ")) < 1e-6);

    // Home: back to the start.
    state.selection.collapse(0);
    CHECK_EQ(followCaret(state, value, kScrollSize, span), 0.0);
}

// Check that the view settles and pulls back when the value shrinks.
// Time O(bytes + items), space O(bytes).
TEST(the_view_settles_and_pulls_back_when_the_value_shrinks) {
    CHECK(fontsLoaded());
    std::string value = "the quick brown fox jumps over the lazy dog";
    const double span = widthOf("the quick brown");
    TextFieldState state;
    state.selection.collapse(value.size());
    const double first = followCaret(state, value, kScrollSize, span);
    // The hit test and the paint both ask in one frame; the second answer must
    // be the first, or a click lands on a glyph other than the one under it.
    CHECK_EQ(followCaret(state, value, kScrollSize, span), first);

    // The value erased down under a view scrolled for the long one: the tail
    // comes back to the right edge rather than leaving blank space past it
    // while text is hidden off the left.
    value = "the quick brown fox";
    state.selection.collapse(value.size());
    CHECK(first > widthOf(value) - span);
    CHECK(std::fabs(followCaret(state, value, kScrollSize, span) -
                    (widthOf(value) - span)) < 1e-6);

    // One that fits outright is not scrolled at all.
    value = "the";
    CHECK_EQ(followCaret(state, value, kScrollSize, span), 0.0);
}

// Check that UTF-8 steps clamp at both ends.
// Time O(bytes), space O(bytes).
TEST(utf8_steps_clamp_at_both_ends) {
    const std::string s = "a" + kEAcute + "b";     // 4 bytes
    CHECK_EQ(utf8Prev(s, 0), std::size_t{0});
    CHECK_EQ(utf8Next(s, s.size()), s.size());
    CHECK_EQ(utf8Prev(s, 99), std::size_t{3});
    CHECK_EQ(utf8Prev(s, 3), std::size_t{1});
    CHECK_EQ(utf8Next(s, 1), std::size_t{3});
}

// --- the on-screen keyboard's lift --------------------------------------------
//
// A phone or tablet lays its keyboard over the bottom of the page, and the
// client slides its frame up just far enough to keep the focused field above
// it (App::frame, ui::keyboardLift).

// Check that a field the keyboard does not reach is not lifted.
// Time O(1), space O(1).
TEST(a_field_the_keyboard_does_not_reach_is_not_lifted) {
    using flix::ui::keyboardLift;
    const flix::Rect field{100, 200, 400, 40};
    // No keyboard at all.
    CHECK_NEAR(keyboardLift(field, 1080, 0, 16), 0.0, 1e-9);
    // A keyboard whose top is well below the field.
    CHECK_NEAR(keyboardLift(field, 1080, 500, 16), 0.0, 1e-9);
}

// Check that a covered field is lifted to just above the keyboard.
// Time O(1), space O(1).
TEST(a_covered_field_is_lifted_to_just_above_the_keyboard) {
    using flix::ui::keyboardLift;
    // The chat line on an iPad in landscape: 30 units off the bottom, with
    // half the screen under the keyboard.
    const flix::Rect chat{20, 1010, 600, 40};
    const double lift = keyboardLift(chat, 1080, 540, 16);
    // Its bottom ends 16 above the keyboard's top, 540 up from the bottom.
    CHECK_NEAR(chat.bottom() - lift, 1080 - 540 - 16, 1e-9);
}

// Check that the lift never outruns the keyboard or the top of the screen.
// Time O(1), space O(1).
TEST(the_lift_never_outruns_the_keyboard_or_the_top_of_the_screen) {
    using flix::ui::keyboardLift;
    // A field at the very bottom with a margin bigger than any gap: the lift
    // stops at the keyboard's height, never opening air between the two.
    CHECK_NEAR(keyboardLift(flix::Rect{0, 1070, 100, 10}, 1080, 300, 500), 300.0, 1e-9);
    // A tall field the keyboard leaves no room for keeps its top on screen.
    CHECK_NEAR(keyboardLift(flix::Rect{0, 100, 100, 900}, 1080, 600, 16), 100.0, 1e-9);
}

// Check that the focused field is remembered for the frame that follows.
// Time O(items), space O(1).
TEST(the_focused_field_is_remembered_for_the_frame_that_follows) {
    using flix::ui::TextFieldRegions;
    TextFieldRegions& regions = TextFieldRegions::instance();
    regions.beginFrame();
    regions.beginFrame();
    flix::Rect out;
    CHECK(!regions.lastFocused(out));

    regions.record({0, 0, 10, 10});
    regions.recordFocused({0, 100, 50, 20});
    // The lower of two wins: it is the one the keyboard reaches first.
    regions.recordFocused({0, 300, 50, 20});
    regions.recordFocused({0, 200, 50, 20});
    regions.beginFrame();
    CHECK(regions.lastFocused(out));
    CHECK_NEAR(out.y, 300.0, 1e-9);
    // A frame with nothing focused forgets it.
    regions.beginFrame();
    CHECK(!regions.lastFocused(out));
}
