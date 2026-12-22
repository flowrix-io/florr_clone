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
    /// Time O(n), space O(bytes).
    void load(std::string text, assets::Syntax syntax, bool hex = false);
    /// The same, but the view stays where it is and so does the caret, as far
    /// as the new text reaches: for a buffer replaced by what it was saved as.
    /// Time O(n), space O(bytes).
    void reload(std::string text);
    /// What the buffer holds now is what was saved.
    /// Time O(bytes), space O(bytes).
    void markSaved() { saved_ = text_; }

    // Time O(1), space O(1).
    const std::string& text() const { return text_; }
    // Time O(1), space O(1).
    bool hex() const { return hex_; }
    // Time O(bytes), space O(1).
    bool dirty() const { return text_ != saved_; }
    // Time O(1), space O(1).
    bool focused() const { return field_.focused; }
    // Time O(1), space O(1).
    void focusAtEnd(double timeSeconds) { field_.focusAtEnd(text_, timeSeconds); }
    // Time O(1), space O(1).
    void focusAtStart(double timeSeconds);
    /// Lets go of the caret and of a scrollbar drag -- what a panel closing does.
    /// Time O(1), space O(1).
    void blur();

    /// The caret's line and column, both from 1, for a status line.
    /// Time O(log items), space O(1).
    std::size_t caretLine() const;
    // Time O(items + bytes), space O(1).
    std::size_t caretColumn() const;

    // Time O(width * bytes), space O(bytes).
    Layout layout(Rect box) const;

    /// The pointer, the wheel and, while the editor has the caret, the keys.
    /// A press outside `keepFocus` takes the caret away. Run before draw(), so
    /// a press lands where the frame it was aimed at drew the text.
    /// Time O(T), space O(S) (including trackTextMouseWith() and redo()).
    Input update(MenuContext&, const Layout&, Rect keepFocus);

    // Time O(T), space O(S) (including draw calls).
    void draw(Canvas&, const Layout&, Vec2 mouse, double timeSeconds) const;

  private:
    // Time O(1), space O(1).
    std::size_t rowCount() const;
    // Time O(1), space O(1).
    std::size_t lineEnd(std::size_t line) const;
    // Time O(bytes), space O(1).
    std::size_t visibleStart(std::size_t line) const;
    // Time O(1), space O(1).
    double maxScrollY(const Layout&) const;
    // Time O(1), space O(1).
    void clampScroll(const Layout&);
    // Time O(iterations * bytes), space O(bytes).
    std::size_t offsetAt(const Layout&, Vec2 point) const;
    // Time O(width * bytes), space O(bytes).
    double xOf(const Layout&, std::size_t line, std::size_t offset) const;
    // Time O(iterations + T), space O(S).
    void followCaret(const Layout&);
    // Time O(bytes), space O(bytes).
    void replaceSelection(const std::string& with);
    // Time O(bytes), space O(bytes) (amortized).
    void carryIndent();
    // Time O(lines + bytes), space O(bytes).
    void reindex();

    struct Thumb {
        bool shown = false;
        Rect rect;
        double travel = 0;
    };
    // Time O(1), space O(1).
    Thumb thumbOf(const Layout&) const;

    // Time O(n^2 + T), space O(bytes + S).
    void drawText(Canvas&, const Layout&, double timeSeconds) const;
    // Time O(rows * bytes + T), space O(bytes + S).
    void drawGutter(Canvas&, const Layout&) const;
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
