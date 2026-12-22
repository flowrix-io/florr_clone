#pragma once
// Running something once the browser has painted what is already drawn.
//
// The canvas is only put on screen when the page gets its turn back, so work
// done straight after Window::open() hides the loader it painted. The first
// animation frame runs just before that paint and the second after it.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#ifdef __EMSCRIPTEN__
#include <emscripten.h>

namespace flix::web {

// Schedule work after the browser paints the frame.
// Time O(1), space O(1) (scheduling only).
inline void afterPaint(void (*run)()) {
    static void (*pending)() = nullptr;
    pending = run;
    // Schedule the second frame.
    // Outer callback time O(1), space O(1).
    // Run the pending task after painting.
    // Inner callback time O(T), space O(S) (calling pending()).
    emscripten_async_call([](void*) { emscripten_async_call([](void*) { pending(); }, nullptr, -1); },
                          nullptr, -1);
}

} // namespace flix::web
#endif
