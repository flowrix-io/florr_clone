// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/web/reload.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

namespace flix::web {

#ifdef __EMSCRIPTEN__

// The guard lives in sessionStorage rather than in a static here, because the
// thing it is guarding against survives the C++ side entirely: a reload throws
// this whole module away and starts a new one, so a flag in memory would be
// clear again by the time it was next read and the page would reload forever.
// The key is this client's own, and nothing else in the page reads or writes
// it. (The TypeScript client kept its guard under another one,
// 'protoMismatchReloadAt' -- src/ws_client.ts, in git history at d47055a7.)
// clang-format off
// Reload an outdated client.
// Time O(bytes), space O(bytes).
EM_JS(int, flix_reload_for_stale_build, (), {
  const key = 'florr:proto-reload';
  try {
    if (sessionStorage.getItem(key)) return 0;
    sessionStorage.setItem(key, String(Date.now()));
  } catch (e) {
    // No storage at all (a private window, blocked cookies). Treated as a
    // first attempt: one reload that might not stick is better than none.
  }
  location.reload();
  return 1;
});
// clang-format on

// clang-format off
// Allow another reload after an update.
// Time O(bytes), space O(bytes).
EM_JS(void, flix_clear_stale_build_guard, (), {
  try { sessionStorage.removeItem('florr:proto-reload'); } catch (e) { }
});
// clang-format on

// Reload for stale build.
// Time O(1), space O(1).
bool reloadForStaleBuild() {
    return flix_reload_for_stale_build() != 0;
}
// Clear the stale build guard.
// Time O(1), space O(1).
void clearStaleBuildGuard() {
    flix_clear_stale_build_guard();
}

#else

// Reload for stale build.
// Time O(1), space O(1).
bool reloadForStaleBuild() {
    return false;
}
// Clear the stale build guard.
// Time O(1), space O(1).
void clearStaleBuildGuard() {
}

#endif

} // namespace flix::web
