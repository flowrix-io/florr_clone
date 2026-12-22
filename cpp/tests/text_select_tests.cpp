// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "test.h"

#include "client/ui/draw.h"
#include "client/ui/text_select.h"
#include "render_rig.h"

#include <string>

using flix::ui::capturingText;
using flix::ui::TextCaptureScope;
using flix::ui::TextPoint;
using flix::ui::TextSelect;

// The layer that makes painted labels selectable.
//
// Almost all of it is the half that needs no font: recording, identity across
// frames, and what a span of runs reads as once it is copied out -- every
// offset below is given, never measured, so these hold with or without a
// typeface. The last test paints through ui::text, which draws (and records)
// nothing without one, so that test loads the game's.

namespace {

/// The layer is process-wide, so every test starts from a clean frame.
/// Prepare a fresh test state.
/// Time O(bands + items * bytes), space O(bands + bytes).
TextSelect& fresh() {
    TextSelect& layer = TextSelect::instance();
    layer.beginFrame();
    layer.clear();
    return layer;
}

/// Records one line of a panel: a label on its own baseline.
/// Build the line.
/// Time O(items * bytes), space O(bytes).
void line(TextSelect& layer, const std::string& text, double y) {
    layer.record(text, 20.0, y, 14.0);
}

// Look up the point at the given position.
// Time O(1), space O(1).
TextPoint pointAt(const TextSelect& layer, std::size_t index, std::size_t offset) {
    return {layer.runs()[index].key, offset};
}

} // namespace

// Check that runs are kept in paint order.
// Time O(bands + items * bytes), space O(bytes + bands).
TEST(runs_are_kept_in_paint_order) {
    TextSelect& layer = fresh();
    line(layer, "first", 100.0);
    line(layer, "second", 120.0);
    line(layer, "third", 140.0);
    CHECK_EQ(layer.runs().size(), std::size_t{3});
    CHECK_EQ(layer.runs()[0].text, std::string("first"));
    CHECK_EQ(layer.runs()[2].text, std::string("third"));
}

// Check that a run painted twice over is recorded once.
// Time O(bands + items * bytes), space O(bands + bytes).
TEST(a_run_painted_twice_over_is_recorded_once) {
    // Every stroked-then-filled heading in the game draws its glyphs two or
    // three times at the same pen; the chat draws each token three times.
    TextSelect& layer = fresh();
    line(layer, "Common", 100.0);
    line(layer, "Common", 100.0);
    line(layer, "Common", 100.0);
    CHECK_EQ(layer.runs().size(), std::size_t{1});
}

// Check that the same label on two rows stays two runs.
// Time O(bands + items * bytes), space O(bands + bytes).
TEST(the_same_label_on_two_rows_stays_two_runs) {
    TextSelect& layer = fresh();
    line(layer, "Common", 100.0);
    line(layer, "Common", 130.0);
    CHECK_EQ(layer.runs().size(), std::size_t{2});
    CHECK(layer.runs()[0].key != layer.runs()[1].key);
}

// Check that blank runs are ignored.
// Time O(bands + items * bytes), space O(bands + bytes).
TEST(blank_runs_are_ignored) {
    TextSelect& layer = fresh();
    line(layer, "", 100.0);
    line(layer, "   ", 100.0);
    line(layer, "\t", 100.0);
    CHECK_EQ(layer.runs().size(), std::size_t{0});
}

// Check that a selection survives the next frame.
// Time O(bands + items * bytes), space O(bytes + bands).
TEST(a_selection_survives_the_next_frame) {
    // Identity is content-derived, not the index into a list that is thrown
    // away and rebuilt sixty times a second.
    TextSelect& layer = fresh();
    line(layer, "one", 100.0);
    line(layer, "two", 120.0);
    layer.selectAll();
    CHECK_EQ(layer.selectedText(), std::string("one\ntwo"));

    layer.beginFrame();
    CHECK(!layer.hasSelection());        // nothing recorded yet this frame
    line(layer, "one", 100.0);
    line(layer, "two", 120.0);
    CHECK(layer.hasSelection());
    CHECK_EQ(layer.selectedText(), std::string("one\ntwo"));
}

// Check that a selection whose runs have gone reports nothing.
// Time O(bands + items * bytes), space O(bytes + bands).
TEST(a_selection_whose_runs_have_gone_reports_nothing) {
    TextSelect& layer = fresh();
    line(layer, "one", 100.0);
    line(layer, "two", 120.0);
    layer.selectAll();

    layer.beginFrame();
    line(layer, "something else entirely", 100.0);
    CHECK(!layer.hasSelection());
    CHECK_EQ(layer.selectedText(), std::string(""));
}

