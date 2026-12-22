#pragma once
// A text editor for a page of code: line numbers, colour, a caret and
// selection that scroll both ways, undo, and the clipboard.
//
// It was the asset browser's, and is shared with the database editor's text
// view. One copy for the reason text_input.h is one copy: two editors would
// soon disagree about what a click on a tab or a drag past the bottom does.
//
// It owns only the buffer and its view. What a buffer IS -- a file on disk, a
// record on the server -- and what saving it means are the panel's: update()
// reports that the text changed or that Ctrl+S was pressed, and the panel acts.
//
// It can also show bytes that are not text as a hex dump, read-only, so the
// asset browser's binary files scroll the same way its text does.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <cstddef>
#include <string>
#include <vector>

#include "canvas.h"

#include "client/ui/asset_files.h"
#include "client/ui/text_input.h"
#include "shared/core/types.h"

namespace flix {
struct MenuContext;
}

namespace flix::ui {

class CodeEditor {
  public:
    struct Layout {
        Rect box;    ///< the editor's plate
        Rect gutter; ///< line numbers, or a hex dump's offsets
        Rect view;   ///< where lines are drawn and where a press places the caret
        Rect bar;    ///< the vertical scrollbar's track
    };

    /// What one frame of input did.
    struct Input {
        /// The text changed: typing, a paste, an undo.
        bool changed = false;
        /// Ctrl/Cmd+S, which is the panel's to act on.
        bool saveRequested = false;
    };

    /// Starts over on `text`, as what was saved: no undo, nothing selected,
    /// scrolled to the top. `hex` shows it as a dump instead, and read-only.
    /// Load the code editor.
    /// Time O(n), space O(bytes).
    void load(std::string text, assets::Syntax syntax, bool hex = false);
    /// The same, but the view stays where it is and so does the caret, as far
    /// as the new text reaches: for a buffer replaced by what it was saved as.
    /// Reload the code editor.
    /// Time O(n), space O(bytes).
    void reload(std::string text);
    /// What the buffer holds now is what was saved.
    /// Mark the saved.
    /// Time O(bytes), space O(bytes).
    void markSaved() { saved_ = text_; }

    // Get the text.
    // Time O(1), space O(1).
    const std::string& text() const { return text_; }
    // Check for a hexadecimal digit.
    // Time O(1), space O(1).
    bool hex() const { return hex_; }
    // Check for unsaved changes.
    // Time O(bytes), space O(1).
    bool dirty() const { return text_ != saved_; }
    // Check whether the control has focus.
    // Time O(1), space O(1).
    bool focused() const { return field_.focused; }
    // Focus at end.
    // Time O(1), space O(1).
    void focusAtEnd(double timeSeconds) { field_.focusAtEnd(text_, timeSeconds); }
    // Focus at start.
    // Time O(1), space O(1).
    void focusAtStart(double timeSeconds);
    /// Lets go of the caret and of a scrollbar drag -- what a panel closing does.
    /// Build the blur.
    /// Time O(1), space O(1).
    void blur();

    /// The caret's line and column, both from 1, for a status line.
    /// Get the caret line.
    /// Time O(log items), space O(1).
    std::size_t caretLine() const;
    // Get the caret column.
    // Time O(items + bytes), space O(1).
    std::size_t caretColumn() const;

    // Lay out the code editor.
    // Time O(width * bytes), space O(bytes).
    Layout layout(Rect box) const;

    /// The pointer, the wheel and, while the editor has the caret, the keys.
    /// A press outside `keepFocus` takes the caret away. Run before draw(), so
    /// a press lands where the frame it was aimed at drew the text.
    /// Update the code editor.
    /// Time O(T), space O(S) (including trackTextMouseWith() and redo()).
    Input update(MenuContext&, const Layout&, Rect keepFocus);

    // Render the code editor.
    // Time O(T), space O(S) (including draw calls).
    void draw(Canvas&, const Layout&, Vec2 mouse, double timeSeconds) const;

  private:
    // Get the row count.
    // Time O(1), space O(1).
    std::size_t rowCount() const;
    // Get the line end.
    // Time O(1), space O(1).
    std::size_t lineEnd(std::size_t line) const;
    // Get the visible start.
    // Time O(bytes), space O(1).
    std::size_t visibleStart(std::size_t line) const;
    // Get the maximum scroll y.
    // Time O(1), space O(1).
    double maxScrollY(const Layout&) const;
    // Clamp the scroll.
    // Time O(1), space O(1).
    void clampScroll(const Layout&);
    // Look up the offset at the given position.
    // Time O(iterations * bytes), space O(bytes).
    std::size_t offsetAt(const Layout&, Vec2 point) const;
    // Get the x.
    // Time O(width * bytes), space O(bytes).
    double xOf(const Layout&, std::size_t line, std::size_t offset) const;
    // Follow the caret.
    // Time O(iterations + T), space O(S).
    void followCaret(const Layout&);
    // Replace the selection.
    // Time O(bytes), space O(bytes).
    void replaceSelection(const std::string& with);
    // Carry the indent.
    // Time O(bytes), space O(bytes) (amortized).
    void carryIndent();
    // Build the reindex.
    // Time O(lines + bytes), space O(bytes).
    void reindex();

    struct Thumb {
        bool shown = false;
        Rect rect;
        double travel = 0;
    };
    // Get the thumb.
    // Time O(1), space O(1).
    Thumb thumbOf(const Layout&) const;

    // Render the text.
    // Time O(n^2 + T), space O(bytes + S).
    void drawText(Canvas&, const Layout&, double timeSeconds) const;
    // Render the gutter.
    // Time O(rows * bytes + T), space O(bytes + S).
    void drawGutter(Canvas&, const Layout&) const;
    // Render the hex.
    // Time O(rows * bytes + T), space O(bytes + S).
    void drawHex(Canvas&, const Layout&) const;

    /// The buffer, and what it held when it was loaded or last saved.
    std::string text_;
    std::string saved_;
    bool hex_ = false;
    assets::Syntax syntax_ = assets::Syntax::Plain;
    /// What a Tab key types: the text's own first indent.
    std::string indent_ = "    ";
    std::vector<std::size_t> lines_;
    /// The longest line, in bytes, which is how far the view may scroll right.
    std::size_t longest_ = 0;
    TextFieldState field_;
    assets::EditHistory history_;
    double scrollY_ = 0;
    /// The horizontal scroll, in BYTES into every line. A proportional face
    /// has no columns, but scrolling by pixels would mean measuring each long
    /// line from its start every frame -- a map's tile layer is a single line
    /// of tens of kilobytes. Moving every line's start along by the same count
    /// of bytes keeps the cost to what is on screen.
    std::size_t scrollCol_ = 0;
    /// Set by a keyboard edit or move, so the frame brings the caret into view.
    bool follow_ = false;
    bool barDragging_ = false;
    double barGrab_ = 0;
};

} // namespace flix::ui
