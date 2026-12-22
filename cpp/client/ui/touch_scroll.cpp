#include "client/ui/touch_scroll.h"

namespace flix::ui {

// Get the shared touch scroll regions instance.
// Time O(1), space O(1).
TouchScrollRegions& TouchScrollRegions::instance() {
    static TouchScrollRegions regions;
    return regions;
}

// Touch the scroll.
// Time O(1), space O(1).
double touchScroll(const Window& window, Rect view, bool scrollable) {
    if (scrollable) TouchScrollRegions::instance().record(view);
    const TouchPan& pan = window.touchPan();
    if (!pan.active || !view.contains({pan.originX, pan.originY})) return 0.0;
    return pan.dy;
}

} // namespace flix::ui
