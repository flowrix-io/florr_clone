#pragma once
// Running something once the browser has painted what is already drawn.
//
// The canvas is only put on screen when the page gets its turn back, so work
// done straight after Window::open() hides the loader it painted. The first
// animation frame runs just before that paint and the second after it.

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

namespace flix::web {

inline void afterPaint(void (*run)()) {
    static void (*pending)() = nullptr;
    pending = run;
    emscripten_async_call([](void*) { emscripten_async_call([](void*) { pending(); }, nullptr, -1); },
                          nullptr, -1);
}

} // namespace flix::web
#endif
