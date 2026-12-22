#pragma once
// The right-click menu.
//
// One per client, raised over whatever the pointer is on and drawn last of
// everything. Built out of the shop button's green (kBody/kFrame in
// context_menu.cpp) rather than a panel colour: it appears over every panel in
// turn, and a card in any one of their hues would read as that panel having
// grown a limb. Its edge is gardn's panel frame (cardFrame), the same edge
// every other card in the game wears.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <cstdint>
#include <string>
#include <vector>

#include "canvas.h"
#include "window.h"

#include "shared/core/types.h"

namespace flix::ui {

/// What a row does. The app maps these onto whatever holds the caret or the
/// selection, so the menu itself knows nothing about fields or panels.
enum class ContextAction : std::uint8_t { None, Cut, Copy, Paste, SelectAll, Favorite };

class ContextMenu {
  public:
    struct Item {
        ContextAction action = ContextAction::None;
        std::string label;
        /// A greyed row is still drawn: a menu whose contents changed shape
        /// with the selection would be a different menu every time.
        bool enabled = true;
    };

    // Open the context menu.
    // Time O(items * bytes), space O(bytes).
    void open(Vec2 at, std::vector<Item> items, int viewWidth, int viewHeight);
    // Close the context menu.
    // Time O(items), space O(1).
    void close();
    // Check whether the context menu is open.
    // Time O(1), space O(1).
    bool isOpen() const { return open_; }
    /// Whether `point` is inside the card, so the frame can keep a click that
    /// lands on the menu from also reaching what is under it.
    /// Check whether the context menu contains the requested value.
    /// Time O(items * bytes), space O(bytes).
    bool contains(Vec2) const;

    /// Answers the pointer and the keyboard, then draws. Returns the action a
    /// click chose, and closes the menu when it did. Escape and a press
    /// outside close it without choosing anything.
    /// Update the context menu.
    /// Time O(items + T), space O(S).
    ContextAction update(Canvas&, Window&);

  private:
    // Find the bounds of the context menu.
    // Time O(items * bytes), space O(bytes).
    Rect bounds() const;

    bool open_ = false;
    Vec2 at_{};
    std::vector<Item> items_;
};

} // namespace flix::ui
