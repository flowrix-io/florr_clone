// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "server/auto_update.h"

#include <cstdlib>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

namespace flix::autoupdate {

#ifdef __EMSCRIPTEN__

namespace {

/// Text handed back over a caller-owned buffer rather than a malloc'd string,
/// for the same reason shared/net/web_channel.cpp does it: returning one would
/// need _malloc exported to JavaScript, which is a link setting nothing else
/// here asks for. Progress lines are short; a drain that would overflow this
/// has gone wrong in a way an extra kilobyte does not fix.
constexpr int kTextCapacity = 8192;

} // namespace

// The whole install, as one Node job. It is asynchronous because the download
// is, and the server must go on ticking while it runs -- players are still in
// the world until the restart at the end of it.
// clang-format off
// Start downloading the update.
// Time O(archiveBytes + files), space O(archiveBytes + files) (including the update task).
EM_JS(void, flix_update_start, (const char* urlPtr), {
  const url = UTF8ToString(urlPtr);
  const state = (Module.flixUpdate = {
    log: [],
    running: true,
    outcome: 0,          // 0 none, 1 installed, 2 failed
    status: 'Update in progress: downloading build...',
  });
  const say = (line) => { state.log.push(line); console.log(line); };

  (async () => {
    const fs = require('fs');
    const os = require('os');
    const path = require('path');
    const { execFileSync } = require('child_process');
    let staging = null;
    try {
      // The directory this module was loaded from: the build directory, which
      // is where an update installs. It is `__dirname`, NOT process.argv[1]:
      // under pm2 (fork mode) argv[1] is pm2's own wrapper,
      // /usr/local/lib/node_modules/pm2/lib/ProcessContainerFork.js, which
      // require()s server.js -- so the old dirname(argv[1]) pointed at pm2's
      // lib directory and every update on a pm2-managed server refused itself
      // with "not a built deployment". __dirname is the emitted server.js's
      // own directory whoever loaded it. The server.js check still refuses to
      // overlay anything that is not a build directory.
      const runtimeDir = typeof __dirname === 'string' ? __dirname
                                                       : path.dirname(process.argv[1]);
      if (!fs.existsSync(path.join(runtimeDir, 'server.js'))) {
        throw new Error('Refusing to update: ' + runtimeDir +
                        ' is not a built deployment (no server.js).');
      }

      say('[UPDATE] Step 2/4: downloading ' + url + ' ...');
      staging = fs.mkdtempSync(path.join(os.tmpdir(), 'florr-update-'));
      const zipPath = path.join(staging, 'build.zip');
      // Streamed to disk, never held whole, and through the http/https
      // modules the listener has already loaded. The server runs a few tens
      // of MB short of prod's memory (no swap), and fetch() + arrayBuffer()
      // cost ~40 MB for a 7 MB zipball -- undici, which nothing else in the
      // server loads, plus the body twice over. That was enough for the
      // kernel's OOM killer to take the server mid-download, every time, and
      // a SIGKILL leaves no [crash] report behind.
      const get = (from) => new Promise((resolve, reject) => {
        const client = from.startsWith('http:') ? require('http') : require('https');
        const request = client.get(from, { timeout: 60000 }, resolve);
        request.on('timeout', () => request.destroy(new Error('Download stalled for 60 s.')));
        request.on('error', reject);
      });
      let from = url;
      let response = await get(from);
      // fetch() followed redirects, and a FLORR_UPDATE_URL may well need one.
      for (let hops = 0; response.statusCode >= 300 && response.statusCode < 400 &&
                         response.headers.location; ++hops) {
        response.resume();
        if (hops === 5) throw new Error('Download failed: too many redirects.');
        from = new URL(response.headers.location, from).href;
        response = await get(from);
      }
      if (response.statusCode < 200 || response.statusCode >= 300) {
        response.resume();
        throw new Error('Download failed: HTTP ' + response.statusCode + ' ' +
                        response.statusMessage);
      }
      await require('stream/promises').pipeline(response, fs.createWriteStream(zipPath));
      // Zip local-file-header magic. Catches an error page saved as a "zip",
      // which is what a wrong branch name gets you.
      const magic = Buffer.alloc(4);
      const fd = fs.openSync(zipPath, 'r');
      const read = fs.readSync(fd, magic, 0, 4, 0);
      fs.closeSync(fd);
      if (read < 4 || magic[0] !== 0x50 || magic[1] !== 0x4B) {
        throw new Error('Downloaded file is not a zip archive.');
      }
      say('[UPDATE] Downloaded ' + (fs.statSync(zipPath).size / 1024 / 1024).toFixed(2) + ' MB');

      say('[UPDATE] Step 3/4: extracting build...');
      const extracted = path.join(staging, 'extracted');
      fs.mkdirSync(extracted);
      execFileSync('unzip', ['-oq', zipPath, '-d', extracted]);

      // A GitHub branch zipball wraps everything in "<repo>-<branch>/", but a
      // bare dist/ and a flat archive of dist's contents are both things
      // somebody will hand this, so all three are looked for.
      const candidates = [path.join(extracted, 'dist')];
      for (const entry of fs.readdirSync(extracted, { withFileTypes: true })) {
        if (entry.isDirectory() && entry.name !== '__MACOSX') {
          candidates.push(path.join(extracted, entry.name, 'dist'));
        }
      }
      candidates.push(extracted);
      const build = candidates.find((c) => fs.existsSync(path.join(c, 'server.js')));
      if (!build) {
        throw new Error('Downloaded archive does not contain a server build ' +
                        '(no dist/server.js) - update aborted, running build untouched.');
      }

      // Skipped at the TOP LEVEL only: inventory.json exists only at the dist
      // root, and a deeper file with the same name is legitimate build output.
      // admin_db_key.txt is the database editor's key, which is changed on the
      // server machine and never from the game: an archive carrying one must
      // not be a way to set it.
      const preserved = new Set(['inventory.json', 'admin_db_key.txt', 'node_modules',
                                 'db_backups', 'cert.key', 'cert.crt', '.client-pending']);
      // The files the listener hands to browsers (web_channel.cpp's
      // servedFiles). The server module can be replaced under the running
      // process, which has it loaded already; these cannot, because the web
      // root is read from disk on every request and is this same directory.
      // Overlaid now, a page loaded between the install and the restart would
      // be the NEW client talking to the OLD server, and the handshake refuses
      // it -- protocol or content hash -- with nothing a reload can fix until
      // the restart. So they wait in .client-pending, and the server that
      // starts next moves them into place before it opens its port
      // (installPendingClient). Until then the old page is served, and it
      // matches the server that is still running.
      const clientFiles = new Set(['index.html', 'bundle.html', 'bundle.js', 'bundle.js.bin',
                                   'bundle.wasm', 'bundle.wasm.bin', 'favicon.ico',
                                   'manifest.webmanifest', 'push-worker.js', 'icon-192.png', 'icon-512.png',
                                   'icon-maskable-512.png', 'apple-touch-icon.png',
                                   'offline.html', 'offline-asmjs.html']);
      const pending = path.join(runtimeDir, '.client-pending');
      // A pending client from an earlier install that never restarted belongs
      // to the server this one replaces.
      fs.rmSync(pending, { recursive: true, force: true });
      fs.mkdirSync(pending);
      let held = 0;
      const overlay = (from, to, depth) => {
        let copied = 0;
        for (const entry of fs.readdirSync(from, { withFileTypes: true })) {
          // The database's own files too -- its journal above all, which the
          // running server is appending to: one copied over it would be
          // the journal of another snapshot, and every line since the last save would be
          // set aside unread at the restart this update ends in.
          if (depth === 0 && (preserved.has(entry.name) || entry.name.startsWith('inventory.json'))) continue;
          const source = path.join(from, entry.name);
          if (depth === 0 && entry.isFile() && clientFiles.has(entry.name)) {
            fs.copyFileSync(source, path.join(pending, entry.name));
            held++;
            continue;
          }
          const target = path.join(to, entry.name);
          if (entry.isDirectory()) {
            fs.mkdirSync(target, { recursive: true });
            copied += overlay(source, target, depth + 1);
          } else if (entry.isFile()) {
            fs.copyFileSync(source, target);
            copied++;
          }
        }
        return copied;
      };
      // Safe for the running server itself: Node read server.js into memory at
      // startup and never looks at it again, and the wasm module is already
      // loaded. The client's files go to .client-pending instead (above).
      const copied = overlay(build, runtimeDir, 0);
      // Last, so a pending client is only ever taken whole: the stamp names
      // the server it was built with, and the next start installs it only
      // beside that server -- not beside a build somebody copied in by hand
      // after this, which carries its own client.
      if (held > 0) {
        const serverHash = require('crypto').createHash('sha256')
            .update(fs.readFileSync(path.join(runtimeDir, 'server.js'))).digest('hex');
        fs.writeFileSync(path.join(pending, 'SERVER'), serverHash);
      } else {
        fs.rmSync(pending, { recursive: true, force: true });
      }
      say('[UPDATE] Step 4/4: installed ' + copied + ' files into ' + runtimeDir +
          ' (inventory.json and node_modules preserved). The ' + held + ' client file(s) ' +
          'go live at the restart: until then this server keeps serving its own client.');
      state.outcome = 1;
      state.status = 'Update installed; restart pending.';
    } catch (error) {
      const message = error && error.message ? error.message : String(error);
      state.outcome = 2;
      state.status = 'Last update FAILED: ' + message;
      say('[UPDATE] FAILED: ' + message);
    } finally {
      state.running = false;
      if (staging) {
        try { fs.rmSync(staging, { recursive: true, force: true }); } catch (e) { }
      }
    }
  })();
});
// clang-format on

// The other half of the held-back client: run by the server that starts
// next, before its listener opens, so the first page it serves is the one
// built with it. Returns how many files it moved into place; -1 when the
// pending client belongs to another server build and was thrown away.
// clang-format off
// Install the downloaded client.
// Time O(archiveBytes + files), space O(archiveBytes + files) (including the update task).
EM_JS(int, flix_update_install_pending_client, (), {
  if (typeof process === 'undefined' || !process.versions || !process.versions.node) return 0;
  const fs = require('fs');
  const path = require('path');
  const runtimeDir = typeof __dirname === 'string' ? __dirname
                                                   : path.dirname(process.argv[1]);
  const pending = path.join(runtimeDir, '.client-pending');
  if (!fs.existsSync(pending)) return 0;
  try {
    const stampFile = path.join(pending, 'SERVER');
    const stamp = fs.existsSync(stampFile) ? fs.readFileSync(stampFile, 'utf8').trim() : '';
    const serverHash = require('crypto').createHash('sha256')
        .update(fs.readFileSync(path.join(runtimeDir, 'server.js'))).digest('hex');
    if (stamp !== serverHash) {
      // Half-written (no stamp), or this server.js is not the one the update
      // installed: its own client is already beside it.
      console.log('[UPDATE] discarding a held-back client that was not built with this server');
      fs.rmSync(pending, { recursive: true, force: true });
      return -1;
    }
    // The page last: it is what names the rest.
    const names = fs.readdirSync(pending).filter((name) => name !== 'SERVER');
    names.sort((a, b) => (a.endsWith('.html') ? 1 : 0) - (b.endsWith('.html') ? 1 : 0));
    for (const name of names) {
      fs.renameSync(path.join(pending, name), path.join(runtimeDir, name));
    }
    fs.rmSync(pending, { recursive: true, force: true });
    console.log('[UPDATE] installed ' + names.length + ' client file(s) held back for this build');
    return names.length;
  } catch (error) {
    console.log('[UPDATE] could not install the held-back client: ' +
                (error && error.message ? error.message : String(error)));
    return 0;
  }
});
// clang-format on

// Whether this module runs under Node, which is the only runtime with a
// filesystem to install into. The same wasm can also be the single-file
// offline page, where the server lives in a browser tab: there is no `require`
// there, no `process`, and nothing an update could overlay, so every entry
// point below answers for that case too rather than throwing on the first
// `process` it touches.
// clang-format off
// Check whether the game is running under Node.js.
// Time O(1), space O(1).
EM_JS(int, flix_update_host_is_node, (), {
  return typeof process !== 'undefined' && process.versions && process.versions.node ? 1 : 0;
});
// clang-format on

// clang-format off
// Check whether an update is in progress.
// Time O(1), space O(1).
EM_JS(int, flix_update_running, (), {
  return Module.flixUpdate && Module.flixUpdate.running ? 1 : 0;
});
// clang-format on

// clang-format off
// Collect the result of the last update.
// Time O(bytes), space O(bytes).
EM_JS(int, flix_update_take_outcome, (), {
  if (!Module.flixUpdate) return 0;
  const outcome = Module.flixUpdate.outcome;
  Module.flixUpdate.outcome = 0;
  return outcome;
});
// clang-format on

// clang-format off
// Collect new lines from the update log.
// Time O(bytes), space O(bytes).
EM_JS(void, flix_update_drain, (char* out, int capacity), {
  const lines = Module.flixUpdate ? Module.flixUpdate.log.splice(0) : [];
  stringToUTF8(lines.join('\n'), out, capacity);
});
// clang-format on

// clang-format off
// Read the current update status.
// Time O(bytes), space O(bytes).
EM_JS(void, flix_update_status, (char* out, int capacity), {
  const node = typeof process !== 'undefined' && process.versions && process.versions.node;
  const status = Module.flixUpdate ? Module.flixUpdate.status
               : !node
                   ? 'This is the offline page: the server runs inside the browser tab and ' +
                     'has no build directory to update. Download a newer offline.html instead.'
                   : 'No update has been run since this server started.';
  stringToUTF8(status, out, capacity);
});
// clang-format on

// clang-format off
// Get the default update URL.
// Time O(bytes), space O(bytes).
EM_JS(void, flix_update_default_url, (char* out, int capacity), {
  const env = (typeof process !== 'undefined' && process.env) || {};
  const repo = env.FLORR_UPDATE_REPO || 'flowrix-io/florr_clone';
  const branch = env.FLORR_UPDATE_BRANCH || 'web';
  const url = env.FLORR_UPDATE_URL ||
              ('https://codeload.github.com/' + repo + '/zip/refs/heads/' + branch);
  stringToUTF8(url, out, capacity);
});
// clang-format on

// Check whether the host supports this feature.
// Time O(1), space O(1).
bool supported() {
    return flix_update_host_is_node() != 0;
}
// Install the pending client.
// Time O(files + bytes), space O(bytes) (when an update is pending).
int installPendingClient() {
    return flix_update_install_pending_client();
}
// Check whether the operation is still running.
// Time O(1), space O(1).
bool inProgress() {
    return flix_update_running() != 0;
}

// Get last status.
// Time O(bytes), space O(bytes).
std::string lastStatus() {
    std::vector<char> buffer(kTextCapacity, 0);
    flix_update_status(buffer.data(), kTextCapacity);
    return std::string(buffer.data());
}

// Get the default URL.
// Time O(bytes), space O(bytes).
std::string defaultUrl() {
    std::vector<char> buffer(kTextCapacity, 0);
    flix_update_default_url(buffer.data(), kTextCapacity);
    return std::string(buffer.data());
}

// Start the auto update.
// Time O(urlBytes), space O(urlBytes) (scheduling only).
bool start(const std::string& url) {
    if (!supported() || inProgress()) return false;
    flix_update_start(url.c_str());
    return true;
}

// Drain the log.
// Time O(bytes), space O(bytes).
std::vector<std::string> drainLog() {
    std::vector<char> buffer(kTextCapacity, 0);
    flix_update_drain(buffer.data(), kTextCapacity);
    std::vector<std::string> lines;
    const std::string joined(buffer.data());
    std::size_t at = 0;
    while (at < joined.size()) {
        const std::size_t end = joined.find('\n', at);
        lines.push_back(joined.substr(at, end == std::string::npos ? std::string::npos : end - at));
        if (end == std::string::npos) break;
        at = end + 1;
    }
    return lines;
}

// Take the outcome.
// Time O(1), space O(1).
Outcome takeOutcome() {
    switch (flix_update_take_outcome()) {
        case 1:
            return Outcome::Installed;
        case 2:
            return Outcome::Failed;
        default:
            return Outcome::None;
    }
}

#else

// The native build. Nothing here is a stub for something that could work: the
// zipball carries a JavaScript build, and there is no version of "install it"
// that produces a native binary.

// Check whether the host supports this feature.
// Time O(1), space O(1) (native stub).
bool supported() {
    return false;
}
// Check whether the operation is still running.
// Time O(1), space O(1) (native stub).
bool inProgress() {
    return false;
}

// Get last status.
// Time O(bytes), space O(bytes).
std::string lastStatus() {
    return "This server was not installed from a build archive, so it cannot update itself.";
}

// Get the default URL.
// Time O(bytes), space O(bytes).
std::string defaultUrl() {
    if (const char* fromEnv = std::getenv("FLORR_UPDATE_URL")) return fromEnv;
    return "https://codeload.github.com/flowrix-io/florr_clone/zip/refs/heads/web";
}

// Start the auto update.
// Time O(urlBytes), space O(urlBytes) (scheduling only).
bool start(const std::string&) {
    return false;
}
// Install the pending client.
// Time O(files + bytes), space O(bytes) (when an update is pending).
int installPendingClient() {
    return 0;
}
// Drain the log.
// Time O(bytes), space O(bytes).
std::vector<std::string> drainLog() {
    return {};
}
// Take the outcome.
// Time O(1), space O(1) (native stub).
Outcome takeOutcome() {
    return Outcome::None;
}

#endif

} // namespace flix::autoupdate
