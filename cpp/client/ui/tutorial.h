#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <cstdint>
#include <string>
#include <vector>

#include "canvas.h"
#include "window.h"

#include "shared/core/types.h"

namespace flix {

struct ClientSettings;
struct Profile;

} // namespace flix

namespace flix::ui {

class Tutorial {
  public:
    // --tutorial shows the first card immediately, even after a completed run.
    // Start the game.
    // Time O(1), space O(1).
    void beginGame(const ClientSettings&, double nowSeconds, bool force);

    // End the game.
    // Time O(1), space O(1).
    void endGame();

    // Check whether the tutorial is visible.
    // Time O(1), space O(1).
    bool visible() const { return visible_; }

    // Handle card clicks before the world gets them.
    // Update the tutorial.
    // Time O(slots + T), space O(slots + S) (including layout()).
    void update(Window&, ClientSettings&, const Profile&, double nowSeconds);

    struct Gestures {
        bool moved = false;         ///< the on-screen stick is pushed
        bool extended = false;      ///< the on-screen attack button is held
        bool inventoryOpen = false; ///< however it was opened
        bool craftingOpen = false;
    };

    // Call before update so touch controls count on the same frame as a key press.
    // Note the gestures.
    // Time O(1), space O(1).
    void noteGestures(const Gestures&);

    // Pass an empty rectangle when the crafting panel is closed.
    // Render the tutorial.
    // Time O(lines * pieces + bytes + T), space O(bytes + S).
    void draw(Canvas&, Rect highlightCard);

    // Check the captures mouse.
    // Time O(1), space O(1).
    bool capturesMouse(Vec2 mouse) const;

  private:
    struct Piece {
        std::string text;
        bool italic = false;
        double x = 0; ///< from the content column's left edge
    };
    struct Line {
        std::vector<Piece> pieces;
    };

    // Drawing and hit testing share the same layout and intro transform.
    struct Layout {
        Rect card;
        double contentX = 0;
        double contentW = 0;
        double titleBaseline = 0;
        std::vector<Line> lines;
        double firstBaseline = 0;
        Rect skip;
        Rect next;
        double counterBaseline = 0;
        double dotsTop = 0;
        double scale = 1.0;
        Vec2 offset;
        double alpha = 1.0;
    };

    // Measure the card.
    // Time O(bytes + T), space O(bytes + S).
    Layout measureCard(int viewWidth) const;
    // Lay out the tutorial.
    // Time O(T), space O(S) (including measureCard()).
    const Layout& layout(int viewWidth, double nowSeconds);
    // Get the transformed.
    // Time O(1), space O(1).
    static Rect transformed(const Layout&, Rect);

    // Show the step.
    // Time O(1), space O(1).
    void showStep(int index, double nowSeconds);
    // Advance the tutorial.
    // Time O(1), space O(1).
    void advance(ClientSettings&, double nowSeconds);
    // Finish the current operation.
    // Time O(1), space O(1).
    void finish(ClientSettings&);
    // Check the condition met.
    // Time O(1), space O(1).
    bool conditionMet() const;

    bool visible_ = false;
    bool pending_ = false;
    double pendingUntil_ = 0;

    int step_ = 0;
    double stepShownAt_ = 0;
    // The intro runs once, even if the player moves through several cards.
    double shownAt_ = 0;
    // A negative value means no advance is scheduled.
    double advanceAt_ = -1;

    // An action taken early still counts when its card comes up.
    bool movementDetected_ = false;
    bool petalsExtended_ = false;
    bool inventoryOpened_ = false;
    bool itemEquipped_ = false;
    bool craftingOpened_ = false;

    // A new petal in a slot counts as an equip, even if the slot was full.
    std::vector<std::uint32_t> lastLoadout_;

    // The first click arms Skip for a few seconds.
    bool skipArmed_ = false;
    double skipArmedUntil_ = 0;

    bool overSkip_ = false;
    bool overNext_ = false;
    bool pressing_ = false;

    int cachedWidth_ = -1;
    int cachedStep_ = -1;
    bool cachedArmed_ = false;
    Layout cached_;
};

} // namespace flix::ui