// Check that runs on one baseline join with a space.
// Time O(bands + items * bytes), space O(bytes + bands).
TEST(runs_on_one_baseline_join_with_a_space) {
    // A chat line is a dozen runs on one baseline: the timestamp, the author
    // and every word. The spaces between them were the layout's, not the
    // runs', so copying has to put them back.
    TextSelect& layer = fresh();
    layer.record("[12:03]", 10.0, 100.0, 12.0);
    layer.record("Mira:", 60.0, 100.0, 14.0);
    layer.record("hello", 110.0, 100.0, 14.0);
    layer.record("there", 160.0, 100.0, 14.0);
    layer.selectAll();
    CHECK_EQ(layer.selectedText(), std::string("[12:03] Mira: hello there"));
}

// Check that a change of baseline is a new line.
// Time O(bands + items * bytes), space O(bytes + bands).
TEST(a_change_of_baseline_is_a_new_line) {
    TextSelect& layer = fresh();
    layer.record("hello", 10.0, 100.0, 14.0);
    layer.record("there", 60.0, 100.0, 14.0);
    layer.record("next", 10.0, 122.0, 14.0);
    layer.selectAll();
    CHECK_EQ(layer.selectedText(), std::string("hello there\nnext"));
}

// Check that a partial span takes the tail and the head of its ends.
// Time O(bands + items * bytes), space O(bytes + bands).
TEST(a_partial_span_takes_the_tail_and_the_head_of_its_ends) {
    TextSelect& layer = fresh();
    line(layer, "alpha", 100.0);
    line(layer, "bravo", 120.0);
    line(layer, "charlie", 140.0);
    layer.select(pointAt(layer, 0, 2), pointAt(layer, 2, 4));
    CHECK_EQ(layer.selectedText(), std::string("pha\nbravo\nchar"));
}

// Check that a span dragged backwards reads the same way.
// Time O(bands + items * bytes), space O(bytes + bands).
TEST(a_span_dragged_backwards_reads_the_same_way) {
    TextSelect& layer = fresh();
    line(layer, "alpha", 100.0);
    line(layer, "bravo", 120.0);
    // Anchor on the second row, caret dragged up to the first.
    layer.select(pointAt(layer, 1, 3), pointAt(layer, 0, 1));
    CHECK_EQ(layer.selectedText(), std::string("lpha\nbra"));
}

// Check that a span inside one run takes just that much.
// Time O(bands + items * bytes), space O(bytes + bands).
TEST(a_span_inside_one_run_takes_just_that_much) {
    TextSelect& layer = fresh();
    line(layer, "poison cactus", 100.0);
    layer.select(pointAt(layer, 0, 7), pointAt(layer, 0, 13));
    CHECK(layer.hasSelection());
    CHECK_EQ(layer.selectedText(), std::string("cactus"));
}

// Check that an empty span is no selection.
// Time O(bands + items * bytes), space O(bytes + bands).
TEST(an_empty_span_is_no_selection) {
    TextSelect& layer = fresh();
    line(layer, "alpha", 100.0);
    layer.select(pointAt(layer, 0, 2), pointAt(layer, 0, 2));
    CHECK(!layer.hasSelection());
    CHECK_EQ(layer.selectedText(), std::string(""));
}

// Check that capture is off by default and scopes restore it.
// Time O(1), space O(1).
TEST(capture_is_off_by_default_and_scopes_restore_it) {
    CHECK(!capturingText());
    {
        TextCaptureScope on(true);
        CHECK(capturingText());
        {
            TextCaptureScope off(false);
            CHECK(!capturingText());
        }
        CHECK(capturingText());
    }
    CHECK(!capturingText());
}

// Check that nothing is recorded while capture is off.
// Time O(bands + items * bytes + pixels), space O(bytes + bands + pixels).
TEST(nothing_is_recorded_while_capture_is_off) {
    // The guard lives in ui::text rather than in record(), so this pins the
    // contract the widgets rely on rather than the implementation -- by
    // painting through ui::text for real. It returns before the guard when no
    // typeface is loaded, so without the font this could not tell a missing
    // guard from a working one.
    CHECK(flix::testsupport::fontsReady());
    Canvas canvas = Canvas::createVirtual(200, 60);
    TextSelect& layer = fresh();
    CHECK(!capturingText());
    flix::ui::text(canvas, "unrecorded", 20.0, 30.0);
    CHECK_EQ(layer.runs().size(), std::size_t{0});

    // The same call with capture on records the run, so the check above is
    // one that can fail.
    {
        TextCaptureScope on(true);
        flix::ui::text(canvas, "recorded", 20.0, 30.0);
    }
    CHECK_EQ(layer.runs().size(), std::size_t{1});
    if (!layer.runs().empty()) CHECK_EQ(layer.runs()[0].text, std::string("recorded"));
}
