#pragma once
// The `update` admin command's engine: fetch the latest build and install it
// over the running one.
//
// The pipeline is the TypeScript server's (src/server/autoUpdate.ts, in git
// history at d47055a7), unchanged in shape because the thing it installs is
// unchanged: `dist/` is committed to the repository, so the branch zipball IS
// the build, and `dist/inventory.json` is gitignored, so the archive can never
// contain a database. Steps:
//
//   1. Back up the database. MANDATORY, and done by the caller before any of
//      this is started -- a failure there aborts before a file is touched.
//   2. Download the zipball.
//   3. Unzip into a staging directory (GitHub wraps everything in one
//      "<repo>-<branch>/" folder, which is why the build is searched for).
//   4. Overlay it onto the directory the server is running from. inventory.json
//      and node_modules are never overwritten -- the first is the live
//      database, the second holds that host's own install of the optional
//      WebTransport packages (@fails-components/webtransport and its native
//      QUIC backend). db_backups/, cert.crt and cert.key are left alone too.
//      The client's files (the page, bundle.js, bundle.wasm and their .bin
//      copies) are held back in .client-pending: the running server serves
//      them from disk, and a new page talking to the old server is refused
//      at the handshake until the restart.
//   5. Schedule a restart, which is what actually loads the new build. The
//      server that starts puts the held-back client in place before it opens
//      its port (installPendingClient).
//
// Only the Node build can do any of this, and that is not a limitation: the
// zipball carries `dist/server.js` and `dist/server.wasm`, which is exactly
// what `npm start` runs. A native binary is not in it, so a native server has
// nothing to install and says so rather than pretending.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <string>
#include <vector>

namespace flix::autoupdate {

/// Whether this build can install anything at all.
/// Check whether the host supports this feature.
/// Time O(1), space O(1).
bool supported();

/// True while a download or install is in flight. Nothing may be scheduled on
/// top of one: it takes seconds, and two overlays into one directory is how a
/// half of each build ends up installed.
/// Check whether the operation is still running.
/// Time O(1), space O(1).
bool inProgress();

/// What the last update did, for `update status`.
/// Get last status.
/// Time O(bytes), space O(bytes).
std::string lastStatus();

/// The build the zipball is fetched from. FLORR_UPDATE_REPO and
/// FLORR_UPDATE_BRANCH override it, or FLORR_UPDATE_URL replaces it outright --
/// the variables the TypeScript server read -- so a fork updates from its own
/// repo without a rebuild. A native build honours FLORR_UPDATE_URL only.
/// Get the default URL.
/// Time O(bytes), space O(bytes).
std::string defaultUrl();

/// Starts an install. False when one is already running, or when this build
/// cannot install.
/// Start the auto update.
/// Time O(urlBytes), space O(urlBytes) (scheduling only).
bool start(const std::string& url);

/// Moves a client held back by an earlier install into the web root, if it
/// was installed with the server that is now starting. Called once, before
/// the listener opens. Returns the number of files moved, 0 when there was
/// nothing to do and -1 when a pending client belonged to another build and
/// was discarded.
/// Install the pending client.
/// Time O(files + bytes), space O(bytes) (when an update is pending).
int installPendingClient();

/// Progress lines produced since the last call, oldest first. Drained by the
/// server once a tick and forwarded to whoever asked for the update.
/// Drain the log.
/// Time O(bytes), space O(bytes).
std::vector<std::string> drainLog();

/// How a finished install ended. `None` until it does; the finished states are
/// reported exactly once, on the first call after the fact.
enum class Outcome { None, Installed, Failed };
// Take the outcome.
// Time O(1), space O(1).
Outcome takeOutcome();

} // namespace flix::autoupdate
