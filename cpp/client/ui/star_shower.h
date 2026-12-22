#pragma once
// The reward shower: gold stars dropped in above the top of the screen,
// spinning and fading as they fall.
//
// florr sets it off when a code is redeemed in its shop, and this client does
// the same there (menu_shop.cpp) and on every star reward a click pays out
// (an achievement's Claim, menu_achievements.cpp), so stars that land in the
// balance are always seen arriving.
//
// The reference drops these on the GAME canvas, underneath its window, so
// they pass behind it. A panel draws its shower before its own frame for the
// same reason.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <vector>

#include "canvas.h"

#include "shared/core/types.h"

namespace flix::ui {

class StarShower {
  public:
    /// Tops the sky up to twenty stars above the top edge of a view
    /// `viewWidth` wide. A shower already falling gets no more than that.
    /// Spawn the test entity.
    /// Time O(items), space O(1) (amortized).
    void spawn(double viewWidth);
    /// Steps the shower `dt` seconds and draws it, dropping the stars that
    /// ran out of screen (`viewHeight` tall) or of life.
    /// Render the star shower.
    /// Time O(items), space O(items) (amortized).
    void draw(Canvas&, double dt, double viewHeight);
    // Check whether the star shower is empty.
    // Time O(1), space O(1).
    bool empty() const { return stars_.empty(); }
    /// The shower belongs to the moment of the reward; a panel that closes
    /// drops it rather than resuming it mid-air when it next opens.
    /// Clear the star shower.
    /// Time O(items), space O(1).
    void clear() { stars_.clear(); }

  private:
    struct Star {
        Vec2 at;
        double vy = 0; ///< pixels per frame at 60fps, as the reference stores it
        double rotation = 0;
        double spin = 0;
        double size = 0;
        double alpha = 0;
        double life = 0; ///< seconds left
        double maxLife = 0;
    };

    std::vector<Star> stars_;
    Rng rng_;
};

} // namespace flix::ui
